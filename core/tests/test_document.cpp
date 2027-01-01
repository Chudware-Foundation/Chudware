// Wave 2 milestone verification: the DOCUMENT MODEL — a rebuildable feature tree
// (core/doc/document.{h,cpp}) — sequences the geom ops into a part and RE-RUNS on a
// parameter edit. This is the test that proves the C++ core is genuinely PARAMETRIC.
//
// It follows the EXACT round-trip discipline of test_ops.cpp: compile a document,
// parse the resulting AICM with the HOST loader (host/src/render/aicm_loader = the
// contract oracle), and assert TIGHT, ANALYTIC, OCCT-version-INDEPENDENT invariants
// on the parsed body (bbox extents, planar/cylindrical face counts) plus the
// CompileResult bookkeeping (status ok/error, surviving body_count). The assertions
// ARE the product — they are NOT weakened to pass.
//
// Case 4 is the payoff: the SAME document, whose rectangle width and extrude depth
// are EXPRESSIONS in env vars, compiled twice with different env -> two different
// solids. A parameter edit re-runs the whole tree into new geometry.
#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/validate.h"
#include "doc/session.h"
#include "geom/dress.h"
#include "geom/tessellate.h"
#include "util/aicm_handoff.h"

#include <BRep_Tool.hxx>
#include <BRepBndLib.hxx>
#include <Bnd_Box.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>
#include <TopAbs_ShapeEnum.hxx>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace document_test {

// ---- sketch DSL (mirrors the helpers in test_profile_extrude.cpp) ----------
json line(const char* id, double x1, double y1, double x2, double y2) {
    return json{{"id", id}, {"type", "line"}, {"construction", false},
                {"p1", json::array({x1, y1})}, {"p2", json::array({x2, y2})}};
}
json circle(const char* id, double cx, double cy, double r) {
    return json{{"id", id}, {"type", "circle"}, {"construction", false},
                {"center", json::array({cx, cy})}, {"radius", r}};
}
json rel(const char* id, const char* type, std::vector<const char*> refs) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    return json{{"id", id}, {"type", type}, {"refs", r}};
}
// A distance/radius dim. `value` is a number; `expr` is an optional expression
// string (when non-null it drives the dim, evaluated against env — mirrors the
// sketch solver's resolve_dim and lets case 4 parameterize the width).
json dim(const char* id, const char* type, std::vector<const char*> refs,
         double value, const json& expr) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    json val = json{{"value", value}, {"expr", expr}};
    return json{{"id", id}, {"type", type}, {"refs", r}, {"value", val}, {"driven", false}};
}

RectSketch rect_entities(double x0, double y0, double w, double h,
                         const json& w_expr,
                         const json& h_expr) {
    RectSketch s;
    s.entities = json::array({
        line("e1", x0, y0, x0 + w, y0),
        line("e2", x0 + w, y0, x0 + w, y0 + h),
        line("e3", x0 + w, y0 + h, x0, y0 + h),
        line("e4", x0, y0 + h, x0, y0),
    });
    s.constraints = json::array({
        rel("c1", "coincident", {"e1.p2", "e2.p1"}),
        rel("c2", "coincident", {"e2.p2", "e3.p1"}),
        rel("c3", "coincident", {"e3.p2", "e4.p1"}),
        rel("c4", "coincident", {"e4.p2", "e1.p1"}),
        rel("c5", "horizontal", {"e1"}),
        rel("c6", "horizontal", {"e3"}),
        rel("c7", "vertical", {"e2"}),
        rel("c8", "vertical", {"e4"}),
        rel("c9", "fix", {"e1.p1"}),
        dim("c10", "distance", {"e1.p1", "e1.p2"}, w, w_expr),
        dim("c11", "distance", {"e2.p1", "e2.p2"}, h, h_expr),
    });
    return s;
}

// A sketch feature node from a RectSketch on the named plane.
json sketch_feature(const char* id, const char* plane, const RectSketch& rs) {
    return json{{"id", id}, {"type", "sketch"}, {"plane", plane},
                {"entities", rs.entities}, {"constraints", rs.constraints}};
}

// ---- AICM inspection helpers (identical contract to test_ops.cpp) ----------
void check_common(const render::BodyMesh& b) {
    CHECK(b.pos.size() == 3ull * b.n_verts);
    CHECK(b.nrm.size() == 3ull * b.n_verts);
    CHECK(b.idx.size() == 3ull * b.n_tris);
    for (uint32_t i : b.idx) CHECK(i < b.n_verts);
    uint32_t running = 0;
    for (const render::FaceRange& f : b.faces) {
        CHECK(f.first_tri == running);
        running += f.tri_count;
    }
    CHECK(running == b.n_tris);
}

void bbox(const render::BodyMesh& b, double lo[3], double hi[3]) {
    for (int k = 0; k < 3; ++k) {
        lo[k] = std::numeric_limits<double>::max();
        hi[k] = -std::numeric_limits<double>::max();
    }
    for (uint32_t v = 0; v < b.n_verts; ++v) {
        for (int k = 0; k < 3; ++k) {
            double c = b.pos[3ull * v + k];
            if (c < lo[k]) lo[k] = c;
            if (c > hi[k]) hi[k] = c;
        }
    }
}

int count_surf(const render::BodyMesh& b, uint8_t surf_type) {
    int n = 0;
    for (const render::FaceRange& f : b.faces)
        if (f.surf_type == surf_type) ++n;
    return n;
}

// Genuine free-edge count on a raw kernel shape (S1/S2), by the same oriented-skin-use rule
// the dress-op post-check applies (geom::edge_boundary_uses): a seam has two uses on one face,
// a boolean imprint INTERNAL to its face has none, a DEGENERATE edge (apex/pole) is ignored.
// This verifies the actual invariant (a committed dress body is watertight) directly on
// r.shapes, not via tessellation.
int genuine_free_edges(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return -1;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    const auto uses = ::geom::edge_boundary_uses(shape, edges);
    int free_n = 0;
    for (int ei = 1; ei <= edges.Extent(); ++ei)
        if (!BRep_Tool::Degenerated(TopoDS::Edge(edges(ei))) && uses[ei].is_free()) ++free_n;
    return free_n;
}

// Parse a CompileResult's AICM blob through the host loader (the contract oracle).
render::DocMesh parse(const CompileResult& r) {
    render::DocMesh doc;
    std::string err;
    bool ok = render::parseAicm(r.aicm.data(), r.aicm.size(), doc, err);
    REQUIRE_MESSAGE(ok, "host loader rejected AICM: " << err);
    return doc;
}

// Locate a feature's compile status by id (the regression tests below assert on the
// error / warning text of a specific feature). Returns nullptr when absent.
const chudware::doc::FeatureStatus* status_of(const CompileResult& r, const char* id) {
    for (const auto& s : r.statuses)
        if (s.id == id) return &s;
    return nullptr;
}

// A feature_status row's `error` is JSON null when the feature is ok (ops_response sets
// {"error": null} on success), so a bare .value("error","") would throw type_error.302.
// Read it null-safely for the failure-message text in the doc_apply_ops-driven tests.
std::string status_err(const json& row) {
    auto it = row.find("error");
    if (it == row.end() || it->is_null()) return std::string();
    return it->is_string() ? it->get<std::string>() : it->dump();
}

// CompileResult::volume is computed from the display triangulation when available.
// Analytic volume assertions must use the surviving B-rep instead.
double exact_shape_volume(const TopoDS_Shape& shape) {
    GProp_GProps props;
    BRepGProp::VolumeProperties(shape, props);
    return props.Mass();
}

// EXACT (kernel, not tessellated) bbox of a compiled body. The `axis` cases below assert
// analytic extents — a cylinder's inscribed triangle facets would blur the radial ones by
// the chordal deflection, so read the geometry directly and zero the Bnd_Box gap.
void shape_bbox(const TopoDS_Shape& s, double lo[3], double hi[3]) {
    REQUIRE_FALSE(s.IsNull());
    Bnd_Box bb;
    BRepBndLib::Add(s, bb, /*useTriangulation=*/Standard_False);
    REQUIRE_FALSE(bb.IsVoid());
    bb.SetGap(0.0);
    bb.Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
}

// Absolute-tolerance coordinate compare. doctest::Approx's epsilon is RELATIVE, which
// degenerates to an exact-equality test whenever the expected value is 0 (and half the
// axis-case coordinates are 0).
bool near_abs(double a, double b, double tol) { return std::abs(a - b) < tol; }

}  // namespace document_test

using namespace document_test;

// 1. SINGLE-FEATURE PART: sketch(rect 30x20 on top) -> extrude depth 25. The doc
//    must compile clean to one solid: a 30 x 20 x 25 box, 6 planar faces.
TEST_CASE("single-feature part: sketch -> extrude -> exact box") {
    const double W = 30.0, H = 20.0, D = 25.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    CHECK(r.statuses.size() == 2);
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("single: body_count=" << r.body_count << " faces=" << b.faces.size()
            << " planar=" << count_surf(b, 0)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(b.faces.size() == 6);
    for (const render::FaceRange& f : b.faces) CHECK(f.surf_type == 0);  // all planar
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

TEST_CASE("solid feature modes preserve independent bodies and merge only contacted bodies") {
    auto box = [](const char* id, double x, const char* mode) {
        return json{{"id", id}, {"type", "box"}, {"length", 10.0}, {"width", 10.0},
                    {"height", 10.0}, {"at", {x, 0.0, 0.0}}, {"mode", mode}};
    };
    auto volume = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    };
    for (double x : {5.0, 10.0, 10.05}) {
        for (bool merge : {false, true}) {
            json third = box("third", x, merge ? "new" : "add");
            third["merge"] = merge;
            json doc{{"features", json::array({
                box("first", 0, "new"), box("second", -10, "new"), third})}};
            CompileResult r = compile_document(doc, json::object());
            REQUIRE(r.ok);
            REQUIRE(r.body_count == 3);
            for (const auto& shape : r.shapes)
                CHECK(volume(shape) == doctest::Approx(1000));
        }
    }
    // The last body is remote: add must find the earlier touched body, not consume
    // the unrelated current body. A bridge must merge BOTH contacted bodies.
    for (double second_x : {30.0, 15.0}) {
        json doc{{"features", json::array({
            box("first", 0, "new"), box("second", second_x, "new"),
            box("third", 7.5, "add")})}};
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == (second_x == 30 ? 2 : 1));
        double total = 0;
        for (const auto& shape : r.shapes) total += volume(shape);
        CHECK(total == doctest::Approx(second_x == 30 ? 2750 : 2500));
    }
    // A real positive clearance is not contact, even with overlapping AABBs.
    json doc{{"features", json::array({
        json{{"id", "pin"}, {"type", "cylinder"}, {"radius", 6.0}, {"height", 127.0},
             {"mode", "new"}},
        json{{"id", "ball"}, {"type", "sphere"}, {"radius", 1.0},
             {"at", {7.05 / std::sqrt(2.0), 7.05 / std::sqrt(2.0), 0.0}}, {"mode", "add"}}})}};
    CompileResult gap = compile_document(doc, json::object());
    REQUIRE(gap.ok);
    CHECK(gap.body_count == 2);
    doc["features"] = json::array({box("first", 0, "new"),
                                   box("bad", 5, "neww")});
    CompileResult invalid = compile_document(doc, json::object());
    REQUIRE(invalid.statuses.size() == 2);
    CHECK_FALSE(invalid.statuses[1].ok);
    CHECK(invalid.statuses[1].error.find("neww") != std::string::npos);
    REQUIRE(invalid.body_count == 1);
    CHECK(volume(invalid.shapes.front()) == doctest::Approx(1000));
}

TEST_CASE("sheet bends stay with their base flange across rebuilds and saved checkpoints") {
    using namespace chudware::doc;
    const auto outline = rect_entities(-30, -20, 60, 40);
    const json rim = {{"of", "edge"}, {"surf", "line"}, {"near", {0, 20, 1}}, {"count", 1}};
    json doc = {{"features", json::array({
        sketch_feature("outline", "top", outline),
        {{"id", "first"}, {"type", "sm_base_flange"}, {"profile", "outline"}, {"thickness", 2.0}},
        {{"id", "lip"}, {"type", "sm_edge_flange"}, {"edge", rim}, {"length", 20.0}}
    })}};
    auto& features = doc["features"];
    const json env = json::object();
    const json flat = {{"id", "blank"}, {"type", "sm_flat_pattern"}};
    SUBCASE("a separate solid of the same thickness is not a sheet") {
        features.push_back({{"id", "block"}, {"type", "box"}, {"mode", "new"},
                            {"length", 60.0}, {"width", 40.0}, {"height", 2.0}, {"at", {0, 0, 50}}});
        features.push_back({{"id", "bad"}, {"type", "sm_hem"},
                            {"edge", {{"of", "edge"}, {"surf", "line"},
                                      {"near", {0, 20, 51}}, {"count", 1}}}});
        const auto r = compile_document(doc, env);
        REQUIRE(r.statuses.size() == 5);
        REQUIRE(r.statuses[3].ok);
        CHECK_FALSE(r.statuses.back().ok);
        CHECK(r.statuses.back().error.find("sheet metal") != std::string::npos);
        CHECK(r.sheet_metal_bends.size() == 1);
    }
    SUBCASE("bending a developed blank starts a new flat pattern") {
        features.push_back(flat);
        json opposite = rim;
        opposite["near"] = {0, -20, 1};
        features.push_back({{"id", "return"}, {"type", "sm_edge_flange"},
                            {"edge", opposite}, {"length", 20.0}});
        features.push_back({{"id", "again"}, {"type", "sm_flat_pattern"}});
        const auto r = compile_document(doc, env);
        REQUIRE(r.ok);
        REQUIRE(r.shapes.size() == 1);
        const double length = 40 + 2 * (20 - 4) + std::acos(-1.0) * 2.9;
        CHECK(exact_shape_volume(r.shapes.front()) == doctest::Approx(60 * 2 * length));
    }

    json second = sketch_feature("outline2", "top", outline);
    second["offset"] = 50.0;
    features.push_back(second);
    features.push_back({{"id", "second"}, {"type", "sm_base_flange"}, {"profile", "outline2"},
                        {"thickness", 2.0}, {"k_factor", 0.45}});
    SUBCASE("an unbent sheet is its own blank and does not borrow the first sheet's bends") {
        features.push_back({{"id", "hole"}, {"type", "cylinder"}, {"mode", "cut"},
                            {"body", "second"}, {"radius", 3.0}, {"height", 20.0},
                            {"at", {0, 0, 50}}});
        features.push_back(flat);
        const auto r = compile_document(doc, env);
        REQUIRE(r.statuses.size() == 7);
        INFO(r.statuses.back().error);
        REQUIRE(r.ok);
        CHECK(exact_shape_volume(r.shapes.back()) ==
              doctest::Approx((60 * 40 - std::acos(-1.0) * 9) * 2));
        CHECK(r.sheet_metal_flat.at("blank").at("bends").empty());
    }
    SUBCASE("a hole on an earlier sheet preserves its bend and thickness") {
        features[4]["thickness"] = 3.0;
        features.push_back({{"id", "hole"}, {"type", "cylinder"}, {"mode", "cut"},
                            {"body", "lip"}, {"radius", 3.0}, {"height", 6.0}, {"at", {0, 0, -1}}});
        features.push_back(flat);
        const auto r = compile_document(doc, env);
        REQUIRE(r.ok);
        REQUIRE(r.shapes.size() == 2);
        CHECK(exact_shape_volume(r.shapes[0]) == doctest::Approx(60 * 40 * 3));
        const double pi = std::acos(-1.0);
        const double area = 60 * (36 + 20 + pi * 2.9 / 2) - pi * 9;
        CHECK(exact_shape_volume(r.shapes[1]) == doctest::Approx(area * 2));
    }

    SUBCASE("a jog's second bend follows the first bend on that sheet") {
        json edge = rim;
        edge["near"] = {0, 20, 51};
        features.push_back({{"id", "step"}, {"type", "sm_jog"}, {"edge", edge}, {"offset", 12.0},
                            {"angle", 90.0}, {"length", 20.0}, {"radius", 2.0}});
        auto cache = make_compile_cache();
        const auto folded = compile_document(doc, env, cache.get());
        REQUIRE(folded.statuses.size() == features.size());
        INFO(folded.statuses.back().error);
        REQUIRE(folded.ok);
        REQUIRE(folded.shapes.size() == 2);
        auto check_bends = [](const CompileResult& r) {
            REQUIRE(r.sheet_metal_bends.size() == 3);
            CHECK(r.sheet_metal_bends[0].feature_id == "lip");
            CHECK(r.sheet_metal_bends[1].feature_id == "step");
            CHECK(r.sheet_metal_bends[2].feature_id == "step");
            CHECK(r.sheet_metal_bends[2].parent_index == 1);
        };
        check_bends(folded);
        json report;
        const auto quality = ::geom::DisplayQuality::Fine;
        const std::string blob = compile_cache_encode(*cache, doc, env, quality,
                                                       "test-engine", "test-doc", 100000000, report);
        REQUIRE_FALSE(blob.empty());
        const std::string mesh(folded.aicm.begin(), folded.aicm.end());
        auto restored = compile_cache_decode(blob, doc, env, quality, "test-engine", &mesh, report);
        REQUIRE(restored);
        const auto full = compile_cache_full_result(*restored);
        REQUIRE(full);
        check_bends(*full);

        features.push_back(flat);
        for (auto* saved : {static_cast<CompileCache*>(nullptr), cache.get(), restored.get()}) {
            const auto developed = compile_document(doc, env, saved);
            REQUIRE(developed.statuses.size() == features.size());
            INFO(developed.statuses.back().error);
            REQUIRE(developed.ok);
            if (saved) CHECK(developed.features_executed == 1);
            check_bends(developed);
            REQUIRE(developed.shapes.size() == 2);
            CHECK(exact_shape_volume(developed.shapes[0]) ==
                  doctest::Approx(exact_shape_volume(folded.shapes[0])));
            // 36 mm base, a 6 mm connector and 20 mm return, plus two quarter turns.
            const double length = 36 + 6 + 20 + std::acos(-1.0) * (2 + 0.45 * 2);
            CHECK(exact_shape_volume(developed.shapes[1]) == doctest::Approx(60 * 2 * length));
            // Both tangent lines of each of the two bends.
            CHECK(developed.sheet_metal_flat.at("blank").at("bend_lines").size() == 4);
        }
    }
}

TEST_CASE("rollback compiles the active prefix without wiping suffix checkpoints") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array();
    for (int i = 0; i < 4; ++i)
        doc["features"].push_back({{"id", "f" + std::to_string(i + 1)}, {"type", "box"},
            {"length", 10.0}, {"width", 10.0}, {"height", 10.0},
            {"at", {20.0 * i, 0.0, 0.0}}, {"mode", "new"}});
    const json env = json::object();
    auto cache = make_compile_cache();
    auto check = [](const CompileResult& r, int active) {
        REQUIRE(r.ok);
        CHECK(r.body_count == active);
        CHECK(r.volume == doctest::Approx(1000.0 * active));
        REQUIRE(r.shapes.size() == static_cast<std::size_t>(active));
        CHECK(parse(r).bodies.size() == static_cast<std::size_t>(active));
        REQUIRE(r.statuses.size() == 4);
        for (int i = 0; i < 4; ++i) {
            CHECK(r.statuses[i].ok);
            CHECK(r.statuses[i].rolled_back == (i >= active));
        }
    };
    CompileResult full = compile_document(doc, env, cache.get());
    check(full, 4);
    doc["rollback_after"] = "f2";
    CompileResult prefix = compile_document(doc, env, cache.get());
    check(prefix, 2);
    CHECK(prefix.features_executed == 0);
    check(compile_document(doc, env), 2); // no incremental cache
    CompileResult prefix_hit = compile_document(doc, env, cache.get());
    check(prefix_hit, 2); // prefix reuse; truncated compiles do not publish last_result
    CHECK(prefix_hit.features_executed == 0);

    json report;
    const auto quality = ::geom::DisplayQuality::Fine;
    // Encode while rolled back: suffix snaps are preserved in memory so the
    // complete chain can be written. The rolled-back AICM is not the full result.
    const std::string blob = compile_cache_encode(*cache, doc, env, quality,
                                                  "test-engine", "test-doc", 100000000, report);
    REQUIRE_FALSE(blob.empty());
    CHECK(report.at("checkpoints_written").get<int>() >= 2);
    CHECK_FALSE(report.at("full_result").get<bool>());
    const std::string aicm(prefix.aicm.begin(), prefix.aicm.end());
    auto restored = compile_cache_decode(blob, doc, env, quality, "test-engine", &aicm, report);
    REQUIRE(restored);
    CHECK_FALSE(report.at("full_result").get<bool>());
    check(compile_document(doc, env, restored.get()), 2);
    doc.erase("rollback_after");
    // Suffix checkpoints survived the truncated compile — roll-forward is a reuse.
    CompileResult rolled_forward = compile_document(doc, env, restored.get());
    check(rolled_forward, 4);
    CHECK(rolled_forward.features_executed == 0);
    CHECK(rolled_forward.features_reused == 4);
    // Live session cache: sketch-style truncate then roll forward stays warm.
    doc["rollback_after"] = "f1";
    check(compile_document(doc, env, cache.get()), 1);
    doc["rollback_after"] = "f3";
    check(compile_document(doc, env, cache.get()), 3);
    doc["rollback_after"] = nullptr;
    CompileResult warm = compile_document(doc, env, cache.get());
    check(warm, 4);
    CHECK(warm.features_executed == 0);
}

TEST_CASE("a display packet is reused only while every encoded body still matches") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({
        {{"id", "a"}, {"type", "box"}, {"name", "Block"},
         {"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}},
        {{"id", "p"}, {"type", "point"}, {"name", "Datum"},
         {"method", "coordinate"}, {"x", 1.0}, {"y", 2.0}, {"z", 3.0}}
    });
    auto cache = make_compile_cache();
    const auto compile = [&] { return compile_document(doc, json::object(), cache.get()); };
    const auto first = compile();
    REQUIRE(first.ok);
    REQUIRE_FALSE(first.aicm.empty());
    const auto bytes = first.aicm.vec();
    doc["features"][1]["x"] = 12.0;
    const auto datum = compile();
    REQUIRE(datum.ok);
    CHECK(datum.aicm.data() == first.aicm.data());
    doc["features"][0]["name"] = "Renamed";
    const auto renamed = compile();
    REQUIRE(renamed.ok);
    CHECK(renamed.aicm == compile_document(doc, json::object()).aicm);
    doc["features"][0]["height"] = 12.0;
    const auto changed = compile();
    REQUIRE(changed.ok);
    CHECK(changed.aicm.data() != first.aicm.data());
    CHECK(changed.aicm == compile_document(doc, json::object()).aicm);
    CHECK(first.aicm == bytes);
}

TEST_CASE("truncated compile keeps independent mode=new solids reusable") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({
        {{"id", "a"}, {"type", "box"}, {"name", "A"},
         {"length", 10.0}, {"width", 10.0}, {"height", 10.0},
         {"at", {0.0, 0.0, 0.0}}, {"mode", "new"}},
        {{"id", "b"}, {"type", "box"}, {"name", "B"},
         {"length", 10.0}, {"width", 10.0}, {"height", 10.0},
         {"at", {30.0, 0.0, 0.0}}, {"mode", "new"}},
        {{"id", "c"}, {"type", "box"}, {"name", "C"},
         {"length", 10.0}, {"width", 10.0}, {"height", 10.0},
         {"at", {60.0, 0.0, 0.0}}, {"mode", "new"}},
    });
    const json env = json::object();
    auto cache = make_compile_cache();
    CompileResult initial = compile_document(doc, env, cache.get());
    REQUIRE(initial.ok);
    REQUIRE(initial.shapes.size() == 3);

    // Simulate an interactive sketch session stopping at the first body.
    doc["rollback_after"] = "a";
    CompileResult through = compile_document(doc, env, cache.get());
    REQUIRE(through.ok);
    CHECK(through.body_count == 1);
    CHECK(through.features_executed == 0);

    // Edit the early feature, then roll the history forward. Only A re-executes;
    // independent B and C reuse their preserved checkpoints and tessellation.
    doc.erase("rollback_after");
    doc["features"][0]["height"] = 12.0;
    const auto before = compile_cache_stats();
    CompileResult after_edit = compile_document(doc, env, cache.get());
    const auto after = compile_cache_stats();
    REQUIRE(after_edit.ok);
    CHECK(after_edit.body_count == 3);
    CHECK(after_edit.features_executed == 1);
    CHECK(after_edit.features_reused == 2);
    CHECK(after["bodies_tessellated"].get<uint64_t>() -
          before["bodies_tessellated"].get<uint64_t>() == 1);
    CHECK(after["bodies_reused"].get<uint64_t>() -
          before["bodies_reused"].get<uint64_t>() == 2);
    CHECK(after_edit.shapes[1].IsSame(initial.shapes[1]));
    CHECK(after_edit.shapes[2].IsSame(initial.shapes[2]));
    const auto cold = compile_document(doc, env);
    REQUIRE(cold.ok);
    CHECK(after_edit.aicm == cold.aicm);
    CHECK(after_edit.volume == doctest::Approx(cold.volume));
}

TEST_CASE("returning to a recent parameter value restores its branch checkpoints") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({
        {{"id", "a"}, {"type", "box"}, {"name", "A"},
         {"length", 10.0}, {"width", 10.0}, {"height", 10.0}},
        {{"id", "b"}, {"type", "box"}, {"name", "B"},
         {"length", 4.0}, {"width", 4.0}, {"height", 4.0}, {"at", {0.0, 0.0, 10.0}}},
        {{"id", "c"}, {"type", "box"}, {"name", "C"},
         {"length", 2.0}, {"width", 2.0}, {"height", 2.0}, {"at", {0.0, 0.0, 14.0}}},
    });
    const json env = json::object();
    auto cache = make_compile_cache();
    const CompileResult original = compile_document(doc, env, cache.get());
    REQUIRE(original.ok);
    doc["features"][0]["height"] = 12.0;
    const CompileResult edited = compile_document(doc, env, cache.get());
    REQUIRE(edited.ok);
    CHECK(edited.features_executed == 3);

    // Back to the previous value: every state comes from the branch pool.
    doc["features"][0]["height"] = 10.0;
    const CompileResult back = compile_document(doc, env, cache.get());
    REQUIRE(back.ok);
    CHECK(back.features_executed == 0);
    CHECK(back.features_reused == 3);
    CHECK(back.volume == doctest::Approx(original.volume));
    CHECK(back.aicm == compile_document(doc, env).aicm);

    // A rolled-back preview of a new value, then Cancel back to the committed one.
    doc["features"][0]["height"] = 14.0;
    doc["rollback_after"] = "a";
    const CompileResult preview = compile_document(doc, env, cache.get());
    REQUIRE(preview.ok);
    CHECK(preview.features_executed == 1);
    doc.erase("rollback_after");
    doc["features"][0]["height"] = 10.0;
    const CompileResult cancelled = compile_document(doc, env, cache.get());
    REQUIRE(cancelled.ok);
    CHECK(cancelled.features_executed == 0);
    CHECK(cancelled.volume == doctest::Approx(original.volume));

    // The saved cache carries only the current history, never branch states.
    json report;
    const auto quality = ::geom::DisplayQuality::Fine;
    const std::string blob = compile_cache_encode(*cache, doc, env, quality, "test-engine",
                                                  "test-doc", 100000000, report);
    REQUIRE_FALSE(blob.empty());
    CHECK(report.at("checkpoints_written").get<int>() == 3);
}

TEST_CASE("bodies from before an edit give up their large flat meshes, and undo makes them again") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({{{"id", "plate"}, {"type", "box"}, {"name", "Plate"},
                                    {"length", 200.0}, {"width", 200.0}, {"height", 6.0}}});
    const auto hole = [&](int i) {
        doc["features"].push_back({{"id", "h" + std::to_string(i)}, {"type", "cylinder"},
            {"name", "H" + std::to_string(i)}, {"radius", 2.0}, {"height", 20.0}, {"mode", "cut"},
            {"at", {-85.0 + 10.0 * (i % 18), -85.0 + 10.0 * (i / 18), 0.0}}});
    };
    for (int i = 0; i < 40; ++i) hole(i);
    const auto flat_bytes = [](const std::vector<TopoDS_Shape>& bodies) {
        std::size_t bytes = 0;
        for (const TopoDS_Shape& body : bodies)
            for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next())
                bytes += ::geom::FlatMesh::bytes(TopoDS::Face(ex.Current()));
        return bytes;
    };
    const json env = json::object();
    auto cache = make_compile_cache();
    std::vector<json> documents;
    std::vector<CompileResult> built;
    for (int i = 40; i < 46; ++i) {
        hole(i);
        documents.push_back(doc);
        built.push_back(compile_document(doc, env, cache.get()));
        REQUIRE(built.back().ok);
        compile_cache_leave_meshes(*cache, built.back().shapes, 0);
    }
    const std::size_t shown = flat_bytes(built.back().shapes);
    CHECK(shown > 100000);
    for (std::size_t i = 0; i + 1 < built.size(); ++i) CHECK(flat_bytes(built[i].shapes) == 0);

    // Back through the history and forward again, and an edit from a state in the middle.
    for (const std::size_t i : {4, 2, 3, 0, 5}) {
        const CompileResult back = compile_document(documents[i], env, cache.get());
        REQUIRE(back.ok);
        CHECK(back.features_executed == 0);
        CHECK(back.aicm == built[i].aicm);
        CHECK(back.known_volumes.IsBound(back.shapes.at(0)));  // measured when it was built
        CHECK(flat_bytes(back.shapes) > 100000);
        compile_cache_leave_meshes(*cache, back.shapes, 0);
    }
    doc = documents[1];
    hole(100);
    const CompileResult branch = compile_document(doc, env, cache.get());
    REQUIRE(branch.ok);
    CHECK(branch.features_executed == 1);
    CHECK(branch.aicm == compile_document(doc, env).aicm);

    // Within the budget the last ones left stay as they are.
    compile_cache_leave_meshes(*cache, branch.shapes, 4 * shown);
    const CompileResult next = compile_document(documents[5], env, cache.get());
    compile_cache_leave_meshes(*cache, next.shapes, 4 * shown);
    CHECK(flat_bytes(branch.shapes) > 100000);
}

TEST_CASE("moving a sketch dimension label reuses every checkpoint after the sketch") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({
        {{"id", "base"}, {"type", "box"}, {"name", "Base"},
         {"length", 40.0}, {"width", 40.0}, {"height", 10.0}},
        {{"id", "holes"}, {"type", "sketch"}, {"name", "Holes"}, {"refs", {{"plane", "plane.top"}}},
         {"params", {
             {"entities", json::array({{{"id", "e1"}, {"type", "circle"},
                                        {"center", {5.0, 5.0}}, {"radius", 2.0}}})},
             {"constraints", json::array({{{"id", "c1"}, {"type", "radius"}, {"refs", {"e1"}},
                                           {"value", {{"value", 2.0}}},
                                           {"placement", {9.0, 9.0}}}})}}}},
        {{"id", "cut"}, {"type", "extrude"}, {"name", "Cut"},
         {"params", {{"depth", 5.0}, {"end", "blind"}, {"mode", "cut"}}},
         {"refs", {{"profile", json::array({{{"kind", "region"}, {"sketch", "holes"}}})}}}},
        {{"id", "top"}, {"type", "box"}, {"name", "Top"},
         {"length", 4.0}, {"width", 4.0}, {"height", 4.0}, {"at", {0.0, 0.0, 10.0}}},
    });
    const json env = json::object();
    auto cache = make_compile_cache();
    const CompileResult original = compile_document(doc, env, cache.get());
    REQUIRE(original.ok);

    json& placement = doc["features"][1]["params"]["constraints"][0]["placement"];
    placement = {30.0, -12.5};
    const CompileResult moved = compile_document(doc, env, cache.get());
    REQUIRE(moved.ok);
    CHECK(moved.features_executed == 0);
    CHECK(moved.features_reused == 4);
    CHECK(moved.volume == doctest::Approx(original.volume));

    // The radius is geometry: changing it still rebuilds the sketch and what follows.
    doc["features"][1]["params"]["constraints"][0]["value"]["value"] = 3.0;
    doc["features"][1]["params"]["entities"][0]["radius"] = 3.0;
    const CompileResult resized = compile_document(doc, env, cache.get());
    REQUIRE(resized.ok);
    CHECK(resized.features_executed == 3);
    CHECK(resized.volume < original.volume);
}

TEST_CASE("independent pipes retain feature and persisted display caches after deletion") {
    using namespace chudware::doc;
    json doc = {{"features", json::array()}};
    auto append_pipe = [&](int i) {
        const std::string path = "f" + std::to_string(4 * i + 1);
        const std::string plane = "f" + std::to_string(4 * i + 2);
        const std::string profile = "f" + std::to_string(4 * i + 3);
        const std::string sweep = "f" + std::to_string(4 * i + 4);
        const double x = 30.0 * i;
        doc["features"].push_back({{"id", path}, {"type", "sketch3d"},
            {"name", "Path" + std::to_string(i)}, {"params", {
                {"entities", json::array({json{{"id", "e1"}, {"type", "spline"},
                    {"points", json::array({json::array({x, 0, 0}), json::array({x, 0, 10}),
                                             json::array({x, 0, 20})})}}})},
                {"constraints", json::array()}}}});
        doc["features"].push_back({{"id", plane}, {"type", "plane"}, {"name", "Plane"},
            {"params", {{"method", "point_normal"}, {"origin", {x, 0, 0}},
                        {"normal", {0, 0, 1}}}}});
        doc["features"].push_back({{"id", profile}, {"type", "sketch"}, {"name", "Profile"},
            {"params", {{"entities", json::array({circle("e1", 0, 0, 1)})},
                        {"constraints", json::array()}}}, {"refs", {{"plane", plane}}}});
        doc["features"].push_back({{"id", sweep}, {"type", "sweep"}, {"name", "Pipe"},
            {"params", {{"mode", "new"}, {"merge", true}}},
            {"refs", {{"path", path},
                      {"profile", json::array({json{{"kind", "region"}, {"sketch", profile}}})}}}});
    };
    for (int i = 0; i < 3; ++i) append_pipe(i);
    const json env = json::object();
    auto cache = make_compile_cache();
    auto initial = compile_document(doc, env, cache.get());
    REQUIRE(initial.ok);
    REQUIRE(initial.shapes.size() == 3);

    // Exercise APRG as well as BODY ordinal rewriting when the last pipe moves
    // from b3 to b2. Identical records keep the cached appearance valid.
    const auto inventory = face_sid_inventory(initial.shapes.back());
    const auto face = std::find_if(inventory.begin(), inventory.end(),
        [](const auto& item) { return item.second.size() == 1; });
    REQUIRE(face != inventory.end());
    const json finish = {{"selector", face->second.front().second},
                         {"appearance", {{"color", {0.8, 0.2, 0.1}}}}};
    doc["face_appearances"]["b2"]["finish"] = finish;
    doc["face_appearances"]["b3"]["finish"] = finish;
    initial = compile_document(doc, env, cache.get());
    REQUIRE(initial.ok);
    json report;
    const auto quality = ::geom::DisplayQuality::Fine;
    const std::string blob = compile_cache_encode(*cache, doc, env, quality, "engine", "doc",
                                                  100000000, report);
    REQUIRE_FALSE(blob.empty());
    const std::string aicm(initial.aicm.begin(), initial.aicm.end());
    auto restored = compile_cache_decode(blob, doc, env, quality, "engine", &aicm, report);
    REQUIRE(restored);
    REQUIRE(report.at("full_result").get<bool>());
    const auto full = compile_cache_full_result(*restored);
    REQUIRE(full);
    // Removing the first identically named Pipe changes a warning, not the
    // geometry of later pipes. Refresh the warning without rebuilding them.
    json first_deleted = doc;
    first_deleted["features"].erase(first_deleted["features"].begin() + 3);
    auto first_cache = copy_compile_cache(*restored);
    const auto first_result = compile_document(first_deleted, env, first_cache.get());
    const auto first_cold = compile_document(first_deleted, env);
    REQUIRE(first_result.ok);
    REQUIRE(first_cold.ok);
    CHECK(first_result.features_executed == 0);
    CHECK(first_result.aicm == first_cold.aicm);
    REQUIRE(first_result.statuses.size() == first_cold.statuses.size());
    for (std::size_t i = 0; i < first_result.statuses.size(); ++i)
        CHECK(first_result.statuses[i].warning == first_cold.statuses[i].warning);

    doc["features"].erase(doc["features"].begin() + 7);  // middle sweep
    const auto before = compile_cache_stats();
    const auto incremental = compile_document(doc, env, restored.get());
    const auto after = compile_cache_stats();
    REQUIRE(incremental.ok);
    CHECK(incremental.features_executed == 0);
    CHECK(incremental.features_reused == 11);
    CHECK(after["bodies_tessellated"] == before["bodies_tessellated"]);
    CHECK(after["bodies_reused"].get<uint64_t>() - before["bodies_reused"].get<uint64_t>() == 2);
    REQUIRE(incremental.shapes.size() == 2);
    CHECK(incremental.shapes[0].IsSame(full->shapes[0]));
    CHECK(incremental.shapes[1].IsSame(full->shapes[2]));
    const auto cold = compile_document(doc, env);
    REQUIRE(cold.ok);
    CHECK(incremental.aicm == cold.aicm);
    CHECK(incremental.owner_map == cold.owner_map);
    CHECK(incremental.volume == doctest::Approx(cold.volume));

    // An actually changed path must invalidate its own sweep, while the unrelated
    // profile and preceding pipe stay cached.
    doc["features"][7]["params"]["entities"][0]["points"][2][2] = 25.0;
    const auto changed = compile_document(doc, env, restored.get());
    REQUIRE(changed.ok);
    CHECK(changed.features_executed == 2);
    const auto changed_cold = compile_document(doc, env);
    REQUIRE(changed_cold.ok);
    CHECK(changed.aicm == changed_cold.aicm);
    CHECK(changed.owner_map == changed_cold.owner_map);

    append_pipe(3);
    const auto before_add = compile_cache_stats();
    const auto added = compile_document(doc, env, restored.get());
    const auto after_add = compile_cache_stats();
    REQUIRE(added.ok);
    CHECK(added.features_executed == 4);
    CHECK(added.features_reused == 11);
    CHECK(after_add["bodies_tessellated"].get<uint64_t>() -
          before_add["bodies_tessellated"].get<uint64_t>() == 1);
    CHECK(after_add["bodies_reused"].get<uint64_t>() -
          before_add["bodies_reused"].get<uint64_t>() == 2);
    const auto added_cold = compile_document(doc, env);
    REQUIRE(added_cold.ok);
    CHECK(added.aicm == added_cold.aicm);
    CHECK(added.owner_map == added_cold.owner_map);

    const std::string blob2 = compile_cache_encode(*restored, doc, env, quality, "engine", "doc",
                                                   100000000, report);
    REQUIRE_FALSE(blob2.empty());
    const std::string aicm2(added.aicm.begin(), added.aicm.end());
    auto reopened = compile_cache_decode(blob2, doc, env, quality, "engine", &aicm2, report);
    REQUIRE(reopened);
    REQUIRE(report.at("full_result").get<bool>());
    doc["features"].erase(doc["features"].end() - 1);  // last sweep
    const auto before_tail = compile_cache_stats();
    const auto tail = compile_document(doc, env, reopened.get());
    const auto after_tail = compile_cache_stats();
    REQUIRE(tail.ok);
    CHECK(tail.features_executed == 0);
    CHECK(after_tail["bodies_tessellated"] == before_tail["bodies_tessellated"]);
    CHECK(after_tail["bodies_reused"].get<uint64_t>() -
          before_tail["bodies_reused"].get<uint64_t>() == 2);

    // Body styling and the display tier are independent cache inputs.
    doc["appearances"]["b1"] = {0.2, 0.6, 0.8};
    const auto before_style = compile_cache_stats();
    const auto styled = compile_document(doc, env, reopened.get());
    const auto after_style = compile_cache_stats();
    REQUIRE(styled.ok);
    CHECK(styled.features_executed == 0);
    CHECK(after_style["bodies_tessellated"].get<uint64_t>() -
          before_style["bodies_tessellated"].get<uint64_t>() == 1);
    CHECK(after_style["bodies_reused"].get<uint64_t>() -
          before_style["bodies_reused"].get<uint64_t>() == 1);
    const auto styled_cold = compile_document(doc, env);
    REQUIRE(styled_cold.ok);
    CHECK(styled.aicm == styled_cold.aicm);

    const auto before_draft = compile_cache_stats();
    const auto draft = compile_document(doc, env, reopened.get(), ::geom::DisplayQuality::Draft);
    const auto after_draft = compile_cache_stats();
    REQUIRE(draft.ok);
    CHECK(after_draft["bodies_tessellated"].get<uint64_t>() -
          before_draft["bodies_tessellated"].get<uint64_t>() == 2);
}

TEST_CASE("rollback ops preserve explicit order and insert at the bar") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RollbackPrefix").at("doc_id");
    auto add = [](double x, double z = 0.0) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", {x, 0.0, z}}, {"mode", "new"}}}}}};
    };
    json r = doc_apply_ops(id, -1, json::array({add(0), add(20), add(40), add(60)}), false);
    const std::string f2 = r["id_map"]["$1"], f3 = r["id_map"]["$2"],
                      f4 = r["id_map"]["$3"];
    json explicit_add = add(0, 20);
    explicit_add["before"] = f3;
    r = doc_apply_ops(id, -1, json::array({explicit_add,
        {{"op", "reorder_feature"}, {"id", f4}, {"before", f3}}}), false);
    CHECK(r.at("volume").get<double>() == doctest::Approx(5000.0));
    r = doc_apply_ops(id, -1, json::array({{{"op", "set_rollback"}, {"after", f2}}}), false);
    CHECK(r.at("volume").get<double>() == doctest::Approx(2000.0));
    CHECK(r.at("tess").at("bodies").size() == 2);
    REQUIRE(r.at("rebuild").at("feature_status").size() == 5);
    for (std::size_t i = 0; i < 5; ++i)
        CHECK(r["rebuild"]["feature_status"][i]["rolled_back"] == (i >= 2));
    r = doc_apply_ops(id, -1, json::array({add(80)}), false);
    const std::string inserted = r["id_map"]["$0"];
    CHECK(r["tree"]["rollback_after"] == inserted);
    CHECK(r["tree"]["features"][2]["id"] == inserted);
    CHECK(r.at("volume").get<double>() == doctest::Approx(3000.0));
    CHECK(r.at("tess").at("bodies").size() == 3);
    explicit_add = add(100);
    explicit_add["before"] = f3;
    r = doc_apply_ops(id, -1, json::array({explicit_add}), false);
    CHECK(r["tree"]["rollback_after"] == inserted);
    CHECK(r.at("volume").get<double>() == doctest::Approx(3000.0));
    r = doc_apply_ops(id, -1, json::array({{{"op", "delete_feature"}, {"id", inserted}}}), false);
    CHECK(r["tree"]["rollback_after"] == f2);
    CHECK(r.at("volume").get<double>() == doctest::Approx(2000.0));
    r = doc_apply_ops(id, -1, json::array({{{"op", "set_rollback"}, {"after", nullptr}}}), false);
    CHECK(r.at("volume").get<double>() == doctest::Approx(6000.0));
    CHECK(r.at("tess").at("bodies").size() == 6);
    for (const json& st : r["rebuild"]["feature_status"])
        CHECK_FALSE(st["rolled_back"].get<bool>());
    const std::string last = r["tree"]["features"].back()["id"];
    r = doc_apply_ops(id, -1, json::array({{{"op", "set_rollback"}, {"after", last}}}), false);
    r = doc_apply_ops(id, -1, json::array({add(120)}), false);
    CHECK(r["tree"]["rollback_after"] == r["id_map"]["$0"]);
    CHECK(r.at("volume").get<double>() == doctest::Approx(7000.0));
    CHECK(doc_close(id));
}

TEST_CASE("rebuild reports a moved reference on the affected feature") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RebindReport").at("doc_id");
    const json edge{{"kind", "edge"}, {"centroid", {40, 15, 20}},
                    {"surf", "line"}, {"axis", {0, 1, 0}}};
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"},
            {"params", {{"radius", 1}}}, {"refs", {{"edges", json::array({edge})}}}}}}
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const std::string stock = built["id_map"]["$0"], fillet = built["id_map"]["$1"];
    const json edited = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", stock}, {"params", {{"height", 21}}}}
    }), false);
    REQUIRE(edited.at("rebuild").at("ok").get<bool>());
    const auto& statuses = edited.at("rebuild").at("feature_status");
    const auto status = std::find_if(statuses.begin(), statuses.end(), [&](const json& row) {
        return row.value("id", std::string()) == fillet;
    });
    REQUIRE(status != statuses.end());
    REQUIRE(status->at("warning").is_string());
    const auto& records = status->at("data").at("reference_rebinds");
    REQUIRE(records.size() == 1);
    CHECK(records[0].at("feature") == fillet);
    CHECK(records[0].at("kind") == "edge");
    CHECK(records[0].at("moved_distance_mm").get<double>() == doctest::Approx(1.0));
    CHECK(records[0].at("best_score").is_number());
    CHECK(doc_close(id));
}

TEST_CASE("a fillet's input body is the state before it, from a checkpoint or a rollback compile") {
    using namespace chudware::doc;
    json doc;
    doc["features"] = json::array({
        {{"id", "f1"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0},
         {"centered", false}, {"at", {0.0, 0.0, 0.0}}, {"mode", "new"}},
        {{"id", "f2"}, {"type", "fillet"}, {"radius", 2.0},
         {"edges", {{"of", "edge"}, {"parallel", "z"}}}},
        {{"id", "f3"}, {"type", "box"}, {"length", 5.0}, {"width", 5.0}, {"height", 5.0},
         {"centered", false}, {"at", {100.0, 0.0, 0.0}}, {"mode", "new"}},
    });
    auto edge_count = [](const TopoDS_Shape& shape) {
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(shape, TopAbs_EDGE, edges);
        return edges.Extent();
    };
    auto volume = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    };
    const json env = json::object();
    const auto quality = ::geom::DisplayQuality::Fine;
    auto cache = make_compile_cache();
    const CompileResult full = compile_document(doc, env, cache.get());
    REQUIRE(full.ok);
    REQUIRE(full.shapes.size() == 2);
    CHECK(edge_count(full.shapes.front()) > 12);  // the displayed result already rounded them away

    const FeatureInput warm = compile_feature_input(doc, env, cache.get(), quality, "f2");
    REQUIRE_FALSE(warm.body.IsNull());
    CHECK(warm.from_checkpoint);
    CHECK(warm.body_id == "f1");
    CHECK(edge_count(warm.body) == 12);  // the plain box, before the fillet and without f3
    CHECK(volume(warm.body) == doctest::Approx(24000.0));

    const FeatureInput cold = compile_feature_input(doc, env, nullptr, quality, "f2");
    REQUIRE_FALSE(cold.body.IsNull());
    CHECK_FALSE(cold.from_checkpoint);
    CHECK(cold.body_id == "f1");
    CHECK(edge_count(cold.body) == 12);
    CHECK(volume(cold.body) == doctest::Approx(24000.0));

    // An upstream edit no longer matches the checkpoints: the rollback compile sees the new box.
    json taller = doc;
    taller["features"][0]["height"] = 25.0;
    const FeatureInput moved = compile_feature_input(taller, env, cache.get(), quality, "f2");
    REQUIRE_FALSE(moved.body.IsNull());
    CHECK_FALSE(moved.from_checkpoint);
    CHECK(volume(moved.body) == doctest::Approx(30000.0));

    // None of that touched the caller's cache: the unchanged document still hits it whole.
    CHECK(compile_document(doc, env, cache.get()).features_executed == 0);

    CHECK(compile_feature_input(doc, env, cache.get(), quality, "f1").body.IsNull());
    CHECK_FALSE(compile_feature_input(doc, env, cache.get(), quality, "f1").error.empty());
    CHECK(compile_feature_input(doc, env, cache.get(), quality, "nope").body.IsNull());
}

TEST_CASE("doc_feature_edges names a blend's edges on its input body and they re-apply") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "BlendEdgeRefs").at("doc_id");
    // Two query elements: one names the (0,0) corner edge, the other the two nearest to (40,30).
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"params", {{"radius", 2}}},
            {"refs", {{"edges", json::array({
                {{"of", "edge"}, {"parallel", "z"}, {"near", {0, 0, 10}}, {"count", 1}},
                {{"of", "edge"}, {"parallel", "z"}, {"near", {40, 30, 10}}, {"count", 2}}
            })}}}}}}
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const std::string stock = built["id_map"]["$0"], fillet = built["id_map"]["$1"];

    const json out = doc_feature_edges(id, fillet, built.at("revision").get<long>());
    CHECK(out.at("feature") == fillet);
    CHECK(out.at("body") == stock);
    REQUIRE(out.at("refs").size() == 2);
    CHECK(out["refs"][0].at("edges").size() == 1);
    CHECK(out["refs"][1].at("edges").size() == 2);
    CHECK(out["refs"][0].at("error").is_null());
    json picks = json::array();
    for (const json& row : out.at("refs")) {
        for (const json& edge : row.at("edges")) {
            const json& selector = edge.at("selector");
            CHECK(selector.at("kind") == "edge");
            CHECK(selector.at("surf") == "line");
            CHECK(std::abs(selector.at("axis")[2].get<double>()) == doctest::Approx(1.0));
            CHECK(selector.at("area_or_len").get<double>() == doctest::Approx(20.0));
            REQUIRE(edge.at("points").size() == 2);
            CHECK_FALSE(edge.at("closed").get<bool>());
            const double z0 = edge["points"][0][2].get<double>(), z1 = edge["points"][1][2].get<double>();
            CHECK(std::min(z0, z1) == doctest::Approx(0.0));
            CHECK(std::max(z0, z1) == doctest::Approx(20.0));
            picks.push_back(selector);
        }
    }
    REQUIRE(picks.size() == 3);

    // The displayed result has no edge left at the (0,0) corner; the RPC found it on the input.
    const json shown = doc_query(id, {{"of", "edge"}, {"parallel", "z"}, {"near", {0, 0, 10}},
                                      {"count", 1}});
    const json& shown_at = shown.at("matches")[0].at("centroid");
    CHECK(std::hypot(shown_at[0].get<double>(), shown_at[1].get<double>()) > 0.5);
    const json& found_at = out["refs"][0]["edges"][0]["selector"]["centroid"];
    CHECK(std::hypot(found_at[0].get<double>(), found_at[1].get<double>()) < 1e-6);

    // Writing the selection back as these canonical picks (what the PM does once an edge is taken
    // out of a multi-edge query) rounds the same three edges; dropping one leaves two.
    auto blend_report = [&](const json& response) {
        for (const json& row : response.at("rebuild").at("feature_status"))
            if (row.value("id", std::string()) == fillet) return row.at("data").at("fillet");
        return json();
    };
    const json same = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fillet}, {"refs", {{"edges", picks}}}}}), false);
    REQUIRE(same.at("rebuild").at("ok").get<bool>());
    CHECK(blend_report(same).at("selected_edges") == 3);
    CHECK(blend_report(same).at("covered_edges") == 3);
    json fewer = picks;
    fewer.erase(fewer.begin());
    const json trimmed = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fillet}, {"refs", {{"edges", fewer}}}}}), false);
    REQUIRE(trimmed.at("rebuild").at("ok").get<bool>());
    CHECK(blend_report(trimmed).at("selected_edges") == 2);

    // Canonical picks stored on the feature resolve to their own edges too, and the slot may
    // hold one bare query (how a lone query is stored) instead of a list.
    const json stored = doc_feature_edges(id, fillet, -1);
    REQUIRE(stored.at("refs").size() == 2);
    CHECK(stored["refs"][0]["edges"].size() == 1);
    CHECK(stored["refs"][1]["edges"].size() == 1);
    const json bare = {{"of", "edge"}, {"parallel", "z"}, {"near", {0, 0, 10}}, {"count", 1}};
    const json single = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fillet}, {"refs", {{"edges", bare}}}}}), false);
    REQUIRE(single.at("rebuild").at("ok").get<bool>());
    const json one = doc_feature_edges(id, fillet, -1);
    REQUIRE(one.at("refs").size() == 1);
    CHECK(one["refs"][0]["edges"].size() == 1);

    CHECK_THROWS(doc_feature_edges(id, fillet, 123456));  // stale revision
    CHECK_THROWS(doc_feature_edges(id, stock, -1));       // a box selects no edges
    CHECK_THROWS(doc_feature_edges(id, "f999", -1));
    CHECK(doc_close(id));
}

TEST_CASE("doc_feature_edges says where a blend's size handle sits and which way it pulls") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "BlendHandleFrame").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
        // The +X/+Z edge along Y, and the vertical corner edge at the origin.
        {{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"params", {{"length", 2}}},
            {"refs", {{"edges", json::array({
                {{"of", "edge"}, {"parallel", "y"}, {"near", {40, 15, 20}}, {"count", 1}},
                {{"of", "edge"}, {"parallel", "z"}, {"near", {0, 0, 10}}, {"count", 1}}
            })}}}}}}
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const std::string chamfer = built["id_map"]["$1"];

    const json out = doc_feature_edges(id, chamfer, -1);
    REQUIRE(out.at("refs").size() == 2);
    const double h = std::sqrt(0.5);
    auto is_at = [](const json& v, double x, double y, double z) {
        return v.size() == 3 && std::abs(v[0].get<double>() - x) < 1e-9 &&
               std::abs(v[1].get<double>() - y) < 1e-9 && std::abs(v[2].get<double>() - z) < 1e-9;
    };
    // Each edge names its midpoint and the inward bisector of its two faces (box outward
    // normals +X,+Z): the direction the chamfer face moves as the distance grows.
    const json& top = out["refs"][0]["edges"][0];
    CHECK(is_at(top.at("mid"), 40, 15, 20));
    CHECK(is_at(top.at("grow"), -h, 0, -h));
    const json& corner = out["refs"][1]["edges"][0];
    CHECK(is_at(corner.at("mid"), 0, 0, 10));
    CHECK(is_at(corner.at("grow"), h, h, 0));
    CHECK(doc_close(id));
}

TEST_CASE("a dry run reports like the edit does and meshes nothing") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DryRunReport").at("doc_id");
    REQUIRE(doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
    }), false).at("rebuild").at("ok").get<bool>());
    for (const double radius : {2.0, 60.0}) {  // one that builds and one that cannot
        const json ops = json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Top edge"},
                {"params", {{"radius", radius}, {"exact", true}}},
                {"refs", {{"edges", json::array({{{"kind", "edge"}, {"centroid", {40, 15, 20}},
                                                  {"surf", "line"}, {"axis", {0, 1, 0}}}})}}}}}}});
        const auto meshed = compile_cache_stats().at("bodies_tessellated");
        json dry = doc_dry_run_ops(id, ops);
        CHECK(compile_cache_stats().at("bodies_tessellated") == meshed);
        CHECK(dry.at("ok") == (radius < 10));
        json real = doc_apply_ops(id, -1, ops, false);
        json reports[] = {dry.at("rebuild").at("feature_status"), real.at("rebuild").at("feature_status")};
        for (json& report : reports)
            for (json& row : report) {
                row.erase("ms");
                if (row.at("data").is_object() && row["data"].contains("fillet")) row["data"]["fillet"].erase("ms");
            }
        CHECK(reports[0] == reports[1]);
        if (radius < 10) {
            CHECK(compile_cache_stats().at("bodies_tessellated") != meshed);
            doc_undo(id);
        }
    }
    CHECK(doc_close(id));
}

TEST_CASE("dry runs in one call answer like one call each") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DryRunBatches").at("doc_id");
    REQUIRE(doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20}}}}}},
    }), false).at("rebuild").at("ok").get<bool>());
    const json before = doc_tree(id);
    json batches = json::array();
    for (const double radius : {2.0, 60.0, 3.0})  // the middle one cannot build
        batches.push_back(json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Corner"},
                {"params", {{"radius", radius}, {"exact", true}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}, {"count", 1}}}}}}}}}));
    batches.push_back(json::array({{{"op", "no_such_op"}}}));
    const auto untimed = [](json dry) {
        if (!dry.contains("rebuild")) return dry;
        dry["rebuild"]["doc_status"].erase("phase_ms");
        for (json& row : dry["rebuild"]["feature_status"]) {
            row.erase("ms");
            if (row["data"].is_object() && row["data"].contains("fillet")) row["data"]["fillet"].erase("ms");
        }
        return dry;
    };
    const json together = doc_dry_run_batches(id, batches, 60'000);
    REQUIRE(together.at("results").size() == batches.size());
    for (std::size_t i = 0; i < batches.size(); ++i) {
        INFO(i);
        const json alone = doc_dry_run_ops(id, batches[i], 60'000);
        CHECK(untimed(together["results"][i]) == untimed(alone));
    }
    CHECK(doc_dry_run_batches(id, json::array(), 1000).at("results").empty());
    CHECK_THROWS_AS(doc_dry_run_batches(id, batches, 0), OpError);
    CHECK(doc_tree(id) == before);
    CHECK(doc_close(id));
}

TEST_CASE("a rib between two supports is refused as ambiguous") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "AmbiguousRib").at("doc_id");
    // A frame open along Y: a line across the middle can grow up or down.
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 40}, {"width", 20}, {"height", 40}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Opening"},
            {"params", {{"length", 20}, {"width", 30}, {"height", 20}, {"mode", "cut"}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Line"},
            {"refs", {{"plane", "plane.front"}}},
            {"params", {{"entities", json::array({{{"id", "e1"}, {"type", "line"},
                {"p1", {-10, 0}}, {"p2", {10, 0}}}})}}}}}},
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const json rib = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "rib"}, {"name", "Web"},
            {"params", {{"thickness", 2}}}, {"refs", {{"profile", built["id_map"]["$2"]}}}}}}}), false);
    REQUIRE(rib.contains("rejected_tree"));
    CHECK(rib["rebuild"]["feature_status"].back()["error"] ==
          "rib: support is ambiguous in the two drop directions");
    CHECK(doc_close(id));
}

TEST_CASE("feature edits retain a successful prefix when old downstream history fails") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "AutoRollback").at("doc_id");
    auto edge = [](double x) {
        return json{{"kind", "edge"}, {"centroid", {x, 15, 20}},
                    {"surf", "line"}, {"axis", {0, 1, 0}}};
    };
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Top edge"},
            {"params", {{"radius", 2}}}, {"refs", {{"edges", json::array({edge(40)})}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "Later datum"},
            {"params", {{"method", "point_normal"}, {"origin", {0, 0, 5}},
                        {"normal", {0, 0, 1}}}}}}},
    }), false);
    INFO(built.dump());
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const std::string stock = built["id_map"]["$0"], fillet = built["id_map"]["$1"],
                      datum = built["id_map"]["$2"];
    const json original = built.at("tree");
    const long revision = built.at("revision").get<long>();
    const json move = {{"op", "edit_feature"}, {"id", stock}, {"params", {{"at", {1000, 0, 0}}}}};
    const json preview = doc_dry_run_ops(id, json::array({move}));
    REQUIRE(preview.at("ok").get<bool>());
    REQUIRE(preview.contains("auto_rollback"));
    CHECK(preview["auto_rollback"]["after"] == stock);
    CHECK(doc_tree(id).at("tree") == original);

    // A failed own edit or an added feature past the failure rejects the entire batch.
    const json own_failure = doc_apply_ops(id, revision, json::array({
        {{"op", "edit_feature"}, {"id", fillet},
         {"refs", {{"edges", json::array({edge(9000)})}}}},
    }), false);
    REQUIRE(own_failure.contains("rejected_tree"));
    CHECK(own_failure.at("revision") == revision);
    CHECK(own_failure.at("tree") == original);
    const json mixed = doc_apply_ops(id, revision, json::array({move,
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 5}, {"width", 5}, {"height", 5},
                        {"mode", "new"}, {"at", {1100, 0, 0}}}}}}},
    }), false);
    REQUIRE(mixed.contains("rejected_tree"));
    CHECK(mixed.at("revision") == revision);
    CHECK(mixed.at("tree") == original);

    const json edited = doc_apply_ops(id, revision, json::array({move}), false);
    INFO(edited.dump());
    REQUIRE_FALSE(edited.contains("rejected_tree"));
    REQUIRE(edited.contains("auto_rollback"));
    CHECK(edited.at("revision") == revision + 1);
    CHECK(edited["auto_rollback"]["after"] == stock);
    CHECK(edited["auto_rollback"]["hidden_features"] == json::array({fillet, datum}));
    CHECK(edited["auto_rollback"]["broken"][0]["id"] == fillet);
    CHECK(edited["auto_rollback"]["broken"][0]["type"] == "fillet");
    CHECK_FALSE(edited["auto_rollback"]["broken"][0]["error"].get<std::string>().empty());
    CHECK(edited["tree"]["rollback_after"] == stock);
    CHECK(edited["tree"]["features"][1] == original["features"][1]);
    CHECK(edited["tree"]["features"][2] == original["features"][2]);
    CHECK(edited["rebuild"]["feature_status"][1]["rolled_back"] == true);
    const json undone = doc_undo(id);
    CHECK(undone["tree"] == original);
    const json redone = doc_redo(id);
    CHECK(redone["tree"] == edited["tree"]);

    const json retry = doc_apply_ops(id, -1, json::array({
        {{"op", "set_rollback"}, {"after", nullptr}},
    }), false);
    REQUIRE(retry.contains("auto_rollback"));
    CHECK(retry["auto_rollback"]["after"] == stock);
    const json repaired = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fillet},
         {"refs", {{"edges", json::array({edge(1040)})}}}},
    }), false);
    REQUIRE_FALSE(repaired.contains("rejected_tree"));
    const json restored = doc_apply_ops(id, -1, json::array({
        {{"op", "set_rollback"}, {"after", nullptr}},
    }), false);
    INFO(restored.dump());
    REQUIRE_FALSE(restored.contains("rejected_tree"));
    CHECK_FALSE(restored.contains("auto_rollback"));
    CHECK(restored["rebuild"]["ok"] == true);
    CHECK_FALSE(restored["tree"].contains("rollback_after"));
    for (const json& status : restored["rebuild"]["feature_status"])
        CHECK_FALSE(status["rolled_back"].get<bool>());
    CHECK(doc_close(id));
}

TEST_CASE("partial repairs retain already-broken history without introducing failures") {
    using namespace chudware::doc;
    const auto edge = [](double x) {
        return json{{"kind", "edge"}, {"centroid", {x, 15, 20}},
                    {"surf", "line"}, {"axis", {0, 1, 0}}};
    };
    const std::string seed = doc_new("part", "PartialRepairSeed").at("doc_id");
    const json built = doc_apply_ops(seed, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "First"},
            {"params", {{"radius", 1}}}, {"refs", {{"edges", json::array({edge(40)})}}}}}}
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const std::string stock = built["id_map"]["$0"], first = built["id_map"]["$1"];
    json damaged = built.at("tree");
    damaged["features"][1]["refs"]["edges"] = json::array({edge(5000)});
    json later = damaged["features"][1];
    later["id"] = "f50";
    later["name"] = "Second";
    damaged["features"].push_back(later);
    later["id"] = "f51";
    later["name"] = "Third";
    damaged["features"].push_back(later);
    const std::string id = doc_open_embedded(damaged).at("doc_id");
    const json initial = doc_activate(id);
    REQUIRE_FALSE(initial["rebuild"]["ok"].get<bool>());
    for (std::size_t i = 1; i < 4; ++i)
        REQUIRE_FALSE(initial["rebuild"]["feature_status"][i]["ok"].get<bool>());
    auto repair = [&](const std::string& fid, double x) {
        return json{{"op", "edit_feature"}, {"id", fid},
                    {"refs", {{"edges", json::array({edge(x)})}}}};
    };

    SUBCASE("repair the first and then advance across another repair") {
        const json fixed = doc_apply_ops(id, -1, json::array({repair(first, 40)}), false);
        INFO(fixed.dump());
        REQUIRE(fixed.contains("auto_rollback"));
        CHECK(fixed["auto_rollback"]["after"] == first);
        CHECK(fixed["auto_rollback"]["hidden_features"] == json::array({"f50", "f51"}));
        CHECK(fixed["tree"]["features"][2] == initial["tree"]["features"][2]);
        const json next = doc_apply_ops(id, -1, json::array({
            repair("f50", 0), {{"op", "set_rollback"}, {"after", nullptr}},
        }), false);
        INFO(next.dump());
        REQUIRE(next.contains("auto_rollback"));
        CHECK(next["auto_rollback"]["after"] == "f50");
        CHECK(next["auto_rollback"]["hidden_features"] == json::array({"f51"}));
        CHECK(next["auto_rollback"]["broken"][0]["id"] == "f51");
        CHECK(next["tree"]["features"][3] == initial["tree"]["features"][3]);
    }
    SUBCASE("repair a later independent failure while an earlier one remains") {
        const json fixed = doc_apply_ops(id, -1, json::array({repair("f50", 0)}), false);
        INFO(fixed.dump());
        REQUIRE(fixed.contains("auto_rollback"));
        CHECK(fixed["auto_rollback"]["after"] == stock);
        CHECK(fixed["auto_rollback"]["broken"][0]["id"] == first);
        CHECK(fixed["auto_rollback"]["hidden_features"] == json::array({first, "f50", "f51"}));
        CHECK(fixed["tree"]["features"][2]["refs"]["edges"] == json::array({edge(0)}));
        CHECK(fixed["tree"]["features"][1] == initial["tree"]["features"][1]);
    }
    SUBCASE("partial repairs keep a bar before a broken first feature") {
        json with_bad_head = damaged;
        json head = later;
        head["id"] = "f60";
        head["name"] = "Broken first";
        with_bad_head["features"].insert(with_bad_head["features"].begin(), head);
        const std::string other = doc_open_embedded(with_bad_head).at("doc_id");
        const json before = doc_activate(other);
        REQUIRE_FALSE(before["rebuild"]["feature_status"][0]["ok"].get<bool>());
        const json fixed = doc_apply_ops(other, -1, json::array({repair("f50", 0)}), false);
        INFO(fixed.dump());
        REQUIRE(fixed.contains("auto_rollback"));
        CHECK(fixed["auto_rollback"]["after"] == "start");
        CHECK(fixed["auto_rollback"]["broken"][0]["id"] == "f60");
        CHECK(fixed["auto_rollback"]["hidden_features"] == json::array({"f60", stock, first, "f50", "f51"}));
        CHECK(fixed["tree"]["features"][3]["refs"]["edges"] == json::array({edge(0)}));
        const json next = doc_apply_ops(other, -1, json::array({
            repair("f51", 40), {{"op", "set_rollback"}, {"after", nullptr}},
        }), false);
        INFO(next.dump());
        REQUIRE(next.contains("auto_rollback"));
        CHECK(next["auto_rollback"]["after"] == "start");
        CHECK(next["tree"]["features"][4]["refs"]["edges"] == json::array({edge(40)}));
        const json retried = doc_apply_ops(other, -1, json::array({
            {{"op", "set_rollback"}, {"after", nullptr}},
        }), false);
        REQUIRE(retried.contains("auto_rollback"));
        CHECK(retried["auto_rollback"]["after"] == "start");
        CHECK(doc_close(other));
    }
    SUBCASE("a partial repair introducing a new failure is rejected") {
        json with_good_tail = damaged;
        json good = later;
        good["id"] = "f52";
        good["name"] = "Previously good";
        good["refs"]["edges"] = json::array({edge(40)});
        with_good_tail["features"].push_back(good);
        const std::string other = doc_open_embedded(with_good_tail).at("doc_id");
        const json before = doc_activate(other);
        REQUIRE(before["rebuild"]["feature_status"][4]["ok"].get<bool>());
        const json rejected = doc_apply_ops(other, -1, json::array({
            {{"op", "edit_feature"}, {"id", stock}, {"params", {{"at", {1000, 0, 0}}}}},
            repair(first, 1040),
        }), false);
        REQUIRE(rejected.contains("rejected_tree"));
        CHECK(rejected["revision"] == before["revision"]);
        CHECK(rejected["tree"] == before["tree"]);
        CHECK(doc_close(other));
    }
    CHECK(doc_close(id));
    CHECK(doc_close(seed));
}

// Bodies that meet only along an edge are joined by a fillet on that edge: every concave
// corner around it gets rolling-ball material and the result is one solid. The volume added
// per corner is r^2 (1 - pi/4) times the swept length.
TEST_CASE("a fillet on an edge shared by two bodies joins them into one solid") {
    auto volume = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    };
    auto solids = [](const TopoDS_Shape& shape) {
        int n = 0;
        for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next()) ++n;
        return n;
    };
    const double corner = 1.0 - M_PI / 4.0;
    auto edge = [](double x, double y, double z) {
        return json{{"kind", "edge"}, {"centroid", json::array({x, y, z})}};
    };

    SUBCASE("straight shared edge, with an ordinary edge in the same fillet") {
        // Box b sits diagonally on box a: they share the edge x=5, z=5, y in [-5, 5].
        auto features = [&](double r, json edges) {
            return json{{"features", json::array({
                json{{"id", "a"}, {"type", "box"}, {"length", 10.0}, {"width", 10.0},
                     {"height", 10.0}, {"mode", "new"}},
                json{{"id", "b"}, {"type", "box"}, {"length", 10.0}, {"width", 10.0},
                     {"height", 10.0}, {"at", {10.0, 0.0, 10.0}}, {"mode", "add"}},
                json{{"id", "fl"}, {"type", "fillet"}, {"radius", r}, {"edges", edges}}})}};
        };
        CompileResult joined = compile_document(features(2.0, json::array({edge(5, 0, 5)})),
                                                json::object());
        REQUIRE_MESSAGE(joined.ok, joined.statuses.back().error);
        REQUIRE(joined.body_count == 1);
        CHECK(solids(joined.shapes.front()) == 1);
        CHECK(BRepCheck_Analyzer(joined.shapes.front()).IsValid());
        CHECK(volume(joined.shapes.front()) == doctest::Approx(2000 + 2 * 4 * corner * 10));

        // The far bottom edge of a is convex: rounding it removes one corner's worth.
        CompileResult mixed = compile_document(
            features(2.0, json::array({edge(5, 0, 5), edge(-5, 0, -5)})), json::object());
        REQUIRE_MESSAGE(mixed.ok, mixed.statuses.back().error);
        CHECK(mixed.statuses.back().data.at("fillet").at("selected_edges") == 2);
        CHECK(mixed.statuses.back().data.at("fillet").at("covered_edges") == 2);
        CHECK(mixed.statuses.back().data.at("fillet").at("adjustment") == "none");
        CHECK(solids(mixed.shapes.front()) == 1);
        CHECK(volume(mixed.shapes.front()) == doctest::Approx(2000 + 4 * corner * 10));

        // An oversized contact round is corrected while still joining the bodies.
        CompileResult wide = compile_document(features(11.0, json::array({edge(5, 0, 5)})),
                                              json::object());
        REQUIRE_MESSAGE(wide.ok, wide.statuses.back().error);
        const json& report = wide.statuses.back().data.at("fillet");
        const double applied = report.at("effective").at("radius").get<double>();
        CHECK(report.at("requested").at("radius") == 11.0);
        CHECK(report.at("adjustment") == "upper");
        CHECK(report.at("selected_edges") == 1);
        CHECK(report.at("covered_edges") == 1);
        CHECK(applied > 0.0);
        CHECK(applied < 11.0);
        REQUIRE(wide.shapes.size() == 1);
        CHECK(solids(wide.shapes.front()) == 1);
        CHECK(BRepCheck_Analyzer(wide.shapes.front()).IsValid());
        CHECK(genuine_free_edges(wide.shapes.front()) == 0);
        CHECK(volume(wide.shapes.front()) ==
              doctest::Approx(2000 + 2 * applied * applied * corner * 10).epsilon(1e-5));

        // Contact joins do not support variable laws; they must not silently
        // substitute a constant join or consume the preceding body.
        json variable = features(2.0, json::array({edge(5, 0, 5)}));
        variable["features"].back()["params"] = {{"type", "variable"}, {"radius", 2.0},
                                                  {"radius2", 1.0}};
        CompileResult unsupported = compile_document(variable, json::object());
        REQUIRE_FALSE(unsupported.statuses.back().ok);
        CHECK_FALSE(unsupported.statuses.back().error.empty());
        REQUIRE(unsupported.body_count == 1);
        CHECK(volume(unsupported.shapes.front()) == doctest::Approx(2000.0));
    }

    SUBCASE("circular shared edge: a ring sector resting on a tube rim") {
        const double Ri = 20, R = 30, Ro = 40, a0 = 200, a1 = 340;
        auto at = [](double r, double deg) {
            return json::array({r * std::cos(deg * M_PI / 180), r * std::sin(deg * M_PI / 180)});
        };
        json tube_sketch{{"id", "s1"}, {"type", "sketch"}, {"refs", {{"plane", "plane.top"}}},
                         {"params", {{"entities", json::array({
                             json{{"id", "e1"}, {"type", "circle"}, {"center", {0.0, 0.0}}, {"radius", Ri}},
                             json{{"id", "e2"}, {"type", "circle"}, {"center", {0.0, 0.0}}, {"radius", R}}})}}}};
        json ring_sketch{{"id", "s2"}, {"type", "sketch"}, {"refs", {{"plane", "plane.top"}}},
                         {"params", {{"entities", json::array({
                             json{{"id", "e3"}, {"type", "arc"}, {"center", {0.0, 0.0}}, {"radius", R},
                                  {"start", a0}, {"end", a1}, {"ccw", true}},
                             json{{"id", "e4"}, {"type", "arc"}, {"center", {0.0, 0.0}}, {"radius", Ro},
                                  {"start", a0}, {"end", a1}, {"ccw", true}},
                             json{{"id", "e5"}, {"type", "line"}, {"p1", at(R, a1)}, {"p2", at(Ro, a1)}},
                             json{{"id", "e6"}, {"type", "line"}, {"p1", at(R, a0)}, {"p2", at(Ro, a0)}}})}}}};
        const double mid = 0.5 * (a0 + a1) * M_PI / 180, half = 0.5 * (a1 - a0) * M_PI / 180;
        const double chord = R * std::sin(half) / half;  // arc centroid distance from the axis
        json doc{{"features", json::array({
            tube_sketch,
            json{{"id", "tube"}, {"type", "extrude"}, {"mode", "boss"}, {"flip", true},
                 {"depth", 30.0}, {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "s1"}}})}}}},
            ring_sketch,
            json{{"id", "ring"}, {"type", "extrude"}, {"mode", "boss"}, {"depth", 5.0},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "s2"}}})}}}},
            json{{"id", "fl"}, {"type", "fillet"}, {"radius", 3.0},
                 {"edges", json::array({edge(chord * std::cos(mid), chord * std::sin(mid), 0)})}}})}};
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        CHECK(solids(r.shapes.front()) == 1);
        CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
        const double tube = M_PI * (R * R - Ri * Ri) * 30;
        const double ring = 0.5 * (Ro * Ro - R * R) * (a1 - a0) * M_PI / 180 * 5;
        // Mirror-image corners on either side of radius R: their centroid offsets cancel.
        const double fillets = 2 * 9 * corner * R * (a1 - a0) * M_PI / 180;
        CHECK(volume(r.shapes.front()) == doctest::Approx(tube + ring + fillets));
    }
}

// 1b. REVOLVE AUTO-CLOSE: an OPEN profile — just the outer-wall line, offset from the
//     axis — is closed back to the revolve axis so it still makes a solid. Weak local
//     models routinely sketch the wall but forget the line back down the axis; without
//     the fallback that revolve yields a surface (no_geometry_built). A line at u=R from
//     v=0..H on plane.front, revolved 360 about Z, must give a solid cylinder: two bbox
//     extents = 2R, one = H, regardless of the plane's in-frame axis ordering.
TEST_CASE("revolve auto-closes an open profile to the axis -> solid of revolution") {
    const double R = 12.0, H = 30.0;
    json sk;
    sk["id"] = "prof";
    sk["type"] = "sketch";
    sk["plane"] = "front";  // a plane that CONTAINS the Z axis
    sk["entities"] = json::array({line("e1", R, 0.0, R, H)});  // open wall, no closing line
    sk["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"axis", json{{"kind", "datum"}, {"feature", "axis.z"}}},
             {"angle", 360.0}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);  // 0 here would mean the open profile was NOT closed
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    double ext[3] = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    std::sort(ext, ext + 3);
    MESSAGE("revolve auto-close: sorted bbox=" << ext[0] << "," << ext[1] << "," << ext[2]);
    CHECK(ext[0] == doctest::Approx(2 * R).epsilon(2e-2));  // diameter
    CHECK(ext[1] == doctest::Approx(2 * R).epsilon(2e-2));  // diameter
    CHECK(ext[2] == doctest::Approx(H).epsilon(1e-2));      // height
}

// 1c. EXPLICIT AXIS under an invented wrapper: a small local model gets the revolve
//     axis GEOMETRY right (axis:[0,0,1]) but wraps it as an edge selector with a bogus
//     surf instead of the datum ref. Live runs failed at VALIDATION ("refs.axis.surf:
//     not an edge curve type") and never reached compile. Both validation and compile
//     must now accept the explicit direction vector.
TEST_CASE("revolve accepts an explicit axis vector under an invented wrapper") {
    const json axis_ref = json{{"kind", "edge"}, {"surf", "datum"},
                               {"centroid", {0, 0, 0}}, {"axis", {0, 0, 1}},
                               {"owner_feature", nullptr}, {"hint_index", 0}};
    // (a) VALIDATION accepts it (canonical {params,refs} shape, as the agent emits).
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "doc1";
    canon["name"] = "AxisTest";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "sketch"}, {"name", "Prof"}, {"suppressed", false},
             {"params", {{"entities", json::array({line("e1", 12, 0, 12, 30)})},
                         {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.front"}}}},
        json{{"id", "f2"}, {"type", "revolve"}, {"name", "Rev"}, {"suppressed", false},
             {"params", {{"mode", "boss"}, {"angle", 360}}},
             {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "f1"},
                                                     {"centroid", {6, 15}}, {"hint_index", 0}}})},
                       {"axis", axis_ref}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());

    // (b) COMPILE builds the solid (normalize_feature extracts the axis; the open
    //     profile is auto-closed to it). A flat-shape feature carries axis at top level.
    json doc;
    json sk;
    sk["id"] = "prof";
    sk["type"] = "sketch";
    sk["plane"] = "front";
    sk["entities"] = json::array({line("e1", 12, 0, 12, 30)});
    sk["constraints"] = json::array();
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"angle", 360.0}, {"axis", axis_ref}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    for (const auto& s : r.statuses) CHECK(s.ok);
    // An offset axis must not be snapped back to the world origin.  The open
    // vertical profile is closed to the axis, producing radii 12 and 18 mm.
    doc["features"][1]["axis"] = json{{"axis", {0, 0, 1}}, {"point", {30, 0, 0}}};
    CompileResult offset = compile_document(doc, json::object());
    REQUIRE(offset.ok);
    REQUIRE(offset.body_count == 1);
    CHECK(offset.volume == doctest::Approx(r.volume * 2.25).epsilon(0.01));

    canon["features"][1]["refs"]["axis"] = json{{"axis", {0, 0, 1}}, {"point", {30, 0}}};
    CHECK_FALSE(chudware::doc::validate_document(canon).empty());
}

// Every spelling below names the line z = 5 along X. Revolving a 2 mm tall, 20 mm long
// rectangle that starts 1 mm above it gives a tube of radii 1 and 3.
TEST_CASE("revolve, circular_pattern and surf_revolve turn about a sketch line or an axis feature") {
    auto rect = [&](json extra) {
        json entities = json::array({line("e1", 0, 6, 20, 6), line("e2", 20, 6, 20, 8),
                                     line("e3", 20, 8, 0, 8), line("e4", 0, 8, 0, 6)});
        for (const json& e : extra) entities.push_back(e);
        return json{{"id", "f1"}, {"type", "sketch"}, {"plane", "front"},
                    {"entities", entities}, {"constraints", json::array()}};
    };
    json center = line("e9", 0, 5, 20, 5);
    center["construction"] = true;
    const json axis_sketch = json::array({json{
        {"id", "f2"}, {"type", "sketch"}, {"plane", "front"},
        {"entities", json::array({line("e1", 3, 5, 9, 5)})}, {"constraints", json::array()}}});
    // The axis where a plane through `origin` crosses plane.front.
    auto axis_datum = [](json origin, json normal) {
        return json::array({
            json{{"id", "p2"}, {"type", "plane"}, {"method", "point_normal"},
                 {"origin", origin}, {"normal", normal}},
            json{{"id", "f2"}, {"type", "axis"}, {"method", "plane_intersect"},
                 {"a", "plane.front"}, {"b", "p2"}}});
    };
    const double tube = M_PI * (9 - 1) * 20;
    auto compile = [&](json extra, const json& others, const json& axis, const char* type = "revolve") {
        json features = json::array({rect(extra)});
        for (const json& other : others) features.push_back(other);
        features.push_back(json{{"id", "f3"}, {"type", type}, {"profile", "f1"},
                                {"angle", 360.0}, {"axis", axis}});
        return compile_document(json{{"features", features}}, json::object());
    };
    const json named = {{"kind", "sketch_entity"}, {"sketch", "f1"}, {"entity", "e9"}};
    for (const char* type : {"revolve", "surf_revolve"}) {
        CAPTURE(type);
        for (const CompileResult& r : {
                 compile(json::array({center}), json(), named, type),
                 compile(json::array({center}), json(), "f1", type),       // its one construction line
                 compile(json::array(), axis_sketch, "f2", type),          // its one line
                 compile(json::array(), axis_sketch,
                         json{{"kind", "sketch_entity"}, {"sketch", "f2"}, {"entity", "e1"}}, type),
                 compile(json::array(), axis_datum({0, 0, 5}, {0, 0, 1}), "f2", type)}) {
            for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.error);
            REQUIRE(r.body_count == 1);
            if (std::string(type) == "revolve") CHECK(r.volume == doctest::Approx(tube).epsilon(0.002));
        }
    }

    // A refusal says which lines there are and how to name one.
    CompileResult r = compile(json::array(), json(), "f1");
    CHECK_FALSE(r.ok);
    CHECK(r.statuses.back().error.find("has 4 lines") != std::string::npos);
    CHECK(r.statuses.back().error.find(R"("sketch":"f1","entity":"e1")") != std::string::npos);
    r = compile(json::array(), json(), json{{"kind", "sketch_entity"}, {"sketch", "f1"}, {"entity", "e7"}});
    CHECK(r.statuses.back().error.find("'e7' is not a line of sketch f1") != std::string::npos);
    r = compile(json::array(), json(), "f8");
    CHECK(r.statuses.back().error.find(R"({"axis":[1,0,0],"point":[0,0,63]})") != std::string::npos);

    // A straight edge of the body; a curved one is refused.
    const json box = json::array({json{{"id", "f2"}, {"type", "box"}, {"length", 20}, {"width", 4},
                                       {"height", 2}, {"at", {10, 0, 4}}, {"mode", "new"}}});
    json edge = {{"of", "edge"}, {"parallel", "x"}, {"side", "top"}};
    CompileResult about_edge = compile(json::array(), box, edge);
    for (const auto& s : about_edge.statuses) CHECK_MESSAGE(s.ok, s.error);
    const json rod = json::array({json{{"id", "f2"}, {"type", "cylinder"}, {"radius", 1},
                                       {"height", 2}, {"mode", "new"}}});
    r = compile(json::array(), rod, json{{"of", "edge"}, {"side", "top"}});
    CHECK(r.statuses.back().error.find("not straight") != std::string::npos);

    // circular_pattern: four 2 mm holes 10 mm off a sketch line or datum along Z at (30, 0).
    const json line_z = json::array({json{
        {"id", "f2"}, {"type", "sketch"}, {"plane", "front"},
        {"entities", json::array({line("e1", 30, 0, 30, 9)})}, {"constraints", json::array()}}});
    for (const json& source : {line_z, axis_datum({30, 0, 0}, {1, 0, 0})}) {
        json features = json::array({json{{"id", "f1"}, {"type", "box"}, {"length", 100},
                                          {"width", 60}, {"height", 4}}});
        for (const json& other : source) features.push_back(other);
        features.push_back(json{{"id", "f3"}, {"type", "cylinder"}, {"radius", 1}, {"height", 10},
                                {"at", {40, 0, 0}}, {"mode", "cut"}});
        features.push_back(json{{"id", "f4"}, {"type", "circular_pattern"}, {"count", 4},
                                {"angle", 360}, {"axis", "f2"}, {"seed", "f3"}});
        const CompileResult p = compile_document(json{{"features", features}}, json::object());
        for (const auto& s : p.statuses) CHECK_MESSAGE(s.ok, s.error);
        CHECK(p.volume == doctest::Approx(100 * 60 * 4 - 4 * M_PI * 4).epsilon(0.0002));
    }
}

TEST_CASE("validation: a sketch line is an axis only where a feature turns about it") {
    auto errors = [](const char* type, const json& params, const json& axis) {
        json feature = {{"id", "f2"}, {"type", type}, {"name", "X"}, {"suppressed", false},
                        {"params", params}, {"refs", {{"axis", axis}}}};
        if (std::string(type) == "revolve") feature["refs"]["profile"] = json::array({"f1"});
        return chudware::doc::validate_document(json{
            {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "A"},
            {"units", json{{"system", "MMGS"}}},
            {"features", json::array({
                json{{"id", "f1"}, {"type", "sketch"}, {"name", "S"}, {"suppressed", false},
                     {"params", {{"entities", json::array({line("e1", 1, 0, 1, 9)})},
                                 {"constraints", json::array()}}},
                     {"refs", {{"plane", "plane.front"}}}}, feature})}});
    };
    const json named = {{"kind", "sketch_entity"}, {"sketch", "f1"}, {"entity", "e1"}};
    CHECK(errors("revolve", {{"mode", "boss"}, {"angle", 360}}, named).empty());
    CHECK_FALSE(errors("cylinder", {{"radius", 1}, {"height", 2}}, named).empty());
    const auto bad = errors("revolve", {{"mode", "boss"}, {"angle", 360}},
                            {{"kind", "sketch_entity"}, {"sketch", "f1"}});
    REQUIRE(bad.size() == 1);
    CHECK(bad.front().find(R"("entity":"e5")") != std::string::npos);
}

TEST_CASE("validation: which names count as ids and points of a sketch") {
    const auto errors = [](const std::string& entity, const std::string& constraint,
                           const std::string& handle) {
        json sketch = {{"id", "f1"}, {"type", "sketch"}, {"name", "S"}, {"suppressed", false},
                       {"params", {{"entities", json::array({line("e1", 1, 0, 1, 9),
                                                             line("e12", 5, 0, 5, 9)})},
                                   {"constraints", json::array({rel("c1", "fix", {"e1.p1"})})}}},
                       {"refs", {{"plane", "plane.front"}}}};
        sketch["params"]["entities"][0]["id"] = entity;
        sketch["params"]["constraints"][0]["id"] = constraint;
        sketch["params"]["constraints"][0]["refs"][0] = handle;
        std::string all;
        for (const std::string& e : chudware::doc::validate_document(json{
                 {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "A"},
                 {"units", json{{"system", "MMGS"}}}, {"features", json::array({sketch})}}))
            all += e + "\n";
        return all;
    };
    CHECK(errors("e1", "c1", "e12.p1") == "");
    CHECK(errors("e007", "c34", "e12.p2") == "");
    for (const char* id : {"", "e", "1", "c1", "E1", "e1x", "e 1", "e-1", "e1.p1", "e1\n"}) {
        CAPTURE(std::string(id));
        CHECK(errors(id, "c1", "e12.p1").find("must match e<N>") != std::string::npos);
    }
    for (const char* id : {"", "c", "e1", "c1 ", "cc1"}) {
        CAPTURE(std::string(id));
        CHECK(errors("e1", id, "e12.p1").find("must match c<N>") != std::string::npos);
    }
    for (const char* handle : {"", "e", "p1", "e12.", "e12.p1.p2", "e12.P1", "e12.middle", "e12:p1",
                               ".p1", "e12.p1 ", "f12.p1", "e12.p1x"}) {
        CAPTURE(std::string(handle));
        CHECK(errors("e1", "c1", handle).find("is not a valid handle") != std::string::npos);
    }
    // Well formed, whatever the entity then makes of them.
    for (const char* handle : {"e12", "e12.p", "e12.mid", "e12.center", "e12.start", "e12.end",
                               "e12.vertex", "e12.focus", "e12.apex", "e12.p34"}) {
        CAPTURE(std::string(handle));
        CHECK(errors("e1", "c1", handle).find("is not a valid handle") == std::string::npos);
    }
}

// Without a direction, a blind cut that finds nothing in front of its sketch goes the other way.
TEST_CASE("a blind cut turns round only when there is nothing to cut in front of it") {
    const auto box = [](const char* id, double l, double w, double h, double x, double z) {
        return json{{"id", id}, {"type", "box"}, {"length", l}, {"width", w}, {"height", h},
                    {"at", {x, 0, z}}};
    };
    // A plate from z = -5 to 5, with a roof from 15 to 20 on a post beside the sketch.
    const json plate = json::array({box("f1", 40, 40, 10, 0, 0)});
    json roofed = plate;
    roofed.push_back(box("f2", 10, 40, 10, -15, 10));
    roofed.push_back(box("f3", 40, 40, 5, 0, 17.5));
    const auto removed = [](json features, double z, double depth, double x = 5) {
        const double before =
            compile_document(json{{"features", features}}, json::object()).volume;
        features.push_back({{"id", "f8"}, {"type", "plane"}, {"method", "point_normal"},
                            {"origin", {0, 0, z}}, {"normal", {0, 0, 1}}});
        json sketch = sketch_feature("f9", "f8", rect_entities(x, 0, 10, 6));
        features.push_back(sketch);
        features.push_back({{"id", "f10"}, {"type", "extrude"}, {"mode", "cut"}, {"depth", depth},
                            {"profile", "f9"}});
        const CompileResult r = compile_document(json{{"features", features}}, json::object());
        const auto* cut = status_of(r, "f10");
        REQUIRE(cut);
        return cut->ok ? before - r.volume : -1.0;
    };
    CHECK(removed(plate, 5, 3) == doctest::Approx(60 * 3));       // on the top, away from it
    CHECK(removed(plate, 5, 100) == doctest::Approx(60 * 10));    // through
    CHECK(removed(plate, -5, 3) == doctest::Approx(60 * 3));      // on the bottom, into the plate
    CHECK(removed(plate, 7, 3) == doctest::Approx(60 * 1));       // above the plate
    CHECK(removed(plate, 4, 3) == doctest::Approx(60 * 1));       // from inside, out through the top
    CHECK(removed(plate, -2, 3) == doctest::Approx(60 * 3));      // a hollow all around
    CHECK(removed(plate, 5, 3, 18) == doctest::Approx(12 * 3));   // over the edge of the plate
    CHECK(removed(plate, 5, 3, 25) == -1.0);                      // beside it
    CHECK(removed(roofed, 5, 9) == doctest::Approx(60 * 9));      // ends below the roof
    CHECK(removed(roofed, 5, 10) == doctest::Approx(60 * 10));    // touches the roof
    CHECK(removed(roofed, 5, 12) == doctest::Approx(60 * 2));     // cuts into the roof
}

TEST_CASE("body on a boss joins that body alone and names the others it touches") {
    // Two 20 mm cubes with a 10 mm gap; the rod reaches both.
    auto build = [](json rod_extra) {
        json rod = {{"id", "f3"}, {"type", "cylinder"}, {"radius", 2}, {"height", 40},
                    {"axis", {1, 0, 0}}, {"at", {15, 0, 0}}, {"mode", "boss"}};
        rod.update(rod_extra);
        return compile_document(json{{"features", json::array({
            json{{"id", "f1"}, {"type", "box"}, {"length", 20}, {"width", 20}, {"height", 20}},
            json{{"id", "f2"}, {"type", "box"}, {"length", 20}, {"width", 20}, {"height", 20},
                 {"at", {30, 0, 0}}, {"mode", "new"}}, rod})}}, json::object());
    };
    CHECK(build(json::object()).body_count == 1);
    for (const char* body : {"f1", "f2"}) {
        const CompileResult r = build({{"body", body}});
        const auto& st = r.statuses.back();
        REQUIRE_MESSAGE(st.ok, st.error);
        CHECK(r.body_count == 2);
        const std::string other = std::string(body) == "f1" ? "f2" : "f1";
        CHECK(st.warning.find("joined body '" + std::string(body) + "' only") != std::string::npos);
        CHECK(st.warning.find("also touches '" + other + "'") != std::string::npos);
    }
    // Touching only the named body: nothing to warn about.
    CompileResult r = build({{"body", "f1"}, {"height", 10}, {"at", {10, 0, 0}}});
    CHECK(r.statuses.back().ok);
    CHECK(r.statuses.back().warning.empty());
    r = build({{"body", "f1"}, {"height", 4}, {"at", {60, 0, 0}}});
    CHECK(r.statuses.back().error.find("does not touch body 'f1'") != std::string::npos);
    r = build({{"body", "f7"}});
    CHECK(r.statuses.back().error.find("is not a live body") != std::string::npos);
    r = build({{"body", "f1"}, {"mode", "new"}});
    CHECK(r.statuses.back().error.find("Use mode:\"add\"") != std::string::npos);
}

TEST_CASE("surface through-all needs no depth while depth-driven ends remain required") {
    using namespace chudware::doc;
    bool switch_from_blind = false;
    SUBCASE("create through-all") {}
    SUBCASE("edit blind to through-all") { switch_from_blind = true; }
    const std::string id = doc_new("part", "SurfaceThroughAll").at("doc_id");
    const json sketch = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
            {"params", {{"entities", json::array({
                json{{"type", "rectangle"}, {"corner1", {0.0, 0.0}}, {"corner2", {20.0, 10.0}}}
            })}, {"constraints", json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    REQUIRE_MESSAGE(sketch.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    sketch.dump());
    const std::string sketch_id = sketch.at("id_map").at("$0").get<std::string>();
    const json profile = json::array({json{{"kind", "region"}, {"sketch", sketch_id}}});
    auto add_surface = [&](const json& params) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "surf_extrude"},
            {"name", "Surface"}, {"params", params}, {"refs", {{"profile", profile}}}}}};
    };

    // Missing depth on a depth-driven end must be rejected before mutation.
    const json sketch_tree = doc_tree(id);
    for (const char* end : {"blind", "mid_plane"}) {
        const json bad = add_surface(json{{"end", end}});
        CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({bad}), false), OpError);
        CHECK(doc_tree(id) == sketch_tree);
    }

    json built;
    if (switch_from_blind) {
        const json blind = doc_apply_ops(id, -1, json::array({
            add_surface(json{{"end", "blind"}, {"depth", 8.0}})
        }), false);
        REQUIRE_MESSAGE(blind.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        blind.dump());
        const std::string surface_id = blind.at("id_map").at("$0").get<std::string>();
        built = doc_apply_ops(id, -1, json::array({
            json{{"op", "edit_feature"}, {"id", surface_id},
                 {"params", {{"end", "through_all"}, {"depth", nullptr}}}}
        }), false);
    } else {
        built = doc_apply_ops(id, -1, json::array({
            add_surface(json{{"end", "through_all"}})
        }), false);
    }
    REQUIRE_MESSAGE(built.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    built.dump());
    CHECK_FALSE(built.at("tree").at("features").back().at("params").contains("depth"));
    const CompileResult geometry = compile_document(built.at("tree"), json::object());
    REQUIRE(geometry.ok);
    REQUIRE(geometry.shapes.size() == 1);
    REQUIRE(geometry.bodies_info.size() == 1);
    CHECK(geometry.bodies_info[0].kind == "surface");
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(geometry.shapes[0], TopAbs_FACE, faces);
    CHECK(faces.Extent() == 4);
    double lo[3], hi[3];
    shape_bbox(geometry.shapes[0], lo, hi);
    const double extent = 2.1 * std::sqrt(20.0 * 20.0 + 10.0 * 10.0);
    CHECK(hi[2] - lo[2] == doctest::Approx(extent).epsilon(1e-5));
    GProp_GProps area;
    BRepGProp::SurfaceProperties(geometry.shapes[0], area);
    CHECK(area.Mass() == doctest::Approx(2 * (20.0 + 10.0) * extent).epsilon(1e-5));

    // Switching back without a depth must also leave the through-all result intact.
    const json before_rejected_edit = doc_tree(id);
    const std::string surface_id = built.at("tree").at("features").back().at("id");
    for (const char* end : {"blind", "mid_plane"}) {
        const json bad{{"op", "edit_feature"}, {"id", surface_id}, {"params", {{"end", end}}}};
        CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({bad}), false), OpError);
        CHECK(doc_tree(id) == before_rejected_edit);
    }
    CHECK(doc_close(id));
}

// 1d. ADD_FEATURE OPTION HOIST: a model may put a primitive option (mode/merge/centered/
//     at) at the feature TOP LEVEL instead of in params. op_add_feature keeps only
//     type/name/suppressed/params/refs, so a stray top-level `mode:"cut"` was SILENTLY
//     dropped -> the bore FUSED with no error. The hoist relocates it into params; the
//     tube must now form (pi*(20^2-12^2)*50 = 40212, NOT the 67356 of a dropped cut).
TEST_CASE("add_feature hoists a top-level option into params -> cut is not dropped") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "TubeTest");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Outer"},
             {"params", {{"radius", dimv(20)}, {"height", dimv(50)}}}}}},
        // mode:"cut" deliberately at the FEATURE top level, not inside params.
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
             {"mode", "cut"},
             {"params", {{"radius", dimv(12)}, {"height", dimv(60)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const double vol = resp.value("volume", 0.0);
    MESSAGE("tube volume (top-level mode:cut) = " << vol);
    CHECK(vol == doctest::Approx(40212.0).epsilon(0.02));  // real tube, not a fused stub
}

// #443: a channel cut continuing an earlier same-radius channel (a bent tendon channel) was
// refused as "removed no material": the two cylinders' seams met, and OCCT's cut removed
// nothing. The tool is turned about its own axis and cut again.
TEST_CASE("a cylinder cut that starts inside an earlier channel still cuts") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    const json ops = json::parse(R"([
      {"op":"add_feature","feature":{"type":"cone","name":"Shaft","params":{"r1":6.5,"r2":4.42,"height":9.5},"at":[0,10.7,0],"axis":[0,1,0],"centered":false}},
      {"op":"add_feature","feature":{"type":"box","name":"Collar","params":{"length":16,"width":2.5,"height":13},"at":[0,9.65,0]}},
      {"op":"add_feature","feature":{"type":"cylinder","name":"OwnFlexor","params":{"radius":0.6,"height":3},"at":[0,7.4,-5.2],"mode":"cut","axis":[0,1,0],"centered":false}},
      {"op":"add_feature","feature":{"type":"cylinder","name":"Loop","params":{"radius":0.6,"height":1.6575},"at":[0,10.2513,-5.2196],"mode":"cut","axis":[0,0.991444,0.130533],"centered":false}}])");
    json without = ops;
    without.erase(2);
    const json a = doc_apply_ops(doc_new("part", "LoopOnly").at("doc_id").get<std::string>(), -1,
                                 without, false);
    const json b = doc_apply_ops(doc_new("part", "LoopAfterFlexor").at("doc_id").get<std::string>(),
                                 -1, ops, false);
    REQUIRE(a.value("volume", 0.0) > 0.0);
    INFO(b.dump().substr(0, 2000));
    REQUIRE(b.value("volume", 0.0) > 0.0);
    // the flexor channel takes its own part (about 2.27 mm^3) out on top of the loop
    CHECK(a.value("volume", 0.0) - b.value("volume", 0.0) == doctest::Approx(2.27).epsilon(0.05));
}

// A CSG-style palm recipe put a boss on every channel segment; a refused buried one left the
// next boss of its chain detached and sent every later cut to that fragment (987 failures in
// one 1302-op batch). redundant:"keep" keeps it as a no-op, and a cut that misses the current
// body but overlaps another names that body.
TEST_CASE("redundant:keep keeps a buried boss, and a missed cut names the body it overlaps") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto batch = [](const char* redundant) {
        json o = json::parse(R"([
          {"op":"add_feature","feature":{"type":"box","name":"Base","params":{"length":40,"width":20,"height":10}}},
          {"op":"add_feature","feature":{"type":"cylinder","name":"Buried","params":{"radius":2,"height":4}}},
          {"op":"add_feature","feature":{"type":"cylinder","name":"Chain","params":{"radius":2,"height":12},"at":[0,0,3],"centered":false}},
          {"op":"add_feature","feature":{"type":"cylinder","name":"Hole","params":{"radius":1,"height":30},"at":[10,0,0],"mode":"cut"}}])");
        if (redundant) o[1]["feature"]["redundant"] = redundant;
        return o;
    };
    const json refused = doc_apply_ops(doc_new("part", "Refused").at("doc_id").get<std::string>(),
                                       -1, batch(nullptr), false);
    CHECK(refused.value("volume", 0.0) == 0.0);
    CHECK(refused.dump().find("boss added no material") != std::string::npos);
    const json kept = doc_apply_ops(doc_new("part", "Kept").at("doc_id").get<std::string>(), -1,
                                    batch("keep"), false);
    INFO(kept.dump().substr(0, 1500));
    CHECK(kept.value("volume", 0.0) > 8000.0);
    CHECK(kept["exact"].value("solid_count", 0) == 1);
    CHECK(kept.dump().find("kept because redundant") != std::string::npos);

    const json frag = doc_apply_ops(doc_new("part", "Fragment").at("doc_id").get<std::string>(), -1,
        json::parse(R"([
          {"op":"add_feature","feature":{"type":"box","name":"Big","params":{"length":40,"width":20,"height":10}}},
          {"op":"add_feature","feature":{"type":"box","name":"Frag","params":{"length":2,"width":2,"height":2},"at":[50,0,0]}},
          {"op":"add_feature","feature":{"type":"cylinder","name":"Hole","params":{"radius":1,"height":30},"at":[10,0,0],"mode":"cut"}}])"),
        false);
    CHECK(frag.dump().find("but the tool does overlap 'f1'") != std::string::npos);

    // A kept boss leaves the body exactly as it was (a buried sphere's fuse came back with no
    // faces and was committed as an empty body).
    const json sphere = doc_apply_ops(doc_new("part", "Sphere").at("doc_id").get<std::string>(), -1,
        json::parse(R"([
          {"op":"add_feature","feature":{"type":"box","name":"Base","params":{"length":20,"width":20,"height":20}}},
          {"op":"add_feature","feature":{"type":"sphere","name":"Ball","params":{"radius":1.5},"at":[2,3,-4],"redundant":"keep"}}])"),
        false);
    INFO(sphere.dump().substr(0, 1500));
    CHECK(sphere["exact"].value("solid_count", 0) == 1);
    CHECK(sphere.value("volume", 0.0) == doctest::Approx(8000.0));
    CHECK(sphere.dump().find("kept because redundant") != std::string::npos);
}

// A 1082-op palm: one boss whose cylinder passed 0.3 um from a parallel channel's left 9
// non-manifold edges, and the 158 bosses after it each failed as "added no material". A boss
// that gains nothing on such a body names the one that broke it, and is never kept.
TEST_CASE("a boss that gains nothing on a non-manifold body names the feature that made it so") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    const json r = doc_apply_ops(doc_new("part", "Tangent").at("doc_id").get<std::string>(), -1,
        json::parse(R"([
          {"op":"add_feature","feature":{"type":"box","name":"A","params":{"length":10,"width":10,"height":10}}},
          {"op":"add_feature","feature":{"type":"box","name":"Edge","params":{"length":10,"width":10,"height":10},"at":[10,10,0]}},
          {"op":"add_feature","feature":{"type":"box","name":"Inside","params":{"length":2,"width":2,"height":2},"at":[12,12,0],"redundant":"keep"}}])"),
        false);
    const std::string dump = r.dump();
    INFO(dump.substr(0, 2000));
    CHECK(dump.find("non-manifold edge(s)") != std::string::npos);
    CHECK(dump.find("non-manifold since f2 (Edge)") != std::string::npos);
    // Before, a box buried in that two-solid body was put at its surface distance and became
    // a separate body overlapping it.
    CHECK(r["exact"].value("solid_count", -1) == 0);
}

// get_job reads the live position of a long rebuild from another thread.
TEST_CASE("compile_progress is empty when no rebuild is running") {
    const json p = chudware::doc::compile_progress();
    CHECK(p.at("ok").get<bool>());
    CHECK(p.at("compiles").empty());
}

// A 504-op palm carried four sliver voids (1e-6 to 3e-3 mm^3) left by earlier booleans; every
// cut after them came back as the slivers alone and UnifySameDomain ran the engine out of
// memory. A feature that leaves one gets it removed, with a warning.
TEST_CASE("a sliver void left inside a body is removed with a warning") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    const json r = doc_apply_ops(doc_new("part", "Sliver").at("doc_id").get<std::string>(), -1,
        json::parse(R"([
          {"op":"add_feature","feature":{"type":"box","name":"Base","params":{"length":10,"width":10,"height":10}}},
          {"op":"add_feature","feature":{"type":"box","name":"Speck","params":{"length":0.1,"width":0.1,"height":0.1},"at":[1,1,1],"mode":"cut"}},
          {"op":"add_feature","feature":{"type":"box","name":"Pocket","params":{"length":2,"width":2,"height":2},"at":[0,0,5],"mode":"cut"}}])"),
        false);
    const std::string dump = r.dump();
    INFO(dump.substr(0, 2500));
    CHECK(dump.find("sliver void(s) inside the body") != std::string::npos);
    CHECK(r["exact"].value("solid_count", 0) == 1);
    CHECK(r.value("volume", 0.0) == doctest::Approx(1000.0 - 4.0).epsilon(1e-6));
}

// c259: a batch deleting a sketch and the extrude that uses it, sketch first, refused the
// sketch as "referenced by other features" although the same batch deleted the extrude;
// the agent's cleanup silently failed and left the extra features in the tree.
TEST_CASE("a delete batch naming a sketch before its extrude deletes both") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "DeleteSet");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json build = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
             {"params", {{"length", dimv(40)}, {"width", dimv(30)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Pocket"},
             {"params", {{"entities", json::array({json{{"type", "rectangle"},
                                                        {"corner1", {-5.0, -5.0}},
                                                        {"corner2", {5.0, 5.0}}}})},
                         {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Cut"},
             {"params", {{"mode", "cut"}, {"end", "through_all"}}},
             {"refs", {{"profile", json::array({"$1"})}}}}}},
    });
    json br = doc_apply_ops(id, -1, build, false);
    const std::string sk = br.at("id_map").at("$1").get<std::string>();
    const std::string ex = br.at("id_map").at("$2").get<std::string>();
    const double block = 40.0 * 30.0 * 20.0;
    REQUIRE(br.value("volume", 0.0) < block - 1.0);

    json del = json::array({json{{"op", "delete_feature"}, {"id", sk}},
                            json{{"op", "delete_feature"}, {"id", ex}}});
    json dr = doc_apply_ops(id, -1, del, false);
    REQUIRE_MESSAGE(dr.at("tree").at("features").size() == 1, dr.dump().substr(0, 600));
    CHECK(dr.value("volume", 0.0) == doctest::Approx(block).epsilon(1e-3));

    // A lone sketch delete with a surviving dependent still refuses by name.
    const std::string id2 = doc_new("part", "DeleteLone").at("doc_id").get<std::string>();
    json again = doc_apply_ops(id2, -1, build, false);
    const std::string sk2 = again.at("id_map").at("$1").get<std::string>();
    CHECK_THROWS_WITH(doc_apply_ops(id2, -1,
                                    json::array({json{{"op", "delete_feature"}, {"id", sk2}}}),
                                    false),
                      doctest::Contains("referenced by other features"));
}

TEST_CASE("eval_mass marks the material a new part starts with until one is set") {
    const std::string id =
        chudware::doc::doc_new("part", "TemplateMaterial").at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    chudware::doc::doc_apply_ops(id, -1, json::array({json{{"op", "add_feature"}, {"feature",
        {{"type", "box"}, {"name", "A"}, {"params", {{"length", dimv(10)}, {"width", dimv(10)},
            {"height", dimv(10)}, {"mode", "new"}}}}}}}), false);
    CHECK(chudware::doc::doc_eval_mass(id, 0)["material"].value("template_default", false));
    // Choosing the same alloy on purpose clears the mark.
    chudware::doc::doc_apply_ops(
        id, -1, json::array({json{{"op", "set_material"}, {"key", "alu_6061"}}}), false);
    CHECK_FALSE(chudware::doc::doc_eval_mass(id, 0)["material"].contains("template_default"));
}

// Mass uses the material applied to the model: a body_materials override, else the document
// material, steel only where nothing resolves; an explicit density overrides every body.
TEST_CASE("eval_mass weighs each body with its applied material") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_mass;
    const std::string id = doc_new("part", "MassMaterials").at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    auto box = [&](const char* name, double x) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
            {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)},
                        {"at", {x, 0.0, 5.0}}, {"mode", "new"}}}}}};
    };
    doc_apply_ops(id, -1, json::array({box("A", 0.0), box("B", 50.0),
                                       json{{"op", "set_material"}, {"key", "pla"}},
                                       json{{"op", "set_material"}, {"id", "b2"},
                                            {"key", "steel_1045"}}}), false);
    const double v = 1000.0;  // mm^3 per body

    json m = doc_eval_mass(id, 0);
    REQUIRE(m.at("bodies").size() == 2);
    CHECK(m["bodies"][0]["material"]["source"] == "document_material");
    CHECK(m["bodies"][0]["mass_g"].get<double>() == doctest::Approx(v * 1.24e-3));
    CHECK(m["bodies"][1]["material"]["source"] == "body_material");
    CHECK(m["bodies"][1]["mass_g"].get<double>() == doctest::Approx(v * 7.85e-3));
    CHECK(m["mass_g"].get<double>() == doctest::Approx(v * (1.24 + 7.85) * 1e-3));
    CHECK(m["material"]["mixed"] == true);
    // Mass-weighted centre of mass: the steel body pulls it toward x = 50.
    CHECK(m["com"][0].get<double>() ==
          doctest::Approx(50.0 * 7.85 / (1.24 + 7.85)).epsilon(1e-6));

    json explicit_density = doc_eval_mass(id, 0, 2.0);
    CHECK(explicit_density["material"]["source"] == "explicit");
    CHECK(explicit_density["mass_g"].get<double>() == doctest::Approx(2 * v * 2.0e-3));

    doc_apply_ops(id, -1, json::array({json{{"op", "set_material"}, {"key", nullptr}}}), false);
    json bare = doc_eval_mass(id, 0);
    CHECK(bare["material"]["source"] == "default");
    CHECK(bare["mass_g"].get<double>() == doctest::Approx(2 * v * 7.85e-3));
    CHECK(chudware::doc::doc_close(id));
}

TEST_CASE("measurements and analysis meshes follow the solved body through an edit and undo") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasuredBlock").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10}, {"width", 20}, {"height", 30}, {"centered", false}}}}}}
    }), false, true, true, 0, false);
    auto check_block = [&](double length) {
        const json box = doc_bbox(id);
        CHECK(box.at("size")[0].get<double>() == doctest::Approx(length));
        CHECK(doc_bbox(id) == box);
        const json mass = doc_eval_mass(id, 0, 1.0);
        CHECK(mass.at("mass_g").get<double>() == doctest::Approx(length * 0.6));
        CHECK(doc_eval_mass(id, 1, 2.0).at("mass_g").get<double>() ==
              doctest::Approx(length * 1.2));
        CHECK(doc_eval_mass(id, 0, 1.0) == mass);
        auto side_area = [&](int body_id, std::array<double, 3> pull) {
            const json draft = doc_eval_draft(id, body_id, pull, 3.0);
            double area = 0.0;
            for (const auto& face : draft.at("faces_below_threshold"))
                area += face.at("area_mm2").get<double>();
            return area;
        };
        CHECK(side_area(0, {0, 0, 1}) == doctest::Approx(60 * (length + 20)));
        CHECK(side_area(1, {0, 1, 0}) == doctest::Approx(40 * (length + 30)));
    };
    check_block(10);
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", built.at("id_map").at("$0")}, {"params", {{"length", 25}}}}
    }), false, true, true, 0, false);
    check_block(25);
    doc_undo(id);
    check_block(10);
    CHECK(doc_close(id));
}

TEST_CASE("raw wall samples preserve the requested spacing and reject overflowing coordinates") {
    using namespace chudware::doc;
    json inputs = {{"vertices", {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2, 1, 0, 2, 0, 1, 2}},
                   {"triangles", {0, 2, 1, 3, 4, 5}},
                   {"points", {0, 0, 0, 0, 0, 2}},
                   {"normals", {0, 0, -1, 0, 0, 1}},
                   {"resolution", 2.0}};
    const auto result = doc_mesh_wall_thickness(inputs);
    CHECK(result.at("spacing_mm") == 2.0);
    CHECK(result.at("n_blockers") == 6);
    CHECK(result.at("thickness") == json::array({2.0, 2.0}));

    // The same arrays in a file.
    const auto file = std::filesystem::temp_directory_path() / "chudware_wall_samples.mesh";
    {
        std::ofstream out(file, std::ios::binary);
        const auto put = [&](const auto& values) {
            out.write(reinterpret_cast<const char*>(values.data()),
                      static_cast<std::streamsize>(values.size() * sizeof(values[0])));
        };
        put(inputs["vertices"].get<std::vector<float>>());
        put(inputs["triangles"].get<std::vector<uint32_t>>());
        put(inputs["points"].get<std::vector<float>>());
        put(inputs["normals"].get<std::vector<float>>());
    }
    json packed = {{"data_path", file.string()}, {"counts", {6, 2, 2}}, {"resolution", 2.0}};
    CHECK(doc_mesh_wall_thickness(packed) == result);
    packed["counts"] = {6, 2, 3};
    CHECK_THROWS_AS(doc_mesh_wall_thickness(packed), OpError);
    std::filesystem::remove(file);

    inputs["triangles"][0] = -1;
    CHECK_THROWS_AS(doc_mesh_wall_thickness(inputs), OpError);
    inputs["triangles"][0] = 0;
    inputs["vertices"][0] = 1e100;
    CHECK_THROWS_AS(doc_mesh_wall_thickness(inputs), OpError);
}

TEST_CASE("a mesh that shares its vertices has the walls of one that does not") {
    using namespace chudware::doc;
    // A block of 12 x 8 x 3 mm: every side a grid of flat triangles around shared vertices.
    constexpr int n = 9;
    const double size[3] = {12, 8, 3};
    std::vector<double> shared, apart, points, normals;
    std::vector<uint32_t> triangles, separate;
    for (int axis = 0; axis < 3; ++axis)
        for (int side = 0; side < 2; ++side) {
            const int b = (axis + 2 - side) % 3;  // counterclockwise from outside
            const int c = 3 - axis - b;
            const auto base = static_cast<uint32_t>(shared.size() / 3);
            for (int i = 0; i <= n; ++i)
                for (int j = 0; j <= n; ++j) {
                    double p[3];
                    p[axis] = side * size[axis];
                    p[b] = size[b] * i / n;
                    p[c] = size[c] * j / n;
                    shared.insert(shared.end(), p, p + 3);
                }
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    const uint32_t v = base + static_cast<uint32_t>(i * (n + 1) + j);
                    triangles.insert(triangles.end(), {v, v + n + 1, v + n + 2, v, v, v + 1, v, v + n + 2, v + 1});
                }
            double p[3], out[3] = {0, 0, 0};
            p[axis] = side * size[axis];
            p[b] = 0.4 * size[b];
            p[c] = 0.7 * size[c];
            out[axis] = side ? 1 : -1;
            points.insert(points.end(), p, p + 3);
            normals.insert(normals.end(), out, out + 3);
        }
    for (const uint32_t v : triangles) {
        separate.push_back(static_cast<uint32_t>(separate.size()));
        apart.insert(apart.end(), shared.begin() + 3 * v, shared.begin() + 3 * v + 3);
    }
    for (const double resolution : {0.0, 0.5}) {
        const json together = doc_mesh_wall_thickness({{"vertices", shared}, {"triangles", triangles},
            {"points", points}, {"normals", normals}, {"resolution", resolution}});
        CHECK(together == doc_mesh_wall_thickness({{"vertices", apart}, {"triangles", separate},
            {"points", points}, {"normals", normals}, {"resolution", resolution}}));
        for (int side = 4; side < 6; ++side)
            CHECK(together.at("thickness")[side].get<double>() == doctest::Approx(size[2]).epsilon(0.01));
    }
}

TEST_CASE("a thickness study uses the requested spacing and follows edits") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasuredWall").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 16}, {"width", 12}, {"height", 2}}}}}}
    }), false);
    const auto first = doc_eval_thickness(id, 0, 1.0, 2.5);
    const auto again = doc_eval_thickness(id, 1, 1.0, 2.5);
    REQUIRE(first.at("n_sampled").get<int>() > 0);
    CHECK(first.at("min_thickness_mm").get<double>() == doctest::Approx(2.0).epsilon(0.05));
    CHECK(first.at("thin_regions") == again.at("thin_regions"));
    CHECK(first.at("minimum_sample") == again.at("minimum_sample"));
    // These requests collide when rounded to six decimals for a cache key.
    constexpr double different = 1.0000002;
    const auto finer = doc_eval_thickness(id, 1, different, 0);
    CHECK(finer.at("measurement_basis").at("spacing_mm").get<double>() == different);
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", built.at("id_map").at("$0")}, {"params", {{"height", 4}}}}
    }), false);
    const auto thicker = doc_eval_thickness(id, 1, 1.0, 2.5);
    CHECK(thicker.at("min_thickness_mm").get<double>() == doctest::Approx(4.0).epsilon(0.05));
    CHECK(doc_close(id));
}

TEST_CASE("documents with the same body share its thickness study until one is edited") {
    using namespace chudware::doc;
    std::string box;
    const auto plate = [&](const char* name) {
        const std::string id = doc_new("part", name).at("doc_id");
        box = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
                {"params", {{"length", 16}, {"width", 12}, {"height", 2}}}}}}
        }), false).at("id_map").at("$0");
        return id;
    };
    const auto measured = [](const std::string& id) {
        json reply = doc_eval_thickness(id, 1, 1.0, 2.5);
        reply.erase("aicm_path");
        return reply;
    };
    const std::string source = plate("Source"), copy = plate("Copy");
    const json first = measured(source);
    CHECK(measured(copy) == first);
    doc_apply_ops(copy, -1, json::array({
        {{"op", "edit_feature"}, {"id", box}, {"params", {{"height", 4}}}}
    }), false);
    CHECK(measured(copy).at("min_thickness_mm").get<double>() == doctest::Approx(4.0).epsilon(0.05));
    CHECK(measured(source) == first);
    CHECK(doc_close(copy));
    CHECK(measured(source) == first);
    CHECK(doc_close(source));
}

TEST_CASE("field publications are bounded per document and pinned readers survive close") {
    using namespace chudware::doc;
    namespace handoff = chudware::aicm_handoff;
    auto block = [] {
        const std::string id = doc_new("part", "Overlay").at("doc_id");
        doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"},
                {"params", {{"length", 10}, {"width", 20}, {"height", 30}}}}}}
        }), false);
        return id;
    };
    const std::string a = block(), b = block();
    const std::string other = doc_eval_curvature(b, 1, "mean").at("aicm_path");
    auto draft = [&](double x) -> std::string {
        return doc_eval_draft(a, 1, {x, 0, 1}, 3).at("aicm_path");
    };
    auto available = [](const std::string& uri) {
        handoff::Mapping m;
        std::string err;
        if (!handoff::map(uri, m, err)) return false;
        handoff::unmap(m);
        return true;
    };
    const std::string first = draft(0);
    handoff::Mapping pinned;
    std::string err;
    REQUIRE_MESSAGE(handoff::map(first, pinned, err), err);
    const std::vector<uint8_t> original(pinned.data, pinned.data + pinned.size);
    const std::string second = draft(1);
    draft(2);
    draft(3);
    CHECK(available(first));
    const std::string last = draft(4);
    CHECK(available(second));
    CHECK(available(last));
    draft(5);
    CHECK_FALSE(available(second));
    CHECK(doc_close(a));
    CHECK(std::equal(original.begin(), original.end(), pinned.data));
    handoff::unmap(pinned);
    CHECK_FALSE(available(first));
    CHECK_FALSE(available(last));
    CHECK(available(other));
    CHECK(doc_close(b));
    CHECK_FALSE(available(other));
}
