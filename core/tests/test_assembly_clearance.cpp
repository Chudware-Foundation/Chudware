#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "geom/assembly_clearance.h"
#include <BRepCheck_Analyzer.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Solid.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>
#include <sstream>
#include <stdexcept>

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
