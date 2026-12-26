#include "sim/fea_contact_faces.h"

#include <algorithm>
#include <cmath>

namespace chudware::sim {
namespace {

using Eigen::Vector3d;

// How far outside a face, in its own coordinates, a point still lies on it.
constexpr double kOnFace = 0.02;

struct FaceShape {
    std::array<double, 6> n{}, du{}, dv{};
};

// A triangle runs over u, v >= 0 with u + v <= 1, a quad over the unit square.
FaceShape face_shape(int count, double u, double v) {
    FaceShape s;
    const double w = 1.0 - u - v;
    if (count == 4) {
        s.n = {(1 - u) * (1 - v), u * (1 - v), u * v, (1 - u) * v};
        s.du = {v - 1, 1 - v, v, -v};
        s.dv = {u - 1, -u, u, 1 - u};
    } else if (count == 3) {
        s.n = {w, u, v};
        s.du = {-1, 1, 0};
        s.dv = {-1, 0, 1};
    } else {
        s.n = {w * (2 * w - 1), u * (2 * u - 1), v * (2 * v - 1), 4 * w * u, 4 * u * v, 4 * v * w};
        s.du = {1 - 4 * w, 4 * u - 1, 0, 4 * (w - u), 4 * v, -4 * v};
        s.dv = {1 - 4 * w, 0, 4 * v - 1, -4 * u, 4 * u, 4 * (w - v)};
    }
    return s;
}

template <class Visit>
void each_cell(const Vector3d& low, const Vector3d& high, double cell, const Visit& visit) {
    const auto at = [&](double x) { return static_cast<long long>(std::floor(x / cell)); };
    for (long long x = at(low(0)); x <= at(high(0)); ++x)
        for (long long y = at(low(1)); y <= at(high(1)); ++y)
            for (long long z = at(low(2)); z <= at(high(2)); ++z)
                visit((x * 73856093LL) ^ (y * 19349663LL) ^ (z * 83492791LL));
}

// Points of a triangle in its corner coordinates, and their share of its area: exact for the product of
// two quadratic movements.
constexpr double kTriangle[6][3] = {{0.445948490915965, 0.445948490915965, 0.223381589678011},
                                    {0.108103018168070, 0.445948490915965, 0.223381589678011},
                                    {0.445948490915965, 0.108103018168070, 0.223381589678011},
                                    {0.091576213509771, 0.091576213509771, 0.109951743655322},
                                    {0.816847572980459, 0.091576213509771, 0.109951743655322},
                                    {0.091576213509771, 0.816847572980459, 0.109951743655322}};

using Polygon = std::vector<Eigen::Vector2d>;

double cross(const Eigen::Vector2d& a, const Eigen::Vector2d& b) { return a(0) * b(1) - a(1) * b(0); }

double area_of(const Polygon& p) {
    double twice = 0.0;
    for (std::size_t i = 2; i < p.size(); ++i) twice += cross(p[i - 1] - p[0], p[i] - p[0]);
    return 0.5 * twice;
}

// What two convex polygons share. Both run anticlockwise.
Polygon common(Polygon out, const Polygon& other) {
    for (std::size_t i = 0; i < other.size() && !out.empty(); ++i) {
        const Eigen::Vector2d from = other[i], along = other[(i + 1) % other.size()] - from;
        Polygon kept;
        for (std::size_t k = 0; k < out.size(); ++k) {
            const Eigen::Vector2d &p = out[k], &q = out[(k + 1) % out.size()];
            const double dp = cross(along, p - from), dq = cross(along, q - from);
            if (dp >= 0.0) kept.push_back(p);
            if ((dp > 0.0 && dq < 0.0) || (dp < 0.0 && dq > 0.0)) kept.push_back(p + dp / (dp - dq) * (q - p));
        }
        out.swap(kept);
    }
    return out;
}

// Points of a convex polygon and the area each stands for.
using Points = std::vector<std::pair<Eigen::Vector2d, double>>;

Points glue_points(const Polygon& p) {
    Points out;
    for (std::size_t i = 2; i < p.size(); ++i) {
        const Eigen::Vector2d a = p[i - 1] - p[0], b = p[i] - p[0];
        for (const auto& q : kTriangle) out.emplace_back(p[0] + q[0] * a + q[1] * b, 0.5 * cross(a, b) * q[2]);
    }
    return out;
}

// Exact for one quadratic movement. The corners of the polygon and the middles of its triangles:
Points rim_points(const Polygon& p) {
    Points out;
    for (const Eigen::Vector2d& corner : p) out.emplace_back(corner, 0.0);
    for (std::size_t i = 2; i < p.size(); ++i) {
        const double area = 0.5 * cross(p[i - 1] - p[0], p[i] - p[0]);
        for (const std::size_t corner : {std::size_t{0}, i - 1, i}) out[corner].second += area / 12.0;
        out.emplace_back((p[0] + p[i - 1] + p[i]) / 3.0, 0.75 * area);
    }
    return out;
}

// Or three of equal weight round the middle, as far out as the polygon is wide each way. The first lies
// towards the furthest corner, so that a mirrored mesh has mirrored points.
Points three_points(const Polygon& p) {
    Eigen::Vector2d middle = Eigen::Vector2d::Zero();
    Eigen::Matrix2d spread = Eigen::Matrix2d::Zero();
    double area = 0.0;
    for (std::size_t i = 2; i < p.size(); ++i) {
        const double part = 0.5 * cross(p[i - 1] - p[0], p[i] - p[0]);
        const Eigen::Vector2d sum = p[0] + p[i - 1] + p[i];
        area += part;
        middle += part * sum / 3.0;
        spread += part / 12.0 * (sum * sum.transpose() + p[0] * p[0].transpose() + p[i - 1] * p[i - 1].transpose() +
                                 p[i] * p[i].transpose());
    }
    middle /= area;
    spread = spread / area - middle * middle.transpose();
    const Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> width(spread);
    const Eigen::Matrix2d reach = width.operatorSqrt(), back = width.operatorInverseSqrt();
    Eigen::Vector2d first = Eigen::Vector2d::Zero();
    for (const Eigen::Vector2d& corner : p)
        if (const Eigen::Vector2d out = back * (corner - middle); out.norm() > (1.0 + 1e-6) * first.norm()) first = out;
    Points out;
    for (int k = 0; k < 3; ++k) {
        const double turn = std::atan2(first(1), first(0)) + 2.0 * 3.14159265358979323846 / 3.0 * k;
        out.emplace_back(middle + std::sqrt(2.0) * reach * Eigen::Vector2d(std::cos(turn), std::sin(turn)), area / 3.0);
    }
    return out;
}

}  // namespace

ContactFaces::ContactFaces(const std::vector<double>& points, std::vector<ContactFace> faces, double reach)
    : points_(points), faces_(std::move(faces)), reach_(reach) {
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        const ContactFace& f = faces_[i];
        Vector3d low = node(f.nodes[0]), high = low;
        for (int k = 1; k < f.count; ++k) {
            low = low.cwiseMin(node(f.nodes[static_cast<std::size_t>(k)]));
            high = high.cwiseMax(node(f.nodes[static_cast<std::size_t>(k)]));
        }
        const Vector3d margin = Vector3d::Constant(reach_ + f.sag + 0.1 * f.size);
        low -= margin;
        high += margin;
        const double cell = std::exp2(std::ceil(std::log2(std::max((high - low).maxCoeff(), 1e-6))));
        auto& grid = grids_[cell];
        each_cell(low, high, cell, [&](long long key) { grid[key].push_back(static_cast<int>(i)); });
    }
}

bool ContactFaces::meet(const ContactFace& f, const Vector3d& from, const Vector3d& line, double& u, double& v,
                        Hit& hit) const {
    // Newton on: point of the face = from + gap * line. One step on a flat triangle.
    u = v = 1.0 / 3;
    double gap = 0.0;
    for (int round = 0; round < 20; ++round) {
        const FaceShape s = face_shape(f.count, u, v);
        Vector3d at = Vector3d::Zero();
        Eigen::Matrix3d slope = Eigen::Matrix3d::Zero();
        for (std::size_t k = 0; k < static_cast<std::size_t>(f.count); ++k) {
            const Vector3d x = node(f.nodes[k]);
            at += s.n[k] * x;
            slope.col(0) += s.du[k] * x;
            slope.col(1) += s.dv[k] * x;
        }
        const Vector3d left = from + gap * line - at;
        if (left.norm() < 1e-9 * f.size) {
            hit = {&f, gap, at, s.n};
            return true;
        }
        slope.col(2) = -line;
        if (!(std::abs(slope.determinant()) > 1e-9 * f.size * f.size)) return false;
        const Vector3d step = slope.inverse() * left;
        u += step(0);
        v += step(1);
        gap += step(2);
        if (std::abs(u) > 3.0 || std::abs(v) > 3.0) return false;
    }
    return false;
}

bool ContactFaces::between(const ContactFace& low, const ContactFace& high, const Vector3d& from, const Vector3d& line,
                           Shared::Point& p) const {
    const auto side = [&](const ContactFace& f, Hit& hit, std::array<Vector3d, 6>& slopes) {
        double u = 0.0, v = 0.0;
        if (!meet(f, from, line, u, v, hit)) return false;
        const FaceShape s = face_shape(f.count, u, v);
        Eigen::Matrix3d along = Eigen::Matrix3d::Zero();
        for (std::size_t k = 0; k < static_cast<std::size_t>(f.count); ++k) {
            along.row(0) += s.du[k] * node(f.nodes[k]).transpose();
            along.row(1) += s.dv[k] * node(f.nodes[k]).transpose();
        }
        along.row(2) = line.transpose();
        const Eigen::Matrix3d back = along.inverse();
        for (std::size_t k = 0; k < static_cast<std::size_t>(f.count); ++k)
            slopes[k] = back * Vector3d(s.du[k], s.dv[k], 0.0);
        return true;
    };
    Hit on_low, on_high;
    if (!side(low, on_low, p.low_slopes) || !side(high, on_high, p.high_slopes)) return false;
    p.gap = on_high.gap - on_low.gap;
    p.at = 0.5 * (on_low.at + on_high.at);
    p.low_weights = on_low.weights;
    p.high_weights = on_high.weights;
    return true;
}

void ContactFaces::shared(double opposition, Use use, const std::function<void(const Shared&)>& visit) const {
    const auto look = [&](const ContactFace& one, const ContactFace& two) {
        if (one.body == two.body || one.outward.dot(two.outward) > -opposition) return;
        Shared both;
        both.low = one.body < two.body ? &one : &two;
        both.high = one.body < two.body ? &two : &one;
        both.normal = (both.low->outward - both.high->outward).normalized();
        // Both faces as seen along that normal.
        const Vector3d origin = node(both.low->nodes[0]);
        const Vector3d across = both.normal.unitOrthogonal(), up = both.normal.cross(across);
        const auto seen = [&](const ContactFace& f) {
            Polygon out;
            for (int k = 0; k < (f.count == 4 ? 4 : 3); ++k) {
                const Vector3d p = node(f.nodes[static_cast<std::size_t>(k)]) - origin;
                out.emplace_back(p.dot(across), p.dot(up));
            }
            if (area_of(out) < 0.0) std::reverse(out.begin(), out.end());
            return out;
        };
        const Polygon low = seen(*both.low), high = seen(*both.high);
        const Polygon piece = common(low, high);
        const double smallest = 1e-9 * std::min(area_of(low), area_of(high));
        if (piece.size() < 3 || !(area_of(piece) > smallest)) return;
        const double reach = reach_ + one.sag + two.sag;
        for (const auto& [at, area] : use == Use::Glue       ? glue_points(piece)
                                      : one.rim || two.rim ? rim_points(piece)
                                                           : three_points(piece)) {
            Shared::Point p;
            p.area = area;
            if (area > smallest && between(*both.low, *both.high, origin + at(0) * across + at(1) * up, both.normal, p) &&
                std::abs(p.gap) <= reach)
                both.points.push_back(p);
        }
        if (!both.points.empty()) visit(both);
    };
    std::vector<int> near;
    for (auto own = grids_.begin(); own != grids_.end(); ++own) {
        std::vector<int> members;
        for (const auto& [key, ids] : own->second) members.insert(members.end(), ids.begin(), ids.end());
        std::sort(members.begin(), members.end());
        members.erase(std::unique(members.begin(), members.end()), members.end());
        for (const int id : members) {
            const ContactFace& f = faces_[static_cast<std::size_t>(id)];
            Vector3d low = node(f.nodes[0]), high = low;
            for (int k = 1; k < f.count; ++k) {
                low = low.cwiseMin(node(f.nodes[static_cast<std::size_t>(k)]));
                high = high.cwiseMax(node(f.nodes[static_cast<std::size_t>(k)]));
            }
            const Vector3d margin = Vector3d::Constant(f.sag);
            near.clear();
            // Faces as large or larger; the smaller ones find this one themselves.
            for (auto grid = own; grid != grids_.end(); ++grid)
                each_cell(low - margin, high + margin, grid->first, [&](long long key) {
                    const auto cell = grid->second.find(key);
                    if (cell == grid->second.end()) return;
                    for (const int other : cell->second)
                        if (grid != own || other > id) near.push_back(other);
                });
            std::sort(near.begin(), near.end());
            near.erase(std::unique(near.begin(), near.end()), near.end());
            for (const int other : near) look(f, faces_[static_cast<std::size_t>(other)]);
        }
    }
}

std::vector<ContactFaces::Hit> ContactFaces::across(const Vector3d& from, const Vector3d& line,
                                                    const ContactFace& own, double opposition) const {
    std::vector<Hit> out;
    const Vector3d margin = Vector3d::Constant(own.sag);
    const auto look = [&](int id) {
        const ContactFace& f = faces_[static_cast<std::size_t>(id)];
        if (f.body == own.body || f.outward.dot(line) > -opposition) return;
        const double reach = reach_ + own.sag + f.sag;
        if ((node(f.nodes[0]) - from).norm() > reach + 3.0 * f.size) return;
        double u = 0.0, v = 0.0;
        Hit hit;
        if (!meet(f, from, line, u, v, hit) || std::abs(hit.gap) > reach) return;
        const bool on = f.count == 4 ? std::min({u, v, 1.0 - u, 1.0 - v}) >= -kOnFace
                                     : std::min({u, v, 1.0 - u - v}) >= -kOnFace;
        if (!on) return;
        auto same = std::find_if(out.begin(), out.end(), [&](const Hit& h) { return h.face->body == f.body; });
        if (same == out.end()) same = out.insert(out.end(), Hit{});
        else if (std::abs(same->gap) <= std::abs(hit.gap)) return;
        *same = hit;
    };
    for (const auto& [cell, grid] : grids_)
        each_cell(from - margin, from + margin, cell, [&, &grid = grid](long long key) {
            if (const auto near = grid.find(key); near != grid.end())
                for (int id : near->second) look(id);
        });
    return out;
}

}  // namespace chudware::sim
