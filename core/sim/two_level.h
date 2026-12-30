// The preconditioner of the low-memory solver. A coarser model of the same part is small enough to
// factor. Solving it takes care of bending, twisting and every other long-range motion, and a few
// smoothing steps on the full mesh do the rest. The number of conjugate-gradient steps then hardly
// depends on the element size or on how slender the part is. It grows where elements are flat:
// ten-node tets four times as long as thick take three times the steps.
//
// The coarser model of ten-node tets has the unknowns at the corners of the elements, with the
// middles of the edges halfway between them. Other elements have no middles to leave out, so
// neighbouring nodes form groups, and each group moves and turns as one rigid piece. Ten-node tets
// whose corners are too many to factor use groups too: two to three times the steps, in less memory.
//
// Small groups take fewer steps, most of all on thin parts (a blade one element thick: 104 steps
// with 20 nodes in a group, 472 with 40). On a solid block their factor is too large (670,000
// unknowns: 2.0 GB with 20 nodes, 0.3 GB with 80). So the groups are the smallest whose factor
// takes no more memory than the stiffness matrix.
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
void symmetric_multiply(const Eigen::SparseMatrix<double>& A, const Eigen::MatrixXd& X, Eigen::MatrixXd& Y, int threads);

class TwoLevel {
public:
    // The corner nodes that a node takes its motion from in the coarser model: itself, or the two
    // ends of its edge. -1 where there is none.
    using Ends = std::array<int, 2>;
    static std::vector<Ends> node_ends(const std::vector<int>& tets, std::size_t nodes);

    // The group of each node, -1 for a node without an element. Groups have about `size` nodes and
    // never join parts that share no node.
    static std::vector<int> node_groups(const std::vector<int>& elements, std::size_t nodes_per_elem,
                                        std::size_t nodes, std::size_t size);

    enum class Coarse { Corners, Groups };  // Corners for ten-node tets only

    // reduced[3 * node + axis] is the row of that unknown in K, or -1 where it is held. Only the
    // size of K is read here.
    TwoLevel(Coarse coarse, const std::vector<double>& points, const std::vector<int>& elements,
             int nodes_per_elem, const std::vector<int>& reduced, const Eigen::SparseMatrix<double>& K);

    // Takes the values of K, whose pattern may not change between calls. `admit` is asked once,
    // with the bytes the coarse factorization needs. False when it says no, or when the coarse
    // model is not positive definite: then K is not either.
    bool update(const Eigen::SparseMatrix<double>& K, int threads,
                const std::function<bool(std::uint64_t)>& admit);

    // True when `update` failed because the coarser model gives way, which proves that K is not positive definite.
    bool gives_way() const { return gives_way_; }

    // z = M^-1 r, with M symmetric and positive definite.
    void apply(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z);
    // The same for every column of R, in much less time than one after the other.
    void apply(const Eigen::SparseMatrix<double>& K, const Eigen::MatrixXd& R, Eigen::MatrixXd& Z);

private:
    struct Parent { int row = -1; double weight = 0.0; };
    using Parents = std::array<Parent, 3>;

    int corner_parents(const std::vector<int>& tets, const std::vector<int>& reduced);
    int group_parents(const std::vector<double>& points, const std::vector<int>& elements,
                      std::size_t nodes_per_elem, const std::vector<int>& reduced, std::uint64_t entries);
    void coarse_matrix(const Eigen::SparseMatrix<double>& K, int threads);
    // For C vectors at once, with their entries side by side.
    template <int C>
    void apply_to(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z);
    template <int C>
    void block_inverse(const Eigen::VectorXd& r, Eigen::VectorXd& z) const;
    template <int C>
    void smooth(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& r, Eigen::VectorXd& z);

    std::vector<Parents> parents_;                // per row of K
    std::vector<int> child_start_, child_;        // rows of K below each coarse unknown
    std::vector<int> block_start_;                // first row of each node in K, and the end
    std::vector<std::array<double, 9>> block_;    // inverse diagonal block per node
    Eigen::SparseMatrix<double> coarse_;          // lower triangle
    SupernodalLLT factor_;
    bool analyzed_ = false, gives_way_ = false;
    double largest_ = 0.0;                        // eigenvalue of block^-1 K
    int threads_ = 1;
    Eigen::VectorXd step_, rest_, scaled_, product_, correction_, more_;
    Eigen::MatrixXd below_;
};

}  // namespace chudware::sim
