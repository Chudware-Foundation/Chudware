#include "sim/first_buckling.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include <Eigen/Eigenvalues>

#include "sim/two_level.h"

namespace chudware::sim {
namespace {

constexpr double kSettled = 1e-4;  // the relative change of the factor in the last step
constexpr int kLeast = 8;          // steps before a factor can count as settled
constexpr int kLook = 12;          // steps after which one above kFar is given up
constexpr double kNoMatter = 30.0;  // above this factor no verdict changes, and after kLook steps a hundredth in the last one is settled enough

// Whether to stop after `step`, with the highest 1 / factor before and after it.
bool done(int step, double before, double now) {
    if (step >= kLook && (now < 1.0 / PressedPart::kFar || (now < 1.0 / kNoMatter && now - before <= 0.01 * now))) return true;
    return step >= kLeast && now > 0.0 && now - before <= kSettled * now;
}

double factor_of(double highest) {
    return highest >= 1.0 / PressedPart::kFar ? 1.0 / highest : std::numeric_limits<double>::infinity();
}

}  // namespace

PressedPart::PressedPart(const std::vector<double>& points, const std::vector<int>& tets, std::vector<int> reduced, int n_free, const SteadyLoad& load,
                         const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element, const std::vector<double>& displacement,
                         int threads)
    : points_(points), tets_(tets), load_(load), reduced_(std::move(reduced)), n_(n_free), threads_(std::max(1, threads)), by_stress_(tets.size() / 10) {
    const int elements = static_cast<int>(by_stress_.size());
    std::vector<char> good(by_stress_.size(), 0);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads_) if (threads_ > 1)
#endif
    for (int e = 0; e < elements; ++e) {
        const int* nodes = &tets_[10 * static_cast<std::size_t>(e)];
        std::array<Eigen::Vector3d, 10> at;
        Eigen::Matrix<double, 30, 1> moved;
        for (int i = 0; i < 10; ++i) {
            at[i] = Eigen::Map<const Eigen::Vector3d>(&points_[3 * static_cast<std::size_t>(nodes[i])]);
            moved.segment<3>(3 * i) = Eigen::Map<const Eigen::Vector3d>(&displacement[3 * static_cast<std::size_t>(nodes[i])]);
        }
        Eigen::Matrix<double, 10, 10> G;
        const double* heat = load_.held_heat_mpa.empty() ? nullptr : &load_.held_heat_mpa[4 * static_cast<std::size_t>(e)];
        good[e] = stress_stiffness(10, at.data(), stiffness_of_element(e), moved, heat, G);
        for (int i = 0, k = 0; i < 10; ++i)
            for (int j = 0; j <= i; ++j, ++k) by_stress_[e][k] = static_cast<float>(G(i, j));
    }
    finite_ = std::all_of(good.begin(), good.end(), [](char ok) { return ok != 0; });
    for (const FeaPressureFacet& facet : load_.pressure) turning_.push_back(pressure_stiffness(facet, points_));
}

void PressedPart::press(const Eigen::MatrixXd& X, Eigen::MatrixXd& Y, bool turns) const {
    Y = Eigen::MatrixXd::Zero(n_, X.cols());
    const int columns = static_cast<int>(X.cols());
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static, 1) num_threads(threads_) if (threads_ > 1 && columns > 1)
#endif
    for (int c = 0; c < columns; ++c) {
        const auto x = X.col(c);
        auto y = Y.col(c);
        for (std::size_t e = 0; e < by_stress_.size(); ++e) {
            const int* nodes = &tets_[10 * e];
            double moved[10][3], force[10][3] = {};
            for (int i = 0; i < 10; ++i)
                for (int axis = 0; axis < 3; ++axis) {
                    const int row = reduced_[3 * static_cast<std::size_t>(nodes[i]) + axis];
                    moved[i][axis] = row < 0 ? 0.0 : x[row];
                }
            for (int i = 0, k = 0; i < 10; ++i)
                for (int j = 0; j <= i; ++j, ++k)
                    for (int axis = 0; axis < 3; ++axis) {
                        const double g = by_stress_[e][k];
                        force[i][axis] += g * moved[j][axis];
                        if (i != j) force[j][axis] += g * moved[i][axis];
                    }
            for (int i = 0; i < 10; ++i)
                for (int axis = 0; axis < 3; ++axis)
                    if (const int row = reduced_[3 * static_cast<std::size_t>(nodes[i]) + axis]; row >= 0) y[row] -= force[i][axis];
        }
        const auto add = [&](int a, int i, int b, int j, double value) {
            const int row = reduced_[3 * static_cast<std::size_t>(a) + i], column = reduced_[3 * static_cast<std::size_t>(b) + j];
            if (row >= 0 && column >= 0) y[row] -= value * x[column];
        };
        for (const LeverArm& arm : load_.arms) arm.add_stiffness(points_, add);
        for (std::size_t f = 0; turns && f < turning_.size(); ++f)
            for (int a = 0; a < 18; ++a)
                for (int b = 0; b < 18; ++b) add(load_.pressure[f].nodes[a / 3], a % 3, load_.pressure[f].nodes[b / 3], b % 3, turning_[f](a, b));
    }
}

// Forces without any pattern, the same in each run.
Eigen::MatrixXd PressedPart::scattered(int count) const {
    Eigen::MatrixXd forces = Eigen::MatrixXd::Zero(n_, count);
    std::uint32_t state = 12345;
    for (int c = 0; c < count; ++c)
        for (int row : reduced_) {
            state = state * 1664525u + 1013904223u;
            if (row >= 0) forces(row, c) = static_cast<double>(state >> 8) / (1u << 23) - 1.0;
        }
    return forces;
}

std::optional<double> PressedPart::lower_of(const std::function<std::optional<double>(bool)>& search) const {
    if (!finite_) return std::nullopt;
    std::optional<double> found = search(false);
    if (!found || turning_.empty()) return found;
    const std::optional<double> turned = search(true);
    return turned ? std::min(*found, *turned) : turned;
}

// Lanczos, with a shape measured by its strain energy. Each shape is kept with the forces K x that hold it, so K itself is not needed.
std::optional<double> PressedPart::buckles_at(const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve,
                                              const std::function<bool()>& cancelled) const {
    return lower_of([&](bool turns) -> std::optional<double> {
        constexpr int kMost = 40;
        std::vector<Eigen::VectorXd> shapes, held;
        Eigen::MatrixXd small = Eigen::MatrixXd::Zero(kMost, kMost), forces = scattered(1);
        Eigen::VectorXd shape = solve(forces);
        double highest = 0.0;
        for (int step = 0; step < kMost; ++step) {
            if (cancelled() || shape.size() != n_ || !shape.allFinite()) return std::nullopt;
            const double energy = shape.dot(forces.col(0));
            if (!(energy > 0.0)) break;
            shapes.push_back(shape / std::sqrt(energy)), held.push_back(forces / std::sqrt(energy));
            press(shapes.back(), forces, turns);
            for (int i = 0; i <= step; ++i) small(i, step) = small(step, i) = forces.col(0).dot(shapes[static_cast<std::size_t>(i)]);
            const double before = highest;
            highest = Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd>(small.topLeftCorner(step + 1, step + 1), Eigen::EigenvaluesOnly).eigenvalues()[step];
            if (done(step, before, highest)) break;
            shape = solve(forces);
            if (shape.size() != n_) return std::nullopt;
            for (int pass = 0; pass < 2; ++pass)
                for (std::size_t i = 0; i < shapes.size(); ++i) {
                    const double part = shape.dot(held[i]);
                    shape -= part * shapes[i], forces.col(0) -= part * held[i];
                }
        }
        return factor_of(highest);
    });
}

// A few shapes are improved together (LOBPCG): each step takes the best ones in the span of the present ones, of their preconditioned residuals and
// of the last change.
std::optional<double> PressedPart::buckles_at(const Eigen::SparseMatrix<double>& K,
                                              const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                                              const std::function<bool()>& cancelled) const {
    return lower_of([&](bool turns) -> std::optional<double> {
        constexpr int kMost = 80, kShapes = 4;
        // The span, the forces that hold it and those that the load adds: the present shapes, the new directions, the last change.
        Eigen::MatrixXd span, held, added;
        precondition(scattered(kShapes), span);
        symmetric_multiply(K, span, held, threads_);
        press(span, added, turns);
        double highest = 0.0;
        for (int step = 0; step < kMost; ++step) {
            if (cancelled() || !span.allFinite()) return std::nullopt;
            Eigen::MatrixXd energy = span.transpose() * held;
            const Eigen::VectorXd size = energy.diagonal().cwiseMax(0.0).cwiseSqrt();
            const Eigen::VectorXd scale = size.unaryExpr([](double s) { return s > 0.0 ? 1.0 / s : 0.0; });
            energy = (scale.asDiagonal() * (0.5 * (energy + energy.transpose())) * scale.asDiagonal()).eval();
            const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> parts(energy);
            const int kept = static_cast<int>((parts.eigenvalues().array() > 1e-10).count());  // the others repeat what these span
            if (kept < kShapes) return std::nullopt;
            const Eigen::MatrixXd basis =
                scale.asDiagonal() * parts.eigenvectors().rightCols(kept) * parts.eigenvalues().tail(kept).cwiseSqrt().cwiseInverse().asDiagonal();
            const Eigen::MatrixXd small = basis.transpose() * (span.transpose() * added) * basis;
            const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> best(0.5 * (small + small.transpose()));
            const Eigen::VectorXd values = best.eigenvalues().tail(kShapes);
            const Eigen::MatrixXd mix = basis * best.eigenvectors().rightCols(kShapes);
            const double before = highest;
            highest = values[kShapes - 1];
            if (done(step, before, highest)) break;

            const Eigen::Index rest = span.cols() - kShapes;
            const auto combine = [&](const Eigen::MatrixXd& from) {
                Eigen::MatrixXd to(n_, 2 * kShapes + (rest > 0 ? kShapes : 0));
                if (rest > 0) to.rightCols(kShapes).noalias() = from.rightCols(rest) * mix.bottomRows(rest);
                to.leftCols(kShapes).noalias() = from.leftCols(kShapes) * mix.topRows(kShapes);
                if (rest > 0) to.leftCols(kShapes) += to.rightCols(kShapes);
                return to;
            };
            span = combine(span), held = combine(held), added = combine(added);
            Eigen::MatrixXd ahead, more;
            precondition(added.leftCols(kShapes) - held.leftCols(kShapes) * values.asDiagonal(), ahead);
            span.middleCols(kShapes, kShapes) = ahead;
            symmetric_multiply(K, ahead, more, threads_);
            held.middleCols(kShapes, kShapes) = more;
            press(ahead, more, turns);
            added.middleCols(kShapes, kShapes) = more;
        }
        return factor_of(highest);
    });
}

}  // namespace chudware::sim
