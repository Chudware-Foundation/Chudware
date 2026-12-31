// The mass matrix of a part that carries units: own + carried carried'. A unit moves with the mean of a whole face, so as a
// sparse matrix it would join every node of that face with every other. `carried` has six columns for each unit instead.
#pragma once

#include <cmath>

#include <Eigen/Dense>
#include <Eigen/SparseCore>

namespace chudware::sim {

struct MassMatrix {
    const Eigen::SparseMatrix<double>& own;  // both triangles
    const Eigen::MatrixXd* carried = nullptr;

    MassMatrix(const Eigen::SparseMatrix<double>& part, const Eigen::MatrixXd* units = nullptr)
        : own(part), carried(units && units->cols() > 0 ? units : nullptr) {}

    template <class X>
    Eigen::Matrix<double, Eigen::Dynamic, X::ColsAtCompileTime> operator*(const Eigen::MatrixBase<X>& x) const {
        Eigen::Matrix<double, Eigen::Dynamic, X::ColsAtCompileTime> y = own * x;
        add_carried(x, y);
        return y;
    }
    template <class X, class Y>
    void add_carried(const X& x, Y& y) const {
        if (carried) y.noalias() += *carried * (carried->transpose() * x).eval();
    }

    int border() const { return carried ? static_cast<int>(carried->cols()) : 0; }
    // For A = K - place own the matrix [[A, B], [B', D]] with B = |place|^1/2 carried and D = 1, or -1 for a negative place.
    // Without its last unknowns it is K - place M, so by Sylvester's law it has as many negative eigenvalues as that, and
    // one more for each -1. Only its lower triangle is complete. With `apart` B is zero in the same pattern.
    Eigen::SparseMatrix<double> with_border(const Eigen::SparseMatrix<double>& A, double place, bool apart = false) const {
        const int n = static_cast<int>(A.cols()), more = border();
        const double by = apart ? 0.0 : std::sqrt(std::abs(place));
        Eigen::SparseMatrix<double> out(n + more, n + more);
        const auto joined = [&](int c) { return (carried->row(c).array() != 0.0).any(); };
        Eigen::VectorXi count(n + more);
        for (int c = 0; c < n; ++c) count(c) = A.outerIndexPtr()[c + 1] - A.outerIndexPtr()[c] + (joined(c) ? more : 0);
        for (int c = 0; c < more; ++c) count(n + c) = more - c;
        out.reserve(count);
        for (int c = 0; c < n; ++c) {
            for (Eigen::SparseMatrix<double>::InnerIterator it(A, c); it; ++it) out.insert(it.row(), c) = it.value();
            for (int r = 0; r < more && joined(c); ++r) out.insert(n + r, c) = by * (*carried)(c, r);
        }
        for (int c = 0; c < more; ++c)
            for (int r = c; r < more; ++r) out.insert(n + r, n + c) = r != c ? 0.0 : !apart && place < 0.0 ? -1.0 : 1.0;
        out.makeCompressed();
        return out;
    }
};

}  // namespace chudware::sim
