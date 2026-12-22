// core/tests/test_dfm.cpp — process profiles + FDM-default resolver (OCCT-free).
// Mirrors engine_oracle/dfm/test_process_profiles.py (the section-5 numbers, the
// ambiguity-gate rules, the fit math) plus a GOLDEN parity replay of
// tests/data/dfm.json (generated from the live oracle by
// core/tests/data/gen_r4e6_fixtures.py). The material-density defaults read the
// source-tree registry.json, same as the oracle.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <cstdlib>
#include <fstream>

#include "environment_test_support.h"
#include "dfm/process_profiles.h"

using namespace chudware::dfm;
using nlohmann::json;

int main(int argc, char** argv) {
    chudware::test::setEnvironment("CHUDWARE_MATERIALS_REGISTRY",
                                    chudware::source::materialsRegistry);
    doctest::Context ctx(argc, argv);
    return ctx.run();
}

TEST_CASE("known processes + the section-5 profile numbers") {
    const auto kp = known_processes();
    CHECK(kp == std::vector<std::string>{"fdm", "cnc_mill", "lathe", "sheet_metal",
                                         "laser", "injection", "cast", "sla", "sls", "mjf", "dmls"});

    const json fdm = get_profile("fdm");
    CHECK(fdm["process"] == "fdm");
    CHECK(fdm["material"]["name"] == "PLA");
    CHECK(fdm["params"]["min_wall_mm"] == 1.0);
    CHECK(fdm["params"]["hole_comp_mm"] == doctest::Approx(0.20));
    CHECK(fdm["params"]["tolerance_band_mm"] == doctest::Approx(0.40));
    CHECK(fdm["params"]["fit_classes_mm"]["slip"] == doctest::Approx(0.40));
    CHECK(fdm["params"]["overhang"]["max_deg"] == 45);
    CHECK(fdm["params"]["thread"]["strategy"] == "heat_set_insert");

    const json inj = get_profile("injection");
    CHECK(inj["params"]["draft"]["required"] == true);
    CHECK(inj["params"]["draft"]["min_deg"] == doctest::Approx(1.0));

    CHECK_THROWS_WITH_AS(get_profile("lost_wax"),
                         "Unknown process 'lost_wax'. Known processes: "
                         "['fdm', 'cnc_mill', 'lathe', 'sheet_metal', 'laser', 'injection', 'cast', 'sla', 'sls', 'mjf', 'dmls'].",
                         DfmError);
}

TEST_CASE("new process profiles expose sourced rules without fabricated fit data") {
    for (const auto& process : known_processes()) {
        const json params = get_profile(process)["params"];
        REQUIRE(params["rules"].is_object());
        REQUIRE(params["rule_sources"].is_object());
        for (auto it = params["rules"].begin(); it != params["rules"].end(); ++it) {
            REQUIRE(params["rule_sources"].contains(it.key()));
            REQUIRE(params["rule_sources"][it.key()].is_string());
            CHECK_FALSE(params["rule_sources"][it.key()].get<std::string>().empty());
        }
    }
    CHECK(get_profile("cast")["params"]["rules"]["wall_min_mm"] == 3.0);
    CHECK(get_profile("sla")["params"]["rules"]["drain_hole_min_mm"] == 0.75);
    CHECK(get_profile("sls")["params"]["rules"]["drain_hole_min_mm"] == 3.5);
    CHECK(get_profile("mjf")["params"]["rules"]["min_wall_mm_unsupported"] == 0.5);
    CHECK(get_profile("sheet_metal")["params"]["rules"]["min_thickness_mm"] == 0.609);
    CHECK(get_profile("injection")["params"]["rules"]["rib_thickness_ratio_max"] == 0.6);
    CHECK(get_profile("fdm")["params"]["rules"]["line_width_mm"] == 0.45);
    CHECK(get_profile("cnc_mill")["params"]["rules"]["internal_corner_radius_tool_ratio_min"] == 1.0);
    CHECK(get_profile("cnc_mill")["params"]["rules"]["internal_corner_radius_tool_ratio_recommended"] == 1.1);
    CHECK(get_profile("cnc_mill")["params"]["rules"]["hole_max_depth_to_dia_standard"] == 5.0);
    CHECK(get_profile("lathe")["params"]["rules"]["hole_max_depth_to_dia_standard"] == 5.0);
    CHECK_FALSE(get_profile("cnc_mill")["params"]["rules"].contains("min_tool_diameter_mm"));
    CHECK(get_profile("sla")["params"]["hole_comp_mm"].is_null());
    CHECK_THROWS_AS(fit_clearance("sla", "slip"), DfmError);
    const json overrides = {{"xy_comp", 0.1}};
    CHECK(get_profile("sla", &overrides)["params"]["tolerance_band_mm"].is_null());
}

TEST_CASE("dmls limits follow the supplier and the alloy") {
    // Nothing chosen: a part that passes is acceptable to every listed supplier.
    const json any = get_profile("dmls")["params"];
    CHECK(any["min_wall_mm"] == 1.5);
    CHECK(any["rules"]["min_hole_mm"] == 2.0);
    CHECK(any["rules"]["max_unsupported_hole_mm"] == 6.0);
    CHECK(any["rules"]["max_wall_aspect_ratio"] == 8.0);
    CHECK(any["rules"]["envelope_mm"] == json({245.0, 245.0, 250.0}));
    CHECK(any["overhang"]["max_deg"] == 35.0);  // 316L needs 55 degrees from the plate
    CHECK_FALSE(any["rules"].contains("tolerance_bands_mm"));
    CHECK(any["supplier"].is_null());
    CHECK(any["suppliers"].size() == 5);
    for (const auto& supplier : any["suppliers"])
        for (auto it = supplier["rules"].begin(); it != supplier["rules"].end(); ++it)
            CHECK(supplier["rule_sources"][it.key()].get<std::string>().find("https://") !=
                  std::string::npos);

    json pick = {{"supplier", "Protolabs"}, {"material", "Ti-6Al-4V"}};
    const json ti = get_profile("dmls", &pick)["params"];
    CHECK(ti["alloy"] == "ti6al4v");
    CHECK(ti["min_wall_mm"] == 0.381);
    CHECK(ti["overhang"]["max_deg"] == 45.0);
    CHECK(ti["rules"]["max_wall_aspect_ratio"] == 40.0);
    CHECK(ti["rules"]["min_escape_hole_mm"] == 3.0);  // not published: strictest elsewhere
    CHECK(ti["rules"].contains("tolerance_bands_mm"));
    CHECK_FALSE(ti.contains("_extra_overrides"));

    pick["material"] = "AlSi10Mg";
    CHECK(get_profile("dmls", &pick)["params"]["min_wall_mm"] == 0.762);
    pick["material"] = "Stainless 316L";
    CHECK(get_profile("dmls", &pick)["params"]["overhang"]["max_deg"] == 35.0);
    pick["supplier"] = "acme";
    CHECK_THROWS_AS(get_profile("dmls", &pick), DfmError);
}

TEST_CASE("specific process cues win over generic printing and molding cues") {
    CHECK(resolve_process(json("SLA 3d print a bracket"))["chosen"] == "sla");
    CHECK(resolve_process(json("SLS printed enclosure"))["chosen"] == "sls");
    CHECK(resolve_process(json("MJF printed enclosure"))["chosen"] == "mjf");
    CHECK(resolve_process(json("DMLS titanium bracket"))["chosen"] == "dmls");
    CHECK(resolve_process(json("metal 3D printed bracket"))["chosen"] == "dmls");
    CHECK(resolve_process(json("sand cast a bracket"))["chosen"] == "cast");
    CHECK_THROWS_AS(resolve_process(json("waterjet cut a bracket")), DfmError);
}

TEST_CASE("fit_clearance + modeled_dim (the fit brain)") {
    CHECK(fit_clearance("fdm", "slip") == doctest::Approx(0.40));
    CHECK(fit_clearance("cnc_mill", "press") == doctest::Approx(-0.02));
    CHECK_THROWS_WITH_AS(fit_clearance("sheet_metal", "slip"),
                         "Process 'sheet_metal' has no diametral 'slip' fit class "
                         "(it is a flat/sheet process; holes are cut to size).",
                         DfmError);
    CHECK_THROWS_WITH_AS(fit_clearance("fdm", "snug"),
                         "Unknown fit class 'snug'. Known: ['free', 'location', 'press', 'slip'].",
                         DfmError);

    const json hole = modeled_dim(10.0, "slip", "fdm", true);
    CHECK(hole["modeled_mm"] == doctest::Approx(10.60));  // 10 + 0.40 + 0.20 comp
    CHECK(hole["clearance_mm"] == doctest::Approx(0.40));
    CHECK(hole["hole_comp_mm"] == doctest::Approx(0.20));
    CHECK(hole["rationale"] ==
          "10 mm nominal, fdm slip clearance +0.40 mm, + printed-hole comp 0.20 mm");

    const json press = modeled_dim(12.0, "press", "cnc_mill");
    CHECK(press["modeled_mm"] == doctest::Approx(11.98));  // interference
}

TEST_CASE("resolve_process: the FDM-default ambiguity gate") {
    // Default prior: no cues -> FDM, no question.
    json r = resolve_process(json("a knob"));
    CHECK(r["chosen"] == "fdm");
    CHECK(r["confidence"] == doctest::Approx(0.86));
    CHECK(r["ambiguous"] == false);

    // Explicit keyword short-circuits.
    r = resolve_process(json("3d print a bracket"));
    CHECK(r["chosen"] == "fdm");
    CHECK(r["confidence"] == doctest::Approx(0.95));

    // Rule (c): explicit print + metal -> must_block.
    r = resolve_process(json("3d print this steel gear"));
    CHECK(r["must_block"] == true);
    CHECK(r["ambiguous"] == true);
    CHECK(r["clarification"]["suggested"] == "cnc_mill");

    // Metal pins a metal process; no cues -> CNC default.
    r = resolve_process(json("a steel widget"));
    CHECK(r["chosen"] == "cnc_mill");
    CHECK(r["confidence"] == doctest::Approx(0.9));

    // Rule (a): soft cue within margin of the FDM prior, no anchor -> ask.
    r = resolve_process(json("threaded flat plate, precision"));
    CHECK(r["ambiguous"] == true);
    CHECK(r["must_block"] == false);
    CHECK(r["clarification"]["options"] == json::parse(R"(["cnc_mill","fdm"])"));

    // Plastic reinforces the prior.
    r = resolve_process(json("plastic housing"));
    CHECK(r["chosen"] == "fdm");
    CHECK(r["confidence"] == doctest::Approx(0.9));
}

TEST_CASE("process_block_text: the planner PROCESS BLOCK") {
    const std::string block = process_block_text(get_profile("fdm"));
    CHECK(block.find("PROCESS BLOCK — manufacturing = FDM 3D PRINT / PLA") == 0);
    CHECK(block.find("slip +0.40") != std::string::npos);
    CHECK(block.find("heat set insert (printed threads only ≥ M5)") != std::string::npos);
    CHECK(block.find("Overhangs steeper than 45°") != std::string::npos);

    const std::string inj = process_block_text(get_profile("injection"));
    CHECK(inj.find("Draft REQUIRED ≥ 1°") != std::string::npos);
}

TEST_CASE("dispatch: ownership + envelope") {
    json result;
    std::string err;
    CHECK_FALSE(call("not_ours", json::object(), result, err));
    CHECK(call("dfm_known_processes", json::object(), result, err));
    CHECK(result["ok"] == true);
    CHECK(result["result"].size() == 11);
    CHECK(call("dfm_fit_clearance", json::parse(R"({"process":"fdm","fit_class":"snug"})"),
               result, err));
    CHECK(result["ok"] == false);
    CHECK_FALSE(result.contains("code"));
}

TEST_CASE("golden parity: legacy oracle fields (tests/data/dfm.json)") {
    std::ifstream f(chudware::source::path("core/tests/data/dfm.json"));
    REQUIRE_MESSAGE(f.good(), "dfm.json golden not found in core/tests/data");
    const json cases = json::parse(f);
    for (const json& c : cases) {
        CAPTURE(c["name"]);
        json result;
        std::string err;
        REQUIRE(call(c["method"].get<std::string>(), c["params"], result, err));
        // The historical oracle predates the sourced rules extension. Its
        // existing fields remain a useful independent parity baseline.
        if (c["method"] == "dfm_get_profile" && result.value("ok", false)) {
            result["result"]["params"].erase("rules");
            result["result"]["params"].erase("rule_sources");
        }
        CHECK_MESSAGE(result == c["result"],
                      "parity diff\n  got: " << result.dump() << "\n  oracle: "
                                              << c["result"].dump());
    }
}
