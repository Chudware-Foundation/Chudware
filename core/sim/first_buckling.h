// The load factor at which a part buckles, as a by-product of its static solve (SOLVER_VERIFICATION.md, P14): the largest 1 / factor of
// -G x = (1 / factor) K x, with G the stiffness that the load adds. Both searches improve a shape until its factor settles. Every shape gives a
// factor that is not below the lowest one, so a search that stops early can only miss a lower factor, never invent one.
#pragma once

#include <functional>
#include <optional>
#include <vector>

#include <Eigen/SparseCore>

#include "sim/load_stiffness.h"

namespace chudware::sim {

class PressedPart {
public:
    // For ten-node tets. `reduced` gives the row of each free 3 * node + axis and -1 for one that is held, `displacement` the movement under `load`.
    // Keeps references to all but `reduced`.
    PressedPart(const std::vector<double>& points, const std::vector<int>& tets, std::vector<int> reduced, int n_free, const SteadyLoad& load,
                const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element, const std::vector<double>& displacement, int threads);

    bool finite() const { return finite_; }

    // `solve` gives K^-1 r, or an empty vector where it fails. Infinity when the part is pressed nowhere or far from buckling (kFar). Empty when it
    // was cancelled or failed.
    std::optional<double> buckles_at(const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve, const std::function<bool()>& cancelled) const;

    // For a K without a factor: `precondition` gives Z = P R with P symmetric, positive definite and close to K^-1. K stores both triangles.
    std::optional<double> buckles_at(const Eigen::SparseMatrix<double>& K,
                                     const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                                     const std::function<bool()>& cancelled) const;

    static constexpr double kFar = 200.0;  // no search goes on for a factor above this

private:
    // -G x. Pressure keeps its direction, or turns with the wall like that of a fluid. The lower factor of the two counts, as in fea_buckling_solve.
    void press(const Eigen::MatrixXd& X, Eigen::MatrixXd& Y, bool turns) const;
    Eigen::MatrixXd scattered(int count) const;
    std::optional<double> lower_of(const std::function<std::optional<double>(bool)>& search) const;

    const std::vector<double>& points_;
    const std::vector<int>& tets_;
    const SteadyLoad& load_;
    std::vector<int> reduced_;
    int n_ = 0, threads_ = 1;
    bool finite_ = true;
    std::vector<std::array<float, 55>> by_stress_;  // per element: G is the same along each axis, and symmetric
    std::vector<Eigen::Matrix<double, 18, 18>> turning_;
};

}  // namespace chudware::sim
