#pragma once

#include <Eigen/Core>
#include <Eigen/SparseCore>

namespace chudware::sim {
// Shared factor ladder: modal returns eigenvalues of K phi=lambda M phi using
// shifted inversion; buckling treats M as K_G and returns the smallest reciprocal
// eigenvalues of K_G phi=mu K phi using the zero-shift K inverse, lambda=-1/mu.
// The factored stiffness must be SPD. False on factorization failure, and when the modes have not
// converged after `restarts` restarts of the iteration. `lowest` is for buckling: on entry the lowest load factor where it is known
// from an earlier search, else 0. On return it is not 0 where the modes crowd together, so that knowing it makes the next search faster.
bool fea_shift_invert(const Eigen::SparseMatrix<double>& K,
                      const Eigen::SparseMatrix<double>& M, int n_modes,
                      double sigma, bool buckling,
                      Eigen::VectorXd& eigenvalues, Eigen::MatrixXd& eigenvectors,
                      int restarts = 1000, double* lowest = nullptr);
}
