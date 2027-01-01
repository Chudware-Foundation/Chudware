#include "sim/large_movement.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "sim/fea_element.h"
#include "sim/two_level.h"

namespace chudware::sim {
namespace {

using Strain = Eigen::Matrix<double, 6, 1>;  // xx, yy, zz, xy, yz, zx with twice the shear

constexpr double kTooLittle = 0.005;  // a change of the movement below this is not looked at

struct Element {
    std::array<Eigen::Vector3d, 10> at;
    Eigen::Matrix<double, 30, 1> moved;
};

Eigen::Matrix3d as_matrix(const Strain& stress) {
    Eigen::Matrix3d m;
    m << stress(0), stress(3), stress(5), stress(3), stress(1), stress(4), stress(5), stress(4), stress(2);
    return m;
}

// The smallest a > 0 with a + c2 a^2 + c3 a^3 = 1.
std::optional<double> balance(double c2, double c3) {
    const auto rest = [&](double a) { return a * (1.0 + a * (c2 + a * c3)) - 1.0; };
    double low = 0.0;
    for (double high = 0.01; high <= 2.0; low = high, high += 0.01) {
        if (rest(high) < 0.0) continue;
        for (int i = 0; i < 40; ++i) {
            const double middle = 0.5 * (low + high);
            (rest(middle) < 0.0 ? low : high) = middle;
        }
        return high;
    }
    return std::nullopt;
}

}  // namespace

std::optional<LargeMovement> large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                            const std::vector<double>& forces, const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element,
                                            const std::vector<double>& moved, const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve,
                                            int threads) {
    const int elements = static_cast<int>(tets.size() / 10);
    const auto element = [&](int e, const std::vector<double>& u) {
        Element out;
        for (int i = 0; i < 10; ++i) {
            const std::size_t node = 3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i]);
            out.at[i] = Eigen::Map<const Eigen::Vector3d>(&points[node]);
            out.moved.segment<3>(3 * i) = Eigen::Map<const Eigen::Vector3d>(&u[node]);
        }
        return out;
    };
    // The stretch that comes with the square of the movement, eta = grad u^T grad u / 2, costs energy and pushes the part: by its own stress,
    // and by the stress of the load where the part has turned.
    struct Push {
        Eigen::Matrix<double, 30, 1> force = Eigen::Matrix<double, 30, 1>::Zero();
        double stretch = 0.0, turned = 0.0;
        bool good = true;
    };
    const auto push_of = [&](int e) {
        Push out;
        const Element part = element(e, moved);
        const Eigen::Matrix<double, 6, 6> C = stiffness_of_element(e);
        for (int g = 0; g < 4; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(10, part.at.data(), g, B, weight) || !(weight > 0.0)) {
                out.good = false;
                break;
            }
            const auto gradient = [&](int i) { return Eigen::Vector3d(B(0, 3 * i), B(1, 3 * i + 1), B(2, 3 * i + 2)); };
            Eigen::Matrix3d slope = Eigen::Matrix3d::Zero();  // of movement i along axis j
            for (int i = 0; i < 10; ++i) slope += part.moved.segment<3>(3 * i) * gradient(i).transpose();
            const Eigen::Matrix3d square = 0.5 * slope.transpose() * slope;
            Strain eta;
            eta << square(0, 0), square(1, 1), square(2, 2), 2 * square(0, 1), 2 * square(1, 2), 2 * square(0, 2);
            const Strain own = C * eta, load = C * (B * part.moved);
            out.stretch += 0.5 * weight * own.dot(eta);
            out.turned += 2.0 * weight * load.dot(eta);
            out.force.noalias() += weight * (B.transpose() * own);
            const Eigen::Matrix3d along = slope * as_matrix(load);
            for (int i = 0; i < 10; ++i) out.force.segment<3>(3 * i) += weight * (along * gradient(i));
        }
        return out;
    };
    double stretch = 0.0, turned = 0.0;
    std::vector<double> push(moved.size(), 0.0);
    std::vector<Push> block(static_cast<std::size_t>(std::min(elements, 8192)));
    for (int first = 0; first < elements; first += static_cast<int>(block.size())) {
        const int count = std::min(static_cast<int>(block.size()), elements - first);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
        for (int i = 0; i < count; ++i) block[static_cast<std::size_t>(i)] = push_of(first + i);
        for (int i = 0; i < count; ++i) {
            const Push& one = block[static_cast<std::size_t>(i)];
            if (!one.good) return std::nullopt;
            stretch += one.stretch, turned += one.turned;
            const int* nodes = &tets[10 * static_cast<std::size_t>(first + i)];
            for (int k = 0; k < 30; ++k) push[3 * static_cast<std::size_t>(nodes[k / 3]) + k % 3] += one.force(k);
        }
    }
    double work = 0.0;
    for (std::size_t d = 0; d < reduced.size(); ++d)
        if (reduced[d] >= 0) work += forces[d] * moved[d];
    if (!std::isfinite(stretch) || !std::isfinite(turned) || !(work > 0.0)) return std::nullopt;
    const double c2 = 1.5 * turned / work;
    LargeMovement out;
    // Relief only lowers the energy of the stretch.
    if (4.0 * stretch / work < kTooLittle && std::fabs(c2) < kTooLittle) return out;

    Eigen::VectorXd right = Eigen::VectorXd::Zero(n_free);
    double along = 0.0;
    for (std::size_t d = 0; d < reduced.size(); ++d)
        if (reduced[d] >= 0) right[reduced[d]] = -push[d], along += push[d] * moved[d];
    const Eigen::VectorXd relief = solve(right);
    if (relief.size() != n_free || !relief.allFinite()) return std::nullopt;
    std::vector<double> helped(moved.size(), 0.0);
    double relieved = 0.0;
    for (std::size_t d = 0; d < reduced.size(); ++d)
        if (reduced[d] >= 0) {
            helped[d] = relief[reduced[d]] + along / work * moved[d];  // v does no work with the load
            relieved += helped[d] * push[d];
        }
    const std::optional<double> a = balance(c2, 4.0 * (stretch + 0.5 * relieved) / work);
    if (!a) return std::nullopt;

    double before = 0.0, after = 0.0;
    out.more_mm.resize(moved.size());
    for (std::size_t d = 0; d < moved.size(); ++d) out.more_mm[d] = (*a - 1.0) * moved[d] + *a * *a * helped[d];
    for (std::size_t n = 0; n + 2 < moved.size(); n += 3) {
        const Eigen::Map<const Eigen::Vector3d> u(&moved[n]), v(&helped[n]);
        before = std::max(before, u.norm());
        after = std::max(after, (*a * u + *a * *a * v).norm());
    }
    out.share = after / before;
    out.held_force_n.assign(moved.size(), 0.0);
    for (int e = 0; e < elements; ++e) {
        const Element part = element(e, helped);
        bool held = false;
        for (int i = 0; i < 30; ++i) held = held || reduced[3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i / 3]) + i % 3] < 0;
        if (!held) continue;
        Eigen::Matrix<double, 30, 1> force = push_of(e).force;
        const Eigen::Matrix<double, 6, 6> C = stiffness_of_element(e);
        for (int g = 0; g < 4; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (fea_element_gauss_b(10, part.at.data(), g, B, weight)) force += weight * (B.transpose() * (C * (B * part.moved)));
        }
        for (int i = 0; i < 30; ++i) {
            const std::size_t d = 3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i / 3]) + i % 3;
            if (reduced[d] < 0) out.held_force_n[d] += *a * *a * force(i);
        }
    }
    return out;
}

Eigen::VectorXd solve_by_steps(const Eigen::SparseMatrix<double>& K, const std::function<void(const Eigen::MatrixXd&, Eigen::MatrixXd&)>& precondition,
                               const Eigen::VectorXd& right, const std::function<bool()>& cancelled, int threads) {
    Eigen::MatrixXd left = right, ahead, next, held;
    Eigen::VectorXd out = Eigen::VectorXd::Zero(right.size());
    precondition(left, next);
    ahead = next;
    // What is left, measured as energy: about the square of the error of the movement.
    double size = left.col(0).dot(next.col(0));
    const double whole = size;
    for (int step = 0; step < 300 && size > 1e-7 * whole; ++step) {
        if (cancelled()) return {};
        symmetric_multiply(K, ahead, held, threads);
        const double by = size / ahead.col(0).dot(held.col(0));
        if (!std::isfinite(by)) return {};
        out += by * ahead.col(0);
        left -= by * held;
        precondition(left, next);
        const double before = size;
        size = left.col(0).dot(next.col(0));
        ahead = next + size / before * ahead;
    }
    return size <= 1e-5 * whole ? out : Eigen::VectorXd();
}

}  // namespace chudware::sim
