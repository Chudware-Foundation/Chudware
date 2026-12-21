// core/cam/medial_axis.cpp — medial axis from Boost.Polygon's segment Voronoi diagram
// (BSL-1.0, header-only). The boundary goes in as integer segments (Boost.Polygon's
// robust predicates need integer input); the primary Voronoi edges that lie inside the
// region are the medial axis.
#include "cam/medial_axis.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <boost/polygon/polygon.hpp>
#include <boost/polygon/voronoi.hpp>

#include "cam/geometry.h"

namespace chudware {
namespace cam {

namespace {

namespace bp = boost::polygon;
using IPoint = bp::point_data<std::int32_t>;
using ISegment = bp::segment_data<std::int32_t>;

double dist(const Vec2& a, const Vec2& b) { return std::hypot(a.x - b.x, a.y - b.y); }

double dist_to_segment(const Vec2& p, const Vec2& a, const Vec2& b) {
    const double vx = b.x - a.x, vy = b.y - a.y;
    const double l2 = vx * vx + vy * vy;
    double t = l2 > 0 ? ((p.x - a.x) * vx + (p.y - a.y) * vy) / l2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(p.x - (a.x + t * vx), p.y - (a.y + t * vy));
}

// The boundary in diagram units: shifted to its bounding-box centre and scaled so the
// largest coordinate stays well inside int32.
struct Frame {
    Vec2 origin{0, 0};
    double scale = 1.0;
    Vec2 to_world(double x, double y) const { return {x / scale + origin.x, y / scale + origin.y}; }
};

}  // namespace

std::vector<MedialBranch> medial_axis(const Region& region, double step) {
    std::vector<MedialBranch> out;
    if (region.outer.size() < 3) return out;
    step = std::max(step, 1e-3);

    std::vector<const Path2*> loops{&region.outer};
    for (const Path2& h : region.holes)
        if (h.size() >= 3) loops.push_back(&h);
    Vec2 lo, hi;
    geo::bbox(region.outer, lo, hi);
    Frame f;
    f.origin = {(lo.x + hi.x) * 0.5, (lo.y + hi.y) * 0.5};
    const double half = std::max({hi.x - lo.x, hi.y - lo.y, 1e-9}) * 0.5;
    f.scale = std::min(1e4, 1e9 / half);  // 0.1 µm grid, or coarser for a huge region

    // Integer boundary segments, plus their world endpoints for radius queries.
    std::vector<ISegment> segs;
    std::vector<std::pair<Vec2, Vec2>> world;
    for (const Path2* loop : loops) {
        const size_t n = loop->size();
        std::vector<IPoint> pts;
        for (size_t i = 0; i < n; ++i) {
            const Vec2& p = (*loop)[i];
            IPoint q((std::int32_t)std::llround((p.x - f.origin.x) * f.scale),
                     (std::int32_t)std::llround((p.y - f.origin.y) * f.scale));
            if (pts.empty() || !(pts.back() == q)) pts.push_back(q);
        }
        while (pts.size() > 1 && pts.front() == pts.back()) pts.pop_back();
        if (pts.size() < 3) continue;
        for (size_t i = 0; i < pts.size(); ++i) {
            const IPoint& a = pts[i];
            const IPoint& b = pts[(i + 1) % pts.size()];
            segs.emplace_back(a, b);
            world.push_back({f.to_world(a.x(), a.y()), f.to_world(b.x(), b.y())});
        }
    }
    if (segs.size() < 3) return out;

    bp::voronoi_diagram<double> vd;
    bp::construct_voronoi(segs.begin(), segs.end(), &vd);

    using Cell = bp::voronoi_diagram<double>::cell_type;
    // The point site of a cell (a segment end), or false for a segment cell.
    auto point_site = [&](const Cell& c, Vec2& p) {
        if (!c.contains_point()) return false;
        const auto& s = world[c.source_index()];
        p = c.source_category() == bp::SOURCE_CATEGORY_SEGMENT_START_POINT ? s.first : s.second;
        return true;
    };
    auto radius_at = [&](const Cell& c, const Vec2& x) {
        Vec2 p;
        if (point_site(c, p)) return dist(x, p);
        const auto& s = world[c.source_index()];
        return dist_to_segment(x, s.first, s.second);
    };

    for (const auto& e : vd.edges()) {
        if (!e.is_primary() || !e.is_finite()) continue;
        if (&e > e.twin()) continue;  // each edge once
        const Vec2 v0 = f.to_world(e.vertex0()->x(), e.vertex0()->y());
        const Vec2 v1 = f.to_world(e.vertex1()->x(), e.vertex1()->y());
        Path2 pts{v0};
        if (e.is_curved()) {
            // Equidistant from a corner point P and a boundary line: walk the parabola by
            // the foot point on the line. X = F + h n with h = |F-P|^2 / (2 n.(P-F)).
            const Cell* pc = e.cell();
            const Cell* sc = e.twin()->cell();
            if (!pc->contains_point()) std::swap(pc, sc);
            Vec2 p;
            point_site(*pc, p);
            const auto& s = world[sc->source_index()];
            const double sx = s.second.x - s.first.x, sy = s.second.y - s.first.y;
            const double sl = std::hypot(sx, sy);
            if (sl > 1e-12) {
                const Vec2 u{sx / sl, sy / sl};
                Vec2 nrm{-u.y, u.x};
                double dp = (p.x - s.first.x) * nrm.x + (p.y - s.first.y) * nrm.y;
                if (dp < 0) { nrm = {-nrm.x, -nrm.y}; dp = -dp; }
                if (dp > 1e-12) {
                    auto foot = [&](const Vec2& v) {
                        return (v.x - s.first.x) * u.x + (v.y - s.first.y) * u.y;
                    };
                    const double t0 = foot(v0), t1 = foot(v1);
                    const int n = std::max(1, (int)std::ceil(dist(v0, v1) / step));
                    for (int k = 1; k < n; ++k) {
                        const double t = t0 + (t1 - t0) * k / n;
                        const Vec2 F{s.first.x + t * u.x, s.first.y + t * u.y};
                        const double h = ((F.x - p.x) * (F.x - p.x) + (F.y - p.y) * (F.y - p.y)) / (2 * dp);
                        pts.push_back({F.x + h * nrm.x, F.y + h * nrm.y});
                    }
                }
            }
        }
        pts.push_back(v1);
        // Keep the pieces inside the region (the diagram also covers the outside).
        const Vec2 test = pts.size() > 2 ? pts[pts.size() / 2]
                                         : Vec2{(v0.x + v1.x) * 0.5, (v0.y + v1.y) * 0.5};
        if (!geo::point_in_region(test, region)) continue;
        MedialBranch b;
        b.points = std::move(pts);
        for (const Vec2& x : b.points) b.radius.push_back(radius_at(*e.cell(), x));
        out.push_back(std::move(b));
    }
    return out;
}

std::vector<MedialBranch> chain_branches(std::vector<MedialBranch> branches, double tol) {
    std::vector<MedialBranch> out;
    std::vector<char> used(branches.size(), 0);
    auto reversed = [](MedialBranch b) {
        std::reverse(b.points.begin(), b.points.end());
        std::reverse(b.radius.begin(), b.radius.end());
        return b;
    };
    for (size_t i = 0; i < branches.size(); ++i) {
        if (used[i] || branches[i].points.empty()) continue;
        used[i] = 1;
        MedialBranch chain = branches[i];
        // Extend at the end, then at the start, while a free branch touches it.
        for (int side = 0; side < 2; ++side) {
            bool grew = true;
            while (grew) {
                grew = false;
                const Vec2 end = chain.points.back();
                for (size_t j = 0; j < branches.size(); ++j) {
                    if (used[j] || branches[j].points.empty()) continue;
                    const MedialBranch& c = branches[j];
                    MedialBranch next;
                    if (dist(c.points.front(), end) <= tol) next = c;
                    else if (dist(c.points.back(), end) <= tol) next = reversed(c);
                    else continue;
                    chain.points.insert(chain.points.end(), next.points.begin() + 1, next.points.end());
                    chain.radius.insert(chain.radius.end(), next.radius.begin() + 1, next.radius.end());
                    used[j] = 1;
                    grew = true;
                    break;
                }
            }
            chain = reversed(chain);
        }
        out.push_back(std::move(chain));
    }
    return out;
}

bool max_inscribed_circle(const Region& region, Vec2& center, double& radius) {
    radius = -1;
    Vec2 lo, hi;
    geo::bbox(region.outer, lo, hi);
    const double step = std::max(hi.x - lo.x, hi.y - lo.y) / 64.0;
    for (const MedialBranch& b : medial_axis(region, std::max(step, 1e-3)))
        for (size_t i = 0; i < b.points.size(); ++i)
            if (b.radius[i] > radius) {
                radius = b.radius[i];
                center = b.points[i];
            }
    return radius > 0;
}

}  // namespace cam
}  // namespace chudware
