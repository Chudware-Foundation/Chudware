// core/tests/test_industrial.cpp — industrial process sizing (OCCT-free,
// offline): ASME VIII-1 vessel_size and equal-friction duct_size. Every
// expected number is an independent hand calculation written out here from
// the code formula, not a replay of the implementation.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>
#include <algorithm>
#include <string>

#include "piping/duct.h"
#include "piping/vessel.h"

using namespace chudware::piping;
using chudware::pyutil::ojson;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kKsi = 6.894757293168361;  // MPa per ksi
constexpr double kG = 9.80665;

ojson base_vessel() {
    return ojson{{"inner_diameter_mm", 1500.0}, {"tan_tan_length_mm", 3000.0},
                 {"design_pressure_kpa", 1000.0}, {"design_temp_c", 100.0},
                 {"material", "SA-516-70"},     {"corrosion_allowance_mm", 3.0},
                 {"joint_efficiency", 0.85},    {"head_type", "ellipsoidal_2_1"},
                 {"fluid_density_kgm3", 0.0}};
}

// Plain fixed-point Colebrook (independent of the Clamond implementation).
double colebrook(double re, double ed) {
    double x = 1.0 / std::sqrt(0.02);
    for (int i = 0; i < 200; ++i) x = -2.0 * std::log10(ed / 3.7 + 2.51 * x / re);
    return 1.0 / (x * x);
}

const ojson& seg(const ojson& r, const std::string& id) {
    for (const ojson& s : r["segments"]) {
        if (s["id"] == id) return s;
    }
    FAIL("segment " << id << " missing");
    return r;
}

}  // namespace

// ── vessel_size ──────────────────────────────────────────────────────────────

TEST_CASE("vessel: UG-27 shell + UG-32 2:1 head hand calc (ID 1500, 1000 kPa, SA-516-70 @100 C)") {
    const ojson r = vessel_size(base_vessel());
    REQUIRE(r["ok"] == true);
    CHECK(r["code"] == "ASME VIII-1");

    // S(SA-516-70, 100 °C = 212 °F) = 20.0 ksi (II-D 2023 Table 1A: flat to 500 °F).
    const double s = 20.0 * kKsi;
    CHECK(r["material"]["allowable_mpa"].get<double>() == doctest::Approx(s).epsilon(1e-3));
    const double se = s * 0.85;
    const double p = 1.0;               // MPa, no static head (gas service)
    const double r_corr = 750.0 + 3.0;  // corroded inside radius
    const double t_shell = p * r_corr / (se - 0.6 * p) + 3.0;  // ≈ 9.455 mm
    CHECK(r["shell"]["t_required_mm"].get<double>() == doctest::Approx(t_shell).epsilon(0.01));
    CHECK(t_shell == doctest::Approx(9.455).epsilon(0.001));
    CHECK(r["shell"]["t_nominal_mm"].get<double>() == 10.0);  // next standard plate up

    const double d_corr = 1506.0;
    const double t_head = p * d_corr / (2.0 * se - 0.2 * p) + 3.0;  // ≈ 9.427 mm
    CHECK(r["heads"]["t_required_mm"].get<double>() == doctest::Approx(t_head).epsilon(0.01));
    CHECK(r["heads"]["t_nominal_mm"].get<double>() == 10.0);
    CHECK(r["heads"]["depth_mm"].get<double>() == doctest::Approx(375.0));

    // MAWP back-calc with t = 10 − 3 = 7 mm: shell circumferential governs.
    const double mawp_shell = se * 7.0 / (r_corr + 0.6 * 7.0) * 1000.0;  // ≈ 1084 kPa
    const double mawp_head = 2.0 * se * 7.0 / (d_corr + 0.2 * 7.0) * 1000.0;
    CHECK(mawp_shell < mawp_head);
    CHECK(r["governing"] == "shell");
    CHECK(r["mawp_kpa"].get<double>() == doctest::Approx(mawp_shell).epsilon(1e-4));
    CHECK(r["heads"]["mawp_kpa"].get<double>() == doctest::Approx(mawp_head).epsilon(1e-4));

    // UG-99(b): LSR = 1 (20 ksi at both 20 °C and 100 °C).
    CHECK(r["lowest_stress_ratio"].get<double>() == doctest::Approx(1.0));
    CHECK(r["hydrotest_kpa"].get<double>() == doctest::Approx(1.3 * mawp_shell).epsilon(1e-4));

    // Volume: π·0.75²·3 + 2·π·1.5³/24 = 5.30144 + 0.88357 = 6.18501 m³.
    CHECK(r["volume_m3"].get<double>() == doctest::Approx(6.18501).epsilon(1e-4));
    CHECK(r["tan_tan_length_mm"].get<double>() == doctest::Approx(3000.0));

    // Masses: shell ring + heads at 7850 kg/m³; full water adds V·1000.
    const double shell_kg = kPi / 4.0 * (1520.0 * 1520.0 - 1500.0 * 1500.0) * 3000.0 * 1e-9 * 7850.0;
    const double heads_kg = 2.0 * kPi / 24.0 * (1520.0 * 1520.0 * 1520.0 - 1500.0 * 1500.0 * 1500.0) * 1e-9 * 7850.0;
    CHECK(r["mass_empty_kg"].get<double>() == doctest::Approx(shell_kg + heads_kg).epsilon(1e-3));
    CHECK(r["mass_full_water_kg"].get<double>() - r["mass_empty_kg"].get<double>() ==
          doctest::Approx(6185.01).epsilon(1e-3));
    CHECK(r["mass_operating_kg"].get<double>() == doctest::Approx(r["mass_empty_kg"].get<double>()).epsilon(1e-6));
    CHECK(r["warnings"].is_array());
    CHECK(r["next_actions"].is_array());
}

TEST_CASE("vessel: shell thickness of the Hexagon CodeCalc help example") {
    // SA-516 70 at S = 20 ksi, E 0.85, 46 in. ID, 0.125 in. corrosion allowance, 275 psi: 0.3777 in.
    ojson p = base_vessel();
    p["inner_diameter_mm"] = 46 * 25.4;
    p["design_pressure_kpa"] = 275 * 6.894757;
    p["corrosion_allowance_mm"] = 0.125 * 25.4;
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["shell"]["t_pressure_mm"].get<double>() / 25.4 == doctest::Approx(0.3777).epsilon(0.0005).scale(0));
}

TEST_CASE("vessel: volume_m3 solves the tan-tan length") {
    ojson p = base_vessel();
    p.erase("tan_tan_length_mm");
    p["volume_m3"] = 6.18501;
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["tan_tan_length_mm"].get<double>() == doctest::Approx(3000.0).epsilon(1e-4));
    CHECK(r["volume_m3"].get<double>() == doctest::Approx(6.18501).epsilon(1e-5));

    p["volume_m3"] = 0.5;  // two heads alone hold 0.884 m³
    CHECK(vessel_size(p)["reason"] == "volume_too_small_for_diameter");
    p["tan_tan_length_mm"] = 3000.0;
    CHECK(vessel_size(p)["reason"] == "conflicting_length");
}

TEST_CASE("vessel: UG-22 static head of a full vertical vessel enters the calc pressure") {
    ojson p = base_vessel();
    p["fluid_density_kgm3"] = 1000.0;
    p["fill_fraction"] = 0.5;
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    // Height = 3000 + 2·375 = 3750 mm → 1000·9.80665·3.75 Pa.
    const double static_kpa = 1000.0 * kG * 3.75 / 1000.0;
    CHECK(r["design"]["static_head_kpa"].get<double>() == doctest::Approx(static_kpa).epsilon(1e-4));
    const double se = 20.0 * kKsi * 0.85;
    const double pc = (1000.0 + static_kpa) / 1000.0;
    CHECK(r["shell"]["t_pressure_mm"].get<double>() ==
          doctest::Approx(pc * 753.0 / (se - 0.6 * pc)).epsilon(1e-3));
    // MAWP is reported at the top: component MAWP minus the static head.
    const double mawp_shell = se * 7.0 / (753.0 + 4.2) * 1000.0 - static_kpa;
    CHECK(r["mawp_kpa"].get<double>() == doctest::Approx(mawp_shell).epsilon(1e-4));
    // Operating mass at 50 % fill.
    CHECK(r["mass_operating_kg"].get<double>() - r["mass_empty_kg"].get<double>() ==
          doctest::Approx(0.5 * 6185.01).epsilon(1e-3));
    // Horizontal: liquid height is the ID.
    p["orientation"] = "horizontal";
    CHECK(vessel_size(p)["design"]["static_head_kpa"].get<double>() ==
          doctest::Approx(1000.0 * kG * 1.5 / 1000.0).epsilon(1e-4));
}

TEST_CASE("vessel: stainless interpolation, hydrotest stress ratio, head types") {
    ojson p = base_vessel();
    p["material"] = "SA-240 TP304";
    p["design_temp_c"] = 200.0;  // 392 °F: between 300 °F (15.0) and 400 °F (13.8)
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["material"]["name"] == "SA-240-304");
    const double s_ksi = 15.0 + (392.0 - 300.0) / 100.0 * (13.8 - 15.0);
    CHECK(r["material"]["allowable_mpa"].get<double>() == doctest::Approx(s_ksi * kKsi).epsilon(1e-3));
    CHECK(r["lowest_stress_ratio"].get<double>() == doctest::Approx(20.0 / s_ksi).epsilon(1e-3));
    CHECK(r["hydrotest_kpa"].get<double>() ==
          doctest::Approx(1.3 * r["mawp_kpa"].get<double>() * 20.0 / s_ksi).epsilon(1e-3));

    // Hemispherical heads need about half the ellipsoidal thickness.
    p = base_vessel();
    p["head_type"] = "hemispherical";
    const ojson h = vessel_size(p);
    REQUIRE(h["ok"] == true);
    const double se = 20.0 * kKsi * 0.85;
    CHECK(h["heads"]["t_pressure_mm"].get<double>() == doctest::Approx(1.0 * 753.0 / (2.0 * se - 0.2)).epsilon(1e-3));
    CHECK(h["heads"]["depth_mm"].get<double>() == doctest::Approx(750.0));

    p["head_type"] = "torispherical";
    const ojson t = vessel_size(p);
    REQUIRE(t["ok"] == true);
    CHECK(t["heads"]["t_pressure_mm"].get<double>() ==
          doctest::Approx(0.885 * 1.0 * 1506.0 / (se - 0.1)).epsilon(1e-3));
    CHECK(t["heads"]["depth_mm"].get<double>() == doctest::Approx(0.16934 * 1500.0).epsilon(1e-3));
}

TEST_CASE("vessel: a wide low-pressure head stays out of the thin-head buckling range") {
    // 3 m across at 200 kPa: UG-32 alone asks for 2.18 mm, t/L = 0.0008. Appendix 1-4(f) governs
    // below 0.002, so the corroded head must be 0.002 * 0.9 * 3006 = 5.41 mm for a 2:1 head.
    ojson p = base_vessel();
    p["inner_diameter_mm"] = 3000.0;
    p["tan_tan_length_mm"] = 6000.0;
    p["design_pressure_kpa"] = 200.0;
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK((r["heads"]["t_nominal_mm"].get<double>() - 3.0) / (0.9 * 3006.0) >= 0.002);
    p["head_type"] = "torispherical";
    CHECK((vessel_size(p)["heads"]["t_nominal_mm"].get<double>() - 3.0) / 3006.0 >= 0.002);
}

TEST_CASE("vessel: refusals name the problem") {
    ojson p = base_vessel();
    p["material"] = "unobtainium";
    ojson r = vessel_size(p);
    CHECK(r["ok"] == false);
    CHECK(r["reason"] == "unknown_material");
    CHECK(r["hint"].get<std::string>().find("SA-516-70") != std::string::npos);

    p = base_vessel();
    p["design_temp_c"] = 600.0;  // SA-516-70 table ends at 1000 °F (538 °C)
    CHECK(vessel_size(p)["reason"] == "temperature_above_table");
    p["design_temp_c"] = -50.0;
    CHECK(vessel_size(p)["reason"] == "temperature_below_table");

    p = base_vessel();
    p["design_pressure_kpa"] = 60000.0;  // 60 MPa > 0.385SE ≈ 45 MPa
    CHECK(vessel_size(p)["reason"] == "thick_wall_beyond_ug27");
    p["design_pressure_kpa"] = -50.0;
    CHECK(vessel_size(p)["reason"] == "negative_design_pressure");

    p = base_vessel();
    p["head_type"] = "conical";
    CHECK(vessel_size(p)["reason"] == "unknown_head_type");
    p = base_vessel();
    p.erase("tan_tan_length_mm");
    CHECK(vessel_size(p)["reason"] == "missing_length");
}

// ── external pressure (VIII-2 4.4) ───────────────────────────────────────────

namespace {

ojson vacuum_vessel() {
    return ojson{{"inner_diameter_mm", 1000.0}, {"tan_tan_length_mm", 3000.0},
                 {"design_pressure_kpa", 350.0},  {"external_pressure_kpa", 101.3},
                 {"design_temp_c", 20.0},         {"corrosion_allowance_mm", 0.0},
                 {"joint_efficiency", 1.0},       {"fluid_density_kgm3", 0.0}};
}

}  // namespace

TEST_CASE("vessel: full vacuum upsizes the shell by 4.4.5.1 (ID 1000, L = 3166.7 mm)") {
    ojson p = vacuum_vessel();
    p["external_code"] = "VIII-2";
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    const ojson& ex = r["external"];
    // L = tan-tan + 1/3 of each 250 mm head depth.
    CHECK(ex["unsupported_length_mm"].get<double>() == doctest::Approx(3166.67).epsilon(1e-5));
    // Room-temperature SA-516-70: Sy = 38 ksi, TM-1 E = 29.2e6 psi.
    CHECK(ex["yield_mpa"].get<double>() == doctest::Approx(38.0 * kKsi).epsilon(1e-4));
    // Internal 350 kPa needs only UG-16 → 3 mm plate; 3 mm carries 30.5 kPa,
    // 4 mm 62.9 kPa, 5 mm 110.3 kPa ≥ 101.3 (Mx = 63.02, Ch = 1.12·Mx^-1.058,
    // Fhe = 1.6·Ch·E·t/Do = 22.29 MPa elastic, FS = 2.0, Pa = 2·Fha·t/Do).
    CHECK(ex["shell"]["t_internal_mm"].get<double>() == 3.0);
    CHECK(r["shell"]["t_nominal_mm"].get<double>() == 5.0);
    CHECK(ex["shell"]["governed_by_external"] == true);
    CHECK(ex["shell"]["mx"].get<double>() == doctest::Approx(63.019).epsilon(1e-4));
    CHECK(ex["shell"]["elastic_buckling_stress_mpa"].get<double>() == doctest::Approx(22.29).epsilon(1e-3));
    CHECK(ex["shell"]["design_factor"].get<double>() == doctest::Approx(2.0));
    CHECK(ex["shell"]["allowable_kpa"].get<double>() == doctest::Approx(110.33).epsilon(1e-4));
    // 2:1 head as a sphere of Ro = 0.9·Do: 3 mm already carries 165.8 kPa.
    CHECK(r["heads"]["t_nominal_mm"].get<double>() == 3.0);
    CHECK(ex["heads"]["allowable_kpa"].get<double>() == doctest::Approx(165.78).epsilon(1e-4));
    CHECK(ex["mawp_external_kpa"].get<double>() == doctest::Approx(110.33).epsilon(1e-4));
    CHECK(ex["governing"] == "shell");
    // The upsized shell feeds the internal MAWP: 5 mm on R = 500 at S = 20 ksi.
    const double s = 20.0 * kKsi;
    CHECK(r["shell"]["mawp_kpa"].get<double>() ==
          doctest::Approx(std::min(s * 5.0 / (500.0 + 3.0), 2.0 * s * 5.0 / (500.0 - 2.0)) * 1000.0).epsilon(1e-5));
}

TEST_CASE("vessel: stiffening rings shorten L; hot vacuum needs material data") {
    ojson p = vacuum_vessel();
    p["external_code"] = "VIII-2";
    p["stiffener_spacing_mm"] = 1000.0;
    ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["shell"]["t_nominal_mm"].get<double>() == 3.0);  // 103.2 kPa at L = 1000
    CHECK(r["external"]["shell"]["allowable_kpa"].get<double>() == doctest::Approx(103.23).epsilon(1e-4));
    CHECK(r["external"]["unsupported_length_basis"] == "stiffener_spacing_mm");

    p = vacuum_vessel();
    p["design_temp_c"] = 150.0;
    CHECK(vessel_size(p)["reason"] == "external_pressure_needs_material_data");
    p["yield_mpa"] = 230.0;
    CHECK(vessel_size(p)["reason"] == "invalid_material_override");
    p["elastic_modulus_mpa"] = 195000.0;
    r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["external"]["yield_mpa"].get<double>() == 230.0);

    p = vacuum_vessel();
    p["design_pressure_kpa"] = 0.0;  // vacuum-only service is allowed
    CHECK(vessel_size(p)["ok"] == true);
    p.erase("external_pressure_kpa");
    CHECK(vessel_size(p)["reason"] == "invalid_design_pressure");
}

// ── UG-28 (the default external-pressure method) ─────────────────────────────

TEST_CASE("vessel: UG-28 full vacuum needs 6 mm where VIII-2 4.4 takes 5 mm") {
    const ojson r = vessel_size(vacuum_vessel());
    REQUIRE(r["ok"] == true);
    const ojson& ex = r["external"];
    CHECK(ex["code"] == "ASME VIII-1 UG-28 / UG-33");
    // Do/t = 1012/6, L/Do = 3166.7/1012: the short-shell strain governs,
    // A = 1.30(t/Do)^1.5 / (L/Do - 0.45(t/Do)^0.5) = 1.918e-4; B = A·E/2;
    // Pa = 4B/(3·Do/t) = 152.6 kPa. 5 mm gives only 96.9 kPa < 101.3.
    CHECK(r["shell"]["t_nominal_mm"].get<double>() == 6.0);
    CHECK(ex["shell"]["factor_a"].get<double>() == doctest::Approx(1.918e-4).epsilon(1e-3));
    CHECK(ex["shell"]["allowable_kpa"].get<double>() == doctest::Approx(152.61).epsilon(1e-4));
    CHECK(ex["shell"]["division_2_4_4_allowable_kpa"].get<double>() > 152.61);
    // 2:1 head as a sphere of Ro = 0.9·Do: A = 0.125/(Ro/t), Pa = B/(Ro/t) = 138.2 kPa.
    CHECK(r["heads"]["t_nominal_mm"].get<double>() == 3.0);
    CHECK(ex["heads"]["factor_a"].get<double>() == doctest::Approx(4.142e-4).epsilon(1e-3));
    CHECK(ex["heads"]["allowable_kpa"].get<double>() == doctest::Approx(138.15).epsilon(1e-4));
    CHECK(ex["governing"] == "heads");

    ojson p = vacuum_vessel();
    p["stiffener_spacing_mm"] = 1000.0;  // 3 mm: 87.4 kPa; 4 mm: 179.6 kPa
    const ojson rs = vessel_size(p);
    REQUIRE(rs["ok"] == true);
    CHECK(rs["shell"]["t_nominal_mm"].get<double>() == 4.0);
    CHECK(rs["external"]["shell"]["allowable_kpa"].get<double>() == doctest::Approx(179.60).epsilon(1e-4));
}

TEST_CASE("vessel: UG-28 off the chart's straight line needs factor_b_chart") {
    ojson p = vacuum_vessel();  // a short stub: A·E far above 0.55·Sy
    p["inner_diameter_mm"] = 200.0;
    p["tan_tan_length_mm"] = 100.0;
    CHECK(vessel_size(p)["reason"] == "external_pressure_needs_factor_b_chart");
    p["factor_b_chart"] = ojson::array({ojson::array({1e-4, 10.0}), ojson::array({1e-3, 80.0}),
                                        ojson::array({1e-2, 120.0})});
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    const ojson& ex = r["external"];
    // A = 3.853e-3 between the 1e-3 and 1e-2 points: B = 80·1.5^(log(3.853)/log 10) = 101.45.
    CHECK(ex["shell"]["factor_a"].get<double>() == doctest::Approx(3.8531e-3).epsilon(1e-4));
    CHECK(ex["shell"]["factor_b_mpa"].get<double>() == doctest::Approx(101.449).epsilon(1e-4));
    CHECK(ex["shell"]["allowable_kpa"].get<double>() == doctest::Approx(1969.88).epsilon(1e-4));
    CHECK(ex["shell"]["factor_b_source"] == "factor_b_chart");
    CHECK(ex["heads"]["factor_b_mpa"].get<double>() == doctest::Approx(90.565).epsilon(1e-4));
    CHECK(ex["heads"]["allowable_kpa"].get<double>() == doctest::Approx(1465.45).epsilon(1e-4));

    p["factor_b_chart"] = ojson::array({ojson::array({1e-3, 80.0}), ojson::array({1e-4, 10.0})});
    CHECK(vessel_size(p)["reason"] == "invalid_factor_b_chart");
    p["factor_b_chart"] = ojson::array({ojson::array({1e-4, 10.0}), ojson::array({1e-3, 80.0})});
    p["external_code"] = "VIII-2";
    CHECK(vessel_size(p)["reason"] == "invalid_factor_b_chart");
    p.erase("factor_b_chart");
    p["external_code"] = "VIII-3";
    CHECK(vessel_size(p)["reason"] == "invalid_external_code");
}

// ── nozzles (UG-37 / UG-45) ──────────────────────────────────────────────────

TEST_CASE("vessel: 8 in. Sch 40 nozzle in the 10 mm shell fails UG-37 and gets a pad") {
    ojson p = base_vessel();
    p["nozzles"] = ojson::array({ojson{{"name", "N1"}, {"outside_diameter_mm", 219.1},
                                       {"wall_mm", 8.18}, {"nozzle_weld_leg_mm", 6.0}}});
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    REQUIRE(r["shell"]["t_nominal_mm"].get<double>() == 10.0);
    const ojson& n = r["nozzles"][0];
    // d = 219.1 − 2·8.18 + 2·3 = 208.74; tr = PR/(S − 0.6P) at E = 1, R = 753;
    // trn = P·(d/2)/(S − 0.6P); t = 7, tn = 5.18.
    const double s = 20.0 * kKsi;
    const double tr = 1.0 * 753.0 / (s - 0.6);
    const double trn = 1.0 * 104.37 / (s - 0.6);
    const double d = 208.74, t = 7.0, tn = 5.18;
    CHECK(n["opening_diameter_mm"].get<double>() == doctest::Approx(d));
    CHECK(n["tr_mm"].get<double>() == doctest::Approx(tr).epsilon(1e-4));
    CHECK(n["area_required_mm2"].get<double>() == doctest::Approx(d * tr).epsilon(1e-4));
    const double a1 = std::max(d * (t - tr), 2.0 * (t + tn) * (t - tr));
    const double a2 = std::min(5.0 * (tn - trn) * t, 5.0 * (tn - trn) * tn);
    CHECK(n["area_available_mm2"]["A1_shell"].get<double>() == doctest::Approx(a1).epsilon(1e-3));
    CHECK(n["area_available_mm2"]["A2_neck"].get<double>() == doctest::Approx(a2).epsilon(1e-3));
    CHECK(n["area_available_mm2"]["A41_nozzle_weld"].get<double>() == doctest::Approx(36.0));
    CHECK(n["reinforcement_ok"] == false);  // 466.8 < 1144.8 mm²
    // UG-45: tb = min(Table UG-45, tr) = min(0.875·8.18 = 7.16, 5.48) + CA = 8.48 mm > 8.18 mm wall.
    CHECK(n["neck"]["t_required_ug45_mm"].get<double>() == doctest::Approx(tr + 3.0).epsilon(1e-4));
    CHECK(n["neck"]["ok"] == false);
    CHECK(n["ok"] == false);
    CHECK(r["nozzles_ok"] == false);
    // Thinnest standard pad of diameter 2d that closes the area: 4 mm.
    CHECK(n["suggested_pad"]["pad_outside_diameter_mm"].get<double>() == doctest::Approx(417.0));
    CHECK(n["suggested_pad"]["pad_thickness_mm"].get<double>() == 4.0);
}

TEST_CASE("vessel: a padded Sch 80 nozzle passes; small openings are UG-36(c)(3) exempt") {
    ojson p = base_vessel();
    p["nozzles"] = ojson::array(
        {ojson{{"outside_diameter_mm", 219.1}, {"wall_mm", 12.7}, {"pad_outside_diameter_mm", 380.0},
               {"pad_thickness_mm", 10.0}, {"nozzle_weld_leg_mm", 8.0}, {"pad_weld_leg_mm", 8.0}},
         ojson{{"name", "drain"}, {"outside_diameter_mm", 60.3}, {"wall_mm", 11.07}, {"location", "head"}}});
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    const ojson& n = r["nozzles"][0];
    CHECK(n["name"] == "N1");
    // A5 = (Dp − d − 2tn)·te with d = 199.7, tn = 9.7 → (380 − 199.7 − 19.4)·10
    // (inside the 2·max(d, Rn + tn + t) = 399.4 mm reinforcement limit).
    CHECK(n["area_available_mm2"]["A5_pad"].get<double>() == doctest::Approx((380.0 - 199.7 - 19.4) * 10.0));
    CHECK(n["area_available_mm2"]["A42_pad_weld"].get<double>() == doctest::Approx(64.0));
    CHECK(n["reinforcement_ok"] == true);
    CHECK(n["neck"]["ok"] == true);
    const ojson& drain = r["nozzles"][1];
    CHECK(drain["ug36_c3_exempt"] == true);  // d = 44.16 mm ≤ 89 mm in a 10 mm head
    // UG-45 on the head: tr (K1 = 0.9 sphere) is 4.92 mm, so Table UG-45 governs for 2 in. pipe:
    // 0.875 of the 3.91 mm standard wall, plus CA.
    CHECK(drain["neck"]["t_required_ug45_mm"].get<double>() ==
          doctest::Approx(0.875 * 3.91 + 3.0).epsilon(1e-4));
    CHECK(drain["location"] == "head");
    CHECK(r["nozzles_ok"] == true);

    p["nozzles"] = ojson::array({ojson{{"outside_diameter_mm", 219.1}}});
    CHECK(vessel_size(p)["reason"] == "invalid_nozzle");
    p["nozzles"] = ojson::array({ojson{{"outside_diameter_mm", 219.1}, {"wall_mm", 8.18},
                                       {"pad_thickness_mm", 10.0}}});
    CHECK(vessel_size(p)["reason"] == "invalid_nozzle");
}

// ── duct_size ────────────────────────────────────────────────────────────────

TEST_CASE("duct: 1 m3/s at 1 Pa/m matches the equal-friction chart") {
    const ojson r = duct_size(ojson{
        {"segments", ojson::array({ojson{{"id", "main"}, {"airflow_m3s", 1.0}, {"length_m", 10.0}}})}});
    REQUIRE(r["ok"] == true);
    const ojson& s = r["segments"][0];
    // ASHRAE friction chart (galvanized, ε 0.09 mm, 20 °C): 1000 L/s at
    // 1 Pa/m reads ≈ 440 mm and ≈ 6.5 m/s.
    const double d_exact = s["diameter_exact_mm"].get<double>();
    CHECK(d_exact == doctest::Approx(440.0).epsilon(0.05));
    const double v_exact = 1.0 / (kPi * std::pow(d_exact / 1000.0, 2) / 4.0);
    CHECK(v_exact == doctest::Approx(6.5).epsilon(0.05));
    // Snapped up to the R20 series: Ø450, friction below target.
    CHECK(s["diameter_mm"].get<double>() == 450.0);
    CHECK(s["velocity_ms"].get<double>() == doctest::Approx(1.0 / (kPi * 0.45 * 0.45 / 4.0)).epsilon(1e-3));
    CHECK(s["friction_rate_pa_per_m"].get<double>() <= 1.0);
    // Independent Colebrook check of the reported friction factor.
    const double rho = r["air"]["density_kgm3"].get<double>();
    const double mu = r["air"]["viscosity_pas"].get<double>();
    CHECK(rho == doctest::Approx(1.204).epsilon(2e-3));
    const double v = 1.0 / (kPi * 0.45 * 0.45 / 4.0);
    const double re = rho * v * 0.45 / mu;
    const double fd = colebrook(re, 0.09 / 450.0);
    CHECK(s["friction_factor"].get<double>() == doctest::Approx(fd).epsilon(2e-3));
    CHECK(s["dp_friction_pa"].get<double>() == doctest::Approx(fd * 10.0 / 0.45 * 0.5 * rho * v * v).epsilon(2e-3));
    CHECK(r["critical_path"] == ojson::array({"main"}));
    CHECK(r["fan_static_pa"].get<double>() == doctest::Approx(s["dp_total_pa"].get<double>()).epsilon(1e-3));
}

TEST_CASE("duct: velocity cap upsizes along the round series") {
    const ojson r = duct_size(ojson{
        {"max_velocity_ms", 5.0},
        {"segments", ojson::array({ojson{{"id", "main"}, {"airflow_m3s", 1.0}, {"length_m", 10.0}}})}});
    REQUIRE(r["ok"] == true);
    const ojson& s = r["segments"][0];
    CHECK(s["diameter_mm"].get<double>() == 560.0);  // Ø500 runs 5.09 m/s
    CHECK(s["upsized_for_velocity"] == true);
    CHECK(s["velocity_ms"].get<double>() <= 5.0);
    CHECK(r["warnings"].size() >= 1);
}

TEST_CASE("duct: Huebscher equivalent diameter identities") {
    // Square: De = 1.30·a^1.25/(2a)^0.25 = 1.30/2^0.25 · a.
    CHECK(huebscher_de(400.0, 400.0) == doctest::Approx(1.30 / std::pow(2.0, 0.25) * 400.0));
    // ASHRAE table: 600×300 → 457 mm.
    CHECK(huebscher_de(600.0, 300.0) == doctest::Approx(457.0).epsilon(0.002));
    CHECK(huebscher_de(300.0, 600.0) == doctest::Approx(huebscher_de(600.0, 300.0)));

    const ojson r = duct_size(ojson{{"segments", ojson::array({ojson{{"id", "r"},
                                                                     {"airflow_m3s", 1.0},
                                                                     {"length_m", 10.0},
                                                                     {"shape", "rect"},
                                                                     {"aspect_ratio", 2.0}}})}});
    REQUIRE(r["ok"] == true);
    const ojson& s = r["segments"][0];
    const double w = s["width_mm"].get<double>(), h = s["height_mm"].get<double>();
    CHECK(std::fmod(w, 50.0) == 0.0);
    CHECK(std::fmod(h, 50.0) == 0.0);
    CHECK(s["equivalent_diameter_mm"].get<double>() == doctest::Approx(huebscher_de(w, h)).epsilon(1e-3));
    CHECK(s["equivalent_diameter_mm"].get<double>() >= s["diameter_exact_mm"].get<double>());
    CHECK(s["velocity_ms"].get<double>() == doctest::Approx(1.0 / (w * h * 1e-6)).epsilon(1e-3));
    CHECK(s["friction_rate_pa_per_m"].get<double>() <= 1.0 + 1e-9);
}

TEST_CASE("duct: 3-segment tree critical path and fan static pressure") {
    const ojson r = duct_size(ojson{
        {"segments", ojson::array({
                         ojson{{"id", "main"}, {"airflow_m3s", 2.0}, {"length_m", 20.0}, {"k_fittings", 1.0}},
                         ojson{{"id", "a"}, {"parent", "main"}, {"airflow_m3s", 1.2}, {"length_m", 15.0},
                               {"k_fittings", 0.5}},
                         ojson{{"id", "b"}, {"parent", "main"}, {"airflow_m3s", 0.8}, {"length_m", 30.0},
                               {"k_fittings", 2.0}},
                     })}});
    REQUIRE(r["ok"] == true);
    const double rho = r["air"]["density_kgm3"].get<double>();
    double totals[3];
    int i = 0;
    for (const char* id : {"main", "a", "b"}) {
        const ojson& s = seg(r, id);
        const double v = s["velocity_ms"].get<double>();
        const double k = id == std::string("main") ? 1.0 : (id == std::string("a") ? 0.5 : 2.0);
        // Fitting loss k·½ρv², friction = rate · length, total = sum.
        CHECK(s["dp_fittings_pa"].get<double>() == doctest::Approx(k * 0.5 * rho * v * v).epsilon(2e-3));
        CHECK(s["dp_friction_pa"].get<double>() ==
              doctest::Approx(s["friction_rate_pa_per_m"].get<double>() * s["length_m"].get<double>()).epsilon(2e-3));
        totals[i] = s["dp_friction_pa"].get<double>() + s["dp_fittings_pa"].get<double>();
        CHECK(s["dp_total_pa"].get<double>() == doctest::Approx(totals[i]).epsilon(1e-3));
        CHECK(v <= 10.0);
        ++i;
    }
    const bool b_critical = totals[2] > totals[1];
    const double fan = totals[0] + std::max(totals[1], totals[2]);
    CHECK(r["fan_static_pa"].get<double>() == doctest::Approx(fan).epsilon(1e-3));
    CHECK(r["critical_path"] == ojson::array({"main", b_critical ? "b" : "a"}));
    CHECK(seg(r, "a")["path_pa"].get<double>() == doctest::Approx(totals[0] + totals[1]).epsilon(1e-3));
    CHECK(seg(r, "main")["children"].size() == 2);
}

TEST_CASE("duct: refusals for bad trees") {
    auto one = [](const char* id, const char* parent) {
        ojson s{{"id", id}, {"airflow_m3s", 0.5}, {"length_m", 5.0}};
        if (parent != nullptr) s["parent"] = parent;
        return s;
    };
    ojson r = duct_size(ojson{{"segments", ojson::array({one("a", nullptr), one("b", "ghost")})}});
    CHECK(r["ok"] == false);
    CHECK(r["reason"] == "unknown_parent");
    CHECK(r["hint"].get<std::string>().find("ghost") != std::string::npos);

    r = duct_size(ojson{{"segments", ojson::array({one("a", "c"), one("b", "a"), one("c", "b")})}});
    CHECK(r["reason"] == "cycle_detected");

    r = duct_size(ojson{{"segments", ojson::array({one("a", nullptr), one("a", nullptr)})}});
    CHECK(r["reason"] == "duplicate_segment_id");

    r = duct_size(ojson{{"method", "static_regain"}, {"segments", ojson::array({one("a", nullptr)})}});
    CHECK(r["reason"] == "unsupported_method");
}

TEST_CASE("vessel: UG-28 worked examples") {
    // Slides of an API-510 course: Do 40 in, t 1.25 in, L 70 in, B read as 13 000 psi: Pa 541.66 psi,
    // A about 0.0045; Do 54, t 1.123, L 98, B 15 000: 416.66 psi, A about 0.0022. The corrosion
    // allowance brings a standard plate to the wall of the example.
    struct Ex { double od, t, l, plate, pe, a, b, pa; };
    for (const Ex& x : {Ex{40, 1.25, 70, 32, 3700, 0.0045, 13000, 541.66},
                        Ex{54, 1.123, 98, 30, 2850, 0.0022, 15000, 416.66}}) {
        ojson p = {{"inner_diameter_mm", x.od * 25.4 - 2 * x.plate}, {"tan_tan_length_mm", 2000.0},
                   {"stiffener_spacing_mm", x.l * 25.4}, {"design_pressure_kpa", 0.0},
                   {"external_pressure_kpa", x.pe}, {"corrosion_allowance_mm", x.plate - x.t * 25.4},
                   {"material", "SA-516-70"}, {"design_temp_c", 38.0}, {"yield_mpa", 206.8},
                   {"elastic_modulus_mpa", 193000.0}, {"head_type", "hemispherical"},
                   {"factor_b_chart", {{x.a * 0.2, x.b * 0.999 * 0.006894757}, {x.a * 5, x.b * 0.006894757}}}};
        const ojson r = vessel_size(p);
        REQUIRE(r["ok"] == true);
        const ojson& s = r["external"]["shell"];
        REQUIRE(s["t_nominal_mm"].get<double>() == x.plate);
        CHECK(s["factor_a"].get<double>() == doctest::Approx(x.a).epsilon(0.05));
        CHECK(s["allowable_kpa"].get<double>() / 6.894757 == doctest::Approx(x.pa).epsilon(0.004));
    }
}

TEST_CASE("vessel: UG-45 neck wall of a vacuum-only vessel") {
    // tb2 = 0.1013 MPa * 4000 mm / (138 - 0.6 * 0.1013) = 2.94 mm, above the UG-16 minimum of 1.5 mm
    // and below Table UG-45 (0.875 * 3.38 = 2.96 mm for DN 25). It does not depend on internal pressure.
    for (const double p_kpa : {0.0, 10.0}) {
        const ojson r = vessel_size({{"inner_diameter_mm", 8000}, {"tan_tan_length_mm", 8000},
                                     {"design_pressure_kpa", p_kpa}, {"external_pressure_kpa", 101.3},
                                     {"corrosion_allowance_mm", 0}, {"joint_efficiency", 1},
                                     {"fluid_density_kgm3", 0},
                                     {"nozzles", {{{"outside_diameter_mm", 33.4}, {"wall_mm", 2.2},
                                                   {"location", "shell"}}}}});
        REQUIRE(r["ok"] == true);
        const ojson n = r["nozzles"][0];
        CHECK(n["neck"]["t_required_ug45_mm"].get<double>() == doctest::Approx(2.938).epsilon(0.002));
        CHECK(n["neck"]["ok"] == false);
        CHECK(n["ok"] == false);
    }
}

TEST_CASE("vessel: published nozzle examples, UG-45 table wall and vacuum reinforcement") {
    // High-pressure suction scrubber report (umeshg789.github.io), nozzle N1: tr 36.43, trn 5.92 mm,
    // A 8620.1 mm2, UG-45 neck 0.875·9.27 + 3.2 = 11.31 mm.
    ojson p = {{"inner_diameter_mm", 1450.0}, {"design_pressure_kpa", 8500.0 * 20.0 * kKsi / 175.0},
               {"tan_tan_length_mm", 4000.0}, {"material", "SA-516-70"}, {"corrosion_allowance_mm", 3.2},
               {"joint_efficiency", 1.0}, {"fluid_density_kgm3", 1e-6},
               {"nozzles", {{{"outside_diameter_mm", 273.1}, {"wall_mm", 21.44}}}}};
    ojson n = vessel_size(p)["nozzles"][0];
    CHECK(n["tr_mm"].get<double>() == doctest::Approx(36.43).epsilon(5e-4));
    CHECK(n["trn_mm"].get<double>() == doctest::Approx(5.92).epsilon(5e-4));
    CHECK(n["area_required_mm2"].get<double>() == doctest::Approx(8620.1).epsilon(5e-4));
    CHECK(n["neck"]["t_required_ug45_mm"].get<double>() == doctest::Approx(11.31).epsilon(5e-4));
    CHECK(n["neck"]["ok"] == true);

    // A vacuum-only vessel: internal pressure asks for almost nothing, but UG-37(d)(1) wants half of
    // d times the wall that buckling needs, 0.5·d·tr.
    p = {{"inner_diameter_mm", 1500.0}, {"design_pressure_kpa", 0.0}, {"external_pressure_kpa", 101.3},
         {"tan_tan_length_mm", 3000.0}, {"material", "SA-516-70"}, {"corrosion_allowance_mm", 1.0},
         {"nozzles", {{{"outside_diameter_mm", 219.1}, {"wall_mm", 8.18}}}}};
    const ojson r = vessel_size(p);
    REQUIRE(r["ok"] == true);
    n = r["nozzles"][0];
    // tr from Pa = 2AE/(3 Do/t) with A = 1.30 (t/Do)^1.5 / (L/Do - 0.45 (t/Do)^0.5).
    const double t = n["external"]["tr_mm"], od = 1500.0 + 2 * (t + 1.0), l = 3000.0 + 2.0 * 375.0 / 3.0;
    const double a = 1.30 * std::pow(t / od, 1.5) / (l / od - 0.45 * std::sqrt(t / od));
    CHECK(2 * a * 29.2e3 * kKsi / (3 * od / t) * 1000 == doctest::Approx(101.3).epsilon(2e-3));
    CHECK(n["external"]["area_required_mm2"].get<double>() ==
          doctest::Approx(0.5 * n["opening_diameter_mm"].get<double>() * t).epsilon(1e-3));
    CHECK(n["reinforcement_ok"] == false);
    CHECK(r["nozzles_ok"] == false);
}

TEST_CASE("duct: thinner air at altitude") {
    ojson p = {{"altitude_m", 1500.0}, {"segments", {{{"id", "a"}, {"airflow_m3s", 1.0}, {"length_m", 10.0}}}}};
    ojson r = duct_size(p);
    REQUIRE(r["ok"] == true);
    CHECK(r["air"]["pressure_kpa"].get<double>() == doctest::Approx(84.556).epsilon(1e-4));  // ISO 2533
    CHECK(r["air"]["density_kgm3"].get<double>() == doctest::Approx(84556 * 0.0289647 / (8.314463 * 293.15)).epsilon(1e-3));
    p["pressure_kpa"] = 90.0;
    CHECK(duct_size(p)["ok"] == false);
    p.erase("altitude_m");
    CHECK(duct_size(p)["air"]["pressure_kpa"].get<double>() == doctest::Approx(90.0));
}
