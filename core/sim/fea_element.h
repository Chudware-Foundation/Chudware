#pragma once

#include <Eigen/Core>
#include <vector>

namespace chudware::sim {
// Shared static/buckling strain-displacement operator and physical quadrature weight.
// Coordinates contain nodes_per_elem entries; B uses its leading 3*npe columns.
bool fea_element_gauss_b(int nodes_per_elem, const Eigen::Vector3d* points, int gauss_point,
                         Eigen::Matrix<double, 6, 30>& B, double& weight);

// Zienkiewicz-Zhu estimate of what a tet10 mesh leaves out of a shape `u` (three values per node):
// the strain energy of the difference between its stress and the same stress averaged at the
// corners, over its own strain energy. A frequency squared and a buckling load read too high by
// about this fraction. NaN when an element is folded.
double fea_mesh_energy_error(const std::vector<double>& points, const std::vector<int>& tets,
                             double E_mpa, double nu, const double* u);
}
