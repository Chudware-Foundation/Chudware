// CAM geometry extraction: what the Pocket, Drill and Face commands machine on a real part.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Tool.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax2.hxx>

#include "cam/extract.h"

using nlohmann::json;

namespace {

TopoDS_Shape box(double x0, double y0, double z0, double x1, double y1, double z1) {
    return BRepPrimAPI_MakeBox(gp_Pnt(x0, y0, z0), gp_Pnt(x1, y1, z1)).Shape();
}
TopoDS_Shape cyl(double x, double y, double z0, double r, double h) {
    return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, z0), gp_Dir(0, 0, 1)), r, h).Shape();
}
TopoDS_Shape roundUprights(const TopoDS_Shape& s, double r) {
    BRepFilletAPI_MakeFillet f(s);
    for (TopExp_Explorer ex(s, TopAbs_EDGE); ex.More(); ex.Next()) {
        TopoDS_Vertex a, b;
        TopExp::Vertices(TopoDS::Edge(ex.Current()), a, b);
        const gp_Pnt p = BRep_Tool::Pnt(a), q = BRep_Tool::Pnt(b);
        if (std::hypot(p.X() - q.X(), p.Y() - q.Y()) < 1e-9) f.Add(r, TopoDS::Edge(ex.Current()));
    }
    return f.Shape();
}
json extract(const TopoDS_Shape& s, const char* kind) {
    const auto path = std::filesystem::temp_directory_path() / "chudware_test_cam_extract.brep";
    REQUIRE(BRepTools::Write(s, path.string().c_str()));
    json r = chudware::cam::cam_extract({{"path", path.string()}, {"kind", kind}});
    std::filesystem::remove(path);
    INFO(r.dump().substr(0, 400));
    REQUIRE_FALSE(r.contains("error"));
    return r;
}
double extent(const json& loop, int axis) {
    double lo = 1e30, hi = -1e30;
    for (auto& p : loop) { lo = std::min(lo, p[axis].get<double>()); hi = std::max(hi, p[axis].get<double>()); }
    return hi - lo;
}

// 120x80x20 plate on Z0..20: rounded outside, 88x48 pocket with a floor at Z12 and rounded
// corners, a 32 mm bore through that floor and four through holes.
TopoDS_Shape housing() {
    TopoDS_Shape s = roundUprights(box(-60, -40, 0, 60, 40, 20), 10);
    s = BRepAlgoAPI_Cut(s, roundUprights(box(-44, -24, 12, 44, 24, 30), 8)).Shape();
    s = BRepAlgoAPI_Cut(s, cyl(0, 0, -5, 16, 40)).Shape();
    for (double x : {-51.0, 51.0})
        for (double y : {-31.0, 31.0}) s = BRepAlgoAPI_Cut(s, cyl(x, y, -5, 3.3, 40)).Shape();
    return s;
}

}  // namespace

TEST_CASE("cam extract: rounded corners are not holes") {
    const json holes = extract(housing(), "holes")["holes"];
    REQUIRE(holes.size() == 5);
    CHECK(std::count_if(holes.begin(), holes.end(),
                        [](const json& h) { return std::fabs(h["dia"].get<double>() - 6.6) < 1e-6; }) == 4);
}

TEST_CASE("cam extract: bosses and slot ends are not holes, a blind hole keeps its depth") {
    TopoDS_Shape s = BRepAlgoAPI_Fuse(box(0, 0, 0, 100, 60, 10), cyl(20, 30, 10, 8, 10)).Shape();
    const TopoDS_Shape slot = BRepAlgoAPI_Fuse(
        BRepAlgoAPI_Fuse(box(50, 26, -1, 70, 34, 11), cyl(50, 30, -1, 4, 12)).Shape(),
        cyl(70, 30, -1, 4, 12)).Shape();
    s = BRepAlgoAPI_Cut(s, slot).Shape();
    s = BRepAlgoAPI_Cut(s, cyl(90, 30, 4, 2.5, 20)).Shape();
    const json holes = extract(s, "holes")["holes"];
    REQUIRE(holes.size() == 1);
    CHECK(holes[0]["x"].get<double>() == doctest::Approx(90));
    CHECK(holes[0]["z"].get<double>() - holes[0]["depth"].get<double>() == doctest::Approx(4));
}

TEST_CASE("cam extract: only drill the connected bore reachable from above") {
    TopoDS_Shape s = box(0, 0, 5, 100, 60, 21);
    s = BRepAlgoAPI_Cut(s, cyl(12, 30, 4, 4, 8)).Shape();   // underside only
    s = BRepAlgoAPI_Cut(s, cyl(32, 30, 4, 4, 6)).Shape();   // back
    s = BRepAlgoAPI_Cut(s, cyl(32, 30, 16, 4, 6)).Shape();  // front, 6 mm web
    s = BRepAlgoAPI_Cut(s, cyl(52, 30, 4, 3, 18)).Shape();  // through
    s = BRepAlgoAPI_Cut(s, cyl(52, 30, 18, 5, 4)).Shape();  // counterbore
    s = BRepAlgoAPI_Cut(s, cyl(72, 30, 8, 4, 9)).Shape();   // enclosed
    for (const char* kind : {"holes", "all"}) {
        const json info = extract(s, kind);
        REQUIRE(info["holes"].size() == 5);
        REQUIRE(info["points"].size() == 2);
        int count = 0;
        for (const auto& h : info["holes"]) {
            if (!h.at("top_accessible").get<bool>()) continue;
            ++count;
            const double x = h["x"];
            const double bottom = h["z"].get<double>() - h["depth"].get<double>();
            if (std::fabs(x - 32) < 1e-6) {
                CHECK(bottom == doctest::Approx(16));
                CHECK(h["depth"].get<double>() == doctest::Approx(5));
            } else {
                CHECK(x == doctest::Approx(52));
                CHECK(h["kind"] == "counterbore");
                CHECK(bottom == doctest::Approx(5));
            }
        }
        CHECK(count == 2);
    }
}

TEST_CASE("cam extract: axial access checks the full diameter and rejects tilted holes") {
    TopoDS_Shape s = box(0, 0, 0, 100, 60, 16);
    s = BRepAlgoAPI_Cut(s, cyl(20, 30, 4, 6, 13)).Shape();
    // A lip over the rim leaves the axis open, but a vertical cutter cannot fit.
    s = BRepAlgoAPI_Fuse(s, box(24, 20, 16, 40, 40, 20)).Shape();
    const auto tilted = BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(70, 30, -2), gp_Dir(0.1, 0, 1)), 4, 25).Shape();
    s = BRepAlgoAPI_Cut(s, tilted).Shape();
    const json info = extract(s, "holes");
    REQUIRE(info["holes"].size() == 2);
    CHECK(info["points"].empty());
    for (const auto& h : info["holes"]) CHECK_FALSE(h.at("top_accessible").get<bool>());
}

TEST_CASE("cam extract: a pocket is its own outline and floor, not the part outline") {
    const json pockets = extract(housing(), "pockets")["pockets"];
    REQUIRE(pockets.size() == 1);
    CHECK(pockets[0]["z"].get<double>() == doctest::Approx(12));
    CHECK(extent(pockets[0]["outer"], 0) == doctest::Approx(88).epsilon(1e-3));
    CHECK(extent(pockets[0]["outer"], 1) == doctest::Approx(48).epsilon(1e-3));
    CHECK(pockets[0]["holes"].empty());  // the bore through the floor is not an island
}

TEST_CASE("cam extract: islands stay, steps and closed cavities are not pockets") {
    TopoDS_Shape s = BRepAlgoAPI_Cut(box(0, 0, 0, 100, 60, 20), box(10, 10, 5, 60, 50, 30)).Shape();
    s = BRepAlgoAPI_Fuse(s, cyl(35, 30, 5, 6, 10)).Shape();       // island
    s = BRepAlgoAPI_Cut(s, box(90, -1, 10, 101, 61, 30)).Shape();  // step open to the side
    s = BRepAlgoAPI_Cut(s, box(70, 20, 5, 80, 40, 10)).Shape();    // cavity with a roof
    const json pockets = extract(s, "pockets")["pockets"];
    // The post is lower than the part, so the pocket is first cleared down to the post's top,
    // then around the post down to the floor.
    REQUIRE(pockets.size() == 2);
    CHECK(pockets[0]["z"].get<double>() == doctest::Approx(15));
    CHECK(pockets[0]["holes"].empty());
    CHECK(pockets[1]["z"].get<double>() == doctest::Approx(5));
    REQUIRE(pockets[1]["holes"].size() == 1);
    CHECK(extent(pockets[1]["holes"][0], 0) == doctest::Approx(12).epsilon(1e-2));
}

TEST_CASE("cam extract: a fine section keeps the whole outline") {
    // A 72 mm router plate in 3 mm sheet: rounded corners, a bolt circle and a centre
    // cut-out. At deflection 0.01 and 0.005 the outline used to come back cut off.
    TopoDS_Shape s = roundUprights(box(-36, -36, 0, 36, 36, 3), 6);
    s = BRepAlgoAPI_Cut(s, roundUprights(box(-12, -8, -1, 12, 8, 4), 3)).Shape();
    for (double x : {-28.0, 28.0})
        for (double y : {-28.0, 28.0}) s = BRepAlgoAPI_Cut(s, cyl(x, y, -1, 1.6, 5)).Shape();
    const auto path = std::filesystem::temp_directory_path() / "chudware_test_cam_section.brep";
    REQUIRE(BRepTools::Write(s, path.string().c_str()));
    for (double defl : {0.05, 0.01, 0.005}) {
        CAPTURE(defl);
        const json r = chudware::cam::cam_extract(
            {{"path", path.string()}, {"kind", "section"}, {"z", 1.5}, {"deflection", defl}});
        INFO(r.dump().substr(0, 300));
        REQUIRE_FALSE(r.contains("error"));
        REQUIRE(r["regions"].size() == 1);
        const json& reg = r["regions"][0];
        CHECK(extent(reg["outer"], 0) == doctest::Approx(72).epsilon(1e-3));
        CHECK(extent(reg["outer"], 1) == doctest::Approx(72).epsilon(1e-3));
        CHECK(reg["holes"].size() == 5);
        double a = 0;
        const json& o = reg["outer"];
        for (size_t i = 0; i < o.size(); ++i) {
            const json& p = o[i];
            const json& q = o[(i + 1) % o.size()];
            a += p[0].get<double>() * q[1].get<double>() - q[0].get<double>() * p[1].get<double>();
        }
        // 72 x 72 less the four r6 corner fillets
        CHECK(std::fabs(a) * 0.5 == doctest::Approx(72.0 * 72.0 - 4 * (36.0 - 9.0 * M_PI)).epsilon(1e-3));
    }
    std::filesystem::remove(path);
}
