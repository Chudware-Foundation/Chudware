// The natural frequencies of a part that turns at a steady speed, seen from the part.
// Theory: SOLVER_VERIFICATION.md, P13.
#pragma once

#include <Eigen/Core>
#include <Eigen/SparseCore>

#include "sim/sim_cancel.h"

namespace chudware::sim {

// Every point moves as real(x exp(i w t)) with x = now - i * quarter: at `now` when t = 0, and at `quarter` a
// quarter of a swing later. `now` is the largest movement of the swing. Without Coriolis forces `quarter` is zero.
struct SpinModes {
    Eigen::VectorXd omega;  // rising, of (K - w^2 M + i w C) x = 0
    Eigen::MatrixXd now, quarter;
    bool ok = false;
};

// The `count` lowest modes. K and M are symmetric and positive definite, C is the skew matrix of the Coriolis
// forces, and `start` holds the lowest modes without it, more than `count` of them.
SpinModes spin_modes(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M,
                     const Eigen::SparseMatrix<double>& C, const Eigen::MatrixXd& start, int count,
                     const SimCancelToken& cancel = {});

// How many modes lie below `omega`, by the signs of the pivots of K - w^2 M + i w C. `growth` is that of
// SupernodalLLT::negative_eigenvalues. -1 when there is no answer.
int spin_modes_below(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M,
                     const Eigen::SparseMatrix<double>& C, double omega, double& growth);

}  // namespace chudware::sim
