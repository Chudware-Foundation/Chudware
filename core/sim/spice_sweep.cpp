// Parallel SPICE parameter sweep — see spice_sweep.h.
#include "sim/spice_sweep.h"

#include "sim/spice.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

namespace chudware::sim {
namespace {

using nlohmann::json;
using clock = std::chrono::steady_clock;

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}


json sweep_error(double value, const std::string& message) {
    return json{{"value", std::isfinite(value) ? json(value) : json(nullptr)},
                {"error", message},
                {"log", json::array({"sweep: " + message})},
                {"convergence", json{{"sweep", false}}},
                {"cache_hit", false},
                {"cache_reason", "invalid_input"}};
}

json sweep_cancelled(double value) {
    return json{{"value", std::isfinite(value) ? json(value) : json(nullptr)},
                {"ok", false},
                {"cancelled", true},
                {"error", "simulation cancelled"},
                {"message", "SPICE sweep cancelled"},
                {"log", json::array({"sweep: simulation cancelled"})},
                {"convergence", json{{"sweep", false}}},
                {"cache_hit", false},
                {"cache_reason", "cancelled"}};
}

bool parameter_exists(const json& circuit, const std::string& param) {
    if (param.empty() || !circuit.is_object()) return false;
    if (circuit.contains("devices") && circuit["devices"].is_array())
        for (const json& device : circuit["devices"])
            if (device.is_object() && device.value("name", std::string()) == param) return true;
    if (circuit.contains("params") && circuit["params"].is_object())
        for (const std::string& key : {param, upper(param), lower(param)})
            if (circuit["params"].contains(key)) return true;
    return false;
}
// Mirror spice.cpp's apply_step_param: device name match sets value; else circuit
// params (case-insensitive key, or insert as-is).
void apply_step_param(json& circ, const std::string& param, double value) {
    bool hit = false;
    if (circ.contains("devices") && circ["devices"].is_array()) {
        for (json& d : circ["devices"]) {
            if (d.value("name", std::string()) == param) {
                d["value"] = value;
                hit = true;
            }
        }
    }
    if (hit) return;
    if (!circ.contains("params") || !circ["params"].is_object()) circ["params"] = json::object();
    json& params = circ["params"];
    for (const std::string& key : {param, upper(param), lower(param)}) {
        if (params.contains(key)) {
            params[key] = value;
            return;
        }
    }
    params[param] = value;
}

// Normalize `analysis` into a full study object (analyses + probes).
json make_study(const json& analysis) {
    if (analysis.is_object() && analysis.contains("analyses") && analysis["analyses"].is_array()) {
        return analysis;
    }
    json study = json::object();
    if (analysis.is_object() && analysis.contains("type")) {
        study["analyses"] = json::array({analysis});
    } else {
        study["analyses"] = json::array({json{{"type", "op"}}});
    }
    if (analysis.is_object() && analysis.contains("probes")) {
        study["probes"] = analysis["probes"];
    } else {
        study["probes"] = json::array();
    }
    if (analysis.is_object() && analysis.contains("options")) {
        study["options"] = analysis["options"];
    }
    return study;
}

// Rough per-point working-set estimate so the governor can size workers without
// oversubscribing RAM. Small OP circuits are ~tens of KB; pad generously.
uint64_t estimate_sweep_bytes(const json& circuit, int n_points) {
    const int n_dev = (circuit.contains("devices") && circuit["devices"].is_array())
                          ? static_cast<int>(circuit["devices"].size())
                          : 4;
    const int n_nodes = (circuit.contains("nodes") && circuit["nodes"].is_array())
                            ? static_cast<int>(circuit["nodes"].size())
                            : 4;
    // Dense MNA ~ O(n^2) doubles + JSON clones + Eigen temps.
    const uint64_t per =
        static_cast<uint64_t>(std::max(n_dev, 1) + std::max(n_nodes, 1)) * 4096ull + (256ull << 10);
    return per * static_cast<uint64_t>(std::max(n_points, 1));
}

template <bool Cancellable>
json run_one(const json& circuit, const std::string& param, double value, const json& study,
             const SimCancelToken& cancel_token) {
    if constexpr (Cancellable) {
        if (cancel_token->load(std::memory_order_relaxed))
            return sweep_cancelled(value);
    }
    if (!std::isfinite(value)) return sweep_error(value, "sweep values must be finite");
    if (!parameter_exists(circuit, param))
        return sweep_error(value, "parameter '" + param + "' does not name a device or circuit param");
    json c = circuit;  // deep copy
    apply_step_param(c, param, value);
    json res = spice_simulate(c, study, cancel_token);
    res["value"] = value;
    return res;
}

}  // namespace

std::vector<json> spice_sweep_serial(const json& circuit, const std::string& param,
                                     const std::vector<double>& values, const json& analysis,
                                     SpiceSweepStats* stats,
                                     const SimCancelToken& cancel_token) {
    const auto t0 = clock::now();
    const json study = make_study(analysis);
    std::vector<json> out;
    out.reserve(values.size());
    if (cancel_token) {
        for (double v : values) {
            if (cancel_token->load(std::memory_order_relaxed)) {
                out.push_back(sweep_cancelled(v));
                break;
            }
            out.push_back(run_one<true>(circuit, param, v, study, cancel_token));
        }
    } else {
        for (double v : values)
            out.push_back(run_one<false>(circuit, param, v, study, {}));
    }
    if (stats) {
        stats->workers = 1;
        stats->n_points = static_cast<int>(out.size());
        stats->wall_ms =
            std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        stats->plan_report = "serial";
    }
    return out;
}

std::vector<json> spice_sweep(const json& circuit, const std::string& param,
                              const std::vector<double>& values, const json& analysis,
                              SpiceSweepStats* stats, const SimCancelToken& cancel_token) {
    const auto t0 = clock::now();
    const int n = static_cast<int>(values.size());
    if (n <= 0) {
        if (stats) {
            stats->workers = 1;
            stats->n_points = 0;
            stats->wall_ms = 0.0;
            stats->plan_report = "empty";
        }
        return {};
    }

    // 1-point: no pool overhead — same path as serial.
    if (n == 1) {
        auto out = spice_sweep_serial(circuit, param, values, analysis, stats, cancel_token);
        if (stats) stats->plan_report = "single-point";
        return out;
    }

    const json study = make_study(analysis);
    const uint64_t est = estimate_sweep_bytes(circuit, n);
    const chudware::governor::Plan plan =
        chudware::governor::plan_for(est, "spice_sweep", /*want_workers=*/0);
    // A short sweep must not reduce the thread budget for later jobs.
    auto& pool = chudware::pool::shared();
    const int workers = pool.in_worker() ? 1 : std::min({plan.workers, n, pool.max_workers()});

    std::vector<json> out(static_cast<std::size_t>(n));
    if (cancel_token) {
        pool.parallel_for(n, [&](int i) {
            out[static_cast<std::size_t>(i)] =
                run_one<true>(circuit, param, values[static_cast<std::size_t>(i)],
                              study, cancel_token);
        }, workers);
    } else {
        pool.parallel_for(n, [&](int i) {
            out[static_cast<std::size_t>(i)] =
                run_one<false>(circuit, param, values[static_cast<std::size_t>(i)],
                               study, {});
        }, workers);
    }

    if (stats) {
        stats->workers = workers;
        stats->n_points = n;
        stats->wall_ms =
            std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        stats->plan_report = plan.report;
    }
    return out;
}

}  // namespace chudware::sim
