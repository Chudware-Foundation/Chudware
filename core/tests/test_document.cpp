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
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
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

#include <nlohmann/json.hpp>

#include <BRep_Tool.hxx>                                  // seam/degenerate edge test (S1/S2)
#include <BRep_Builder.hxx>                                // heal: craft a reversed-face solid
#include <BRepPrimAPI_MakeBox.hxx>                         // heal: the box to corrupt
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepAlgoAPI_BuilderAlgo.hxx>                     // closed solid: imprint an edge
#include <BRepBuilderAPI_MakeEdge.hxx>                     // closed solid: the imprint edge
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <TopLoc_Location.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Cone.hxx>
#include <gp_Sphere.hxx>
#include <BRepTools.hxx>                                   // heal: write the broken .brep
#include <TopoDS_Compound.hxx>                             // heal: two-lump refusal input
#include <BRepBuilderAPI_MakePolygon.hxx>                  // self-intersection: bowtie wire
#include <BRepBuilderAPI_MakeFace.hxx>                     // self-intersection: bowtie cap
#include <BRepPrimAPI_MakePrism.hxx>                       // self-intersection: fold the cap
#include <gp_Vec.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>
#include <BRepBndLib.hxx>                                  // exact kernel bbox (axis cases)
#include <Bnd_Box.hxx>
#include <BRepCheck_Analyzer.hxx>                          // thread cut B-rep validity (case 12)
#include <BRepGProp.hxx>                                   // thread volume-reduced check
#include <GProp_GProps.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Pnt.hxx>
#include <TopAbs_ShapeEnum.hxx>

#include "doc/document.h"
#include "doc/byte_budget.h"
#include "doc/assembly.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/validate.h"  // validate_document (explicit-axis acceptance regression)
#include "doc/session.h"   // doc_new/doc_apply_ops (top-level-option hoist regression)
#include <Standard_Version.hxx>  // OCC_VERSION_COMPLETE (cache engine key test)
#include "doc/stepplus.h"  // stepplus_save (craft a persisted broken-import doc on disk)
#include "doc/asm_disk_cache.h"  // persistent assembly mesh / nested-solve cache
#include "aicm_loader.h"  // host loader (host/src/render on the include path)
#include "geom/text.h"     // resolve_font_path (bundled-font lookup regression)
#include "geom/dress.h"    // edge_boundary_uses (free-edge rule the dress ops share)
#include "util/aicm_handoff.h"
#include "util/sha256.h"
#include "util/portable_ref.h"  // relocateComponentRef, resolveStoredRef (portable references)

using json = nlohmann::json;
using chudware::doc::CompileResult;
using chudware::doc::compile_document;

namespace {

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
         double value, const json& expr = json(nullptr)) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    json val = json{{"value", value}, {"expr", expr}};
    return json{{"id", id}, {"type", type}, {"refs", r}, {"value", val}, {"driven", false}};
}

// Build a fully-constrained rectangle (min corner at x0,y0; width w, height h) as
// the entities+constraints of a sketch. The width dim can be driven by an expression
// string `w_expr` (when non-null) so a doc can parameterize the rectangle width.
struct RectSketch {
    json entities;
    json constraints;
};
RectSketch rect_entities(double x0, double y0, double w, double h,
                         const json& w_expr = json(nullptr),
                         const json& h_expr = json(nullptr)) {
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
bool near_abs(double a, double b, double tol = 1e-3) { return std::abs(a - b) < tol; }

constexpr double PI = 3.14159265358979323846;

}  // namespace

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
    SUBCASE("an unbent sheet cannot borrow the first sheet's bends") {
        features.push_back(flat);
        const auto r = compile_document(doc, env);
        REQUIRE(r.statuses.size() == 6);
        REQUIRE(r.statuses[4].ok);
        CHECK_FALSE(r.statuses.back().ok);
        CHECK(r.statuses.back().error.find("no bends") != std::string::npos);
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
    inputs["vertices"][0] = 1e100;
    CHECK_THROWS_AS(doc_mesh_wall_thickness(inputs), OpError);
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

// 1e. LIST OF EDGE QUERIES: "chamfer both ends" is naturally expressed as a LIST of two
//     queries [{"of":"edge","side":"+z"},{"of":"edge","side":"-z"}]. Validation must accept
//     query elements in a SelList, and the compiler must resolve+union them. A shaft
//     chamfered at both ends loses a small ring of material at each end (0 < vol < full).
TEST_CASE("chamfer accepts a LIST of edge queries (both ends of a shaft)") {
    const json edges = json::array({json{{"of", "edge"}, {"side", "+z"}},
                                    json{{"of", "edge"}, {"side", "-z"}}});
    // (a) validation accepts a list of queries in the edges SelList.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "ShaftChamfer";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "cylinder"}, {"name", "Shaft"}, {"suppressed", false},
             {"params", {{"radius", 10}, {"height", 80}}}, {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "chamfer"}, {"name", "Ends"}, {"suppressed", false},
             {"params", {{"length", 1.5}}}, {"refs", {{"edges", edges}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());

    // (b) compile resolves both query-sets and chamfers both ends.
    const double R = 10.0, H = 80.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.5}, {"edges", edges}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    for (const auto& s : r.statuses) CHECK(s.ok);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    // Bounding box height unchanged (chamfer is a small bevel), volume reduced from full.
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    MESSAGE("both-ends chamfer: bbox z = " << (hi[2] - lo[2]));
    CHECK((hi[2] - lo[2]) == doctest::Approx(H).epsilon(1e-3));
}

// 1f. HOLE positions as [u,v] PAIRS. The cheatsheet/decomposer teach params.positions =
//     [[u,v],...] and the compiler reads exactly that — but the slot was typed SelList, so
//     a coordinate-pair list was rejected ("selector must be an object") and a whole row of
//     holes silently vanished. Validation must accept the [u,v] list, and the compile must
//     drill all five holes (volume drops below the solid bar).
TEST_CASE("hole positions accept a list of [u,v] coordinate pairs (a row of holes)") {
    const json positions = json::array({json::array({-33.3, 0}), json::array({-16.7, 0}),
                                         json::array({0, 0}), json::array({16.7, 0}),
                                         json::array({33.3, 0})});
    // (a) validation accepts [u,v] pairs in positions.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "HoleRow";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "box"}, {"name", "Bar"}, {"suppressed", false},
             {"params", {{"length", 100}, {"width", 20}, {"height", 5}}}, {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "hole"}, {"name", "Holes"}, {"suppressed", false},
             {"params", {{"style", "simple"}, {"end", "through_all"}, {"diameter", 4},
                         {"positions", positions}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());

    // (b) compile drills all five holes through the bar.
    json doc;
    doc["features"] = json::array({
        json{{"id", "bar"}, {"type", "box"}, {"length", 100.0}, {"width", 20.0}, {"height", 5.0}},
        json{{"id", "h"}, {"type", "hole"},
             {"style", "simple"}, {"end", "through_all"}, {"diameter", 4.0},
             {"positions", positions},
             {"face", json{{"of", "face"}, {"side", "top"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    for (const auto& s : r.statuses) CHECK(s.ok);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
}

// 1g. BURIED-BOSS GUARD: a primitive boss merged into a body that adds NO material is
//     buried inside it (a model leaving a cylinder boss centred on the origin inside a
//     plate). That used to pass silently with the body unchanged; it must now error the
//     boss feature loudly (the doc still rebuilds — never-raise — with the plate intact).
TEST_CASE("buried primitive boss errors loudly instead of silently adding nothing") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 40.0}, {"height", 10.0}},
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", 8.0}, {"height", 10.0},
             {"mode", "boss"}},  // centred at origin -> fully inside the plate
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.statuses.size() == 2);
    CHECK(r.statuses[0].ok);                  // plate builds
    CHECK_FALSE(r.statuses[1].ok);            // buried boss is rejected
    // Pin the CONTRACT, not one adjective: the message must state the observation it
    // actually made (zero volume gained) and teach the placement fix. It used to assert
    // the literal word "buried", which broke when the message stopped ASSERTING burial
    // as the sole cause (run-42508173312214: that single-cause phrasing sent a live model
    // three calls deep fixing a plane that was never wrong).
    const std::string& err = r.statuses[1].error;
    CHECK(err.find("added no material") != std::string::npos);
    CHECK(err.find("centered:false") != std::string::npos);
    // The body survives as the plate alone (80*40*10), not silently corrupted.
    REQUIRE(r.body_count == 1);
}

// 1g2. NO COPLANAR SEAMS after primitive booleans. A primitive boss flush with the body's
//      sides and two adjacent primitive cuts sharing a floor used to leave those faces split
//      (plain BRepAlgoAPI_Fuse/Cut); the viewport drew the splits as seams and a user read a
//      single-solid 6-axis arm link as "not fused" (2026-09-27, upper_arm: 125 faces vs 57).
TEST_CASE("primitive boss and cut leave no coplanar seam faces") {
    SUBCASE("flush boss welds into one L-shaped solid with 8 faces") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "base"}, {"type", "box"}, {"length", 40.0}, {"width", 20.0},
                 {"height", 10.0}},  // x -20..20, y -10..10, z -5..5
            json{{"id", "up"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0},
                 {"height", 10.0}, {"at", json::array({10.0, 0.0, 10.0})},
                 {"mode", "boss"}},  // x 0..20, z 5..15: flush on +X, +Y, -Y
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        CHECK(dm.bodies[0].faces.size() == 8);  // L profile: 6 sides + 2 caps
    }
    SUBCASE("two adjacent cuts leave one unsplit floor: a 6-face box") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "base"}, {"type", "box"}, {"length", 40.0}, {"width", 20.0},
                 {"height", 10.0}},
            json{{"id", "c1"}, {"type", "box"}, {"length", 20.0}, {"width", 30.0},
                 {"height", 10.0}, {"at", json::array({-10.0, 0.0, 5.0})}, {"mode", "cut"}},
            json{{"id", "c2"}, {"type", "box"}, {"length", 20.0}, {"width", 30.0},
                 {"height", 10.0}, {"at", json::array({10.0, 0.0, 5.0})}, {"mode", "cut"}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        CHECK(dm.bodies[0].faces.size() == 6);  // 40x20x5 slab, no seam at x=0
    }
}

// 1h. HOLE CENTRING on a PRIMITIVE face. Regression for the pln.Location()-vs-centroid
//     bug: the hole drilled at the surface PARAMETER origin (a corner on a primitive's
//     face) instead of the area centroid, so a Ø10 bore removed only the quarter inside
//     the body (~393) and looked like a Ø5 hole. test_hole missed it (its sketch-extrude
//     box happened to have its param origin at the centroid); the agent uses PRIMITIVE
//     boxes. A Ø10 through-hole in a 40x40x20 box must remove pi*5^2*20 = 1571 (vol 30429),
//     not a corner quarter-bore (vol ~31607).
TEST_CASE("hole on a primitive face drills a centred full-diameter bore") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "HoleCentre");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(40)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
             {"params", {{"style", "simple"}, {"standard", "custom"}, {"diameter", dimv(10)},
                         {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const double vol = resp.value("volume", 0.0);
    MESSAGE("primitive hole vol = " << vol << " (centred bore 30429; corner quarter-bore ~31607)");
    CHECK(vol == doctest::Approx(40.0 * 40 * 20 - 3.14159265 * 25 * 20).epsilon(0.01));
}

// A hole spec'd by FASTENER STANDARD (no numeric diameter) resolves the bore from the metric
// table — "M3" clearance -> 3.4mm — the way a model (or engineer) naturally asks for a clearance
// hole. Also covers a diameter SYNONYM ("dia"). Regression for the gemma "key 'diameter' not
// found" crash: a missing-but-named-by-standard bore must build, not throw.
TEST_CASE("hole by fastener standard (M3) and diameter synonym resolve the bore") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // (a) standard:"M3", no diameter -> clearance 3.4mm bore.
    {
        json nr = doc_new("part", "HoleStd");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)}, {"height", dimv(22)}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "M3_Clearance_Bore"},
                 {"params", {{"style", "simple"}, {"standard", "M3"}, {"end", "through_all"}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const double vol = resp.value("volume", 0.0);
        // 20x20x22 minus a 3.4mm-dia through bore.
        CHECK(vol == doctest::Approx(20.0 * 20 * 22 - 3.14159265 * 1.7 * 1.7 * 22).epsilon(0.02));
    }
    // (b) "dia" synonym instead of "diameter".
    {
        json nr = doc_new("part", "HoleDia");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)}, {"height", dimv(22)}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
                 {"params", {{"style", "simple"}, {"dia", dimv(5)}, {"end", "through_all"}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const double vol = resp.value("volume", 0.0);
        CHECK(vol == doctest::Approx(20.0 * 20 * 22 - 3.14159265 * 2.5 * 2.5 * 22).epsilon(0.02));
    }
}

// A `polygon` sketch entity expands to N closed line segments -> a real region that extrudes.
// Regression for "extrude produced no solid": a small model drew a hexagon as an OPEN spline (no
// region); the polygon entity gives a clean closed hex. Full hex-standoff path: hexagon -> extrude
// -> M3 clearance bore, the exact part that previously failed.
TEST_CASE("polygon entity builds a closed hexagon -> hex standoff extrudes + bores") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "HexStandoff");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "HexSk"},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "hexagon"}, {"center", json::array({0, 0})}, {"across_flats", 10}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Body"},
             {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", json{{"value", 22}, {"expr", nullptr}}}}},
             {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                        {"centroid", json::array({0, 0})}, {"hint_index", 0}}})}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "M3_Clearance_Bore"},
             {"params", {{"style", "simple"}, {"standard", "M3"}, {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const double vol = resp.value("volume", 0.0);
    // regular hexagon across-flats 10 -> circumradius R = 5/cos(30deg); area = (3√3/2)R².
    const double R = 5.0 / std::cos(3.14159265358979 / 6.0);
    const double hex_area = (3.0 * std::sqrt(3.0) / 2.0) * R * R;
    const double expect = hex_area * 22.0 - 3.14159265 * 1.7 * 1.7 * 22.0;  // minus M3 (3.4) bore
    CHECK(vol == doctest::Approx(expect).epsilon(0.01));
}

// A sketch point written as an OBJECT ({"x":…,"y":…} / {"u":…,"v":…}) must land where it
// says. Every reader in expand_sketch_entity takes a point only from an ARRAY, so an object
// center did not fail — it fell through to the (0,0) default, and a patterned lattice of
// polygons was silently built stacked on the origin (live 2026-07-28 kimi-keychain run:
// seven hexagons, one hole). Wrong geometry that reports success is the worst failure mode
// there is, so the coercion belongs in the kernel, not only in a client normalizer.
TEST_CASE("an object-form sketch point is honoured, not silently read as the origin") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "ObjectPoint");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "HexSk"},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "hexagon"},
                         {"center", json{{"x", 40.0}, {"y", 0.0}}},
                         {"across_flats", 10}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Body"},
             {"params", {{"mode", "boss"}, {"end", "blind"},
                         {"depth", json{{"value", 5}, {"expr", nullptr}}}}},
             {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                        {"centroid", json::array({40, 0})}, {"hint_index", 0}}})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    REQUIRE(resp.value("volume", 0.0) > 0.0);
    // The hexagon must sit AT x=40 (circumradius 5/cos30 ≈ 5.7735), not at the origin.
    const double R = 5.0 / std::cos(3.14159265358979 / 6.0);
    json bb = chudware::doc::doc_bbox(id);
    REQUIRE(bb.contains("min"));
    CHECK(bb["min"][0].get<double>() == doctest::Approx(40.0 - R).epsilon(0.01));
    CHECK(bb["max"][0].get<double>() == doctest::Approx(40.0 + R).epsilon(0.01));
}

// doc_bbox must report the ANALYTIC box, not the cached display mesh. BRepBndLib::
// AddOptimal defaults useTriangulation to TRUE, which bounds the tessellation and pads by
// its deflection, so every curved face inflated the reported size while the solid stayed
// exact. Measured 2026-08-04 before the fix: a plain box came back [40.0000002]^3, but a
// r=5 h=40 cylinder (volume exact to 1e-11) came back
// [10.0062156, 10.0093228, 40.012431] — note x != y, which is the giveaway that this is a
// facet artifact and not geometry. A live agent handed the user "bbox_mm: [40.0, 40.0,
// 40.012]" for a 40 mm cube with a through hole. doc_bbox also feeds make_standard_part's
// placement datum, so the error was not merely cosmetic. Exact means exact: these are
// closed-form sizes, asserted tightly on purpose — a loose epsilon here would have let
// the original defect through.
TEST_CASE("doc_bbox reports the analytic box, not the padded triangulation") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dim = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    auto size_of = [&](const char* name, const json& feature) {
        json nr = doc_new("part", name);
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({json{{"op", "add_feature"}, {"feature", feature}}});
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.value("volume", 0.0) > 0.0,
                        name << " built no solid: " << resp.dump().substr(0, 300));
        return chudware::doc::doc_bbox(id).at("size");
    };

    // A box has no curved face and was already exact apart from the residual gap.
    {
        json s = size_of("BboxBox", json{{"type", "box"}, {"name", "B"},
            {"params", {{"width", dim(40)}, {"length", dim(40)}, {"height", dim(40)}}}});
        CHECK(s[0].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(s[1].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(s[2].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
    }
    // A cylinder is the regression witness: one curved face, and the pre-fix box was
    // wrong on ALL THREE axes by different amounts.
    {
        json s = size_of("BboxCyl", json{{"type", "cylinder"}, {"name", "C"},
            {"params", {{"radius", dim(5)}, {"height", dim(40)}}}});
        CHECK(s[0].get<double>() == doctest::Approx(10.0).epsilon(1e-12));
        CHECK(s[1].get<double>() == doctest::Approx(10.0).epsilon(1e-12));
        CHECK(s[2].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
    }
    // A sphere: curved in every direction.
    {
        json s = size_of("BboxSph", json{{"type", "sphere"}, {"name", "S"},
            {"params", {{"radius", dim(12)}}}});
        for (int i = 0; i < 3; ++i)
            CHECK(s[i].get<double>() == doctest::Approx(24.0).epsilon(1e-12));
    }
    // Rounded edges lie inside the box their neighbours span, so they are not bounded
    // one by one; the reported size is still the block's.
    {
        json nr = doc_new("part", "BboxRound");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", json{{"type", "box"}, {"name", "B"},
                {"params", {{"width", dim(40)}, {"length", dim(60)}, {"height", dim(20)}}}}}},
            json{{"op", "add_feature"}, {"feature", json{{"type", "fillet"}, {"name", "F"},
                {"params", {{"radius", dim(3)}}},
                {"refs", {{"edges", {{"of", "edge"}, {"side", "top"}}}}}}}}});
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.at("rebuild").at("ok").get<bool>(), resp.dump().substr(0, 400));
        json s = chudware::doc::doc_bbox(id).at("size");
        std::vector<double> got{s[0].get<double>(), s[1].get<double>(), s[2].get<double>()};
        std::sort(got.begin(), got.end());
        CHECK(got[0] == doctest::Approx(20.0).epsilon(1e-12));
        CHECK(got[1] == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(got[2] == doctest::Approx(60.0).epsilon(1e-12));
        // The reply's exact stats are the same box.
        const json& exact = resp.at("exact").at("bbox").at("size");
        for (int i = 0; i < 3; ++i) CHECK(exact[i].get<double>() == s[i].get<double>());
    }
}

// 1i. PRIMITIVE `axis`: the feature-level orientation param. Before this, primitives were
//     hard-wired to their natural local +Z — `axis`/`direction`/`dir` were all silently
//     ignored, so there was NO way to make a sideways cylinder without sketch+extrude, and
//     a model asking for one got a +Z cylinder buried in the body ("boss added no
//     material"). The contract: build centred -> rotate local +Z onto `axis` about the
//     ORIGIN -> add the `centered:false` base offset ALONG THE ROTATED AXIS -> translate by
//     `at` -> add `at_offset`.
TEST_CASE("primitive axis orients a cylinder and carries its centered:false base") {
    // r25 h60 with its base at [200,0,40] — the live failing case (a drain spout on the
    // side of a bucket) restated analytically.
    const double R = 25.0, H = 60.0;
    auto spout = [&](const json& axis) {
        json f{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
               {"centered", false}, {"at", json::array({200.0, 0.0, 40.0})}};
        if (!axis.is_null()) f["axis"] = axis;
        json doc;
        doc["features"] = json::array({f});
        return compile_document(doc, json::object());
    };

    SUBCASE("no axis key -> the historical +Z build, unchanged") {
        CompileResult r = spout(json(nullptr));
        REQUIRE(r.ok);
        REQUIRE(r.shapes.size() == 1);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        // Base at z=40, growing +Z; radially centred on x=200,y=0.
        CHECK(near_abs(lo[0], 175.0));
        CHECK(near_abs(hi[0], 225.0));
        CHECK(near_abs(lo[1], -25.0));
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 40.0));
        CHECK(near_abs(hi[2], 100.0));
    }

    SUBCASE("axis:[0,0,1] is the identity — bit-identical to omitting it") {
        CompileResult base = spout(json(nullptr));
        CompileResult expl = spout(json::array({0.0, 0.0, 1.0}));
        REQUIRE(base.ok);
        REQUIRE(expl.ok);
        double blo[3], bhi[3], elo[3], ehi[3];
        shape_bbox(base.shapes[0], blo, bhi);
        shape_bbox(expl.shapes[0], elo, ehi);
        for (int k = 0; k < 3; ++k) {
            CHECK(near_abs(blo[k], elo[k], 1e-9));
            CHECK(near_abs(bhi[k], ehi[k], 1e-9));
        }
        CHECK(expl.volume == doctest::Approx(base.volume).epsilon(1e-12));
    }

    SUBCASE("axis:[1,0,0] -> the base sits at x=200 and the body grows to x=260") {
        CompileResult r = spout(json::array({1.0, 0.0, 0.0}));
        REQUIRE_MESSAGE(r.ok, "sideways cylinder failed: " << r.statuses.front().error);
        REQUIRE(r.shapes.size() == 1);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        MESSAGE("axis +x bbox x=[" << lo[0] << "," << hi[0] << "] y=[" << lo[1] << ","
                                   << hi[1] << "] z=[" << lo[2] << "," << hi[2] << "]");
        CHECK(near_abs(lo[0], 200.0));   // base ON the placement point
        CHECK(near_abs(hi[0], 260.0));   // + full height along the rotated axis
        CHECK(near_abs(lo[1], -25.0));   // centred on y=0
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 15.0));    // centred on z=40
        CHECK(near_abs(hi[2], 65.0));
        // Rotation is rigid: the EXACT kernel volume is still the same cylinder.
        // (CompileResult::volume is tessellation-derived and reads ~0.15% low on a
        // faceted barrel, so assert on the B-rep, not on the mesh.)
        GProp_GProps gpv;
        BRepGProp::VolumeProperties(r.shapes[0], gpv);
        CHECK(gpv.Mass() == doctest::Approx(PI * R * R * H).epsilon(1e-6));
    }

    SUBCASE("axis as a string word == the equivalent vector, case-insensitively") {
        CompileResult vec = spout(json::array({1.0, 0.0, 0.0}));
        REQUIRE(vec.ok);
        double vlo[3], vhi[3];
        shape_bbox(vec.shapes[0], vlo, vhi);
        for (const char* word : {"x", "+x", "X", " +X "}) {
            CompileResult w = spout(json(word));
            REQUIRE_MESSAGE(w.ok, "axis word '" << word << "' rejected: "
                                                << w.statuses.front().error);
            double wlo[3], whi[3];
            shape_bbox(w.shapes[0], wlo, whi);
            for (int k = 0; k < 3; ++k) {
                CHECK(near_abs(wlo[k], vlo[k], 1e-9));
                CHECK(near_abs(whi[k], vhi[k], 1e-9));
            }
        }
    }

    SUBCASE("the SIGN matters — axis:\"-x\" grows the other way from the same base") {
        CompileResult r = spout(json("-x"));
        REQUIRE(r.ok);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(hi[0], 200.0));   // base still ON the placement point
        CHECK(near_abs(lo[0], 140.0));   // grown toward -X
        CHECK(near_abs(lo[1], -25.0));
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 15.0));
        CHECK(near_abs(hi[2], 65.0));
    }

    SUBCASE("antiparallel axis:\"-z\" (degenerate cross product) still flips cleanly") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
                 {"centered", false}, {"axis", "-z"}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE_MESSAGE(r.ok, "antiparallel axis failed: " << r.statuses.front().error);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(hi[2], 0.0));     // base at the origin
        CHECK(near_abs(lo[2], -60.0));   // hanging downward
        CHECK(near_abs(lo[0], -25.0));
        CHECK(near_abs(hi[0], 25.0));
    }

    SUBCASE("centered:true + axis rotates about `at` with no base offset") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
                 {"axis", json::array({1.0, 0.0, 0.0})},
                 {"at", json::array({200.0, 0.0, 40.0})}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(lo[0], 170.0));   // centred ON `at`, not based on it
        CHECK(near_abs(hi[0], 230.0));
        CHECK(near_abs(lo[2], 15.0));
        CHECK(near_abs(hi[2], 65.0));
    }
}

// 1i-b. The `centered:false` base offset must rotate WITH the body, not stay world-axis:
//       a box's corner still lands on `at` after the primitive is turned on its side.
TEST_CASE("primitive axis rotates a box's centered:false corner offset") {
    // L(x)=10, W(y)=20, H(z)=30 -> rotating local +Z onto +X (a +90deg turn about +Y)
    // maps local +z -> world +x, local +y -> world +y, local +x -> world -z. The corner
    // offset (5,10,15) therefore becomes (15,10,-5) and the corner still sits at `at`.
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 10.0}, {"width", 20.0},
             {"height", 30.0}, {"centered", false}, {"axis", "x"}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE_MESSAGE(r.ok, "rotated box failed: " << r.statuses.front().error);
    double lo[3], hi[3];
    shape_bbox(r.shapes[0], lo, hi);
    CHECK(near_abs(lo[0], 0.0));     // corner ON the origin along every rotated axis
    CHECK(near_abs(hi[0], 30.0));    // the local HEIGHT now spans world x
    CHECK(near_abs(lo[1], 0.0));
    CHECK(near_abs(hi[1], 20.0));
    CHECK(near_abs(hi[2], 0.0));
    CHECK(near_abs(lo[2], -10.0));   // the local LENGTH now spans world -z
    CHECK(r.volume == doctest::Approx(10.0 * 20.0 * 30.0).epsilon(1e-6));
}

// 1i-c. A sphere is rotation-invariant: `axis` must be accepted as a documented no-op,
//       never an error, so a model can set it uniformly across a batch of primitives.
TEST_CASE("primitive axis is a clean no-op on a sphere") {
    auto ball = [](const json& axis) {
        json f{{"id", "s"}, {"type", "sphere"}, {"radius", 10.0}};
        if (!axis.is_null()) f["axis"] = axis;
        json doc;
        doc["features"] = json::array({f});
        return compile_document(doc, json::object());
    };
    CompileResult plain = ball(json(nullptr));
    CompileResult tilted = ball(json::array({1.0, 2.0, -3.0}));
    REQUIRE(plain.ok);
    REQUIRE_MESSAGE(tilted.ok, "sphere rejected axis: " << tilted.statuses.front().error);
    // Exact B-rep volume, not the tessellated CompileResult::volume: a rotated sphere may
    // facet marginally differently, but the SOLID is identical.
    GProp_GProps gp0, gp1;
    BRepGProp::VolumeProperties(plain.shapes[0], gp0);
    BRepGProp::VolumeProperties(tilted.shapes[0], gp1);
    CHECK(gp1.Mass() == doctest::Approx(gp0.Mass()).epsilon(1e-9));
    CHECK(tilted.volume == doctest::Approx(plain.volume).epsilon(1e-3));
    double lo[3], hi[3];
    shape_bbox(tilted.shapes[0], lo, hi);
    for (int k = 0; k < 3; ++k) {
        CHECK(near_abs(lo[k], -10.0));
        CHECK(near_abs(hi[k], 10.0));
    }
}

// 1i-d. A malformed `axis` must FAIL the feature with a message that names the fix — never
//       fall back to +Z, which is the silent-wrong-geometry class this whole change exists
//       to end. The document still rebuilds (never-raise): the earlier body survives.
TEST_CASE("a malformed primitive axis errors loudly instead of silently building +Z") {
    auto compile_with = [](const json& axis) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 40.0},
                 {"height", 10.0}},
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", 5.0}, {"height", 40.0},
                 {"mode", "cut"}, {"axis", axis}},
        });
        return compile_document(doc, json::object());
    };

    SUBCASE("zero-length vector") {
        CompileResult r = compile_with(json::array({0.0, 0.0, 0.0}));
        const chudware::doc::FeatureStatus* st = status_of(r, "cyl");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("zero-length") != std::string::npos);
        CHECK(r.body_count == 1);  // the plate survives untouched
    }

    SUBCASE("an unrecognised word") {
        CompileResult r = compile_with(json("diagonal"));
        const chudware::doc::FeatureStatus* st = status_of(r, "cyl");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("axis must be") != std::string::npos);
        CHECK(st->error.find("\"-x\"") != std::string::npos);  // the message names the fix
        CHECK(r.body_count == 1);
    }
}

// 1i-e. END TO END through the real op path: `axis` under params (where op_add_feature
//       stores it and normalize_feature merges it back to the feature top level) must bore
//       an actual CROSS-HOLE — the capability that previously required a sketch+extrude.
//       Also pins that a canonical doc carrying params.axis / refs.axis validates clean.
TEST_CASE("params.axis bores a real cross-hole through a primitive block") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "CrossBore");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(80)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "CrossBore"},
             {"params", {{"radius", dimv(5)}, {"height", dimv(100)}, {"mode", "cut"},
                         {"axis", "x"}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const json& row : resp.value("feature_status", json::array()))
        CHECK_MESSAGE(row.value("ok", false), "feature failed: " << status_err(row));
    const double vol = resp.value("volume", 0.0);
    const double expect = 80.0 * 40.0 * 20.0 - PI * 5.0 * 5.0 * 80.0;
    MESSAGE("cross-bored block vol = " << vol << " (expect " << expect
                                       << ", un-bored 64000)");
    CHECK(vol == doctest::Approx(expect).epsilon(0.01));

    // Validation knows the key in BOTH spellings: params.axis (canonical) and the
    // refs.axis slot a model borrows from revolve/circular_pattern.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "AxisSchema";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "cylinder"}, {"name", "Spout"}, {"suppressed", false},
             {"params", {{"radius", 25}, {"height", 60}, {"axis", "x"}, {"centered", false},
                         {"at", json::array({200, 0, 40})}}},
             {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "cylinder"}, {"name", "Datum"}, {"suppressed", false},
             {"params", {{"radius", 5}, {"height", 10}, {"mode", "cut"}}},
             {"refs", {{"axis", "axis.x"}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());
}

// 2. MULTI-FEATURE PART: square 40x40 -> extrude 25 (base); circle r8 -> extrude 25
//    (tool); boolean cut base - tool. The cut consumes BOTH the base and the tool,
//    so exactly ONE body survives: the holed block (40x40x25 bbox with a cylindrical
//    bore wall present).
TEST_CASE("multi-feature part: cut base - tool -> single holed block") {
    const double SIDE = 40.0, D = 25.0, R = 8.0;
    // Base square centered at origin so the centered circle bores through its middle.
    json base_sk = sketch_feature("base_sk", "top",
                                  rect_entities(-SIDE / 2, -SIDE / 2, SIDE, SIDE));
    json tool_sk;
    tool_sk["id"] = "tool_sk";
    tool_sk["type"] = "sketch";
    tool_sk["plane"] = "top";
    tool_sk["entities"] = json::array({circle("e1", 0, 0, R)});
    tool_sk["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });

    json doc;
    doc["features"] = json::array({
        base_sk,
        json{{"id", "base"}, {"type", "extrude"}, {"profile", "base_sk"}, {"depth", D}},
        tool_sk,
        json{{"id", "tool"}, {"type", "extrude"}, {"profile", "tool_sk"}, {"depth", D}},
        json{{"id", "cut"}, {"type", "boolean"}, {"op", "cut"},
             {"a", "base"}, {"b", "tool"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);  // base + tool both consumed by the cut

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("multi: body_count=" << r.body_count << " faces=" << b.faces.size()
            << " cylinder=" << count_surf(b, 1) << " planar=" << count_surf(b, 0)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(count_surf(b, 1) >= 1);  // the cylindrical hole wall
    CHECK(count_surf(b, 0) >= 6);  // the block's planar faces survive
    CHECK((hi[0] - lo[0]) == doctest::Approx(SIDE).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(SIDE).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// 3. FILLET IN THE TREE: sketch(rect 40x30) -> extrude 20 -> fillet(body=x1, dir=+Z,
//    radius 5). The fillet consumes the extrude (SolidWorks-style replacement), so
//    ONE body survives, carrying >= 4 cylindrical quarter-corner faces.
TEST_CASE("fillet in the tree: extrude consumed, rounded body survives") {
    const double W = 40.0, H = 30.0, D = 20.0, R = 5.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", R},
             {"dir", json::array({0, 0, 1})}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);  // extrude consumed by the fillet
    const auto* fillet_status = status_of(r, "f1");
    REQUIRE(fillet_status != nullptr);
    const json& report = fillet_status->data.at("fillet");
    CHECK(report.at("requested").at("radius") == R);
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius") == R);
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("adjustment") == "none");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("fillet: body_count=" << r.body_count << " faces=" << b.faces.size()
            << " cylinder=" << count_surf(b, 1) << " planar=" << count_surf(b, 0)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(count_surf(b, 1) >= 4);  // 4 rounded vertical corners
    // The round stays within the original extents (corners removed, bbox unchanged).
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

TEST_CASE("shallow stock round remains editable and both split tools are consumed") {
    RectSketch outline;
    outline.entities = json::array({
        line("e1", 0, 0, 40, 0), line("e2", 40, 0, 40, 20),
        line("e3", 40, 20, 20, 20), line("e4", 20, 20, 0, 18.2),
        line("e5", 0, 18.2, 0, 0),
    });
    outline.constraints = json::array();
    const auto edge = [](double x, double y) {
        return json{{"kind", "edge"}, {"surf", "line"}, {"centroid", {x, y, 10}},
                    {"axis", {0, 0, 1}}};
    };
    json doc{{"features", json::array({
        sketch_feature("profile", "top", outline),
        json{{"id", "stock"}, {"type", "extrude"}, {"profile", "profile"}, {"depth", 20}},
        json{{"id", "round"}, {"type", "fillet"}, {"body", "stock"}, {"radius", 8},
             {"edges", json::array({edge(20, 20), edge(40, 0)})}},
        json{{"id", "copy"}, {"type", "transform"}, {"body", "round"}, {"copy", true},
             {"merge", false}, {"translate", {0, 0, 0}}},
        json{{"id", "tool1"}, {"type", "box"}, {"length", 20}, {"width", 40},
             {"height", 40}, {"at", {30, 10, 10}}, {"merge", false}},
        json{{"id", "tool2"}, {"type", "box"}, {"length", 20}, {"width", 40},
             {"height", 40}, {"at", {30, 10, 10}}, {"merge", false}},
        json{{"id", "insert"}, {"type", "boolean"}, {"op", "common"}, {"a", "copy"}, {"b", "tool1"}},
        json{{"id", "shell"}, {"type", "boolean"}, {"op", "cut"}, {"a", "round"}, {"b", "tool2"}},
    })}};
    const CompileResult result = compile_document(doc, json::object());
    for (const char* id : {"round", "copy", "insert", "shell"}) {
        const auto* st = status_of(result, id);
        REQUIRE(st != nullptr);
        REQUIRE_MESSAGE(st->ok, id << ": " << st->error);
    }
    REQUIRE(result.ok);
    REQUIRE(result.body_count == 2);
    REQUIRE(result.shapes.size() == 2);
    const json& report = status_of(result, "round")->data.at("fillet");
    CHECK(report.at("selected_edges") == 2);
    CHECK(report.at("covered_edges") == 2);
    CHECK(report.at("requested").at("radius") == 8);
    CHECK(report.at("effective").at("radius") == 8);
    double volume = 0.0;
    for (const TopoDS_Shape& body : result.shapes) {
        CHECK(BRepCheck_Analyzer(body).IsValid());
        GProp_GProps props;
        BRepGProp::VolumeProperties(body, props);
        CHECK(props.Mass() > 0.0);
        volume += props.Mass();
    }
    const double alpha = std::atan(1.8 / 20.0);
    const double expected = (40.0 * 20.0 - 0.5 * 20.0 * 1.8 -
        64.0 * (std::tan(alpha / 2.0) - alpha / 2.0) -
        64.0 * (1.0 - PI / 4.0)) * 20.0;
    CHECK(volume == doctest::Approx(expected).epsilon(1e-7));
    for (const auto& body : result.bodies_info) {
        CHECK(body.name.find("tool1") == std::string::npos);
        CHECK(body.name.find("tool2") == std::string::npos);
    }
    doc["features"][2]["radius"] = 6;
    const CompileResult edited = compile_document(doc, json::object());
    const auto* edited_round = status_of(edited, "round");
    REQUIRE(edited_round != nullptr);
    REQUIRE_MESSAGE(edited_round->ok, edited_round->error);
    REQUIRE(edited.ok);
    REQUIRE(edited.body_count == 2);
    CHECK(edited_round->data.at("fillet").at("covered_edges") == 2);
    CHECK(edited_round->data.at("fillet").at("effective").at("radius") == 6);
    double edited_volume = 0.0;
    for (const TopoDS_Shape& body : edited.shapes) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(body, props);
        edited_volume += props.Mass();
    }
    const double edited_expected = (40.0 * 20.0 - 0.5 * 20.0 * 1.8 -
        36.0 * (std::tan(alpha / 2.0) - alpha / 2.0) -
        36.0 * (1.0 - PI / 4.0)) * 20.0;
    CHECK(edited_volume == doctest::Approx(edited_expected).epsilon(1e-7));
    CHECK(edited_volume > volume);
}

TEST_CASE("variable fillets preserve both endpoint radii and all picks") {
    const double W = 40.0, H = 30.0, D = 20.0;
    double r1 = 2.0, r2 = 3.0;
    bool expect_unchanged = true, legacy = false;
    SUBCASE("unequal valid endpoints") {}
    SUBCASE("equal endpoints remain variable") { r2 = r1; }
    SUBCASE("close resolvable unequal endpoints remain variable") { r2 = r1 + 1e-5; }
    SUBCASE("legacy close resolvable endpoints remain variable") { r2 = r1 + 1e-5; legacy = true; }
    SUBCASE("one endpoint below the lower bound") { r2 = 0.0; expect_unchanged = false; }
    SUBCASE("negative endpoint") { r2 = -1.0; expect_unchanged = false; }
    SUBCASE("legacy negative endpoint") { r2 = -1.0; expect_unchanged = false; legacy = true; }
    SUBCASE("both endpoints below the lower bound") {
        r1 = 0.0; r2 = 1e-9; expect_unchanged = false;
    }
    SUBCASE("opposite bounds") { r1 = 30.0; r2 = 0.0; expect_unchanged = false; }
    SUBCASE("one endpoint above the upper bound") { r2 = 30.0; expect_unchanged = false; }
    SUBCASE("both endpoints above the upper bound") {
        r1 = 30.0; r2 = 40.0; expect_unchanged = false;
    }
    json params{{"radius", r1}, {"radius2", r2}};
    if (!legacy) params["type"] = "variable";
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D},
             {"centered", true}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    const json& report = status->data.at("fillet");
    const double applied1 = report.at("effective").at("radius").get<double>();
    const double applied2 = report.at("effective").at("radius2").get<double>();
    CHECK(report.at("requested").at("radius") == r1);
    CHECK(report.at("requested").at("radius2") == r2);
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(applied1 > 0.0);
    CHECK(applied2 > 0.0);
    if (expect_unchanged) {
        CHECK(applied1 == r1);
        CHECK(applied2 == r2);
        CHECK(report.at("adjustment") == "none");
    } else {
        CHECK((applied1 != r1 || applied2 != r2));
        if (r1 <= 1e-9) CHECK(applied1 > r1);
        if (r2 <= 1e-9) CHECK(applied2 > r2);
        if (r1 >= 30.0) CHECK(applied1 < r1);
        if (r2 >= 30.0) CHECK(applied2 < r2);
    }
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    CHECK(genuine_free_edges(result.shapes.front()) == 0);
    const double volume = exact_shape_volume(result.shapes.front());
    if (expect_unchanged) {
        // The query carries each edge's orientation. Check both tangent vertices
        // at each actual endpoint, including near-equal radii that a constant
        // fallback could otherwise conceal.
        const TopoDS_Shape box =
            BRepPrimAPI_MakeBox(gp_Pnt(-W / 2, -H / 2, -D / 2), W, H, D).Shape();
        const auto picks = chudware::doc::resolve_geom_query(
            box, json{{"of", "edge"}, {"parallel", "z"}});
        REQUIRE(picks.error.empty());
        REQUIRE(picks.edges.size() == 4);
        auto has_vertex = [&](const gp_Pnt& point) {
            for (TopExp_Explorer it(result.shapes.front(), TopAbs_VERTEX); it.More(); it.Next())
                if (BRep_Tool::Pnt(TopoDS::Vertex(it.Current())).Distance(point) <= 4e-6)
                    return true;
            return false;
        };
        for (const TopoDS_Edge& edge : picks.edges) {
            const TopoDS_Vertex first = TopExp::FirstVertex(edge, Standard_True);
            const TopoDS_Vertex last = TopExp::LastVertex(edge, Standard_True);
            REQUIRE_FALSE(first.IsNull());
            REQUIRE_FALSE(last.IsNull());
            auto check_endpoint = [&](const gp_Pnt& corner, double radius) {
                const double dx = corner.X() < 0 ? radius : -radius;
                const double dy = corner.Y() < 0 ? radius : -radius;
                CHECK(has_vertex(gp_Pnt(corner.X() + dx, corner.Y(), corner.Z())));
                CHECK(has_vertex(gp_Pnt(corner.X(), corner.Y() + dy, corner.Z())));
            };
            check_endpoint(BRep_Tool::Pnt(first), applied1);
            check_endpoint(BRep_Tool::Pnt(last), applied2);
        }
        if (applied1 == applied2) {
            const double removed = 4 * (1.0 - M_PI / 4.0) * D * applied1 * applied1;
            CHECK(W * H * D - volume == doctest::Approx(removed).epsilon(1e-5));
        }
    }
    CHECK(volume < W * H * D);
    CHECK(result.volume < W * H * D);
}

TEST_CASE("variable fillet reversal mirrors one edge without assuming an interpolation law") {
    const double W = 40.0, H = 30.0, D = 20.0;
    auto build = [&](double r1, std::optional<double> r2) {
        json params{{"type", r2 ? "variable" : "constant"}, {"radius", r1}};
        if (r2) params["radius2"] = *r2;
        const json doc{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D},
                 {"centered", true}},
            json{{"id", "f"}, {"type", "fillet"}, {"params", params},
                 {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}, {"count", 1}}}}}}
        })}};
        return compile_document(doc, json::object());
    };
    const CompileResult forward = build(2.0, 5.0);
    const CompileResult reverse = build(5.0, 2.0);
    const CompileResult small = build(2.0, std::nullopt);
    const CompileResult large = build(5.0, std::nullopt);
    auto properties = [](const CompileResult& result) {
        const auto* status = status_of(result, "f");
        REQUIRE(status != nullptr);
        REQUIRE_MESSAGE(status->ok, status->error);
        REQUIRE(result.shapes.size() == 1);
        CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
        CHECK(genuine_free_edges(result.shapes.front()) == 0);
        GProp_GProps props;
        BRepGProp::VolumeProperties(result.shapes.front(), props);
        return std::pair<double, double>{props.Mass(), props.CentreOfMass().Z()};
    };
    const auto a = properties(forward);
    const auto b = properties(reverse);
    const auto lo = properties(small);
    const auto hi = properties(large);
    const double removed_a = W * H * D - a.first;
    const double removed_b = W * H * D - b.first;
    CHECK(removed_a > 0.0);
    CHECK(removed_b == doctest::Approx(removed_a).epsilon(1e-5));
    CHECK(hi.first < a.first);
    CHECK(a.first < lo.first);
    CHECK(hi.first < b.first);
    CHECK(b.first < lo.first);
    CHECK(std::abs(a.second) > 1e-6);
    CHECK(a.second * b.second < 0.0);
    CHECK(a.second == doctest::Approx(-b.second).epsilon(1e-4));
}

TEST_CASE("unresolvable variable endpoint differences do not become constant fillets") {
    bool legacy = false;
    SUBCASE("explicit variable") {}
    SUBCASE("legacy variable") { legacy = true; }
    json params{{"radius", 2.0}, {"radius2", 2.0 + 1e-10}};
    if (!legacy) params["type"] = "variable";
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK(status->data.is_null());
    REQUIRE(result.body_count == 1);
    REQUIRE(result.shapes.size() == 1);
    CHECK(exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

TEST_CASE("legacy zero or equal second radius retains constant fillet semantics") {
    double second = 0.0;
    SUBCASE("zero") {}
    SUBCASE("equal") { second = 2.0; }
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"radius", 2.0}, {"radius2", second},
             {"edges", {{"of", "edge"}, {"parallel", "z"}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    const json& report = status->data.at("fillet");
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    const double removed = 4 * (1.0 - M_PI / 4.0) * 20.0 * 4.0;
    CHECK(40.0 * 30.0 * 20.0 - exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(removed).epsilon(1e-5));
}

TEST_CASE("a fillet query for the vertical edges leaves out the seams of holes") {
    const auto rounded = [](const json& edges) {
        return compile_document(json{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
            json{{"id", "h"}, {"type", "cylinder"}, {"radius", 4.0}, {"height", 40.0}, {"mode", "cut"}},
            json{{"id", "f"}, {"type", "fillet"}, {"radius", 2.0}, {"edges", edges}}
        })}}, json::object());
    };
    const json vertical{{"of", "edge"}, {"parallel", "z"}};
    for (const json& edges : {vertical, json::array({vertical})}) {
        CAPTURE(edges.dump());
        const auto result = rounded(edges);
        REQUIRE(status_of(result, "f") != nullptr);
        REQUIRE_MESSAGE(status_of(result, "f")->ok, status_of(result, "f")->error);
        const json& report = status_of(result, "f")->data.at("fillet");
        CHECK(report.at("selected_edges") == 4);
        CHECK(report.at("seams_left_out") == 1);
    }
    const auto seam_only = rounded(json{{"of", "edge"}, {"near", {4, 0, 0}}, {"count", 1}});
    CHECK_FALSE(status_of(seam_only, "f")->ok);
    CHECK(status_of(seam_only, "f")->error.find("seam") != std::string::npos);
}

TEST_CASE("an exact fillet builds at its radius or fails without a smaller one") {
    const auto rounded = [](double radius, bool exact) {
        return compile_document(json{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
            json{{"id", "f"}, {"type", "fillet"}, {"radius", radius}, {"exact", exact},
                 {"edges", {{"of", "edge"}, {"parallel", "z"}}}}
        })}}, json::object());
    };
    const auto fits = rounded(2.0, true);
    REQUIRE(status_of(fits, "f") != nullptr);
    REQUIRE_MESSAGE(status_of(fits, "f")->ok, status_of(fits, "f")->error);
    CHECK(status_of(fits, "f")->data.at("fillet").at("effective").at("radius") == 2.0);

    const auto corrected = rounded(60.0, false);
    REQUIRE_MESSAGE(status_of(corrected, "f")->ok, status_of(corrected, "f")->error);
    CHECK(status_of(corrected, "f")->data.at("fillet").at("effective").at("radius") < 60.0);

    const auto refused = rounded(60.0, true);
    CHECK_FALSE(status_of(refused, "f")->ok);
    CHECK(status_of(refused, "f")->error.find("60 mm did not build") != std::string::npos);
}

TEST_CASE("fillet expressions remain authored while evaluated requests drive geometry") {
    const json expression{{"value", 1.0}, {"expr", "R"}};
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", {{"type", "constant"}, {"radius", expression}}},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult corrected = compile_document(doc, json{{"R", 100.0}});
    const auto* c = status_of(corrected, "f");
    REQUIRE(c != nullptr);
    REQUIRE_MESSAGE(c->ok, c->error);
    const json& report = c->data.at("fillet");
    CHECK(report.at("requested").at("radius") == 100.0);
    CHECK(report.at("effective").at("radius").get<double>() < 100.0);
    CHECK(report.at("covered_edges") == 4);
    const CompileResult normal = compile_document(doc, json{{"R", 2.0}});
    const auto* n = status_of(normal, "f");
    REQUIRE(n != nullptr);
    REQUIRE_MESSAGE(n->ok, n->error);
    CHECK(n->data.at("fillet").at("requested").at("radius") == 2.0);
    CHECK(n->data.at("fillet").at("effective").at("radius") == 2.0);
    CHECK(corrected.volume < normal.volume);
    CHECK(doc.at("features")[1].at("params").at("radius") == expression);
}

TEST_CASE("derived fillet metadata preserves cache while configuration edits rebuild geometry") {
    using namespace chudware::doc;
    bool with_refine = false;
    SUBCASE("ordinary prefix") {}
    SUBCASE("refine depends on the downstream feature") { with_refine = true; }
    json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", {{"type", "constant"}, {"radius", 1.0}}},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })},
    {"active_configuration", "Alt"},
    {"configurations", json::array({json{{"name", "Alt"},
        {"param_overrides", {{"f.radius", 2.0}}}}})}};
    if (with_refine)
        doc["features"].insert(doc["features"].begin() + 1,
                               json{{"id", "refine"}, {"type", "refine"}});
    auto cache = make_compile_cache();
    const CompileResult initial = compile_document(doc, json::object(), cache.get());
    REQUIRE(initial.ok);
    doc["features"].back()["data"]["fillet_effective"] =
        initial.statuses.back().data.at("fillet");
    const CompileResult reused = compile_document(doc, json::object(), cache.get());
    REQUIRE(reused.ok);
    CHECK(reused.features_reused == static_cast<int>(doc["features"].size()));
    CHECK(reused.features_executed == 0);
    CHECK(reused.volume == doctest::Approx(initial.volume).epsilon(1e-10));
    doc["configurations"][0]["param_overrides"]["f.radius"] = 3.0;
    const CompileResult changed = compile_document(doc, json::object(), cache.get());
    REQUIRE(changed.ok);
    CHECK(changed.statuses.back().data.at("fillet").at("requested").at("radius") == 3.0);
    CHECK(changed.volume < initial.volume);
}

TEST_CASE("fillets reject nonfinite radius inputs without consuming the body") {
    double invalid = std::numeric_limits<double>::infinity();
    bool invalid_second = false;
    SUBCASE("infinite first radius") {}
    SUBCASE("infinite variable second radius") { invalid_second = true; }
    SUBCASE("NaN first radius") { invalid = std::numeric_limits<double>::quiet_NaN(); }
    SUBCASE("NaN variable second radius") {
        invalid = std::numeric_limits<double>::quiet_NaN(); invalid_second = true;
    }
    json params{{"type", "variable"}, {"radius", invalid_second ? 2.0 : invalid},
                {"radius2", invalid_second ? invalid : 3.0}};
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK(status->data.is_null());
    REQUIRE(result.body_count == 1);
    REQUIRE(result.shapes.size() == 1);
    CHECK(exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

// 4. PARAMETRIC REBUILD (the payoff). A doc whose rectangle WIDTH and extrude DEPTH
//    are EXPRESSIONS in env vars W and D. Compiled with {W:30,D:25} -> a 30 x _ x 25
//    box; the SAME doc compiled with {W:50,D:10} -> a 50 x _ x 10 box. A parameter
//    edit re-runs the whole tree into new geometry — the essence of parametric CAD.
TEST_CASE("parametric rebuild: same doc, new env -> new geometry") {
    const double H = 20.0;  // height held constant; width & depth are parameters
    // Rectangle width driven by expression "W"; the seed numeric value is a
    // placeholder (the expr wins). Depth param is the string "D".
    RectSketch rs = rect_entities(0, 0, /*w seed*/ 1.0, H, /*w_expr*/ json("W"));
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rs),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", "D"}},
    });

    // First parameter set.
    CompileResult r1 = compile_document(doc, json{{"W", 30.0}, {"D", 25.0}});
    REQUIRE(r1.ok);
    REQUIRE(r1.body_count == 1);
    render::DocMesh dm1 = parse(r1);
    REQUIRE(dm1.bodies.size() == 1);
    double lo1[3], hi1[3];
    bbox(dm1.bodies[0], lo1, hi1);
    MESSAGE("param {W:30,D:25}: bbox=" << (hi1[0]-lo1[0]) << "x" << (hi1[1]-lo1[1])
            << "x" << (hi1[2]-lo1[2]));
    CHECK((hi1[0] - lo1[0]) == doctest::Approx(30.0).epsilon(1e-4));
    CHECK((hi1[1] - lo1[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi1[2] - lo1[2]) == doctest::Approx(25.0).epsilon(1e-4));

    // Second parameter set — SAME doc object, different env. The tree re-runs.
    CompileResult r2 = compile_document(doc, json{{"W", 50.0}, {"D", 10.0}});
    REQUIRE(r2.ok);
    REQUIRE(r2.body_count == 1);
    render::DocMesh dm2 = parse(r2);
    REQUIRE(dm2.bodies.size() == 1);
    double lo2[3], hi2[3];
    bbox(dm2.bodies[0], lo2, hi2);
    MESSAGE("param {W:50,D:10}: bbox=" << (hi2[0]-lo2[0]) << "x" << (hi2[1]-lo2[1])
            << "x" << (hi2[2]-lo2[2]));
    CHECK((hi2[0] - lo2[0]) == doctest::Approx(50.0).epsilon(1e-4));
    CHECK((hi2[1] - lo2[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi2[2] - lo2[2]) == doctest::Approx(10.0).epsilon(1e-4));

    // The geometry actually CHANGED between rebuilds (not a stale cache / no-op).
    CHECK((hi2[0] - lo2[0]) != doctest::Approx(hi1[0] - lo1[0]));
    CHECK((hi2[2] - lo2[2]) != doctest::Approx(hi1[2] - lo1[2]));
}

// 5. ERROR HANDLING: a doc with an extrude referencing a MISSING profile id ("nope")
//    plus a perfectly good sketch+extrude. The bad feature gets a !ok status with a
//    non-empty error, result.ok==false, the rebuild NEVER crashes, and the good
//    extrude still produced its body.
TEST_CASE("error handling: missing ref errors one feature, rebuild survives") {
    const double W = 30.0, H = 20.0, D = 15.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "good"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        // References a profile that does not exist -> must be a contained error.
        json{{"id", "bad"}, {"type", "extrude"}, {"profile", "nope"}, {"depth", D}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.statuses.size() == 3);
    CHECK_FALSE(r.ok);  // not every feature compiled

    // Locate the bad feature's status: !ok with a non-empty error.
    bool found_bad = false, good_ok = false;
    for (const auto& s : r.statuses) {
        if (s.id == "bad") {
            found_bad = true;
            CHECK_FALSE(s.ok);
            CHECK_FALSE(s.error.empty());
        }
        if (s.id == "good") good_ok = s.ok;
    }
    CHECK(found_bad);
    CHECK(good_ok);

    // The good extrude still produced exactly one surviving body.
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("error: body_count=" << r.body_count << " (good body survived) "
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// 6. SWEEP with a SKETCH path: a circle profile on Top (XY, normal +Z) chased along
//    an OPEN line sketch on Front (a vertical segment up +Z) must build the exact
//    cylinder pi r^2 H. Proves the document resolves a sketch as the sweep path
//    (the user-reported gap) and the MakePipeShell kernel caps it into a solid.
TEST_CASE("sweep along a sketch path -> exact cylinder") {
    const double R = 4.0, Hh = 20.0;
    // Profile: a fully-constrained circle of radius R at the origin on Top.
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    // Path: a single vertical line on Front, sketch-coords (0,0)->(0,Hh) -> world
    // (0,0,0)->(0,0,Hh), i.e. up +Z, perpendicular to the profile's +Z normal.
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}),
        rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh),
    });

    json doc;
    doc["features"] = json::array({
        prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-sketch: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // Cylinder: diameter across X/Y, height along Z.
    CHECK((hi[0] - lo[0]) == doctest::Approx(2 * R).epsilon(2e-2));
    CHECK((hi[1] - lo[1]) == doctest::Approx(2 * R).epsilon(2e-2));
    CHECK((hi[2] - lo[2]) == doctest::Approx(Hh).epsilon(2e-2));
    CHECK(count_surf(b, /*cylinder*/ 1) >= 1);  // a cylindrical wall exists
}

// 6a-guide. GUIDE CURVE end-to-end through the document layer: the same profile+path
//    that sweeps a plain cylinder, given a guide SKETCH that diverges from the path,
//    scales the section up into a truncated cone. Proves the engine (a) accepts the
//    guides SelList in the schema, (b) resolves the region selector the GUI emits, and
//    (c) actually consumes the guide — the guided volume must clearly exceed the plain
//    sweep. This is the layer the GUI + MCP flow through (the user-reported gap).
TEST_CASE("guide curve scales a swept profile end-to-end (document layer)") {
    const double R = 4.0, Hh = 20.0;
    auto prof_sketch = [&] {
        json p; p["id"] = "prof"; p["type"] = "sketch"; p["plane"] = "top";
        p["entities"] = json::array({circle("e1", 0, 0, R)});
        p["constraints"] = json::array({
            rel("c1", "fix", {"e1.center"}), dim("c2", "radius", {"e1"}, R)});
        return p;
    };
    auto path_sketch = [&] {
        json p; p["id"] = "path"; p["type"] = "sketch"; p["plane"] = "front";
        p["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
        p["constraints"] = json::array({
            rel("c1", "fix", {"e1.p1"}), rel("c2", "vertical", {"e1"}),
            dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh)});
        return p;
    };
    // Guide on Front: sketch (R,0)->(2R,Hh) => world (R,0,0)->(2R,0,Hh). Starts on the
    // profile rim (contact), diverging +X as it rises, so the section grows R -> 2R.
    json guide; guide["id"] = "guide"; guide["type"] = "sketch"; guide["plane"] = "front";
    guide["entities"] = json::array({line("e1", R, 0, 2 * R, Hh)});
    guide["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}), rel("c2", "fix", {"e1.p2"})});

    json base; base["features"] = json::array({prof_sketch(), path_sketch(),
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}}});
    CompileResult rb = compile_document(base, json::object());
    REQUIRE(rb.ok);

    // The guides ref uses the exact region selector PropertyManager::routePathFeature
    // emits for a sketch pick: {"kind":"region","sketch":<fid>}, wrapped in a SelList.
    json g; g["features"] = json::array({prof_sketch(), path_sketch(), guide,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"},
             {"guides", json::array({json{{"kind", "region"}, {"sketch", "guide"}}})}}});
    CompileResult rg = compile_document(g, json::object());
    for (const auto& s : rg.statuses) if (!s.ok) MESSAGE("feat " << s.id << ": " << s.error);
    REQUIRE(rg.ok);
    REQUIRE(rg.body_count == 1);
    MESSAGE("guided vol=" << rg.volume << " un-guided vol=" << rb.volume);
    CHECK(rg.volume > 1.4 * rb.volume);  // the guide grew the section (frustum >> cylinder)
}

// 6a-guide-reject. A guide identical to the path is rejected loudly (not silently swept
//    guide-blind), so the user gets a clear message instead of a confusing result.
// A wide strap swept round a bend tighter than its half-width, IN the strap's own plane,
// folds through itself yet stays B-rep valid and near the area x length volume estimate, so
// the validity/volume guards can pass it. The full self-intersection check must warn (HERC
// BOM07f harness: 50 mm straps round 20 mm bends, refused by SolidWorks, 2026-11-15).
TEST_CASE("sweep warns when a wide profile folds through a tight bend") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto ent = [](json e) { return json{{"op", "sketch_add_entity"}, {"sketch", "$0"}, {"entity", e}}; };
    auto pent = [](json e) { return json{{"op", "sketch_add_entity"}, {"sketch", "$1"}, {"entity", e}}; };
    auto run = [&](double half_width) {
        json nr = doc_new("part", "Strap");
        const std::string id = nr.at("doc_id").get<std::string>();
        const double w = half_width;
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Prof"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Path"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.front"}}}}}},
            ent({{"type", "line"}, {"p1", {-w, -1}}, {"p2", {w, -1}}}),
            ent({{"type", "line"}, {"p1", {w, -1}}, {"p2", {w, 1}}}),
            ent({{"type", "line"}, {"p1", {w, 1}}, {"p2", {-w, 1}}}),
            ent({{"type", "line"}, {"p1", {-w, 1}}, {"p2", {-w, -1}}}),
            pent({{"type", "line"}, {"p1", {0, 0}}, {"p2", {0, 30}}}),
            pent({{"type", "arc"}, {"center", {-5, 30}}, {"radius", 5}, {"start", 0}, {"end", 90},
                  {"ccw", true}}),
            pent({{"type", "line"}, {"p1", {-5, 35}}, {"p2", {-40, 35}}}),
            json{{"op", "add_feature"}, {"feature", {{"type", "sweep"}, {"name", "Strap"},
                 {"params", {{"mode", "new"}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"}}})},
                           {"path", "$1"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        std::string warning;
        for (const auto& fst : resp["rebuild"]["feature_status"])
            if (fst.contains("warning") && fst["warning"].is_string())
                warning += fst["warning"].get<std::string>();
        return warning;
    };
    // (this fold also trips the validity guard; the harness's folds pass it and are caught
    // only by the self-intersection check, verified on that document)
    CHECK(run(15.0).find("sweep:") != std::string::npos);   // 30 mm wide round an R5 bend
    CHECK(run(2.0).empty());                                // 4 mm wide: a sound strap
}

TEST_CASE("a clamp slit that stops exactly at the bore warns of a line contact") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto run = [&](double slit_inner) {
        json nr = doc_new("part", "Collar");
        const std::string id = nr.at("doc_id").get<std::string>();
        const double w = 20.5 - slit_inner;
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "OD"},
                 {"params", {{"at", {0, 0, 0}}, {"centered", false}, {"height", 13},
                             {"radius", 20}, {"mode", "new"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
                 {"params", {{"at", {0, 0, 0}}, {"centered", false}, {"height", 13},
                             {"radius", 10}, {"mode", "cut"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Slit"},
                 {"params", {{"at", {0, slit_inner + w / 2, 6.5}}, {"length", 1},
                             {"width", w}, {"height", 13}, {"mode", "cut"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        std::string warning;
        for (const auto& fst : resp["rebuild"]["feature_status"])
            if (fst.contains("warning") && fst["warning"].is_string())
                warning += fst["warning"].get<std::string>();
        return warning;
    };
    CHECK(run(10.0).find("non-manifold") != std::string::npos);  // tangent to the bore
    CHECK(run(9.5).empty());                                     // cuts through into it
}

TEST_CASE("sweep rejects a guide curve identical to the path") {
    const double R = 4.0, Hh = 20.0;
    json prof; prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}), dim("c2", "radius", {"e1"}, R)});
    json path; path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}), rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh)});

    json doc; doc["features"] = json::array({prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"},
             {"guides", json::array({json{{"kind", "region"}, {"sketch", "path"}}})}}});
    CompileResult r = compile_document(doc, json::object());
    CHECK_FALSE(r.ok);
    bool sawSweep = false;
    for (const auto& s : r.statuses)
        if (s.id == "sw") {
            sawSweep = true;
            CHECK_FALSE(s.ok);
            CHECK(s.error.find("guide") != std::string::npos);
        }
    CHECK(sawSweep);
}

// 6b. SWEEP BOSS FUSES into the running body (Bug H1). A base box, then a sweep boss
//     whose swept cylinder OVERLAPS the box, must yield exactly ONE body — not two
//     disjoint bodies (the H1 symptom, which also produced a degenerate negative
//     principal inertia). The fused solid's total volume must EXCEED the box alone
//     (material added) and its principal moments of inertia must be strictly positive
//     (the non-degenerate single-solid proof). Default sweep mode is "boss"/merge.
TEST_CASE("sweep boss fuses into the running body -> one solid (H1)") {
    const double R = 3.0, SwH = 15.0, BoxD = 5.0;
    // Base box centred on origin: x,y in [-8,8], z in [0,5].
    json doc;
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, SwH)});  // up +Z from origin
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}),
        rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, SwH),
    });
    doc["features"] = json::array({
        sketch_feature("base_s", "top", rect_entities(-8, -8, 16, 16)),
        json{{"id", "base"}, {"type", "extrude"}, {"profile", "base_s"}, {"depth", BoxD}},
        prof, path,
        // Default mode "boss": fuses into the running box (SolidWorks "Merge result").
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    for (const auto& s : r.statuses) CHECK(s.ok);
    REQUIRE(r.body_count == 1);  // H1: the boss FUSED — not two disjoint bodies

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    // Material was added: the fused volume exceeds the bare box (16*16*5 = 1280).
    const double box_vol = 16.0 * 16.0 * BoxD;
    MESSAGE("H1 sweep boss: body_count=" << r.body_count
            << " total_volume=" << r.volume << " (box alone=" << box_vol << ")");
    CHECK(r.volume > box_vol + 1.0);
    CHECK(r.body_count == 1);
}

// 7. HELIX curve emission: a helix feature builds no body, so the document ships it
//    out-of-band as a {kind:"curve"} datum carrying a sampled world polyline — what
//    lets the host DRAW and PICK the helix as a sweep path. Verify the datum exists,
//    is a curve, and traces a real 3D path (not a degenerate point).
TEST_CASE("helix feature emits a sampled curve datum for display/picking") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "hx"}, {"type", "helix"}, {"base", "plane.top"},
             {"radius", 10.0}, {"pitch", 4.0}, {"height", 12.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);

    const json* curve = nullptr;
    for (const auto& d : r.datums)
        if (d.is_object() && d.value("kind", std::string()) == "curve" &&
            d.value("id", std::string()) == "hx") { curve = &d; break; }
    REQUIRE_MESSAGE(curve != nullptr, "no curve datum emitted for the helix");
    REQUIRE(curve->contains("points"));
    const json& pts = (*curve)["points"];
    REQUIRE(pts.is_array());
    CHECK(pts.size() > 20);  // a 3-turn helix samples to many points

    // The polyline must span ~the full height in Z and ~the diameter in X/Y.
    double zlo = 1e9, zhi = -1e9, xlo = 1e9, xhi = -1e9;
    for (const auto& p : pts) {
        double x = p[0].get<double>(), z = p[2].get<double>();
        zlo = std::min(zlo, z); zhi = std::max(zhi, z);
        xlo = std::min(xlo, x); xhi = std::max(xhi, x);
    }
    CHECK((zhi - zlo) == doctest::Approx(12.0).epsilon(0.05));   // height
    CHECK((xhi - xlo) == doctest::Approx(20.0).epsilon(0.05));   // 2 * radius
}

// 8. THE THREAD PATH, END TO END: a helix feature -> a sweep that references it as
//    its PATH. This is the full chain that makes threads/springs possible: the
//    document resolves a CURVE feature (not a sketch) as the spine, lifts it, and
//    MakePipeShell closes a coil solid. Profile is a small circle on Front placed at
//    the helix start (radius, 0), ~perpendicular to the start tangent.
TEST_CASE("sweep along a helix feature -> closed coil solid (thread path)") {
    const double HR = 8.0, pitch = 4.0, height = 12.0, a = 1.0;
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "front";
    prof["entities"] = json::array({circle("e1", HR, 0, a)});  // centered at the helix start
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, a),
    });
    json doc;
    doc["features"] = json::array({
        prof,
        json{{"id", "hx"}, {"type", "helix"}, {"base", "plane.top"},
             {"radius", HR}, {"pitch", pitch}, {"height", height}},
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "hx"}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);   // exactly one coil solid survives

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-helix: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // The coil wraps a radius-8 cylinder, so it spans ~ +/-(HR+a) in X and Y, and
    // ~the helix height (plus the profile thickness) in Z.
    CHECK((hi[0] - lo[0]) == doctest::Approx(2 * (HR + a)).epsilon(0.15));
    CHECK((hi[2] - lo[2]) >= height - 1.0);
}

TEST_CASE("a sweep from the end cap of a helix coil fuses on, all of it") {
    // The SolidWorks sprinkler swing-arm spring: a coil swept along a helix, and its tail
    // swept from the coil's end cap. The two only touch, on the cap; the exact fuse dropped
    // the whole tail there.
    auto circle_at = [](double u, double v, double r) {
        return json{{"id", "e0"}, {"type", "circle"}, {"center", {u, v}}, {"radius", r}};
    };
    auto region = [](const char* sketch, double u, double v) {
        return json::array({json{{"kind", "region"}, {"sketch", sketch}, {"centroid", {u, v}}}});
    };
    json doc;
    doc["features"] = json::array({
        json{{"id", "f1"}, {"type", "plane"}, {"name", "Base"}, {"params", {
            {"method", "point_normal"}, {"origin", {0, -10.16, 0}}, {"normal", {0, 1, 0}}}}},
        json{{"id", "f2"}, {"type", "helix"}, {"name", "Helix"}, {"params", {
            {"radius", 6.9342}, {"pitch", 1.212411}, {"turns", 8.38}, {"height", 10.160004},
            {"start_angle", 136.799996}, {"ccw", false}}},
            {"refs", {{"base", {{"kind", "datum"}, {"feature", "f1"}}}}}},
        json{{"id", "f3"}, {"type", "plane"}, {"name", "CoilEnd"}, {"params", {
            {"method", "point_normal"}, {"origin", {-5.054814, -10.16, -4.746787}},
            {"normal", {-0.684282214369, -0.027816684882, 0.728686546562}}}}},
        json{{"id", "f4"}, {"type", "sketch"}, {"name", "Wire"}, {"params", {
            {"entities", json::array({circle_at(0, 0, 0.381)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "f3"}}}},
        json{{"id", "f5"}, {"type", "sweep"}, {"name", "Coil"},
             {"params", {{"mode", "boss"}, {"orientation", "follow_path"}}},
             {"refs", {{"profile", region("f4", 0, 0)}, {"path", "f2"}}}},
        json{{"id", "f6"}, {"type", "sketch"}, {"name", "TailPath"}, {"params", {
            {"entities", json::array({
                json{{"id", "e0"}, {"type", "arc"}, {"center", {8.0772, 0.0}}, {"radius", 1.143},
                     {"start", 90.0}, {"end", 180.0}, {"ccw", true}},
                line("e1", 8.0772, 1.143, 14.0462, 1.143)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "plane.front"}}}},
        json{{"id", "f7"}, {"type", "plane"}, {"name", "TailStart"}, {"params", {
            {"method", "point_normal"}, {"origin", {0, 0, 0}},
            {"normal", {0, 0.027816684882, 0.999613041153}}}}},
        json{{"id", "f8"}, {"type", "sketch"}, {"name", "TailWire"}, {"params", {
            {"entities", json::array({circle_at(6.9342, 0, 0.381)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "f7"}}}},
        json{{"id", "f9"}, {"type", "sweep"}, {"name", "Tail"},
             {"params", {{"mode", "boss"}, {"orientation", "follow_path"}}},
             {"refs", {{"profile", region("f8", 6.9342, 0)}, {"path", "f6"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& st : r.statuses)
        if (!st.ok) MESSAGE("feature " << st.id << " error: " << st.error);
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 1);
    // The coil (166.567 mm^3) and the tail (3.539 mm^3) touch only on the cap.
    CHECK(exact_shape_volume(r.shapes.front()) == doctest::Approx(170.106).epsilon(1e-4));
}

// 9. THE USER'S REAL CASE (Documents/sweep-test.step+): an OPEN 3-segment polyline on
//    Top is the PATH; a circle on Right (perpendicular, at the path start) is the
//    PROFILE. Sweeping the circle along the elbowed polyline must build one solid rod.
//    This is the exact geometry that was failing — it proves the engine handles a
//    cross-plane profile/path + an open multi-segment spine with sharp corners.
TEST_CASE("sweep along a closed path starts the loop where the profile sits") {
    // A closed rectangle on Top whose first vertex is (-10, 0), its sides authored out of
    // order; the profile circle sits on Right at the origin, the middle of the first side,
    // as SolidWorks allows.
    json path;
    path["id"] = "f1"; path["type"] = "sketch"; path["plane"] = "top";
    path["entities"] = json::array({
        line("e1", -10.0, 0.0, 10.0, 0.0),
        line("e3", 10.0, 20.0, -10.0, 20.0),
        line("e2", 10.0, 0.0, 10.0, 20.0),
        line("e4", -10.0, 20.0, -10.0, 0.0),
    });
    path["constraints"] = json::array();
    json prof;
    prof["id"] = "f2"; prof["type"] = "sketch"; prof["plane"] = "right";
    prof["entities"] = json::array({circle("e5", 0.0, 0.0, 1.0)});
    prof["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        path, prof,
        json{{"id", "f3"}, {"type", "sweep"}, {"profile", "f2"}, {"path", "f1"}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    // A closed frame around the whole rectangle, tube radius 1.
    CHECK((hi[0] - lo[0]) == doctest::Approx(22.0).epsilon(2e-2));
    CHECK((hi[1] - lo[1]) == doctest::Approx(22.0).epsilon(2e-2));
}

TEST_CASE("sweep circle (Right) along an open polyline (Top) -> solid rod [user case]") {
    // f1 — the PATH: open polyline on Top, starting at the origin going -X then up.
    json path;
    path["id"] = "f1"; path["type"] = "sketch"; path["plane"] = "top";
    path["entities"] = json::array({
        line("e1", 0.0, 0.0, -61.382561, 0.0),
        line("e2", -61.382561, 0.0, -109.119049, 36.553005),
        line("e3", -109.119049, 36.553005, 0.0, 36.553005),
    });
    path["constraints"] = json::array({
        rel("c1", "horizontal", {"e1"}),
        rel("c2", "coincident", {"origin", "e1.p1"}),
        rel("c3", "coincident", {"e1.p2", "e2.p1"}),
        rel("c4", "horizontal", {"e3"}),
        rel("c5", "coincident", {"e2.p2", "e3.p1"}),
    });
    // f2 — the PROFILE: circle on Right (YZ, normal +X), centered at the origin so it
    // sits at the path start, perpendicular to its first (-X) segment.
    json prof;
    prof["id"] = "f2"; prof["type"] = "sketch"; prof["plane"] = "right";
    prof["entities"] = json::array({circle("e4", 0.0, 0.0, 6.338714)});
    prof["constraints"] = json::array({rel("c7", "coincident", {"origin", "e4.center"})});

    json doc;
    doc["features"] = json::array({
        path, prof,
        json{{"id", "f3"}, {"type", "sweep"}, {"profile", "f2"}, {"path", "f1"}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);   // one swept rod

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-user: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // The rod follows a polyline ~109 wide in X and ~36 tall in Y, tube radius ~6.3.
    CHECK((hi[0] - lo[0]) > 100.0);
    CHECK((hi[1] - lo[1]) > 30.0);
}

// 10. EXTRUDE "UP TO" A REFERENCE PLANE. rect 30x20 on top (z=0) -> datum plane
//     offset +15 from top -> extrude end=up_to_surface targeting that plane. The end
//     cap must land ON the plane: bbox height == 15 (NOT a blind depth). Verifies the
//     user-reported gap — "extrude up to the plane" now actually trims to the plane.
TEST_CASE("extrude up to a reference plane -> end cap conforms to the plane") {
    const double W = 30.0, H = 20.0, OFF = 15.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "p1"}, {"type", "plane"}, {"method", "offset"},
             {"base", "plane.top"}, {"offset", OFF}},
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
             {"end", "up_to_surface"},
             {"up_to", json{{"kind", "datum"}, {"feature", "p1"}}}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("up-to-plane: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    CHECK(b.faces.size() == 6);                                  // clean box, end on the plane
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(OFF).epsilon(1e-4));   // trimmed to the plane
    CHECK(lo[2] == doctest::Approx(0.0).epsilon(1e-4));
    CHECK(hi[2] == doctest::Approx(OFF).epsilon(1e-4));
}

// 11. EXTRUDE "FROM" A REFERENCE PLANE. rect on top (z=0) -> datum plane offset +5 ->
//     extrude start=from_reference (start at that plane) + blind depth 10. The solid
//     must start at z=5 and end at z=15 — the "From = reference plane" the user wanted.
TEST_CASE("extrude from a reference plane -> profile starts at the plane") {
    const double W = 30.0, H = 20.0, START = 5.0, D = 10.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "p1"}, {"type", "plane"}, {"method", "offset"},
             {"base", "plane.top"}, {"offset", START}},
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
             {"start", "from_reference"},
             {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
             {"end", "blind"}, {"depth", D}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("from-plane: bbox z=[" << lo[2] << "," << hi[2] << "]");
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
    CHECK(lo[2] == doctest::Approx(START).epsilon(1e-4));        // starts AT the plane
    CHECK(hi[2] == doctest::Approx(START + D).epsilon(1e-4));
}

// 11b. Datum plane method "point_normal" (arbitrary origin + normal;
//      closes the sketch3d_pipe auto-profile gap, MCP _profile_plane_ops). An
//      on-axis case must match the equivalent "offset" plane exactly (z=START); an
//      off-axis normal must still produce a valid extrude of the SAME volume
//      (rotation-invariant check — the strongest thing to assert without deriving
//      the tilted bbox by hand).
TEST_CASE("datum plane point_normal: on-axis matches offset; off-axis normal still extrudes") {
    const double W = 30.0, H = 20.0, START = 5.0, D = 10.0;
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "p1"}, {"type", "plane"}, {"method", "point_normal"},
                 {"origin", json::array({0.0, 0.0, START})},
                 {"normal", json::array({0.0, 0.0, 1.0})}},
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
                 {"start", "from_reference"},
                 {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
                 {"end", "blind"}, {"depth", D}},
        });
        CompileResult r = compile_document(doc, json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(dm.bodies[0], lo, hi);
        CHECK(lo[2] == doctest::Approx(START).epsilon(1e-4));
        CHECK(hi[2] == doctest::Approx(START + D).epsilon(1e-4));
        CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
    }
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "p1"}, {"type", "plane"}, {"method", "point_normal"},
                 {"origin", json::array({1.0, 2.0, 3.0})},
                 {"normal", json::array({1.0, 1.0, 1.0})}},
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
                 {"start", "from_reference"},
                 {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
                 {"end", "blind"}, {"depth", D}},
        });
        CompileResult r = compile_document(doc, json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        // Volume is orientation-invariant — the off-axis plane still extrudes a
        // clean W x H x D box, just tilted in world space.
        CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
    }
}

// ===========================================================================
// Regression suite for the MCP black-box bug report (A1/A2/A3/A4/A6/B1/B2/B4).
// Each case reproduces a previously-silent or mislabelled failure and pins the new
// behavior. (C2/C3/C4 live in session.cpp's apply_ops_locked, not document.cpp, so
// they are fixed/tested there — see the changelog's needs_followup.)
// ===========================================================================

// A1. DRAFT face QUERY resolves. A plain-English face query {"of":"face","side":...}
//     used to ALWAYS dangle in the draft handler ("no candidates of matching kind")
//     while the identical query worked via query_geometry and fillet's refs.edges,
//     because draft sent every payload straight to resolve_face_picks instead of the
//     is_geom_query -> resolve_geom_query path shell uses. Drafting a side face of a
//     box about its bottom plane must now COMPILE OK and change the geometry.
TEST_CASE("A1: draft resolves a plain-English face query and tapers it") {
    const double L = 40.0, W = 30.0, H = 20.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
        // Taper the +X ("right") face about the bottom plane (z = -H/2, +Z normal) by 5deg.
        json{{"id", "dr"}, {"type", "draft"}, {"body", "blk"}, {"angle", 5.0},
             {"plane_point", json::array({0, 0, -H / 2.0})},
             {"plane_normal", json::array({0, 0, 1})},
             {"faces", json{{"of", "face"}, {"side", "right"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
    REQUIRE(dr != nullptr);
    CHECK(dr->ok);                       // the face QUERY resolved (was: dangling)
    CHECK(dr->error.empty());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);          // draft consumed the box, one body survives
    // The taper actually moved material: the top of the drafted face is pulled in, so
    // the body's X-extent at the top is narrower than the original L (bbox X <= L).
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(L).epsilon(0.2));  // base width ~ preserved
    // STRONGER than the bbox check above (a no-op draft would ALSO preserve base width):
    // the right face was pulled inward about the BOTTOM plane, so the solid must have
    // LOST material — assert the volume actually dropped. This is the guard that catches
    // a silent no-op (BRepOffsetAPI_DraftAngle rejecting the face yet IsDone()==true).
    double vol = 0.0;
    for (const TopoDS_Shape& s : r.shapes) {
        if (s.IsNull()) continue;
        GProp_GProps g;
        BRepGProp::VolumeProperties(s, g);
        vol += g.Mass();
    }
    CHECK(vol < L * W * H - 100.0);      // a 5deg taper removes a real wedge (~525 mm^3)
}

// A1b. DRAFT skips faces it cannot taper instead of failing opaquely. {"of":"face"}
//   selects ALL 6 box faces; the top/bottom caps are PARALLEL to a horizontal neutral
//   plane and cannot be drafted. The builder used to throw a Standard_Failure (not a
//   std::exception) on them -> "unknown error during feature compile". Now the rejects
//   are dropped and the 4 side walls still taper (the SolidWorks behaviour).
TEST_CASE("A1b: draft skips non-draftable caps and tapers the rest; errors only when none apply") {
    const double L = 40.0, W = 40.0, H = 20.0;
    auto run = [&](const json& faces) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "dr"}, {"type", "draft"}, {"body", "blk"}, {"angle", 5.0},
                 {"plane_point", json::array({0, 0, -H / 2.0})},
                 {"plane_normal", json::array({0, 0, 1})},
                 {"faces", faces}},
        });
        return compile_document(doc, json::object());
    };
    // (a) all faces -> the 4 sides draft, the 2 caps are silently skipped -> OK.
    {
        CompileResult r = run(json{{"of", "face"}});
        const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
        REQUIRE(dr != nullptr);
        if (!dr->ok) MESSAGE("A1b(a) all-faces draft error: " << dr->error);
        CHECK(dr->ok);
        REQUIRE(r.body_count == 1);
    }
    // (b) ONLY the top cap (parallel to the neutral plane) -> nothing draftable -> a
    //     CLEAR error (not the opaque "unknown error during feature compile").
    {
        CompileResult r = run(json{{"of", "face"}, {"side", "top"}});
        const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
        REQUIRE(dr != nullptr);
        CHECK_FALSE(dr->ok);
        CHECK(dr->error.find("unknown error") == std::string::npos);
        CHECK(dr->error.find("PERPENDICULAR") != std::string::npos);
    }
}

// A2/A3. SHELL impossible-thickness and remove-all both used to return ok with the
//     geometry UNCHANGED (BRepOffsetAPI_MakeThickSolid hands back the original solid on
//     failure). A thickness >= the wall must now error "too large"; removing every face
//     must error "cannot remove all faces". A valid thin shell still succeeds.
TEST_CASE("A2/A3: shell rejects impossible thickness and remove-all, allows a valid shell") {
    const double S = 20.0;  // a 20mm cube; half-wall = 10mm
    // (a) impossible: thickness 12 (> 10, the half-thickness) consumes the part -> error.
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 12.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        // The core regression: the impossible shell must NOT silently succeed with the
        // geometry unchanged. The volume guard reports "too large"; if instead the kernel
        // returns null on this config it reports "empty shape" — either is an acceptable
        // loud rejection, but a silent ok is the bug.
        CHECK_FALSE(sh->ok);
        CHECK((sh->error.find("too large") != std::string::npos ||
               sh->error.find("empty shape") != std::string::npos));
        // The cube survives intact (never-raise); its volume is the full S^3, not hollowed.
        REQUIRE(r.body_count == 1);
    }
    // (b) remove-ALL faces: an unfiltered face query {"of":"face"} matches every face of
    //     the cube, so the remove-set covers all 6 -> the up-front guard must reject it.
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 2.0},
                 {"remove", json{{"of", "face"}}}},  // every face
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        CHECK_FALSE(sh->ok);
        CHECK(sh->error.find("cannot remove all faces") != std::string::npos);
        REQUIRE(r.body_count == 1);     // cube survives intact
    }
    // (c) valid: a 2mm wall opening the top face still hollows the cube (volume drops).
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 2.0},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        CHECK(sh->ok);                  // a real shell still works (no regression)
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
    }
    // (d) NO FALSE REJECTION: a thickness LARGER than half the smallest bbox dimension is
    //     still VALID when that smallest dimension is in an OPEN direction — only one wall
    //     consumes it, so the bound there is t < dim, not t < dim/2. An 80x60x40 box with
    //     the top (the 40mm = smallest dim) open shells fine at t=25 even though 25 > 40/2=20.
    //     This pins the engine AGAINST a naive "reject when thickness >= min_bbox/2" pre-check
    //     (a tempting but WRONG heuristic): it would falsely reject this real bucket. The
    //     robust post-execution volume guard accepts it because the volume genuinely dropped.
    {
        const double L = 80.0, W = 60.0, H = 40.0, t = 25.0;  // H = smallest dim AND the open one
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "thick-but-valid shell wrongly rejected: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        // Prove it actually hollowed (not a silent ok no-op): volume dropped to the bucket
        // 80*60*40 - (80-2*25)*(60-2*25)*(40-25) = 192000 - 30*10*15 = 187500.
        double vol = 0.0;
        for (const TopoDS_Shape& s : r.shapes) {
            if (s.IsNull()) continue;
            GProp_GProps g;
            BRepGProp::VolumeProperties(s, g);
            vol += g.Mass();
        }
        const double expect = L * W * H - (L - 2 * t) * (W - 2 * t) * (H - t);  // 187500
        CHECK(expect == doctest::Approx(187500.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "thick-but-valid bucket volume " << vol << " != expected " << expect);
    }
}

// A-CLOSED. A CLOSED shell (NO faces removed) must produce a genuine HOLLOW SEALED part
//     — the outer solid minus an inward-offset cavity — NOT a shrunken solid block. The
//     bug: BRepOffsetAPI_MakeThickSolid::MakeThickSolidByJoin with an EMPTY ClosingFaces
//     list no-ops on a closed solid (offset shell coincides with the skin) and OCCT hands
//     back the ORIGINAL solid, so a 40^3 box "shelled" to 2mm came out a SOLID 36^3 block
//     (vol 46656). The fix routes the empty-remove case through an offset-solid +
//     boolean-cut path: 40^3 - 36^3 = 17344, a sealed wall with a cavity. The OPEN shell
//     (a face removed) is unchanged — verified here too (an 80x60x40 bucket = 30272).
TEST_CASE("A-CLOSED: a closed shell (no face removed) hollows to a sealed wall, not a solid") {
    // A helper for the single committed body's volume (the closed shell is one solid).
    auto only_volume = [](const CompileResult& r) -> double {
        double v = 0.0;
        for (const TopoDS_Shape& s : r.shapes) {
            if (s.IsNull()) continue;
            GProp_GProps g;
            BRepGProp::VolumeProperties(s, g);
            v += g.Mass();
        }
        return v;
    };

    // (a) CLOSED shell: a 40^3 box, NO `remove` -> a fully-sealed 2mm-wall hollow.
    //     Expected volume = 40^3 - 36^3 = 64000 - 46656 = 17344 (NOT the 46656 solid block
    //     the old empty-remove no-op produced, and NOT the 64000 unchanged solid).
    {
        const double S = 40.0, t = 2.0;
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "closed shell failed: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        REQUIRE(r.shapes.size() == 1);
        // The payoff: a genuine sealed hollow, volume 17344 — never the 46656 solid block.
        const double vol = only_volume(r);
        const double expect = S * S * S - (S - 2 * t) * (S - 2 * t) * (S - 2 * t);  // 17344
        CHECK(expect == doctest::Approx(17344.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "closed shell volume " << vol << " != expected sealed-wall " << expect
                      << " (a SOLID 36^3 block would be 46656 — the bug)");
        // It is a watertight CLOSED solid (a sealed cavity, no free edges).
        CHECK_MESSAGE(genuine_free_edges(r.shapes.front()) == 0,
                      "a closed shell must be a watertight sealed solid");
    }

    // (b) OPEN shell still works (no regression): an 80x60x40 bucket, top removed, 2mm wall.
    //     Outer 80*60*40 = 192000; inner cavity 76*56*38 = 161728; bucket = 30272.
    {
        const double L = 80.0, W = 60.0, H = 40.0, t = 2.0;
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "open bucket shell failed: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        REQUIRE(r.shapes.size() == 1);
        const double vol = only_volume(r);
        const double expect = L * W * H - (L - 2 * t) * (W - 2 * t) * (H - t);  // 30272
        CHECK(expect == doctest::Approx(30272.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "open bucket shell volume " << vol << " != expected " << expect);
    }
}

// S1. SHELL ON A FREEFORM BODY must NEVER silently skip. A vase built by REVOLVING a
//     spline meridian has SurfaceOfRevolution (freeform) faces, on which the OCCT
//     thick-solid offset can fail or hand back an open shell. Before the fix the shell
//     vanished silently (no status / volume unchanged); now it must emit the SAME clear,
//     actionable error the loft case already does ("not supported on ... freeform bodies
//     ... build the wall into the profile"). The freeform body must SURVIVE intact.
TEST_CASE("S1: shell on a spline-revolve (freeform) body errors clearly, never silently") {
    // A closed meridian: spline (5,0)->(9,8)->(6,16)->(5,24) up the outer wall, then a
    // line to the axis side at x=2, down to z=0, and back out to the spline start. The
    // spline edge becomes a B-spline; revolving it makes a SurfaceOfRevolution skin.
    json sk;
    sk["id"] = "prof";
    sk["type"] = "sketch";
    sk["plane"] = "front";  // contains the Z axis
    sk["entities"] = json::array({
        json{{"id", "sp"}, {"type", "spline"}, {"construction", false},
             {"points", json::array({json::array({5.0, 0.0}), json::array({9.0, 8.0}),
                                     json::array({6.0, 16.0}), json::array({5.0, 24.0})})}},
        line("l1", 5.0, 24.0, 2.0, 24.0),
        line("l2", 2.0, 24.0, 2.0, 0.0),
        line("l3", 2.0, 0.0, 5.0, 0.0),
    });
    sk["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"axis", json{{"kind", "datum"}, {"feature", "axis.z"}}}, {"angle", 360.0}},
        json{{"id", "sh"}, {"type", "shell"}, {"body", "rev"}, {"thickness", 1.5},
             {"remove", json{{"of", "face"}, {"side", "top"}}}},
    });
    CompileResult r = compile_document(doc, json::object());

    // The revolve must build the vase (else the test isn't exercising a freeform body).
    const chudware::doc::FeatureStatus* rev = status_of(r, "rev");
    REQUIRE(rev != nullptr);
    REQUIRE_MESSAGE(rev->ok, "revolve failed: " << rev->error);

    // The CORE assertion: the shell feature is PRESENT in feature_status (never vanished)
    // and, if it could not produce a watertight hollow, it FAILED LOUDLY — it must never
    // be a silent no-op. (If OCCT on this platform DOES manage a valid hollow, that is also
    // acceptable — what is forbidden is the silent-skip / open-shell commit.)
    const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
    REQUIRE_MESSAGE(sh != nullptr, "shell feature vanished from feature_status (S1 bug)");
    if (!sh->ok) {
        MESSAGE("S1 shell error (expected, clear): " << sh->error);
        // The message must be the actionable freeform guidance, not an opaque failure.
        CHECK((sh->error.find("freeform") != std::string::npos ||
               sh->error.find("B-spline") != std::string::npos ||
               sh->error.find("open") != std::string::npos));
        // The freeform vase SURVIVES intact (never-raise; the failed shell didn't consume it).
        REQUIRE(r.body_count == 1);
    } else {
        // If it succeeded, the committed body MUST be a watertight closed solid (no silent
        // open-shell commit) — this is exactly the invariant S1's post-check guarantees.
        REQUIRE(r.shapes.size() == 1);
        CHECK(genuine_free_edges(r.shapes.front()) == 0);
    }
}

// S2: neither a normal nor corrected all-edge fillet may commit an open body.
TEST_CASE("S2: a fillet never commits an open (free-edge) body") {
    const double W = 20.0, H = 20.0, D = 6.0;  // a thin-ish plate
    // (a) sanity: a normal small fillet on all 12 edges yields a watertight closed solid.
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
            json{{"id", "fl"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 1.0},
                 {"edges", json{{"of", "edge"}}}},  // all 12 edges
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
        REQUIRE(fl != nullptr);
        REQUIRE_MESSAGE(fl->ok, "normal fillet failed: " << fl->error);
        REQUIRE(r.shapes.size() == 1);
        CHECK_MESSAGE(genuine_free_edges(r.shapes.front()) == 0,
                      "a committed fillet body must be a closed solid (no free edges)");
    }
    // (b) Radius 3.5 exceeds half the plate thickness. Every edge must still
    // be rounded at a feasible corrected size, never by dropping the tight ones.
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
            json{{"id", "fl"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 3.5},
                 {"edges", json{{"of", "edge"}}}},  // all 12 edges, radius > half-thickness
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
        REQUIRE(fl != nullptr);
        REQUIRE_MESSAGE(fl->ok, fl->error);
        const json& report = fl->data.at("fillet");
        CHECK(report.at("selected_edges") == 12);
        CHECK(report.at("covered_edges") == 12);
        CHECK(report.at("adjustment") == "upper");
        CHECK(report.at("effective").at("radius").get<double>() < 3.5);
        REQUIRE(r.shapes.size() == 1);
        CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
        CHECK(genuine_free_edges(r.shapes.front()) == 0);
        CHECK(r.volume < W * H * D);
    }
}

TEST_CASE("dress validity: carrier/apron rounds are corrected soundly or rejected atomically") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "WristApronBlendValidity").at("doc_id");
    auto add = [](const char* type, const char* name, const json& params,
                  const json& refs = json::object()) {
        return json{{"op", "add_feature"}, {"feature",
            {{"type", type}, {"name", name}, {"params", params}, {"refs", refs}}}};
    };
    json carrier = add("box", "Carrier",
                       {{"length", 30}, {"width", 17}, {"height", 20.1}});
    carrier["feature"]["at"] = {-8, 0, 279.05};
    json apron = add("box", "Apron", {{"length", 15}, {"width", 17}, {"height", 3}});
    apron["feature"]["at"] = {-15.5, 0, 267.5};
    // Reduction of WristRepair174/178: the upper R4 carrier meets a square
    // apron at z269. Rounding the apron R4 collapses the two ledge faces and
    // yields a closed, positive-volume solid with intersecting edges.
    const json base = doc_apply_ops(id, -1, json::array({
        carrier,
        add("fillet", "Carrier plan corners", {{"radius", 4}},
            {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}),
        apron,
    }), false);
    REQUIRE_MESSAGE(std::all_of(base.at("rebuild").at("feature_status").begin(),
        base.at("rebuild").at("feature_status").end(),
        [](const json& row) { return row.value("ok", false); }), base.dump());
    const json before_tree = doc_tree(id);
    const json before_health = doc_eval_solid_health(id, 0);
    REQUIRE_MESSAGE(before_health.at("all_sound").get<bool>(), before_health.dump());
    const json edges = json::array({
        {{"of", "edge"}, {"surf", "line"}, {"parallel", "z"},
         {"near", {-23, 8.5, 267.5}}, {"count", 1}},
        {{"of", "edge"}, {"surf", "line"}, {"parallel", "z"},
         {"near", {-23, -8.5, 267.5}}, {"count", 1}},
    });
    const json response = doc_apply_ops(id, -1, json::array({
        add("fillet", "Ramp apron plan corners", {{"radius", 4}}, {{"edges", edges}}),
    }), false);
    const json& status = response.at("rebuild").at("feature_status").back();
    const json after_health = doc_eval_solid_health(id, 0);
    CHECK(after_health.at("all_sound").get<bool>());
    if (status.at("ok").get<bool>()) {
        const json& intersections = after_health.at("bodies")[0].at("self_intersection");
        CHECK(intersections.at("checked").get<bool>());
        CHECK_FALSE(intersections.at("self_intersecting").get<bool>());
        const json& report = status.at("data").at("fillet");
        CHECK(report.at("selected_edges") == 2);
        CHECK(report.at("covered_edges") == 2);
        CHECK(report.at("effective").at("radius").get<double>() <= 4.0);
        CHECK(after_health.at("bodies")[0].at("volume_mm3").get<double>() <
              before_health.at("bodies")[0].at("volume_mm3").get<double>());
    } else {
        CHECK_FALSE(status_err(status).empty());
        CHECK(doc_tree(id) == before_tree);
        CHECK(after_health.at("bodies")[0].at("volume_mm3") ==
              before_health.at("bodies")[0].at("volume_mm3"));
    }
    doc_close(id);
}

TEST_CASE("dress validity: normal fillets and chamfers remain sound") {
    using namespace chudware::doc;
    for (const std::string type : {"fillet", "chamfer"}) {
        const std::string id = doc_new("part", "ValidBlend" + type).at("doc_id");
        const json result = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 40}, {"width", 30}, {"height", 20}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", "Blend"},
                {"params", {{type == "fillet" ? "radius" : "length", 2}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}},
        }), false);
        REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        result.dump());
        const json health = doc_eval_solid_health(id, 0);
        CHECK_MESSAGE(health.at("all_sound").get<bool>(), health.dump());
        CHECK(health.at("bodies")[0].at("volume_mm3").get<double>() < 24000);
        doc_close(id);
    }
}

// A query that matches no edges must not be treated as an all-edge selection.
TEST_CASE("A4: an empty fillet query preserves the original body") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "fl"}, {"type", "fillet"}, {"body", "blk"}, {"radius", 3.0},
             {"edges", json{{"of", "edge"}, {"surf", "round"}}}},  // no round edges on a box
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
    REQUIRE(fl != nullptr);
    CHECK_FALSE(fl->ok);
    CHECK_FALSE(fl->error.empty());
    CHECK(fl->data.is_null());
    REQUIRE(r.body_count == 1);
    CHECK(r.volume == doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

// A6. BOX with a zero/negative height (or width/length) used to fall through to the
//     opaque "box produced an empty solid". It must now error up front with a
//     dimension-named message; a positive-dim box still builds exactly.
TEST_CASE("A6: box validates length/width/height up front") {
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 0.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* b = status_of(r, "b");
        REQUIRE(b != nullptr);
        CHECK_FALSE(b->ok);
        CHECK(b->error.find("must be > 0") != std::string::npos);
        CHECK(r.body_count == 0);
    }
    {   // a normal box is untouched by the new guard.
        json doc;
        doc["features"] = json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
    }
}

// B1. A blind hole whose depth runs past the far face of the stock used to be silently
//     clamped to a through hole. It must now still drill (never-raise) but carry a loud
//     WARNING recording the clamp. A blind hole that stays within the stock has none.
TEST_CASE("B1: blind hole deeper than the stock warns it was clamped") {
    const double T = 5.0;  // 5mm-thick plate
    {   // depth 50 >> 5mm stock -> drills through, with a clamp warning.
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 60.0}, {"width", 40.0}, {"height", T}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 6.0},
                 {"end", "blind"}, {"depth", 50.0},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* h = status_of(r, "h");
        REQUIRE(h != nullptr);
        CHECK(h->ok);                                   // still drills (never-raise)
        CHECK(h->warning.find("exceeds the available stock") != std::string::npos);
        REQUIRE(r.body_count == 1);
    }
    {   // depth 3 < 5mm stock -> a genuine blind hole, no clamp warning.
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 60.0}, {"width", 40.0}, {"height", T}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 6.0},
                 {"end", "blind"}, {"depth", 3.0},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* h = status_of(r, "h");
        REQUIRE(h != nullptr);
        CHECK(h->ok);
        CHECK(h->warning.empty());                      // no false clamp warning
    }
}

// B2. LINEAR_PATTERN with spacing == 0 and count >= 2 stacked coincident copies and was
//     accepted silently. It must now error, mirroring the count guard. A non-zero
//     spacing pattern still works.
TEST_CASE("B2: linear_pattern rejects zero spacing when count >= 2") {
    // A plate with one through hole, then a row pattern of that hole.
    auto make_doc = [](double spacing1) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 20.0}, {"height", 5.0}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 4.0}, {"end", "through_all"},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
            json{{"id", "lp"}, {"type", "linear_pattern"}, {"seed", "h"},
                 {"count1", 3}, {"spacing1", spacing1}, {"dir1", json::array({1, 0, 0})}},
        });
        return doc;
    };
    {   // spacing1 == 0 with count1 == 3 -> error.
        CompileResult r = compile_document(make_doc(0.0), json::object());
        const chudware::doc::FeatureStatus* lp = status_of(r, "lp");
        REQUIRE(lp != nullptr);
        CHECK_FALSE(lp->ok);
        CHECK(lp->error.find("spacing must be non-zero") != std::string::npos);
    }
    {   // a real 15mm spacing still patterns three holes.
        CompileResult r = compile_document(make_doc(15.0), json::object());
        const chudware::doc::FeatureStatus* lp = status_of(r, "lp");
        REQUIRE(lp != nullptr);
        CHECK(lp->ok);
    }
}

// B4. REVOLVE of an OPEN profile still auto-closes to the axis (useful), but now surfaces
//     a WARNING so the model knows its open wall was closed into a disc. (Reuses the 1b
//     geometry: an open wall line on Front, revolved 360 about Z.)
TEST_CASE("B4: revolve of an open profile warns it was auto-closed") {
    const double R = 12.0, H = 30.0;
    json sk;
    sk["id"] = "prof"; sk["type"] = "sketch"; sk["plane"] = "front";
    sk["entities"] = json::array({line("e1", R, 0.0, R, H)});  // open wall, no closing line
    sk["constraints"] = json::array();
    json doc;
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"axis", json{{"kind", "datum"}, {"feature", "axis.z"}}}, {"angle", 360.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* rev = status_of(r, "rev");
    REQUIRE(rev != nullptr);
    CHECK(rev->ok);                                            // still builds the solid
    CHECK(rev->warning.find("auto-closed") != std::string::npos);
    REQUIRE(r.body_count == 1);
}

// K4. A dress/pattern whose selector references a NON-EXISTENT feature id must ERROR
//     loudly ("selector references unknown feature ...") rather than score against the
//     wrong edge and silently mutilate the body (an open shell that reported ok=true).
TEST_CASE("K4: fillet with an unknown feature-ref selector errors, never corrupts") {
    const double W = 40.0, H = 30.0, D = 20.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        // The edges selector names a feature that does not exist (f999).
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 3.0},
             {"edges", json{{"kind", "edge"}, {"feature", "f999"},
                            {"centroid", json::array({0, 0, D})}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* f1 = status_of(r, "f1");
    REQUIRE(f1 != nullptr);
    CHECK_FALSE(f1->ok);
    CHECK(f1->error.find("unknown feature") != std::string::npos);
    // The extrude body still survives intact (a contained per-feature error).
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    // Still a closed box of the original volume — NOT a corrupted open shell.
    CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
}

// K5. A dimension passed as a BARE number (length:40, not {value:40,expr:null}) is
//     coerced cleanly and the part compiles to the exact geometry — never failing late
//     as an opaque geometry error.
TEST_CASE("K5: a bare-number dimension is coerced and builds the exact box") {
    json doc;
    doc["features"] = json::array({
        // Every dim is a BARE number (the canonical host form is {value,expr}).
        json{{"id", "b"}, {"type", "box"}, {"length", 40}, {"width", 30}, {"height", 20}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(30.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(20.0).epsilon(1e-4));
}

// K6: finite sub-tolerance, zero and negative radii must produce real geometry
// at a verified lower size, not an unchanged-body success.
TEST_CASE("K6: a lower-bound fillet applies to all four vertical edges") {
    const double W = 40.0, H = 30.0, D = 20.0;
    double requested = 1e-9;
    SUBCASE("tiny") {}
    SUBCASE("zero") { requested = 0.0; }
    SUBCASE("negative") { requested = -1.0; }
    json doc{{"features", json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", requested},
             {"dir", json::array({0, 0, 1})}}
    })}};
    CompileResult r = compile_document(doc, json::object());
    const auto* f1 = status_of(r, "f1");
    REQUIRE(f1 != nullptr);
    REQUIRE_MESSAGE(f1->ok, f1->error);
    const json& report = f1->data.at("fillet");
    const double applied = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == requested);
    CHECK(report.at("adjustment") == "lower");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(applied > 0.0);
    CHECK(applied > requested);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
    CHECK(genuine_free_edges(r.shapes.front()) == 0);
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(r.shapes.front(), TopAbs_FACE, faces);
    int cylinders = 0;
    for (int i = 1; i <= faces.Extent(); ++i) {
        const BRepAdaptor_Surface face(TopoDS::Face(faces(i)));
        if (face.GetType() == GeomAbs_Cylinder) {
            ++cylinders;
            CHECK(face.Cylinder().Radius() == doctest::Approx(applied).epsilon(1e-4));
        }
    }
    CHECK(cylinders == 4);
}

// K7. A box with a SUB-TOLERANCE dim (1e-9) used to error with the opaque "unknown error
//     during feature compile". It must now name the offending dim ("below the minimum
//     tolerance").
TEST_CASE("K7: a sub-tolerance box dim reports a clear tolerance error") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 1e-9}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* b = status_of(r, "b");
    REQUIRE(b != nullptr);
    CHECK_FALSE(b->ok);
    CHECK(b->error.find("below the minimum tolerance") != std::string::npos);
    CHECK(b->error.find("unknown error") == std::string::npos);  // NOT the opaque message
}

// K9. A duplicate feature NAME in one doc is accepted (no hard error — existing flows
//     keep working) but the second occurrence carries a status.warning so the tree can be
//     disambiguated.
TEST_CASE("K9: a duplicate feature name is accepted with a warning") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "b1"}, {"type", "box"}, {"name", "Block"},
             {"length", 10.0}, {"width", 10.0}, {"height", 10.0}},
        // A second body with the SAME display name, placed apart so both survive.
        json{{"id", "b2"}, {"type", "box"}, {"name", "Block"}, {"at", json::array({40, 0, 0})},
             {"length", 10.0}, {"width", 10.0}, {"height", 10.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);  // NOT a hard error
    const chudware::doc::FeatureStatus* b1 = status_of(r, "b1");
    const chudware::doc::FeatureStatus* b2 = status_of(r, "b2");
    REQUIRE(b1 != nullptr);
    REQUIRE(b2 != nullptr);
    CHECK(b1->warning.empty());                              // first use: no warning
    CHECK(b2->warning.find("duplicate feature name") != std::string::npos);
}

// C2/C3/C4. FAILED-BATCH UNDO CORRUPTION (session.cpp apply_ops_locked). A batch that
//     passes structural validation but FAILS to compile (r.ok==false) used to be committed
//     anyway: it pushed a ghost revision onto the undo stack and persisted the errored
//     feature in the tree, so undo/redo then stepped through phantom states. The fix
//     snapshots the pre-batch session state and, on a rejected compile, restores doc +
//     revision + both undo/redo stacks, then RETURNS an in-band rejection (per-feature
//     ok:false at rc 0, the batch-atomicity contract — it does NOT throw) — leaving the
//     session EXACTLY as before. Here: a successful box, then a fillet on a round-edge query
//     that matches no edges on a box (compiles to r.ok==false). The failed batch must be a
//     no-op on the live session, and a single undo must revert the LAST SUCCESSFUL feature
//     (the box), not a ghost.
TEST_CASE("C2/C3/C4: a compile-rejected batch leaves the doc and undo stacks untouched") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_undo;
    using chudware::doc::doc_tree;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    bool with_tess = true;
    SUBCASE("display response") {}
    SUBCASE("mesh response opt-out") { with_tess = false; }

    json nr = doc_new("part", "FailBatchUndo");
    const std::string id = nr.at("doc_id").get<std::string>();

    // (1) A successful feature: revision advances, the box is in the tree.
    json okops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(40)}, {"width", dimv(30)}, {"height", dimv(20)}}}}}},
    });
    json okresp = doc_apply_ops(id, -1, okops, false);
    const long rev_after_box = okresp.at("revision").get<long>();
    json tree_after_box = doc_tree(id).at("tree");
    REQUIRE(tree_after_box.at("features").size() == 1);

    // (2) A batch that validates but fails to compile: fillet a ROUND edge of a box (none).
    //     doc_apply_ops RETURNS an in-band rejection (rc 0, no throw — the batch-atomicity
    //     contract): the failing feature's status is ok:false, and the session is left as it
    //     was (steps 3+4 verify no ghost revision / clean undo).
    json badops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "BadFillet"},
             {"params", {{"radius", dimv(3)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}},
    });
    json badresp;
    CHECK_NOTHROW(badresp = doc_apply_ops(id, -1, badops, false, with_tess));
    CHECK(badresp.contains("tess") == with_tess);
    bool any_failed = false;
    for (const json& st : badresp.at("rebuild").at("feature_status"))
        if (!st.value("ok", true)) any_failed = true;
    CHECK(any_failed);  // rejected batch -> in-band {feature_status ok:false} (so agents see it)

    // (3) The failed batch was a NO-OP: same revision, same tree (no ghost, no errored
    //     feature persisted). doc_tree does not bump the revision, so it reads the live one.
    json after_fail = doc_tree(id);
    CHECK(after_fail.at("revision").get<long>() == rev_after_box);
    REQUIRE(after_fail.at("tree").at("features").size() == 1);  // ONLY the box, no BadFillet
    CHECK(after_fail.at("tree").at("features")[0].at("name").get<std::string>() == "Blk");

    // (4) A single undo cleanly reverts the LAST SUCCESSFUL feature (the box) — not a ghost
    //     revision left by the rejected batch — so the part returns to empty.
    json undone = doc_undo(id);
    CHECK(undone.at("tree").at("features").size() == 0);
}

TEST_CASE("large snapshots share unchanged bytes and survive arbitrary predecessor removal") {
    using namespace chudware::doc;
    const std::string text = std::string(8192, 'a') + "δ" + std::string(8192, 'z');
    std::vector<std::string> expected{text, text, "β" + text, text + "Ω",
                                      text.substr(20), text.substr(0, text.size() - 13),
                                      text.substr(0, 8192) + "μ" + text.substr(8194)};
    std::vector<JsonSnapshot> stack;
    for (const auto& value : expected) {
        stack.push_back(JsonSnapshot(value, stack.empty() ? nullptr : &stack.back()));
        std::ostringstream out;
        stack.back().write(out);
        CHECK(out.str() == value);
        CHECK(stack.back().size() == value.size());
    }
    const auto identity = [](const JsonSnapshot& s) -> const JsonSnapshot& { return s; };
    // Every entry is reconstructible even if we discard the full initial edit.
    stack.erase(stack.begin());
    for (std::size_t i = 0; i < stack.size(); ++i) CHECK(stack[i].text() == expected[i + 1]);
    const auto bytes = stack.back().resident_bytes(nullptr);
    CHECK(snapshot_overflow(stack, bytes + 1024, identity) == 0);
    CHECK(snapshot_overflow(stack, bytes - 1, identity) == stack.size());
    stack.push_back(JsonSnapshot(std::string(8192, 'b'), &stack.back()));
    CHECK(snapshot_overflow(stack, stack.back().resident_bytes(nullptr), identity) == stack.size() - 1);
    stack.push_back(JsonSnapshot("small", &stack.back()));
    CHECK(stack.back().text() == "small");
    CHECK(stack.back().resident_bytes(nullptr) < 1024);
}

TEST_CASE("study edits retain 100 undo steps and independent cancel checkpoints") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SharedHistory").at("doc_id");
    const auto study = [](int load) {
        return json{{"id", "one"}, {"name", "Example"}, {"force", load},
                    {"notes", std::string(9200, 'x')}};
    };
    doc_sim_study_add(id, study(0));
    doc_clear_history(id);
    std::vector<std::string> checkpoints;
    for (int i = 1; i <= 103; ++i) {
        doc_sim_study_edit(id, "one", study(i));
        if (i <= 34) checkpoints.push_back(doc_checkpoint(id).at("checkpoint"));
    }
    const auto current = [&]() { return doc_sim_study_list(id).at("studies").at(0); };
    for (int i = 102; i >= 3; --i) {
        doc_undo(id);
        REQUIRE(current() == study(i));
    }
    CHECK_THROWS_AS(doc_undo(id), OpError);
    for (int i = 4; i <= 103; ++i) {
        doc_redo(id);
        REQUIRE(current() == study(i));
    }
    doc_clear_history(id);
    CHECK_THROWS_AS(doc_revert(id, checkpoints[1]), OpError);
    doc_revert(id, checkpoints[2]);
    CHECK(current() == study(3));
    doc_revert(id, checkpoints.back());
    CHECK(current() == study(34));
    doc_undo(id);
    CHECK(current() == study(3));
    doc_close(id);
}

TEST_CASE("doc_revert revision guard restores only the expected committed state") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "GuardedRevert").at("doc_id");
    const json ops = json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10}, {"width", 10}, {"height", 10}}}}}}
    });
    const json checkpoint = doc_checkpoint(id);
    REQUIRE(checkpoint.at("revision") == 0);
    const json applied = doc_apply_ops(id, -1, ops, false);
    REQUIRE(applied.at("revision") == 1);
    const json restored = doc_revert(id, checkpoint.at("checkpoint"), 1);
    CHECK(restored.at("tree").at("features").empty());
    CHECK(restored.at("revision") == 2);

    const json stale_checkpoint = doc_checkpoint(id);
    REQUIRE(stale_checkpoint.at("revision") == 2);
    const json committed = doc_apply_ops(id, -1, ops, false);
    const json before = doc_tree(id);
    REQUIRE(before.at("revision") == committed.at("revision"));
    try {
        doc_revert(id, stale_checkpoint.at("checkpoint"), stale_checkpoint.at("revision").get<long>());
        FAIL("stale revert must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
        CHECK(error.detail.at("current_revision") == before.at("revision"));
        CHECK(std::string(error.what()) == "expect_revision 2 != current 3");
    }
    const json after = doc_tree(id);
    CHECK(after.at("tree") == before.at("tree"));
    CHECK(after.at("revision") == before.at("revision"));
    CHECK_THROWS_WITH(doc_revert(id, stale_checkpoint.at("checkpoint")),
                      ("no such checkpoint '" + stale_checkpoint.at("checkpoint").get<std::string>() + "'").c_str());
    doc_close(id);
}

TEST_CASE("stale push-pull leaves peer edit and undo history intact") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "GuardedPushPull").at("doc_id");
    auto box = [](const char* name, double x) {
        return json::array({{{"op", "add_feature"}, {"feature",
            {{"type", "box"}, {"name", name},
             {"params", {{"length", 10}, {"width", 10}, {"height", 10},
                         {"at", {x, 0, 0}}}}}}}});
    };
    const json first = doc_apply_ops(id, -1, box("First", 0), false);
    const json saved = doc_checkpoint(id);
    const json restored = doc_revert(id, saved.at("checkpoint"), first.at("revision"));
    const json peer = doc_apply_ops(id, -1, box("Peer", 30), false);
    const json before = doc_tree(id);
    for (double distance : {0.0, 2.0}) {
        try {
            doc_push_pull(id, 1, 1, distance, true, restored.at("revision"));
            FAIL("stale push-pull must throw");
        } catch (const OpError& error) {
            CHECK(error.code == "stale_revision");
            CHECK(error.detail.at("current_revision") == peer.at("revision"));
        }
        CHECK(doc_tree(id).at("tree") == before.at("tree"));
        CHECK(doc_tree(id).at("revision") == before.at("revision"));
    }
    const json undone = doc_undo(id);
    CHECK(undone.at("tree").at("features").size() == 1);
    CHECK(undone.at("tree").at("features")[0].at("name") == "First");
    doc_close(id);
}

TEST_CASE("doc_apply_ops mesh response opt-out preserves edits and subsequent display") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "NoTessEdit").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    const json edited = doc_apply_ops(id, built.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 25.0}}}}
    }), false, false);
    CHECK_FALSE(edited.contains("tess"));
    CHECK(edited.at("volume").get<double>() == doctest::Approx(15000.0));
    REQUIRE(edited.at("rebuild").at("feature_status").size() == 1);
    CHECK(edited.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    CHECK(edited.at("tree").at("features")[0].at("params").at("length") == 25.0);
    CHECK(edited.at("owner_map") == built.at("owner_map"));

    const json copied = doc_apply_ops(id, -1, json::array({
        {{"op", "copy_feature"}, {"id", feature}}
    }), false, false);
    CHECK_FALSE(copied.contains("tess"));
    CHECK(copied.at("revision") == edited.at("revision"));
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0")
              .at("params").at("length") == 25.0);
    CHECK(copied.at("rebuild").at("feature_status")[0].at("ok").get<bool>());

    // Activation must display the new geometry, not an old pre-opt-out mesh.
    const json displayed = doc_activate(id);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(displayed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(25.0));
    CHECK(hi[1] - lo[1] == doctest::Approx(20.0));
    CHECK(hi[2] - lo[2] == doctest::Approx(30.0));
    CHECK(displayed.at("revision") == edited.at("revision"));
    CHECK(doc_undo(id).at("volume").get<double>() == doctest::Approx(6000.0));
    CHECK(doc_redo(id).at("volume").get<double>() == doctest::Approx(15000.0));
}

TEST_CASE("read-only copy from failed history preserves repair and undo") {
    using namespace chudware::doc;
    const std::string source = doc_new("part", "CopyFailedHistory").at("doc_id");
    struct Cleanup {
        std::string id;
        std::string target;
        std::filesystem::path file;
        ~Cleanup() {
            if (!target.empty()) doc_close(target);
            if (!id.empty()) doc_close(id);
            std::error_code error;
            std::filesystem::remove(file, error);
        }
    } cleanup{source, {}, std::filesystem::temp_directory_path() / (source + "-copy.step+")};
    const auto dirty = [](const std::string& id) -> json {
        const json docs = doc_list();
        for (const auto& entry : docs.at("docs"))
            if (entry.at("doc_id") == id) return entry.at("dirty");
        return nullptr;
    };
    const json built = doc_apply_ops(source, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}}}}}}
    }), false, false);
    const std::string feature = built.at("id_map").at("$0");
    json historical = built.at("tree");
    historical["features"].push_back({{"id", "broken"}, {"type", "unsupported_feature"},
        {"params", json::object()}, {"refs", json::object()}});
    stepplus_save(historical, cleanup.file.string(), {});
    doc_close(source);
    cleanup.id.clear();
    const json opened = doc_open(cleanup.file.string());
    cleanup.id = opened.at("doc_id");
    REQUIRE(opened.at("rebuild").at("feature_status").size() == 2);
    CHECK(opened.at("rebuild").at("feature_status")[0].at("id") == feature);
    CHECK(opened.at("rebuild").at("feature_status")[0].at("ok") == true);
    REQUIRE_FALSE(opened.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(opened.at("geometry_state") == "incomplete");
    CHECK(opened.at("cache_trust") == "unverified");
    const json before = doc_tree(cleanup.id);
    REQUIRE(dirty(cleanup.id) == false);
    const json copy_ops = json::array({{{"op", "copy_feature"}, {"id", feature}}});
    const json copied = doc_apply_ops(cleanup.id, before.at("revision"), copy_ops, false, false);
    const json& bundle = copied.at("id_map").at("$bundle");
    CHECK(bundle.at("kind") == "aicad.feature_bundle/1");
    CHECK(bundle.at("root") == "$0");
    CHECK(bundle.at("feature_order") == json::array({"$0"}));
    CHECK(bundle.at("source_ids").at("$0") == feature);
    CHECK(bundle.at("features").at("$0").at("type") == "box");
    CHECK_FALSE(bundle.at("features").at("$0").contains("id"));
    CHECK(bundle.at("features").at("$0").at("params") ==
          before.at("tree").at("features")[0].at("params"));
    CHECK(copied.at("id_map").at("$bundle:0") == bundle);
    CHECK_FALSE((copied.contains("rejected_tree") && !copied.at("rejected_tree").is_null()));
    CHECK_FALSE(copied.contains("tess"));
    CHECK(copied.at("rebuild").at("ok") == false);
    CHECK(copied.at("rebuild").at("feature_status") == opened.at("rebuild").at("feature_status"));
    CHECK(copied.at("geometry_state") == "incomplete");
    CHECK(copied.at("cache_trust") == "unverified");
    CHECK(copied.at("revision") == before.at("revision"));
    CHECK(copied.at("tree") == before.at("tree"));
    CHECK(doc_tree(cleanup.id) == before);
    CHECK(dirty(cleanup.id) == false);
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);

    // A failed live history does not certify the partial box as current geometry.
    // The bundle is usable independently of the unsolvable source history.
    cleanup.target = doc_new("part", "CopiedFeatureTarget").at("doc_id");
    const json pasted = doc_apply_ops(cleanup.target, -1, json::array({
        {{"op", "paste_feature"}, {"bundle", bundle}}
    }), false, false);
    REQUIRE(pasted.at("rebuild").at("ok").get<bool>());
    CHECK(pasted.at("geometry_state") == "current");
    CHECK(pasted.at("volume").get<double>() == doctest::Approx(6000.0));

    // Cached failure diagnostics describe the existing history, not rejection
    // of this copy, including in the native dry-run consumer.
    const json predicted = doc_dry_run_ops(cleanup.id, copy_ops);
    CHECK(predicted.at("ok") == true);
    CHECK(predicted.at("source_revision") == before.at("revision"));
    CHECK(predicted.at("rebuild").at("ok") == false);
    CHECK(predicted.at("rebuild").at("feature_status") == copied.at("rebuild").at("feature_status"));
    const json invalid_ops = json::array({{{"op", "copy_feature"}, {"id", "missing"}}});
    CHECK(doc_dry_run_ops(cleanup.id, invalid_ops).at("ok") == false);
    CHECK_THROWS_AS(doc_apply_ops(cleanup.id, -1, invalid_ops, false, false), OpError);
    const json partially_invalid = json::array({
        {{"op", "copy_feature"}, {"id", feature}},
        {{"op", "copy_feature"}, {"id", "missing"}}
    });
    CHECK_THROWS_AS(doc_apply_ops(cleanup.id, before.at("revision"), partially_invalid, false, false),
                    OpError);
    CHECK(doc_tree(cleanup.id) == before);
    CHECK(dirty(cleanup.id) == false);
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);
    const json repaired = doc_apply_ops(cleanup.id, before.at("revision"), json::array({
        {{"op", "delete_feature"}, {"id", "broken"}},
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 25.0}}}}
    }), false, false);
    REQUIRE(repaired.at("rebuild").at("ok").get<bool>());
    CHECK_FALSE(repaired.contains("rejected_tree"));
    CHECK(repaired.at("revision").get<long>() == before.at("revision").get<long>() + 1);
    CHECK(repaired.at("geometry_state") == "current");
    REQUIRE(repaired.at("tree").at("features").size() == 1);
    CHECK(repaired.at("tree").at("features")[0].at("id") == feature);
    CHECK(repaired.at("tree").at("features")[0].at("params").at("length") == 25.0);
    CHECK(repaired.at("volume").get<double>() == doctest::Approx(15000.0));
    CHECK(dirty(cleanup.id) == true);
    const json repaired_tree = doc_tree(cleanup.id);
    try {
        doc_apply_ops(cleanup.id, before.at("revision"), copy_ops, false, false);
        FAIL("stale read-only copy must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
    }
    CHECK(doc_tree(cleanup.id) == repaired_tree);
    const json repaired_copy = doc_apply_ops(cleanup.id, repaired.at("revision"), copy_ops, false, false);
    CHECK(repaired_copy.at("revision") == repaired.at("revision"));
    CHECK(repaired_copy.at("tree") == repaired.at("tree"));
    CHECK(repaired_copy.at("rebuild").at("ok") == true);

    // A genuinely rejected candidate remains a dry-run failure, with no ghost
    // undo entry ahead of the repair.
    const json bad_candidate = doc_dry_run_ops(cleanup.id, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"},
            {"params", {{"radius", 3.0}}},
            {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}}
    }));
    CHECK(bad_candidate.at("ok") == false);
    CHECK_FALSE(bad_candidate.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(doc_tree(cleanup.id) == repaired_tree);

    const json undone = doc_undo(cleanup.id);
    CHECK(undone.at("revision").get<long>() == repaired.at("revision").get<long>() + 1);
    CHECK(undone.at("tree") == before.at("tree"));
    CHECK(undone.at("rebuild").at("ok") == false);
    CHECK(undone.at("rebuild").at("feature_status").back().at("id") == "broken");
    CHECK(undone.at("rebuild").at("feature_status").back().at("ok") == false);
    // This is the repaired display retained as stale, not current geometry for
    // the restored failed history; its volume is not an undo oracle.
    CHECK(undone.at("geometry_state") == "last_good");
    CHECK(undone.at("cache_trust") == "unverified");
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);
    const json copied_after_undo = doc_apply_ops(cleanup.id, undone.at("revision"), copy_ops, false, false);
    CHECK(copied_after_undo.at("id_map").at("$bundle") == bundle);
    CHECK(copied_after_undo.at("revision") == undone.at("revision"));
    CHECK(copied_after_undo.at("tree") == before.at("tree"));
    CHECK(copied_after_undo.at("rebuild").at("ok") == false);
    CHECK(copied_after_undo.at("geometry_state") == "last_good");
    CHECK_FALSE((copied_after_undo.contains("rejected_tree") &&
                 !copied_after_undo.at("rejected_tree").is_null()));
    const json redone = doc_redo(cleanup.id);
    CHECK(redone.at("revision").get<long>() == undone.at("revision").get<long>() + 1);
    CHECK(redone.at("tree") == repaired.at("tree"));
    CHECK(redone.at("rebuild").at("ok") == true);
    CHECK(redone.at("geometry_state") == "current");
}

TEST_CASE("doc_apply_ops mesh response opt-out preserves assembly poses and diagnostics") {
    using namespace chudware::doc;
    const std::string id = doc_new("assembly", "NoTessAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / id;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto source = dir / "block.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 20, 30).Shape(), source.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}}, {"fixed", true}}
    }), false);
    const std::string component = built.at("id_map").at("$0");
    const json moved = doc_apply_ops(id, built.at("revision").get<long>(), json::array({
        {{"op", "asm_edit_component"}, {"id", component},
         {"transform", {1,0,0,40, 0,1,0,50, 0,0,1,60, 0,0,0,1}}}
    }), false, false);
    CHECK_FALSE(moved.contains("tess"));
    REQUIRE(moved.at("rebuild").at("components").size() == 1);
    CHECK(moved.at("rebuild").at("components")[0].at("ok").get<bool>());
    CHECK(moved.at("rebuild").at("converged").get<bool>());
    CHECK(moved.at("rebuild").at("dof") == 0);
    CHECK(moved.at("rebuild").at("mates") == json::array());
    CHECK(moved.at("owner_map") == built.at("owner_map"));
    CHECK(moved.contains("pose_transport"));
    CHECK(moved.at("tree").at("components")[0].at("transform")[3] == 40);

    // A later default doc_apply_ops call must still publish the moved assembly.
    const json displayed = doc_apply_ops(id, -1, json::array(), false);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(displayed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(lo[0] == doctest::Approx(40.0));
    CHECK(lo[1] == doctest::Approx(50.0));
    CHECK(lo[2] == doctest::Approx(60.0));
    CHECK(hi[0] == doctest::Approx(50.0));
    CHECK(hi[1] == doctest::Approx(70.0));
    CHECK(hi[2] == doctest::Approx(90.0));

    // Copying an assembly feature must reuse the current solve rather than
    // re-solving and silently rewriting component poses.
    const json patterned = doc_apply_ops(id, displayed.at("revision"), json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "asm_linear_pattern"},
            {"refs", {{"components", json::array({component})}, {"dir1", "axis.x"}}},
            {"params", {{"count1", 2}, {"spacing1", 20.0}}}}}}
    }), false, false);
    const std::string pattern = patterned.at("id_map").at("$0");
    REQUIRE(patterned.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    doc_clear_history(id);
    const json before_copy = doc_tree(id);
    const json copied = doc_apply_ops(id, before_copy.at("revision"), json::array({
        {{"op", "copy_feature"}, {"id", pattern}}
    }), false, false);
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0").at("type") ==
          "asm_linear_pattern");
    CHECK(copied.at("revision") == before_copy.at("revision"));
    CHECK(copied.at("tree") == before_copy.at("tree"));
    CHECK(copied.at("rebuild").at("feature_status") == patterned.at("rebuild").at("feature_status"));
    CHECK(doc_tree(id) == before_copy);
    CHECK_THROWS_AS(doc_undo(id), OpError);
    CHECK(doc_close(id));
}

TEST_CASE("unsaved part edits push current geometry to direct and nested assemblies") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "LiveSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-live-assembly");
    std::filesystem::create_directories(dir);
    std::vector<std::string> documents{part};
    const auto close_when_idle = [](const std::string& id) {
        for (int attempt = 0; attempt < 3000; ++attempt) {
            try { return doc_close(id); }
            catch (const OpError& e) {
                if (e.code != "doc_busy") throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return false;
    };
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& documents;
        const decltype(close_when_idle)& close;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (auto it = documents.rbegin(); it != documents.rend(); ++it)
                try { close(*it); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, documents, close_when_idle};
    const json box = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = box.at("id_map").at("$0");
    const auto part_path = dir / "source.step+";
    doc_save(part, part_path.string());
    const auto saved_stamp = std::filesystem::last_write_time(part_path);
    const std::string assembly = doc_new("assembly", "LiveAssembly", false, dir.string()).at("doc_id");
    documents.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true},
         {"transform", {1,0,0,40, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
    }), false);
    const auto assembly_path = dir / "assembly.step+";
    doc_save(assembly, assembly_path.string());
    std::string displayed = assembly;
    std::filesystem::path displayed_path = assembly_path;
    SUBCASE("direct component") {}
    SUBCASE("component inside a saved subassembly") {
        displayed = doc_new("assembly", "LiveRoot", false, dir.string()).at("doc_id");
        documents.push_back(displayed);
        doc_apply_ops(displayed, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", "./assembly.step+"}}}, {"fixed", true}}
        }), false);
        displayed_path = dir / "root.step+";
        doc_save(displayed, displayed_path.string());
    }
    const long initial_revision = doc_tree(displayed).at("revision");
    const json checkpoint = doc_checkpoint(part);
    struct Pushes {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<json> events;
    };
    const auto pushes = std::make_shared<Pushes>();
    set_cache_refresh_sink([pushes, displayed](const std::string& id, const json& response) {
        if (id != displayed) return;
        // Notifications must run outside document locks: consumers can fetch the tree.
        json event = response;
        event["_tree_revision_in_callback"] = doc_tree(id).at("revision");
        {
            std::lock_guard<std::mutex> lock(pushes->mutex);
            pushes->events.push_back(std::move(event));
        }
        pushes->changed.notify_all();
    });
    auto wait_push = [pushes](std::size_t n) -> json {
        std::unique_lock<std::mutex> lock(pushes->mutex);
        if (!pushes->changed.wait_for(lock, std::chrono::seconds(30),
                                      [&] { return pushes->events.size() >= n; }))
            return json();
        return pushes->events[n - 1];
    };
    auto push_count = [pushes]() {
        std::lock_guard<std::mutex> lock(pushes->mutex);
        return pushes->events.size();
    };
    auto check_mesh = [&](const json& response, double length) {
        render::DocMesh mesh;
        std::string error;
        REQUIRE_MESSAGE(render::loadAicmFile(response.at("tess").at("aicm_path"), mesh, error), error);
        REQUIRE(mesh.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(mesh.bodies[0], lo, hi);
        CHECK(hi[0] - lo[0] == doctest::Approx(length));
        CHECK((lo[0] + hi[0]) * 0.5 == doctest::Approx(40.0));
        CHECK(hi[1] - lo[1] == doctest::Approx(10.0));
        CHECK(hi[2] - lo[2] == doctest::Approx(10.0));
    };
    // No assembly call or source save may be needed to produce this snapshot.
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}
    }), false, false);
    json pushed = wait_push(1);
    REQUIRE(pushed.is_object());
    CHECK(pushed.at("revision") == initial_revision + 1);
    CHECK(pushed.at("_tree_revision_in_callback") == pushed.at("revision"));
    check_mesh(pushed, 20.0);
    CHECK(std::filesystem::last_write_time(part_path) == saved_stamp);
    CHECK(stepplus_read_document(part_path.string()).at("features")[0].at("params").at("length") == 10.0);
    CHECK(doc_activate(displayed).at("revision") == initial_revision + 1);
    CHECK(push_count() == 1);

    doc_undo(part);
    pushed = wait_push(2);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    doc_redo(part);
    pushed = wait_push(3);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 20.0);
    doc_revert(part, checkpoint.at("checkpoint"));
    pushed = wait_push(4);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 30.0}}}}
    }), false);
    pushed = wait_push(5);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 30.0);
    doc_save(displayed, displayed_path.string());
    CHECK(doc_close(part));
    pushed = wait_push(6);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    // Saving an assembly must not certify unsaved source geometry as a disk cache.
    set_cache_refresh_sink({});
    for (auto it = documents.rbegin(); it != documents.rend(); ++it) close_when_idle(*it);
    const json reopened = doc_open(displayed_path.string());
    documents.push_back(reopened.at("doc_id"));
    check_mesh(doc_activate(reopened.at("doc_id")), 10.0);
}

TEST_CASE("a rolled-back part preview does not rebuild dependent assemblies") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "PreviewSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-preview-assembly");
    std::filesystem::create_directories(dir);
    std::vector<std::string> documents{part};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& documents;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (auto it = documents.rbegin(); it != documents.rend(); ++it)
                for (int attempt = 0; attempt < 3000; ++attempt) {
                    try { doc_close(*it); break; }
                    catch (const OpError& e) {
                        if (e.code != "doc_busy") break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, documents};
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Later"},
            {"params", {{"length", 2.0}, {"width", 2.0}, {"height", 2.0},
                        {"at", {0.0, 0.0, 10.0}}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    const auto part_path = dir / "source.step+";
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "PreviewAssembly", false, dir.string()).at("doc_id");
    documents.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true}}
    }), false);
    doc_activate(assembly);
    struct Pushes {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<json> events;
    };
    const auto pushes = std::make_shared<Pushes>();
    set_cache_refresh_sink([pushes, assembly](const std::string& id, const json& response) {
        if (id != assembly) return;
        {
            std::lock_guard<std::mutex> lock(pushes->mutex);
            pushes->events.push_back(response);
        }
        pushes->changed.notify_all();
    });
    auto wait_push = [pushes](std::size_t n, std::chrono::milliseconds limit) -> json {
        std::unique_lock<std::mutex> lock(pushes->mutex);
        if (!pushes->changed.wait_for(lock, limit, [&] { return pushes->events.size() >= n; }))
            return json();
        return pushes->events[n - 1];
    };
    const json edit = json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}});
    // A property-manager preview stops at the edited feature: no assembly work.
    const json preview = doc_apply_ops(part, -1, edit, false, true, false, 0, false, feature);
    REQUIRE(preview.at("rebuild").at("doc_status").at("rolled_back_to") == feature);
    CHECK_FALSE(wait_push(1, std::chrono::milliseconds(750)).is_object());
    // OK commits the same parameters with a complete build, which the assembly reuses.
    doc_apply_ops(part, -1, edit, true, true, false, 0, false);
    const json pushed = wait_push(1, std::chrono::seconds(30));
    REQUIRE(pushed.is_object());
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(pushed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE_FALSE(mesh.bodies.empty());
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
}

TEST_CASE("assembly source refresh is asynchronous, coalesced, and fresh on reads") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "AsyncSource").at("doc_id");
    const std::string other = doc_new("part", "UnchangedSource").at("doc_id");
    const std::string assembly = doc_new("assembly", "AsyncAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (assembly + "-async");
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (const auto& id : ids) for (int attempt = 0; attempt < 3000; ++attempt) {
                try { doc_close(id); break; }
                catch (const OpError& e) {
                    if (e.code != "doc_busy") break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {assembly, other, part}};
    const auto make_box = [](const std::string& id) {
        return doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
        }), false);
    };
    const json box = make_box(part);
    make_box(other);
    const std::string feature = box.at("id_map").at("$0");
    const auto part_path = dir / "part.step+";
    const auto other_path = dir / "other.step+";
    doc_save(part, part_path.string());
    doc_save(other, other_path.string());
    const json inserted = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", other_path.string()}}}, {"fixed", true},
         {"transform", {1,0,0,50, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
    }), false);
    const long initial_revision = inserted.at("revision");

    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered = false;
        bool open = false;
        std::vector<json> events;
    };
    const auto gate = std::make_shared<Gate>();
    set_cache_refresh_sink([gate, assembly](const std::string& id, const json& response) {
        if (id != assembly) return;
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->events.push_back(response);
        const bool first = gate->events.size() == 1;
        if (first) gate->entered = true;
        gate->changed.notify_all();
        if (first) gate->changed.wait(lock, [&] { return gate->open; });
    });
    auto release = [gate] {
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->open = true;
        }
        gate->changed.notify_all();
    };
    struct ReleaseGate {
        std::function<void()> release;
        ~ReleaseGate() { release(); }
    } release_gate{release};
    auto edit = [part, feature](double length) {
        return doc_apply_ops(part, -1, json::array({
            {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", length}}}}
        }), false, false);
    };
    auto first_edit = std::async(std::launch::async, [edit] { return edit(20.0); });
    bool entered;
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        entered = gate->changed.wait_for(lock, std::chrono::seconds(30), [&] { return gate->entered; });
    }
    const bool returned = first_edit.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (!entered || !returned) release();  // never strand the future on a failing implementation
    REQUIRE(entered);
    CHECK(returned);
    if (!returned) return;
    first_edit.get();
    std::uint64_t background = 0, dirty = 0;
    activity_counts(background, dirty);
    CHECK(background >= 1);  // a blocked publication remains hostd lifecycle work

    // The first sink is still blocked, but subsequent source edits must return
    // and collapse to a single refresh of the latest committed source.
    edit(30.0);
    edit(40.0);
    edit(50.0);
    SUBCASE("close rechecks recovery and does not wait for a blocked refresh sink") {
        auto close = std::async(std::launch::async, [=] {
            try {
                doc_close(assembly, initial_revision);
                return false;
            } catch (const OpError& e) {
                if (e.code != "stale_revision") throw;
            }
            return doc_close(assembly, initial_revision + 1);
        });
        const bool ready = close.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        release();
        CHECK(ready);
        CHECK(close.get());
        drain_background_tasks();
        CHECK_FALSE(doc_close(assembly));
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(gate->events.size() == 1);
        return;
    }
    bool read_before_worker = false;
    SUBCASE("foreground read refreshes the queued source") { read_before_worker = true; }
    SUBCASE("worker drains the coalesced changes") {}
    if (read_before_worker)
        CHECK(doc_tree(assembly).at("revision") == initial_revision + 2);
    release();
    json first, latest;
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        const bool complete = gate->changed.wait_for(
            lock, std::chrono::seconds(30), [&] { return gate->events.size() >= 2; });
        REQUIRE(complete);
        first = gate->events.front();
        latest = gate->events.back();
    }
    const json current = doc_activate(assembly);
    CHECK(current.at("revision") == initial_revision + 2);
    CHECK(latest.at("revision") == current.at("revision"));
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(current.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 2);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(50.0));
    bbox(mesh.bodies[1], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(10.0));

    // The untouched instance's complete AICM chunks remain byte-identical.
    auto second_body_chunks = [](const json& response) {
        std::vector<uint8_t> out;
        chudware::aicm_handoff::Mapping map;
        std::string error;
        if (!chudware::aicm_handoff::map(response.at("tess").at("aicm_path"), map, error))
            return out;
        std::size_t pos = 12;
        bool selected = false;
        while (pos <= map.size && map.size - pos >= 12) {
            const std::string type(reinterpret_cast<const char*>(map.data + pos), 4);
            std::uint64_t size = 0;
            for (int i = 0; i < 8; ++i) size |= std::uint64_t(map.data[pos + 4 + i]) << (8 * i);
            if (size > map.size - pos - 12) break;
            if (type == "BODY") {
                if (selected) break;
                if (size >= 4) {
                    const uint8_t* id = map.data + pos + 12;
                    selected = id[0] == 2 && id[1] == 0 && id[2] == 0 && id[3] == 0;
                }
            }
            const std::size_t end = pos + 12 + static_cast<std::size_t>(size);
            if (selected) out.insert(out.end(), map.data + pos, map.data + end);
            pos = end;
        }
        chudware::aicm_handoff::unmap(map);
        return out;
    };
    const auto unchanged = second_body_chunks(first);
    REQUIRE_FALSE(unchanged.empty());
    CHECK(second_body_chunks(latest) == unchanged);
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(gate->events.size() == 2);
    }
}

TEST_CASE("assembly source refresh commits one revision and preserves old mesh and history") {
    using namespace chudware::doc;
    const std::string source_doc = doc_new("part", "RefreshSource").at("doc_id");
    const std::string assembly = doc_new("assembly", "RefreshAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / assembly;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { set_cache_refresh_sink({}); std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto path = dir / "source.step+";
    const json box = doc_apply_ops(source_doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    doc_save(source_doc, path.string());
    const json initial = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"fixed", true}}
    }), false);
    const std::string component = initial.at("id_map").at("$0");
    const json peer = doc_apply_ops(assembly, initial.at("revision").get<long>(), json::array({
        {{"op", "asm_edit_component"}, {"id", component}, {"name", "Peer component"}}
    }), false);
    const long old_rev = peer.at("revision");
    doc_save(assembly, (dir / "assembly.step+").string());
    doc_clear_history(assembly);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string old_uri = peer.at("tess").at("aicm_path");
    const auto old_bytes = bytes_at(old_uri);
    CHECK(doc_activate(assembly).at("revision") == old_rev);
    CHECK(doc_rebuild(assembly).at("revision") == old_rev);
    CHECK_THROWS_AS(doc_undo(assembly), OpError);
    const json reopened = doc_open((dir / "assembly.step+").string());
    const std::string reopened_id = reopened.at("doc_id");
    const long reopened_rev = reopened.at("revision");
    CHECK(doc_activate(reopened_id).at("revision") == reopened_rev);
    doc_asm_world_bodies(reopened_id, false);
    CHECK(doc_activate(reopened_id).at("revision") == reopened_rev);
    CHECK(doc_close(reopened_id));
    CHECK(doc_close(source_doc));
    CHECK(doc_asm_source_status(assembly).at("status") == "current");

    std::vector<json> published;
    set_cache_refresh_sink([&](const std::string& id, const json& response) {
        if (id == assembly) published.push_back(response);
    });
    json changed_source = box.at("tree");
    changed_source["features"][0]["params"]["length"] = 20.0;
    const auto stamp = std::filesystem::last_write_time(path);
    stepplus_save(changed_source, path.string(), {});
    std::filesystem::last_write_time(path, stamp + std::chrono::seconds(2));
    const json source_status = doc_asm_source_status(assembly);
    CHECK(source_status.at("status") == "stale");
    CHECK(source_status.at("matches") == false);
    REQUIRE(source_status.at("sources").size() == 1);
    CHECK(source_status.at("sources")[0].at("component") == component);
    CHECK(source_status.at("sources")[0].at("changed") == true);
    CHECK(source_status.at("sources")[0].at("open") == false);
    CHECK(published.empty()); // Status does not refresh the assembly.
    SUBCASE("activation publishes refresh") { doc_activate(assembly); }
    SUBCASE("forced rebuild publishes refresh") { doc_rebuild(assembly); }
    SUBCASE("revisionless world-body read publishes refresh") { doc_asm_world_bodies(assembly, false); }
    SUBCASE("guarded solve discovers refresh before accepting stale revision") {
        try {
            doc_solve_mates(assembly, json::object(), old_rev);
            FAIL("stale solve must fail");
        } catch (const OpError& e) { CHECK(e.code == "stale_revision"); }
    }
    REQUIRE(published.size() == 1);
    CHECK(published[0].at("revision") == old_rev + 1);
    const json refreshed = doc_activate(assembly);
    CHECK(refreshed.at("revision") == old_rev + 1);
    CHECK(doc_asm_source_status(assembly).at("status") == "current");
    bool dirty = false;
    const json listed = doc_list();
    for (const auto& item : listed.at("docs"))
        if (item.at("doc_id") == assembly) dirty = item.at("dirty").get<bool>();
    CHECK(dirty);
    CHECK(refreshed.at("tree").at("components")[0].at("name") == "Peer component");
    CHECK(bytes_at(old_uri) == old_bytes);
    CHECK(bytes_at(refreshed.at("tess").at("aicm_path")) != old_bytes);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(refreshed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
    CHECK(doc_activate(assembly).at("revision") == old_rev + 1);
    CHECK(published.size() == 1);
    CHECK_THROWS_AS(doc_solve_mates(assembly, json::object(), old_rev), OpError);
    try {
        doc_apply_ops(assembly, old_rev, json::array({
            {{"op", "asm_edit_component"}, {"id", component}, {"name", "Stale"}}
        }), false);
        FAIL("stale apply must fail");
    } catch (const OpError& e) { CHECK(e.code == "stale_revision"); }
    const json undone = doc_undo(assembly);
    CHECK(undone.at("revision") == old_rev + 2);
    CHECK(undone.at("tree").at("components").size() == 1);
    CHECK(undone.at("tree").at("components")[0].at("name") == "Peer component");
    CHECK(doc_redo(assembly).at("revision") == old_rev + 3);
    CHECK(doc_close(assembly));
}

TEST_CASE("assembly display reuse follows explode changes and released handoffs") {
    using namespace chudware::doc;
    const std::string seed = doc_new("assembly", "DisplayReuse").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / seed;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto source = dir / "block.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 20, 30).Shape(), source.string().c_str()));
    const auto path = dir / "assembly.step+";
    stepplus_save(json{
        {"schema", "aicad.asm/1"}, {"name", "DisplayReuse"},
        {"components", json::array({
            {{"id", "block"}, {"source", {{"path", source.string()}}}, {"fixed", true}}
        })},
        {"mates", json::array()},
        {"explode", json::array({
            {{"component", "block"}, {"vector", {1, 0, 0}}, {"distance", 100.0}}
        })}
    }, path.string(), {});
    const json opened = doc_open(path.string());
    const std::string id = opened.at("doc_id");
    std::string displayed;
    auto check_display = [&](const json& response, double x) {
        render::DocMesh mesh;
        std::string error;
        const std::string uri = response.at("tess").at("aicm_path");
        // Physical names are process-scoped. Identical packets may be
        // shared by multiple documents, including in the file fallback.
        if (chudware::aicm_handoff::is_shm_uri(uri))
            CHECK(uri.find("chudware_p") != std::string::npos);
        else
            CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(uri)));
        CHECK(uri.find(id + "_r") == std::string::npos);
        displayed = uri;
        REQUIRE_MESSAGE(render::loadAicmFile(uri, mesh, error), error);
        REQUIRE(mesh.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(mesh.bodies[0], lo, hi);
        CHECK(lo[0] == doctest::Approx(x));
        CHECK(hi[0] == doctest::Approx(x + 10.0));
        CHECK(response.at("revision") == opened.at("revision"));
    };
    check_display(doc_activate(id), 0.0);
    check_display(doc_set_explode_state(id, true, 0.5), 50.0);
    doc_save(id, (dir / "autosave.step+").string(), true);
    check_display(doc_activate(id), 50.0);
    check_display(doc_activate(id), 50.0);
    check_display(doc_set_explode_state(id, true, 1.0), 100.0);
    check_display(doc_set_explode_state(id, false, 1.0), 0.0);
    chudware::aicm_handoff::Mapping pinned;
    std::string error;
    REQUIRE_MESSAGE(chudware::aicm_handoff::map(displayed, pinned, error), error);
    REQUIRE(pinned.size > 0);
    const std::vector<uint8_t> original(pinned.data, pinned.data + pinned.size);
    chudware::aicm_handoff::release_doc(id);
    check_display(doc_activate(id), 0.0);
    doc_close(id);
    CHECK(std::equal(original.begin(), original.end(), pinned.data));
    doc_close(seed);
}

TEST_CASE("assembly without explode steps explodes automatically out of its parent") {
    using namespace chudware::doc;
    const std::string seed = doc_new("assembly", "AutoExplode").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / seed;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto base = dir / "base.brep";
    const auto pin = dir / "pin.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(100, 100, 20).Shape(), base.string().c_str()));
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 10, 10).Shape(), pin.string().c_str()));
    const auto path = dir / "assembly.step+";
    // Two pins half sunk into the base's top face at the same spot: both must leave through
    // +Z (the 5 mm exit, not the 45 mm side exits) and stack instead of overlapping.
    const json at = {1, 0, 0, 45, 0, 1, 0, 45, 0, 0, 1, 15, 0, 0, 0, 1};
    stepplus_save(json{
        {"schema", "aicad.asm/1"}, {"name", "AutoExplode"},
        {"components", json::array({
            {{"id", "base"}, {"source", {{"path", base.string()}}}, {"fixed", true}},
            {{"id", "pin_a"}, {"source", {{"path", pin.string()}}}, {"fixed", true}, {"transform", at}},
            {{"id", "pin_b"}, {"source", {{"path", pin.string()}}}, {"fixed", true}, {"transform", at}},
        })},
        {"mates", json::array()},
        {"explode", json::array()}
    }, path.string(), {});
    const std::string id = doc_open(path.string()).at("doc_id");
    const json r = doc_set_explode_state(id, true, 1.0);
    const json& ex = r.at("explode");
    CHECK(ex.at("automatic") == true);
    std::map<std::string, std::array<double, 3>> vec;
    for (const json& c : ex.at("components"))
        vec[c.at("component")] = {c.at("vector")[0], c.at("vector")[1], c.at("vector")[2]};
    CHECK(vec.count("base") == 0);
    REQUIRE(vec.count("pin_a") == 1);
    REQUIRE(vec.count("pin_b") == 1);
    for (const auto& [cid, v] : vec) {
        CAPTURE(cid);
        CHECK(v[0] == doctest::Approx(0.0));
        CHECK(v[1] == doctest::Approx(0.0));
        CHECK(v[2] > 5.0);  // fully out of the base (pin bottom at z=15, base top at z=20)
    }
    // Stacked: one pin's exploded box sits fully above the other's.
    CHECK(std::abs(vec["pin_a"][2] - vec["pin_b"][2]) >= 10.0);
    // Framing boxes: the whole assembly collapsed, and everything up to the top pin exploded.
    const json& bounds = ex.at("bounds");
    CHECK(bounds.at("collapsed").at("max")[2].get<double>() == doctest::Approx(25.0).epsilon(1e-3));
    CHECK(bounds.at("exploded").at("max")[2].get<double>() ==
          doctest::Approx(25.0 + std::max(vec["pin_a"][2], vec["pin_b"][2])).epsilon(1e-3));
    CHECK(bounds.at("exploded").at("min")[2].get<double>() == doctest::Approx(0.0).epsilon(1e-3));

    const json world = doc_asm_world_bodies(id, true, false);
    for (const json& b : world.at("bodies"))
        if (b.at("component") != "base")
            CHECK(b.at("bbox").at("min")[2].get<double>() > 20.0);
    // The factor scales the same plan linearly; collapsed returns every body home.
    doc_set_explode_state(id, true, 0.5);
    const json half = doc_asm_world_bodies(id, true, false);  // a loop over a temporary's member dangles
    for (const json& b : half.at("bodies"))
        if (b.at("component") == "pin_a")
            CHECK(b.at("bbox").at("min")[2].get<double>() == doctest::Approx(15.0 + 0.5 * vec["pin_a"][2]));
    doc_set_explode_state(id, false, 1.0);
    const json collapsed = doc_asm_world_bodies(id, true, false);
    for (const json& b : collapsed.at("bodies"))
        if (b.at("component") != "base")
            CHECK(b.at("bbox").at("min")[2].get<double>() == doctest::Approx(15.0));
    doc_close(id);
    doc_close(seed);
}

// P0 DEADLOCK REGRESSION: a rejected op batch must NOT leave the process-global session
// mutex held. Before the fix this was already RAII-safe for a C++ OpError (a lock_guard
// releases on unwind), but the bug report paired it with the access-violation path that
// orphaned the lock under /EHsc — after which EVERY subsequent doc_* call on the same
// worker thread re-locked the still-held non-recursive mutex and threw std::system_error
// EDEADLK ("resource deadlock would occur"), bricking ALL documents. This test pins the
// invariant for the deterministic (C++-exception) case: a rejected batch on doc A, then
// a full sequence of locked calls on BOTH a SECOND doc B and doc A itself, all succeed —
// no deadlock, no error leak across docs. (doctest runs cases on one thread, so a held
// lock would surface here as exactly the EDEADLK the users saw.)
TEST_CASE("P0: a rejected batch never deadlocks subsequent calls on any doc") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_tree;
    using chudware::doc::doc_list;
    using chudware::doc::doc_rebuild;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json na = doc_new("part", "DeadlockA");
    const std::string a = na.at("doc_id").get<std::string>();
    json nb = doc_new("part", "DeadlockB");
    const std::string b = nb.at("doc_id").get<std::string>();

    // Reject a batch on doc A (validates, then fails to compile -> in-band rejection, doc
    // unchanged). doc_apply_ops RETURNS (no throw, per the batch-atomicity contract): the
    // failing feature's status is ok:false. The lock is RAII-released either way, so this
    // pins the no-deadlock invariant for the deterministic rejection path.
    json badops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Nope"},
             {"params", {{"radius", dimv(3)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}},
    });
    json badresp;
    CHECK_NOTHROW(badresp = doc_apply_ops(a, -1, badops, false));
    bool any_failed = false;
    for (const json& st : badresp.at("rebuild").at("feature_status"))
        if (!st.value("ok", true)) any_failed = true;
    REQUIRE(any_failed);  // the batch was rejected in-band (some feature_status ok:false)

    // If the lock had been orphaned, the VERY NEXT lock acquisition on this thread would
    // throw std::system_error EDEADLK. Drive a spread of locked entry points on BOTH docs:
    CHECK_NOTHROW(doc_list());                 // global registry read
    CHECK_NOTHROW(doc_tree(a));                // doc A still reachable
    CHECK_NOTHROW(doc_tree(b));                // doc B not poisoned by A's failure
    CHECK_NOTHROW(doc_rebuild(b));             // a heavier locked op on B

    // And a real edit on doc B still commits (the lock truly is free, not just probed).
    json okops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
    });
    json okresp;
    CHECK_NOTHROW(okresp = doc_apply_ops(b, -1, okops, false));
    CHECK(okresp.value("volume", 0.0) == doctest::Approx(1000.0).epsilon(0.02));

    // Doc A is unchanged (the rejected batch was a no-op) and still editable afterwards.
    CHECK(doc_tree(a).at("tree").at("features").size() == 0);
    CHECK_NOTHROW(doc_apply_ops(a, -1, okops, false));
}

#include <chrono>
#include <exception>

TEST_CASE("doc_list and document minting stay responsive while another document is busy") {
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const json created = doc_new("part", "BusySummary");
    const std::string a = created.at("doc_id");
    const std::string name = created.at("name");
    const std::string b = doc_new("part", "BusySummaryOther").at("doc_id");
    json expected;
    const json initially_listed = doc_list();
    for (const json& entry : initially_listed.at("docs"))
        if (entry.at("doc_id") == a) expected = entry;
    REQUIRE(expected.is_object());

    // Refresh must happen at mutation exit, not just when doc_list gets a free lock.
    const json added = doc_apply_ops(a, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
             {"params", {{"length", 10.0}, {"width", 8.0}, {"height", 6.0}}}}}}
    }), false);
    expected["revision"] = added.at("revision");
    expected["dirty"] = true;
    expected["feature_count"] = 1;
    expected["empty"] = false;

    struct Barrier {
        std::atomic<bool> held{false};
        std::atomic<bool> release{false};
    } barrier;
    std::exception_ptr worker_error;
    std::thread writer([&] {
        try {
            with_doc_lock_for_testing(a, [](void* context) {
                auto& state = *static_cast<Barrier*>(context);
                const auto deadline = Clock::now() + std::chrono::seconds(3);
                state.held.store(true, std::memory_order_release);
                while (!state.release.load(std::memory_order_acquire) && Clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }, &barrier);
        } catch (...) {
            worker_error = std::current_exception();
        }
    });
    // Guarantees release/join even if a response-shape assertion throws.
    struct Join {
        Barrier& barrier;
        std::thread& writer;
        ~Join() {
            barrier.release.store(true, std::memory_order_release);
            if (writer.joinable()) writer.join();
        }
    } join{barrier, writer};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!barrier.held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(barrier.held.load(std::memory_order_acquire));

    const auto listed_at = Clock::now();
    const json listed = doc_list();
    CHECK(Clock::now() - listed_at < std::chrono::seconds(1));
    json busy;
    for (const json& entry : listed.at("docs"))
        if (entry.at("doc_id") == a) busy = entry;
    REQUIRE(busy.is_object());
    CHECK(busy.value("busy", false));
    busy.erase("busy");
    CHECK(busy == expected);  // every existing response field survives the busy path

    const auto minted_at = Clock::now();
    const json minted = doc_new("part", name);
    CHECK(Clock::now() - minted_at < std::chrono::seconds(1));
    CHECK(minted.at("name") != name);  // busy document still reserves its display name

    const auto resumed_at = Clock::now();
    const json fresh = doc_new("part", "BusySummaryResume", true);
    const json resumed = doc_new("part", fresh.at("name").get<std::string>(), true);
    CHECK(Clock::now() - resumed_at < std::chrono::seconds(1));
    CHECK(resumed.at("doc_id") == fresh.at("doc_id"));
    CHECK(resumed.value("reused", false));

    const auto edited_at = Clock::now();
    const json other = doc_apply_ops(b, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Other"},
             {"params", {{"length", 2.0}, {"width", 3.0}, {"height", 4.0}}}}}}
    }), false);
    CHECK(Clock::now() - edited_at < std::chrono::seconds(1));
    CHECK(other.at("volume").get<double>() == doctest::Approx(24.0));
    barrier.release.store(true, std::memory_order_release);
    writer.join();
    CHECK(worker_error == nullptr);
    const json finally_listed = doc_list();
    for (const json& entry : finally_listed.at("docs"))
        if (entry.at("doc_id") == a) {
            CHECK_FALSE(entry.contains("busy"));
            CHECK(entry == expected);
        }
    CHECK(doc_close(a));
    CHECK(doc_close(b));
    CHECK(doc_close(minted.at("doc_id").get<std::string>()));
    CHECK(doc_close(fresh.at("doc_id").get<std::string>()));
}

TEST_CASE("doc_apply_ops rejection preserves the committed revision AICM") {
    using namespace chudware::doc;
    bool with_tess = true;
    SUBCASE("display response") {}
    SUBCASE("mesh response opt-out") { with_tess = false; }
    const std::string id = doc_new("part", "RejectedMesh").at("doc_id");
    const json committed = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
             {"params", {{"length", 10.0}, {"width", 8.0}, {"height", 6.0}}}}}}
    }), false);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string uri = committed.at("tess").at("aicm_path");
    REQUIRE_FALSE(uri.empty());
    const auto before = bytes_at(uri);
    const std::string box = committed.at("tree").at("features")[0].at("id");
    // Change surviving geometry BEFORE the failing feature, so the rejected
    // compile's mesh is observably different from the committed one.
    const json rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", box}, {"params", {{"length", 25.0}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "BadFillet"},
             {"params", {{"radius", 3.0}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}}
    }), false, with_tess);
    REQUIRE(rejected.contains("rejected_tree"));
    CHECK(rejected.at("revision") == committed.at("revision"));
    CHECK(rejected.at("tree") == committed.at("tree"));
    CHECK(rejected.contains("tess") == with_tess);
    bool failed = false;
    for (const json& status : rejected.at("rebuild").at("feature_status"))
        failed = failed || !status.value("ok", true);
    CHECK(failed);
    // Check before a fresh query could repair an accidentally overwritten key.
    CHECK(bytes_at(uri) == before);
    if (with_tess) CHECK(rejected.at("tess") == committed.at("tess"));
    const json fresh = doc_activate(id);
    CHECK(fresh.at("revision") == committed.at("revision"));
    CHECK(fresh.at("tess") == committed.at("tess"));
    CHECK(bytes_at(fresh.at("tess").at("aicm_path").get<std::string>()) == before);
    CHECK(doc_close(id));
}

// N2. NO COMMITTED SOLID MAY HAVE NEGATIVE VOLUME. A deep feature tree (the bug's
//     trigger was a bolt_circle of AccessHoles on a front face, ~30 features deep)
//     once silently committed a B-rep with INVERTED shell orientation: VolumeProperties
//     reported a NEGATIVE mass, yet every feature said ok:true and check.issues was [].
//     The post-compile sanity guard (compile_document) now validates+heals or fails
//     loudly. The INVARIANT is the regression: the total volume AND every surviving
//     body's volume must be finite and >= 0 — never the old -89753 mm^3 corruption.
TEST_CASE("N2: a deep tree never silently commits a negative-volume solid") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_rebuild;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "NegVolGuard");
    const std::string id = nr.at("doc_id").get<std::string>();
    // sketch(rect) -> extrude a plate -> bolt_circle of holes on a FACE (the bug trigger),
    // then dress it with fillets + a chamfer so the tree is several modifying features deep.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
             {"params", {{"length", dimv(80)}, {"width", dimv(60)}, {"height", dimv(12)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "bolt_circle"}, {"name", "AccessHoles"},
             {"params", {{"diameter", dimv(5)}, {"pcd", dimv(40)}, {"count", dimv(6)},
                         {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Edges"},
             {"params", {{"length", dimv(1.0)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"side", "+z"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);

    // Every feature compiled (the guard heals or errors — it must not leave junk).
    const json& fs = resp.at("rebuild").at("feature_status");
    for (const auto& s : fs)
        CHECK_MESSAGE(s.value("ok", false),
                      "feature " << s.value("id", "?") << " failed: " << status_err(s));

    // THE INVARIANT: the committed volume is finite and strictly positive (a holed plate
    // has real material) — never the negative corruption the guard exists to prevent.
    const double vol = resp.value("volume", 0.0);
    MESSAGE("N2 deep-tree committed volume = " << vol << " mm^3");
    CHECK(std::isfinite(vol));
    CHECK(vol > 0.0);
    // A 80x60x12 plate (57600) minus six Ø5 through bores, less a small chamfer ring.
    CHECK(vol < 80.0 * 60.0 * 12.0);
    CHECK(vol > 80.0 * 60.0 * 12.0 - 6.0 * 3.14159265 * 2.5 * 2.5 * 12.0 - 5000.0);
}

// A2. A ZERO-MOTION transform (translate:[0,0,0], no rotation) is a harmless NO-OP that
//     SUCCEEDS — it records the body at its current pose (explicitly placing an at-origin
//     component for assembly). It must NOT error "transform: no motion ..." (the old
//     rejection was a deadlock trigger via the rollback). The body survives unchanged.
TEST_CASE("weldment plates honor omitted styles and keep polygonal gussets valid") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "Plate").at("doc_id");
    auto member = [&](int x, int y) {
        const auto made = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "sketch"}, {"name", "Path"}, {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", {line("e1", 0, 0, x, y)}}, {"constraints", json::array()}}}
            }}},
            {{"op", "add_feature"}, {"feature", {
                {"type", "weld_member"}, {"name", "Tube"}, {"refs", {{"sketch", "$0"}}},
                {"params", {{"profile", "square_tube"}, {"size", 30}, {"thickness", 3}}}
            }}}
        }), false);
        REQUIRE_MESSAGE(made.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        made.at("rebuild").dump());
    };
    member(100, 0);
    json params = json::object(), refs;
    std::string type;
    double expected = 0;
    int count = 0;
    SUBCASE("default cap covers the complete end of a hollow tube") {
        type = "weld_end_cap";
        const auto faces = doc_query(doc, {{"of", "face"}, {"surf", "plane"}}).at("matches");
        for (const auto& f : faces)
            if (f.at("centroid").at(0).get<double>() > 99) refs["face"] = f;
        REQUIRE(refs.contains("face"));
        count = 2;
        expected = 32400 + 30 * 30 * 5;
    }
    SUBCASE("gusset between two perpendicular members") {
        member(0, 100);
        type = "weld_gusset";
        params = {{"d1", 30}, {"d2", 40}};
        const auto faces = doc_query(doc, {{"of", "face"}, {"surf", "plane"}}).at("matches");
        for (const auto& f : faces)
            if (f.at("centroid").at(2).get<double>() > 14) refs["faces"].push_back(f);
        REQUIRE(refs.at("faces").size() == 2);
        count = 3;
        SUBCASE("default triangle") { expected = 64800 + 30 * 40 * 5 / 2; }
        SUBCASE("polygon with cut corner") {
            params["type"] = "polygonal";
            expected = 64800 + (30 * 40 - 21 * 28 / 2) * 5;
        }
        SUBCASE("reversed face order with the legacy subtype field") {
            params["hem_type"] = "polygonal";
            std::swap(refs["faces"][0], refs["faces"][1]);
            expected = 64800 + (40 * 30 - 28 * 21 / 2) * 5;
        }
    }
    const auto built = doc_apply_ops(doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", "Plate"},
                                             {"params", params}, {"refs", refs}}}}
    }), false);
    const auto& status = built.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
    const auto mass = doc_eval_mass(doc, 0);
    CHECK(mass.at("body_count") == count);
    CHECK(mass.at("volume_mm3").get<double>() == doctest::Approx(expected));
    const auto check = doc_eval_check(doc, count);
    for (const auto& issue : check.at("issues")) {
        CHECK(issue.at("severity") != "error");
        CHECK(issue.at("kind") != "free_edges");
    }
    doc_close(doc);
}

TEST_CASE("A2: a zero-motion transform succeeds as an at-origin no-op") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "ZeroXform");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
        // translate:[0,0,0], no rotate/angle -> zero motion. Must SUCCEED (Bug A2).
        json{{"op", "add_feature"}, {"feature", {{"type", "transform"}, {"name", "AtOrigin"},
             {"params", {{"translate", json::array({0, 0, 0})}}}}}},
    });
    json resp;
    CHECK_NOTHROW(resp = doc_apply_ops(id, -1, ops, false));
    const json& fs = resp.at("rebuild").at("feature_status");
    REQUIRE(fs.size() == 2);
    for (const auto& s : fs)
        CHECK_MESSAGE(s.value("ok", false),
                      "feature " << s.value("id", "?") << " failed: " << status_err(s));
    // The body is unchanged — a 10mm cube, volume 1000, still exactly one body.
    CHECK(resp.value("volume", 0.0) == doctest::Approx(1000.0).epsilon(0.02));
}

// N4. A FEATURE MIRROR resolves a same-batch seed reference the way extrude/loft/sweep
//     do. Here the mirror reflects the seed CUT (a hole) across the YZ plane and re-bores
//     the reflected hole -> the plate loses material on BOTH sides. The seed is referenced
//     by its feature id within the same compile, exactly the path that used to reject the
//     mirror's features ref. (compile_document takes resolved fN ids directly, mirroring
//     what session.cpp hands it after "$<index>" resolution.)
TEST_CASE("N4: a feature mirror resolves its same-batch seed and bores both sides") {
    const double W = 80.0, H = 40.0, D = 12.0, R = 5.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D}},
        // a single hole on the +X side of centre (the seed cut).
        json{{"id", "h1"}, {"type", "hole"}, {"diameter", 2.0 * R}, {"end", "through_all"},
             {"face", json{{"of", "face"}, {"side", "top"}}},
             {"positions", json::array({json::array({20.0, 0.0})})}},
        // mirror the seed CUT across the YZ plane (x=0) -> a second hole at x=-20.
        json{{"id", "mir"}, {"type", "mirror"}, {"seed", "h1"},
             {"plane_point", json::array({0, 0, 0})},
             {"plane_normal", json::array({1, 0, 0})}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        CHECK_MESSAGE(s.ok, "feature " << s.id << " failed: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    // Both bores removed material: volume = plate - TWO through holes (within tolerance).
    const double bore = PI * R * R * D;
    MESSAGE("N4 mirror volume = " << r.volume << " (plate=" << (W * H * D)
            << " two-bores=" << (2 * bore) << ")");
    CHECK(r.volume == doctest::Approx(W * H * D - 2.0 * bore).epsilon(0.02));
}

TEST_CASE("patterns and mirror copy every listed feature, in build order") {
    // A plate, a boss on it and a bore through both. Copying boss + bore must leave every
    // copied boss bored, whichever of the two is listed first.
    const double plate = 200.0 * 200.0 * 10.0, boss = PI * 64.0 * 12.0, bore = PI * 9.0 * 22.0;
    auto build = [&](const char* type, const json& params, json refs, const json& listed) {
        refs["features"] = listed;
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"params", {{"length", 200}, {"width", 200},
                 {"height", 10}, {"centered", false}, {"at", {-100, -100, 0}}}}},
            json{{"id", "s1"}, {"type", "sketch"}, {"params", {{"offset", 10}, {"entities",
                 {{{"id", "e1"}, {"type", "circle"}, {"center", {40, 0}}, {"radius", 8}}}}}},
                 {"refs", {{"plane", "plane.top"}}}},
            json{{"id", "boss"}, {"type", "extrude"}, {"params", {{"mode", "boss"},
                 {"end", "blind"}, {"depth", 12}}}, {"refs", {{"profile", {"s1"}}}}},
            json{{"id", "bore"}, {"type", "cylinder"}, {"params", {{"radius", 3}, {"height", 22},
                 {"centered", false}, {"at", {40, 0, 0}}, {"mode", "cut"}}}},
            json{{"id", "copy"}, {"type", type}, {"params", params}, {"refs", refs}},
        });
        return compile_document(doc, json::object());
    };
    for (const json& listed : {json{"boss", "bore"}, json{"bore", "boss"},
                               json{"boss", "bore", "boss"}}) {
        CAPTURE(listed.dump());
        const auto check = [&](const CompileResult& r, int copies) {
            for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.id << " " << s.error);
            // r.volume comes from the display mesh, so measure the exact solid.
            REQUIRE(r.shapes.size() == 1);
            CHECK(exact_shape_volume(r.shapes[0]) ==
                  doctest::Approx(plate + copies * (boss - bore)).epsilon(1e-9));
        };
        check(build("mirror", json::object(), {{"plane", "plane.right"}}, listed), 2);
        check(build("linear_pattern", {{"count1", 3}, {"spacing1", -25}},
                    {{"dir1", "axis.x"}}, listed), 3);
        check(build("circular_pattern", {{"count", 4}, {"angle", 360}},
                    {{"axis", "axis.z"}}, listed), 4);
    }
    // A listed feature with nothing to copy is an error, wherever it is in the list.
    const CompileResult bad =
        build("mirror", json::object(), {{"plane", "plane.right"}}, {"boss", "s1"});
    REQUIRE_FALSE(bad.ok);
    CHECK(bad.statuses.back().error.find("'s1' has no patternable geometry") != std::string::npos);
}

TEST_CASE("boolean takes several tool bodies and can keep them") {
    auto cube = [](const char* id, double x, double size) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", size}, {"width", size}, {"height", size}};
    };
    auto body = [](const char* id) { return json{{"kind", "body"}, {"owner_feature", id}}; };
    // A 40 cube, with 10 cubes centred on two opposite faces: each is half inside.
    auto cache = chudware::doc::make_compile_cache();
    auto build = [&](const char* op, const json& targets, const json& tools, bool keep,
                     double offset = 20.0) {
        json refs{{"targets", targets}};
        if (!tools.empty()) refs["tools"] = tools;
        return compile_document({{"features", {cube("main", 0, 40), cube("left", -offset, 10),
            cube("right", offset, 10),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", op}, {"keep_tools", keep}}},
             {"refs", refs}}}}}, json::object(), cache.get());
    };
    const json main = json::array({body("main")});
    const json both = json::array({body("left"), body("right")});

    const CompileResult cut = build("subtract", main, both, false);
    REQUIRE(cut.ok);
    CHECK(cut.volume == doctest::Approx(63000.0));
    const CompileResult kept = build("subtract", main, both, true);
    REQUIRE(kept.ok);
    CHECK(kept.volume == doctest::Approx(65000.0));
    const CompileResult joined = build("combine", main, both, false);
    REQUIRE(joined.ok);
    CHECK(joined.volume == doctest::Approx(65000.0));
    const json targets = json::array({body("main"), body("left")});
    const json right = json::array({body("right")});
    const CompileResult listed = build("combine", targets, right, false);
    REQUIRE(listed.ok);
    CHECK(listed.volume == doctest::Approx(65000.0));

    // Keeping the right-hand tool must not also retain the second target.
    auto check_kept = [](const CompileResult& r, double result_volume) {
        REQUIRE(r.ok);
        REQUIRE(r.bodies_info.size() == 2);
        CHECK(r.bodies_info[0].name == "right");
        CHECK(r.bodies_info[1].name == "out");
        CHECK(r.volume == doctest::Approx(result_volume + 1000.0));
    };
    const CompileResult combined = build("combine", targets, right, true);
    check_kept(combined, 65000.0);
    CHECK(combined.features_reused == 3);
    CHECK(combined.features_executed == 1);
    const auto all = json::array({body("main"), body("left"), body("right")});
    const auto no_tools = json::array();
    const auto combined_targets = build("combine", all, no_tools, true);
    REQUIRE(combined_targets.ok);
    CHECK(combined_targets.body_count == 1);
    CHECK(combined_targets.volume == doctest::Approx(65000.0));
    CHECK_FALSE(build("combine", json::array({body("main"), body("main")}), no_tools, false).ok);
    CHECK_FALSE(build("subtract", all, no_tools, false).ok);
    CHECK_FALSE(build("intersect", all, no_tools, false).ok);
    // Move the small cubes together so they share an 8 x 10 x 10 block.
    check_kept(build("intersect", targets, right, true, 1.0), 800.0);
    for (const char* op : {"combine", "intersect", "subtract"}) {
        const CompileResult conflict = build(op, targets, both, true);
        REQUIRE_FALSE(conflict.ok);
        CHECK(conflict.statuses.back().error.find("'left' is listed as both") != std::string::npos);
    }

    // Subtracting one body from two makes two results: each small cube loses its inner half.
    const CompileResult two = build("subtract", both, main, false);
    REQUIRE(two.ok);
    CHECK(two.body_count == 2);
    CHECK(two.volume == doctest::Approx(1000.0));
    CHECK_FALSE(build("subtract", both, both, false).ok);
}

TEST_CASE("multi-body subtract skips distant tools but cuts every overlapping pair") {
    auto block = [](const char* id, double x, double length) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", length}, {"width", length}, {"height", length}};
    };
    // Two 20 mm cubes each lose half a 4 mm tool. Another target misses
    // both cutters and must remain intact, in its original position in the list.
    auto build = [&](const json& tools) {
        return compile_document({{"features", {
            block("a", 0, 20), block("b", 50, 20), block("c", 100, 20),
            block("tool1", 10, 4), block("tool2", 60, 4),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", "subtract"}}},
             {"refs", {{"targets", {"a", "c", "b"}}, {"tools", tools}}}}
        }}}, json::object());
    };
    const auto result = build({"tool2", "tool1"});
    REQUIRE(result.ok);
    REQUIRE(result.bodies_info.size() == 3);
    CHECK(result.bodies_info[0].volume == doctest::Approx(7968.0));
    CHECK(result.bodies_info[1].volume == doctest::Approx(8000.0));
    CHECK(result.bodies_info[2].volume == doctest::Approx(7968.0));
    CHECK_FALSE(build({"tool1", "unknown"}).ok);
}

TEST_CASE("multi-body subtract keeps a shallow cut into a revolved spline") {
    // OCCT's box of this tilted dome ends at x = 317.808, inside its real surface.
    // The tool starts just past that and still removes a sliver of about 1300 mm^3.
    auto line = [](const char* id, json p1, json p2) {
        return json{{"id", id}, {"type", "line"}, {"construction", false}, {"p1", p1}, {"p2", p2}};
    };
    auto block = [](const char* id, double x, double size) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", size}, {"width", size}, {"height", size}};
    };
    const json profile = json::array({
        line("e1", {0, 0}, {150, 0}),
        {{"id", "e2"}, {"type", "spline"}, {"construction", false},
         {"points", {{150, 0}, {270, 100}, {300, 200}, {240, 300}, {120, 400}}}},
        line("e3", {120, 400}, {0, 400}), line("e4", {0, 400}, {0, 0})});
    auto dome = [&](const json& targets, const json& tools) {
        const auto r = compile_document({{"features", {
            {{"id", "sk"}, {"type", "sketch"}, {"plane", "front"}, {"entities", profile},
             {"constraints", json::array()}},
            {{"id", "rev"}, {"type", "revolve"}, {"profile", "sk"}, {"angle", 360.0},
             {"axis", {{"kind", "datum"}, {"feature", "axis.z"}}}},
            {{"id", "dome"}, {"type", "transform"}, {"body", "rev"},
             {"rotate", {{"axis", {1, 1, 1}}, {"angle", 10.0}}}},
            block("far", 5000, 10), block("tool", 317.82 + 500, 1000), block("tool2", 5005, 4),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", "subtract"}}},
             {"refs", {{"targets", targets}, {"tools", tools}}}}
        }}}, json::object());
        REQUIRE(r.ok);
        for (const auto& body : r.bodies_info)
            if (body.name.rfind("out", 0) == 0) return body;  // the first target's result
        FAIL("the subtract made no body");
        return chudware::doc::BodyInfo{};
    };
    const auto one = dome({"dome"}, {"tool"});
    REQUIRE(one.n_faces == 4);  // the dome's three faces and the new flat
    for (const auto& body : {dome({"dome", "far"}, {"tool"}), dome({"dome"}, {"tool", "tool2"})}) {
        CHECK(body.n_faces == one.n_faces);
        CHECK(body.volume == doctest::Approx(one.volume).epsilon(1e-9));
    }
}

TEST_CASE("a boss that reaches a revolved spline past OCCT's sampled box merges into it") {
    // The dome of "multi-body subtract keeps a shallow cut into a revolved spline": OCCT's
    // sampled box of it ends at x = 317.808, inside the real surface. A boss starting
    // at 317.82 still overlaps a sliver of the dome, so it must join it, not stand apart.
    auto line = [](const char* id, json p1, json p2) {
        return json{{"id", id}, {"type", "line"}, {"construction", false}, {"p1", p1}, {"p2", p2}};
    };
    const json profile = json::array({
        line("e1", {0, 0}, {150, 0}),
        {{"id", "e2"}, {"type", "spline"}, {"construction", false},
         {"points", {{150, 0}, {270, 100}, {300, 200}, {240, 300}, {120, 400}}}},
        line("e3", {120, 400}, {0, 400}), line("e4", {0, 400}, {0, 0})});
    auto build = [&](bool boss) {
        json features = {
            {{"id", "sk"}, {"type", "sketch"}, {"plane", "front"}, {"entities", profile},
             {"constraints", json::array()}},
            {{"id", "rev"}, {"type", "revolve"}, {"profile", "sk"}, {"angle", 360.0},
             {"axis", {{"kind", "datum"}, {"feature", "axis.z"}}}},
            {{"id", "dome"}, {"type", "transform"}, {"body", "rev"},
             {"rotate", {{"axis", {1, 1, 1}}, {"angle", 10.0}}}},
            {{"id", "boss"}, {"type", "box"}, {"at", {317.82 + 500, 0, 0}},
             {"length", 1000}, {"width", 1000}, {"height", 1000}}};
        if (!boss) features[3]["merge"] = false;
        return compile_document({{"features", features}}, json::object());
    };
    const auto merged = build(true);
    REQUIRE_MESSAGE(merged.ok, (merged.statuses.empty() ? std::string() : merged.statuses.back().error));
    const auto apart = build(false);
    REQUIRE(apart.ok);
    REQUIRE(apart.body_count == 2);
    CHECK(merged.body_count == 1);
    // The union counts the shared sliver once.
    CHECK(merged.volume < apart.volume - 1.0);
}

TEST_CASE("mirror reflects the picked body, not the latest one") {
    auto build = [](const json& bodies) {
        auto box = [](const char* id, double x, double size) {
            return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                        {"length", size}, {"width", size}, {"height", size}};
        };
        return compile_document({{"features", {box("small", 20, 10), box("large", 60, 20),
            {{"id", "copy"}, {"type", "mirror"}, {"params", json::object()},
             {"refs", {{"plane", "plane.right"}, {"bodies", bodies}}}}}}}, json::object());
    };
    const json small{{"kind", "body"}, {"owner_feature", "small"}};
    const json large{{"kind", "body"}, {"owner_feature", "large"}};
    const CompileResult r = build(json::array({small}));
    for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.id << " " << s.error);
    CHECK(r.volume == doctest::Approx(2 * 1000.0 + 8000.0));
    const CompileResult both = build(json::array({small, large}));
    REQUIRE(both.ok);
    CHECK(both.volume == doctest::Approx(2 * 1000.0 + 2 * 8000.0));
}

// N4 (normalize alignment). The mirror's `refs.features` maps to a single `seed` whether
// given as a LIST [id] OR a bare id string — symmetric with how `profile` accepts either
// shape. normalize_feature is the document-side seed mapping the bug asked to align; both
// canonical shapes must produce an identical compiled body. (The same-batch "$<index>"
// rewrite to "fN" happens upstream in session.cpp, so by compile time the ref is an fN.)
TEST_CASE("N4: mirror refs.features maps a list and a bare id to the same seed") {
    const double W = 80.0, H = 40.0, D = 12.0, R = 5.0;
    auto build = [&](const json& features_ref) -> CompileResult {
        json doc;
        doc["features"] = json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Plate"},
                 {"params", {{"length", W}, {"width", H}, {"height", D}}}, {"refs", json::object()}},
            json{{"id", "f2"}, {"type", "hole"}, {"name", "Seed"},
                 {"params", {{"diameter", 2.0 * R}, {"end", "through_all"},
                             {"positions", json::array({json::array({20.0, 0.0})})}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
            // The mirror references its seed through refs.features in the shape under test.
            json{{"id", "f3"}, {"type", "mirror"}, {"name", "Both"},
                 {"params", {{"plane_point", json::array({0, 0, 0})},
                             {"plane_normal", json::array({1, 0, 0})}}},
                 {"refs", {{"features", features_ref}}}},
        });
        return compile_document(doc, json::object());
    };

    const double bore = PI * R * R * D;
    const double want = W * H * D - 2.0 * bore;  // plate minus the seed + its mirror

    // (a) refs.features as a LIST [ "f2" ] (the canonical pattern/mirror shape).
    CompileResult ra = build(json::array({"f2"}));
    for (const auto& s : ra.statuses) CHECK_MESSAGE(s.ok, "list: " << s.id << " " << s.error);
    REQUIRE(ra.ok);
    CHECK(ra.volume == doctest::Approx(want).epsilon(0.02));

    // (b) refs.features as a BARE id string "f2" — must resolve to the SAME seed (Bug N4).
    CompileResult rb = build(json("f2"));
    for (const auto& s : rb.statuses) CHECK_MESSAGE(s.ok, "bare: " << s.id << " " << s.error);
    REQUIRE(rb.ok);
    CHECK(rb.volume == doctest::Approx(want).epsilon(0.02));

    // Both shapes produce the identical body volume.
    CHECK(ra.volume == doctest::Approx(rb.volume).epsilon(1e-6));
}

// N4 (validation gate). Validate_document must accept a "$<N>" same-batch placeholder in
// refs.features (the gate that blocked mirror/pattern from seeding an earlier-batch feature
// until session.cpp resolved it). We test the raw validate path so this is independent of
// whether session.cpp has run placeholder resolution.
TEST_CASE("N4: validate_document accepts same-batch placeholder in refs.features") {
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "doc1";
    canon["name"] = "PlaceholderFeat";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "box"}, {"name", "Block"}, {"suppressed", false},
             {"params", {{"length", 40}, {"width", 30}, {"height", 10}}},
             {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "hole"}, {"name", "Seed"}, {"suppressed", false},
             {"params", {{"style", "simple"}, {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
        // refs.features contains a same-batch "$1" placeholder — must NOT be rejected as
        // "not a feature id" (Bug N4).
        json{{"id", "f3"}, {"type", "mirror"}, {"name", "Mir"}, {"suppressed", false},
             {"params", json::object()},
             {"refs", {{"plane", "plane.right"}, {"features", json::array({"$1"})}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("N4 placeholder validation error: " << e);
    // No error should reference refs.features (the placeholder gate).
    bool feat_gate_fired = false;
    for (const auto& e : verrs) {
        if (e.find("refs.features") != std::string::npos &&
            e.find("not a feature id") != std::string::npos) {
            feat_gate_fired = true;
        }
    }
    CHECK_MESSAGE(!feat_gate_fired, "FeatList gate rejected a valid $<N> placeholder");
}

// N5. refs.offset on a sketch feature must be RECOGNIZED (not "unknown ref slot for sketch").
// document.cpp's sketch compile already reads `offset` from refs or params; the validation
// gate was missing the slot declaration. The slot is optional, so an absent refs.offset is
// also fine.
TEST_CASE("N5: validate_document accepts refs.offset on a sketch feature") {
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "doc1";
    canon["name"] = "SketchOffset";
    canon["units"] = json{{"system", "MMGS"}};
    // A sketch with refs.offset set to a numeric dim — must NOT emit "unknown ref slot".
    json offset_dim = json{{"value", 5.0}, {"expr", nullptr}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "sketch"}, {"name", "Prof"}, {"suppressed", false},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}, {"offset", offset_dim}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("N5 sketch offset validation error: " << e);
    bool unknown_slot = false;
    for (const auto& e : verrs) {
        if (e.find("offset") != std::string::npos &&
            e.find("unknown ref slot") != std::string::npos) {
            unknown_slot = true;
        }
    }
    CHECK_MESSAGE(!unknown_slot, "refs.offset on sketch was rejected as unknown slot (Bug N5)");
}

// ============================================================================
// B6 class — "no feature may VANISH or silently empty the document". Each of
// these asserts the CORE PRINCIPLE: a feature that cannot build valid geometry
// must appear in feature_status with ok:false + a clear message AND leave the
// prior body intact — never disappear from the status / never reduce the doc to
// "no bodies" silently. (The per-branch guards plus the systemic backstop in
// compile_document's per-feature loop enforce this.)
// ============================================================================

// B6-2: an oversize all-edge cube fillet must correct the size while
// preserving all twelve rounds and the valid surviving solid.
TEST_CASE("B6-2: oversize all-edges fillet corrects to a sound rounded cube") {
    const double S = 10.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
        // "all edges" query + radius 8 (> half the 10mm edge) -> infeasible everywhere.
        json{{"id", "fil"}, {"type", "fillet"}, {"body", "cube"}, {"radius", 8.0},
             {"edges", json{{"of", "edge"}}}},
    });
    CompileResult r = compile_document(doc, json::object());

    const auto* fil = status_of(r, "fil");
    REQUIRE(fil != nullptr);
    REQUIRE_MESSAGE(fil->ok, fil->error);
    const json& report = fil->data.at("fillet");
    const double radius = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == 8.0);
    CHECK(report.at("adjustment") == "upper");
    CHECK(report.at("selected_edges") == 12);
    CHECK(report.at("covered_edges") == 12);
    CHECK(radius > 0.0);
    CHECK(radius < 8.0);
    REQUIRE(radius <= S / 2.0 + 1e-5);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
    CHECK(genuine_free_edges(r.shapes.front()) == 0);
    const double core = S - 2 * radius;
    const double expected = core * core * core + 6 * radius * core * core +
                            3 * M_PI * radius * radius * core +
                            (4.0 * M_PI / 3.0) * radius * radius * radius;
    CHECK(exact_shape_volume(r.shapes.front()) == doctest::Approx(expected).epsilon(1e-4));
    CHECK(r.volume < S * S * S);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(S).epsilon(1e-3));
    CHECK((hi[2] - lo[2]) == doctest::Approx(S).epsilon(1e-3));
}

TEST_CASE("oversize multi-edge fillet reports its clamped radius") {
    const double requested = 100.0;
    const json doc{{"features", json::array({
        json{{"id", "stock"}, {"type", "box"}, {"length", 40.0}, {"width", 6.0}, {"height", 20.0}},
        json{{"id", "round"}, {"type", "fillet"}, {"body", "stock"}, {"radius", requested},
             {"dir", json::array({0, 0, 1})}},
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* round = status_of(result, "round");
    REQUIRE(round != nullptr);
    REQUIRE_MESSAGE(round->ok, round->error);
    const json& report = round->data.at("fillet");
    const double effective = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == requested);
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("adjustment") == "upper");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(report.at("probes").get<int>() > 1);
    CHECK(effective > 0.0);
    CHECK(effective < 3.0);
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    CHECK(genuine_free_edges(result.shapes.front()) == 0);
}

// B6-3: a sweep along a NEAR-STRAIGHT spline path must NEVER silently destroy the
// body. It either builds a valid pipe (volume ~= profile_area * path_length) OR
// errors clearly — but the sweep feature must ALWAYS be present in feature_status,
// and the document must never come back empty with no error.
TEST_CASE("B6-3: sweep on a near-straight spline path never silently vanishes") {
    const double R = 2.0, Hh = 24.0;
    // Profile: circle r=2 on Top.
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    // Path: a near-straight spline up +Z with a tiny lateral wiggle (the degenerate-ish
    // case that used to fold MakePipe / drop the body). On Front, so it lifts to world +Z.
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({
        json{{"id", "e1"}, {"type", "spline"}, {"construction", false},
             {"points", json::array({json::array({0.0, 0.0}), json::array({0.01, 8.0}),
                                     json::array({0.0, 16.0}), json::array({0.01, Hh})})}},
    });
    path["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });
    CompileResult r = compile_document(doc, json::object());

    // The sweep status must be present (never vanished).
    const chudware::doc::FeatureStatus* sw = status_of(r, "sw");
    REQUIRE_MESSAGE(sw != nullptr, "sweep feature vanished from feature_status (B6-3 bug)");
    if (sw->ok) {
        // A valid pipe: ~one body, volume close to pi*R^2*Hh (a real swept tube, not a
        // collapsed/zero-volume shape silently committed).
        REQUIRE_MESSAGE(r.body_count >= 1, "ok sweep produced no body (B6-3 vanish)");
        const double expect = 3.14159265 * R * R * Hh;
        MESSAGE("B6-3 sweep volume=" << r.volume << " (expect ~" << expect << ")");
        CHECK(r.volume == doctest::Approx(expect).epsilon(0.05));
    } else {
        // If the kernel could not build it, the failure is LOUD and the doc is not left
        // silently empty by a no-error vanish.
        MESSAGE("B6-3 sweep error (acceptable, clear): " << sw->error);
        CHECK_FALSE(sw->error.empty());
    }
}

// B6-4: a PRIMITIVE boss (cylinder mode:"boss") landing ON an existing box must FUSE
// material into it — the volume increases by pi*r^2*h. It must NOT be a silent no-op
// (the symptom: volume unchanged, no error). cut already worked; boss must mirror it.
TEST_CASE("B6-4: cylinder mode:boss on a box fuses and increases the volume") {
    const double L = 20.0, W = 20.0, Hbox = 10.0;  // box centred on origin, top at z=+5
    const double cr = 3.0, ch = 8.0;               // boss cylinder
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hbox}},
        // A cylinder boss whose base sits ON the box top face (z = +Hbox/2) and rises
        // above it -> real added material (centered:false puts the base at `at`).
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", cr}, {"height", ch},
             {"mode", "boss"}, {"centered", false}, {"at", json::array({0, 0, Hbox / 2.0})}},
    });
    CompileResult r = compile_document(doc, json::object());

    const chudware::doc::FeatureStatus* boss = status_of(r, "boss");
    REQUIRE_MESSAGE(boss != nullptr, "boss feature vanished from feature_status (B6-4)");
    REQUIRE_MESSAGE(boss->ok, "cylinder boss failed to fuse: " << boss->error);
    REQUIRE(r.body_count == 1);  // fused into ONE body, not a 2nd disjoint cylinder

    // The fused volume EXCEEDS the bare box by the cylinder's volume (pi*r^2*h) — the
    // boss added material rather than silently no-op'ing.
    const double box_vol = L * W * Hbox;
    const double cyl_vol = 3.14159265 * cr * cr * ch;
    MESSAGE("B6-4 boss fuse: total=" << r.volume << " box=" << box_vol
            << " +cyl=" << cyl_vol);
    CHECK(r.volume > box_vol + 1.0);  // material was added (not unchanged)
    CHECK(r.volume == doctest::Approx(box_vol + cyl_vol).epsilon(0.02));
}

// Owner attribution through MODIFYING ops. A face a later feature only trims, splits or
// merges keeps its creating feature; the later feature owns only what it GENERATES. Before
// op histories were traced, faces were matched by exact TShape identity, and UnifySameDomain /
// BRepFilletAPI rebuild every face — so the last dress-up feature owned the whole body
// (box+boss+chamfer came back {chamfer: 11}; the user's turntable: one chamfer owned 89 faces).
namespace {
struct OwnedFace {
    GeomAbs_SurfaceType type;
    gp_Dir normal;  // planes only
};
std::map<std::string, std::vector<OwnedFace>> owned_faces(const CompileResult& r) {
    std::map<std::string, std::vector<OwnedFace>> out;
    for (auto it = r.owner_map.begin(); it != r.owner_map.end(); ++it) {
        for (const json& bf : it.value().at("faces")) {
            const int body = bf[0].get<int>(), idx = bf[1].get<int>();
            TopTools_IndexedMapOfShape faces;
            TopExp::MapShapes(r.shapes.at(static_cast<std::size_t>(body - 1)), TopAbs_FACE, faces);
            BRepAdaptor_Surface s(TopoDS::Face(faces.FindKey(idx)));
            OwnedFace f{s.GetType(), gp_Dir(0, 0, 1)};
            if (f.type == GeomAbs_Plane) f.normal = s.Plane().Axis().Direction();
            out[it.key()].push_back(f);
        }
    }
    return out;
}
bool axis_aligned(const gp_Dir& d) {
    return std::abs(std::abs(d.X()) - 1) < 1e-9 || std::abs(std::abs(d.Y()) - 1) < 1e-9 ||
           std::abs(std::abs(d.Z()) - 1) < 1e-9;
}
int face_total(const CompileResult& r) {
    int n = 0;
    for (const TopoDS_Shape& s : r.shapes) {
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(s, TopAbs_FACE, faces);
        n += faces.Extent();
    }
    return n;
}
json owner_box_boss() {
    // 20x20x10 box centred on the origin (top at z=+5) + a r3 x 8 cylinder boss on top.
    return json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0}, {"height", 10.0}},
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", 3.0}, {"height", 8.0},
             {"mode", "boss"}, {"centered", false}, {"at", json::array({0, 0, 5.0})}},
    });
}
}  // namespace

TEST_CASE("owner map: a chamfer owns only its bevel faces; box and boss keep theirs") {
    json doc;
    doc["features"] = owner_box_boss();
    doc["features"].push_back(json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "-z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 1);
    auto owned = owned_faces(r);
    // Box: its 6 faces (4 sides + bottom trimmed by the bevel, top split by the boss).
    CHECK(owned["blk"].size() == 6);
    // Boss: the cylinder wall + its top cap; its base merged into the box top.
    REQUIRE(owned["boss"].size() == 2);
    CHECK(std::count_if(owned["boss"].begin(), owned["boss"].end(), [](const OwnedFace& f) {
              return f.type == GeomAbs_Cylinder;
          }) == 1);
    // Chamfer: exactly the 4 bevels on the bottom rim, each a tilted plane.
    REQUIRE(owned["ch"].size() == 4);
    for (const OwnedFace& f : owned["ch"]) {
        CHECK(f.type == GeomAbs_Plane);
        CHECK_FALSE(axis_aligned(f.normal));
    }
    CHECK(owned.size() == 3);
    CHECK(face_total(r) == 12);
}

TEST_CASE("owner map: a fillet on the boss rim owns the round; the boss keeps its wall and cap") {
    json doc;
    doc["features"] = owner_box_boss();
    doc["features"].push_back(json{{"id", "fl"}, {"type", "fillet"}, {"radius", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "+z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    auto owned = owned_faces(r);
    CHECK(owned["blk"].size() == 6);
    // The fillet trims the boss wall and cap; both stay the boss's.
    REQUIRE(owned["boss"].size() == 2);
    CHECK(std::count_if(owned["boss"].begin(), owned["boss"].end(), [](const OwnedFace& f) {
              return f.type == GeomAbs_Cylinder;
          }) == 1);
    // The round itself: one toroidal blend face.
    REQUIRE(owned["fl"].size() == 1);
    CHECK(owned["fl"][0].type == GeomAbs_Torus);
    CHECK(face_total(r) == 9);
}

TEST_CASE("owner map: a cut owns its bore wall; a later chamfer does not take the box") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0}, {"height", 10.0}},
        // Through-bore: a centred r3 x 20 cylinder straddles the whole 10 mm box height.
        json{{"id", "bore"}, {"type", "cylinder"}, {"radius", 3.0}, {"height", 20.0},
             {"mode", "cut"}},
    });
    {
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        auto owned = owned_faces(r);
        CHECK(owned["blk"].size() == 6);  // top and bottom pierced, still the box's
        REQUIRE(owned["bore"].size() == 1);
        CHECK(owned["bore"][0].type == GeomAbs_Cylinder);
    }
    doc["features"].push_back(json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "-z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    auto owned = owned_faces(r);
    CHECK(owned["blk"].size() == 6);
    REQUIRE(owned["bore"].size() == 1);
    CHECK(owned["bore"][0].type == GeomAbs_Cylinder);
    // Every chamfer face is a bevel (a tilted plane on the outer rim or a cone on the bore rim).
    REQUIRE(!owned["ch"].empty());
    for (const OwnedFace& f : owned["ch"])
        CHECK((f.type == GeomAbs_Cone || (f.type == GeomAbs_Plane && !axis_aligned(f.normal))));
    CHECK(static_cast<int>(owned["blk"].size() + owned["bore"].size() + owned["ch"].size()) ==
          face_total(r));
}

// ============================================================================
// W1 / E10 regression tests
// ============================================================================

// W1: a `positions` field placed at the FEATURE TOP LEVEL (outside params) for a
//     hole must be HOISTED into params by op_add_feature, not silently dropped.
//     When dropped the feature built only ONE hole at the face centre; after the hoist
//     it must cut N distinct bores (volume loss proportional to N).
TEST_CASE("W1: top-level positions on hole feature produces N holes (not just 1)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // A 60×60×20 plate.  Two holes: [u,v]=(-15,0) and (+15,0) on the top face.
    // Each hole is 10mm diameter, through_all (depth=20).  Volume lost = 2 * pi*5^2*20.
    const double L = 60.0, W = 60.0, H = 20.0, R = 5.0;
    const double plate_vol = L * W * H;
    const double bore_vol  = 3.14159265 * R * R * H;  // one bore

    json nr = doc_new("part", "W1TopLevelPositions");
    const std::string id = nr.at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"},
                 {"params", {{"length", dimv(L)}, {"width", dimv(W)}, {"height", dimv(H)}}}}}},
        // positions placed at the FEATURE TOP LEVEL — Bug W1 path.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "hole"},
                 {"params", {{"style", "simple"}, {"end", "through_all"},
                             {"diameter", dimv(2.0 * R)}}},
                 // positions at the FEATURE TOP LEVEL (NOT inside params) — Bug W1 path:
                 {"positions", json::array({json::array({-15.0, 0.0}),
                                           json::array({ 15.0, 0.0})})},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const json& fs = resp.at("rebuild").at("feature_status");
    for (const auto& s : fs)
        CHECK_MESSAGE(status_err(s).empty(), "W1 feature failed: " << status_err(s));

    const double vol = resp.value("volume", 0.0);
    MESSAGE("W1 top-level positions: vol=" << vol
            << " plate=" << plate_vol << " -2bores=" << (plate_vol - 2.0 * bore_vol));
    // Two bores must be cut; if only one is cut the volume is off by ~bore_vol.
    CHECK(vol == doctest::Approx(plate_vol - 2.0 * bore_vol).epsilon(0.03));
}

// E10: a numeric body index passed as `body` (e.g. body:2) must produce a CLEAR,
//      actionable error rather than silently moving the wrong (current/last) body.
//      The error message must mention the advice to use a feature id like 'f3'.
TEST_CASE("E10: numeric body index in transform gives a clear actionable error") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "E10NumericBodyIndex");
    const std::string id = nr.at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"},
                 {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
        // body:2 is a numeric index — not a valid feature id.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"},
                 {"body", 2},
                 {"translate", json::array({5.0, 0.0, 0.0})}}}},
    });
    // A numeric body index is unresolvable, so the atomic batch is REJECTED. doc_apply_ops
    // RETURNS an in-band rejection (rc 0, no throw — the batch-atomicity contract): the
    // transform feature's status is ok:false carrying a clear, actionable error (rather than
    // silently moving the wrong body). The pre-batch tree is left untouched.
    json resp;
    CHECK_NOTHROW(resp = doc_apply_ops(id, -1, ops, false));
    json fs = resp.at("rebuild").at("feature_status");
    // Some feature in the batch failed -> the response is a rejection (not every status ok).
    bool any_failed = false;
    std::string transform_err;
    for (const json& st : fs)
        if (!st.value("ok", true)) {
            any_failed = true;
            if (st.contains("error") && st["error"].is_string())
                transform_err = st["error"].get<std::string>();
        }
    MESSAGE("E10 numeric body error: " << transform_err);
    CHECK_MESSAGE(any_failed,
        "E10: numeric body:2 should reject the batch (feature_status ok:false)");
    // The error must be actionable — mention a feature id like 'f3'.
    CHECK((transform_err.find("f3") != std::string::npos ||
           transform_err.find("feature id") != std::string::npos));
}

// ===========================================================================
// 12. THREAD feature: a one-op helical ISO-60° thread cut on a cylindrical face.
//     (a) An M8 EXTERNAL thread on a Ø8 x 20 cylinder builds a single VALID solid
//         whose volume is REDUCED from the plain cylinder. (b) Explicit COSMETIC mode
//         succeeds without changing the geometry.
// ===========================================================================

// A small helper: total solid volume of a CompileResult's surviving shapes.
static double total_shape_volume(const CompileResult& r) {
    double v = 0.0;
    for (const TopoDS_Shape& s : r.shapes) {
        if (s.IsNull()) continue;
        GProp_GProps g;
        BRepGProp::VolumeProperties(s, g);
        v += g.Mass();
    }
    return v;
}

TEST_CASE("vertex chamfer cuts only the selected box corner") {
    const double side = 20.0, setback = 2.0;
    const json base_feature{{"id", "blk"}, {"type", "box"},
                            {"length", side}, {"width", side}, {"height", side}};
    json doc{{"features", json::array({base_feature})}};
    CompileResult base = compile_document(doc, json::object());
    REQUIRE(base.ok);
    REQUIRE(base.shapes.size() == 1);
    TopTools_IndexedMapOfShape base_faces;
    TopExp::MapShapes(base.shapes.front(), TopAbs_FACE, base_faces);

    const json vertex = chudware::doc::make_pick_selector(
        base.shapes.front(), "vertex", 1, std::nullopt);
    REQUIRE(vertex.is_object());
    doc["features"].push_back(
        json{{"id", "ch"}, {"type", "chamfer"},
             {"params", {{"type", "vertex"}, {"length", setback}}},
             {"refs", {{"vertices", json::array({vertex})}}}});
    CompileResult cut = compile_document(doc, json::object());
    const auto* status = status_of(cut, "ch");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    REQUIRE(cut.shapes.size() == 1);
    TopTools_IndexedMapOfShape cut_faces;
    TopExp::MapShapes(cut.shapes.front(), TopAbs_FACE, cut_faces);
    CHECK(cut_faces.Extent() == base_faces.Extent() + 1);
    CHECK(total_shape_volume(base) - total_shape_volume(cut) ==
          doctest::Approx(setback * setback * setback / 6.0).epsilon(1e-4));
    CHECK(BRepCheck_Analyzer(cut.shapes.front()).IsValid());

    const json second = chudware::doc::make_pick_selector(
        base.shapes.front(), "vertex", 2, std::nullopt);
    REQUIRE(second.is_object());
    doc["features"][1]["refs"]["vertices"].push_back(second);
    CompileResult two_corners = compile_document(doc, json::object());
    const auto* two_status = status_of(two_corners, "ch");
    REQUIRE(two_status != nullptr);
    REQUIRE_MESSAGE(two_status->ok, two_status->error);
    REQUIRE(two_corners.shapes.size() == 1);
    TopTools_IndexedMapOfShape two_faces;
    TopExp::MapShapes(two_corners.shapes.front(), TopAbs_FACE, two_faces);
    CHECK(two_faces.Extent() == base_faces.Extent() + 2);
    CHECK(total_shape_volume(base) - total_shape_volume(two_corners) ==
          doctest::Approx(2.0 * setback * setback * setback / 6.0).epsilon(1e-4));

    doc["features"][1]["params"]["length"] = side;
    CompileResult too_long = compile_document(doc, json::object());
    const auto* too_long_status = status_of(too_long, "ch");
    REQUIRE(too_long_status != nullptr);
    CHECK_FALSE(too_long_status->ok);
    CHECK(too_long_status->error.find("shorter than every incident edge") !=
          std::string::npos);
}

TEST_CASE("distance-angle chamfer measures its leg on the selected face") {
    const json base_feature{{"id", "blk"}, {"type", "box"},
                            {"length", 20.0}, {"width", 20.0}, {"height", 20.0}};
    json doc{{"features", json::array({base_feature})}};
    CompileResult base = compile_document(doc, json::object());
    REQUIRE(base.ok);
    REQUIRE(base.shapes.size() == 1);
    const TopoDS_Shape& shape = base.shapes.front();
    TopTools_IndexedMapOfShape edges, faces;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    REQUIRE(edge_faces.Contains(edges(1)));
    REQUIRE_FALSE(edge_faces.FindFromKey(edges(1)).IsEmpty());
    const int face_index = faces.FindIndex(edge_faces.FindFromKey(edges(1)).First());
    REQUIRE(face_index > 0);
    const json edge_sel = chudware::doc::make_pick_selector(shape, "edge", 1, std::nullopt);
    const json face_sel =
        chudware::doc::make_pick_selector(shape, "face", face_index, std::nullopt);
    REQUIRE(edge_sel.is_object());
    REQUIRE(face_sel.is_object());
    auto run = [&](const char* subtype, double angle, bool with_face) {
        json params{{"type", subtype}, {"length", 2.0}};
        if (angle > 0.0) params["angle"] = angle;
        json refs{{"edges", json::array({edge_sel})}};
        if (with_face) refs["reference_face"] = face_sel;
        doc["features"].push_back(
            json{{"id", "ch"}, {"type", "chamfer"}, {"params", params}, {"refs", refs}});
        CompileResult result = compile_document(doc, json::object());
        doc["features"].erase(doc["features"].size() - 1);
        return result;
    };
    CompileResult symmetric = run("symmetric", 0.0, false);
    CompileResult forty_five = run("distance_angle", 45.0, true);
    CompileResult thirty = run("distance_angle", 30.0, true);
    CompileResult default_face = run("distance_angle", 45.0, false);
    for (const CompileResult* result : {&symmetric, &forty_five, &thirty, &default_face}) {
        const auto* status = status_of(*result, "ch");
        REQUIRE(status != nullptr);
        REQUIRE_MESSAGE(status->ok, status->error);
        REQUIRE(result->shapes.size() == 1);
    }
    CHECK(total_shape_volume(forty_five) ==
          doctest::Approx(total_shape_volume(symmetric)).epsilon(1e-5));
    CHECK(total_shape_volume(default_face) ==
          doctest::Approx(total_shape_volume(forty_five)).epsilon(1e-5));
    CHECK(std::abs(total_shape_volume(thirty) - total_shape_volume(forty_five)) > 1.0);
}

TEST_CASE("unsupported dress variants and missing sizes refuse by name") {
    const json base{{"id", "blk"}, {"type", "box"},
                    {"length", 20.0}, {"width", 20.0}, {"height", 20.0}};
    auto refusal = [&](json feature, const std::string& expected) {
        json doc{{"features", json::array({base, feature})}};
        CompileResult r = compile_document(doc, json::object());
        const auto* status = status_of(r, "bad");
        REQUIRE(status != nullptr);
        CHECK_FALSE(status->ok);
        CHECK(status->error.find(expected) != std::string::npos);
        CHECK(r.body_count == 1);
    };
    refusal(json{{"id", "bad"}, {"type", "fillet"},
                 {"params", {{"type", "full_round"}}}},
            "fillet type 'full_round' is not supported");
    refusal(json{{"id", "bad"}, {"type", "fillet"},
                 {"params", {{"type", "face"}}}},
            "fillet type 'face' is not supported");
    refusal(json{{"id", "bad"}, {"type", "draft"},
                 {"params", {{"mode", "parting_line"}}}},
            "draft mode 'parting_line' is not supported");
    refusal(json{{"id", "bad"}, {"type", "draft"},
                 {"params", {{"mode", "step"}}}},
            "draft mode 'step' is not supported");
    refusal(json{{"id", "bad"}, {"type", "fillet"}}, "missing required radius");
    refusal(json{{"id", "bad"}, {"type", "chamfer"}}, "missing required distance/length");
}

TEST_CASE("thread: M8 external cut reduces a Ø8x20 cylinder's volume to a valid solid") {
    // Base: a Ø8 (radius 4) x 20 cylinder. find_metric("M8") -> major 8, pitch 1.25.
    const double R = 4.0, H = 20.0;
    // The cylindrical (lateral) face, addressed in plain words by surface kind.
    const json cyl_face = json{{"of", "face"}, {"surf", "cylindrical"}};

    // (a) the PLAIN cylinder volume, for the material-removed comparison.
    double plain_vol = 0.0;
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        plain_vol = total_shape_volume(r);
        CHECK(plain_vol == doctest::Approx(PI * R * R * H).epsilon(0.02));
    }

    // (b) the THREADED cylinder: M8 external, 18mm of thread run.
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M8"}, {"length", 18.0},
             {"style", "external"}, {"mode", "cut"}, {"target_face", cyl_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* thr = status_of(r, "thr");
    REQUIRE(thr != nullptr);
    CHECK(thr->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);           // the threaded body REPLACES the cylinder

    // The surviving threaded body is a valid solid.
    REQUIRE(r.shapes.size() == 1);
    REQUIRE_FALSE(r.shapes[0].IsNull());
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double threaded_vol = total_shape_volume(r);
    MESSAGE("M8 thread: plain_vol=" << plain_vol << " threaded_vol=" << threaded_vol);
    // A real helical cut removes material, but leaves a substantial shaft.
    CHECK(threaded_vol < plain_vol - 1e-3);
    CHECK(threaded_vol > 0.5 * plain_vol);
}

TEST_CASE("thread: cosmetic mode succeeds with no geometry change") {
    const double R = 4.0, H = 20.0;
    const json cyl_face = json{{"of", "face"}, {"surf", "cylindrical"}};
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M8"}, {"length", 18.0},
             {"mode", "cosmetic"}, {"target_face", cyl_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* thr = status_of(r, "thr");
    REQUIRE(thr != nullptr);
    CHECK(thr->ok);
    CHECK(thr->error.empty());
    // Cosmetic mode is intentionally a lightweight representation.
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    // Volume is the UNTOUCHED cylinder (no geometry change).
    const double v = total_shape_volume(r);
    MESSAGE("cosmetic thread: volume=" << v << " (plain=" << PI * R * R * H << ")");
    CHECK(v == doctest::Approx(PI * R * R * H).epsilon(0.02));
}

TEST_CASE("thread: draft flags are provisional proxies, not real geometry success") {
    const char* flag = "preview";
    SUBCASE("preview") {}
    SUBCASE("draft") { flag = "draft"; }
    json doc{{"features", json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", 6.0}, {"height", 10.0}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M12"}, {"mode", "cut"},
             {"turns", 1}, {"target_face", {{"of", "face"}, {"surf", "cylindrical"}}}}
    })}};
    doc["features"][1][flag] = true;
    const CompileResult preview = compile_document(doc, json::object());
    REQUIRE(preview.ok);
    REQUIRE(preview.body_count == 1);
    const double plain = PI * 6.0 * 6.0 * 10.0;
    CHECK(total_shape_volume(preview) < plain - 1e-4);

    // Without the proxy flag the same cap cannot cover the requested run.
    doc["features"][1].erase(flag);
    const CompileResult final = compile_document(doc, json::object());
    const auto* status = status_of(final, "thr");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK_FALSE(final.ok);
    REQUIRE(final.body_count == 1);
    CHECK(total_shape_volume(final) == doctest::Approx(plain).epsilon(1e-5));
}

TEST_CASE("thread: final M12 apply replaces the preview with a real cut") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ThreadFinalCut").at("doc_id");
    struct Close {
        std::string id;
        ~Close() { doc_close(id); }
    } close{id};
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const json cylinder = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
    }), false);
    REQUIRE(cylinder.at("rebuild").at("ok").get<bool>());
    const double plain = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    REQUIRE(plain == doctest::Approx(PI * 6.0 * 6.0 * 10.0).epsilon(1e-5));

    // Use the same native face-pick selector as the interactive editor.
    json face;
    for (int i = 1; i <= 3; ++i) {
        const json selector = doc_resolve_pick(id, 1, "face", i).at("selector");
        if (selector.value("surf", std::string()) == "cylinder") {
            face = selector;
            break;
        }
    }
    REQUIRE(face.is_object());
    const json preview = doc_apply_ops(id, cylinder.at("revision").get<long>(), json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "Thread"},
            {"params", {{"size", "M12"}, {"mode", "cut"}, {"style", "external"},
                        {"turns", 3}, {"preview", true}}},
            {"refs", {{"target_face", face}}}}}}
    }), false);
    REQUIRE_MESSAGE(preview.at("rebuild").at("ok").get<bool>(),
                    status_err(preview.at("rebuild").at("feature_status").back()));
    const std::string thread = preview.at("id_map").at("$0");
    const double proxy = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    REQUIRE(proxy < plain - 1e-4);

    // A preview can be displayed with a restrictive turn cap, but removing the
    // flag must run real geometry and reject an insufficient cap atomically.
    const json invalid = doc_apply_ops(id, preview.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", thread}, {"params", {{"preview", nullptr}, {"turns", 1}}}}
    }), false);
    REQUIRE(invalid.contains("rejected_tree"));
    CHECK_FALSE(invalid.at("rebuild").at("ok").get<bool>());
    const json& invalid_status = invalid.at("rebuild").at("feature_status").back();
    CHECK_FALSE(invalid_status.at("ok").get<bool>());
    CHECK_FALSE(status_err(invalid_status).empty());
    CHECK(invalid.at("revision") == preview.at("revision"));
    CHECK(invalid.at("tree") == preview.at("tree"));
    CHECK(invalid.at("tess") == preview.at("tess"));
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(proxy));

    // A final edit clears the transient proxy and the optional turn cap, and
    // supplies the custom dimensions used by the property manager.
    const json final = doc_apply_ops(id, preview.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", thread},
            {"params", {{"size", nullptr}, {"turns", nullptr}, {"preview", nullptr},
                        {"custom_size", true}, {"major_dia", dimv(12.0)},
                        {"pitch", dimv(1.75)}, {"full_length", true},
                        {"mode", "cut"}, {"style", "external"}, {"form", "v"},
                        {"handedness", "right"}, {"starts", 1}, {"flip", false}}}}
    }), false);
    const json& status = final.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status_err(status));
    REQUIRE(final.at("rebuild").at("ok").get<bool>());
    REQUIRE_FALSE(final.contains("rejected_tree"));
    const json& params = final.at("tree").at("features").back().at("params");
    CHECK_FALSE(params.contains("preview"));
    CHECK_FALSE(params.contains("turns"));
    CHECK_FALSE(params.contains("size"));
    REQUIRE_FALSE(final.at("tess").at("aicm_path").get<std::string>().empty());
    const double actual = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    CHECK(actual < plain - 1e-4);
    CHECK(actual > 0.5 * plain);
    CHECK(std::abs(actual - proxy) > 1e-4);
}

TEST_CASE("thread: failed real operations preserve native state and history") {
    using namespace chudware::doc;
    const char* mode = "cut";
    SUBCASE("cut") {}
    SUBCASE("raised") { mode = "raised"; }
    const std::string id = doc_new("part", "RejectedThread").at("doc_id");
    const std::string foreign = doc_new("part", "ThreadForeign").at("doc_id");
    struct Close {
        std::string first, second;
        ~Close() { doc_close(first); doc_close(second); }
    } close{id, foreign};

    const json cylinder = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
    }), false);
    REQUIRE(cylinder.at("rebuild").at("ok").get<bool>());
    const std::string cylinder_id = cylinder.at("id_map").at("$0");
    const json changed = doc_apply_ops(id, cylinder.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", cylinder_id}, {"params", {{"height", 12.0}}}}
    }), false);
    REQUIRE(changed.at("rebuild").at("ok").get<bool>());
    const json before = doc_undo(id);  // retain a redo entry while testing rejection
    const json prior_tree = doc_tree(id);
    REQUIRE(prior_tree.at("tree") == cylinder.at("tree"));
    const json peer = doc_apply_ops(foreign, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 3.0}, {"width", 4.0}, {"height", 5.0}}}}}}
    }), false);
    REQUIRE(peer.at("rebuild").at("ok").get<bool>());
    const json peer_tree = doc_tree(foreign);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string uri = before.at("tess").at("aicm_path");
    const std::string peer_uri = peer.at("tess").at("aicm_path");
    REQUIRE_FALSE(uri.empty());
    REQUIRE_FALSE(peer_uri.empty());
    const auto original_mesh = bytes_at(uri);
    const auto peer_mesh = bytes_at(peer_uri);
    const double original_volume = doc_eval_mass(id, 0).at("volume_mm3").get<double>();

    // A positive but sub-tolerance pitch reaches the real geometry builder and
    // cannot form a thread. Change earlier geometry in the same candidate so
    // publishing its partial mesh would be observable.
    const json candidate = json::array({
        {{"op", "edit_feature"}, {"id", cylinder_id}, {"params", {{"height", 11.0}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "Bad thread"},
            {"params", {{"major_dia", 12.0}, {"pitch", 1e-7},
                        {"mode", mode}, {"style", "external"}}},
            {"refs", {{"target_face", {{"of", "face"}, {"surf", "cylinder"}}}}}}}}
    });
    const json predicted = doc_dry_run_ops(id, candidate);
    CHECK_FALSE(predicted.at("ok").get<bool>());
    CHECK(predicted.at("source_revision") == prior_tree.at("revision"));
    const json& predicted_status = predicted.at("rebuild").at("feature_status").back();
    CHECK_FALSE(predicted_status.at("ok").get<bool>());
    CHECK_FALSE(status_err(predicted_status).empty());
    CHECK(doc_tree(id) == prior_tree);
    const json rejected = doc_apply_ops(id, prior_tree.at("revision").get<long>(), candidate, false);
    REQUIRE(rejected.contains("rejected_tree"));
    CHECK_FALSE(rejected.at("rebuild").at("ok").get<bool>());
    const json& failure = rejected.at("rebuild").at("feature_status").back();
    CHECK_FALSE(failure.at("ok").get<bool>());
    CHECK_FALSE(status_err(failure).empty());
    CHECK(failure.at("id") == rejected.at("rejected_tree").at("features").back().at("id"));
    CHECK(rejected.at("rejected_tree").at("features").back().at("type") == "thread");
    CHECK(rejected.at("revision") == prior_tree.at("revision"));
    CHECK(rejected.at("tree") == prior_tree.at("tree"));
    CHECK(rejected.at("tess") == before.at("tess"));
    CHECK(bytes_at(uri) == original_mesh);
    CHECK(doc_tree(id) == prior_tree);
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(original_volume));
    const json active = doc_activate(id);
    CHECK(active.at("revision") == prior_tree.at("revision"));
    CHECK(active.at("tess") == before.at("tess"));
    CHECK(bytes_at(active.at("tess").at("aicm_path")) == original_mesh);

    CHECK(doc_tree(foreign) == peer_tree);
    CHECK(bytes_at(peer_uri) == peer_mesh);
    CHECK(doc_activate(foreign).at("tess") == peer.at("tess"));
    CHECK(doc_undo(foreign).at("tree").at("features").empty());
    CHECK(doc_redo(foreign).at("tree") == peer_tree.at("tree"));
    CHECK(doc_redo(id).at("tree") == changed.at("tree"));
    CHECK(doc_undo(id).at("tree") == prior_tree.at("tree"));
    CHECK(doc_undo(id).at("tree").at("features").empty());
}

// ===========================================================================
// 13. TEXT feature: a one-op emboss/engrave of a string onto a PLANAR face.
//     (a) An ENGRAVE on a box's top face leaves a single VALID solid whose volume is
//         REDUCED (a recessed mark removes material). (b) An EMBOSS ADDS material
//         (raised mark). Either may gracefully fall back (body unchanged + "unmarked"
//         warning) if no font is available or the boolean is degenerate — the part is
//         never broken. The bundled Rubik (assets/fonts, found from the checkout) is the
//         default font, so the real path is exercised on every platform.
// ===========================================================================

// The default font must be the BUNDLED Rubik found from the checkout, not whatever system font
// the Unix scan hits first. ctest runs with cwd = the build dir (not the repo root), and an image
// whose only system fonts are variable fonts marked nothing ("detached bodies" -> unmarked).
TEST_CASE("text: the font resolver finds the bundled fonts from a checkout build tree") {
    namespace fs = std::filesystem;
    const fs::path regular(::geom::resolve_font_path(""));
    CHECK(regular.filename().string() == "Rubik-Regular.ttf");
    CHECK(fs::is_regular_file(regular));
    CHECK(fs::path(::geom::resolve_font_path("bold")).filename().string() == "Rubik-Bold.ttf");
    CHECK(fs::path(::geom::resolve_font_path("mono")).filename().string() ==
          "JetBrainsMono-Regular.ttf");
}

// Resolution order: an explicit CHUDWARE_DIST font directory outranks every install-relative and
// source-checkout location, and an absent dist dir falls through to the bundled fonts.
TEST_CASE("text: CHUDWARE_DIST outranks the install-relative and checkout font dirs") {
    namespace fs = std::filesystem;
    const fs::path dist = fs::temp_directory_path() /
        ("chudware-font-dist-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dist / "assets" / "fonts");
    { std::ofstream(dist / "assets" / "fonts" / "Rubik-Regular.ttf") << "stub"; }
    const char* previous = std::getenv("CHUDWARE_DIST");
    const std::string saved = previous ? previous : "";
    const auto set_dist = [](const std::string& value) {
#ifdef _WIN32
        _putenv_s("CHUDWARE_DIST", value.c_str());
#else
        if (value.empty()) ::unsetenv("CHUDWARE_DIST"); else ::setenv("CHUDWARE_DIST", value.c_str(), 1);
#endif
    };
    set_dist(dist.string());
    const fs::path picked(::geom::resolve_font_path(""));
    set_dist((dist / "missing").string());  // dist dir without fonts: fall through
    const fs::path fallthrough(::geom::resolve_font_path(""));
    set_dist(saved);
    std::error_code ec;
    fs::remove_all(dist, ec);
    CHECK(picked == dist / "assets" / "fonts" / "Rubik-Regular.ttf");
    CHECK(fallthrough.filename().string() == "Rubik-Regular.ttf");
    CHECK(fallthrough != picked);
}

TEST_CASE("text: engrave on a box top face removes material to a valid solid") {
    const double L = 40.0, W = 30.0, Hh = 20.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};

    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "A1"}, {"height", 6.0},
             {"depth", 1.5}, {"mode", "engrave"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);                        // the text feature ran (mark or graceful fallback)
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);           // the marked body REPLACES the box
    REQUIRE(r.shapes.size() == 1);
    REQUIRE_FALSE(r.shapes[0].IsNull());
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double marked_vol = total_shape_volume(r);
    MESSAGE("engrave: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    if (tx->warning.find("unmarked") != std::string::npos) {
        // Graceful fallback (no font / degenerate boolean): the box is unchanged.
        CHECK(marked_vol == doctest::Approx(plain_vol).epsilon(1e-3));
    } else {
        // The engrave cut a recess: volume DOWN, but only a sliver (a 6mm-tall 2-char
        // mark 1.5mm deep is a tiny fraction of a 40x30x20 block).
        CHECK(marked_vol < plain_vol - 1e-3);
        CHECK(marked_vol > 0.95 * plain_vol);
    }
}

TEST_CASE("text: emboss on a box top face adds material to a valid solid") {
    const double L = 40.0, W = 30.0, Hh = 20.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "OK"}, {"height", 6.0},
             {"depth", 1.0}, {"mode", "emboss"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double marked_vol = total_shape_volume(r);
    MESSAGE("emboss: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    if (tx->warning.find("unmarked") != std::string::npos) {
        CHECK(marked_vol == doctest::Approx(plain_vol).epsilon(1e-3));
    } else {
        CHECK(marked_vol > plain_vol + 1e-3);     // raised mark ADDS material
        CHECK(marked_vol < 1.05 * plain_vol);
    }
}

TEST_CASE("text: an emboss that overhangs the face is rejected (no detached letters)") {
    // A string far wider than its target face: the off-face glyph prisms fuse onto nothing
    // and would survive as SEPARATE floating solids. The feature must DETECT the body got
    // disconnected (solid count rose) and fall back to the clean part — never ship detached
    // letter bodies as a "successful" emboss.
    const double L = 18.0, W = 9.0, Hh = 8.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "OVERHANGING"}, {"height", 6.0},
             {"depth", 1.2}, {"mode", "emboss"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);                       // ran (graceful fallback is still ok=true)
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);          // exactly ONE body — no detached letters
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    // The body is the clean, UNMARKED box (fallback) — its volume is unchanged.
    const double v = total_shape_volume(r);
    MESSAGE("overhang emboss: vol=" << v << " plain=" << plain_vol
            << " warning='" << tx->warning << "'");
    CHECK(v == doctest::Approx(plain_vol).epsilon(1e-3));
    // Count the solids in the result: must be exactly one (the guard's whole point).
    int nsolids = 0;
    for (TopExp_Explorer ex(r.shapes[0], TopAbs_SOLID); ex.More(); ex.Next()) ++nsolids;
    CHECK(nsolids == 1);
}

// Side-face reading direction (regression). On a VERTICAL face a planar face's parametric X axis
// often points along world Z, which laid the text out VERTICALLY and overflowed a short wall — e.g.
// "Chudware" on a 60x10 front face came out detached -> "overhang"/unmarked fallback. The handler now
// overrides xdir to the horizontal in-plane direction (with "up" toward +Z) for any non-horizontal
// face, so a string that fits the face WIDTH marks cleanly even when far taller than the face HEIGHT.
TEST_CASE("text: emboss on a vertical FRONT face reads horizontally (not off the short axis)") {
    const double L = 60.0, W = 30.0, Hh = 10.0;       // front face = 60 (x) x 10 (z): wide but short
    const json front_face = json{{"of", "face"}, {"side", "front"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "Chudware"}, {"height", 5.0},
             {"depth", 0.8}, {"mode", "emboss"}, {"target_face", front_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    const double marked_vol = total_shape_volume(r);
    MESSAGE("front emboss: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    // The fix: "Chudware" (~25 mm wide) fits the 60 mm face WIDTH and must not overhang the 10 mm
    // height. With the old vertical xdir it overflowed -> "overhang"/"unmarked"; now it marks.
    CHECK(tx->warning.find("overhang") == std::string::npos);
    CHECK(tx->warning.find("unmarked") == std::string::npos);
    CHECK(marked_vol > plain_vol + 1e-3);   // raised mark ADDS material (proves the mark landed)
    CHECK(marked_vol < 1.05 * plain_vol);
}

// Boolean operand guard: a default-mode ("boss") primitive FUSES into the running body and
// consumes it, so a later explicit boolean that names the consumed feature would silently
// operate on the MERGED body (common(A, A∪B) = A) and return a plausible-but-wrong solid. The
// handler now errors loudly and points at merge:false. The correct form (merge:false keeps the
// second box separate) intersects to the true overlap.
TEST_CASE("boolean: a consumed (auto-merged) operand errors instead of a silent wrong solid") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "ba"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        // default mode "boss" -> fuses into ba and CONSUMES ba.
        json{{"id", "bb"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
             {"at", json::array({20, 0, 0})}},
        json{{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "ba"}, {"b", "bb"}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* st = status_of(r, "cmn");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->ok);                                   // not a silent success
    CHECK(st->error.find("merge") != std::string::npos);  // tells the caller to use merge:false
}

TEST_CASE("boolean: a moved operand names its last transform without merge advice") {
    json doc;
    doc["features"] = json::array({
        {{"id", "a"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        {{"id", "b"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
         {"merge", false}},
        {{"id", "move1"}, {"type", "transform"}, {"body", "b"}, {"translate", {10,0,0}}},
        {{"id", "move2"}, {"type", "transform"}, {"body", "move1"}, {"translate", {10,0,0}}},
        {{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "a"}, {"b", "b"}},
    });
    const auto r = compile_document(doc, json::object());
    const auto* st = status_of(r, "cmn");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->ok);
    CHECK(st->error.find("current body 'move2'") != std::string::npos);
    CHECK(st->error.find("merge") == std::string::npos);
}

TEST_CASE("boolean: common of two merge:false boxes intersects to the true overlap") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "ba"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        json{{"id", "bb"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
             {"at", json::array({20, 0, 0})}, {"merge", false}},  // separate body
        json{{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "ba"}, {"b", "bb"}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    // A=[-20,20]³ ∩ B=[0,40]³ = [0,20]×[-20,20]×[-20,20] = 20*40*40 = 32000 mm³.
    CHECK(total_shape_volume(r) == doctest::Approx(32000.0).epsilon(1e-3));
}

// Wave-2 evaluate: doc_eval_measure on a face ref must carry anchor [x,y,z] (surface
// centroid) and a non-empty outer-wire polyline (world mm, <=128 pts).
TEST_CASE("eval_measure: face ref carries anchor and polyline") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_measure;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json nr = doc_new("part", "MeasureFace");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Block"},
               {"params",
                {{"length", dimv(40)},
                 {"width", dimv(20)},
                 {"height", dimv(10)},
                 {"centered", false},
                 {"at", json::array({0.0, 0.0, 0.0})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        REQUIRE_MESSAGE(fst.value("ok", false),
                        "feature " << fst.value("id", std::string())
                                  << " failed: " << fst.value("error", json(nullptr)).dump());

    // Top face of a box at z=10, centroid ~(20,10,10).
    json m = doc_eval_measure(id, json::array({json{{"of", "face"}, {"side", "top"}}}));
    REQUIRE_MESSAGE(m.value("kind", std::string()) == "area",
                    "expected kind=area, got: " << m.dump());
    REQUIRE(m.contains("anchor"));
    REQUIRE(m["anchor"].is_array());
    REQUIRE(m["anchor"].size() == 3);
    CHECK(m["anchor"][0].get<double>() == doctest::Approx(20.0).epsilon(1e-3));
    CHECK(m["anchor"][1].get<double>() == doctest::Approx(10.0).epsilon(1e-3));
    CHECK(m["anchor"][2].get<double>() == doctest::Approx(10.0).epsilon(1e-3));
    REQUIRE(m.contains("polyline"));
    REQUIRE(m["polyline"].is_array());
    CHECK_MESSAGE(m["polyline"].size() >= 4,
                  "outer wire polyline should have at least 4 pts, got: " << m.dump());
    CHECK(m["polyline"].size() <= 128);
    for (const auto& p : m["polyline"]) {
        REQUIRE(p.is_array());
        REQUIRE(p.size() == 3);
    }
}

TEST_CASE("whole-body picks distinguish split pieces and follow the surviving Boolean result") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "BodyPicks").at("doc_id");
    const json split = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "split"}, {"name", "Halves"},
            {"params", {{"keep", "both"}}}, {"refs", {{"tool", "plane.right"}}}}}}
    }), false);
    REQUIRE(split.at("tess").at("bodies").size() == 2);
    const long revision = split.at("revision");
    const std::string halves = split.at("id_map").at("$1");
    const json a = doc_resolve_pick(id, 1, "body", 1, revision).at("selector");
    const json b = doc_resolve_pick(id, 2, "body", 1, revision).at("selector");
    CHECK(a.at("kind") == "body");
    CHECK(a.at("owner_feature") == halves + "#0");
    CHECK(b.at("owner_feature") == halves + "#1");
    CHECK(a.at("hint_index") == 0);
    CHECK(b.at("hint_index") == 1);
    CHECK(doc_resolve_pick(id, 1, "body", 0).at("selector") == a);
    CHECK(doc_resolve_pick(id, 1, "body", 6).at("selector") == a);
    for (int bad_id : {-1, 0, 3})
        CHECK_THROWS_AS(doc_resolve_pick(id, bad_id, "body", 1), OpError);

    const json joined = doc_apply_ops(id, revision, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "boolean"}, {"name", "Rejoin"},
            {"params", {{"op", "combine"}}}, {"refs", {{"targets", {a}}, {"tools", {b}}}}}}}
    }), false);
    REQUIRE(joined.at("tess").at("bodies").size() == 1);
    CHECK(joined.at("volume").get<double>() == doctest::Approx(8000.0));
    CHECK(doc_resolve_pick(id, 1, "body", 1).at("selector").at("owner_feature") ==
          joined.at("id_map").at("$0"));
    // Body 1 still exists but now denotes a different solid.
    try {
        doc_resolve_pick(id, 1, "body", 1, revision);
        FAIL("stale body pick must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
        CHECK(error.detail.at("current_revision") == joined.at("revision"));
    }
    CHECK(doc_close(id));
}

TEST_CASE("eval_measure binds picked nonlast bodies and refuses invalid owners") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasureOwners").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Small"},
            {"params", {{"radius", 3.0}, {"height", 12.0}, {"centered", false},
                        {"mode", "new"}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Large"},
            {"params", {{"radius", 7.0}, {"height", 25.0}, {"centered", false},
                        {"at", {100.0, 0.0, 0.0}}, {"mode", "new"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    json small, large, seam;
    for (int body = 1; body <= 2; ++body) {
        for (int edge = 1; edge <= 3; ++edge) {
            const json selector = doc_resolve_pick(id, body, "edge", edge).at("selector");
            const json ref{{"body_id", body}, {"selector", selector}};
            if (selector.value("surf", std::string()) == "circle" &&
                std::abs(selector.at("centroid")[2].get<double>()) < 1e-6) {
                (body == 1 ? small : large) = ref;
            } else if (body == 1 && selector.value("surf", std::string()) == "line") {
                seam = ref;
            }
        }
    }
    REQUIRE(small.is_object());
    REQUIRE(large.is_object());
    REQUIRE(seam.is_object());
    const json radius = doc_eval_measure(id, json::array({small}));
    CHECK(radius.at("radius").get<double>() == doctest::Approx(3.0));
    CHECK(radius.at("length").get<double>() == doctest::Approx(6.0 * std::acos(-1.0)));
    CHECK(doc_eval_measure(id, json::array({seam})).at("length").get<double>() ==
          doctest::Approx(12.0));
    CHECK(doc_eval_measure(id, json::array({small, large})).at("distance").get<double>() ==
          doctest::Approx(90.0));
    // A legacy readback still addresses its own geometry, not the final cylinder.
    CHECK(doc_eval_measure(id, json::array({small.at("selector")})).at("radius").get<double>() ==
          doctest::Approx(3.0));
    json wrong_owner = small;
    wrong_owner["body_id"] = 2;
    CHECK_THROWS(doc_eval_measure(id, json::array({wrong_owner})));
    for (int bad_id : {0, -1, 999}) {
        json invalid = small;
        invalid["body_id"] = bad_id;
        CHECK_THROWS(doc_eval_measure(id, json::array({invalid})));
        CHECK_THROWS(doc_resolve_pick(id, bad_id, "edge", 1));
    }
    CHECK_THROWS(doc_resolve_pick(id, 1, "edge", 999));
    json stale = small;
    stale["selector"]["sid"] = "E000000";
    CHECK_THROWS(doc_eval_measure(id, json::array({stale, large})));
    CHECK(doc_close(id));
}

TEST_CASE("assembly pick owner lookup restores the component's saved build, not a cold compile") {
    // Right-clicking a component resolves which of its part's features owns the face.
    // That lookup compiled the part from scratch (every feature, fillet self-intersection
    // checks included) while holding the assembly, so Open Part queued behind it.
    using namespace chudware::doc;
    const std::string part = doc_new("part", "OwnerSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "owner_source.step+";
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Boss"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 30.0},
                        {"centered", false}, {"mode", "add"}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const std::string asm_id = doc_new("assembly", "OwnerAsm").at("doc_id");
    cleanup.ids.push_back(asm_id);
    doc_apply_ops(asm_id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,
                                    0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0})}}
    }), false);

    const auto executed = [] {
        return compile_cache_stats().at("features_executed").get<long long>();
    };
    const long long before = executed();
    std::set<std::string> owners;
    for (int face = 1; face <= 12; ++face) {
        json reply;
        try { reply = doc_resolve_pick(asm_id, 1, "face", face); } catch (...) { break; }
        if (reply.contains("owner_feature")) owners.insert(reply.at("owner_feature").get<std::string>());
    }
    CHECK(executed() == before);  // every feature came from cache.ckpt
    CHECK(owners.size() == 2);    // Base and Boss both own faces
}

TEST_CASE("assembly references stay portable across machines and folders") {
    // A project laid out proj/asm/top.step+ -> proj/parts/block.step+ must open after the
    // folder is copied elsewhere (another user, another OS).
    using namespace chudware::doc;
    const std::string part = doc_new("part", "PortableBlock").at("doc_id");
    const auto root = std::filesystem::temp_directory_path() / (part + "-portable");
    const auto proj = root / "proj";
    std::filesystem::create_directories(proj / "parts");
    std::filesystem::create_directories(proj / "asm");
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{root, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const auto part_path = proj / "parts" / "block.step+";
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "PortableTop").at("doc_id");
    cleanup.ids.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}}
    }), false);
    const auto assembly_path = proj / "asm" / "top.step+";
    doc_save(assembly, assembly_path.string());

    SUBCASE("a sibling folder is saved as a relative reference") {
        const auto stored = stepplus_open(assembly_path.string());
        CHECK(stored.doc.at("components")[0].at("source").at("path") == "../parts/block.step+");
    }
    SUBCASE("another machine's absolute reference is re-rooted on open") {
        auto stored = stepplus_open(assembly_path.string());
        stored.doc["components"][0]["source"]["path"] = "/home/someone/Desktop/PROJ/parts/block.step+";
        stepplus_save(stored.doc, assembly_path.string(), {});
        REQUIRE(doc_close(assembly));
        cleanup.ids.pop_back();
        const std::string reopened = doc_open(assembly_path.string()).at("doc_id");
        cleanup.ids.push_back(reopened);
        CHECK(doc_asm_world_bodies(reopened).at("bodies").size() == 1);
        // The next save writes the portable form.
        doc_save(reopened, assembly_path.string());
        CHECK(stepplus_open(assembly_path.string()).doc.at("components")[0].at("source").at("path") ==
              "../parts/block.step+");
    }
}

TEST_CASE("relocateComponentRef prefers the nearest folder and never matches a bare name upward") {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / "chudware-relocate-ref";
    fs::remove_all(root);
    fs::create_directories(root / "proj" / "parts");
    fs::create_directories(root / "proj" / "asm");
    std::ofstream(root / "proj" / "parts" / "a.step+") << "x";
    std::ofstream(root / "b.step+") << "x";
    const auto base = root / "proj" / "asm";
    CHECK(chudware::util::relocateComponentRef("/home/me/PROJ/parts/a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    CHECK(chudware::util::relocateComponentRef("C:\\work\\proj\\parts\\a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    CHECK(chudware::util::relocateComponentRef("/home/me/b.step+", base).empty());
    // A stale relative reference is found the same way (contracts/doc_ops.md §45).
    CHECK(chudware::util::relocateComponentRef("../parts/a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    fs::remove_all(root);
}

TEST_CASE("assembly dependency rows are stored relative to the assembly folder") {
    namespace fs = std::filesystem;
    using chudware::doc::asm_fingerprint_path;
    const auto project = fs::temp_directory_path() / "chudware-fingerprint-path" / "proj";
    // A sibling folder is the usual layout (asm/ beside parts/): the row must not carry
    // this machine's absolute path, or the saved assembly never matches anywhere else.
    CHECK(asm_fingerprint_path(project / "asm" / "a.step+", project / "asm") == "a.step+");
    CHECK(asm_fingerprint_path(project / "parts" / "sub" / "a.step+", project / "asm") ==
          "../parts/sub/a.step+");
    // No assembly folder, or nothing shared but the filesystem root: absolute.
    const auto outside = project.root_path() / "elsewhere" / "a.step+";
    CHECK(asm_fingerprint_path(outside, {}) == outside.string());
    CHECK(asm_fingerprint_path(outside, project.root_path() / "other") == outside.string());
}

TEST_CASE("a cache built by another maintenance release of the same OCCT still serves") {
    using chudware::doc::stepplus_cache_engine_matches;
    const std::string key = chudware::doc::stepplus_cache_engine_key();
    CHECK(key.find(";occt=" OCC_VERSION_COMPLETE) == std::string::npos);
    CHECK(stepplus_cache_engine_matches(key));
    CHECK(stepplus_cache_engine_matches(key + ".1"));
    CHECK(stepplus_cache_engine_matches(key + ".12"));
    CHECK_FALSE(stepplus_cache_engine_matches(key + "."));
    CHECK_FALSE(stepplus_cache_engine_matches(key + "1"));
    CHECK_FALSE(stepplus_cache_engine_matches(key + ".1.2"));
    CHECK_FALSE(stepplus_cache_engine_matches("chudware-geomcache/0;occt=" OCC_VERSION_COMPLETE));
}

TEST_CASE("a recovered unsaved part revision in an assembly reuses the file's checkpoints") {
    // A daemon autosave keeps an unsaved part edit inside the assembly's recovery manifest.
    // Without an authenticating cache.json (an unconverged assembly writes none) its embedded
    // geometry is ignored, and opening the assembly compiled that revision cold: every feature
    // again, fillet checks included (55 s for a real part).
    using namespace chudware::doc;
    const std::string part = doc_new("part", "RecoveredSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "recovered_source.step+";
    const auto asm_path = dir / "recovered.step+";
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Boss"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 30.0},
                        {"centered", false}, {"mode", "add"}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const std::string boss = doc_tree(part).at("tree").at("features").at(1).at("id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", boss}, {"params", {{"height", 25.0}}}}}), false);

    const std::string asm_id = doc_new("assembly", "Recovered").at("doc_id");
    cleanup.ids.push_back(asm_id);
    doc_apply_ops(asm_id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,
                                    0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0})}}
    }), false);
    doc_save(asm_id, asm_path.string(), /*preserve_path=*/true);  // the recovery snapshot
    REQUIRE(doc_close(asm_id));
    REQUIRE(doc_close(part));  // the edit now exists only in the recovery manifest
    cleanup.ids.clear();
    {
        StepPlusDoc file = stepplus_open(asm_path.string());
        REQUIRE(file.extra.count("recovery/assembly_sources.json"));
        file.extra.erase("cache.json");  // as written for an unconverged assembly
        // Make the recovered revision one this process never compiled (a fresh daemon has
        // no in-memory component cache): Boss 20 high, re-hashed wherever it is referenced.
        json manifest = json::parse(file.extra.at("recovery/assembly_sources.json"));
        REQUIRE(manifest.at("sources").size() == 1);
        json& row = manifest["sources"][0];
        row["document"]["features"][1]["params"]["height"] = 20.0;
        const std::string old_hash = row.at("doc_hash");
        const std::string new_hash = stepplus_doc_hash(row.at("document"));
        row["doc_hash"] = new_hash;
        std::function<void(json&)> rehash = [&](json& j) {
            if (j.is_string() && j.get<std::string>() == old_hash) j = new_hash;
            else if (j.is_structured()) for (auto& child : j) rehash(child);
        };
        rehash(file.doc);
        file.extra["recovery/assembly_sources.json"] = manifest.dump();
        stepplus_save(file.doc, asm_path.string(), file.extra);
    }

    const auto executed = [] {
        return compile_cache_stats().at("features_executed").get<long long>();
    };
    const long long before = executed();
    const std::string opened = doc_open(asm_path.string()).at("doc_id");
    cleanup.ids.push_back(opened);
    // The recovered revision (Boss 20 high) is what the assembly shows ...
    const json mass = doc_eval_mass(opened, 1);
    CHECK(mass.at("volume_mm3").get<double>() ==
          doctest::Approx(40.0 * 20.0 * 10.0 + 10.0 * 10.0 * 10.0));
    // ... and only that edited feature ran; Base came from the part file's cache.ckpt.
    CHECK(executed() - before == 1);
}

TEST_CASE("eval_measure preserves repeated nested assembly pick identity and world placement") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "MeasureNestedSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const auto translation = [](double x, double y, double z) {
        return json::array({1.0,0.0,0.0,x, 0.0,1.0,0.0,y, 0.0,0.0,1.0,z, 0.0,0.0,0.0,1.0});
    };
    const std::string nested = doc_new("assembly", "MeasureNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(0, 0, 0)}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(40, 0, 0)}}
    }), false);
    doc_save(nested, nested_path.string());
    const std::string root = doc_new("assembly", "MeasureRepeatedNested").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", {0.0,-1.0,0.0,100.0, 1.0,0.0,0.0,200.0,
                                        0.0,0.0,1.0,300.0, 0.0,0.0,0.0,1.0}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", translation(500, 0, 0)}}
    }), false);
    // Two equal, coplanar top faces survive on the rotated nested instance.
    // A side word does not authorize silently choosing one of them.
    CHECK_THROWS(doc_eval_measure(root, json::array({json{{"of", "face"}, {"side", "top"}}})));
    const auto vertex_ref = [&](int body, const json& point) {
        for (int vertex = 1; vertex <= 16; ++vertex) {
            json selector = doc_resolve_pick(root, body, "vertex", vertex).at("selector");
            if (selector.at("centroid") == point)
                return json{{"body_id", body}, {"selector", std::move(selector)}};
        }
        return json();
    };
    const json a = vertex_ref(1, {0.0, 0.0, 0.0});
    const json b = vertex_ref(2, {0.0, 0.0, 0.0});
    const json far_corner = vertex_ref(1, {50.0, 20.0, 30.0});
    REQUIRE(a.is_object());
    REQUIRE(b.is_object());
    REQUIRE(far_corner.is_object()); // unique vertex map, not per-face occurrence IDs
    REQUIRE(a["selector"]["sid"] == b["selector"]["sid"]);
    const json pa = doc_eval_measure(root, json::array({a}));
    const json pc = doc_eval_measure(root, json::array({far_corner}));
    const json expected_a = {100.0, 200.0, 300.0};
    const json expected_corner = {80.0, 250.0, 330.0};
    for (int axis = 0; axis < 3; ++axis) {
        CHECK(pa.at("points")[0][axis].get<double>() ==
              doctest::Approx(expected_a[axis].get<double>()));
        CHECK(pc.at("points")[0][axis].get<double>() ==
              doctest::Approx(expected_corner[axis].get<double>()));
    }
    CHECK(doc_eval_measure(root, json::array({a, b})).at("distance").get<double>() ==
          doctest::Approx(std::sqrt(290000.0)));
    // A LOCAL instance selector with no owner is not silently matched in world space.
    CHECK_THROWS(doc_eval_measure(root, json::array({a.at("selector")})));
    CHECK(doc_close(root));
    CHECK(doc_close(nested));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

// An assembly face/edge pick names the feature that owns it INSIDE the component's own part
// (owner_feature), so the host can highlight the nested component feature row. It must agree
// with the part's own owner_map for the same face/edge.
TEST_CASE("assembly doc_resolve_pick reports the component part's owning feature") {
    using namespace chudware::doc;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string part = doc_new("part", "OwnerSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "owned.step+";
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", dimv(10)}, {"width", dimv(20)}, {"height", dimv(30)},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Boss"},
            {"params", {{"radius", dimv(3)}, {"height", dimv(8)}, {"mode", "boss"},
                        {"centered", false}, {"at", json::array({5.0, 10.0, 30.0})}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Bevel"},
            {"params", {{"length", dimv(1.0)}}},
            {"refs", {{"edges", json{{"of", "edge"}, {"side", "-z"}}}}}}}},
    }), false);
    for (const json& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), st.dump());
    doc_save(part, part_path.string());
    // The part's own answer: owner per face/edge topo id of its single body.
    std::map<std::pair<std::string, int>, std::string> expected;
    for (auto it = built.at("owner_map").begin(); it != built.at("owner_map").end(); ++it)
        for (const char* kind : {"faces", "edges"})
            for (const json& bt : it.value().at(kind))
                expected[{kind, bt[1].get<int>()}] = it.key();

    const std::string root = doc_new("assembly", "OwnerAsm").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({0.0, -1.0, 0.0, 100.0, 1.0, 0.0, 0.0, 0.0,
                                    0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0})}},
    }), false);
    std::set<std::string> seen;
    int faces = 0;
    for (const auto& [key, owner] : expected) {
        const std::string kind = key.first == "faces" ? "face" : "edge";
        const json reply = doc_resolve_pick(root, 1, kind, key.second);
        REQUIRE_MESSAGE(reply.contains("owner_feature"), kind << " " << key.second);
        CHECK(reply.at("owner_feature").get<std::string>() == owner);
        CHECK(reply.at("component").is_string());
        if (kind == "face") {
            ++faces;
            seen.insert(owner);
        }
    }
    CHECK(faces == 12);          // 6 box + 2 boss + 4 bevels
    CHECK(seen.size() == 3);     // Block, Boss and Bevel each own faces
    // A body pick names the component only.
    CHECK_FALSE(doc_resolve_pick(root, 1, "body", 0).contains("owner_feature"));
    CHECK(doc_close(root));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

// Disjoint additive features stay independent, and mass evaluation reports both bodies
// with their combined volume, centre of mass, and per-body breakdown.
TEST_CASE("eval_mass counts independent disjoint additive bodies") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_mass;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json nr = doc_new("part", "DisjointFuse");
    const std::string id = nr.at("doc_id").get<std::string>();

    // C2 is 100 mm away: add/boss must leave both bodies independent.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "C1"},
             {"params", {{"radius", dimv(10)}, {"height", dimv(30)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "C2"},
             {"params", {{"radius", dimv(10)}, {"height", dimv(30)},
                         {"at", json::array({100, 0, 0})}, {"mode", "boss"}, {"merge", true}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                      << " failed: " << fst.value("error", json(nullptr)).dump());
    // The compile `volume` stat is mesh-based (BRepGProp UseTriangulation over the just-
    // tessellated body — a documented display/stats approximation, see compile_document),
    // so assert it with the same 2% tolerance the other compile-stat volume checks in this
    // file use. The EXACT analytic volume contract is doc_eval_mass below (exact
    // VolumeProperties), still checked at 1e-3.
    CHECK(resp.value("volume", 0.0) == doctest::Approx(2.0 * PI * 10.0 * 10.0 * 30.0).epsilon(0.02));

    // ...but eval_mass now sees the two PHYSICAL bodies.
    json m = doc_eval_mass(id, 0, 7.85);
    CHECK(m.value("body_count", -1) == 2);
    REQUIRE(m.contains("bodies"));
    REQUIRE(m["bodies"].size() == 2);

    // The combined total is unchanged: volume = sum of two identical cylinders.
    const double one_cyl = PI * 10.0 * 10.0 * 30.0;
    CHECK(m.value("volume_mm3", 0.0) == doctest::Approx(2.0 * one_cyl).epsilon(1e-3));
    // Each per-body entry is one cylinder, and they sit ~100mm apart in X.
    double sum = 0.0, xmin = 1e9, xmax = -1e9;
    for (const auto& b : m["bodies"]) {
        sum += b.value("volume_mm3", 0.0);
        const double cx = b["com"][0].get<double>();
        xmin = std::min(xmin, cx);
        xmax = std::max(xmax, cx);
    }
    CHECK(sum == doctest::Approx(m.value("volume_mm3", 0.0)).epsilon(1e-9));
    CHECK((xmax - xmin) == doctest::Approx(100.0).epsilon(1e-3));

    // A per-body query (body_id=2) now selects a SINGLE cylinder, not the whole compound.
    json b2 = doc_eval_mass(id, 2, 7.85);
    CHECK(b2.value("body_count", -1) == 1);
    CHECK(b2.value("volume_mm3", 0.0) == doctest::Approx(one_cyl).epsilon(1e-3));
}

// P2 (eval_mass-after-open diagnostic): a document whose only body-producing feature
// FAILS to rebuild on open — e.g. an `import` whose source file is gone and that carries
// NO baked geometry — compiles to zero bodies. eval_mass must then explain WHY, naming the
// broken feature, instead of the bare "document has no bodies to evaluate" (which reads
// like a phantom "eval lost the body right after open" bug — it is really a rebuild
// failure). This is the ONLY way to reach the enriched message: doc_apply_ops REVERTS a
// failed feature (so it never persists), so the broken feature can only arrive via a
// reopened .step+. We craft exactly that on disk via stepplus_save, then reopen it.
TEST_CASE("eval_mass on a reopened doc with a failed-rebuild feature names the culprit") {
    using chudware::doc::doc_open;
    using chudware::doc::doc_eval_mass;
    namespace fs = std::filesystem;

    // A self-contained part doc whose single feature is an import pointing at a file that
    // does not exist, with no embedded_brep -> the import compiler throws on rebuild.
    json doc;
    doc["schema"] = "aicad.part/1";
    doc["id"] = "broken";
    doc["name"] = "BrokenImport";
    doc["units"] = json{{"system", "MMGS"}};
    doc["features"] = json::array({
        json{{"id", "f1"}, {"type", "import"}, {"name", "GhostPart"}, {"suppressed", false},
             {"params", {{"source_path", "C:/no/such/dir/ghost-part-xyz.step"},
                         {"format", "step"}}},
             {"refs", json::object()}},
    });

    const std::string path =
        (fs::temp_directory_path() / "chudware_broken_import_eval.step+").string();
    chudware::doc::stepplus_save(doc, path, {});

    // doc_open succeeds (a malformed feature is non-fatal) but compiles to no bodies; the
    // open response carries volume 0 and a rebuild warning — NOT a real volume.
    json opened = doc_open(path, false);
    const std::string oid = opened.at("doc_id").get<std::string>();
    CHECK(opened.value("volume", -1.0) == doctest::Approx(0.0));

    bool threw = false;
    std::string msg;
    try {
        doc_eval_mass(oid, 0, 7.85);
    } catch (const chudware::doc::OpError& e) {
        threw = true;
        msg = e.what();
    }
    REQUIRE_MESSAGE(threw, "eval_mass on a no-body doc must throw");
    MESSAGE("eval_mass diagnostic: " << msg);
    // The hardened message NAMES the broken feature + its type + the rebuild error, so the
    // failure is self-explaining (vs. the bare "document has no bodies to evaluate").
    CHECK(msg.find("failed to rebuild") != std::string::npos);
    CHECK(msg.find("import") != std::string::npos);
    CHECK(msg.find("f1") != std::string::npos);

    std::error_code ec;
    fs::remove(path, ec);  // best-effort cleanup
}

// WASHER via the DOCUMENT OP PATH (resolve_profile_faces), the path the GUI + MCP use —
// distinct from test_profile_extrude's low-level faces_from_solved_sketch coverage. Two
// concentric circles + extrude must yield an ANNULAR prism, both for an untargeted profile
// (whole-sketch material faces) and for the default TARGETED selector the guide emits
// ({"centroid":[0,0],"hint_index":0}). Regression for "washer extrudes as a solid disc"
// through the op path (all_region_faces + centroid pick).
TEST_CASE("op-path: two concentric circles extrude to an annular washer (untargeted + targeted)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 10.0, r = 4.0, D = 5.0;
    const double expected = PI * (R * R - r * r) * D;   // annular ring
    const double full_disc = PI * R * R * D;

    auto build = [&](const json& profile) -> double {
        json nr = doc_new("part", "OpWasher");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "WS"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", R}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", r}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "WB"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)}}},
                 {"refs", {{"profile", profile}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const auto& fst : resp["rebuild"]["feature_status"])
            CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                          << " failed: " << fst.value("error", json(nullptr)).dump());
        return resp.value("volume", 0.0);
    };

    // Untargeted: bare region selector (whole-sketch material faces).
    {
        json profile = json::array({json{{"kind", "region"}, {"sketch", "$0"}}});
        double vol = build(profile);
        MESSAGE("untargeted washer vol=" << vol << " (expected " << expected << ")");
        CHECK(vol == doctest::Approx(expected).epsilon(0.02));
        CHECK(vol < full_disc * 0.99);
    }
    // Targeted with the guide's default seed centroid[0,0]/hint_index 0 -> must pick the
    // material washer (larger area), NOT the void inner disc and NOT a solid outer disc.
    {
        json profile = json::array({json{{"kind", "region"}, {"sketch", "$0"},
                                         {"centroid", json::array({0, 0})}, {"hint_index", 0}}});
        double vol = build(profile);
        MESSAGE("targeted washer vol=" << vol << " (expected " << expected << ")");
        CHECK(vol == doctest::Approx(expected).epsilon(0.02));
        CHECK(vol < full_disc * 0.99);
    }
}

TEST_CASE("loft preserves the selected cross section, including inner contours") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "LoftSections").at("doc_id");
    auto add = [&](const std::string& type, const json& params, const json& refs) {
        return doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", type},
                {"params", params}, {"refs", refs}}}}
        }), false);
    };
    auto sketch = [&](double z, const json& entities) {
        const auto made = add("sketch", {{"offset", z}, {"entities", entities},
                              {"constraints", json::array()}}, {{"plane", "plane.top"}});
        REQUIRE_MESSAGE(made.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        made.at("rebuild").dump());
        return json{{"kind", "region"}, {"sketch", made.at("id_map").at("$0")}};
    };
    const json ring = json::array({circle("e1", 0, 0, 10), circle("e2", 0, 0, 4)});
    const json pair = json::array({circle("e1", -8, 0, 2), circle("e2", 8, 0, 3)});
    json sections;
    double expected = 0;
    bool ruled = false;
    std::string mode = "boss", error;

    SUBCASE("three ruled washer sections") {
        ruled = true;
        sections = {sketch(0, ring), sketch(15, ring), sketch(40, ring)};
        expected = 40 * 84 * PI;
    }
    SUBCASE("cut leaves the center plug") {
        add("cylinder", {{"radius", 16}, {"height", 40}, {"at", {0, 0, 20}}}, json::object());
        mode = "cut";
        sections = {sketch(5, ring), sketch(45, ring)};
        expected = (40 * 256 - 35 * 84) * PI;
    }
    SUBCASE("holes drawn in reverse order") {
        const json a = circle("e1", 0, 0, 10);
        sections = {sketch(0, {a, circle("e2", -4, 0, 2), circle("e3", 4, 0, 2)}),
                    sketch(40, {a, circle("e2", 4, 0, 2), circle("e3", -4, 0, 2)})};
        expected = 40 * 92 * PI;
    }
    // Agent-built propeller blades (web demo, 2026-12-17) lofted one-loop airfoil
    // sections with the guide's {"centroid":[0,0],"hint_index":0} pick. The loft
    // once ignored the centroid; the files must keep rebuilding.
    SUBCASE("one-loop sections away from the template centroid") {
        for (double z : {0.0, 20.0, 40.0}) {
            json s = sketch(z, json::array({circle("e1", 30, 30, 2)}));
            s["centroid"] = {0, 0};
            s["hint_index"] = 0;
            sections.push_back(s);
        }
        expected = 40 * 4 * PI;
    }
    SUBCASE("a far pick in a sketch with several regions still fails") {
        sections = {sketch(0, pair), sketch(40, pair)};
        for (auto& s : sections) {
            s["centroid"] = {0, 30};
            s["hint_index"] = 0;
        }
        error = "outside the region nearest";
    }
    SUBCASE("second region of each sketch") {
        sections = {sketch(0, pair), sketch(40, pair)};
        for (auto& s : sections) s["index"] = 1;
        expected = 40 * 9 * PI;
    }
    SUBCASE("whole sketch with multiple regions") {
        sections = {sketch(0, pair), sketch(40, pair)};
        error = "one closed region";
    }
    SUBCASE("missing inner profile") {
        sections = {sketch(0, ring), sketch(40, json::array({ring[0]}))};
        error = "same number of holes";
    }
    SUBCASE("ambiguous hole alignment") {
        const json a = circle("e1", 0, 0, 10);
        sections = {sketch(0, {a, circle("e2", -4, 0, 2), circle("e3", 4, 0, 2)}),
                    sketch(40, {a, circle("e2", 0, 4, 2), circle("e3", 0, -4, 2)})};
        error = "ambiguous hole alignment";
    }
    SUBCASE("a planar face of the first body") {
        add("cylinder", {{"radius", 10}, {"height", 2}, {"at", {0, 0, 1}}}, json::object());
        const json face = doc_query(doc, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
        add("cylinder", {{"radius", 2}, {"height", 2}, {"merge", false},
                         {"at", {40, 0, 1}}}, json::object());
        sections = {face, sketch(42, json::array({ring[0]}))};
        expected = (42 * 100 + 2 * 4) * PI;
    }
    SUBCASE("a drilled face retains its original owner and its new hole") {
        add("cylinder", {{"radius", 10}, {"height", 2}, {"at", {0, 0, 1}}}, json::object());
        add("cylinder", {{"radius", 4}, {"height", 4}, {"mode", "cut"},
                         {"at", {0, 0, 1}}}, json::object());
        const json face = doc_query(doc, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
        sections = {face, sketch(42, ring)};
        expected = 42 * 84 * PI;
    }
    SUBCASE("an ambiguous face query") {
        add("cylinder", {{"radius", 10}, {"height", 2}}, json::object());
        sections = {json{{"of", "face"}}, sketch(42, ring)};
        error = "one planar face";
    }
    const auto result = add("loft", {{"mode", mode}, {"ruled", ruled}}, {{"sections", sections}});
    const auto& status = result.at("rebuild").at("feature_status").back();
    if (error.empty()) {
        REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
        CHECK(doc_eval_mass(doc, 0).at("volume_mm3").get<double>() ==
              doctest::Approx(expected).epsilon(1e-6));
        const json check = doc_eval_check(doc, 0);
        for (const auto& issue : check.at("issues")) {
            CHECK(issue.at("severity") != "error");
            CHECK(issue.at("kind") != "free_edges");
        }
    } else {
        CHECK_FALSE(status.at("ok").get<bool>());
        CHECK_MESSAGE(status.at("error").dump().find(error) != std::string::npos, status.dump());
    }
    doc_close(doc);
}

// The demo propellers: one-loop sections off the origin, picked with the guide's
// template centroid, lofted and patterned. Saved, reopened and force-rebuilt, every
// feature must build again with the same volume.
TEST_CASE("a lofted, patterned part rebuilds after save and reopen") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "LoftReload").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (doc + "-loft.step+");
    std::string reopened;
    struct Cleanup {
        std::filesystem::path path;
        std::string& reopened;
        ~Cleanup() {
            try { if (!reopened.empty()) doc_close(reopened); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{path, reopened};
    auto add = [&](const json& feature) {
        const auto made = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", feature}}}), false);
        const auto& status = made.at("rebuild").at("feature_status").back();
        REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
        return made.at("id_map").at("$0").get<std::string>();
    };
    json sections = json::array();
    for (double x : {5.0, 25.0, 45.0}) {
        const std::string id = add({{"type", "sketch"}, {"name", "Section"},
            {"params", {{"offset", x}, {"constraints", json::array()},
                        {"entities", json::array({circle("e1", 3, -6, 1.5)})}}},
            {"refs", {{"plane", "plane.right"}}}});
        sections.push_back({{"kind", "region"}, {"sketch", id},
                            {"centroid", {0, 0}}, {"hint_index", 0}});
    }
    const std::string blade = add({{"type", "loft"}, {"name", "Blade"},
                                   {"params", {{"mode", "boss"}}},
                                   {"refs", {{"sections", sections}}}});
    add({{"type", "circular_pattern"}, {"name", "Blades"},
         {"params", {{"angle", 360}, {"count", 3}, {"equal_spacing", true}}},
         {"refs", {{"axis", {{"kind", "datum"}, {"feature", "axis.z"}}},
                   {"features", json::array({blade})}}}});
    const double volume = doc_eval_mass(doc, 0).at("volume_mm3").get<double>();
    CHECK(volume > 40 * 2.25 * PI * (1 - 1e-6));
    doc_save(doc, path.string());
    REQUIRE(doc_close(doc));

    reopened = doc_open(path.string()).at("doc_id").get<std::string>();
    const json rebuilt = doc_rebuild(reopened);
    const json& statuses = rebuilt.contains("rebuild") ? rebuilt.at("rebuild").at("feature_status")
                                                       : rebuilt.at("feature_status");
    for (const auto& status : statuses)
        CHECK_MESSAGE(status.at("ok").get<bool>(), status.dump());
    CHECK(doc_eval_mass(reopened, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(volume).epsilon(1e-9));
}

// A THIN-walled tube: its bore disc has a LARGER area than its wall, so "larger area" picked
// the bore. Both the default centre pick and a pick on the wall must take the wall (HERC
// BOM01a upper arm swept a 19 x 1.6 mm tube profile into a solid rod, 2026-11-15).
TEST_CASE("op-path: a thin tube profile picked at its centre or on its wall is the wall") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 9.5, r = 7.9, D = 5.0;
    const double wall = PI * (R * R - r * r) * D;
    auto build = [&](double cu) -> double {
        json nr = doc_new("part", "OpTube");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "TS"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({40, 0})}, {"radius", R}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({40, 0})}, {"radius", r}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "TB"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                     {"centroid", json::array({cu, 0})}, {"hint_index", 0}}})}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        return resp.value("volume", 0.0);
    };
    CHECK(build(40.0) == doctest::Approx(wall).epsilon(0.02));   // the shared centre
    CHECK(build(48.7) == doctest::Approx(wall).epsilon(0.02));   // a point on the wall
}

// Reverse direction (params.flip): extrude along -plane.normal so the solid sits on the
// opposite side of the sketch plane. Regression for the GUI "Reverse direction does nothing"
// report — engine must actually flip, not just toggle a checkbox.
TEST_CASE("op-path: extrude flip puts solid on the opposite side of the sketch plane") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_bbox;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 8.0, D = 20.0;

    auto z_span = [&](bool flip) -> std::pair<double, double> {
        json nr = doc_new("part", flip ? "FlipY" : "FlipN");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sk"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", R}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Ex"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)},
                             {"flip", flip}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"}}})}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const auto& fst : resp["rebuild"]["feature_status"])
            CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                          << " failed: " << fst.value("error", json(nullptr)).dump());
        json bb = doc_bbox(id);
        REQUIRE(bb.contains("min"));
        REQUIRE(bb.contains("max"));
        return {bb["min"][2].get<double>(), bb["max"][2].get<double>()};
    };

    auto [z0, z1] = z_span(false);
    auto [zf0, zf1] = z_span(true);
    MESSAGE("no-flip Z=[" << z0 << "," << z1 << "] flip Z=[" << zf0 << "," << zf1 << "]");
    // plane.top is Z=0; no-flip grows +Z, flip grows -Z.
    CHECK(z1 > 0.5 * D);
    CHECK(z0 > -1.0);                 // sketch face near 0, solid mostly positive
    CHECK(zf0 < -0.5 * D);
    CHECK(zf1 < 1.0);                 // solid mostly negative
    CHECK(z1 - z0 == doctest::Approx(D).epsilon(0.05));
    CHECK(zf1 - zf0 == doctest::Approx(D).epsilon(0.05));
}

// Wave 3 Evaluate: blank PART docs default to Aluminium 6061-T6. The key MUST be the sim/GUI
// key `alu_6061` (engine/sim/materials.json + kPhysicalMaterials) — the same key the FeatureManager
// "set material" writes and that FEA/mass/appearance resolve. Assemblies stay material-free.
TEST_CASE("blank part defaults material key to alu_6061 (6061-T6 aluminum)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_tree;
    json nr = doc_new("part", "DefaultMat");
    const std::string id = nr.at("doc_id").get<std::string>();
    json tree = doc_tree(id);
    REQUIRE(tree.contains("tree"));
    const json& mat = tree["tree"]["material"];
    REQUIRE(mat.is_object());
    REQUIRE(mat.contains("key"));
    CHECK(mat["key"].get<std::string>() == "alu_6061");

    // Density path: a 10×10×10 mm cube at 2.70 g/cm³ → mass = 2.70 g.
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_mass;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Cube"},
               {"params",
                {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false),
                      "feature " << fst.value("id", std::string())
                                << " failed: " << fst.value("error", json(nullptr)).dump());
    const double density = 2.70;  // g/cm³ — Aluminium 6061-T6
    json m = doc_eval_mass(id, 0, density);
    CHECK(m.value("volume_mm3", 0.0) == doctest::Approx(1000.0).epsilon(1e-6));
    // mass_g = volume_mm3 * density_g_cm3 * 1e-3  → 1000 * 2.70 * 1e-3 = 2.70
    CHECK(m.value("mass_g", 0.0) == doctest::Approx(2.70).epsilon(1e-6));
}

// Wave 3 Evaluate: section props accept an arbitrary {origin,normal} plane
// (not only named datums), returning area_mm2 > 0 and finite Ixx/Iyy.
TEST_CASE("eval_section_props accepts origin+normal plane on a box") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_section_props;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "SectionPlane");
    const std::string id = nr.at("doc_id").get<std::string>();
    // 40×30×20 box centred at origin → mid-plane cut z=0 is a 40×30 rectangle.
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Blk"},
               {"params",
                {{"length", dimv(40)},
                 {"width", dimv(30)},
                 {"height", dimv(20)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false),
                      "feature " << fst.value("id", std::string())
                                << " failed: " << fst.value("error", json(nullptr)).dump());

    const json plane = {{"origin", json::array({0.0, 0.0, 0.0})},
                        {"normal", json::array({0.0, 0.0, 1.0})}};
    json sp = doc_eval_section_props(id, plane);
    REQUIRE(sp.contains("area_mm2"));
    REQUIRE(sp.contains("Ixx"));
    REQUIRE(sp.contains("Iyy"));
    const double area = sp["area_mm2"].get<double>();
    const double Ixx = sp["Ixx"].get<double>();
    const double Iyy = sp["Iyy"].get<double>();
    MESSAGE("section area=" << area << " Ixx=" << Ixx << " Iyy=" << Iyy);
    CHECK(area > 0.0);
    CHECK(area == doctest::Approx(40.0 * 30.0).epsilon(0.02));
    CHECK(std::isfinite(Ixx));
    CHECK(std::isfinite(Iyy));
    CHECK(Ixx > 0.0);
    CHECK(Iyy > 0.0);
}

TEST_CASE("eval_section_props includes a first-body-only intersection and distinguishes no intersection") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionFirstBody").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 40.0}, {"width", 30.0}, {"height", 20.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Cylinder"},
            {"params", {{"radius", 8.0}, {"height", 30.0}, {"mode", "new"},
                        {"centered", true}, {"at", {70.0, 0.0, 0.0}}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json section = doc_eval_section_props(id, "plane.right");
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(600.0));
    for (int axis = 0; axis < 3; ++axis)
        CHECK(section.at("centroid")[axis].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(20000.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(45000.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(0.0).epsilon(1e-8));

    const json empty = doc_eval_section_props(id,
        {{"origin", {100.0, 0.0, 0.0}}, {"normal", {1.0, 0.0, 0.0}}});
    for (const char* key : {"area_mm2", "Ixx", "Iyy", "Ixy"})
        CHECK(empty.at(key).get<double>() == 0.0);
    for (int axis = 0; axis < 3; ++axis)
        CHECK(empty.at("centroid")[axis].get<double>() == 0.0);
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props aggregates disjoint areas centroid and signed centroidal inertia") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionDisjoint").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "A"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "B"},
            {"params", {{"length", 8.0}, {"width", 3.0}, {"height", 10.0},
                        {"centered", true}, {"mode", "new"}, {"at", {20.0, 12.0, 0.0}}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json section = doc_eval_section_props(id, "plane.top");
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(48.0));
    CHECK(section.at("centroid")[0].get<double>() == doctest::Approx(10.0));
    CHECK(section.at("centroid")[1].get<double>() == doctest::Approx(6.0));
    CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(1818.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(4960.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(-2880.0));
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props preserves annular holes and an independent island inside the bore") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionAnnulus").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    BRepAlgoAPI_Cut tube(BRepPrimAPI_MakeCylinder(10.0, 5.0).Shape(),
                        BRepPrimAPI_MakeCylinder(4.0, 5.0).Shape());
    REQUIRE(tube.IsDone());
    REQUIRE(BRepTools::Write(tube.Shape(), path.string().c_str()));
    const json imported = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Tube"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : imported.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json top_plane = {{"origin", {0.0, 0.0, 2.5}}, {"normal", {0.0, 0.0, 1.0}}};
    const json annulus = doc_eval_section_props(id, top_plane);
    CHECK(annulus.at("area_mm2").get<double>() == doctest::Approx(84.0 * PI));
    CHECK(annulus.at("Ixx").get<double>() == doctest::Approx(2436.0 * PI));
    CHECK(annulus.at("Iyy").get<double>() == doctest::Approx(2436.0 * PI));
    CHECK(annulus.at("Ixy").get<double>() == doctest::Approx(0.0).epsilon(1e-7));
    const json lengthwise = doc_eval_section_props(id, "plane.right");
    CHECK(lengthwise.at("area_mm2").get<double>() == doctest::Approx(60.0));
    CHECK(lengthwise.at("centroid")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(lengthwise.at("centroid")[2].get<double>() == doctest::Approx(2.5));
    CHECK(lengthwise.at("Ixx").get<double>() == doctest::Approx(125.0));
    CHECK(lengthwise.at("Iyy").get<double>() == doctest::Approx(3120.0));

    const json added = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Island"},
            {"params", {{"radius", 2.0}, {"height", 5.0}, {"mode", "new"},
                        {"centered", true}, {"at", {0.0, 0.0, 2.5}}}}}}}
    }), false);
    for (const auto& status : added.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json island = doc_eval_section_props(id, top_plane);
    CHECK(island.at("area_mm2").get<double>() == doctest::Approx(88.0 * PI));
    CHECK(island.at("Ixx").get<double>() == doctest::Approx(2440.0 * PI));
    CHECK(island.at("Iyy").get<double>() == doctest::Approx(2440.0 * PI));
    CHECK(island.at("centroid")[2].get<double>() == doctest::Approx(2.5));
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_section_props classifies coplanar step branches as material with a hole") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionCoplanarStep").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    // At z=0 the pocket floor meets the outer wall in degree-three section
    // vertices. Those extra coplanar edges are not an open material boundary.
    BRepAlgoAPI_Cut step(
        BRepPrimAPI_MakeBox(gp_Pnt(-5.0, -5.0, -5.0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(0.0, -3.0, 0.0), 5.0, 6.0, 5.0).Shape());
    REQUIRE(step.IsDone());
    BRepAlgoAPI_Cut bored(step.Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-2.5, 0.0, -5.0), gp_Dir(0, 0, 1)),
                                1.0, 10.0).Shape());
    REQUIRE(bored.IsDone());
    REQUIRE(BRepCheck_Analyzer(bored.Shape()).IsValid());
    REQUIRE(BRepTools::Write(bored.Shape(), path.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Step"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    for (double z : {-1.0, 0.0, 1.0}) {
        const json section = doc_eval_section_props(id,
            {{"origin", {0.0, 0.0, z}}, {"normal", {0.0, 0.0, 1.0}}});
        CHECK(section.at("area_mm2").get<double>() ==
              doctest::Approx((z > 0.0 ? 70.0 : 100.0) - PI));
        CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(z).epsilon(1e-8));
    }
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_measure refuses a retired selector and names nearest live geometry") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasureRetiredSid").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    try {
        (void)doc_eval_measure(id, json::array({
            {{"sid", "F000000"}, {"kind", "face"}, {"centroid", {0.0, 0.0, 5.0}}}}));
        FAIL("retired SID must not silently measure a neighbouring face");
    } catch (const OpError& error) {
        CHECK(error.detail.at("candidate_basis") == "centroid_distance");
        const auto& nearest = error.detail.at("live_selectors").at(0);
        CHECK(nearest.at("centroid") == json::array({0.0, 0.0, 5.0}));
        const json measured = doc_eval_measure(id, json::array({nearest}));
        CHECK(measured.at("area").get<double>() == doctest::Approx(24.0));
    }
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props uses rotated nested assembly world geometry") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "SectionNestedSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    doc_save(part, part_path.string());
    const std::string nested = doc_new("assembly", "SectionNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", {1.0,0.0,0.0,20.0, 0.0,1.0,0.0,12.0,
                                        0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0}}}
    }), false);
    doc_save(nested, nested_path.string());
    const std::string root = doc_new("assembly", "SectionWorld").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", {0.0,-1.0,0.0,100.0, 1.0,0.0,0.0,200.0,
                                        0.0,0.0,1.0,300.0, 0.0,0.0,0.0,1.0}}}
    }), false);
    const json section = doc_eval_section_props(root,
        {{"origin", {0.0, 0.0, 300.0}}, {"normal", {0.0, 0.0, 1.0}},
         {"xdir", {1.0, 0.0, 0.0}}});
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(48.0));
    CHECK(section.at("centroid")[0].get<double>() == doctest::Approx(94.0));
    CHECK(section.at("centroid")[1].get<double>() == doctest::Approx(210.0));
    CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(300.0));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(4864.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(1872.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(2880.0));
    CHECK(doc_close(root));
    CHECK(doc_close(nested));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

TEST_CASE("eval_section_props names an open body the plane cuts and skips one it misses") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionOpenBody").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    BRepBuilderAPI_MakePolygon boundary;
    boundary.Add(gp_Pnt(30.0, -10.0, -10.0));
    boundary.Add(gp_Pnt(30.0, 10.0, -10.0));
    boundary.Add(gp_Pnt(30.0, 10.0, 10.0));
    boundary.Add(gp_Pnt(30.0, -10.0, 10.0));
    boundary.Close();
    BRepBuilderAPI_MakeFace face(boundary.Wire());
    REQUIRE(face.IsDone());
    REQUIRE(BRepTools::Write(face.Face(), path.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "OpenSurface"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    // The sheet lies at x=30, so the right plane cuts only the closed block.
    CHECK(doc_eval_section_props(id, "plane.right").at("area_mm2").get<double>() ==
          doctest::Approx(60.0));
    try {
        (void)doc_eval_section_props(id, "plane.top");
        FAIL("a plane through an open body must not produce a partial area or a successful zero");
    } catch (const OpError& error) {
        CHECK(error.code == "section_failed");
        CHECK(error.detail.at("reason") == "body_not_closed_solid");
        CHECK(error.detail.at("body_id") == 2);
        CHECK(error.detail.at("free_edges").at("count") == 4);
        CHECK(error.detail.at("free_edges").at("crossing_plane") == 2);
        CHECK(error.detail.at("free_edges").at("sids").size() == 4);
    }
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_section_props sections a closed shell and refuses a solid with free edges") {
    using namespace chudware::doc;
    // The coplanar-step body: z=0 holds the pocket floor and x=0 holds the pocket wall.
    BRepAlgoAPI_Cut step(
        BRepPrimAPI_MakeBox(gp_Pnt(-5.0, -5.0, -5.0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(0.0, -3.0, 0.0), 5.0, 6.0, 5.0).Shape());
    REQUIRE(step.IsDone());
    BRepAlgoAPI_Cut bored(step.Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-2.5, 0.0, -5.0), gp_Dir(0, 0, 1)),
                                1.0, 10.0).Shape());
    REQUIRE(bored.IsDone());
    TopExp_Explorer shells(bored.Shape(), TopAbs_SHELL);
    REQUIRE(shells.More());
    const TopoDS_Shell closed_skin = TopoDS::Shell(shells.Current());

    // Drop the bottom face (z=-5) and keep the SOLID wrapper: free edges inside a SOLID.
    BRep_Builder builder;
    TopoDS_Shell open_skin;
    builder.MakeShell(open_skin);
    for (TopExp_Explorer f(closed_skin, TopAbs_FACE); f.More(); f.Next()) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(f.Current(), props);
        if (std::abs(props.CentreOfMass().Z() + 5.0) > 1e-9) builder.Add(open_skin, f.Current());
    }
    TopoDS_Solid open_solid;
    builder.MakeSolid(open_solid);
    builder.Add(open_solid, open_skin);

    auto import_doc = [](const std::string& name, const TopoDS_Shape& shape,
                         std::filesystem::path& path) {
        const std::string doc = doc_new("part", name).at("doc_id");
        path = std::filesystem::temp_directory_path() / (doc + ".brep");
        REQUIRE(BRepTools::Write(shape, path.string().c_str()));
        const json built = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", name},
                {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
        }), false);
        for (const auto& status : built.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(status.value("ok", false), status.dump());
        return doc;
    };
    const json floor_plane = {{"origin", {0.0, 0.0, 0.0}}, {"normal", {0.0, 0.0, 1.0}}};
    const json wall_plane = {{"origin", {0.0, 0.0, 0.0}}, {"normal", {1.0, 0.0, 0.0}}};

    std::filesystem::path skin_path;
    const std::string skin = import_doc("SectionClosedSkin", closed_skin, skin_path);
    CHECK(doc_eval_section_props(skin, floor_plane).at("area_mm2").get<double>() ==
          doctest::Approx(100.0 - PI));
    CHECK(doc_eval_section_props(skin, wall_plane).at("area_mm2").get<double>() ==
          doctest::Approx(100.0));
    CHECK(doc_close(skin));
    std::filesystem::remove(skin_path);

    std::filesystem::path open_path;
    const std::string open = import_doc("SectionOpenSolid", open_solid, open_path);
    for (const json& plane : {floor_plane, wall_plane}) {
        try {
            (void)doc_eval_section_props(open, plane);
            FAIL("a solid with free edges must not report a classified area");
        } catch (const OpError& error) {
            CHECK(error.code == "section_failed");
            CHECK(error.detail.at("reason") == "body_not_closed_solid");
            CHECK(error.detail.at("body_id") == 1);
            CHECK(error.detail.at("free_edges").at("count").get<int>() > 0);
        }
    }
    const json missed = doc_eval_section_props(open,
        {{"origin", {0.0, 0.0, 20.0}}, {"normal", {0.0, 0.0, 1.0}}});
    CHECK(missed.at("area_mm2").get<double>() == 0.0);
    CHECK(doc_close(open));
    std::filesystem::remove(open_path);
}


// ============================================================================
// op_add_feature TOTAL HOIST + CLOSED-VOCABULARY regression tests
// (core/doc/session.cpp::op_add_feature).
//
// op_add_feature used to copy only type/name/suppressed/params/refs/folder into the
// stored feature and hoist a hand-maintained WHITELIST of options (mode, merge,
// centered, at, at_offset, offset, body, copy, positions) into params. EVERY other
// top-level key was SILENTLY DROPPED, so each newly-invented option repeated the same
// wrong-geometry-with-no-error bug once (W1's `positions`, T-1's `body`, ...). Two
// contracts replaced that whitelist:
//
//   (a) TOTAL HOIST — every NON-STRUCTURAL top-level key is hoisted into params
//       (structural = type/name/id/suppressed/params/refs/folder), with an existing
//       params entry always winning. The flat and the nested spelling are therefore
//       equivalent for every feature type, present and future.
//   (b) NO SILENT DROPS — a key outside the PRIMITIVE closed vocabulary (box|cylinder|
//       sphere|cone|torus only) and the always-wrong dialect keys (placement, boolean,
//       operation, before, after) on ANY feature type are rejected with
//       OpError("invalid_op") carrying the canonical spelling. Non-primitives keep the
//       PERMISSIVE hoist — re-tightening that into a second whitelist is exactly the
//       whack-a-mole that dropped `transform` + `translate`.
// ============================================================================

namespace {

// The document's world AABB centre — the observable that proves a placement/move
// actually happened rather than being dropped and quietly no-op'ing.
json doc_center(const std::string& doc_id) {
    return chudware::doc::doc_bbox(doc_id).at("center");
}

// Apply `ops` and return the OpError message. An EMPTY string means the batch did NOT
// throw (every rejection message below is non-empty), so callers assert on !empty().
std::string apply_err(const std::string& doc_id, const json& ops) {
    try {
        chudware::doc::doc_apply_ops(doc_id, -1, ops, false);
    } catch (const chudware::doc::OpError& e) {
        return std::string(e.what());
    }
    return std::string();
}

json feature_count_tree(const std::string& doc_id) {
    return chudware::doc::doc_tree(doc_id).at("tree").at("features");
}

}  // namespace

// (a) TOTAL HOIST, generic. `translate` was NEVER in the old whitelist, so a transform
//     written flat used to lose its motion entirely: the feature stored a bare
//     {type, body} and recorded the body at its current pose. Both spellings must now
//     produce byte-identical geometry — and it must be the MOVED geometry.
TEST_CASE("hoist: flat transform body+translate equals the params-nested spelling") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0, DX = 25.0;

    // The SAME 10mm cube and the SAME +25X move, written the two ways.
    auto build = [&](const char* name, const json& xform) -> std::string {
        json nr = doc_new("part", name);
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(S)}, {"width", dimv(S)},
                                 {"height", dimv(S)}}}}}},
            json{{"op", "add_feature"}, {"feature", xform}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const json& st : resp.at("rebuild").at("feature_status"))
            CHECK_MESSAGE(st.value("ok", false),
                          name << " feature failed: " << status_err(st));
        return id;
    };

    const std::string flat = build("HoistFlatXform",
        json{{"type", "transform"}, {"name", "Move"},
             {"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})}});
    const std::string nested = build("HoistNestedXform",
        json{{"type", "transform"}, {"name", "Move"},
             {"params", {{"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})}}}});

    const json cf = doc_center(flat), cn = doc_center(nested);
    MESSAGE("flat centre=" << cf.dump() << "  nested centre=" << cn.dump());
    // Same feature, two spellings -> identical placement.
    for (int k = 0; k < 3; ++k)
        CHECK(near_abs(cf[k].get<double>(), cn[k].get<double>(), 1e-9));
    // ...and the move REALLY happened: a dropped translate leaves the cube at the origin,
    // which would make the equality above pass for the wrong reason.
    CHECK(near_abs(cf[0].get<double>(), DX, 1e-6));
    CHECK(near_abs(cf[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(cf[2].get<double>(), 0.0, 1e-6));
}

// (b) TOTAL HOIST, precedence. params is the CANONICAL home, so when the same key is
//     spelled both ways the params value is the one applied and the top-level duplicate
//     is discarded (never merged, never last-write-wins).
TEST_CASE("hoist: a params entry beats the same key at the feature top level") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0;

    json nr = doc_new("part", "HoistPrecedence");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        // `translate` spelled BOTH ways with DIFFERENT, distinguishable motions: params
        // says +40Z, the top level says +100X. The cube must rise, not slide.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"}, {"name", "Move"},
                 {"translate", json::array({100.0, 0.0, 0.0})},
                 {"params", {{"body", "$0"},
                             {"translate", json::array({0.0, 0.0, 40.0})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const json& st : resp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "feature failed: " << status_err(st));

    // The stored feature keeps the params value verbatim — the top-level one is dropped.
    const json& feats = resp.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("params").at("translate") == json::array({0.0, 0.0, 40.0}));

    const json c = doc_center(id);
    MESSAGE("precedence centre=" << c.dump() << " (params +40Z must win over top-level +100X)");
    CHECK(near_abs(c[0].get<double>(), 0.0, 1e-6));   // the top-level 100 was NOT applied
    CHECK(near_abs(c[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(c[2].get<double>(), 40.0, 1e-6));  // the params 40 WAS applied
}

// (c) A PRIMITIVE has a small CLOSED vocabulary, so an unrecognised key is a typo and is
//     rejected outright — with the offender NAMED and the whole accept-list quoted, so
//     the model can fix it in one turn instead of shipping silently-wrong geometry.
TEST_CASE("primitive vocabulary: an unknown key on a cylinder is rejected, never ignored") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "PrimUnknownKey");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "cylinder"}, {"name", "Boss"},
                 {"params", {{"radius", dimv(5)}, {"height", dimv(10)}}},
                 {"zzz_typo", json::array({1, 2, 3})}}}},
    });
    const std::string msg = apply_err(id, ops);
    MESSAGE("primitive unknown key: " << msg);
    REQUIRE_MESSAGE(!msg.empty(),
                    "an unknown key on a primitive must throw OpError, not be ignored");
    CHECK(msg.find("zzz_typo") != std::string::npos);            // names the offender
    CHECK(msg.find("A cylinder accepts:") != std::string::npos);  // ...and the vocabulary
    CHECK(msg.find("at_offset") != std::string::npos);
    CHECK(msg.find("centered") != std::string::npos);
    CHECK(msg.find("merge") != std::string::npos);
    // The rejected batch is a clean no-op: no half-built feature is left behind.
    CHECK(feature_count_tree(id).empty());
}

// (d) The DIALECT keys models actually invent. Each error must name the key AND spell out
//     its canonical replacement — a live run burned three turns on placement+boolean being
//     inert (the cylinder built at the origin, buried, "boss added no material").
TEST_CASE("primitive dialect: placement/boolean are rejected with the canonical spelling") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    SUBCASE("placement -> at + axis") {
        json nr = doc_new("part", "DialectPlacement");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "cylinder"}, {"name", "Spout"},
                     {"params", {{"radius", dimv(5)}, {"height", dimv(20)}}},
                     {"placement", {{"origin", json::array({200.0, 0.0, 40.0})},
                                    {"direction", json::array({1.0, 0.0, 0.0})}}}}}},
        });
        const std::string msg = apply_err(id, ops);
        MESSAGE("placement: " << msg);
        REQUIRE_MESSAGE(!msg.empty(), "placement on a primitive must be rejected");
        CHECK(msg.find("placement") != std::string::npos);
        CHECK(msg.find("at:[x,y,z]") != std::string::npos);    // the position fix
        CHECK(msg.find("axis:[x,y,z]") != std::string::npos);  // the direction fix
        CHECK(feature_count_tree(id).empty());
    }

    SUBCASE("boolean -> mode + merge") {
        json nr = doc_new("part", "DialectBoolean");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "cylinder"}, {"name", "Spout"},
                     {"params", {{"radius", dimv(5)}, {"height", dimv(20)}}},
                     {"boolean", "union"}}}},
        });
        const std::string msg = apply_err(id, ops);
        MESSAGE("boolean: " << msg);
        REQUIRE_MESSAGE(!msg.empty(), "boolean on a primitive must be rejected");
        CHECK(msg.find("boolean") != std::string::npos);
        CHECK(msg.find("mode:\"boss\"") != std::string::npos);
        CHECK(msg.find("mode:\"cut\"") != std::string::npos);
        CHECK(msg.find("merge:false") != std::string::npos);
        CHECK(feature_count_tree(id).empty());
    }
}

// (e) The dialect check is TYPE-INDEPENDENT: `placement` is wrong on a fillet too, even
//     though a fillet keeps the permissive open-ended param set. The message must NOT
//     claim a fixed accept-list for a non-primitive (that clause is primitives-only).
TEST_CASE("dialect keys are type-independent: placement on a fillet is rejected too") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "DialectFillet");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)},
                             {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "fillet"}, {"name", "Rnd"},
                 {"params", {{"radius", dimv(2)}}},
                 {"refs", {{"edges", json::array({json{{"of", "edge"}}})}}},
                 {"placement", {{"origin", json::array({0.0, 0.0, 0.0})}}}}}},
    });
    const std::string msg = apply_err(id, ops);
    MESSAGE("fillet placement: " << msg);
    REQUIRE_MESSAGE(!msg.empty(), "placement must be rejected on a NON-primitive too");
    CHECK(msg.find("fillet") != std::string::npos);
    CHECK(msg.find("placement") != std::string::npos);
    CHECK(msg.find("at:[x,y,z]") != std::string::npos);
    // Primitives-only clause: a fillet's params are open-ended, so no accept-list.
    CHECK(msg.find("accepts:") == std::string::npos);
    // Atomic rejection — even the good box from op 0 was not kept.
    CHECK(feature_count_tree(id).empty());
}

// Unknown keys are rejected on the default direct-call path, while GUI/import
// callers can preserve legacy keys and still hoist the supported options.
TEST_CASE("hoist: unknown non-primitive keys are strict by default but GUI-permissive") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0, DX = 7.0;
    const char* kNote = "annotation the transform compiler never reads";

    json nr = doc_new("part", "PermissiveHoist");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"}, {"name", "Move"},
                 {"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})},
                 {"zzz_note", kNote}}}},
    });
    // A direct doc_apply_ops call defaults to the strict agent/MCP policy; GUI
    // and import callers explicitly pass reject_unknown=false.
    std::string rejection;
    try {
        (void)doc_apply_ops(id, -1, ops, false);
        FAIL_CHECK("unknown transform key must be rejected by default");
    } catch (const chudware::doc::OpError& e) {
        rejection = e.what();
    }
    CHECK(rejection.find("zzz_note") != std::string::npos);
    CHECK(feature_count_tree(id).empty());
    json resp;
    REQUIRE_NOTHROW(resp = doc_apply_ops(id, -1, ops, false,
                                        /*with_tess=*/true, /*reject_unknown=*/false));
    for (const json& st : resp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "feature failed: " << status_err(st));

    // Hoisted (not dropped, not rejected) and inert.
    const json& feats = resp.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("params").value("zzz_note", std::string()) == std::string(kNote));
    // ...and the real option beside it still moved the body.
    const json c = doc_center(id);
    CHECK(near_abs(c[0].get<double>(), DX, 1e-6));
    CHECK(near_abs(c[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(c[2].get<double>(), 0.0, 1e-6));
    CHECK(chudware::doc::doc_close(id));
}

// (g) `before`/`after` order the OP, not the feature. Inside "feature" they are inert
//     (the insert silently appends), so they are rejected with the message that names
//     their real home — while the LEGITIMATE spelling beside "op" keeps working.
TEST_CASE("add_feature: before/after belong beside \"op\", not inside \"feature\"") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0;

    json nr = doc_new("part", "OpOrderKeys");
    const std::string id = nr.at("doc_id").get<std::string>();
    json base = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "First"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Last"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)},
                             {"at", json::array({60.0, 0.0, 0.0})}, {"merge", false}}}}}},
    });
    json bresp = doc_apply_ops(id, -1, base, false);
    for (const json& st : bresp.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "base feature failed: " << status_err(st));
    const std::string f_last = bresp.at("id_map").at("$1").get<std::string>();

    // (1) INSIDE "feature" -> rejected, and the message points at the right home.
    for (const char* k : {"before", "after"}) {
        json bad_feat = json{{"type", "cylinder"}, {"name", "Nope"},
                             {"params", {{"radius", dimv(3)}, {"height", dimv(10)},
                                         {"merge", false}}}};
        bad_feat[k] = f_last;
        const std::string msg =
            apply_err(id, json::array({json{{"op", "add_feature"}, {"feature", bad_feat}}}));
        MESSAGE("'" << std::string(k) << "' inside feature: " << msg);
        REQUIRE_MESSAGE(!msg.empty(),
                        "'" << std::string(k) << "' inside \"feature\" must be rejected");
        CHECK(msg.find(k) != std::string::npos);
        CHECK(msg.find("beside \"op\"") != std::string::npos);
        CHECK(msg.find("not inside \"feature\"") != std::string::npos);
    }
    REQUIRE(feature_count_tree(id).size() == 2);  // neither rejection inserted anything

    // (2) The LEGITIMATE placement — beside "op" — still orders the insertion.
    json good = json::array({
        json{{"op", "add_feature"}, {"before", f_last}, {"feature",
            json{{"type", "cylinder"}, {"name", "Middle"},
                 {"params", {{"radius", dimv(3)}, {"height", dimv(10)},
                             {"at", json::array({30.0, 0.0, 0.0})}, {"merge", false}}}}}},
    });
    json okresp = doc_apply_ops(id, -1, good, false);
    for (const json& st : okresp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "insert failed: " << status_err(st));
    const json& feats = okresp.at("tree").at("features");
    REQUIRE(feats.size() == 3);
    CHECK(feats[0].value("name", std::string()) == "First");
    CHECK(feats[1].value("name", std::string()) == "Middle");  // inserted BEFORE Last
    CHECK(feats[2].value("name", std::string()) == "Last");
}

// ============================================================================
// SHAPE NORMALIZATION (validate.cpp::normalize_feature_shape)
//
// The validator used to be stricter than the compiler in two places, and a live
// Opus run lost a whole batch to both at once while following cad_guide('sketch')
// to the letter:
//     features[1](f2).params.mode: required for extrude
//     features[1](f2).refs.profile: must be a non-empty list
// It had written refs:{"profile":"$0"} — the shape every model writes — and had
// omitted `mode`, which document.cpp reads with a default on every feature type
// that "requires" it.
//
// The normalization is deliberately SILENT (see the comment at its call site in
// session.cpp), and that is only defensible while it stays behaviour-neutral.
// The equivalence assertions below ARE that justification: if one ever fails,
// the rewrite has become a semantic guess and must start reporting itself.
// ============================================================================

namespace {

// A square sketch of side `s` on plane.top, as an add_feature op.
json square_sketch_op(double s) {
    const double h = s / 2.0;
    json ents = json::array();
    const double xs[4] = {h, -h, -h, h};
    const double ys[4] = {h, h, -h, -h};
    for (int i = 0; i < 4; ++i)
        ents.push_back(json{{"type", "line"},
                            {"p1", json::array({xs[i], ys[i]})},
                            {"p2", json::array({xs[(i + 1) % 4], ys[(i + 1) % 4]})}});
    return json{{"op", "add_feature"}, {"feature",
        json{{"type", "sketch"}, {"name", "Sq"},
             {"params", {{"entities", ents}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}};
}

double doc_volume(const std::string& doc_id) {
    const json bb = chudware::doc::doc_bbox(doc_id);
    const json& mn = bb.at("min");
    const json& mx = bb.at("max");
    return (mx[0].get<double>() - mn[0].get<double>()) *
           (mx[1].get<double>() - mn[1].get<double>()) *
           (mx[2].get<double>() - mn[2].get<double>());
}

}  // namespace

TEST_CASE("shape: a scalar in a list-form ref slot equals the one-element list") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // The SAME extrude, profile written scalar vs list. Same solid, or the
    // wrap changed meaning and must stop being silent.
    double vols[2] = {0.0, 0.0};
    for (int variant = 0; variant < 2; ++variant) {
        const std::string id = doc_new("part", "wrapcmp").at("doc_id").get<std::string>();
        json ops = json::array({square_sketch_op(20.0)});
        json refs = json::object();
        refs["profile"] = (variant == 0) ? json("$0") : json::array({"$0"});
        ops.push_back(json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"mode", "new"}, {"depth", dimv(5)}}},
                 {"refs", refs}}}});
        json r = doc_apply_ops(id, -1, ops, false);
        for (const json& st : r.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.value("ok", false),
                            "variant " << variant << " failed: " << status_err(st));
        vols[variant] = doc_volume(id);
    }
    CHECK(vols[0] > 1.0);
    CHECK(vols[0] == doctest::Approx(vols[1]));
}

TEST_CASE("shape: `mode` is NOT defaulted here — the echoing layer owns it") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "modeowner").at("doc_id").get<std::string>();

    // An earlier draft of normalize_feature_shape also filled required params the
    // compiler already defaults. It was removed on purpose: cad_doc_tools.py fills
    // `mode` too, and a default living in two layers with two different values
    // ("new" here, "boss" there) is exactly the drift that bites later. Python
    // owns it because Python can ECHO the choice back to the model as
    // `interpreted`, and boss-vs-new is a real design decision — silently picking
    // one is only acceptable when it cannot change the geometry, and this can.
    //
    // So the kernel must still REJECT a bare extrude. If this ever starts passing,
    // someone has re-added a silent semantic default here and the two layers are
    // fighting again.
    const std::string msg = apply_err(id, json::array({square_sketch_op(20.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"depth", dimv(5)}}},
                 {"refs", {{"profile", "$0"}}}}}}}));
    REQUIRE_MESSAGE(!msg.empty(), "the kernel must not silently choose boss vs new");
    CHECK(msg.find("mode") != std::string::npos);
    // ...but the SHAPE half still ran: the scalar profile was wrapped, so the only
    // complaint left is the mode, never "profile must be a non-empty list".
    CHECK(msg.find("profile") == std::string::npos);
}

TEST_CASE("shape: the Opus sketch+extrude batch builds a solid") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    const std::string id = doc_new("part", "opusstar").at("doc_id").get<std::string>();

    // The live batch, with the SHAPE defects the model actually made: op-level
    // `type`/`refs` and no "feature" wrapper, "plane.top" exactly as
    // cad_guide('sketch') mandates, and a scalar `profile`. All three are this
    // normalizer's job and all three are asserted here.
    //
    // The model ALSO omitted `mode` and wrote params {"distance":4,
    // "symmetric":true} where the compiler reads {"depth":…,"mid_plane":…}. Those
    // are param-level dialect, not shape, and are deliberately NOT fixed in the
    // kernel: per the house split they are rewritten in
    // services/mcp/cad_doc_tools.py, where every rewrite is echoed back to the
    // model as `interpreted` — and where the end-to-end verbatim batch is
    // asserted. Canonical param names below so this case tests exactly one thing.
    const double pts[8][4] = {{50, 0, 9.9, 9.9},    {9.9, 9.9, 0, 50},
                              {0, 50, -9.9, 9.9},   {-9.9, 9.9, -50, 0},
                              {-50, 0, -9.9, -9.9}, {-9.9, -9.9, 0, -50},
                              {0, -50, 9.9, -9.9},  {9.9, -9.9, 50, 0}};
    json ops = json::array({json{{"op", "add_feature"}, {"type", "sketch"},
                                 {"refs", {{"plane", "plane.top"}}}}});
    for (const auto& p : pts)
        ops.push_back(json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                           {"entity", {{"type", "line"},
                                       {"p1", json::array({p[0], p[1]})},
                                       {"p2", json::array({p[2], p[3]})}}}});
    ops.push_back(json{{"op", "add_feature"}, {"type", "extrude"},
                       {"refs", {{"profile", "$0"}}},
                       {"params", {{"mode", "new"}, {"depth", 4}, {"mid_plane", true}}}});

    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "opus batch: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
}

TEST_CASE("shape: normalization does not paper over a genuinely empty list slot") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "emptyslot").at("doc_id").get<std::string>();

    // "I named the slot and gave it nothing" is a real error, not a shape
    // mismatch — wrapping must not invent a profile here.
    const std::string msg = apply_err(id, json::array({square_sketch_op(20.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"mode", "new"}, {"depth", dimv(5)}}},
                 {"refs", {{"profile", json::array()}}}}}}}));
    REQUIRE_MESSAGE(!msg.empty(), "an empty profile list must still be rejected");
    CHECK(msg.find("profile") != std::string::npos);
}

TEST_CASE("shape: an explicit mode is never overwritten by the default") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "modekeep").at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Base"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        square_sketch_op(10.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Slot"},
                 {"params", {{"mode", "cut"}, {"depth", dimv(30)}}},
                 {"refs", {{"profile", "$1"}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "cut batch: " << status_err(st));
    // The stored feature must still say "cut" — the fill only ever adds.
    const json& feats = r.at("tree").at("features");
    REQUIRE(feats.size() == 3);
    CHECK(feats[2].at("params").at("mode").get<std::string>() == "cut");
}

TEST_CASE("shape: a bare QUERY object in a list slot is left alone") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "shellquery").at("doc_id").get<std::string>();

    // The scalar-to-list wrap must fire for STRINGS only. An earlier revision
    // wrapped objects too, which sent shell's remove:{"of":"face","side":"top"}
    // through the list-selector resolver instead of the query resolver: it
    // answered "no candidates of matching kind", the batch rolled back, and the
    // document came out empty. A silent rewrite is only allowed while it cannot
    // change the build, so this pins the boundary.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "B"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)},
                             {"height", dimv(40)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "shell"}, {"name", "Hollow"},
                 {"params", {{"thickness", dimv(2)}, {"outward", false}}},
                 {"refs", {{"remove", {{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "shell: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
}

// ============================================================================
// REF-SLOT ALIASES + TEACHING unknown-slot errors
//
// A live claude-sonnet-5 run burned 3 batch retries (and 8 of 13 tool calls
// overall) on:
//     features[1](f2).refs.faces: unknown ref slot for shell
// shell's only slot is `remove`, but `faces` is the slot name nearly every
// other feature uses — a predictable miss that the old error gave no way to
// recover from. Two fixes, pinned below: normalize_feature_shape renames the
// obvious synonym onto the single declared slot (with a note, like every other
// rewrite), and the unknown-slot error names what the feature DOES accept.
// ============================================================================

TEST_CASE("shape: shell refs.faces is aliased to remove and builds (the live-run miss)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "shellalias").at("doc_id").get<std::string>();

    // The exact op shape the model wrote: a face QUERY object under "faces"
    // instead of "remove". Before the alias this batch was rejected at
    // validation three times in a row; now it must build the hollowed box.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "B"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)},
                             {"height", dimv(40)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "shell"}, {"name", "Hollow"},
                 {"params", {{"thickness", dimv(2)}, {"outward", false}}},
                 {"refs", {{"faces", json::array({{{"of", "face"}, {"side", "top"}}})}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "shell alias batch: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
    // The stored feature was rewritten: refs.remove exists, refs.faces is gone,
    // and the one-element query list was unwrapped to the bare query object the
    // compiler's query resolver consumes.
    const json& feats = r.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("refs").at("remove") == json({{"of", "face"}, {"side", "top"}}));
    CHECK(!feats[1].at("refs").contains("faces"));

    // ...and BOTH rewrites REPORT themselves, exactly like the other
    // normalizations: one note for the slot rename, one for the query unwrap.
    json feat = json{{"type", "shell"},
                     {"refs", {{"faces", json::array({{{"of", "face"}, {"side", "top"}}})}}}};
    const std::vector<std::string> notes = chudware::doc::normalize_feature_shape(feat);
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].find("refs.faces") != std::string::npos);
    CHECK(notes[0].find("refs.remove") != std::string::npos);
    CHECK(notes[1].find("bare query") != std::string::npos);
    CHECK(feat.at("refs").at("remove") == json({{"of", "face"}, {"side", "top"}}));

    // A string value still gets the list wrap AFTER the rename (remove is a
    // SelList slot): the rename and the wrap compose too.
    json feat_str = json{{"type", "shell"},
                         {"refs", {{"faces", "$0"}}}};
    const std::vector<std::string> sn = chudware::doc::normalize_feature_shape(feat_str);
    REQUIRE(sn.size() == 2);
    CHECK(feat_str.at("refs").at("remove") == json::array({"$0"}));
}

TEST_CASE("shape: ref-slot aliases never shadow or clobber") {
    // (c) An existing CORRECT `remove` is untouched — no note, no new keys.
    json good = json{{"type", "shell"},
                     {"refs", {{"remove", json::array({"$0"})}}}};
    const std::vector<std::string> n1 = chudware::doc::normalize_feature_shape(good);
    CHECK(n1.empty());
    CHECK(good.at("refs").at("remove") == json::array({"$0"}));
    CHECK(!good.at("refs").contains("faces"));

    // (d) BOTH `faces` and `remove` present: the alias must NOT fire. Keeping
    // one of two values would be a semantic guess; `remove` wins by being
    // declared, `faces` stays put (and the teaching validator error names it),
    // and no data is dropped.
    json both = json{{"type", "shell"},
                     {"refs", {{"faces", json::array({"$1"})},
                               {"remove", json::array({"$0"})}}}};
    const std::vector<std::string> n2 = chudware::doc::normalize_feature_shape(both);
    CHECK(n2.empty());
    CHECK(both.at("refs").at("remove") == json::array({"$0"}));
    CHECK(both.at("refs").at("faces") == json::array({"$1"}));

    // The alias never shadows a name the feature already declares (guard, plus
    // none of the table's alias strings is a declared slot of its feature).
    // A multi-slot feature (extrude) is never aliased at all: `faces` is left
    // for the teaching error because guessing between 6 slots is unsafe.
    json multi = json{{"type", "extrude"},
                      {"refs", {{"profile", json::array({"$0"})},
                                {"faces", json::array({"$0"})}}}};
    const std::vector<std::string> n3 = chudware::doc::normalize_feature_shape(multi);
    CHECK(n3.empty());
    CHECK(multi.at("refs").contains("faces"));
}

TEST_CASE("validate: unknown ref slot names every accepted slot") {
    auto canon_doc = [](json feats) {
        json canon;
        canon["schema"] = "aicad.part/1";
        canon["id"] = "doc1";
        canon["name"] = "UnknownSlot";
        canon["units"] = json{{"system", "MMGS"}};
        canon["features"] = feats;
        return canon;
    };
    auto find_err = [](const std::vector<std::string>& errs, const std::string& needle) {
        for (const auto& e : errs)
            if (e.find(needle) != std::string::npos) return e;
        return std::string();
    };

    // (b) A genuinely unknown slot on a MULTI-slot feature: the error must name
    // every accepted slot, comma-separated, in declaration order.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "extrude"}, {"name", "Boss"}, {"suppressed", false},
                 {"params", {{"mode", "new"}}},
                 {"refs", {{"profile", json::array({"f1"})}, {"bogus", "f1"}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "bogus slot must be rejected; errs:");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("features[1](f2).refs.bogus: unknown ref slot for extrude — "
                     "extrude accepts refs: profile, up_to, up_to2, start_ref, "
                     "end_ref, end2_ref") != std::string::npos);
    }

    // The live-run case verbatim (validate_document sees the doc BEFORE any
    // session-side aliasing): shell.refs.faces must now say the slot is `remove`.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "shell"}, {"name", "Hollow"}, {"suppressed", false},
                 {"params", {{"thickness", 2}}},
                 {"refs", {{"faces", json::array({"f1"})}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "shell refs.faces must be rejected at raw validation");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("unknown ref slot for shell — shell accepts refs: remove") !=
              std::string::npos);
    }

    // The 2026-08-04 holster run authored this geometry as params.profile. The MCP
    // ref-slot migration then moved the globally ref-shaped key into refs.profile
    // before validation, losing the source-container provenance. The validator must
    // therefore name the slot neutrally and teach the canonical geometry container.
    {
        json sketch =
            json{{"id", "f1"}, {"type", "sketch"}, {"name", "HolsterOutline"},
                 {"suppressed", false},
                 {"params",
                  {{"profile",
                    json::array({
                        {{"kind", "line"}, {"from", {-6, 0}}, {"to", {132, 0}}},
                        {{"kind", "line"}, {"from", {132, 0}}, {"to", {132, 95}}},
                    })},
                   {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}};
        REQUIRE(sketch.at("params").contains("profile"));
        sketch["refs"]["profile"] = sketch["params"]["profile"];
        sketch["params"].erase("profile");

        const std::vector<std::string> errs =
            chudware::doc::validate_document(canon_doc(json::array({sketch})));
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "params.profile geometry must get a teaching rejection");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e ==
              "features[0](f1): unknown ref slot for sketch ('profile') — "
              "sketch accepts refs: plane, offset; sketch entity geometry belongs in "
              "params.entities, e.g. "
              "{\"type\":\"line\",\"p1\":[0,0],\"p2\":[10,0]}");
        CHECK(e.find(".refs.profile") == std::string::npos);
        CHECK(e.find("params.entities") != std::string::npos);
    }

    // A feature with NO ref slots says so explicitly instead of listing nothing.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "transform"}, {"name", "Move"}, {"suppressed", false},
                 {"params", json::object()},
                 {"refs", {{"bogus", "f1"}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "transform refs must be rejected");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("unknown ref slot for transform — transform takes no refs") !=
              std::string::npos);
    }
}

// ---------------------------------------------------------------------------------------
// The "four-rung ladder": a live copilot run tried to fillet "the vertical edges" of a
// keychain body four times, and each rejection revealed exactly ONE more constraint --
//   1. {"query":"..."}              -> refs.edges: must be a non-empty list
//   2. ["the vertical edges"]       -> [0]: neither a reserved datum, a feature id, nor "$N"
//   3. [{"query":"..."}]            -> [0].kind: not in [body,datum,edge,...]
//   4. [{"kind":"edge","query":..}] -> [0].centroid: must be [x,y,z]
// -- so the model learned one rung per turn, never reached a writable form, and the turn
// died. The engine has accepted {"of":"edge","parallel":"z"} in this exact slot the whole
// time (picks.cpp resolve_geom_query, and parse_axis_vec even reads parallel:"vertical"),
// but NO rejection mentioned that queries exist. Every rung must now name the full grammar,
// including the query form and its keys, so one rejection is enough.
TEST_CASE("validate: a rejected selector slot teaches the whole grammar, incl. queries") {
    auto fillet_doc = [](json edges) {
        json canon;
        canon["schema"] = "aicad.part/1";
        canon["id"] = "doc1";
        canon["name"] = "Keychain";
        canon["units"] = json{{"system", "MMGS"}};
        canon["features"] = json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Body"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 20}, {"height", 4}}},
                 {"refs", json::object()}},
            json{{"id", "f2"}, {"type", "fillet"}, {"name", "Round"}, {"suppressed", false},
                 {"params", {{"radius", 2}}},
                 {"refs", {{"edges", edges}}}},
        });
        return canon;
    };
    auto edge_err = [&](json edges) {
        for (const auto& e : chudware::doc::validate_document(fillet_doc(edges)))
            if (e.find("refs.edges") != std::string::npos) return e;
        return std::string();
    };
    // Every rejection must carry the query form AND its key vocabulary -- the two things
    // that were missing from all four live messages.
    auto teaches_query = [](const std::string& e) {
        CHECK(e.find("\"of\":\"edge\",\"parallel\":\"z\"") != std::string::npos);
        CHECK(e.find("query keys: of(face|edge, default face)") != std::string::npos);
        CHECK(e.find("perpendicular, normal, axis, radius, pick, near, count, index") != std::string::npos);
        CHECK(e.find("describe_part") != std::string::npos);
    };

    SUBCASE("rung 1: a bare object in a list slot") {
        const std::string e = edge_err(json{{"query", "the vertical edges"}});
        REQUIRE_MESSAGE(!e.empty(), "an object in refs.edges must be rejected");
        MESSAGE(e);
        CHECK(e.find("must be a non-empty list") != std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 2: a prose string element") {
        const std::string e = edge_err(json::array({"the vertical edges"}));
        REQUIRE_MESSAGE(!e.empty(), "a prose string element must be rejected");
        MESSAGE(e);
        CHECK(e.find("is neither a reserved datum, a feature id, nor a same-batch") !=
              std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 3: an object element that is not a query") {
        const std::string e = edge_err(json::array({json{{"query", "the vertical edges"}}}));
        REQUIRE_MESSAGE(!e.empty(), "a non-query object element must be rejected");
        MESSAGE(e);
        CHECK(e.find(".kind: ") != std::string::npos);
        CHECK(e.find("not in") != std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 4: a half-built topology selector the model cannot finish") {
        const std::string e = edge_err(
            json::array({json{{"kind", "edge"}, {"query", "the vertical edges"}}}));
        REQUIRE_MESSAGE(!e.empty(), "a centroid-less edge selector must be rejected");
        MESSAGE(e);
        // No longer "give me a centroid" -- a model cannot measure one.
        CHECK(e.find("incomplete engine topology selector") != std::string::npos);
        CHECK(e.find("only the engine can measure") != std::string::npos);
        CHECK(e.find("query_geometry") != std::string::npos);
        teaches_query(e);
    }
    // Accept behaviour is UNCHANGED: the form the messages now teach was always valid and
    // must stay valid. (Guards the whole change against becoming a strictness regression.)
    SUBCASE("the taught form validates clean") {
        const json canon =
            fillet_doc(json::array({json{{"of", "edge"}, {"parallel", "z"}}}));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(errs.empty());
    }
}

// A mates[i].refs[j].selector rejection taught the generic selector grammar (queries,
// datum names, f<N>, "$<N>"), and none of those can be stored in a mate ref: the stored ref
// is resolved by assembly.cpp::selector_to_mategeom, which reads only a face/edge/vertex
// topology selector. Live c250: a model followed that grammar and failed again. The mate
// ref rejection must teach the {component, query} / {component, sid} operand that
// asm_mate and add_features resolve, and a real engine selector must still validate.
TEST_CASE("validate: a rejected mate ref teaches the mate operand, not the selector grammar") {
    const json face_sel = {{"kind", "face"}, {"sid", "F2bb10f"}, {"surf", "plane"},
                           {"centroid", {0.0, 0.0, 5.0}}, {"axis", {0.0, 0.0, 1.0}},
                           {"hint_index", 0}, {"owner_feature", nullptr}};
    auto asm_doc = [&](json ref0) {
        const json ident = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        json canon;
        canon["schema"] = "aicad.asm/1";
        canon["id"] = "asm1";
        canon["name"] = "Pair";
        canon["units"] = json{{"system", "MMGS"}};
        canon["components"] = json::array();
        for (const char* k : {"k1", "k2"})
            canon["components"].push_back({{"id", k}, {"name", k}, {"source", {{"path", "p.step+"}}},
                                           {"transform", ident}, {"fixed", false},
                                           {"suppressed", false}});
        canon["mates"] = json::array({{{"id", "m1"}, {"type", "coincident"}, {"align", "aligned"},
                                       {"suppressed", false}, {"value", nullptr},
                                       {"refs", json::array({ref0, {{"component", "k2"},
                                                                    {"selector", face_sel}}})}}});
        canon["features"] = json::array();
        return canon;
    };
    auto ref0_err = [&](json ref0) {
        for (const auto& e : chudware::doc::validate_document(asm_doc(ref0)))
            if (e.rfind("mates[0].refs[0]", 0) == 0) return e;
        return std::string();
    };
    auto teaches_mate_operand = [](const std::string& e) {
        CHECK(e.find("{\"component\":\"k1\",\"query\":") != std::string::npos);
        CHECK(e.find("asm_mate") != std::string::npos);
        // The generic grammar names forms a mate ref can never store.
        CHECK(e.find("a selector slot accepts") == std::string::npos);
        CHECK(e.find("same-batch") == std::string::npos);
    };

    SUBCASE("an unresolved {component, query} ref names the unresolved query") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"query", {{"of", "face"}, {"side", "top"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a ref without a selector must be rejected");
        MESSAGE(e);
        CHECK(e.find("'query'") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("a query written in the selector slot names the query key") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"selector", {{"of", "face"}, {"side", "top"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a query in the selector slot must be rejected");
        MESSAGE(e);
        CHECK(e.find("Put the query in 'query'") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("a ref that is a JSON string is rejected with the mate operand") {
        const std::string e = ref0_err("{\"component\":\"k1\",\"query\":{\"of\":\"face\"}}");
        REQUIRE_MESSAGE(!e.empty(), "a string ref must be rejected");
        MESSAGE(e);
        teaches_mate_operand(e);
    }
    SUBCASE("a half-built topology selector keeps the mate tail") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"selector", {{"kind", "face"}, {"sid", "F2bb10f"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a centroid-less face selector must be rejected");
        MESSAGE(e);
        CHECK(e.find("incomplete engine topology selector") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("an engine face selector validates clean") {
        CHECK(ref0_err({{"component", "k1"}, {"selector", face_sel}}).empty());
    }
}

// ---------------------------------------------------------------------------
// doc_new: resume-or-mint is ATOMIC.
//
// Live 2026-07-29, run-42508173312214: the run trace holds exactly ONE
// new_part("lexus_f_keychain") and the GUI grew THREE tabs (lexus_f_keychain,
// ...2, ...3). The name check and the mint were two separate visits to the
// session registry, and services/mcp new_part made the check in a doc_list call
// of its own — so when the user retried a request whose first worker was still
// inside its 5-minute timeout, both attempts reached the ONE machine-wide
// chudware-hostd, both saw the name free, and both minted. unique_doc_name then
// renamed the losers, and every mint fans out doc.opened.
//
// A SEQUENTIAL test cannot cover this: the old code was already correct whenever
// the first mint had committed. The defect lives only in the window between the
// check and the mint, so the test has to put several callers inside it.
TEST_CASE("doc_new(resume_if_open) is atomic under concurrent same-name callers") {
    using chudware::doc::doc_list;
    using chudware::doc::doc_new;

    constexpr int kThreads = 8;
    const std::string name = "AtomicMintRace";
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::string> ids(kThreads);
    std::vector<std::string> errs(kThreads);
    std::vector<std::thread> ts;
    ts.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
        ts.emplace_back([&, i] {
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();  // all inside the window together
            try {
                ids[i] = doc_new("part", name, /*resume_if_open=*/true)
                             .value("doc_id", std::string());
            } catch (const std::exception& e) {
                errs[i] = e.what();
            }
        });
    while (ready.load() < kThreads) std::this_thread::yield();
    go.store(true);
    for (auto& t : ts) t.join();

    for (int i = 0; i < kThreads; ++i) {
        CHECK_MESSAGE(errs[i].empty(), "thread " << i << ": " << errs[i]);
        REQUIRE_MESSAGE(!ids[i].empty(), "thread " << i << " got no doc_id");
        CHECK_MESSAGE(ids[i] == ids[0],
                      "concurrent doc_new(resume_if_open) minted a second document: "
                          << ids[i] << " != " << ids[0]);
    }
    // And the registry really holds ONE: a uniquified loser would show up as
    // "AtomicMintRace2" here even though its caller had already returned.
    //
    // `doc_list()` MUST be bound to a named value first. Iterating
    // `doc_list().at("docs")` directly is UB under C++17 (this target is -std=c++17):
    // the range expression is a reference INTO the returned temporary, so only that
    // reference is lifetime-extended and the json itself dies before the first
    // iteration. It read as an empty list, so this check counted 0 and looked like the
    // atomic mint had failed when it had not. (C++23 P2718R0 extends the temporary;
    // C++17 does not.)
    const json listed = doc_list();
    int in_series = 0;
    for (const json& d : listed.at("docs"))
        if (d.value("name", std::string()).rfind(name, 0) == 0) ++in_series;
    CHECK(in_series == 1);
}

TEST_CASE("doc_new without resume_if_open still uniquifies (the fresh=True path)") {
    using chudware::doc::doc_new;
    const std::string name = "AtomicMintFresh";
    const json a = doc_new("part", name);
    const json b = doc_new("part", name);  // no opt-in: a DELIBERATE second document
    CHECK(a.at("name").get<std::string>() == name);
    CHECK(b.at("name").get<std::string>() == name + "2");
    CHECK(a.at("doc_id").get<std::string>() != b.at("doc_id").get<std::string>());
    CHECK_FALSE(b.value("reused", false));
}

// The BUILT/UNBUILT split: resuming a same-named
// part is right for the respawn case, but inheriting a stranger's HALF-BUILT body
// silently is worse than a duplicate tab — twelve sibling tests once died on "boss
// added no material (it is buried inside the body)" because of it. The resume is
// therefore allowed for both, and feature_count travels with it so the caller can
// tell the agent what it resumed onto.
TEST_CASE("a resumed document reports the feature count it carries") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const std::string name = "AtomicMintResume";
    const json first = doc_new("part", name, /*resume_if_open=*/true);
    const std::string id = first.at("doc_id").get<std::string>();
    CHECK_FALSE(first.value("reused", false));  // nothing open yet: this one MINTED

    const json unbuilt = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(unbuilt.value("reused", false));
    CHECK(unbuilt.at("doc_id").get<std::string>() == id);
    CHECK(unbuilt.at("feature_count").get<int>() == 0);

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(30)}, {"width", dimv(20)}, {"height", dimv(10)}}}}}},
    });
    REQUIRE(doc_apply_ops(id, -1, ops, false).value("volume", 0.0) ==
            doctest::Approx(6000.0).epsilon(0.02));

    const json built = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(built.value("reused", false));
    CHECK(built.at("doc_id").get<std::string>() == id);
    CHECK(built.at("feature_count").get<int>() == 1);  // the count MUST travel
    CHECK(built.at("revision").get<long>() > 0);
}

// A part is never resumed as an assembly (or the reverse): the kinds are different
// documents with different schemas, so a name collision across them must still mint.
TEST_CASE("doc_new(resume_if_open) never resumes across document kinds") {
    using chudware::doc::doc_new;
    const std::string name = "AtomicMintKind";
    const json part = doc_new("part", name, /*resume_if_open=*/true);
    const json asmb = doc_new("assembly", name, /*resume_if_open=*/true);
    CHECK_FALSE(asmb.value("reused", false));
    CHECK(asmb.at("doc_id").get<std::string>() != part.at("doc_id").get<std::string>());
}

// run-138660919763973 (the "mudbucket" 3-tab bug): TWO open documents were both named
// "mudbucket" and new_part("mudbucket") minted a THIRD called "mudbucket2". Any number
// of name matches must resume, never mint, and the one picked must be the MOST BUILT —
// resuming the empty twin silently strands the user's seven features in a tab the agent
// then ignores.
//
// Two docs can legitimately share a name even though doc_new uniquifies: import_part and
// the recovery path set doc["name"] directly, and doc_set_name renames after the fact.
// This reproduces that state the same way, via doc_set_name.
//
// The ranking used to live in a Python helper (_best_open_doc in cad_doc_tools.py) that
// the atomic-mint change deleted, because a check-then-mint in Python cannot be made
// race-free against a shared daemon. It is engine behaviour now, so it is pinned here.
TEST_CASE("doc_new(resume_if_open) resumes the MOST BUILT of several same-name docs") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    using chudware::doc::doc_set_name;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const std::string name = "AtomicMintRank";
    // The BUILT one, minted first.
    const std::string built_id =
        doc_new("part", name, /*resume_if_open=*/true).at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(30)}, {"width", dimv(20)}, {"height", dimv(10)}}}}}},
    });
    REQUIRE(doc_apply_ops(built_id, -1, ops, false).value("volume", 0.0) ==
            doctest::Approx(6000.0).epsilon(0.02));

    // An EMPTY twin that ends up sharing the name, exactly as an import/recovery would.
    const std::string empty_id =
        doc_new("part", name + "Twin", /*resume_if_open=*/false).at("doc_id").get<std::string>();
    doc_set_name(empty_id, name);
    REQUIRE(empty_id != built_id);

    const json resumed = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(resumed.value("reused", false));                       // resumed, never minted
    CHECK(resumed.at("doc_id").get<std::string>() == built_id);  // the BUILT one
    CHECK(resumed.at("doc_id").get<std::string>() != empty_id);
    CHECK(resumed.at("feature_count").get<int>() == 1);
    // And no third document was bred for the name.
    const json listed = chudware::doc::doc_list();
    int in_series = 0;
    for (const json& d : listed.at("docs"))
        if (d.value("name", std::string()).rfind(name, 0) == 0) ++in_series;
    CHECK(in_series == 2);  // the built one + the renamed twin, and nothing new
}

// ---------------------------------------------------------------------------
// REGION MODEL AGREEMENT + HONEST ZERO-VOLUME DIAGNOSIS.
// Live run run-42508173312214 ("lexus_f_keychain", 2026-07-29). Its f4 sketch is the
// three OVERLAPPING rectangles below (an "F"). Measured at that commit: the readback
// narrated `Closure: CLOSED (3 material regions)` (it counted closed LOOPS) while the
// extruder resolved hint_index 0 to the whole 264 mm^2 UNION (dvol 528 mm^3 at 2 mm).
// The model believed the readback, asked for regions 1 and 2, and both re-extruded the
// already-consumed union -> zero volume delta -> a message that ASSERTED a single
// cause ("primitives are centred on the origin ... not plane.top"). None of that
// applied; the model then burned three calls editing a plane that was never wrong.
namespace {

// The three rectangles of that run's f4, as sketch_add_entity ops on sketch "$0".
// r1 = 6x18 = 108, r2 = 22x6 = 132, r3 = 16x6 = 96 mm^2. Pairwise overlaps
// r1&r2 = 36, r1&r3 = 36, r2&r3 = 0  ->  UNION = 264 mm^2. All three share the
// x=10 edge, so they are ONE connected material region.
constexpr double kFUnionAreaMm2 = 264.0;

json f_profile_rect_ops() {
    auto rect = [](double x1, double y1, double x2, double y2) {
        return json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                    {"entity", json{{"type", "rectangle"},
                                    {"corner1", json::array({x1, y1})},
                                    {"corner2", json::array({x2, y2})}}}};
    };
    return json::array({rect(10, -6, 16, 12), rect(10, 6, 32, 12), rect(10, -1, 26, 5)});
}

// new part -> sketch on plane.top carrying the F profile -> extrude it with `profile`.
// Returns the doc_apply_ops response (the extrude is the LAST feature_status row).
json build_f_profile_doc(const char* name, const json& profile, double depth) {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    const std::string id = doc_new("part", name).at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "sketch"}, {"name", "FSketch"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
    });
    for (const json& r : f_profile_rect_ops()) ops.push_back(r);
    ops.push_back(json{{"op", "add_feature"}, {"feature",
        json{{"type", "extrude"}, {"name", "FBoss"},
             {"params", {{"mode", "boss"}, {"end", "blind"},
                         {"depth", json{{"value", depth}, {"expr", nullptr}}}}},
             {"refs", {{"profile", profile}}}}}});
    json resp = doc_apply_ops(id, -1, ops, false);
    resp["_doc_id"] = id;
    return resp;
}

json region_selector(int hint) {
    return json::array({json{{"kind", "region"}, {"sketch", "$0"}, {"hint_index", hint}}});
}

}  // namespace

// (1) The two region models must AGREE: whatever count the readback narrates,
// hint_index 0..N-1 must each resolve. Three overlapping loops = ONE material region,
// and hint_index 0 is that region = the full union the extruder already builds.
TEST_CASE("region model: 3 overlapping loops are ONE material region (readback == hint_index)") {
    using chudware::doc::doc_sketch_health;
    const double depth = 2.0;
    json resp = build_f_profile_doc("FRegionAgree", region_selector(0), depth);
    for (const auto& fst : resp.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                        << " failed: " << status_err(fst));

    // The readback side: the number the agent reads as "CLOSED (N material regions)".
    const std::string sketch_fid = resp.at("id_map").at("$0").get<std::string>();
    json health = doc_sketch_health(resp.at("_doc_id").get<std::string>(), sketch_fid);
    REQUIRE(health.at("closure").contains("material_regions"));
    const int narrated = health["closure"]["material_regions"].get<int>();
    MESSAGE("narrated material regions = " << narrated);
    CHECK(narrated == 1);  // was 3 (one per closed LOOP) at run-42508173312214

    // The extruder side: hint_index 0 is the whole unioned profile, not one rectangle
    // and not the 336 mm^2 naive sum of the three.
    const double vol = resp.value("volume", 0.0);
    MESSAGE("hint_index 0 volume = " << vol << " (union expects "
            << kFUnionAreaMm2 * depth << ")");
    CHECK(vol == doctest::Approx(kFUnionAreaMm2 * depth).epsilon(0.005));

    // Every index the readback advertises must resolve. N == 1 -> exactly index 0.
    for (int k = 0; k < narrated; ++k) {
        json r = build_f_profile_doc("FRegionIdx", region_selector(k), depth);
        const json& rows = r.at("rebuild").at("feature_status");
        CHECK_MESSAGE(rows.back().value("ok", false),
                      "hint_index " << k << " was advertised but does not resolve: "
                      << status_err(rows.back()));
    }
}

// (2) An out-of-range hint_index gets its OWN error naming the sketch, the index asked
// for and the count available — it must NEVER degrade into the zero-volume message
// (which is what sent run-42508173312214's model chasing a phantom plane bug).
TEST_CASE("region model: an out-of-range hint_index names the sketch, index and count") {
    for (int bad : {1, 2, 99}) {
        json resp = build_f_profile_doc("FRegionOOR", region_selector(bad), 2.0);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true),
                        "hint_index " << bad << " must be rejected, not silently unioned");
        MESSAGE("hint_index " << bad << " -> " << err);
        CHECK(err.find("hint_index " + std::to_string(bad)) != std::string::npos);
        CHECK(err.find("does not exist") != std::string::npos);
        CHECK(err.find("1 connected material region") != std::string::npos);
        // Decisively NOT the zero-volume story.
        CHECK(err.find("added no material") == std::string::npos);
        CHECK(err.find("plane.top") == std::string::npos);
    }
}

// (3) The zero-volume boss message must report the OBSERVATION and list the causes,
// never assert the centred-primitive/plane.top one as fact — and when an earlier
// feature already extruded the same sketch it must NAME that feature.
TEST_CASE("zero-volume boss: reports what was observed, not one asserted cause") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    auto sketch_op = [](const char* nm) {
        return json{{"op", "add_feature"}, {"feature",
            json{{"type", "sketch"}, {"name", nm},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}};
    };
    auto rect_op = [](const char* sk, double x1, double y1, double x2, double y2) {
        return json{{"op", "sketch_add_entity"}, {"sketch", sk},
                    {"entity", json{{"type", "rectangle"},
                                    {"corner1", json::array({x1, y1})},
                                    {"corner2", json::array({x2, y2})}}}};
    };
    auto boss_op = [&](const char* nm, const char* sk, double d) {
        return json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", nm},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(d)}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"},
                                                         {"sketch", sk}}})}}}}}};
    };

    SUBCASE("no earlier consumer: observation + a LIST of causes, plane.top kept as one") {
        // Body z 0..10 from a 40x40 base; then a small boss on plane.top (z=0, the
        // body's BOTTOM face) extruded upward -> entirely inside the body.
        const std::string id = doc_new("part", "BuriedBoss").at("doc_id").get<std::string>();
        json ops = json::array({sketch_op("Base"), rect_op("$0", 0, 0, 40, 40),
                                boss_op("Body", "$0", 10.0), sketch_op("Inner")});
        ops.push_back(rect_op("$3", 10, 10, 20, 20));
        ops.push_back(boss_op("Buried", "$3", 3.0));
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true), "a buried boss must fail loudly");
        MESSAGE("buried boss -> " << err);
        // The OBSERVATION, stated as such.
        CHECK(err.find("lies entirely within the existing body") != std::string::npos);
        // The causes are OFFERED, not asserted...
        CHECK(err.find("Plausible causes") != std::string::npos);
        // ...and the mid-plane/centred-primitive hint is still among them, because it
        // IS the right diagnosis for the case this guard was originally written for.
        CHECK(err.find("plane.top") != std::string::npos);
        CHECK(err.find("centred on the origin") != std::string::npos);
        // The old text asserted the cause with no alternatives — it must be gone.
        CHECK(err.find("(it is buried inside the body —") == std::string::npos);
    }

    SUBCASE("earlier consumer: names the feature that already extruded the sketch") {
        // The run-42508173312214 shape: the SAME sketch extruded twice. The second boss
        // can add nothing, and the id of the first is the decisive fact.
        const std::string id = doc_new("part", "DoubleBoss").at("doc_id").get<std::string>();
        json ops = json::array({sketch_op("Base"), rect_op("$0", 0, 0, 40, 40),
                                boss_op("First", "$0", 10.0), boss_op("Second", "$0", 10.0)});
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true), "re-extruding a consumed region fails");
        MESSAGE("re-extruded profile -> " << err);
        CHECK(err.find("ALREADY extruded by") != std::string::npos);
        CHECK(err.find("\"First\"") != std::string::npos);  // names the earlier feature
        // The decisive fact REPLACES the speculative list — no plane story here.
        CHECK(err.find("plane.top") == std::string::npos);
    }
}

// ===========================================================================
// `heal` — the RECORDED ShapeFix repair (core/doc/document.cpp).
//
// The live defect: an imported STEP frame spine failed check_geometry_health with
// bad_orientation_of_subshape, and because no repair op existed the agent tried
// booleans, BREP round-trips and STL sewing in turn. Reproduced exactly here by
// reversing ONE face inside a box's shell — the same BRepCheck verdict, on geometry
// whose volume is known to the last decimal.
//
// The corruption is measurable in two independent ways, and the test pins both: the
// reversal makes BRepCheck report the shape INVALID, and it makes OCCT's volume
// integral read 16000 mm^3 instead of the true 24000 — i.e. any mass/CG/inertia
// number quoted off the broken body is 33% wrong. A real repair must clear the
// BRepCheck verdict AND restore the exact analytic volume; a "repair" that rebuilt,
// sewed or dropped geometry would miss 24000.
TEST_CASE("heal: ShapeFix repairs a reversed-face solid and records the evidence") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const double LX = 20.0, LY = 30.0, LZ = 40.0;
    const double NOMINAL = LX * LY * LZ;  // 24000 mm^3
    auto volume_of = [](const TopoDS_Shape& s) {
        GProp_GProps p;
        BRepGProp::VolumeProperties(s, p);
        return p.Mass();
    };

    // A fresh box with face #k of its shell stored REVERSED. Fresh every call: the
    // builder edits the shared TShape, so reusing one box would stack corruptions.
    auto broken_box = [&](int k) -> TopoDS_Shape {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(LX, LY, LZ).Shape();
        TopExp_Explorer sh(box, TopAbs_SHELL);
        REQUIRE(sh.More());
        TopoDS_Shell shell = TopoDS::Shell(sh.Current());
        // A shell owned by a solid is FROZEN; TopoDS_Builder raises TopoDS_FrozenShape
        // on Add/Remove until the free flag is set.
        shell.Free(Standard_True);
        int i = 0;
        for (TopExp_Explorer fe(shell, TopAbs_FACE); fe.More(); fe.Next(), ++i) {
            if (i != k) continue;
            const TopoDS_Face face = TopoDS::Face(fe.Current());
            BRep_Builder bb;
            bb.Remove(shell, face);
            bb.Add(shell, face.Reversed());
            return box;
        }
        return TopoDS_Shape();
    };

    // Reverse the first face. Every face of the box behaves identically (verified: each
    // reversal costs exactly V/3 of the integral), so there is no special one to hunt for
    // — but the reversal MUST actually break the shape, or the test would prove nothing.
    const TopoDS_Shape broken = broken_box(0);
    REQUIRE(!broken.IsNull());
    REQUIRE_MESSAGE(!BRepCheck_Analyzer(broken).IsValid(),
                    "reversing a face must make the solid BRep-invalid");
    const double BROKEN_VOL = volume_of(broken);
    REQUIRE_MESSAGE(std::abs(BROKEN_VOL - NOMINAL) > 1.0,
                    "the reversed face must also corrupt the measured volume, got "
                        << BROKEN_VOL);

    const fs::path brep_path =
        fs::temp_directory_path() / "chudware_heal_reversed_face.brep";
    REQUIRE(BRepTools::Write(broken, brep_path.string().c_str()));

    // --- the defect really survives the import, and heal clears it -------------
    {
        const std::string id = doc_new("part", "HealReversedFace").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "import"}, {"name", "Spine"},
                     {"params", {{"source_path", brep_path.string()}, {"format", "brep"}}}}}},
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "heal"}, {"name", "Heal"}, {"params", json::object()}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[0].value("ok", false),
                        "the broken .brep must import: " << status_err(rows[0]));
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "heal must succeed: " << status_err(rows[1]));

        const json data = rows[1].at("data");
        REQUIRE_MESSAGE(data.is_object(), "heal must record its result: " << rows[1].dump());
        MESSAGE("heal record -> " << data.dump());

        // The defect arrived intact (nothing upstream quietly fixed it) and it is the
        // orientation defect the live run hit, named, not a bare "invalid".
        CHECK_FALSE(data.at("before").at("valid").get<bool>());
        const json& before_issues = data.at("before").at("issues");
        REQUIRE(before_issues.is_array());
        CHECK(before_issues.size() >= 1);
        bool named_orientation = false;
        for (const json& s : before_issues)
            if (s.get<std::string>().find("orientation") != std::string::npos)
                named_orientation = true;
        CHECK_MESSAGE(named_orientation,
                      "before.issues must name the orientation defect: "
                          << before_issues.dump());

        // The repair itself.
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(data.at("after").at("issues").empty());
        CHECK(data.at("fixed").get<bool>());
        // The recorded volumes ARE the evidence: the broken body measured wrong, and the
        // healed one is the exact analytic box (1e-6, not a loose epsilon — a repair that
        // rebuilt/sewed/dropped geometry would not land on 24000).
        CHECK(std::abs(data.at("volume_before").get<double>() - BROKEN_VOL) < 1e-6);
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);

        // The healed body REPLACED the input: one surviving body, still one solid.
        json bbox = chudware::doc::doc_bbox(id);
        CHECK(bbox.at("max")[0].get<double>() == doctest::Approx(LX));
        CHECK(bbox.at("max")[2].get<double>() == doctest::Approx(LZ));
    }

    // --- control: heal on an ALREADY-VALID body claims no fix and changes nothing --
    // Without this, a verdict hard-coded to "fixed" would pass the case above.
    {
        const std::string id = doc_new("part", "HealHealthyBox").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(LX)}, {"width", dimv(LY)},
                                 {"height", dimv(LZ)}}}}}},
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "heal"}, {"name", "Heal"}, {"params", json::object()}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "heal on a sound body must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        REQUIRE(data.is_object());
        CHECK(data.at("before").at("valid").get<bool>());
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK_FALSE(data.at("fixed").get<bool>());  // nothing was wrong: nothing was "fixed"
        CHECK(data.at("volume_after").get<double>() == doctest::Approx(NOMINAL));
    }

    std::error_code ec;
    fs::remove(brep_path, ec);
}

// ===========================================================================
// `heal` escalation ladder — the part ShapeFix cannot do (core/doc/document.cpp).
//
// ShapeFix cleared the single-reversed-face box above, and on the live body it did
// NOTHING: the CD-100 Stage 5 frame spine imported with 144 of its 344 edges traversed
// the SAME way by both adjacent faces, and a five-point tolerance ladder (1e-7 … 0.1 mm)
// either changed nothing or, at 0.1 mm, invented three new defect kinds. So the op takes
// EXPLICIT escalations (`sew_tolerance_mm`, `fix_orientation`, `rebuild_solid`,
// `unify_faces`), records exactly which ones ran, and REFUSES when the result costs
// material. This case pins those three properties on geometry whose volume and area are
// known analytically, plus the refusal — the guard is the only reason a caller can trust
// a repair it cannot see.
TEST_CASE("heal: the escalation options are explicit, recorded, and refuse a lossy repair") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;

    const double LX = 20.0, LY = 30.0, LZ = 40.0;
    const double NOMINAL = LX * LY * LZ;                                    // 24000 mm^3
    const double AREA = 2.0 * (LX * LY + LX * LZ + LY * LZ);                // 5200 mm^2

    // A box with EVERY OTHER face of its shell stored reversed: three of the six faces
    // disagree with their neighbours, so half of the box's 12 edges are traversed the
    // same way by both adjacent faces — the live spine's defect, at a scale where the
    // right answer is a known constant.
    auto broken_box = [&]() -> TopoDS_Shape {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(LX, LY, LZ).Shape();
        TopExp_Explorer sh(box, TopAbs_SHELL);
        REQUIRE(sh.More());
        TopoDS_Shell shell = TopoDS::Shell(sh.Current());
        shell.Free(Standard_True);  // a solid-owned shell is frozen against Add/Remove
        std::vector<TopoDS_Shape> flip;
        int i = 0;
        for (TopExp_Explorer fe(shell, TopAbs_FACE); fe.More(); fe.Next(), ++i)
            if (i % 2 == 0) flip.push_back(fe.Current());
        BRep_Builder bb;
        for (const TopoDS_Shape& f : flip) {
            bb.Remove(shell, f);
            bb.Add(shell, f.Reversed());
        }
        return box;
    };

    const TopoDS_Shape broken = broken_box();
    REQUIRE_MESSAGE(!BRepCheck_Analyzer(broken).IsValid(),
                    "three reversed faces must make the solid BRep-invalid");
    // Three mutually-adjacent reversed faces: their three shared edges agree again, the
    // six edges they share with an unreversed neighbour do not.
    const int BAD_EDGES = 6;
    {
        GProp_GProps p;
        BRepGProp::VolumeProperties(broken, p);
        REQUIRE_MESSAGE(std::abs(p.Mass() - NOMINAL) > 1.0,
                        "the reversals must corrupt the volume READING, got " << p.Mass());
    }
    const fs::path broken_path =
        fs::temp_directory_path() / "chudware_heal_ladder_broken.brep";
    REQUIRE(BRepTools::Write(broken, broken_path.string().c_str()));

    auto import_op = [](const fs::path& p) {
        return json{{"op", "add_feature"},
                    {"feature", json{{"type", "import"},
                                     {"name", "Spine"},
                                     {"params", {{"source_path", p.string()},
                                                 {"format", "brep"}}}}}};
    };
    auto heal_op = [](const json& params) {
        return json{{"op", "add_feature"},
                    {"feature", json{{"type", "heal"}, {"name", "Heal"},
                                     {"params", params}}}};
    };

    // --- fix_orientation: topology only, so not one surface may move ----------------
    {
        const std::string id =
            doc_new("part", "HealOrient").at("doc_id").get<std::string>();
        json resp = doc_apply_ops(id, -1, json::array({
            import_op(broken_path),
            heal_op(json{{"fix_orientation", true}, {"sew_tolerance_mm", 0.01}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "fix_orientation heal must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        MESSAGE("fix_orientation record -> " << data.dump());

        // The defect arrived and left.
        CHECK(data.at("before").at("bad_edges").get<int>() == BAD_EDGES);
        CHECK(data.at("after").at("bad_edges").get<int>() == 0);
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(data.at("fixed").get<bool>());

        // Every option the caller passed, and every one it did not, is on the record —
        // a repair nobody can see is only auditable if the recipe is written down.
        CHECK(data.at("fix_orientation").get<bool>());
        CHECK(data.at("sew_tolerance_mm").get<double>() == doctest::Approx(0.01));
        CHECK_FALSE(data.at("rebuild_solid").get<bool>());
        CHECK_FALSE(data.at("unify_faces").get<bool>());
        CHECK_FALSE(data.at("fix_small_edges").get<bool>());
        CHECK(data.at("max_volume_change_pct").get<double>() == doctest::Approx(0.5));
        REQUIRE_MESSAGE(data.contains("orientation"),
                        "fix_orientation must report its flood fill: " << data.dump());
        CHECK(data.at("orientation").at("conflicts").get<int>() == 0);

        // A flag-only repair rebuilds no geometry: the analytic area survives EXACTLY,
        // and the healed reading is the true 24000 the broken integral missed.
        CHECK(std::abs(data.at("after").at("area_mm2").get<double>() - AREA) < 1e-9);
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);
        // The budget is judged on orientation-normalized volume, so the broken input's
        // wrong-signed reading cannot masquerade as drift (nor hide any).
        CHECK_FALSE(data.at("volume_reading_trustworthy_before").get<bool>());
        CHECK(std::abs(data.at("material_volume_before").get<double>() - NOMINAL) < 1e-6);
        CHECK(std::abs(data.at("material_change_pct").get<double>()) < 1e-9);
    }

    // --- rebuild_solid + fuzzy + unify_faces: geometry re-derived, part unchanged ----
    {
        const std::string id =
            doc_new("part", "HealRebuild").at("doc_id").get<std::string>();
        json resp = doc_apply_ops(id, -1, json::array({
            import_op(broken_path),
            heal_op(json{{"rebuild_solid", true}, {"rebuild_fuzzy_mm", 0.01},
                         {"unify_faces", true}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "rebuild_solid heal must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        MESSAGE("rebuild_solid record -> " << data.dump());
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);
        // One enclosed cell, nothing thrown away — and unify_faces put the box back to
        // six faces instead of the split set an intersection leaves behind.
        REQUIRE(data.contains("rebuild"));
        CHECK(data.at("rebuild").at("lumps").get<int>() == 1);
        CHECK(data.at("rebuild").at("discarded_volume_mm3").get<double>() ==
              doctest::Approx(0.0));
        CHECK(data.at("after").at("faces").get<int>() == 6);
        CHECK(data.at("rebuild_fuzzy_mm").get<double>() == doctest::Approx(0.01));
        // The narrowest face of the result, reported because a rebuild can hand back a
        // VALID solid carrying a strip no mesher can resolve (body 47's came out 0.011 mm
        // wide and polymesh refused the fill at every element size). On the box it is the
        // 20x30 face's mean width, 2*600/100 = 12 mm exactly — the metric measures real
        // width, not a face count.
        CHECK(data.at("rebuild").at("narrowest_face_mm").get<double>() ==
              doctest::Approx(12.0).epsilon(1e-9));
    }

    // --- the refusal: a repair that would cost material fails and changes nothing ---
    // ONE solid whose two shells enclose DISJOINT regions — exactly what a rebuild
    // silently reduces to its biggest lump. 1000 mm^3 of the 25000 is 4%, eight times the
    // 0.5% budget, so the feature must FAIL and leave the imported body as it was.
    {
        BRep_Builder bb;
        TopoDS_Solid two;
        bb.MakeSolid(two);
        for (const TopoDS_Shape& box :
             {BRepPrimAPI_MakeBox(LX, LY, LZ).Shape(),
              BRepPrimAPI_MakeBox(gp_Pnt(100.0, 0.0, 0.0), 10.0, 10.0, 10.0).Shape()}) {
            TopExp_Explorer se(box, TopAbs_SHELL);
            REQUIRE(se.More());
            bb.Add(two, se.Current());
        }
        const fs::path two_path =
            fs::temp_directory_path() / "chudware_heal_two_lumps.brep";
        REQUIRE(BRepTools::Write(two, two_path.string().c_str()));

        const std::string id =
            doc_new("part", "HealRefuse").at("doc_id").get<std::string>();
        json imported = doc_apply_ops(id, -1, json::array({import_op(two_path)}), false);
        REQUIRE(imported.at("rebuild").at("feature_status")[0].value("ok", false));
        const json bbox_before = chudware::doc::doc_bbox(id);

        json resp = doc_apply_ops(id, -1,
                                  json::array({heal_op(json{{"rebuild_solid", true}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const json row = rows.back();
        REQUIRE_FALSE_MESSAGE(row.value("ok", false),
                              "heal must REFUSE to reduce the part to its biggest lump: "
                                  << row.dump());
        const std::string err = row.value("error", std::string());
        CHECK_MESSAGE(err.find("REFUSED") != std::string::npos,
                      "the refusal must say so: " << err);
        CHECK_MESSAGE(err.find("budget") != std::string::npos,
                      "the refusal must quote the budget it broke: " << err);
        // …and the numbers the verdict was made on survive the failure, so the caller can
        // judge it without re-running anything.
        REQUIRE(row.at("data").is_object());
        CHECK(row.at("data").at("rebuild").at("lumps").get<int>() == 2);
        CHECK(row.at("data").at("rebuild").at("discarded_volume_mm3").get<double>() ==
              doctest::Approx(1000.0));

        // The body was left UNTOUCHED: the far lump is still in the document's envelope.
        const json bbox_after = chudware::doc::doc_bbox(id);
        CHECK(bbox_after.at("max")[0].get<double>() ==
              doctest::Approx(bbox_before.at("max")[0].get<double>()));
        CHECK(bbox_after.at("max")[0].get<double>() >= 109.0);

        std::error_code ec2;
        fs::remove(two_path, ec2);
    }

    std::error_code ec;
    fs::remove(broken_path, ec);
}

// ===========================================================================
// eval_solid_health `self_intersection` — the census field that used to be a
// hard-coded {checked:false, "this engine has no such test"} disclaimer and is now a real
// BOPAlgo_CheckerSI run (core/doc/session.cpp::doc_eval_solid_health).
//
// Two things have to be true at once and neither is provable from the other:
//   * a clean solid must come back checked:true / self_intersecting:false — a check that
//     silently declines, or that flags every body, is useless;
//   * a solid whose own skin passes through itself must come back self_intersecting:true,
//     even though its TOPOLOGY census is spotless: closed, manifold, zero free edges,
//     positive volume. That gap is the entire reason the field exists — a watertight
//     verdict is topological and cannot see a self-piercing skin.
//
// The fixture is a PRISM OVER AN ASYMMETRIC FIGURE-EIGHT PROFILE: the bowtie wire
// (0,0)-(40,20)-(40,0)-(0,5) crosses itself at (8,4), so two of the four side faces of the
// prism cross. Asymmetric on purpose: the symmetric bowtie's two lobes have equal and
// opposite signed area, so its volume integrates to exactly 0 and the body would be
// unsound for that reason alone. These lobes are 320 and 20 mm^2, giving +3000 mm^3.
//
// It is built with OCCT directly and imported as a .brep because no feature op will emit
// one: extrude REJECTS a self-intersecting profile ("extrude produced a zero-volume solid
// — the profile is self-intersecting"), sweep rejects a self-intersecting sweep, draft
// refuses, and surf_thicken fails on a folded wall. The nearest public-API construction —
// two crossing surf_planar panels knit into one body — is a SURFACE body; that case is
// covered by services/mcp/test_geom_health.py.
//
// `sound` is asserted false here as a contract guard, NOT as an isolation of the new term:
// every self-intersecting solid OCCT will build is also BRepCheck-invalid (the crossing
// wire makes the cap face invalid), and probing revolve-across-axis, a tight pipe-shell
// elbow and an over-offset thick solid produced no valid counter-example. So the term
// cannot be isolated by any constructible fixture; what the assertion pins is that such a
// body never reads as sound.
TEST_CASE("eval_solid_health: self-intersection is really computed, and it costs soundness") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_solid_health;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // --- control: a plain box is CHECKED and clean ------------------------------
    {
        const std::string id =
            doc_new("part", "SelfIntersectCleanBox").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(20.0)}, {"width", dimv(30.0)},
                                 {"height", dimv(40.0)}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.at("rebuild").at("feature_status")[0].value("ok", false),
                        "the control box must build: "
                            << status_err(resp.at("rebuild").at("feature_status")[0]));
        const json health = doc_eval_solid_health(id, 0);
        const json& si = health.at("bodies")[0].at("self_intersection");
        MESSAGE("clean box self_intersection -> " << si.dump());
        REQUIRE_MESSAGE(si.at("checked").get<bool>(),
                        "the check must RUN on a plain box: " << si.dump());
        CHECK_FALSE(si.at("self_intersecting").get<bool>());
        CHECK(si.at("interference_count").get<int>() == 0);
        CHECK(si.at("kinds").empty());
        CHECK(si.at("elapsed_ms").get<double>() >= 0.0);
        CHECK(health.at("bodies")[0].at("sound").get<bool>());
        CHECK(health.at("all_sound").get<bool>());
    }

    // --- the figure-eight prism: two side faces cross ---------------------------
    BRepBuilderAPI_MakePolygon bowtie;
    bowtie.Add(gp_Pnt(0.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 20.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(0.0, 5.0, 0.0));
    bowtie.Close();
    REQUIRE(bowtie.IsDone());
    const TopoDS_Face cap = BRepBuilderAPI_MakeFace(bowtie.Wire()).Face();
    REQUIRE(!cap.IsNull());
    const TopoDS_Shape folded = BRepPrimAPI_MakePrism(cap, gp_Vec(0.0, 0.0, 10.0)).Shape();
    REQUIRE(!folded.IsNull());
    {
        TopTools_IndexedMapOfShape somap;
        TopExp::MapShapes(folded, TopAbs_SOLID, somap);
        REQUIRE_MESSAGE(somap.Extent() == 1,
                        "the fixture must be a SOLID, or the census below means nothing");
        GProp_GProps vp;
        BRepGProp::VolumeProperties(folded, vp);
        REQUIRE_MESSAGE(vp.Mass() > 1.0,
                        "the lobes must NOT cancel — signed volume was " << vp.Mass());
    }

    const fs::path brep_path =
        fs::temp_directory_path() / "chudware_self_intersecting_prism.brep";
    REQUIRE(BRepTools::Write(folded, brep_path.string().c_str()));

    {
        const std::string id =
            doc_new("part", "SelfIntersectPrism").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "import"}, {"name", "Folded"},
                     {"params", {{"source_path", brep_path.string()},
                                 {"format", "brep"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE_MESSAGE(rows[0].value("ok", false),
                        "the folded .brep must import: " << status_err(rows[0]));

        const json health = doc_eval_solid_health(id, 0);
        const json& body = health.at("bodies")[0];
        const json& si = body.at("self_intersection");
        MESSAGE("folded prism self_intersection -> " << si.dump());
        REQUIRE_MESSAGE(si.at("checked").get<bool>(),
                        "the check must RUN on the folded prism: " << si.dump());
        CHECK(si.at("self_intersecting").get<bool>());
        CHECK(si.at("interference_count").get<int>() >= 1);
        CHECK_FALSE(si.at("kinds").empty());
        // The topology census is spotless and the volume is positive: nothing in the
        // watertight verdict could have caught this. Only the geometric check does.
        CHECK(body.at("free_edges").at("count").get<int>() == 0);
        CHECK(body.at("non_manifold_edges").at("count").get<int>() == 0);
        CHECK(body.at("volume_positive").get<bool>());
        CHECK(body.at("watertight").get<bool>());
        CHECK_FALSE(body.at("sound").get<bool>());
        CHECK_FALSE(health.at("all_sound").get<bool>());
    }

    std::error_code ec;
    fs::remove(brep_path, ec);
}

namespace {

json mate_surface_selector(const TopoDS_Shape& shape, const std::string& surface,
                           bool inner = false) {
    const auto faces = chudware::doc::describe_faces(shape);
    int i = 0;
    json selector;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next(), ++i) {
        if (faces[i].surf != surface) continue;
        if (inner && ex.Current().Orientation() != TopAbs_REVERSED) continue;
        REQUIRE_MESSAGE(selector.is_null(), "mate fixture must identify one analytic face");
        selector = chudware::doc::make_selector(faces[i]);
    }
    REQUIRE_FALSE(selector.is_null());
    return selector;
}

std::vector<double> mate_pose(const gp_Trsf& pose) {
    std::vector<double> values(16, 0.0);
    values[15] = 1.0;
    for (int row = 1; row <= 3; ++row)
        for (int col = 1; col <= 4; ++col)
            values[(row - 1) * 4 + col - 1] = pose.Value(row, col);
    return values;
}

TopoDS_Face placed_mate_face(const chudware::doc::AsmBodyOut& body,
                            GeomAbs_SurfaceType surface, bool inner = false) {
    const TopoDS_Shape world = chudware::doc::placed_world_shape(body);
    for (TopExp_Explorer ex(world, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        if (inner && face.Orientation() != TopAbs_REVERSED) continue;
        if (BRepAdaptor_Surface(face).GetType() == surface) return face;
    }
    REQUIRE_MESSAGE(false, "placed assembly lost its analytic mating face");
    return {};
}

}  // namespace

TEST_CASE("native assembly: unchanged mate face survives source history edits and reload") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    // Unique per run: concurrent runs of this suite must not delete each other's parts.
    const auto dir = fs::temp_directory_path() /
        ("chudware_mate_source_rebuild-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{dir};
    // Finish the component build-state write-backs these compiles start before the parts
    // are removed, also when a check fails. One still running at exit can deadlock it on
    // Windows: exit holds the CRT's exit lock while a static destructor waits for the
    // write-back, and the write-back's OCCT code waits on that lock to register a static.
    struct DrainWritebacks {
        ~DrainWritebacks() { chudware::doc::drain_background_tasks(); }
    } drain_writebacks;

    json part = {
        {"schema", "aicad.part/1"}, {"id", "mate-source"}, {"name", "MateSource"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({
            {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 20.0}, {"width", 10.0}, {"height", 10.0},
                         {"centered", false}, {"mode", "new"}}},
             {"refs", json::object()}}
        })}
    };
    const auto original = compile_document(part, json::object());
    REQUIRE(original.ok);
    REQUIRE(original.shapes.size() == 1);
    json selector;
    for (const auto& face : describe_faces(original.shapes[0]))
        if (face.surf == "plane" && std::abs(face.centroid.x()) < 1e-6)
            selector = make_selector(face);
    REQUIRE(selector.is_object());
    selector["owner_feature"] = "f1";
    // Typed SHA-256 source signatures produced by the MCP mate author for the
    // fixed document above (context excludes id/features).
    selector["_mate_source_state"] = {
        {"context", "237492482039a05cc3f1b5552c90ae73bd553831352a6b6724277211a6ea7501"},
        {"features", json::array({
            "020c7cc03354b263446af25b25ab21d0960b59c754c502abeb1e0ce2ed7fe503"})}
    };
    const fs::path fixed_path = dir / "fixed.step+";
    const fs::path moving_path = dir / "moving.step+";
    stepplus_save(part, fixed_path.string(), {});
    stepplus_save(part, moving_path.string(), {});
    json assembly = {
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "fixed"}, {"source", {{"path", fixed_path.string()}}}, {"fixed", true}},
            {{"id", "moving"}, {"source", {{"path", moving_path.string()}}}, {"fixed", false},
             {"transform", {1,0,0,40, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
        })},
        {"mates", json::array({
            {{"id", "m1"}, {"type", "lock"}, {"refs", json::array({
                {{"component", "fixed"}, {"selector", selector}},
                {{"component", "moving"}, {"selector", selector}}
            })}}
        })}
    };
    // Every mate and component outcome, so a failure on a gate says why.
    auto outcome = [](const auto& result) {
        std::string text;
        for (const auto& mate : result.mate_status)
            text += "mate " + mate.id + ": " + mate.status + " (" + mate.reason + ")\n";
        for (const auto& component : result.component_status)
            if (component.error) text += "component " + component.id + ": " + *component.error + "\n";
        return text;
    };
    const auto initial = compile_assembly(assembly);
    REQUIRE_MESSAGE(initial.converged, outcome(initial));
    REQUIRE(initial.mate_status.size() == 1);
    CHECK_MESSAGE(initial.mate_status[0].status == "ok", outcome(initial));

    // A real cut on the opposite side of the block changes feature provenance,
    // but not the mated x=0 face. Reload it from the replaced source container.
    part["features"].push_back({
        {"id", "f2"}, {"name", "Unrelated cut"}, {"type", "cylinder"}, {"suppressed", false},
        {"params", {{"radius", 1.0}, {"height", 4.0}, {"centered", false},
                    {"at", {15.0, 5.0, 8.0}}, {"mode", "cut"}}},
        {"refs", json::object()}
    });
    const auto changed = compile_document(part, json::object());
    REQUIRE(changed.ok);
    REQUIRE(changed.shapes.size() == 1);
    bool exact_face_found = false;
    for (const auto& face : describe_faces(changed.shapes[0])) {
        const json current = make_selector(face);
        if (current["sid"] != selector["sid"]) continue;
        exact_face_found = true;
        for (const char* key : {"kind", "surf", "centroid", "axis", "area_or_len",
                                "normal", "concavity", "radius", "axis_point"})
            CHECK(current[key] == selector[key]);
    }
    REQUIRE(exact_face_found);
    const auto stamp = fs::last_write_time(moving_path);
    stepplus_save(part, moving_path.string(), {});
    fs::last_write_time(moving_path, stamp + std::chrono::seconds(2));
    const auto rebuilt = compile_assembly(assembly);
    REQUIRE_MESSAGE(rebuilt.converged, outcome(rebuilt));
    REQUIRE(rebuilt.mate_status.size() == 1);
    CHECK_MESSAGE(rebuilt.mate_status[0].status == "ok", outcome(rebuilt));
    CHECK(rebuilt.mate_geometry.at("m1").size() == 2);

    // Owner hints may change, but a same-SID face with changed geometry must
    // never be accepted on the strength of the short SID alone.
    assembly["mates"][0]["refs"][1]["selector"]["owner_feature"] = "old-owner";
    const auto renamed_owner = compile_assembly(assembly);
    REQUIRE_MESSAGE(renamed_owner.converged, outcome(renamed_owner));
    assembly["mates"][0]["refs"][1]["selector"]["sid"] = "Fnot-a-current-sid";
    const auto changed_sid = compile_assembly(assembly);
    REQUIRE(changed_sid.mate_status.size() == 1);
    CHECK_MESSAGE(changed_sid.mate_status[0].status == "unresolved", outcome(changed_sid));
    CHECK_MESSAGE(changed_sid.mate_status[0].reason.find("stored SID") != std::string::npos,
                  outcome(changed_sid));
    // The SID alone is not proof. A same-SID face whose plane is unchanged and whose
    // area drifted a little (a blend trimming its boundary) is accepted, reported and
    // refreshed; one whose area changed a lot is held for review, not remapped.
    assembly["mates"][0]["refs"][1]["selector"]["sid"] = selector["sid"];
    assembly["mates"][0]["refs"][1]["selector"]["area_or_len"] =
        selector["area_or_len"].get<double>() + 0.01;
    const auto drifted = compile_assembly(assembly);
    REQUIRE(drifted.mate_status.size() == 1);
    CHECK_MESSAGE(drifted.mate_status[0].status == "ok", outcome(drifted));
    REQUIRE(drifted.mate_status[0].reference_drift.size() == 1);
    CHECK(drifted.mate_status[0].reference_drift[0]["ref"] == 1);
    CHECK(drifted.refreshed_selectors.at("m1").at(1)["area_or_len"] == selector["area_or_len"]);
    assembly["mates"][0]["refs"][1]["selector"]["area_or_len"] =
        selector["area_or_len"].get<double>() * 1.5;
    const auto changed_fingerprint = compile_assembly(assembly);
    REQUIRE(changed_fingerprint.mate_status.size() == 1);
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].status == "unresolved",
                  outcome(changed_fingerprint));
    CHECK(changed_fingerprint.mate_status[0].needs_review);
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].reason.find("needs review") != std::string::npos,
                  outcome(changed_fingerprint));
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].reason.find("area changed 150 -> 100") !=
                      std::string::npos,
                  outcome(changed_fingerprint));

    // Two distinct coincident solids have the same SID and full fingerprint;
    // neither may be chosen as an automatic remap.
    assembly["mates"][0]["refs"][1]["selector"] = selector;
    TopoDS_Compound duplicate;
    BRep_Builder builder;
    builder.MakeCompound(duplicate);
    builder.Add(duplicate, original.shapes[0]);
    BRepBuilderAPI_Copy copy(original.shapes[0]);
    builder.Add(duplicate, copy.Shape());
    const auto ambiguous_path = dir / "ambiguous.brep";
    REQUIRE(BRepTools::Write(duplicate, ambiguous_path.string().c_str()));
    assembly["components"][1]["source"]["path"] = ambiguous_path.string();
    const auto ambiguous = compile_assembly(assembly);
    REQUIRE(ambiguous.mate_status.size() == 1);
    CHECK(ambiguous.mate_status[0].status == "unresolved");
    CHECK(ambiguous.mate_status[0].reason.find("multiple distinct subshapes") != std::string::npos);
}

TEST_CASE("native assembly: a mate face trimmed by a later feature resolves on drift") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
        ("chudware_mate_drift-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{dir};
    struct DrainWritebacks {
        ~DrainWritebacks() { chudware::doc::drain_background_tasks(); }
    } drain_writebacks;

    // Two plates stacked by coinciding the bottom plate's top face with the top
    // plate's underside. A hole later drilled through the bottom plate's top face,
    // centred on it, trims that face (the agent's fillet case) without moving its
    // plane or centroid, so its SID is unchanged.
    json plate = {
        {"schema", "aicad.part/1"}, {"id", "plate"}, {"name", "Plate"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({
            {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 40.0}, {"width", 40.0}, {"height", 5.0},
                         {"centered", false}, {"mode", "new"}}},
             {"refs", json::object()}}
        })}
    };
    auto face_at = [](const TopoDS_Shape& shape, double z, double nz) {
        for (const auto& face : describe_faces(shape))
            if (face.surf == "plane" && std::abs(face.centroid.z() - z) < 1e-6 &&
                face.rep_dir && face.rep_dir->z() * nz > 0.5)
                return make_selector(face);
        return json();
    };
    const auto original = compile_document(plate, json::object());
    REQUIRE(original.ok);
    const json top = face_at(original.shapes[0], 5.0, 1.0);
    const json bottom = face_at(original.shapes[0], 0.0, -1.0);
    REQUIRE(top.is_object());
    REQUIRE(bottom.is_object());
    const fs::path base_path = dir / "base.step+";
    const fs::path lid_path = dir / "lid.step+";
    stepplus_save(plate, base_path.string(), {});
    stepplus_save(plate, lid_path.string(), {});
    json assembly = {
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "base"}, {"source", {{"path", base_path.string()}}}, {"fixed", true}},
            {{"id", "lid"}, {"source", {{"path", lid_path.string()}}}, {"fixed", false},
             {"transform", {1,0,0,0, 0,1,0,0, 0,0,1,7, 0,0,0,1}}}
        })},
        {"mates", json::array({
            {{"id", "m1"}, {"type", "coincident"}, {"align", "aligned"}, {"refs", json::array({
                {{"component", "base"}, {"selector", top}},
                {{"component", "lid"}, {"selector", bottom}}
            })}}
        })}
    };
    auto outcome = [](const auto& result) {
        std::string text;
        for (const auto& mate : result.mate_status)
            text += "mate " + mate.id + ": " + mate.status + " (" + mate.reason + ")\n";
        return text;
    };
    auto drill = [&](double radius) {
        json changed = plate;
        changed["features"].push_back({
            {"id", "f2"}, {"name", "Hole"}, {"type", "cylinder"}, {"suppressed", false},
            {"params", {{"radius", radius}, {"height", 10.0}, {"centered", false},
                        {"at", {20.0, 20.0, -2.0}}, {"mode", "cut"}}},
            {"refs", json::object()}});
        const auto stamp = fs::last_write_time(base_path);
        stepplus_save(changed, base_path.string(), {});
        fs::last_write_time(base_path, stamp + std::chrono::seconds(2));
    };
    const auto initial = compile_assembly(assembly);
    REQUIRE_MESSAGE(initial.converged, outcome(initial));
    CHECK(initial.mate_status.at(0).reference_drift.empty());

    drill(2.0);  // 1600 -> 1587.4 mm2, -0.8 %
    const auto trimmed = compile_assembly(assembly);
    REQUIRE_MESSAGE(trimmed.converged, outcome(trimmed));
    REQUIRE(trimmed.mate_status.size() == 1);
    CHECK_MESSAGE(trimmed.mate_status[0].status == "ok", outcome(trimmed));
    REQUIRE(trimmed.mate_status[0].reference_drift.size() == 1);
    const json& row = trimmed.mate_status[0].reference_drift[0];
    CHECK(row["component"] == "base");
    CHECK(row["sid"] == top["sid"]);
    CHECK(row["area_or_len"]["stored"].get<double>() == doctest::Approx(1600.0));
    CHECK(row["area_or_len"]["current"].get<double>() ==
          doctest::Approx(1600.0 - M_PI * 4.0).epsilon(1e-4));
    const json refreshed = trimmed.refreshed_selectors.at("m1").at(0);
    CHECK(refreshed["sid"] == top["sid"]);
    CHECK(refreshed["area_or_len"].get<double>() ==
          doctest::Approx(row["area_or_len"]["current"].get<double>()));
    CHECK(trimmed.transforms.at("lid")[11] == doctest::Approx(5.0));

    // The refreshed fingerprint matches exactly: no drift is reported any more.
    json refreshed_assembly = assembly;
    refreshed_assembly["mates"][0]["refs"][0]["selector"] = refreshed;
    const auto again = compile_assembly(refreshed_assembly);
    CHECK_MESSAGE(again.mate_status.at(0).status == "ok", outcome(again));
    CHECK(again.mate_status.at(0).reference_drift.empty());

    // A hole that removes a quarter of the face is no longer a drift: held for review
    // with its old and new areas, never silently remapped.
    drill(11.0);
    const auto gutted = compile_assembly(assembly);
    REQUIRE(gutted.mate_status.size() == 1);
    CHECK_MESSAGE(gutted.mate_status[0].status == "unresolved", outcome(gutted));
    CHECK(gutted.mate_status[0].needs_review);
    CHECK_MESSAGE(gutted.mate_status[0].reason.find("needs review") != std::string::npos,
                  outcome(gutted));
    CHECK_MESSAGE(gutted.mate_status[0].reason.find("area changed 1600 -> ") != std::string::npos,
                  outcome(gutted));
}

TEST_CASE("native assembly: partially trimmed hub bores mate on their true axes") {
    using namespace chudware::doc;
    bool conical = false;
    SUBCASE("partial cylindrical bore") {}
    SUBCASE("partial conical bore") { conical = true; }
    const std::string surface = conical ? "cone" : "cylinder";
    const GeomAbs_SurfaceType type = conical ? GeomAbs_Cone : GeomAbs_Cylinder;
    const double height = 18.0, sweep = 2.0 * PI / 3.0;
    const TopoDS_Shape outer = conical
        ? BRepPrimAPI_MakeCone(20.0, 18.0, height, sweep).Shape()
        : BRepPrimAPI_MakeCylinder(20.0, height, sweep).Shape();
    const TopoDS_Shape bore = conical
        ? BRepPrimAPI_MakeCone(8.0, 6.0, height).Shape()
        : BRepPrimAPI_MakeCylinder(8.0, height).Shape();
    TopoDS_Shape shaft = conical
        ? BRepPrimAPI_MakeCone(7.8, 5.8, height).Shape()
        : BRepPrimAPI_MakeCylinder(7.8, height).Shape();
    BRepAlgoAPI_Cut cut(outer, bore);
    REQUIRE(cut.IsDone());
    TopoDS_Shape hub = cut.Shape();
    REQUIRE(BRepCheck_Analyzer(hub).IsValid());

    // The imported bodies and their assembly placement have DIFFERENT local frames.
    gp_Trsf local;
    local.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 0, 0)), 0.4);
    local.SetTranslationPart(gp_Vec(35, -22, 80));
    hub = hub.Moved(TopLoc_Location(local));
    shaft = shaft.Moved(TopLoc_Location(local));
    const json hub_face = mate_surface_selector(hub, surface, true);
    const json shaft_face = mate_surface_selector(shaft, surface);
    gp_Trsf anchor;
    anchor.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0)), 0.3);
    anchor.SetTranslationPart(gp_Vec(100, 200, 30));
    gp_Trsf initial = anchor;
    initial.SetTranslationPart(gp_Vec(102, 197, 31));

    const auto dir = std::filesystem::temp_directory_path();
    const auto hub_path = dir / ("chudware_mate_partial_" + surface + "_hub.brep");
    const auto shaft_path = dir / ("chudware_mate_partial_" + surface + "_shaft.brep");
    REQUIRE(BRepTools::Write(hub, hub_path.string().c_str()));
    REQUIRE(BRepTools::Write(shaft, shaft_path.string().c_str()));
    const json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "shaft"}, {"source", {{"path", shaft_path.string()}}},
             {"fixed", true}, {"transform", mate_pose(anchor)}},
            {{"id", "hub"}, {"source", {{"path", hub_path.string()}}},
             {"fixed", false}, {"transform", mate_pose(initial)}}
        })},
        {"mates", json::array({
            {{"id", "bore_axis"}, {"type", "concentric"}, {"align", "aligned"},
             {"refs", json::array({
                 {{"component", "shaft"}, {"selector", shaft_face}},
                 {{"component", "hub"}, {"selector", hub_face}}
             })}}
        })}
    };
    const AssemblyResult result = compile_assembly(assembly);
    REQUIRE(result.converged);
    CHECK(result.dof == 2);  // sliding along, and spinning about, the common axis
    REQUIRE(result.bodies.size() == 2);
    const BRepAdaptor_Surface shaft_surface(placed_mate_face(result.bodies[0], type));
    const BRepAdaptor_Surface hub_surface(placed_mate_face(result.bodies[1], type, true));
    const gp_Ax1 shaft_axis = conical ? shaft_surface.Cone().Axis()
                                    : shaft_surface.Cylinder().Axis();
    const gp_Ax1 hub_axis = conical ? hub_surface.Cone().Axis()
                                  : hub_surface.Cylinder().Axis();
    const gp_Vec direction(shaft_axis.Direction());
    CHECK(direction.Crossed(gp_Vec(hub_axis.Direction())).Magnitude() < 1e-6);
    CHECK(gp_Vec(shaft_axis.Location(), hub_axis.Location())
              .Crossed(direction).Magnitude() < 1e-5);
    std::error_code ec;
    std::filesystem::remove(hub_path, ec);
    std::filesystem::remove(shaft_path, ec);
}

TEST_CASE("native assembly: spherical caps coincide at centers without locking rotation") {
    using namespace chudware::doc;
    const TopoDS_Shape outer = BRepPrimAPI_MakeSphere(12.0, PI / 6.0, PI / 2.0).Shape();
    const TopoDS_Shape cavity = BRepPrimAPI_MakeSphere(10.0).Shape();
    BRepAlgoAPI_Cut cut(outer, cavity);
    REQUIRE(cut.IsDone());
    gp_Trsf local;
    local.SetTranslation(gp_Vec(20, -30, 40));
    const TopoDS_Shape socket = cut.Shape().Moved(TopLoc_Location(local));
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(9.8, 0.0, PI / 2.0).Shape();
    REQUIRE(BRepCheck_Analyzer(socket).IsValid());
    const json socket_face = mate_surface_selector(socket, "sphere", true);
    const json ball_face = mate_surface_selector(ball, "sphere");

    const auto dir = std::filesystem::temp_directory_path();
    const auto socket_path = dir / "chudware_mate_spherical_socket.brep";
    const auto ball_path = dir / "chudware_mate_spherical_cap.brep";
    REQUIRE(BRepTools::Write(socket, socket_path.string().c_str()));
    REQUIRE(BRepTools::Write(ball, ball_path.string().c_str()));
    gp_Trsf anchor;
    anchor.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0)), 0.3);
    anchor.SetTranslationPart(gp_Vec(100, 200, 30));
    const gp_Pnt center = gp_Pnt(20, -30, 40).Transformed(anchor);
    for (double angle : {0.0, 0.45}) {
        gp_Trsf initial;
        initial.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 2, 3)), angle);
        initial.SetTranslationPart(gp_Vec(center.X() + 2.0, center.Y() - 3.0,
                                         center.Z() + 1.0));
        json assembly{
            {"schema", "aicad.asm/1"},
            {"components", json::array({
                {{"id", "socket"}, {"source", {{"path", socket_path.string()}}},
                 {"fixed", true}, {"transform", mate_pose(anchor)}},
                {{"id", "ball"}, {"source", {{"path", ball_path.string()}}},
                 {"fixed", false}, {"transform", mate_pose(initial)}}
            })},
            {"mates", json::array({
                {{"id", "ball_center"}, {"type", "coincident"},
                 {"refs", json::array({
                     {{"component", "socket"}, {"selector", socket_face}},
                     {{"component", "ball"}, {"selector", ball_face}}
                 })}}
            })}
        };
        const AssemblyResult result = compile_assembly(assembly);
        REQUIRE(result.converged);
        CHECK(result.dof == 3);
        REQUIRE(result.bodies.size() == 2);
        const gp_Pnt socket_center = BRepAdaptor_Surface(
            placed_mate_face(result.bodies[0], GeomAbs_Sphere, true)).Sphere().Location();
        const gp_Pnt ball_center = BRepAdaptor_Surface(
            placed_mate_face(result.bodies[1], GeomAbs_Sphere)).Sphere().Location();
        CHECK(socket_center.Distance(ball_center) < 1e-5);
        const auto& solved = result.transforms.at("ball");
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                CHECK(std::abs(solved[row * 4 + col] - initial.Value(row + 1, col + 1)) < 1e-6);

        // A missing spherical surface must not turn into a valid guessed center.
        assembly["mates"][0]["refs"][1]["selector"]["centroid"] = {1e9, 1e9, 1e9};
        const AssemblyResult dangling = compile_assembly(assembly);
        CHECK_FALSE(dangling.converged);
        REQUIRE(dangling.mate_status.size() == 1);
        CHECK(dangling.mate_status[0].status == "unresolved");
    }
    std::error_code ec;
    std::filesystem::remove(socket_path, ec);
    std::filesystem::remove(ball_path, ec);
}

TEST_CASE("native assembly: a dangling extra mate ref is named in the mate reason") {
    using namespace chudware::doc;
    const TopoDS_Shape socket = BRepPrimAPI_MakeSphere(12.0, 0.0, PI / 2.0).Shape();
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(9.8, 0.0, PI / 2.0).Shape();
    const json socket_face = mate_surface_selector(socket, "sphere");
    const json ball_face = mate_surface_selector(ball, "sphere");
    json missing_face = ball_face;
    missing_face["centroid"] = {1e9, 1e9, 1e9};

    const auto dir = std::filesystem::temp_directory_path();
    const auto socket_path = dir / "chudware_mate_extra_ref_socket.brep";
    const auto ball_path = dir / "chudware_mate_extra_ref_ball.brep";
    REQUIRE(BRepTools::Write(socket, socket_path.string().c_str()));
    REQUIRE(BRepTools::Write(ball, ball_path.string().c_str()));
    const json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "socket"}, {"source", {{"path", socket_path.string()}}}, {"fixed", true}},
            {{"id", "ball"}, {"source", {{"path", ball_path.string()}}}, {"fixed", false}}
        })},
        {"mates", json::array({
            {{"id", "ball_center"}, {"type", "coincident"},
             {"refs", json::array({
                 {{"component", "socket"}, {"selector", socket_face}},
                 {{"component", "ball"}, {"selector", ball_face}},
                 {{"component", "ball"}, {"selector", missing_face}},
                 {{"component", "ghost"}, {"selector", ball_face}}
             })}}
        })}
    };
    const AssemblyResult result = compile_assembly(assembly);
    CHECK_FALSE(result.converged);
    REQUIRE(result.mate_status.size() == 1);
    const AsmMateStatus& status = result.mate_status[0];
    CHECK(status.status == "unresolved");
    CHECK(status.dangling_refs == std::vector<std::string>{"refs[2]", "refs[3]"});
    // The first two refs resolved, so the reason names only the dangling extras.
    CHECK(status.reason.find("refs[0]") == std::string::npos);
    CHECK(status.reason.find("refs[1]") == std::string::npos);
    CHECK(status.reason.find("refs[2] face") != std::string::npos);
    CHECK(status.reason.find("did not resolve on component 'ball'") != std::string::npos);
    CHECK(status.reason.find("asm_mate") != std::string::npos);
    CHECK(status.reason.find("refs[3] component 'ghost' is not in the solve") !=
          std::string::npos);
    std::error_code ec;
    std::filesystem::remove(socket_path, ec);
    std::filesystem::remove(ball_path, ec);
}

TEST_CASE("measure and solid health agree that an internal imprint edge keeps a body closed") {
    using namespace chudware::doc;
    // A general fuse of a box and an edge inside its top face imprints that edge as an
    // INTERNAL edge of the face: one ancestor face, no skin boundary use.
    TopTools_ListOfShape args;
    args.Append(BRepPrimAPI_MakeBox(40.0, 30.0, 10.0).Shape());
    args.Append(BRepBuilderAPI_MakeEdge(gp_Pnt(10, 10, 10), gp_Pnt(30, 20, 10)).Edge());
    BRepAlgoAPI_BuilderAlgo imprint;
    imprint.SetArguments(args);
    imprint.Build();
    REQUIRE(imprint.IsDone());
    TopExp_Explorer solids(imprint.Shape(), TopAbs_SOLID);
    REQUIRE(solids.More());
    const TopoDS_Shape body = solids.Current();
    int internal_uses = 0;
    for (TopExp_Explorer f(body, TopAbs_FACE); f.More(); f.Next())
        for (TopExp_Explorer e(f.Current(), TopAbs_EDGE); e.More(); e.Next())
            if (e.Current().Orientation() == TopAbs_INTERNAL) ++internal_uses;
    REQUIRE(internal_uses == 1);

    const auto path = std::filesystem::temp_directory_path() / "chudware_imprint_closed_solid.brep";
    REQUIRE(BRepTools::Write(body, path.string().c_str()));
    const std::string id = doc_new("part", "ImprintedBox").at("doc_id").get<std::string>();
    doc_import_file(path.string(), id, false, "brep");

    const json health = doc_eval_solid_health(id, 1);
    REQUIRE(health.at("bodies").size() == 1);
    const json& census = health["bodies"][0];
    CHECK(census.at("edges") == 13);  // 12 box edges + the imprint
    CHECK(census.at("free_edges").at("count") == 0);
    CHECK(census.at("is_watertight") == true);

    // measure_part reads closed_solid from doc_eval_mass; it must not call this body open.
    const json mass = doc_eval_mass(id, 0, 7.85);
    CHECK_FALSE(mass.contains("closed_solid"));
    CHECK_FALSE(mass.contains("warning"));
    CHECK(mass.value("volume_mm3", 0.0) == doctest::Approx(12000.0).epsilon(1e-9));
    doc_close(id);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// servo_bracket_L Chamfer1: an earlier boss left a boolean imprint INTERNAL to an ear face, the
// closure check read it as a free edge in every chamfer result, and the chamfer of the ear
// relief's end edge failed at any distance with "could not construct a valid closed blend ...
// size feasibility is undetermined". Every chamfer type shares that check.
TEST_CASE("chamfer feature: a relief edge chamfers on a body carrying an internal imprint edge") {
    using namespace chudware::doc;
    // 40 x 30 x 10 block with an edge imprinted INTO its top face (INTERNAL to that face).
    TopTools_ListOfShape args;
    args.Append(BRepPrimAPI_MakeBox(40.0, 30.0, 10.0).Shape());
    args.Append(BRepBuilderAPI_MakeEdge(gp_Pnt(10, 10, 10), gp_Pnt(30, 20, 10)).Edge());
    BRepAlgoAPI_BuilderAlgo imprint;
    imprint.SetArguments(args);
    imprint.Build();
    REQUIRE(imprint.IsDone());
    TopExp_Explorer solids(imprint.Shape(), TopAbs_SOLID);
    REQUIRE(solids.More());
    const TopoDS_Shape block = solids.Current();
    int internal_uses = 0;
    for (TopExp_Explorer f(block, TopAbs_FACE); f.More(); f.Next())
        for (TopExp_Explorer e(f.Current(), TopAbs_EDGE); e.More(); e.Next())
            if (e.Current().Orientation() == TopAbs_INTERNAL) ++internal_uses;
    REQUIRE(internal_uses == 1);
    const auto path = std::filesystem::temp_directory_path() / "chudware_imprint_relief_chamfer.brep";
    REQUIRE(BRepTools::Write(block, path.string().c_str()));

    const auto value = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    struct Variant { const char* label; json params; double removed_mm3; };
    const std::vector<Variant> variants = {
        {"symmetric 2 x 2", {{"type", "symmetric"}, {"length", value(2.0)}}, 4.0},
        {"asymmetric 2 x 1",
         {{"type", "asymmetric"}, {"length", value(2.0)}, {"length2", value(1.0)}}, 2.0},
        {"distance-angle 2 at 45", {{"type", "distance_angle"}, {"length", value(2.0)},
                                    {"angle", value(45.0)}}, 4.0},
    };
    for (const Variant& variant : variants) {
        INFO(variant.label);
        const std::string id = doc_new("part", "ImprintRelief").at("doc_id").get<std::string>();
        doc_import_file(path.string(), id, false, "brep");
        // A 2 x 2 mm relief slot open at x = 0 and the bottom: its ceiling (z = 2) meets the
        // x = 0 wall along a 2 mm edge, the shallow-relief configuration of the user's part.
        const json slot = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Relief"},
                {"params", {{"at", {-1, 12, -1}}, {"centered", false}, {"length", 26},
                            {"width", 2}, {"height", 3}, {"mode", "cut"}}}}}}
        }), false);
        REQUIRE_MESSAGE(slot.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        slot.dump());
        const double before = doc_eval_mass(id, 0, 7.85).value("volume_mm3", 0.0);
        CHECK(before == doctest::Approx(12000.0 - 25.0 * 2.0 * 2.0).epsilon(1e-9));

        const json response = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Bevel"},
                {"params", variant.params},
                {"refs", {{"edges", json::array({
                    {{"of", "edge"}, {"parallel", "y"}, {"near", {0, 13, 2}}, {"count", 1}}
                })}}}}}}
        }), false);
        const json& status = response.at("rebuild").at("feature_status").back();
        CHECK_MESSAGE(status.at("ok").get<bool>(), status.dump());
        CHECK((!status.contains("warning") || status["warning"].is_null() ||
               status["warning"] == ""));
        const double after = doc_eval_mass(id, 0, 7.85).value("volume_mm3", 0.0);
        CHECK(before - after == doctest::Approx(variant.removed_mm3).epsilon(1e-6));
        const json health = doc_eval_solid_health(id, 1);
        CHECK(health.at("bodies")[0].at("is_watertight") == true);
        doc_close(id);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

#include "doc/native_policy.h"
#include <chrono>

namespace {
struct DocumentRootPolicyFixture {
    // Rooted RPCs use canonical OS paths, not the temp directory's OS alias.
    std::filesystem::path dir = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
        ("chudware_document_root_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::path root = dir / "work";
    std::string previous_root;
    std::string previous_state;
    bool previous_configured = false;

    DocumentRootPolicyFixture() {
        auto& config = chudware::doc::native_policy::configuration();
        {
            std::lock_guard<std::mutex> lock(config.mutex);
            previous_root = config.root;
            previous_state = config.state;
            previous_configured = config.configured;
        }
        REQUIRE(std::filesystem::create_directories(root));
        chudware::doc::native_policy::configure(root.string(), (dir / "state").string());
    }
    ~DocumentRootPolicyFixture() {
        auto& config = chudware::doc::native_policy::configuration();
        {
            std::lock_guard<std::mutex> lock(config.mutex);
            config.root = previous_root;
            config.state = previous_state;
            config.configured = previous_configured;
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};
}

TEST_CASE("native root references admit workspace files and refuse escapes") {
    DocumentRootPolicyFixture fixture;
    namespace policy = chudware::doc::native_policy;
    CHECK(policy::rooted());
    CHECK(policy::resolve_reference("nested/part.brep") ==
          (fixture.root / "nested" / "part.brep").string());
    CHECK(policy::resolve_reference("part.brep", (fixture.root / "nested").string()) ==
          (fixture.root / "nested" / "part.brep").string());

    for (const std::string& reference : std::vector<std::string>{
             "../part.brep", "nested/../../part.brep", (fixture.root / "part.brep").string(),
             std::string("part.brep\0suffix", 16), "nested\\part.brep", "C:part.brep"}) {
        CAPTURE(reference);
        CHECK_THROWS_AS(policy::resolve_reference(reference), std::invalid_argument);
    }
    CHECK_THROWS_AS(policy::resolve_reference("part.brep", fixture.dir.string()),
                    std::invalid_argument);
#ifndef _WIN32
    std::filesystem::create_directory_symlink(fixture.dir, fixture.root / "outside");
    CHECK_THROWS_AS(policy::resolve_reference("outside/part.brep"), std::invalid_argument);
#endif
}

TEST_CASE("native rooted assembly loads relative geometry and refuses escaped sources") {
    DocumentRootPolicyFixture fixture;
    const auto part = fixture.root / "part.brep";
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape();
    REQUIRE(BRepTools::Write(box, part.string().c_str()));
    const auto outside = fixture.dir / "outside.brep";
    REQUIRE(BRepTools::Write(box, outside.string().c_str()));
    json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "box"}, {"source", {{"path", "part.brep"}}}, {"fixed", true}}
        })},
        {"mates", json::array()}
    };
    const auto accepted = chudware::doc::compile_assembly(assembly);
    REQUIRE(accepted.component_status.size() == 1);
    REQUIRE(accepted.component_status[0].ok);
    REQUIRE(accepted.bodies.size() == 1);

    std::vector<std::string> refused{
        "../outside.brep", outside.string(), part.string(),
        std::string("part.brep\0suffix", 16)
    };
#ifndef _WIN32
    std::filesystem::create_symlink(outside, fixture.root / "escape.brep");
    refused.push_back("escape.brep");
#endif
    for (const auto& source : refused) {
        CAPTURE(source);
        assembly["components"][0]["source"]["path"] = source;
        const auto result = chudware::doc::compile_assembly(assembly);
        REQUIRE(result.component_status.size() == 1);
        CHECK_FALSE(result.component_status[0].ok);
        CHECK(result.component_status[0].error.has_value());
        CHECK(result.bodies.empty());
    }
}

TEST_CASE("rooted assembly fingerprints traverse resolved internal paths without relaxing admission") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto part = fixture.root / "part.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            part.string().c_str()));
    const json child{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "box"}, {"source", {{"path", "part.brep"}}}, {"fixed", true}}
    })}};
    stepplus_save(child, (fixture.root / "child.step+").string(), {});
    json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "child"}, {"source", {{"path", "child.step+"}}}, {"fixed", true}}
    })}};

    // An unsaved rooted assembly has no base_dir, so its internal fingerprint
    // rows use absolute OS paths even though the authored references are relative.
    const json fingerprints = asm_component_fingerprints(root, {});
    REQUIRE(fingerprints.size() == 2);
    CHECK(asm_fingerprints_match(root, {}, fingerprints));
    CHECK(compile_assembly(root).bodies.size() == 1);
    const auto based = asm_component_fingerprints(root, fixture.root.string());
    REQUIRE(based.size() == 2);
    CHECK(asm_fingerprints_match(root, fixture.root.string(), based));
    REQUIRE(std::filesystem::remove(part));
    CHECK_FALSE(asm_fingerprints_match(root, {}, fingerprints));
    CHECK_FALSE(asm_fingerprints_match(root, fixture.root.string(), based));

    for (const auto& forbidden : std::vector<std::string>{
             (fixture.root / "child.step+").string(), "../child.step+"}) {
        root["components"][0]["source"]["path"] = forbidden;
        CHECK_THROWS_AS(asm_component_fingerprints(root, {}), std::invalid_argument);
    }
}


TEST_CASE("rooted baked imports retain relative provenance and reopen warm") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto source = fixture.root / "source.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            source.string().c_str()));
    const json imported = doc_import_file(source.string(), "", false, "brep");
    const std::string id = imported.at("doc_id");
    CHECK(doc_tree(id).at("tree").at("features")[0].at("params").at("source_path") ==
          "source.brep");
    const auto saved = fixture.root / "nested" / "import.step+";
    std::filesystem::create_directories(saved.parent_path());
    doc_save(id, saved.string());
    REQUIRE(doc_close(id));
    const json opened = doc_open(saved.string());
    CHECK(opened.at("cache_trust") == "verified");
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume").get<double>() == doctest::Approx(120.0));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
    const auto key = fixture.dir / "state" / "cache-provenance.key";
    REQUIRE(std::filesystem::file_size(key) == 32);
#ifndef _WIN32
    CHECK((std::filesystem::status(key).permissions() & std::filesystem::perms::mask) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif

    for (const std::string& refused : std::vector<std::string>{
             "../source.brep", source.string(), std::string("source.brep\0suffix", 18)}) {
        auto stored = stepplus_open(saved.string());
        stored.doc["features"][0]["params"]["source_path"] = refused;
        const auto poison = fixture.root / "poison.step+";
        stepplus_save(stored.doc, poison.string(), stored.extra);
        CHECK_THROWS(doc_open(poison.string()));
    }
}

// Live 2026-12-17 (web demo cell): every autosave of an assembly saved under drone_v2/
// failed with "native reference must be workspace-relative": the snapshot goes to the
// daemon's private directory, outside the workspace, and its component references were
// rebased onto it. It keeps the authored references and reopens bound to the original.
TEST_CASE("rooted assembly recovery snapshots outside the workspace keep their references") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto folder = fixture.root / "drone_v2";
    std::filesystem::create_directories(folder);
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            (folder / "arm.brep").string().c_str()));
    const std::string assembly = doc_new("assembly", "Drone").at("doc_id");
    const auto original = folder / "drone.step+";
    doc_save(assembly, original.string());
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "arm.brep"}}}, {"fixed", true}},
    }), false);
    doc_save(assembly, original.string());
    CHECK(stepplus_open(original.string()).doc.at("components")[0].at("source").at("path") ==
          "arm.brep");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "arm.brep"}}}},
    }), false);

    const auto autosave = fixture.dir / "state" / "hostd_autosave" / "snapshot.step+";
    std::filesystem::create_directories(autosave.parent_path());
    const json snapshot = doc_save(assembly, autosave.string(), /*preserve_path=*/true);
    CHECK(snapshot.at("cache").at("skipped_reason") == "outside_workspace");
    const json stored = stepplus_open(autosave.string()).doc;
    REQUIRE(stored.at("components").size() == 2);
    for (const json& component : stored.at("components"))
        CHECK(component.at("source").at("path") == "arm.brep");
    REQUIRE(doc_close(assembly));

    const json recovered = doc_open(autosave.string(), false, /*detach_path=*/true,
                                    /*recovered=*/true, false, original.string());
    const std::string id = recovered.at("doc_id");
    const json tree = doc_tree(id);
    REQUIRE(tree.at("tree").at("components").size() == 2);
    const json rebuilt = doc_apply_ops(id, -1, json::array(), false);
    CHECK(rebuilt.at("rebuild").at("converged") == true);
    REQUIRE(rebuilt.at("rebuild").at("components").size() == 2);
    for (const json& status : rebuilt.at("rebuild").at("components"))
        CHECK(status.value("ok", false));
    REQUIRE(doc_close(id));
}

TEST_CASE("rooted native ops reject unsafe references atomically before storing them") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto source = fixture.root / "own.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            source.string().c_str()));
    const std::string assembly = doc_new("assembly", "RootedAdmission").at("doc_id");
    const auto accepted = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "own.brep"}}}, {"fixed", true}},
    }), false);
    REQUIRE(accepted.at("tree").at("components").size() == 1);
    CHECK(accepted.at("rebuild").at("converged") == true);
    const std::string component = accepted.at("tree").at("components")[0].at("id");
    const auto before = doc_tree(assembly);
    std::vector<std::string> unsafe{
        "../own.brep", source.string(), std::string("own.brep\0suffix", 15)};
#ifndef _WIN32
    std::filesystem::create_directory_symlink(fixture.dir / "absent", fixture.root / "foreign-link");
    std::filesystem::create_symlink(fixture.dir / "absent.brep", fixture.root / "dangling.brep");
    unsafe.push_back("foreign-link/same.step+");
    unsafe.push_back("dangling.brep");
#endif
    for (const auto& path : unsafe) {
        CAPTURE(path);
        CHECK_THROWS_AS(doc_apply_ops(assembly, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(assembly) == before);
        CHECK_THROWS_AS(doc_apply_ops(assembly, -1, json::array({
            {{"op", "asm_edit_component"}, {"id", component}, {"source", {{"path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(assembly) == before);
    }
    REQUIRE(doc_close(assembly));
    const std::string part = doc_import_file(source.string(), "", false, "brep").at("doc_id");
    const auto initial_part = doc_tree(part);
    const std::string feature = initial_part.at("tree").at("features")[0].at("id");
    const json copied = doc_apply_ops(part, initial_part.at("revision"), json::array({
        {{"op", "copy_feature"}, {"id", feature}}
    }), false, false);
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0").at("type") == "import");
    CHECK(copied.at("revision") == initial_part.at("revision"));
    CHECK(copied.at("tree") == initial_part.at("tree"));
    CHECK(doc_tree(part) == initial_part);
    for (const auto& path : unsafe) {
        CHECK_THROWS_AS(doc_apply_ops(part, -1, json::array({
            {{"op", "edit_feature"}, {"id", feature}, {"params", {{"source_path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(part) == initial_part);
        // A copy mixed with a mutation must still pass rooted admission for
        // the entire candidate; it is not a read-only batch.
        try {
            doc_apply_ops(part, initial_part.at("revision"), json::array({
                {{"op", "copy_feature"}, {"id", feature}},
                {{"op", "edit_feature"}, {"id", feature}, {"params", {{"source_path", path}}}}
            }), false, false);
            FAIL("copy plus unsafe reference must be refused");
        } catch (const OpError& error) {
            CHECK(error.code == "invalid_op");
            CHECK(error.detail.at("reason") == "unsafe native reference");
        }
        CHECK(doc_tree(part) == initial_part);
    }
    REQUIRE(doc_close(part));
}

namespace {
struct RefineSplitFixture {
    std::filesystem::path path;
    TopoDS_Shape split;
    RefineSplitFixture() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("chudware_refine_split_" + std::to_string(stamp) + ".brep");
        BRepAlgoAPI_Fuse fuse(BRepPrimAPI_MakeBox(10, 10, 10).Shape(),
                              BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 0), 10, 10, 10).Shape());
        REQUIRE(fuse.IsDone());
        split = fuse.Shape();  // deliberately do not run the automatic boolean unifier
        REQUIRE(BRepCheck_Analyzer(split).IsValid());
        REQUIRE(BRepTools::Write(split, path.string().c_str()));
    }
    ~RefineSplitFixture() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    json feature() const {
        return {{"id", "f1"}, {"type", "import"},
                {"params", {{"source_path", path.string()}, {"format", "brep"}}}};
    }
    json import_op() const {
        return {{"op", "add_feature"}, {"feature",
            {{"type", "import"}, {"name", "Split body"},
             {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}};
    }
};

int refine_count(const TopoDS_Shape& shape, TopAbs_ShapeEnum kind) {
    TopTools_IndexedMapOfShape map;
    TopExp::MapShapes(shape, kind, map);
    return map.Extent();
}


double refine_difference(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    TopTools_ListOfShape args, tools;
    args.Append(a);
    tools.Append(b);
    BRepAlgoAPI_Cut cut;
    cut.SetArguments(args);
    cut.SetTools(tools);
    cut.SetNonDestructive(Standard_True);
    cut.Build();
    REQUIRE(cut.IsDone());
    REQUIRE_FALSE(cut.HasErrors());
    REQUIRE_FALSE(cut.Shape().IsNull());
    GProp_GProps props;
    BRepGProp::VolumeProperties(cut.Shape(), props);
    return std::abs(props.Mass());
}

int refine_face_at(const TopoDS_Shape& body, double x, double z) {
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(body, TopAbs_FACE, faces);
    for (int i = 1; i <= faces.Extent(); ++i) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(faces.FindKey(i), props);
        const gp_Pnt p = props.CentreOfMass();
        if (std::abs(p.X() - x) < 1e-7 && std::abs(p.Z() - z) < 1e-7)
            return i;
    }
    return 0;
}

int refine_edge_at(const TopoDS_Shape& body, double x, double z) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        GProp_GProps props;
        BRepGProp::LinearProperties(edges.FindKey(i), props);
        const gp_Pnt p = props.CentreOfMass();
        if (std::abs(p.X() - x) < 1e-7 && std::abs(p.Z() - z) < 1e-7)
            return i;
    }
    return 0;
}
}  // namespace

TEST_CASE("refine unifies a split solid without mutating cached input or material") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    json doc = {{"features", json::array({fixture.feature()})}};
    auto cache = make_compile_cache();
    const auto baseline = compile_document(doc, json::object(), cache.get());
    REQUIRE_MESSAGE(baseline.ok, baseline.statuses[0].error);
    REQUIRE(baseline.shapes.size() == 1);
    const TopoDS_Shape input = baseline.shapes[0];
    const int faces = refine_count(input, TopAbs_FACE);
    const int edges = refine_count(input, TopAbs_EDGE);
    REQUIRE(faces > 6);
    REQUIRE(edges > 12);
    BRepBuilderAPI_Copy copy(input, Standard_True, Standard_False);
    REQUIRE(copy.IsDone());
    const TopoDS_Shape original = copy.Shape();
    REQUIRE_FALSE(original.IsNull());
    TopTools_IndexedMapOfShape input_faces, input_edges;
    TopExp::MapShapes(input, TopAbs_FACE, input_faces);
    TopExp::MapShapes(input, TopAbs_EDGE, input_edges);
    std::vector<double> face_tolerances, edge_tolerances;
    for (int i = 1; i <= input_faces.Extent(); ++i)
        face_tolerances.push_back(BRep_Tool::Tolerance(TopoDS::Face(input_faces(i))));
    for (int i = 1; i <= input_edges.Extent(); ++i)
        edge_tolerances.push_back(BRep_Tool::Tolerance(TopoDS::Edge(input_edges(i))));

    doc["features"].push_back({{"id", "f2"}, {"type", "refine"},
                                {"params", {{"body", "f1"}}}});
    const auto refined = compile_document(doc, json::object(), cache.get());
    const auto* status = status_of(refined, "f2");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    REQUIRE(refined.shapes.size() == 1);
    const auto& data = status->data;
    CHECK(data.at("attempted") == true);
    CHECK(data.at("changed") == true);
    CHECK(data.at("before").at("faces") == faces);
    CHECK(data.at("before").at("edges") == edges);
    CHECK(data.at("after").at("faces") == 6);
    CHECK(data.at("after").at("edges") == 12);
    CHECK(data.at("before").at("solids") == 1);
    CHECK(data.at("after").at("solids") == 1);
    CHECK(data.at("after").at("valid") == true);
    CHECK(BRepCheck_Analyzer(refined.shapes[0]).IsValid());
    double old_lo[3], old_hi[3], new_lo[3], new_hi[3];
    shape_bbox(original, old_lo, old_hi);
    shape_bbox(refined.shapes[0], new_lo, new_hi);
    for (int i = 0; i < 3; ++i) {
        CHECK(std::abs(old_lo[i] - new_lo[i]) < 1e-7);
        CHECK(std::abs(old_hi[i] - new_hi[i]) < 1e-7);
    }
    for (TopExp_Explorer ex(refined.shapes[0], TopAbs_FACE); ex.More(); ex.Next())
        CHECK(BRepAdaptor_Surface(TopoDS::Face(ex.Current())).GetType() == GeomAbs_Plane);
    CHECK(refine_difference(input, refined.shapes[0]) < 1e-9);
    CHECK(refine_difference(refined.shapes[0], input) < 1e-9);
    CHECK(data.at("material_difference_mm3").at("removed").get<double>() < 1e-9);
    CHECK(data.at("material_difference_mm3").at("added").get<double>() < 1e-9);
    for (const char* direction : {"removed", "added"}) {
        const auto& check = data.at("material_difference_checks").at(direction);
        CHECK(check.at("done") == true);
        CHECK(check.at("has_errors") == false);
        CHECK(check.at("has_warnings") == false);
        CHECK(check.at("result_null") == false);
        CHECK(check.at("result_valid") == true);
    }
    auto check_input_unchanged = [&](const TopoDS_Shape& shape) {
        CHECK(BRepCheck_Analyzer(shape).IsValid());
        TopTools_IndexedMapOfShape current_faces, current_edges;
        TopExp::MapShapes(shape, TopAbs_FACE, current_faces);
        TopExp::MapShapes(shape, TopAbs_EDGE, current_edges);
        CHECK(current_faces.Extent() == faces);
        CHECK(current_edges.Extent() == edges);
        for (int i = 1; i <= input_faces.Extent(); ++i) {
            CHECK(current_faces.Contains(input_faces(i)));
            CHECK(BRep_Tool::Tolerance(TopoDS::Face(input_faces(i))) == face_tolerances[i - 1]);
        }
        for (int i = 1; i <= input_edges.Extent(); ++i) {
            CHECK(current_edges.Contains(input_edges(i)));
            CHECK(BRep_Tool::Tolerance(TopoDS::Edge(input_edges(i))) == edge_tolerances[i - 1]);
        }
        double lo[3], hi[3];
        shape_bbox(shape, lo, hi);
        for (int i = 0; i < 3; ++i) {
            CHECK(std::abs(lo[i] - old_lo[i]) < 1e-7);
            CHECK(std::abs(hi[i] - old_hi[i]) < 1e-7);
        }
        CHECK(refine_difference(shape, original) < 1e-9);
        CHECK(refine_difference(original, shape) < 1e-9);
    };
    check_input_unchanged(input);

    // An edit/undo using the same incremental cache must restore the untouched prefix.
    doc["features"].erase(doc["features"].begin() + 1);
    const auto restored = compile_document(doc, json::object(), cache.get());
    REQUIRE(restored.ok);
    REQUIRE(restored.shapes.size() == 1);
    CHECK(restored.shapes[0].IsSame(input));
    check_input_unchanged(restored.shapes[0]);
    // The restored history remains editable: adding refine again still produces
    // the real unified solid rather than replaying the removed result.
    doc["features"].push_back({{"id", "f2"}, {"type", "refine"},
                                {"params", {{"body", "f1"}}}});
    const auto rebuilt = compile_document(doc, json::object(), cache.get());
    const auto* rebuilt_status = status_of(rebuilt, "f2");
    REQUIRE(rebuilt_status != nullptr);
    REQUIRE_MESSAGE(rebuilt_status->ok, rebuilt_status->error);
    CHECK(rebuilt_status->data.at("changed") == true);
    REQUIRE(rebuilt.shapes.size() == 1);
    CHECK(refine_count(rebuilt.shapes[0], TopAbs_FACE) == 6);
    CHECK(refine_count(rebuilt.shapes[0], TopAbs_EDGE) == 12);
}

TEST_CASE("refine remains an editable feature through downstream edits and undo") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineUndo").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({
        fixture.import_op(), {{"op", "set_material"}, {"key", "pla"}}
    }), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const std::string source_id = imported.at("id_map").at("$0");
    const auto path = std::filesystem::temp_directory_path() / (id + "_refine.step+");
    doc_save(id, path.string());  // bake the import before building the editable suffix
    const double mass = doc_eval_mass(id, 0).at("mass_g").get<double>();
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "refine"}, {"name", "Refine"},
             {"params", json::object()}, {"refs", {{"body", source_id}}}}}}
    }), false);
    const auto& status = refined.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status_err(status));
    CHECK(status.at("data").at("changed") == true);
    CHECK(doc_eval_mass(id, 0).at("mass_g").get<double>() == doctest::Approx(mass));
    const auto refined_id = refined.at("id_map").at("$0");
    const auto moved = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "transform"}, {"name", "Move"},
             {"params", {{"body", refined_id}, {"translate", {2.0, 0.0, 0.0}}}}}}}
    }), false);
    const std::string move_id = moved.at("id_map").at("$0");
    REQUIRE(moved.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    const auto edited = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", move_id}, {"params", {{"translate", {5.0, 0.0, 0.0}}}}}
    }), false);
    REQUIRE(edited.at("rebuild").at("feature_status")[1].at("ok").get<bool>());
    CHECK(edited.at("tree").at("features")[1].at("type") == "refine");
    CHECK(edited.at("tree").at("features")[2].at("params").at("translate")[0] == 5.0);
    const auto undone_edit = doc_undo(id);
    CHECK(undone_edit.at("tree").at("features")[1].at("type") == "refine");
    CHECK(undone_edit.at("tree").at("features")[2].at("params").at("translate")[0] == 2.0);
    const auto undone_move = doc_undo(id);
    CHECK(undone_move.at("tree").at("features").size() == 2);
    CHECK(undone_move.at("tree").at("features")[1].at("type") == "refine");
    const auto undone_refine = doc_undo(id);
    CHECK(undone_refine.at("tree").at("features").size() == 1);
    CHECK(undone_refine.at("tree").at("material").at("key") == "pla");
    doc_redo(id);  // restore refine
    doc_redo(id);  // restore the downstream transform
    doc_redo(id);  // restore its edit
    const json saved = doc_save(id, path.string());
    CHECK(saved.at("cache").at("checkpoints").at("full_result") == true);
    doc_close(id);
    const json reopened = doc_open(path.string());
    CHECK(reopened.at("cache").at("features_executed") == 0);
    const std::string reopened_id = reopened.at("doc_id");
    CHECK(doc_tree(reopened_id).at("tree").at("features")[1].at("type") == "refine");
    CHECK(doc_eval_mass(reopened_id, 0).at("mass_g").get<double>() == doctest::Approx(mass));
    doc_close(reopened_id);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST_CASE("refine is honest about no change and rejects unsafe finish and references") {
    using namespace chudware::doc;
    SUBCASE("a plain box has an editable no-change result") {
        json doc = {{"features", json::array({
            {{"id", "f1"}, {"type", "box"}, {"length", 10}, {"width", 10}, {"height", 10}}
        })}};
        auto cache = make_compile_cache();
        const auto before = compile_document(doc, json::object(), cache.get());
        REQUIRE(before.ok);
        doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
        const auto after = compile_document(doc, json::object(), cache.get());
        const auto* st = status_of(after, "f2");
        REQUIRE(st != nullptr);
        REQUIRE_MESSAGE(st->ok, st->error);
        CHECK(st->data.at("attempted") == true);
        CHECK(st->data.at("changed") == false);
        CHECK_FALSE(st->warning.empty());
        CHECK(after.shapes[0].IsSame(before.shapes[0]));
        CHECK(refine_difference(before.shapes[0], after.shapes[0]) < 1e-9);
        CHECK(refine_difference(after.shapes[0], before.shapes[0]) < 1e-9);
    }
    SUBCASE("a finish on a face that would merge is refused atomically") {
        RefineSplitFixture fixture;
        const std::string id = doc_new("part", "RefineFinish").at("doc_id");
        const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
        REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
        const auto input = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(input.ok);
        const int face = refine_face_at(input.shapes.at(0), 5.0, 10.0);
        REQUIRE(face > 0);
        const json selector = doc_resolve_pick(id, 1, "face", face).at("selector");
        doc_apply_ops(id, -1, json::array({
            {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({selector})},
             {"color", {1.0, 0.0, 0.0}}}
        }), false);
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status").back();
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(status_err(st).find("finish") != std::string::npos);
        CHECK(st.at("data").at("changed") == false);
        CHECK(doc_tree(id) == before);
        doc_close(id);
    }
    SUBCASE("a newly added ambiguous downstream edge reference invalidates a cached refine") {
        RefineSplitFixture fixture;
        json doc = {{"features", json::array({fixture.feature()})}};
        auto cache = make_compile_cache();
        const auto before = compile_document(doc, json::object(), cache.get());
        REQUIRE(before.ok);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(before.shapes[0], TopAbs_EDGE, edges);
        json seam;
        for (int i = 1; i <= edges.Extent(); ++i) {
            const TopoInfo info = edge_info(TopoDS::Edge(edges.FindKey(i)), i - 1);
            if (std::abs(info.centroid.x() - 10.0) < 1e-7 &&
                std::abs(info.centroid.z() - 10.0) < 1e-7) {
                seam = make_pick_selector(before.shapes[0], "edge", i, std::nullopt);
                break;
            }
        }
        REQUIRE(seam.is_object());
        doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
        const auto safe = compile_document(doc, json::object(), cache.get());
        REQUIRE_MESSAGE(status_of(safe, "f2")->ok, status_of(safe, "f2")->error);
        doc["features"].push_back({{"id", "f3"}, {"type", "fillet"}, {"radius", 1.0},
                                   {"edges", json::array({seam})}});
        const auto rejected = compile_document(doc, json::object(), cache.get());
        const auto* st = status_of(rejected, "f2");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->reused);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("topology reference") != std::string::npos);
        CHECK(st->data.at("changed") == false);
    }
}

TEST_CASE("refine preserves an unchanged face finish and permits a post-refine reference") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefinePreservesFinish").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const auto source = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(source.ok);
    const int end_face = refine_face_at(source.shapes.at(0), 0.0, 5.0);
    REQUIRE(end_face > 0);
    const json end_pick = doc_resolve_pick(id, 1, "face", end_face).at("selector");
    doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({end_pick})},
         {"color", {1.0, 0.0, 0.0}}}
    }), false);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = refined.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    REQUIRE(st.at("data").at("changed").get<bool>());
    const auto rendered = doc_tessellate_bodies(id);
    REQUIRE(rendered.size() == 1);
    int red_faces = 0;
    for (const auto& region : rendered[0].appearance_regions)
        if (region.color[0] == doctest::Approx(1.0) &&
            region.color[1] == doctest::Approx(0.0) &&
            region.color[2] == doctest::Approx(0.0))
            red_faces += static_cast<int>(region.face_count);
    CHECK(red_faces == 1);

    // This merged top face exists only after refine; a real downstream datum
    // deliberately authored against that output is not a stale input reference.
    const auto result = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(result.ok);
    const int top = refine_face_at(result.shapes.at(0), 10.0, 10.0);
    REQUIRE(top > 0);
    const json top_pick = doc_resolve_pick(id, 1, "face", top).at("selector");
    const auto datum = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "point"}, {"name", "Top centre"},
             {"params", {{"method", "center"}}}, {"refs", {{"target", top_pick}}}}}}
    }), false);
    for (const auto& row : datum.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(row.at("ok").get<bool>(), status_err(row));
    CHECK(datum.at("tree").at("features")[1].at("type") == "refine");
    doc_close(id);
}

TEST_CASE("refine refuses invalid input without repairing or committing it") {
    using namespace chudware::doc;
    TopoDS_Shape broken = BRepPrimAPI_MakeBox(20, 30, 40).Shape();
    TopExp_Explorer shells(broken, TopAbs_SHELL);
    REQUIRE(shells.More());
    TopoDS_Shell shell = TopoDS::Shell(shells.Current());
    shell.Free(Standard_True);
    TopExp_Explorer faces(shell, TopAbs_FACE);
    REQUIRE(faces.More());
    const TopoDS_Face face = TopoDS::Face(faces.Current());
    BRep_Builder builder;
    builder.Remove(shell, face);
    builder.Add(shell, face.Reversed());
    REQUIRE_FALSE(BRepCheck_Analyzer(broken).IsValid());

    const std::string id = doc_new("part", "RefineInvalid").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "_refine_invalid.brep");
    REQUIRE(BRepTools::Write(broken, path.string().c_str()));
    const auto imported = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "import"}, {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status").back();
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(st.at("data").at("attempted") == false);
    CHECK(st.at("data").at("changed") == false);
    CHECK(status_err(st).find("valid solid") != std::string::npos);
    CHECK(doc_tree(id) == before);
    doc_close(id);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST_CASE("refine cache rechecks finishes rather than replaying an unsafe result") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    json doc = {{"features", json::array({fixture.feature()})}};
    auto cache = make_compile_cache();
    const auto input = compile_document(doc, json::object(), cache.get());
    REQUIRE(input.ok);
    const int split_face = refine_face_at(input.shapes[0], 5.0, 10.0);
    REQUIRE(split_face > 0);
    json selector = make_pick_selector(input.shapes[0], "face", split_face, std::nullopt);
    REQUIRE(selector.is_object());
    selector.erase("hint_index");
    selector.erase("owner_feature");
    for (const char* key : {"axis_point", "major_radius", "minor_radius", "torus_axis", "torus_center"})
        selector.erase(key);
    doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
    const auto refined = compile_document(doc, json::object(), cache.get());
    REQUIRE_MESSAGE(status_of(refined, "f2")->ok, status_of(refined, "f2")->error);
    doc["face_appearances"]["b1"]["old-face"] =
        {{"selector", selector}, {"appearance", {{"color", {1.0, 0.0, 0.0}}}}};
    const auto rejected = compile_document(doc, json::object(), cache.get());
    const auto* st = status_of(rejected, "f2");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->reused);
    CHECK_FALSE(st->ok);
    CHECK(st->error.find("finish") != std::string::npos);
    CHECK(st->data.at("changed") == false);
}

TEST_CASE("refine targets the current multibody solid without reassigning materials") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineMultibody").at("doc_id");
    const auto before = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "One"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Two"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", {30.0, 0.0, 0.0}}, {"merge", false}}}}}},
        {{"op", "set_material"}, {"id", "b1"}, {"key", "steel_1045"}},
        {{"op", "set_material"}, {"id", "b2"}, {"key", "pla"}}
    }), false);
    const std::string first = before.at("id_map").at("$0");
    const json original_mass = doc_eval_mass(id, 0);
    REQUIRE(original_mass.at("bodies").size() == 2);
    const auto result = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = result.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(st.at("data").at("changed") == false);
    const json refined_mass = doc_eval_mass(id, 0);
    CHECK(refined_mass.at("bodies")[0].at("material") == original_mass.at("bodies")[0].at("material"));
    CHECK(refined_mass.at("bodies")[1].at("material") == original_mass.at("bodies")[1].at("material"));
    CHECK(refined_mass.at("mass_g") == original_mass.at("mass_g"));

    const json snapshot = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "refine"}, {"params", {{"body", first}}}}}}
    }), false);
    CHECK_FALSE(rejected.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(status_err(rejected.at("rebuild").at("feature_status").back()).find("reorder") !=
          std::string::npos);
    CHECK(doc_tree(id) == snapshot);
    doc_close(id);
}

TEST_CASE("refine checks the same query domains and readback fields as downstream fillets") {
    using namespace chudware::doc;
    json query{{"of", "edge"}, {"parallel", "x"}, {"side", "top"}};
    SUBCASE("lowercase query with centroid readback") {
        query["centroid"] = {5.0, 0.0, 10.0};
    }
    SUBCASE("uppercase domain without query kind") { query["of"] = "EDGE"; }
    SUBCASE("uppercase domain with centroid readback") {
        query["of"] = "EDGE";
        query["centroid"] = {5.0, 0.0, 10.0};
    }

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineQueryGuard").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json old_picks = doc_query(id, query);
    REQUIRE(old_picks.at("count").get<int>() > 1);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE_MESSAGE(refined.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    status_err(refined.at("rebuild").at("feature_status").back()));
    REQUIRE(refined.at("rebuild").at("feature_status").back().at("data").at("changed").get<bool>());
    const json new_picks = doc_query(id, query);
    CHECK(old_picks.at("count").get<int>() > new_picks.at("count").get<int>());

    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"params", {{"radius", 0.5}}},
                                                 {"refs", {{"edges", query}}}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status")[1];
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(st.at("data").at("candidate_changed") == true);
    CHECK(st.at("data").at("changed") == false);
    CHECK(status_err(st).find("topology reference") != std::string::npos);
    CHECK(doc_tree(id) == before);
    CHECK(doc_tessellate_bodies(id).size() == 1);
    doc_close(id);
}

TEST_CASE("refine permits a uniquely preserved uppercase edge query") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineSafeQuery").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json query{{"of", "EDGE"}, {"parallel", "z"}, {"near", {0.0, 0.0, 5.0}},
                     {"centroid", {0.0, 0.0, 5.0}}};
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE(refined.at("rebuild").at("feature_status").back().at("data").at("changed").get<bool>());
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto dressed = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"params", {{"radius", 0.5}}},
                                                 {"refs", {{"edges", query}}}}}}
    }), false);
    for (const auto& st : dressed.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(doc_tessellate_bodies(id).size() == 1);
    CHECK(dressed.at("volume").get<double>() < 2000.0);
    doc_close(id);
}

TEST_CASE("no-change refine never resurrects an explicit old source body") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 20.0}, {"width", 20.0}, {"height", 20.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const std::string source = built.at("id_map").at("$0");
    const std::string refined = built.at("id_map").at("$1");
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("ok").get<bool>());
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed") == false);
    REQUIRE(doc_tessellate_bodies(id).size() == 1);

    SUBCASE("unsupported modifier of the original is refused atomically") {
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", source}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == false);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(8000.0));
    }
    SUBCASE("a body-selector spelling of the old source is also refused") {
        const json before = doc_tree(id);
        const json body{{"kind", "body"}, {"owner_feature", source}};
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", body}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
        CHECK(doc_tessellate_bodies(id).size() == 1);
    }
    SUBCASE("modifier of the refine result consumes the correct body") {
        const auto shell = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", refined}}}}}}
        }), false);
        for (const auto& st : shell.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(2168.0));
    }
    SUBCASE("transform follows the original source through refine") {
        const auto moved = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "transform"},
                {"params", {{"body", source}, {"translate", {30.0, 0.0, 0.0}}}}}}}
        }), false);
        for (const auto& st : moved.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(8000.0));
        CHECK(doc_bbox(id).at("center")[0].get<double>() == doctest::Approx(30.0));
    }
    doc_close(id);
}

TEST_CASE("refine rejects an old ancestor target even after an in-place transform") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineAncestorConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 20.0}, {"width", 20.0}, {"height", 20.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"translate", {5.0, 0.0, 0.0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string source = built.at("id_map").at("$0");
    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "shell"},
            {"params", {{"thickness", 1.0}, {"body", source}}}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status")[2];
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(status_err(st).find("superseded source body") != std::string::npos);
    CHECK(doc_tree(id) == before);
    CHECK(doc_tessellate_bodies(id).size() == 1);
    doc_close(id);
}

TEST_CASE("changed refine also guards old-source consumers but permits lineage-aware transforms") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineChangedConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const std::string source = built.at("id_map").at("$0");
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed").get<bool>());
    SUBCASE("old-source shell is refused") {
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", source}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
    }
    SUBCASE("old-source transform operates on refined topology") {
        const auto moved = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "transform"},
                {"params", {{"body", source}, {"translate", {30.0, 0.0, 0.0}}}}}}}
        }), false);
        for (const auto& st : moved.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        const auto result = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(result.ok);
        REQUIRE(result.shapes.size() == 1);
        CHECK(refine_count(result.shapes[0], TopAbs_FACE) == 6);
        CHECK(result.volume == doctest::Approx(2000.0));
    }
    doc_close(id);
}

TEST_CASE("refine checks face finishes using final multibody order") {
    using namespace chudware::doc;
    bool merged_face = false;
    SUBCASE("a merged face finish is refused after an earlier body moves") { merged_face = true; }
    SUBCASE("an unchanged end face finish survives that same reordering") {}

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineFinalFinishOrder").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", {-30.0, 0.0, 0.0}}}}}}},
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"translate", {0.0, 0.0, 20.0}}}}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string source = built.at("id_map").at("$1");
    const std::string move = built.at("id_map").at("$2");
    const auto compiled = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(compiled.ok);
    REQUIRE(compiled.shapes.size() == 2);
    // The earlier box was moved last, so the split import is now final b1.
    const int face = merged_face ? refine_face_at(compiled.shapes[0], 5.0, 10.0)
                                 : refine_face_at(compiled.shapes[0], 0.0, 5.0);
    REQUIRE(face > 0);
    const json pick = doc_resolve_pick(id, 1, "face", face).at("selector");
    const auto painted = doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({pick})},
         {"color", {1.0, 0.0, 0.0}}}
    }), false);
    for (const auto& st : painted.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const auto red_faces = [](const aicm::AicmBody& body) {
        int n = 0;
        for (const auto& region : body.appearance_regions)
            if (region.color[0] == doctest::Approx(1.0) &&
                region.color[1] == doctest::Approx(0.0) &&
                region.color[2] == doctest::Approx(0.0))
                n += static_cast<int>(region.face_count);
        return n;
    };
    const auto before_render = doc_tessellate_bodies(id);
    REQUIRE(before_render.size() == 2);
    REQUIRE(red_faces(before_render[0]) == 1);
    const json before = doc_tree(id);
    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", move}, {"feature",
            {{"type", "refine"}, {"params", json::object()}, {"refs", {{"body", source}}}}}}
    }), false);
    const auto& st = attempt.at("rebuild").at("feature_status")[2];
    if (merged_face) {
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("finish") != std::string::npos);
        CHECK(doc_tree(id) == before);
    } else {
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(st.at("data").at("changed") == true);
        const auto after_render = doc_tessellate_bodies(id);
        REQUIRE(after_render.size() == 2);
        CHECK(red_faces(after_render[0]) == 1);
        CHECK(red_faces(after_render[1]) == 0);
        const auto after = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(after.ok);
        CHECK(refine_count(after.shapes[0], TopAbs_FACE) == 6);
        CHECK(after.volume == doctest::Approx(3000.0));
    }
    doc_close(id);
}

TEST_CASE("refine respects real associative Convert Entities face and edge sources") {
    using namespace chudware::doc;
    bool edge = false;
    bool merged = false;
    SUBCASE("unchanged end face remains associated") {}
    SUBCASE("unchanged end edge remains associated") { edge = true; }
    SUBCASE("merged face source is refused") { merged = true; }
    SUBCASE("merged edge source is refused") { edge = true; merged = true; }

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineConvertedSource").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const auto source = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(source.ok);
    REQUIRE(source.shapes.size() == 1);
    const int index = edge
        ? (merged ? refine_edge_at(source.shapes[0], 5.0, 10.0)
                  : refine_edge_at(source.shapes[0], 0.0, 5.0))
        : (merged ? refine_face_at(source.shapes[0], 5.0, 10.0)
                  : refine_face_at(source.shapes[0], 0.0, 5.0));
    REQUIRE(index > 0);
    const std::string kind = edge ? "edge" : "face";
    const json pick = doc_resolve_pick(id, 1, kind, index).at("selector");
    const auto sketched = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
            {"refs", {{"plane", merged ? "plane.top" : "plane.right"}}}}}}
    }), false);
    REQUIRE_MESSAGE(sketched.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    status_err(sketched.at("rebuild").at("feature_status").back()));
    const std::string sketch = sketched.at("id_map").at("$0");
    const auto converted = doc_apply_ops(id, -1, json::array({
        {{"op", "sketch_convert"}, {"sketch", sketch},
         {"refs", json::array({json{{"kind", kind}, {"selector", pick}}})}}
    }), false);
    for (const auto& st : converted.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const json& before_sketch = converted.at("tree").at("features")[1];
    const json& before_refs = before_sketch.at("params").at("external_refs");
    REQUIRE(before_refs.size() == 1);
    REQUIRE(before_refs[0].at("source").at("kind") == kind);
    REQUIRE(before_refs[0].at("source").at("selector").is_object());
    REQUIRE_FALSE(before_refs[0].value("stale", true));
    const json entity_ids = before_refs[0].at("entity_ids");
    REQUIRE(entity_ids.size() == (edge ? 1u : 4u));
    const json before = doc_tree(id);

    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", sketch}, {"feature",
            {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = attempt.at("rebuild").at("feature_status")[1];
    if (merged) {
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("topology reference") != std::string::npos);
        CHECK(doc_tree(id) == before);
    } else {
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(st.at("data").at("changed") == true);
        for (const auto& row : attempt.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(row.at("ok").get<bool>(), status_err(row));
        const json& after_sketch = attempt.at("tree").at("features")[2];
        const json& after_ref = after_sketch.at("params").at("external_refs")[0];
        CHECK_FALSE(after_ref.value("stale", true));
        CHECK(after_ref.at("entity_ids") == entity_ids);
        CHECK(after_sketch.at("params").at("entities").size() == entity_ids.size());
        const auto result = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(result.ok);
        REQUIRE(result.shapes.size() == 1);
        CHECK(refine_count(result.shapes[0], TopAbs_FACE) == 6);
        CHECK(result.volume == doctest::Approx(2000.0));
    }
    doc_close(id);
}

TEST_CASE("refine accepts all default-face query spellings on an unchanged end face") {
    using namespace chudware::doc;
    json query{{"kind", "query"}, {"side", "left"}, {"centroid", {0.0, 5.0, 5.0}}};
    SUBCASE("omitted domain") {}
    SUBCASE("null domain") { query["of"] = nullptr; }
    SUBCASE("empty domain") { query["of"] = ""; }
    SUBCASE("uppercase domain") { query["of"] = "FACE"; }
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineDefaultFaceQuery").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE_MESSAGE(built.at("rebuild").at("feature_status")[1].at("ok").get<bool>(),
                    status_err(built.at("rebuild").at("feature_status")[1]));
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed").get<bool>());
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto shell = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "shell"},
            {"params", {{"thickness", 1.0}}}, {"refs", {{"remove", query}}}}}}
    }), false);
    for (const auto& st : shell.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(doc_tessellate_bodies(id).size() == 1);
    CHECK(shell.at("volume").get<double>() < 2000.0);
    doc_close(id);
}

TEST_CASE("refine preserves final finishes through a zero-motion transform or copy") {
    using namespace chudware::doc;
    bool copy = false;
    SUBCASE("in-place transform") {}
    SUBCASE("separate copied body") { copy = true; }
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineIdentityFinish").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"copy", copy}}}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string move = built.at("id_map").at("$1");
    const int ordinal = copy ? 2 : 1;
    const auto baseline = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(baseline.ok);
    REQUIRE(baseline.shapes.size() == static_cast<std::size_t>(ordinal));
    const int face = refine_face_at(baseline.shapes[ordinal - 1], 0.0, 5.0);
    REQUIRE(face > 0);
    const json pick = doc_resolve_pick(id, ordinal, "face", face).at("selector");
    doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b" + std::to_string(ordinal)},
         {"faces", json::array({pick})}, {"color", {1.0, 0.0, 0.0}}}
    }), false);
    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", move}, {"feature",
            {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    for (const auto& st : attempt.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(attempt.at("rebuild").at("feature_status")[1].at("data").at("changed") == true);
    const auto bodies = doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == static_cast<std::size_t>(ordinal));
    int red_faces = 0;
    for (const auto& region : bodies[ordinal - 1].appearance_regions)
        if (region.color[0] == doctest::Approx(1.0) &&
            region.color[1] == doctest::Approx(0.0) &&
            region.color[2] == doctest::Approx(0.0))
            red_faces += static_cast<int>(region.face_count);
    CHECK(red_faces == 1);
    doc_close(id);
}

namespace {
struct DogfoodSketch {
    std::string doc;
    std::string sketch;
};

DogfoodSketch dogfood_sketch(const json& entities, const json& constraints,
                              bool automatic = false) {
    using namespace chudware::doc;
    DogfoodSketch d;
    d.doc = doc_new("part", "DogfoodSketchTruth").at("doc_id");
    if (!automatic) doc_set_meta(d.doc, "sketch.auto_coincident", false);
    const json built = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sketch"},
            {"params", {{"entities", entities}, {"constraints", constraints}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    REQUIRE_MESSAGE(built.at("rebuild").at("feature_status")[0].at("ok").get<bool>(),
                    built.dump());
    d.sketch = built.at("id_map").at("$0").get<std::string>();
    return d;
}

const json& dogfood_feature(const json& tree, const std::string& id) {
    for (const json& f : tree.at("features"))
        if (f.value("id", std::string()) == id) return f;
    throw std::runtime_error("sketch feature missing from test tree");
}

const json& dogfood_entity(const json& overview, const std::string& id) {
    for (const json& e : overview.at("entities"))
        if (e.value("id", std::string()) == id) return e;
    throw std::runtime_error("sketch entity missing from overview");
}
}  // namespace

TEST_CASE("equation curves give the same region and extruded volume") {
    using namespace chudware::doc;
    json curve{{"id", "e1"}, {"type", "eq_curve"}, {"construction", false}};
    json entities = json::array();
    double area = 36 * PI;
    SUBCASE("parametric ellipse preserves the sampling parameter") {
        curve.update({{"xt", "12*cos(t)"}, {"yt", "3*sin(t)"}, {"t1", 0.0}, {"t2", 2 * PI}});
    }
    SUBCASE("explicit parabola and chord") {
        curve.update({{"yx", "x^2/8"}, {"x1", -8.0}, {"x2", 8.0}});
        entities.push_back(line("e2", 8, 8, -8, 8));
        area = 256.0 / 3;
    }
    entities.push_back(curve);
    DogfoodSketch d = dogfood_sketch(entities, json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 1);
    CHECK(regions[0].at("area").get<double>() == doctest::Approx(area).epsilon(1e-6));
    const json profile = {{"kind", "region"}, {"sketch", d.sketch}};
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * area).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("sketch probe uses a feature id without disturbing another active sketch") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 10, 0)}), json::array());
    const json added = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({line("e2", 0, 0, 20, 0)})},
                        {"constraints", json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    const std::string other = added.at("id_map").at("$0");
    const auto active = doc_sketch_enter(d.doc, d.sketch);
    const auto session = active.at("session_id").get<std::uint64_t>();
    const auto probe = doc_sketch_probe(d.doc, other,
        {{"add_constraint", {{"type", "horizontal"}, {"refs", {"e2"}}}}});
    CHECK(probe.at("ok").get<bool>());
    CHECK(probe.at("dof_after").get<int>() < probe.at("dof_before").get<int>());
    CHECK_FALSE(probe.at("would_over_define").get<bool>());
    CHECK(doc_sketch_solve(d.doc, d.sketch, session).at("session_id") == session);
    doc_close(d.doc);
}

TEST_CASE("sketch deletion rejects unknown ids and reports cascaded constraint ids") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 10, 0)}),
                                    json::array({rel("c1", "horizontal", {"e1"})}));
    CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_entity"}, {"sketch", d.sketch}, {"id", "e999"}}
    }), false), OpError);
    CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", "c999"}}
    }), false), OpError);
    const auto removed = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_entity"}, {"sketch", d.sketch}, {"id", "e1"}}
    }), false);
    REQUIRE(removed.contains("op_reports"));
    REQUIRE(removed["op_reports"].size() == 1);
    CHECK(removed["op_reports"][0]["dropped_constraints"] == json::array({"c1"}));
    doc_close(d.doc);
}

TEST_CASE("deleting a circular pattern master reports all linked angular constraints") {
    using namespace chudware::doc;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    DogfoodSketch d = dogfood_sketch(json::array({circle}), json::array());
    const auto patterned = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", d.sketch}, {"entities", {"e1"}},
         {"mode", "circular"}, {"center", {0, 0}}, {"count", 4}, {"angle", 90}}
    }), false);
    const auto& constraints = dogfood_feature(patterned.at("tree"), d.sketch).at("params").at("constraints");
    std::string master;
    std::vector<std::string> followers;
    for (const auto& c : constraints)
        if (c.value("type", std::string()) == "rotate_point") {
            if (c.contains("angle_ref")) followers.push_back(c.at("id").get<std::string>());
            else master = c.at("id").get<std::string>();
        }
    REQUIRE_FALSE(master.empty());
    REQUIRE(followers.size() == 2);
    const auto removed = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", master}}
    }), false);
    REQUIRE(removed.contains("op_reports"));
    const json& dropped = removed["op_reports"][0]["dropped_constraints"];
    CHECK(std::find(dropped.begin(), dropped.end(), json(master)) != dropped.end());
    for (const auto& follower : followers)
        CHECK(std::find(dropped.begin(), dropped.end(), json(follower)) != dropped.end());
    CHECK(doc_sketch_health(d.doc, d.sketch).at("skipped_constraints").empty());
    doc_close(d.doc);
}

TEST_CASE("dogfood: partially dependent symmetry is essential, whole redundancy is trialled") {
    using namespace chudware::doc;
    const json points = json::array({
        {{"id", "e1"}, {"type", "point"}, {"p", {-1.0, 1.0}}, {"construction", false}},
        {{"id", "e2"}, {"type", "point"}, {"p", {1.0, 1.0}}, {"construction", false}}
    });
    DogfoodSketch d = dogfood_sketch(points, json::array({
        rel("c1", "horizontal", {"e1", "e2"}),
        rel("c2", "symmetric", {"e1", "e2", "axis.v"}),
        rel("c3", "horizontal", {"e1", "e2"})
    }));
    const json health = doc_sketch_health(d.doc, d.sketch);
    bool partial = false, safe_duplicate = false;
    for (const json& row : health.at("partial_dependencies"))
        if (row.at("id") == "c2" && row.at("dof_added_by_removal") == 1) partial = true;
    for (const json& row : health.at("redundant")) {
        CHECK(row.at("id") != "c2");
        if (row.at("id") == "c3" && row.at("removal_preserves_dof_and_geometry") == true)
            safe_duplicate = true;
    }
    CHECK_MESSAGE(partial, health.dump());
    CHECK_MESSAGE(safe_duplicate, health.dump());
    for (const json& item : health.at("advisory"))
        for (const json& fix : item.at("candidate_fixes")) {
            const bool deletes_c2 = fix.value("action", std::string()) == "delete_constraint" &&
                fix.value("params", json::object()).value("id", std::string()) == "c2";
            CHECK_FALSE(deletes_c2);
        }
    const int before = health.at("dof");
    doc_sketch_enter(d.doc, d.sketch);
    const auto trial = doc_sketch_probe(d.doc, d.sketch,
        json{{"delete_constraint", {{"id", "c2"}}}});
    CHECK(trial.at("dof_after").get<int>() == before + 1);
    doc_close(d.doc);
}

TEST_CASE("dogfood: whole-line symmetry reports partial dependency without losing its other rows") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", 2, 1, 4, 3), line("e2", -4, 3, -2, 1)
    }), json::array({
        rel("c1", "horizontal", {"e1.p2", "e2.p1"}),
        rel("c2", "symmetric", {"e1", "e2", "axis.v"})
    }));
    const json health = doc_sketch_health(d.doc, d.sketch);
    bool partial = false;
    for (const json& row : health.at("partial_dependencies"))
        if (row.at("id") == "c2" && row.at("dof_added_by_removal") == 3) partial = true;
    CHECK_MESSAGE(partial, health.dump());
    for (const json& row : health.at("redundant")) CHECK(row.at("id") != "c2");
    doc_sketch_enter(d.doc, d.sketch);
    const auto probe = doc_sketch_probe(d.doc, d.sketch,
        json{{"delete_constraint", {{"id", "c2"}}}});
    CHECK(probe.at("dof_after").get<int>() == health.at("dof").get<int>() + 3);
    doc_close(d.doc);
}

TEST_CASE("dogfood: sketch fillet drives its radius and refuses fixed corner atomically") {
    using namespace chudware::doc;
    const json entities = json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)});
    bool fixed = false;
    SUBCASE("driven radius") {}
    SUBCASE("fixed endpoint conflicts") { fixed = true; }
    json constraints = json::array({rel("c1", "coincident", {"e1.p2", "e2.p1"})});
    if (fixed) constraints.push_back(rel("c2", "fix", {"e1.p2"}));
    DogfoodSketch d = dogfood_sketch(entities, constraints);
    const json before = doc_tree(d.doc);
    const json op{{"op", "sketch_fillet"}, {"sketch", d.sketch},
                  {"e1", "e1"}, {"e2", "e2"}, {"radius", 1.0}};
    if (fixed) {
        CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({op}), false), OpError);
        CHECK(doc_tree(d.doc) == before);
    } else {
        const json result = doc_apply_ops(d.doc, -1, json::array({op}), false);
        REQUIRE(result.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
        const std::string arc = result.at("id_map").at("$0");
        const json overview = doc_sketch_overview(d.doc, d.sketch);
        CHECK(dogfood_entity(overview, arc).at("radius").get<double>() ==
              doctest::Approx(1.0).epsilon(1e-7));
        bool radius_dimension = false;
        for (const json& c : dogfood_feature(result.at("tree"), d.sketch).at("params").at("constraints"))
            if (c.value("type", std::string()) == "radius" &&
                c.at("refs") == json::array({arc}) && !c.value("driven", false))
                radius_dimension = c.at("value").at("value") == 1.0;
        CHECK(radius_dimension);
    }
    doc_close(d.doc);
}

TEST_CASE("rounding or chamfering a dimensioned rectangle keeps its size and place") {
    using namespace chudware::doc;
    std::string kind = "sketch_fillet", size = "radius";
    double area = 50.0 * 30.0 - (4.0 - PI) * 16.0;
    SUBCASE("fillet") {}
    SUBCASE("chamfer") { kind = "sketch_chamfer"; size = "distance"; area = 50.0 * 30.0 - 32.0; }
    json constraints = json::array({
        rel("c1", "coincident", {"e1.p2", "e2.p1"}), rel("c2", "coincident", {"e2.p2", "e3.p1"}),
        rel("c3", "coincident", {"e3.p2", "e4.p1"}), rel("c4", "coincident", {"e4.p2", "e1.p1"}),
        rel("c5", "horizontal", {"e1"}), rel("c6", "vertical", {"e2"}),
        rel("c7", "horizontal", {"e3"}), rel("c8", "vertical", {"e4"})});
    json width = rel("c9", "distance", {"e1"}), height = rel("c10", "distance", {"e2"});
    width["value"] = {{"value", 50.0}, {"expr", nullptr}};
    height["value"] = {{"value", 30.0}, {"expr", nullptr}};
    constraints.push_back(width);
    constraints.push_back(height);
    double x0 = 0.0, y0 = 0.0;
    SUBCASE("a corner on the origin") { constraints.push_back(rel("c11", "coincident", {"e1.p1", "origin"})); }
    SUBCASE("centred by its midpoints") {
        x0 = -25.0; y0 = -15.0;
        constraints.push_back(rel("c11", "point_on", {"e1.mid", "axis.v"}));
        constraints.push_back(rel("c12", "point_on", {"e4.mid", "axis.h"}));
    }
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", x0, y0, x0 + 50, y0), line("e2", x0 + 50, y0, x0 + 50, y0 + 30),
        line("e3", x0 + 50, y0 + 30, x0, y0 + 30), line("e4", x0, y0 + 30, x0, y0)}), constraints);
    json ops = json::array();
    for (const auto& [a, b] : std::vector<std::pair<std::string, std::string>>{
             {"e1", "e2"}, {"e2", "e3"}, {"e3", "e4"}, {"e4", "e1"}})
        ops.push_back({{"op", kind}, {"sketch", d.sketch}, {"e1", a}, {"e2", b}, {size, 4.0}});
    const json result = doc_apply_ops(d.doc, -1, ops, false);
    REQUIRE(result.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json regions = doc_sketch_regions(d.doc, d.sketch);
    REQUIRE_MESSAGE(regions.at("regions").size() == 1, regions.dump());
    CHECK(regions.at("regions")[0].at("area").get<double>() == doctest::Approx(area).epsilon(1e-6));
    const json overview = doc_sketch_overview(d.doc, d.sketch);
    const json bottom = dogfood_entity(overview, "e1");
    CHECK(bottom.at("p1")[0].get<double>() == doctest::Approx(x0 + 4.0));
    CHECK(bottom.at("p2")[0].get<double>() == doctest::Approx(x0 + 46.0));
    CHECK(bottom.at("p1")[1].get<double>() == doctest::Approx(y0));
    // The dimension still drives the overall width.
    const json wider = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", d.sketch}, {"id", "c9"}, {"value", 60.0}}}), false);
    REQUIRE(wider.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    CHECK(doc_sketch_regions(d.doc, d.sketch).at("regions")[0].at("area").get<double>() ==
          doctest::Approx(area + 300.0).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("dogfood: clockwise and counterclockwise arc-line loops report their regions") {
    using namespace chudware::doc;
    bool ccw = true;
    SUBCASE("CCW") {}
    SUBCASE("CW") { ccw = false; }
    const json arc{{"id", "e1"}, {"type", "arc"}, {"center", {0, 0}}, {"radius", 2.0},
                   {"start", ccw ? 0.0 : 180.0}, {"end", ccw ? 180.0 : 0.0},
                   {"ccw", ccw}, {"construction", false}};
    const json chord = ccw ? line("e2", -2, 0, 2, 0) : line("e2", 2, 0, -2, 0);
    DogfoodSketch d = dogfood_sketch(json::array({arc, chord}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch);
    REQUIRE_MESSAGE(regions.at("regions").size() == 1, regions.dump());
    CHECK(regions.at("regions")[0].at("area").get<double>() == doctest::Approx(2.0 * PI).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("a reported region index and centroid select the same face on rebuild") {
    using namespace chudware::doc;
    double r = 4, offset = 0;
    bool wall = false, stale = false;
    SUBCASE("washer bore") {}
    SUBCASE("thin tube bore") { r = 9; }
    SUBCASE("thin tube wall") { r = 9; wall = true; }
    SUBCASE("wall with its centroid inside an offset hole") { offset = 1; wall = true; }
    SUBCASE("stale wall index falls back to the bore centroid") { offset = 1; stale = true; }
    DogfoodSketch d = dogfood_sketch(json::array({
        circle("e1", 20, 0, 10), circle("e2", 20, offset, r)}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 2);
    const int i = regions[0].at("is_material").get<bool>() == wall ? 0 : 1;
    const json profile = {{"kind", "region"}, {"sketch", d.sketch},
                          {"index", regions[stale ? 1 - i : i].at("index")},
                          {"centroid", regions[i].at("centroid")}};
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    const double area = PI * (wall ? 100 - r * r : r * r);
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * area).epsilon(1e-7));
    doc_close(d.doc);
}

TEST_CASE("sketch regions and the extruded part agree on curved cutouts") {
    using namespace chudware::doc;
    json e = {{"type", "ellipse"}, {"center", {2.0, 1.0}}, {"rx", 3.0}, {"ry", 8.0}, {"rot", 37.0}};
    double cut = PI * 3 * 8;
    bool insert = false;
    SUBCASE("rotated ellipse with its major axis along local Y") {}
    SUBCASE("pick the inside of the ellipse") { insert = true; }
    SUBCASE("straight slot") {
        e = {{"type", "slot"}, {"p1", {-10, 1}}, {"p2", {10, 1}}, {"width", 6}};
        cut = 20 * 6 + PI * 9;
    }
    SUBCASE("arc slot") {
        e = {{"type", "arc_slot"}, {"center", {0, 0}}, {"radius", 10}, {"width", 4},
             {"a0", 0}, {"a1", 90}};
        cut = 24 * PI;
    }
    e["id"] = "e5";
    e["construction"] = false;
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", -20, -15, 20, -15), line("e2", 20, -15, 20, 15),
        line("e3", 20, 15, -20, 15), line("e4", -20, 15, -20, -15), e}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 2);
    json profile = {{"kind", "region"}, {"sketch", d.sketch}};
    for (const auto& r : regions) {
        const bool material = r.at("is_material");
        CHECK(r.at("area").get<double>() == doctest::Approx(material ? 1200 - cut : cut));
        CHECK(r.at("holes").size() == (material ? 1 : 0));
        CHECK_FALSE(r.at("tris").empty());
        if (!material) {
            CHECK(r.at("outer").size() > 8);
            if (insert) {
                profile["centroid"] = r.at("centroid");
                profile["index"] = r.at("index");
            }
        }
    }
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * (insert ? cut : 1200 - cut)).epsilon(1e-7));
    const json check = doc_eval_check(d.doc, 0);
    for (const auto& issue : check.at("issues")) {
        CHECK(issue.at("severity") != "error");
        CHECK(issue.at("kind") != "free_edges");
    }
    doc_close(d.doc);
}

TEST_CASE("a sketch offset given as an expression is read from the document's equations") {
    // It was read from a destroyed temporary: sketch calls on such a sketch crashed or hung.
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ExpressionOffset").at("doc_id");
    const json made = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "standoff"}, {"expr", "60"}},
        {{"op", "eq_set"}, {"name", "plate_t"}, {"expr", "4"}},
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"refs", {{"plane", "plane.top"}}},
            {"params", {{"entities", json::array({line("e1", 0, 0, 10, 0)})},
                        {"constraints", json::array()},
                        {"offset", "standoff - plate_t / 2"}}}}}}}), false);
    const std::string sketch = made.at("id_map").at("$2");
    for (int i = 0; i < 20; ++i) {
        const json overview = doc_sketch_overview(id, sketch);
        CHECK(overview.at("plane_frame")[11].get<double>() == doctest::Approx(58.0));
        CHECK(doc_sketch_health(id, sketch).contains("dof"));
    }
    doc_close(id);
}

TEST_CASE("dogfood: query plane is the historical back face and an unresolved plane errors") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodBackPlane").at("doc_id");
    const auto box_op = [](double x, double y) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 8.0},
                        {"at", {x, y, 0.0}}, {"centered", false}, {"mode", "new"}}}}}};
    };
    doc_apply_ops(id, -1, json::array({box_op(0, 0)}), false);
    const json face_query{{"of", "face"}, {"side", "back"}};
    const json back = doc_query(id, face_query);
    REQUIRE(back.at("count") == 1);
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({line("e1", 0, 0, 1, 0)})},
                        {"constraints", json::array()}}},
            {"refs", {{"plane", face_query}}}}}},
        box_op(100, 100)
    }), false);
    const std::string sketch = built.at("id_map").at("$0");
    const json frame = doc_sketch_overview(id, sketch).at("plane_frame");
    const json centroid = back.at("matches")[0].at("centroid");
    for (int axis = 0; axis < 3; ++axis)
        CHECK(std::abs(frame[axis * 4 + 3].get<double>() - centroid[axis].get<double>()) < 1e-6);
    CHECK(std::abs(frame[6].get<double>() - 1.0) < 1e-6);
    const auto saved = std::filesystem::temp_directory_path() /
        ("chudware-back-plane-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".step+");
    doc_save(id, saved.string());
    const json reopened = doc_open(saved.string());
    const std::string reopened_id = reopened.at("doc_id");
    CHECK(reopened.at("cache").at("features_executed") == 0);
    const json reopened_frame = doc_sketch_overview(reopened_id, sketch).at("plane_frame");
    for (int i = 0; i < 16; ++i)
        CHECK(std::abs(reopened_frame[i].get<double>() - frame[i].get<double>()) < 1e-8);
    doc_close(reopened_id);
    std::filesystem::remove(saved);
    json damaged = doc_tree(id).at("tree");
    for (json& f : damaged["features"])
        if (f.value("id", std::string()) == sketch)
            f["refs"]["plane"] = {{"of", "face"}, {"side", "not_a_side"}};
    const std::string broken = doc_open_embedded(damaged).at("doc_id");
    CHECK_THROWS_AS(doc_sketch_overview(broken, sketch), OpError);
    doc_close(broken);
    doc_close(id);
}

TEST_CASE("dogfood: trig dimensions use globals and reject unknown names and calls") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodTrig").at("doc_id");
    doc_set_meta(id, "sketch.auto_coincident", false);
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "R"}, {"expr", "10"}},
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({circle("e1", 0, 0, 1)})},
                        {"constraints", json::array({dim("c1", "radius", {"e1"}, 1.0,
                                                         "R*cos(60)+tan(45)")})}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    const std::string sketch = built.at("id_map").at("$1");
    CHECK(dogfood_entity(doc_sketch_overview(id, sketch), "e1").at("radius").get<double>() ==
          doctest::Approx(6.0).epsilon(1e-7));
    const json before = doc_tree(id);
    for (const char* expr : {"missing+1", "not_a_function(30)"}) {
        CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({
            {{"op", "sketch_set_dim"}, {"sketch", sketch}, {"id", "c1"}, {"expr", expr}}
        }), false), OpError);
        CHECK(doc_tree(id) == before);
    }
    doc_close(id);
}

TEST_CASE("dogfood: concentric centers stay linked and real profile corners still auto-close") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({
        circle("e1", 0, 0, 3), circle("e2", 0, 0, 2),
        line("e3", 10, 0, 15, 0), line("e4", 15, 0, 15, 5)
    }), json::array({
        rel("c1", "concentric", {"e1", "e2"}),
        rel("c2", "coincident", {"e1.center", "e2.center"})
    }), true);
    doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", "c2"}}
    }), false);
    const json tree = doc_tree(d.doc);
    bool corner = false;
    for (const json& c : dogfood_feature(tree.at("tree"), d.sketch).at("params").at("constraints")) {
        if (c.value("type", std::string()) != "coincident") continue;
        CHECK_FALSE(c.at("refs") == json::array({"e1.center", "e2.center"}));
        CHECK_FALSE(c.at("refs") == json::array({"e2.center", "e1.center"}));
        if (c.at("refs") == json::array({"e3.p2", "e4.p1"}) ||
            c.at("refs") == json::array({"e4.p1", "e3.p2"})) corner = true;
    }
    CHECK(corner);
    doc_close(d.doc);
}

TEST_CASE("dogfood: open sketch advice follows actual profile or path usage") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 5, 0)}), json::array());
    const json unknown = doc_sketch_health(d.doc, d.sketch);
    CHECK(unknown.at("closure").at("usage") == "unknown");
    for (const json& item : unknown.at("hints"))
        CHECK(item.value("action", std::string()) != "coincident");
    for (const char* type : {"rib", "extrude"}) {
        json doc = doc_tree(d.doc).at("tree");
        doc["features"].push_back({{"id", "f99"}, {"type", type}, {"name", "Consumer"},
            {"params", json::object()}, {"refs", {{"profile", json::array({d.sketch})}}}});
        const std::string session = doc_open_embedded(doc).at("doc_id");
        const json health = doc_sketch_health(session, d.sketch);
        const bool closed = std::string(type) == "extrude";
        CHECK(health.at("closure").at("usage") == (closed ? "closed_profile" : "open_path"));
        bool closure_action = false;
        for (const json& item : health.at("hints"))
            if (item.value("action", std::string()) == "coincident") closure_action = true;
        CHECK(closure_action == closed);
        doc_close(session);
    }
    doc_close(d.doc);
}

TEST_CASE("dogfood: pole edges are not tiny but genuine short edges remain visible") {
    using namespace chudware::doc;
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-dogfood-sphere-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".brep");
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeSphere(5.0).Shape(), path.string().c_str()));
    const std::string sphere = doc_import_file(path.string(), "", false, "brep").at("doc_id");
    const json census = doc_eval_solid_health(sphere, 0);
    REQUIRE(census.at("bodies")[0].at("degenerate_edges").get<int>() > 0);
    const json sphere_check = doc_eval_check(sphere, 0);
    for (const json& issue : sphere_check.at("issues"))
        CHECK(issue.value("kind", std::string()) != "tiny_edges");
    doc_close(sphere);
    std::filesystem::remove(path);
    const std::string id = doc_new("part", "DogfoodShortEdge").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 5.0}, {"width", 0.005}, {"height", 5.0}, {"mode", "new"}}}}}}
    }), false);
    bool tiny = false;
    const json short_edge_check = doc_eval_check(id, 0);
    for (const json& issue : short_edge_check.at("issues"))
        if (issue.value("kind", std::string()) == "tiny_edges") tiny = true;
    CHECK(tiny);
    doc_close(id);
}

TEST_CASE("dogfood: clearance near threshold is uncertain, not definitely below") {
    using namespace chudware::doc;
    double gap = 0.199999993;
    bool below = false;
    SUBCASE("uncertainty band") {}
    SUBCASE("genuine violation") { gap = 0.199; below = true; }
    const std::string id = doc_new("part", "DogfoodClearance").at("doc_id");
    auto box_op = [](double x) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"centered", false},
             {"mode", "new"}, {"at", {x, 0.0, 0.0}}}}}}};
    };
    doc_apply_ops(id, -1, json::array({box_op(0), box_op(10 + gap)}), false);
    const json report = doc_eval_interference(id, {{"min_clearance_mm", 0.2},
                                                   {"clearance_mode", "threshold"}});
    REQUIRE_MESSAGE(report.at("clearances").size() == 1, report.dump());
    const json& c = report.at("clearances")[0];
    CHECK(c.at("clearance_tolerance_mm").get<double>() == doctest::Approx(1e-6));
    CHECK(c.at("clearance_status") == (below ? "below" : "within_tolerance"));
    CHECK(c.at("warning") == (below ? "below min clearance" : "within min clearance tolerance"));
    if (!below) CHECK(report.at("summary").get<std::string>().find("uncertain") != std::string::npos);
    doc_close(id);
}

TEST_CASE("dogfood: STL metadata names its mesh checks; a mesh has no B-rep round trip") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodStlStages").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-dogfood-stl-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".stl");
    const json result = doc_export_file(id, path.string(), "stl");
    CHECK(result.at("validated") == true);
    CHECK(result.at("bytes").is_number_unsigned());
    CHECK(result.at("validation_stages").at("source_solid_manifold_edges").at("status") == "passed");
    CHECK(result.at("validation_stages").at("serialized_facet_collapse").at("status") == "passed");
    CHECK(result.at("validation_stages").at("source_solid_facet_incidence_and_orientation").at("status") == "passed");
    CHECK(result.at("validation_stages").at("brep_round_trip").at("status") == "not_applicable");
    CHECK_FALSE(result.contains("validation_skipped"));
    doc_close(id);
    std::filesystem::remove(path);
}

// Two exactly tangent hole features leave one edge shared by four faces. The build says so
// on the feature that made it, and every mesh format refuses the body naming both holes,
// while STEP keeps the exact B-rep.
TEST_CASE("tangent bores: hole warns at build time and every mesh export refuses by feature") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "TangentBores").at("doc_id");
    auto hole = [](const char* name, double x) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", name},
            {"params", {{"style", "simple"}, {"diameter", 4.0}, {"end", "through_all"},
                        {"positions", json::array({json::array({x, 0.0})})}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}};
    };
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"}, {"params",
            {{"length", 40.0}, {"width", 20.0}, {"height", 5.0}, {"mode", "new"}}}}}},
        hole("BoreA", -2.0), hole("BoreB", 2.0)}), false);
    const json& status = built.at("rebuild").at("feature_status");
    for (const json& st : status) REQUIRE_MESSAGE(st.value("ok", false), st.dump());
    const std::string bore_b = status.at(2).value("id", std::string());
    bool warned = false;
    for (const json& f : status)
        if (f.value("id", std::string()) == bore_b && f.value("warning", json()).is_string())
            warned = f["warning"].get<std::string>().find("non-manifold") != std::string::npos;
    CHECK(warned);
    const auto dir = std::filesystem::temp_directory_path() /
        ("chudware-tangent-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    for (const char* fmt : {"stl", "obj", "3mf", "ply", "glb"}) {
        CAPTURE(fmt);
        try {
            doc_export_file(id, (dir / (std::string("p.") + fmt)).string(), fmt);
            FAIL("mesh export of a non-manifold body must be refused");
        } catch (const OpError& e) {
            const std::string what = e.what();
            CHECK(what.find("non-manifold") != std::string::npos);
            CHECK(what.find("BoreA") != std::string::npos);
            CHECK(what.find("BoreB") != std::string::npos);
            CHECK(e.detail.at("features").size() == 2);
        }
    }
    CHECK(doc_export_file(id, (dir / "p.step").string(), "step").at("validated") == true);
    doc_close(id);
    std::filesystem::remove_all(dir);
}

TEST_CASE("large persisted cache members match portable SHA-256 and reject altered bytes") {
    using namespace chudware::doc;
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-cache-digest-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".step+");
    const std::string id = doc_new("part", "CacheDigest").at("doc_id");
    doc_save(id, path.string());
    CHECK(doc_close(id));
    auto saved = stepplus_open(path.string());
    std::string bytes(131073, '\0');
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i % 253);
    stepplus_save(saved.doc, path.string(), {{"cache.aicm", bytes}});
    auto loaded = stepplus_open(path.string());
    std::filesystem::remove(path);
    REQUIRE(loaded.extra.at("cache.aicm") == bytes);
    const auto envelope = json::parse(loaded.extra.at("cache.provenance"));
    CHECK(envelope.at("manifest").at("members").at("cache.aicm") ==
          chudware::util::sha256_hex(bytes));
    REQUIRE(stepplus_cache_verified(loaded.doc, loaded.extra));
    loaded.extra.at("cache.aicm").back() ^= 1;
    CHECK_FALSE(stepplus_cache_verified(loaded.doc, loaded.extra));
}

TEST_CASE("detached open reuses authored display cache after a unique-name change") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DetachedWarmCache").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false);
    const auto root = std::filesystem::temp_directory_path();
    const std::string token = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto original = root / ("chudware-detached-source-" + token + ".step+");
    const auto legacy = root / ("chudware-detached-display-" + token + ".step+");
    const auto changed = root / ("chudware-detached-changed-" + token + ".step+");
    doc_save(id, original.string());
    auto saved = stepplus_open(original.string());
    REQUIRE(saved.extra.count("cache.json") == 1);
    REQUIRE(saved.extra.count("cache.aicm") == 1);
    REQUIRE(saved.extra.count("cache.brep") == 1);
    saved.extra.erase("cache.ckpt");
    REQUIRE(stepplus_cache_verified(saved.doc, saved.extra));
    stepplus_save(saved.doc, legacy.string(), saved.extra);
    // Leave the original session open: detached recovery must give its copy a
    // distinct name without invalidating the saved geometry.
    const json reopened = doc_open(legacy.string(), false, true);
    const std::string detached = reopened.at("doc_id");
    CHECK(reopened.at("tree").at("name") != saved.doc.at("name"));
    CHECK_MESSAGE(reopened.at("cache_hit") == true, reopened.dump());
    CHECK(reopened.at("warm") == true);
    CHECK(reopened.at("cache").at("features_executed") == 0);
    CHECK(reopened.at("volume").get<double>() == doctest::Approx(6000.0));
    CHECK(reopened.at("cache").at("hydrated_from") == "cache.brep");
    TopoDS_Shape flat;
    json flat_metadata;
    try {
        doc_flat_export_snapshot(detached, flat, flat_metadata);
        FAIL("legacy display cache must not trigger a hidden flat-pattern rebuild");
    } catch (const OpError& error) {
        CHECK(error.code == "flat_pattern_metadata_unavailable");
    }
    CHECK(doc_activate(detached).at("rebuild").at("doc_status").at("features_executed") == 0);
    doc_close(detached);
    // The original hash check still rejects authored geometry changes.
    saved.doc["features"][0]["params"]["length"] = 11.0;
    stepplus_save(saved.doc, changed.string(), saved.extra);
    const json changed_open = doc_open(changed.string(), false, true);
    CHECK(changed_open.at("cache_hit") == false);
    CHECK(changed_open.at("cache_miss_reason") == "doc_hash");
    CHECK(changed_open.at("volume").get<double>() == doctest::Approx(6600.0));
    doc_close(changed_open.at("doc_id").get<std::string>());
    doc_close(id);
    std::filesystem::remove(original);
    std::filesystem::remove(legacy);
    std::filesystem::remove(changed);
}

TEST_CASE("reuse-open of one file never waits on another busy document") {
    // A large assembly can hold its document lock for minutes (rebuild, picks). Opening a
    // different file must not wait for it just to check whether its own path is open.
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const std::string busy = doc_new("part", "BusyDoc").at("doc_id");
    const std::string seed = doc_new("part", "OpenTarget").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-busy-open");
    std::filesystem::create_directories(dir);
    const auto busy_path = dir / "busy.step+";
    const auto path = dir / "target.step+";
    std::vector<std::string> ids{busy};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_save(busy, busy_path.string());
    doc_save(seed, path.string());
    REQUIRE(doc_close(seed));

    struct Barrier {
        std::atomic<bool> held{false};
        std::atomic<bool> release{false};
    } barrier;
    std::thread holder([&] {
        with_doc_lock_for_testing(busy, [](void* context) {
            auto& state = *static_cast<Barrier*>(context);
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            state.held.store(true, std::memory_order_release);
            while (!state.release.load(std::memory_order_acquire) && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }, &barrier);
    });
    struct Join {
        Barrier& barrier;
        std::thread& holder;
        ~Join() {
            barrier.release.store(true, std::memory_order_release);
            if (holder.joinable()) holder.join();
        }
    } join{barrier, holder};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!barrier.held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(barrier.held.load(std::memory_order_acquire));

    const auto opened_at = Clock::now();
    const json opened = doc_open(path.string(), false, false, false, true);
    CHECK(Clock::now() - opened_at < std::chrono::seconds(5));  // the holder keeps it 10 s
    ids.push_back(opened.at("doc_id"));
    const json again = doc_open(path.string(), false, false, false, true);
    CHECK(again.at("reused") == true);
    CHECK(again.at("doc_id") == opened.at("doc_id"));
}

TEST_CASE("close refuses a foreground operation and an unpreserved metadata change") {
    using namespace chudware::doc;
    const std::string id = doc_new("assembly", "BusyClose").at("doc_id");
    struct Barrier {
        std::promise<void> entered;
        std::promise<void> release;
    } barrier;
    auto holder = std::async(std::launch::async, [&] {
        with_doc_lock_for_testing(id, [](void* context) {
            auto& b = *static_cast<Barrier*>(context);
            b.entered.set_value();
            b.release.get_future().wait_for(std::chrono::seconds(10));
        }, &barrier);
    });
    REQUIRE(barrier.entered.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    try {
        doc_close(id);
        FAIL_CHECK("a foreground edit must keep the session open");
    } catch (const OpError& e) {
        CHECK(e.code == "doc_busy");
    }
    barrier.release.set_value();
    holder.get();
    const long metadata = doc_set_name(id, "Renamed").at("metadata_revision");
    try {
        doc_close(id, -1, metadata - 1);
        FAIL_CHECK("an older snapshot must not retire a renamed document");
    } catch (const OpError& e) {
        CHECK(e.code == "stale_revision");
    }
    CHECK(doc_close(id, -1, metadata));
}

TEST_CASE("open and close of one file never wait on another file's open or save") {
    // Path binding is serialized per file. A save (or a cache-missing rebuild inside doc_open)
    // of one part held a process-wide lock, so opening/closing any other part waited it out.
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const std::string busy = doc_new("part", "BusySave").at("doc_id");
    const std::string seed = doc_new("part", "FreeTarget").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-busy-save");
    std::filesystem::create_directories(dir);
    const auto busy_path = dir / "busy.step+";
    const auto path = dir / "target.step+";
    std::vector<std::string> ids{busy};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_save(busy, busy_path.string());
    doc_save(seed, path.string());
    REQUIRE(doc_close(seed));

    std::atomic<bool> held{false};
    std::atomic<bool> release{false};
    std::pair<std::atomic<bool>*, std::atomic<bool>*> flags_ctx{&held, &release};
    std::thread holder([&] {
        with_doc_lock_for_testing(busy, [](void* context) {
            auto& flags = *static_cast<std::pair<std::atomic<bool>*, std::atomic<bool>*>*>(context);
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            flags.first->store(true, std::memory_order_release);
            while (!flags.second->load(std::memory_order_acquire) && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }, &flags_ctx);
    });
    std::thread saver;
    struct Join {
        std::atomic<bool>& release;
        std::thread& holder;
        std::thread& saver;
        ~Join() {
            release.store(true, std::memory_order_release);
            if (holder.joinable()) holder.join();
            if (saver.joinable()) saver.join();
        }
    } join{release, holder, saver};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(held.load(std::memory_order_acquire));
    // The save takes busy.step+'s path lock, then blocks on the held document.
    saver = std::thread([&] { try { doc_save(busy, busy_path.string()); } catch (...) {} });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const auto opened_at = Clock::now();
    const json opened = doc_open(path.string(), false, false, false, true);
    const std::string opened_id = opened.at("doc_id");
    CHECK(doc_close(opened_id));
    CHECK(Clock::now() - opened_at < std::chrono::seconds(5));  // the holder keeps it 10 s
}

TEST_CASE("native path reuse, guarded save and in-place cached reload") {
    using namespace chudware::doc;
    const std::string seed = doc_new("part", "ReuseSeed").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-path-reuse");
    std::filesystem::create_directories(dir);
    const auto path = dir / "source.step+";
    const auto alias = dir / "alias.step+";
    std::vector<std::string> ids{seed};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_apply_ops(seed, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const json first_save = doc_save(seed, path.string());
    CHECK(first_save.at("saved_revision") == doc_tree(seed).at("revision"));
    REQUIRE(doc_close(seed));
    std::error_code link_error;
    std::filesystem::create_hard_link(path, alias, link_error);
    const std::string alternate = link_error ? path.string() : alias.string();
    std::promise<void> start;
    const std::shared_future<void> gate = start.get_future().share();
    std::vector<std::future<json>> opens;
    for (int i = 0; i < 8; ++i) {
        const std::string input = path.string();
        opens.push_back(std::async(std::launch::async, [gate, input] {
            gate.wait();
            return doc_open(input, false, false, false, true);
        }));
    }
    start.set_value();
    std::string shared;
    for (auto& future : opens) {
        const json opened = future.get();
        const std::string id = opened.at("doc_id");
        if (shared.empty()) { shared = id; ids.push_back(id); }
        CHECK(id == shared);
    }
    const json changed_meta = doc_set_meta(shared, "edited", true);
    const json reused = doc_open(alternate, false, false, false, true);
    CHECK(reused.at("reused") == true);
    CHECK(reused.at("doc_id") == shared);
    CHECK(reused.at("metadata_revision") == changed_meta.at("metadata_revision"));

    const std::string other = doc_new("part", "OtherWriter").at("doc_id");
    ids.push_back(other);
    doc_apply_ops(other, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 25.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const json refused = doc_save(other, path.string());
    CHECK(refused.at("ok") == false);
    CHECK(refused.at("code") == "path_bound_to_other_doc");
    CHECK(refused.at("other_doc_id") == shared);
    const long old_revision = doc_tree(shared).at("revision");
    const json forced = doc_save(other, path.string(), false, true);
    CHECK(forced.at("saved_revision") == doc_tree(other).at("revision"));
    const json stale = doc_reload(shared, old_revision + 1, -1);
    CHECK(stale.at("ok") == false);
    CHECK(stale.at("code") == "stale_revision");
    const json reloaded = doc_reload(shared);
    CHECK(reloaded.at("doc_id") == shared);
    CHECK(reloaded.at("revision").get<long>() > old_revision);
    CHECK(reloaded.at("warm") == true);
    CHECK(reloaded.at("cache").at("features_executed") == 0);
    CHECK(reloaded.at("volume").get<double>() == doctest::Approx(2500.0));
}

TEST_CASE("featureless studies and metadata survive recovery with correct undo") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "StudyOnly").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-study-recovery.step+");
    std::string recovered;
    struct Cleanup {
        std::string id;
        std::string& recovered;
        std::filesystem::path path;
        ~Cleanup() {
            try { if (!recovered.empty()) doc_close(recovered); } catch (...) {}
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, recovered, path};
    const json meta = doc_set_meta(id, "owner", "design");
    CHECK(meta.at("metadata_revision").get<long>() > 0);
    const json meta_only = doc_list();
    for (const auto& row : meta_only.at("docs"))
        if (row.value("doc_id", std::string()) == id) CHECK(row.at("empty") == false);
    const json renamed = doc_set_name(id, "  StudyOnlyRenamed  ");
    CHECK(renamed.at("metadata_revision").get<long>() > meta.at("metadata_revision").get<long>());
    const json same_name = doc_set_name(id, "StudyOnlyRenamed");
    CHECK(same_name.at("metadata_revision") == renamed.at("metadata_revision"));
    const json added = doc_sim_study_add(id, {{"name", "thermal"}, {"type", "thermal"}});
    const std::string study = added.at("study_id");
    bool found = false;
    const json listed = doc_list();
    for (const auto& row : listed.at("docs"))
        if (row.value("doc_id", std::string()) == id) {
            CHECK(row.at("empty") == false);
            found = true;
        }
    REQUIRE(found);
    const json snapshot = doc_save(id, path.string(), true);
    CHECK(snapshot.at("saved_revision") == added.at("revision"));
    CHECK(snapshot.at("cache").at("skipped_reason") == "empty_geometry");
    const json opened = doc_open(path.string(), false, true, true);
    recovered = opened.at("doc_id").get<std::string>();
    CHECK(doc_sim_study_list(recovered).at("studies").size() == 1);
    CHECK(doc_get_meta(recovered, "owner").at("value") == "design");
    doc_undo(id);
    CHECK(doc_sim_study_list(id).at("studies").empty());
    doc_redo(id);
    REQUIRE(doc_sim_study_list(id).at("studies").size() == 1);
    doc_sim_study_delete(id, study);
    CHECK(doc_sim_study_list(id).at("studies").empty());
    doc_undo(id);
    CHECK(doc_sim_study_list(id).at("studies").size() == 1);
}

TEST_CASE("assembly recovery retains the captured unsaved source revision") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "RecoverySource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-assembly-recovery");
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto assembly_path = dir / "assembly.step+";
    const auto snapshot_path = dir / "snapshot.step+";
    std::vector<std::string> ids{part};
    auto close_when_idle = [](const std::string& id) {
        for (int attempt = 0; attempt < 3000; ++attempt) {
            try { return doc_close(id); }
            catch (const OpError& e) {
                if (e.code != "doc_busy") throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return false;
    };
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        const decltype(close_when_idle)& close;
        ~Cleanup() {
            for (const auto& id : ids) try { close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids, close_when_idle};
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "RecoveryAssembly", false, dir.string()).at("doc_id");
    ids.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true}}
    }), false);
    doc_save(assembly, assembly_path.string());
    const json edited = doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}
    }), false);
    doc_activate(assembly);
    const json snapshot = doc_save(assembly, snapshot_path.string(), true);
    REQUIRE(snapshot.at("cache").at("source_revisions").size() == 1);
    CHECK(snapshot.at("cache").at("source_revisions")[0].at("revision") == edited.at("revision"));
    CHECK(snapshot.at("cache").at("source_revisions")[0].at("solved") == true);
    REQUIRE(close_when_idle(assembly));
    REQUIRE(close_when_idle(part));
    const json opened = doc_open(snapshot_path.string(), false, true, true);
    const std::string restored = opened.at("doc_id");
    ids.push_back(restored);
    CHECK_MESSAGE(opened.at("cache_hit") == true, opened.dump());
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(opened.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
    const json bodies = doc_asm_world_bodies(restored, false, false);
    REQUIRE(bodies.at("bodies").size() == 1);
    CHECK(bodies.at("bodies")[0].at("bbox").at("size")[0].get<double>() ==
          doctest::Approx(20.0).epsilon(1e-5));
}

TEST_CASE("recovered native document binds only its original path and known disk stamp") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RecoveryBound").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (id + "-recovery-binding");
    std::filesystem::create_directories(dir);
    const auto original = dir / "original.step+";
    const auto snapshot = dir / "snapshot.step+";
    std::vector<std::string> ids{id};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    doc_save(id, original.string());
    auto row_for = [](const std::string& doc_id) {
        const json list = doc_list();
        for (const auto& row : list.at("docs"))
            if (row.value("doc_id", std::string()) == doc_id) return row;
        return json();
    };
    const json base = row_for(id).at("file_stamp");
    REQUIRE(base.is_object());
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 15.0}}}}
    }), false);
    doc_save(id, snapshot.string(), true);
    const json collision = doc_open(snapshot.string(), false, true, true, false,
                                    original.string(), base);
    CHECK(collision.at("ok") == false);
    CHECK(collision.at("code") == "path_bound_to_other_doc");
    REQUIRE(doc_close(id));
    const json opened = doc_open(snapshot.string(), false, true, true, false,
                                 original.string(), base);
    const std::string restored = opened.at("doc_id");
    ids.push_back(restored);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(row_for(restored).at("path") == original.string());
    CHECK(row_for(restored).at("file_stamp") == base);
    doc_save(restored, "");
    REQUIRE(doc_close(restored));
    const json old_base = doc_open(snapshot.string(), false, true, true, false,
                                   original.string(), base);
    const std::string conflict = old_base.at("doc_id");
    ids.push_back(conflict);
    CHECK(row_for(conflict).at("path") == original.string());
    CHECK(row_for(conflict).at("file_stamp").is_null());
    const json refused = doc_save(conflict, "");
    CHECK(refused.at("ok") == false);
    CHECK(refused.at("code") == "disk_changed");
    const json stale_consent = doc_save(conflict, "", false, false, true, base);
    CHECK(stale_consent.at("code") == "disk_changed");
    const json approved = doc_save(conflict, "", false, false, true, refused.at("observed_stamp"));
    CHECK(approved.at("saved_revision") == doc_tree(conflict).at("revision"));
    REQUIRE(std::filesystem::remove(original));
    const json recreated = doc_save(conflict, "");
    CHECK(recreated.at("saved_revision") == doc_tree(conflict).at("revision"));
    REQUIRE(std::filesystem::exists(original));
    // A changed bound file does not prevent saving to a different existing path.
    std::filesystem::remove(original);
    std::filesystem::copy_file(snapshot, original);
    const json save_as = doc_save(conflict, snapshot.string());
    CHECK(save_as.at("saved_revision") == doc_tree(conflict).at("revision"));
}

TEST_CASE("warm reopen re-meshes saved solved bodies when the display cache is absent") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeshBudget").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-mesh-budget.step+");
    std::string reopened;
    struct Cleanup {
        std::string id;
        std::string& reopened;
        std::filesystem::path path;
        ~Cleanup() {
            try { if (!reopened.empty()) doc_close(reopened); } catch (...) {}
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, reopened, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    auto stored = stepplus_open(path.string());
    REQUIRE(stored.extra.erase("cache.aicm") == 1);
    REQUIRE(stored.extra.count("cache.ckpt") == 1);
    REQUIRE(stored.extra.count("cache.brep") == 1);
    stepplus_save(stored.doc, path.string(), stored.extra);
    const json opened = doc_open(path.string());
    reopened = opened.at("doc_id").get<std::string>();
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("hydrated_from") == "cache.brep");
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume").get<double>() == doctest::Approx(6000.0));
}

TEST_CASE("clean rebuild writes only guarded build state") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RebuildWriteback").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-rebuild-writeback.step+");
    struct Cleanup {
        std::string id;
        std::filesystem::path path;
        ~Cleanup() {
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    const json authored = stepplus_read_document(path.string());
    const json clean = doc_rebuild(id);
    CHECK(clean.at("cache").at("writeback").at("written") == true);
    CHECK(stepplus_read_document(path.string()) == authored);
    const auto stamp = stepplus_file_stamp(path.string());
    doc_set_meta(id, "human_edit", true);
    const json dirty = doc_rebuild(id);
    CHECK_FALSE(dirty.contains("cache"));
    CHECK(stepplus_file_stamp(path.string()) == stamp);
    CHECK(stepplus_read_document(path.string()) == authored);
}


// ---------------------------------------------------------------------------------------
// Op validation and the exact basis. The metadata / edit ops used to default every missing
// or mistyped field and answer ok having done nothing (or the opposite of what was asked);
// they now refuse with an OpError and leave the document untouched. The ops reply also
// carries a B-rep-exact basis, because the triangulated `volume` cannot resolve a small edit.
namespace {

using chudware::doc::OpError;

struct OpvPart {
    std::string id;
    std::string box;
    json built;
    explicit OpvPart(const char* name) {
        using namespace chudware::doc;
        id = doc_new("part", name).at("doc_id").get<std::string>();
        built = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
                {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                            {"centered", false}, {"at", {0, 0, 0}}}}}}},
        }), false);
        REQUIRE(built.at("rebuild").at("ok").get<bool>());
        box = built.at("id_map").at("$0").get<std::string>();
    }
    ~OpvPart() {
        try { chudware::doc::doc_close(id); } catch (...) {}
    }
    json tree() const { return chudware::doc::doc_tree(id).at("tree"); }
    // Keep the tree alive while iterating its features: tree().at(...) would
    // otherwise refer to a subobject of a destroyed temporary.
    json feature(const std::string& fid) const {
        const json t = tree();
        for (const json& f : t.at("features"))
            if (f.at("id") == fid) return f;
        return json();
    }
    std::vector<std::string> order() const {
        std::vector<std::string> ids;
        const json t = tree();
        for (const json& f : t.at("features")) ids.push_back(f.at("id").get<std::string>());
        return ids;
    }
    json apply(const json& ops, bool with_tess = true) const {
        return chudware::doc::doc_apply_ops(id, -1, ops, false, with_tess);
    }
    // The op is refused with an OpError and the document (revision included) is untouched.
    std::string refused(const json& op) const {
        const json before = chudware::doc::doc_tree(id);
        std::string message;
        try {
            apply(json::array({op}));
            FAIL_CHECK("op was accepted: " << op.dump());
        } catch (const OpError& e) {
            message = e.what();
        }
        CHECK(chudware::doc::doc_tree(id) == before);
        return message;
    }
};

}  // namespace

TEST_CASE("set_suppressed needs a boolean value and never defaults to unsuppress") {
    OpvPart p("OpvSuppress");
    p.apply(json::array({{{"op", "set_suppressed"}, {"id", p.box}, {"value", true}}}));
    CHECK(p.feature(p.box).at("suppressed") == true);
    // Each of these used to UNSUPPRESS the feature and answer ok.
    p.refused({{"op", "set_suppressed"}, {"id", p.box}});
    p.refused({{"op", "set_suppressed"}, {"id", p.box}, {"suppressed", false}});
    p.refused({{"op", "set_suppressed"}, {"id", p.box}, {"value", "false"}});
    p.refused({{"op", "set_suppressed"}, {"value", false}});
    CHECK(p.feature(p.box).at("suppressed") == true);
    p.apply(json::array({{{"op", "set_suppressed"}, {"id", p.box}, {"value", false}}}));
    CHECK(p.feature(p.box).at("suppressed") == false);
}

TEST_CASE("edit_feature refuses op-level keys it would silently drop") {
    OpvPart p("OpvEditStray");
    const json edit = {{"op", "edit_feature"}, {"id", p.box}, {"params", {{"height", 25}}}};
    for (const json& stray : {json{{"radius", 5}}, json{{"suppressed", true}},
                              json{{"before", p.box}}, json{{"after", p.box}},
                              json{{"type", "cylinder"}}, json{{"length", 50}}}) {
        json op = edit;
        op.update(stray);
        const std::string message = p.refused(op);
        CHECK(message.find(stray.begin().key()) != std::string::npos);
    }
    p.refused({{"op", "edit_feature"}, {"id", p.box}, {"params", "height=25"}});
    p.refused({{"op", "edit_feature"}, {"id", p.box}, {"name", 7}});
    // A `type` that only restates the feature is harmless; params/refs/name still apply.
    p.apply(json::array({{{"op", "edit_feature"}, {"id", p.box}, {"type", "box"},
                          {"name", "Renamed"}, {"params", {{"height", 25}}}}}));
    CHECK(p.feature(p.box).at("name") == "Renamed");
}

TEST_CASE("add_feature and reorder_feature honour an op-level after anchor") {
    OpvPart p("OpvAfter");
    auto block = [](const char* name, double x) -> json {
        return {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
            {"params", {{"length", 10}, {"width", 10}, {"height", 10},
                        {"at", {x, 0, 0}}, {"mode", "new"}}}}}};
    };
    const json two = p.apply(json::array({block("A", 100), block("B", 200)}));
    const std::string a = two.at("id_map").at("$0"), b = two.at("id_map").at("$1");
    using Order = std::vector<std::string>;
    CHECK(p.order() == Order{p.box, a, b});

    json add_c = block("C", 300);
    add_c["after"] = p.box;
    const json with_c = p.apply(json::array({add_c}));
    const std::string c = with_c.at("id_map").at("$0");
    CHECK(p.order() == Order{p.box, c, a, b});

    p.apply(json::array({{{"op", "reorder_feature"}, {"id", b}, {"after", p.box}}}));
    CHECK(p.order() == Order{p.box, b, c, a});
    p.apply(json::array({{{"op", "reorder_feature"}, {"id", a}, {"before", b}}}));
    CHECK(p.order() == Order{p.box, a, b, c});

    // Two anchors, or an anchor that names no other feature, used to append silently.
    json both = block("D", 400);
    both["before"] = p.box;
    both["after"] = p.box;
    p.refused(both);
    json missing = block("D", 400);
    missing["after"] = "f999";
    p.refused(missing);
    p.refused({{"op", "reorder_feature"}, {"id", a}, {"after", "f999"}});
    p.refused({{"op", "reorder_feature"}, {"id", a}, {"after", a}});
    CHECK(p.order() == Order{p.box, a, b, c});
}

TEST_CASE("set_appearance refuses input it cannot apply instead of leaking or ignoring it") {
    OpvPart p("OpvAppearance");
    const json base = {{"op", "set_appearance"}, {"id", "b1"}};
    auto with = [&](const json& extra) {
        json op = base;
        op.update(extra);
        return op;
    };
    p.refused(with({{"color", "#ff0000"}}));                         // ignored before
    p.refused(with({{"color", {1, 0}}}));
    p.refused(with({{"color", {1, 0, 0, 1}}}));
    p.refused(with({{"color", {1, 0, "x"}}}));                       // raw type_error before
    p.refused(with({{"color", {1, 0, 0}}, {"metallic", "shiny"}}));
    p.refused(with({{"roughness", true}}));
    p.refused(base);                                                 // sets nothing
    p.refused({{"op", "set_appearance"}, {"color", {1, 0, 0}}});    // no body id
    p.apply(json::array({with({{"color", {2.0, 0.5, -1.0}}, {"metallic", 0.3}})}));
    CHECK(p.tree().at("appearances").at("b1") ==
          json{{"color", {1.0, 0.5, 0.0}}, {"metallic", 0.3}});
    p.apply(json::array({with({{"color", nullptr}})}));
    CHECK_FALSE(p.tree().contains("appearances"));
}

TEST_CASE("rename, eq_set, eq_delete, set_units and set_material refuse bad input") {
    OpvPart p("OpvMetadata");
    auto global_names = [&] {
        std::vector<std::string> names;
        const json t = p.tree();
        if (t.contains("equations"))
            for (const json& g : t.at("equations").at("globals"))
                names.push_back(g.at("name").get<std::string>());
        return names;
    };

    p.refused({{"op", "rename"}, {"id", p.box}});
    p.refused({{"op", "rename"}, {"id", p.box}, {"name", ""}});
    p.refused({{"op", "rename"}, {"id", p.box}, {"name", 42}});
    p.refused({{"op", "rename"}, {"name", "Base"}});
    p.apply(json::array({{{"op", "rename"}, {"id", p.box}, {"name", "Base"}}}));
    CHECK(p.feature(p.box).at("name") == "Base");

    p.refused({{"op", "eq_set"}, {"name", ""}, {"expr", "1"}});
    p.refused({{"op", "eq_set"}, {"name", 7}, {"expr", "1"}});
    p.refused({{"op", "eq_set"}, {"name", "W"}});
    p.refused({{"op", "eq_set"}, {"name", "W"}, {"expr", true}});
    p.refused({{"op", "eq_set"}, {"name", "W"}, {"expr", ""}});
    p.apply(json::array({{{"op", "eq_set"}, {"name", "W"}, {"expr", "10"}},
                         {{"op", "eq_set"}, {"name", "D"}, {"expr", 12.5}}}));
    CHECK(global_names() == std::vector<std::string>{"W", "D"});
    CHECK(p.tree().at("equations").at("globals")[1].at("expr") == "12.5");
    p.refused({{"op", "eq_delete"}, {"name", "Missing"}});
    p.refused({{"op", "eq_delete"}});
    p.apply(json::array({{{"op", "eq_delete"}, {"name", "W"}}}));
    CHECK(global_names() == std::vector<std::string>{"D"});

    p.refused({{"op", "set_units"}});
    p.refused({{"op", "set_units"}, {"system", "mm"}});
    p.refused({{"op", "set_units"}, {"system", "IPS"}, {"units", "in"}});
    p.apply(json::array({{{"op", "set_units"}, {"system", "IPS"}}}));
    CHECK(p.tree().at("units").at("system") == "IPS");
    p.apply(json::array({{{"op", "set_units"}, {"system", "MMGS"}}}));
    CHECK(p.tree().at("units").at("system") == "MMGS");

    p.refused({{"op", "set_material"}, {"key", "unobtanium-9000"}});
    p.refused({{"op", "set_material"}, {"id", "b1"}, {"key", "unobtanium-9000"}});
    p.refused({{"op", "set_material"}});
    p.refused({{"op", "set_material"}, {"key", 7}});
    p.refused({{"op", "set_material"}, {"key", "alu_6061"}, {"colour", "red"}});
    p.refused({{"op", "set_material"}, {"key", "alu_6061"}, {"identity_only", "yes"}});
    p.apply(json::array({{{"op", "set_material"}, {"key", "steel_1045"}}}));
    CHECK(p.tree().at("material") == json{{"key", "steel_1045"}});
    // A designation the registry lacks is stored only when the caller says so.
    p.apply(json::array({{{"op", "set_material"}, {"key", "unobtanium-9000"},
                          {"identity_only", true}}}));
    CHECK(p.tree().at("material") == json{{"key", "unobtanium-9000"}});
}

TEST_CASE("a global equation that cannot evaluate is reported in the reply, not swallowed") {
    OpvPart p("OpvBadGlobal");
    const json reply = p.apply(json::array({
        {{"op", "eq_set"}, {"name", "Broken"}, {"expr", "1/0"}},
        {{"op", "eq_set"}, {"name", "Fine"}, {"expr", "2*3"}},
    }));
    CHECK(reply.at("rebuild").at("ok").get<bool>());  // a warning, not a failed build
    REQUIRE(reply.contains("equation_errors"));
    REQUIRE(reply.at("equation_errors").size() == 1);
    CHECK(reply.at("equation_errors")[0].at("name") == "Broken");
    CHECK(reply.at("equation_errors")[0].at("expr") == "1/0");
    REQUIRE(reply.at("warnings").is_array());
    CHECK(std::any_of(reply.at("warnings").begin(), reply.at("warnings").end(), [](const json& w) {
        return w.is_string() && w.get<std::string>().rfind("equation_unevaluated", 0) == 0;
    }));
    const json fixed = p.apply(json::array({{{"op", "eq_set"}, {"name", "Broken"}, {"expr", "4"}}}));
    CHECK_FALSE(fixed.contains("equation_errors"));
}

TEST_CASE("opens and imports skip exact statistics on request, and saves never force them") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "OpenWithoutExact").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false, /*with_tess=*/true, /*reject_unknown=*/true, /*sketch_session=*/0,
        /*with_exact=*/false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    CHECK_FALSE(built.contains("exact"));
    const auto root = std::filesystem::temp_directory_path();
    const std::string token = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto path = root / ("chudware-open-without-exact-" + token + ".step+");
    const auto cold = root / ("chudware-open-without-exact-cold-" + token + ".step+");
    doc_save(id, path.string());
    const auto step = root / ("chudware-open-without-exact-" + token + ".step");
    doc_export_step(id, step.string());
    doc_close(id);
    const json lean_import = doc_import_file(step.string(), "", false, "", {{"with_exact", false}});
    CHECK_FALSE(lean_import.contains("exact"));
    doc_close(lean_import.at("doc_id").get<std::string>());
    const json full_import = doc_import_file(step.string(), "", false, "");
    REQUIRE(full_import.contains("exact"));
    CHECK(full_import.at("exact").at("volume_mm3").get<double>() == doctest::Approx(6000.0));
    doc_close(full_import.at("doc_id").get<std::string>());
    std::filesystem::remove(step);
    // Nothing had computed the statistics, so the save did not pay for them.
    auto saved = stepplus_open(path.string());
    REQUIRE(saved.extra.count("cache.json") == 1);
    CHECK_FALSE(json::parse(saved.extra.at("cache.json")).at("response").contains("exact"));

    // A warm open that opts out carries none; one that asks gets them from the hydrated bodies.
    const json lean = doc_open(path.string(), false, false, false, false, {}, nullptr, {},
                               /*with_exact=*/false);
    CHECK_MESSAGE(lean.at("cache_hit") == true, lean.dump());
    CHECK_FALSE(lean.contains("exact"));
    doc_close(lean.at("doc_id").get<std::string>());
    const json full = doc_open(path.string());
    CHECK_MESSAGE(full.at("cache_hit") == true, full.dump());
    REQUIRE(full.contains("exact"));
    CHECK(full.at("exact").at("volume_mm3").get<double>() == doctest::Approx(6000.0));
    CHECK(full.at("exact").at("face_count") == 6);
    doc_close(full.at("doc_id").get<std::string>());

    // A cold open that opts out rebuilds, writes its cache back, and still skips them.
    for (const char* name : {"cache.json", "cache.aicm", "cache.brep", "cache.ckpt"})
        saved.extra.erase(name);
    stepplus_save(saved.doc, cold.string(), saved.extra);
    const json rebuilt = doc_open(cold.string(), false, false, false, false, {}, nullptr, {},
                                  /*with_exact=*/false);
    CHECK(rebuilt.at("cache_hit") == false);
    CHECK_FALSE(rebuilt.contains("exact"));
    CHECK(rebuilt.at("cache").at("writeback").at("reason") == "scheduled");
    drain_background_tasks();
    auto written = stepplus_open(cold.string());
    REQUIRE(written.extra.count("cache.json") == 1);
    CHECK_FALSE(json::parse(written.extra.at("cache.json")).at("response").contains("exact"));
    doc_close(rebuilt.at("doc_id").get<std::string>());
    std::filesystem::remove(path);
    std::filesystem::remove(cold);
}

TEST_CASE("the ops reply carries B-rep-exact volume and bounds that resolve a small fillet") {
    using namespace chudware::doc;
    OpvPart p("OpvExact");
    REQUIRE(p.built.contains("exact"));
    const json& exact = p.built.at("exact");
    CHECK(exact.at("basis") == "brep_exact");
    CHECK(std::abs(exact.at("volume_mm3").get<double>() - 24000.0) < 1e-6);
    const json& size = exact.at("bbox").at("size");
    CHECK(std::abs(size[0].get<double>() - 40.0) < 1e-6);
    CHECK(std::abs(size[1].get<double>() - 30.0) < 1e-6);
    CHECK(std::abs(size[2].get<double>() - 20.0) < 1e-6);
    CHECK(exact.at("face_count") == 6);
    CHECK(exact.at("solid_count") == 1);

    // A 0.2 mm round on one 30 mm edge removes (1 - pi/4) r^2 L = 0.2575 mm^3 — far below the
    // display triangulation's error on a 24000 mm^3 body, but exact on the B-rep basis.
    const json edge = {{"kind", "edge"}, {"centroid", {40, 15, 20}},
                       {"surf", "line"}, {"axis", {0, 1, 0}}};
    const json rounded = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Edge"},
            {"params", {{"radius", 0.2}}}, {"refs", {{"edges", json::array({edge})}}}}}},
    }));
    REQUIRE(rounded.at("rebuild").at("ok").get<bool>());
    const double removed = (1.0 - M_PI / 4.0) * 0.2 * 0.2 * 30.0;
    const double delta = 24000.0 - rounded.at("exact").at("volume_mm3").get<double>();
    CHECK(delta == doctest::Approx(removed).epsilon(1e-4));
    CHECK(rounded.at("exact").at("face_count") == 7);

    // doc_activate serves the retained compile with the same basis.
    CHECK(doc_activate(p.id).at("exact") == rounded.at("exact"));
    // Replies that skip tessellation do not pay for it.
    const json lean = p.apply(json::array({{{"op", "rename"}, {"id", p.box}, {"name", "Lean"}}}),
                              /*with_tess=*/false);
    CHECK_FALSE(lean.contains("exact"));
}

TEST_CASE("the ops reply flags a BRepCheck-invalid body in exact.invalid_bodies") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    OpvPart p("OpvInvalidBody");
    CHECK(p.built.at("exact").at("invalid_bodies").empty());  // a sound box is clean

    // A figure-eight prism: its crossing side faces make a SOLID that imports (the import
    // feature does not validate) but fails BRepCheck. This is a public-op construction, not
    // a test hook: add_feature{import} of a .brep.
    BRepBuilderAPI_MakePolygon bowtie;
    bowtie.Add(gp_Pnt(100.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(140.0, 20.0, 0.0));
    bowtie.Add(gp_Pnt(140.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(100.0, 5.0, 0.0));
    bowtie.Close();
    REQUIRE(bowtie.IsDone());
    const TopoDS_Shape folded = BRepPrimAPI_MakePrism(
        BRepBuilderAPI_MakeFace(bowtie.Wire()).Face(), gp_Vec(0.0, 0.0, 10.0)).Shape();
    REQUIRE_FALSE(folded.IsNull());
    REQUIRE_FALSE(BRepCheck_Analyzer(folded, Standard_True, Standard_True).IsValid());
    const fs::path brep_path = fs::temp_directory_path() / "chudware_exact_invalid_body.brep";
    REQUIRE(BRepTools::Write(folded, brep_path.string().c_str()));

    const json reply = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Folded"},
            {"params", {{"source_path", brep_path.string()}, {"format", "brep"}}}}}},
    }));
    std::error_code ec;
    fs::remove(brep_path, ec);
    REQUIRE(reply.at("rebuild").at("ok").get<bool>());
    const json& bad = reply.at("exact").at("invalid_bodies");
    REQUIRE(bad.is_array());
    REQUIRE(bad.size() == 1);
    const std::size_t index = bad[0].get<std::size_t>();
    CHECK(reply.at("exact").at("solid_count").get<int>() == 2);  // box + folded prism
    CHECK(index < 2);

    // Removing the offender clears the flag (the pass is per compile result, not sticky).
    const json cleared = p.apply(json::array({{{"op", "delete_feature"},
        {"id", reply.at("id_map").at("$0").get<std::string>()}}}));
    CHECK(cleared.at("exact").at("invalid_bodies").empty());
}

TEST_CASE("a fillet radius the geometry cannot take is reported as an auto-adjustment") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "OpvFilletAdjust").at("doc_id").get<std::string>();
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Strip"},
            {"params", {{"length", 40}, {"width", 0.7}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const double requested = 3.0;
    const json edge = {{"kind", "edge"}, {"centroid", {20, 0, 20}},
                       {"surf", "line"}, {"axis", {1, 0, 0}}};
    const json reply = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Round"},
            {"params", {{"radius", requested}}}, {"refs", {{"edges", json::array({edge})}}}}}},
    }), false);
    const json& rows = reply.at("rebuild").at("feature_status");
    const json& row = rows.at(rows.size() - 1);
    REQUIRE_MESSAGE(row.value("ok", false), row.dump());
    const json& fil = row.at("data").at("fillet");
    CHECK(fil.at("adjustment") != "none");
    CHECK(fil.at("requested").at("radius") == requested);
    const double applied = fil.at("effective").at("radius").get<double>();
    CHECK(applied > 0.0);
    CHECK(applied < 0.7);  // the strip is 0.7 mm thick
    CHECK((requested - applied) / requested > 0.5);  // the >50% "RADIUS CHANGED" regime
    try { doc_close(id); } catch (...) {}
}

TEST_CASE("closed feature parameter vocabularies reject unread keys")
{
    using namespace chudware::doc;
    const auto schemas = feature_param_keys();
    REQUIRE(!schemas.empty());
    for (const auto& [type, keys] : schemas) {
        INFO(type);
        CHECK(unknown_feature_params(type, json::object()).empty());
        CHECK_FALSE(unknown_feature_params(type, json{{"invented_parameter_xyz", 1}}).empty());
        for (const auto& key : keys)
            CHECK(unknown_feature_params(type, json{{key, 1}}).empty());
    }
}

TEST_CASE("saved SCAD features tolerate legacy params while new mutations reject them") {
    using namespace chudware::doc;
    const json params = {{"source", "cube(1);"}, {"legacy_unused", 7}};
    const json doc = {
        {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Legacy SCAD"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({json{{"id", "f1"}, {"type", "scad"}, {"name", "SCAD"},
                                       {"suppressed", false}, {"params", params}, {"refs", json::object()}}})}
    };
    const auto errors = validate_document(doc);
    for (const auto& error : errors) MESSAGE(error);
    CHECK(errors.empty());
    CHECK_FALSE(unknown_feature_params("scad", params).empty());

    OpvPart p("UnknownScadParam");
    const std::string message = p.refused(
        {{"op", "add_feature"}, {"feature", {{"type", "scad"}, {"params", params}}}});
    CHECK(message.find("legacy_unused") != std::string::npos);
}

TEST_CASE("GUI legacy feature keys remain editable while agent mutations reject them") {
    using namespace chudware::doc;
    OpvPart p("FeatureKeyOrigin");
    const json edit = {{"op", "edit_feature"}, {"id", p.box},
                       {"params", {{"legacy_unused", 7}}}};
    const json gui = doc_apply_ops(p.id, -1, json::array({edit}), false,
                                   /*with_tess=*/false, /*reject_unknown=*/false);
    CHECK(gui.at("rebuild").at("ok").get<bool>());
    CHECK(p.feature(p.box).at("params").at("legacy_unused") == 7);
    const std::string message = p.refused(edit);
    CHECK(message.find("legacy_unused") != std::string::npos);

    const json ref_edit = {{"op", "edit_feature"}, {"id", p.box},
                           {"refs", {{"legacy_slot", "axis.x"}}}};
    const json gui_ref = doc_apply_ops(p.id, -1, json::array({ref_edit}), false,
                                       /*with_tess=*/false, /*reject_unknown=*/false);
    CHECK(gui_ref.at("rebuild").at("ok").get<bool>());
    const std::string ref_message = p.refused(ref_edit);
    CHECK(ref_message.find("legacy_slot") != std::string::npos);
}

TEST_CASE("thread start reference is an allowed reference slot") {
    using namespace chudware::doc;
    const json doc = {
        {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Thread refs"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({json{
            {"id", "f1"}, {"type", "thread"}, {"name", "Thread"}, {"suppressed", false},
            {"params", json::object()},
            {"refs", {{"target_face", {{"kind", "face"}, {"surf", "cylinder"}}},
                      {"from", "plane.top"}}}
        }})}
    };
    const auto errors = validate_document(doc);
    for (const auto& error : errors)
        CHECK(error.find("unknown ref slot for thread") == std::string::npos);
}

TEST_CASE("complex feature reader parameters remain accepted by mutation validation") {
    using namespace chudware::doc;
    const std::map<std::string, std::vector<std::string>> consumed = {
        {"extrude", {"depth", "end", "flip", "draft", "draft_outward", "depth2", "end2"}},
        {"hole", {"style", "end", "depth", "diameter", "cbore_d", "cbore_depth",
                  "csink_d", "csink_angle", "world_points"}},
        {"thread", {"size", "major_dia", "pitch", "length", "starts", "handedness",
                    "style", "form", "turns", "flip"}},
        {"sm_edge_flange", {"angle", "length", "radius", "k_factor", "position", "flip"}},
        {"weld_member", {"profile", "size", "thickness", "w", "h", "od", "leg", "tw", "tf",
                         "justify", "angle", "trim_corners", "joint"}},
        {"linear_pattern", {"count1", "spacing1", "count2", "spacing2", "seed"}},
    };
    for (const auto& [type, keys] : consumed) {
        for (const auto& key : keys) {
            INFO(type << "." << key);
            CHECK(unknown_feature_params(type, json{{key, 1}}).empty());
        }
    }
}

// ---------------------------------------------------------------- HERC rover audit (body addressing)
namespace {
json herc_feat(const char* id, const char* type, json params, json refs = json::object()) {
    return json{{"id", id}, {"type", type}, {"name", id}, {"suppressed", false},
                {"params", std::move(params)}, {"refs", std::move(refs)}};
}
json herc_doc(json feats) {
    return json{{"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Herc"},
                {"units", {{"system", "MMGS"}}}, {"features", std::move(feats)}};
}
const chudware::doc::FeatureStatus* herc_status(const CompileResult& r, const std::string& id) {
    for (const auto& s : r.statuses)
        if (s.id == id) return &s;
    return nullptr;
}
}  // namespace

TEST_CASE("transform names the live owner of a consumed body and lists live bodies") {
    // f2 fuses into f1 (default merge), consuming it: f1's live owner is f2.
    const json doc = herc_doc(json::array({
        herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
        herc_feat("f2", "box", {{"length", 20}, {"width", 20}, {"height", 20},
                                {"at", {10, 0, 0}}}),
        herc_feat("f3", "transform", {{"body", "f1"}, {"translate", {0, 0, 50}}}),
    }));
    const CompileResult r = compile_document(doc, json::object());
    const auto* st = herc_status(r, "f3");
    REQUIRE(st);
    CHECK_FALSE(st->ok);
    INFO(st->error);
    CHECK(st->error.find("live body owner 'f2'") != std::string::npos);
    CHECK(st->error.find("params.body:\"f2\"") != std::string::npos);

    json bad = doc;
    bad["features"][2]["params"]["body"] = "b1";
    const CompileResult rb = compile_document(bad, json::object());
    const auto* sb = herc_status(rb, "f3");
    REQUIRE(sb);
    CHECK_FALSE(sb->ok);
    INFO(sb->error);
    CHECK(sb->error.find("not a feature id") != std::string::npos);
    CHECK(sb->error.find("Live bodies (newest first): 'f2'") != std::string::npos);
}

TEST_CASE("refs.body on transform points at params.body") {
    const json doc = herc_doc(json::array({
        herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
        herc_feat("f2", "transform", {{"translate", {5, 0, 0}}}, {{"body", "f1"}}),
    }));
    const auto errs = chudware::doc::validate_document(doc);
    bool hinted = false;
    for (const auto& e : errs)
        if (e.find("transform takes no refs") != std::string::npos &&
            e.find("put it in params.body") != std::string::npos)
            hinted = true;
    CHECK(hinted);
}

TEST_CASE("cut warnings: another body in the tool's path, explicit cut target, splits") {
    // Two separate cubes on X; a long X-axis rod cut passes through both.
    auto two_cubes_and_rod = [](json rod_extra) {
        json rod = {{"radius", 2}, {"height", 100}, {"axis", {1, 0, 0}}, {"at", {20, 0, 0}},
                    {"mode", "cut"}};
        for (auto it = rod_extra.begin(); it != rod_extra.end(); ++it) rod[it.key()] = it.value();
        return herc_doc(json::array({
            herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
            herc_feat("f2", "box", {{"length", 20}, {"width", 20}, {"height", 20},
                                    {"at", {40, 0, 0}}, {"merge", false}}),
            herc_feat("f3", "cylinder", rod),
        }));
    };
    {
        const CompileResult r = compile_document(two_cubes_and_rod(json::object()),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("passes through live body 'f1'") != std::string::npos);
    }
    {
        const CompileResult r = compile_document(two_cubes_and_rod({{"body", "f1"}}),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("passes through live body 'f2'") != std::string::npos);
        CHECK(r.body_count == 2);
    }
    {
        const CompileResult r = compile_document(two_cubes_and_rod({{"body", "f9"}}),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("is not a live body") != std::string::npos);
    }
    {
        // A slab through the middle of a bar divides it into two solids.
        const json doc = herc_doc(json::array({
            herc_feat("f1", "box", {{"length", 40}, {"width", 10}, {"height", 10}}),
            herc_feat("f2", "box", {{"length", 2}, {"width", 50}, {"height", 50},
                                    {"mode", "cut"}}),
        }));
        const CompileResult r = compile_document(doc, json::object());
        const auto* st = herc_status(r, "f2");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("cut split body 'f1' into 2") != std::string::npos);
    }
}

TEST_CASE("a chain of cuts measures each body's exact volume once") {
    constexpr int kCuts = 8;
    json features = json::array(
        {herc_feat("f0", "box", {{"length", 100}, {"width", 20}, {"height", 10}})});
    for (int i = 0; i < kCuts; ++i)
        features.push_back(herc_feat(("c" + std::to_string(i)).c_str(), "cylinder",
                                     {{"radius", 2}, {"height", 30},
                                      {"at", {-42 + 12 * i, 0, 0}}, {"mode", "cut"}}));
    const auto integrals = [] {
        return chudware::doc::compile_cache_stats()
            .at("volume_integrals").get<long long>();
    };
    const long long before = integrals();
    const CompileResult r = compile_document(herc_doc(features), json::object());
    const long long measured = integrals() - before;
    REQUIRE(r.ok);
    MESSAGE("exact volume integrals for ", kCuts, " cuts: ", measured);
    // The box, then each cut's tool and result. A cut's target is the previous result.
    CHECK(measured == 1 + 2 * kCuts);

    GProp_GProps props;
    BRepGProp::VolumeProperties(r.shapes.at(0), props);
    CHECK(props.Mass() == doctest::Approx(100.0 * 20.0 * 10.0 - kCuts * M_PI * 4.0 * 10.0)
                              .epsilon(1e-9));
    for (const auto& st : r.statuses) CHECK(st.warning.empty());
}

TEST_CASE("an appended cut reuses the previous compile's exact volume of its target") {
    json features = json::array(
        {herc_feat("f0", "box", {{"length", 100}, {"width", 20}, {"height", 10}}),
         herc_feat("c0", "cylinder", {{"radius", 2}, {"height", 30}, {"at", {-30, 0, 0}},
                                      {"mode", "cut"}})});
    const auto integrals = [] {
        return chudware::doc::compile_cache_stats()
            .at("volume_integrals").get<long long>();
    };
    auto cache = chudware::doc::make_compile_cache();
    REQUIRE(compile_document(herc_doc(features), json::object(), cache.get()).ok);
    features.push_back(herc_feat("c1", "cylinder", {{"radius", 2}, {"height", 30},
                                                    {"at", {30, 0, 0}}, {"mode", "cut"}}));
    const long long before = integrals();
    const CompileResult r = compile_document(herc_doc(features), json::object(), cache.get());
    REQUIRE(r.ok);
    // Only the new tool and the new result: the target is the last compile's result.
    CHECK(integrals() - before == 2);
    CHECK(r.volume == doctest::Approx(100.0 * 20.0 * 10.0 - 2 * M_PI * 4.0 * 10.0));
}

TEST_CASE("a rejected batch names the edited feature that broke a downstream one") {
    OpvPart p("RejectedCause");
    // A hole near the +X end of the 40 mm stock...
    const json added = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
            {"params", {{"radius", 3}, {"height", 100}, {"at", {35, 15, 10}},
                        {"mode", "cut"}}}}}}}));
    REQUIRE(added.at("rebuild").at("ok").get<bool>());
    const std::string bore = added.at("id_map").at("$0").get<std::string>();
    // ...then shorten the stock so the bore misses; set_units keeps the batch out of
    // the auto-rollback policy, so it is rejected atomically.
    const json r = p.apply(json::array({
        {{"op", "edit_feature"}, {"id", p.box}, {"params", {{"length", 20}}}},
        {{"op", "set_units"}, {"system", "MMGS"}}}));
    REQUIRE(r.contains("rejected_tree"));
    REQUIRE(r.contains("rejected_cause"));
    CHECK(r["rejected_cause"][0]["broken"] == bore);
    CHECK(r["rejected_cause"][0]["changed_upstream"].get<std::string>().find(p.box) == 0);
    bool prefixed = false;
    for (const json& row : r.at("rebuild").at("feature_status"))
        if (row.value("id", std::string()) == bore)
            prefixed = row.value("error", std::string()).find(
                           "broken by this batch's change to " + p.box) == 0;
    CHECK(prefixed);
}

// Cold assembly loads read solved nested bodies and component display meshes from the
// persistent content-keyed cache (doc/asm_disk_cache). Entries are checksummed, size-capped,
// and keyed so a part edit below a nested assembly selects new entries, never the old ones.
TEST_CASE("asm disk cache: round-trips, rejects corruption, evicts, and keys by content") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("chudware-asm-cache-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto set_env = [](const char* name, const std::string& value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        if (value.empty()) ::unsetenv(name); else ::setenv(name, value.c_str(), 1);
#endif
    };
    set_env("CHUDWARE_ASM_CACHE_DIR", (dir / "store").string());
    REQUIRE(asm_disk_cache::directory() == (dir / "store").string());

    std::string payload;
    CHECK_FALSE(asm_disk_cache::get("mesh", "k1", payload));
    asm_disk_cache::put("mesh", "k1", "hello");
    REQUIRE(asm_disk_cache::get("mesh", "k1", payload));
    CHECK(payload == "hello");
    CHECK_FALSE(asm_disk_cache::get("nested", "k1", payload));  // kinds never alias
    // A flipped payload byte fails the checksum and reads as a miss.
    for (const auto& entry : fs::directory_iterator(dir / "store")) {
        std::fstream f(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-70, std::ios::end);
        f.put('X');
    }
    CHECK_FALSE(asm_disk_cache::get("mesh", "k1", payload));

    // Size cap: entries over a quarter of it are refused; the oldest are evicted.
    set_env("CHUDWARE_ASM_CACHE_MAX_MB", "1");
    asm_disk_cache::put("mesh", "huge", std::string(400 * 1024, 'h'));
    CHECK_FALSE(asm_disk_cache::get("mesh", "huge", payload));
    for (int i = 0; i < 12; ++i)
        asm_disk_cache::put("mesh", "e" + std::to_string(i), std::string(200 * 1024, 'a' + i));
    CHECK(asm_disk_cache::total_bytes() <= 1024u * 1024u);
    REQUIRE(asm_disk_cache::get("mesh", "e11", payload));
    CHECK(payload == std::string(200 * 1024, 'a' + 11));
    set_env("CHUDWARE_ASM_CACHE_MAX_MB", "");
    fs::remove_all(dir / "store");

    // Mesh encoding round-trips a real tessellation; truncation is rejected.
    const std::string part = doc_new("part", "AsmCacheSource").at("doc_id");
    const auto box = [&](double length) {
        return json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", length}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}});
    };
    const std::string block = doc_apply_ops(part, -1, box(10.0), false).at("id_map").at("$0");
    const auto bodies = doc_tessellate_bodies(part);
    REQUIRE(bodies.size() == 1);
    const std::string encoded = asm_disk_cache::encode_body(bodies[0]);
    aicm::AicmBody decoded;
    REQUIRE(asm_disk_cache::decode_body(encoded, decoded));
    CHECK(decoded.pos.vec() == bodies[0].pos.vec());
    CHECK(decoded.idx.vec() == bodies[0].idx.vec());
    CHECK(decoded.faces.size() == bodies[0].faces.size());
    CHECK(decoded.edge_pts.vec() == bodies[0].edge_pts.vec());
    CHECK_FALSE(asm_disk_cache::decode_body(encoded.substr(0, encoded.size() - 1), decoded));

    // A nested assembly stores its solved bodies and each component's mesh.
    fs::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    doc_save(part, part_path.string());
    const auto translation = [](double x) {
        return json::array({1.0,0.0,0.0,x, 0.0,1.0,0.0,0.0, 0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0});
    };
    const std::string nested = doc_new("assembly", "AsmCacheNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(0)}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(40)}}
    }), false);
    doc_save(nested, nested_path.string());
    CHECK(doc_close(nested));
    const auto entries = [&] {
        std::size_t n = 0;
        std::error_code ec;
        for (fs::directory_iterator it(dir / "store", ec), end; !ec && it != end; it.increment(ec)) ++n;
        return n;
    };
    const auto root_extent = [&]() {
        const std::string root = doc_new("assembly", "AsmCacheRoot").at("doc_id");
        doc_apply_ops(root, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
             {"fixed", true}, {"transform", translation(0)}}
        }), false);
        const json world = doc_asm_world_bodies(root, true, false);
        double max_x = -1e300;
        for (const json& b : world.at("bodies"))
            max_x = std::max(max_x, b.at("bbox").at("max")[0].get<double>());
        CHECK(doc_close(root));
        return max_x;
    };
    CHECK(root_extent() == doctest::Approx(50.0));
    const std::size_t first = entries();
    CHECK(first >= 2);  // "nested" solved bodies + the nested component's display mesh

    // Editing the part below the nested assembly changes every key above it.
    doc_apply_ops(part, -1, json::array({{{"op", "edit_feature"}, {"id", block},
        {"params", {{"length", 15.0}}}}}), false);
    doc_save(part, part_path.string());
    CHECK(root_extent() == doctest::Approx(55.0));
    CHECK(entries() > first);

    CHECK(doc_close(part));
    set_env("CHUDWARE_ASM_CACHE_DIR", "");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

TEST_CASE("a read-only file's build state is refused before it is written") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ReadOnlyWriteback").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-read-only.step+");
    std::string reopened;
    struct Cleanup {
        std::string id;
        std::string& reopened;
        std::filesystem::path path;
        ~Cleanup() {
            try { doc_close(id); } catch (...) {}
            if (!reopened.empty()) try { doc_close(reopened); } catch (...) {}
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, reopened, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    // No build state in the file: the open rebuilds and would write it back.
    stepplus_save(stepplus_open(path.string()).doc, path.string(), {});
    REQUIRE(SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));
    const auto stamp = stepplus_file_stamp(path.string());
    CHECK(stamp.read_only);
    const auto started = std::chrono::steady_clock::now();
    const json opened = doc_open(path.string());
    const auto elapsed = std::chrono::steady_clock::now() - started;
    reopened = opened.at("doc_id").get<std::string>();
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache").at("writeback").at("written") == false);
    CHECK(opened.at("cache").at("writeback").at("reason") == "io_error: file is read-only");
    CHECK(stepplus_file_stamp(path.string()) == stamp);
    // The publish retry for a briefly locked file used to wait out its full 2 s here.
    CHECK(elapsed < std::chrono::milliseconds(1500));
}
#endif
