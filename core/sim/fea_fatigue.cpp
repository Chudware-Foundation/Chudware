// fea_fatigue.cpp — see fea_fatigue.h. High-cycle fatigue on top of the static FEA.
//
// Strategy: reuse fea_run_static(study) for the per-node stress and the
// n_nodes/n_elems/n_dof counts. Where stress is proportional to load, one solve gives both
// ends of the cycle. With contact or bolts it is not, and each end is solved. A load that turns round
// then also passes the unloaded state, where contact changes over. The first solve hands over
// the mesh it used, so the fatigue overlay can map per-node results to the surface. The static numerics are
// untouched — this layer only post-processes the stress field.
//
// The host owns Marin correction + reliability + life. The engine evaluates EVERY
// standard mean-stress theory (Goodman / Gerber / Soderberg / ASME-elliptic /
// Morrow) and returns each theory's max equivalent-fully-reversed stress (sa_eq) at
// the worst node, plus the strength echoes, so the host can finish the calculation.
#include "sim/fea_fatigue.h"

#include "prof/phases.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <list>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "sim/directional_material.h"
#include "sim/fea_bolts.h"
#include "sim/fea_run.h"
#include "sim/fea_welds.h"
#include "sim/heat_load.h"
#include "sim/loose_elements.h"
#include "sim/stress_path.h"
#include "sim/mesher.h"
#include "sim/overlay.h"
#include "sim/sim_cancel.h"

#include <Eigen/Dense>

using nlohmann::json;

namespace chudware::sim {

static const std::string kSqueeze = "bolt_squeeze";  // of kMarkBlocks

namespace {

double round_nd(double v, int nd) {
    double scale = std::pow(10.0, nd);
    return std::round(v * scale) / scale;
}

std::vector<double> json_doubles(const json& j) {
    std::vector<double> v;
    if (j.is_array()) {
        v.reserve(j.size());
        for (const auto& x : j) {
            if (x.is_number()) v.push_back(x.get<double>());
        }
    }
    return v;
}

// Flatten a JSON int array (flat or nested) to ints — the tet-connectivity shape the
// boundary-surface overlay needs.
std::vector<int> json_ints(const json& j) {
    std::vector<int> v;
    if (j.is_array()) {
        for (const auto& x : j) {
            if (x.is_array()) {
                for (const auto& c : x) v.push_back(c.get<int>());
            } else if (x.is_number()) {
                v.push_back(x.get<int>());
            }
        }
    }
    return v;
}

// Two states of the cycle and, per node, the von Mises stress of the difference between them.
struct CycleRange {
    std::size_t from, to;
    std::vector<double> von_mises;
};

class FatigueJobScope {
public:
    explicit FatigueJobScope(const json& study)
        : id_(study.is_object() && study.contains("job_id") &&
                      study["job_id"].is_string()
                  ? study["job_id"].get<std::string>()
                  : std::string()),
          token_(sim_job_register(id_)), scope_(token_) {}
    ~FatigueJobScope() { sim_job_unregister(id_, token_); }
    const SimCancelToken& token() const { return token_; }
    bool cancelled() const {
        return token_ && token_->load(std::memory_order_relaxed);
    }

private:
    std::string id_;
    SimCancelToken token_;
    SimCancelScope scope_;
};

}  // namespace

nlohmann::json fea_run_fatigue(const nlohmann::json& study) {
    // Per-phase record (prof/phases.h): "static" (the reused static solve — which also opens
    // its own nested fea_static study with the finer split), "damage", "overlay".
    chudware::prof::phases::StudyScope _study("fea_fatigue");
    FatigueJobScope post_job(study);
    const SameJoint same_joint;
    try {
        if (!study.is_object())
            return json{{"ok", false},
                        {"error", "fatigue: study must be an object"}};
        if (has_heat_load(study))
            return json{{"ok", false},
                        {"error", "fatigue: a temperature is not supported here yet. Run a static study for the stress of each "
                                  "end of the cycle"}};
        const json made_of = study.value("material", json::object());
        const json bodies = made_of.is_object() ? made_of.value("per_body", json::object()) : json::object();
        if (is_directional(made_of) || std::any_of(bodies.begin(), bodies.end(), is_directional))
            return json{{"ok", false},
                        {"error", "fatigue: no life is known for a material that is stiffer in some directions (E1_mpa and so on)"}};
        if (study.contains("fatigue") && !study["fatigue"].is_object())
            return json{{"ok", false},
                        {"error", "fatigue: fatigue settings must be an object"}};
        if (study.contains("material") && !study["material"].is_object())
            return json{{"ok", false},
                        {"error", "fatigue: material must be an object"}};
        const json pre_fat = study.value("fatigue", json::object());
        const json pre_material = study.value("material", json::object());
        auto finite_positive_if_present =
            [](const json& object, const char* key) {
                if (!object.contains(key)) return true;
                return object[key].is_number() &&
                       std::isfinite(object[key].get<double>()) &&
                       object[key].get<double>() > 0.0;
            };
        for (const char* key :
             {"ultimate_mpa", "se_corrected_mpa", "se_base_mpa"})
            if (!finite_positive_if_present(pre_fat, key))
                return json{{"ok", false},
                            {"error", std::string("fatigue: ") + key +
                                          " must be finite and positive"}};
        if (pre_fat.contains("yield_mpa") &&
            (!pre_fat["yield_mpa"].is_number() ||
             !std::isfinite(pre_fat["yield_mpa"].get<double>())))
            return json{{"ok", false},
                        {"error", "fatigue: yield_mpa must be finite"}};
        for (const char* key :
             {"ultimate_mpa", "endurance_mpa", "yield_mpa"})
            if (!finite_positive_if_present(pre_material, key))
                return json{{"ok", false},
                            {"error", std::string("fatigue material: ") + key +
                                          " must be finite and positive"}};
        const double pre_sut =
            pre_fat.value("ultimate_mpa",
                          pre_material.value("ultimate_mpa", 0.0));
        if (!std::isfinite(pre_sut) || !(pre_sut > 0.0))
            return json{{"ok", false},
                        {"error", "fatigue: ultimate strength (Sut) required"}};
        double pre_se = pre_fat.value(
            "se_corrected_mpa",
            pre_material.value("endurance_mpa", 0.5 * pre_sut));
        if (!std::isfinite(pre_se) || !(pre_se > 0.0) ||
            !(pre_se < 0.9 * pre_sut))
            return json{{"ok", false},
                        {"error", "fatigue: corrected endurance limit must be finite, "
                                  "positive, and below 0.9*Sut"}};
        if (pre_fat.contains("lmin") || pre_fat.contains("lmax")) {
            if (!pre_fat.contains("lmin") || !pre_fat["lmin"].is_number() ||
                !pre_fat.contains("lmax") || !pre_fat["lmax"].is_number()) {
                return json{{"ok", false},
                            {"error", "fatigue: lmin and lmax must both be numeric"}};
            }
            const double lo = pre_fat["lmin"].get<double>();
            const double hi = pre_fat["lmax"].get<double>();
            if (!std::isfinite(lo) || !std::isfinite(hi) || !(hi > lo))
                return json{{"ok", false},
                            {"error", "fatigue: load factors must be finite with "
                                      "lmax > lmin"}};
            if (!std::isfinite((hi - lo) / 2.0) ||
                !std::isfinite((hi + lo) / 2.0))
                return json{{"ok", false},
                            {"error", "fatigue: load-factor range is not numerically "
                                      "representable"}};
        } else {
            if (pre_fat.contains("load_type") &&
                !pre_fat["load_type"].is_string())
                return json{{"ok", false},
                            {"error", "fatigue: load_type must be a string"}};
            std::string load_type =
                pre_fat.value("load_type", std::string("reversed"));
            std::transform(load_type.begin(), load_type.end(),
                           load_type.begin(), [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            if (load_type != "reversed" && load_type != "zero_based" &&
                load_type != "ratio")
                return json{{"ok", false},
                            {"error", "fatigue: unsupported load_type '" +
                                          load_type + "'"}};
            if (load_type == "ratio") {
                if (!pre_fat.contains("load_ratio") ||
                    !pre_fat["load_ratio"].is_number() ||
                    !std::isfinite(pre_fat["load_ratio"].get<double>()) ||
                    !(pre_fat["load_ratio"].get<double>() < 1.0))
                    return json{{"ok", false},
                                {"error", "fatigue: ratio load needs finite "
                                          "load_ratio < 1"}};
            }
        }
        // With friction the stress at part of a cycle depends on the load before it, so it is no
        // share of the stress at full load.
        const auto grips = [](const json& mu) { return mu.is_number() && mu.get<double>() > 0.0; };
        const json contact = study.value("contact", json());
        bool friction = contact.is_object() && grips(contact.value("friction", json()));
        if (contact.is_object())
            for (const json& row : contact.value("friction_pairs", json::array()))
                friction = friction || (row.is_array() && !row.empty() && grips(row.back()));
        if (friction)
            return json{{"ok", false},
                        {"error", "fatigue: contact.friction gives the stress of a load applied once, not "
                                  "the stress range of a repeated load. Leave friction out here and "
                                  "check sliding with a static study."}};
        const bool from_step = study.contains("step_path") && study["step_path"].is_string() &&
                               !study["step_path"].get<std::string>().empty();
        if (from_step ? mesh_order_of(study) == 1 : study.value("nodes_per_elem", 4) == 4)
            return json{{"ok", false},
                        {"error", "fatigue: linear elements read stress far too low, so a life from "
                                  "them would be far too long. Solve with quadratic elements "
                                  "(mesh_order 2)."}};
        if (!from_step && study.contains("welds") && study.value("nodes_per_elem", 4) != 10)
            return json{{"ok", false}, {"error", "fatigue: welds need ten-node elements"}};
        if (!pre_material.value("plasticity", json()).is_null())
            return json{{"ok", false},
                        {"error", "fatigue: a life from an S-N curve holds only while the part stays elastic. "
                                  "Leave material.plasticity out. The result says whether the part yields "
                                  "on the first load."}};
        std::vector<std::string> notes;

        // Load factors lmin..lmax. Prefer explicit factors; otherwise derive from the
        // legacy load_type/load_ratio keys; default fully reversed {-1, 1}.
        double lmin = -1.0, lmax = 1.0;
        if (pre_fat.contains("lmin") && pre_fat["lmin"].is_number() && pre_fat.contains("lmax") &&
            pre_fat["lmax"].is_number()) {
            lmin = pre_fat["lmin"].get<double>();
            lmax = pre_fat["lmax"].get<double>();
        } else {
            std::string load_type = pre_fat.value("load_type", std::string("reversed"));
            std::transform(load_type.begin(), load_type.end(),
                           load_type.begin(), [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            if (load_type == "zero_based") {
                lmin = 0.0;
                lmax = 1.0;
            } else if (load_type == "ratio") {
                lmin = pre_fat.value("load_ratio", 0.0);
                lmax = 1.0;
            } else {
                lmin = -1.0;
                lmax = 1.0;
            }
            notes.push_back("load factors derived from legacy load_type=" + load_type);
        }

        // ── 1. Static stress field (reuse the existing parity-proven path) ────
        // Contact opens and closes, and bolts stay tight when the load is gone.
        // So does a part that moves so far that it carries the load in another way.
        const bool bolted = study.contains("bolts") && !study["bolts"].empty();
        const bool welded = study.contains("welds") && !study["welds"].empty();
        const bool can_touch = bolted || (contact.is_object() && contact.value("enabled", true));
        bool solve_ends = can_touch, touches = can_touch;
        std::vector<LoadState> real_states;  // one for each state: as the part really stands there, empty where that is as solved
        std::string no_life;
        json solved_mesh;  // of the first solve, for the picture: contact and thin walls can have refined it
        const auto solve = [&](const json& at, const std::string& where, json& st, LoadState& end) -> json {
            try {
                chudware::prof::phases::PhaseScope _p("static");
                json asked = at;
                if (welded) asked["weld_sites"] = true;
                if (from_step && solved_mesh.is_null()) asked["return_mesh"] = true;
                st = detail::fea_run_static_with_cancel_token(asked, post_job.token());
            } catch (const std::exception& e) {
                return json{{"ok", false},
                            {"error", std::string("fatigue: static threw: ") + e.what()}};
            }
            if (post_job.cancelled()) return json{{"ok", false}, {"error", "fatigue: cancelled"}};
            if (!st.value("ok", false)) {  // propagate {ok:false,error}
                if (!where.empty()) st["error"] = "fatigue: " + where + ": " + st.value("error", std::string());
                return st;
            }
            if (const auto mesh = st.find("mesh"); mesh != st.end()) {
                solved_mesh = std::move(*mesh);
                st.erase(mesh);
            }
            // A life comes from this stress alone, so without a valid stress there is none.
            if (st["plausibility"]["flag"] == "implausible")
                return json{{"ok", false},
                            {"code", "movement_too_large"},
                            {"error", "fatigue: no life can be given, because the part moves more "
                                      "than its own size under this load. Run a static study with the "
                                      "same setup to see where it moves."},
                            {"plausibility", st["plausibility"]}};
            // A face that hangs on loose elements only (sim/loose_elements.h): stresses, but no safety
            // factor and no life.
            // A missing yield strength is no reason: a life comes from the endurance limit.
            const std::string why = st["summary"].value("fos_note", "");
            if (no_life.empty() && why.rfind("Not known", 0) != 0) no_life = why;
            end.von_mises = json_doubles(st.value("von_mises", json::array()));
            const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz",
                                         "stress_xy", "stress_yz", "stress_xz"};
            for (std::size_t k = 0; k < end.tensor.size(); ++k) {
                end.tensor[k] = json_doubles(st.value(parts[k], json::array()));
                if (end.tensor[k].size() != end.von_mises.size())
                    return json{{"ok", false}, {"error", "fatigue: the stress field is incomplete"}};
            }
            if (st.contains("bolt_squeeze"))
                end.squeeze = st["bolt_squeeze"].get<std::array<std::vector<double>, 6>>();
            for (const char* name : kMarkBlocks) {
                if (name == kSqueeze) continue;  // the change of stress under a bolt counts for the life
                const json rest = st["summary"].value(name, json::object()).value("elsewhere", json::object())
                                      .value("max_von_mises_raw_mpa", json());
                if (rest.is_number()) end.rest_von_mises = rest.get<double>() + 1e-6;
            }
            return nullptr;
        };
        // Call it before the stress beside a clamp is eased.
        const auto as_it_stands = [&](const json& result, const LoadState& solved) {
            LoadState out;
            const auto at = result.find("real_stress");
            if (at == result.end()) return out;
            out.von_mises = json_doubles((*at)["von_mises"]);
            const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz", "stress_xy", "stress_yz", "stress_xz"};
            for (std::size_t k = 0; k < out.tensor.size(); ++k) out.tensor[k] = json_doubles((*at)[parts[k]]);
            out.squeeze = solved.squeeze;
            for (std::size_t i = 0; solved.rest_von_mises >= 0.0 && i < out.von_mises.size(); ++i)
                if (solved.judged(i) <= solved.rest_von_mises) out.rest_von_mises = std::max(out.rest_von_mises, out.judged(i) + 1e-6);
            return out;
        };
        // Beside a rigid clamp the field grows with every finer mesh. There a static study reads the stress from
        // further in, and the life must come from that stress too.
        const auto shares_of = [](const json& result, std::size_t n) {
            std::vector<double> share(n, 1.0);
            if (const auto beside = result.find("clamp_shares"); beside != result.end())
                for (std::size_t k = 0; k < (*beside)["nodes"].size(); ++k)
                    share.at((*beside)["nodes"][k].get<std::size_t>()) = (*beside)["shares"][k].get<double>();
            return share;
        };
        std::vector<std::vector<double>> clamp;  // one list for each state
        std::list<json> weld_sites;
        std::vector<WeldState> weld_states;  // one for each state
        json mesh_error;  // of the static peak: the largest of all states, null when one has none to give
        bool states_error = false;
        const auto ease = [&](const json& result, LoadState& state, SolvedLoad* load) {
            if (const auto at = result["summary"].find("peak_stress_mesh_error_percent"); at != result["summary"].end()) {
                if (!states_error || (mesh_error.is_number() && (!at->is_number() || *at > mesh_error))) mesh_error = *at;
                states_error = true;
            }
            clamp.push_back(shares_of(result, state.von_mises.size()));
            if (const auto at = result.find("weld_sites"); at != result.end()) {
                weld_sites.push_back(*at);
                weld_states.push_back({&weld_sites.back(), 1.0});
                // The bead is not in the mesh, and the stress under it grows with every finer mesh. The weld is judged
                // there, by its own rules.
                for (const json& weld : *at)
                    for (const json& node : weld["nodes"]) clamp.back().at(node.get<std::size_t>()) = 0.0;
            }
            for (std::size_t i = 0; i < clamp.back().size(); ++i) {
                const double share = clamp.back()[i];
                if (share == 1.0) continue;
                state.ease(i, share);
                if (load)
                    for (auto& part : load->rate)
                        if (!part.empty()) part[i] *= share;
            }
        };
        json st;  // the solve that the counts, marks and warnings come from
        std::vector<LoadState> states;
        std::vector<CycleRange> ranges;
        std::vector<SolvedLoad> loads;
        const auto range_from_zero = [&](std::size_t zero, std::size_t to) {
            ranges.push_back({zero, to, states[to].von_mises});
        };
        const bool reverses = lmin < 0.0 && lmax > 0.0;
        // The warning about buckling of the load that comes closest to it. Each solve warns about its own.
        double buckles = std::numeric_limits<double>::infinity();  // at how many times that load
        const auto buckling_warning = [](const json& w) {
            const std::string text = w.is_string() ? w.get<std::string>() : "";
            return text.rfind("near_buckling:", 0) == 0 || text.rfind("buckles_under_this_load:", 0) == 0;
        };
        const auto forget_buckling = [&] {
            if (st.contains("warnings") && st["warnings"].is_array())
                st["warnings"].erase(std::remove_if(st["warnings"].begin(), st["warnings"].end(), buckling_warning), st["warnings"].end());
        };
        const auto factor_in = [](const json& result, const char* name) {
            const auto at = result["summary"].find(name);
            return at != result["summary"].end() && at->is_number() ? at->get<double>() : std::numeric_limits<double>::infinity();
        };
        {
            const bool high_first = std::abs(lmax) >= std::abs(lmin);
            // The larger end first: its loads are never zero.
            std::vector<double> factors = {high_first ? lmax : lmin, high_first ? lmin : lmax};
            if (reverses) factors.push_back(0.0);
            json moved = json::array();
            std::vector<std::size_t> moved_states;
            json failed;
            const auto solve_at = [&](double factor) {
                LoadState state;
                if (factor == 0.0 && !bolted) {  // nothing presses on anything
                    states.push_back(states[0].times(0.0));
                    for (std::size_t to = 0; to + 1 < states.size(); ++to) range_from_zero(states.size() - 1, to);
                    loads.push_back({0.0, states.size() - 1, {}});
                    clamp.emplace_back(states[0].von_mises.size(), 1.0);
                    real_states.emplace_back();
                    if (welded) weld_states.push_back({weld_states[0].sites, 0.0});
                    return true;
                }
                char where[96] = "";
                if (solve_ends) std::snprintf(where, sizeof where, "at %.4g times the loads, one point of the cycle", factor);
                // With the bolts alone, the least load shows how the stress goes on.
                const double applied = factor == 0.0 ? 1e-6 * std::max(std::abs(lmin), std::abs(lmax)) : factor;
                json at = at_load(study, applied), more;
                at["real_stress"] = true;
                if (reverses) at["reverses"] = true;
                if (can_touch) {
                    at["stress_rate"] = true;
                    at["bolt_rims"] = false;  // they serve the pressure between the parts, which no life comes from
                    at["inside_cycle"] = factor != lmin && factor != lmax;
                }
                if (!states.empty()) {
                    if (touches) at["stress_change_from"] = moved;
                    for (const char* file : {"vtu_path", "export_system_path"}) at.erase(file);
                }
                json& result = states.empty() ? st : more;
                failed = solve(at, where, result, state);
                if (!failed.is_null()) return false;
                SolvedLoad load{factor, states.size(), {}};
                const json rate = result.value("stress_rate", json::array());
                for (std::size_t k = 0; k < rate.size(); ++k) {
                    load.rate[k] = json_doubles(rate[k]);
                    for (double& v : load.rate[k]) v /= applied;
                }
                real_states.push_back(as_it_stands(result, state));
                if (LoadState& real = real_states.back(); !real.von_mises.empty()) {
                    const std::vector<double> share = shares_of(result["real_stress"], real.von_mises.size());
                    for (std::size_t i = 0; i < share.size(); ++i)
                        if (share[i] != 1.0) real.ease(i, share[i]);
                }
                ease(result, state, &load);
                for (std::size_t i = 0; i < real_states.back().von_mises.size(); ++i)
                    if (clamp.back()[i] == 0.0) real_states.back().ease(i, 0.0);  // under a weld
                loads.push_back(std::move(load));
                states.push_back(std::move(state));
                const json changes = result.value("von_mises_change", json::array());
                for (std::size_t k = 0; !touches && k < moved_states.size(); ++k) {
                    ranges.push_back({moved_states[k], states.size() - 1, std::vector<double>(states[0].von_mises.size())});
                    for (std::size_t i = 0; i < states[0].von_mises.size(); ++i)
                        ranges.back().von_mises[i] = von_mises_of(states.back().at(i) - states[moved_states[k]].at(i));
                }
                for (std::size_t k = 0; touches && k < moved_states.size(); ++k) {
                    ranges.push_back({moved_states[k], states.size() - 1, json_doubles(changes.at(k))});
                    if (ranges.back().von_mises.size() != states[0].von_mises.size()) {
                        failed = {{"ok", false}, {"error", "fatigue: the mesh changed during the cycle"}};
                        return false;
                    }
                    // The change is off as much as the higher of its two ends.
                    const std::size_t a = moved_states[k], b = states.size() - 1;
                    for (std::size_t i = 0; i < clamp[a].size(); ++i) {
                        const double at_a = states[a].von_mises[i] / clamp[a][i], at_b = states[b].von_mises[i] / clamp[b][i];
                        ranges.back().von_mises[i] *= at_a > at_b ? clamp[a][i] : clamp[b][i];
                    }
                }
                for (const SolvedLoad& none : loads)
                    if (none.factor == 0.0 && !bolted) range_from_zero(none.state, states.size() - 1);
                const double closest = buckles, here = factor_in(result, "buckling_load_factor");
                buckles = std::min(buckles, here);
                moved.push_back(result["displacement"]);
                moved_states.push_back(states.size() - 1);
                if (states.size() == 1) return true;
                // A warning that only this state has. The code before the colon tells them apart.
                if (more.contains("warnings") && more["warnings"].is_array()) {
                    if (!st.contains("warnings") || !st["warnings"].is_array()) st["warnings"] = json::array();
                    if (here < closest) forget_buckling();
                    const auto code = [](const json& w) {
                        const std::string text = w.is_string() ? w.get<std::string>() : w.dump();
                        return text.substr(0, text.find(':'));
                    };
                    for (const json& w : more["warnings"])
                        if (std::none_of(st["warnings"].begin(), st["warnings"].end(),
                                         [&](const json& have) { return code(have) == code(w) || (buckling_warning(have) && buckling_warning(w)); }))
                            st["warnings"].push_back(w);
                }
                for (const char* name : kMarkBlocks)
                    if (states[0].rest_von_mises < 0.0 && more["summary"].contains(name))
                        st["summary"][name] = more["summary"][name];
                return true;
            };
            for (const double factor : factors) {
                if (!solve_at(factor)) return failed;
                // Welds can leave no contact, and then stress follows load as long as the part does not move far. Pressed by the other end
                // of the cycle it can, where a static study would look too.
                const double other = factor_in(st, "buckling_load_factor_reversed") * std::abs(factors[0] / factors[1]);
                touches = st.contains("contact");
                solve_ends = touches || !real_states[0].von_mises.empty() || (reverses && other < 50.0);
                if (!solve_ends) break;
            }
            if (touches) {
                const std::size_t before = states.size();
                const bool all = solve_between(states, loads, pre_sut, 0.01, solve_at);
                if (!failed.is_null() && (post_job.cancelled() || failed.contains("code"))) return failed;
                notes.push_back("the parts touch, so the stress is solved at each end of the load cycle" +
                                std::string(before > 2 ? " and without load" : "") +
                                (states.size() > before ? ", and at " + std::to_string(states.size() - before) +
                                                              " loads between where parts begin or stop touching" : ""));
                if (!all) {
                    if (!st.contains("warnings") || !st["warnings"].is_array()) st["warnings"] = json::array();
                    st["warnings"].push_back(
                        "cycle_not_searched_through: parts begin or stop touching inside this load cycle, and the stress "
                        "is solved at " + std::to_string(states.size()) + " of its loads. It can be higher at another, "
                        "and the life shorter" +
                        (failed.is_null() ? "" : " (" + failed.value("error", std::string()) + ")"));
                }
            }
        }
        if (!solve_ends) {  // one solve, scaled to both ends
            const double factor = std::abs(lmax) >= std::abs(lmin) ? lmax : lmin;
            if (welded) weld_states = {{weld_states[0].sites, lmin / factor}, {weld_states[0].sites, lmax / factor}};
            // The load that was solved warns about itself. The other end of the cycle can be closer to buckling.
            buckles = factor_in(st, "buckling_load_factor");
            for (const double end : {lmin / factor, lmax / factor}) {
                const double at = end > 0.0 ? factor_in(st, "buckling_load_factor") / end : end < 0.0 ? factor_in(st, "buckling_load_factor_reversed") / -end : buckles;
                if (!(at < 0.999 * buckles)) continue;
                buckles = at;
                if (at >= 10.0) continue;
                forget_buckling();
                char text[420];
                std::snprintf(text, sizeof text,
                              at <= 1.0 ? "buckles_under_this_load: the part gives way sideways at %.3g times the load at %s of this cycle, so no life is given. Make it "
                                          "stiffer or shorter, or hold it in more places. A buckling study with that load shows how it gives way."
                                        : "near_buckling: a perfect part buckles at %.3g times the load at %s of this cycle, and a real one sooner. The life does not "
                                          "count that. Judge it by design_load_factor and yield_load_factor of a buckling study with that load.",
                              at, end == lmin / factor ? "the lower end" : "the upper end");
                if (!st.contains("warnings") || !st["warnings"].is_array()) st["warnings"] = json::array();
                st["warnings"].push_back(text);
                if (at <= 1.0 && no_life.empty()) no_life = "Not valid: the part buckles at one end of this load cycle";
            }
            const LoadState full = std::move(states[0]);
            states = {full.times(lmin / factor), full.times(lmax / factor)};
            ranges.push_back({0, 1, full.von_mises});
            for (double& v : ranges[0].von_mises) v *= (lmax - lmin) / std::abs(factor);
        }

        if (const auto stands = [](const LoadState& state) { return !state.von_mises.empty(); };
            solve_ends && std::any_of(real_states.begin(), real_states.end(), stands)) {
            for (CycleRange& range : ranges) {
                if (!stands(real_states[range.from]) && !stands(real_states[range.to])) continue;
                const LoadState &a = stands(real_states[range.from]) ? real_states[range.from] : states[range.from],
                                &b = stands(real_states[range.to]) ? real_states[range.to] : states[range.to];
                for (std::size_t i = 0; i < range.von_mises.size(); ++i) {
                    double share = 1.0;  // as in mean_tension
                    for (const LoadState* end : {&a, &b})
                        if (const double averaged = von_mises_of(end->at(i)); averaged > 1e-9 * end->von_mises[i]) share = std::max(share, end->von_mises[i] / averaged);
                    range.von_mises[i] = std::min(a.von_mises[i] + b.von_mises[i], share * von_mises_of(b.at(i) - a.at(i)));
                }
            }
            for (std::size_t k = 0; k < states.size(); ++k)
                if (stands(real_states[k])) states[k] = std::move(real_states[k]);
            if (st.contains("warnings") && st["warnings"].is_array())
                for (json& w : st["warnings"])
                    if (w.is_string() && w.get<std::string>().rfind("large_movement:", 0) == 0)
                        w = std::string("large_movement: the part moves so far that it carries the load in another way, so its stress does not follow the load. The life comes "
                                        "from its real stress at each end of the load cycle") + (reverses ? " and without load." : ".") +
                            (welded ? " That of the welds does not count it." : "");
            notes.push_back("the part moves far, so its stress is solved at each end of the load cycle");
        }

        // The highest stress of each node during the cycle.
        std::vector<double> peak(states[0].von_mises.size(), 0.0);
        for (const LoadState& state : states)
            for (std::size_t i = 0; i < peak.size(); ++i) peak[i] = std::max(peak[i], state.von_mises[i]);
        const bool eased = std::any_of(clamp.begin(), clamp.end(), [](const std::vector<double>& share) {
            return std::any_of(share.begin(), share.end(), [](double s) { return s > 0.0 && s < 1.0; });
        });
        if (eased)
            notes.push_back("beside a fixed face the stress is read from further in, as in a static study, because a rigid "
                            "clamp makes the field there grow with every finer mesh");
        std::vector<double> vm = solve_ends ? peak : json_doubles(st.value("von_mises", json::array()));
        if (!solve_ends)
            for (std::size_t i = 0; i < std::min(vm.size(), clamp[0].size()); ++i) vm[i] *= clamp[0][i];
        const int n_nodes = st.contains("n_nodes") && st["n_nodes"].is_number()
                                ? st["n_nodes"].get<int>()
                                : 0;
        const int n_elems = st.contains("n_elems") && st["n_elems"].is_number()
                                ? st["n_elems"].get<int>()
                                : 0;
        const int n_dof = st.contains("n_dof") && st["n_dof"].is_number()
                              ? st["n_dof"].get<int>()
                              : 0;
        if (n_nodes <= 0 || vm.size() != static_cast<size_t>(n_nodes))
            return json{{"ok", false},
                        {"error", "fatigue: stress field size does not match n_nodes"}};
        for (double stress : vm)
            if (!std::isfinite(stress) || stress < 0.0)
                return json{{"ok", false},
                            {"error", "fatigue: stress field contains a non-finite "
                                      "or negative value"}};
        const auto t_damage0 = std::chrono::steady_clock::now();  // phases: damage evaluation

        // ── 2. Fatigue params (study["fatigue"] + material fallbacks) ─────────
        // The host now owns Marin correction + reliability + method selection; the
        // engine just needs Sut, Sy and a corrected Se to evaluate every mean-stress
        // theory and report each theory's worst equivalent-fully-reversed stress.
        const json& fat = pre_fat;
        const json& material = pre_material;

        // Sut (required).
        double Sut = fat.value("ultimate_mpa", 0.0);
        if (Sut <= 0.0) Sut = material.value("ultimate_mpa", 0.0);
        if (Sut <= 0.0)
            return json{{"ok", false},
                        {"error", "fatigue: ultimate strength (Sut) required"}};

        // Corrected endurance limit Se (host-applied Marin), with fallbacks.
        double Se = fat.value("se_corrected_mpa", 0.0);
        if (Se <= 0.0) Se = material.value("endurance_mpa", 0.0);
        if (Se <= 0.0) {
            Se = 0.5 * Sut;
            notes.push_back("Se_corrected fell back to 0.5*Sut");
        }

        // Uncorrected Se' (echo only).
        double Se_base = fat.value("se_base_mpa", 0.0);
        if (Se_base <= 0.0) Se_base = Se;

        // Sy; theories that need it fall back to Sut when Sy<=0.
        double Sy = fat.value("yield_mpa", 0.0);
        if (Sy <= 0.0) Sy = material.value("yield_mpa", 0.0);
        const double Sy_eff = (Sy > 0.0) ? Sy : Sut;
        if (Sy <= 0.0)
            notes.push_back("Sy<=0: soderberg/asme fall back to Sut");

        // Morrow true-fracture-strength approximation Sf = Sut + 345 MPa.
        const double Sf = Sut + 345.0;
        if (!std::isfinite(Sf))
            return json{{"ok", false},
                        {"error", "fatigue: material strengths are not numerically "
                                  "representable"}};

        notes.push_back("Se_corrected=" + std::to_string(Se) + " Se'=" +
                        std::to_string(Se_base) + " Sut=" + std::to_string(Sut) +
                        " Sy=" + std::to_string(Sy));
        notes.push_back("load factors lmin=" + std::to_string(lmin) + " lmax=" +
                        std::to_string(lmax));

        if (lmax + lmin != 0.0 || solve_ends)
            notes.push_back("a mean stress counts as the largest tension in any direction, at most its von "
                            "Mises stress. Where it only presses, it brings no penalty and no benefit");
        // ── 3. Per-node mean-stress theories ─────────────────────────────────
        // For each theory track the max equivalent-fully-reversed stress (worst node).
        // Remember the Goodman-critical node for crit_sigma_a / crit_sigma_m.
        // Preserve the historical finite failure sentinel for JSON compatibility,
        // but accompany it with an explicit per-theory capability status below.
        const double BIG = 1e9;
        auto sa_eq_div = [BIG](double sa, double denom, bool& limit) {
            if (denom <= 1e-6) {
                limit = true;
                return BIG;
            }
            return sa / denom;
        };

        double max_goodman = 0.0, max_gerber = 0.0, max_soderberg = 0.0;
        double max_asme = 0.0, max_morrow = 0.0;
        bool limit_goodman = false, limit_gerber = false;
        bool limit_soderberg = false, limit_asme = false, limit_morrow = false;
        size_t crit_i = 0;
        double crit_sa = 0.0, crit_sm = 0.0;

        // When the peak lies on a loose element of the mesh (sim/loose_elements.h) or at a sharp inner
        // corner (sim/inner_corner.h), the nodes up to the largest stress elsewhere give the numbers for
        // the rest of the part.
        bool marked = false;
        double rest_peak = 0.0;
        for (const LoadState& state : states) {
            marked = marked || state.rest_von_mises >= 0.0;
            rest_peak = std::max(rest_peak, state.rest_von_mises);
            for (std::size_t i = 0; state.rest_von_mises < 0.0 && i < state.von_mises.size(); ++i)
                rest_peak = std::max(rest_peak, state.judged(i));
        }
        const auto in_rest = [&](std::size_t i) {
            return std::all_of(states.begin(), states.end(), [i](const LoadState& state) {
                return state.rest_von_mises < 0.0 || state.judged(i) <= state.rest_von_mises;
            });
        };

        // An S-N curve holds while the part stays elastic. A cycle with a high mean load can pass
        // every mean-stress theory and still yield the part the first time the load is applied.
        const double cycle_peak = *std::max_element(peak.begin(), peak.end());
        const auto yield_fos = [&](double stress) -> json {
            if (Sy <= 0.0 || !no_life.empty()) return nullptr;
            return round_nd(stress > 0.0 ? std::min(Sy / stress, 15.0) : 15.0, 4);
        };
        if (Sy <= 0.0)
            notes.push_back("not checked whether the part yields in the first cycle: the material "
                            "has no yield strength");
        std::array<double, 5> rest{};
        double rest_sa = 0.0, rest_sm = 0.0;
        const CycleRange* crit_range = &ranges[0];

        std::vector<double> goodman_eq(vm.size());  // for the overlay

        for (size_t i = 0; i < vm.size(); ++i) {
            if ((i & 1023U) == 0U && post_job.cancelled())
                return json{{"ok", false}, {"error", "fatigue: cancelled"}};
            for (const CycleRange& range : ranges) {
                const double sa = 0.5 * range.von_mises[i];
                const double sm = mean_tension(states[range.from], states[range.to], i);
                if (!std::isfinite(sa) || !std::isfinite(sm))
                    return json{{"ok", false},
                                {"error", "fatigue: stress cycle overflowed"}};

                double sa_goodman, sa_gerber, sa_soderberg, sa_asme, sa_morrow;
                if (sa <= 0.0) {
                    sa_goodman = sa_gerber = sa_soderberg = sa_asme = sa_morrow = 0.0;
                } else {
                    sa_goodman =
                        sa_eq_div(sa, 1.0 - sm / Sut, limit_goodman);
                    sa_gerber = sa_eq_div(
                        sa, 1.0 - (sm / Sut) * (sm / Sut),
                        limit_gerber);
                    sa_soderberg =
                        sa_eq_div(sa, 1.0 - sm / Sy_eff, limit_soderberg);
                    const double asme_rad =
                        1.0 - (sm / Sy_eff) * (sm / Sy_eff);
                    if (asme_rad <= 1e-6) {
                        limit_asme = true;
                        sa_asme = BIG;
                    } else {
                        sa_asme = sa / std::sqrt(asme_rad);
                    }
                    sa_morrow =
                        sa_eq_div(sa, 1.0 - sm / Sf, limit_morrow);
                }
                if (!std::isfinite(sa_goodman) || !std::isfinite(sa_gerber) ||
                    !std::isfinite(sa_soderberg) || !std::isfinite(sa_asme) ||
                    !std::isfinite(sa_morrow))
                    return json{{"ok", false},
                                {"error", "fatigue: mean-stress correction overflowed"}};

                goodman_eq[i] = std::max(goodman_eq[i], sa_goodman);
                if (marked && in_rest(i)) {
                    const double found[] = {sa_goodman, sa_gerber, sa_soderberg, sa_asme, sa_morrow};
                    for (size_t k = 0; k < rest.size(); ++k) rest[k] = std::max(rest[k], found[k]);
                    rest_sa = std::max(rest_sa, sa);
                    rest_sm = std::max(rest_sm, sm);
                }

                if (sa_goodman > max_goodman) {
                    max_goodman = sa_goodman;
                    crit_i = i;
                    crit_sa = sa;
                    crit_sm = sm;
                    crit_range = &range;
                }
                if (sa_gerber > max_gerber) max_gerber = sa_gerber;
                if (sa_soderberg > max_soderberg) max_soderberg = sa_soderberg;
                if (sa_asme > max_asme) max_asme = sa_asme;
                if (sa_morrow > max_morrow) max_morrow = sa_morrow;
            }
        }

        // A load inside the cycle comes twice. When the worst point swings as far on both sides of it, it goes
        // through two stress cycles in each load cycle.
        bool stressed_twice = false;
        const auto factor_of = [&](std::size_t state) {
            for (const SolvedLoad& load : loads)
                if (load.state == state) return load.factor;
            return state == 0 ? lmin : lmax;
        };
        for (const auto& [turn, end] : {std::pair{crit_range->from, crit_range->to},
                                        std::pair{crit_range->to, crit_range->from}})
            for (const CycleRange& other : ranges) {
                if (other.from != turn && other.to != turn) continue;
                const std::size_t far = other.from == turn ? other.to : other.from;
                if ((factor_of(far) - factor_of(turn)) * (factor_of(end) - factor_of(turn)) >= 0.0) continue;
                const double sa = 0.5 * other.von_mises[crit_i];
                bool limit = false;
                stressed_twice = stressed_twice ||
                    sa_eq_div(sa, 1.0 - mean_tension(states[other.from], states[other.to], crit_i) / Sut, limit) >
                        0.9 * max_goodman;
            }

        // ── 4. Per-node overlay fields (Goodman sa_eq vs corrected Se) ────────
        std::vector<double> fatigue_fos(vm.size());
        std::vector<double> life_log10(vm.size());
        // Basquin S-N (Shigley, f=0.9), evaluated in log space so large but finite
        // strengths cannot overflow the historical a=(f*Sut)^2/Se coefficient.
        const double fSut = 0.9 * Sut;
        const double log_a = 2.0 * std::log10(fSut) - std::log10(Se);
        const double b = -(1.0 / 3.0) * std::log10(fSut / Se);

        for (size_t i = 0; i < vm.size(); ++i) {
            if ((i & 1023U) == 0U && post_job.cancelled())
                return json{{"ok", false}, {"error", "fatigue: cancelled"}};
            const double seq = goodman_eq[i];
            const double fos = Se / std::max(seq, 1e-9);
            fatigue_fos[i] = std::max(fos, 0.0);

            if (seq <= Se) {
                life_log10[i] = 6.0;  // run-out / (effectively) infinite life
            } else {
                const double log_n = (std::log10(seq) - log_a) / b;
                if (!std::isfinite(log_n))
                    return json{{"ok", false},
                                {"error", "fatigue: Basquin life evaluation became "
                                          "non-finite"}};
                life_log10[i] = std::clamp(log_n, 0.0, 6.0);
            }
        }

        json welds;
        if (welded) {
            std::vector<std::pair<std::size_t, std::size_t>> pairs;
            for (const CycleRange& range : ranges) pairs.push_back({range.from, range.to});
            welds = weld_lives(weld_states, pairs, pre_material.value("E_mpa", 0.0));
            for (std::size_t w = 0; w < welds["welds"].size(); ++w) {  // show the weld's life under its bead
                const json& row = welds["welds"][w];
                if (!row.contains("cycles")) continue;
                for (const json& node : (*weld_states[0].sites)[w]["nodes"]) {
                    const auto i = node.get<std::size_t>();
                    fatigue_fos.at(i) = std::min(fatigue_fos.at(i), row["endurance_factor"].get<double>());
                    life_log10.at(i) = std::clamp(std::min(life_log10.at(i), std::log10(row["cycles"].get<double>())), 0.0, 6.0);
                }
            }
        }

        chudware::prof::phases::add(
            "damage", std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t_damage0).count());

        // ── 5. Fatigue overlay (best-effort, only when a STEP path is given) ──
        std::string overlay_path;
        if (post_job.cancelled())
            return json{{"ok", false}, {"error", "fatigue: cancelled"}};
        if (study.contains("step_path") && study["step_path"].is_string()) {
            chudware::prof::phases::PhaseScope _p("overlay");
            if (!solved_mesh.is_null()) {
                std::string why;
                if (!no_life.empty()) {
                    fatigue_fos.clear();
                    life_log10.clear();
                }
                overlay_path = fatigue_overlay(study["step_path"].get<std::string>(),
                                               json_doubles(solved_mesh["points"]), json_ints(solved_mesh["tets"]),
                                               solved_mesh["nodes_per_elem"].get<int>(),
                                               fatigue_fos, life_log10, vm, why);
                if (overlay_path.empty()) notes.push_back(overlay_note(why));
            }
        }

        if (post_job.cancelled())
            return json{{"ok", false}, {"error", "fatigue: cancelled"}};
        // ── 6. Return ────────────────────────────────────────────────────────
        json res = json{
            {"ok", true},
            {"n_nodes", n_nodes},
            {"n_elems", n_elems},
            {"n_dof", n_dof},
            {"summary",
             {{"se_corrected_mpa", Se},
              {"se_base_mpa", Se_base},
              {"sut_mpa", Sut},
              {"sy_mpa", Sy},
              {"lmin", lmin},
              {"lmax", lmax},
              {"crit_sigma_a", round_nd(crit_sa, 4)},
              {"crit_sigma_m", round_nd(crit_sm, 4)},
              {"theories",
               {{"goodman",
                 {{"sa_eq_mpa", round_nd(max_goodman, 4)},
                  {"status", limit_goodman ? "mean_stress_limit_exceeded" : "ok"}}},
                {"gerber",
                 {{"sa_eq_mpa", round_nd(max_gerber, 4)},
                  {"status", limit_gerber ? "mean_stress_limit_exceeded" : "ok"}}},
                {"soderberg",
                 {{"sa_eq_mpa", round_nd(max_soderberg, 4)},
                  {"status", limit_soderberg ? "mean_stress_limit_exceeded" : "ok"}}},
                {"asme",
                 {{"sa_eq_mpa", round_nd(max_asme, 4)},
                  {"status", limit_asme ? "mean_stress_limit_exceeded" : "ok"}}},
                {"morrow",
                 {{"sa_eq_mpa", round_nd(max_morrow, 4)},
                  {"status", limit_morrow ? "mean_stress_limit_exceeded" : "ok"}}}}}}},
            {"solver_notes", notes}};
        res["summary"]["cycle_ends"] = solve_ends ? "solved" : "scaled";
        if (solve_ends) {
            std::vector<double> at;
            for (const SolvedLoad& load : loads) at.push_back(round_nd(load.factor, 4));
            std::sort(at.begin(), at.end());
            res["summary"]["cycle_loads"] = at;
            res["summary"]["crit_loads"] = {round_nd(factor_of(crit_range->from), 4),
                                            round_nd(factor_of(crit_range->to), 4)};
        }
        res["summary"]["max_cycle_stress_mpa"] = round_nd(cycle_peak, 4);
        res["summary"]["yield_fos"] = yield_fos(cycle_peak);
        if (states_error) res["summary"]["peak_stress_mesh_error_percent"] = mesh_error;
        if (!no_life.empty()) res["summary"]["fos_note"] = no_life;
        // The stress field came from a static solve, so what that solve says about
        // its mesh holds for the life computed from it.
        for (const char* key : {"warnings", "mesh_quality"})
            if (st.contains(key)) res[key] = st[key];
        if (st.contains("body_load")) {
            res["body_load"] = st["body_load"];
            if (!loads.empty())  // solved at another point of the cycle than the full load
                for (json& f : res["body_load"]["force_n"]) f = round_nd(f.get<double>() / loads[0].factor, 6);
        }
        if (welded && no_life.empty()) {
            for (const json& w : welds["warnings"]) {
                if (!res["warnings"].is_array()) res["warnings"] = json::array();
                res["warnings"].push_back(w);
            }
            welds.erase("warnings");
            res["welds"] = welds;
        }
        // The worst node for life can lie outside the marked place even when the highest stress does not.
        const double whole[] = {max_goodman, max_gerber, max_soderberg, max_asme, max_morrow};
        bool life_marked = false;
        for (std::size_t k = 0; k < rest.size(); ++k)
            life_marked = life_marked || whole[k] > rest[k] * (1.0 + 1e-9);
        if (!marked && cycle_peak > rest_peak) {
            res["summary"][kSqueeze] = {{"affected", json::array({"max_cycle_stress_mpa", "yield_fos"})},
                                        {"elsewhere", {{"max_cycle_stress_mpa", round_nd(rest_peak, 4)},
                                                       {"yield_fos", yield_fos(rest_peak)}}}};
        }
        if (marked && (life_marked || cycle_peak > rest_peak)) {
            const json& static_summary = st["summary"];
            // Any but the last, the squeeze of a bolt.
            const char* const block_name = *std::find_if(std::begin(kMarkBlocks), std::end(kMarkBlocks) - 2, [&](const char* name) {
                return static_summary.value(name, json::object()).value("elsewhere", json::object())
                    .contains("max_von_mises_raw_mpa");
            });
            const json loose = static_summary[block_name];
            static constexpr const char* kTheories[] = {"goodman", "gerber", "soderberg", "asme",
                                                        "morrow"};
            json affected = json::array({"max_cycle_stress_mpa", "yield_fos"});
            json elsewhere = {{"max_cycle_stress_mpa", round_nd(rest_peak, 4)},
                              {"yield_fos", yield_fos(rest_peak)}};
            json& block = res["summary"][block_name];
            block = json::object();
            if (life_marked) {
                for (const char* key : {"crit_sigma_a", "crit_sigma_m", "theories"}) affected.push_back(key);
                elsewhere["crit_sigma_a"] = round_nd(rest_sa, 4);
                elsewhere["crit_sigma_m"] = round_nd(rest_sm, 4);
                for (size_t k = 0; k < rest.size(); ++k)
                    elsewhere["theories"][kTheories[k]]["sa_eq_mpa"] = round_nd(rest[k], 4);
                for (const char* where : {"at_mm", "elsewhere_at_mm"})
                    block[where]["crit_sigma_a"] = loose[where]["max_von_mises_raw_mpa"];
                res["summary"]["crit_sigma_a_note"] = static_summary["max_von_mises_raw_mpa_note"];
            }
            block["affected"] = std::move(affected);
            block["elsewhere"] = std::move(elsewhere);
            for (const char* fact : {"material_angle_deg", "rise_per_halving_pct", "left_out_mm", "also_left_out"})
                if (loose.contains(fact)) block[fact] = loose[fact];
        }
        if (stressed_twice && max_goodman > Se && no_life.empty()) {
            if (!res["warnings"].is_array()) res["warnings"] = json::array();
            res["warnings"].push_back("two_stress_cycles: the stress at the worst point rises and falls twice in each "
                                      "load cycle. It can fail after half as many load cycles as the life shown here");
        }
        const double part_peak = std::min(rest_peak, cycle_peak);
        if (Sy > 0.0 && no_life.empty() && part_peak > Sy) {
            char text[320];
            std::snprintf(text, sizeof text,
                          "first_cycle_yield: the part yields the first time the full load is applied. "
                          "The highest stress in the cycle is %.4g MPa and the yield strength is "
                          "%.4g MPa. A fatigue life holds only for a part that stays elastic, so "
                          "none can be given.",
                          part_peak, Sy);
            if (!res["warnings"].is_array()) res["warnings"] = json::array();
            res["warnings"].push_back(text);
        }
        if (!overlay_path.empty()) res["overlay_aicm"] = overlay_path;
        if (post_job.cancelled())
            return json{{"ok", false}, {"error", "fatigue: cancelled"}};
        return res;
    } catch (const std::exception& e) {
        return json{{"ok", false}, {"error", std::string("fatigue: ") + e.what()}};
    } catch (...) {
        return json{{"ok", false}, {"error", "fatigue: unknown error"}};
    }
}

}  // namespace chudware::sim
