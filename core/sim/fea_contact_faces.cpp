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
    static const Rule kSix = {{0.445948490915965, 0.445948490915965, 0.223381589678011},
                              {0.108103018168070, 0.445948490915965, 0.223381589678011},
                              {0.445948490915965, 0.108103018168070, 0.223381589678011},
                              {0.091576213509771, 0.091576213509771, 0.109951743655322},
                              {0.816847572980459, 0.091576213509771, 0.109951743655322},
                              {0.091576213509771, 0.816847572980459, 0.109951743655322}};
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

std::vector<ContactFaces::Hit> ContactFaces::across(const Vector3d& from, const Vector3d& line,
                                                    const ContactFace& own, double opposition) const {
    std::vector<Hit> out;
    const Vector3d margin = Vector3d::Constant(own.sag);
    const auto look = [&](int id) {
        const ContactFace& f = faces_[static_cast<std::size_t>(id)];
        if (f.body == own.body || f.outward.dot(line) > -opposition) return;
        const auto count = static_cast<std::size_t>(f.count);
        const Vector3d first = node(f.nodes[0]);
        const double reach = reach_ + own.sag + f.sag;
        if ((first - from).norm() > reach + 3.0 * f.size) return;
        // Newton on: point of the face = from + gap * line. One step on a flat triangle.
        double u = 1.0 / 3, v = 1.0 / 3, gap = 0.0;
        bool met = false;
        Vector3d at;
        FaceShape s;
        for (int round = 0; round < 20 && !met; ++round) {
            s = face_shape(f.count, u, v);
            at.setZero();
            Eigen::Matrix3d slope;
            slope.setZero();
            for (std::size_t k = 0; k < count; ++k) {
                const Vector3d x = node(f.nodes[k]);
                at += s.n[k] * x;
                slope.col(0) += s.du[k] * x;
                slope.col(1) += s.dv[k] * x;
            }
            const Vector3d left = from + gap * line - at;
            met = left.norm() < 1e-9 * f.size;
            if (met) break;
            slope.col(2) = -line;
            const double det = slope.determinant();
            if (!(std::abs(det) > 1e-9 * f.size * f.size)) break;
            const Vector3d step = slope.inverse() * left;
            u += step(0);
            v += step(1);
            gap += step(2);
            if (std::abs(u) > 3.0 || std::abs(v) > 3.0) break;
        }
        if (!met || std::abs(gap) > reach) return;
        const bool on = f.count == 4 ? std::min({u, v, 1.0 - u, 1.0 - v}) >= -kOnFace
                                     : std::min({u, v, 1.0 - u - v}) >= -kOnFace;
        if (!on) return;
        auto same = std::find_if(out.begin(), out.end(), [&](const Hit& h) { return h.face->body == f.body; });
        if (same == out.end()) same = out.insert(out.end(), Hit{});
        else if (std::abs(same->gap) <= std::abs(gap)) return;
        *same = {&f, gap, at, s.n};
    };
    for (const auto& [cell, grid] : grids_)
        each_cell(from - margin, from + margin, cell, [&, &grid = grid](long long key) {
            if (const auto near = grid.find(key); near != grid.end())
                for (int id : near->second) look(id);
        });
    return out;
}

}  // namespace chudware::sim
