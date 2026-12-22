// Proof that a 10-node tetrahedron is not folded anywhere, shared by the mesher's
// quality gate and the FEA kernels.
#pragma once

#include <cmath>

namespace chudware::sim {

// True when det J has the corner tet's sign over the WHOLE element. `nodes` are the ten
// xyz pointers in Chudware order (corners 0-3, then edges 01 12 20 30 32 31). Either
// winding is accepted. The test is sufficient, not necessary: a strongly curved but valid
// element can be refused, a folded one can never pass.
inline bool tet10_jacobian_certified(const double *const nodes[10], double det_tolerance) {
  // The four integration points miss folds near edges. J is affine in the
  // barycentric coordinates. Form its columns at the four corners from the
  // straight tet and each mid-edge departure 4 L_a L_b (mid - chord).
  const auto point = [&](int i) { return nodes[i]; };
  double col[4][3][3];
  for (auto &corner : col)
    for (int k = 0; k < 3; ++k)
      for (int d = 0; d < 3; ++d)
        corner[k][d] = point(k + 1)[d] - point(0)[d];

  constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
  constexpr int grad[4][3] = {{-1, -1, -1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  bool curved = false;
  for (int m = 0; m < 6; ++m) {
    const int a = edges[m][0], b = edges[m][1];
    for (int d = 0; d < 3; ++d) {
      const double offset = 4.0 * (point(4 + m)[d] -
                                   0.5 * (point(a)[d] + point(b)[d]));
      if (offset == 0.0) continue;
      curved = true;
      for (int k = 0; k < 3; ++k) {
        col[a][k][d] += offset * grad[b][k];
        col[b][k][d] += offset * grad[a][k];
      }
    }
  }
  double e[3][3];
  for (int k = 0; k < 3; ++k)
    for (int d = 0; d < 3; ++d) e[k][d] = point(k + 1)[d] - point(0)[d];
  const double volume6 = e[0][0] * (e[1][1] * e[2][2] - e[1][2] * e[2][1]) -
                         e[0][1] * (e[1][0] * e[2][2] - e[1][2] * e[2][0]) +
                         e[0][2] * (e[1][0] * e[2][1] - e[1][1] * e[2][0]);
  if (!std::isfinite(volume6) || std::abs(volume6) <= det_tolerance) return false;
  if (!curved) return true;

  // By multilinearity, averaging the mixed determinants over permutations
  // gives the 20 cubic Bernstein coefficients of det J. Their convex hull
  // bounds det J everywhere, including the boundary. Conservatively keep
  // straight mids if the bound cannot certify the corner winding.
  const auto mixed = [&](int i, int j, int k) {
    const double *a = col[i][0], *b = col[j][1], *c = col[k][2];
    return a[0] * (b[1] * c[2] - b[2] * c[1]) -
           a[1] * (b[0] * c[2] - b[2] * c[0]) +
           a[2] * (b[0] * c[1] - b[1] * c[0]);
  };
  const double sign = volume6 > 0.0 ? 1.0 : -1.0;
  for (int i = 0; i < 4; ++i)
    for (int j = i; j < 4; ++j)
      for (int k = j; k < 4; ++k) {
        const double sum = mixed(i, j, k) + mixed(i, k, j) + mixed(j, i, k) +
                           mixed(j, k, i) + mixed(k, i, j) + mixed(k, j, i);
        if (!std::isfinite(sum) || sign * sum <= 6.0 * det_tolerance)
          return false;
      }
  return true;
}

}  // namespace chudware::sim
