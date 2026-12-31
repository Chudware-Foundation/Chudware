// Supernodal multifrontal sparse Cholesky (A = L L^T) for the SPD systems the FEA
// solvers factor: reduced stiffness, shifted K + |sigma| M, conduction.
//
// A scalar simplicial Cholesky spends a 3D solid's factorization one fill entry at a
// time. This one groups columns with the same structure into dense supernodes and
// runs the elimination as dense partial factorizations of frontal matrices, which is
// where a vectorized, cache-blocked, threaded kernel applies. It needs nothing
// beyond Eigen, so every platform gets it.
//
// Only the lower triangle (row >= column) of the input is read; entries above the
// diagonal are ignored. The input must be compressed with strictly ascending row
// indices per column. analyze() takes the pattern, factorize() the values of a
// matrix with that same pattern, so a loop that changes values only (contact
// active sets, Newton tangents) pays for one ordering.
//
// The factorization is STRICT: a non-positive pivot fails factorize() instead of
// being perturbed, so "factorize succeeded" keeps meaning "numerically SPD".
//
// Results do not depend on the thread count: the elimination order, the blocking
// and every summation order are fixed by analyze().
#pragma once

#include <cstdint>
#include <vector>

#include <Eigen/SparseCore>

namespace chudware::sim {

class SupernodalLLT {
public:
    SupernodalLLT() = default;
    ~SupernodalLLT();
    SupernodalLLT(const SupernodalLLT&) = delete;
    SupernodalLLT& operator=(const SupernodalLLT&) = delete;

    // Ordering + symbolic factorization. False on an unsupported input (not square,
    // not compressed, unsorted rows). A lack of memory is no property of the matrix: here and in every call below it is
    // thrown as std::bad_alloc, and never reported as a matrix that is not positive definite.
    //
    // `changing` lists the unknowns between which values will change from one factorization
    // to the next: the contact faces of a study. They are eliminated last where that pays, so
    // that refactorize() can keep everything below them. The last `border` unknowns, which may be joined with thousands of
    // others, are left out of the ordering and go last. Not together with `changing`.
    bool analyze(const Eigen::SparseMatrix<double>& A, const std::vector<int>& changing = {}, int border = 0);

    // Numeric factorization of a matrix with the analyzed pattern. `threads` <= 0
    // uses the OpenMP default. False on a non-positive or non-finite pivot or a
    // pattern mismatch; the factor is then unusable until
    // the next successful factorize().
    bool factorize(const Eigen::SparseMatrix<double>& A, int threads = 0);

    // The same, bit for bit, for a matrix that differs from the one given to the last
    // factorize() only in entries between two `changing` unknowns. It costs changing_work()
    // instead of work(). It may follow a factorize() or refactorize() that found an
    // indefinite matrix.
    bool refactorize(const Eigen::SparseMatrix<double>& A, int threads = 0);

    // How many eigenvalues of a symmetric matrix with the analyzed pattern are negative, by Sylvester's law from the
    // signs of the pivots of A = L D L^T. Keeps no factor, so it needs only the memory of the updates, and leaves the
    // one of factorize() as it is. There is no pivoting: `growth` is the largest sum of the squares of a row of
    // L |D|^1/2 over its diagonal entry. It is 1 at most for a positive definite matrix, and the count is that of a
    // matrix that differs from A by rounding times `growth`. -1 when there is no answer, and with `changing` unknowns.
    // `border_growth` is that of the rows of the `border`, which `growth` leaves out.
    int negative_eigenvalues(const Eigen::SparseMatrix<double>& A, double& growth, int threads = 0, double* border_growth = nullptr);

    // Solve A x = b in place (x holds b on entry). Requires a successful factorize().
    bool solve_in_place(double* x) const;
    // The two halves of that solve, with P the fill-reducing permutation:
    // lower_solve writes L^-1 P in, upper_solve writes P^T L^-T in. `in` and `out`
    // may be the same array. A generalized eigensolver uses them to reduce
    // K x = lambda M x to standard form.
    bool lower_solve(const double* in, double* out) const;
    bool upper_solve(const double* in, double* out) const;

    bool factored() const { return factored_; }
    int size() const { return n_; }
    // Bytes held by the numeric factor and the symbolic structure.
    uint64_t factor_bytes() const;
    // Stored factor entries (the dense supernode blocks), for reporting.
    uint64_t factor_entries() const { return static_cast<uint64_t>(lx_size_); }
    // Most entries the update matrices hold at once during factorize(), beside the
    // factor: each front passes the lower half of a dense update to its parent, and the small
    // fronts of one tree level are eliminated together. Those that refactorize() needs again stay.
    // `times` > 1 answers for a matrix with a block of that many unknowns in place of each one here.
    uint64_t update_entries_peak(int times = 1) const;
    // Bytes that negative_eigenvalues() takes beside the structure: it keeps no factor, only the block it works on.
    uint64_t count_bytes() const;
    int supernodes() const { return static_cast<int>(sfirst_.size()) - 1; }
    // Predicted factorization work, sum over columns of (column count)^2: what the
    // ordering was chosen to minimize, and what a caller should budget time on.
    double work() const { return work_; }
    // The part of work() that refactorize() repeats.
    double changing_work() const { return changing_work_; }

    // The dense kernel is AVX2 + FMA on an x86-64 CPU that has them and Eigen's
    // baseline product everywhere else. This forces the baseline one process-wide,
    // so both can be exercised on one machine.
    static void use_portable_kernel(bool portable);

private:
    struct Inertia;
    void reset();
    // With `inertia` the front is eliminated as L D L^T, counted and dropped.
    bool process_front(int s, const double* ax, int inner_threads, Inertia* inertia);
    // Eliminates the fronts of the unknowns that change, or all the others.
    bool eliminate(const Eigen::SparseMatrix<double>& A, int threads, bool changing, Inertia* inertia = nullptr);
    void drop_updates(bool all);
    template <class Visit>
    void sweep(bool down, const Visit& visit) const;
    bool big_front(int s, int b) const;  // with b unknowns per graph node
    bool big_block(int s) const;
    // Whether the update of supernode `c`, a child of `s`, is needed again by refactorize().
    bool kept(int c, int s) const { return changes_[s] && !changes_[c]; }

    int n_ = 0;       // scalar unknowns
    int b_ = 1;       // unknowns per graph node (3 when A is made of 3x3 blocks)
    int nn_ = 0;      // graph nodes, n_ / b_
    int border_ = 0;  // unknowns at the end that were left out of the ordering
    int64_t pattern_nnz_ = 0;

    std::vector<int> inv_;          // original node -> elimination position
    std::vector<int> sfirst_;       // S+1: first node of each supernode
    std::vector<int> rstart_;       // S+1: offsets into rows_
    std::vector<int> rows_;         // row nodes below each supernode, ascending
    std::vector<int> place_;        // of each of them in the front of the parent, whose own columns come first
    std::vector<int64_t> lstart_;   // S+1: offsets of each supernode block in lx_
    std::vector<int> cstart_;       // S+1: offsets into child_
    std::vector<int> child_;        // children of each supernode, ascending
    std::vector<int> level_start_;  // offsets into level_order_
    std::vector<int> level_order_;  // supernodes grouped by height above the leaves
    std::vector<int64_t> amap_start_;  // S+1: offsets into amap_src_/amap_dst_
    std::vector<int> amap_src_;        // value index in A
    std::vector<uint32_t> amap_dst_;   // offset inside the supernode block
    std::vector<char> changes_;        // whether a supernode is made of `changing` unknowns
    std::vector<double*> update_;      // what each supernode passes to its parent
    bool rest_done_ = false;           // the fronts that do not change are eliminated

    double* lx_ = nullptr;
    int64_t lx_size_ = 0;
    double work_ = 0.0, changing_work_ = 0.0;
    int max_rows_ = 0;  // largest below-supernode row count, in scalar unknowns
    bool factored_ = false;
};

// Single-RHS LDLT for a full symmetric contact matrix with three free DOFs
// per node. Returns false and leaves out unchanged if the general solver is
// needed (layout, pivot, allocation or residual check).
bool solve_contact_ldlt(const Eigen::SparseMatrix<double>& A, const Eigen::VectorXd& rhs,
                        Eigen::VectorXd& out);

}  // namespace chudware::sim
