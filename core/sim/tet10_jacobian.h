// Proof that a 10-node tetrahedron is not folded anywhere, shared by the mesher's
// quality gate and the FEA kernels.
#pragma once

#include <cmath>

namespace chudware::sim {

// Calls `visit` with six times each of the 20 cubic Bernstein coefficients of det J, until
// it returns false; whether it never did. Their convex hull bounds det J everywhere, and
// each is linear in the place of any one mid-edge node.
template <class Visit>
bool visit_tet10_jacobian(const double *const nodes[10], Visit &&visit) {
  // J is affine in the barycentric coordinates. Form its columns at the four corners from
  // the straight tet and each mid-edge departure 4 L_a L_b (mid - chord).
  double col[4][3][3];
  for (auto &corner : col)
    for (int k = 0; k < 3; ++k)
      for (int d = 0; d < 3; ++d)
        corner[k][d] = nodes[k + 1][d] - nodes[0][d];

  constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
  constexpr int grad[4][3] = {{-1, -1, -1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  for (int m = 0; m < 6; ++m) {
    const int a = edges[m][0], b = edges[m][1];
    for (int d = 0; d < 3; ++d) {
      const double offset = 4.0 * (nodes[4 + m][d] - 0.5 * (nodes[a][d] + nodes[b][d]));
      if (offset == 0.0) continue;
      for (int k = 0; k < 3; ++k) {
        col[a][k][d] += offset * grad[b][k];
        col[b][k][d] += offset * grad[a][k];
      }
    }
  }
  // By multilinearity, averaging the mixed determinants over permutations gives the
  // coefficients.
  const auto mixed = [&](int i, int j, int k) {
    const double *a = col[i][0], *b = col[j][1], *c = col[k][2];
    return a[0] * (b[1] * c[2] - b[2] * c[1]) -
           a[1] * (b[0] * c[2] - b[2] * c[0]) +
           a[2] * (b[0] * c[1] - b[1] * c[0]);
  };
  for (int i = 0; i < 4; ++i)
    for (int j = i; j < 4; ++j)
      for (int k = j; k < 4; ++k)
        if (!visit(mixed(i, j, k) + mixed(i, k, j) + mixed(j, i, k) +
                   mixed(j, k, i) + mixed(k, i, j) + mixed(k, j, i)))
          return false;
  return true;
}

// Six times the signed volume of the tetrahedron through the corners.
inline double tet10_volume6(const double *const nodes[10]) {
  double e[3][3];
  for (int k = 0; k < 3; ++k)
    for (int d = 0; d < 3; ++d) e[k][d] = nodes[k + 1][d] - nodes[0][d];
  return e[0][0] * (e[1][1] * e[2][2] - e[1][2] * e[2][1]) -
         e[0][1] * (e[1][0] * e[2][2] - e[1][2] * e[2][0]) +
         e[0][2] * (e[1][0] * e[2][1] - e[1][1] * e[2][0]);
}

// True when det J has the corner tet's sign over the WHOLE element. `nodes` are the ten
// xyz pointers in Chudware order (corners 0-3, then edges 01 12 20 30 32 31). Either
// winding is accepted. The test is sufficient, not necessary: a strongly curved but valid
// element can be refused, a folded one can never pass. The four integration points alone
// would miss folds near edges.
inline bool tet10_jacobian_certified(const double *const nodes[10], double det_tolerance) {
  const double volume6 = tet10_volume6(nodes);
  if (!std::isfinite(volume6) || std::abs(volume6) <= det_tolerance) return false;
  constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
  bool curved = false;
  for (int m = 0; m < 6; ++m)
    for (int d = 0; d < 3; ++d)
      curved = curved || nodes[4 + m][d] != 0.5 * (nodes[edges[m][0]][d] + nodes[edges[m][1]][d]);
  if (!curved) return true;
  const double sign = volume6 > 0.0 ? 1.0 : -1.0;
  return visit_tet10_jacobian(nodes, [&](double sum) {
    return std::isfinite(sum) && sign * sum > 6.0 * det_tolerance;
  });
}

}  // namespace chudware::sim
