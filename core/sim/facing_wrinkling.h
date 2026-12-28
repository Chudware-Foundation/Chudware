// The thin facings of a sandwich panel can wrinkle on its soft core long before their material gives in.
#pragma once

#include <string>
#include <vector>

#include "sim/fea_static.h"
#include "sim/shaken_directions.h"

namespace chudware::sim {

struct SandwichPart {
    std::string name;                     // as in "body 2"
    int node_begin = 0, node_end = 0;
    std::array<double, 36> stiffness{};   // as FeaMaterial has it
    Eigen::Vector3d first{0, 0, 0};       // its direction 1; zero when it is alike in all
};

// The compression, in MPa, that a flat facing takes before it wrinkles: the safe design rules of NASA CR-1457, 2.2. Below the
// tests they come from, about 0.4 of the theory for honeycomb.
struct Wrinkle {
    double at_mpa = 0.0;
    double half_wave_mm = 0.0;  // by the theory; 0 where the core shears off first, in waves as short as you like
    bool cells = false;         // the core is a honeycomb
};
Wrinkle wrinkle(const SandwichPart& facing, const SandwichPart& core, const Eigen::Vector3d& normal, double facing_mm, double core_mm);

// Every flat facing of a core that has one on both sides, to be judged beside the directions of the materials.
std::vector<DirectionalBody> wrinkling_facings(const std::vector<SandwichPart>& parts, const std::vector<double>& points, const std::vector<int>& tets);

}  // namespace chudware::sim
