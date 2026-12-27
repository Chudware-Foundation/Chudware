// stress_path.cpp — see stress_path.h.
#include "sim/stress_path.h"

#include <algorithm>
#include <numeric>
#include <utility>

#include "sim/fea_static.h"

namespace chudware::sim {

double von_mises_of(const Eigen::Matrix3d& s) {
    const Eigen::Matrix3d d = s - Eigen::Matrix3d::Identity() * (s.trace() / 3.0);
    return std::sqrt(1.5) * d.norm();
}

LoadState load_state_of(const FeaStaticResult& r) {
    LoadState out;
    out.von_mises = r.von_mises;
    out.tensor = {r.stress_xx, r.stress_yy, r.stress_zz, r.stress_xy, r.stress_yz, r.stress_xz};
    out.squeeze = r.bolt_squeeze;
    return out;
}

double LoadState::judged(std::size_t i) const {
    if (squeeze[0].empty() || !(squeeze[0][i] + squeeze[1][i] + squeeze[2][i] > 0.0)) return von_mises[i];
    const Eigen::Matrix3d all = matrix_at(tensor, i);
    // The elements around a node differ. What that adds to the average of the node stays.
    const double scatter = std::max(0.0, von_mises[i] - von_mises_of(all));
    return std::min(von_mises[i], von_mises_of(all + matrix_at(squeeze, i)) + scatter);
}

void LoadState::set_squeeze_aside() {
    if (squeeze[0].empty()) return;
    std::vector<double> eased(von_mises.size());
    for (std::size_t i = 0; i < eased.size(); ++i) eased[i] = judged(i);
    von_mises = std::move(eased);
    for (std::size_t k = 0; k < 6; ++k) {
        for (std::size_t i = 0; i < tensor[k].size(); ++i) tensor[k][i] += squeeze[k][i];
        squeeze[k].clear();
    }
}

void LoadState::ease(std::size_t i, double share) {
    von_mises[i] *= share;
    for (auto* parts : {&tensor, &squeeze})
        for (auto& part : *parts)
            if (!part.empty()) part[i] *= share;
}

double mean_tension(const LoadState& low, const LoadState& high, std::size_t i) {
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

nlohmann::json at_load(const nlohmann::json& study, double factor) {
    using nlohmann::json;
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
    if (at.contains("gravity_g") || at.contains("rotation")) at["body_load_factor"] = study.value("body_load_factor", 1.0) * factor;
    if (at.contains("temperature") && at["temperature"].is_object())
        at["temperature"]["share"] = at["temperature"].value("share", 1.0) * factor;
    return at;
}

bool falls_from_more(const LoadState& last, const SolvedLoad& load) {
    const std::size_t nodes = last.von_mises.size();
    std::array<double, 2> highest{};  // everywhere, and outside marked peaks and clamps
    for (std::size_t i = 0; i < nodes; ++i) {
        const double here = von_mises_of(last.at(i));
        highest[0] = std::max(highest[0], here);
        if (last.in_rest(i)) highest[1] = std::max(highest[1], here);
    }
    LoadState rate;
    rate.tensor = load.rate;
    for (std::size_t i = 0; i < nodes; ++i) {
        const Eigen::Matrix3d here = last.at(i), more = rate.at(i);
        const Eigen::Matrix3d shape = here - Eigen::Matrix3d::Identity() * (here.trace() / 3.0);
        if (shape.cwiseProduct(more).sum() < 0.0 &&
            von_mises_of(here - load.factor * more) > 1.05 * highest[last.in_rest(i) ? 1 : 0]) return true;
    }
    return false;
}

bool solve_between(const std::vector<LoadState>& states, const std::vector<SolvedLoad>& loads, double sut, double least,
                   const std::function<bool(double)>& solve_at) {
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
        return std::all_of(states.begin(), states.end(), [i](const LoadState& s) { return s.in_rest(i); });
    };
    const auto catch_up = [&] {
        for (; seen < states.size(); ++seen)
            for (std::size_t i = 0; i < nodes; ++i) {
                const LoadState& b = states[seen];
                const bool rest = in_rest(i);
                const double here = von_mises_of(b.at(i));
                highest[0] = std::max(highest[0], here);
                if (rest) highest[1] = std::max(highest[1], here);
                if (sut <= 0.0) continue;
                for (std::size_t from = 0; from < seen; ++from) {
                    const LoadState& a = states[from];
                    const double half = 0.5 * von_mises_of(b.at(i) - a.at(i));
                    if (goodman(half, 0.5 * (a.von_mises[i] + b.von_mises[i])) <= worst[1]) continue;
                    const double both = goodman(half, mean_tension(a, b, i));
                    worst[0] = std::max(worst[0], both);
                    if (rest) worst[1] = std::max(worst[1], both);
                }
            }
    };
    // Whether a node is worse off with the stress `at`, or with one up to `unsure` away from it.
    const auto matters = [&](const LoadState& at, const std::vector<double>& unsure) {
        for (std::size_t i = 0; i < nodes; ++i) {
            const double most = at.von_mises[i] + unsure[i];
            const std::size_t k = in_rest(i) ? 1 : 0;
            if (most > (1.0 + least) * highest[k]) return true;
            if (sut <= 0.0) continue;
            for (const LoadState& s : states) {
                const double bar = (1.0 + least) * worst[k];
                const double half = 0.5 * (s.von_mises[i] + most);
                if (goodman(half, half) <= bar) continue;
                if (goodman(0.5 * (von_mises_of(at.at(i) - s.at(i)) + unsure[i]), mean_tension(s, at, i)) > bar)
                    return true;
            }
        }
        return false;
    };
    const auto goes_on = [&](const SolvedLoad& from, double to) {
        LoadState out;
        for (std::size_t k = 0; k < 6; ++k) {
            out.tensor[k] = states[from.state].tensor[k];
            for (std::size_t i = 0; i < nodes; ++i) out.tensor[k][i] += from.rate[k][i] * (to - from.factor);
        }
        out.von_mises.resize(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out.von_mises[i] = von_mises_of(out.at(i));
        return out;
    };
    const auto apart = [&](const LoadState& a, const LoadState& b) {
        std::vector<double> out(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out[i] = von_mises_of(a.at(i) - b.at(i));
        return out;
    };
    // The stress went straight from one load to the other.
    const auto leads_to = [&](const SolvedLoad& from, const SolvedLoad& to) {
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
        const SolvedLoad &a = loads[low], &b = loads[high];
        for (const SolvedLoad* load : {&a, &b})
            if (load->rate[0].empty() && load->factor != 0.0) return false;
        const bool from_zero = a.rate[0].empty() || b.rate[0].empty();
        double at = 0.0;
        if (from_zero) {
            const SolvedLoad& known = a.rate[0].empty() ? b : a;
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
                const LoadState there = goes_on(a, load);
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

}  // namespace chudware::sim
