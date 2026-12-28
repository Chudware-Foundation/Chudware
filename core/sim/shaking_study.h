// The "base_motion" of a vibration study and what it reports (contracts/worker_rpc.md, "Stress while the
// supports shake").
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_vibration.h"
#include "sim/inner_corner.h"
#include "sim/loose_elements.h"
#include "sim/shaken_directions.h"
#include "sim/shaken_welds.h"
#include "sim/support_forces.h"

namespace chudware::sim {

// Reads study["base_motion"]. Returns why it cannot be used, empty when it can or is not there.
std::string read_base_motion(const nlohmann::json& study, std::optional<BaseMotion>& motion);

// The blocks of the result's "shaking".
inline constexpr const char* kShakingKinds[] = {"sine", "random", "shock"};

struct NodeStrength {
    double yield_mpa = 0.0;      // 0: not known
    double endurance_mpa = 0.0;  // of a polished specimen, 0: not known
    double ultimate_mpa = 0.0;
};

// The endurance limit that a machined part of ordinary size has, from that of a polished specimen.
double machined_endurance(double endurance_mpa, double ultimate_mpa);

// The part as it moves when it is shaken along one direction: only `part.steady_shape` and what is read from it differ.
struct ShakenAlong {
    Eigen::Vector3d direction;
    ShakenPart part;
    HeldWhileShaken held;
    std::optional<WeldsWhileShaken> welds;
    std::optional<DirectionsWhileShaken> directional;
};

// The result's "shaking" block, of the shaking along each of `axes`, one after the other. Each part gets its strengths from
// `of_node`. Texts for the reader go to `warnings`. With a `joint` every kind of shaking also says what it does to the bolts.
nlohmann::json shaking_report(std::vector<ShakenAlong> axes, const BaseMotion& motion, const std::vector<NodeStrength>& of_node,
                              const LooseTets& loose_tets, const std::vector<InnerEdge>& inner_edges,
                              const SimCancelToken& cancel, std::vector<std::string>& warnings, const TightJoint* joint = nullptr);

}  // namespace chudware::sim
