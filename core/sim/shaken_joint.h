// What shaking does to a bolted joint: the clamp that is left, the grip it needs, and the pull in the bolts at the
// worst moment. The joint moves as TightJoint has it, so this says too whether that still holds.
#pragma once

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

enum class Shaking { Sine, Random, Shock };

// How far each row swings at the most. `parts` has a column for each one of ShakenStress::waves.
Eigen::VectorXd largest_swing(const Eigen::MatrixXcd& parts, Shaking kind, double sigmas);

// The greatest length of a vector, at rest `rest`, whose three rows swing by `parts`. `wave` gets the column of a sine at
// which that is. The parts of a random shaking count in all directions together, those of a shock all at the same moment.
double longest(const Eigen::MatrixXcd& parts, const Eigen::Vector3d& rest, Shaking kind, double sigmas, Eigen::Index& wave);

// How many times as long a part has to last, NASA GSFC-STD-7000, 2.4.2.1.
inline constexpr double kLives = 4.0;

// The "bolts" of a shaking block. `r` is what the shaking of that kind gave, `what` its name for the reader.
nlohmann::json shaken_joint(const TightJoint& joint, const ShakenPart& part, const ShakenStress& r, Shaking kind, double sigmas,
                            const char* what, std::vector<std::string>& warnings);

}  // namespace chudware::sim
