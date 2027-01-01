#pragma once
// The rows of a large sparse Jacobian, sorted into independent ones and those that follow
// from earlier rows. A constraint touches a few variables, so with a good column order this
// takes milliseconds where a dense pivoted QR of the same matrix takes a second.
#include <Eigen/Core>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseCore>

#include <memory>
#include <optional>
#include <vector>

namespace chudware::solver {

// A = U diag(S) V^T, with S falling.
struct Svd {
    Eigen::MatrixXd U, V;
    Eigen::VectorXd S;
};

// What Eigen's BDCSVD gives, if that is right. In Eigen 3.4.0 it can be wrong by half the largest
// value, or not a number, when a matrix of 16 or more columns has independent blocks, equal blocks
// or dependent rows. Constraint Jacobians have all three. The result is checked against the
// definition, and JacobiSVD replaces a wrong one. `options` are Eigen's, and must ask for V.
Svd checked_svd(const Eigen::MatrixXd& A, unsigned options);

// How many singular values of `M` exceed `limit`, as JacobiSVD finds them.
int singular_values_above(const Eigen::MatrixXd& M, double limit);

class RowSpace {
public:
    // Dense factorizations are quicker below this many variables.
    static constexpr int kLarge = 128;

    // Rows are added in order. `tol` is the length below which what is left of a row, after
    // taking out the rows before it, counts as nothing. nullopt when a row comes near that
    // limit: only the singular values can say whether such a row is independent.
    static std::optional<RowSpace> of(const Eigen::SparseMatrix<double>& J, double tol);
    static std::optional<RowSpace> of(const Eigen::MatrixXd& J, double tol);

    int rank() const { return static_cast<int>(independent_.size()); }
    const std::vector<int>& independent() const { return independent_; }
    const std::vector<int>& dependent() const { return dependent_; }

    // The multiples of the independent rows that add up to `row`; nullopt if they do not.
    std::optional<Eigen::VectorXd> combination(const Eigen::VectorXd& row) const;

    // For each variable, the length of its unit vector's projection on the null space of J:
    // zero when the rows determine it, one when they leave it alone.
    Eigen::VectorXd freedom() const;

private:
    // The multiples of the independent rows that come nearest to `v`; leaves the rest in `v`.
    Eigen::VectorXd take_out(Eigen::VectorXd& v) const;

    std::vector<int> independent_, dependent_;
    Eigen::SparseMatrix<double, Eigen::RowMajor> rows_;  // the independent ones
    std::unique_ptr<Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>>> gram_;  // rows_ rows_^T
};

}  // namespace chudware::solver
