// CAM geometry extraction: what the Pocket, Drill and Face commands machine on a real part.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <set>
#include <utility>
#include <vector>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax2.hxx>

#include "cam/extract.h"
#include "cam/operations.h"
#include "cam/sheet_metal.h"
#include "doc/session.h"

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
json extract(const TopoDS_Shape& s, const char* kind, double deflection = 0.1) {
    const auto path = std::filesystem::temp_directory_path() / "chudware_test_cam_extract.brep";
    REQUIRE(BRepTools::Write(s, path.string().c_str()));
    json r = chudware::cam::cam_extract({{"path", path.string()}, {"kind", kind},
                                            {"deflection", deflection}});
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

TEST_CASE("cam extract: a hole is open when nothing stands in it, over it or across it") {
    TopoDS_Shape s = box(0, 0, 0, 120, 60, 16);
    const auto countersink = BRepPrimAPI_MakeCone(
        gp_Ax2(gp_Pnt(15, 30, 13), gp_Dir(0, 0, 1)), 3, 6, 3).Shape();
    s = BRepAlgoAPI_Cut(BRepAlgoAPI_Cut(s, cyl(15, 30, -1, 3, 18)).Shape(), countersink).Shape();
    s = BRepAlgoAPI_Cut(s, cyl(35, 30, 4, 4, 13)).Shape();
    s = BRepAlgoAPI_Fuse(s, cyl(35, 30, 3, 1.5, 7)).Shape();  // a pin on the floor of the hole
    s = BRepAlgoAPI_Cut(s, cyl(55, 30, 4, 4, 13)).Shape();    // under another body
    s = BRepAlgoAPI_Cut(s, cyl(75, 30, -1, 4, 18)).Shape();
    s = BRepAlgoAPI_Cut(s, BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(75, -1, 8), gp_Dir(0, 1, 0)), 2, 62).Shape()).Shape();  // crosses the hole
    s = BRepAlgoAPI_Cut(s, cyl(95, 30, 4, 4, 13)).Shape();    // beside a step that keeps clear
    s = BRepAlgoAPI_Fuse(s, box(99.5, 0, 16, 120, 60, 24)).Shape();
    TopoDS_Compound both;
    BRep_Builder builder;
    builder.MakeCompound(both);
    builder.Add(both, s);
    builder.Add(both, box(50, 25, 20, 60, 35, 22));
    const json holes = extract(both, "holes")["holes"];
    const auto open = [&](double x) {
        for (const auto& h : holes)
            if (std::fabs(h["x"].get<double>() - x) < 1e-6) return h.at("top_accessible").get<bool>();
        FAIL("no hole at x = " << x);
        return false;
    };
    CHECK(open(15));
    CHECK_FALSE(open(35));
    CHECK_FALSE(open(55));
    CHECK(open(75));
    CHECK(open(95));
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

TEST_CASE("cam extract: every pocket is found, at any deflection") {
    const auto cut = [](TopoDS_Shape& s, const TopoDS_Shape& tool) { s = BRepAlgoAPI_Cut(s, tool).Shape(); };
    const auto join = [](TopoDS_Shape& s, const TopoDS_Shape& tool) { s = BRepAlgoAPI_Fuse(s, tool).Shape(); };
    TopoDS_Shape s = box(-100, -60, 0, 100, 60, 20);
    cut(s, box(-90, 30, 12, -60, 50, 30));                          // sharp corners
    cut(s, roundUprights(box(-50, 30, 12, -20, 50, 30), 2));        // rounded corners
    cut(s, cyl(0, 40, 12, 10, 20));                                 // round
    cut(s, cyl(20, 40, 12, 1, 20));                                 // a small blind hole
    cut(s, roundUprights(box(30, 38, 12, 60, 42, 30), 1.999));      // a slot
    cut(s, cyl(80, 40, 10, 12, 20));                                // a narrow ring around a post
    join(s, cyl(80, 40, 5, 11, 15));
    cut(s, roundUprights(box(-90, -10, 14, -50, 15, 30), 3));       // a pocket within a pocket
    cut(s, cyl(-70, 2, 9, 6, 20));
    cut(s, roundUprights(box(-40, -10, 12, -10, 15, 30), 2));       // a hole through the floor
    cut(s, cyl(-25, 2, -5, 5, 30));
    join(s, cyl(20, 0, 15, 8, 9));                                  // a boss on the top is no pocket,
    cut(s, cyl(45, 0, -5, 6, 40));                                  // nor is a through hole,
    cut(s, box(-110, -40, 12, 110, -30, 30));                       // a channel open at both ends,
    cut(s, box(60, -10, 8, 90, 10, 12));                            // or a floor partly under a roof
    cut(s, box(68, -10, 11, 82, 10, 30));
    // Two bodies that only stand on the plate: a ring closes off a pocket, a block does not.
    const TopoDS_Shape ring = BRepAlgoAPI_Cut(cyl(-50, -50, 20, 8, 6), cyl(-50, -50, 19, 5, 8)).Shape();
    BRep_Builder b;
    TopoDS_Compound all;
    b.MakeCompound(all);
    for (const TopoDS_Shape& body : {s, ring, box(0, -55, 20, 10, -45, 24)}) b.Add(all, body);

    const double pi = std::acos(-1.0);
    struct Pocket { double z, x, y, outer, islands, around; };
    const std::vector<Pocket> want = {
        {12, -75, 40, 600, 0, 100},
        {12, -35, 40, 600 - (4 - pi) * 4, 0, 100 - (8 - 2 * pi) * 2},
        {12, 0, 40, pi * 100, 0, 20 * pi},
        {12, 20, 40, pi, 0, 2 * pi},
        {12, 45, 40, 120 - (4 - pi) * 1.999 * 1.999, 0, 68 - (8 - 2 * pi) * 1.999},
        {10, 80, 40, pi * 144, pi * 121, 46 * pi},
        {14, -70, 2.5, 1000 - (4 - pi) * 9, 0, 130 - (8 - 2 * pi) * 3},
        {9, -70, 2, pi * 36, 0, 12 * pi},
        {12, -25, 2.5, 750 - (4 - pi) * 4, 0, 110 - (8 - 2 * pi) * 2},
        {20, -50, -50, pi * 25, 0, 10 * pi},
    };
    const auto area = [](const json& loop) {
        double a = 0;
        for (size_t i = 0, j = loop.size() - 1; i < loop.size(); j = i++)
            a += 0.5 * (loop[j][0].get<double>() * loop[i][1].get<double>() -
                        loop[i][0].get<double>() * loop[j][1].get<double>());
        return std::fabs(a);
    };
    const auto middle = [](const json& loop, int axis) {
        double lo = 1e30, hi = -1e30;
        for (auto& p : loop) { lo = std::min(lo, p[axis].get<double>()); hi = std::max(hi, p[axis].get<double>()); }
        return 0.5 * (lo + hi);
    };
    for (const double deflection : {0.005, 0.02, 0.1, 0.5, 1.0, 5.0}) {
        CAPTURE(deflection);
        const json got = extract(all, "pockets", deflection)["pockets"];
        CHECK(got.size() == want.size());
        for (const Pocket& w : want) {
            CAPTURE(w.x);
            CAPTURE(w.z);
            int matches = 0;
            for (const json& p : got) {
                if (std::fabs(p["z"].get<double>() - w.z) > 1e-6 ||
                    std::hypot(middle(p["outer"], 0) - w.x, middle(p["outer"], 1) - w.y) > 1.0 + deflection)
                    continue;
                ++matches;
                double islands = 0;
                for (const json& h : p["holes"]) islands += area(h);
                CHECK(p["holes"].size() == (w.islands > 0 ? 1 : 0));
                // An outline of chords may cut each corner by the deflection, but no more.
                CHECK(std::fabs(area(p["outer"]) - w.outer) <= deflection * w.around + 1e-3);
                CHECK(std::fabs(islands - w.islands) <= deflection * w.around + 1e-3);
            }
            CHECK(matches == 1);
        }
    }
}

TEST_CASE("cam extract: a plate with many pockets is read in seconds") {
    // Every floor used to cut the whole part again, though there are only two depths here.
    constexpr int kSide = 9;
    TopoDS_Compound tools;
    BRep_Builder builder;
    builder.MakeCompound(tools);
    for (int i = 0; i < kSide; ++i)
        for (int j = 0; j < kSide; ++j)
            builder.Add(tools, box(20 * i + 4, 20 * j + 4, (i + j) % 2 ? 5 : 8, 20 * i + 16, 20 * j + 14, 30));
    const TopoDS_Shape s = BRepAlgoAPI_Cut(box(0, 0, 0, 20 * kSide, 20 * kSide, 20), tools).Shape();
    const std::clock_t begin = std::clock();
    const json pockets = extract(s, "pockets")["pockets"];
    const double seconds = double(std::clock() - begin) / CLOCKS_PER_SEC;
    REQUIRE(pockets.size() == kSide * kSide);
    std::set<std::pair<int, int>> places;
    for (const json& p : pockets) {
        double x = 1e9, y = 1e9;
        for (const json& q : p["outer"]) {
            x = std::min(x, q[0].get<double>());
            y = std::min(y, q[1].get<double>());
        }
        const int i = int(std::lround((x - 4) / 20)), j = int(std::lround((y - 4) / 20));
        places.insert({i, j});
        CHECK(p["z"].get<double>() == doctest::Approx((i + j) % 2 ? 5 : 8));
        CHECK(extent(p["outer"], 0) == doctest::Approx(12).epsilon(1e-3));
        CHECK(extent(p["outer"], 1) == doctest::Approx(10).epsilon(1e-3));
        CHECK(p["holes"].empty());
    }
    CHECK(places.size() == kSide * kSide);
    MESSAGE("processor seconds: ", seconds);
    CHECK(seconds < 2.5);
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

// ── sheet metal: a bent bracket to a cutting program and a bend plan ─────────
namespace {

double loop_area(const json& loop) {
    double a = 0;
    for (std::size_t i = 0, n = loop.size(); i < n; ++i)
        a += loop[i][0].get<double>() * loop[(i + 1) % n][1].get<double>() -
             loop[(i + 1) % n][0].get<double>() * loop[i][1].get<double>();
    return a / 2;
}

json add(const char* type, json params, json refs = json::object()) {
    return {{"op", "add_feature"},
            {"feature", {{"type", type}, {"params", std::move(params)}, {"refs", std::move(refs)}}}};
}

}  // namespace

TEST_CASE("cam sheet metal: a bent bracket develops to contours, bends and a bend plan") {
    using namespace chudware;
    const std::string id = doc::doc_new("part", "SheetBracket").at("doc_id");
    json r = doc::doc_apply_ops(id, -1, json::array({
        add("sketch", {{"entities", json::array({{{"type", "rectangle"}, {"center", {0, 0}},
                                                  {"width", 60}, {"height", 40}}})}},
            {{"plane", "plane.top"}}),
        add("sm_base_flange", {{"thickness", 2.0}, {"default_bend_radius", 2.0}, {"k_factor", 0.45}},
            {{"profile", "$0"}}),
        add("cylinder", {{"radius", 3.0}, {"height", 10.0}, {"at", {0, 0, 1}}, {"mode", "cut"}})}),
        false);
    INFO(r["rebuild"]["feature_status"].dump());
    for (const auto& st : r["rebuild"]["feature_status"]) REQUIRE(st["ok"].get<bool>());
    r = doc::doc_apply_ops(id, -1, json::array({
        add("sm_edge_flange", {{"length", 20.0}, {"angle", 90.0}},
            {{"edge", {{"of", "edge"}, {"surf", "line"}, {"near", {0, 20, 2}}, {"count", 1}}}})}),
        false);
    INFO(r["rebuild"]["feature_status"].dump());
    for (const auto& st : r["rebuild"]["feature_status"]) REQUIRE(st["ok"].get<bool>());

    // No Flatten feature yet: the blank is developed from a copy of the history.
    json flat = cam::cam_sheet_metal_flat_extract(id, json::object());
    INFO(flat.dump().substr(0, 600));
    REQUIRE_FALSE(flat.contains("error"));
    CHECK(flat["auto_flattened"].get<bool>());
    CHECK(flat["thickness"].get<double>() == doctest::Approx(2.0));
    const double pi = std::acos(-1.0);
    const double ba = pi / 2 * (2 + 0.45 * 2);
    // 60 wide; 40 base - (R + T) setback + the allowance + 20 wall long. The flat frame's
    // axes follow the base bend, so either extent may be the long one.
    const double ex = extent(flat["outer"], 0), ey = extent(flat["outer"], 1);
    CHECK(std::min(ex, ey) == doctest::Approx(60).epsilon(1e-3));
    CHECK(std::max(ex, ey) == doctest::Approx(40 + 16 + ba).epsilon(1e-3));
    CHECK(loop_area(flat["outer"]) > 0);
    REQUIRE(flat["holes"].size() == 1);
    CHECK(loop_area(flat["holes"][0]) == doctest::Approx(-pi * 9).epsilon(1e-2));
    REQUIRE(flat["bends"].size() == 1);
    const json& b = flat["bends"][0];
    CHECK(b["angle_deg"].get<double>() == doctest::Approx(90));
    CHECK(b["inner_radius"].get<double>() == doctest::Approx(2));
    CHECK(b["bend_allowance"].get<double>() == doctest::Approx(ba));
    // The bend line spans the 60 mm width across the long axis, half the allowance past the
    // 36 mm of flat base on one side and the 20 mm wall on the other.
    const int across = ex > ey ? 0 : 1;
    const double a0 = b["line"][0][across].get<double>(), a1 = b["line"][1][across].get<double>();
    CHECK(a0 == doctest::Approx(a1));
    CHECK(std::fabs(b["line"][0][1 - across].get<double>() - b["line"][1][1 - across].get<double>()) ==
          doctest::Approx(60));
    const double near_edge = std::min(a0, std::max(ex, ey) - a0);
    CHECK(near_edge == doctest::Approx(20 + ba / 2).epsilon(1e-3));
    // The flange rises toward world +Z, so "up" agrees with the frame's Z axis.
    CHECK((b["direction"] == "up") == (flat["frame"]["z_dir"][2].get<double>() > 0));

    const auto blank = cam::sheet::FlatBlank::from_json(flat);
    const json plan = cam::sheet::bend_plan(blank, json::object());
    INFO(plan.dump().substr(0, 600));
    CHECK(plan["ok"].get<bool>());
    REQUIRE(plan["sequence"].size() == 1);
    const cam::sheet::CutSetup cut = cam::sheet::cut_setup(blank, {});
    cam::OpContext ctx;
    ctx.machine = cut.setup.machine;
    ctx.stock = cut.setup.stock;
    ctx.tool = cut.head;
    for (const auto& op : cut.setup.operations) CHECK(cam::generate(op, ctx).ok);

    // With a Flatten feature in the history its own result is used.
    r = doc::doc_apply_ops(id, -1, json::array({add("sm_flat_pattern", json::object())}), false);
    for (const auto& st : r["rebuild"]["feature_status"]) REQUIRE(st["ok"].get<bool>());
    const json again = cam::cam_sheet_metal_flat_extract(id, json::object());
    REQUIRE_FALSE(again.contains("error"));
    CHECK_FALSE(again["auto_flattened"].get<bool>());
    CHECK(loop_area(again["outer"]) == doctest::Approx(loop_area(flat["outer"])).epsilon(1e-6));

    const std::string plain = doc::doc_new("part", "NotSheet").at("doc_id");
    doc::doc_apply_ops(plain, -1, json::array({add("box", {{"length", 10.0}, {"width", 10.0},
                                                            {"height", 10.0}})}), false);
    const json refused = cam::cam_sheet_metal_flat_extract(plain, json::object());
    REQUIRE(refused.contains("error"));
    CHECK(refused["error"].get<std::string>().find("sheet metal") != std::string::npos);
    doc::doc_close(id);
    doc::doc_close(plain);
}

TEST_CASE("cam extract: an open document reads like its exported file, with its exact box") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "Plate").at("doc_id");
    const auto cylinder = [](double radius, double height, double x, double y) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"params",
            {{"radius", radius}, {"height", height}, {"at", {x, y, -5}}, {"mode", "cut"}}}}}};
    };
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 80}, {"width", 60}, {"height", 10}}}}}},
        cylinder(4, 20, 0, 0), cylinder(6, 6, 20, 10), cylinder(5, 20, -38, 0)}), false);
    const json box = doc_bbox(id);
    doc_eval_curvature(id, 1, "mean");  // leaves the display's mesh on the part
    const auto path = std::filesystem::temp_directory_path() / "chudware_test_cam_document.step";
    doc_export_step(id, path.string());
    for (const char* kind : {"holes", "pockets", "stock"}) {
        CAPTURE(kind);
        const json file = chudware::cam::cam_extract({{"path", path.string()}, {"kind", kind}});
        const json part = chudware::cam::cam_extract({{"doc_id", id}, {"kind", kind}});
        REQUIRE_FALSE(part.contains("error"));
        for (const char* list : {"holes", "points", "pockets"})
            CHECK(part.value(list, json::array()).size() == file.value(list, json::array()).size());
        for (int axis = 0; axis < 3; ++axis)
            for (const char* end : {"min", "max"})
                CHECK(part["bbox"][end][axis].get<double>() ==
                      doctest::Approx(box[end][axis].get<double>()).epsilon(1e-6));
    }
    std::filesystem::remove(path);
    CHECK(doc_close(id));
    CHECK(chudware::cam::cam_extract({{"doc_id", id}}).contains("error"));
}

TEST_CASE("cam extract: the mesh handed to the simulation is the extracted one") {
    using namespace chudware;
    const std::string id = doc::doc_new("part", "Two bodies").at("doc_id");
    cam::TriMesh mesh;
    CHECK(cam::cam_part_mesh(id, 0.1, mesh) == cam::cam_extract({{"doc_id", id}, {"kind", "mesh"}})["error"]);
    doc::doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 80}, {"width", 60}, {"height", 10}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 5}, {"height", 20}, {"at", {90, 0, 0}}, {"mode", "new"}}}}}}}), false);
    CHECK(cam::cam_part_mesh(id, 0.1, mesh) == "");
    CHECK(mesh.tris.size() > 12);
    CHECK(cam::to_json(mesh) == cam::cam_extract({{"doc_id", id}, {"kind", "mesh"}})["mesh"]);
    CHECK(doc::doc_close(id));
    CHECK(cam::cam_part_mesh(id, 0.1, mesh) != "");
}
