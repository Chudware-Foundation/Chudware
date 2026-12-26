// Stress and movement of a part whose supports shake (P13, "Shaking the supports").
//
// The supports accelerate by A e^{iwt} along a direction. The part then moves, relative to them, by
//   v = A [ u_s - sum_i G_i g phi_i / w_i^2 (H_i - 1) ],   H_i = 1 / (1 - r^2 + 2 i z r),  r = w / w_i
// where u_s is the movement under one g that does not change. Modes above the solved ones are in u_s
// already, so only their resonances are missing. Stress is linear in v and is added in the same way,
// with phases. Units: mm, MPa, Hz, g.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Eigen/Core>

#include "sim/fea_static.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {

struct BaseMotion {
    Eigen::Vector3d direction = Eigen::Vector3d::UnitZ();  // unit length
    double damping = 0.02;                                 // share of critical, the same for every mode
    double accel_g = 1.0;                                  // of the sine
    std::vector<double> sweep_hz;                          // where the sine is looked at; resonances between them are added
    std::vector<std::array<double, 2>> psd;                // Hz, g^2/Hz, rising frequency; no input outside
};

struct ShakenStress {
    std::vector<double> von_mises;      // n, MPa: highest in the cycle, or root mean square of random shaking
    std::vector<std::uint8_t> counted;  // n: 0 in the two rows of elements beside a held face, where stress follows the mesh
    double peak_mpa = 0.0;              // highest of the counted nodes and of `held_mpa`
    int peak_node = -1;
    double held_mpa = 0.0;              // at a held face, read from the field outside those rows; 0 when it could not be
    int held_node = -1;
    double at_hz = 0.0;                 // sine: where the peak is highest
    std::vector<double> scatter;        // n, MPa: how much the elements around a node differ (FeaResult::stress_scatter)
    std::vector<std::uint8_t> held_read;  // FixedFaceStress::read of the strongest state
    double held_error_gain = 1.0;       // FixedFaceStress::error_gain of the strongest state
    bool held_too_coarse = false;
    std::vector<double> held_used;      // for each of ShakenPart::strengths: the share of it in use at a held face
    std::vector<double> movement;       // n*3, mm: relative to the supports at the moment of the highest stress, or the
                                        // strongest share of random shaking
    double disp_mm = 0.0;               // highest movement relative to the supports (root mean square of random shaking)
    double disp_at_hz = 0.0;
    std::string error;                  // non-empty: nothing else is set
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
    std::vector<std::vector<double>> strengths = {};  // n values each, MPa: yield, endurance limit
    double edge_mm = 0.0;                             // median length of an element edge
};

ShakenStress shaken_by_sine(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel = {});
ShakenStress shaken_at_random(const ShakenPart& part, const BaseMotion& motion, const SimCancelToken& cancel = {});

}  // namespace chudware::sim
