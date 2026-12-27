// Stress from heat: a part that warms up and cannot expand freely (docs/simulation/SOLVER_VERIFICATION.md, P20).
//
//   study.temperature: {uniform_c, reference_c?}   the whole part at one temperature
//   study.temperature: {heat, reference_c?}        temperatures of a heat study {fixtures, loads, transient?} on the
//                                                  mesh of this study; with `transient` those at its end
//   study.temperature.share: number                times the change; at_load sets it for a point on the way to the load
//   material.alpha_per_k                           expansion per degree, also in every entry of per_body
//
// At reference_c (20 without one) nothing is stressed. E, nu, yield strength and expansion do not follow the temperature.
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_static.h"

namespace chudware::sim {

struct HeatLoad {
    std::vector<double> temperature_c;  // per node
    std::vector<double> rise_k;         // per node, times `share`
    nlohmann::json report;              // {source, reference_c, min_c, max_c}
};

inline bool has_heat_load(const nlohmann::json& study) {
    return study.contains("temperature") && !study["temperature"].is_null();
}

// `solve_heat` runs a heat study. Its warnings go to `warnings`. Returns what is wrong, or "".
std::string read_heat_load(const nlohmann::json& study, const std::vector<double>& points, const std::vector<int>& tets,
                           int nodes_per_elem, const std::function<nlohmann::json(const nlohmann::json&)>& solve_heat,
                           HeatLoad& load, std::vector<std::string>& warnings);

// FeaMaterials::held_heat_mpa for that load. `material_of` gives the material of an element.
std::string held_heat(const HeatLoad& load, const std::vector<int>& tets, int nodes_per_elem,
                      const std::function<FeaMaterial(std::size_t)>& material_of, std::vector<double>& held_mpa);

}  // namespace chudware::sim
