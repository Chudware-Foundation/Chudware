#include "sim/fixed_face_stress.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <utility>

#include <Eigen/Dense>

#include "sim/stress_field.h"

namespace chudware::sim {
namespace {

using Vec = Eigen::Vector3d;
using Tensor = StressTensor;

constexpr int kFaces[4][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 3, 1}, {1, 2, 3, 0}};  // last: opposite

double von_mises(const Tensor& s) {
    const double a = s[0] - s[1], b = s[1] - s[2], c = s[2] - s[0];
    return std::sqrt(0.5 * (a * a + b * b + c * c) + 3.0 * (s[3] * s[3] + s[4] * s[4] + s[5] * s[5]));
}

}  // namespace

FixedFaceStress fixed_face_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                  const std::vector<int>& fixed_nodes,
                                  const std::array<const std::vector<double>*, 6>& stress,
                                  const std::function<double(int)>& yield_of) {
    FixedFaceStress out;
    const std::size_t n_nodes = points.size() / 3;
    out.read.assign(n_nodes, 0);
    std::vector<std::uint8_t> fixed(n_nodes, 0);
    for (const int n : fixed_nodes) fixed[static_cast<std::size_t>(n)] = 1;

    // The fixed faces: triangles of the surface with every corner fixed.
    struct Triangle { std::array<int, 3> node; int opposite; int count; };
    std::map<std::array<int, 3>, Triangle> triangles;
    for (std::size_t e = 0; e < tets.size() / 10; ++e)
        for (const auto& f : kFaces) {
            const int* t = &tets[e * 10];
            const std::array<int, 3> corner{t[f[0]], t[f[1]], t[f[2]]};
            if (!fixed[static_cast<std::size_t>(corner[0])] || !fixed[static_cast<std::size_t>(corner[1])] ||
                !fixed[static_cast<std::size_t>(corner[2])])
                continue;
            std::array<int, 3> key = corner;
            std::sort(key.begin(), key.end());
            ++triangles.try_emplace(key, Triangle{corner, t[f[3]], 0}).first->second.count;
        }

    StressField field(points, tets, stress);
    std::vector<int> patch_of(n_nodes);
    std::iota(patch_of.begin(), patch_of.end(), 0);
    std::map<std::pair<int, int>, int> edges;
    std::map<int, Vec> inward;  // corner node: summed normals into the part
    for (const auto& [key, t] : triangles) {
        if (t.count != 1) continue;
        const Vec a = field.at(t.node[0]);
        Vec normal = 0.5 * (field.at(t.node[1]) - a).cross(field.at(t.node[2]) - a);
        if (normal.dot(field.at(t.opposite) - a) < 0.0) normal = -normal;
        for (int c = 0; c < 3; ++c) {
            inward.try_emplace(t.node[static_cast<std::size_t>(c)], Vec::Zero()).first->second += normal;
            patch_of[static_cast<std::size_t>(tree_root(patch_of, key[static_cast<std::size_t>(c)]))] = tree_root(patch_of, key[0]);
        }
        ++edges[{key[0], key[1]}];
        ++edges[{key[1], key[2]}];
        ++edges[{key[0], key[2]}];
    }

    struct Patch { double area = 0.0, rim = 0.0, length = 0.0; int edges = 0; std::vector<int> nodes; };
    std::map<int, Patch> patches;
    for (const auto& [key, t] : triangles)
        if (t.count == 1)
            patches[tree_root(patch_of, key[0])].area +=
                0.5 * (field.at(key[1]) - field.at(key[0])).cross(field.at(key[2]) - field.at(key[0])).norm();
    for (const auto& [edge, count] : edges) {
        Patch& patch = patches[tree_root(patch_of, edge.first)];
        const double length = (field.at(edge.second) - field.at(edge.first)).norm();
        patch.length += length;
        ++patch.edges;
        if (count == 1) patch.rim += length;
    }
    for (const auto& [n, normal] : inward) patches[tree_root(patch_of, n)].nodes.push_back(n);

    for (const auto& [name, patch] : patches) {
        // Two element sizes is where the clamp's own error ends. Where the elements are fine, that
        // is still inside the zone the clamp disturbs, and the value would grow with every finer
        // mesh. So the wall sets the smallest distances: 0.4 and 1.0 of a plate's thickness, and
        // 0.4 and 1.0 of a square or round section, as the codes have it.
        const double h = patch.length / patch.edges;
        const double wall = patch.rim > 0.0 ? 2.0 * patch.area / patch.rim : 0.0;
        const std::array<std::pair<double, double>, 2> reads{
            {{std::max(2.0 * h, 0.4 * wall), std::max(4.0 * h, wall)},
             {std::max(2.0 * h, 0.8 * wall), std::max(4.0 * h, 2.0 * wall)}}};
        Vec low = Vec::Constant(1e300), high = -low;
        for (const int n : patch.nodes) {
            low = low.cwiseMin(field.at(n));
            high = high.cwiseMax(field.at(n));
        }
        const Vec reach = Vec::Constant(2.0 * reads[1].second);  // see `third` below
        field.open(low - reach, high + reach);
        bool any = false;
        for (const int n : patch.nodes) {
            const Vec normal = inward.at(n);
            if (!(normal.norm() > 0.0)) continue;
            const Vec along = normal.normalized(), from = field.at(n);
            const double yield = yield_of(n);
            double clear = 0.0;  // the line is known to stay in the part this far
            for (std::size_t k = 0; k < reads.size(); ++k) {
                const auto [near, far] = reads[k];
                if (k > 0 && far <= reads[0].second) break;
                Tensor s, near_stress, far_stress;
                bool inside = field.read(from + near * along, n, near_stress) &&
                              field.read(from + far * along, n, far_stress);
                for (; inside && clear + h < far; clear += h) inside = field.read(from + (clear + h) * along, n, s);
                if (!inside) break;
                any = true;
                const Tensor at_face = near_stress + (near_stress - far_stress) * (near / (far - near));
                const double here = von_mises(at_face);
                out.tension_mpa = std::max(out.tension_mpa, tension_of(at_face, here));
                if (here > out.von_mises_mpa) {
                    out.von_mises_mpa = here;
                    out.node = n;
                    out.error_gain = 1.0 + 2.0 * near / (far - near);
                    out.too_coarse = wall > 0.0 && h > wall;
                    const double third = 2.0 * far;
                    Tensor third_stress;
                    bool long_enough = field.read(from + third * along, n, third_stress);
                    for (double d = clear + h; long_enough && d < third; d += h) long_enough = field.read(from + d * along, n, s);
                    out.curve = 1.0;
                    if (long_enough) {
                        const Tensor curved = near_stress * (far * third / ((far - near) * (third - near))) -
                                              far_stress * (near * third / ((far - near) * (third - far))) +
                                              third_stress * (near * far / ((third - near) * (third - far)));
                        // Straight bars came out up to 2.1 % apart by the scatter of the field alone.
                        if (const double more = von_mises(curved) / std::max(here, 1e-9); more > 1.025) out.curve = more;
                    }
                }
                if (yield > 0.0) out.min_fos = std::min(out.min_fos, yield / std::max(here, 1e-9));
            }
        }
        if (any)
            for (const int n : patch.nodes) out.read[static_cast<std::size_t>(n)] = 1;
    }
    for (std::size_t e = 0; e < tets.size() / 10; ++e)
        for (int m = 0; m < 6; ++m) {
            const auto middle = static_cast<std::size_t>(field.node(e, 4 + m));
            if (fixed[middle] && out.read[static_cast<std::size_t>(field.node(e, kTetMiddle[m][0]))] &&
                out.read[static_cast<std::size_t>(field.node(e, kTetMiddle[m][1]))])
                out.read[middle] = 1;
        }
    return out;
}

bool clamp_was_read(const std::vector<double>& points, const std::vector<int>& fixed_nodes,
                    const std::vector<std::uint8_t>& read, std::size_t node, double edge_mm, int& nearest) {
    double best = -1.0, best_read = -1.0;
    nearest = -1;
    for (const int fixed : fixed_nodes) {
        const std::size_t f = static_cast<std::size_t>(fixed);
        if (3 * f + 2 >= points.size() || 3 * node + 2 >= points.size()) continue;
        const double d = std::hypot(points[3 * node] - points[3 * f], points[3 * node + 1] - points[3 * f + 1],
                                    points[3 * node + 2] - points[3 * f + 2]);
        if (nearest < 0 || d < best) best = d, nearest = fixed;
        if (f < read.size() && read[f] && (best_read < 0.0 || d < best_read)) best_read = d;
    }
    return best_read >= 0.0 && best_read <= best + edge_mm;
}

namespace {

constexpr double kUnread = std::numeric_limits<double>::infinity(), kFar = -1.0;

// Per node, the highest stress of the fixed nodes near it.
std::vector<double> face_stress_near(const std::vector<int>& tets, const std::vector<double>& von_mises,
                                     const std::vector<int>& fixed_nodes, const FixedFaceStress& at_face) {
    std::vector<double> face(von_mises.size(), kFar);
    for (const int n : fixed_nodes) {
        const auto i = static_cast<std::size_t>(n);
        face[i] = at_face.read[i] ? von_mises[i] : kUnread;
    }
    for (int row = 0; row < 2; ++row) {
        const std::vector<double> before = face;
        for (std::size_t e = 0; e < tets.size() / 10; ++e) {
            double near_it = kFar;
            for (std::size_t j = 0; j < 10; ++j) near_it = std::max(near_it, before[static_cast<std::size_t>(tets[10 * e + j])]);
            if (near_it == kFar) continue;
            for (std::size_t j = 0; j < 10; ++j) {
                double& at = face[static_cast<std::size_t>(tets[10 * e + j])];
                at = std::max(at, near_it);
            }
        }
    }
    return face;
}

}  // namespace

int stressed_beside_clamp(const std::vector<int>& tets, const std::vector<double>& von_mises,
                          const std::vector<int>& fixed_nodes, const std::vector<std::uint8_t>& counted,
                          const FixedFaceStress& at_face) {
    // At the edge of a plain clamp the averaged stress of the next node came out up to 1.24 times that of the face.
    constexpr double kWellAbove = 1.3;
    int most = -1;
    if (at_face.node < 0 || !(at_face.von_mises_mpa > 0.0)) return most;
    const std::vector<double> face = face_stress_near(tets, von_mises, fixed_nodes, at_face);
    for (std::size_t i = 0; i < face.size(); ++i)
        if (!counted[i] && face[i] != kFar && von_mises[i] > kWellAbove * face[i] &&
            (most < 0 || von_mises[i] > von_mises[static_cast<std::size_t>(most)]))
            most = static_cast<int>(i);
    return most;
}

ClampShares clamp_shares(const std::vector<int>& tets, const std::vector<double>& von_mises,
                         const std::vector<int>& fixed_nodes, const std::vector<std::uint8_t>& counted,
                         const FixedFaceStress& at_face) {
    ClampShares out;
    if (at_face.node < 0 || !(at_face.von_mises_mpa > 0.0)) return out;
    const double there = von_mises[static_cast<std::size_t>(at_face.node)];
    if (there > 0.0 && at_face.von_mises_mpa > *std::max_element(von_mises.begin(), von_mises.end()))
        return {{at_face.node}, {at_face.von_mises_mpa / there}};
    const std::vector<double> face = face_stress_near(tets, von_mises, fixed_nodes, at_face);
    for (std::size_t i = 0; i < face.size(); ++i) {
        if (counted[i] || face[i] == kFar || face[i] == kUnread) continue;
        if (von_mises[i] <= at_face.von_mises_mpa || von_mises[i] > face[i]) continue;
        out.nodes.push_back(static_cast<int>(i));
        out.shares.push_back(at_face.von_mises_mpa / von_mises[i]);
    }
    return out;
}

}  // namespace chudware::sim
