#include "sim/mesh_departure.h"

#include <Eigen/Geometry>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>

namespace chudware::sim {
namespace {

using Vec = Eigen::Vector3d;
namespace pg = polymesh::geom;

Vec closest_on_segment(const Vec &p, const Vec &a, const Vec &b) {
  const Vec ab = b - a;
  const double len2 = ab.squaredNorm();
  return len2 > 0.0 ? Vec(a + std::clamp((p - a).dot(ab) / len2, 0.0, 1.0) * ab) : a;
}

Vec closest_on_triangle(const Vec &p, const Vec &a, const Vec &b, const Vec &c) {
  const Vec n = (b - a).cross(c - a);
  const double n2 = n.squaredNorm();
  if (n2 > 0.0) {
    const Vec q = p - n * (n.dot(p - a) / n2);
    if (n.dot((b - a).cross(q - a)) >= 0.0 && n.dot((c - b).cross(q - b)) >= 0.0 &&
        n.dot((a - c).cross(q - c)) >= 0.0)
      return q;
  }
  Vec best = closest_on_segment(p, a, b);
  for (const Vec &q : {closest_on_segment(p, b, c), closest_on_segment(p, c, a)})
    if ((q - p).squaredNorm() < (best - p).squaredNorm())
      best = q;
  return best;
}

// Nearest triangle, segment or point of a set. A segment repeats its last
// corner, a point repeats all three.
class NearestTree {
public:
  NearestTree(const std::vector<Vec> &points, std::vector<std::array<int, 3>> items)
      : points_(points), items_(std::move(items)) {
    if (!items_.empty())
      build(0, static_cast<int>(items_.size()));
  }

  // Distance, and the longest side of the item it belongs to.
  std::pair<double, double> nearest(const Vec &p) const {
    double best = std::numeric_limits<double>::infinity();
    int at = -1;
    if (!nodes_.empty())
      visit(0, p, best, at);
    if (at < 0)
      return {best, 0.0};
    const auto &[a, b, c] = items_[at];
    return {std::sqrt(best),
            std::max({(points_[a] - points_[b]).norm(), (points_[b] - points_[c]).norm(),
                      (points_[c] - points_[a]).norm()})};
  }

  // Calls `visit` with each item closer than `reach`, its distance and longest side.
  template <class Visit> void each_within(const Vec &p, double reach, Visit &&visit) const {
    std::vector<int> open;
    if (!nodes_.empty())
      open.push_back(0);
    while (!open.empty()) {
      const Node &node = nodes_[open.back()];
      open.pop_back();
      if (node.box.squaredExteriorDistance(p) > reach * reach)
        continue;
      if (node.left >= 0) {
        open.insert(open.end(), {node.left, node.right});
        continue;
      }
      for (int i = node.begin; i < node.end; ++i) {
        const auto &[a, b, c] = items_[i];
        const double d =
            (closest_on_triangle(p, points_[a], points_[b], points_[c]) - p).norm();
        if (d < reach)
          visit(items_[i], d,
                std::max({(points_[a] - points_[b]).norm(), (points_[b] - points_[c]).norm(),
                          (points_[c] - points_[a]).norm()}));
      }
    }
  }

private:
  struct Node {
    Eigen::AlignedBox3d box;
    int begin, end, left = -1, right = -1;
  };

  int build(int begin, int end) {
    const int id = static_cast<int>(nodes_.size());
    nodes_.push_back({{}, begin, end});
    Eigen::AlignedBox3d box, middles;
    const auto middle = [&](const std::array<int, 3> &t) {
      return Vec((points_[t[0]] + points_[t[1]] + points_[t[2]]) / 3.0);
    };
    for (int i = begin; i < end; ++i) {
      for (int v : items_[i])
        box.extend(points_[v]);
      middles.extend(middle(items_[i]));
    }
    nodes_[id].box = box;
    if (end - begin > 8) {
      int axis = 0;
      middles.sizes().maxCoeff(&axis);
      const int half = begin + (end - begin) / 2;
      std::nth_element(items_.begin() + begin, items_.begin() + half, items_.begin() + end,
                       [&](const auto &x, const auto &y) { return middle(x)[axis] < middle(y)[axis]; });
      const int left = build(begin, half);
      const int right = build(half, end);
      nodes_[id].left = left;
      nodes_[id].right = right;
    }
    return id;
  }

  void visit(int id, const Vec &p, double &best, int &at) const {
    const Node &node = nodes_[id];
    if (node.left < 0) {
      for (int i = node.begin; i < node.end; ++i) {
        const auto &t = items_[i];
        const double d =
            (closest_on_triangle(p, points_[t[0]], points_[t[1]], points_[t[2]]) - p).squaredNorm();
        if (d < best) {
          best = d;
          at = i;
        }
      }
      return;
    }
    int first = node.left, second = node.right;
    double d1 = nodes_[first].box.squaredExteriorDistance(p);
    double d2 = nodes_[second].box.squaredExteriorDistance(p);
    if (d2 < d1) {
      std::swap(first, second);
      std::swap(d1, d2);
    }
    if (d1 < best)
      visit(first, p, best, at);
    if (d2 < best)
      visit(second, p, best, at);
  }

  const std::vector<Vec> &points_;
  std::vector<std::array<int, 3>> items_;
  std::vector<Node> nodes_;
};

// The sag of a chord `length` long on a curve of curvature `kappa`, with some
// room for uneven nodes. A chord so long that it cuts off a tenth of the radius
// no longer draws the curve, so the allowance stops there.
double allowed_sag(double length, double kappa) {
  return kappa > 0.0 ? std::min(1.5 * length * length * kappa / 8.0, 0.1 / kappa) : 0.0;
}

// The curvature of a face at the sample next to `p`.
double bend_near(const pg::CadFace &face, const Vec &p) {
  double nearest = std::numeric_limits<double>::infinity(), bend = 0.0;
  for (std::size_t i = 0; i < std::min(face.samples.size(), face.kappa_samples.size()); ++i)
    if (const double d = (face.samples[i] - p).squaredNorm(); d < nearest) {
      nearest = d;
      bend = face.kappa_samples[i];
    }
  return bend;
}

// Direction of a curve at its end `a`, from the next two samples `b` and `c`. The
// chord to `b` alone turns with the curve, which made a corner of the point where a
// full circle closes.
Vec direction_from(const Vec &a, const Vec &b, const Vec &c) {
  const Vec first = b - a, second = c - b;
  const double l1 = first.norm(), l2 = second.norm();
  if (l1 <= 0.0 || l2 <= 0.0 || (c - b).dot(first) <= 0.0)
    return first.normalized();
  return (first / l1 - (second / l2 - first / l1) * l1 / (l1 + l2)).normalized();
}

} // namespace

nlohmann::json cad_departure_json(const CadDeparture &d) {
  if (!d.measured)
    return {{"measured", false}};
  nlohmann::json out = {{"measured", true},
                        {"max_departure_mm", d.max_mm}, {"at_mm", d.point},
                        {"what", d.what},               {"corner_mm", d.corner_mm},
                        {"edge_mm", d.edge_mm},         {"face_mm", d.face_mm},
                        {"limit_mm", d.limit_mm},
                        {"matches_cad", !d.reportable()}};
  if (d.step_mm > 0.0) {
    out["step_mm"] = d.step_mm;
    out["step_kept_below_mm"] = d.step_kept_below_mm;
  }
  if (d.reportable())
    out["warning"] = cad_departure_warning(d);
  return out;
}

std::string cad_departure_warning(const CadDeparture &d, const char *belongs) {
  if (!d.reportable())
    return {};
  char text[384];
  if (d.step_mm > 0.0) {
    // Rounded down, so that the size as printed keeps the step.
    const double unit = std::pow(10.0, std::floor(std::log10(d.step_kept_below_mm)) - 1.0);
    std::snprintf(text, sizeof(text),
                  "mesh_shape: the mesh leaves out a step of the part %.3g mm high near [%.4g, %.4g, "
                  "%.4g] mm, because it is far lower than an element. So %s to a slightly different "
                  "shape. An element size below %.3g mm keeps this step.",
                  d.step_mm, d.point[0], d.point[1], d.point[2], belongs,
                  unit * std::floor(d.step_kept_below_mm / unit + 1e-9));
    return text;
  }
  std::snprintf(text, sizeof(text),
                "mesh_shape: the mesh does not follow the CAD part everywhere. It is %.3g mm away "
                "from %s %s of the part near [%.4g, %.4g, %.4g] mm, so %s to a slightly "
                "different shape. Solve again with a smaller element size and compare.",
                d.max_mm, d.what == "edge" ? "an" : "a", d.what.c_str(), d.point[0], d.point[1],
                d.point[2], belongs);
  return text;
}

CadDeparture measure_cad_departure(const pg::CadModel &cad, const pg::CadTopology &topology,
                                   const MeshOut &mesh) {
  CadDeparture out;
  const int stride = mesh.nodes_per_elem;
  if (cad.empty() || topology.empty() || stride < 4 || mesh.tets.empty())
    return out;
  std::vector<Vec> points(mesh.points.size() / 3);
  for (std::size_t i = 0; i < points.size(); ++i)
    points[i] = {mesh.points[3 * i], mesh.points[3 * i + 1], mesh.points[3 * i + 2]};

  std::vector<std::array<int, 3>> faces;
  faces.reserve(mesh.tets.size() / stride * 4);
  static constexpr int kFace[4][3] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
  for (std::size_t e = 0; e + stride <= mesh.tets.size(); e += stride)
    for (const auto &f : kFace) {
      std::array<int, 3> key{mesh.tets[e + f[0]], mesh.tets[e + f[1]], mesh.tets[e + f[2]]};
      std::sort(key.begin(), key.end());
      faces.push_back(key);
    }
  std::sort(faces.begin(), faces.end());
  std::vector<std::array<int, 3>> skin, sides, nodes;
  for (std::size_t i = 0; i < faces.size();) {
    std::size_t next = i + 1;
    while (next < faces.size() && faces[next] == faces[i])
      ++next;
    if (next == i + 1)
      skin.push_back(faces[i]);
    i = next;
  }
  if (skin.empty())
    return out;
  for (const auto &[a, b, c] : skin) {
    sides.insert(sides.end(), {{a, b, b}, {b, c, c}, {a, c, c}});
    nodes.insert(nodes.end(), {{a, a, a}, {b, b, b}, {c, c, c}});
  }
  for (auto *list : {&sides, &nodes}) {
    std::sort(list->begin(), list->end());
    list->erase(std::unique(list->begin(), list->end()), list->end());
  }
  const std::vector<std::array<int, 3>> skin_nodes = nodes;
  const NearestTree on_node(points, std::move(nodes)), on_side(points, std::move(sides)),
      on_skin(points, std::move(skin));

  out.measured = true;
  out.limit_mm = 0.01 * mesh.char_len_mm;
  const auto record = [&](double off, const Vec &p, const char *what, double &worst) {
    worst = std::max(worst, off);
    if (off > out.max_mm) {
      out.max_mm = off;
      out.point = {p.x(), p.y(), p.z()};
      out.what = what;
    }
  };

  // Directions in which sharp edges leave each CAD vertex.
  std::map<std::uint32_t, std::vector<Vec>> leaving;
  for (const auto &edge : topology.edges) {
    if (edge.feature != pg::CadEdgeFeature::kSharp || edge.samples.size() < 2)
      continue;
    const auto &s = edge.samples;
    leaving[edge.v0].push_back(direction_from(s[0], s[1], s[std::min<std::size_t>(2, s.size() - 1)]));
    leaving[edge.v1].push_back(
        direction_from(s.back(), s[s.size() - 2], s[s.size() < 3 ? 0 : s.size() - 3]));
    for (std::size_t i = 0; i < s.size(); ++i) {
      const auto [d, side] = on_side.nearest(s[i]);
      const double kappa = i < edge.kappa_samples.size() ? edge.kappa_samples[i] : 0.0;
      record(d - allowed_sag(side, kappa), s[i], "edge", out.edge_mm);
    }
  }
  for (const auto &[id, ways] : leaving) {
    // Where one smooth edge runs on into the next there is no corner to keep.
    if (id >= topology.vertices.size() || ways.size() < 2 ||
        (ways.size() == 2 && ways[0].dot(ways[1]) < -0.985))
      continue;
    const Vec &p = topology.vertices[id].position;
    record(on_node.nearest(p).first, p, "corner", out.corner_mm);
  }

  // Whether a node of the mesh lies on a face of the part.
  std::map<std::pair<std::uint32_t, int>, bool> known;
  const auto lies_on = [&](std::uint32_t f, int node) {
    const auto [it, unknown] = known.try_emplace({f, node}, false);
    if (unknown) {
      const auto foot = pg::project_point_on_face(cad, f, points[node]);
      it->second = foot && foot->distance < 1e-3 * out.limit_mm;
    }
    return it->second;
  };
  constexpr std::size_t kSurfaceSamples = 20000;
  const auto samples =
      pg::sample_brep_surface(cad, std::max(kSurfaceSamples, 4 * topology.faces.size()));
  std::vector<double> kappa(topology.faces.size(), 0.0);
  for (std::size_t f = 0; f < kappa.size(); ++f)
    for (double k : topology.faces[f].kappa_samples)
      kappa[f] = std::max(kappa[f], k);
  for (std::size_t i = 0; i < samples.points.size(); ++i) {
    const auto [d, side] = on_skin.nearest(samples.points[i]);
    const std::uint32_t f = samples.face_ids[i];
    double off = d - allowed_sag(side, f < kappa.size() ? kappa[f] : 0.0);
    // A fillet that tapers bends a thousand times more at its thin end than at the other.
    if (off > out.limit_mm && f < topology.faces.size())
      off = std::min(off, d - allowed_sag(side, bend_near(topology.faces[f], samples.points[i])));
    // Across a thin wall the nearest facet can be one of the other side's, which bends the
    // other way. Those of the face itself count too.
    if (off > out.limit_mm && f < topology.faces.size() && kappa[f] > 0.0) {
      const double bend = bend_near(topology.faces[f], samples.points[i]);
      on_skin.each_within(samples.points[i],
                          out.limit_mm + allowed_sag(4.0 * mesh.char_len_mm, bend),
                          [&](const std::array<int, 3> &facet, double far, double longest) {
                            const double beyond = far - allowed_sag(longest, bend);
                            if (beyond < off && lies_on(f, facet[0]) && lies_on(f, facet[1]) &&
                                lies_on(f, facet[2]))
                              off = beyond;
                          });
    }
    // Between a curved rim and the element sides that cut across it, any face
    // is missing a sliver, a flat one too.
    if (off > out.limit_mm && f < topology.faces.size())
      for (const std::uint32_t e : topology.faces[f].edge_ids) {
        double bend = 0.0;
        for (double k : topology.edges[e].kappa_samples)
          bend = std::max(bend, k);
        const double sag = allowed_sag(side, bend);
        if (sag <= 0.0 || pg::edge_distance_lower_bound(cad, e, samples.points[i]) > sag)
          continue;
        const auto rim = pg::project_point_on_edge(cad, e, samples.points[i]);
        if (rim && rim->distance <= sag)
          off = std::min(off, d - sag);
      }
    record(off, samples.points[i], "face", out.face_mm);
  }

  // The other way round: every corner node of the mesh's skin belongs on the part. A dent
  // in the wall of a small hole is no longer than the sag allowed above, so only the nodes
  // at its bottom give it away. They get no such allowance.
  for (const auto &node : skin_nodes) {
    const Vec &p = points[node[0]];
    if (const auto foot = pg::project_point_on_surface(cad, p))
      record(foot->distance, p, "face", out.face_mm);
  }

  if (out.reportable()) {
    const Vec worst(out.point[0], out.point[1], out.point[2]);
    double nearest = std::numeric_limits<double>::infinity();
    for (const auto &step : mesh.left_out) {
      const auto foot = pg::project_point_on_face(cad, step.face, worst);
      if (!foot || foot->distance >= nearest || foot->distance > step.height_mm ||
          out.max_mm > 1.5 * step.height_mm)
        continue;
      nearest = foot->distance;
      out.step_mm = step.height_mm;
      out.step_kept_below_mm = step.kept_below_mm;
    }
  }
  return out;
}

} // namespace chudware::sim
