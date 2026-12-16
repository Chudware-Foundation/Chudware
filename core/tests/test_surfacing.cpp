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
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS.hxx>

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

}  // namespace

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

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    bool found = false;
    for (const auto& s : r.statuses) {
        if (s.id == "r1") { found = true; CHECK_MESSAGE(s.ok, "surf_ruled(sketch) failed: " << s.error); }
        CHECK(s.ok);
    }
    CHECK(found);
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
