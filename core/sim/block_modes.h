// The lowest modes of K x = lambda M x without a factor of K, for meshes whose factor does not fit in memory. All modes
// asked for, and a few more, are improved together (LOBPCG): each step takes the best shapes in the span of the present
// ones, of their preconditioned residuals and of the last change. Equal frequencies come out together.
#pragma once

#include <functional>

#include <Eigen/SparseCore>

#include "sim/mass_matrix.h"

namespace chudware::sim {

struct BlockModes {
    Eigen::VectorXd values;
    Eigen::MatrixXd vectors;  // x' M x = 1
    bool converged = false;
    int steps = 0;
    double lowest = 0.0;  // the lowest value seen. One that is clearly negative proves that K is not positive definite
};

// The `count` lowest modes beside the `known` ones, whose x' M x = 1. `precondition` gives Z = P R with P symmetric,
// positive definite and close to the inverse of K. K and M store both triangles, and K is positive definite beside
// the known modes. Nothing here counts the modes, so once they are found a second search starts from other shapes. A mode it
// finds among them takes its place there.
BlockModes block_modes(const Eigen::SparseMatrix<double>& K, const MassMatrix& M, int count,
                       const Eigen::MatrixXd& known,
                       const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition, int threads,
                       const std::function<bool()>& cancelled);

int block_modes_size(int count);  // how many shapes are improved together

// The largest relative error allowed in a movement under steady loads. Rounding makes 2e-6 on a steel sheet
// of 400 x 300 x 1 mm held at one side and 4e-5 on one of 600 x 400 x 0.5 mm, where the mesh is off by far more.
constexpr double kSteadyError = 1e-4;

// Solves K x = b by conjugate gradients with the same `precondition`. False when the error stays above
// kSteadyError.
bool steady_shape(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& b,
                  const std::function<void(const Eigen::VectorXd&, Eigen::VectorXd&)>& precondition, int threads,
                  const std::function<bool()>& cancelled, Eigen::Ref<Eigen::VectorXd> x);

}  // namespace chudware::sim
