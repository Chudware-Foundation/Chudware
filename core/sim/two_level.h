// The preconditioner of the low-memory solver on ten-node tets. The unknowns at the corners of the
// elements, with the middles of the edges halfway between them, are a coarser model of the same
// part. That model is small enough to factor. Solving it takes care of bending, twisting and every
// other long-range motion, and a few smoothing steps on the full mesh do the rest. The number of
// conjugate-gradient steps then hardly depends on the element size or on how slender the part is.
// It grows where elements are flat: elements four times as long as thick take three times the steps.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include <Eigen/SparseCore>

#include "sim/supernodal_llt.h"

namespace chudware::sim {

// y = A x for a symmetric matrix that stores both triangles.
void symmetric_multiply(const Eigen::SparseMatrix<double>& A, const Eigen::VectorXd& x, Eigen::VectorXd& y,
                        int threads);

class TwoLevel {
public:
    // The corner nodes that a node takes its motion from in the coarser model: itself, or the two
    // ends of its edge. -1 where there is none.
    using Ends = std::array<int, 2>;
    static std::vector<Ends> node_ends(const std::vector<int>& tets, std::size_t nodes);

    // reduced[3 * node + axis] is the row of that unknown in K, or -1 where it is held.
    TwoLevel(const std::vector<int>& tets, const std::vector<int>& reduced, int rows);

    // Takes the values of K, whose pattern may not change between calls. `admit` is asked once,
    // with the bytes the coarse factorization needs. False when it says no, or when the coarse
    // model is not positive definite: then K is not either.
    bool update(const Eigen::SparseMatrix<double>& K, int threads,
                const std::function<bool(std::uint64_t)>& admit);

    // z = M^-1 r, with M symmetric and positive definite.
    void apply(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z);

private:
    struct Parent { int row = -1; double weight = 0.0; };

    void coarse_matrix(const Eigen::SparseMatrix<double>& K, int threads);
    void block_inverse(const Eigen::VectorXd& r, Eigen::VectorXd& z) const;
    void smooth(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z);

    std::vector<std::array<Parent, 2>> parents_;  // per row of K
    std::vector<int> child_start_, child_;        // rows of K below each coarse unknown
    std::vector<int> block_start_;                // first row of each node in K, and the end
    std::vector<std::array<double, 9>> block_;    // inverse diagonal block per node
    Eigen::SparseMatrix<double> coarse_;          // lower triangle
    SupernodalLLT factor_;
    bool analyzed_ = false;
    double largest_ = 0.0;                        // eigenvalue of block^-1 K
    int threads_ = 1;
    Eigen::VectorXd step_, rest_, scaled_, product_, below_, correction_;
};

}  // namespace chudware::sim
