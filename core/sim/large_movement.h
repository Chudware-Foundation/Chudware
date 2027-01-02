// How far a part really moves where its own movement changes the way it carries the load (SOLVER_VERIFICATION.md, "How large a movement is
// still small"): a sheet held around its edge begins to stretch, a bar far bent gets a shorter arm. After Koiter: the linear movement u is
// scaled by `a` and helped by the movement v that relieves the stretch most, which takes one more solve with the same stiffness.
#pragma once

#include <array>
#include <cmath>
#include <functional>
#include <optional>
#include <vector>

#include <Eigen/Core>
#include <Eigen/SparseCore>

namespace chudware::sim {

struct LargeMovement {
    double share = 1.0;                // the largest movement over that of the linear result
    std::vector<double> held_force_n;  // three per node: what the supports carry besides the forces of the linear result; empty where no solve was needed
    std::vector<double> more_mm;       // three per node: the movement beside that of the linear result; empty like the forces
    std::vector<double> linear_mm;     // with solved friction: that linear result, in which everything that touches grips
    std::vector<Eigen::Vector3d> grip_n;  // per contact spring: what it then holds sideways. Empty where the same points touch as in the linear result
    bool solved = false;               // the whole balance was solved, so the stress of that movement is that of the part. Otherwise it is the estimate from one shape
    bool pulls = false;                // the supports carry more than a tenth of the load besides, however little the movement changes
};

// Of three per node, N.
double sum_of_forces(const std::vector<double>& forces);
// The size of the load in N. What `held_heat` (FeaMaterials::held_heat_mpa, or empty) pushes at the nodes is far more, and balances itself.
double load_besides_heat(const std::vector<double>& points, const std::vector<int>& tets, std::vector<double> forces, const std::vector<double>& held_heat);

// Whether a part that buckles at `buckles_at` times the load is pressed so hard that it bends at least 2 % more: by about 1 / (1 - 1 / buckles_at).
// The estimate from one shape misses that where the push does most of the work.
inline bool pressed_hard(const std::optional<double>& buckles_at) { return buckles_at && *buckles_at > 1.0 && *buckles_at < 50.0; }

// Whether it changes the result enough to say so, and can be relied on with the part `buckles_at` times the load. Near buckling the movement
// grows in another way than the estimate from one shape. A sheet that stretches is the exception: the push on it that the linear result shows is gone by then.
inline bool counts(const std::optional<LargeMovement>& large, const std::optional<double>& buckles_at) {
    return large && !large->more_mm.empty() && (std::abs(large->share - 1.0) > 0.02 || large->pulls) && buckles_at &&
           (large->solved ? *buckles_at > 1.0 : *buckles_at >= (large->share < 1.0 || large->pulls ? 3.0 : 10.0));
}

// For ten-node tets. `reduced` gives the row of each free 3 * node + axis and -1 for one that is held, `moved` the linear
// movement under `forces`, `solve` K^-1 r, or an empty vector where it fails. Empty when that failed or no balance was found, which
// happens near buckling. The load keeps its direction. Without a solve where the result cannot matter.
// `held_heat` is FeaMaterials::held_heat_mpa, or empty; `forces` and `moved` hold its part too. That takes one more solve, and gives nothing
// where the heat alone bends the part so far that it stretches.
std::optional<LargeMovement> large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                            const std::vector<double>& forces, const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element,
                                            const std::vector<double>& moved, const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve, int threads,
                                            const std::vector<double>& held_heat = {});

// The same from the whole balance, solved step by step, for what no single shape describes: a sheet that stretches much, or parts that come to
// rest on each other under the load. `rest` gives the forces at the free rows that the linear model leaves at a movement of them, zero at `linear`,
// or with `elements` only those of what holds the part besides its elements. `solve` is that model near there, and `renew` makes it that near another
// movement, false where other parts do not touch there or nothing holds them; empty where nothing touches. `held_heat` as above. `load_n` is the size of the load besides heat, `start`
// where to begin. Empty when the first step is below `least` of the movement, and when it does not settle, as for an arm that bends far without a support to pull on.
std::optional<LargeMovement> solved_large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                                   const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element, const Eigen::VectorXd& linear,
                                                   const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& rest, bool elements,
                                                   const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve,
                                                   const std::function<bool(const Eigen::VectorXd&)>& renew, const std::vector<double>& held_heat, double load_n, int threads,
                                                   const Eigen::VectorXd& start, double least = 0.0);

// What the movement `moved` of a ten-node tet adds to its stiffness against further small movements: it carries stress (less `held_heat`, its
// four corners, if not null) and stands in another shape. False when the element is folded.
bool stiffness_when_moved(const std::array<Eigen::Vector3d, 10>& at, const Eigen::Matrix<double, 6, 6>& C, const Eigen::Matrix<double, 30, 1>& moved,
                          const double* held_heat, Eigen::Matrix<double, 30, 30>& more);

// K^-1 r by conjugate gradients, for a K without a factor (PressedPart::buckles_at names the arguments). Empty when it does not settle.
Eigen::VectorXd solve_by_steps(const Eigen::SparseMatrix<double>& K, const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                               const Eigen::VectorXd& right, const std::function<bool()>& cancelled, int threads);

}  // namespace chudware::sim
