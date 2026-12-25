#pragma once

#include <Eigen/Core>
#include <vector>

namespace chudware::sim {
struct FeaMaterials;

// Shared static/buckling strain-displacement operator and physical quadrature weight.
// Coordinates contain nodes_per_elem entries; B uses its leading 3*npe columns.
bool fea_element_gauss_b(int nodes_per_elem, const Eigen::Vector3d* points, int gauss_point,
                         Eigen::Matrix<double, 6, 30>& B, double& weight);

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
