#include "sim/block_modes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <vector>

#include <Eigen/Dense>

#include "sim/two_level.h"

namespace chudware::sim {

namespace {

// Tall matrices are worked on in pieces of so many rows, side by side. The pieces are the same for any number of threads, and
// so are the results.
constexpr Eigen::Index kRows = 4096;

template <class Piece>
void in_pieces(Eigen::Index rows, int threads, const Piece& piece) {
    const int pieces = static_cast<int>((rows + kRows - 1) / kRows);
    (void)threads;
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
    for (int i = 0; i < pieces; ++i) piece(i, i * kRows, std::min(kRows, rows - i * kRows));
}

// a' b
Eigen::MatrixXd inner(const Eigen::MatrixXd& a, const Eigen::MatrixXd& b, int threads) {
    std::vector<Eigen::MatrixXd> parts(static_cast<std::size_t>((a.rows() + kRows - 1) / kRows), Eigen::MatrixXd::Zero(a.cols(), b.cols()));
    in_pieces(a.rows(), threads, [&](int i, Eigen::Index from, Eigen::Index count) {
        parts[static_cast<std::size_t>(i)].noalias() += a.middleRows(from, count).transpose() * b.middleRows(from, count);
    });
    Eigen::MatrixXd sum = Eigen::MatrixXd::Zero(a.cols(), b.cols());
    for (const Eigen::MatrixXd& part : parts) sum += part;
    return sum;
}

// x by
Eigen::MatrixXd turned(const Eigen::MatrixXd& x, const Eigen::MatrixXd& by, int threads) {
    Eigen::MatrixXd out(x.rows(), by.cols());
    in_pieces(x.rows(), threads, [&](int, Eigen::Index from, Eigen::Index count) { out.middleRows(from, count).noalias() = x.middleRows(from, count) * by; });
    return out;
}

// x -= a by
void take_off(Eigen::MatrixXd& x, const Eigen::MatrixXd& a, const Eigen::MatrixXd& by, int threads) {
    in_pieces(x.rows(), threads, [&](int, Eigen::Index from, Eigen::Index count) { x.middleRows(from, count).noalias() -= a.middleRows(from, count) * by; });
}

// Shapes with their products with K and M, which every change of basis carries along.
struct Shapes {
    Eigen::MatrixXd x, kx, mx;
    Eigen::Index count() const { return x.cols(); }
    void turn(const Eigen::MatrixXd& by, int threads) {
        for (auto part : {&Shapes::x, &Shapes::kx, &Shapes::mx}) this->*part = turned(this->*part, by, threads);
    }
    void append(const Shapes& more) {
        for (auto part : {&Shapes::x, &Shapes::kx, &Shapes::mx}) this->*part = beside(this->*part, more.*part);
    }
    static Eigen::MatrixXd beside(const Eigen::MatrixXd& a, const Eigen::MatrixXd& b) {
        Eigen::MatrixXd all(b.rows(), a.cols() + b.cols());
        if (a.cols() > 0) all.leftCols(a.cols()) = a;
        all.rightCols(b.cols()) = b;
        return all;
    }
};

// `tolerance` is the square of the relative error of a shape, which is that of the frequency.
BlockModes search(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M, int count, double tolerance,
                  const Eigen::MatrixXd& known, const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                  int threads, const std::function<bool()>& cancelled, std::mt19937& random) {
    BlockModes out;
    const Eigen::Index n = K.rows();
    const Eigen::Index size = std::min<Eigen::Index>(block_modes_size(count), (n - known.cols()) / 3);
    if (size < count) return out;
    const auto times = [&](const Eigen::SparseMatrix<double>& A, const Eigen::MatrixXd& x) {
        Eigen::MatrixXd y;
        symmetric_multiply(A, x, y, threads);
        return y;
    };
    const Eigen::MatrixXd known_mx = times(M, known);
    // P applied to forces, beside the known modes.
    const auto shapes_of = [&](const Eigen::MatrixXd& force) {
        Eigen::MatrixXd x;
        precondition(force, x);
        for (int pass = 0; pass < 2 && known.cols() > 0; ++pass) take_off(x, known, inner(known_mx, x, threads), threads);
        return x;
    };
    // What the shapes add to those in `to`, with x' M x = 1. It may be small beside them. Bringing it up to size enlarges the
    // rounding in it, so its product with K, where the high modes drown all others, is taken only afterwards.
    const auto added = [&](Eigen::MatrixXd x, const Shapes& to) {
        for (int pass = 0; pass < 2 && to.count() > 0; ++pass) take_off(x, to.x, inner(to.mx, x, threads), threads);
        Shapes out;
        for (int pass = 0; pass < 2 && x.cols() > 0; ++pass) {
            const Eigen::MatrixXd mx = times(M, x);
            Eigen::MatrixXd gram = inner(x, mx, threads);
            const Eigen::VectorXd scale = gram.diagonal().cwiseMax(1e-300).cwiseSqrt().cwiseInverse();
            gram = (scale.asDiagonal() * (0.5 * (gram + gram.transpose())) * scale.asDiagonal()).eval();
            const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> parts(gram);
            const Eigen::Index kept = (parts.eigenvalues().array() > 1e-10 * parts.eigenvalues().tail<1>()(0)).count();
            const Eigen::MatrixXd by = scale.asDiagonal() * parts.eigenvectors().rightCols(kept) *
                                       parts.eigenvalues().tail(kept).cwiseSqrt().cwiseInverse().asDiagonal();
            x = turned(x, by, threads);
            out.mx = turned(mx, by, threads);
            if (pass > 0 || to.count() == 0) continue;
            take_off(x, to.x, inner(to.mx, x, threads), threads);
        }
        out.kx = times(K, x);
        out.x = std::move(x);
        return out;
    };
    const auto random_shapes = [&](Eigen::Index columns) {
        Eigen::MatrixXd noise(n, columns);
        for (double& value : noise.reshaped()) value = static_cast<double>(random()) / 4294967295.0 - 0.5;
        return shapes_of(times(M, noise));
    };
    // The best shapes in a span with x' M x = 1.
    const auto ritz = [&](const Shapes& in, Eigen::VectorXd& values) {
        const Eigen::MatrixXd small = inner(in.x, in.kx, threads);
        const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> parts(0.5 * (small + small.transpose()));
        values = parts.eigenvalues();
        return Eigen::MatrixXd(parts.eigenvectors());
    };
    // Beside a mass far heavier than the part, a few motions are all that the first shapes show. They are taken out for the rest.
    Shapes X;
    Eigen::MatrixXd P(n, 0);  // the last change
    for (int again = 0; X.count() < size; ++again) {
        if (again == 10) return out;
        X.append(added(random_shapes(size - X.count()), X));
    }
    Eigen::VectorXd values;
    X.turn(ritz(X, values), threads);
    out.lowest = values(0);
    if (!(values(0) > 0.0)) return out;
    constexpr int kSteps = 400;
    constexpr double kRounding = 1e-10;  // when rounding stops the search below this, it is done as well
    double best = std::numeric_limits<double>::infinity();
    int stalled = 0;
    const bool show = std::getenv("CHUDWARE_FEA_PROFILE") != nullptr;
    for (out.steps = 1; out.steps <= kSteps; ++out.steps) {
        if (cancelled()) return out;
        if (out.steps % 10 == 0) {  // rounding adds up in what the turns carry along
            X.kx = times(K, X.x);
            X.mx = times(M, X.x);
        }
        Eigen::MatrixXd rest = X.kx;
        take_off(rest, X.mx, values.asDiagonal(), threads);
        const Eigen::MatrixXd W = shapes_of(rest);
        // r' P r / lambda is about the square of the relative error of the shape, measured by its energy.
        std::vector<Eigen::Index> open;
        double worst = 0.0;
        for (Eigen::Index c = 0; c < X.count(); ++c) {
            const double off = std::abs(rest.col(c).dot(W.col(c))) / values(c);
            if (c < count) worst = std::max(worst, off);
            if (!(off <= tolerance)) open.push_back(c);
        }
        if (show && (out.steps % 5 == 1 || worst <= tolerance))
            std::fprintf(stderr, "[fea] block modes step %d: %d open, worst %.1e, lowest %.8g\n", out.steps, static_cast<int>(open.size()), worst, values(0));
        stalled = worst < 0.5 * best ? 0 : stalled + 1;
        if (stalled == 0) best = worst;
        if (worst <= tolerance || (stalled >= 5 && worst <= kRounding)) {
            out.converged = true;
            break;
        }
        const Shapes add = added(Shapes::beside(W(Eigen::all, open), P), X);
        // The small problem in the span of X, with values for its matrix, and of what is added.
        const Eigen::Index had = X.count(), more = add.count();
        Eigen::MatrixXd small(had + more, had + more);
        small.topLeftCorner(had, had) = inner(X.x, X.kx, threads);
        small.topRightCorner(had, more) = inner(X.x, add.kx, threads);
        small.bottomLeftCorner(more, had) = small.topRightCorner(had, more).transpose();
        small.bottomRightCorner(more, more) = inner(add.x, add.kx, threads);
        const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> parts(0.5 * (small + small.transpose()));
        if (parts.info() == Eigen::Success) out.lowest = parts.eigenvalues()(0);
        if (parts.info() != Eigen::Success || !(parts.eigenvalues()(0) > 0.0) || !parts.eigenvalues().allFinite()) return out;
        values = parts.eigenvalues().head(had);
        Shapes change = add;
        change.turn(parts.eigenvectors().leftCols(had).bottomRows(more), threads);
        X.turn(parts.eigenvectors().leftCols(had).topRows(had), threads);
        X.x += change.x;
        X.kx += change.kx;
        X.mx += change.mx;
        P = change.x(Eigen::all, open);
    }
    out.values = values.head(count);
    out.vectors = X.x.leftCols(count);
    return out;
}

}  // namespace

int block_modes_size(int count) { return count + std::max(4, count / 3); }

BlockModes block_modes(const Eigen::SparseMatrix<double>& K, const Eigen::SparseMatrix<double>& M, int count,
                       const Eigen::MatrixXd& known,
                       const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition, int threads,
                       const std::function<bool()>& cancelled) {
    std::mt19937 random(1);
    BlockModes out;
    if (count < 1) {
        out.converged = true;
        return out;
    }
    out = search(K, M, count, 1e-14, known, precondition, threads, cancelled, random);
    for (int again = 0; out.converged && again < 10; ++again) {
        Eigen::MatrixXd all(K.rows(), known.cols() + count);
        all << known, out.vectors;
        const double last = out.values(count - 1) * (1.0 - 1e-6);
        BlockModes other = search(K, M, 1, 1e-6, all, precondition, threads, cancelled, random);
        out.steps += other.steps;
        out.lowest = std::min(out.lowest, other.lowest);
        if (!other.converged) break;
        if (other.values(0) >= last) return out;
        other = search(K, M, 1, 1e-14, all, precondition, threads, cancelled, random);
        out.steps += other.steps;
        out.lowest = std::min(out.lowest, other.lowest);
        if (!other.converged) break;
        Eigen::Index at = 0;  // it takes its place, and the highest one drops out
        while (at < count && out.values(at) <= other.values(0)) ++at;
        if (at == count) return out;
        for (Eigen::Index i = count - 1; i > at; --i) {
            out.values(i) = out.values(i - 1);
            out.vectors.col(i) = out.vectors.col(i - 1).eval();
        }
        out.values(at) = other.values(0);
        out.vectors.col(at) = other.vectors.col(0);
    }
    out.converged = false;
    return out;
}

bool steady_shape(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& b,
                  const std::function<void(const Eigen::VectorXd&, Eigen::VectorXd&)>& precondition, int threads,
                  const std::function<bool()>& cancelled, Eigen::Ref<Eigen::VectorXd> x) {
    x.setZero();
    if (b.squaredNorm() == 0.0) return true;
    // r' P r / x' b is about the square of the relative error of x, measured by its energy. The force that is left is no measure:
    // on a thin sheet, which moves far under little force, rounding alone leaves more of it than an exact solution may.
    Eigen::VectorXd r = b, z(b.size()), p, kp(b.size());
    precondition(r, z);
    p = z;
    double rz = r.dot(z), best = std::numeric_limits<double>::infinity();
    for (int step = 0, since = 0; step < 2000 && since < 100; ++step, ++since) {
        if (cancelled()) return false;
        symmetric_multiply(K, p, kp, threads);
        const double bend = p.dot(kp);
        if (!(bend > 0.0) || !std::isfinite(bend)) return false;
        x += rz / bend * p;
        r -= rz / bend * kp;
        precondition(r, z);
        const double next = r.dot(z), off = next / x.dot(b);
        if (off < 0.25 * best) best = off, since = 0;
        if (off < 1e-24) break;
        p = z + next / rz * p;
        rz = next;
    }
    symmetric_multiply(K, x, kp, threads);
    r = b - kp;
    precondition(r, z);
    return r.dot(z) <= kSteadyError * kSteadyError * x.dot(b);
}

}  // namespace chudware::sim
