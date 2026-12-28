// The force and the moment that each held place of a part takes, at rest and while the supports shake.
#pragma once

#include <array>
#include <string>
#include <utility>
#include <vector>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

#include "sim/fea_static.h"
#include "sim/shaken_joint.h"

namespace chudware::sim {

// Nodes of one fixture that hang together, so four bolt holes in one fixture are four places.
struct HeldPlace {
    int fixture = 0;
    std::vector<int> nodes;
    Eigen::Vector3d at;  // the middle of its area
};
// `fixtures`: the nodes of each. A node of two fixtures counts for the first.
std::vector<HeldPlace> held_places(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem,
                                   const std::vector<std::vector<int>>& fixtures);

// A support that gives way: springs spread evenly over its face, N/mm in all along x, y and z (0 where it does not hold).
struct SoftSupport {
    int fixture = 0;
    std::vector<int> nodes;
    std::array<double, 3> k{};
};
// What stands behind them: a node for each spring, at the same place as the node of the part that it holds, itself fixed. The
// solvers get these nodes after those of the part, and nothing else sees them.
struct SupportGround {
    std::vector<BondSpring> springs;
    std::vector<int> nodes, holds, fixture;  // of each: the node of the part it holds, and for which fixture
    std::string error;

    const std::vector<double>& points(const std::vector<double>& part) const { return nodes.empty() ? part : points_; }
    std::vector<int> fixed(std::vector<int> part) const {
        part.insert(part.end(), nodes.begin(), nodes.end());
        return part;
    }
    std::vector<BondSpring> with(std::vector<BondSpring> part) const {
        part.insert(part.end(), springs.begin(), springs.end());
        return part;
    }
    // Zeros for them at the end of nodal values, and off again: `each` numbers for a node, in one list or several.
    std::vector<double> extended(std::vector<double> values, std::size_t each) const {
        values.resize(values.size() + each * nodes.size(), 0.0);
        return values;
    }
    template <typename T>
    void take_off(std::vector<T>& values, std::size_t each) const {
        const std::size_t all = each * points_.size() / 3, part = all - each * nodes.size();
        if (nodes.empty()) return;
        std::size_t to = 0;
        for (std::size_t from = 0; from + all <= values.size(); from += all)
            for (std::size_t i = 0; i < part; ++i) values[to++] = values[from + i];
        values.resize(to);
    }

    std::vector<double> points_;  // empty without such supports
};
SupportGround ground_supports(const std::vector<SoftSupport>& supports, const std::vector<double>& points, const std::vector<int>& tets,
                              int nodes_per_elem);
// The force of a support that gives way is that on its ground.
void add_ground(std::vector<HeldPlace>& places, const SupportGround& ground);

// Six rows for each place, N and N mm: the force on the part, and its moment about HeldPlace::at. `dofs` (3 * node + axis)
// are the rows of `forces`, which has a column for each case.
Eigen::MatrixXd held_loads(const std::vector<double>& points, const std::vector<HeldPlace>& places,
                           const std::vector<int>& dofs, const Eigen::MatrixXd& forces);

// What the supports of a shaken part do in each term of its movement (ShakenPart::steady_shape, then every mode).
struct HeldWhileShaken {
    std::vector<HeldPlace> places;
    Eigen::MatrixXd terms;
    Eigen::VectorXd steady;  // empty without a steady load
};

// The "supports" of a study at rest, from the one column of `loads`, and of a shaking block.
nlohmann::json supports_at_rest(const std::vector<HeldPlace>& places, const Eigen::MatrixXd& loads);
nlohmann::json supports_while_shaken(const HeldWhileShaken& held, const ShakenStress& r, Shaking kind, double sigmas);

}  // namespace chudware::sim
