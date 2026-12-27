// What shaking does to the welds of a part: the force on each one against what it is allowed, and the life that the
// swinging stress leaves it, both at the worst moment.
#pragma once

#include <string>
#include <vector>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

#include "sim/fea_welds.h"
#include "sim/shaken_joint.h"

namespace chudware::sim {

// The spots of FeaWelds in each term of the movement (ShakenPart::steady_shape, then every mode).
struct WeldsWhileShaken {
    std::vector<WeldSpots> spots;
    Eigen::MatrixXd edges;    // six rows for each WeldSpots::edge, weld after weld, MPa: xx, yy, zz, xy, yz, xz
    // Three for each face of each WeldSpots::throat, N/mm: the force on the weld with its bending as the pull that adds on that
    // face. A butt weld has two faces, a fillet weld one, without the bending.
    Eigen::MatrixXd faces;
    Eigen::VectorXd steady;   // of the faces, empty without a steady load
    double E_mpa = 0.0;
};
WeldsWhileShaken welds_while_shaken(std::vector<WeldSpots> spots, const ShakenPart& part);

// Seconds until random shaking cracks a weld of a fatigue class. `rms_mpa` is of the stress that swings, `per_s` how often it
// rises through zero in a second. Infinity without shaking.
double random_weld_life_s(double fatigue_class, double rms_mpa, double per_s);

// The "welds" of a shaking block. `r` is what the shaking of that kind gave, `what` its name for the reader.
// `lasts` is how many seconds random shaking goes on, or how often a sine sweeps; 0 when it is not known.
nlohmann::json shaken_welds(const WeldsWhileShaken& welds, const ShakenStress& r, Shaking kind, double sigmas, double lasts,
                            const char* what, std::vector<std::string>& warnings);

}  // namespace chudware::sim
