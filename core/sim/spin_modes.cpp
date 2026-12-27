#include "sim/spin_modes.h"

#include <cmath>
#include <complex>
#include <vector>

#include <Eigen/Dense>
#include <Eigen/SparseCholesky>

#include "sim/supernodal_llt.h"

namespace chudware::sim {

// With y = w x the problem is linear: [K 0; 0 M] z = w [-iC M; M 0] z. Both matrices are Hermitian and the first is
// positive definite, so every w is real. In a basis Q of real movements with Q'KQ = I and Q'MQ = L L' it is
// [-iQ'CQ L; L' 0] v = (1/w) v. The basis grows by what is left over of each wanted mode, solved with K, until
// nothing is.
SpinModes spin_modes(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M,
                     const Eigen::SparseMatrix<double>& C, const Eigen::MatrixXd& start, int count,
                     const SimCancelToken& cancel) {
    using Complex = std::complex<double>;
    SpinModes out;
    const Eigen::Index n = K.rows();
    if (count < 1 || start.cols() < count || start.rows() != n) return out;
    SupernodalLLT fast;
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> slow;
    const bool factored = fast.analyze(K) && fast.factorize(K);
    if (!factored && slow.compute(K).info() != Eigen::Success) return out;
    const auto solve = [&](Eigen::VectorXd& x) {
        if (!factored) x = slow.solve(x);
        return (!factored || fast.solve_in_place(x.data())) && x.allFinite();
    };

    constexpr int kRounds = 40;
    constexpr double kTolerance = 1e-7;  // of what is left over; the frequency is off by about its square
    std::vector<Eigen::VectorXd> q, kq, mq, cq;
    const auto add = [&](Eigen::VectorXd x) {
        const double before = std::sqrt(std::max(0.0, x.dot(K * x)));
        for (int pass = 0; pass < 2; ++pass)
            for (std::size_t i = 0; i < q.size(); ++i) x -= kq[i].dot(x) * q[i];
        Eigen::VectorXd kx = K * x;
        const double size = std::sqrt(std::max(0.0, x.dot(kx)));
        if (!(size > 1e-10 * before) || !std::isfinite(size)) return;
        x /= size;
        kq.push_back(kx / size);
        mq.push_back(M * x);
        cq.push_back(C * x);
        q.push_back(std::move(x));
    };
    for (Eigen::Index i = 0; i < start.cols(); ++i) add(start.col(i));

    for (int round = 0; round < kRounds; ++round) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return out;
        const Eigen::Index m = static_cast<Eigen::Index>(q.size());
        if (m < count) return out;
        Eigen::MatrixXd Mr(m, m), Cr(m, m);
        for (Eigen::Index i = 0; i < m; ++i)
            for (Eigen::Index j = 0; j < m; ++j) {
                Mr(i, j) = q[static_cast<std::size_t>(i)].dot(mq[static_cast<std::size_t>(j)]);
                Cr(i, j) = q[static_cast<std::size_t>(i)].dot(cq[static_cast<std::size_t>(j)]);
            }
        const Eigen::LLT<Eigen::MatrixXd> llt(0.5 * (Mr + Mr.transpose()));
        if (llt.info() != Eigen::Success) return out;
        const Eigen::MatrixXd L = llt.matrixL();
        Eigen::MatrixXcd small = Eigen::MatrixXcd::Zero(2 * m, 2 * m);
        small.topLeftCorner(m, m) = Complex(0, -0.5) * (Cr - Cr.transpose());
        small.topRightCorner(m, m) = L.cast<Complex>();
        small.bottomLeftCorner(m, m) = L.transpose().cast<Complex>();
        const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> eigen(small);
        if (eigen.info() != Eigen::Success) return out;

        out.omega.resize(count);
        out.now.setZero(n, count);
        out.quarter.setZero(n, count);
        std::vector<Eigen::VectorXd> rest;
        double worst = 0.0;
        for (int k = 0; k < count; ++k) {
            const Eigen::Index at = 2 * m - 1 - k;  // the largest 1/w is the lowest w
            const double inverse = eigen.eigenvalues()(at);
            if (!(inverse > 0.0)) return out;
            const double w = 1.0 / inverse;
            Eigen::VectorXcd c = eigen.eigenvectors().col(at).head(m);
            Eigen::VectorXd a = Eigen::VectorXd::Zero(n), b = a, ma = a, mb = a, ca = a, cb = a;
            for (Eigen::Index i = 0; i < m; ++i) {
                const double re = c(i).real(), im = c(i).imag();
                const std::size_t s = static_cast<std::size_t>(i);
                a += re * q[s], b += im * q[s], ma += re * mq[s], mb += im * mq[s], ca += re * cq[s], cb += im * cq[s];
            }
            // K x should be w^2 M x - i w C x.
            Eigen::VectorXd left = w * w * ma + w * cb, right = w * w * mb - w * ca;
            if (!solve(left) || !solve(right)) return out;
            left -= a, right -= b;
            const double off = std::sqrt((left.dot(K * left) + right.dot(K * right)) / c.squaredNorm());
            worst = std::max(worst, off);
            if (off > kTolerance) rest.push_back(std::move(left)), rest.push_back(std::move(right));
            // Turn the phase so that the real part is as large as it can be.
            const Complex square(a.squaredNorm() - b.squaredNorm(), 2.0 * a.dot(b));
            const Complex turn = std::polar(1.0, -0.5 * std::arg(square));
            out.omega(k) = w;
            out.now.col(k) = turn.real() * a - turn.imag() * b;
            out.quarter.col(k) = -(turn.real() * b + turn.imag() * a);
        }
        if (worst <= kTolerance) {
            out.ok = true;
            return out;
        }
        const std::size_t had = q.size();
        for (Eigen::VectorXd& x : rest) add(std::move(x));
        if (q.size() == had) break;  // rounding is all that is left
    }
    return out;
}

// For a mode x of that matrix at w, d/dw of x* (K - w^2 M + i w C) x is -(x* K x + w^2 x* M x) / w < 0: as w grows from
// 0, where the matrix is positive, each mode turns one more of its eigenvalues negative and none turns back. A Hermitian
// matrix A + iB has the eigenvalues of the real one [A -B; B A], each twice.
int spin_modes_below(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M,
                     const Eigen::SparseMatrix<double>& C, double omega, double& growth) {
    const Eigen::Index n = K.rows();
    const Eigen::SparseMatrix<double> A = K - omega * omega * M;
    std::vector<Eigen::Triplet<double>> entries;
    entries.reserve(static_cast<std::size_t>(2 * (A.nonZeros() + C.nonZeros())));
    for (Eigen::Index c = 0; c < n; ++c) {
        for (Eigen::SparseMatrix<double>::InnerIterator it(A, c); it; ++it) {
            entries.emplace_back(it.row(), c, it.value());
            entries.emplace_back(it.row() + n, c + n, it.value());
        }
        for (Eigen::SparseMatrix<double>::InnerIterator it(C, c); it; ++it) {
            entries.emplace_back(it.row() + n, c, omega * it.value());
            entries.emplace_back(c, it.row() + n, omega * it.value());
        }
    }
    Eigen::SparseMatrix<double> both(2 * n, 2 * n);
    both.setFromTriplets(entries.begin(), entries.end());
    both.makeCompressed();
    SupernodalLLT pivots;
    const int negative = pivots.analyze(both) ? pivots.negative_eigenvalues(both, growth) : -1;
    return negative < 0 || negative % 2 != 0 ? -1 : negative / 2;
}

}  // namespace chudware::sim
