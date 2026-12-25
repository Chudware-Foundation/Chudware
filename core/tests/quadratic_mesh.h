// Hand-made test meshes are easiest to write with linear tetrahedra, but a study on those gives no
// safety factor, life or buckling load. This adds the middle of every edge.
#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

inline nlohmann::json quadratic(nlohmann::json study) {
  using nlohmann::json;
  const json linear = std::move(study["tets"]);
  json& points = study["points"];
  json tets = json::array();
  std::map<std::pair<int, int>, int> middles;
  constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};  // mesher order
  for (std::size_t e = 0; e + 4 <= linear.size(); e += 4) {
    for (std::size_t v = 0; v < 4; ++v) tets.push_back(linear[e + v]);
    for (const auto& edge : edges) {
      const int a = linear[e + edge[0]], b = linear[e + edge[1]];
      const auto [at, added] = middles.try_emplace(std::pair{std::min(a, b), std::max(a, b)},
                                                   static_cast<int>(points.size() / 3));
      if (added)
        for (int c = 0; c < 3; ++c) {
          const double middle = 0.5 * (points[3 * a + c].get<double>() + points[3 * b + c].get<double>());
          points.push_back(middle);
        }
      tets.push_back(at->second);
    }
  }
  study["tets"] = std::move(tets);
  study["nodes_per_elem"] = 10;
  return study;
}

// Adds the force of a pressure on one six-node triangle to its nodes, by the six-point rule of
// degree 4. The corners go round anticlockwise seen from the side the pressure pushes from.
inline void add_pressure(const std::vector<double>& points, const std::array<int, 6>& nodes, double mpa,
                         std::vector<double>& forces) {
  constexpr double a = 0.445948490915965, b = 0.091576213509771;
  constexpr double wa = 0.5 * 0.223381589678011, wb = 0.5 * 0.109951743655322;
  constexpr double rule[6][3] = {{a, a, wa}, {1 - 2 * a, a, wa}, {a, 1 - 2 * a, wa},
                                 {b, b, wb}, {1 - 2 * b, b, wb}, {b, 1 - 2 * b, wb}};
  for (const auto& [r, s, w] : rule) {
    const double t = 1 - r - s;
    const double n[6] = {t * (2 * t - 1), r * (2 * r - 1), s * (2 * s - 1), 4 * t * r, 4 * r * s, 4 * s * t};
    const double nr[6] = {1 - 4 * t, 4 * r - 1, 0, 4 * (t - r), 4 * s, -4 * s};
    const double ns[6] = {1 - 4 * t, 0, 4 * s - 1, -4 * r, 4 * r, 4 * (t - s)};
    double x[3] = {}, y[3] = {};
    for (int i = 0; i < 6; ++i)
      for (int d = 0; d < 3; ++d) {
        x[d] += nr[i] * points[3 * nodes[i] + d];
        y[d] += ns[i] * points[3 * nodes[i] + d];
      }
    const double out[3] = {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
    for (int i = 0; i < 6; ++i)
      for (int d = 0; d < 3; ++d) forces[3 * nodes[i] + d] -= mpa * w * n[i] * out[d];
  }
}
