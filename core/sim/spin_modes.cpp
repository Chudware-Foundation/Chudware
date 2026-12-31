#include "sim/spin_modes.h"

#include <cmath>
#include <complex>
#include <limits>
#include <vector>

#include <Eigen/Dense>
#include <Eigen/SparseCholesky>

#include "sim/supernodal_llt.h"

namespace chudware::sim {

SpinProblem::SpinProblem(const Eigen::SparseMatrix<double>& stiffness, const MassMatrix& mass, const Eigen::SparseMatrix<double>& coriolis,
                         const Eigen::Vector3d& spin)
    : K(stiffness), M(mass), C(coriolis), across(Eigen::MatrixXd::Zero(stiffness.rows(), mass.border())), speed(spin.norm()) {
    Eigen::Matrix3d turn;
    turn << 0, -spin(2), spin(1), spin(2), 0, -spin(0), -spin(1), spin(0), 0;
    for (Eigen::Index c = 0; c < across.cols(); c += 6) across.middleCols<3>(c) = M.carried->middleCols<3>(c) * turn;
}

Eigen::VectorXd SpinProblem::stiff(const Eigen::VectorXd& x) const {
    Eigen::VectorXd y = K * x;
    if (M.carried) y.noalias() -= across * (across.transpose() * x).eval();
    return y;
}

Eigen::VectorXd SpinProblem::coriolis(const Eigen::VectorXd& x) const {
    Eigen::VectorXd y = C * x;
    if (M.carried) y.noalias() += 2.0 * across * (M.carried->transpose() * x).eval();
    return y;
}

// With y = w x the problem is linear: [K 0; 0 M] z = w [-iC M; M 0] z. Both matrices are Hermitian and the first is
// positive definite, so every w is real. In a basis Q of real movements with Q'KQ = I and Q'MQ = L L' it is
// [-iQ'CQ L; L' 0] v = (1/w) v. The basis grows by what is left over of each wanted mode, solved with K, until
// nothing is.
SpinModes spin_modes(const SpinProblem& problem, const Eigen::MatrixXd& start, int count, const SimCancelToken& cancel) {
    using Complex = std::complex<double>;
    SpinModes out;
    const Eigen::SparseMatrix<double>& K = problem.K;
    const MassMatrix& M = problem.M;
    const Eigen::Index n = K.rows();
    if (count < 1 || start.cols() < count || start.rows() != n) return out;
    SupernodalLLT fast;
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> slow;
    const bool factored = fast.analyze(K) && fast.factorize(K);
    if (!factored && slow.compute(K).info() != Eigen::Success) return out;
    if (!factored && !(slow.vectorD().array() > 0.0).all()) {
        out.gives_way = true;
        return out;
    }
    const auto solve_own = [&](Eigen::VectorXd& x) {
        if (!factored) x = slow.solve(x);
        return (!factored || fast.solve_in_place(x.data())) && x.allFinite();
    };
    // Woodbury: (K - H H')^-1 = K^-1 + K^-1 H (1 - H' K^-1 H)^-1 H' K^-1. By Schur's complement K - H H' is positive definite
    // just when that small matrix is.
    const Eigen::MatrixXd& across = problem.across;
    Eigen::MatrixXd by_them(n, across.cols());
    for (Eigen::Index c = 0; c < across.cols(); ++c) {
        Eigen::VectorXd x = across.col(c);
        if (!solve_own(x)) return out;
        by_them.col(c) = x;
    }
    const Eigen::LLT<Eigen::MatrixXd> left_over(Eigen::MatrixXd::Identity(across.cols(), across.cols()) - across.transpose() * by_them);
    if (left_over.info() != Eigen::Success) {
        out.gives_way = true;
        return out;
    }
    const auto solve = [&](Eigen::VectorXd& x) {
        if (!solve_own(x)) return false;
        if (across.cols() > 0) x += by_them * left_over.solve(across.transpose() * x);
        return x.allFinite();
    };

    constexpr int kRounds = 40;
    constexpr double kTolerance = 1e-7;  // of what is left over; the frequency is off by about its square
    std::vector<Eigen::VectorXd> q, kq, mq, cq;
    const auto add = [&](Eigen::VectorXd x) {
        const double before = std::sqrt(std::max(0.0, x.dot(problem.stiff(x))));
        for (int pass = 0; pass < 2; ++pass)
            for (std::size_t i = 0; i < q.size(); ++i) x -= kq[i].dot(x) * q[i];
        Eigen::VectorXd kx = problem.stiff(x);
        const double size = std::sqrt(std::max(0.0, x.dot(kx)));
        if (!(size > 1e-10 * before) || !std::isfinite(size)) return;
        x /= size;
        kq.push_back(kx / size);
        mq.push_back(M * x);
        cq.push_back(problem.coriolis(x));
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
            const double off = std::sqrt((left.dot(problem.stiff(left)) + right.dot(problem.stiff(right))) / c.squaredNorm());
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
// The units add -G (w^2 - W W - 2 i w W) G' = -B B* to it, with W = [spin]x and B = G (w - i W), because i W is Hermitian.
// So it is what is left of [A B; B* 1] without its last unknowns, and has as many negative eigenvalues (Sylvester).
int spin_modes_below(const SpinProblem& problem, double omega, double scale, double& off) {
    const Eigen::SparseMatrix<double>& C = problem.C;
    const Eigen::Index n = problem.K.rows();
    const int units = problem.M.border();
    const Eigen::SparseMatrix<double> A = problem.K - omega * omega * problem.M.own;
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
    // The border goes last, its lower triangle alone, and a node that is joined to it is joined to all of it.
    for (Eigen::Index r = 0; r < n && units > 0; ++r) {
        if (!(problem.M.carried->row(r).array() != 0.0).any()) continue;
        for (int c = 0; c < units; ++c) {
            const double real = omega * (*problem.M.carried)(r, c), turned = problem.across(r, c);
            entries.emplace_back(2 * n + c, r, real);
            entries.emplace_back(2 * n + c, r + n, -turned);
            entries.emplace_back(2 * n + units + c, r, turned);
            entries.emplace_back(2 * n + units + c, r + n, real);
        }
    }
    for (int c = 0; c < 2 * units; ++c)
        for (int r = c; r < 2 * units; ++r) entries.emplace_back(2 * n + r, 2 * n + c, r == c ? 1.0 : 0.0);
    Eigen::SparseMatrix<double> both(2 * (n + units), 2 * (n + units));
    both.setFromTriplets(entries.begin(), entries.end());
    both.makeCompressed();
    SupernodalLLT pivots;
    double growth = 0.0, border_growth = 0.0;
    const int negative = pivots.analyze(both, {}, 2 * units) ? pivots.negative_eigenvalues(both, growth, 0, &border_growth) : -1;
    // Rounding in the border changes by that part of it what the units add, which is at most (w + speed)^2 of their mass.
    const double most = omega + problem.speed;
    off = 100.0 * std::numeric_limits<double>::epsilon() * (growth * scale + (units > 0 ? border_growth * most * most : 0.0));
    return negative < 0 || negative % 2 != 0 ? -1 : negative / 2;
}

}  // namespace chudware::sim
