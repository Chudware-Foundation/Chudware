#include "sim/large_movement.h"

#include <Eigen/Geometry>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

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

// The smallest a > 0 with (1 + c1) a + c2 a^2 + c3 a^3 = 1.
std::optional<double> balance(double c1, double c2, double c3) {
    const auto rest = [&](double a) { return a * (1.0 + c1 + a * (c2 + a * c3)) - 1.0; };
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

double sum_of_forces(const std::vector<double>& forces) {
    double sum = 0.0;
    for (std::size_t d = 0; d + 2 < forces.size(); d += 3) sum += Eigen::Map<const Eigen::Vector3d>(&forces[d]).norm();
    return sum;
}

double load_besides_heat(const std::vector<double>& points, const std::vector<int>& tets, std::vector<double> forces, const std::vector<double>& held_heat) {
    if (!held_heat.empty()) {
        std::vector<double> heat(forces.size(), 0.0);
        if (!fea_add_held_heat(points, tets, 10, held_heat, heat)) return 0.0;
        for (std::size_t d = 0; d < forces.size(); ++d) forces[d] -= heat[d];
    }
    return sum_of_forces(forces);
}

std::optional<LargeMovement> large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                            const std::vector<double>& all_forces, const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element,
                                            const std::vector<double>& all_moved, const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve,
                                            int threads, const std::vector<double>& held_heat) {
    // Heat comes first. It moves the part by `warm` and leaves a stress, and the load then finds a part that this stress makes stiffer or softer.
    const bool heated = !held_heat.empty();
    std::vector<double> forces = all_forces, moved = all_moved, warm;
    if (heated) {
        std::vector<double> heat(all_moved.size(), 0.0);
        if (!fea_add_held_heat(points, tets, 10, held_heat, heat)) return std::nullopt;
        for (std::size_t d = 0; d < heat.size(); ++d) forces[d] -= heat[d];
        Eigen::VectorXd right = Eigen::VectorXd::Zero(n_free);
        for (std::size_t d = 0; d < reduced.size(); ++d)
            if (reduced[d] >= 0) right[reduced[d]] = forces[d];
        if (!(right.norm() > 0.0)) return std::nullopt;
        const Eigen::VectorXd by_load = solve(right);
        if (by_load.size() != n_free || !by_load.allFinite()) return std::nullopt;
        warm.assign(moved.size(), 0.0);
        for (std::size_t d = 0; d < reduced.size(); ++d)
            if (reduced[d] >= 0) moved[d] = by_load[reduced[d]], warm[d] = all_moved[d] - moved[d];
    }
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
        double stretch = 0.0, turned = 0.0, by_heat = 0.0, warm_stretch = 0.0;
        bool good = true;
    };
    const auto push_of = [&](int e) {
        Push out;
        const Element part = element(e, moved), before = element(e, heated ? warm : moved);
        const Eigen::Matrix<double, 6, 6> C = stiffness_of_element(e);
        for (int g = 0; g < 4; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(10, part.at.data(), g, B, weight) || !(weight > 0.0)) {
                out.good = false;
                break;
            }
            const auto gradient = [&](int i) { return Eigen::Vector3d(B(0, 3 * i), B(1, 3 * i + 1), B(2, 3 * i + 2)); };
            const auto slope_of = [&](const Element& moving) {  // of movement i along axis j
                Eigen::Matrix3d slope = Eigen::Matrix3d::Zero();
                for (int i = 0; i < 10; ++i) slope += moving.moved.segment<3>(3 * i) * gradient(i).transpose();
                return slope;
            };
            const auto stretch_of = [](const Eigen::Matrix3d& slope) {
                const Eigen::Matrix3d square = 0.5 * slope.transpose() * slope;
                Strain eta;
                eta << square(0, 0), square(1, 1), square(2, 2), 2 * square(0, 1), 2 * square(1, 2), 2 * square(0, 2);
                return eta;
            };
            const Eigen::Matrix3d slope = slope_of(part);
            const Strain eta = stretch_of(slope);
            const Strain own = C * eta, load = C * (B * part.moved);
            out.stretch += 0.5 * weight * own.dot(eta);
            out.turned += 2.0 * weight * load.dot(eta);
            if (heated) {
                Strain locked = C * (B * before.moved);
                locked.head<3>().array() -= fea_held_heat_at(&held_heat[4 * static_cast<std::size_t>(e)], 10, g);
                const Strain bent = stretch_of(slope_of(before));
                out.by_heat += 2.0 * weight * locked.dot(eta);
                out.warm_stretch += 0.5 * weight * bent.dot(C * bent);
            }
            out.force.noalias() += weight * (B.transpose() * own);
            const Eigen::Matrix3d along = slope * as_matrix(load);
            for (int i = 0; i < 10; ++i) out.force.segment<3>(3 * i) += weight * (along * gradient(i));
        }
        return out;
    };
    double stretch = 0.0, turned = 0.0, by_heat = 0.0, warm_stretch = 0.0;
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
            stretch += one.stretch, turned += one.turned, by_heat += one.by_heat, warm_stretch += one.warm_stretch;
            const int* nodes = &tets[10 * static_cast<std::size_t>(first + i)];
            for (int k = 0; k < 30; ++k) push[3 * static_cast<std::size_t>(nodes[k / 3]) + k % 3] += one.force(k);
        }
    }
    double work = 0.0;
    for (std::size_t d = 0; d < reduced.size(); ++d)
        if (reduced[d] >= 0) work += forces[d] * moved[d];
    if (!std::isfinite(stretch) || !std::isfinite(turned) || !std::isfinite(by_heat) || !(work > 0.0)) return std::nullopt;
    if (4.0 * warm_stretch / work > 0.02) return std::nullopt;
    const double c1 = by_heat / work, c2 = 1.5 * turned / work;
    LargeMovement out;
    // Relief only lowers the energy of the stretch.
    if (4.0 * stretch / work < kTooLittle && std::fabs(c2) < kTooLittle && std::fabs(c1) < kTooLittle) return out;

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
    const std::optional<double> a = balance(c1, c2, 4.0 * (stretch + 0.5 * relieved) / work);
    if (!a) return std::nullopt;

    double before = 0.0, after = 0.0;
    out.more_mm.resize(moved.size());
    for (std::size_t d = 0; d < moved.size(); ++d) out.more_mm[d] = (*a - 1.0) * moved[d] + *a * *a * helped[d];
    for (std::size_t n = 0; n + 2 < moved.size(); n += 3) {
        const Eigen::Map<const Eigen::Vector3d> all(&all_moved[n]), more(&out.more_mm[n]);
        before = std::max(before, all.norm());
        after = std::max(after, (all + more).norm());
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

std::optional<LargeMovement> solved_large_movement(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& reduced, int n_free,
                                                   const std::function<Eigen::Matrix<double, 6, 6>(int)>& stiffness_of_element, const Eigen::VectorXd& linear,
                                                   const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& rest, bool elements,
                                                   const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve,
                                                   const std::function<bool(const Eigen::VectorXd&)>& renew, const std::vector<double>& held_heat, double load_n, int threads,
                                                   const Eigen::VectorXd& start, double least) {
    const int count_all = static_cast<int>(tets.size() / 10);
    using Forces = Eigen::Matrix<double, 30, 1>;
    const auto row_of = [&](int e, int i) { return reduced[3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i / 3]) + i % 3]; };
    // What an element pushes back at a movement u, over what the linear theory says for u - less. NaN for a broken one.
    const auto push_of = [&](int e, const Eigen::VectorXd& u, const Eigen::VectorXd* less) -> Forces {
        std::array<Eigen::Vector3d, 10> at;
        Forces moved, off = Forces::Zero(), out = Forces::Zero();
        for (int i = 0; i < 10; ++i) at[static_cast<std::size_t>(i)] = Eigen::Map<const Eigen::Vector3d>(&points[3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i])]);
        for (int i = 0; i < 30; ++i) {
            const int row = row_of(e, i);
            moved(i) = row < 0 ? 0.0 : u(row);
            if (less) off(i) = row < 0 ? 0.0 : u(row) - (*less)(row);
        }
        const Eigen::Matrix<double, 6, 6> C = stiffness_of_element(e);
        for (int g = 0; g < 4; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(10, at.data(), g, B, weight) || !(weight > 0.0)) return Forces::Constant(std::numeric_limits<double>::quiet_NaN());
            const auto gradient = [&](int i) { return Eigen::Vector3d(B(0, 3 * i), B(1, 3 * i + 1), B(2, 3 * i + 2)); };
            Eigen::Matrix3d slope = Eigen::Matrix3d::Zero();
            for (int i = 0; i < 10; ++i) slope += moved.segment<3>(3 * i) * gradient(i).transpose();
            const Eigen::Matrix3d square = 0.5 * slope.transpose() * slope;
            Strain eta;
            eta << square(0, 0), square(1, 1), square(2, 2), 2 * square(0, 1), 2 * square(1, 2), 2 * square(0, 2);
            out.noalias() += weight * (B.transpose() * (C * (less ? Strain(eta + B * off) : eta)));
            Strain stress = C * (B * moved + eta);
            if (!held_heat.empty()) stress.head<3>().array() -= fea_held_heat_at(&held_heat[4 * static_cast<std::size_t>(e)], 10, g);
            const Eigen::Matrix3d along = slope * as_matrix(stress);
            for (int i = 0; i < 10; ++i) out.segment<3>(3 * i) += weight * (along * gradient(i));
        }
        return out;
    };
    std::vector<Forces> block(static_cast<std::size_t>(std::min(count_all, 8192)));
    const auto left_at = [&](const Eigen::VectorXd& u) {
        Eigen::VectorXd out = rest(u);
        for (int first = 0; first < count_all; first += static_cast<int>(block.size())) {
            const int count = std::min(static_cast<int>(block.size()), count_all - first);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
            for (int i = 0; i < count; ++i) block[static_cast<std::size_t>(i)] = push_of(first + i, u, elements ? &linear : nullptr);
            for (int i = 0; i < count; ++i)
                for (int k = 0; k < 30; ++k)
                    if (const int row = row_of(first + i, k); row >= 0) out(row) += block[static_cast<std::size_t>(i)](k);
        }
        return out;
    };
    // Steps of the linear model, corrected by what the last ones showed (L-BFGS).
    constexpr int kMostSteps = 150, kMostAlone = 50, kKept = 8, kMostRenewed = 20;
    constexpr double kSettled = 1e-3;   // of the largest movement
    constexpr double kBalanced = 2e-3;  // of the load
    std::vector<std::pair<Eigen::VectorXd, Eigen::VectorXd>> seen;  // a step and how it changed what is left
    Eigen::VectorXd u = start, left = left_at(u);
    const double size = linear.lpNorm<Eigen::Infinity>();
    bool settled = false;
    int calm = 0, renewed = 0;
    for (int round = 0; round < (renew ? kMostSteps : kMostAlone) && left.allFinite(); ++round) {
        Eigen::VectorXd q = left;
        std::vector<double> share(seen.size());
        for (std::size_t i = seen.size(); i-- > 0;) {
            share[i] = seen[i].first.dot(q) / seen[i].first.dot(seen[i].second);
            q -= share[i] * seen[i].second;
        }
        Eigen::VectorXd step = solve(q);
        if (step.size() != n_free || !step.allFinite()) return std::nullopt;
        for (std::size_t i = 0; i < seen.size(); ++i) step += (share[i] - seen[i].second.dot(step) / seen[i].first.dot(seen[i].second)) * seen[i].first;
        step = -step;
        const double slope = left.dot(step);
        if (!(slope < 0.0)) {
            if (seen.empty()) break;
            seen.clear();
            continue;
        }
        // The force along the step has to go down to less than a third.
        double low = 0.0, high = std::numeric_limits<double>::infinity(), at_low = slope, at_high = 0.0, part = 1.0;
        Eigen::VectorXd next, left_next;
        for (int i = 0; i < 12; ++i) {
            next = u + part * step;
            left_next = left_at(next);
            const double now = left_next.allFinite() ? left_next.dot(step) : std::numeric_limits<double>::infinity();
            if (std::abs(now) <= 0.3 * -slope) break;
            (now > 0.0 ? high : low) = part;
            (now > 0.0 ? at_high : at_low) = now;
            part = !std::isfinite(high) ? 2.0 * part
                   : std::isfinite(at_high) ? low + std::clamp(-at_low / (at_high - at_low), 0.1, 0.9) * (high - low) : 0.5 * (low + high);
        }
        if (!left_next.allFinite()) return std::nullopt;
        Eigen::VectorXd by = next - u, change = left_next - left;
        const double went = by.lpNorm<Eigen::Infinity>();
        if (by.dot(change) > 0.0) {
            if (seen.size() == static_cast<std::size_t>(kKept)) seen.erase(seen.begin());
            seen.emplace_back(std::move(by), std::move(change));
        }
        u = std::move(next), left = std::move(left_next);
        if (round == 0 && least > 0.0 && part <= 1.0 && went < least * size) return std::nullopt;
        calm = went < kSettled * size ? calm + 1 : 0;
        if (calm < 2) continue;
        settled = left.norm() < kBalanced * load_n;
        if (settled) break;
        if (!renew) continue;
        // A part that lifted off still holds on in the steps of `solve`, which makes them too short.
        if (++renewed > kMostRenewed) break;
        if (renew(u)) seen.clear(), calm = 0;
    }
    if (!settled) return std::nullopt;

    LargeMovement out;
    out.more_mm.assign(reduced.size(), 0.0);
    double before = 0.0, after = 0.0, pull = 0.0;
    for (std::size_t n = 0; n + 2 < reduced.size(); n += 3) {
        Eigen::Vector3d was = Eigen::Vector3d::Zero(), is = was;
        for (std::size_t k = 0; k < 3; ++k)
            if (const int row = reduced[n + k]; row >= 0) was(static_cast<int>(k)) = linear(row), is(static_cast<int>(k)) = u(row), out.more_mm[n + k] = u(row) - linear(row);
        before = std::max(before, was.norm()), after = std::max(after, is.norm());
    }
    out.share = after / before, out.solved = true;
    out.held_force_n.assign(reduced.size(), 0.0);
    for (int e = 0; e < count_all; ++e) {
        bool held = false;
        for (int i = 0; i < 30; ++i) held = held || row_of(e, i) < 0;
        if (!held) continue;
        const Forces force = push_of(e, u, &linear);
        for (int i = 0; i < 30; ++i)
            if (row_of(e, i) < 0) out.held_force_n[3 * static_cast<std::size_t>(tets[10 * static_cast<std::size_t>(e) + i / 3]) + i % 3] += force(i);
    }
    // How hard the supports pull against each other: that force at both ends of the distance between them. A clamp alone only changes how it
    // holds the moment of the part, and pulls on nothing.
    Eigen::AlignedBox3d held;
    for (std::size_t d = 0; d < reduced.size(); ++d)
        if (reduced[d] < 0) held.extend(Eigen::Map<const Eigen::Vector3d>(&points[d - d % 3]));
    for (std::size_t n = 0; n + 2 < reduced.size() && !held.isEmpty(); n += 3)
        pull += Eigen::Map<const Eigen::Vector3d>(&out.held_force_n[n]).dot(Eigen::Map<const Eigen::Vector3d>(&points[n]) - held.center());
    out.pulls = std::abs(pull) > 0.1 * load_n * held.diagonal().norm();
    return out;
}

bool stiffness_when_moved(const std::array<Eigen::Vector3d, 10>& at, const Eigen::Matrix<double, 6, 6>& C, const Eigen::Matrix<double, 30, 1>& moved,
                          const double* held_heat, Eigen::Matrix<double, 30, 30>& more) {
    more.setZero();
    for (int g = 0; g < 4; ++g) {
        Eigen::Matrix<double, 6, 30> B, turned;
        double weight = 0.0;
        if (!fea_element_gauss_b(10, at.data(), g, B, weight) || !(weight > 0.0)) return false;
        Eigen::Matrix<double, 3, 10> gradient;
        for (int i = 0; i < 10; ++i) gradient.col(i) << B(0, 3 * i), B(1, 3 * i + 1), B(2, 3 * i + 2);
        Eigen::Matrix3d slope = Eigen::Matrix3d::Zero();  // of movement i along axis j
        for (int i = 0; i < 10; ++i) slope += moved.segment<3>(3 * i) * gradient.col(i).transpose();
        const Eigen::Matrix3d square = 0.5 * slope.transpose() * slope;
        Strain stretch = B * moved;
        stretch += (Strain() << square(0, 0), square(1, 1), square(2, 2), 2 * square(0, 1), 2 * square(1, 2), 2 * square(0, 2)).finished();
        Strain stress = C * stretch;
        if (held_heat) stress.head<3>().array() -= fea_held_heat_at(held_heat, 10, g);
        for (int i = 0; i < 10; ++i)
            for (int k = 0; k < 3; ++k) {
                const Eigen::Vector3d by = gradient.col(i), s = slope.row(k).transpose();
                turned.col(3 * i + k) << s(0) * by(0), s(1) * by(1), s(2) * by(2), s(0) * by(1) + s(1) * by(0), s(1) * by(2) + s(2) * by(1), s(0) * by(2) + s(2) * by(0);
            }
        const Eigen::Matrix<double, 6, 30> half = C * (B + 0.5 * turned);
        const Eigen::Matrix<double, 30, 30> cross = turned.transpose() * half;
        more += weight * (cross + cross.transpose());
        const Eigen::Matrix<double, 10, 10> same = weight * (gradient.transpose() * as_matrix(stress) * gradient);
        for (int a = 0; a < 10; ++a)
            for (int b = 0; b < 10; ++b) more.block<3, 3>(3 * a, 3 * b).diagonal().array() += same(a, b);
    }
    return more.allFinite();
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
