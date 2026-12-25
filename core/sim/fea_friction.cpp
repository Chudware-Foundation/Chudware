// core/sim/fea_friction.cpp — see fea_friction.h.
#include "sim/fea_friction.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <Eigen/Eigenvalues>

namespace chudware::sim {
namespace {

using Eigen::Matrix3d;
using Eigen::Vector3d;
using Eigen::VectorXd;

// A weak spring on every pair ties each pass to the state before it, as in the frictionless
// descent: it steadies a part that nothing holds yet and carries nothing once the passes agree.
constexpr double kTie = 1e-6, kWeakestTie = 1e-9;
constexpr double kBalance = 1e-4;  // of the load, or of all pushes where those are larger

struct Grip {
    Vector3d force = Vector3d::Zero();
    Vector3d along = Vector3d::Zero();  // unit, the way it slides
    double stiffness = 0.0;             // sideways; across `along` only while it slides
    double slip = 0.0;
    bool slides = false;
};

// The friction law, with the limit taken from `push`.
Grip grip(const FrictionPair& p, const Vector3d& slide, double push) {
    Grip out;
    const double limit = p.mu * push;
    if (!(limit > 0.0)) return out;
    const double overlap = push / p.k;
    const double k = p.start_gap > 0.0 ? p.k * overlap / (p.start_gap + overlap) : p.k;
    const Vector3d trial = p.start_force + k * (slide - p.start_slide);
    const double size = trial.norm();
    out.slides = size > limit;
    out.stiffness = out.slides ? k * limit / size : k;
    out.force = out.slides ? Vector3d(trial * (limit / size)) : trial;
    if (out.slides) {
        out.along = trial / size;
        out.slip = (size - limit) / k;
    }
    return out;
}

struct Motion {
    VectorXd gap;                // along each pair's normal, without gap0
    std::vector<Vector3d> slide;
};

Motion pair_motion(const std::vector<FrictionPair>& pairs, const VectorXd& u) {
    Motion out{VectorXd(static_cast<Eigen::Index>(pairs.size())), std::vector<Vector3d>(pairs.size())};
    for (std::size_t p = 0; p < pairs.size(); ++p) {
        Vector3d open = Vector3d::Zero();
        for (const auto& [at, weight] : pairs[p].opening)
            if (at >= 0) open += weight * u.segment<3>(at);
        const double along = pairs[p].normal.dot(open);
        out.gap(static_cast<Eigen::Index>(p)) = along;
        out.slide[p] = open - along * pairs[p].normal;
    }
    return out;
}

void take_off(const FrictionPair& p, const Vector3d& force, VectorXd& from) {
    for (const auto& [at, weight] : p.opening)
        if (at >= 0) from.segment<3>(at) -= weight * force;
}

double sum_of_forces(const VectorXd& f) {
    double out = 0.0;
    for (Eigen::Index i = 0; i + 2 < f.size(); i += 3) out += f.segment<3>(i).norm();
    return out;
}

// Finds z = G(z) from the pairs (z, G(z)) seen so far: the mix of the last few that would have
// agreed best (Anderson 1965). Plain repetition closes only a fixed share of the difference.
class PushSearch {
public:
    VectorXd next(const VectorXd& used, const VectorXd& found) {
        const VectorXd off = found - used;
        const double miss = off.norm();
        if (!off_.empty() && miss > 2.0 * off_.back().norm()) {
            used_.clear();
            off_.clear();
            remember(used, off);
            return 0.5 * (used + found);
        }
        remember(used, off);
        const auto n = static_cast<Eigen::Index>(off_.size()) - 1;
        if (n == 0) return found;
        Eigen::MatrixXd d_off(off.size(), n), d_found(off.size(), n);
        for (Eigen::Index i = 0; i < n; ++i) {
            const auto j = static_cast<std::size_t>(i);
            d_off.col(i) = off_[j + 1] - off_[j];
            d_found.col(i) = d_off.col(i) + used_[j + 1] - used_[j];
        }
        const VectorXd mix = d_off.colPivHouseholderQr().solve(off);
        const VectorXd out = found - d_found * mix;
        return out.allFinite() ? VectorXd(out.cwiseMax(0.0)) : found;
    }

private:
    void remember(const VectorXd& used, const VectorXd& off) {
        used_.push_back(used);
        off_.push_back(off);
        if (off_.size() > 6) {
            used_.erase(used_.begin());
            off_.erase(off_.begin());
        }
    }
    std::vector<VectorXd> used_, off_;
};

}  // namespace

FrictionSolution solve_friction(FrictionProblem& problem) {
    std::vector<FrictionPair>& pairs = problem.pairs;
    const auto n_pairs = static_cast<Eigen::Index>(pairs.size());
    const auto pair = [&](Eigen::Index p) -> FrictionPair& { return pairs[static_cast<std::size_t>(p)]; };
    FrictionSolution out;
    const auto stop = [&](FrictionSolution::End end) {
        out.end = end;
        return out;
    };
    const auto pushes = [&](const Motion& m) {
        VectorXd n(n_pairs);
        for (Eigen::Index p = 0; p < n_pairs; ++p)
            n(p) = pair(p).k * std::max(0.0, -(pair(p).gap0 + m.gap(p)));
        return n;
    };
    const auto leave_out_held = [&](VectorXd& force) {
        for (int at : problem.held) force(at) = 0.0;
    };
    // What is left of the load with the pushes of this state and friction limited by `limits`.
    const auto left_over = [&](const VectorXd& elastic, const Motion& m, const VectorXd& push,
                               const VectorXd& limits) {
        VectorXd left = problem.load - elastic;
        for (Eigen::Index p = 0; p < n_pairs; ++p) {
            const Vector3d force = grip(pair(p), m.slide[static_cast<std::size_t>(p)], limits(p)).force -
                                   push(p) * pair(p).normal;
            if (!force.isZero(0.0)) take_off(pair(p), force, left);
        }
        leave_out_held(left);
        return left;
    };

    const Eigen::Index n_free = problem.load.size();
    VectorXd& u = out.u;
    u = problem.start;
    std::vector<Matrix3d> blocks(pairs.size());
    // First guess: every pair that touches sticks. The pushes that go with the start state would not
    // do: a load that presses harder may need more friction than they allow, and with too little
    // the parts fly off.
    const bool moves_on = u.size() == n_free;
    if (!moves_on) {
        VectorXd rhs = problem.load;
        for (Eigen::Index p = 0; p < n_pairs; ++p) {
            const bool on = problem.touching[static_cast<std::size_t>(p)] != 0;
            blocks[static_cast<std::size_t>(p)] = Matrix3d::Identity() * pair(p).k * (on ? 1.0 : kTie);
            if (on) take_off(pair(p), pair(p).k * pair(p).gap0 * pair(p).normal, rhs);
        }
        leave_out_held(rhs);
        ++out.passes;
        if (problem.next_pass && !problem.next_pass(out.passes)) return stop(FrictionSolution::End::Cancelled);
        if (!problem.solve(blocks, rhs, u)) return stop(FrictionSolution::End::SolverFailed);
    }
    Motion m = pair_motion(pairs, u);
    VectorXd push = pushes(m), limits = push, elastic = problem.elastic_force(u);
    if (moves_on)
        for (Eigen::Index p = 0; p < n_pairs; ++p)
            if (push(p) > 0.0 && pair(p).mu > 0.0) limits(p) = (problem.load_size + push.sum()) / pair(p).mu;
    PushSearch search;
    double tie = kTie;
    out.travel = std::numeric_limits<double>::infinity();
    bool settled = false;
    for (int pass = 0;; ++pass) {
        out.unbalanced = sum_of_forces(left_over(elastic, m, push, push));
        out.allowed = kBalance * std::max(problem.load_size, push.sum());
        settled = out.unbalanced <= out.allowed && out.travel <= problem.travel_tolerance;
        if (settled || pass >= problem.max_passes) break;
        VectorXd left = left_over(elastic, m, push, limits);
        if (sum_of_forces(left) <= std::max(0.1 * out.unbalanced, 0.1 * out.allowed)) {
            limits = search.next(limits, push);
            left = left_over(elastic, m, push, limits);
        }
        ++out.passes;
        if (problem.next_pass && !problem.next_pass(out.passes)) return stop(FrictionSolution::End::Cancelled);
        for (Eigen::Index p = 0; p < n_pairs; ++p) {
            const FrictionPair& at = pair(p);
            const Matrix3d across = at.normal * at.normal.transpose();
            Matrix3d& block = blocks[static_cast<std::size_t>(p)];
            block = Matrix3d::Identity() * (tie * at.k);
            if (push(p) > 0.0) block += at.k * across;
            const Grip g = grip(at, m.slide[static_cast<std::size_t>(p)], limits(p));
            if (g.stiffness > 0.0)
                block += g.stiffness * (Matrix3d::Identity() - across - g.along * g.along.transpose());
        }
        VectorXd move;
        if (!problem.solve(blocks, left, move)) return stop(FrictionSolution::End::SolverFailed);
        const Motion way = pair_motion(pairs, move);
        const VectorXd pull = problem.elastic_force(move);
        // Along the move the energy falls, then rises; go to where it turns.
        const double slope = move.dot(elastic - problem.load), curve = move.dot(pull);
        const auto rises = [&](double s) {
            double value = slope + s * curve;
            for (Eigen::Index p = 0; p < n_pairs; ++p) {
                const auto i = static_cast<std::size_t>(p);
                const double overlap = std::min(0.0, pair(p).gap0 + m.gap(p) + s * way.gap(p));
                value += pair(p).k * overlap * way.gap(p) +
                         grip(pair(p), m.slide[i] + s * way.slide[i], limits(p)).force.dot(way.slide[i]) +
                         s * tie * pair(p).k * (way.gap(p) * way.gap(p) + way.slide[i].squaredNorm());
            }
            return value > 0.0;
        };
        double low = 0.0, high = 1.0;
        if (!rises(1.0 - 1e-9)) low = 1.0;
        for (int i = 0; i < 50 && low < 1.0; ++i) (rises(0.5 * (low + high)) ? high : low) = 0.5 * (low + high);
        u += low * move;
        elastic += low * pull;
        m = pair_motion(pairs, u);
        push = pushes(m);
        double moved = 0.0;
        for (Eigen::Index p = 0; p < n_pairs; ++p)
            moved = std::max(moved, low * std::hypot(way.gap(p), way.slide[static_cast<std::size_t>(p)].norm()));
        // Only the weak springs held the last two passes back: loosen them, so that a part
        // that slides away does so in a few passes.
        tie = low == 1.0 && moved > 0.5 * out.travel ? std::max(0.1 * tie, kWeakestTie) : kTie;
        out.travel = moved;
        // Nothing holds it, unless the pushes grew on the way and would give more friction than was used.
        if (!(u.lpNorm<Eigen::Infinity>() <= problem.model_size)) {
            double given = 0.0, used = 0.0;
            for (Eigen::Index p = 0; p < n_pairs; ++p) {
                given += pair(p).mu * push(p);
                used += pair(p).mu * limits(p);
            }
            return stop(given <= 1.01 * used ? FrictionSolution::End::SlidAway : FrictionSolution::End::NotSettled);
        }
    }
    if (!settled) return stop(FrictionSolution::End::NotSettled);
    for (Eigen::Index p = 0; p < n_pairs; ++p) {
        FrictionPair& at = pair(p);
        const Vector3d& slide = m.slide[static_cast<std::size_t>(p)];
        const Grip g = grip(at, slide, push(p));
        at.push = push(p);
        at.slides = g.slides;
        at.slip += g.slip;
        at.start_gap = at.gap0 + m.gap(p);
        at.start_slide = slide;
        at.start_force = g.force;
    }
    return stop(FrictionSolution::End::Settled);
}

double sliding_share(const std::vector<SlidePoint>& points) {
    using Matrix6d = Eigen::Matrix<double, 6, 6>;
    using Vector6d = Eigen::Matrix<double, 6, 1>;
    double total = 0.0, size = 0.0;
    Vector3d middle = Vector3d::Zero();
    for (const SlidePoint& p : points) {
        total += p.push;
        middle += p.push * p.at;
    }
    if (!(total > 0.0)) return 0.0;
    middle /= total;
    for (const SlidePoint& p : points) size += p.push / total * (p.at - middle).norm();
    size = std::max(size, 1e-9);
    // A motion is a shift and a turn about the middle, the turn counted as travel at `size`.
    std::vector<Eigen::Matrix<double, 3, 6>> sideways;
    Matrix6d apart = Matrix6d::Zero(), along = Matrix6d::Zero();
    Vector6d work = Vector6d::Zero();
    double limits = 0.0;
    for (const SlidePoint& p : points) {
        const Vector3d r = (p.at - middle) / size;
        Eigen::Matrix<double, 3, 6> motion;
        motion << 1, 0, 0, 0, r.z(), -r.y(), 0, 1, 0, -r.z(), 0, r.x(), 0, 0, 1, r.y(), -r.x(), 0;
        const Eigen::Matrix<double, 1, 6> off = p.normal.transpose() * motion;
        sideways.push_back(motion - p.normal * off);
        apart += p.push * off.transpose() * off;
        along += p.push * sideways.back().transpose() * sideways.back();
        work += sideways.back().transpose() * p.force;
        limits += p.limit;
    }
    if (!(limits > 0.0)) return 0.0;
    // The motions that run along the faces, to within about 6 degrees on average.
    const Eigen::GeneralizedSelfAdjointEigenSolver<Matrix6d> modes(
        apart, apart + along + 1e-9 * total * Matrix6d::Identity());
    if (modes.info() != Eigen::Success) return 1.0;
    Eigen::Index n = 0;
    while (n < 6 && modes.eigenvalues()(n) < 0.01) ++n;
    if (n == 0) return -1.0;
    const Eigen::MatrixXd allowed = modes.eigenvectors().leftCols(n);
    const VectorXd a = allowed.transpose() * work;
    if (!(a.norm() > 1e-12 * limits * allowed.norm())) return 0.0;
    // Largest a.x / sum(limit |sideways motion|): with a.x held at 1, the smallest sum, found by
    // solving weighted squares again and again. Every round is a real motion, so it never overstates.
    VectorXd weight = VectorXd::Ones(static_cast<Eigen::Index>(points.size()));
    double share = 0.0;
    for (int round = 0; round < 500; ++round) {
        Eigen::MatrixXd squares = Eigen::MatrixXd::Zero(n, n);
        for (std::size_t i = 0; i < points.size(); ++i) {
            const Eigen::MatrixXd s = sideways[i] * allowed;
            squares += points[i].limit * weight(static_cast<Eigen::Index>(i)) * s.transpose() * s;
        }
        squares.diagonal().array() += 1e-12 * squares.trace();
        VectorXd x = squares.ldlt().solve(a);
        x /= a.dot(x);
        double most = 0.0, largest = 0.0;
        VectorXd travel(weight.size());
        for (std::size_t i = 0; i < points.size(); ++i) {
            const double t = (sideways[i] * (allowed * x)).norm();
            travel(static_cast<Eigen::Index>(i)) = t;
            most += points[i].limit * t;
            largest = std::max(largest, t);
        }
        if (!(most > 0.0)) break;
        const double last = share;
        share = std::max(share, 1.0 / most);
        weight = travel.cwiseMax(1e-6 * largest).cwiseInverse();
        if (round > 0 && share - last <= 1e-7 * share) break;
    }
    return std::min(share, 1.0);
}

}  // namespace chudware::sim
