// Behavioral and analytic regression tests for core/structural.
//
// Closed-form cantilever, simply-supported beam, and released-truss anchors
// defend units, section axes, stiffness, reactions, equilibrium, support
// constraints, instability handling, utilization, and takeoff completeness.

#include <cmath>
#include <fstream>
#include <sstream>
#include <limits>
#include <string>

#include <doctest/doctest.h>
#include "util/source_paths.h"

#include "structural/checks.h"
#include "structural/estimate.h"
#include "structural/model.h"
#include "structural/sections.h"
#include "structural/solver.h"
#include "structural/steel.h"
#include "structural/wood.h"
#include "structural/structural_rpc.h"

using nlohmann::json;
using namespace chudware::structural;

namespace {

std::string fixture_path(const std::string& name) {
    return chudware::source::path("core/tests/data/structural/" + name);
}

json load_fixture(const std::string& name) {
    std::ifstream fh(fixture_path(name));
    REQUIRE(fh.good());
    std::stringstream ss;
    ss << fh.rdbuf();
    return json::parse(ss.str());
}

json rpc(const std::string& method, const json& params) {
    json result;
    std::string err;
    const bool handled = chudware::structural::call(method, params, result, err);
    REQUIRE(handled);
    if (method == "struct_analyze" && result.contains("results")) {
        for (const json& row : result["results"]) {
            const double deflection_y = row["deflection_y_mm"].get<double>();
            const double deflection_z = row["deflection_z_mm"].get<double>();
            const double expected =
                std::abs(deflection_y) >= std::abs(deflection_z) ? deflection_y : deflection_z;
            INFO("structural result=" << row.dump());
            CHECK(row["deflection_mm"].get<double>() == expected);
        }
    }
    return result;
}

// Relative tolerance for solver parity (linear statics): 1e-6 with a small
// absolute floor for near-zero channels.
void check_rel(double actual, double expected, double rel = 1e-6, double abs_floor = 1e-9) {
    const double tol = rel * std::max(std::abs(expected), 1.0) + abs_floor;
    REQUIRE(std::abs(actual - expected) <= tol);
}

const json* row_for(const json& results, const std::string& element_id) {
    for (const json& r : results) {
        if (r.value("element_id", "") == element_id) return &r;
    }
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// materials + section geometry (mirrors oracle test_section_properties_*)
// ---------------------------------------------------------------------------

TEST_CASE("material properties reject unknown keys instead of assuming softwood") {
    CHECK(material_properties("steel_a36").E == 200000.0);
    CHECK(material_properties("df_no2").E == 11000.0);
    CHECK(material_properties("cedar").E == doctest::Approx(1.0e6 * 0.00689476));  // NDS Table 4A
    CHECK_THROWS_AS(material_properties("something_else"), std::invalid_argument);
}

TEST_CASE("section properties rectangle") {
    const SectionProps p = section_properties("100x100", "cedar");
    CHECK(p.E == doctest::Approx(0.8e6 * 0.00689476));  // NDS Table 4D: a timber, not lumber
    CHECK(p.A == doctest::Approx(1e4));
    CHECK(p.Iz == doctest::Approx(100 * 100 * 100 * 100 / 12.0));
}

TEST_CASE("analysis properties use net catalog and hollow geometry") {
    const SectionProps w = section_properties("W200x100", "steel");
    CHECK(w.A == doctest::Approx(2.0 * 100.0 * 8.0 + (200.0 - 16.0) * 5.5));
    const SectionProps ig = section_properties("I200x100x5.5x8", "steel");
    CHECK(ig.A == doctest::Approx(w.A));

    const SectionProps aisc = section_properties("W8X31", "steel_a992");
    const auto aisc_table = get_aisc_section("W8X31");
    REQUIRE(aisc_table.has_value());
    CHECK(aisc.A == doctest::Approx((*aisc_table)["A"].get<double>()));
    CHECK(aisc.Iz == doctest::Approx((*aisc_table)["Ix"].get<double>()));

    const SectionProps lumber = section_properties("2x4", "df_no2");
    CHECK(lumber.A == doctest::Approx(38.0 * 89.0));
    const SectionProps rhs = section_properties("RHS100x50x4", "steel");
    CHECK(rhs.A == doctest::Approx(100.0 * 50.0 - 92.0 * 42.0));
    CHECK(rhs.Iz < section_properties("100x50", "steel").Iz);
    CHECK_THROWS_AS(section_properties("RHS100x50x30", "steel"), std::invalid_argument);
}

TEST_CASE("dimensional raw stock sections use physical geometry and exact materials") {
    constexpr double pi = 3.14159265358979323846;
    const auto round = section_properties("ROUND 25.4", "6061-T6");
    const double d2 = 25.4 * 25.4;
    const double circle_i = pi * d2 * d2 / 64.0;
    CHECK(round.E == 69000.0);
    CHECK(round.G == 26000.0);
    CHECK(round.nu == 0.33);
    CHECK(round.A == doctest::Approx(pi * d2 / 4.0));
    CHECK(round.Iy == doctest::Approx(circle_i));
    CHECK(round.Iz == doctest::Approx(circle_i));
    CHECK(round.J == doctest::Approx(2.0 * circle_i));
    CHECK(round.S_major == doctest::Approx(2.0 * circle_i / 25.4));
    CHECK(round.S_minor == doctest::Approx(round.S_major));
    CHECK(material_properties("alu_6061").E == 69000.0);
    CHECK(material_properties("7075-T6").E == 71700.0);
    CHECK(material_properties("1018").nu == 0.29);
    CHECK(material_properties("304").E == 193000.0);
    CHECK(material_properties("360-brass").E == 97000.0);
    CHECK(material_properties("acrylic").E == 3200.0);
    CHECK(material_properties("polycarbonate").E == 2300.0);

    const auto hex = section_properties("HEX 20", "6061-T6");
    const double hex_i = 5.0 * std::sqrt(3.0) * 20.0 * 20.0 * 20.0 * 20.0 / 144.0;
    CHECK(hex.A == doctest::Approx(std::sqrt(3.0) * 200.0));
    CHECK(hex.Iy == doctest::Approx(hex_i));
    CHECK(hex.Iz == doctest::Approx(hex_i));
    CHECK(hex.S_major == doctest::Approx(hex_i / 10.0));
    CHECK(hex.S_minor == doctest::Approx(hex_i * std::sqrt(3.0) / 20.0));
    CHECK(hex.J == doctest::Approx(0.1152 * 20.0 * 20.0 * 20.0 * 20.0).epsilon(0.001));
    CHECK(hex.J < hex.Iy + hex.Iz);

    const auto rect = section_properties("RECT 40x10", "1018");
    const auto legacy_rect = section_properties("40x10", "steel");
    CHECK(rect.A == doctest::Approx(400.0));
    CHECK(rect.Iz == doctest::Approx(40.0 * 1000.0 / 12.0));
    CHECK(rect.Iy == doctest::Approx(10.0 * 64000.0 / 12.0));
    CHECK(rect.S_major == doctest::Approx(rect.Iz / 5.0));
    CHECK(rect.S_minor == doctest::Approx(rect.Iy / 20.0));
    CHECK(rect.J == doctest::Approx(legacy_rect.J));
    const auto tube = section_properties("CHS 25.4x1.5", "6061-T6");
    CHECK(tube.A == doctest::Approx(pi * (d2 - 22.4 * 22.4) / 4.0));
    CHECK(tube.J == doctest::Approx(2.0 * tube.Iz));
    CHECK(tube.A == doctest::Approx(section_properties("PIPE25.4x1.5", "6061-T6").A));
}

TEST_CASE("stock dimensions and unsupported exact materials fail closed") {
    for (const char* section : {"ROUND", "ROUND -10", "ROUND 0", "ROUND 10x2",
                                "HEX", "HEX -20", "RECT 10", "RECT 10x0",
                                "RECT 10x-2", "CHS 25", "CHS 25x12.5",
                                "6061-T6", "PLATE 6061-T6", "10x2junk",
                                "ROUND 1e999"}) {
        INFO("section=" << section);
        CHECK_THROWS_AS(section_properties(section, "6061-T6"), std::invalid_argument);
    }
    for (const char* material : {"4140", "316", "acetal", "hdpe", "ptfe",
                                 "steel_4140", "aluminum_9999"}) {
        INFO("material=" << material);
        CHECK_THROWS_AS(section_properties("ROUND 10", material), std::invalid_argument);
    }
}

TEST_CASE("structural analysis consumes dimensional 6061 round bar") {
    json doc = load_fixture("cantilever.json");
    doc["elements"][0]["section_name"] = "ROUND 25.4";
    doc["elements"][0]["material"] = "6061-T6";
    const StructureDoc parsed = structure_doc_from_dict(doc);
    CHECK(parsed.elements[0].section_name == "ROUND 25.4");
    CHECK(parsed.elements[0].material == "6061-T6");
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_LIVE"}});
    const json* r = row_for(out["results"], "beam1");
    REQUIRE(r != nullptr);
    constexpr double pi = 3.14159265358979323846;
    const double d2 = 25.4 * 25.4;
    const double I = pi * d2 * d2 / 64.0;
    const double expected = 600.0 * 3000.0 * 3000.0 * 3000.0 / (3.0 * 69000.0 * I);
    CHECK(std::abs((*r)["deflection_mm"].get<double>()) == doctest::Approx(expected).epsilon(0.02));
}

TEST_CASE("load combo presets") {
    CHECK(get_combo("dead_live").name == "DEAD_LIVE");
    CHECK(get_combo("DEAD_LIVE_WIND").wind == 0.5);
    CHECK(get_combo("DEAD_ONLY").factors().size() == 1);
    CHECK_THROWS_AS(get_combo("NOT_A_COMBO"), std::out_of_range);
}

// ---------------------------------------------------------------------------
// section libraries (mirrors TestGetAiscSection / TestGetLumberSection)
// ---------------------------------------------------------------------------

TEST_CASE("AISC section lookup") {
    const auto s = get_aisc_section("w8x31");  // case-insensitive
    REQUIRE(s.has_value());
    CHECK((*s)["A"].get<double>() == doctest::Approx(5884).epsilon(0.02));
    CHECK((*s)["Sx"].get<double>() == doctest::Approx(4.506e5).epsilon(0.02));
    CHECK((*s)["Ix"].get<double>() == doctest::Approx(4.574e7).epsilon(0.02));
    for (const char* k : {"A", "d", "bf", "tf", "tw", "Ix", "Sx", "Zx", "Iy", "Sy", "Zy", "J", "Cw"}) {
        CHECK(s->contains(k));
    }
    CHECK(!get_aisc_section("W99X999").has_value());
}

TEST_CASE("lumber section lookup") {
    const auto s = get_lumber_section("2X4");  // case-insensitive
    REQUIRE(s.has_value());
    CHECK((*s)["b_actual_mm"].get<double>() == doctest::Approx(38).epsilon(0.01));
    CHECK((*s)["d_actual_mm"].get<double>() == doctest::Approx(89).epsilon(0.01));
    CHECK((*s)["A"].get<double>() == doctest::Approx(3382));
    CHECK(!get_lumber_section("3x7").has_value());
    CHECK_THROWS_AS(section_properties("3x7", "df_no2"), std::invalid_argument);  // not 3 mm
    // NDS Supplement Table 1B, in inches: size, Ix, Iy. Iy of the 4x6 was 29 % low and the
    // 6 in timbers were listed 1/4 in too shallow.
    const double in4 = 25.4 * 25.4 * 25.4 * 25.4;
    const struct { const char* size; double ix, iy; } published[] = {
        {"2x4", 5.359, 0.984}, {"2x12", 178.0, 3.164}, {"4x6", 48.53, 19.65}, {"4x12", 415.3, 40.20},
        {"6x6", 76.26, 76.26}, {"6x8", 193.4, 104.0}, {"6x10", 393.0, 131.7}, {"6x12", 697.1, 159.4}};
    for (const auto& row : published) {
        const auto found = get_lumber_section(row.size);
        REQUIRE(found.has_value());
        CHECK((*found)["Ix"].get<double>() / in4 == doctest::Approx(row.ix).epsilon(0.011));
        CHECK((*found)["Iy"].get<double>() / in4 == doctest::Approx(row.iy).epsilon(0.011));
    }
}

// ---------------------------------------------------------------------------
// solver — hand-calc validations (mirrors the oracle's textbook checks)
// ---------------------------------------------------------------------------

TEST_CASE("axial post 1 kN (acceptance case)") {
    const json out = rpc("struct_analyze", {{"doc_path", fixture_path("post_axial.json")}});
    const json* r = row_for(out["results"], "post1");
    REQUIRE(r != nullptr);
    CHECK((*r)["combo"] == "DEAD_LIVE");  // default combo
    // 1 kN dead case factored 1.2 → 1200 N compression (contract +tension).
    check_rel((*r)["axial_n"].get<double>(), -1200.0);
    CHECK(std::abs((*r)["deflection_mm"].get<double>()) < 1e-3);
}

TEST_CASE("cantilever tip deflection hand-calc") {
    const json doc = load_fixture("cantilever.json");
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_LIVE"}});
    const json* r = row_for(out["results"], "beam1");
    REQUIRE(r != nullptr);
    INFO("beam1 result=" << r->dump());
    // Factored tip load P = 500 × 1.2 = 600 N; δ_tip = PL³/(3EI), M_fix = PL.
    const SectionProps p = section_properties("150x150", "cedar");
    const double P = 600.0, L = 3000.0;
    const double expected_defl = P * L * L * L / (3.0 * p.E * p.Iz);
    CHECK(std::abs((*r)["deflection_mm"].get<double>()) == doctest::Approx(expected_defl).epsilon(0.02));
    CHECK(std::abs((*r)["moment_nmm"].get<double>()) == doctest::Approx(P * L).epsilon(0.02));
    // Oracle-parity: PyNite reports exactly these (tip station is sampled).
    check_rel((*r)["shear_n"].get<double>(), 600.0000000000003, 1e-9);
    check_rel((*r)["moment_nmm"].get<double>(), 1800000.0000000005, 1e-9);
    check_rel((*r)["deflection_mm"].get<double>(), -expected_defl, 1e-9);
}

TEST_CASE("diagonal gravity preserves both normalized load components") {
    json doc = load_fixture("cantilever.json");
    doc["load_cases"][0]["gravity"] = json::array({0, -1, -1});
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_LIVE"}});
    REQUIRE(!out.contains("code"));
    const json* row = row_for(out["results"], "beam1");
    REQUIRE(row != nullptr);
    const double component = 600.0 / std::sqrt(2.0);
    CHECK(std::abs((*row)["shear_y_n"].get<double>()) ==
          doctest::Approx(component).epsilon(1e-6));
    CHECK(std::abs((*row)["shear_z_n"].get<double>()) ==
          doctest::Approx(component).epsilon(1e-6));
}

TEST_CASE("simply supported rolled beam matches UDL closed form") {
    const double L = 4000.0;
    const double w = 2.0;
    const json all_fixed = json::array({true, true, true, true, true, true});
    const json doc = {
        {"schema", kSchema},
        {"units", "mm"},
        {"elements",
         json::array({
             {
                 {"element_type", "beam"},
                 {"id", "ss1"},
                 {"section_name", "100x200"},
                 {"material", "cedar"},
                 {"length_mm", L},
                 // local section +Y is global +Z: the 200 mm depth is vertical.
                 {"transform", json::array({0, 0, 1, 0, 1, 0, 0, 0,
                                             0, 1, 0, 0, 0, 0, 0, 1})},
                 {"releases", {{"i", json::array({"rz"})}, {"j", json::array({"rz"})}}},
             },
         })},
        {"supports",
         json::array({
             {{"element_id", "ss1"}, {"end", "i"}, {"restraints", all_fixed}},
             {{"element_id", "ss1"}, {"end", "j"}, {"restraints", all_fixed}},
         })},
        {"load_cases",
         json::array({
             {{"kind", "dead"},
              {"gravity", json::array({0, 0, -1})},
              {"distributed", {{"w_n_per_mm", w}}}},
         })},
    };
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}});
    REQUIRE(!out.contains("code"));
    const json* row = row_for(out["results"], "ss1");
    REQUIRE(row != nullptr);
    const SectionProps section = section_properties("100x200", "cedar");
    const double wf = 1.4 * w;
    const double expected_moment = wf * L * L / 8.0;
    const double expected_deflection =
        5.0 * wf * L * L * L * L / (384.0 * section.E * section.Iz);
    CHECK(std::abs((*row)["moment_z_nmm"].get<double>()) ==
          doctest::Approx(expected_moment).epsilon(2e-3));
    CHECK(std::abs((*row)["deflection_y_mm"].get<double>()) ==
          doctest::Approx(expected_deflection).epsilon(2e-3));
    CHECK(std::abs((*row)["shear_y_n"].get<double>()) ==
          doctest::Approx(wf * L / 2.0).epsilon(2e-3));
    REQUIRE(out["reactions"].size() == 2);
    const double total_reaction =
        out["reactions"][0]["fz_n"].get<double>() +
        out["reactions"][1]["fz_n"].get<double>();
    CHECK(total_reaction == doctest::Approx(wf * L).epsilon(2e-6));
}

TEST_CASE("result row shape matches the contract") {
    const json out = rpc("struct_analyze", {{"doc", load_fixture("post_axial.json")}});
    for (const json& r : out["results"]) {
        for (const char* k : {"element_id", "combo", "axial_n", "shear_n", "moment_nmm",
                              "deflection_mm", "shear_y_n", "shear_z_n", "moment_y_nmm",
                              "moment_z_nmm", "deflection_y_mm", "deflection_z_mm",
                              "dc_ratio", "pass"}) {
            CHECK(r.contains(k));
        }
        CHECK(r["dc_ratio"].is_null());
        CHECK(r["pass"].is_null());
    }
}

// ---------------------------------------------------------------------------
// solver — connected-frame regression
// ---------------------------------------------------------------------------

TEST_CASE("portal frame parity (DEAD_LIVE)") {
    // Reference: a separate solver (40 cubic pieces per member, Gauss quadrature, joints
    // tied by multipliers) with the NDS stiffness of a cedar post and of a cedar 2x.
    const json out = rpc("struct_analyze",
                         {{"doc", load_fixture("portal.json")}, {"load_combo", "DEAD_LIVE"}});
    REQUIRE(out["results"].size() == 5);
    const json* p1 = row_for(out["results"], "p1");
    const json* p2 = row_for(out["results"], "p2");
    const json* b1 = row_for(out["results"], "b1");
    REQUIRE(p1 != nullptr);
    REQUIRE(p2 != nullptr);
    REQUIRE(b1 != nullptr);
    check_rel((*p1)["axial_n"].get<double>(), -10848.0);
    check_rel((*p1)["shear_n"].get<double>(), -1735.614173);
    check_rel((*p1)["moment_nmm"].get<double>(), 2777946.906501);
    check_rel((*p1)["deflection_mm"].get<double>(), 12.854935, 1e-3);
    check_rel((*p2)["axial_n"].get<double>(), -10848.0);
    check_rel((*p2)["moment_nmm"].get<double>(), -2777946.906501);
    check_rel((*p2)["deflection_mm"].get<double>(), -12.854935, 1e-3);
    check_rel((*b1)["axial_n"].get<double>(), -1735.614173);
    check_rel((*b1)["shear_n"].get<double>(), 4192.0);
    check_rel((*b1)["moment_nmm"].get<double>(), 2777946.906501);
    check_rel((*b1)["deflection_mm"].get<double>(), -163.677385, 1e-3);
}

TEST_CASE("released two-bar truss matches joint-equilibrium closed form") {
    constexpr double a = 2000.0;
    constexpr double c = 0.7071067811865475244;
    const double L = a * std::sqrt(2.0);
    const json releases = {
        {"i", json::array({"rx", "ry", "rz"})},
        {"j", json::array({"rx", "ry", "rz"})},
    };
    const json fixed = json::array({true, true, true, true, true, true});
    const json doc = {
        {"schema", kSchema},
        {"units", "mm"},
        {"elements",
         json::array({
             {{"element_type", "beam"}, {"id", "left"}, {"section_name", "100x100"},
              {"material", "steel"}, {"length_mm", L},
              {"transform", json::array({c, 0, c, -a, 0, 1, 0, 0,
                                         -c, 0, c, 0, 0, 0, 0, 1})},
              {"releases", releases}},
             {{"element_type", "beam"}, {"id", "right"}, {"section_name", "100x100"},
              {"material", "steel"}, {"length_mm", L},
              {"transform", json::array({c, 0, -c, a, 0, 1, 0, 0,
                                         c, 0, c, 0, 0, 0, 0, 1})},
              {"releases", releases}},
         })},
        {"supports",
         json::array({
             {{"element_id", "left"}, {"end", "i"}, {"restraints", fixed}},
             {{"element_id", "right"}, {"end", "i"}, {"restraints", fixed}},
         })},
        {"load_cases",
         json::array({
             {{"kind", "dead"}, {"gravity", json::array({0, 0, -1})},
              {"point", {{"at_mm", L}, {"p_n", 1000.0}}}},
         })},
    };
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}});
    REQUIRE(!out.contains("code"));
    const json* left = row_for(out["results"], "left");
    const json* right = row_for(out["results"], "right");
    REQUIRE(left != nullptr);
    REQUIRE(right != nullptr);
    // Two 1.4 kN apex loads: 2*N*sin(45°) = 2*1.4 kN.
    const double expected_compression = 1400.0 * std::sqrt(2.0);
    CHECK((*left)["axial_n"].get<double>() ==
          doctest::Approx(-expected_compression).epsilon(2e-6));
    CHECK((*right)["axial_n"].get<double>() ==
          doctest::Approx(-expected_compression).epsilon(2e-6));
    CHECK(std::abs((*left)["moment_nmm"].get<double>()) < 1e-5);
    CHECK(std::abs((*right)["moment_nmm"].get<double>()) < 1e-5);
}

TEST_CASE("steel frame uses real AISC stiffness and finite axis diagnostics") {
    const json out = rpc("struct_analyze", {{"doc", load_fixture("steel_frame.json")},
                                            {"load_combo", "DEAD_LIVE_WIND"}});
    REQUIRE(!out.contains("code"));
    REQUIRE(out["results"].size() == 5);
    CHECK(out["units"]["force"] == "N");
    CHECK(out["units"]["moment"] == "N*mm");
    const json* b1 = row_for(out["results"], "b1");
    REQUIRE(b1 != nullptr);
    for (const char* key : {"axial_n", "shear_y_n", "shear_z_n", "moment_y_nmm",
                            "moment_z_nmm", "deflection_y_mm", "deflection_z_mm"}) {
        CHECK(std::isfinite((*b1)[key].get<double>()));
    }
    // Regression: W8X31 was once parsed as an 8 mm × 31 mm rectangle, producing
    // five-order-of-magnitude fake flexibility.
    CHECK(std::abs((*b1)["deflection_mm"].get<double>()) < 1000.0);
}

TEST_CASE("multi-combo run (list param)") {
    const json out = rpc("struct_analyze", {{"doc", load_fixture("portal.json")},
                                            {"load_combo", json::array({"DEAD_ONLY", "DEAD_LIVE"})}});
    CHECK(out["results"].size() == 10);  // 5 members × 2 combos
}

// ---------------------------------------------------------------------------
// D/C checks (mirrors test_checks.py + the oracle check rows)
// ---------------------------------------------------------------------------

TEST_CASE("struct_check reports deflection and unavailable footing checks honestly") {
    const json out = rpc("struct_check",
                         {{"doc", load_fixture("portal.json")}, {"load_combo", "DEAD_LIVE"}});
    CHECK(out["disclaimer"] == kCheckDisclaimer);
    CHECK(out["complete"] == false);
    const json* p1 = row_for(out["results"], "p1");
    const json* b1 = row_for(out["results"], "b1");
    const json* f1 = row_for(out["results"], "f1");
    REQUIRE(p1 != nullptr);
    REQUIRE(b1 != nullptr);
    REQUIRE(f1 != nullptr);
    CHECK((*p1)["status"] == "evaluated");
    CHECK((*p1)["passed"] == false);
    CHECK((*p1)["dc_ratio"].get<double>() >= (*p1)["dc_strength"].get<double>());
    CHECK((*p1)["dc_deflection"].is_number());
    CHECK((*b1)["deflection_limit_basis"] == "L/240 total-load preliminary");
    CHECK((*f1)["status"] == "unavailable");
    CHECK((*f1)["dc_ratio"].is_null());
    CHECK((*f1)["passed"] == false);
}

TEST_CASE("struct_check steel frame uses AISC biaxial interaction") {
    const json out = rpc("struct_check", {{"doc", load_fixture("steel_frame.json")}});
    const json* c1 = row_for(out["results"], "c1");
    const json* b1 = row_for(out["results"], "b1");
    REQUIRE(c1 != nullptr);
    REQUIRE(b1 != nullptr);
    CHECK((*c1)["dc_bending"].get<double>() ==
          doctest::Approx((*c1)["dc_bending_major"].get<double>() +
                          (*c1)["dc_bending_minor"].get<double>()));
}

// ---------------------------------------------------------------------------
// a member that was not fully checked never passes
// ---------------------------------------------------------------------------

namespace {

const json kUpright = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
const json kAlongX = {0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1};  // depth vertical

json one_member(const char* section, const char* material, double length, const json& transform,
                const json& supports_i, const json& supports_j, const json& load_cases) {
    return {{"schema", kSchema}, {"units", "mm"},
            {"elements", {{{"element_type", "beam"}, {"id", "m"}, {"section_name", section},
                           {"material", material}, {"length_mm", length},
                           {"transform", transform}}}},
            {"supports", {{{"element_id", "m"}, {"end", "i"}, {"restraints", supports_i}},
                          {{"element_id", "m"}, {"end", "j"}, {"restraints", supports_j}}}},
            {"load_cases", load_cases}};
}

// Pin-ended column with a factored (1.4D) axial load at its top.
json column(const char* section, const char* material, double length, double factored_n) {
    return one_member(section, material, length, kUpright, {"ux", "uy", "uz", "rz"}, {"ux", "uy"},
                      {{{"kind", "dead"}, {"point", {{"p_n", factored_n / 1.4}}}}});
}

json beam(const char* section, const char* material, double length, const json& load_cases) {
    return one_member(section, material, length, kAlongX, {"ux", "uy", "uz", "rx"},
                      {"uy", "uz", "rx"}, load_cases);
}

json udl(const char* kind, double w) {
    return {{"kind", kind}, {"distributed", {{"w_n_per_mm", w}}}};
}

json check_one(const json& doc) {
    return rpc("struct_check", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}});
}

bool names(const json& row, const std::string& text) {
    for (const json& item : row["missing_checks"]) {
        if (item.get<std::string>().find(text) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// published design examples; values are LRFD unless noted
// ---------------------------------------------------------------------------

namespace {

constexpr double kIn = 25.4, kKip = 4448.2216152605, kKsi = 6.894757293168;
constexpr double kKipFt = kKip * 12.0 * kIn, kPsi = kKsi / 1000.0;

struct UsShape { double A, d, bf, tf, tw, Ix, Sx, Zx, Iy, Sy, Zy, J, Cw; };  // inches

json us_shape(const UsShape& u) {
    const double i2 = kIn * kIn, i3 = i2 * kIn, i4 = i3 * kIn, i6 = i3 * i3;
    return {{"shape", "I"}, {"A", u.A * i2}, {"d", u.d * kIn}, {"bf", u.bf * kIn},
            {"tf", u.tf * kIn}, {"tw", u.tw * kIn}, {"Ix", u.Ix * i4}, {"Sx", u.Sx * i3},
            {"Zx", u.Zx * i3}, {"Iy", u.Iy * i4}, {"Sy", u.Sy * i3}, {"Zy", u.Zy * i3},
            {"J", u.J * i4}, {"Cw", u.Cw * i6}};
}

// Hollow section from its inch dimensions; `design_wall` is the wall after B4.2.
json us_hollow(const char* shape, double depth, double width, double design_wall) {
    return {{"shape", shape}, {"A", 1.0}, {"Sx", 1.0}, {"Sy", 1.0},  // replaced from the walls
            {"d", depth * kIn}, {"bf", width * kIn}, {"tw", design_wall / 0.93 * kIn}};
}

const UsShape kW18x50 = {14.7, 18.0, 7.50, 0.570, 0.355, 800, 88.9, 101, 40.1, 10.7, 16.6, 1.24, 3040};
const UsShape kW21x48 = {14.1, 20.6, 8.14, 0.430, 0.350, 959, 93.0, 107, 38.7, 9.52, 14.9, 0.803, 3950};
const UsShape kW14x99 = {29.1, 14.2, 14.6, 0.780, 0.485, 1110, 157, 173, 402, 55.2, 83.6, 5.37, 18000};

}  // namespace

TEST_CASE("AISC examples: beam bending strength") {
    const double fy = 50.0 * kKsi, ft = 12.0 * kIn;
    // F.1-2A: W18x50 braced at the third points of 35 ft, Cb neglected: 302 kip-ft (chart).
    CHECK(*steel_strength(us_shape(kW18x50), fy, {0, 0, 35.0 / 3.0 * ft, 0}).bending_major_nmm / kKipFt ==
          doctest::Approx(302.0).epsilon(0.005));
    // F.1-3B: 17.5 ft with Cb = 1.30 gives 288, so 288 / 1.30 here (elastic range, F2-4).
    CHECK(*steel_strength(us_shape(kW18x50), fy, {0, 0, 17.5 * ft, 0}).bending_major_nmm / kKipFt ==
          doctest::Approx(288.0 / 1.30).epsilon(0.005));
    // F.1-1A: braced all along, 379. F.3: W21x48 has noncompact flanges, 398.
    CHECK(*steel_strength(us_shape(kW18x50), fy, {0, 0, 1.0, 0}).bending_major_nmm / kKipFt ==
          doctest::Approx(379.0).epsilon(0.005));
    CHECK(*steel_strength(us_shape(kW21x48), fy, {0, 0, 1.0, 0}).bending_major_nmm / kKipFt ==
          doctest::Approx(398.0).epsilon(0.005));
    // F.5: W12x58 about its minor axis, 122.
    const UsShape w12x58 = {17.0, 12.2, 10.0, 0.640, 0.360, 475, 78.0, 86.4, 107, 21.4, 32.5, 2.10, 3570};
    CHECK(*steel_strength(us_shape(w12x58), fy, {0, 0, 1.0, 0}).bending_minor_nmm / kKipFt ==
          doctest::Approx(122.0).epsilon(0.005));
    // F.8B: HSS8x8x3/16, slender flange, 45.4. F.7: a compact pipe is 0.9 Fy Z.
    CHECK(*steel_strength(us_hollow("box", 8, 8, 0.174), fy, {0, 0, 21.0 * ft, 0}).bending_major_nmm / kKipFt ==
          doctest::Approx(45.4).epsilon(0.005));
    // Bentley AISC 360-16 pipe verification, 10 x 0.25 in: 1070 kip-in.
    CHECK(*steel_strength(us_hollow("tube", 10, 10, 0.25), fy, {0, 0, 60.0 * kIn, 60.0 * kIn}).bending_major_nmm /
              (kKip * kIn) == doctest::Approx(1070.0).epsilon(0.005));
}

TEST_CASE("elastic lateral buckling agrees with the classical formula") {
    // pi/L sqrt(E Iy G J + (pi E / L)^2 Iy Cw), the User Note to F2.
    const json w = us_shape(kW18x50);
    const double E = 29000.0, G = 11200.0, L = 40.0 * 12.0;
    const double pi = 3.14159265358979;
    const double mcr = pi / L * std::sqrt(E * 40.1 * G * 1.24 + std::pow(pi * E / L, 2) * 40.1 * 3040.0);
    CHECK(*steel_strength(w, 50.0 * kKsi, {0, 0, L * kIn, 0}).bending_major_nmm / (kKip * kIn) ==
          doctest::Approx(0.9 * mcr).epsilon(0.01));
}

TEST_CASE("AISC examples: column and shear strength") {
    const double fy = 50.0 * kKsi, ft = 12.0 * kIn;
    // E.1A: W14x132, 30 ft, 893 kips.
    const UsShape w14x132 = {38.8, 14.7, 14.7, 1.03, 0.645, 1530, 209, 234, 548, 74.5, 113, 12.3, 25500};
    CHECK(*steel_strength(us_shape(w14x132), fy, {30.0 * ft, 30.0 * ft, 0, 0}).compression_n / kKip ==
          doctest::Approx(893.0).epsilon(0.005));
    // E.2: built up from 1 x 8 flanges and a slender 1/4 x 15 web, 15 ft, 500 kips.
    const UsShape e2 = {19.75, 17.0, 8.0, 1.0, 0.25, 1095, 129, 142, 85.4, 21.3, 32.2, 5.4, 5460};
    CHECK(*steel_strength(us_shape(e2), fy, {15.0 * ft, 15.0 * ft, 0, 0}).compression_n / kKip ==
          doctest::Approx(500.0).epsilon(0.01));
    // E.10: HSS12x8x3/16, both walls slender, 24 ft, 101 kips allowable.
    CHECK(*steel_strength(us_hollow("box", 12, 8, 0.174), fy, {24.0 * ft, 24.0 * ft, 0, 0}).compression_n / kKip ==
          doctest::Approx(101.0 * 1.67 * 0.90).epsilon(0.01));
    // Bentley pipe verification: 337.0 kips over 60 in, 103.4 kips shear.
    const SteelStrength pipe = steel_strength(us_hollow("tube", 10, 10, 0.25), fy, {60.0 * kIn, 60.0 * kIn, 0, 60.0 * kIn});
    CHECK(*pipe.compression_n / kKip == doctest::Approx(337.0).epsilon(0.005));
    CHECK(*pipe.shear_major_n / kKip == doctest::Approx(103.4).epsilon(0.005));
    // G.1: W24x62, 306 kips. G.6: W21x48 along its flanges, 189 kips.
    const UsShape w24x62 = {18.2, 23.7, 7.04, 0.590, 0.430, 1550, 131, 153, 34.5, 9.80, 15.7, 1.71, 4620};
    CHECK(*steel_strength(us_shape(w24x62), fy, {0, 0, 0, 0}).shear_major_n / kKip ==
          doctest::Approx(306.0).epsilon(0.005));
    CHECK(*steel_strength(us_shape(kW21x48), fy, {0, 0, 0, 0}).shear_minor_n / kKip ==
          doctest::Approx(189.0).epsilon(0.005));
    // G.4: HSS6x4x3/8, Fy = 46 ksi, 85.9 kips.
    CHECK(*steel_strength(us_hollow("box", 6, 4, 0.349), 46.0 * kKsi, {0, 0, 0, 0}).shear_major_n / kKip ==
          doctest::Approx(85.9).epsilon(0.005));
}

TEST_CASE("AISC examples: combined bending and compression") {
    // H.1B: W14x99, 14 ft, 400 kips with 250 and 80 kip-ft second-order moments: 0.928.
    json section = us_shape(kW14x99);
    section["length_major_mm"] = section["length_minor_mm"] = section["beam_length_mm"] = 14.0 * 12.0 * kIn;
    const SteelStrength c = steel_strength(section, 344.7, {168.0 * kIn, 168.0 * kIn, 168.0 * kIn, 0});
    CHECK(*c.compression_n / kKip == doctest::Approx(1130.0).epsilon(0.005));
    CHECK(*c.bending_major_nmm / kKipFt == doctest::Approx(642.0).epsilon(0.005));
    CHECK(*c.bending_minor_nmm / kKipFt == doctest::Approx(311.0).epsilon(0.005));
    const json row = {{"axial_n", -400.0 * kKip}, {"moment_nmm", 0.0},
                      {"moment_z_nmm", 250.0 * kKipFt}, {"moment_y_nmm", 80.0 * kKipFt},
                      {"stability_analysed", true}};
    const CheckResult r = check_member(row, section, "steel_a992");
    // The member's own bowing (A-8-3) is added on top of the example's moments.
    const double ei = 0.8 * 3.14159265358979 * 3.14159265358979 * 29000.0 / (168.0 * 168.0);
    const double b1x = 1.0 / (1.0 - 400.0 / (ei * 1110.0)), b1y = 1.0 / (1.0 - 400.0 / (ei * 402.0));
    const double expected = 400.0 / 1130.0 + 8.0 / 9.0 * (b1x * 250.0 / 642.0 + b1y * 80.0 / 311.0);
    CHECK(400.0 / 1130.0 + 8.0 / 9.0 * (250.0 / 642.0 + 80.0 / 311.0) == doctest::Approx(0.928).epsilon(0.002));
    CHECK(r.dc_ratio == doctest::Approx(expected).epsilon(0.005));
    CHECK(r.missing_checks.empty());
    CHECK(r.governing_limit == "combined_axial_bending_LRFD");
    CHECK(r.to_dict()["disclaimer"] == kCheckDisclaimer);
}

TEST_CASE("NDS examples: wood column, beam and combined loading") {
    // Aghayere and Vigil, Structural Wood Design 2nd ed., example 5.6: 6x6 DF-L No. 1, 12 ft,
    // D + S. Published FcE 695 psi, CP 0.502, allowable 17463 lb.
    WoodValues v;
    v.fb = 1200 * kPsi, v.ft = 825 * kPsi, v.fv = 170 * kPsi, v.fc = 1000 * kPsi;
    v.e = 1.6e6 * kPsi, v.e_min = 580000 * kPsi;
    constexpr double lb = kKip / 1000.0;
    WoodLoad load;
    load.compression_n = 17000.0 * lb;
    const WoodRatios column = wood_check(v, 5.5 * kIn, 5.5 * kIn, 144.0 * kIn, 144.0 * kIn, 0, 1.15, load);
    CHECK(column.cp == doctest::Approx(0.502).epsilon(0.005));
    CHECK(column.compression == doctest::Approx(17000.0 / 17463.0).epsilon(0.005));
    // Dlubal KB 1714: 2x4 Southern Pine No. 2, 36 in, le = 1.37 lu + 3 d, CD = 1.6.
    // Published CL 0.982, CP 0.29, eq. 3.9-3 0.98 with a flat-use factor of 1.1 and CL on
    // the flatwise term, neither of which this check applies.
    v.fb = 1100 * kPsi, v.fc = 1450 * kPsi, v.e_min = 510000 * kPsi;
    const double area = 1.5 * 3.5 * kIn * kIn, s1 = 1.5 * 3.5 * 3.5 / 6.0, s2 = 3.5 * 1.5 * 1.5 / 6.0;
    const double i3 = kIn * kIn * kIn;
    load.compression_n = 171 * kPsi * area;
    load.moment_edge_nmm = 353 * kPsi * s1 * i3;
    load.moment_flat_nmm = 1029 * kPsi * s2 * i3;
    const WoodRatios truss =
        wood_check(v, 1.5 * kIn, 3.5 * kIn, 36.0 * kIn, 36.0 * kIn, (1.37 * 36.0 + 10.5) * kIn, 1.6, load);
    CHECK(truss.cl == doctest::Approx(0.982).epsilon(0.002));
    CHECK(truss.cp == doctest::Approx(0.29).epsilon(0.01));
    const double fbe = 6577.0, room2 = 1.0 - 171.0 / 728.0 - std::pow(353.0 / fbe, 2);
    const double published = std::pow(171.0 / 673.0, 2) + 353.0 / (1729.0 * (1.0 - 171.0 / 3963.0)) +
                             1029.0 / (1936.0 * room2);
    CHECK(published == doctest::Approx(0.98).epsilon(0.01));
    CHECK(truss.combined == doctest::Approx(published + 1029.0 / room2 * (1.0 / 1760.0 - 1.0 / 1936.0))
                                .epsilon(0.005));
    // Dlubal KB 1587: 4x14, le = 23.86 ft, FbE 2539 psi, CL 0.96.
    v.fb = 1350 * 0.80 * 1.15 * kPsi, v.e_min = 655500 * kPsi;
    load = {};
    load.moment_edge_nmm = 1.0;
    CHECK(wood_check(v, 3.5 * kIn, 13.25 * kIn, 1.0, 1.0, 23.86 * 12.0 * kIn, 1.0, load).cl ==
          doctest::Approx(0.96).epsilon(0.005));
}

TEST_CASE("wood values follow the NDS Supplement by size") {
    // Table 4A, DF-L No. 2 2x4: 900 x 1.5, 575 x 1.5, 180, 1350 x 1.15.
    const WoodValues lumber = wood_values("df_no2", 38, 89);
    CHECK(lumber.fb / kPsi == doctest::Approx(1350.0));
    CHECK(lumber.ft / kPsi == doctest::Approx(862.5));
    CHECK(lumber.fv / kPsi == doctest::Approx(180.0));
    CHECK(lumber.fc / kPsi == doctest::Approx(1552.5));
    // Table 4D: a 6x6 is Posts and Timbers, a 6x12 Beams and Stringers. Both are much weaker
    // than the 2 to 4 in lumber values once used for them.
    CHECK(wood_values("df_no2", 140, 140).fc / kPsi == doctest::Approx(700.0));
    CHECK(wood_values("df_no2", 286, 140).fb / kPsi == doctest::Approx(875.0));
    CHECK(wood_values("df_no2", 140, 286).fc / kPsi == doctest::Approx(600.0));
    CHECK(wood_values("cedar_no2", 38, 286).fb / kPsi == doctest::Approx(700.0));
    CHECK(section_properties("6x6", "df_no2").E / kPsi == doctest::Approx(1.3e6));
    CHECK(section_properties("2x4", "cedar").E / kPsi == doctest::Approx(1.0e6));
    CHECK(wood_grade_known("DF_No2"));
    CHECK(!wood_grade_known("df_no3"));
}

TEST_CASE("a column loaded far past its buckling strength fails") {
    // Euler load 305 kN, E3 design strength about 240 kN, yield 1827 kN: 1500 kN passed once.
    const json out = check_one(column("W8X31", "steel_a992", 10000.0, 1.5e6));
    const json& row = out["results"][0];
    CHECK(row["status"] == "evaluated");
    CHECK(row["passed"] == false);
    CHECK(row["governing_limit"] == "column_buckling_LRFD");
    const double euler = 3.14159265358979 * 3.14159265358979 * 200000.0 * 15442185.9 / 1e8;
    CHECK(row["dc_ratio"].get<double>() == doctest::Approx(1.5e6 / (0.9 * 0.877 * euler)).epsilon(1e-3));
    CHECK(out["passed"] == false);
    CHECK(out["reason"].get<std::string>().find("fail") != std::string::npos);
}

TEST_CASE("a fully checked column passes just below its strength and fails just above") {
    const json ok = check_one(column("W8X31", "steel_a992", 10000.0, 0.98 * 240.6e3));
    CHECK(ok["results"][0]["status"] == "evaluated");
    CHECK(ok["results"][0]["missing_checks"].empty());
    CHECK(ok["complete"] == true);
    CHECK(ok["passed"] == true);
    CHECK(check_one(column("W8X31", "steel_a992", 10000.0, 1.02 * 240.6e3))["passed"] == false);
}

TEST_CASE("a flagpole column fails at its sway buckling load") {
    // Free at the top: it buckles at a quarter of the pinned load, 0.8 of that with the
    // reduced stiffness of the direct analysis method, 61 kN here.
    auto flagpole = [](double factored) {
        json doc = column("W8X31", "steel_a992", 10000.0, factored);
        doc["supports"] = {{{"element_id", "m"}, {"end", "i"},
                            {"restraints", {"ux", "uy", "uz", "rx", "ry", "rz"}}}};
        return check_one(doc)["results"][0];
    };
    const double euler = 3.14159265358979 * 3.14159265358979 * 200000.0 * 15442185.9 / 4e8;
    const json over = flagpole(1.05 * 0.8 * euler);
    CHECK(over["status"] == "evaluated");
    CHECK(over["governing_limit"] == "frame_buckling");
    CHECK(over["dc_ratio"].get<double>() == doctest::Approx(1.05).epsilon(0.01));
    CHECK(over["passed"] == false);
    // The effective length method (K = 2) allows 0.9 x 0.877 x euler, 60 kN, so it agrees.
    CHECK(1.05 * 0.8 > 0.9 * 0.877);
    CHECK(flagpole(0.9 * 0.8 * euler)["passed"] == true);
}

TEST_CASE("a short beam over its shear strength fails") {
    // W16x40 on 600 mm: bending at 95 percent of yield, shear 3.2 times 651 kN.
    const double moment = 0.95 * 0.9 * 1060243.0 * 344.7;
    const double w = 8.0 * moment / (600.0 * 600.0) / 1.4;
    const json row = check_one(beam("W16X40", "steel_a992", 600.0, json::array({udl("dead", w)})))["results"][0];
    CHECK(row["passed"] == false);
    CHECK(row["status"] == "evaluated");
    CHECK(row["governing_limit"] == "shear_LRFD");
    CHECK(row["dc_ratio"].get<double>() == doctest::Approx(2083070.0 / 651148.0).epsilon(0.001));
    // A built-up I shape has no shear check, so it says so.
    CHECK(names(check_one(beam("I200x100x6x10", "steel", 2000.0, json::array({udl("dead", 0.5)})))["results"][0],
                "shear"));
}

TEST_CASE("a long beam fails by lateral buckling unless its flange is braced") {
    // W16x40 over 9 m. Unbraced, phi Mn by the classical formula is about 106 kN m; braced, 371.
    const double w = 200e6 * 8.0 / (9000.0 * 9000.0) / 1.4;
    json doc = beam("W16X40", "steel_a992", 9000.0, json::array({udl("dead", w)}));
    json row = check_one(doc)["results"][0];
    CHECK(row["dc_bending"].get<double>() > 1.7);
    CHECK(row["governing_limit"] == "bending_LRFD");
    CHECK(row["passed"] == false);
    doc["elements"][0]["unbraced_length_mm"] = 1000.0;
    row = check_one(doc)["results"][0];
    CHECK(row["dc_bending"].get<double>() == doctest::Approx(200e6 / (0.9 * 344.7 * 1196255.672)).epsilon(1e-3));
    CHECK(row["missing_checks"].empty());
    // The same beam drawn as two pieces is not braced at the joint between them.
    doc["elements"][0].erase("unbraced_length_mm");
    json second = doc["elements"][0];
    doc["elements"][0]["length_mm"] = second["length_mm"] = 4500.0;
    second["id"] = "n";
    second["transform"][3] = 4500.0;
    doc["elements"].push_back(second);
    doc["supports"][1]["element_id"] = "n";
    CHECK(check_one(doc)["results"][0]["dc_bending"].get<double>() > 1.7);
    // Shapes without bending clauses here still say so.
    row = check_one(beam("C6X13", "steel_a36", 3000.0, json::array({udl("dead", 0.1)})))["results"][0];
    CHECK(row["status"] == "not_checked");
    CHECK(names(row, "lateral-torsional"));
}

namespace {

// A run along X (beam) or up (column) from the origin in equal pieces p0, p1, ...
json run_of(const char* section, int pieces, double length, bool upright, double load) {
    const double piece = length / pieces;
    json elements = json::array(), ids = json::array();
    for (int k = 0; k < pieces; ++k) {
        json at = upright ? kUpright : kAlongX;
        at[upright ? 11 : 3] = k * piece;
        const std::string id = "p" + std::to_string(k);
        ids.push_back(id);
        elements.push_back({{"element_type", "beam"}, {"id", id}, {"section_name", section},
                            {"material", "steel_a992"}, {"length_mm", piece}, {"transform", at}});
    }
    json applied = udl("dead", load / 1.4);  // beam: factored N/mm; column: factored N on top
    if (upright) applied = {{"kind", "dead"}, {"point", {{"p_n", load / 1.4}}}};
    applied["element_ids"] = upright ? json::array({ids.back()}) : ids;
    const json i_end = upright ? json{"ux", "uy", "uz", "rz"} : json{"ux", "uy", "uz", "rx"};
    const json j_end = upright ? json{"ux", "uy"} : json{"uy", "uz", "rx"};
    return {{"schema", kSchema}, {"units", "mm"}, {"elements", elements},
            {"supports", {{{"element_id", "p0"}, {"end", "i"}, {"restraints", i_end}},
                          {{"element_id", ids.back()}, {"end", "j"}, {"restraints", j_end}}}},
            {"load_cases", json::array({applied})}};
}

// Adds an unloaded member from `from` along `axis`; `held` fixes its far end and
// pins it to the joint, so that it only braces.
void attach(json& doc, const std::string& id, const std::array<double, 3>& from,
            const std::array<double, 3>& axis, double length, bool held) {
    const std::array<double, 3> pick = std::abs(axis[2]) < 0.9 ? std::array<double, 3>{0, 0, 1}
                                                               : std::array<double, 3>{1, 0, 0};
    std::array<double, 3> x = {pick[1] * axis[2] - pick[2] * axis[1],
                               pick[2] * axis[0] - pick[0] * axis[2],
                               pick[0] * axis[1] - pick[1] * axis[0]};
    const double n = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (double& v : x) v /= n;
    const std::array<double, 3> y = {axis[1] * x[2] - axis[2] * x[1], axis[2] * x[0] - axis[0] * x[2],
                                     axis[0] * x[1] - axis[1] * x[0]};
    json at = json::array();
    for (int k = 0; k < 3; ++k) {
        for (double v : {x[k], y[k], axis[k], from[k]}) at.push_back(v);
    }
    for (double v : {0.0, 0.0, 0.0, 1.0}) at.push_back(v);
    doc["elements"].push_back({{"element_type", "beam"}, {"id", id}, {"section_name", "W8X31"},
                               {"material", "steel_a992"}, {"length_mm", length}, {"transform", at}});
    if (held) {
        doc["elements"].back()["releases"] = {{"i", {"rx", "ry", "rz"}}};
        doc["supports"].push_back({{"element_id", id}, {"end", "j"},
                                   {"restraints", {"ux", "uy", "uz", "rx", "ry", "rz"}}});
    }
}

double ratio_of_p0(const json& doc) {
    const json row = check_one(doc)["results"][0];
    REQUIRE(row["status"] == "evaluated");
    return row["dc_ratio"].get<double>();
}

}  // namespace

TEST_CASE("only a member that is held itself braces a beam flange") {
    const double w = 1.4 * 8.0, L = 9000.0;
    const double whole = ratio_of_p0(run_of("W16X40", 1, L, false, w));
    CHECK(whole == doctest::Approx(1.215).epsilon(0.005));  // F2-3, classical formula
    const std::array<double, 3> middle = {4500, 0, 0};
    auto with = [&](const std::array<double, 3>& axis, double length, bool held) {
        json doc = run_of("W16X40", 2, L, false, w);
        attach(doc, "s", middle, axis, length, held);
        return ratio_of_p0(doc);
    };
    CHECK(with({0, 0, -1}, 300, false) == doctest::Approx(whole).epsilon(0.01));  // hanger
    CHECK(with({0, 1, 0}, 300, false) == doctest::Approx(whole).epsilon(0.01));   // stub
    // A post under midspan carries the beam but leaves the flange free over 9 m.
    json post = run_of("W16X40", 2, L, false, w);
    attach(post, "s", middle, {0, 0, -1}, 3000, true);
    CHECK(check_one(post)["results"][0]["beam_unbraced_length_mm"].get<double>() == L);
    // A cross beam to a support does brace it: 4.5 m.
    json real = run_of("W16X40", 2, L, false, w);
    attach(real, "s", middle, {0, 1, 0}, 3000, true);
    const json row = check_one(real)["results"][0];
    CHECK(row["beam_unbraced_length_mm"].get<double>() == 4500.0);
    CHECK(row["passed"] == true);
}

TEST_CASE("a strut braces a column only in its own direction") {
    // E3 by hand, 344.7 MPa: over the whole length about the axis the strut leaves free.
    auto strength = [](double inertia, double length) {
        const double area = 5890.3108;
        const double fe = 9.8696044 * 200000.0 * inertia / (area * length * length);
        return 0.9 * std::pow(0.658, 344.7 / fe) * 344.7 * area;
    };
    const double major = 45785456.816, minor = 15442185.88976;
    auto with = [](double length, double load, bool along_x, bool along_y) {
        json doc = run_of("W8X31", 2, length, true, load);
        if (along_x) attach(doc, "x", {0, 0, length / 2}, {1, 0, 0}, 3000, true);
        if (along_y) attach(doc, "y", {0, 0, length / 2}, {0, 1, 0}, 3000, true);
        return check_one(doc)["results"][1];  // the upper half; below it, the strut carries 0.2 to 0.4 % of the load
    };
    // The web lies along Y, so a strut along Y leaves the weak axis free over 5 m.
    json row = with(5000, 950e3, false, true);
    CHECK(row["dc_buckling"].get<double>() == doctest::Approx(950e3 / strength(minor, 5000)).epsilon(0.002));
    CHECK(row["dc_buckling"].get<double>() == doctest::Approx(1.04).epsilon(0.01));
    CHECK(row["passed"] == false);
    // A strut along X leaves the strong axis free over 8 m.
    row = with(8000, 1060e3, true, false);
    CHECK(row["dc_buckling"].get<double>() == doctest::Approx(1060e3 / strength(major, 8000)).epsilon(0.002));
    CHECK(row["dc_buckling"].get<double>() == doctest::Approx(1.06).epsilon(0.01));
    CHECK(row["passed"] == false);
    // Struts both ways: 4 m about the weak axis governs.
    row = with(8000, 1060e3, true, true);
    CHECK(row["dc_buckling"].get<double>() == doctest::Approx(1060e3 / strength(minor, 4000)).epsilon(0.01));
    CHECK(row["column_length_major_mm"].get<double>() == 4000.0);
    CHECK(row["passed"] == true);
}

TEST_CASE("a diagonal brace holds a column joint that only the column props up") {
    json doc = run_of("W8X31", 2, 8000.0, true, 700e3);
    attach(doc, "x", {0, 0, 4000}, {0.6, 0, -0.8}, 5000, true);
    const json row = check_one(doc)["results"][0];
    CHECK(row["column_length_minor_mm"].get<double>() == 4000.0);
    CHECK(row["column_length_major_mm"].get<double>() == 8000.0);
}

TEST_CASE("a brace needs the stiffness of AISC Appendix 6") {
    // A cantilever strut's sideways stiffness 3 E I / L^3, about its own weak axis at worst.
    auto length = [](double strut) {
        json doc = run_of("W8X31", 2, 8000.0, true, 700e3);
        attach(doc, "x", {0, 0, 4000}, {1, 0, 0}, 3000, true);
        // Along Y the only thing in the way is the bending of that same strut.
        doc["elements"].back()["length_mm"] = strut;
        return check_one(doc)["results"][0]["column_length_major_mm"].get<double>();
    };
    // Needed: 8 x 700 kN / (0.75 x 4000) = 1867 N/mm. A 3 m strut gives at most
    // 0.8 x 12 E Iz / L^3 = 0.8 x 12 x 200000 x 45.8e6 / 2.7e10 = 3256; fixed at one end only, 814.
    CHECK(length(3000.0) == 8000.0);
    CHECK(length(1500.0) == 4000.0);  // 8 times stiffer: 6512
}

TEST_CASE("adding members that nothing holds never lowers a ratio") {
    unsigned state = 12345;
    auto random = [&state](double low, double high) {
        state = state * 1664525u + 1013904223u;
        return low + (high - low) * (state >> 8) / double(1u << 24);
    };
    for (int trial = 0; trial < 60; ++trial) {
        const bool upright = trial % 2 == 0;
        const int pieces = 2 + int(random(0, 3));
        const double length = random(5000, 9000);
        json doc = run_of(upright ? "W8X31" : "W16X40", pieces, length, upright,
                          upright ? random(2e5, 6e5) : random(4, 12));
        // Some have a real strut in a random direction first.
        auto joint = [&](int k) {
            const double at = length / pieces * k;
            return upright ? std::array<double, 3>{0, 0, at} : std::array<double, 3>{at, 0, 0};
        };
        auto direction = [&] {
            std::array<double, 3> v = {random(-1, 1), random(-1, 1), random(-1, 1)};
            if (random(0, 1) < 0.5) v = {0, 0, 0}, v[int(random(0, 3))] = random(0, 1) < 0.5 ? 1 : -1;
            const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (double& x : v) x /= n;
            return v;
        };
        if (trial % 3 == 0) {
            const double across = random(0, 6.283);
            attach(doc, "brace", joint(1),
                   upright ? std::array<double, 3>{std::cos(across), std::sin(across), 0}
                           : std::array<double, 3>{0, std::cos(across), std::sin(across)},
                   random(1500, 4000), true);
        }
        const json before = check_one(doc)["results"];
        const int stubs = 1 + int(random(0, 3));
        for (int k = 0; k < stubs; ++k) {  // chains of one to three loose members
            std::array<double, 3> from = joint(int(random(0, pieces + 1)));
            const int links = 1 + int(random(0, 3));
            for (int j = 0; j < links; ++j) {
                const auto axis = direction();
                const double reach = random(200, 3000);
                attach(doc, "loose" + std::to_string(k) + std::to_string(j), from, axis, reach, false);
                for (int c = 0; c < 3; ++c) from[c] += axis[c] * reach;
            }
        }
        const json after = check_one(doc)["results"];
        for (int k = 0; k < pieces; ++k) {
            INFO("trial " << trial << " piece " << k << " before " << before[k]["dc_ratio"].dump()
                          << " after " << after[k]["dc_ratio"].dump());
            REQUIRE(before[k]["dc_ratio"].is_number());
            // Torsion from a loose member can only add a gap, never a pass.
            if (after[k]["dc_ratio"].is_number()) {
                CHECK(after[k]["dc_ratio"].get<double>() >=
                      before[k]["dc_ratio"].get<double>() * (1.0 - 1e-6));
            }
        }
    }
}

TEST_CASE("wood is checked for buckling and passes only with a known grade") {
    // 2x4 stud, 2.4 m, 20 kN: far over its buckling strength.
    const json stud = check_one(column("2x4", "cedar", 2400.0, 20000.0))["results"][0];
    CHECK(stud["passed"] == false);
    CHECK(stud["status"] == "evaluated");
    // 4x4 post, 2.4 m, dead load alone. le/d = 27: FcE = 656 psi, CP by 3.7-1 = 0.412.
    const double allowable = 0.4116 * 1350 * 1.15 * 0.9 * kPsi * 89 * 89;
    const json ok = check_one(column("4x4", "df_no2", 2400.0, 1.4 * 0.97 * allowable));
    CHECK(ok["results"][0]["combo"] == "ASD_DEAD");
    CHECK(ok["passed"] == true);
    CHECK(check_one(column("4x4", "df_no2", 2400.0, 1.4 * 1.03 * allowable))["passed"] == false);
    const json unknown = check_one(column("4x4", "wood", 2400.0, 1000.0))["results"][0];
    CHECK(unknown["status"] == "not_checked");
    CHECK(names(unknown, "grade"));
}

TEST_CASE("every combination the loads call for is checked") {
    const json doc = beam("W8X31", "steel_a992", 4000.0, json::array({udl("dead", 1.0), udl("snow", 500.0)}));
    const json checked = rpc("struct_check", {{"doc", doc}});
    CHECK(checked["loads_not_included"].empty());
    CHECK(checked["passed"] == false);  // 1.6 x snow; it passed at 0.02 once
    CHECK(checked["self_weight_included"] == false);
    CHECK(rpc("struct_analyze", {{"doc", doc}})["loads_not_included"].size() == 1);

    auto combos_of = [](const std::set<std::string>& kinds) {
        std::vector<std::string> names;
        for (const LoadCombo& c : strength_combos(kinds)) names.push_back(c.name);
        return names;
    };
    CHECK(combos_of({"dead"}) == std::vector<std::string>{"DEAD_ONLY"});
    CHECK(combos_of({"dead", "live"}) == std::vector<std::string>{"DEAD_ONLY", "DEAD_LIVE"});
    CHECK(combos_of({"dead", "wind"}) ==
          std::vector<std::string>{"DEAD_ONLY", "DEAD_WIND_LIVE_SNOW", "UPLIFT_WIND"});
    CHECK(combos_of({"dead", "live", "snow", "wind"}).size() == 7);
    // Passes 1.2D, fails 1.4D.
    const json column_doc = column("W8X31", "steel_a992", 10000.0, 1.1 * 240.6e3);
    CHECK(rpc("struct_check", {{"doc", column_doc}, {"load_combo", "DEAD_LIVE"}})["passed"] == false);
}

TEST_CASE("wind uplift is found even when gravity loads alone pass") {
    // Hanger-like column: 100 kN down, 400 kN wind pulling up: 400 - 0.9 x 100 in tension.
    json doc = column("W8X31", "steel_a992", 3000.0, 140e3);
    doc["load_cases"].push_back({{"kind", "wind"}, {"gravity", {0, 0, 1}}, {"point", {{"p_n", 400e3}}}});
    const json out = rpc("struct_check", {{"doc", doc}});
    bool found = false;
    for (const json& row : out["results"]) {
        if (row["combo"] != "UPLIFT_WIND") continue;
        found = true;
        CHECK(row["dc_axial"].get<double>() == doctest::Approx(310e3 / (0.9 * 344.7 * 5890.3108)).epsilon(1e-6));
    }
    CHECK(found);
}

TEST_CASE("self weight and loads on chosen members") {
    json weight = {{"kind", "dead"}, {"self_weight", true}};
    json doc = beam("W8X31", "steel_a992", 4000.0, json::array({weight}));
    const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}});
    double total = 0.0;
    for (const json& r : out["reactions"]) total += r["fz_n"].get<double>();
    // 31 lb/ft over 4 m is 1.81 kN.
    CHECK(total / 1.4 == doctest::Approx(31.0 * kKip / 1000.0 / (12.0 * kIn) * 4000.0).epsilon(0.005));
    CHECK(out["self_weight_included"] == true);
    // Two separate beams, only one of them loaded.
    json other = doc["elements"][0];
    other["id"] = "n";
    other["transform"][7] = 5000.0;
    doc["elements"].push_back(other);
    doc["supports"].push_back({{"element_id", "n"}, {"end", "i"}, {"restraints", {"ux", "uy", "uz", "rx", "ry", "rz"}}});
    json load = udl("dead", 2.0);
    load["element_ids"] = {"n"};
    doc["load_cases"] = json::array({load});
    const json rows = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}})["results"];
    CHECK(rows[0]["moment_nmm"].get<double>() == 0.0);
    CHECK(std::abs(rows[1]["moment_nmm"].get<double>()) == doctest::Approx(1.4 * 2.0 * 4000.0 * 4000.0 / 2.0));
    // Mistyped keys and ids are refused, not ignored.
    doc["load_cases"][0]["element_ids"] = {"nope"};
    CHECK(rpc("struct_analyze", {{"doc", doc}})["code"] == "invalid_schema");
    doc["load_cases"][0] = udl("dead", 2.0);
    doc["load_cases"][0]["element_id"] = "n";
    CHECK(rpc("struct_analyze", {{"doc", doc}})["code"] == "invalid_schema");
}

TEST_CASE("an overhang is judged from the line between its ends") {
    // Both ends of a beam sink by the same support-free amount would hide; here the chord
    // deflection of a simple span equals the plain one, 5 w L^4 / 384 E I.
    const json doc = beam("W8X31", "steel_a992", 4000.0, json::array({udl("dead", 10.0)}));
    const json row = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}})["results"][0];
    CHECK(row["deflection_from_chord_mm"].get<double>() ==
          doctest::Approx(5.0 * 14.0 * std::pow(4000.0, 4) / (384.0 * 200000.0 * 45785456.816)).epsilon(1e-3));
}

// ---------------------------------------------------------------------------
// second-order analysis against published benchmarks
// ---------------------------------------------------------------------------

TEST_CASE("second-order cantilever matches AISC 360-16 commentary benchmark case 2") {
    // W14x48, 28 ft, 1 kip sideways at the top; base moments without shear deformation.
    json doc = column("W14X48", "steel_a992", 336.0 * kIn, 1.0);
    doc["supports"] = {{{"element_id", "m"}, {"end", "i"},
                        {"restraints", {"ux", "uy", "uz", "rx", "ry", "rz"}}},
                       {{"element_id", "m"}, {"end", "j"}, {"restraints", {"ux"}}}};
    const double axial[] = {100, 150, 200}, moment[] = {469, 598, 848}, tip[] = {1.33, 1.75, 2.56};
    for (int i = 0; i < 3; ++i) {
        doc["load_cases"] = {{{"kind", "dead"}, {"point", {{"p_n", axial[i] * kKip / 1.4}}}},
                             {{"kind", "dead"}, {"gravity", {0, 1, 0}}, {"point", {{"p_n", kKip / 1.4}}}}};
        const json row = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"},
                                                {"second_order", true}})["results"][0];
        // The commentary asks for 3 % on moment and 5 % on deflection.
        CHECK(std::abs(row["moment_nmm"].get<double>()) / (kKip * kIn) ==
              doctest::Approx(moment[i]).epsilon(0.03));
        CHECK(std::abs(row["deflection_mm"].get<double>()) / kIn == doctest::Approx(tip[i]).epsilon(0.05));
    }
}

TEST_CASE("second-order sway portal matches a published frame") {
    // Enercalc 3D verification example 4: 60 ft x 24 ft portal, pinned bases, columns
    // 248 in4 and 13.3 in2, beam 2850 in4 and 24.8 in2. Reference: sway 4.4 then 8.1 in,
    // beam moments 8708 / 2044 then 9078 / 2661 kip-in.
    // The built-up I shapes below have those areas and inertias.
    const double h = 288.0 * kIn, span = 720.0 * kIn, f = kKip / 1.4;
    const char* post = "I261.62x150.362x8.89x22.106";
    const json along_y = {-1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, h, 0, 0, 0, 1};
    json right = kUpright;
    right[7] = span;
    json top = right;  // a short unloaded piece above the joint reads the joint's sway
    top[11] = h;
    auto member = [](const char* id, const char* section, double length, const json& at) {
        return json{{"element_type", "beam"}, {"id", id}, {"section_name", section},
                    {"material", "steel_a992"}, {"length_mm", length}, {"transform", at}};
    };
    const json pinned = {"ux", "uy", "uz", "ry", "rz"}, in_plane = {"ux"};
    json doc = {{"schema", kSchema}, {"units", "mm"},
                {"elements", {member("left", post, h, kUpright), member("right", post, h, right),
                              member("beam", "I678.434x244.135x11.684x17.365", span, along_y),
                              member("mark", post, 25.0, top)}},
                {"supports", {{{"element_id", "left"}, {"end", "i"}, {"restraints", pinned}},
                              {{"element_id", "right"}, {"end", "i"}, {"restraints", pinned}},
                              {{"element_id", "left"}, {"end", "j"}, {"restraints", in_plane}},
                              {{"element_id", "right"}, {"end", "j"}, {"restraints", in_plane}}}}};
    auto load = [f](const char* on, const json& direction, double at, double kips) {
        return json{{"kind", "dead"}, {"gravity", direction}, {"element_ids", {on}},
                    {"point", {{"at_mm", at}, {"p_n", kips * f}}}};
    };
    const json down = {0, 0, -1}, sideways = {0, 1, 0};
    doc["load_cases"] = {load("beam", down, 240.0 * kIn, 60.0), load("right", down, h, 120.0),
                         load("beam", sideways, 0.0, 6.0)};
    auto run = [&doc](bool second_order) {
        const json out = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"},
                                                {"second_order", second_order}});
        json found;
        for (const json& row : out["results"]) found[row["element_id"].get<std::string>()] = row;
        return found;
    };
    const json first = run(false), second = run(true);
    auto kip_in = [](const json& row) { return std::abs(row["moment_nmm"].get<double>()) / (kKip * kIn); };
    auto sway = [](const json& row) { return std::abs(row["deflection_mm"].get<double>()) / kIn; };
    CHECK(kip_in(first["beam"]) == doctest::Approx(8708.0).epsilon(0.01));
    CHECK(kip_in(first["right"]) == doctest::Approx(2044.0).epsilon(0.01));
    CHECK(sway(first["mark"]) == doctest::Approx(4.4).epsilon(0.02));
    CHECK(kip_in(second["beam"]) == doctest::Approx(9078.0).epsilon(0.03));
    CHECK(kip_in(second["right"]) == doctest::Approx(2661.0).epsilon(0.03));
    CHECK(sway(second["mark"]) == doctest::Approx(8.1).epsilon(0.03));
}

TEST_CASE("torsion and grades without a known yield stress are not passes") {
    // A transverse arm at the end of a member twists it.
    json doc = beam("W8X31", "steel_a992", 3000.0, json::array({udl("dead", 0.1)}));
    doc["supports"] = {{{"element_id", "m"}, {"end", "i"},
                        {"restraints", {true, true, true, true, true, true}}}};
    doc["elements"].push_back({{"element_type", "beam"}, {"id", "arm"}, {"section_name", "W8X31"},
                               {"material", "steel_a992"}, {"length_mm", 1000.0},
                               {"transform", {1, 0, 0, 3000, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1}}});
    const json analyzed = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}});
    // Torque = 1.4 x 0.1 N/mm x 1000 mm x 500 mm.
    CHECK(std::abs(analyzed["results"][0]["torsion_nmm"].get<double>()) ==
          doctest::Approx(70000.0).epsilon(1e-6));
    CHECK(names(check_one(doc)["results"][0], "torsion"));
    const json plain = check_one(column("ROUND 25.4", "steel_1018", 500.0, 1000.0))["results"][0];
    CHECK(plain["status"] == "unavailable");
    CHECK(plain["passed"] == false);
}

TEST_CASE("axial force is reported at its largest point along the member") {
    // Fixed at both ends with a load at mid-height: half in tension, half in compression.
    const json all = {true, true, true, true, true, true};
    const json doc = one_member("W8X31", "steel", 4000.0, kUpright, all, all,
                                {{{"kind", "dead"}, {"point", {{"p_n", 1000.0}, {"at_mm", 1000.0}}}}});
    const json row = rpc("struct_analyze", {{"doc", doc}, {"load_combo", "DEAD_ONLY"}})["results"][0];
    CHECK(row["axial_min_n"].get<double>() == doctest::Approx(-1050.0));
    CHECK(row["axial_max_n"].get<double>() == doctest::Approx(350.0));
}

// ---------------------------------------------------------------------------
// cost takeoff (mirrors test_estimate.py; byte-exact arithmetic)
// ---------------------------------------------------------------------------

TEST_CASE("board feet + steel weight + fasteners") {
    StructureDoc doc;
    doc.elements.push_back({"post", "p1", "4x4", "cedar", 8.0 * 304.8, {}});
    CHECK(board_feet(doc.elements.back()) == doctest::Approx(10.6667).epsilon(1e-9));
    doc.elements.push_back({"joist", "j1", "2x10", "lumber", 12.0 * 304.8, {}});
    CHECK(board_feet(doc.elements.back()) == doctest::Approx(20.0).epsilon(1e-9));
    doc.elements.push_back({"beam", "b1", "W8X31", "steel", 10.0 * 304.8, {}});
    CHECK(steel_weight_lbs(doc.elements.back()) == doctest::Approx(310.0).epsilon(1e-9));
    CHECK_THROWS_AS(board_feet(doc.elements.back()), std::invalid_argument);
    StructuralElement bad{"beam", "b2", "W99X999", "steel", 3000.0, {}};
    CHECK_THROWS_AS(steel_weight_lbs(bad), std::invalid_argument);
    CHECK(fastener_count(doc) == 8 + 2 * 10 + 6);
}

TEST_CASE("lumber takeoff in millimetres, by species, and stud walls") {
    StructureDoc doc;
    // 2.4 m of 89x89 is a 4x4: 10.5 board feet. 100x100 once became 6561.
    doc.elements.push_back({"post", "p", "89x89", "cedar", 2400.0, {}});
    CHECK(board_feet(doc.elements[0]) == doctest::Approx(16.0 * 2400.0 / 304.8 / 12.0).epsilon(1e-4));
    doc.elements[0].section_name = "100x100";
    CHECK(board_feet(doc.elements[0]) == doctest::Approx(10.4987).epsilon(1e-4));
    CHECK(!estimate(doc, RateTable{})["line_items"][0].contains("rate_note"));
    doc.elements[0].material = "df_no2";
    json out = estimate(doc, RateTable{});
    CHECK(out["complete"] == true);
    CHECK(out["line_items"][0]["unit"] == "BF");
    CHECK(out["line_items"][0].contains("rate_note"));
    doc.elements[0].element_type = "stud_wall";
    out = estimate(doc, RateTable{});
    CHECK(out["complete"] == false);
    CHECK(out["unestimated_element_ids"][0] == "p");
}

TEST_CASE("struct_estimate mixed doc (oracle byte-parity)") {
    const json out = rpc("struct_estimate", {{"doc", load_fixture("mixed.json")}});
    CHECK(out["currency"] == "USD");
    CHECK(out["rate_table_date"] == "2025, unverified approximate US rates");
    CHECK(out["disclaimer"] == kEstimateDisclaimer);
    REQUIRE(out["line_items"].size() == 4);

    const json& post = out["line_items"][0];
    CHECK(post["quantity"].get<double>() == 10.6667);
    CHECK(post["unit"] == "BF");
    CHECK(post["material_cost"].get<double>() == 48.0);
    CHECK(post["labor_cost"].get<double>() == 85.0);
    CHECK(post["description"] == "Post — 4x4 × 8.00 ft cedar");

    const json& beam = out["line_items"][1];
    CHECK(beam["quantity"].get<double>() == 310.0);
    CHECK(beam["unit"] == "lbs");
    CHECK(beam["material_cost"].get<double>() == 372.0);
    CHECK(beam["labor_hours"].get<double>() == 0.75);
    CHECK(beam["labor_cost"].get<double>() == 63.75);
    CHECK(beam["description"] == "Beam — W8X31 × 10.00 ft steel");

    const json& joist = out["line_items"][2];
    CHECK(joist["quantity"].get<double>() == 20.0);
    CHECK(joist["material_cost"].get<double>() == 90.0);
    CHECK(joist["labor_cost"].get<double>() == 21.25);
    CHECK(joist["description"] == "Joist — 2x10 × 12.00 ft lumber");

    const json& f = out["fastener_line"];
    CHECK(f["quantity"].get<double>() == 54.0);
    CHECK(f["material_cost"].get<double>() == 18.9);
    CHECK(f["description"] == "Structural fasteners — 54 ea (anchor bolts, hangers, screws)");

    CHECK(out["total_material_cost"].get<double>() == 618.9);
    CHECK(out["total_labor_cost"].get<double>() == 191.25);
    CHECK(out["total_cost"].get<double>() == 810.15);
}

TEST_CASE("concrete footing takeoff uses plan area times depth") {
    StructureDoc doc;
    doc.elements.push_back({"footing", "f1", "600x600", "concrete", 200.0, {}});
    const json out = estimate(doc, RateTable{});
    REQUIRE(out["complete"] == true);
    REQUIRE(out["line_items"].size() == 1);
    const double expected_cy = 600.0 * 600.0 * 200.0 /
                               (914.4 * 914.4 * 914.4);
    CHECK(out["line_items"][0]["quantity"].get<double>() ==
          doctest::Approx(expected_cy).epsilon(1e-3));
    CHECK(out["line_items"][0]["material_estimated"] == true);
    RateTable bad_rates;
    bad_rates.concrete_per_cy = -1.0;
    CHECK_THROWS_AS(estimate(doc, bad_rates), std::invalid_argument);
}

// ---------------------------------------------------------------------------
// error envelopes
// ---------------------------------------------------------------------------

TEST_CASE("error envelopes") {
    json result;
    std::string err;
    // Unknown method falls through (the dispatcher routes to the next layer).
    CHECK(!chudware::structural::call("not_a_struct_method", json::object(), result, err));
    // Bad schema.
    result = rpc("struct_analyze", {{"doc", json::object({{"schema", "nope"}})}});
    CHECK(result["code"] == "invalid_schema");
    // Unknown combo.
    result = rpc("struct_analyze",
                 {{"doc", load_fixture("post_axial.json")}, {"load_combo", "NOPE"}});
    CHECK(result["code"] == "unknown_key");
    // Missing doc reference.
    result = rpc("struct_estimate", json::object());
    CHECK(result["code"] == "invalid_schema");
    // Missing file on disk.
    result = rpc("struct_analyze", {{"doc_path", "/nonexistent/structure.json"}});
    CHECK(result["code"] == "solver_error");
    // Zero-length element.
    json bad = load_fixture("post_axial.json");
    bad["elements"][0]["length_mm"] = 0.0;
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    bad = load_fixture("post_axial.json");
    bad["units"] = "m";
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    // Non-finite geometry.
    bad = load_fixture("post_axial.json");
    bad["elements"][0]["length_mm"] = std::numeric_limits<double>::infinity();
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    // Invalid transforms are not silently replaced with identity.
    bad = load_fixture("post_axial.json");
    bad["elements"][0]["transform"] = json::array({1, 0, 0});
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    // Load directions and magnitudes must be physically meaningful.
    bad = load_fixture("cantilever.json");
    bad["load_cases"][0]["gravity"] = json::array({0, 0, 0});
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    bad = load_fixture("cantilever.json");
    bad["load_cases"][0]["point"]["p_n"] = -1.0;
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    // Stable but unexcited studies cannot report reassuring zero demand.
    bad = load_fixture("cantilever.json");
    bad["load_cases"] = json::array();
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
    // Mechanisms are detected from stiffness rank rather than a lucky load residual.
    bad = load_fixture("cantilever.json");
    bad["supports"] = json::array({
        {{"element_id", "beam1"}, {"end", "i"},
         {"restraints", json::array({"ux", "uy", "uz"})}},
    });
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "solver_error");
    // Load stations outside any target member fail before assembly.
    bad = load_fixture("cantilever.json");
    bad["load_cases"][0]["point"]["at_mm"] = 3000.1;
    result = rpc("struct_analyze", {{"doc", bad}});
    CHECK(result["code"] == "invalid_schema");
}
