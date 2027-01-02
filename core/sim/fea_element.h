#pragma once

#include <Eigen/Core>
#include <array>
#include <vector>

namespace chudware::sim {
struct FeaMaterials;

// Shared static/buckling strain-displacement operator and physical quadrature weight.
// Coordinates contain nodes_per_elem entries; B uses its leading 3*npe columns.
bool fea_element_gauss_b(int nodes_per_elem, const Eigen::Vector3d* points, int gauss_point,
                         Eigen::Matrix<double, 6, 30>& B, double& weight);

// FeaMaterials::held_heat_mpa of one element at a point of fea_element_gauss_b, from its four corners.
double fea_held_heat_at(const double* corners, int nodes_per_elem, int gauss_point);

// Adds the nodal forces of FeaMaterials::held_heat_mpa on a tet4 or tet10 mesh. False when an element is folded.
bool fea_add_held_heat(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem,
                       const std::vector<double>& held_mpa, std::vector<double>& nodal_forces);

// Consistent mass matrix of a tet10 element, `rho` times its volume in all. Zero when the element is folded.
Eigen::Matrix<double, 10, 10> tet10_mass(double rho, const std::array<Eigen::Vector3d, 10>& points);

// Stress of the movement `u` (three values per node) of a tet10 mesh, averaged at the nodes: xx, yy, zz, xy,
// yz, xz in MPa. Empty when an element is folded. `materials`, when not empty, replaces E and nu.
// `scatter` gets for every node how much the elements around it differ (FeaResult::stress_scatter).
// The stress of materials.held_heat_mpa, when given, is taken off.
// `about`, when given: a movement so large that what comes on top stretches the part in another way. `u` holds it `share` times, and the
// rest of `u` is small.
std::vector<Eigen::Matrix<double, 6, 1>> fea_nodal_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                                          double E_mpa, double nu, const FeaMaterials& materials,
                                                          const double* u, std::vector<double>* scatter = nullptr, const double* about = nullptr, double share = 0.0);

// Von Mises stress of xx, yy, zz and three shears.
inline double von_mises_of(const Eigen::Matrix<double, 6, 1>& s) {
    return std::sqrt(0.5 * ((s[0] - s[1]) * (s[0] - s[1]) + (s[1] - s[2]) * (s[1] - s[2]) + (s[2] - s[0]) * (s[2] - s[0])) +
                     3.0 * s.tail<3>().squaredNorm());
}

// Zienkiewicz-Zhu estimate of what a tet10 mesh leaves out of each shape in `shapes` (one after the
// other, three values per node): the strain energy of the difference between its stress and the same
// stress averaged at the nodes, over its own strain energy. About this fraction of a frequency squared
// or a buckling load is the mesh's and not the part's. At most 0.75, NaN when an element is folded.
// `materials`, when not empty, replaces E and nu; stress is then averaged within each material, because
// it may jump where two meet. The averaged stress does not push on the surface, except at `held` nodes:
// supports, joints and whatever else passes a force on.
std::vector<double> fea_mesh_energy_error(const std::vector<double>& points, const std::vector<int>& tets,
                                          double E_mpa, double nu, const FeaMaterials& materials,
                                          const std::vector<int>& held, const std::vector<double>& shapes);
}
