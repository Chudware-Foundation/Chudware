// How far an answer moves with its inputs (sim/input_scatter.h), with formulas in place of a solver.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>

#include "sim/input_scatter.h"

using chudware::sim::solve_with_scatter;
using nlohmann::json;

namespace {

// A cantilever of thickness h: stress = 60 F / h^2, factor = yield / stress, frequency = 10 h sqrt(E / density).
json beam(const json& study) {
    const double force = study["loads"][0]["vector"][2].get<double>(), h = study.value("h", 10.0);
    const json& mat = study["material"];
    const double stress = 60.0 * std::abs(force) / (h * h);
    return {{"ok", true}, {"n_nodes", study.value("h", 10.0) == 10.0 ? 500 : 510},
            {"summary", {{"max_von_mises_mpa", stress}, {"min_fos", mat["yield_mpa"].get<double>() / stress},
                         {"peak_stress_mesh_error_percent", 3.0}}},
            {"freqs_hz", {0.0, 10.0 * h * std::sqrt(mat["E_mpa"].get<double>() / mat["density_g_cm3"].get<double>())}},
            {"mesh_error_percent", {2.0}}};
}

json study() {
    return {{"material", {{"E_mpa", 70000.0}, {"density_g_cm3", 2.7}, {"yield_mpa", 240.0}}},
            {"loads", {{{"type", "force"}, {"vector", {0.0, 0.0, -100.0}}}}}};
}

const json& row(const json& result, const std::string& name) {
    for (const json& r : result["ranges"]["results"])
        if (r["result"] == name) return r;
    FAIL("no row " << name);
    return result;
}

double pct(double factor) { return 100.0 * (factor - 1.0); }

}  // namespace

TEST_CASE("the range of a fatigue life follows from the range of its factor") {
    // A cantilever of thickness 10 again: the cycle swings its stress 0.6 F up and down.
    const auto cycles_of = [](double stress, double endurance, double ultimate) {  // Shigley's line, written out
        const double a = std::pow(0.9 * ultimate, 2) / endurance, b = -std::log10(0.9 * ultimate / endurance) / 3.0;
        return std::pow(stress / a, 1.0 / b);
    };
    const auto cantilever = [](const json& one) {
        const double stress = 0.6 * std::abs(one["loads"][0]["vector"][2].get<double>());
        const json& f = one["fatigue"];
        return json{{"ok", true},
                    {"summary", {{"theories", {{"goodman", {{"sa_eq_mpa", stress}}}, {"gerber", {{"sa_eq_mpa", 0.8 * stress}}}}},
                                 {"se_corrected_mpa", f["se_corrected_mpa"]}, {"sut_mpa", f["ultimate_mpa"]}, {"max_cycle_stress_mpa", stress},
                                 {"yield_fos", f["yield_mpa"].get<double>() / stress}}},
                    {"welds", {{"endurance_factor", 41.0 / stress}}}};
    };
    json s = study();
    s["fatigue"] = {{"se_corrected_mpa", 100.0}, {"ultimate_mpa", 310.0}, {"yield_mpa", 276.0}};
    s["loads"][0]["vector"][2] = -150.0;  // 90 MPa: endless as entered
    s["scatter"] = {{"loads", 10}, {"strength", 8}};
    const json r = solve_with_scatter(s, cantilever);
    REQUIRE(r["ok"] == true);
    // Neither input alone cracks it (99 MPa against 100, 90 against 92), both together do.
    const json &factor = row(r, "endurance_fos"), &life = row(r, "cycles");
    CHECK(factor["value"].get<double>() == doctest::Approx(100.0 / 90.0));
    const double low = factor["range"][0].get<double>();
    REQUIRE(low < 1.0);
    CHECK(life["value"].is_null());
    CHECK(life["range"][1].is_null());
    CHECK(life["range"][0].get<double>() == doctest::Approx(cycles_of(100.0 / low, 100.0, 310.0)).epsilon(1e-5));
    CHECK(life["follows"] == "endurance_fos");
    // A weld lasts 2 million cycles at its class (90 MPa for steel) and 10 million at 0.585 of it, with the cube of the stress between.
    CHECK(row(r, "weld_cycles")["value"].get<double>() == doctest::Approx(1e7 * std::pow(41.0 / 90.0, 3)).epsilon(1e-5));
    CHECK(row(r, "weld_cycles")["range"][1].get<double>() > 1.2 * row(r, "weld_cycles")["value"].get<double>());
    CHECK(r["ranges"]["together"]["worst_for"] == "weld_endurance_fos");
    CHECK(r["ranges"]["judged_by"]["theory"] == "goodman");
    REQUIRE(r["warnings"].size() == 1);
    const auto said = r["warnings"][0].get<std::string>();
    CHECK(said.rfind("margin_within_range: ", 0) == 0);
    CHECK(said.find("Endless-life factor (1.11, but 0.97") != std::string::npos);
    CHECK(said.find("welds") == std::string::npos);  // too weak as entered already

    // The theory, notch factor and reliability of the caller count. With 0.9 of the endurance strength the line is another one.
    s["fatigue"].update({{"theory", "gerber"}, {"kf", 1.5}, {"reliability_factor", 0.9}});
    const json judged = solve_with_scatter(s, cantilever);
    CHECK(row(judged, "endurance_fos")["value"].get<double>() == doctest::Approx(90.0 / 108.0));
    CHECK(row(judged, "cycles")["value"].get<double>() == doctest::Approx(cycles_of(108.0, 90.0, 310.0)).epsilon(1e-4));

    // No life for a part that yields on the first load.
    s["fatigue"]["yield_mpa"] = 80.0;
    const json yields = solve_with_scatter(s, cantilever);
    for (const json& one : yields["ranges"]["results"]) CHECK(one["result"] != "cycles");
    CHECK(row(yields, "yield_fos")["value"].get<double>() < 1.0);
}

TEST_CASE("each input moves the answers as the formulas say, and the range adds them") {
    json s = study();
    s["scatter"] = {{"loads", 10}, {"strength", 5}, {"stiffness", 4}};
    int solves = 0;
    const json r = solve_with_scatter(s, [&](const json& one) {
        ++solves;
        CHECK_FALSE(one.contains("scatter"));
        return beam(one);
    });
    REQUIRE(r["ok"] == true);
    CHECK(solves == 8);
    CHECK_FALSE(r.contains("warnings"));
    const json& factor = row(r, "min_fos");
    CHECK(factor["percent_at_low_and_high"]["loads"][0].get<double>() == doctest::Approx(pct(1 / 0.9)).epsilon(0.001));
    CHECK(factor["percent_at_low_and_high"]["loads"][1].get<double>() == doctest::Approx(pct(1 / 1.1)).epsilon(0.001));
    CHECK(factor["percent_at_low_and_high"]["strength"] == json({-5.0, 5.0}));
    CHECK(factor["percent_at_low_and_high"]["stiffness"] == json({0.0, 0.0}));
    CHECK(factor["most_from"] == "loads");
    CHECK(factor["label"] == "Safety factor");
    CHECK(factor["range_percent"][0].get<double>() == doctest::Approx(-std::sqrt(9.0909 * 9.0909 + 25 + 9)).epsilon(0.001));
    const json& hz = row(r, "mode_1_hz");  // a coarse mesh reads a frequency too high, never too low
    CHECK(hz["percent_at_low_and_high"]["stiffness"][1].get<double>() == doctest::Approx(pct(std::sqrt(1.04))).epsilon(0.005));
    CHECK(hz["range_percent"][0].get<double>() == doctest::Approx(-std::hypot(pct(std::sqrt(0.96)), 2.0)).epsilon(0.005));
    CHECK(hz["range_percent"][1].get<double>() == doctest::Approx(pct(std::sqrt(1.04))).epsilon(0.005));

    // All at once, where the factor should be lowest: more load and less strength.
    CHECK(r["ranges"]["together"]["worst_for"] == "min_fos");
    const json& off = r["ranges"]["together"]["inputs_percent"];
    CHECK(off["loads"].get<double>() > 8.0);
    CHECK(off["strength"].get<double>() < -2.0);
    CHECK(std::hypot(off["loads"].get<double>() / 10, off["strength"].get<double>() / 5) == doctest::Approx(1.0).epsilon(0.01));
    CHECK(factor["percent_together"]["solved"].get<double>() == doctest::Approx(factor["percent_together"]["added"].get<double>()).epsilon(0.05));
}

TEST_CASE("inputs that act together are named") {
    // Each alone does little, both together open a joint.
    const auto joint = [](const json& s) {
        const double f = std::abs(s["loads"][0]["vector"][2].get<double>()) / 100.0, e = s["material"]["E_mpa"].get<double>() / 70000.0;
        const double open = std::max(0.0, f - e - 0.11);
        return json{{"ok", true}, {"summary", {{"max_von_mises_mpa", 50.0 * f * (1.0 + 20.0 * open)}}}};
    };
    json s = study();
    s["scatter"] = {{"loads", 10}, {"stiffness", 10}};
    CHECK_FALSE(solve_with_scatter(s, joint).contains("warnings"));  // stiffness alone does nothing, so it stays as it is
    const auto both = [&](const json& one) {
        json r = joint(one);
        r["summary"]["max_von_mises_mpa"] = r["summary"]["max_von_mises_mpa"].get<double>() *
                                            std::pow(one["material"]["E_mpa"].get<double>() / 70000.0, -0.9);
        return r;
    };
    const json r = solve_with_scatter(s, both);
    REQUIRE(r["warnings"].size() == 1);
    CHECK(r["warnings"][0].get<std::string>().rfind("inputs_act_together: ", 0) == 0);
    CHECK(row(r, "max_von_mises_mpa")["percent_together"]["solved"].get<double>() >
          row(r, "max_von_mises_mpa")["percent_together"]["added"].get<double>() + 3.0);
}

TEST_CASE("shaking along several axes is named in words, and a value at the solver's own limit is left out") {
    json s = study();
    s["scatter"] = {{"loads", 10}};
    const json r = solve_with_scatter(s, [](const json& one) {
        const double f = std::abs(one["loads"][0]["vector"][2].get<double>());
        const json noise = {{"max_von_mises_mpa", f}, {"min_fos", 15.0}, {"endurance_fos", 300.0 / f}, {"life_s", 1e9}};
        return json{{"ok", true}, {"freqs_hz", {80.0}},
                    {"shaking", {{"axes", {{{"name", "X"}, {"random", noise}}, {{"name", "Z"}, {"shock", {{"life_s", 500.0 / f}}}}}}}}};
    });
    std::string said;
    for (const json& one : r["ranges"]["results"])
        said += one["result"].get<std::string>() + " = " + one["label"].get<std::string>() + " [" + one["unit"].get<std::string>() + "]\n";
    CHECK(said == "X.random.max_von_mises_mpa = Peak stress, random vibration, along X [MPa]\n"
                  "X.random.endurance_fos = Endless-life factor, random vibration, along X []\n"
                  "Z.shock.life_s = Cracks after, shock, along Z [s]\n"
                  "mode_1_hz = Mode 1 [Hz]\n");
}

TEST_CASE("a changed part is solved farther off and brought back to its tolerance") {
    json s = study(), low = study(), high = study();
    low["h"] = 9.5;
    high["h"] = 10.5;
    s["variants"] = {{{"name", "Plate.depth"}, {"share", 0.2}, {"low", low}, {"high", high}}};
    const json r = solve_with_scatter(s, beam);
    REQUIRE(r["ok"] == true);
    const json& moved = row(r, "max_von_mises_mpa")["percent_at_low_and_high"]["Plate.depth"];
    CHECK(moved[0].get<double>() == doctest::Approx(pct(1 / (0.99 * 0.99))).epsilon(0.02));
    CHECK(moved[1].get<double>() == doctest::Approx(pct(1 / (1.01 * 1.01))).epsilon(0.02));
    CHECK_FALSE(r["ranges"].contains("together"));
    CHECK_FALSE(r["ranges"].contains("scatter_percent"));
    CHECK_FALSE(r.contains("warnings"));  // another mesh belongs to it
}

TEST_CASE("a force that swings is varied as shaking, once, and the loads that stay on their own") {
    json s = study();
    const double stays = s["loads"][0]["vector"][2].get<double>();
    s["base_motion"] = {{"damping", 0.02}, {"force", {{{"type", "force"}, {"vector", {0.0, 0.0, 8.0}}, {"moment", {4.0, 0.0, 0.0}}}}},
                        {"sine_levels", {{10.0, 0.01}, {100.0, 1.0}}}, {"psd", {{20.0, 0.1}}}};
    s["scatter"] = {{"shaking", 50}};
    std::vector<json> runs;
    solve_with_scatter(s, [&](const json& one) {
        runs.push_back(one);
        return json{{"ok", true}};
    });
    REQUIRE(runs.size() == 3);
    const json& half = runs[1]["base_motion"];
    CHECK(half["force"][0]["vector"][2].get<double>() == doctest::Approx(4.0));
    CHECK(half["force"][0]["moment"][0].get<double>() == doctest::Approx(2.0));
    CHECK(half["sine_levels"] == s["base_motion"]["sine_levels"]);  // shares of the force
    CHECK(half["psd"] == s["base_motion"]["psd"]);
    CHECK(runs[1]["loads"][0]["vector"][2].get<double>() == stays);
}

TEST_CASE("every kind of input is scaled where the study states it") {
    json s = study();
    s["material"] = {{"per_body", {{"1", s["material"]}}}, {"default", {{"E_mpa", 200000.0}, {"alpha_per_k", 1.2e-5}}}};
    s["loads"].push_back({{"type", "pressure"}, {"magnitude", 2.0}});
    s["masses"] = {{{"mass_g", 100.0}}};
    s["bolts"] = {{{"head", {0, 0, 0}}, {"nut", {0, 0, 20}}, {"size", "M8"}, {"preload_n", 1000.0}},
                  {{"head", {9, 0, 0}}, {"nut", {9, 0, 20}}, {"size", "M8"}, {"torque_nm", 16.0}},
                  {{"head", {9, 9, 0}}, {"nut", {9, 9, 20}}, {"size", "M8"}, {"grade", "8.8"}}};
    s["contact"] = {{"friction", 0.2}, {"friction_pairs", {{1, 2, 0.1}}}};
    s["base_motion"] = {{"damping", 0.02}, {"accel_g", 2.0}, {"psd", {{20.0, 0.1}}}, {"damping_levels", {{10.0, 0.01}}}};
    for (const char* name : {"stiffness", "density", "strength", "expansion", "loads", "masses", "shaking", "damping", "friction", "preload"}) {
        CAPTURE(name);
        s["scatter"] = {{name, 50}};
        json half;
        int n = 0;
        solve_with_scatter(s, [&](const json& one) {
            if (++n == 2) half = one;
            return json{{"ok", true}};
        });
        REQUIRE(n == 3);
        json expected = s;
        expected.erase("scatter");
        const auto by = [&](const char* at, double factor) {
            json& v = expected[json::json_pointer(at)];
            v = v.get<double>() * factor;
        };
        const std::string k = name;
        if (k == "stiffness") by("/material/per_body/1/E_mpa", 0.5), by("/material/default/E_mpa", 0.5);
        if (k == "density") by("/material/per_body/1/density_g_cm3", 0.5);
        if (k == "strength") by("/material/per_body/1/yield_mpa", 0.5);
        if (k == "expansion") by("/material/default/alpha_per_k", 0.5);
        if (k == "loads") by("/loads/0/vector/2", 0.5), by("/loads/1/magnitude", 0.5);
        if (k == "masses") by("/masses/0/mass_g", 0.5);
        if (k == "shaking") by("/base_motion/accel_g", 0.5), by("/base_motion/psd/0/1", 0.25);  // g squared
        if (k == "damping") by("/base_motion/damping", 0.5), by("/base_motion/damping_levels/0/1", 0.5);
        if (k == "friction") by("/contact/friction", 0.5), by("/contact/friction_pairs/0/2", 0.5);
        if (k == "preload") {
            by("/bolts/0/preload_n", 0.5);
            CHECK(half["bolts"][1]["preload_n"].get<double>() == doctest::Approx(0.5 * 16000.0 / (0.2 * 8.0)));
            CHECK(half["bolts"][2]["preload_n"].get<double>() == doctest::Approx(0.5 * 0.75 * 36.6 * 600.0).epsilon(0.05));  // default
            CHECK_FALSE(half["bolts"][1].contains("torque_nm"));
            half["bolts"].erase(1), half["bolts"].erase(1);
            expected["bolts"].erase(1), expected["bolts"].erase(1);
        }
        CHECK(half == expected);
    }
}

TEST_CASE("an entry that cannot be used is refused before anything is solved") {
    const auto refused = [](const json& extra, const char* said) {
        json s = study();
        s["base_motion"] = {{"damping", 0.8}};
        s["bolts"] = {{{"size", "M8"}}};
        s.update(extra);
        int solves = 0;
        const json r = solve_with_scatter(s, [&](const json&) { return ++solves, json{{"ok", true}}; });
        CAPTURE(r.dump());
        CHECK(r["ok"] == false);
        CHECK(solves == 0);
        CHECK(r.value("error", std::string()).find(said) != std::string::npos);
    };
    refused({{"scatter", {{"speed", 3}}}}, "no input \"speed\"");
    refused({{"scatter", {{"loads", 0}}}}, "above 0");
    refused({{"scatter", {{"loads", 100}}}}, "below 100");
    refused({{"scatter", {{"loads", "5"}}}}, "percentage");
    refused({{"scatter", 5}}, "percent by input");
    refused({{"scatter", {{"masses", 5}}}}, "nothing to vary");
    refused({{"scatter", {{"preload", 5}}}}, "bolt 1: needs head");
    refused({{"scatter", {{"damping", 30}}}}, "1 or more");
    refused({{"variants", {{{"name", "a"}}}}}, "needs name, low, high");
}

TEST_CASE("a changed study that does not solve is left out and said, a stop ends it all") {
    json s = study();
    s["scatter"] = {{"loads", 10}, {"strength", 5}};
    const json r = solve_with_scatter(s, [](const json& one) {
        return one["loads"][0]["vector"][2].get<double>() < -105.0 ? json{{"ok", false}, {"error", "the joint opens"}} : beam(one);
    });
    REQUIRE(r["ok"] == true);
    CHECK(r["warnings"][0].get<std::string>().find("the joint opens") != std::string::npos);
    CHECK(row(r, "min_fos")["not_known_for"] == json({"loads"}));
    CHECK(r["ranges"]["failed"][0]["end"] == "high");

    int solves = 0;
    const json stopped = solve_with_scatter(s, [&](const json& one) {
        return ++solves == 3 ? json{{"ok", false}, {"error", "fea_static: cancelled"}} : beam(one);
    });
    CHECK(solves == 3);
    CHECK(stopped["ok"] == false);
}

TEST_CASE("a study without scatter is solved once and stays as it was") {
    int solves = 0;
    const auto once = [&](const json& one) { return ++solves, beam(one); };
    CHECK(solve_with_scatter(study(), once) == beam(study()));
    CHECK(solves == 1);
}
