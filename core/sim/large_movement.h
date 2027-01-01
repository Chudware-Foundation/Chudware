// How far a part really moves where its own movement changes the way it carries the load (SOLVER_VERIFICATION.md, "How large a movement is
// still small"): a sheet held around its edge begins to stretch, a bar far bent gets a shorter arm. After Koiter: the linear movement u is
// scaled by `a` and helped by the movement v that relieves the stretch most, which takes one more solve with the same stiffness.
#pragma once

#include <functional>
#include <optional>
#include <vector>

#include <Eigen/Core>
#include <Eigen/SparseCore>

namespace chudware::sim {

struct LargeMovement {
    double share = 1.0;                // the largest movement over that of the linear result
    std::vector<double> held_force_n;  // three per node: what the supports carry besides the forces of the linear result; empty where no solve was needed
};

// For ten-node tets without heat. `reduced` gives the row of each free 3 * node + axis and -1 for one that is held, `moved` the linear
// movement under `forces`, `solve` K^-1 r, or an empty vector where it fails. Empty when that failed or no balance was found, which
// happens near buckling. The load keeps its direction. Without a solve where the result cannot matter.
std::optional<LargeMovement> large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                            const std::vector<double>& forces, const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element,
                                            const std::vector<double>& moved, const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve, int threads);

// K^-1 r by conjugate gradients, for a K without a factor (PressedPart::buckles_at names the arguments). Empty when it does not settle.
Eigen::VectorXd solve_by_steps(const Eigen::SparseMatrix<double>& K, const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                               const Eigen::VectorXd& right, const std::function<bool()>& cancelled, int threads);

}  // namespace chudware::sim
