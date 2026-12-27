// The force and the moment that each held place of a part takes, at rest and while the supports shake.
#pragma once

#include <utility>
#include <vector>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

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
