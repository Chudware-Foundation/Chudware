// How a load changes the stiffness of the part that carries it, for buckling (fea_buckling.cpp) and for
// the frequencies under load (fea_modal.cpp). Theory: SOLVER_VERIFICATION.md, P13 and P14.
#pragma once

#include <array>
#include <vector>

#include <Eigen/Core>

#include "sim/remote_point.h"

namespace chudware::sim {

// One face of a tet10 element under pressure: its corners, turning to the left as seen from
// outside, then the nodes between corners 0-1, 1-2 and 2-0.
struct FeaPressureFacet {
    std::array<int, 6> nodes{};
    double mpa = 0.0;  // positive pushes into the part
};

// A load that stays. `pressure` names the part of the forces that comes from pressure, and `arms` the
// forces that act at a point off their face.
struct SteadyLoad {
    std::vector<double> nodal_forces;  // the whole load, three per node
    std::vector<FeaPressureFacet> pressure;
    std::vector<LeverArm> arms;
    // rad/s. Only for frequencies: the part turns at this steady speed, and `nodal_forces` hold the pull of that.
    Eigen::Vector3d spin = Eigen::Vector3d::Zero();
    std::vector<double> held_heat_mpa;  // FeaMaterials::held_heat_mpa; `nodal_forces` hold its forces too
    bool reverses = false;              // it also acts the other way round. Only for a part without heat and contact
};

// integral(grad Ni . sigma . grad Nj) of an element, the same for each axis, for the stress of its
// movement `u`, less `held_heat` (four corners of FeaMaterials::held_heat_mpa) if not null. False when the element is
// folded or the stress is not finite.
bool stress_stiffness(int nodes_per_elem, const Eigen::Vector3d* points, const Eigen::Matrix<double, 6, 6>& C,
                      const Eigen::Matrix<double, 30, 1>& u, const double* held_heat, Eigen::Matrix<double, 10, 10>& G);

// Minus the change of a face's pressure forces with the movement of its nodes, symmetric part.
Eigen::Matrix<double, 18, 18> pressure_stiffness(const FeaPressureFacet& facet, const std::vector<double>& points);

}  // namespace chudware::sim
