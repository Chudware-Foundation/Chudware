#include <doctest/doctest.h>
#include "mechanical/mechanical.h"

#include <cmath>
#include <limits>

using namespace chudware::mechanical;
using doctest::Approx;

namespace {
json ply(double angle = 0, double thickness = 1, const char* id = "ud_carbon_epoxy_55") {
    return {{"angle_deg", angle}, {"thickness_mm", thickness}, {"material", id}};
}

json run(const json& input) {
    json result;
    std::string err;
    REQUIRE(call("composite_layup", input, result, err));
    REQUIRE_MESSAGE(result["ok"] == true, result.dump());
    return result;
}
}  // namespace

TEST_CASE("Uniaxial coupon resolves directional stiffness, compression and shear limits") {
    json input = {{"plies", {ply()}}, {"membrane_n_per_mm", {-600, 0, 0}}};
    auto r = run(input);
    CHECK(r["effective"]["Ex_mpa"].get<double>() == Approx(130000));
    CHECK(r["effective"]["Ey_mpa"].get<double>() == Approx(10000));
    CHECK(r["effective"]["Gxy_mpa"].get<double>() == Approx(4500));
    CHECK(r["midplane_strain"][0].get<double>() == Approx(-600. / 130000));
    CHECK(r["max_utilization"].get<double>() == Approx(0.5));
    CHECK(r["critical"]["limit"] == "Xc_mpa");
    CHECK(r["limit_reached"] == false);

    input["plies"] = json::array({ply(90)});
    input["membrane_n_per_mm"] = {80, 0, 0};
    r = run(input);
    CHECK(r["effective"]["Ex_mpa"].get<double>() == Approx(10000));
    CHECK(r["critical"]["limit"] == "Yt_mpa");
    CHECK(r["max_utilization"].get<double>() == Approx(2));
    CHECK(r["limit_reached"] == true);

    input["membrane_n_per_mm"] = {0, 0, -35};
    CHECK(run(input)["critical"]["limit"] == "S12_mpa");
}

TEST_CASE("Off-axis coupon rotates engineering shear with sign and preserves free expansion") {
    for (int sign : {-1, 1}) {
        json input = {{"plies", {ply(45 * sign)}}, {"membrane_n_per_mm", {100, 0, 0}}};
        auto r = run(input);
        const json s = r["plies"][0]["top"]["stress_12_mpa"];
        CHECK(s[0].get<double>() == Approx(50));
        CHECK(s[1].get<double>() == Approx(50));
        CHECK(s[2].get<double>() == Approx(-50 * sign));
        input.erase("membrane_n_per_mm");
        input["delta_t_c"] = 100;
        r = run(input);
        CHECK(r["max_utilization"].get<double>() < 1e-12);
        CHECK(r["midplane_strain"][2].get<double>() == Approx(-0.00305 * sign));
    }
}

TEST_CASE("Bending of homogeneous panel follows +/-6M/h^2 at outer faces") {
    json r = run({{"plies", {ply(0, 0.5), ply(0, 1.5)}}, {"moment_n", {100, 0, 0}}});
    CHECK(r["plies"][0]["bottom"]["stress_12_mpa"][0].get<double>() == Approx(-150));
    CHECK(r["plies"][1]["top"]["stress_12_mpa"][0].get<double>() == Approx(150));
    CHECK(r["critical"]["ply"] == 1);
    CHECK(r["critical"]["face"] == "bottom");
    CHECK(r["D_n_mm"][0][0].get<double>() == Approx(r["A_n_per_mm"][0][0].get<double>() / 3));
}

TEST_CASE("Symmetry removes B, reversing a hybrid layup reverses extension-bending coupling") {
    const auto a = ply(0, 0.25), b = ply(90, 0.25, "ud_eglass_epoxy_55");
    json input = {{"plies", {a, b}}, {"membrane_n_per_mm", {20, 0, 0}}, {"delta_t_c", -50}};
    const auto r = run(input);
    input["plies"] = {b, a};
    const auto flip = run(input);
    CHECK(r["density_g_cm3"].get<double>() == Approx(1.8));
    CHECK(r["mass_kg_m2"].get<double>() == Approx(0.9));
    CHECK(std::abs(r["B_n"][0][0].get<double>()) > 1);
    CHECK(r["curvature_per_mm"][0].get<double>() == Approx(-flip["curvature_per_mm"][0].get<double>()));
    CHECK(r["max_utilization"].get<double>() == Approx(flip["max_utilization"].get<double>()));
    input["plies"] = {a, b, b, a};
    const auto sym = run(input);
    CHECK(std::abs(sym["B_n"][0][0].get<double>()) < 1e-10);
    CHECK(std::abs(sym["curvature_per_mm"][0].get<double>()) < 1e-12);
}

TEST_CASE("Vacuum infusion uses trimmed blank for resin, stock envelope for cloth and separate flange") {
    json p = ply(45, 0.25);
    p["dry_g_m2"] = 300;
    json panel = {{"length_mm", 980},      {"width_mm", 480},       {"trim_mm", 10},
                  {"flange_mm", 50},       {"process", "infusion"}, {"resin", "infusion epoxy"},
                  {"waste_fraction", 0.1}, {"peak_c", 130},         {"tool_limit_c", 110},
                  {"tool_delta_c", 100},   {"tool_cte_ppm_k", 12}};
    auto r = run({{"plies", {p, p}}, {"panel", panel}});
    const auto& m = r.at("manufacturing");
    CHECK(m["blank_mm"] == json({1000, 500}));
    CHECK(m["trimmed_mass_kg"].get<double>() == Approx(0.98 * 0.48 * 0.8));
    CHECK(m["tool"]["within_thermal_rating"] == false);
    CHECK(m["tool"]["free_growth_mm"][0].get<double>() == Approx(1.32));
    CHECK(m["tool"]["width_mm"] == 600);
    const auto stock = m["stock"]["ud_carbon_epoxy_55"][0];
    CHECK(stock["order_m2"].get<double>() == Approx(2 * 1.125 * 1.1));
    CHECK(stock["min_roll_width_mm"].get<double>() == Approx(1500 / std::sqrt(2.)));
    CHECK(m["supplies"].back()["quantity"].get<double>() == Approx(0.11));
    CHECK(m["supplies"].back()["part_search"]["query"] == "infusion epoxy");
    const json cut = r["plies"][0]["cut_polygon_mm"];
    CHECK(cut[0][0].get<double>() == Approx(0));
    CHECK(cut[2][0].get<double>() == Approx(1500 / std::sqrt(2.)));
    panel["process"] = "wet_layup";
    p["angle_deg"] = -45;
    r = run({{"plies", {p}}, {"panel", panel}});
    CHECK(r["plies"][0]["cut_polygon_mm"][0][0].get<double>() == Approx(500 / std::sqrt(2.)));
    CHECK(r["manufacturing"]["supplies"].back()["quantity"].get<double>() == Approx(0.055));
    p["dry_g_m2"] = 450;
    CHECK_THROWS_AS(composite_layup({{"plies", {p}}, {"panel", panel}}), MechError);
    panel["process"] = "prepreg";
    panel.erase("resin");
    r = run({{"plies", {ply(90, 0.25)}}, {"panel", panel}});
    CHECK(r["manufacturing"]["stock"]["ud_carbon_epoxy_55"][0]["areal_g_m2"] == 400);
    CHECK(r["manufacturing"]["supplies"].size() == 4);
    CHECK(r["plies"][0]["stock_envelope_mm"][1].get<double>() == Approx(1000));
}

TEST_CASE("Custom card must be complete, traceable and distinct from registry ids") {
    json card = run({{"plies", {ply(0, 1, "ud_aramid_epoxy_55")}}})["materials"]["ud_aramid_epoxy_55"];
    card.erase("key");
    card.erase("url");
    card["mechanical"]["E1_mpa"] = 81000;
    card["source"] = "test coupon";
    json input = {{"plies", {ply(0, 1, "coupon")}}, {"custom_cards", {{"coupon", card}}}};
    const auto r = run(input);
    CHECK(r["effective"]["Ex_mpa"].get<double>() == Approx(81000));
    CHECK(r["critical"].is_null());
    CHECK(r["materials"]["coupon"]["source"] == "test coupon");
    auto& custom = input["custom_cards"]["coupon"];
    custom["mechanical"]["nu12"] = 20;
    CHECK_THROWS_AS(composite_layup(input), MechError);
    custom = card;
    custom.erase("condition");
    CHECK_THROWS_AS(composite_layup(input), MechError);
    custom = card;
    custom["mechanical"].erase("Xc_mpa");
    CHECK_THROWS_AS(composite_layup(input), MechError);
    input["custom_cards"] = {{"cfrp", card}};
    CHECK_THROWS_AS(composite_layup(input), MechError);
}

TEST_CASE("Bad configurations fail at the RPC boundary instead of silently returning zero stress") {
    json bad = ply();
    bad["angle_deg"] = std::numeric_limits<double>::infinity();
    const json cases[] = {
        {{"plies", json::array()}},
        {{"plies", {ply(0, 0)}}},
        {{"plies", {bad}}},
        {{"plies", {ply(0, 1, "cfrp")}}},
        {{"plies", {ply(0, 1, "unknown")}}},
        {{"plies", {ply()}}, {"membrane_n_per_mm", {10, false, 0}}},
        {{"plies", {ply()}}, {"moment_n", {1, 2}}},
        {{"plies", {ply()}}, {"force_n", 500}},
        {{"plies", {ply()}}, {"panel", {{"process", "wet_layup"}}}},
    };
    for (const auto& input : cases) {
        json r;
        std::string err;
        REQUIRE(call("composite_layup", input, r, err));
        CHECK(r["ok"] == false);
        CHECK(r.contains("error"));
        CHECK_FALSE(r.contains("max_utilization"));
    }
}
