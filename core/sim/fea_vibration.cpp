#include "sim/fea_vibration.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <numeric>
#include <set>

#include <Eigen/Eigenvalues>

#include "sim/fea_element.h"
#include "sim/fixed_face_stress.h"
#include "sim/stress_field.h"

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
double cycle_phase(double rr, double ii, double ri) { return 0.5 * std::atan2(-2.0 * ri, rr - ii); }

// The same of |still + re cos t - im sin t|^2, and the t at which it comes. It has at most two maxima in a cycle, so
// sixteen looks find both, and Newton's method the exact place.
double cycle_peak(const Six& still, const Six& re, const Six& im, double& phase) {
    const double ss = mises(still, still), rr = mises(re, re), ii = mises(im, im), ri = mises(re, im), sr = mises(still, re), si = mises(still, im);
    const auto value = [&](double t) {
        const double c = std::cos(t), s = std::sin(t);
        return ss + rr * c * c + ii * s * s + 2.0 * (sr * c - si * s - ri * c * s);
    };
    constexpr int kLooks = 16;
    std::array<double, kLooks> seen{};
    for (int k = 0; k < kLooks; ++k) seen[static_cast<std::size_t>(k)] = value(2.0 * kPi * k / kLooks);
    double most = -1.0;
    for (int k = 0; k < kLooks; ++k) {
        const double here = seen[static_cast<std::size_t>(k)];
        if (here < seen[static_cast<std::size_t>((k + 1) % kLooks)] || here < seen[static_cast<std::size_t>((k + kLooks - 1) % kLooks)]) continue;
        double t = 2.0 * kPi * k / kLooks;
        if (here > most) most = here, phase = t;
        for (int step = 0; step < 8; ++step) {
            const double c = std::cos(t), s = std::sin(t);
            const double slope = 2.0 * ((ii - rr) * s * c - sr * s - si * c - ri * (c * c - s * s));
            const double bend = 2.0 * ((ii - rr) * (c * c - s * s) - sr * c + si * s + 4.0 * ri * c * s);
            if (!(bend < 0.0)) break;
            t += std::clamp(-slope / bend, -kPi / kLooks, kPi / kLooks);
        }
        if (const double refined = value(t); refined > most) most = refined, phase = t;
    }
    return most;
}

double root(double square) { return std::sqrt(std::max(square, 0.0)); }

// What one cycle takes of the life, 1 for all of it. `slope` as strength_slope gives it.
double worn_by(double used, double slope) {
    if (!(used > 0.0)) return 0.0;
    return slope > 0.0 ? 1e-6 * std::pow(used, slope) : 1.0;
}

// What steady tension leaves of an endurance limit. Next to nothing where the tension alone breaks the part.
double left_by(double steady_share) { return std::max(1.0 - steady_share, 1e-6); }

class Response {
public:
    Response(const ShakenPart& part, const BaseMotion& motion) : part_(part), motion_(motion) {
        nodes_ = part.points.size() / 3;
        poisson_.assign(nodes_, part.nu);
        for (std::size_t e = 0; e < part.materials.elem_material.size() && 10 * e + 9 < part.tets.size(); ++e)
            for (std::size_t j = 0; j < 10; ++j)
                poisson_[static_cast<std::size_t>(part.tets[10 * e + j])] = part.materials.materials[part.materials.elem_material[e]].nu;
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
        still_.assign(nodes_, Six::Zero());
        if (part.load_shape) {
            still_ = fea_nodal_stress(part.points, part.tets, part.E_mpa, part.nu, under(1.0), part.load_shape->data());
            if (part.load_shape->size() != 3 * nodes_ || still_.empty()) {
                error = "stress under shaking: the stress of the steady load could not be read";
                return;
            }
            if (part.load_squeeze && !(*part.load_squeeze)[0].empty()) {
                eased_.assign(nodes_, Six::Zero());
                for (std::size_t i = 0; i < nodes_; ++i) {
                    Six without = still_[i];
                    for (std::size_t k = 0; k < 6; ++k) without(static_cast<Eigen::Index>(k)) += (*part.load_squeeze)[k][i];
                    if (!(mises(without, without) < mises(still_[i], still_[i]))) continue;
                    eased_[i] = without - still_[i];
                    still_[i] = without;
                }
            }
        }
        for (std::size_t m = 0; m < modes; ++m) {
            gamma_.push_back(Eigen::Vector3d::Map(&part.participation[3 * m]).dot(motion.direction));
            damping_.push_back(motion.damping_at(part.freqs_hz[m]));
        }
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
        for (std::size_t i = 0; i < part.unjudged.size(); ++i)
            if (part.unjudged[i]) beside[i] = 0;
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
            if (!(part_.freqs_hz[m] > 0.0)) {  // the part as a whole, which nothing holds
                c(static_cast<Eigen::Index>(m) + 1) = gamma_[m] * kGravity / std::pow(2.0 * kPi * hz, 2);
                continue;
            }
            const double omega = 2.0 * kPi * part_.freqs_hz[m], r = hz / part_.freqs_hz[m];
            const std::complex<double> gain = 1.0 / std::complex<double>(1.0 - r * r, 2.0 * damping_[m] * r);
            c(static_cast<Eigen::Index>(m) + 1) = -gamma_[m] * kGravity / (omega * omega) * (gain - 1.0);
        }
        return c;
    }

    // How much of mode `m` is in the movement under one g that does not change, and how much of the support's motion it is.
    double share_of(std::size_t m) const { return -gamma_[m] * kGravity / std::pow(2.0 * kPi * part_.freqs_hz[m], 2); }
    double gamma(std::size_t m) const { return gamma_[m]; }

    const Six& still(std::size_t node) const { return still_[node]; }
    bool loaded() const { return part_.load_shape != nullptr; }

    // What is left of every strength at every node beside the steady stress there. A yield strength is left whole:
    // the steady stress counts in the stress held against it.
    std::vector<std::vector<double>> strengths() const {
        std::vector<std::vector<double>> left;
        for (const Strength& of : part_.strengths) {
            left.push_back(of.limit);
            if (loaded() && !of.ultimate.empty())
                for (std::size_t i = 0; i < nodes_; ++i) left.back()[i] *= left_by(tension_of(still_[i], root(mises(still_[i], still_[i]))) / of.ultimate[i]);
        }
        return left;
    }

    struct Moment {
        std::vector<double> u;
        std::vector<Six> stress;
        std::vector<double> scatter;
        std::vector<double> held;  // n*3, N: the force of the supports, empty where it is not known
        bool heated = false;
    };
    // The materials, with the heat of `load` times the steady load.
    FeaMaterials under(double load) const {
        FeaMaterials heated = part_.materials;
        if (part_.load_heat && load != 0.0) {
            heated.held_heat_mpa = *part_.load_heat;
            for (double& held : heated.held_heat_mpa) held *= load;
        }
        return heated;
    }
    // A sum of the terms, and the steady load `load` times.
    Moment moment(const Eigen::VectorXd& weights, double load) const {
        Moment m;
        m.u.assign(3 * nodes_, 0.0);
        for (std::size_t t = 0; t < terms(); ++t)
            for (std::size_t i = 0; i < m.u.size(); ++i) m.u[i] += weights(static_cast<Eigen::Index>(t)) * shape(t)[i];
        if (loaded() && load != 0.0)
            for (std::size_t i = 0; i < m.u.size(); ++i) m.u[i] += load * (*part_.load_shape)[i];
        m.stress = fea_nodal_stress(part_.points, part_.tets, part_.E_mpa, part_.nu, under(load), m.u.data(), &m.scatter);
        for (std::size_t i = 0; i < eased_.size(); ++i) {
            const double before = root(mises(m.stress[i], m.stress[i]));
            m.stress[i] += load * eased_[i];
            if (before > 0.0) m.scatter[i] *= std::min(1.0, root(mises(m.stress[i], m.stress[i])) / before);  // of the squeeze, too
        }
        const bool under_load = loaded() && load != 0.0;
        m.heated = under_load && part_.load_heat;
        if (!part_.held_dofs || !part_.held_force || part_.held_force->cols() != static_cast<Eigen::Index>(terms()) ||
            part_.held_steady.size() != part_.held_force->rows() || (under_load && !part_.held_load))
            return m;
        Eigen::VectorXd force = weights(0) * part_.held_steady;
        if (terms() > 1) force += part_.held_force->rightCols(weights.size() - 1) * weights.tail(weights.size() - 1);
        if (under_load) force += load * *part_.held_load;
        m.held.assign(3 * nodes_, 0.0);
        for (std::size_t i = 0; i < part_.held_dofs->size(); ++i)
            if (const auto dof = static_cast<std::size_t>((*part_.held_dofs)[i]); dof < m.held.size()) m.held[dof] += force(static_cast<Eigen::Index>(i));
        return m;
    }
    // The steady load alone.
    Moment steady() const { return moment(Eigen::VectorXd::Zero(static_cast<Eigen::Index>(terms())), 1.0); }
    // What that leaves of an endurance limit at the held faces. The largest pull there counts wherever the part swings
    // most, so this is never too much. The two are read apart: beside the clamp the pull can seem to break the part.
    double left_at_face(const Moment& steady, std::size_t s) const {
        return left_by(at_face(steady, &part_.strengths[s].ultimate).tension_mpa);
    }
    // Its stress at the held faces, each value as a share of `strength` if there is one.
    FixedFaceStress at_face(const Moment& m, const std::vector<double>* strength = nullptr) const {
        std::array<std::vector<double>, 6> s;
        for (std::size_t k = 0; k < 6; ++k) {
            s[k].resize(nodes_);
            for (std::size_t i = 0; i < nodes_; ++i)
                s[k][i] = m.stress[i](static_cast<Eigen::Index>(k)) / (strength ? (*strength)[i] : 1.0);
        }
        std::vector<double> held = m.held;
        for (std::size_t i = 0; strength && i < held.size(); ++i) held[i] /= (*strength)[i / 3];
        FixedFaceStress face = fixed_face_stress(part_.points, part_.tets, part_.fixed_nodes,
                                                 {&s[0], &s[1], &s[2], &s[3], &s[4], &s[5]}, [](int) { return 0.0; }, held,
                                                 m.heated ? std::function<double(int)>() : [&](int node) { return poisson_[static_cast<std::size_t>(node)]; });
        face.tension_mpa = std::max(face.tension_mpa, face.forces_tension_mpa);
        if (face.forces_mpa > face.von_mises_mpa) {
            face.von_mises_mpa = face.forces_mpa;
            face.node = face.forces_node;
            face.from.clear();
            face.curve = 1.0;
            face.astray = false;
        } else {
            face.forces_error_percent = -1.0;
        }
        return face;
    }
    static void read_from(const FixedFaceStress& face, ShakenStress& out) {
        out.held_node = face.node;
        out.held_read = face.read;
        out.held_from = face.from;
        out.held_curve = face.curve;
        out.held_too_coarse = face.too_coarse;
        out.held_astray = face.astray;
        out.held_forces_error = face.forces_error_percent;
    }

    // `swing`: what swings at each node, and `held_swing`, `held_steady` at the held faces. `left`: what the steady load
    // leaves of each strength there, where out.held_used does not count that yet.
    void finish(ShakenStress& out, const std::vector<double>& swing, double held_swing, double held_steady,
                const std::vector<double>& left = {}) const {
        out.counted = counted_;
        double most = 0.0;
        std::vector<double> judged = out.von_mises;
        for (std::size_t i = 0; i < part_.unjudged.size(); ++i)
            if (part_.unjudged[i]) judged[i] = 0.0;
        const std::size_t top = static_cast<std::size_t>(std::max_element(judged.begin(), judged.end()) - judged.begin());
        const double anywhere = judged[top];
        for (std::size_t i = 0; i < nodes_; ++i) {
            if (counted_[i] && (out.peak_node < 0 || out.von_mises[i] > most)) most = out.von_mises[i], out.peak_node = static_cast<int>(i);
        }
        // The highest stress of the whole part lies in the rows beside the clamp but not on it: a hole or a notch, which
        // counts as in a static study.
        const int beside = stressed_beside_clamp(part_.tets, judged, part_.fixed_nodes, out.counted, out.at_face());
        const bool feature = beside >= 0 && !(out.von_mises[static_cast<std::size_t>(beside)] < anywhere);
        const bool at_clamp = !counted_[top] && !feature;
        const double curve = out.held_curve;
        const auto believe = [&](double read, double highest) {  // the forces need no limit
            return out.held_forces_error >= 0.0 ? read : believed_at_face(read, highest, at_clamp, out.held_too_coarse, curve);
        };
        if (out.held_mpa > 0.0) {
            const double believed = believe(out.held_mpa, anywhere);
            out.held_curve = std::max(1.0, believed / out.held_mpa);
            held_swing *= believed / out.held_mpa;
            held_steady *= believed / out.held_mpa;
            out.held_mpa = believed;
        }
        const std::vector<std::vector<double>> strengths = left.empty() ? std::vector<std::vector<double>>{} : this->strengths();
        for (std::size_t s = 0; s < out.used.size(); ++s) {
            double highest = 0.0;  // of what swings alone: the nodes at a clamp read the steady pull there too low
            for (std::size_t i = 0; i < nodes_; ++i)
                highest = std::max(highest, out.used[s][i] * (left.empty() ? 1.0 : strengths[s][i] / part_.strengths[s].limit[i]));
            out.held_used[s] = believe(out.held_used[s], highest) / (left.empty() ? 1.0 : left[s]);
        }
        if (feature && counts_beside_clamp(anywhere, out.held_astray ? anywhere : out.held_mpa, most)) {
            out.counted[static_cast<std::size_t>(beside)] = 1;
            most = anywhere;
            out.peak_node = beside;
        }
        out.peak_mpa = std::max(most, out.held_mpa);
        const bool held = out.held_mpa > most;
        if (held) out.peak_node = out.held_node;
        const std::size_t peak = static_cast<std::size_t>(out.peak_node);
        out.swing_mpa = held ? held_swing : swing[peak];
        out.steady_mpa = held ? held_steady : root(mises(still_[peak], still_[peak]));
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
    std::vector<double> poisson_;  // at each node
    std::vector<std::vector<Six>> stress_;
    std::vector<Six> still_;
    std::vector<Six> eased_;  // what is left out of it, n or empty
    std::vector<double> gamma_, damping_;
    std::vector<std::uint8_t> counted_;
};

// The level at `hz`, straight between the points on log-log paper.
double level_at(const std::vector<std::array<double, 2>>& points, double hz) {
    const auto above = std::upper_bound(points.begin(), points.end(), hz, [](double f, const auto& p) { return f < p[0]; });
    if (above == points.begin()) return points.front()[1];
    const auto below = above - 1;
    if (!((*below)[0] < hz)) {
        double most = 0.0;
        for (auto p = above; p != points.begin() && !((*(p - 1))[0] < hz); --p) most = std::max(most, (*(p - 1))[1]);
        return most;
    }
    if (above == points.end()) return points.back()[1];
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
    // The resonances first: most of what comes after them is lower and quickly passed over.
    std::vector<double> sweep;
    const auto [low, high] = std::minmax_element(motion.sweep_hz.begin(), motion.sweep_hz.end());
    for (const double f : part.freqs_hz)
        if (f > *low && f < *high) sweep.push_back(f);
    sweep.insert(sweep.end(), motion.sweep_hz.begin(), motion.sweep_hz.end());
    if (!motion.levels.empty()) {
        for (const auto& p : motion.levels)
            if (p[0] > *low && p[0] < *high) sweep.push_back(p[0]);
        const double from = motion.levels.front()[0], to = motion.levels.back()[0];
        sweep.erase(std::remove_if(sweep.begin(), sweep.end(), [&](double f) { return f < from || f > to; }), sweep.end());
        if (sweep.empty()) return out.error = "the sine has no level at the frequencies that were asked for", out;
    }
    const auto level = [&](double hz) { return motion.levels.empty() ? motion.accel_g : level_at(motion.levels, hz); };

    if (motion.sweep_oct_min > 0.0) {
        // Fine enough to add up its cycles. A resonance is about twice the damping wide.
        const auto [from, to] = std::minmax_element(sweep.begin(), sweep.end());
        const double first = *from, last = *to;
        if (!(last > first)) return out.error = "a sine that sweeps needs a band of frequencies", out;
        for (int i = 1; i < 200; ++i) sweep.push_back(first * std::pow(last / first, i / 200.0));
        for (const double f : part.freqs_hz)
            for (int i = -40; i <= 40; ++i)
                if (const double hz = f * (1.0 + motion.damping_at(f) * std::sinh(0.1 * i)); hz > first && hz < last) sweep.push_back(hz);
        std::vector<std::size_t> rising(sweep.size());
        std::iota(rising.begin(), rising.end(), std::size_t{0});
        std::sort(rising.begin(), rising.end(), [&](std::size_t a, std::size_t b) { return sweep[a] < sweep[b]; });
        // At r octaves a minute the frequency grows by r ln 2 / 60 of itself in a second, so df takes 60 / (r ln 2) df cycles.
        const double per_hz = 60.0 / (motion.sweep_oct_min * std::log(2.0));
        out.waves_cycles.assign(sweep.size(), 0.0);
        for (std::size_t i = 1; i < rising.size(); ++i) {
            const double half = 0.5 * per_hz * (sweep[rising[i]] - sweep[rising[i - 1]]);
            out.waves_cycles[rising[i]] += half, out.waves_cycles[rising[i - 1]] += half;
        }
    }

    // Six components of stress and three of movement, real and imaginary part.
    const auto look = [&](double hz, auto&& each) {
        const Coefficients c = response.at(hz) * level(hz);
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
    const std::size_t nodes = response.nodes();
    const std::vector<std::vector<double>> strengths = response.strengths();
    const auto swings = [&](std::size_t s) { return !part.strengths[s].ultimate.empty(); };  // else the whole stress counts
    std::vector<double> rest(nodes), highest(nodes, 0.0);
    for (std::size_t i = 0; i < nodes; ++i) rest[i] = root(mises(response.still(i), response.still(i)));
    out.used.assign(strengths.size(), std::vector<double>(nodes, 0.0));
    out.held_used.assign(strengths.size(), 0.0);

    // The whole stress and what swings of it can be highest at different frequencies.
    double most = -1.0, farthest = -1.0, most_tiring = -1.0, tiring_hz = 0.0;
    out.waves.resize(static_cast<Eigen::Index>(response.terms()), static_cast<Eigen::Index>(sweep.size()));
    for (std::size_t w = 0; w < sweep.size(); ++w) out.waves.col(static_cast<Eigen::Index>(w)) = response.at(sweep[w]) * level(sweep[w]);
    out.waves_hz = sweep;
    // What one second at a frequency, and one sweep, take of the life of each node.
    std::vector<double> slope, second, worn;
    const auto tires = std::find_if(part.strengths.begin(), part.strengths.end(), [](const Strength& s) { return !s.ultimate.empty(); });
    const std::size_t tiring = static_cast<std::size_t>(tires - part.strengths.begin());
    if (tires != part.strengths.end()) {
        for (std::size_t i = 0; i < nodes; ++i) slope.push_back(strength_slope(tires->limit[i], tires->ultimate[i]));
        second.assign(nodes, 0.0);
        if (!out.waves_cycles.empty()) worn.assign(nodes, 0.0);
    }
    for (std::size_t w = 0; w < sweep.size(); ++w) {
        const double hz = sweep[w];
        if (stopped(cancel)) return out.error = "cancelled", out;
        look(hz, [&](std::size_t i, const Six& re, const Six& im, double moved) {
            if (moved > farthest) farthest = moved, out.disp_at_hz = hz;
            const double swing = root(cycle_peak(mises(re, re), mises(im, im), mises(re, im)));
            for (std::size_t s = 0; s < strengths.size(); ++s) {
                if (!swings(s)) continue;
                const double used = swing / strengths[s][i];
                out.used[s][i] = std::max(out.used[s][i], used);
                if (response.counted()[i] && used > most_tiring) most_tiring = used, tiring_hz = hz;
                if (s != tiring) continue;
                const double takes = worn_by(used, slope[i]);
                second[i] = std::max(second[i], hz * takes);
                if (!worn.empty()) worn[i] += out.waves_cycles[w] * takes;
            }
            double whole = rest[i] + swing, phase = 0.0;  // never less than the highest in the cycle
            if (response.loaded() && whole > highest[i]) whole = root(cycle_peak(response.still(i), re, im, phase));
            highest[i] = std::max(highest[i], whole);
            if (response.counted()[i] && whole > most) most = whole, out.at_hz = hz;
        });
    }
    out.disp_mm = root(farthest);
    for (std::size_t s = 0; s < strengths.size(); ++s)
        for (std::size_t i = 0; i < nodes && !swings(s); ++i) out.used[s][i] = highest[i] / strengths[s][i];

    std::vector<double> swing(nodes);
    out.von_mises.resize(nodes);
    double phase = 0.0;
    most = -1.0;
    look(out.at_hz, [&](std::size_t i, const Six& re, const Six& im, double) {
        const double rr = mises(re, re), ii = mises(im, im), ri = mises(re, im);
        double when = cycle_phase(rr, ii, ri);
        swing[i] = root(cycle_peak(rr, ii, ri));
        out.von_mises[i] = response.loaded() ? root(cycle_peak(response.still(i), re, im, when)) : swing[i];
        if (response.counted()[i] && out.von_mises[i] > most) most = out.von_mises[i], phase = when;
    });
    // At the held face, the moment in the cycle at which the highest stress outside comes. With a steady load also the
    // opposite one: another side of the part may then be stressed most.
    const auto weights = [&](double hz, double when) -> Eigen::VectorXd {
        const Coefficients c = response.at(hz) * level(hz);
        return c.real() * std::cos(when) - c.imag() * std::sin(when);
    };
    double held_swing = 0.0, held_steady = 0.0;
    for (int half = 0; half < (response.loaded() ? 2 : 1); ++half) {
        Response::Moment whole = response.moment(weights(out.at_hz, phase + half * kPi), 1.0);
        const FixedFaceStress face = response.at_face(whole);
        if (half == 0 || face.von_mises_mpa > out.held_mpa) out.held_mpa = face.von_mises_mpa, Response::read_from(face, out);
        if (half == 0) out.scatter = std::move(whole.scatter), out.movement = std::move(whole.u);
        for (std::size_t s = 0; s < strengths.size() && out.held_mpa > 0.0; ++s)
            if (!swings(s)) out.held_used[s] = std::max(out.held_used[s], response.at_face(whole, &strengths[s]).von_mises_mpa);
    }
    held_swing = out.held_mpa;
    if (response.loaded()) {
        Response::Moment alone = response.moment(weights(out.at_hz, phase), 0.0);
        held_swing = response.at_face(alone).von_mises_mpa;
        held_steady = response.at_face(response.steady()).von_mises_mpa;
        out.movement = std::move(alone.u);
    }
    std::vector<double> left(strengths.size(), 1.0);
    if (most_tiring >= 0.0) {
        double when = 0.0;
        most_tiring = -1.0;
        look(tiring_hz, [&](std::size_t i, const Six& re, const Six& im, double) {
            if (!response.counted()[i]) return;
            const double rr = mises(re, re), ii = mises(im, im), ri = mises(re, im), here = root(cycle_peak(rr, ii, ri));
            for (std::size_t s = 0; s < strengths.size(); ++s)
                if (swings(s) && here / strengths[s][i] > most_tiring) most_tiring = here / strengths[s][i], when = cycle_phase(rr, ii, ri);
        });
        const Response::Moment alone = response.moment(weights(tiring_hz, when), 0.0);
        const Response::Moment still = response.loaded() ? response.steady() : Response::Moment{};
        for (std::size_t s = 0; s < strengths.size(); ++s)
            if (swings(s)) {
                out.held_used[s] = response.at_face(alone, &part.strengths[s].limit).von_mises_mpa;
                if (response.loaded()) left[s] = response.left_at_face(still, s);
            }
    }
    response.finish(out, swing, held_swing, held_steady, left);
    if (!out.error.empty() || slope.empty()) return out;
    for (const double taken : second) out.life_s.push_back(1.0 / taken);  // infinity where nothing swings
    for (const double taken : worn) out.life_sweeps.push_back(1.0 / taken);
    out.held_life_s = out.held_life_sweeps = std::numeric_limits<double>::infinity();
    if (out.held_node < 0) return out;
    // The held face swings as the node with its highest stress does, at every frequency.
    std::vector<double> course;
    const auto swing_there = [&](const Coefficients& c) {
        Six re = Six::Zero(), im = Six::Zero();
        for (std::size_t t = 0; t < response.terms(); ++t) {
            const Six& own = response.stress(t, static_cast<std::size_t>(out.held_node));
            re += c(static_cast<Eigen::Index>(t)).real() * own, im += c(static_cast<Eigen::Index>(t)).imag() * own;
        }
        return root(cycle_peak(mises(re, re), mises(im, im), mises(re, im)));
    };
    const double then = swing_there(response.at(tiring_hz) * level(tiring_hz));
    for (std::size_t w = 0; w < sweep.size(); ++w)
        course.push_back(out.held_used[tiring] * (then > 0.0 ? swing_there(out.waves.col(static_cast<Eigen::Index>(w))) / then : 1.0));
    std::set<double> slopes;  // the face can be of several materials
    for (const int node : part.fixed_nodes)
        if (part.unjudged.empty() || !part.unjudged[static_cast<std::size_t>(node)]) slopes.insert(slope[static_cast<std::size_t>(node)]);
    for (const double k : slopes) {
        double fastest = 0.0, all = 0.0;
        for (std::size_t w = 0; w < sweep.size(); ++w) {
            const double takes = worn_by(course[w], k);
            fastest = std::max(fastest, sweep[w] * takes);
            if (!worn.empty()) all += out.waves_cycles[w] * takes;
        }
        out.held_life_s = std::min(out.held_life_s, 1.0 / fastest);
        out.held_life_sweeps = std::min(out.held_life_sweeps, 1.0 / all);
    }
    return out;
}

double BaseMotion::damping_at(double hz) const {
    if (damping_levels.empty()) return damping;
    return level_at(damping_levels, std::clamp(hz, damping_levels.front()[0], damping_levels.back()[0]));
}

double strength_slope(double endurance_mpa, double ultimate_mpa) {
    const double decades = std::log10(0.9 * ultimate_mpa / endurance_mpa);
    return decades > 0.0 ? 3.0 / decades : 0.0;
}

double random_life_s(double used, double per_s, double endurance_mpa, double ultimate_mpa) {
    const double k = strength_slope(endurance_mpa, ultimate_mpa);
    if (!(used > 0.0) || !(per_s > 0.0)) return std::numeric_limits<double>::infinity();
    if (!(k > 0.0)) return 0.0;
    // The peaks of a narrow band follow Rayleigh, and the mean of peak^k is (sqrt 2 rms)^k Gamma(1 + k/2).
    return std::exp(std::log(1e6 / per_s) - k * std::log(std::sqrt(2.0) * used) - std::lgamma(1.0 + 0.5 * k));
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
        for (int i = -80; i <= 80; ++i) grid.push_back(f * (1.0 + motion.damping_at(f) * std::sinh(0.1 * i)));
    grid.erase(std::remove_if(grid.begin(), grid.end(), [&](double f) { return !(f >= low && f <= high); }), grid.end());
    std::sort(grid.begin(), grid.end());
    const Eigen::Index terms = static_cast<Eigen::Index>(response.terms());
    Eigen::MatrixXd product = Eigen::MatrixXd::Zero(terms, terms), before;
    Eigen::MatrixXd speed = product;  // the same of what changes per second, over (2 pi)^2
    for (std::size_t i = 0; i < grid.size(); ++i) {
        const Coefficients c = response.at(grid[i]);
        const Eigen::MatrixXd here = level_at(motion.psd, grid[i]) * (c * c.adjoint()).real();
        if (i > 0) {
            const double step = 0.5 * (grid[i] - grid[i - 1]);
            product += step * (here + before);
            speed += step * (grid[i] * grid[i] * here + grid[i - 1] * grid[i - 1] * before);
        }
        before = here;
    }
    // Independent stress states whose squares add up to the mean square.
    const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> states(product);
    const auto parts_of = [](const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd>& of) -> Eigen::MatrixXd {
        return of.eigenvectors() * of.eigenvalues().cwiseMax(0.0).cwiseSqrt().asDiagonal();
    };
    const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> changes(speed);
    out.waves = parts_of(states).cast<std::complex<double>>();
    out.waves_rate = parts_of(changes);
    const std::size_t nodes = response.nodes();
    const std::vector<std::vector<double>> strengths = response.strengths();
    std::vector<double> stress(nodes, 0.0), moved(nodes, 0.0);
    double held_swing = 0.0, strongest = -1.0;
    out.scatter.assign(nodes, 0.0);
    out.held_used.assign(strengths.size(), 0.0);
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
        Response::Moment state = response.moment(weights, 0.0);
        const FixedFaceStress face = response.at_face(state);
        held_swing += face.von_mises_mpa * face.von_mises_mpa;
        if (most > strongest) {
            strongest = most;
            Response::read_from(face, out);
            out.movement = std::move(state.u);
            for (double& u : out.movement) u *= motion.sigmas;
        }
        for (std::size_t i = 0; i < nodes; ++i) out.scatter[i] += state.scatter[i] * state.scatter[i];
        for (std::size_t s = 0; s < strengths.size(); ++s)
            out.held_used[s] += std::pow(response.at_face(state, &part.strengths[s].limit).von_mises_mpa, 2);
    }
    held_swing = motion.sigmas * std::sqrt(held_swing);
    for (double& s : out.scatter) s = motion.sigmas * std::sqrt(s);
    for (double& used : out.held_used) used = motion.sigmas * std::sqrt(used);
    for (double& s : stress) s = motion.sigmas * std::sqrt(s);
    out.disp_mm = motion.sigmas * std::sqrt(*std::max_element(moved.begin(), moved.end()));

    // The von Mises stress of a sum is at most the sum of the two, whatever their directions. So this is never too low.
    double held_steady = 0.0;
    std::vector<double> left(strengths.size(), 1.0);
    out.von_mises = stress;
    if (response.loaded()) {
        const Response::Moment still = response.steady();
        const FixedFaceStress face = response.at_face(still);
        held_steady = face.von_mises_mpa;
        if (held_steady > held_swing) Response::read_from(face, out);
        for (std::size_t i = 0; i < nodes; ++i) {
            out.von_mises[i] += root(mises(response.still(i), response.still(i)));
            out.scatter[i] += still.scatter[i];
        }
        for (std::size_t s = 0; s < strengths.size(); ++s)
            if (part.strengths[s].ultimate.empty()) out.held_used[s] += response.at_face(still, &strengths[s]).von_mises_mpa;
            else left[s] = response.left_at_face(still, s);
    }
    out.held_mpa = held_swing + held_steady;
    for (std::size_t s = 0; s < strengths.size(); ++s) {
        const std::vector<double>& counts = part.strengths[s].ultimate.empty() ? out.von_mises : stress;
        out.used.emplace_back(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out.used[s][i] = counts[i] / strengths[s][i];
    }
    response.finish(out, stress, held_swing, held_steady, left);
    if (!out.error.empty()) return out;
    for (std::size_t s = 0; s < strengths.size(); ++s) {
        if (part.strengths[s].ultimate.empty()) continue;
        const std::vector<double>&limit = part.strengths[s].limit, &ultimate = part.strengths[s].ultimate;
        std::vector<double> rate(nodes, 0.0);  // squared
        for (Eigen::Index m = terms - 1; m >= 0 && changes.eigenvalues()(m) > 1e-9 * changes.eigenvalues()(terms - 1); --m) {
            if (stopped(cancel)) return out.error = "cancelled", out;
            const Eigen::VectorXd weights = std::sqrt(changes.eigenvalues()(m)) * changes.eigenvectors().col(m);
            for (std::size_t i = 0; i < nodes; ++i) {
                Six sum = Six::Zero();
                for (std::size_t t = 0; t < response.terms(); ++t) sum += weights(static_cast<Eigen::Index>(t)) * response.stress(t, i);
                rate[i] += mises(sum, sum);
            }
        }
        for (std::size_t i = 0; i < nodes; ++i) {
            const double rms = stress[i] / motion.sigmas;
            rate[i] = rms > 0.0 ? std::min(root(rate[i]) / rms, high) : 0.0;
            out.life_s.push_back(random_life_s(out.used[s][i] / motion.sigmas, rate[i], limit[i], ultimate[i]));
        }
        out.held_life_s = std::numeric_limits<double>::infinity();
        if (out.held_node >= 0)
            for (const int node : part.fixed_nodes) {  // they can be of several materials
                const std::size_t i = static_cast<std::size_t>(node);
                if (!part.unjudged.empty() && part.unjudged[i]) continue;
                out.held_life_s = std::min(out.held_life_s, random_life_s(out.held_used[s] / motion.sigmas, rate[static_cast<std::size_t>(out.held_node)],
                                                                          limit[i], ultimate[i]));
            }
    }
    return out;
}

ShakenStress shaken_by_shock(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel) {
    ShakenStress out;
    Response response(part, motion);
    if (!response.error.empty() || motion.shock.size() < 2) {
        out.error = response.error.empty() ? "a shock needs at least two points of its spectrum" : response.error;
        return out;
    }
    const std::size_t nodes = response.nodes(), modes = part.freqs_hz.size();
    // Below and above the spectrum its nearest level.
    const auto level = [&](double hz) { return level_at(motion.shock, std::clamp(hz, motion.shock.front()[0], motion.shock.back()[0])); };
    double rest = level(part.freqs_hz.back());  // the most that a mode above the solved ones can have
    for (const auto& p : motion.shock)
        if (p[0] >= part.freqs_hz.back()) rest = std::max(rest, p[1]);

    // What moves by itself: every mode, and what the modes above the solved ones hold, which follows the supports. Modes
    // of one frequency, as in a square bar, move as one: which way each of them points means nothing.
    // A mesh tells them apart by a little: a twentieth of their width changes the sum by less than 2 %.
    std::vector<std::size_t> group(modes, 0);
    std::vector<double> group_hz;
    for (std::size_t m = 0; m < modes; ++m) {
        if (group_hz.empty() || part.freqs_hz[m] - group_hz.back() > 0.05 * motion.damping_at(group_hz.back()) * group_hz.back()) group_hz.push_back(part.freqs_hz[m]);
        group[m] = group_hz.size() - 1;
    }
    const std::size_t groups = group_hz.size();
    const Eigen::Index terms = static_cast<Eigen::Index>(response.terms()), last = static_cast<Eigen::Index>(groups);
    Eigen::MatrixXd parts = Eigen::MatrixXd::Zero(terms, last + 1);
    for (std::size_t m = 0; m < modes; ++m) {
        const Eigen::Index row = static_cast<Eigen::Index>(m) + 1;
        parts(row, static_cast<Eigen::Index>(group[m])) = response.share_of(m) * level(part.freqs_hz[m]);
        parts(row, last) = -response.share_of(m) * rest;
    }
    parts(0, last) = rest;
    out.waves = parts.cast<std::complex<double>>();
    const auto stress_of = [&](const Eigen::VectorXd& weights, std::size_t node) {
        Six sum = Six::Zero();
        for (Eigen::Index t = 0; t < terms; ++t)
            if (weights(t) != 0.0) sum += weights(t) * response.stress(static_cast<std::size_t>(t), node);
        return sum;
    };

    // The von Mises stress of a sum is at most the sum of the von Mises stresses, and so is the length of a movement.
    std::vector<double> stress(nodes, 0.0), moved(nodes, 0.0), shaken(nodes, 0.0);
    std::vector<Eigen::Vector3d> follows(nodes, motion.direction);
    double held_swing = 0.0, strongest = -1.0;
    for (Eigen::Index p = 0; p <= last; ++p) {
        if (stopped(cancel)) return out.error = "cancelled", out;
        const Eigen::VectorXd weights = parts.col(p);
        double most = 0.0;
        for (std::size_t i = 0; i < nodes; ++i) {
            Eigen::Vector3d u = Eigen::Vector3d::Zero();
            for (Eigen::Index t = 0; t < terms; ++t)
                if (weights(t) != 0.0) u += weights(t) * response.move(static_cast<std::size_t>(t), i);
            const double here = root(mises(stress_of(weights, i), stress_of(weights, i)));
            most = std::max(most, here);
            stress[i] += here;
            moved[i] += u.norm();
            if (p < last) {
                Eigen::Vector3d own = Eigen::Vector3d::Zero();
                for (std::size_t m = 0; m < modes; ++m)
                    if (group[m] == static_cast<std::size_t>(p)) own += response.gamma(m) * response.move(m + 1, i);
                shaken[i] += own.norm() * level(group_hz[static_cast<std::size_t>(p)]);
                follows[i] -= own;
            }
        }
        if (most <= 1e-6 * *std::max_element(stress.begin(), stress.end())) continue;
        const FixedFaceStress face = response.at_face(response.moment(weights, 0.0));
        held_swing += face.von_mises_mpa;
        if (most > strongest) strongest = most, Response::read_from(face, out);
    }
    for (std::size_t i = 0; i < nodes; ++i) out.accel_g = std::max(out.accel_g, shaken[i] + follows[i].norm() * rest);
    out.disp_mm = *std::max_element(moved.begin(), moved.end());

    double held_steady = 0.0;
    out.von_mises = stress;
    if (response.loaded()) {
        held_steady = response.at_face(response.steady()).von_mises_mpa;
        for (std::size_t i = 0; i < nodes; ++i) out.von_mises[i] += root(mises(response.still(i), response.still(i)));
    }
    out.held_mpa = held_swing + held_steady;
    const std::vector<std::vector<double>> strengths = response.strengths();
    for (const std::vector<double>& limit : strengths) {
        out.used.emplace_back(nodes);
        for (std::size_t i = 0; i < nodes; ++i) out.used.back()[i] = out.von_mises[i] / limit[i];
        // The face is read as a stress, so in parts of several materials the weakest one there counts.
        double least = std::numeric_limits<double>::infinity();
        for (int node : part.fixed_nodes) least = std::min(least, limit[static_cast<std::size_t>(node)]);
        out.held_used.push_back(out.held_mpa / least);
    }
    response.finish(out, stress, held_swing, held_steady);
    if (!out.error.empty()) return out;

    // The usual estimate at the same place: the modes at random moments, close ones together (complete quadratic
    // combination, Der Kiureghian 1981), but no less than all of them at once with their signs, as in a stiff part.
    const std::size_t peak = static_cast<std::size_t>(out.peak_node);
    std::vector<Six> own;
    for (Eigen::Index p = 0; p <= last; ++p) own.push_back(stress_of(parts.col(p), peak));
    Six together = Six::Zero();
    double square = 0.0;
    for (std::size_t i = 0; i < own.size(); ++i) {
        together += own[i];
        for (std::size_t j = 0; j < own.size(); ++j) {
            double alike = i == j ? 1.0 : 0.0;
            if (i != j && i < groups && j < groups) {
                const double r = group_hz[i] / group_hz[j], a = motion.damping_at(group_hz[i]), b = motion.damping_at(group_hz[j]);
                alike = 8.0 * std::sqrt(a * b) * (a * r + b) * std::pow(r, 1.5) /
                        (std::pow(1.0 - r * r, 2) + 4.0 * a * b * r * (1.0 + r * r) + 4.0 * (a * a + b * b) * r * r);
            }
            square += alike * mises(own[i], own[j]);
        }
    }
    const double estimate = std::max(root(square), root(mises(together, together)));
    out.likely_mpa = out.swing_mpa * (stress[peak] > 0.0 ? std::min(1.0, estimate / stress[peak]) : 1.0) + out.steady_mpa;

    // For the picture: every part of the movement with the sign that adds to the stress there.
    Eigen::Index first = 0;
    for (Eigen::Index p = 0; p <= last; ++p)
        if (mises(own[static_cast<std::size_t>(p)], own[static_cast<std::size_t>(p)]) > mises(own[static_cast<std::size_t>(first)], own[static_cast<std::size_t>(first)])) first = p;
    Eigen::VectorXd worst = Eigen::VectorXd::Zero(terms);
    for (Eigen::Index p = 0; p <= last; ++p)
        worst += (mises(own[static_cast<std::size_t>(p)], own[static_cast<std::size_t>(first)]) < 0.0 ? -1.0 : 1.0) * parts.col(p);
    Response::Moment state = response.moment(worst, 0.0);
    out.scatter = std::move(state.scatter);
    out.movement = std::move(state.u);
    return out;
}

}  // namespace chudware::sim
