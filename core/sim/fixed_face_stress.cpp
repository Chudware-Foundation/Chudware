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

// The fixed faces of one patch and the force of the clamp on their nodes. The field near a clamp is poor, and the bending of
// a tube dies out before it gets good, but the forces are nearly exact on any mesh. So the pull across the face at a point of
// its edge is that of the evenly rising pull with the same force and moment, over a window about as wide to either side as the
// wall is thick. A face no longer than that counts as a whole, as in beam theory, and there the pull may also rise along the edge.
struct ClampPatch {
    struct Face { std::array<int, 6> node; Vec normal; double area; };  // corners, then the middles of 01, 12, 20
    struct Rim { int a, b; Vec across, normal; };                       // `across`: from the edge into the face
    std::vector<Face> faces;
    std::vector<Rim> rim;
};

// How wide the face is across from `p`: up to the next edge of it, 0 if there is none.
double width_from(const StressField& field, const ClampPatch& patch, const ClampPatch::Rim& edge, const Vec& p, double h) {
    const Vec beside = edge.normal.cross(edge.across);
    double width = 0.0;
    for (const auto& other : patch.rim) {
        const Vec a = field.at(other.a) - p, b = field.at(other.b) - p;
        const double u = a.dot(beside), v = b.dot(beside);
        if ((u > 0.0) == (v > 0.0)) continue;
        const Vec at = a + (b - a) * (u / (u - v));
        const double across = at.dot(edge.across);
        if (across > 1e-3 * h && std::abs(at.dot(edge.normal)) < 0.5 * across && (width == 0.0 || across < width)) width = across;
    }
    return width;
}

// The pull along the normal at `p`, false where the window cuts through the face.
bool clamp_force_stress(const StressField& field, const ClampPatch& patch, const ClampPatch::Rim& edge, const Vec& p, double width,
                        double half, const std::vector<double>& force, double& pull, bool& whole) {
    static constexpr double kA = 0.445948490915965, kB = 0.091576213509771, kWa = 0.223381589678011, kWb = 0.109951743655322;
    static constexpr double kPoints[6][3] = {{kA, 1 - 2 * kA, kWa}, {1 - 2 * kA, kA, kWa}, {kA, kA, kWa},
                                             {kB, 1 - 2 * kB, kWb}, {1 - 2 * kB, kB, kWb}, {kB, kB, kWb}};
    const Vec beside = edge.normal.cross(edge.across);
    whole = std::all_of(patch.faces.begin(), patch.faces.end(), [&](const ClampPatch::Face& face) {
        return std::all_of(face.node.begin(), face.node.end(), [&](int n) { return std::abs((field.at(n) - p).dot(beside)) < 1.5 * width; });
    });
    const auto window = [&](const Vec& at) {
        if (whole) return 1.0;
        const double x = at.dot(beside) / half;
        return std::abs(x) < 1.0 ? (1.0 - x * x) * (1.0 - x * x) : 0.0;
    };
    Eigen::Matrix3d m = Eigen::Matrix3d::Zero();
    std::map<int, std::uint8_t> used, left_out;
    for (const auto& face : patch.faces) {
        std::array<Vec, 6> at;
        std::array<double, 6> g{};
        bool in = false, ours = face.normal.dot(edge.normal) > 0.7;
        for (std::size_t i = 0; i < 6; ++i) {
            at[i] = field.at(face.node[i]) - p;
            g[i] = window(at[i]);
            in = in || g[i] > 0.0;
            const double across = at[i].dot(edge.across) / width;
            ours = ours && across > -0.3 && across < 1.3;
        }
        if (!in) continue;
        for (std::size_t i = 0; i < 6; ++i)
            if (g[i] > 0.0) (ours ? used : left_out)[face.node[i]] = 1;
        if (!ours) continue;
        for (const auto& q : kPoints) {
            const double a = q[0], b = q[1], c = 1.0 - a - b;
            const std::array<double, 6> n{a * (2 * a - 1), b * (2 * b - 1), c * (2 * c - 1), 4 * a * b, 4 * b * c, 4 * c * a};
            Eigen::Vector3d row = Eigen::Vector3d::Zero();
            Vec here = Vec::Zero();
            for (std::size_t i = 0; i < 6; ++i) {
                row += n[i] * g[i] * Eigen::Vector3d(1.0, at[i].dot(edge.across) / width, at[i].dot(beside) / half);
                here += n[i] * at[i];
            }
            m += q[2] * face.area * row * Eigen::RowVector3d(1.0, here.dot(edge.across) / width, here.dot(beside) / half);
        }
    }
    Eigen::Vector3d sums = Eigen::Vector3d::Zero();
    for (const auto& [node, one] : used) {
        if (left_out.count(node)) return false;
        const Vec at = field.at(node) - p, f = Vec::Map(&force[3 * static_cast<std::size_t>(node)]);
        // The clamp pulls the part outward where the part is in tension.
        sums -= window(at) * f.dot(edge.normal) * Eigen::Vector3d(1.0, at.dot(edge.across) / width, at.dot(beside) / half);
    }
    if (!(m(0, 0) > 0.0)) return false;
    if (!whole) {  // no slope along the edge: near the end of an edge it would run far past the pull there
        m.row(2).setZero();
        m.col(2).setZero();
        m(2, 2) = m(0, 0);
        sums(2) = 0.0;
    }
    const Eigen::JacobiSVD<Eigen::Matrix3d> svd(m / m(0, 0), Eigen::ComputeFullU | Eigen::ComputeFullV);
    if (svd.singularValues()(2) < 3e-3) return false;
    pull = svd.solve(Eigen::Vector3d(sums / m(0, 0)))(0);
    return std::isfinite(pull);
}

}  // namespace

double peak_error_percent(const std::vector<double>& points, const std::function<bool(std::size_t)>& counts,
                          const std::function<double(std::size_t)>& stress, const std::function<double(std::size_t)>& scatter,
                          const HeldPeak& held) {
    const std::size_t n = points.size() / 3;
    double peak = 0.0, squares = 0.0;
    std::size_t high = 0;
    for (std::size_t i = 0; i < n; ++i)
        if (counts(i)) peak = std::max(peak, stress(i));
    for (std::size_t i = 0; i < n; ++i) {
        if (!counts(i) || stress(i) < 0.9 * peak) continue;
        if (const double s = scatter(i); std::isfinite(s)) squares += s * s, ++high;
    }
    if (high == 0 || !(peak > 0.0)) return std::nan("");
    const double error = 100.0 * std::sqrt(squares / static_cast<double>(high)) / peak;
    if (!(held.mpa > peak)) return error;
    // The scatter in the two rows beside the face is that of the clamp.
    double read = error, all = 0.0, often = 0.0, there = 0.0;
    for (const auto& [node, times] : held.from) {
        const auto i = static_cast<std::size_t>(node);
        all += times;
        if (const double s = scatter(i); counts(i) && std::isfinite(s)) often += times, there += times * s * s;
    }
    if (often > 0.0) read = 100.0 * all * std::sqrt(there / often) / held.mpa;
    constexpr double kReadingAtFace = 5.0;
    // Half of what the curve added counts as uncertain.
    const double at_face = read + kReadingAtFace + 50.0 * (held.curve - 1.0) + held.forces_error_percent;
    return std::max(at_face, 100.0 * (peak * (1.0 + 0.01 * error) / held.mpa - 1.0));  // the peak elsewhere can be the higher one
}

FixedFaceStress fixed_face_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                  const std::vector<int>& fixed_nodes,
                                  const std::array<const std::vector<double>*, 6>& stress,
                                  const std::function<double(int)>& yield_of,
                                  const std::vector<double>& held_force,
                                  const std::function<double(int)>& poisson_of) {
    FixedFaceStress out;
    const std::size_t n_nodes = points.size() / 3;
    out.read.assign(n_nodes, 0);
    std::vector<std::uint8_t> fixed(n_nodes, 0);
    for (const int n : fixed_nodes) fixed[static_cast<std::size_t>(n)] = 1;

    // The fixed faces: triangles of the surface with every corner fixed.
    struct Triangle { std::array<int, 3> node; int opposite; int count; std::array<int, 3> middle; };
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
            const auto between = [&](int a, int b) {
                for (int m = 0; m < 6; ++m)
                    if ((kTetMiddle[m][0] == a && kTetMiddle[m][1] == b) || (kTetMiddle[m][0] == b && kTetMiddle[m][1] == a)) return t[4 + m];
                return -1;
            };
            ++triangles.try_emplace(key, Triangle{corner, t[f[3]], 0, {between(f[0], f[1]), between(f[1], f[2]), between(f[2], f[0])}})
                  .first->second.count;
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
    std::map<int, ClampPatch> clamps;
    if (held_force.size() == points.size())
        for (const auto& [key, t] : triangles) {
            if (t.count != 1) continue;
            ClampPatch& clamp = clamps[tree_root(patch_of, key[0])];
            const Vec a = field.at(t.node[0]);
            Vec normal = (field.at(t.node[1]) - a).cross(field.at(t.node[2]) - a);
            const double twice = normal.norm();
            if (!(twice > 0.0)) continue;
            normal *= (normal.dot(field.at(t.opposite) - a) < 0.0 ? -1.0 : 1.0) / twice;
            clamp.faces.push_back({{t.node[0], t.node[1], t.node[2], t.middle[0], t.middle[1], t.middle[2]}, normal, 0.5 * twice});
            for (std::size_t c = 0; c < 3; ++c) {
                const int from = t.node[c], to = t.node[(c + 1) % 3];
                if (edges[{std::min(from, to), std::max(from, to)}] != 1) continue;
                const Vec along = (field.at(to) - field.at(from)).normalized();
                Vec across = normal.cross(along);
                if (across.dot(field.at(t.node[(c + 2) % 3]) - field.at(from)) < 0.0) across = -across;
                clamp.rim.push_back({from, to, across, normal});
            }
        }

    // A line that leads into metal which something else stresses, such as a bolt, carries that stress back to the face. The
    // nodes near the clamp show that it is not there: a clamp makes them read too much rather than too little.
    std::vector<double> nearby(n_nodes, 0.0);  // the highest stress within two elements of each node
    for (std::size_t i = 0; i < n_nodes; ++i) {
        Tensor s;
        for (std::size_t k = 0; k < 6; ++k) s(static_cast<Eigen::Index>(k)) = (*stress[k])[i];
        nearby[i] = von_mises(s);
    }
    for (int row = 0; row < 2; ++row) {
        const std::vector<double> before = nearby;
        for (std::size_t e = 0; e < tets.size() / 10; ++e) {
            double most = 0.0;
            for (std::size_t j = 0; j < 10; ++j) most = std::max(most, before[static_cast<std::size_t>(tets[10 * e + j])]);
            for (std::size_t j = 0; j < 10; ++j) {
                double& at = nearby[static_cast<std::size_t>(tets[10 * e + j])];
                at = std::max(at, most);
            }
        }
    }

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
        std::map<int, std::pair<Tensor, double>> read_at;  // the higher of the readings at a node, and its von Mises stress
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
                Tensor at_face = near_stress + (near_stress - far_stress) * (near / (far - near));
                double here = von_mises(at_face);
                const double most = nearby[static_cast<std::size_t>(n)];
                const bool astray = here > 1.2 * most;  // the limit of believed_at_face, for this place
                if (astray) at_face *= most / here, here = most;
                out.tension_mpa = std::max(out.tension_mpa, tension_of(at_face, here));
                if (const auto [it, added] = read_at.try_emplace(n, at_face, here); !added && here > it->second.second) it->second = {at_face, here};
                if (here > out.von_mises_mpa) {
                    out.von_mises_mpa = here;
                    out.node = n;
                    out.astray = astray;
                    out.from.clear();
                    Vec::Map(out.nearer.data()) = from + near * along;
                    for (const auto& [depth, counts] : {std::pair{near, far / (far - near)}, std::pair{far, near / (far - near)}}) {
                        NodeShares shares;
                        field.read(from + depth * along, n, shares);
                        double all = 0.0;
                        for (const auto& [at, share] : shares) all += std::abs(share);
                        for (const auto& [at, share] : shares) out.from.emplace_back(at, counts * std::abs(share) / all);
                    }
                    out.too_coarse = wall > 0.0 && h > wall;
                    const double third = 2.0 * far;
                    Tensor third_stress;
                    bool long_enough = field.read(from + third * along, n, third_stress);
                    for (double d = clear + h; long_enough && d < third; d += h) long_enough = field.read(from + d * along, n, s);
                    out.curve = 1.0;
                    if (long_enough && !astray) {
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
        double highest = 0.0;
        for (const auto& [n, of] : read_at) highest = std::max(highest, of.second);
        if (const auto clamp = clamps.find(name); clamp != clamps.end())
            for (const auto& edge : clamp->second.rim)
                for (const int n : {edge.a, edge.b}) {
                    const auto it = read_at.find(n);
                    if (it == read_at.end() || it->second.second < 0.5 * highest) continue;
                    const auto& [tensor, here] = it->second;
                    // The forces give the pull across the face.
                    const Vec& c = edge.normal;
                    const double across = tensor[0] * c.x() * c.x() + tensor[1] * c.y() * c.y() + tensor[2] * c.z() * c.z() +
                                          2.0 * (tensor[3] * c.x() * c.y() + tensor[4] * c.y() * c.z() + tensor[5] * c.x() * c.z());
                    if (std::abs(across) < 0.7 * here) continue;
                    const double width = width_from(field, clamp->second, edge, field.at(n), h);
                    if (!(width > 0.0)) continue;
                    const double half = std::max(width, 1.5 * h);
                    double pull = 0.0;
                    bool whole = false;
                    if (!clamp_force_stress(field, clamp->second, edge, field.at(n), width, half, held_force, pull, whole) &&
                        !clamp_force_stress(field, clamp->second, edge, field.at(n), width, std::max(0.5 * width, 1.5 * h), held_force, pull, whole))
                        continue;
                    const double share = pull / across;
                    if (!(share > 0.0)) continue;
                    Tensor s = share * tensor;
                    if (whole || poisson_of) {
                        // The edge is free on its other side, so beside the pull and the shear there is only stress along the
                        // edge: none in a bar, and in a wall what keeps a long edge from getting shorter or longer.
                        const Vec d = c.cross(edge.across);
                        const double along = whole ? 0.0 : poisson_of(n) * pull;
                        const Vec shear = Vec(tensor[0] * c.x() + tensor[3] * c.y() + tensor[5] * c.z(),
                                              tensor[3] * c.x() + tensor[1] * c.y() + tensor[4] * c.z(),
                                              tensor[5] * c.x() + tensor[4] * c.y() + tensor[2] * c.z()) - across * c;
                        const Eigen::Matrix3d m = pull * c * c.transpose() + along * d * d.transpose() + c * shear.transpose() + shear * c.transpose();
                        s << m(0, 0), m(1, 1), m(2, 2), m(0, 1), m(1, 2), m(0, 2);
                    }
                    const double stress = von_mises(s), yield = yield_of(n);
                    if (yield > 0.0) out.forces_min_fos = std::min(out.forces_min_fos, yield / std::max(stress, 1e-9));
                    out.forces_tension_mpa = std::max(out.forces_tension_mpa, tension_of(s, stress));
                    if (stress > out.forces_mpa) {
                        out.forces_mpa = stress;
                        out.forces_node = n;
                        out.forces_error_percent = std::clamp(10.0 * h / width - 5.0, 0.0, 15.0);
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
