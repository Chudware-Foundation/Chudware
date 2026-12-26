#include "sim/fea_vibration.h"

#include <algorithm>
#include <cmath>
#include <complex>

#include <Eigen/Eigenvalues>

#include "sim/fea_element.h"
#include "sim/fixed_face_stress.h"

namespace chudware::sim {
namespace {

using Six = Eigen::Matrix<double, 6, 1>;
using Coefficients = Eigen::VectorXcd;  // of u_s and of every mode, for one g

constexpr double kPi = 3.14159265358979323846;
constexpr double kGravity = 9806.65;  // mm/s^2

// The product whose square is the von Mises stress squared.
double mises(const Six& a, const Six& b) {
    return a(0) * b(0) + a(1) * b(1) + a(2) * b(2) -
           0.5 * (a(0) * b(1) + a(1) * b(0) + a(1) * b(2) + a(2) * b(1) + a(0) * b(2) + a(2) * b(0)) +
           3.0 * (a(3) * b(3) + a(4) * b(4) + a(5) * b(5));
}

// Highest value of |re cos t - im sin t|^2 over a cycle, from the three products of re and im.
double cycle_peak(double rr, double ii, double ri) { return 0.5 * (rr + ii) + std::hypot(0.5 * (rr - ii), ri); }

class Response {
public:
    Response(const ShakenPart& part, const BaseMotion& motion) : part_(part), motion_(motion) {
        nodes_ = part.points.size() / 3;
        const std::size_t modes = part.freqs_hz.size();
        if (part.tets.empty() || part.tets.size() % 10 != 0 || part.steady_shape.size() != 3 * nodes_ ||
            part.mode_shapes.size() != modes * 3 * nodes_ || part.participation.size() != 3 * modes) {
            error = "stress under shaking needs quadratic elements and a complete modal solve";
            return;
        }
        for (std::size_t m = 0; m <= modes; ++m) {
            stress_.push_back(fea_nodal_stress(part.points, part.tets, part.E_mpa, part.nu, part.materials, shape(m)));
            if (stress_.back().empty()) {
                error = "stress under shaking: the mesh has a folded element";
                return;
            }
        }
        for (std::size_t m = 0; m < modes; ++m)
            gamma_.push_back(Eigen::Vector3d::Map(&part.participation[3 * m]).dot(motion.direction));
        std::vector<std::uint8_t> beside(nodes_, 0);
        for (int node : part.fixed_nodes) beside[static_cast<std::size_t>(node)] = 1;
        for (int ring = 0; ring < 2; ++ring) {
            const std::vector<std::uint8_t> before = beside;
            for (std::size_t e = 0; e < part.tets.size(); e += 10)
                if (std::any_of(&part.tets[e], &part.tets[e] + 10, [&](int n) { return before[static_cast<std::size_t>(n)]; }))
                    for (int j = 0; j < 10; ++j) beside[static_cast<std::size_t>(part.tets[e + static_cast<std::size_t>(j)])] = 1;
        }
        for (std::uint8_t& b : beside) b = !b;
        if (std::none_of(beside.begin(), beside.end(), [](std::uint8_t c) { return c; })) beside.assign(nodes_, 1);
        counted_ = std::move(beside);
    }

    std::size_t nodes() const { return nodes_; }
    const std::vector<std::uint8_t>& counted() const { return counted_; }
    std::size_t terms() const { return stress_.size(); }
    const Six& stress(std::size_t term, std::size_t node) const { return stress_[term][node]; }
    Eigen::Vector3d move(std::size_t term, std::size_t node) const { return Eigen::Vector3d::Map(shape(term) + 3 * node); }

    Coefficients at(double hz) const {
        Coefficients c(static_cast<Eigen::Index>(terms()));
        c(0) = 1.0;
        for (std::size_t m = 0; m < gamma_.size(); ++m) {
            const double omega = 2.0 * kPi * part_.freqs_hz[m], r = hz / part_.freqs_hz[m];
            const std::complex<double> gain = 1.0 / std::complex<double>(1.0 - r * r, 2.0 * motion_.damping * r);
            c(static_cast<Eigen::Index>(m) + 1) = -gamma_[m] * kGravity / (omega * omega) * (gain - 1.0);
        }
        return c;
    }

    // One moment of the whole part, a sum of the terms: the stress at the held faces and how much the elements
    // differ. Several moments that do not depend on each other add up as squares, to be closed by finish().
    void add_moment(const Eigen::VectorXd& weights, ShakenStress& out) {
        std::vector<double> u(3 * nodes_, 0.0), scatter;
        for (std::size_t t = 0; t < terms(); ++t)
            for (std::size_t i = 0; i < u.size(); ++i) u[i] += weights(static_cast<Eigen::Index>(t)) * shape(t)[i];
        const std::vector<Six> stress =
            fea_nodal_stress(part_.points, part_.tets, part_.E_mpa, part_.nu, part_.materials, u.data(), &scatter);
        if (out.movement.empty()) out.movement = u;  // the strongest comes first
        out.scatter.resize(nodes_, 0.0);
        for (std::size_t i = 0; i < nodes_; ++i) out.scatter[i] += scatter[i] * scatter[i];
        const auto read = [&](const std::vector<double>* strength) {
            std::array<std::vector<double>, 6> s;
            for (std::size_t k = 0; k < 6; ++k) {
                s[k].resize(nodes_);
                for (std::size_t i = 0; i < nodes_; ++i)
                    s[k][i] = stress[i](static_cast<Eigen::Index>(k)) / (strength ? (*strength)[i] : 1.0);
            }
            return fixed_face_stress(part_.points, part_.tets, part_.fixed_nodes,
                                     {&s[0], &s[1], &s[2], &s[3], &s[4], &s[5]}, [](int) { return 0.0; });
        };
        const FixedFaceStress at_face = read(nullptr);
        if (at_face.von_mises_mpa > strongest_) {
            strongest_ = at_face.von_mises_mpa;
            out.held_node = at_face.node;
            out.held_read = at_face.read;
            out.held_error_gain = at_face.error_gain;
            out.held_too_coarse = at_face.too_coarse;
        }
        out.held_mpa += at_face.von_mises_mpa * at_face.von_mises_mpa;  // not all at one node: on the safe side
        out.held_used.resize(part_.strengths.size(), 0.0);
        for (std::size_t s = 0; s < part_.strengths.size(); ++s) {
            const double used = read(&part_.strengths[s]).von_mises_mpa;
            out.held_used[s] += used * used;
        }
    }

    void finish(ShakenStress& out) const {
        out.counted = counted_;
        out.held_mpa = std::sqrt(out.held_mpa);
        for (double& used : out.held_used) used = std::sqrt(used);
        for (double& s : out.scatter) s = std::sqrt(s);
        double most = 0.0, anywhere = 0.0;
        for (std::size_t i = 0; i < nodes_; ++i) {
            anywhere = std::max(anywhere, out.von_mises[i]);
            if (counted_[i] && (out.peak_node < 0 || out.von_mises[i] > most)) most = out.von_mises[i], out.peak_node = static_cast<int>(i);
        }
        // A line can overshoot where something else sits beside the face.
        if (out.held_mpa > anywhere) {
            for (double& used : out.held_used) used *= anywhere / out.held_mpa;
            out.held_mpa = anywhere;
        }
        out.peak_mpa = std::max(most, out.held_mpa);
        if (out.held_mpa > most) out.peak_node = out.held_node;
        if (!std::isfinite(out.peak_mpa) || !std::isfinite(out.disp_mm)) out.error = "stress under shaking is not finite";
    }

    std::string error;

private:
    const double* shape(std::size_t term) const {
        return term == 0 ? part_.steady_shape.data() : part_.mode_shapes.data() + (term - 1) * 3 * nodes_;
    }

    const ShakenPart& part_;
    const BaseMotion& motion_;
    std::size_t nodes_ = 0;
    std::vector<std::vector<Six>> stress_;
    std::vector<double> gamma_;
    std::vector<std::uint8_t> counted_;
    double strongest_ = 0.0;
};

double density(const std::vector<std::array<double, 2>>& psd, double hz) {
    const auto above = std::upper_bound(psd.begin(), psd.end(), hz, [](double f, const auto& p) { return f < p[0]; });
    if (above == psd.begin()) return psd.front()[1];
    if (above == psd.end()) return psd.back()[1];
    const auto below = above - 1;
    const double share = std::log(hz / (*below)[0]) / std::log((*above)[0] / (*below)[0]);
    return (*below)[1] * std::pow((*above)[1] / (*below)[1], share);
}

bool stopped(const SimCancelToken& cancel) { return cancel && cancel->load(std::memory_order_relaxed); }

}  // namespace

ShakenStress shaken_by_sine(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel) {
    ShakenStress out;
    Response response(part, motion);
    if (!response.error.empty() || motion.sweep_hz.empty()) {
        out.error = response.error.empty() ? "no frequency was given" : response.error;
        return out;
    }
    std::vector<double> sweep = motion.sweep_hz;
    const auto [low, high] = std::minmax_element(motion.sweep_hz.begin(), motion.sweep_hz.end());
    if (*high > *low)
        for (const double f : part.freqs_hz)
            if (f > *low && f < *high) sweep.push_back(f);
    std::sort(sweep.begin(), sweep.end());

    // Six components of stress and three of movement, real and imaginary part.
    const auto look = [&](double hz, auto&& each) {
        const Coefficients c = response.at(hz) * motion.accel_g;
        for (std::size_t i = 0; i < response.nodes(); ++i) {
            Six re = Six::Zero(), im = Six::Zero();
            Eigen::Vector3d u = Eigen::Vector3d::Zero(), v = Eigen::Vector3d::Zero();
            for (std::size_t t = 0; t < response.terms(); ++t) {
                const std::complex<double> w = c(static_cast<Eigen::Index>(t));
                re += w.real() * response.stress(t, i);
                im += w.imag() * response.stress(t, i);
                u += w.real() * response.move(t, i);
                v += w.imag() * response.move(t, i);
            }
            each(i, re, im, cycle_peak(u.squaredNorm(), v.squaredNorm(), u.dot(v)));
        }
    };
    double most = -1.0, farthest = -1.0;
    for (const double hz : sweep) {
        if (stopped(cancel)) return out.error = "cancelled", out;
        look(hz, [&](std::size_t i, const Six& re, const Six& im, double moved) {
            if (moved > farthest) farthest = moved, out.disp_at_hz = hz;
            if (!response.counted()[i]) return;
            const double here = cycle_peak(mises(re, re), mises(im, im), mises(re, im));
            if (here > most) most = here, out.at_hz = hz;
        });
    }
    out.disp_mm = std::sqrt(std::max(farthest, 0.0));
    out.von_mises.resize(response.nodes());
    double phase = 0.0;
    most = -1.0;
    look(out.at_hz, [&](std::size_t i, const Six& re, const Six& im, double) {
        const double rr = mises(re, re), ii = mises(im, im), ri = mises(re, im), here = cycle_peak(rr, ii, ri);
        out.von_mises[i] = std::sqrt(std::max(here, 0.0));
        if (response.counted()[i] && here > most) most = here, phase = 0.5 * std::atan2(-2.0 * ri, rr - ii);
    });
    // At the held face, the moment in the cycle at which the highest stress outside comes.
    const Coefficients c = response.at(out.at_hz) * motion.accel_g;
    response.add_moment(c.real() * std::cos(phase) - c.imag() * std::sin(phase), out);
    response.finish(out);
    return out;
}

ShakenStress shaken_at_random(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel) {
    ShakenStress out;
    Response response(part, motion);
    if (!response.error.empty() || motion.psd.size() < 2) {
        out.error = response.error.empty() ? "random shaking needs at least two points of its spectrum" : response.error;
        return out;
    }
    // Mean products of the terms over the spectrum. A resonance is about twice the damping wide.
    const double low = motion.psd.front()[0], high = motion.psd.back()[0];
    std::vector<double> grid;
    for (const auto& p : motion.psd) grid.push_back(p[0]);
    for (int i = 1; i < 400; ++i) grid.push_back(low * std::pow(high / low, i / 400.0));
    for (const double f : part.freqs_hz)
        for (int i = -80; i <= 80; ++i) grid.push_back(f * (1.0 + motion.damping * std::sinh(0.1 * i)));
    grid.erase(std::remove_if(grid.begin(), grid.end(), [&](double f) { return !(f >= low && f <= high); }), grid.end());
    std::sort(grid.begin(), grid.end());
    const Eigen::Index terms = static_cast<Eigen::Index>(response.terms());
    Eigen::MatrixXd product = Eigen::MatrixXd::Zero(terms, terms), before;
    for (std::size_t i = 0; i < grid.size(); ++i) {
        const Coefficients c = response.at(grid[i]);
        const Eigen::MatrixXd here = density(motion.psd, grid[i]) * (c * c.adjoint()).real();
        if (i > 0) product += 0.5 * (grid[i] - grid[i - 1]) * (here + before);
        before = here;
    }
    // Independent stress states whose squares add up to the mean square.
    const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> states(product);
    std::vector<double> stress(response.nodes(), 0.0), moved(response.nodes(), 0.0);
    for (Eigen::Index s = terms - 1; s >= 0; --s) {
        if (stopped(cancel)) return out.error = "cancelled", out;
        const double share = states.eigenvalues()(s);
        if (!(share > 0.0)) break;
        const Eigen::VectorXd weights = std::sqrt(share) * states.eigenvectors().col(s);
        double most = 0.0;
        for (std::size_t i = 0; i < response.nodes(); ++i) {
            Six sum = Six::Zero();
            Eigen::Vector3d u = Eigen::Vector3d::Zero();
            for (std::size_t t = 0; t < response.terms(); ++t) {
                sum += weights(static_cast<Eigen::Index>(t)) * response.stress(t, i);
                u += weights(static_cast<Eigen::Index>(t)) * response.move(t, i);
            }
            const double here = mises(sum, sum);
            most = std::max(most, here);
            stress[i] += here;
            moved[i] += u.squaredNorm();
        }
        if (most < 1e-6 * *std::max_element(stress.begin(), stress.end())) continue;
        response.add_moment(weights, out);
    }
    for (double& s : stress) s = std::sqrt(s);
    out.von_mises = std::move(stress);
    out.disp_mm = std::sqrt(*std::max_element(moved.begin(), moved.end()));
    response.finish(out);
    return out;
}

}  // namespace chudware::sim
