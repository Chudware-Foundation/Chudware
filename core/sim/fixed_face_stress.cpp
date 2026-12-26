#include "sim/fixed_face_stress.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <unordered_map>
#include <utility>

#include <Eigen/Dense>

namespace chudware::sim {
namespace {

using Vec = Eigen::Vector3d;
using Tensor = Eigen::Matrix<double, 6, 1>;

constexpr int kFaces[4][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 3, 1}, {1, 2, 3, 0}};  // last: opposite
constexpr int kMid[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
// Straight elements cut the arc of a curved wall, so a line along that wall runs just outside them.
constexpr double kOutside = -0.15;

double von_mises(const Tensor& s) {
    const double a = s[0] - s[1], b = s[1] - s[2], c = s[2] - s[0];
    return std::sqrt(0.5 * (a * a + b * b + c * c) + 3.0 * (s[3] * s[3] + s[4] * s[4] + s[5] * s[5]));
}

int root(std::vector<int>& parent, int i) {
    while (parent[static_cast<std::size_t>(i)] != i)
        i = parent[static_cast<std::size_t>(i)] = parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(i)])];
    return i;
}

class Field {
public:
    Field(const std::vector<double>& points, const std::vector<int>& tets,
          const std::array<const std::vector<double>*, 6>& stress)
        : points_(points), tets_(tets), stress_(stress), body_(points.size() / 3) {
        std::iota(body_.begin(), body_.end(), 0);
        for (std::size_t e = 0; e < tets.size() / 10; ++e)
            for (int c = 1; c < 4; ++c)
                body_[static_cast<std::size_t>(root(body_, node(e, c)))] = root(body_, node(e, 0));
    }

    int node(std::size_t e, int c) const { return tets_[e * 10 + static_cast<std::size_t>(c)]; }
    Vec at(int n) const { return Eigen::Map<const Vec>(&points_[static_cast<std::size_t>(n) * 3]); }

    // Sorts the elements that reach into the box into cells.
    void open(const Vec& low, const Vec& high) {
        cells_.clear();
        std::vector<std::size_t> inside;
        double mean = 0.0, largest = 0.0;
        for (std::size_t e = 0; e < tets_.size() / 10; ++e) {
            const auto [a, b] = box(e);
            if ((a.array() > high.array()).any() || (b.array() < low.array()).any()) continue;
            inside.push_back(e);
            const double size = (b - a).maxCoeff();
            mean += size;
            largest = std::max(largest, size);
        }
        if (inside.empty()) return;
        cell_ = std::max(mean / static_cast<double>(inside.size()), largest / 8.0);
        for (const std::size_t e : inside) {
            const auto [a, b] = box(e);
            const auto i = cell(a), j = cell(b);
            for (auto x = i[0]; x <= j[0]; ++x)
                for (auto y = i[1]; y <= j[1]; ++y)
                    for (auto z = i[2]; z <= j[2]; ++z) cells_[{x, y, z}].push_back(e);
        }
    }

    // The stress at a point of the body that node `of` belongs to. False outside that body.
    bool read(const Vec& p, int of, Tensor& out) {
        const auto found = cells_.find(cell(p));
        if (found == cells_.end()) return false;
        const int body = root(body_, of);
        double best = kOutside;
        std::size_t element = 0;
        Eigen::Vector4d l = Eigen::Vector4d::Zero();
        for (const std::size_t e : found->second) {
            if (root(body_, node(e, 0)) != body) continue;
            const Vec a = at(node(e, 0));
            Eigen::Matrix3d m;
            for (int c = 1; c < 4; ++c) m.col(c - 1) = at(node(e, c)) - a;
            const Vec x = m.inverse() * (p - a);
            const Eigen::Vector4d here(1.0 - x.sum(), x[0], x[1], x[2]);
            if (!(here.minCoeff() > best)) continue;
            best = here.minCoeff();
            element = e;
            l = here;
        }
        if (!(best > kOutside)) return false;
        out.setZero();
        const auto add = [&](int c, double weight) {
            for (int k = 0; k < 6; ++k)
                out[k] += weight * (*stress_[static_cast<std::size_t>(k)])[static_cast<std::size_t>(node(element, c))];
        };
        for (int c = 0; c < 4; ++c) add(c, l[c] * (2.0 * l[c] - 1.0));
        for (int m = 0; m < 6; ++m) add(4 + m, 4.0 * l[kMid[m][0]] * l[kMid[m][1]]);
        return true;
    }

private:
    using Cell = std::array<long long, 3>;
    struct Hash {
        std::size_t operator()(const Cell& c) const {
            return static_cast<std::size_t>(c[0] * 73856093LL ^ c[1] * 19349663LL ^ c[2] * 83492791LL);
        }
    };

    Cell cell(const Vec& p) const {
        return {static_cast<long long>(std::floor(p[0] / cell_)), static_cast<long long>(std::floor(p[1] / cell_)),
                static_cast<long long>(std::floor(p[2] / cell_))};
    }
    std::pair<Vec, Vec> box(std::size_t e) const {
        Vec a = at(node(e, 0)), b = a;
        for (int c = 1; c < 4; ++c) {
            a = a.cwiseMin(at(node(e, c)));
            b = b.cwiseMax(at(node(e, c)));
        }
        const Vec room = Vec::Constant(-kOutside * (b - a).maxCoeff());  // for points just outside
        return {a - room, b + room};
    }

    const std::vector<double>& points_;
    const std::vector<int>& tets_;
    const std::array<const std::vector<double>*, 6>& stress_;
    std::vector<int> body_;
    double cell_ = 1.0;
    std::unordered_map<Cell, std::vector<std::size_t>, Hash> cells_;
};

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

    Field field(points, tets, stress);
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
            patch_of[static_cast<std::size_t>(root(patch_of, key[static_cast<std::size_t>(c)]))] = root(patch_of, key[0]);
        }
        ++edges[{key[0], key[1]}];
        ++edges[{key[1], key[2]}];
        ++edges[{key[0], key[2]}];
    }

    struct Patch { double area = 0.0, rim = 0.0, length = 0.0; int edges = 0; std::vector<int> nodes; };
    std::map<int, Patch> patches;
    for (const auto& [key, t] : triangles)
        if (t.count == 1)
            patches[root(patch_of, key[0])].area +=
                0.5 * (field.at(key[1]) - field.at(key[0])).cross(field.at(key[2]) - field.at(key[0])).norm();
    for (const auto& [edge, count] : edges) {
        Patch& patch = patches[root(patch_of, edge.first)];
        const double length = (field.at(edge.second) - field.at(edge.first)).norm();
        patch.length += length;
        ++patch.edges;
        if (count == 1) patch.rim += length;
    }
    for (const auto& [n, normal] : inward) patches[root(patch_of, n)].nodes.push_back(n);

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
        const Vec reach = Vec::Constant(reads[1].second);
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
                const double here = von_mises(near_stress + (near_stress - far_stress) * (near / (far - near)));
                if (here > out.von_mises_mpa) {
                    out.von_mises_mpa = here;
                    out.node = n;
                    out.error_gain = 1.0 + 2.0 * near / (far - near);
                    out.too_coarse = wall > 0.0 && h > wall;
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
            if (fixed[middle] && out.read[static_cast<std::size_t>(field.node(e, kMid[m][0]))] &&
                out.read[static_cast<std::size_t>(field.node(e, kMid[m][1]))])
                out.read[middle] = 1;
        }
    return out;
}

ClampShares clamp_shares(const std::vector<int>& tets, const std::vector<double>& von_mises,
                         const std::vector<int>& fixed_nodes, const std::vector<std::uint8_t>& counted,
                         const FixedFaceStress& at_face) {
    ClampShares out;
    if (at_face.node < 0 || !(at_face.von_mises_mpa > 0.0)) return out;
    constexpr double kUnread = std::numeric_limits<double>::infinity(), kFar = -1.0;
    std::vector<double> face(von_mises.size(), kFar);  // the highest stress of the fixed nodes near a node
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
    for (std::size_t i = 0; i < face.size(); ++i) {
        if (counted[i] || face[i] == kFar || face[i] == kUnread) continue;
        if (von_mises[i] <= at_face.von_mises_mpa || von_mises[i] > face[i]) continue;
        out.nodes.push_back(static_cast<int>(i));
        out.shares.push_back(at_face.von_mises_mpa / von_mises[i]);
    }
    return out;
}

}  // namespace chudware::sim
