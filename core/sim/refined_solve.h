// Iterative refinement of a sparse symmetric solve, with a check that the answer is good enough.
#pragma once

#include <Eigen/SparseCore>

#include <cmath>
#include <limits>

namespace chudware::sim {
// Largest accepted relative stress error from the equation solve, far below that of any mesh.
// Moving a part about changes only the rounding. In 36 cases (straight and 45 degree strips, a thick
// plate, a thin part with a hole) deflection and peak stress changed less than this estimate each time.
constexpr double solution_error_limit = 1e-3;
constexpr double solution_error_notice = 1e-4;

// b - A x for a symmetric matrix stored as its lower triangle, summed in twice the working
// precision. Nearly equal terms cancel here, and plain sums would leave only their rounding.
inline Eigen::VectorXd exact_residual(const Eigen::SparseMatrix<double>& lower, const Eigen::VectorXd& x,
                                      const Eigen::VectorXd& b) {
    Eigen::VectorXd hi = b, lo = Eigen::VectorXd::Zero(b.size());
    auto subtract = [&](Eigen::Index row, double a, double v) {
        const double p = -a * v, tail = std::fma(-a, v, -p);
        const double sum = hi[row] + p, part = sum - hi[row];
        lo[row] += (hi[row] - (sum - part)) + (p - part) + tail;
        hi[row] = sum;
    };
    for (int j = 0; j < lower.outerSize(); ++j)
        for (Eigen::SparseMatrix<double>::InnerIterator it(lower, j); it; ++it) {
            subtract(it.row(), it.value(), x[j]);
            if (it.row() != j) subtract(j, it.value(), x[it.row()]);
        }
    return hi + lo;
}

// Improve x in A x = b with a factorization of A (solve(v) overwrites v with A^-1 v) and return the
// relative error of x in the energy norm, which for a structure is the relative error in stress.
// A force balance is no substitute: in a thin plate with stiff interfaces the last digit of a
// displacement is already a large force, so its size follows the load and not the accuracy.
// Infinite when the solve is useless.
template <class Solve>
double refine(const Eigen::SparseMatrix<double>& lower, const Eigen::VectorXd& b, Eigen::VectorXd& x, Solve&& solve,
              int passes = 5) {
    constexpr double useless = std::numeric_limits<double>::infinity();
    if (b.isZero(0)) return x.isZero(0) ? 0 : useless;
    const Eigen::VectorXd diagonal = lower.diagonal();
    for (int pass = 0;; ++pass) {
        const double energy = x.dot(b);
        const Eigen::VectorXd gap = exact_residual(lower, x, b);
        Eigen::VectorXd fix = gap;
        if (!(energy > 0) || !solve(fix) || !fix.allFinite()) return useless;
        // The error is measured with the factorization, so first check that it really inverts A.
        const double size = gap.cwiseAbs2().cwiseQuotient(diagonal).sum();
        const double left = exact_residual(lower, fix, gap).cwiseAbs2().cwiseQuotient(diagonal).sum();
        if (!(left <= .01 * size)) return useless;
        const double error = std::sqrt(std::abs(fix.dot(gap)) / energy);
        if (error < 1e-9 || pass == passes)
            // Rounding in the stiffness terms themselves comes on top.
            return error + 1.1e-16 * diagonal.dot(x.cwiseAbs2()) / energy;
        x += fix;
    }
}
}  // namespace chudware::sim
