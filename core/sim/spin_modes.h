// The natural frequencies of a part that turns at a steady speed, seen from the part.
// Theory: SOLVER_VERIFICATION.md, P13.
#pragma once

#include <Eigen/Core>
#include <Eigen/SparseCore>

#include "sim/mass_matrix.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {

// (K - w^2 M + i w C) x = 0 for a part that turns and may carry units. K, M.own and C are of the part alone: K with its own
// centrifugal softening, and C the skew matrix of its Coriolis forces. The units, which M carries as G G', take
// across across' off K and add 2 across G' to C.
struct SpinProblem {
    const Eigen::SparseMatrix<double>& K;
    const MassMatrix& M;
    const Eigen::SparseMatrix<double>& C;
    Eigen::MatrixXd across;  // G [spin]x, with as many columns as M carries
    double speed = 0.0;      // length of the spin

    // `spin` in the units of w. The first three of each six columns of G are the movement of a unit. The other three, by
    // which it resists turning, must be zero.
    SpinProblem(const Eigen::SparseMatrix<double>& stiffness, const MassMatrix& mass, const Eigen::SparseMatrix<double>& coriolis,
                const Eigen::Vector3d& spin);
    Eigen::VectorXd stiff(const Eigen::VectorXd& x) const;     // K and what the units take off it, times x
    Eigen::VectorXd coriolis(const Eigen::VectorXd& x) const;  // C and what the units add to it, times x
};

// Every point moves as real(x exp(i w t)) with x = now - i * quarter: at `now` when t = 0, and at `quarter` a
// quarter of a swing later. `now` is the largest movement of the swing. Without Coriolis forces `quarter` is zero.
struct SpinModes {
    Eigen::VectorXd omega;  // rising, of (K - w^2 M + i w C) x = 0
    Eigen::MatrixXd now, quarter;
    bool ok = false;
    bool gives_way = false;  // the stiffness is not positive definite: the speed is critical or above
};

// The `count` lowest modes. `start` holds shapes near them, more than `count`: the lowest modes without Coriolis forces.
SpinModes spin_modes(const SpinProblem& problem, const Eigen::MatrixXd& start, int count, const SimCancelToken& cancel = {});

// How many modes lie below `omega`, by the signs of the pivots of K - w^2 M + i w C, -1 when there is no answer. The count
// is that of a matrix which differs from this one by rounding, and `off` is how far that can move the square of a mode.
// `scale` is the size of the squares that the elements give.
int spin_modes_below(const SpinProblem& problem, double omega, double scale, double& off);

}  // namespace chudware::sim
