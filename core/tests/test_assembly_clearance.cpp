#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "geom/assembly_clearance.h"
#include "geom/swept_mesh.h"
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_NurbsConvert.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <Bnd_Box.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Lin.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>
#include <cmath>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>

using nlohmann::json;
using chudware::geom::clearance::Member;
using chudware::geom::clearance::removal_report;
using chudware::geom::clearance::envelope_report;

TEST_CASE("translated box sweep finds an obstruction and proves the opposite direction clear") {
    std::vector<Member> members = {
        {"moving", "Moving", BRepPrimAPI_MakeBox(1, 1, 1).Shape()},
        {"obstacle", "Obstacle", BRepPrimAPI_MakeBox(gp_Pnt(3, 0, 0), 1, 1, 1).Shape()}};
    json params = {{"distance_mm", 4}, {"queries", {{{"component", "moving"},
        {"directions", {{1, 0, 0}, {-1, 0, 0}}}}}}};
    const auto report = removal_report(members, params);
    REQUIRE(report["complete"] == true);
    REQUIRE(report["results"].size() == 2);
    CHECK(report["results"][0]["clear"] == false);
    REQUIRE(report["results"][0]["blockers"].size() == 1);
    CHECK(report["results"][0]["blockers"][0]["component"] == "obstacle");
    CHECK(report["results"][0]["blockers"][0]["overlap_mm3"].get<double>() == doctest::Approx(1.0));
    CHECK(report["results"][1]["clear"] == true);
}

TEST_CASE("envelopes report intersections and unknown geometry") {
    std::vector<Member> members = {{"box", "Box", BRepPrimAPI_MakeBox(2, 2, 2).Shape()},
                                   {"missing", "Missing", TopoDS_Shape()}};
    json params = {{"solids", {{{"id", "tool"}, {"box", {{"min", {1, 1, 1}}, {"max", {3, 3, 3}}}}}}}};
    auto result = envelope_report(members, params);
    CHECK(result["complete"] == false);
    REQUIRE(result["results"][0]["hits"].size() == 1);
    CHECK(result["results"][0]["hits"][0]["overlap_mm3"].get<double>() == doctest::Approx(1));
    REQUIRE(result["results"][0]["failed"].size() == 1);
    CHECK(result["results"][0]["failed"][0]["reason"] == "missing_solid");
}

TEST_CASE("the reports leave the parts exactly as they were") {
    const std::vector<Member> members = {
        {"block", "Block", BRepPrimAPI_MakeBox(4, 4, 4).Shape()},
        {"pin", "Pin", BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(6, 2, 0), gp_Dir(0, 0, 1)), 1, 4).Shape()}};
    const auto written = [&] {
        std::ostringstream out;
        for (const auto& member : members) BRepTools::Write(member.shape, out);
        return out.str();
    };
    // Validity checks only mark a shape as checked. Do that first.
    for (const auto& member : members) REQUIRE(BRepCheck_Analyzer(member.shape).IsValid());
    const std::string before = written();
    const auto removal = removal_report(members, {{"distance_mm", 5}, {"queries", {{{"component", "block"},
        {"directions", {{1, 0, 0}}}}}}});
    CHECK(removal["results"][0]["clear"] == false);
    const auto envelope = envelope_report(members, {{"solids", {{{"box", {{"min", {1, 1, 1}}, {"max", {6, 3, 3}}}}}}}});
    CHECK(envelope["results"][0]["hits"].size() == 2);
    CHECK(written() == before);
}

TEST_CASE("joining the overlaps of a blocker leaves it as it was") {
    const auto block = BRepPrimAPI_MakeBox(4, 4, 4).Shape();
    const auto hole = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(2, 2, -1), gp_Dir(0, 0, 1)), 1, 6).Shape();
    const std::vector<Member> members = {{"block", "Block", BRepAlgoAPI_Cut(block, hole).Shape()},
        {"pin", "Pin", BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(7, 2, 1), gp_Dir(0, 0, 1)), 1, 2).Shape()}};
    const auto written = [&] {  // without the state flags: a Boolean marks a shape as used
        std::stringstream text;
        for (const auto& member : members) BRepTools::Write(member.shape, text);
        std::string all;
        for (std::string line; std::getline(text, line);)
            if (line.size() != 7 || line.find_first_not_of("01") != std::string::npos) all += line + "\n";
        return all;
    };
    const std::string before = written();
    const auto report = removal_report(members, {{"distance_mm", 12}, {"queries", {{{"component", "block"},
        {"directions", {{1, 0, 0}}}}}}});
    REQUIRE(report["results"][0]["blockers"].size() == 1);
    CHECK(report["results"][0]["blockers"][0]["overlap_mm3"].get<double>() == doctest::Approx(2 * std::acos(-1)));
    CHECK(written() == before);
}

TEST_CASE("each envelope can ignore its own components") {
    const std::vector<Member> members = {{"a", "A", BRepPrimAPI_MakeBox(2, 2, 2).Shape()},
                                         {"b", "B", BRepPrimAPI_MakeBox(3, 3, 3).Shape()},
                                         {"c", "C", BRepPrimAPI_MakeBox(4, 4, 4).Shape()}};
    const json box = {{"box", {{"min", {0, 0, 0}}, {"max", {1, 1, 1}}}}};
    json first = box, second = box;
    first["ignore"] = {"a"};
    second["ignore"] = {"b"};
    const auto report = envelope_report(members, {{"solids", {first, second, box}}, {"ignore", {"c"}}});
    const auto hit = [&](int solid) {
        std::string ids;
        for (const auto& h : report["results"][solid]["hits"]) ids += h["component"].get<std::string>();
        return ids;
    };
    CHECK(hit(0) == "b");
    CHECK(hit(1) == "a");
    CHECK(hit(2) == "ab");
    first["ignore"] = {"nobody"};
    CHECK_THROWS_AS(envelope_report(members, {{"solids", {first}}}), std::invalid_argument);
}

TEST_CASE("removal refuses malformed directions and never calls missing geometry clear") {
    std::vector<Member> members = {{"moving", "Moving", BRepPrimAPI_MakeBox(1, 1, 1).Shape()},
                                   {"missing", "Missing", TopoDS_Shape()}};
    json params = {{"distance_mm", 1}, {"queries", {{{"component", "moving"}, {"directions", {{1, 0, 0}}}}}}};
    const auto result = removal_report(members, params);
    CHECK(result["complete"] == false);
    CHECK(result["results"][0]["clear"].is_null());
    params["queries"][0]["directions"][0] = {0, 0, 0};
    CHECK_THROWS_AS(removal_report(members, params), std::invalid_argument);
}

TEST_CASE("curved boundary sweep cannot silently miss a blocker") {
    std::vector<Member> members = {
        {"moving", "Cylinder", BRepPrimAPI_MakeCylinder(1, 2).Shape()},
        {"obstacle", "Obstacle", BRepPrimAPI_MakeBox(gp_Pnt(2.5, -0.25, 0.5), 0.5, 0.5, 1).Shape()}};
    json params = {{"distance_mm", 4}, {"queries", {{{"component", "moving"},
        {"directions", {{1, 0, 0}}}}}}};
    const auto result = removal_report(members, params);
    const auto& row = result["results"][0];
    CHECK(row["clear"] != true);
    if (row["clear"].is_null()) {
        CHECK(result["complete"] == false);
        CHECK_FALSE(row["failed"].empty());
    } else {
        CHECK(row["clear"] == false);
        CHECK_FALSE(row["blockers"].empty());
    }
}

// The share of the box swept by the part, from sample points: one is swept when the line back
// along the move starts or ends in the part, or crosses its boundary.
static double sampled_overlap(const TopoDS_Shape& part, const gp_Vec& move, const gp_Pnt& low,
                              const gp_Pnt& high, int samples, std::mt19937& random) {
    IntCurvesFace_ShapeIntersector lines;
    lines.Load(part, 1e-7);
    BRepClass3d_SolidClassifier inside(part);
    std::uniform_real_distribution<double> unit(0, 1);
    int hits = 0;
    for (int i = 0; i < samples; ++i) {
        const gp_Pnt p(low.X() + unit(random) * (high.X() - low.X()), low.Y() + unit(random) * (high.Y() - low.Y()),
                       low.Z() + unit(random) * (high.Z() - low.Z()));
        lines.Perform(gp_Lin(p, gp_Dir(move.Reversed())), 0, move.Magnitude());
        bool hit = lines.NbPnt() > 0;
        if (!hit) { inside.Perform(p, 1e-7); hit = inside.State() == TopAbs_IN; }
        hits += hit;
    }
    return hits / double(samples);
}

TEST_CASE("round parts sweep the volume that sampling finds") {
    std::mt19937 random(7);
    std::uniform_real_distribution<double> unit(0, 1);
    const TopoDS_Shape block = BRepPrimAPI_MakeBox(gp_Pnt(-6, -5, -2), 12, 10, 4).Shape();
    const gp_Ax2 up(gp_Pnt(1, 0.5, -3), gp_Dir(0, 0, 1)), along(gp_Pnt(-7, 1, 0), gp_Dir(1, 0, 0));
    const std::vector<std::pair<std::string, TopoDS_Shape>> parts = {
        {"pin", BRepPrimAPI_MakeCylinder(up, 2, 8).Shape()},
        {"hole", BRepAlgoAPI_Cut(block, BRepPrimAPI_MakeCylinder(up, 2, 8).Shape()).Shape()},
        {"cross hole", BRepAlgoAPI_Cut(block, BRepPrimAPI_MakeCylinder(along, 1, 20).Shape()).Shape()},
        {"boss", BRepAlgoAPI_Fuse(block, BRepPrimAPI_MakeCylinder(up, 2, 8).Shape()).Shape()},
        {"countersink", BRepAlgoAPI_Cut(block, BRepPrimAPI_MakeCone(up, 1, 3, 6).Shape()).Shape()},
        {"cone", BRepPrimAPI_MakeCone(up, 3, 1, 6).Shape()},
        {"ball", BRepPrimAPI_MakeSphere(gp_Pnt(0, 0, 0), 3).Shape()},
        {"ring", BRepPrimAPI_MakeTorus(up, 4, 1).Shape()}};
    const std::vector<gp_Dir> directions = {gp_Dir(1, 0, 0), gp_Dir(0, -1, 0), gp_Dir(0, 0, 1), gp_Dir(1, 2, 0.5)};
    for (const auto& [name, part] : parts)
        for (const gp_Dir& d : directions) {
            CAPTURE(name); CAPTURE(d.X()); CAPTURE(d.Z());
            const gp_Vec move = gp_Vec(d) * 9;
            // A box somewhere around the way.
            const gp_Pnt middle = gp_Pnt(0, 0, 0).Translated(move * (0.5 + unit(random) * 0.5));
            const double size = 2 + 3 * unit(random);
            const gp_Pnt low(middle.X() - size, middle.Y() - size * unit(random), middle.Z() - size * unit(random));
            const gp_Pnt high(low.X() + 2 * size, low.Y() + 2 * size, low.Z() + 2 * size);
            const auto report = removal_report(
                {{"moving", "Moving", part}, {"box", "Box", BRepPrimAPI_MakeBox(low, high).Shape()}},
                {{"distance_mm", 9}, {"queries", {{{"component", "moving"}, {"directions", {{d.X(), d.Y(), d.Z()}}}}}}});
            const json& row = report["results"][0];
            CAPTURE(row.dump());
            REQUIRE(row["failed"].empty());
            const double swept = row["blockers"].empty() ? 0 : row["blockers"][0]["overlap_mm3"].get<double>();
            const double box = 8 * size * size * size, share = sampled_overlap(part, move, low, high, 4000, random);
            CHECK(swept / box < share + 0.035);  // over four standard deviations
            if (row["blockers"].empty() || !row["blockers"][0].contains("overlap_is_minimum"))
                CHECK(swept / box > share - 0.035);
        }
}

TEST_CASE("a part with a face turned the wrong way still sweeps in front of it") {
    BRep_Builder builder;
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    for (TopExp_Explorer face(BRepPrimAPI_MakeBox(2, 2, 2).Shape(), TopAbs_FACE); face.More(); face.Next()) {
        Bnd_Box box;
        BRepBndLib::Add(face.Current(), box);
        builder.Add(shell, box.CornerMin().X() > 1 ? face.Current().Reversed() : face.Current());
    }
    TopoDS_Solid part;
    builder.MakeSolid(part);
    builder.Add(part, shell);
    REQUIRE_FALSE(BRepCheck_Analyzer(part).IsValid());
    const std::vector<Member> members = {{"moving", "Moving", part},
        {"ahead", "Ahead", BRepPrimAPI_MakeBox(gp_Pnt(5, 0.5, 0.5), 1, 1, 1).Shape()}};
    const auto report = removal_report(members, {{"distance_mm", 10}, {"queries", {{{"component", "moving"},
        {"directions", {{1, 0, 0}}}}}}});
    CHECK(report["results"][0]["clear"] != true);
}

TEST_CASE("without the exact overlap a blocker gets a lower bound") {
    const std::vector<Member> members = {{"block", "Block", BRepPrimAPI_MakeBox(4, 4, 4).Shape()},
        {"other", "Other", BRepPrimAPI_MakeBox(gp_Pnt(5, 1, 1), 3, 6, 2).Shape()}};
    json params = {{"distance_mm", 10}, {"queries", {{{"component", "block"}, {"directions", {{1, 1, 0}, {-1, 0, 0}}}}}}};
    const auto exact = removal_report(members, params)["results"];
    params["measure_overlap"] = false;
    const auto quick = removal_report(members, params)["results"];
    REQUIRE(exact[0]["blockers"].size() == 1);
    REQUIRE(quick[0]["blockers"].size() == 1);
    CHECK_FALSE(exact[0]["blockers"][0].contains("overlap_is_minimum"));
    CHECK(quick[0]["blockers"][0]["overlap_is_minimum"] == true);
    CHECK(quick[0]["blockers"][0]["overlap_mm3"].get<double>() <= exact[0]["blockers"][0]["overlap_mm3"].get<double>() + 1e-6);
    CHECK(exact[1]["clear"] == true);
    CHECK(quick[1]["clear"] == true);
    params["measure_overlap"] = 1;
    CHECK_THROWS_AS(removal_report(members, params), std::invalid_argument);
}

TEST_CASE("each tool sees the correct placement in a 256-member array") {
    const auto part = BRepPrimAPI_MakeBox(5, 5, 5).Shape();
    std::vector<Member> members;
    for (int i = 0; i < 16; ++i) for (int j = 0; j < 16; ++j) {
        gp_Trsf placement;
        placement.SetTranslation(gp_Vec(20 * i, 20 * j, 0));
        members.push_back({std::to_string(16 * i + j), "Part", part.Moved(TopLoc_Location(placement))});
    }
    json tools = json::array();
    for (int i = 0; i < 16; ++i) {
        const int p = 20 * i;
        tools.push_back({{"box", {{"min", {p + 1, p + 1, 1}}, {"max", {p + 2, p + 2, 2}}}}});
    }
    const auto report = envelope_report(members, {{"solids", tools}});
    REQUIRE(report["complete"] == true);
    REQUIRE(report["results"].size() == tools.size());
    for (int i = 0; i < 16; ++i) {
        const auto& hits = report["results"][i]["hits"];
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]["component"] == std::to_string(17 * i));
        CHECK(hits[0]["overlap_mm3"].get<double>() == doctest::Approx(1));
    }
}

TEST_CASE("surface bounds do not enclose the material of inverted solids") {
    const auto box = BRepPrimAPI_MakeBox(gp_Pnt(100, 100, 100), 2, 2, 2).Shape();
    BRep_Builder builder;
    TopoDS_Solid inside_out;
    builder.MakeSolid(inside_out);
    for (TopExp_Explorer shell(box, TopAbs_SHELL); shell.More(); shell.Next())
        builder.Add(inside_out, shell.Current().Reversed());
    const std::vector<Member> members = {
        {"solid", "Solid", box}, {"inverse", "Inverse", box.Reversed()},
        {"shell", "Inverted shell", inside_out}};
    const json tool = {{"box", {{"min", {0, 0, 0}}, {"max", {1, 1, 1}}}}};
    const auto report = envelope_report(members, {{"solids", {tool, tool, tool}}});
    REQUIRE(report["complete"] == true);
    for (const auto& row : report["results"]) {
        const auto& hits = row["hits"];
        REQUIRE(hits.size() == 2);
        CHECK(hits[0]["component"] == "inverse");
        CHECK(hits[1]["component"] == "shell");
        for (const auto& hit : hits)
            CHECK(hit["overlap_mm3"].get<double>() == doctest::Approx(1));
    }
}

TEST_CASE("compound bounds neither invent a hit in a void nor discard a thin overlap") {
    BRep_Builder builder;
    TopoDS_Compound part;
    builder.MakeCompound(part);
    builder.Add(part, BRepPrimAPI_MakeBox(2, 2, 2).Shape());
    builder.Add(part, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(10, 1, 0), gp_Dir(0, 0, 1)), 1, 2).Shape());
    const std::vector<Member> members = {{"compound", "Compound", part}};
    const json gap = {{"box", {{"min", {4, 0, 0}}, {"max", {5, 1, 1}}}}};
    const json corner = {{"box", {{"min", {10.8, 1.8, 0}}, {"max", {11, 2, 1}}}}};
    const json sliver = {{"box", {{"min", {1.9999, 0, 0}}, {"max", {3, 1, 1}}}}};
    const json contact = {{"box", {{"min", {2, 0, 0}}, {"max", {3, 1, 1}}}}};
    const auto report = envelope_report(members, {{"solids", {gap, corner, sliver, contact}}});
    REQUIRE(report["complete"] == true);
    const auto& rows = report["results"];
    CHECK(rows[0]["hits"].empty());
    CHECK(rows[1]["hits"].empty());
    REQUIRE(rows[2]["hits"].size() == 1);
    CHECK(rows[2]["hits"][0]["overlap_mm3"].get<double>() == doctest::Approx(0.0001));
    CHECK(rows[3]["hits"].empty());
}

TEST_CASE("removal keeps blocker order and never hides a failed member behind its bounds") {
    const auto distant = BRepPrimAPI_MakeBox(gp_Pnt(50, 0, 0), 1, 1, 1).Shape();
    const std::vector<Member> members = {
        {"moving", "Moving", BRepPrimAPI_MakeBox(1, 1, 1).Shape()},
        {"remote", "Remote", distant},
        {"end", "End", BRepPrimAPI_MakeBox(gp_Pnt(4, 0, 0), 1, 1, 1).Shape()},
        {"surface", "Surface", TopExp_Explorer(distant, TopAbs_FACE).Current()},
        {"path", "Path", BRepPrimAPI_MakeBox(gp_Pnt(2, 0, 0), 1, 1, 1).Shape()}};
    json params = {{"distance_mm", 4}, {"queries", {{{"component", "moving"},
        {"directions", {{1, 0, 0}, {1, 0, 0}}}}}}};
    const auto first = removal_report(members, params);
    REQUIRE(first["complete"] == true);
    for (const auto& row : first["results"]) {
        CHECK(row["stopped_at_first_hit"] == true);
        REQUIRE(row["blockers"].size() == 1);
        CHECK(row["blockers"][0]["component"] == "end");
    }
    params["stop_at_first_hit"] = false;
    const auto all = removal_report(members, params);
    REQUIRE(all["complete"] == false);
    for (const auto& row : all["results"]) {
        CHECK(row["clear"] == false);
        CHECK(row["status"] == "not_evaluated");
        REQUIRE(row["failed"].size() == 1);
        CHECK(row["failed"][0]["component"] == "surface");
        CHECK(row["failed"][0]["reason"] == "missing_solid");
        REQUIRE(row["blockers"].size() == 2);
        CHECK(row["blockers"][0]["component"] == "end");
        CHECK(row["blockers"][1]["component"] == "path");
    }
}

TEST_CASE("a slanted ring gets an answer on both sides of its way out") {
    // The outline of a ring seen at a slant is no plane curve, so the kernel cannot build its sweep.
    const gp_Ax2 up(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const TopoDS_Shape ring = BRepPrimAPI_MakeTorus(up, 4, 1).Shape();
    const gp_Dir d(1, 0, 1);
    // The ring seen along the move reaches 5 to either side of y = 0.
    const auto verdict = [&](const TopoDS_Shape& part, double y, bool measure) {
        const TopoDS_Shape block = BRepPrimAPI_MakeBox(gp_Pnt(6, y, 4), 4, 2, 4).Shape();
        const json report = removal_report({{"ring", "Ring", part}, {"block", "Block", block}},
            {{"distance_mm", 20}, {"measure_overlap", measure},
             {"queries", {{{"component", "ring"}, {"directions", {{d.X(), d.Y(), d.Z()}}}}}}});
        return report["results"][0]["clear"];
    };
    const std::vector<TopoDS_Shape> parts = {ring, BRepBuilderAPI_NurbsConvert(ring, true).Shape()};
    for (const TopoDS_Shape& part : parts)
        for (const bool measure : {false, true}) {
            CHECK(verdict(part, 2, measure) == false);
            CHECK(verdict(part, 4.9, measure) == false);
            CHECK(verdict(part, 5.02, measure) == true);
            CHECK(verdict(part, 6, measure) == true);
            CHECK(verdict(part, 5.0001, measure) != false);
            CHECK(verdict(part, 4.9999, measure) != true);
        }
}

TEST_CASE("walls inside each other are never clear") {
    const auto hollow = [](double inner, double outer) {
        return BRepAlgoAPI_Cut(BRepPrimAPI_MakeSphere(outer).Shape(), BRepPrimAPI_MakeSphere(inner).Shape()).Shape();
    };
    // No surface meets another one: the walls overlap between 4 and 6, or one lies in the hollow.
    const auto clear = [](const TopoDS_Shape& a, const TopoDS_Shape& b, double distance) {
        return removal_report({{"a", "A", a}, {"b", "B", b}}, {{"distance_mm", distance},
            {"queries", {{{"component", "a"}, {"directions", {{1, 2, 3}}}}}}})["results"][0]["clear"];
    };
    CHECK(clear(hollow(4, 10), hollow(2, 6), 0.5) == false);
    CHECK(clear(hollow(2, 6), hollow(4, 10), 0.5) == false);
    const TopoDS_Shape large = BRepPrimAPI_MakeSphere(10).Shape(), small = BRepPrimAPI_MakeSphere(2).Shape();
    CHECK(clear(large, small, 0.5) == false);
    CHECK(clear(small, large, 0.5) == false);
    CHECK(clear(hollow(2, 3), hollow(4, 10), 0.5) == true);
    CHECK(clear(hollow(4, 10), hollow(2, 3), 0.5) == true);
    CHECK(clear(hollow(2, 3), hollow(4, 10), 2) == false);
}

TEST_CASE("a mesh never claims more room than the surface leaves") {
    using chudware::geom::BoundedMesh;
    const gp_Ax2 up(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(5).Shape();
    const TopoDS_Shape ring = BRepPrimAPI_MakeTorus(up, 4, 1).Shape();
    std::mt19937 random(3);
    std::uniform_real_distribution<double> unit(-1, 1);
    for (const double deflection : {0.1, 0.01}) {
        const std::vector<TopoDS_Shape> shapes = {ball, ring, BRepBuilderAPI_NurbsConvert(ring, true).Shape()};
        for (std::size_t k = 0; k < shapes.size(); ++k) {
            const BoundedMesh mesh(shapes[k], deflection);
            double widest = 0;
            for (int i = 0; i < 3000; ++i) {
                const double reach = i % 2 ? 6 : 0.5;  // everywhere, and around a pole of the ball
                const gp_Pnt p(reach * unit(random), reach * unit(random), (i % 2 ? 0 : 5) + reach * unit(random));
                const double from_axis = std::hypot(p.X(), p.Y());
                const double outside = k == 0 ? p.XYZ().Modulus() - 5 : std::hypot(from_axis - 4, p.Z()) - 1;
                const double claimed = mesh.clearance(p);
                CHECK(claimed <= std::abs(outside) + 1e-9);
                widest = std::max(widest, std::abs(outside) - claimed);
                if (claimed > 0) CHECK(mesh.holds(p) == (outside < 0));
            }
            CHECK(widest < 80 * deflection);
        }
    }
}
