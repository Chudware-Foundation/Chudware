// geom/joint_finder: the bolt or weld at a picked face or edge, on parts built here so that
// every expected point is known from the drawing.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <gp_Ax2.hxx>

#include "geom/joint_finder.h"

using namespace chudware::geom;
using doctest::Approx;

namespace {

TopoDS_Shape box(double x, double y, double z, double dx, double dy, double dz) {
    return BRepPrimAPI_MakeBox(gp_Pnt(x, y, z), dx, dy, dz).Shape();
}

TopoDS_Shape drill(const TopoDS_Shape& s, double x, double y, double z, double r, double depth) {
    return BRepAlgoAPI_Cut(s, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, z), gp_Dir(0, 0, 1)), r, depth).Shape()).Shape();
}

gp_Pnt centre(const TopoDS_Shape& s) {
    GProp_GProps g;
    s.ShapeType() == TopAbs_FACE ? BRepGProp::SurfaceProperties(s, g) : BRepGProp::LinearProperties(s, g);
    return g.CentreOfMass();
}

// The face or edge of the part whose middle is here.
TopoDS_Shape at(const TopoDS_Shape& part, TopAbs_ShapeEnum kind, double x, double y, double z) {
    for (TopExp_Explorer e(part, kind); e.More(); e.Next())
        if (centre(e.Current()).Distance(gp_Pnt(x, y, z)) < 1e-3) return e.Current();
    FAIL("no such face or edge");
    return {};
}

void same(const gp_Pnt& p, double x, double y, double z) { CHECK(p.Distance(gp_Pnt(x, y, z)) < 1e-4); }

}  // namespace

TEST_CASE("bolt: through two plates, with its matching neighbours") {
    TopoDS_Shape lower = box(0, 0, 0, 100, 50, 12), upper = box(0, 0, 12, 100, 50, 8);
    for (double x : {20.0, 50.0, 80.0}) {
        lower = drill(lower, x, 25, -1, 4.5, 14);
        upper = drill(upper, x, 25, 11, 4.5, 10);
    }
    upper = drill(upper, 20, 10, 11, 2.0, 10);  // a small hole that is not part of the pattern
    const auto parts = solid_parts({lower, upper});
    REQUIRE(parts.size() == 2);
    std::string why;
    const auto bolts = bolts_at(parts, at(parts[1], TopAbs_FACE, 50, 25, 16), 0.5, why);
    INFO(why);
    REQUIRE(bolts.size() == 3);
    same(bolts[0].head, 50, 25, 20);
    same(bolts[0].nut, 50, 25, 0);
    CHECK_FALSE(bolts[0].tapped);
    CHECK(bolts[0].hole_diameter == Approx(9));
    CHECK(bolts[0].parts == std::vector<int>{1, 0});
    // The round edge of the hole finds the same bolt.
    CHECK(bolts_at(parts, at(parts[0], TopAbs_EDGE, 80, 25, 0), 0.5, why).front().head.Distance(gp_Pnt(80, 25, 20)) < 1e-4);
    CHECK(bolts_at(parts, at(parts[1], TopAbs_FACE, 20, 10, 16), 0.5, why).empty());
    CHECK(why.find("Only one part") != std::string::npos);
    CHECK(bolts_at(parts, at(parts[1], TopAbs_FACE, 0, 25, 16), 0.5, why).empty());
    CHECK(why.find("not a bolt hole") != std::string::npos);
}

TEST_CASE("bolt: a counterbored cover on a tapped block") {
    const TopoDS_Shape block = drill(box(0, 0, 0, 40, 40, 40), 20, 20, 20, 3.4, 21);  // M8 tap drill, 20 deep
    const TopoDS_Shape cover = drill(drill(box(0, 0, 40, 40, 40, 15), 20, 20, 39, 4.5, 20), 20, 20, 47, 7.5, 10);
    const auto parts = solid_parts({block, cover});
    std::string why;
    // The pick is the counterbore; the head sits on its floor, 7 mm above the block.
    const auto bolts = bolts_at(parts, at(parts[1], TopAbs_FACE, 20, 20, 51), 0.5, why);
    INFO(why);
    REQUIRE(bolts.size() == 1);
    CHECK(bolts[0].tapped);
    same(bolts[0].head, 20, 20, 47);
    same(bolts[0].nut, 20, 20, 40);
    CHECK(bolts[0].hole_diameter == Approx(9));
    CHECK(bolts[0].tapped_diameter == Approx(6.8));
    CHECK(bolts[0].thread_depth == Approx(20));
}

TEST_CASE("weld: a rib on a plate, by edge, by its side and by the plate") {
    const auto parts = solid_parts({box(-30, 0, 0, 60, 40, 10), box(-3, 5, 10, 6, 30, 30)});
    std::string why;
    const auto one = welds_at(parts, at(parts[1], TopAbs_EDGE, 3, 20, 10), 0.5, why);
    INFO(why);
    REQUIRE(one.size() == 1);
    CHECK_FALSE(one[0].butt);
    CHECK(one[0].thickness == Approx(6).epsilon(1e-3));
    REQUIRE(one[0].path.size() == 2);
    CHECK(one[0].path[0].Distance(one[0].path[1]) == Approx(30));
    CHECK(one[0].path[0].X() == Approx(3));
    CHECK(welds_at(parts, at(parts[1], TopAbs_FACE, 3, 20, 25), 0.5, why).size() == 1);
    CHECK(welds_at(parts, at(parts[0], TopAbs_FACE, 0, 20, 10), 0.5, why).size() == 4);  // all around
    CHECK(welds_at(parts, at(parts[1], TopAbs_FACE, 0, 20, 40), 0.5, why).empty());
    CHECK(why.find("No weld fits here") != std::string::npos);
}

TEST_CASE("weld: the same rib drawn as one solid with its plate") {
    const auto parts = solid_parts({BRepAlgoAPI_Fuse(box(-30, 0, 0, 60, 40, 10), box(-3, 5, 10, 6, 30, 30)).Shape()});
    REQUIRE(parts.size() == 1);
    std::string why;
    const auto one = welds_at(parts, at(parts[0], TopAbs_EDGE, 3, 20, 10), 0.5, why);
    INFO(why);
    REQUIRE(one.size() == 1);
    CHECK_FALSE(one[0].butt);
    CHECK(one[0].thickness == Approx(6).epsilon(1e-3));
    REQUIRE(one[0].path.size() == 2);
    CHECK(one[0].path[0].Distance(one[0].path[1]) == Approx(30));
    CHECK(one[0].path[0].X() == Approx(3));
    CHECK(welds_at(parts, at(parts[0], TopAbs_FACE, 3, 20, 25), 0.5, why).size() == 1);
    CHECK(welds_at(parts, at(parts[0], TopAbs_FACE, 0, 20, 0), 0.5, why).empty());  // its edges all point outwards
    CHECK(welds_at(parts, at(parts[0], TopAbs_EDGE, 3, 20, 40), 0.5, why).empty());
    // A tube is welded round here too.
    const TopoDS_Shape boss = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 10), gp_Dir(0, 0, 1)), 20, 50).Shape();
    const auto round = solid_parts({drill(BRepAlgoAPI_Fuse(box(-40, -40, 0, 80, 80, 10), boss).Shape(), 0, 0, -1, 17, 80)});
    REQUIRE(round.size() == 1);
    TopoDS_Shape outside;
    for (TopExp_Explorer e(round[0], TopAbs_FACE); e.More(); e.Next()) {
        const BRepAdaptor_Surface s(TopoDS::Face(e.Current()));
        if (s.GetType() == GeomAbs_Cylinder && s.Cylinder().Radius() > 19) outside = e.Current();
    }
    const auto ring = welds_at(round, outside, 0.5, why);
    REQUIRE(ring.size() == 1);
    CHECK(ring[0].path.size() == 25);
    CHECK(ring[0].thickness == Approx(3).epsilon(1e-2));
}

TEST_CASE("weld: only the part of an edge that touches") {
    // A 100 mm bar crossing a 40 mm wide plate, with a gap a welder would still fill.
    const auto parts = solid_parts({box(0, 0, 0, 40, 60, 8), box(-30, 20, 8.3, 100, 10, 10)});
    std::string why;
    const auto welds = welds_at(parts, at(parts[1], TopAbs_EDGE, 20, 20, 8.3), 0.5, why);
    INFO(why);
    REQUIRE(welds.size() == 1);
    CHECK(welds[0].path[0].Distance(welds[0].path[1]) == Approx(40).epsilon(0.03));
    CHECK(welds_at(parts, at(parts[1], TopAbs_EDGE, 20, 20, 8.3), 0.1, why).empty());
}

TEST_CASE("weld: plates edge to edge are a butt weld, a tube on a plate is welded round") {
    std::string why;
    const auto plates = solid_parts({box(0, 0, 0, 50, 80, 6), box(50, 0, 0, 50, 80, 6)});
    const auto seam = welds_at(plates, at(plates[0], TopAbs_EDGE, 50, 40, 6), 0.5, why);
    INFO(why);
    REQUIRE(seam.size() == 1);
    CHECK(seam[0].butt);
    CHECK(seam[0].thickness == Approx(6).epsilon(1e-3));

    const TopoDS_Shape tube = drill(BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 10), gp_Dir(0, 0, 1)), 20, 50).Shape(), 0, 0, 9, 17, 60);
    const auto parts = solid_parts({box(-40, -40, 0, 80, 80, 10), tube});
    TopoDS_Shape outside;
    for (TopExp_Explorer e(parts[1], TopAbs_FACE); e.More(); e.Next()) {
        const BRepAdaptor_Surface s(TopoDS::Face(e.Current()));
        if (s.GetType() == GeomAbs_Cylinder && s.Cylinder().Radius() > 19) outside = e.Current();
    }
    const auto round = welds_at(parts, outside, 0.5, why);
    REQUIRE(round.size() == 1);
    CHECK_FALSE(round[0].butt);
    CHECK(round[0].path.size() == 25);
    CHECK(round[0].thickness == Approx(3).epsilon(1e-2));
    CHECK(round[0].path.front().Distance(round[0].path.back()) < 1e-6);
}
