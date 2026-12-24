// Hand-made test meshes are easiest to write with linear tetrahedra, but a study on those gives no
// safety factor, life or buckling load. This adds the middle of every edge.
#pragma once

#include <algorithm>
#include <map>
#include <utility>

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
