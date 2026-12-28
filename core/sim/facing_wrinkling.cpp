#include "sim/facing_wrinkling.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

#include <Eigen/Dense>

namespace chudware::sim {
namespace {

using Eigen::Vector3d;
using Matrix6 = Eigen::Matrix<double, 6, 6>;
using Six = Eigen::Matrix<double, 6, 1>;

Six pair(const Vector3d& a, const Vector3d& b) {  // the stress a b' + b a', halved when they are the same
    const double half = (a - b).norm() < 1e-12 ? 0.5 : 1.0;
    Six s;
    s << 2 * a.x() * b.x(), 2 * a.y() * b.y(), 2 * a.z() * b.z(), a.x() * b.y() + a.y() * b.x(), a.y() * b.z() + a.z() * b.y(),
        a.x() * b.z() + a.z() * b.x();
    return half * s;
}

Matrix6 compliance(const SandwichPart& part) {
    return Eigen::Map<const Eigen::Matrix<double, 6, 6, Eigen::RowMajor>>(part.stiffness.data()).inverse();
}
double modulus(const Matrix6& s, const Vector3d& along) { return 1.0 / pair(along, along).dot(s * pair(along, along)); }
double shear(const Matrix6& s, const Vector3d& a, const Vector3d& b) { return 1.0 / pair(a, b).dot(s * pair(a, b)); }

// Two directions in the plane, the first along the material's own where that lies in it.
std::array<Vector3d, 2> in_plane(const SandwichPart& part, const Vector3d& normal) {
    Vector3d one = part.first - part.first.dot(normal) * normal;
    if (one.norm() < 0.1) one = normal.unitOrthogonal();
    one.normalize();
    return {one, normal.cross(one)};
}

struct Plate {
    Vector3d normal;
    double from = 0.0, to = 0.0;  // along the normal
    double area = 0.0;
};

Vector3d point(const std::vector<double>& points, int node) { return Eigen::Map<const Vector3d>(&points[3 * static_cast<std::size_t>(node)]); }

// A plate of one thickness: its outside is two parallel planes and an edge square to them.
std::optional<Plate> flat_plate(const SandwichPart& part, const std::vector<double>& points, const std::vector<int>& tets) {
    constexpr int kFaces[4][3] = {{0, 1, 2}, {0, 1, 3}, {1, 2, 3}, {0, 2, 3}};
    std::map<std::array<int, 3>, int> seen;
    for (std::size_t e = 0; e < tets.size(); e += 10)
        if (tets[e] >= part.node_begin && tets[e] < part.node_end)
            for (const auto& f : kFaces) {
                std::array<int, 3> key{tets[e + f[0]], tets[e + f[1]], tets[e + f[2]]};
                std::sort(key.begin(), key.end());
                ++seen[key];
            }
    struct Face {
        Vector3d area, middle;
    };
    std::vector<Face> outside;
    Eigen::Matrix3d spread = Eigen::Matrix3d::Zero();
    double all = 0.0;
    for (const auto& [key, times] : seen) {
        if (times != 1) continue;
        const Vector3d a = point(points, key[0]), b = point(points, key[1]), c = point(points, key[2]);
        const Vector3d area = (b - a).cross(c - a) / 2;
        const double size = area.norm();
        if (!(size > 0.0)) continue;
        outside.push_back({area, (a + b + c) / 3});
        spread += area * area.transpose() / size;
        all += size;
    }
    if (outside.empty()) return std::nullopt;
    const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> main(spread);
    Plate plate{main.eigenvectors().col(2)};
    // That is a mean, which a few tilted triangles turn. The plate has the direction that most of its surface shares.
    std::sort(outside.begin(), outside.end(), [](const Face& a, const Face& b) { return a.area.squaredNorm() > b.area.squaredNorm(); });
    double shared = 0.0;
    Vector3d best = plate.normal;
    for (std::size_t i = 0; i < std::min<std::size_t>(outside.size(), 20); ++i) {
        const Vector3d own = outside[i].area.normalized();
        double alike = 0.0;
        for (const Face& face : outside)
            if (face.area.cross(own).norm() < 1e-6 * face.area.norm()) alike += face.area.norm();
        if (std::abs(own.dot(plate.normal)) > 0.999 && alike > shared) shared = alike, best = own.dot(plate.normal) > 0 ? own : Vector3d(-own);
    }
    plate.normal = best;
    plate.from = 1e300, plate.to = -1e300;
    for (const Face& face : outside) {
        const double at = face.middle.dot(plate.normal);
        plate.from = std::min(plate.from, at), plate.to = std::max(plate.to, at);
    }
    const double thick = plate.to - plate.from;
    // A mesh much coarser than the plate is thick can lose bits of its edge. A triangle there has a corner on the other side, so its
    // middle is a third of the way through.
    double planes = 0.0, chipped = 0.0;
    for (const Face& face : outside) {
        const double at = face.middle.dot(plate.normal);
        const double off = std::min(at - plate.from, plate.to - at);
        if (std::abs(face.area.dot(plate.normal)) > 0.999 * face.area.norm() && off < 0.34 * thick)
            (off < 1e-3 * thick ? planes : chipped) += face.area.norm();
    }
    plate.area = (planes + chipped) / 2;
    // The rest is the edge. Holes add to it, so a facing full of them still counts.
    double edge = 0.0;
    for (const Face& face : outside)
        if (std::abs(face.area.dot(plate.normal)) < 0.05 * face.area.norm()) edge += face.area.norm();
    if (planes + chipped + edge < 0.97 * all || planes < 0.6 * all || !(thick > 0.0) || thick > 0.15 * std::sqrt(plate.area)) return std::nullopt;
    return plate;
}

// How far they overlap in the plane, as a share of the first: by the boxes around them.
double covered(const SandwichPart& a, const SandwichPart& b, const Vector3d& normal, const std::vector<double>& points) {
    const Vector3d one = normal.unitOrthogonal(), two = normal.cross(one);
    double share = 1.0;
    for (const Vector3d& along : {one, two}) {
        double lo[2] = {1e300, 1e300}, hi[2] = {-1e300, -1e300};
        for (int k = 0; k < 2; ++k)
            for (int node = (k ? b : a).node_begin; node < (k ? b : a).node_end; ++node) {
                const double at = point(points, node).dot(along);
                lo[k] = std::min(lo[k], at), hi[k] = std::max(hi[k], at);
            }
        share *= std::max(0.0, std::min(hi[0], hi[1]) - std::max(lo[0], lo[1])) / std::max(hi[0] - lo[0], 1e-300);
    }
    return share;
}

}  // namespace

Wrinkle wrinkle(const SandwichPart& facing, const SandwichPart& core, const Vector3d& normal, double facing_mm, double core_mm) {
    const Matrix6 skin = compliance(facing), soft = compliance(core);
    const auto [a, b] = in_plane(facing, normal);
    const auto [c, d] = in_plane(core, normal);
    const double Ea = modulus(skin, a), Eb = modulus(skin, b), E = std::sqrt(Ea * Eb);
    const double nu = -E * pair(a, a).dot(skin * pair(b, b));
    const double Ec = modulus(soft, normal), G = std::min(shear(soft, normal, c), shear(soft, normal, d));
    const double crimps = G * core_mm / (2 * facing_mm);  // the core shears off before a wrinkle forms
    const bool honeycomb = std::max(modulus(soft, c), modulus(soft, d)) < 0.1 * Ec;
    const double shape = honeycomb ? std::sqrt(Ec * E * facing_mm / core_mm) : std::cbrt(E * Ec * G / (1 - nu * nu));
    const double safe = (honeycomb ? 0.33 : 0.5) * shape, theory = (honeycomb ? 0.82 : 0.76) * shape;
    if (crimps < safe) return {crimps, 0.0, honeycomb};
    // The wave that needs the least stress: the bending of the facing takes half of it on springs, a third on a deep core.
    const double bends = E * facing_mm * facing_mm / (12 * (1 - nu * nu));
    return {safe, std::acos(-1.0) * std::sqrt((honeycomb ? 2 : 3) * bends / theory), honeycomb};
}

std::vector<DirectionalBody> wrinkling_facings(const std::vector<SandwichPart>& parts, const std::vector<double>& points, const std::vector<int>& tets) {
    std::vector<DirectionalBody> out;
    if (parts.size() < 3) return out;
    double softest = 1e300;
    std::vector<double> stiffest;
    for (const SandwichPart& part : parts) {
        const Matrix6 s = compliance(part);
        softest = std::min(softest, 1.0 / s.topLeftCorner<3, 3>().diagonal().maxCoeff());
        stiffest.push_back(1.0 / s.topLeftCorner<3, 3>().diagonal().minCoeff());
    }
    std::vector<std::optional<Plate>> plates(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i)
        if (stiffest[i] > 10 * softest) plates[i] = flat_plate(parts[i], points, tets);
    for (const SandwichPart& core : parts) {
        const Matrix6 soft = compliance(core);
        std::vector<DirectionalBody> sides[2];
        std::optional<Vector3d> up;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const SandwichPart& skin = parts[i];
            if (&skin == &core || !plates[i]) continue;
            const Plate& plate = *plates[i];
            const double thick = plate.to - plate.from;
            double from = 1e300, to = -1e300;
            for (int node = core.node_begin; node < core.node_end; ++node) {
                const double at = point(points, node).dot(plate.normal);
                from = std::min(from, at), to = std::max(to, at);
            }
            const bool above = std::abs(plate.from - to) < 0.5 * thick, below = std::abs(plate.to - from) < 0.5 * thick;
            const auto [a, b] = in_plane(skin, plate.normal);
            const Matrix6 stiff = compliance(skin);
            if (above == below || to - from < 2 * thick || 20 * modulus(soft, plate.normal) > std::min(modulus(stiff, a), modulus(stiff, b)) ||
                covered(skin, core, plate.normal, points) < 0.5)
                continue;
            DirectionalBody facing;
            facing.name = skin.name, facing.node_begin = skin.node_begin, facing.node_end = skin.node_end;
            facing.axes << a.transpose(), b.transpose(), plate.normal.transpose();
            const Wrinkle own = wrinkle(skin, core, plate.normal, thick, to - from);
            facing.wrinkles_at_mpa = own.at_mpa, facing.half_wave_mm = own.half_wave_mm, facing.on_cells = own.cells;
            facing.thick_mm = thick;
            facing.core = core.name;
            if (!up) up = plate.normal;
            sides[above == (plate.normal.dot(*up) > 0)].push_back(std::move(facing));
        }
        if (sides[0].empty() || sides[1].empty()) continue;
        for (auto& side : sides)
            for (DirectionalBody& facing : side) out.push_back(std::move(facing));
    }
    return out;
}

}  // namespace chudware::sim
