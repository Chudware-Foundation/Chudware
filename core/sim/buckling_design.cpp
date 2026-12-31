#include "sim/buckling_design.h"
#include "sim/fea_element.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>

#include <Eigen/Dense>

namespace chudware::sim {
namespace {

using Eigen::Vector3d;
constexpr int kFaces[4][3] = {{1, 2, 3}, {0, 3, 2}, {0, 1, 3}, {0, 2, 1}};  // opposite corner 0, 1, 2, 3
constexpr int kEdges[6][2] = {{0, 1}, {1, 2}, {0, 2}, {0, 3}, {2, 3}, {1, 3}};

Vector3d vec(const std::array<double, 3>& v) { return {v[0], v[1], v[2]}; }

}  // namespace

std::vector<StrainedPoint> strained_points(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem, double E_mpa,
                                           double nu, const std::vector<double>& displacement, const std::vector<double>& held_mpa,
                                           const double* shape) {
    const double mu = E_mpa / (2.0 * (1.0 + nu)), lam = E_mpa * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
    Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
    C.topLeftCorner<3, 3>().setConstant(lam);
    C.diagonal().head<3>().array() += 2.0 * mu;
    C.diagonal().tail<3>().setConstant(mu);
    const int gauss_points = nodes_per_elem == 10 ? 4 : 1;
    std::vector<StrainedPoint> strained;
    strained.reserve(tets.size() / nodes_per_elem * gauss_points);
    for (std::size_t e = 0; e < tets.size() / nodes_per_elem; ++e) {
        std::array<Vector3d, 10> at;
        Eigen::Matrix<double, 30, 1> pressed = Eigen::Matrix<double, 30, 1>::Zero(), bent = pressed;
        for (int i = 0; i < nodes_per_elem; ++i) {
            const int n = tets[e * nodes_per_elem + i];
            at[i] = Eigen::Map<const Vector3d>(&points[3 * n]);
            pressed.segment<3>(3 * i) = Eigen::Map<const Vector3d>(&displacement[3 * n]);
            bent.segment<3>(3 * i) = Eigen::Map<const Vector3d>(&shape[3 * n]);
        }
        for (int g = 0; g < gauss_points; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(nodes_per_elem, at.data(), g, B, weight)) continue;
            Eigen::Matrix<double, 6, 1> s = C * (B * pressed);
            const Eigen::Matrix<double, 6, 1> strain = B * bent;
            if (!held_mpa.empty()) s.head<3>().array() -= fea_held_heat_at(&held_mpa[4 * e], nodes_per_elem, g);
            const double mises = std::sqrt(0.5 * ((s[0] - s[1]) * (s[0] - s[1]) + (s[1] - s[2]) * (s[1] - s[2]) + (s[2] - s[0]) * (s[2] - s[0])) +
                                           3.0 * s.tail<3>().squaredNorm());
            strained.push_back({0.5 * weight * strain.dot(C * strain), mises});
        }
    }
    return strained;
}

double buckling_with_yielding(double elastic, double yield_mpa, const std::vector<StrainedPoint>& strained) {
    double energy = 0.0, peak = 0.0;
    for (const StrainedPoint& p : strained) energy += p.energy, peak = std::max(peak, p.stress_mpa);
    if (!(energy > 0.0) || elastic * peak <= 0.5 * yield_mpa) return elastic;
    // The parabola is the load at which the shape finds the stiffness 4 s (1 - s) of the elastic one, where s is the stress over the yield
    // stress and at least a half. So each point keeps that share of its energy, and the shape the load that the rest of the energy holds up.
    const auto held_up = [&](double factor) {
        double rest = 0.0;
        for (const StrainedPoint& p : strained)
            if (const double s = factor * p.stress_mpa / yield_mpa; s < 1.0) rest += p.energy * (s <= 0.5 ? 1.0 : 4.0 * s * (1.0 - s));
        return elastic * rest / energy;
    };
    double low = 0.0, high = elastic;  // what is held up falls with the load, so they meet once
    while (high - low > 1e-6 * elastic) {
        const double middle = 0.5 * (low + high);
        (held_up(middle) > middle ? low : high) = middle;
    }
    return low;
}

CurvedWalls::CurvedWalls(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem, double nu,
                         const std::vector<double>& displacement, const std::vector<double>& held_mpa, double E_mpa)
    : points_(points), tets_(tets), displacement_(displacement), held_mpa_(held_mpa), nodes_per_elem_(nodes_per_elem), nu_(nu),
      E_mpa_(E_mpa) {
    if (nodes_per_elem != 4 && nodes_per_elem != 10) return;
    struct Face {
        std::array<int, 3> key;
        std::size_t of;  // 4 * element + face
    };
    std::vector<Face> faces;
    faces.reserve(4 * tets.size() / nodes_per_elem);
    for (std::size_t e = 0; e < tets.size() / nodes_per_elem; ++e)
        for (int f = 0; f < 4; ++f) {
            Face face{{}, 4 * e + f};
            for (int i = 0; i < 3; ++i) face.key[i] = tets[e * nodes_per_elem + kFaces[f][i]];
            std::sort(face.key.begin(), face.key.end());
            faces.push_back(face);
        }
    std::sort(faces.begin(), faces.end(), [](const Face& a, const Face& b) { return a.key != b.key ? a.key < b.key : a.of < b.of; });
    const auto at = [&](int n) { return Vector3d(points[3 * n], points[3 * n + 1], points[3 * n + 2]); };
    for (std::size_t i = 0; i < faces.size();) {
        std::size_t end = i + 1;
        while (end < faces.size() && faces[end].key == faces[i].key) ++end;
        if (end == i + 1) {
            const int* tet = &tets[faces[i].of / 4 * nodes_per_elem];
            const int f = static_cast<int>(faces[i].of % 4);
            Facet facet{{tet[kFaces[f][0]], tet[kFaces[f][1]], tet[kFaces[f][2]]}, {}};
            const Vector3d a = at(facet.nodes[0]);
            Vector3d n = (at(facet.nodes[1]) - a).cross(at(facet.nodes[2]) - a);
            if (n.dot(at(tet[f]) - a) > 0.0) n = -n;
            if (const double length = n.norm(); length > 0.0) {
                n /= length;
                facet.normal = {n[0], n[1], n[2]};
                facets_.push_back(facet);
            }
        }
        i = end;
    }
}

struct CurvedWalls::Place {
    Vector3d here, along, hoop;  // on the surface, and along and around the wall
    double radius, thick, edge;
    double second;  // the curvature along the wall as a share of that around it
};

namespace {

double dome_factor(double slender, double nu) {  // NASA SP-8032 for outside pressure, at the depth of half a sphere
    const double lambda = std::pow(12.0 * (1.0 - nu * nu), 0.25) * std::sqrt(2.0 * slender);
    return 0.14 + 3.2 / (lambda * lambda);
}
double compressed_factor(double slender) {  // SP-8007, equation 9, fitted to tests of up to 1500
    return 1.0 - 0.901 * (1.0 - std::exp(-std::sqrt(std::min(slender, 1500.0)) / 16.0));
}
constexpr double kTwisted = 0.67;  // SP-8007, equation 35
constexpr double kDome = 0.2;      // from this `second` on

}  // namespace

std::optional<CurvedWalls::Place> CurvedWalls::wall_at(const Facet& from) const {
    const auto at = [&](int n) { return Vector3d(points_[3 * n], points_[3 * n + 1], points_[3 * n + 2]); };
    const Vector3d out = vec(from.normal), here = (at(from.nodes[0]) + at(from.nodes[1]) + at(from.nodes[2])) / 3.0;

    // The wall's thickness: how far a ray goes from here to its other side.
    double thick = std::numeric_limits<double>::infinity();
    for (const Facet& facet : facets_) {
        const Vector3d n = vec(facet.normal), a = at(facet.nodes[0]);
        const double slope = -n.dot(out);
        if (&facet == &from || slope < 0.1) continue;  // the other side faces away
        const double t = n.dot(here - a) / -slope;
        if (!(t > 0.0) || t >= thick) continue;
        const Vector3d hit = here - t * out, b = at(facet.nodes[1]), c = at(facet.nodes[2]);
        const double area = std::fabs((b - a).cross(c - a).dot(n)), slack = -1e-6 * area;
        const double s = (b - a).cross(c - a).dot(n) < 0.0 ? -1.0 : 1.0;
        if (s * (b - a).cross(hit - a).dot(n) > slack && s * (c - b).cross(hit - b).dot(n) > slack &&
            s * (a - c).cross(hit - c).dot(n) > slack)
            thick = t;
    }
    if (!std::isfinite(thick)) return {};

    // Its curvature, from a parabola through the nodes around.
    const Vector3d u = out.unitOrthogonal(), v = out.cross(u);
    double edge = 0.0;
    for (int i = 0; i < 3; ++i) edge = std::max(edge, (at(from.nodes[i]) - at(from.nodes[(i + 1) % 3])).norm());
    double reach = std::max(1.5 * edge, 2.0 * thick);
    const double most = reach * std::pow(1.4, 5);
    std::set<int> side;  // nodes near here that lie on this side of the wall
    for (const Facet& facet : facets_)
        if (vec(facet.normal).dot(out) > 0.3)
            for (const int n : facet.nodes)
                if ((at(n) - here).norm() < most) side.insert(n);
    Vector3d along = Vector3d::Zero(), hoop = along;
    double curvature = 0.0, other = 0.0;
    for (int grow = 0; grow < 6; ++grow, reach *= 1.4) {
        std::vector<Vector3d> around;
        for (const int n : side)
            if ((at(n) - here).norm() < reach) around.push_back(at(n) - here);
        if (around.size() < 10) continue;
        // First which way it is round, then how much. h = (r^2 + h^2) / 2R holds all along a circle, and h = r^2 / 2R only close by.
        Eigen::MatrixXd A(around.size(), 6);
        Eigen::VectorXd height(around.size());
        for (std::size_t i = 0; i < around.size(); ++i) {
            const double x = around[i].dot(u) / reach, y = around[i].dot(v) / reach;
            A.row(i) << 0.5 * x * x, x * y, 0.5 * y * y, x, y, 1.0;
            height[i] = around[i].dot(out) / reach;
        }
        const Eigen::VectorXd fit = A.colPivHouseholderQr().solve(height);
        Eigen::Matrix2d bend;
        bend << fit[0], fit[1], fit[1], fit[2];
        const Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> principal(bend);
        if (principal.info() != Eigen::Success) return {};
        const int round = std::fabs(principal.eigenvalues()[0]) > std::fabs(principal.eigenvalues()[1]) ? 0 : 1;
        along = (u * principal.eigenvectors()(0, 1 - round) + v * principal.eigenvectors()(1, 1 - round)).normalized();
        hoop = out.cross(along);
        A.resize(around.size(), 4);
        Eigen::VectorXd second(around.size());
        for (std::size_t i = 0; i < around.size(); ++i) {
            const double r = around[i].dot(hoop) / reach, a = around[i].dot(along) / reach;
            A.row(i) << 0.5 * (r * r + height[i] * height[i]), r, a, 1.0;
            second[i] = 0.5 * a * a;
        }
        // Beside an edge the nodes may stand in two rows. A ball goes through two circles as well as a tube does, so what the curve along the
        // wall adds must differ from what the rest can do. Until then the tube counts and more nodes are taken in.
        const auto rest = A.colPivHouseholderQr();
        const Eigen::VectorXd own = second - A * rest.solve(second);
        const bool told = own.norm() > 0.1 * second.norm();
        other = told ? own.dot(height) / own.squaredNorm() / reach : 0.0;
        curvature = rest.solve(height - other * reach * second)[0] / reach;
        if (told) break;
    }
    if (!(std::fabs(curvature) > 0.0)) return {};
    // To the middle of the wall: this side of it is the outer one when the surface falls away from the normal.
    const double radius = 1.0 / std::fabs(curvature) + (curvature < 0.0 ? -0.5 : 0.5) * thick;
    if (!(radius > 10.0 * thick)) return {};
    return Place{here, along, hoop, radius, thick, edge, other / curvature};
}

double CurvedWalls::least_factor() const {
    // Where a surface is round, neighbouring facets meet at a small angle.
    struct Side {
        std::array<int, 2> edge;
        std::size_t facet;
    };
    std::vector<Side> sides;
    sides.reserve(3 * facets_.size());
    for (std::size_t f = 0; f < facets_.size(); ++f)
        for (int i = 0; i < 3; ++i) {
            const int a = facets_[f].nodes[i], b = facets_[f].nodes[(i + 1) % 3];
            sides.push_back({{std::min(a, b), std::max(a, b)}, f});
        }
    std::sort(sides.begin(), sides.end(), [](const Side& a, const Side& b) { return a.edge != b.edge ? a.edge < b.edge : a.facet < b.facet; });
    std::vector<bool> round(facets_.size(), false);
    for (std::size_t i = 0; i + 1 < sides.size(); ++i) {
        if (sides[i].edge != sides[i + 1].edge) continue;
        const double turn = vec(facets_[sides[i].facet].normal).cross(vec(facets_[sides[i + 1].facet].normal)).norm();
        if (turn > 1e-3 && turn < 0.7) round[sides[i].facet] = round[sides[i + 1].facet] = true;
    }
    std::vector<std::size_t> places;
    for (std::size_t f = 0; f < facets_.size(); ++f)
        if (round[f]) places.push_back(f);
    constexpr std::size_t kPlaces = 300;  // spread over the round facets, for each looks through all of the surface
    const std::size_t looks = std::min(places.size(), kPlaces);
    double least = 1.0;
    for (std::size_t i = 0; i < looks; ++i)
        if (const auto wall = wall_at(facets_[places[i * places.size() / looks]])) {
            const double slender = wall->radius / wall->thick;
            least = std::min(least, wall->second > kDome ? dome_factor(slender, nu_) : std::min(kTwisted, compressed_factor(slender)));
        }
    return least;
}

std::optional<CurvedWall> CurvedWalls::dented_by(const double* shape) const {
    const auto at = [&](int n) { return Vector3d(points_[3 * n], points_[3 * n + 1], points_[3 * n + 2]); };
    // Where the shape pushes a wall in or out the most.
    const Facet* most = nullptr;
    double peak = 0.0;
    for (const Facet& facet : facets_) {
        double out = 0.0;
        for (const int n : facet.nodes)
            for (int c = 0; c < 3; ++c) out += shape[3 * n + c] * facet.normal[c] / 3.0;
        if (std::fabs(out) > std::fabs(peak)) peak = out, most = &facet;
    }
    if (!most) return {};
    const auto wall_there = wall_at(*most);
    if (!wall_there) return {};
    const auto& [here, along, hoop, radius, thick, edge, second] = *wall_there;
    const Vector3d out = vec(most->normal);
    std::map<int, Vector3d> side;  // nodes of this side of the wall and of what lies in line with it, and which way they face
    for (const Facet& facet : facets_)
        if (const Vector3d normal = vec(facet.normal); normal.dot(out) > 0.3)
            for (const int n : facet.nodes) side.try_emplace(n, Vector3d::Zero()).first->second += normal;

    // A tube that bends sideways as a whole moves by the cosine of the angle around it, and its wall keeps its shape. And a dent that is small
    // against sqrt(radius * thickness) does not feel the curve: such a wall buckles like a flat one, which tests bear out.
    double least = 1.0, half = std::numeric_limits<double>::infinity();
    for (const auto& [n, normal] : side) {
        const double away = (at(n) - here).norm();
        const double share = normal.normalized().dot(Vector3d(shape[3 * n], shape[3 * n + 1], shape[3 * n + 2])) / peak;
        if (away < 0.6 * radius) least = std::min(least, share);
        if (share < 0.5) half = std::min(half, away);
    }
    if (least > 0.6 || 9.0 * half * half < radius * thick) return {};

    // What presses it: the stress of the reference load through the wall there.
    const Vector3d middle = here - 0.5 * thick * out;
    Eigen::Matrix3d stress = Eigen::Matrix3d::Zero();
    double volume = 0.0;
    const double ball = std::max(edge, 1.5 * thick);
    for (std::size_t e = 0; e < tets_.size() / nodes_per_elem_; ++e) {
        const int* tet = &tets_[e * nodes_per_elem_];
        if (((at(tet[0]) + at(tet[1]) + at(tet[2]) + at(tet[3])) / 4.0 - middle).norm() > ball) continue;
        Eigen::Matrix3d J;
        J << at(tet[1]) - at(tet[0]), at(tet[2]) - at(tet[0]), at(tet[3]) - at(tet[0]);
        const double size = std::fabs(J.determinant()) / 6.0;
        if (!(size > 0.0)) continue;
        Eigen::Matrix<double, 4, 3> slope;  // of the corner functions
        slope.bottomRows<3>() = J.inverse();
        slope.row(0) = -slope.bottomRows<3>().colwise().sum();
        Eigen::Matrix3d gradient = Eigen::Matrix3d::Zero();
        const auto moved = [&](int n) { return Vector3d(displacement_[3 * n], displacement_[3 * n + 1], displacement_[3 * n + 2]); };
        if (nodes_per_elem_ == 4)
            for (int i = 0; i < 4; ++i) gradient += moved(tet[i]) * slope.row(i);
        else  // in the middle of the element the corner functions of a tet10 are level
            for (int m = 0; m < 6; ++m) gradient += moved(tet[4 + m]) * (slope.row(kEdges[m][0]) + slope.row(kEdges[m][1]));
        const Eigen::Matrix3d strain = 0.5 * (gradient + gradient.transpose());
        double held = 0.0;
        if (!held_mpa_.empty())
            for (int i = 0; i < 4; ++i) held += held_mpa_[4 * e + i] / 4.0;
        stress += size * (E_mpa_ / (1.0 + nu_) * strain +
                          (E_mpa_ * nu_ / ((1.0 + nu_) * (1.0 - 2.0 * nu_)) * strain.trace() - held) * Eigen::Matrix3d::Identity());
        volume += size;
    }
    if (!(volume > 0.0)) return {};
    stress /= volume;
    const double axial = -along.dot(stress * along), around_it = -hoop.dot(stress * hoop), shear = std::fabs(along.dot(stress * hoop));

    CurvedWall wall{radius, thick, 1.0, "", {here[0], here[1], here[2]}};
    const double slender = radius / thick;
    if (second > kDome) {
        wall.factor = dome_factor(slender, nu_);
        wall.rule = "dome, NASA SP-8032";
    } else if (shear > std::max(axial, around_it)) {
        wall.factor = kTwisted;
        wall.rule = "torsion, NASA SP-8007";
    } else if (around_it > axial) {  // equations 28 and 29
        const bool oval = least > 0.1;  // two waves around the tube
        wall.factor = oval ? 0.90 : 0.75;
        wall.rule = oval ? "outside pressure, oval, NASA SP-8007" : "outside pressure, NASA SP-8007";
    } else {
        wall.factor = compressed_factor(slender);
        wall.rule = "compression, NASA SP-8007";
    }
    return wall;
}

}  // namespace chudware::sim
