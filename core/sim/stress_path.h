// stress_path.h — how the stress of touching parts changes while the load grows.
//
// Where the same places touch, the stress goes straight with the load. It bends where parts begin or stop
// touching. So the highest stress can lie at a load inside the path: an arm that meets a stop halfway has its
// root stressed most just then. Fatigue studies use this between the ends of a load cycle, static studies between
// no load and the full one.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include <Eigen/Dense>
#include <nlohmann/json.hpp>

namespace chudware::sim {

// The six fields xx, yy, zz, xy, yz, xz at one node.
inline Eigen::Matrix3d matrix_at(const std::array<std::vector<double>, 6>& t, std::size_t i) {
    Eigen::Matrix3d m;
    m << t[0][i], t[3][i], t[5][i],
         t[3][i], t[1][i], t[4][i],
         t[5][i], t[4][i], t[2][i];
    return m;
}

// The stress of a part under one load.
struct LoadState {
    std::vector<double> von_mises;              // as reported: the mean over each node's elements
    std::array<std::vector<double>, 6> tensor;  // node averages: xx, yy, zz, xy, yz, xz
    double rest_von_mises = -1.0;               // largest outside a marked peak, -1 without a mark
    std::vector<std::uint8_t> counted;          // 0 for nodes beside a clamp; empty when all count
    // What tight bolts press on the metal between head and nut, to add to the tensor; empty without. The metal around
    // holds the squeezed metal in, so the pressure under the head judges it and not the yield strength.
    std::array<std::vector<double>, 6> squeeze;

    // The von Mises stress that counts against the yield strength.
    double judged(std::size_t i) const;
    void set_squeeze_aside();
    // Lowers the stress of a node to a share of it.
    void ease(std::size_t i, double share);

    // Whether the node is outside every marked peak and clamp.
    bool in_rest(std::size_t i) const {
        return (rest_von_mises < 0.0 || judged(i) <= rest_von_mises) && (counted.empty() || counted[i]);
    }

    Eigen::Matrix3d at(std::size_t i) const { return matrix_at(tensor, i); }
    LoadState times(double factor) const {
        LoadState out = *this;
        for (double& v : out.von_mises) v *= std::abs(factor);
        for (auto& part : out.tensor)
            for (double& v : part) v *= factor;
        if (rest_von_mises >= 0.0) out.rest_von_mises *= std::abs(factor);
        return out;
    }
};

double von_mises_of(const Eigen::Matrix3d& s);

struct FeaStaticResult;
LoadState load_state_of(const FeaStaticResult& r);

// A load that was solved, as a share of the whole one. `rate` is how its stress goes on per whole load while the
// same places touch. It is empty without load, where nothing touches.
struct SolvedLoad {
    double factor;
    std::size_t state;
    std::array<std::vector<double>, 6> rate;
};

// The mean stress of a node over a load cycle between two states. It harms where it pulls a crack open, so it
// counts as the largest tension in any direction, and never as more than its von Mises stress. Under a
// compressive mean the fatigue limit is that of a reversing load (Shigley's Mechanical Engineering Design), and
// first-cycle yielding is checked separately.
double mean_tension(const LoadState& low, const LoadState& high, std::size_t i);

// The study with its loads times `factor`, its weight and rotation too. Bolts stay as tight as they are.
nlohmann::json at_load(const nlohmann::json& study, double factor);

// Whether the stress of a node falls while the last load is reached, from clearly more than the highest one there.
bool falls_from_more(const LoadState& last, const SolvedLoad& load);

// Solves the loads that matter between those in `loads`. The straight lines from two solved loads meet where parts
// begin or stop touching. That load is solved when a node could be worse off there than at the loads solved
// before, and both halves are looked at again. `solve_at` adds to `states` and `loads`, or gives false. A node is
// worse off with more stress, and with `sut`, the tensile strength, also when it swings more by Goodman's rule.
// `least` is the smallest share more that counts. False when it stopped at 8 loads or one of them has no answer.
bool solve_between(const std::vector<LoadState>& states, const std::vector<SolvedLoad>& loads, double sut, double least,
                   const std::function<bool(double)>& solve_at);

}  // namespace chudware::sim
