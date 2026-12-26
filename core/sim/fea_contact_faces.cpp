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

std::vector<ContactFaces::Point> ContactFaces::points_of(const ContactFace& face) const {
    // u, v and share of the area.
    using Rule = std::vector<std::array<double, 3>>;
    static const double g = 0.5 / std::sqrt(3.0);
    static const Rule kThree = {{1.0 / 6, 1.0 / 6, 1.0 / 3}, {2.0 / 3, 1.0 / 6, 1.0 / 3}, {1.0 / 6, 2.0 / 3, 1.0 / 3}};
    static const Rule kSix = [] {
        Rule rule;
        for (const auto& q : kTriangle) rule.push_back({q[0], q[1], q[2]});
        return rule;
    }();
    static const Rule kQuad = {{0.5 - g, 0.5 - g, 0.25}, {0.5 + g, 0.5 - g, 0.25}, {0.5 + g, 0.5 + g, 0.25}, {0.5 - g, 0.5 + g, 0.25}};
    // The same with points in the corners, a hair inside so that they face what the face faces.
    const auto inside = [](Rule rule, double middle) {
        for (auto& q : rule)
            for (std::size_t c = 0; c < 2; ++c) q[c] += 1e-3 * (middle - q[c]);
        return rule;
    };
    static const Rule kThreeRim = inside({{0, 0, 1.0 / 12}, {1, 0, 1.0 / 12}, {0, 1, 1.0 / 12}, {1.0 / 3, 1.0 / 3, 0.75}}, 1.0 / 3);
    static const Rule kSixRim = inside({{0, 0, 0.05}, {1, 0, 0.05}, {0, 1, 0.05}, {0.5, 0, 2.0 / 15}, {0.5, 0.5, 2.0 / 15},
                                        {0, 0.5, 2.0 / 15}, {1.0 / 3, 1.0 / 3, 0.45}}, 1.0 / 3);
    static const Rule kQuadRim = inside({{0, 0, 1.0 / 36}, {1, 0, 1.0 / 36}, {1, 1, 1.0 / 36}, {0, 1, 1.0 / 36},
                                         {0.5, 0, 1.0 / 9}, {1, 0.5, 1.0 / 9}, {0.5, 1, 1.0 / 9}, {0, 0.5, 1.0 / 9},
                                         {0.5, 0.5, 4.0 / 9}}, 0.5);
    std::vector<Point> out;
    for (const auto& q : face.count == 3 ? (face.rim ? kThreeRim : kThree)
                       : face.count == 4 ? (face.rim ? kQuadRim : kQuad) : (face.rim ? kSixRim : kSix)) {
        const FaceShape s = face_shape(face.count, q[0], q[1]);
        Point p;
        p.at.setZero();
        Vector3d du = Vector3d::Zero(), dv = Vector3d::Zero();
        for (std::size_t k = 0; k < static_cast<std::size_t>(face.count); ++k) {
            const Vector3d x = node(face.nodes[k]);
            p.at += s.n[k] * x;
            du += s.du[k] * x;
            dv += s.dv[k] * x;
        }
        p.area = (face.count == 4 ? 1.0 : 0.5) * du.cross(dv).norm() * q[2];
        p.weights = s.n;
        out.push_back(p);
    }
    return out;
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

void ContactFaces::shared(double opposition, const std::function<void(const Shared&)>& visit) const {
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
        if (piece.size() < 3 || !(area_of(piece) > 1e-9 * std::min(area_of(low), area_of(high)))) return;
        const double reach = reach_ + one.sag + two.sag;
        const auto side = [&](const ContactFace& f, const Vector3d& from, Hit& hit, std::array<Vector3d, 6>& slopes) {
            double u = 0.0, v = 0.0;
            if (!meet(f, from, both.normal, u, v, hit)) return false;
            const FaceShape s = face_shape(f.count, u, v);
            Eigen::Matrix3d along = Eigen::Matrix3d::Zero();
            for (std::size_t k = 0; k < static_cast<std::size_t>(f.count); ++k) {
                along.row(0) += s.du[k] * node(f.nodes[k]).transpose();
                along.row(1) += s.dv[k] * node(f.nodes[k]).transpose();
            }
            along.row(2) = both.normal.transpose();
            const Eigen::Matrix3d back = along.inverse();
            for (std::size_t k = 0; k < static_cast<std::size_t>(f.count); ++k)
                slopes[k] = back * Vector3d(s.du[k], s.dv[k], 0.0);
            return true;
        };
        for (std::size_t i = 2; i < piece.size(); ++i) {
            const Eigen::Vector2d a = piece[i - 1] - piece[0], b = piece[i] - piece[0];
            for (const auto& q : kTriangle) {
                const Eigen::Vector2d at = piece[0] + q[0] * a + q[1] * b;
                const Vector3d from = origin + at(0) * across + at(1) * up;
                Shared::Point p;
                Hit on_low, on_high;
                if (!side(*both.low, from, on_low, p.low_slopes) || !side(*both.high, from, on_high, p.high_slopes)) continue;
                p.gap = on_high.gap - on_low.gap;
                if (std::abs(p.gap) > reach) continue;
                p.at = 0.5 * (on_low.at + on_high.at);
                p.area = 0.5 * cross(a, b) * q[2];
                p.low_weights = on_low.weights;
                p.high_weights = on_high.weights;
                both.points.push_back(p);
            }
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
