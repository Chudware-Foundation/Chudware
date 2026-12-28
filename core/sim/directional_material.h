// A material that is stiffer in some directions than in others: the core of a honeycomb panel, a fibre ply, wood.
#pragma once

#include <array>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace chudware::sim {

// True when a study describes its material this way.
bool is_directional(const nlohmann::json& material);

struct DirectionalMaterial {
    std::string error;                                             // what is wrong with it, or ""
    std::shared_ptr<const std::array<double, 36>> stiffness_mpa;  // as FeaMaterial has it, in the axes of the part
    double largest_modulus_mpa = 0.0;
};

// {E1_mpa, E2_mpa, E3_mpa, G12_mpa, G23_mpa, G13_mpa, nu12, nu13, nu23, axis1: [x,y,z], axis3: [x,y,z]}. nu12 is how far
// it shrinks along 2 for each unit it is stretched along 1. Axis 2 is 3 cross 1.
DirectionalMaterial read_directional(const nlohmann::json& material);

}  // namespace chudware::sim
