// One row of elements through thin curved sheets (sim/sheet_mesh.h): every node on the surface, right-handed elements, the volume of the part, and no mesh
// for parts that only look like such a sheet.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include <Eigen/Geometry>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeRevol.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <GC_MakeArcOfCircle.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <gp_Ax2.hxx>

#include "sim/sheet_mesh.h"

using namespace chudware::sim;

namespace {

constexpr double kPi = 3.14159265358979323846;

gp_Ax2 up_from(double z) { return {gp_Pnt(0, 0, z), gp_Dir(0, 0, 1)}; }
TopoDS_Shape rod(double radius, double height, double z = 0) { return BRepPrimAPI_MakeCylinder(up_from(z), radius, height).Shape(); }
TopoDS_Shape drill(double radius, double z) { return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, z), gp_Dir(1, 0, 0)), radius, 500).Shape(); }
TopoDS_Shape cut(const TopoDS_Shape& a, const TopoDS_Shape& b) { return BRepAlgoAPI_Cut(a, b).Shape(); }
TopoDS_Shape tube(double inner, double wall, double height) { return cut(rod(inner + wall, height), rod(inner, height + 20, -10)); }
double volume_of(const TopoDS_Shape& shape) {
    GProp_GProps all;
    BRepGProp::VolumeProperties(shape, all);
    return all.Mass();
}

TopoDS_Shape cone(double low, double high, double height, double wall) {
    const double across = wall / std::cos(std::atan((low - high) / height));
    return cut(BRepPrimAPI_MakeCone(up_from(0), low, high, height).Shape(), BRepPrimAPI_MakeCone(up_from(0), low - across, high - across, height).Shape());
}

TopoDS_Shape dome(double inner, double wall) {
    return cut(cut(BRepPrimAPI_MakeSphere(inner + wall).Shape(), BRepPrimAPI_MakeSphere(inner).Shape()),
               BRepPrimAPI_MakeBox(gp_Pnt(-500, -500, -500), gp_Pnt(500, 500, 0)).Shape());
}

// A flat plate that runs through a bend into another one, 60 degrees on, 100 mm deep.
TopoDS_Shape bent(double inner, double wall) {
    const double turn = kPi / 3, outer = inner + wall;
    const auto on = [&](double r, double a) { return gp_Pnt(r * std::sin(a), 0, r * std::cos(a)); };
    const auto beyond = [&](double r) { return gp_Pnt(on(r, turn).X() + 80 * std::cos(turn), 0, on(r, turn).Z() - 80 * std::sin(turn)); };
    BRepBuilderAPI_MakeWire wire;
    const auto line = [&](const gp_Pnt& a, const gp_Pnt& b) { wire.Add(BRepBuilderAPI_MakeEdge(a, b).Edge()); };
    line(gp_Pnt(-80, 0, outer), on(outer, 0));
    wire.Add(BRepBuilderAPI_MakeEdge(GC_MakeArcOfCircle(on(outer, 0), on(outer, turn / 2), on(outer, turn)).Value()).Edge());
    line(on(outer, turn), beyond(outer));
    line(beyond(outer), beyond(inner));
    line(beyond(inner), on(inner, turn));
    wire.Add(BRepBuilderAPI_MakeEdge(GC_MakeArcOfCircle(on(inner, turn), on(inner, turn / 2), on(inner, 0)).Value()).Edge());
    line(on(inner, 0), gp_Pnt(-80, 0, inner));
    line(gp_Pnt(-80, 0, inner), gp_Pnt(-80, 0, outer));
    return BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(), gp_Vec(0, 100, 0)).Shape();
}

// The head of a tank: a flat middle, a knuckle and a straight rim.
TopoDS_Shape dished(double radius, double knuckle, double wall) {
    BRepBuilderAPI_MakeWire wire;
    const double inner = knuckle - wall, flat = radius - knuckle, half = std::sqrt(0.5);
    const auto line = [&](const gp_Pnt& a, const gp_Pnt& b) { wire.Add(BRepBuilderAPI_MakeEdge(a, b).Edge()); };
    const auto arc = [&](double r, bool back) {
        const gp_Pnt top(flat, 0, r), middle(flat + half * r, 0, half * r), side(flat + r, 0, 0);
        wire.Add(BRepBuilderAPI_MakeEdge(GC_MakeArcOfCircle(back ? side : top, middle, back ? top : side).Value()).Edge());
    };
    line(gp_Pnt(0, 0, knuckle), gp_Pnt(flat, 0, knuckle));
    arc(knuckle, false);
    line(gp_Pnt(radius, 0, 0), gp_Pnt(radius, 0, -40));
    line(gp_Pnt(radius, 0, -40), gp_Pnt(radius - wall, 0, -40));
    line(gp_Pnt(radius - wall, 0, -40), gp_Pnt(radius - wall, 0, 0));
    arc(inner, true);
    line(gp_Pnt(flat, 0, inner), gp_Pnt(0, 0, inner));
    line(gp_Pnt(0, 0, inner), gp_Pnt(0, 0, knuckle));
    return BRepPrimAPI_MakeRevol(BRepBuilderAPI_MakeFace(wire.Wire()).Face(), gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1))).Shape();
}

bool mesh(const TopoDS_Shape& shape, SheetMesh& out, double side = 0.0) {
    return mesh_sheet(shape, [](double radius, double wall) { return radius > 20 * wall; },
                      [&](double, double) {
                          SheetSize size;
                          size.side_mm = side;
                          return size;
                      },
                      [] {}, out);
}

}  // namespace

TEST_CASE("thin curved sheets of any outline get one sound row of elements") {
    struct Case {
        const char* name;
        TopoDS_Shape shape;
        double wall;
    };
    const Case cases[] = {{"tube", tube(50, 0.5, 60), 0.5},
                          {"tube with two holes", cut(cut(tube(50, 0.5, 60), drill(4, 20)), drill(9, 42)), 0.5},
                          {"tube with a notch in its rim", cut(tube(50, 0.5, 60), drill(8, 60)), 0.5},
                          {"cone", cone(80, 40, 70, 0.5), 0.5},
                          {"dome", dome(50, 0.5), 0.5},
                          {"dome with a hole", cut(dome(50, 0.5), rod(6, 100)), 0.5},
                          {"bent plate", bent(40, 1), 1.0},
                          {"head of a tank", dished(60, 15, 0.5), 0.5},
                          {"half a tube", cut(tube(50, 0.5, 60), BRepPrimAPI_MakeBox(gp_Pnt(-100, -100, -10), gp_Pnt(100, 0, 100)).Shape()), 0.5}};
    for (const Case& c : cases) {
        INFO(std::string(c.name));
        SheetMesh sheet;
        REQUIRE(mesh(c.shape, sheet));
        CHECK(sheet.thickness_mm == doctest::Approx(c.wall).epsilon(1e-4));
        CHECK(sheet.tets.size() < 150000);

        double volume = 0.0;
        std::map<std::array<std::uint32_t, 3>, int> faces;
        std::vector<char> used(sheet.nodes.size(), 0);
        bool right_handed = true;
        for (const auto& t : sheet.tets) {
            const auto& p = sheet.nodes;
            const double six = (p[t[1]] - p[t[0]]).cross(p[t[2]] - p[t[0]]).dot(p[t[3]] - p[t[0]]);
            right_handed &= six > 0.0;
            volume += six / 6;
            for (int skip = 0; skip < 4; ++skip) {
                std::array<std::uint32_t, 3> face{};
                for (int i = 0, j = 0; i < 4; ++i)
                    if (i != skip) face[j++] = t[i];
                std::sort(face.begin(), face.end());
                ++faces[face];
            }
            for (const auto n : t) used[n] = 1;
        }
        CHECK(right_handed);
        CHECK(std::all_of(used.begin(), used.end(), [](char u) { return u == 1; }));
        CHECK(volume == doctest::Approx(volume_of(c.shape)).epsilon(0.005));
        // Closed: every face belongs to two elements or to the outside, whose sides all meet in pairs.
        bool shared = true;
        std::map<std::array<std::uint32_t, 2>, int> sides;
        for (const auto& [face, count] : faces) {
            shared &= count <= 2;
            if (count == 1)
                for (int i = 0; i < 3; ++i) ++sides[{face[i == 2 ? 0 : i], face[i == 0 ? 1 : 2]}];
        }
        CHECK(shared);
        CHECK(std::all_of(sides.begin(), sides.end(), [](const auto& s) { return s.second == 2; }));

        TopExp_Explorer shell(c.shape, TopAbs_SHELL);
        double farthest = 0.0;
        for (std::size_t n = 0; n < sheet.nodes.size(); n += 1 + sheet.nodes.size() / 300) {
            const Eigen::Vector3d& p = sheet.nodes[n];
            farthest = std::max(farthest, BRepExtrema_DistShapeShape(BRepBuilderAPI_MakeVertex(gp_Pnt(p.x(), p.y(), p.z())).Vertex(), shell.Current()).Value());
        }
        CHECK(farthest < 1e-5);
    }
}

TEST_CASE("parts that are no even sheet are left to the other meshers") {
    SheetMesh sheet;
    CHECK_FALSE(mesh(BRepPrimAPI_MakeBox(100, 100, 1).Shape(), sheet));                              // flat
    CHECK_FALSE(mesh(tube(50, 5, 60), sheet));                                                      // thick
    CHECK_FALSE(mesh(cut(rod(51, 60), rod(50, 60, 1)), sheet));                                     // closed by a floor
    CHECK_FALSE(mesh(cut(rod(51, 60), BRepPrimAPI_MakeCone(up_from(0), 50, 50.5, 60).Shape()), sheet));  // not even
    CHECK_FALSE(mesh(BRepAlgoAPI_Fuse(tube(50, 0.5, 60), cut(rod(60, 3), rod(50.2, 3))).Shape(), sheet));  // with a flange
    CHECK_FALSE(mesh(cut(tube(50, 0.5, 60), tube(50.3, 1, 30)), sheet));                            // thinner below
    CHECK_FALSE(mesh(cut(tube(50, 0.5, 60), cut(drill(5, 30), rod(50.2, 60))), sheet));             // a hole that does not go through
}

TEST_CASE("a sheet keeps the size asked for, and makes it smaller beside a small hole") {
    const TopoDS_Shape part = cut(tube(50, 0.5, 60), drill(2, 30));
    SheetMesh coarse, fine;
    REQUIRE(mesh(part, coarse, 1.7));
    REQUIRE(mesh(part, fine, 0.85));
    CHECK(fine.tets.size() > 3 * coarse.tets.size());
    const auto at_hole = [](const SheetMesh& sheet) {
        int found = 0;
        for (const auto& p : sheet.nodes) found += p.x() > 0 && std::hypot(p.x(), p.y()) > 50.49 && std::abs(std::hypot(p.y(), p.z() - 30) - 2) < 1e-6;
        return found;
    };
    CHECK(at_hole(coarse) >= 18);  // 24 as a rule
    CHECK(at_hole(fine) >= 18);
}
