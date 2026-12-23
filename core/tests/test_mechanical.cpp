// core/tests/test_mechanical.cpp — AGMA gear check + ISO 281 bearing life
// (OCCT-free). Mirrors engine_oracle/mechanical/test_gear_bearing.py (the Shigley
// worked examples, validation errors) plus a GOLDEN parity replay of
// tests/data/mechanical.json (generated from the live oracle by
// core/tests/data/gen_r4e6_fixtures.py at the MCP-envelope level).
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <fstream>

#include "mechanical/mechanical.h"

using namespace chudware::mechanical;
using nlohmann::json;

TEST_CASE("gear_check: Shigley Ch. 14 worked example") {
    const json r = gear_check(json::parse(R"({
        "Wt": 1000, "module": 4, "face_width": 50, "pitch_diameter": 100,
        "J": 0.36, "I": 0.107, "Ko": 1.25, "Kv": 1.52, "Ks": 1.0, "Km": 1.8, "Cf": 1.0
    })"));
    CHECK(r["sigma_bending_MPa"] == doctest::Approx(47.5).epsilon(1e-3));
    CHECK(r["sigma_contact_MPa"] == doctest::Approx(483.0).epsilon(1e-3));
    CHECK(r["SF_bending"].is_null());
    CHECK(r["SF_contact"].is_null());
    CHECK(r["disclaimer"].get<std::string>().find("Preliminary") != std::string::npos);
}

TEST_CASE("bearing_life: static load and what is not checked") {
    // Hand: P0 = max(1000, 0.6 x 1000 + 0.5 x 8000) = 4600 N against C0 = 4000 N.
    const json r = bearing_life({{"C", 14000}, {"C0", 4000}, {"Fr", 1000}, {"Fa", 8000}});
    CHECK(r["static_safety_factor"].get<double>() == doctest::Approx(4000.0 / 4600.0));
    const std::string notes = r["notes"].dump();
    CHECK(notes.find("1000 rpm") != std::string::npos);
    CHECK(notes.find("over half of C") != std::string::npos);
    CHECK(notes.find("dent the races") != std::string::npos);
    const json plain = bearing_life({{"C", 14000}, {"Fr", 1000}, {"n_rpm", 500}});
    CHECK(plain["static_safety_factor"].is_null());
    CHECK(plain["notes"][0].get<std::string>().find("not checked") != std::string::npos);
}

TEST_CASE("gear_check: Shigley Ex. 14-4 in SI") {
    // 17 and 52 teeth, module 2.5, 38.1 mm face, 744.67 N, grade 1 steel of 240 and 200 HB.
    json in = {{"Wt", 744.67}, {"module", 2.5}, {"face_width", 38.1}, {"pitch_diameter", 42.5}, {"J", 0.30}, {"I", 0.121},
               {"Kv", 1.377}, {"Ks", 1.4708}, {"Km", 1.22},
               {"allowable_bending_stress", 216.22 * 0.977 / 0.85}, {"allowable_contact_stress", 732.8 * 0.948 / 0.85}};
    const json pinion = gear_check(in);
    CHECK(pinion["sigma_bending_MPa"].get<double>() == doctest::Approx(64.44).epsilon(2e-3));
    CHECK(pinion["sigma_contact_MPa"].get<double>() == doctest::Approx(585.3).epsilon(2e-3));
    CHECK(pinion["SF_bending"].get<double>() == doctest::Approx(3.856).epsilon(2e-3));
    CHECK(pinion["SF_contact"].get<double>() == doctest::Approx(1.397).epsilon(2e-3));
    CHECK(pinion["SF_contact_load"].get<double>() == doctest::Approx(1.952).epsilon(3e-3));  // part (c) of the example
    in["J"] = 0.40;
    in["Ks"] = 1.4829;
    in["allowable_bending_stress"] = 194.9 * 0.996 / 0.85;
    in["allowable_contact_stress"] = 644 * 0.973 * 1.005 / 0.85;
    const json gear = gear_check(in);
    CHECK(gear["SF_bending"].get<double>() == doctest::Approx(4.688).epsilon(2e-3));
    CHECK(gear["SF_contact"].get<double>() == doctest::Approx(1.261).epsilon(2e-3));
    // What was left out is named, and a pre-1988 dynamic factor cannot lower the stress.
    CHECK(gear["notes"][0].get<std::string>().find("Ko, KB, Cf") != std::string::npos);
    in["Kv"] = 0.73;
    CHECK_THROWS_WITH_AS(gear_check(in), doctest::Contains("reciprocal"), MechError);
}

TEST_CASE("spur_mesh: contact ratio and interference from the tooth geometry") {
    const double phi = std::acos(-1.0) / 9;
    for (const auto& [z1, z2] : {std::pair{20, 60}, {17, 52}, {18, 36}, {16, 101}, {30, 30}, {12, 60}, {12, 12}}) {
        // Walk along the line of action and count what lies inside both tip circles and between the
        // two points where it touches the base circles.
        const double r1 = z1 / 2.0, r2 = z2 / 2.0, length = (r1 + r2) * std::sin(phi), step = 1e-5;
        double used = 0;
        for (double s = step / 2; s < length; s += step)
            if (std::hypot(r1 * std::cos(phi), s) <= r1 + 1 && std::hypot(r2 * std::cos(phi), length - s) <= r2 + 1) used += step;
        const SpurMesh mesh = spur_mesh(z1, z2);
        CHECK(mesh.contact_ratio == doctest::Approx(used / (std::acos(-1.0) * std::cos(phi))).epsilon(1e-4));
        // Interference: the gear's tip circle passes the point where the line touches the pinion's base circle.
        CHECK((z1 < mesh.min_pinion_teeth) == (std::hypot(r2 * std::cos(phi), length) < r2 + 1));
    }
    // Largest gear for each pinion, the table in Shigley 13-7.
    for (const auto& [pinion, gear] : {std::pair{13, 16}, {14, 26}, {15, 45}, {16, 101}, {17, 1309}}) {
        CHECK(pinion >= spur_mesh(pinion, gear).min_pinion_teeth);
        CHECK(pinion < spur_mesh(pinion, gear + 1).min_pinion_teeth);
    }
}

TEST_CASE("gear_check: mate_teeth") {
    json in = {{"Wt", 1000}, {"module", 3}, {"face_width", 30}, {"pitch_diameter", 42}, {"J", 0.3}, {"I", 0.1}};
    const auto said = [](const json& r) { return r["notes"].dump(); };
    json r = gear_check(in);
    CHECK(r["contact_ratio"].is_null());
    CHECK(said(r).find("interference and undercut are not checked") != std::string::npos);
    CHECK(said(r).find("scuffing") != std::string::npos);
    in["mate_teeth"] = 26;
    r = gear_check(in);
    CHECK(r["contact_ratio"].get<double>() > 1.4);
    CHECK(said(r).find("Interference") == std::string::npos);
    CHECK(said(r).find("undercut and weaker") != std::string::npos);
    in["mate_teeth"] = 60;
    CHECK(gear_check(in)["notes"][0].get<std::string>().find("needs 16 at this ratio") != std::string::npos);
    in["mate_teeth"] = 10;
    CHECK_THROWS_WITH_AS(gear_check(in), doctest::Contains("smaller gear"), MechError);
    in["mate_teeth"] = 60;
    in["pitch_diameter"] = 43.5;
    CHECK_THROWS_WITH_AS(gear_check(in), doctest::Contains("whole number"), MechError);
}

TEST_CASE("gear_check: safety factors + validation") {
    const json r = gear_check(json::parse(R"({
        "Wt": 1000, "module": 4, "face_width": 50, "pitch_diameter": 100,
        "J": 0.36, "I": 0.107, "allowable_bending_stress": 200.0,
        "allowable_contact_stress": 1200.0
    })"));
    CHECK(r["SF_bending"].is_number());
    CHECK(r["SF_bending"].get<double>() > 1.0);
    CHECK(r["SF_contact"].is_number());

    CHECK_THROWS_WITH_AS(gear_check(json::parse(
                             R"({"Wt":500,"module":0,"face_width":25,"pitch_diameter":60,"J":0.4,"I":0.12})")),
                         "face_width, module, and pitch_diameter must be positive.", MechError);
    CHECK_THROWS_WITH_AS(gear_check(json::parse(
                             R"({"Wt":500,"module":2.5,"face_width":25,"pitch_diameter":60,"J":0,"I":0.12})")),
                         "Geometry factors J and I must be positive.", MechError);
    CHECK_THROWS_WITH_AS(gear_check(json::parse(
                             R"({"Wt":-5,"module":2.5,"face_width":25,"pitch_diameter":60,"J":0.4,"I":0.12})")),
                         "Tangential load Wt must be positive.", MechError);
}

TEST_CASE("bearing_life: Shigley Ch. 11 worked example + validation") {
    const json r = bearing_life(json::parse(R"({
        "C": 30000, "Fr": 8000, "Fa": 0, "n_rpm": 1200, "bearing_type": "ball"
    })"));
    CHECK(r["L10_million_rev"] == doctest::Approx(52.734).epsilon(1e-3));
    CHECK(r["L10h_hours"] == doctest::Approx(732.4).epsilon(1e-3));
    CHECK(r["P_equiv_N"] == doctest::Approx(8000.0));
    CHECK(r["p_exponent"] == doctest::Approx(3.0));

    const json roller = bearing_life(json::parse(
        R"({"C":50000,"Fr":10000,"Fa":2500,"n_rpm":900,"bearing_type":"roller",
            "X":0.4,"Y":1.5,"bearing_designation":"NU205"})"));
    CHECK(roller["p_exponent"] == doctest::Approx(10.0 / 3.0));
    // 0.4 x 10000 + 1.5 x 2500 = 7750 N is less than the radial load itself, so P = Fr.
    CHECK(roller["P_equiv_N"] == doctest::Approx(10000));
    CHECK(roller["load_basis"].get<std::string>().find("P = Fr") != std::string::npos);
    CHECK(roller["bearing_designation"] == "NU205");

    CHECK_THROWS_WITH_AS(bearing_life(json::parse(R"({"C":0,"Fr":8000})")),
                         "Dynamic load rating C must be positive. "
                         "Supply C from the bearing manufacturer's datasheet.",
                         MechError);
    CHECK_THROWS_WITH_AS(bearing_life(json::parse(R"({"C":30000,"Fr":0,"Fa":0})")),
                         "At least one of Fr (radial) or Fa (axial) must be positive.",
                         MechError);
    CHECK_THROWS_WITH_AS(
        bearing_life(json::parse(R"({"C":30000,"Fr":8000,"bearing_type":"needle"})")),
        "bearing_type must be 'ball' or 'roller', got 'needle'.", MechError);
    CHECK_THROWS_WITH_AS(bearing_life(json::parse(R"({"C":30000,"Fr":8000,"X":0,"Y":0})")),
                         "Equivalent bearing load P = X*Fr + Y*Fa must be positive.", MechError);
    CHECK_THROWS_WITH_AS(bearing_life(json::parse(R"({"C":30000,"Fr":8000,"n_rpm":0})")),
                         "Shaft speed n_rpm must be positive.", MechError);
}

TEST_CASE("bearing_life: an axial load is never left out") {
    // JTEKT bearing knowledge, calculation examples 1 to 3: 6308, C = 50.9 kN, C0 = 24.0 kN, Fr = 3500 N,
    // 800 rpm. With Fa = 1000 N the catalogue's f0 gives Y = 1.82, P = 3780 N and 50 900 h. The table used
    // here has no f0; it lands 1 % above that load.
    json in = {{"C", 50900}, {"C0", 24000}, {"Fr", 3500}, {"Fa", 1000}, {"n_rpm", 800}};
    const json r = bearing_life(in);
    CHECK(r["P_equiv_N"].get<double>() == doctest::Approx(3780).epsilon(0.015));
    CHECK(r["L10h_hours"].get<double>() == doctest::Approx(50900).epsilon(0.04));
    CHECK(r["load_basis"].get<std::string>().find("above e") != std::string::npos);
    // The published factors, given by hand, give the published answer.
    json given = in;
    given.erase("C0");
    given["X"] = 0.56;
    given["Y"] = 1.82;
    CHECK(bearing_life(given)["P_equiv_N"].get<double>() == doctest::Approx(3780).epsilon(1e-6));
    CHECK(bearing_life(given)["L10h_hours"].get<double>() == doctest::Approx(50900).epsilon(1e-3));
    // Example 6: 6309, C0 = 29.5 kN, Fr = 4000 N, Fa = 2400 N, Y = 1.54.
    const json six = bearing_life({{"C", 58700}, {"C0", 29500}, {"Fr", 4000}, {"Fa", 2400}, {"n_rpm", 1000}});
    CHECK(six["P_equiv_N"].get<double>() == doctest::Approx(0.56 * 4000 + 1.54 * 2400).epsilon(0.015));
    // Below e the axial load really does not count, and the answer says so.
    in["Fa"] = 300;
    CHECK(bearing_life(in)["P_equiv_N"].get<double>() == doctest::Approx(3500));
    CHECK(bearing_life(in)["load_basis"].get<std::string>().find("does not count") != std::string::npos);

    // Nothing to compute the factors from: no life, and the reply names what is missing.
    json result;
    std::string err;
    for (json bad : {json{{"C", 50900}, {"Fr", 1000}, {"Fa", 3000}},
                     json{{"C", 50900}, {"Fr", 1000}, {"Fa", 3000}, {"X", 1.0}, {"Y", 0.0}},
                     json{{"C", 50900}, {"C0", 24000}, {"Fr", 1000}, {"Fa", 3000}, {"bearing_type", "roller"}}}) {
        CHECK(call("bearing_life", bad, result, err));
        CHECK(result["ok"] == false);
        CHECK(result["code"] == "invalid_input");
        CHECK(result["error"].get<std::string>().find("'Y'") != std::string::npos);
        CHECK_FALSE(result.contains("L10h_hours"));
    }
    CHECK_THROWS_WITH_AS(bearing_life({{"C", 50900}, {"Fr", 1000}, {"Fa", 3000}, {"Y", 1.5}}),
                         doctest::Contains("'X'"), MechError);
    CHECK_THROWS_AS(bearing_life({{"C", 50900}, {"Fr", 1000}, {"Fa", -3000}, {"X", 0.56}, {"Y", 1.5}}), MechError);
    CHECK_THROWS_AS(bearing_life({{"C", 50900}, {"Fr", 1000}, {"Fa", "3000"}}), MechError);
}

TEST_CASE("dispatch: ownership + ok envelope") {
    json result;
    std::string err;
    CHECK_FALSE(call("not_ours", json::object(), result, err));
    CHECK(call("gear_check",
               json::parse(R"({"Wt":1000,"module":4,"face_width":50,"pitch_diameter":100,
                               "J":0.36,"I":0.107})"),
               result, err));
    CHECK(result["ok"] == true);
    CHECK(result.contains("sigma_bending_MPa"));
    // Oracle ValueError -> _err()'s {"ok":false,"error"} (no code).
    CHECK(call("bearing_life", json::parse(R"({"C":0,"Fr":8000})"), result, err));
    CHECK(result["ok"] == false);
    CHECK_FALSE(result.contains("code"));
}

TEST_CASE("golden parity: every oracle fixture deep-equals (tests/data/mechanical.json)") {
    std::ifstream f(chudware::source::path("core/tests/data/mechanical.json"));
    REQUIRE_MESSAGE(f.good(), "mechanical.json golden not found in core/tests/data");
    const json cases = json::parse(f);
    for (const json& c : cases) {
        CAPTURE(c["name"]);
        json result;
        std::string err;
        REQUIRE(call(c["method"].get<std::string>(), c["params"], result, err));
        CHECK_MESSAGE(result == c["result"],
                      "parity diff\n  got: " << result.dump() << "\n  oracle: "
                                              << c["result"].dump());
    }
}
