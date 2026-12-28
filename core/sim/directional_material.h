// A material that is stiffer in some directions than in others: the core of a honeycomb panel, a fibre ply, wood.
#pragma once

#include <array>
#include <memory>
#include <string>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

namespace chudware::sim {

// True when a study describes its material this way.
bool is_directional(const nlohmann::json& material);

struct DirectionalMaterial {
    std::string error;                                             // what is wrong with it, or ""
    std::shared_ptr<const std::array<double, 36>> stiffness_mpa;  // as FeaMaterial has it, in the axes of the part
    double largest_modulus_mpa = 0.0;
    Eigen::Matrix3d axes = Eigen::Matrix3d::Identity();            // its directions 1, 2 and 3 as rows
    std::array<double, 6> strength_mpa{};                          // along 1, 2, 3 and in shear 12, 23, 13; 0: not given
};

// {E1_mpa, E2_mpa, E3_mpa, G12_mpa, G23_mpa, G13_mpa, nu12, nu13, nu23, axis1: [x,y,z], axis3: [x,y,z]}. nu12 is how far
// it shrinks along 2 for each unit it is stretched along 1. Axis 2 is 3 cross 1. strength_mpa, if there is one, has any of
// "1", "2", "3", "12", "23" and "13": the lower one of pull and push, and the shear strengths.
DirectionalMaterial read_directional(const nlohmann::json& material);

}  // namespace chudware::sim
