// fea_fatigue.cpp — see fea_fatigue.h. High-cycle fatigue on top of the static FEA.
//
// Strategy: reuse fea_run_static(study) for the per-node stress and the
// n_nodes/n_elems/n_dof counts. Where stress is proportional to load, one solve gives both
// ends of the cycle. With contact or bolts it is not, and each end is solved. A load that turns round
// then also passes the unloaded state, where contact changes over. Re-resolve the mesh points
// (inline or re-mesh the STEP, exactly as the libchudware overlay path does) so the
// fatigue overlay can map per-node results to the surface. The static numerics are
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
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "sim/fea_run.h"
#include "sim/mesher.h"
#include "sim/overlay.h"
#include "sim/sim_cancel.h"

#include <Eigen/Dense>

using nlohmann::json;

namespace chudware::sim {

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

// Recover the volume mesh for the overlay: node coordinates (n*3) PLUS the tet
// connectivity + element order (the boundary-surface overlay needs all three).
// Inline if the study carries them, else re-mesh the STEP deterministically (same
// density/order the solve used) so the mesh matches the solved result. .ok=false on
// failure.
struct ResolvedMesh {
    std::vector<double> points;
    std::vector<int> tets;
    int nodes_per_elem = 4;
    bool ok = false;
};

ResolvedMesh resolve_mesh_for_overlay(const json &study) {
  ResolvedMesh rm;
  const bool has_step = study.contains("step_path") &&
                        study["step_path"].is_string() &&
                        !study["step_path"].get<std::string>().empty();
  if (!has_step && study.contains("points") && study["points"].is_array() &&
      !study["points"].empty()) {
    for (const auto &p : study["points"]) {
      if (p.is_array()) {
        for (const auto &c : p)
          rm.points.push_back(c.get<double>());
      } else if (p.is_number()) {
        rm.points.push_back(p.get<double>());
      }
    }
    rm.tets = json_ints(study.value("tets", json::array()));
    rm.nodes_per_elem = study.value("nodes_per_elem", 4);
    rm.ok = !rm.points.empty() && !rm.tets.empty();
    return rm;
  }
  if (has_step) {
    MeshOptions options;
    options.fineness = study.value("fineness", 0.5);
    options.order = mesh_order_of(study);
    options.target_size_mm = study.value("target_size_mm", 0.0);
    options.min_size_mm = study.value("min_size_mm", 0.0);
    options.max_size_mm = study.value("max_size_mm", 0.0);
    const auto mesh =
        mesh_step_cached(study["step_path"].get<std::string>(), options);
    if (mesh->ok) {
      rm.points = mesh->points;
      rm.tets = mesh->tets;
      rm.nodes_per_elem = mesh->nodes_per_elem;
      rm.ok = true;
    }
  }
  return rm;
}

// The stress at one point of the load cycle: an end, or the unloaded state between them.
struct CycleState {
    std::vector<double> von_mises;              // as reported: the mean over each node's elements
    std::array<std::vector<double>, 6> tensor;  // node averages: xx, yy, zz, xy, yz, xz
    double rest_von_mises = -1.0;               // largest outside a marked peak, -1 without a mark

    Eigen::Matrix3d at(std::size_t i) const {
        Eigen::Matrix3d m;
        m << tensor[0][i], tensor[3][i], tensor[5][i],
             tensor[3][i], tensor[1][i], tensor[4][i],
             tensor[5][i], tensor[4][i], tensor[2][i];
        return m;
    }
    CycleState times(double factor) const {
        CycleState out = *this;
        for (double& v : out.von_mises) v *= std::abs(factor);
        for (auto& part : out.tensor)
            for (double& v : part) v *= factor;
        if (rest_von_mises >= 0.0) out.rest_von_mises *= std::abs(factor);
        return out;
    }
};

double von_mises_of(const Eigen::Matrix3d& s) {
    const Eigen::Matrix3d d = s - Eigen::Matrix3d::Identity() * (s.trace() / 3.0);
    return std::sqrt(1.5) * d.norm();
}

// A load of the cycle that was solved. `rate` is how its stress goes on per whole load while the same places
// touch. It is empty without load, where nothing touches.
struct CycleLoad {
    double factor;
    std::size_t state;
    std::array<std::vector<double>, 6> rate;
};

// Two states of the cycle and, per node, the von Mises stress of the difference between them.
struct CycleRange {
    std::size_t from, to;
    std::vector<double> von_mises;
};

// The mean stress of a node over the cycle. It harms where it pulls a crack open, so it counts as the
// largest tension in any direction, and never as more than its von Mises stress. Under a compressive
// mean the fatigue limit is that of a reversing load (Shigley's Mechanical Engineering Design), and
// first-cycle yielding is checked separately.
double mean_tension(const CycleState& low, const CycleState& high, std::size_t i) {
    const Eigen::Matrix3d a = low.at(i), b = high.at(i);
    // Averaging the elements' von Mises values gives a little more than the von Mises value of their
    // average. The same share is added here. By the triangle inequality the result is at most `most`.
    const double most = 0.5 * (low.von_mises[i] + high.von_mises[i]);
    double share = 1.0;
    for (const auto& [reported, averaged] : {std::pair{low.von_mises[i], von_mises_of(a)},
                                             std::pair{high.von_mises[i], von_mises_of(b)}}) {
        if (reported > 0.0 && averaged <= 1e-9 * reported) return most;
        if (reported > 0.0) share = std::max(share, reported / averaged);
    }
    const Eigen::Matrix3d mean = 0.5 * (a + b);
    const double pull = Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d>(mean, Eigen::EigenvaluesOnly)
                            .eigenvalues()(2);
    return std::min(most, share * std::clamp(pull, 0.0, von_mises_of(mean)));
}

// Solves the loads inside the cycle that matter. Between two solved loads the stress goes straight until parts
// begin or stop touching, and there it bends: an arm that meets a stop halfway has its root stressed most just
// then. The straight lines from both sides meet at that load. It is solved when a node could be worse off there
// than at the loads solved before, and both halves are looked at again. False when it stopped at `kMost` or
// a load has no answer.
template <class Solve>
bool solve_between(const std::vector<CycleState>& states, const std::vector<CycleLoad>& loads, double sut,
                   const Solve& solve_at) {
    constexpr int kMost = 8;
    const std::size_t nodes = states[0].von_mises.size();
    const auto goodman = [sut](double amplitude, double mean) {
        return amplitude / std::max(1e-6, 1.0 - mean / sut);
    };
    // The worst so far, everywhere and outside a marked peak: Goodman's stress and the highest one. Both are of
    // the averaged tensor, like the ones they are compared with.
    std::array<double, 2> worst{}, highest{};
    std::size_t seen = 0;
    const auto in_rest = [&](std::size_t i) {
        return std::all_of(states.begin(), states.end(), [i](const CycleState& s) {
            return s.rest_von_mises < 0.0 || s.von_mises[i] <= s.rest_von_mises;
        });
    };
    const auto catch_up = [&] {
        for (; seen < states.size(); ++seen)
            for (std::size_t i = 0; i < nodes; ++i) {
                const CycleState& b = states[seen];
                const bool rest = in_rest(i);
                const double here = von_mises_of(b.at(i));
                highest[0] = std::max(highest[0], here);
                if (rest) highest[1] = std::max(highest[1], here);
                for (std::size_t from = 0; from < seen; ++from) {
                    const CycleState& a = states[from];
                    const double half = 0.5 * von_mises_of(b.at(i) - a.at(i));
                    if (goodman(half, 0.5 * (a.von_mises[i] + b.von_mises[i])) <= worst[1]) continue;
                    const double both = goodman(half, mean_tension(a, b, i));
                    worst[0] = std::max(worst[0], both);
                    if (rest) worst[1] = std::max(worst[1], both);
                }
            }
    };
    // Whether a node is worse off with the stress `at`, or with one up to `unsure` away from it.
    const auto matters = [&](const CycleState& at, const std::vector<double>& unsure) {
        for (std::size_t i = 0; i < nodes; ++i) {
            const double most = at.von_mises[i] + unsure[i];
            const std::size_t k = in_rest(i) ? 1 : 0;
            if (most > 1.01 * highest[k]) return true;
            for (const CycleState& s : states) {
                const double least = 1.01 * worst[k];
                const double half = 0.5 * (s.von_mises[i] + most);
                if (goodman(half, half) <= least) continue;
                if (goodman(0.5 * (von_mises_of(at.at(i) - s.at(i)) + unsure[i]), mean_tension(s, at, i)) > least)
                    return true;
            }
        }
        return false;
    };
    const auto goes_on = [&](const CycleLoad& from, double to) {
        CycleState out;
        for (std::size_t k = 0; k < 6; ++k) {
            out.tensor[k] = states[from.state].tensor[k];
            for (std::size_t i = 0; i < nodes; ++i) out.tensor[k][i] += from.rate[k][i] * (to - from.factor);
        }
        out.von_mises.resize(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out.von_mises[i] = von_mises_of(out.at(i));
        return out;
    };
    const auto apart = [&](const CycleState& a, const CycleState& b) {
        std::vector<double> out(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out[i] = von_mises_of(a.at(i) - b.at(i));
        return out;
    };
    // The stress went straight from one load to the other.
    const auto leads_to = [&](const CycleLoad& from, const CycleLoad& to) {
        const std::vector<double> miss = apart(goes_on(from, to.factor), states[to.state]);
        return *std::max_element(miss.begin(), miss.end()) <= 0.01 * highest[0];
    };

    std::vector<std::size_t> order(loads.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return loads[a].factor < loads[b].factor; });
    std::vector<std::pair<std::size_t, std::size_t>> open;
    for (std::size_t k = 0; k + 1 < order.size(); ++k) open.push_back({order[k], order[k + 1]});
    for (int more = 0; !open.empty();) {
        const auto [low, high] = open.back();
        open.pop_back();
        catch_up();
        const CycleLoad &a = loads[low], &b = loads[high];
        for (const CycleLoad* load : {&a, &b})
            if (load->rate[0].empty() && load->factor != 0.0) return false;
        const bool from_zero = a.rate[0].empty() || b.rate[0].empty();
        double at = 0.0;
        if (from_zero) {
            const CycleLoad& known = a.rate[0].empty() ? b : a;
            if (leads_to(known, a.rate[0].empty() ? a : b)) continue;
            at = 0.02 * known.factor;  // so little load that the parts touch as they do without
        } else {
            if (leads_to(a, b) || leads_to(b, a)) continue;
            // Where both lines come closest, over all nodes. When that is outside the stretch, there is more than
            // one bend in it, and its middle shows how far the lines are apart.
            double turn = 0.0, miss = 0.0;
            for (std::size_t k = 0; k < 6; ++k)
                for (std::size_t i = 0; i < nodes; ++i) {
                    const double rate = a.rate[k][i] - b.rate[k][i];
                    turn += rate * rate;
                    miss += rate * (states[a.state].tensor[k][i] - a.rate[k][i] * a.factor -
                                    states[b.state].tensor[k][i] + b.rate[k][i] * b.factor);
                }
            const double edge = 0.02 * (b.factor - a.factor), middle = 0.5 * (a.factor + b.factor);
            const auto worse_at = [&](double load) {
                const CycleState there = goes_on(a, load);
                return matters(there, apart(there, goes_on(b, load)));
            };
            at = turn > 0.0 ? -miss / turn : middle;
            if (at < a.factor - edge || at > b.factor + edge) at = middle;
            if (!worse_at(at)) continue;
            if (at < a.factor + edge || at > b.factor - edge) {  // as good as solved, so the bend is elsewhere
                at = middle;
                if (!worse_at(at)) continue;
            }
        }
        if (more++ == kMost) return false;
        if (!solve_at(at)) return false;
        const std::size_t middle = loads.size() - 1;
        if (!loads[low].rate[0].empty()) open.push_back({low, middle});
        if (!loads[high].rate[0].empty()) open.push_back({middle, high});
    }
    return true;
}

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
    try {
        if (!study.is_object())
            return json{{"ok", false},
                        {"error", "fatigue: study must be an object"}};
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
        const bool bolted = study.contains("bolts") && !study["bolts"].empty();
        bool solve_ends = bolted || (contact.is_object() && contact.value("enabled", true));
        std::string no_life;
        const auto solve = [&](const json& at, const std::string& where, json& st, CycleState& end) -> json {
            try {
                chudware::prof::phases::PhaseScope _p("static");
                st = detail::fea_run_static_with_cancel_token(at, post_job.token());
            } catch (const std::exception& e) {
                return json{{"ok", false},
                            {"error", std::string("fatigue: static threw: ") + e.what()}};
            }
            if (post_job.cancelled()) return json{{"ok", false}, {"error", "fatigue: cancelled"}};
            if (!st.value("ok", false)) {  // propagate {ok:false,error}
                if (!where.empty()) st["error"] = "fatigue: " + where + ": " + st.value("error", std::string());
                return st;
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
            if (no_life.empty()) no_life = st["summary"].value("fos_note", "");
            end.von_mises = json_doubles(st.value("von_mises", json::array()));
            const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz",
                                         "stress_xy", "stress_yz", "stress_xz"};
            for (std::size_t k = 0; k < end.tensor.size(); ++k) {
                end.tensor[k] = json_doubles(st.value(parts[k], json::array()));
                if (end.tensor[k].size() != end.von_mises.size())
                    return json{{"ok", false}, {"error", "fatigue: the stress field is incomplete"}};
            }
            for (const char* name : {"inner_corner", "loose_elements"}) {
                const json rest = st["summary"].value(name, json::object()).value("elsewhere", json::object())
                                      .value("max_von_mises_raw_mpa", json());
                if (rest.is_number()) end.rest_von_mises = rest.get<double>() + 1e-6;
            }
            return nullptr;
        };
        // The study with its loads times `factor`. Bolts stay as tight as they are.
        const auto at_load = [&](double factor) {
            json at = study;
            if (factor == 0.0) at["loads"] = json::array();
            for (json& load : at["loads"]) {
                if (!load.is_object()) continue;  // refused by the static study
                for (const char* key : {"vector", "moment"})
                    if (load.contains(key) && load[key].is_array())
                        for (json& v : load[key])
                            if (v.is_number()) v = v.get<double>() * factor;
                if (load.contains("magnitude") && load["magnitude"].is_number())
                    load["magnitude"] = load["magnitude"].get<double>() * factor;
            }
            return at;
        };
        json st;  // the solve that the counts, marks and warnings come from
        std::vector<CycleState> states;
        std::vector<CycleRange> ranges;
        std::vector<CycleLoad> loads;
        const auto range_from_zero = [&](std::size_t zero, std::size_t to) {
            ranges.push_back({zero, to, states[to].von_mises});
        };
        if (solve_ends) {
            const bool high_first = std::abs(lmax) >= std::abs(lmin);
            // The larger end first: its loads are never zero.
            std::vector<double> factors = {high_first ? lmax : lmin, high_first ? lmin : lmax};
            if (lmin < 0.0 && lmax > 0.0) factors.push_back(0.0);
            json moved = json::array();
            std::vector<std::size_t> moved_states;
            json failed;
            const auto solve_at = [&](double factor) {
                CycleState state;
                if (factor == 0.0 && !bolted) {  // nothing presses on anything
                    states.push_back(states[0].times(0.0));
                    for (std::size_t to = 0; to + 1 < states.size(); ++to) range_from_zero(states.size() - 1, to);
                    loads.push_back({0.0, states.size() - 1, {}});
                    return true;
                }
                char where[96];
                std::snprintf(where, sizeof where, "at %.4g times the loads, one point of the cycle", factor);
                // With the bolts alone, the least load shows how the stress goes on.
                const double applied = factor == 0.0 ? 1e-6 * std::max(std::abs(lmin), std::abs(lmax)) : factor;
                json at = at_load(applied), more;
                at["stress_rate"] = true;
                at["inside_cycle"] = factor != lmin && factor != lmax;
                if (!states.empty()) {
                    at["stress_change_from"] = moved;
                    for (const char* file : {"vtu_path", "export_system_path"}) at.erase(file);
                }
                json& result = states.empty() ? st : more;
                failed = solve(at, where, result, state);
                if (!failed.is_null()) return false;
                CycleLoad load{factor, states.size(), {}};
                const json rate = result.value("stress_rate", json::array());
                for (std::size_t k = 0; k < rate.size(); ++k) {
                    load.rate[k] = json_doubles(rate[k]);
                    for (double& v : load.rate[k]) v /= applied;
                }
                loads.push_back(std::move(load));
                states.push_back(std::move(state));
                const json changes = result.value("von_mises_change", json::array());
                for (std::size_t k = 0; k < moved_states.size(); ++k) {
                    ranges.push_back({moved_states[k], states.size() - 1, json_doubles(changes.at(k))});
                    if (ranges.back().von_mises.size() != states[0].von_mises.size()) {
                        failed = {{"ok", false}, {"error", "fatigue: the mesh changed during the cycle"}};
                        return false;
                    }
                }
                for (const CycleLoad& none : loads)
                    if (none.factor == 0.0 && !bolted) range_from_zero(none.state, states.size() - 1);
                moved.push_back(result["displacement"]);
                moved_states.push_back(states.size() - 1);
                if (states.size() == 1) return true;
                // A warning that only this state has. The code before the colon tells them apart.
                if (more.contains("warnings") && more["warnings"].is_array()) {
                    if (!st.contains("warnings") || !st["warnings"].is_array()) st["warnings"] = json::array();
                    const auto code = [](const json& w) {
                        const std::string text = w.is_string() ? w.get<std::string>() : w.dump();
                        return text.substr(0, text.find(':'));
                    };
                    for (const json& w : more["warnings"])
                        if (std::none_of(st["warnings"].begin(), st["warnings"].end(),
                                         [&](const json& have) { return code(have) == code(w); }))
                            st["warnings"].push_back(w);
                }
                for (const char* name : {"loose_elements", "inner_corner"})
                    if (states[0].rest_von_mises < 0.0 && more["summary"].contains(name))
                        st["summary"][name] = more["summary"][name];
                return true;
            };
            for (const double factor : factors) {
                if (!solve_at(factor)) return failed;
                solve_ends = st.contains("contact");  // welds can leave no contact, and stress follows load
                if (!solve_ends) break;
            }
            if (solve_ends) {
                const std::size_t before = states.size();
                const bool all = solve_between(states, loads, pre_sut, solve_at);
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
            double factor = 1.0;
            if (states.empty()) {
                states.emplace_back();
                if (json failed = solve(study, "", st, states[0]); !failed.is_null()) return failed;
            } else {
                factor = std::abs(lmax) >= std::abs(lmin) ? lmax : lmin;
            }
            const CycleState full = std::move(states[0]);
            states = {full.times(lmin / factor), full.times(lmax / factor)};
            ranges.push_back({0, 1, full.von_mises});
            for (double& v : ranges[0].von_mises) v *= (lmax - lmin) / std::abs(factor);
        }

        // The highest stress of each node during the cycle.
        std::vector<double> peak(states[0].von_mises.size(), 0.0);
        for (const CycleState& state : states)
            for (std::size_t i = 0; i < peak.size(); ++i) peak[i] = std::max(peak[i], state.von_mises[i]);
        const std::vector<double> vm = solve_ends ? peak : json_doubles(st.value("von_mises", json::array()));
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
        for (const CycleState& state : states) {
            marked = marked || state.rest_von_mises >= 0.0;
            rest_peak = std::max(rest_peak, state.rest_von_mises >= 0.0
                                                ? state.rest_von_mises
                                                : *std::max_element(state.von_mises.begin(), state.von_mises.end()));
        }
        const auto in_rest = [&](std::size_t i) {
            return std::all_of(states.begin(), states.end(), [i](const CycleState& state) {
                return state.rest_von_mises < 0.0 || state.von_mises[i] <= state.rest_von_mises;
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
            for (const CycleLoad& load : loads)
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

        chudware::prof::phases::add(
            "damage", std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t_damage0).count());

        // ── 5. Fatigue overlay (best-effort, only when a STEP path is given) ──
        std::string overlay_path;
        if (post_job.cancelled())
            return json{{"ok", false}, {"error", "fatigue: cancelled"}};
        if (study.contains("step_path") && study["step_path"].is_string()) {
            chudware::prof::phases::PhaseScope _p("overlay");
            ResolvedMesh rm = resolve_mesh_for_overlay(study);
            if (post_job.cancelled())
                return json{{"ok", false}, {"error", "fatigue: cancelled"}};
            if (rm.ok && rm.points.size() / 3 == vm.size()) {
                std::string why;
                if (!no_life.empty()) {
                    fatigue_fos.clear();
                    life_log10.clear();
                }
                overlay_path = fatigue_overlay(study["step_path"].get<std::string>(),
                                               rm.points, rm.tets, rm.nodes_per_elem,
                                               fatigue_fos, life_log10, vm, why);
                if (overlay_path.empty()) notes.push_back(overlay_note(why));
            } else if (rm.ok) {
                notes.push_back("overlay skipped: node count mismatch (" +
                                std::to_string(rm.points.size() / 3) + " pts vs " +
                                std::to_string(vm.size()) + " nodes)");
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
            for (const CycleLoad& load : loads) at.push_back(round_nd(load.factor, 4));
            std::sort(at.begin(), at.end());
            res["summary"]["cycle_loads"] = at;
            res["summary"]["crit_loads"] = {round_nd(factor_of(crit_range->from), 4),
                                            round_nd(factor_of(crit_range->to), 4)};
        }
        res["summary"]["max_cycle_stress_mpa"] = round_nd(cycle_peak, 4);
        res["summary"]["yield_fos"] = yield_fos(cycle_peak);
        if (!no_life.empty()) res["summary"]["fos_note"] = no_life;
        // The stress field came from a static solve, so what that solve says about
        // its mesh holds for the life computed from it.
        for (const char* key : {"warnings", "mesh_quality"})
            if (st.contains(key)) res[key] = st[key];
        // The worst node for life can lie outside the marked place even when the highest stress does not.
        const double whole[] = {max_goodman, max_gerber, max_soderberg, max_asme, max_morrow};
        bool life_marked = false;
        for (std::size_t k = 0; k < rest.size(); ++k)
            life_marked = life_marked || whole[k] > rest[k] * (1.0 + 1e-9);
        if (marked && (life_marked || cycle_peak > rest_peak)) {
            const json& static_summary = st["summary"];
            const char* const block_name =
                static_summary.value("loose_elements", json::object()).value("elsewhere", json::object())
                        .contains("max_von_mises_raw_mpa") ? "loose_elements" : "inner_corner";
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
            for (const char* fact : {"material_angle_deg", "rise_per_halving_pct", "left_out_mm"})
                if (loose.contains(fact)) block[fact] = loose[fact];
        }
        if (stressed_twice && max_goodman > Se && no_life.empty()) {
            if (!res["warnings"].is_array()) res["warnings"] = json::array();
            res["warnings"].push_back("two_stress_cycles: the stress at the worst point rises and falls twice in each "
                                      "load cycle. It can fail after half as many load cycles as the life shown here");
        }
        const double part_peak = marked ? std::min(rest_peak, cycle_peak) : cycle_peak;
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
