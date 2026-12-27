// What shaking does to a bolted joint: the clamp that is left, the grip it needs, and the pull in the bolts at the
// worst moment. The joint moves as TightJoint has it, so this says too whether that still holds.
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_bolts.h"
#include "sim/fea_vibration.h"

namespace chudware::sim {

inline double six_digits(double value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.6g", value);
    return std::strtod(text, nullptr);
}

// For a text: under 0.01, 0.35, 12, 4300, 1200000.
inline std::string two_digits(double value) {
    if (value < 0.01) return "under 0.01";
    char text[32];
    std::snprintf(text, sizeof text, "%.2g", value);
    if (std::abs(value) >= 99.5) std::snprintf(text, sizeof text, "%.0f", std::strtod(text, nullptr));
    return text;
}
// When a sine that sweeps cracks something.
inline std::string after_sweeps(double sweeps) { return sweeps < 1.0 ? "in the first sweep" : "after about " + two_digits(sweeps) + " sweeps"; }

enum class Shaking { Sine, Random, Shock };

// How far each row swings at the most. `parts` has a column for each one of ShakenStress::waves.
Eigen::VectorXd largest_swing(const Eigen::MatrixXcd& parts, Shaking kind, double sigmas);

// The greatest length of a vector, at rest `rest`, whose three rows swing by `parts`. `wave` gets the column of a sine at
// which that is. The parts of a random shaking count in all directions together, those of a shock all at the same moment.
double longest(const Eigen::MatrixXcd& parts, const Eigen::Vector3d& rest, Shaking kind, double sigmas, Eigen::Index& wave);

// How many times as long a part has to last, NASA GSFC-STD-7000, 2.4.2.1.
inline constexpr double kLives = 4.0;

// Seconds until the damage of random shaking adds up to 1 on a curve that falls with the third power of the range, and below
// `knee_range`, which it stands `knee_cycles` times, with the fifth. `rms_mpa` is of the stress that swings, `per_s` how often it
// rises through zero in a second. Infinity without shaking.
double random_joint_life_s(double knee_range, double knee_cycles, double rms_mpa, double per_s);

// The "bolts" of a shaking block. `r` is what the shaking of that kind gave, `what` its name for the reader.
// `lasts` is how many seconds random shaking goes on, or how often a sine sweeps; 0 when it is not known.
nlohmann::json shaken_joint(const TightJoint& joint, const ShakenPart& part, const ShakenStress& r, Shaking kind, double sigmas, double lasts,
                            const char* what, std::vector<std::string>& warnings);

}  // namespace chudware::sim
