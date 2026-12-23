// core/tests/test_design_calc.cpp — design calculators against worked textbook examples
// (Shigley's Mechanical Engineering Design, 10th ed.), plus the guarantees of the catalogue.
#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <set>

#include "mechanical/design_calc.h"
#include "mechanical/fasteners.h"
#include "mechanical/welds.h"

using namespace chudware::mechanical;
using doctest::Approx;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kIn = 25.4, kLbf = 4.4482216153, kKsi = 6.894757293;

json run(const std::string& calc, const json& inputs) { return design_calc({{"calc", calc}, {"inputs", inputs}}); }

double result(const json& r, const std::string& key) {
    for (const auto& x : r["results"])
        if (x["key"] == key) return x["value"].get<double>();
    FAIL("no result ", key);
    return 0.0;
}

double factor(const json& r, const std::string& key) {
    for (const auto& x : r["checks"])
        if (x["key"] == key) return x["safety_factor"].get<double>();
    FAIL("no check ", key);
    return 0.0;
}

double capacity(const json& r, const std::string& key) {
    for (const auto& x : r["checks"])
        if (x["key"] == key) return x["capacity"].get<double>();
    FAIL("no check ", key);
    return 0.0;
}

double step(const json& r, const std::string& title) {
    for (const auto& s : r["steps"])
        if (s["title"] == title) return s["value"].get<double>();
    FAIL("no step ", title);
    return 0.0;
}

}  // namespace

TEST_CASE("light ball bearings take less load along the shaft") {
    // 6206 (C0 11.2 kN) takes half of C0 along the shaft, 6006 (8.3 kN) only a quarter.
    const json thrust = run("bearing_select", {{"radial_n", 100}, {"axial_n", 2500}, {"bore_mm", 30}, {"life_hours", 10}, {"shock_factor", 1}});
    REQUIRE(thrust["data"]["options"].size() == 1);
    CHECK(thrust["data"]["options"][0]["bearing"] == "6206");
}

TEST_CASE("threads: stress areas match the standards' tables") {
    CHECK(find_thread("M6").tensile_area() == Approx(20.1).epsilon(0.003));
    CHECK(find_thread("m12").tensile_area() == Approx(84.3).epsilon(0.003));
    CHECK(find_thread("M10x1.25").tensile_area() == Approx(61.2).epsilon(0.003));
    CHECK(find_thread("1/2-13 UNC").tensile_area() == Approx(0.1419 * kIn * kIn).epsilon(0.003));
    CHECK(find_thread("3/4-16").tensile_area() == Approx(0.373 * kIn * kIn).epsilon(0.003));
    CHECK(find_thread("1/4 UNF").pitch == Approx(kIn / 28));
    CHECK_THROWS_AS(find_thread("M7"), MechError);
    CHECK_THROWS_AS(find_thread("M10x3"), MechError);  // coarser than coarse: a typing slip
}

TEST_CASE("joint stiffness: Shigley Ex. 8-2") {
    // 1/2 in bolt, 0.75 in washer face, two steel plates, grip 1.095 in: km = 15.97 Mlbf/in.
    const double E = 30000 * kKsi, half = 0.5 * 1.095 * kIn;
    const double km = member_stiffness({{half, E}, {half, E}}, 0.5 * kIn, 0.75 * kIn);
    CHECK(km == Approx(15.97e6 * kLbf / kIn).epsilon(0.005));
    // Splitting a layer changes nothing; a softer half makes the joint softer.
    CHECK(member_stiffness({{0.3 * half, E}, {1.7 * half, E}}, 0.5 * kIn, 0.75 * kIn) == Approx(km));
    CHECK(member_stiffness({{half, E}, {half, E / 3}}, 0.5 * kIn, 0.75 * kIn) == Approx(km / 2));
}

TEST_CASE("bolted joint: preload, torque and load factors") {
    const json r = run("bolted_joint", {{"size", "M10"}, {"grade", "8.8"}, {"count", 4}, {"tension_n", 20000},
                                        {"top_thickness_mm", 12}, {"bottom_thickness_mm", 12}});
    const double Fi = 0.75 * 57.99 * 580;
    CHECK(result(r, "preload_n") == Approx(Fi).epsilon(0.002));
    CHECK(result(r, "torque_nm") == Approx(0.2 * Fi * 10 / 1000).epsilon(0.002));
    CHECK(result(r, "bolt_length_mm") == 40);  // 28 grip + 8.4 nut + 2 threads = 39.4
    const double C = result(r, "load_share");
    CHECK(C > 0.1);
    CHECK(C < 0.3);
    // Shigley Eq. 8-29, with 5 kN on each bolt.
    CHECK(factor(r, "overload") == Approx(0.25 / 0.75 * Fi / (C * 5000)).epsilon(0.003));
    CHECK(r["verdict"] == "pass");
    CHECK(r["headline"].get<std::string>().find("holds") != std::string::npos);

    json hard = r["inputs"];
    hard["tension_n"] = 120000;
    CHECK(run("bolted_joint", hard)["verdict"] == "fail");
    hard["tension_n"] = 0;
    hard["tilt_nm"] = 100;
    CHECK_THROWS_WITH_AS(run("bolted_joint", hard), doctest::Contains("bolt pattern"), MechError);
}

TEST_CASE("bolted joint: moments share out over the pattern") {
    json in = {{"size", "M12"}, {"count", 4}, {"top_thickness_mm", 10}, {"bottom_thickness_mm", 10},
               {"pattern", "circle"}, {"circle_diameter_mm", 100}, {"twist_nm", 400}};
    CHECK(step(run("bolted_joint", in), "Sideways load on the worst bolt") == Approx(400e3 / (4 * 50)));  // T / (n r)
    in.erase("twist_nm");
    in["tilt_nm"] = 400;
    CHECK(step(run("bolted_joint", in), "Pull on the worst bolt") == Approx(400e3 * 2 / (4 * 50)));  // 2 M / (n r)
}

TEST_CASE("clamped-part stiffness against a finite element fit") {
    // Wileman, Choudhury and Green fitted FEA of steel plates: km = E d 0.78715 exp(0.62873 d / l)
    // (Shigley Eq. 8-23). An independent answer to the pressure cones, for a 1.5 d head.
    for (double ratio : {0.4, 0.6, 0.8, 1.0, 1.5}) {
        CAPTURE(ratio);
        const double d = 10, l = d / ratio, E = 205000;
        CHECK(member_stiffness({{l / 2, E}, {l / 2, E}}, d, 1.5 * d) ==
              Approx(E * d * 0.78715 * std::exp(0.62873 * ratio)).epsilon(0.1));
    }
}

TEST_CASE("bolt group: forces balance the load and the worst bolt is found") {
    // Statics alone: forces proportional to distance from the centroid must add up to the moment. The
    // direction of the sideways load is not asked for, so the answer must cover every direction.
    const double w = 120, h = 80, twist = 900e3, shear = 6000;
    const std::array<std::array<double, 2>, 6> at = {{{-w / 2, -h / 2}, {-w / 2, h / 2}, {0, -h / 2}, {0, h / 2}, {w / 2, -h / 2}, {w / 2, h / 2}}};
    double polar = 0, worst = 0, moment = 0;
    for (const auto& p : at) polar += p[0] * p[0] + p[1] * p[1];
    for (const auto& p : at) moment += std::hypot(p[0], p[1]) * twist * std::hypot(p[0], p[1]) / polar;
    CHECK(moment == Approx(twist));
    for (int a = 0; a < 360; ++a)
        for (const auto& p : at)
            worst = std::max(worst, std::hypot(shear / 6 * std::cos(a * kPi / 180) - twist * p[1] / polar,
                                               shear / 6 * std::sin(a * kPi / 180) + twist * p[0] / polar));
    json in = {{"size", "M12"}, {"count", 6}, {"top_thickness_mm", 10}, {"bottom_thickness_mm", 10}, {"pattern", "rectangle"},
               {"spacing_x_mm", w}, {"spacing_y_mm", h}, {"twist_nm", twist / 1000}, {"shear_n", shear}};
    CHECK(step(run("bolted_joint", in), "Sideways load on the worst bolt") == Approx(worst).epsilon(1e-3));
    // Tilt about any axis through the centroid.
    double pull = 0;
    for (double a = 0; a < 180; a += 0.1) {
        const double c = std::cos(a * kPi / 180), s = std::sin(a * kPi / 180);
        double sum = 0, far = 0;
        for (const auto& p : at) {
            sum += std::pow(p[0] * c + p[1] * s, 2);
            far = std::max(far, p[0] * c + p[1] * s);
        }
        pull = std::max(pull, twist * far / sum);
    }
    in.erase("twist_nm");
    in.erase("shear_n");
    in["tilt_nm"] = twist / 1000;
    CHECK(step(run("bolted_joint", in), "Pull on the worst bolt") == Approx(pull).epsilon(1e-3));
}

TEST_CASE("limits of bearings, fatigue loading and spring wire") {
    // 6206 (C0 11.2 kN) takes half of C0 along the shaft, 6006 (8.3 kN) only a quarter.
    const json thrust = run("bearing_select", {{"radial_n", 100}, {"axial_n", 2500}, {"bore_mm", 30}, {"life_hours", 10}, {"shock_factor", 1}});
    REQUIRE(thrust["data"]["options"].size() == 1);
    CHECK(thrust["data"]["options"][0]["bearing"] == "6206");
    // Shigley: axial kc = 0.85 and kb = 1. A 20 mm part has kb = 1.24 x 20^-0.107 = 0.900.
    json part = {{"max_stress_mpa", 100}, {"min_stress_mpa", -100}, {"size_mm", 20}};
    const double bent = result(run("fatigue", part), "fatigue_factor");
    part["loading"] = "axial";
    CHECK(result(run("fatigue", part), "fatigue_factor") / bent == Approx(0.85 / 0.900).epsilon(2e-3));
    part["size_mm"] = 200;  // no size effect in pull and push
    CHECK(result(run("fatigue", part), "fatigue_factor") / bent == Approx(0.85 / 0.900).epsilon(2e-3));
    // Aluminum never runs forever.
    const json alu = run("fatigue", {{"max_stress_mpa", 20}, {"min_stress_mpa", -20}, {"material", "aluminum_6061_t6"}});
    CHECK(alu["headline"].get<std::string>().find("not forever") != std::string::npos);
    const json thick = run("compression_spring", {{"wire", "music"}, {"wire_diameter_mm", 10}, {"outside_diameter_mm", 80}, {"force_n", 100}, {"active_coils", 6}});
    CHECK(thick["warnings"].dump().find("it is a guess") != std::string::npos);
}

TEST_CASE("bolted joint: the limits that must not be flattered") {
    const json base = {{"size", "M12"}, {"count", 1}, {"tension_n", 10000}, {"top_thickness_mm", 15}, {"bottom_thickness_mm", 15}};
    const json r = run("bolted_joint", base);
    // Load entering at the joint face takes all of its pull off the clamp.
    CHECK(factor(r, "separation") == Approx(step(r, "Least preload after seating") / 10000));
    CHECK(r["assumptions"].dump().find("Prying is not included") != std::string::npos);

    // Aluminium parts on a steel bolt, 80 °C warmer: the bolt is stretched by the growth it blocks.
    json hot = base;
    hot["top_material"] = hot["bottom_material"] = "aluminum_6061_t6";
    const json cold = run("bolted_joint", hot);
    hot["temperature_change_c"] = 80;
    const json warm = run("bolted_joint", hot);
    const double kb = 1000 * step(warm, "Bolt stiffness"), km = 1000 * step(warm, "Clamped-part stiffness");
    const double extra = 80 * 30 * (23.5e-6 - 11.7e-6) / (1 / kb + 1 / km);
    const double before = step(cold, "Force in the bolt in service"), after = step(warm, "Force in the bolt in service");
    CHECK(after - before == Approx(extra).epsilon(0.03));
    CHECK(factor(warm, "overload") < 0.8 * factor(cold, "overload"));

    // VDI 2230: the thread's endurance falls with size and does not rise with the grade.
    for (const auto& [size, d] : {std::pair{"M16", 16.0}, {"M30", 30.0}})
        for (const char* grade : {"8.8", "10.9", "12.9"}) {
            CAPTURE(size);
            CAPTURE(grade);
            json rep = base;
            rep.update({{"size", size}, {"grade", grade}, {"load_type", "repeated"}});
            CHECK(capacity(run("bolted_joint", rep), "fatigue") <= 0.85 * (150 / d + 45) + 1e-6);
        }

    // A soft bolt in a hard part loses its own threads.
    const json hard = {{"size", "M10"}, {"grade", "4.6"}, {"engagement_mm", 6}, {"material", {{"yield_mpa", 900}, {"ultimate_mpa", 1000}}}};
    CHECK(result(run("tapped_hole", hard), "strip_force_n") == Approx(0.5 * kPi * 10 * 6 * 0.577 * 240).epsilon(1e-3));
}

TEST_CASE("bolt torque: both directions agree") {
    const json a = run("bolt_torque", {{"size", "M8"}, {"torque_nm", 25}});
    CHECK(result(a, "preload_n") == Approx(25000 / (0.2 * 8)));
    const json b = run("bolt_torque", {{"size", "M8"}, {"preload_n", result(a, "preload_n")}});
    CHECK(result(b, "torque_nm") == Approx(25));
    CHECK(result(b, "max_torque_nm") > 25);
    CHECK(run("bolt_torque", {{"size", "M8"}, {"torque_nm", 60}})["verdict"] == "fail");
    // Grease must lower the torque for the same clamp.
    CHECK(result(run("bolt_torque", {{"size", "M8"}, {"lubrication", "anti_seize"}}), "torque_nm") <
          result(run("bolt_torque", {{"size", "M8"}}), "torque_nm"));
}

TEST_CASE("bolt picker: every option it lists passes the full check") {
    const json in = {{"tension_n", 30000}, {"shear_n", 4000}, {"load_type", "repeated"},
                     {"top_thickness_mm", 12}, {"bottom_thickness_mm", 30}, {"bottom_material", "aluminum_6061_t6"},
                     {"fastening", "tapped"}, {"safety_factor", 2}};
    for (const char* series : {"metric", "inch", "stainless"}) {
        CAPTURE(series);
        json ask = in;
        ask["series"] = series;
        const json r = run("bolt_select", ask);
        CHECK(r["verdict"] == "pass");
        REQUIRE(r["data"]["options"].size() > 0);
        for (const auto& o : r["data"]["options"]) {
            json check = in;
            for (const char* k : {"size", "grade", "count"}) check[k] = o[k];
            CHECK(run("bolted_joint", check)["verdict"] == "pass");
        }
    }
    json thin = {{"top_thickness_mm", 5}, {"bottom_thickness_mm", 5}};
    CHECK_THROWS_WITH_AS(run("bolt_select", thin), doctest::Contains("at least one load"), MechError);
    thin["tension_n"] = 5e7;
    CHECK_THROWS_WITH_AS(run("bolt_select", thin), doctest::Contains("closest is"), MechError);
}

TEST_CASE("shaft: Shigley Ex. 7-1") {
    const json steel = {{"name", "1050 CD"}, {"yield_mpa", 82 * kKsi}, {"ultimate_mpa", 105 * kKsi}};
    const json r = run("shaft", {{"material", steel}, {"diameter_mm", 1.1 * kIn}, {"bending_nm", "1260 lbf-in"},
                                 {"torque_nm", "1100 lbf-in"}, {"kf", 1.58}, {"kfs", 1.37}, {"reliability", "99"}});
    CHECK(factor(r, "fatigue") == Approx(1.62).epsilon(0.03));
    CHECK(factor(r, "yield") == Approx(4.50).epsilon(0.03));
    json in = {{"power_kw", 5}, {"speed_rpm", 300}, {"bending_nm", 120}};
    const json p = run("shaft", in);
    CHECK(p["verdict"] == "pass");
    CHECK(result(p, "torque_nm") == Approx(159.15).epsilon(1e-3));
    in["diameter_mm"] = result(p, "diameter_needed_mm") * 0.98;
    CHECK(run("shaft", in)["verdict"] == "marginal");
}

TEST_CASE("gears: Shigley Ex. 14-1") {
    // 16 teeth, diametral pitch 8, 1.5 in face, 1200 rpm: Wt = 365 lbf puts 10 kpsi in the tooth.
    const json r = run("gear_pair", {{"module_mm", kIn / 8}, {"pinion_teeth", 16}, {"gear_teeth", 48},
                                     {"face_width_mm", 1.5 * kIn}, {"speed_rpm", 1200}, {"torque_nm", "365 lbf-in"}});
    CHECK(result(r, "tooth_force_n") == Approx(365 * kLbf).epsilon(1e-3));
    CHECK(step(r, "Tooth bending, pinion") == Approx(10 * kKsi).epsilon(0.01));
    CHECK(result(r, "ratio") == 3);
    // Shigley Ex. 14-4: grade 1 steels of 240 and 200 HB, the softer gives Sc = 644 MPa.
    json pair = {{"module_mm", 2.5}, {"pinion_teeth", 17}, {"gear_teeth", 52}, {"face_width_mm", 38.1}, {"speed_rpm", 1800},
                 {"torque_nm", 744.67 * 42.5 / 2000}, {"pinion_material", {{"yield_mpa", 600}, {"ultimate_mpa", 240 * 3.4}}},
                 {"gear_material", {{"yield_mpa", 500}, {"ultimate_mpa", 200 * 3.4}}}};
    CHECK(capacity(run("gear_pair", pair), "wear") == Approx(644).epsilon(1e-3));
    CHECK(run("gear_pair", pair)["verdict"] == "pass");
    // Strong enough at the root at a safety factor of 3, but the surfaces will not last: no plain pass.
    pair["torque_nm"] = 44;
    const json worn = run("gear_pair", pair);
    CHECK(factor(worn, "pinion_bending") > 3);
    CHECK(factor(worn, "wear") < 1);
    CHECK(worn["verdict"] == "marginal");
    // A material with no surface strength to compare with says so in the answer itself.
    pair["gear_material"] = {{"yield_mpa", 400}, {"ultimate_mpa", 500}, {"E_mpa", 100000}};
    CHECK(run("gear_pair", pair)["headline"].get<std::string>().find("wear is not checked") != std::string::npos);
    CHECK(result(r, "output_speed_rpm") == 400);
}

TEST_CASE("gears: tooth fatigue and tooth shape") {
    // Shigley 10th SI Ex. 14-2: module 4, 16 teeth, 44 mm face, Sut 379 MPa. Se = 273.3 MPa and
    // Kf = 1.42 read from charts; the closed form for Kf gives 1.40.
    const json soft = {{"yield_mpa", 206}, {"ultimate_mpa", 379}};
    json in = {{"module_mm", 4}, {"pinion_teeth", 16}, {"gear_teeth", 48}, {"face_width_mm", 44}, {"speed_rpm", 1500},
               {"torque_nm", 40}, {"pinion_material", soft}, {"gear_material", soft}};
    json r = run("gear_pair", in);
    CHECK(step(r, "Endurance strength, pinion") == Approx(273.3 / 1.42).epsilon(0.02));
    CHECK(capacity(r, "pinion_fatigue") == Approx(step(r, "Endurance strength, pinion")));
    CHECK(result(r, "fewest_pinion_teeth") == 15);
    // Between the two limits: one turn does not bend the tooth, but many turns break it.
    in["torque_nm"] = 40 * factor(r, "pinion_fatigue") * 1.02;
    r = run("gear_pair", in);
    CHECK(factor(r, "pinion_bending") > 1);
    CHECK(factor(r, "pinion_fatigue") < 1);
    CHECK(r["verdict"] == "fail");
    // Too few teeth: said first, and never safe, however light the load.
    in["torque_nm"] = 1;
    in["pinion_teeth"] = 13;
    r = run("gear_pair", in);
    CHECK(r["verdict"] == "fail");
    CHECK(r["headline"].get<std::string>().find("dig into each other: the small gear needs at least 16 teeth") != std::string::npos);
    in["gear_teeth"] = 16;
    CHECK(run("gear_pair", in)["verdict"] != "fail");
}

TEST_CASE("beam and column: closed forms") {
    const json steel = {{"yield_mpa", 250}, {"E_mpa", 200000}};
    const json beam = run("beam", {{"support", "cantilever_end"}, {"force_n", 1000}, {"length_mm", 500},
                                   {"width_mm", 20}, {"height_mm", 40}, {"material", steel}});
    CHECK(result(beam, "bending_stress_mpa") == Approx(93.75));
    CHECK(result(beam, "deflection_mm") == Approx(1000 * 1.25e8 / (3 * 200000.0 * 20 * 64000 / 12)));
    const auto load = [&](double L) {
        return result(run("column", {{"force_n", 1}, {"length_mm", L}, {"section", "round"}, {"width_mm", 20},
                                     {"material", steel}}), "buckling_load_n");
    };
    CHECK(load(2000) == Approx(kPi * kPi * 200000.0 * kPi * 160000.0 / 64 / 4e6).epsilon(1e-6));
    // Johnson meets Euler where it should: at half the yield strength.
    const double limit = std::sqrt(2 * kPi * kPi * 200000 / 250.0) * 5;
    CHECK(load(limit * 0.9999) == Approx(125 * kPi * 100).epsilon(1e-3));
    CHECK(load(limit * 1.0001) == Approx(125 * kPi * 100).epsilon(1e-3));
}

TEST_CASE("welds: strength beside the weld, its width, and fatigue") {
    // EN 1999-1-1 Table 3.2: 6061-T6 falls to 115 / 175 MPa, 0.8 of that with TIG.
    const json haz = run("weld_haz", {{"material", "aluminum_6061_t6"}, {"thickness_mm", 8}});
    CHECK(result(haz, "haz_yield_mpa") == Approx(115));
    CHECK(result(haz, "haz_width_mm") == Approx(30));
    CHECK(result(run("weld_haz", {{"material", "aluminum_6061_t6"}, {"process", "tig"}}), "haz_yield_mpa") == Approx(92));
    // Structural steel loses nothing; cold-drawn and quenched steel do, and say it is an estimate.
    CHECK(result(run("weld_haz", {{"material", "steel_a36"}}), "strength_kept") == Approx(100));
    CHECK(result(run("weld_haz", {{"material", "steel_1018"}}), "haz_yield_mpa") == Approx(220));
    CHECK(run("weld_haz", {{"material", "steel_4140_qt_le100"}})["headline"].get<std::string>().find("estimate") != std::string::npos);
    // Published example: 720 J/mm net on 5 mm steel from 25 C gives 1184 C at 1.5 mm and 976 C at 3 mm.
    HazStrength steel;
    steel.melting_c = 1510;
    CHECK(peak_temperature(steel, 0.72, 5, 25, 1.5) == Approx(1184).epsilon(1e-3));
    CHECK(peak_temperature(steel, 0.72, 5, 25, 3.0) == Approx(976).epsilon(1e-3));
    CHECK(peak_temperature(steel, 0.72, 5, 25, haz_width(steel, 0.72, 5, 25)) == Approx(steel.critical_c));
    CHECK(peak_temperature(steel, 0.72, 80, 25, haz_width(steel, 0.72, 80, 25)) == Approx(steel.critical_c));

    // The same aluminum joint is judged on what welding leaves of it.
    const json butt = run("butt_weld", {{"material", "aluminum_6061_t6"}, {"width_mm", 100}, {"thickness_mm", 6}, {"tension_n", 60000}});
    CHECK(result(butt, "weld_stress_mpa") == Approx(100));
    CHECK(result(butt, "pull_at_yield_n") == Approx(115.0 * 600));
    CHECK(butt["verdict"] == "marginal");
    CHECK(run("butt_weld", {{"material", "steel_a36"}, {"width_mm", 100}, {"thickness_mm", 6}, {"tension_n", 60000}})["verdict"] == "pass");

    // FAT is the range for 2 million cycles, and life goes with the cube of the range.
    const auto life = [&](const char* metal, double range) {
        return result(run("weld_fatigue", {{"detail", "attachment"}, {"metal", metal}, {"stress_range_mpa", range}}), "life_cycles");
    };
    CHECK(life("steel", 80) == Approx(2e6));
    CHECK(life("steel", 160) == Approx(2.5e5));
    CHECK(life("aluminum", 28) == Approx(2e6));
    CHECK_THROWS(run("weld_haz", {{"volts", 24}}));
}

TEST_CASE("weld, press fit, key, spring, bearing, screw") {
    // Two 100 mm welds, 6 mm leg, 60 kN: 60000 / (0.707 * 6 * 200).
    const json weld = run("fillet_weld", {{"pattern", "two_sides"}, {"depth_mm", 100}, {"leg_mm", 6}, {"shear_n", 60000}});
    CHECK(result(weld, "throat_stress_mpa") == Approx(70.72).epsilon(1e-3));
    // Same steel, solid shaft: p = E delta / (2 d) (1 - d^2/D^2) (Shigley Eq. 3-57 with di = 0).
    const json steel = {{"yield_mpa", 500}, {"E_mpa", 200000}, {"nu", 0.3}};
    const json fit = run("press_fit", {{"shaft_diameter_mm", 40}, {"hub_diameter_mm", 80}, {"length_mm", 30},
                                       {"interference_mm", 0.03}, {"hub_material", steel}, {"shaft_material", steel},
                                       {"friction", 0.1}});
    CHECK(result(fit, "pressure_mpa") == Approx(56.25));
    CHECK(result(fit, "torque_nm") == Approx(0.1 * 56.25 * kPi * 40 * 30 * 20 / 1000));
    const json key = run("shaft_key", {{"shaft_diameter_mm", 25}, {"torque_nm", 100}});
    CHECK(key["results"][0]["value"].get<std::string>().rfind("8 x 7 x ", 0) == 0);
    CHECK(key["verdict"] == "pass");
    const json spring = run("compression_spring", {{"wire_diameter_mm", 2}, {"outside_diameter_mm", 18},
                                                   {"active_coils", 10}, {"force_n", 40}});
    CHECK(result(spring, "rate_n_per_mm") == Approx(16.0 * 80000 / (8 * 4096 * 10)));
    // 6205: (14800 / 1000)^3 million turns at 1000 rpm.
    const json brg = run("bearing_select", {{"radial_n", 1000}, {"speed_rpm", 1000}, {"life_hours", 50000},
                                            {"bore_mm", 25}, {"shock_factor", 1}});
    CHECK(result(brg, "rating_needed_n") == Approx(1000 * std::cbrt(3000.0)));
    CHECK(result(brg, "life_hours") == Approx(std::pow(14.8, 3) * 1e6 / 60000));
    // 2000 N at a crawl: the life is easy, but the 608 (C0 = 1370 N) and the 6000 (1960 N) would be dented.
    // 0.6 Fr alone (1200 N) hides that. P0 is never less than Fr (NACHI catalogue, ISO 76).
    const json slow = run("bearing_select", {{"radial_n", 2000}, {"speed_rpm", 10}, {"life_hours", 100}, {"shock_factor", 1}});
    CHECK(result(slow, "static_load_n") == Approx(2000));
    CHECK(capacity(slow, "static") >= 2000);
    for (const auto& o : slow["data"]["options"]) CHECK(o["bearing"] != "608");
    CHECK(result(run("bearing_select", {{"radial_n", 1000}, {"axial_n", 2000}, {"shock_factor", 1}}), "static_load_n") == Approx(1600));
    // Stainless 302 wire: least strengths in ASTM A313/A313M-03 Table 5.
    for (const auto& [d, strength] : {std::pair{0.5, 2070.0}, {2.0, 1695.0}, {5.0, 1295.0}, {8.0, 1070.0}, {12.0, 930.0}, {14.0, 895.0}}) {
        CAPTURE(d);
        const json s = run("compression_spring", {{"wire", "stainless_302"}, {"wire_diameter_mm", d}, {"outside_diameter_mm", 8 * d},
                                                  {"active_coils", 8}, {"force_n", d * d}});
        CHECK(capacity(s, "stress") == Approx(0.35 * strength));
    }
    // Shigley Ex. 8-1: 32 mm square double thread, pitch 4, f = fc = 0.08, dc = 40, F = 6.4 kN.
    const json jack = run("power_screw", {{"force_n", 6400}, {"diameter_mm", 32}, {"pitch_mm", 4}, {"starts", 2},
                                          {"thread", "square"}, {"friction", 0.08}, {"collar_friction", 0.08},
                                          {"collar_diameter_mm", 40}});
    CHECK(result(jack, "raise_torque_nm") == Approx(26.18).epsilon(1e-3));
    CHECK(result(jack, "lower_torque_nm") == Approx(9.77).epsilon(2e-3));
    CHECK(result(jack, "efficiency_percent") == Approx(31.1).epsilon(2e-3));
}

TEST_CASE("fatigue and combined stress") {
    const json steel = {{"yield_mpa", 500}, {"ultimate_mpa", 700}};
    const json even = run("fatigue", {{"max_stress_mpa", 100}, {"min_stress_mpa", -100}, {"material", steel},
                                      {"reliability", "50"}, {"size_mm", 7.62}});
    const double Se = 4.51 * std::pow(700, -0.265) * 1.24 * std::pow(7.62, -0.107) * 350;
    CHECK(result(even, "fatigue_factor") == Approx(Se / 100));
    // The finite-life line passes through 0.85 Sut at 1000 cycles.
    const json quick = run("fatigue", {{"max_stress_mpa", 594.9}, {"min_stress_mpa", -594.9}, {"material", steel}});
    CHECK(result(quick, "life_cycles") == Approx(1000).epsilon(0.02));
    const json vm = run("combined_stress", {{"sx_mpa", 80}, {"sy_mpa", 0}, {"txy_mpa", 50}});
    CHECK(result(vm, "von_mises_mpa") == Approx(std::sqrt(6400 + 7500.0)));
    CHECK(result(vm, "principal_1_mpa") == Approx(40 + std::sqrt(1600 + 2500.0)));
}

TEST_CASE("catalogue: complete, self-describing and safe to fill in") {
    std::set<std::string> ids;
    const json list = design_calc_list(json::object());
    for (const auto& c : list["calcs"]) {
        const std::string id = c["id"].get<std::string>();
        CAPTURE(id);
        CHECK(ids.insert(id).second);
        CHECK(!c["use_when"].get<std::string>().empty());
        std::set<std::string> keys;
        json in = json::object();
        for (const auto& f : c["fields"]) {
            const std::string key = f["key"].get<std::string>();
            CAPTURE(key);
            CHECK(keys.insert(key).second);
            if (f["kind"] == "choice") {  // the default must be one of the choices
                bool known = false;
                for (const auto& o : f["choices"]) known = known || o["value"] == f["default"];
                CHECK(known);
            }
            if (f["required"] == true && f["default"].is_null()) in[key] = 20;
        }
        // Filled with only what is required, each one answers in full or says what is missing.
        try {
            const json r = run(id, in);
            CHECK(r["schema"] == "chudware.design_calc/1");
            CHECK(!r["headline"].get<std::string>().empty());
            CHECK(!r["results"].empty());
            CHECK(!r["steps"].empty());
            for (const char* part : {"results", "steps", "checks"})  // no NaN or infinity slipped through
                CHECK(r[part].dump().find("null") == std::string::npos);
        } catch (const MechError& e) {
            CHECK(std::string(e.what()).size() > 20);
        }
        in["no_such_input"] = 1;
        CHECK_THROWS_WITH_AS(run(id, in), doctest::Contains("this calculator takes"), MechError);
    }
    CHECK(ids.size() == 21);
    CHECK_THROWS_AS(run("beam", {{"force_n", "5 parsecs"}, {"length_mm", 100}}), MechError);
    json reply;
    std::string err;
    CHECK(call("design_calc", {{"calc", "safety_factor"}}, reply, err));
    CHECK(reply["ok"] == true);
    CHECK(call("design_calc", {{"calc", 5}}, reply, err));
    CHECK(reply["ok"] == false);
}

TEST_CASE("the bolt that belongs in a hole") {
    // Close, medium and coarse clearance holes of ISO 273.
    for (double hole : {8.4, 9.0, 10.0}) CHECK(bolt_for_hole(hole, 0.0) == "M8");
    CHECK(bolt_for_hole(6.6, 0.0) == "M6");
    CHECK(bolt_for_hole(17.5, 0.0) == "M16");
    // Over a tapped hole, the thread decides: 6.8 is the M8 drill.
    CHECK(bolt_for_hole(9.0, 6.8) == "M8");
    CHECK(bolt_for_hole(9.0, 5.0) == "M6");
    CHECK(bolt_for_hole(5.5, 5.0) == "M5");
    CHECK(bolt_for_hole(10.0, 10.0) == "M10");
    CHECK(bolt_for_hole(2.0, 0.0).empty());
    CHECK(bolt_for_hole(90.0, 0.0).empty());
}

TEST_CASE("units typed by people") {
    CHECK(parse_quantity("1/4 in", "length", "x") == Approx(6.35));
    CHECK(parse_quantity("1 1/2\"", "length", "x") == Approx(38.1));
    CHECK(parse_quantity("30 ft-lbf", "torque", "x") == Approx(40.675).epsilon(1e-4));
    CHECK(parse_quantity("2 kip", "force", "x") == Approx(8896.4).epsilon(1e-4));
    CHECK_THROWS_AS(parse_quantity("5 kg", "torque", "x"), MechError);
    CHECK(parse_quantity("5 \xC2\xB5m", "length", "x") == Approx(0.005));  // micro sign U+00B5
    CHECK(parse_quantity("5 \xCE\xBCm", "length", "x") == Approx(0.005));  // Greek mu U+03BC
    CHECK(parse_quantity("5 um", "length", "x") == Approx(0.005));
    CHECK(parse_quantity("20 N\xC2\xB7m", "torque", "x") == Approx(20));
    CHECK(parse_quantity("20 N\xE2\x8B\x85m", "torque", "x") == Approx(20));
    CHECK(parse_quantity("90 N/mm\xC2\xB2", "stress", "x") == Approx(90));
    CHECK(parse_quantity("40 \xC2\xB0" "C", "temp_delta", "x") == Approx(40));
    CHECK(parse_quantity("1/4\xE2\x80\xB3", "length", "x") == Approx(6.35));
    CHECK(parse_quantity("5\xC2\xA0mm", "length", "x") == Approx(5));
    // Signs that used to be passed over: 1½ in, 5′, 5 m², 5 Ωm, 5 -, 5 ±.
    for (const char* text : {"1\xC2\xBD in", "5\xE2\x80\xB2", "5 m\xC2\xB2", "5 \xCE\xA9m", "5 -", "5 \xC2\xB1"}) {
        CAPTURE(text);
        CHECK_THROWS_AS(parse_quantity(text, "length", "x"), MechError);
    }
}
