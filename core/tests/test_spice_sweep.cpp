// core/tests/test_spice_sweep.cpp — parallel SPICE parameter sweep.
//
// (a) R-divider sweep [1k,2k,5k,10k] matches serial single-run results (exact)
// (b) Parallel uses >1 worker when governor allots them; not slower than serial
//     for a big sweep (both wall-times printed)
// (c) Result order matches input order
// (d) 1-point sweep works
//
// Deterministic fixed inputs. Wall-times are printed (no expected-time asserts
// beyond "parallel not slower than serial" with a small slack).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <limits>
#include <vector>

#include <nlohmann/json.hpp>

#include "environment_test_support.h"
#include "sim/sim_cache.h"
#include "sim/spice.h"
#include "sim/spice_sweep.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

using nlohmann::json;
using chudware::sim::spice_simulate;
using chudware::sim::spice_sweep;
using chudware::sim::spice_sweep_serial;
using chudware::sim::SpiceSweepStats;

namespace {

// Voltage divider: V=3.3 across R1 (top, swept) and R2=2k to ground; probe V(OUT).
json divider_circuit(double r1 = 1000.0, double r2 = 2000.0, double v = 3.3) {
    return json{
        {"nodes", json::array({"0", "in", "OUT"})},
        {"devices",
         json::array({
             json{{"kind", "V"},
                  {"name", "V1"},
                  {"nodes", json::array({"in", "0"})},
                  {"value", v},
                  {"params", json::object()}},
             json{{"kind", "R"},
                  {"name", "R1"},
                  {"nodes", json::array({"in", "OUT"})},
                  {"value", r1},
                  {"params", json::object()}},
             json{{"kind", "R"},
                  {"name", "R2"},
                  {"nodes", json::array({"OUT", "0"})},
                  {"value", r2},
                  {"params", json::object()}},
         })},
        {"models", json::object()},
        {"params", json{{"TEMP", 27}}},
    };
}

json op_study() {
    return json{{"analyses", json::array({json{{"type", "op"}}})},
                {"probes", json::array({"V(OUT)"})}};
}

// Compare physical OP outputs. Cache metadata may differ between paths.
bool op_equal(const json& a, const json& b, double eps = 1e-12) {
    if (!a.contains("op") || !b.contains("op")) return false;
    if (!a["op"].contains("V(OUT)") || !b["op"].contains("V(OUT)")) return false;
    const double va = a["op"]["V(OUT)"].get<double>();
    const double vb = b["op"]["V(OUT)"].get<double>();
    if (!std::isfinite(va) || !std::isfinite(vb)) return false;
    if (std::abs(va - vb) > eps) return false;
    if (a.contains("convergence") && b.contains("convergence")) {
        if (a["convergence"].value("op", false) != b["convergence"].value("op", false))
            return false;
    }
    return true;
}


}  // namespace

TEST_CASE("spice_sweep: 1-point sweep works") {
    const auto t0 = std::chrono::steady_clock::now();
    json circuit = divider_circuit();
    json study = op_study();
    std::vector<double> values = {1000.0};
    SpiceSweepStats st;
    auto out = spice_sweep(circuit, "R1", values, study, &st);
    REQUIRE(out.size() == 1);
    REQUIRE(out[0]["convergence"].value("op", false));
    // Vout = 3.3 * 2k/(1k+2k) = 2.2
    CHECK(out[0]["op"]["V(OUT)"].get<double>() == doctest::Approx(2.2).epsilon(1e-9));
    CHECK(out[0]["value"].get<double>() == doctest::Approx(1000.0));
    CHECK(st.n_points == 1);
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
            .count();
    std::printf("[spice_sweep] 1-point V(OUT)=%.6f wall=%.3f ms (sweep_stats=%.3f ms)\n",
                out[0]["op"]["V(OUT)"].get<double>(), ms, st.wall_ms);
}

TEST_CASE("spice_sweep: divider R sweep parity + order vs serial single-runs") {
    const auto t0 = std::chrono::steady_clock::now();
    chudware::sim::cache::clear();
    json circuit = divider_circuit();
    json study = op_study();
    const std::vector<double> values = {1000.0, 2000.0, 5000.0, 10000.0};

    // Serial single-run baseline (hand-applied param, direct spice_simulate).
    std::vector<json> serial_direct;
    serial_direct.reserve(values.size());
    for (double r : values) {
        json c = divider_circuit(r);
        json res = spice_simulate(c, study);
        res["value"] = r;
        serial_direct.push_back(std::move(res));
    }

    SpiceSweepStats serial_st, parallel_st;
    auto serial = spice_sweep_serial(circuit, "R1", values, study, &serial_st);
    auto parallel = spice_sweep(circuit, "R1", values, study, &parallel_st);

    REQUIRE(serial.size() == values.size());
    REQUIRE(parallel.size() == values.size());
    REQUIRE(serial_direct.size() == values.size());

    // (c) order matches input order
    for (std::size_t i = 0; i < values.size(); ++i) {
        CHECK(parallel[i]["value"].get<double>() == doctest::Approx(values[i]));
        CHECK(serial[i]["value"].get<double>() == doctest::Approx(values[i]));
    }

    // (a) exact parity: parallel == serial helper == direct single-runs
    for (std::size_t i = 0; i < values.size(); ++i) {
        REQUIRE(parallel[i]["convergence"].value("op", false));
        REQUIRE(serial[i]["convergence"].value("op", false));
        REQUIRE(serial_direct[i]["convergence"].value("op", false));
        CHECK(op_equal(parallel[i], serial[i]));
        CHECK(op_equal(parallel[i], serial_direct[i]));
        // Analytic: Vout = 3.3 * R2 / (R1 + R2), R2=2000
        // and the solver's floor of 1e-12 S from the node to ground.
        const double expect = 3.3 / values[i] / (1.0 / values[i] + 1.0 / 2000.0 + 1e-12);
        CHECK(parallel[i]["op"]["V(OUT)"].get<double>() ==
              doctest::Approx(expect).epsilon(1e-12));
    }

    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
            .count();
    std::printf(
        "[spice_sweep] parity R=[1k,2k,5k,10k] serial=%.3f ms parallel=%.3f ms "
        "workers=%d total=%.3f ms\n",
        serial_st.wall_ms, parallel_st.wall_ms, parallel_st.workers, ms);
    for (std::size_t i = 0; i < values.size(); ++i) {
        std::printf("  R1=%.0f V(OUT)=%.9f\n", values[i],
                    parallel[i]["op"]["V(OUT)"].get<double>());
    }
}

TEST_CASE("spice_sweep: big sweep parallel not slower than serial + multi-worker") {
    // Force a multi-worker allotment so (b) is testable on any host.
    chudware::test::setOrUnsetEnvironment("CHUDWARE_GOVERNOR", nullptr);
    chudware::test::setOrUnsetEnvironment("CHUDWARE_SIM_THREADS", "4");
    (void)chudware::pool::reconfigure_shared(0, "spice_sweep_test_prep");
    json circuit = divider_circuit();
    json study = op_study();
    SpiceSweepStats short_st;
    const auto short_sweep = spice_sweep(circuit, "R1", {500.0, 750.0}, study, &short_st);
    CHECK(short_sweep.size() == 2);
    CHECK(short_st.workers <= 2);
    CHECK(chudware::pool::shared().max_workers() == 4);
    std::vector<double> values;
    values.reserve(48);
    for (int i = 0; i < 48; ++i) values.push_back(500.0 + 250.0 * i);  // 500..12250

    // A single 48-point sweep can be shorter than one scheduler time slice. Time
    // equal cold batches, alternating which goes first. Include every sample.
    constexpr int rounds = 6;
    double serial_ms = 0.0, parallel_ms = 0.0;
    SpiceSweepStats serial_st, parallel_st;
    for (int round = 0; round < rounds; ++round) {
        CAPTURE(round);
        std::vector<json> serial, parallel;
        for (int pass = 0; pass < 2; ++pass) {
            chudware::sim::cache::clear();
            if ((round + pass) % 2 == 0)
                serial = spice_sweep_serial(circuit, "R1", values, study, &serial_st);
            else
                parallel = spice_sweep(circuit, "R1", values, study, &parallel_st);
        }
        serial_ms += serial_st.wall_ms;
        parallel_ms += parallel_st.wall_ms;
        REQUIRE(serial.size() == values.size());
        REQUIRE(parallel.size() == values.size());
        for (std::size_t i = 0; i < values.size(); ++i) {
            CHECK(parallel[i]["value"].get<double>() == doctest::Approx(values[i]));
            REQUIRE(parallel[i]["convergence"].value("op", false));
            CHECK(op_equal(parallel[i], serial[i]));
        }
        CHECK(parallel_st.workers > 1);
        CHECK(chudware::pool::shared().max_workers() >= parallel_st.workers);
    }

    // Apply the fixed scheduling allowance once to the entire batch.
    CHECK(parallel_ms <= serial_ms * 1.10 + 1.0);
    std::printf(
        "[spice_sweep] big N=%d serial=%.3f ms parallel=%.3f ms workers=%d "
        "speedup=%.2fx plan='%s'\n",
        rounds * parallel_st.n_points, serial_ms, parallel_ms, parallel_st.workers,
        (parallel_ms > 0.0) ? (serial_ms / parallel_ms) : 0.0,
        parallel_st.plan_report.c_str());

    // Restore a modest shared pool for any later tests in-process.
    chudware::test::setOrUnsetEnvironment("CHUDWARE_SIM_THREADS", "2");
    (void)chudware::pool::reconfigure_shared(0, "spice_sweep_test_restore");
    chudware::test::setOrUnsetEnvironment("CHUDWARE_SIM_THREADS", nullptr);
}

TEST_CASE("spice_sweep: invalid parameter and non-finite point fail honestly") {
    const json circuit = divider_circuit();
    const json study = op_study();

    const auto unknown =
        spice_sweep_serial(circuit, "DOES_NOT_EXIST", std::vector<double>{1.0}, study);
    REQUIRE(unknown.size() == 1);
    CHECK_FALSE(unknown[0]["convergence"]["sweep"].get<bool>());
    CHECK(unknown[0].value("cache_reason", std::string()) == "invalid_input");

    const auto nonfinite = spice_sweep_serial(
        circuit, "R1",
        std::vector<double>{std::numeric_limits<double>::quiet_NaN()}, study);
    REQUIRE(nonfinite.size() == 1);
    CHECK_FALSE(nonfinite[0]["convergence"]["sweep"].get<bool>());
    CHECK(nonfinite[0]["value"].is_null());
}

TEST_CASE("spice_sweep: empty values returns empty") {
    SpiceSweepStats st;
    auto out = spice_sweep(divider_circuit(), "R1", {}, op_study(), &st);
    CHECK(out.empty());
    CHECK(st.n_points == 0);
}

TEST_CASE("SPICE diode terminal current balances the series load across analyses") {
    // The diode and resistor carry the same current, including the transient
    // CJO companion and small-signal displacement current. A nonzero source
    // phase catches probes that discard the imaginary part.
    json circuit = json::parse(R"({
        "nodes":["0","in","out"],
        "params":{"TEMP":60},
        "models":{"DX":{"type":"d","IS":2.52e-9,"N":1.752,"RS":15,"CJO":5e-9}},
        "devices":[
            {"kind":"V","name":"V1","nodes":["in","0"],"value":5,
             "params":{"ac":{"mag":1,"phase":25},
                       "waveform":{"type":"SIN","vo":5,"va":0.5,"f":10000}}},
            {"kind":"D","name":"D1","nodes":["in","out"],"model":"DX","params":{}},
            {"kind":"R","name":"R1","nodes":["out","0"],"value":1000,"params":{}}
        ]})");
    json study = json::parse(R"study({
        "probes":["V(out)","I(D1)","I(R1)","I(V1)"],
        "analyses":[{"type":"op"},
                    {"type":"dc","source":"V1","start":-1,"stop":5,"step":1},
                    {"type":"ac","sweep":"lin","points":3,"fstart":1000,"fstop":1000000},
                    {"type":"tran","tstep":1e-6,"tstop":3e-4}]
    })study");
    const auto result = spice_simulate(circuit, study);
    for (const auto* analysis : {"op", "dc", "ac", "tran"}) {
        CAPTURE(analysis);
        REQUIRE_MESSAGE(result.at("convergence").value(analysis, false), result.value("log", json::array()).dump());
    }
    const auto& op = result.at("op");
    REQUIRE(op.at("I(D1)").get<double>() > 0.003);
    CHECK(std::abs(op.at("I(D1)").get<double>() - op.at("V(out)").get<double>()/1000) < 1e-10);
    for (const auto* analysis : {"dc", "tran"}) {
        CAPTURE(analysis);
        const auto& t = result.at(analysis).at("traces");
        const auto& diode = t.at("I(D1)");
        REQUIRE(diode.size() >= 7);
        for (size_t k = 0; k < diode.size(); ++k) {
            const double amps = diode.at(k).get<double>();
            CHECK(std::abs(amps - t.at("I(R1)").at(k).get<double>()) < 1e-10);
            CHECK(std::abs(amps + t.at("I(V1)").at(k).get<double>()) < 1e-10);
        }
    }
    CHECK(result.at("dc").at("traces").at("I(D1)").at(0).get<double>() < 0.0);
    for (const auto* field : {"mag", "phase_deg"}) {
        CAPTURE(field);
        const auto& values = result.at("ac").at(field);
        REQUIRE(values.at("I(D1)").size() == 3);
        for (size_t k = 0; k < 3; ++k)
            CHECK(values.at("I(D1)").at(k).get<double>() ==
                  doctest::Approx(values.at("I(R1)").at(k).get<double>()).epsilon(1e-10));
    }
    // UIC skips the initial solve. Never reuse a previous analysis's stamp
    // for its zero-voltage first sample.
    auto uic = study;
    uic["analyses"].at(3)["uic"] = true;
    const auto started = spice_simulate(circuit, uic);
    REQUIRE(started.at("convergence").value("tran", false));
    const auto& current = started.at("tran").at("traces").at("I(D1)");
    CHECK(current.at(0).get<double>() == 0.0);
    CHECK(current.at(1).get<double>() > 0.003);

    // Probing is observational. It cannot change the next Newton iteration.
    study["probes"] = json::array({"V(out)"});
    const auto control = spice_simulate(circuit, study);
    CHECK(control.at("tran").at("traces").at("V(out)") == result.at("tran").at("traces").at("V(out)"));
}

TEST_CASE("SPICE forward limiting converges to the diode load line above the critical voltage") {
    // A fixed clamp on every linearization flattens the final I-V law. Use the
    // inverse Shockley relation here, independent of the Newton companions.
    auto circuit = json::parse(R"({
        "nodes":["0","in","out"],
        "models":{"DX":{"type":"d","IS":1e-14,"N":1}},
        "devices":[
            {"kind":"V","name":"V1","nodes":["in","0"],"value":10,"params":{}},
            {"kind":"D","name":"D1","nodes":["in","out"],"model":"DX","params":{}},
            {"kind":"R","name":"R1","nodes":["out","0"],"value":330,"params":{}}
        ]
    })");
    const auto study = json::parse(R"study({
        "probes":["I(D1)","V(out)"],
        "options":{"reltol":1e-9,"vntol":1e-10},
        "analyses":[{"type":"op"},
                    {"type":"dc","source":"V1","start":1,"stop":10,"step":1},
                    {"type":"tran","uic":true,"tstep":1e-6,"tstop":2e-6}]
    })study");
    constexpr double vt = 1.380649e-23 * 300.15 / 1.602176634e-19;
    for (double rs : {0.0, 15.0}) {
        CAPTURE(rs);
        circuit["models"]["DX"]["RS"] = rs;
        const auto result = spice_simulate(circuit, study);
        for (const char* kind : {"op", "dc", "tran"})
            REQUIRE(result.at("convergence").at(kind).get<bool>());
        const auto check = [&](double bias, double amps) {
            CAPTURE(bias);
            REQUIRE(amps > 0.0);
            CHECK(std::abs((330 + rs) * amps + vt * std::log1p(amps / 1e-14) - bias) < 1e-7);
        };
        check(10.0, result.at("op").at("I(D1)").get<double>());
        const auto& sweep = result.at("dc").at("traces").at("I(D1)");
        REQUIRE(sweep.size() == 10);
        for (size_t i = 0; i < sweep.size(); ++i) check(i + 1.0, sweep.at(i).get<double>());
        check(10.0, result.at("tran").at("traces").at("I(D1)").at(1).get<double>());
    }
}
