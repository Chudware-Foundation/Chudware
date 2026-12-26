// Loads that act on every bit of a part: its own weight, a steady acceleration, and rotation (P1).
//
//   study.gravity_g: [x, y, z]                     the pull in g; [0, 0, -1] is the own weight with Z up
//   study.rotation: {axis: [x, y, z], at?, rpm}    steady rotation about the line through `at`
//   study.rotation.alpha_rad_s2: [x, y, z]         how fast that rotation changes; without a speed, axis and rpm can go
//   study.body_load_factor: number                 times the pull of both; at_load sets it for a point of a load cycle
//
// The pull a(x) is linear in x, and so are the shape functions' coordinates, so with the consistent mass matrix M of
// the modal solve the nodal forces are exactly M a, on curved elements too. A part that the study does not contain
// (study.masses) pulls on its face at its own centre of gravity.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

#include "sim/remote_point.h"

namespace chudware::sim {

struct BodyLoads {
    Eigen::Vector3d gravity_g = Eigen::Vector3d::Zero();
    Eigen::Vector3d axis = Eigen::Vector3d::Zero();  // unit length when it turns
    Eigen::Vector3d at = Eigen::Vector3d::Zero();
    Eigen::Vector3d alpha = Eigen::Vector3d::Zero();  // rad/s^2
    double rpm = 0.0;
    double factor = 1.0;

    bool any() const { return rpm > 0.0 || !gravity_g.isZero(0.0) || !alpha.isZero(0.0); }
    Eigen::Vector3d pull(const Eigen::Vector3d& x) const;  // mm/s^2, felt by the part
};

// Returns what is wrong, or "". Absent keys are no load.
std::string read_body_loads(const nlohmann::json& study, BodyLoads& loads);

struct BodyLoadSum {
    double mass_g = 0.0;                                // of the mesh
    Eigen::Vector3d force_n = Eigen::Vector3d::Zero();  // on the mesh and what is attached to it
};

// Adds the nodal forces of a tet4 or tet10 mesh. `density_of` gives g/cm^3 of an element. Returns a problem, or "".
std::string add_body_loads(const BodyLoads& loads, const std::vector<double>& points, const std::vector<int>& tets,
                           int nodes_per_elem, const std::function<double(std::size_t)>& density_of,
                           std::vector<double>& nodal_forces, BodyLoadSum& sum);

// Adds the pull of a mass that sits at `at` and is tied to a face. Returns it, in N.
Eigen::Vector3d add_attached_mass(const BodyLoads& loads, double mass_g, const Eigen::Vector3d& at, const RemotePoint& tie,
                       const std::vector<double>& points, std::vector<double>& nodal_forces, BodyLoadSum& sum);

}  // namespace chudware::sim
