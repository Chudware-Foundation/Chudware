// Regression: the ruled / fill / boundary surface ops must accept BODY-EDGE
// selectors — the exact refs the ribbon's K_EDGE wells emit — not just sketch/region
// refs. Before the fix, `surf_sketch_wire()` funnelled every ref through require_sketch,
// so a body-edge pick threw "… is a solid body, not a sketch" and the whole
// "Curves & Patches" group was dead from the GUI (found by a surfaces audit).
//
// These cases drive the DOCUMENT COMPILE path (compile_document) with the SAME selector
// json that `make_selector` stamps for a viewport edge pick — harvested off the body's
// live topology via describe_edges, exactly like test_picks.cpp's fillet-by-selector
// case. They assert the op now builds a surface body, AND that the pre-existing
// sketch-ref path still works (the fix is additive, not a swap).
#include <doctest/doctest.h>

#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRep_Builder.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Trsf.hxx>

#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "geom/features.h"  // make_box (harvest the body-edge selectors off raw topology)
#include "geom/surfacing.h"

using nlohmann::json;
using chudware::doc::CompileResult;
using chudware::doc::compile_document;

namespace {

// ---- sketch DSL (subset copied from test_picks.cpp) -------------------------
json line(const char* id, double x1, double y1, double x2, double y2) {
    return json{{"id", id}, {"type", "line"}, {"construction", false},
                {"p1", json::array({x1, y1})}, {"p2", json::array({x2, y2})}};
}
json rel(const char* id, const char* type, std::vector<const char*> refs) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    return json{{"id", id}, {"type", type}, {"refs", r}};
}
json dim(const char* id, const char* type, std::vector<const char*> refs, double value) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    json val = json{{"value", value}, {"expr", json(nullptr)}};
    return json{{"id", id}, {"type", type}, {"refs", r}, {"value", val}, {"driven", false}};
}
// A single straight line segment sketch on `plane` from (x0,y0) to (x1,y1) — a ruled
// rail as a SKETCH ref (for the backward-compat case). One entity, endpoints fixed.
json seg_sketch(const char* id, const char* plane,
                double x0, double y0, double x1, double y1) {
    return json{{"id", id}, {"type", "sketch"}, {"plane", plane},
                {"entities", json::array({line("e1", x0, y0, x1, y1)})},
                {"constraints", json::array({
                    rel("c1", "fix", {"e1.p1"}),
                    rel("c2", "fix", {"e1.p2"}),
                })}};
}

json corner_box(const char* id, double L, double W, double H) {
    return json{{"id", id}, {"type", "box"}, {"length", L}, {"width", W},
                {"height", H}, {"centered", false}};
}

// Harvest the body-edge selector for the single VERTICAL (+/-Z) edge of a box
// [0,W]x[0,H]x[0,D] whose foot sits at (cx,cy). describe_edges enumerates each edge
// once per incident face, so we match on axis (vertical) + rounded xy centroid.
json vertical_edge_selector_at(double W, double H, double D, double cx, double cy) {
    TopoDS_Shape box = geom::make_box(W, H, D);
    std::vector<chudware::doc::TopoInfo> infos = chudware::doc::describe_edges(box);
    for (const chudware::doc::TopoInfo& info : infos) {
        if (!info.axis.has_value()) continue;
        if (std::abs(info.axis->z()) < 0.999) continue;              // not vertical
        if (std::abs(info.centroid.x() - cx) > 1e-4) continue;
        if (std::abs(info.centroid.y() - cy) > 1e-4) continue;
        return chudware::doc::make_selector(info);
    }
    return json(nullptr);
}

json sheet_profile(const char* id, const char* plane = "top", double offset = 0) {
    return json{{"id", id}, {"type", "sketch"}, {"plane", plane}, {"offset", offset},
                {"entities", json::array({
                    line("e1", -20, -15, 20, -15), line("e2", 20, -15, 20, 15),
                    line("e3", 20, 15, -20, 15), line("e4", -20, 15, -20, -15)})}};
}

}  // namespace

TEST_CASE("a picked face on a trimmed sheet uses the surviving panel") {
    const json pick{{"kind", "face"}, {"owner_feature", "panel"}, {"centroid", {0, -10, 0}}};
    json features = json::array({
        sheet_profile("s1"),
        json{{"id", "panel"}, {"type", "surf_planar"}, {"profile", "s1"}},
        sheet_profile("tool", "front", 5),
        json{{"id", "trim"}, {"type", "surf_trim"}, {"keep", "positive"},
             {"surface", "panel"}, {"tool", "tool"}},
    });
    auto build = [&] { return compile_document(json{{"features", features}}, json::object()); };
    SUBCASE("thicken only the remaining 40 by 10 strip") {
        features.push_back(json{{"id", "wall"}, {"type", "surf_thicken"},
                                {"thickness", 2}, {"surface", pick}});
        const auto r = build();
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        CHECK(r.volume == doctest::Approx(800.0));

        // The same owner now leads to a solid. Reusing it must not resurrect the sheet.
        features.push_back(json{{"id", "again"}, {"type", "surf_thicken"},
                                {"thickness", 2}, {"surface", pick}});
        const auto again = build();
        REQUIRE_FALSE(again.statuses.back().ok);
        CHECK(again.body_count == 1);
        CHECK(again.volume == doctest::Approx(800.0));
    }
    SUBCASE("trim twice through the same face owner") {
        features.push_back(sheet_profile("cross", "right"));
        features.push_back(json{{"id", "trim2"}, {"type", "surf_trim"}, {"keep", "positive"},
                                {"surface", pick}, {"tool", "cross"}});
        features.push_back(json{{"id", "wall"}, {"type", "surf_thicken"},
                                {"thickness", 2}, {"surface", pick}});
        const auto r = build();
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        CHECK(r.volume == doctest::Approx(400.0));
    }
    SUBCASE("a one-face surface can be the tool and survives the trim") {
        const auto trim = features.back();
        features.back() = json{{"id", "cutter"}, {"type", "surf_planar"}, {"profile", "tool"}};
        features.push_back(trim);
        features.back()["tool"] = {{"kind", "body"}, {"owner_feature", "cutter"}};
        const auto r = build();
        REQUIRE(r.ok);
        REQUIRE(r.bodies_info.size() == 2);
        CHECK(r.bodies_info[0].name == "cutter");
        CHECK(r.bodies_info[1].area == doctest::Approx(400.0));
    }
    SUBCASE("Knit counts the two names of one sheet only once") {
        features.push_back(json{{"id", "sew"}, {"type", "surf_knit"},
                                {"surfaces", json::array({pick, "trim"})}});
        const auto r = build();
        REQUIRE_FALSE(r.statuses.back().ok);
        REQUIRE(r.bodies_info.size() == 1);
        CHECK(r.bodies_info.front().name == "trim");
    }
    SUBCASE("Knit consumes the trimmed panel and cannot revive either input") {
        features.push_back(sheet_profile("s2", "top", 20));
        features.push_back(json{{"id", "cap"}, {"type", "surf_planar"}, {"profile", "s2"}});
        features.push_back(json{{"id", "sew"}, {"type", "surf_knit"},
                                {"surfaces", json::array({pick, "cap"})}});
        const auto r = build();
        REQUIRE(r.ok);
        REQUIRE(r.bodies_info.size() == 1);
        CHECK(r.bodies_info.front().area == doctest::Approx(1600.0));
        // The sewn body's bounds contain the cap. That alone cannot identify it.
        features.push_back(json{{"id", "wall"}, {"type", "surf_thicken"},
                                {"thickness", 2}, {"surface", "cap"}});
        const auto stale = build();
        REQUIRE_FALSE(stale.statuses.back().ok);
        REQUIRE(stale.bodies_info.size() == 1);
        CHECK(stale.bodies_info.front().name == "sew");
    }
}

TEST_CASE("thickening a moved sheet follows the original reference to its new location") {
    json doc;
    doc["features"] = json::array({
        sheet_profile("profile"),
        json{{"id", "panel"}, {"type", "surf_planar"}, {"profile", "profile"}},
        json{{"id", "move"}, {"type", "transform"}, {"body", "panel"}, {"translate", {0, 0, 50}}},
        json{{"id", "wall"}, {"type", "surf_thicken"}, {"thickness", 2}, {"surface", "panel"}},
    });
    auto r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 1);
    CHECK(r.volume == doctest::Approx(2400.0));
    for (const auto& face : chudware::doc::describe_faces(r.shapes.front()))
        CHECK(face.centroid.z() >= 50 - 1e-6);
}

// (1) THE BUG: surf_ruled between two BODY EDGES. A box's two front-face vertical edges
//     (feet at (0,0) and (W,0)) are picked as edge_a / edge_b — the exact K_EDGE-well
//     selectors a viewport pick produces. The ruled surface between them is the box's
//     front face: a planar patch at y=0 spanning x in [0,W], z in [0,D]. Pre-fix this
//     threw "edge_a -> 'x1' is a solid body, not a sketch"; the feature must now build a
//     surface body (the box survives alongside it -> 2 bodies).
TEST_CASE("surf_ruled from two body edges builds a surface") {
    const double W = 40.0, H = 30.0, D = 20.0;

    json ea = vertical_edge_selector_at(W, H, D, 0.0, 0.0);
    json eb = vertical_edge_selector_at(W, H, D, W, 0.0);
    REQUIRE_FALSE(ea.is_null());
    REQUIRE_FALSE(eb.is_null());
    SUBCASE("typed edges") {}
    SUBCASE("legacy compile input with raw edge geometry") {
        ea.erase("kind");
        eb.erase("kind");
    }

    json doc;
    doc["features"] = json::array({
        corner_box("x1", W, H, D),
        json{{"id", "r1"}, {"type", "surf_ruled"}, {"edge_a", ea}, {"edge_b", eb}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    // Locate the ruled feature's status and assert it succeeded (not "solid body,
    // not a sketch"). The box also compiles ok; both bodies survive.
    bool found = false;
    for (const auto& s : r.statuses) {
        if (s.id == "r1") { found = true; CHECK_MESSAGE(s.ok, "surf_ruled failed: " << s.error); }
        CHECK(s.ok);
    }
    CHECK(found);
    CHECK(r.body_count == 2);  // box + the new ruled surface body
    REQUIRE(r.shapes.size() == 2);
    GProp_GProps props;
    BRepGProp::SurfaceProperties(r.shapes.back(), props);
    CHECK(props.Mass() == doctest::Approx(W * D));
}

TEST_CASE("surface rails use the picked bodies and pair the nearest endpoints") {
    json a = vertical_edge_selector_at(40, 30, 20, 40, 0);
    json b = vertical_edge_selector_at(40, 30, 20, 0, 0);
    a["owner_feature"] = b["owner_feature"] = "first";
    json later = corner_box("later", 40, 30, 20);
    later["at"] = {100, 0, 0};
    later["merge"] = false;
    json doc;
    doc["features"] = json::array({corner_box("first", 40, 30, 20), later});
    double span = 40, mid = 20;
    bool reject = false;
    SUBCASE("the older body is still live") {}
    SUBCASE("bridge from one body to the other") {
        b = {{"of", "edge"}, {"surf", "line"}, {"near", {100, 0, 10}},
             {"count", 1}, {"owner_feature", "later"}};
        span = 60;
        mid = 70;
    }
    SUBCASE("the same edge cannot enclose a face") { b = a; reject = true; }
    SUBCASE("a missing owner cannot fall back to the current body") {
        doc["features"].erase(1);
        a["owner_feature"] = "gone";
        reject = true;
    }
    SUBCASE("one edge per slot") {
        doc["features"].erase(1);
        a = {{"of", "edge"}, {"surf", "line"}};
        reject = true;
    }
    doc["features"].push_back({{"id", "sheet"}, {"type", "surf_ruled"}, {"edge_a", a}, {"edge_b", b}});
    if (reject) {
        CHECK_FALSE(compile_document(doc, json::object()).ok);
        return;
    }
    doc["features"].push_back({{"id", "wall"}, {"type", "surf_thicken"},
                               {"surface", {{"kind", "body"}, {"owner_feature", "sheet"}}},
                               {"thickness", 2.0}, {"side", "mid"}});
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.error);
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 3);
    GProp_GProps props;
    BRepGProp::VolumeProperties(r.shapes.back(), props);
    CHECK(props.Mass() == doctest::Approx(span * 20 * 2));
    CHECK(props.CentreOfMass().X() == doctest::Approx(mid));
}

// (2) surf_fill from the FOUR body edges of the box's top face -> a filled planar patch
//     bounded by that face's perimeter. Same body-edge selectors, the fill/boundary code
//     path (shares surf_sketch_wire). Proves the fix covers all three edge-fed forms, not
//     just ruled. Uses the top-face edges (z=D) as a closed boundary loop.
TEST_CASE("surf_fill from four body edges builds a patch") {
    const double W = 40.0, H = 30.0, D = 20.0;

    // Harvest the 4 top-face (z=D) edges, deduped by rounded centroid.
    TopoDS_Shape box = geom::make_box(W, H, D);
    std::vector<chudware::doc::TopoInfo> infos = chudware::doc::describe_edges(box);
    json edges = json::array();
    std::set<std::tuple<long long, long long, long long>> seen;
    for (const chudware::doc::TopoInfo& info : infos) {
        if (std::abs(info.centroid.z() - D) > 1e-4) continue;  // not on the top face
        auto key = std::make_tuple(
            static_cast<long long>(std::llround(info.centroid.x() * 1e4)),
            static_cast<long long>(std::llround(info.centroid.y() * 1e4)),
            static_cast<long long>(std::llround(info.centroid.z() * 1e4)));
        if (!seen.insert(key).second) continue;
        edges.push_back(chudware::doc::make_selector(info));
    }
    REQUIRE(edges.size() == 4);  // the 4 perimeter edges of the top face

    SUBCASE("surface patches stay on the first body after adding another solid") {
        for (auto& edge : edges) edge["owner_feature"] = "x1";
        json other = corner_box("other", W, H, D);
        other["at"] = {100, 0, 0};
        other["merge"] = false;
        for (const std::string type : {"surf_fill", "surf_boundary"}) {
            json op = {{"id", "patch"}, {"type", type}};
            op[type == "surf_fill" ? "edges" : "dir1"] = edges;
            json doc;
            doc["features"] = json::array({corner_box("x1", W, H, D), other, op});
            CompileResult r = compile_document(doc, json::object());
            REQUIRE(r.ok);
            REQUIRE(r.shapes.size() == 3);
            GProp_GProps props;
            BRepGProp::SurfaceProperties(r.shapes.back(), props);
            CHECK(props.Mass() == doctest::Approx(W * H));
            CHECK(props.CentreOfMass().X() == doctest::Approx(W / 2));
        }
        return;
    }
    SUBCASE("ownerless edges keep using the current body") {}

    json doc;
    doc["features"] = json::array({
        corner_box("x1", W, H, D),
        json{{"id", "p1"}, {"type", "surf_fill"}, {"edges", edges}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    bool found = false;
    for (const auto& s : r.statuses) {
        if (s.id == "p1") { found = true; CHECK_MESSAGE(s.ok, "surf_fill failed: " << s.error); }
        CHECK(s.ok);
    }
    CHECK(found);
    CHECK(r.body_count == 2);  // box + the fill patch
}

// (3) BACKWARD COMPAT: surf_ruled from two SKETCH refs still works after the fix (the
//     change is additive — a sketch owner still routes to the whole-sketch wire path).
//     Two parallel line-segment sketches on offset planes ruled into a strip.
TEST_CASE("surf_ruled from two sketch refs still works (no regression)") {
    json doc;
    doc["features"] = json::array({
        seg_sketch("s1", "top", 0.0, 0.0, 40.0, 0.0),
        seg_sketch("s2", "top", 0.0, 30.0, 40.0, 30.0),
        json{{"id", "r1"}, {"type", "surf_ruled"}, {"edge_a", "s1"}, {"edge_b", "s2"}},
    });
    SUBCASE("parallel sketch direction") {}
    SUBCASE("opposite sketch direction") {
        doc["features"][1] = seg_sketch("s2", "top", 40.0, 30.0, 0.0, 30.0);
    }

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    bool found = false;
    for (const auto& s : r.statuses) {
        if (s.id == "r1") { found = true; CHECK_MESSAGE(s.ok, "surf_ruled(sketch) failed: " << s.error); }
        CHECK(s.ok);
    }
    CHECK(found);
    REQUIRE(r.shapes.size() == 1);
    GProp_GProps props;
    BRepGProp::SurfaceProperties(r.shapes.back(), props);
    CHECK(props.Mass() == doctest::Approx(1200.0));
}

TEST_CASE("straight ruled rails reject folded sheets but allow triangles and skew lines") {
    json a = seg_sketch("s1", "top", 0, 0, 40, 0);
    json b = seg_sketch("s2", "top", 0, -10, 40, 10);
    bool valid = false;
    SUBCASE("crossing in the same plane") {}
    SUBCASE("tee intersection") { b = seg_sketch("s2", "top", 15, 0, 15, 30); }
    SUBCASE("coincident sketches") { b = seg_sketch("s2", "top", 40, 0, 0, 0); }
    SUBCASE("crossing only in projection") { b["offset"] = 5; valid = true; }
    SUBCASE("triangle") { b = seg_sketch("s2", "top", 0, 0, 0, 30); valid = true; }
    json doc;
    doc["features"] = json::array({a, b, json{{"id", "r1"}, {"type", "surf_ruled"},
                                            {"edge_a", "s1"}, {"edge_b", "s2"}}});
    CompileResult r = compile_document(doc, json::object());
    CHECK(r.ok == valid);
    REQUIRE(r.statuses.size() == 3);
    CHECK(r.statuses.back().ok == valid);
    if (!valid) CHECK(r.statuses.back().error.find("surf_ruled") != std::string::npos);
}

// (4) surf_boundary from body edges. Shares the exact add_wire_edges -> surf_sketch_wire
//     path as surf_fill, but the ref slot is dir1 (+ optional dir2) — cover it explicitly
//     so the test literally exercises all three edge-fed forms. dir1 =
//     the four top-face edges as a boundary loop.
TEST_CASE("surf_boundary from body edges builds a patch") {
    const double W = 40.0, H = 30.0, D = 20.0;

    TopoDS_Shape box = geom::make_box(W, H, D);
    std::vector<chudware::doc::TopoInfo> infos = chudware::doc::describe_edges(box);
    json dir1 = json::array();
    std::set<std::tuple<long long, long long, long long>> seen;
    for (const chudware::doc::TopoInfo& info : infos) {
        if (std::abs(info.centroid.z() - D) > 1e-4) continue;  // top-face edges only
        auto key = std::make_tuple(
            static_cast<long long>(std::llround(info.centroid.x() * 1e4)),
            static_cast<long long>(std::llround(info.centroid.y() * 1e4)),
            static_cast<long long>(std::llround(info.centroid.z() * 1e4)));
        if (!seen.insert(key).second) continue;
        dir1.push_back(chudware::doc::make_selector(info));
    }
    REQUIRE(dir1.size() == 4);

    json doc;
    doc["features"] = json::array({
        corner_box("x1", W, H, D),
        json{{"id", "b1"}, {"type", "surf_boundary"}, {"dir1", dir1}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    bool found = false;
    for (const auto& s : r.statuses) {
        if (s.id == "b1") { found = true; CHECK_MESSAGE(s.ok, "surf_boundary failed: " << s.error); }
        CHECK(s.ok);
    }
    CHECK(found);
    CHECK(r.body_count == 2);  // box + the boundary patch
}

TEST_CASE("a single circular edge fills an exact disc") {
    json circle = {{"id", "s"}, {"type", "sketch"}, {"plane", "top"},
                   {"entities", json::array({{{"id", "e1"}, {"type", "circle"},
                       {"center", {0.0, 0.0}}, {"radius", 10.0}}})},
                   {"constraints", json::array()}};
    json patch = {{"id", "p"}, {"type", "surf_fill"}, {"edges", {"s"}}};
    json features = json::array({circle});
    std::string error;
    SUBCASE("fill") {}
    SUBCASE("boundary") {
        patch = {{"id", "p"}, {"type", "surf_boundary"}, {"dir1", {"s"}}};
    }
    SUBCASE("a sketch has no tangent support") { patch["continuity"] = "g1"; error = "tangent"; }
    SUBCASE("invalid continuity") { patch["continuity"] = "g7"; error = "continuity"; }
    SUBCASE("tangent to a flat sheet") {
        features.push_back({{"id", "base"}, {"type", "surf_planar"}, {"profile", {"s"}}});
        patch["edges"] = json::array({{{"of", "edge"}, {"surf", "circle"}, {"count", 1}}});
        patch["continuity"] = "G1";
    }
    SUBCASE("a cylinder rim has two possible tangent faces") {
        features = json::array({{{"id", "base"}, {"type", "cylinder"}, {"radius", 10.0}, {"height", 15.0}}});
        patch["edges"] = json::array({{{"of", "edge"}, {"surf", "circle"}, {"near", {0,0,15}}, {"count", 1}}});
        patch["continuity"] = "g1";
        error = "free edge";
    }
    features.push_back(patch);
    auto r = compile_document({{"features", features}}, json::object());
    REQUIRE(r.statuses.size() == features.size());
    REQUIRE(r.statuses.front().ok);
    if (!error.empty()) {
        CHECK_FALSE(r.ok);
        CHECK(r.statuses.back().error.find(error) != std::string::npos);
        return;
    }
    REQUIRE_MESSAGE(r.ok, r.statuses.back().error);
    REQUIRE(r.shapes.size() == features.size() - 1);
    const auto& face = r.shapes.back();
    REQUIRE(face.ShapeType() == TopAbs_FACE);
    CHECK(BRepAdaptor_Surface(TopoDS::Face(face)).GetType() == GeomAbs_Plane);
    GProp_GProps props;
    BRepGProp::SurfaceProperties(face, props);
    CHECK(props.Mass() == doctest::Approx(100 * std::acos(-1.0)));
}

TEST_CASE("surface patches use every edge of a single closed perimeter") {
    json features = json::array({seg_sketch("a", "top", 40, 0, 0, 0),
                                 seg_sketch("b", "top", 40, 0, 40, 30),
                                 seg_sketch("c", "top", 0, 30, 40, 30),
                                 seg_sketch("d", "top", 0, 30, 0, 0)});
    json patch = {{"id", "patch"}, {"type", "surf_fill"}, {"edges", {"a", "c", "b", "d"}}};
    bool valid = false;
    SUBCASE("shuffled and reversed selections") { valid = true; }
    SUBCASE("two sets of curves") {
        patch = {{"id", "patch"}, {"type", "surf_boundary"}, {"dir1", {"a", "c"}}, {"dir2", {"b", "d"}}};
        valid = true;
    }
    SUBCASE("missing side") { patch["edges"].erase(3); }
    SUBCASE("repeated selection") { patch["edges"].push_back("a"); }
    SUBCASE("gap") { features[3] = seg_sketch("d", "top", 0, 30, 0, 0.01); }
    SUBCASE("crossing") {
        features[0] = seg_sketch("a", "top", 0, 0, 40, 30);
        features[2] = seg_sketch("c", "top", 0, 30, 40, 0);
    }
    SUBCASE("disconnected edge") {
        features.push_back(seg_sketch("e", "top", 80, 0, 80, 30));
        patch["edges"].push_back("e");
    }
    SUBCASE("two loops touching at a corner") {
        features.push_back(seg_sketch("e", "top", 0, 0, -10, 0));
        features.push_back(seg_sketch("f", "top", -10, 0, -10, -10));
        features.push_back(seg_sketch("g", "top", -10, -10, 0, 0));
        patch["edges"] = {"a", "b", "c", "d", "e", "f", "g"};
    }
    features.push_back(patch);
    auto r = compile_document({{"features", features}}, json::object());
    REQUIRE(r.statuses.size() == features.size());
    if (!valid) {
        CHECK_FALSE(r.ok);
        CHECK(r.statuses.back().error.find("closed boundary") != std::string::npos);
        return;
    }
    REQUIRE_MESSAGE(r.ok, r.statuses.back().error);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepAdaptor_Surface(TopoDS::Face(r.shapes[0])).GetType() == GeomAbs_Plane);
    CHECK(geom::shape_area(r.shapes[0]) == doctest::Approx(1200.0));
}

TEST_CASE("a closed nonplanar perimeter still builds a fitted surface") {
    json edges = json::array();
    for (const auto& point : json::array({{40,15,20}, {20,30,20}, {0,30,10},
                                          {0,15,0}, {20,0,0}, {40,0,10}}))
        edges.push_back({{"of", "edge"}, {"surf", "line"}, {"near", point}, {"count", 1}});
    json patch = {{"id", "patch"}, {"type", "surf_fill"}, {"edges", edges}};
    json doc = {{"features", json::array({corner_box("box", 40, 30, 20), patch})}};
    auto r = compile_document(doc, json::object());
    REQUIRE(r.statuses.size() == 2);
    REQUIRE_MESSAGE(r.ok, r.statuses.back().error);
    REQUIRE(r.shapes.size() == 2);
    CHECK(BRepCheck_Analyzer(r.shapes[1]).IsValid());
    CHECK(geom::shape_area(r.shapes[1]) > 1200.0);
}

TEST_CASE("solid and surface sweeps follow a picked edge on its own body") {
    constexpr double pi = 3.141592653589793;
    json rail = vertical_edge_selector_at(40, 30, 20, 0, 0);
    REQUIRE_FALSE(rail.is_null());
    rail["owner_feature"] = "box";
    json section = {{"id", "section"}, {"type", "sketch"}, {"plane", "top"},
                    {"entities", json::array({json{{"id", "e1"}, {"type", "circle"},
                        {"construction", false}, {"center", {0, 0}}, {"radius", 2.0}}})},
                    {"constraints", json::array()}};
    json sweep = {{"id", "tube"}, {"type", "sweep"}, {"mode", "new"},
                  {"profile", "section"}, {"path", rail}};
    json other = corner_box("other", 10, 10, 17);
    other["mode"] = "new";
    json doc;
    doc["features"] = json::array({corner_box("box", 40, 30, 20), section, other, sweep});
    auto& op = doc["features"].back();
    SUBCASE("start at the lower endpoint") { doc["features"][1]["offset"] = 0.0; }
    SUBCASE("open walls") { op["type"] = "surf_sweep"; }
    SUBCASE("two edges of the same body as path and guide") {
        doc["features"][0]["width"] = 2.0;
        rail = vertical_edge_selector_at(40, 2, 20, 0, 0);
        rail["owner_feature"] = "box";
        json guide = vertical_edge_selector_at(40, 2, 20, 0, 2);
        guide["owner_feature"] = "box";
        op["path"] = rail;
        op["guides"] = json::array({guide});
    }
    SUBCASE("start at the upper endpoint") { doc["features"][1]["offset"] = 20.0; }
    SUBCASE("missing owner cannot fall back to a similar edge") {
        op["path"]["owner_feature"] = "missing";
        CHECK_FALSE(compile_document(doc, json::object()).ok);
        return;
    }
    SUBCASE("ambiguous edge query") {
        op["path"] = json{{"of", "edge"}, {"surf", "line"}};
        CHECK_FALSE(compile_document(doc, json::object()).ok);
        return;
    }
    SUBCASE("guide and path must differ") {
        op["guides"] = json::array({rail});
        CHECK_FALSE(compile_document(doc, json::object()).ok);
        return;
    }
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.error);
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 3);
    GProp_GProps props;
    if (op["type"] == "sweep")
        BRepGProp::VolumeProperties(r.shapes.back(), props);
    else
        BRepGProp::SurfaceProperties(r.shapes.back(), props);
    // r = 2, so the area of the open tube and the volume of the solid
    // are both 4*pi times the length. Reversing the rail must not move either.
    CHECK(props.Mass() == doctest::Approx(80 * pi));
    CHECK(props.CentreOfMass().Z() == doctest::Approx(10.0));
}

namespace {

json two_discs(const char* id, double z) {
    return json{{"id", id}, {"type", "sketch"}, {"plane", "top"}, {"offset", z},
                {"entities", json::array({
                    json{{"id", "e1"}, {"type", "circle"}, {"center", {-10, 0}}, {"radius", 5}},
                    json{{"id", "e2"}, {"type", "circle"}, {"center", {10, 0}}, {"radius", 3}}})}};
}

void check_sheet_result(const json& features, const char* kind, int n_faces, double measure_pi) {
    auto r = compile_document(json{{"features", features}}, json::object());
    for (const auto& s : r.statuses) REQUIRE_MESSAGE(s.ok, s.id << ": " << s.error);
    REQUIRE(r.bodies_info.size() == 1);
    CHECK(r.bodies_info.front().kind == kind);
    if (n_faces > 0) CHECK(r.bodies_info.front().n_faces == n_faces);
    REQUIRE(r.shapes.size() == 1);
    GProp_GProps props;
    if (r.bodies_info.front().kind == "solid") BRepGProp::VolumeProperties(r.shapes[0], props);
    else BRepGProp::SurfaceProperties(r.shapes[0], props);
    CHECK(props.Mass() == doctest::Approx(measure_pi * std::acos(-1.0)).epsilon(1e-6));
}

}  // namespace

TEST_CASE("surface loft uses one selected region per section") {
    const json a{{"kind", "region"}, {"sketch", "s1"}, {"index", 1}};
    const json b{{"kind", "region"}, {"sketch", "s2"}, {"centroid", {10, 0}}};
    json features = json::array({
        two_discs("s1", 0), two_discs("s2", 40),
        json{{"id", "wall"}, {"type", "surf_loft"}, {"sections", {a, b}}},
    });
    check_sheet_result(features, "surface", 1, 2 * 3 * 40);

    for (const json& bad : {json("s1"), json{{"kind", "region"}, {"sketch", "s1"}, {"index", 7}}}) {
        features.back()["sections"][0] = bad;
        auto r = compile_document(json{{"features", features}}, json::object());
        REQUIRE(r.statuses.size() == 3);
        CHECK_FALSE(r.statuses.back().ok);
        CHECK(r.body_count == 0);
    }
}

TEST_CASE("planar and extruded sheets retain both regions through thicken") {
    json features = json::array({
        two_discs("s1", 0),
        json{{"id", "panel"}, {"type", "surf_planar"}, {"profile", "s1"}},
    });
    double area_pi = 25 + 9;
    SUBCASE("two explicitly picked discs") {
        features.back()["profile"] = json::array({
            json{{"kind", "region"}, {"sketch", "s1"}, {"index", 1}},
            json{{"kind", "region"}, {"sketch", "s1"}, {"index", 0}},
        });
    }
    SUBCASE("two open cylindrical walls") {
        features.back()["type"] = "surf_extrude";
        features.back()["end"] = "blind";
        features.back()["depth"] = 20;
        area_pi = 2 * (5 + 3) * 20;
        auto one_side = features;
        one_side.push_back(json{{"id", "t"}, {"type", "surf_thicken"}, {"surface", "panel"},
                                {"thickness", 1}, {"side", "one"}, {"flip", true}});
        check_sheet_result(one_side, "solid", 0, ((36 - 25) + (16 - 9)) * 20);
    }
    check_sheet_result(features, "surface", 2, area_pi);
    features.push_back(json{{"id", "t"}, {"type", "surf_thicken"}, {"surface", "panel"},
                            {"thickness", 1}, {"side", "mid"}});
    check_sheet_result(features, "solid", 0, area_pi);
}

TEST_CASE("knit promotes all closed shells together and preserves every loose panel") {
    json features = json::array({
        two_discs("s1", 0), two_discs("s2", 20),
        json{{"id", "walls"}, {"type", "surf_extrude"}, {"profile", "s1"},
             {"end", "blind"}, {"depth", 20}},
        json{{"id", "base"}, {"type", "surf_planar"}, {"profile", "s1"}},
        json{{"id", "lid"}, {"type", "surf_planar"}, {"profile", "s2"}},
        json{{"id", "knit"}, {"type", "surf_knit"}, {"surfaces", {"walls", "base", "lid"}}},
    });
    SUBCASE("two capped cylinders") {
        check_sheet_result(features, "solid", 6, (25 + 9) * 20);
    }
    SUBCASE("one closed shell and one open shell") {
        features[4]["profile"] = json{{"kind", "region"}, {"sketch", "s2"}, {"index", 0}};
        check_sheet_result(features, "surface", 5, 320 + 34 + 25);
    }
    SUBCASE("one closed shell and a loose disc") {
        features[2]["profile"] = json{{"kind", "region"}, {"sketch", "s1"}, {"index", 0}};
        features[4]["profile"] = json{{"kind", "region"}, {"sketch", "s2"}, {"index", 0}};
        check_sheet_result(features, "surface", 4, 200 + 34 + 25);
    }
}

TEST_CASE("area and volume from the display mesh are what OCCT adds up") {
    const TopoDS_Shape drilled = BRepAlgoAPI_Cut(
        BRepPrimAPI_MakeBox(40, 30, 20).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(20, 15, -1), gp::DZ()), 6, 30).Shape()).Shape();
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(gp_Pnt(100, 0, 0), 9).Shape();
    gp_Trsf turn;
    turn.SetRotation(gp_Ax1(gp_Pnt(3, 4, 5), gp_Dir(1, 2, 3)), 0.7);
    TopoDS_Compound both;
    BRep_Builder().MakeCompound(both);
    BRep_Builder().Add(both, drilled.Moved(turn));
    BRep_Builder().Add(both, ball);

    const auto compare = [&] {
        TopoDS_Compound open;  // without one of its faces
        BRep_Builder().MakeCompound(open);
        TopExp_Explorer face(drilled, TopAbs_FACE);
        for (face.Next(); face.More(); face.Next()) BRep_Builder().Add(open, face.Current());
        for (const TopoDS_Shape& shape : {drilled, drilled.Reversed(), TopoDS_Shape(both),
                                          TopoDS_Shape(open)}) {
            GProp_GProps surface, volume;
            BRepGProp::SurfaceProperties(shape, surface, false, true);
            BRepGProp::VolumeProperties(shape, volume, false, false, true);
            CHECK(geom::shape_area(shape) == doctest::Approx(surface.Mass()).epsilon(1e-10));
            CHECK(geom::shape_volume(shape) == doctest::Approx(volume.Mass()).epsilon(1e-10));
        }
    };
    compare();  // no mesh yet: the exact values
    CHECK(geom::shape_volume(ball) == doctest::Approx(4.0 / 3 * std::acos(-1.0) * 729));
    BRepMesh_IncrementalMesh(drilled, 0.05);
    compare();  // one of the two meshed
    BRepMesh_IncrementalMesh(ball, 0.05);
    compare();
    CHECK(geom::shape_volume(ball) < 4.0 / 3 * std::acos(-1.0) * 729 - 1);
}
