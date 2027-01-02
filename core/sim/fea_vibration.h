// Stress and movement of a part whose supports shake (P13, "Shaking the supports").
//
// The supports accelerate by A e^{iwt} along a direction. The part then moves, relative to them, by
//   v = A [ u_s - sum_i G_i g phi_i / w_i^2 (H_i - 1) ],   H_i = 1 / (1 - r^2 + 2 i z r),  r = w / w_i
// where u_s is the movement under one g that does not change. Modes above the solved ones are in u_s
// already, so only their resonances are missing. Stress is linear in v and is added in the same way,
// with phases. The stress of a load that stays on the part meanwhile is added to it. Units: mm, MPa, Hz, g.
//
// A force F e^{iwt} on the part does the same with u_s, the bending under F when it does not change, and
// G_i g = -phi_i^T F / m_i. A part that nothing holds also moves as a whole: its modes at 0 Hz, with (G_i g / w^2) phi_i.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Eigen/Core>

#include "sim/fea_element.h"
#include "sim/fea_static.h"
#include "sim/fixed_face_stress.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {

struct BaseMotion {
    // A force on the part swings instead of its supports. `accel_g`, `levels` and `psd` are then shares of it (g^2 is their
    // square), and it stands for `direction` in ShakenPart::participation as the first axis. Not for a shock.
    bool by_force = false;
    Eigen::Vector3d direction = Eigen::Vector3d::UnitZ();  // unit length
    std::vector<Eigen::Vector3d> more_directions;          // the same shaking again along each of these, after the first
    double damping = 0.02;                                 // share of critical, the same for every mode
    std::vector<std::array<double, 2>> damping_levels;     // Hz, share of critical, rising: of a mode by its frequency instead of
                                                           // `damping`, the nearest one beyond the ends
    double accel_g = 1.0;                                  // of the sine
    std::vector<std::array<double, 2>> levels;             // Hz, g, rising: of the sine instead of accel_g; none outside. At a
                                                           // step the frequency stands twice, and the higher level counts
    std::vector<double> sweep_hz;                          // where the sine is looked at; resonances between them are added
    std::vector<std::array<double, 2>> psd;                // Hz, g^2/Hz, rising frequency; no input outside
    std::vector<std::array<double, 2>> shock;              // Hz, g, rising: the shock response spectrum, absolute acceleration
    double shock_q = 10.0;                                 // of the oscillators it was made with
    double duration_s = 0.0;                               // of the random shaking; 0 when it is not known
    double sweep_oct_min = 0.0;                            // octaves a minute: how fast the sine runs through its frequencies; 0 when
                                                           // it is not known
    double sweeps = 1.0;                                   // how often it does, up or down
    double life_used = 0.0;                                // share of the life that other tests have used, 1 for all of it
    std::vector<Eigen::Vector3d> response_at;              // mm: places on the part, as those of accelerometers
    double sigmas = 1.0;                                   // random: results are this many times the root mean square

    double damping_at(double hz) const;

    // Modes up to here matter: 1.5 times the highest frequency of the sine and the random input, where a mode adds at most 1.8
    // times what it is counted with when it is left out, and the lowest frequency at which a shock is strongest.
    double modes_to_hz() const {
        double top = sweep_hz.empty() ? 0.0 : *std::max_element(sweep_hz.begin(), sweep_hz.end());
        if (!levels.empty()) top = std::min(top, levels.back()[0]);
        if (!psd.empty()) top = std::max(top, psd.back()[0]);
        const auto strongest = std::max_element(shock.begin(), shock.end(), [](const auto& a, const auto& b) { return a[1] < b[1]; });
        return std::max(1.5 * top, strongest == shock.end() ? 0.0 : (*strongest)[0]);
    }
};

struct ShakenStress {
    std::vector<double> von_mises;      // n, MPa: highest in the cycle, or `sigmas` of random shaking, with the steady stress
    std::vector<std::uint8_t> counted;  // n: 0 in the two rows of elements beside a held face, where stress follows the mesh
    double peak_mpa = 0.0;              // highest of the counted nodes and of `held_mpa`
    int peak_node = -1;
    double held_mpa = 0.0;              // at a held face, read from the field outside those rows; 0 when it could not be
    int held_node = -1;
    double at_hz = 0.0;                 // sine: where the peak is highest
    double swing_mpa = 0.0;             // of the peak, by itself: what swings
    double steady_mpa = 0.0;            // and what stays
    std::vector<double> scatter;        // n, MPa: how much the elements around a node differ (FeaResult::stress_scatter)
    std::vector<std::uint8_t> held_read;  // FixedFaceStress::read of the strongest state
    std::vector<std::pair<int, double>> held_from;  // FixedFaceStress::from of the strongest state
    double held_curve = 1.0;           // FixedFaceStress::curve of the strongest state, as far as it counts
    bool held_too_coarse = false;
    bool held_astray = false;           // FixedFaceStress::astray of the strongest state
    double held_forces_error = -1.0;    // FixedFaceStress::forces_error_percent where the forces of the clamp gave it, else -1
    std::vector<std::vector<double>> used;  // for each of ShakenPart::strengths, n: the share of it in use, for a sine
                                            // the most of all its frequencies
    std::vector<double> held_used;          // and at a held face
    std::vector<double> movement;       // n*3, mm: relative to the supports at the moment of the highest stress, or the
                                        // strongest share of random shaking
    double disp_mm = 0.0;               // highest movement relative to the supports, without that of the steady load
    double disp_at_hz = 0.0;
    std::vector<double> life_s;         // with an endurance limit, n: how long until random shaking cracks it, or a sine that
                                        // stays at the frequency that is worst for the node; never too long
    double held_life_s = 0.0;           // and at a held face
    std::vector<double> life_sweeps;    // sine with a sweep rate: how often it can run through its frequencies until then
    double held_life_sweeps = 0.0;
    double likely_mpa = 0.0;            // shock: the peak as the usual estimate has it, where peak_mpa is never exceeded
    double accel_g = 0.0;               // shock: no point is accelerated more
    Eigen::MatrixXcd waves;             // how much of ShakenPart::steady_shape and of every mode is in the movement. Sine: a column
                                        // for each of `waves_hz`. Random: independent parts, one root mean square each. Shock:
                                        // the most of each part
    std::vector<double> waves_hz;
    std::vector<double> waves_cycles;   // sine with a sweep rate: how many cycles one sweep makes about each of `waves_hz`
    Eigen::MatrixXd waves_rate;         // random: the same of what changes per second, over 2 pi, in parts of its own
    std::string error;                  // non-empty: nothing else is set

    FixedFaceStress at_face() const {
        FixedFaceStress face;
        face.von_mises_mpa = held_mpa;
        face.node = held_node;
        face.read = held_read;
        return face;
    }
};

// What the stress is held against, n values each, MPa.
struct Strength {
    std::vector<double> limit;     // yield, for the highest stress; or endurance limit, for what swings
    std::vector<double> ultimate;  // with an endurance limit: steady tension takes its share of that off it (Goodman)
};

// The part as its modal solve left it: the lowest modes (freqs, n*3 shapes one after the other, G_i along
// `direction`) and u_s for one g along it. Ten-node tets only.
struct ShakenPart {
    const std::vector<double>& points;
    const std::vector<int>& tets;
    double E_mpa, nu;
    const FeaMaterials& materials;
    const std::vector<int>& fixed_nodes;
    const std::vector<double>& freqs_hz;
    const std::vector<double>& mode_shapes;
    const std::vector<double>& participation;  // three per mode, FeaModalResult
    const std::vector<double>& steady_shape;
    std::vector<Strength> strengths = {};
    double edge_mm = 0.0;                          // typical length of an element edge
    const std::vector<double>* load_shape = nullptr;  // n*3, mm: how a steady load and tight bolts move the part, if there are any
    const std::vector<double>* load_heat = nullptr;   // FeaMaterials::held_heat_mpa of that load, if it is heated
    // MPa: what tight bolts press on the metal between head and nut (LoadState::squeeze). It is left out of the stress that stays.
    const std::array<std::vector<double>, 6>* load_squeeze = nullptr;
    std::vector<std::uint8_t> unjudged = {};  // n, or empty: 1 where the mesh shows no real stress, as under a weld bead
    // The forces of the supports on the part in each of these movements, N: FeaModalResult::held_dofs, held_force (its first
    // column is `held_steady` here) and held_load. Null where they are not known.
    const std::vector<int>* held_dofs = nullptr;
    const Eigen::MatrixXd* held_force = nullptr;
    Eigen::VectorXd held_steady = {};
    const Eigen::VectorXd* held_load = nullptr;
    bool stands_far = false;  // `load_shape` is FeaModalResult::load_stands, so what swings stretches the part in another way
    // The stress of a movement that holds `load` times the steady one.
    std::vector<Eigen::Matrix<double, 6, 1>> stress_of(const double* u, double load, const FeaMaterials& with, std::vector<double>* scatter = nullptr) const {
        return fea_nodal_stress(points, tets, E_mpa, nu, with, u, scatter, stands_far ? load_shape->data() : nullptr, load);
    }
};

// Seconds until random shaking cracks a place. `used` is the root mean square of what swings as a share of the endurance
// limit, `per_s` how often it rises through zero in a second. The strength falls from 0.9 of the ultimate one at 1000 cycles to
// the endurance limit at a million, straight on log-log paper, and goes on falling beyond. Infinity without shaking.
double random_life_s(double used, double per_s, double endurance_mpa, double ultimate_mpa);
// How steep that line falls: a cycle that uses `used` of the endurance limit takes used^k / 1e6 of the life. 0 where the
// endurance limit is not below 0.9 of the ultimate strength.
double strength_slope(double endurance_mpa, double ultimate_mpa);

ShakenStress shaken_by_sine(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel = {});
ShakenStress shaken_at_random(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel = {});
// A shock known by its spectrum: how far each oscillator goes, but not when. So every mode counts in full at the same moment.
ShakenStress shaken_by_shock(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel = {});

}  // namespace chudware::sim
