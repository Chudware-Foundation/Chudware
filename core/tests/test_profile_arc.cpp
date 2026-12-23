// Sketch-arc + path-wire suite — covers the profile.cpp edge/wire builder that feeds
// sweeps and profiles. Locks two round-3 fixes:
//   N-2: an `arc` entity HONORS its `ccw` flag (and reads angles as DEGREES), so a CW
//        sweep is the complementary arc of the CCW one — not byte-identical to it.
//   N-3: a path that MIXES `line` and `arc` entities stitches into ONE connected wire
//        even across a small float gap between an analytic line end and a trig arc end.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>

#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Wire.hxx>
#include <nlohmann/json.hpp>

#include "geom/features.h"
#include "geom/plane.h"
#include "geom/profile.h"

using nlohmann::json;
using chudware::geom::SketchPlane;
using chudware::geom::faces_from_solved_sketch;
using chudware::geom::wire_from_solved_sketch;

namespace {
constexpr double kPi = 3.14159265358979323846;

SketchPlane xy() {
    return SketchPlane::from(Eigen::Vector3d(0, 0, 0), Eigen::Vector3d(0, 0, 1));
}
double wire_length(const TopoDS_Wire& w) {
    GProp_GProps g;
    BRepGProp::LinearProperties(w, g);
    return g.Mass();
}
int edge_count(const TopoDS_Wire& w) {
    int n = 0;
    for (TopExp_Explorer ex(w, TopAbs_EDGE); ex.More(); ex.Next()) ++n;
    return n;
}
}  // namespace

// --- N-2: the `ccw` flag must change the arc that gets built. A 0->90 deg arc of r=10
//          is the 90 deg MINOR arc when ccw, and the 270 deg MAJOR arc when not.
TEST_CASE("arc entity honors ccw: minor vs major arc length") {
    const double r = 10.0;
    auto arc = [&](bool ccw) {
        json ents;
        ents["e1"] = {{"type", "arc"}, {"center", json::array({0.0, 0.0})}, {"radius", r},
                      {"start", 0.0}, {"end", 90.0}, {"ccw", ccw}};
        return wire_from_solved_sketch(ents, xy());
    };
    TopoDS_Wire minor = arc(true);
    TopoDS_Wire major = arc(false);
    REQUIRE_FALSE(minor.IsNull());
    REQUIRE_FALSE(major.IsNull());
    // Minor = 1/4 circumference; major = 3/4. Distinct (the bug made them identical).
    CHECK(wire_length(minor) == doctest::Approx(0.25 * 2.0 * kPi * r).epsilon(1e-3));
    CHECK(wire_length(major) == doctest::Approx(0.75 * 2.0 * kPi * r).epsilon(1e-3));
    CHECK(wire_length(major) > wire_length(minor) + 1.0);
}

// --- N-2b: angles are DEGREES, not radians — a half-circle (0..180) is pi*r long.
TEST_CASE("arc angles are degrees") {
    const double r = 5.0;
    json ents;
    ents["e1"] = {{"type", "arc"}, {"center", json::array({0.0, 0.0})}, {"radius", r},
                  {"start", 0.0}, {"end", 180.0}, {"ccw", true}};
    TopoDS_Wire w = wire_from_solved_sketch(ents, xy());
    REQUIRE_FALSE(w.IsNull());
    CHECK(wire_length(w) == doctest::Approx(kPi * r).epsilon(1e-3));
}

// --- N-3: a mixed line+arc path stitches into ONE wire across a small float gap.
TEST_CASE("mixed line+arc path stitches into one connected wire") {
    const double r = 10.0;
    json ents;
    // Arc 0->90 deg (minor): ends at (10,0) and (0,10).
    ents["e1"] = {{"type", "arc"}, {"center", json::array({0.0, 0.0})}, {"radius", r},
                  {"start", 0.0}, {"end", 90.0}, {"ccw", true}};
    // Line continues from (0,10) up to (0,25), but its start is 5e-5 off — a realistic
    // rounded-coordinate gap that the strict wire builder rejects and the tolerant
    // fallback must bridge.
    ents["e2"] = {{"type", "line"}, {"p1", json::array({0.0, 10.00005})},
                  {"p2", json::array({0.0, 25.0})}};
    TopoDS_Wire w = wire_from_solved_sketch(ents, xy());
    REQUIRE_FALSE(w.IsNull());          // the bug returned a NULL wire here
    CHECK(edge_count(w) == 2);          // both edges made it into the single wire
}

// --- N-3b: a genuinely BROKEN path (two disjoint pieces) still returns a null wire.
TEST_CASE("disconnected path returns no wire") {
    json ents;
    ents["e1"] = {{"type", "line"}, {"p1", json::array({0.0, 0.0})},
                  {"p2", json::array({10.0, 0.0})}};
    ents["e2"] = {{"type", "line"}, {"p1", json::array({50.0, 50.0})},
                  {"p2", json::array({60.0, 50.0})}};  // far away, no shared endpoint
    TopoDS_Wire w = wire_from_solved_sketch(ents, xy());
    CHECK(w.IsNull());
}

// --- slot / arc_slot expand into outline edges: a slot-only sketch is a closed profile.
TEST_CASE("slot-only sketch extrudes to a solid with the slot area") {
    json ents;
    ents["s1"] = {{"type", "slot"}, {"p1", json::array({0.0, 0.0})},
                  {"p2", json::array({20.0, 0.0})}, {"width", 6.0}};
    auto faces = chudware::geom::faces_from_solved_sketch(ents, xy());
    REQUIRE(faces.size() == 1);
    TopoDS_Shape solid =
        geom::extrude_face(faces[0], Eigen::Vector3d(0, 0, 1), 5.0);
    REQUIRE_FALSE(solid.IsNull());
    GProp_GProps g;
    BRepGProp::VolumeProperties(solid, g);
    const double area = 20.0 * 6.0 + kPi * 3.0 * 3.0;
    CHECK(g.Mass() == doctest::Approx(area * 5.0).epsilon(1e-4));
}

TEST_CASE("arc_slot-only sketch yields a face with the swept-band area") {
    json ents;  // 90 deg spine arc, R=10, width 4 => cap radius 2
    ents["a1"] = {{"type", "arc_slot"}, {"center", json::array({0.0, 0.0})},
                  {"radius", 10.0}, {"a0", 0.0}, {"a1", 90.0}, {"width", 4.0}};
    auto faces = chudware::geom::faces_from_solved_sketch(ents, xy());
    REQUIRE(faces.size() == 1);
    GProp_GProps g;
    BRepGProp::SurfaceProperties(faces[0], g);
    const double band = 0.25 * kPi * (12.0 * 12.0 - 8.0 * 8.0);
    CHECK(g.Mass() == doctest::Approx(band + kPi * 4.0).epsilon(1e-4));
}

TEST_CASE("an arc_slot angle far outside one turn is reduced, not counted down") {
    json ents;  // 1e17 is a whole number of degrees; its last bit is worth 16 of them
    ents["a1"] = {{"type", "arc_slot"}, {"center", json::array({0.0, 0.0})},
                  {"radius", 10.0}, {"a0", 1e17}, {"a1", 90.0}, {"width", 4.0}};
    CHECK_NOTHROW((void)faces_from_solved_sketch(ents, xy()));
    ents["a1"]["a0"] = 1e300;
    CHECK_NOTHROW((void)faces_from_solved_sketch(ents, xy()));
    ents["a1"]["a0"] = 3600.0;  // ten turns: the quarter slot of the case above
    const auto faces = faces_from_solved_sketch(ents, xy());
    REQUIRE(faces.size() == 1);
    GProp_GProps g;
    BRepGProp::SurfaceProperties(faces[0], g);
    CHECK(g.Mass() == doctest::Approx(0.25 * kPi * (12.0 * 12.0 - 8.0 * 8.0) + kPi * 4.0).epsilon(1e-4));
}

TEST_CASE("wrapped elliptical arcs join in the sketch plane, with either major axis") {
    for (double rx : {3.0, 8.0}) {
        const double ry = 11.0 - rx;
        const auto plane = SketchPlane::from({2, 7, 10}, {1, -2, 3});
        json arc{{"type", "ellipse_arc"}, {"center", {5, 4}}, {"rx", rx}, {"ry", ry},
                 {"rot", 30.0}, {"a0", 270}, {"a1", 90}};
        const Eigen::Vector2d mid(5, 4), dy(-0.5 * ry, std::sqrt(0.75) * ry);
        json ents{{"arc", arc}, {"chord", {{"type", "line"},
            {"p1", {mid.x() + dy.x(), mid.y() + dy.y()}},
            {"p2", {mid.x() - dy.x(), mid.y() - dy.y()}}}}};
        auto faces = faces_from_solved_sketch(ents, plane);
        REQUIRE(faces.size() == 1);
        GProp_GProps g;
        BRepGProp::SurfaceProperties(faces.front(), g);
        CHECK(g.Mass() == doctest::Approx(kPi * rx * ry / 2).epsilon(1e-7));
        const auto c = plane.project({g.CentreOfMass().X(), g.CentreOfMass().Y(), g.CentreOfMass().Z()});
        CHECK(c.x() == doctest::Approx(mid.x() + std::sqrt(0.75) * 4 * rx / (3 * kPi)));
        CHECK(c.y() == doctest::Approx(mid.y() + 2 * rx / (3 * kPi)));
    }
}

TEST_CASE("curved sketch profiles use the fitted curve instead of its control polygon") {
    json curve;
    double width = 16, height = 0, area = width * 10 / 3;
    SUBCASE("conic") {
        curve = {{"type", "conic"}, {"p0", {-8, 0}}, {"apex", {0, 10}}, {"p1", {8, 0}}, {"rho", 0.5}};
    }
    SUBCASE("style spline") {
        curve = {{"type", "style_spline"}, {"points", {{-8, 0}, {0, 10}, {8, 0}}}};
    }
    SUBCASE("parabolic segment") {
        curve = {{"type", "parabola"}, {"vertex", {0, 0}}, {"focus", {0, 2}}, {"t0", -8}, {"t1", 8}};
        height = 8;
        area = width * height * 2 / 3;
    }
    json entities{{"curve", curve}, {"chord", {{"type", "line"}, {"p1", {8, height}}, {"p2", {-8, height}}}}};
    const auto faces = faces_from_solved_sketch(entities, xy());
    REQUIRE(faces.size() == 1);
    GProp_GProps g;
    BRepGProp::SurfaceProperties(faces.front(), g);
    CHECK(g.Mass() == doctest::Approx(area).epsilon(1e-7));
}

TEST_CASE("unsupported-only sketch names the ignored entity types") {
    json ents;
    ents["w"] = {{"type", "wobble"}, {"p1", json::array({0.0, 0.0})}};
    CHECK_THROWS_WITH(chudware::geom::faces_from_solved_sketch(ents, xy()),
                      doctest::Contains("wobble"));
}

TEST_CASE("a material island keeps its own hole and its own region") {
    json entities;
    for (int i = 0; i < 4; ++i)
        entities["e" + std::to_string(i)] = {{"type", "circle"}, {"center", {0, 0}},
                                              {"radius", 12 - 3 * i}};
    auto area = [](const TopoDS_Face& face) {
        GProp_GProps g;
        BRepGProp::SurfaceProperties(face, g);
        return g.Mass();
    };
    const auto material = faces_from_solved_sketch(entities, xy());
    REQUIRE(material.size() == 2);
    CHECK(area(material[0]) == doctest::Approx(kPi * (144 - 81)));
    CHECK(area(material[1]) == doctest::Approx(kPi * (36 - 9)));

    const auto groups = chudware::geom::connected_material_regions(entities, xy());
    REQUIRE(groups.size() == 2);
    std::vector<chudware::geom::SketchRegionContours> contours;
    const auto picked = chudware::geom::all_region_faces_from_solved_sketch(entities, xy(), &contours);
    REQUIRE(contours.size() == 4);
    REQUIRE(picked.size() == contours.size());
    for (size_t i = 0; i < contours.size(); ++i) {
        CHECK(contours[i].depth == static_cast<int>(i));
        CHECK(contours[i].holes.size() == (i == 3 ? 0 : 1));
        if (i % 2 == 0) {
            REQUIRE(groups[i / 2].size() == 1);
            CHECK(area(picked[i]) == doctest::Approx(area(groups[i / 2][0])));
        }
    }
}
