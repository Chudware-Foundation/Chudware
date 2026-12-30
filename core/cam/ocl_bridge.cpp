// core/cam/ocl_bridge.cpp — Chudware tools and meshes mapped onto OpenCAMLib cutters and
// surfaces. The only translation unit that includes OpenCAMLib headers.
#include "cam/ocl_bridge.h"

#include "cam/geometry.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <utility>

#ifdef CHUDWARE_WITH_OCL
#include "ballcutter.hpp"
#include "bullcutter.hpp"
#include "ccpoint.hpp"
#include "clpoint.hpp"
#include "compositecutter.hpp"
#include "conecutter.hpp"
#include "cylcutter.hpp"
#include "fiber.hpp"
#include "interval.hpp"
#include "numeric.hpp"
#include "point.hpp"
#include "stlsurf.hpp"
#include "triangle.hpp"
#endif

namespace chudware {
namespace cam {

#ifdef CHUDWARE_WITH_OCL

namespace {

constexpr double kPi = 3.14159265358979323846;

// OpenCAMLib ignores corners higher than a cutter's length. The shank stops the tool there too.
constexpr double kShank = 1e6;

// Where a cutter pushed along `f` meets the face of `t`: the point `normal_length` along the
// face normal and `xy_length` along its horizontal direction from the cutter's axis, `height`
// above the tip. Upstream's generalFacetPush asks whether that point lies in the triangle as
// seen from above. A wall has no area there, so rounding decided, and the cutter stopped at
// places the wall never reaches.
bool face_push(double normal_length, double height, double xy_length, const ocl::Fiber& f,
               ocl::Interval& i, const ocl::Triangle& t) {
    ocl::Point n = t.upNormal();
    if (n.zParallel()) return false;  // a level face cannot stop a level push
    n.normalize();
    ocl::Point level(n.x, n.y, 0);
    level.xyNormalize();
    const ocl::Point e1 = t.p[1] - t.p[0], e2 = t.p[2] - t.p[0];
    const double d11 = e1.dot(e1), d12 = e1.dot(e2), d22 = e2.dot(e2), area = d11 * d22 - d12 * d12;
    if (!(area > 0)) return false;
    const double along = n.dot(f.dir);
    if (std::fabs(along) < 1e-12) return false;
    bool hit = false;
    // A wall stops the cutter from both sides, any other face only from above.
    for (const double side : {1.0, -1.0}) {
        const ocl::Point from = f.p1 + ocl::Point(0, 0, height) - side * normal_length * n - side * xy_length * level;
        const double s = n.dot(t.p[0] - from) / along;
        ocl::CCPoint cc(from + s * f.dir);
        const ocl::Point q = cc - t.p[0];
        const double q1 = q.dot(e1), q2 = q.dot(e2);
        const double u = (d22 * q1 - d12 * q2) / area, v = (d11 * q2 - d12 * q1) / area;
        if (u > 0 && v > 0 && u + v < 1) {
            cc.type = ocl::FACET;
            i.update(s / (f.p2 - f.p1).norm(), cc);
            hit = true;
        }
        if (n.z > 1e-9) break;
    }
    return hit;
}

// An upstream cutter with that push.
template <class Cutter>
class WallPush : public Cutter {
public:
    using Cutter::Cutter;
    bool facetPush(const ocl::Fiber& f, ocl::Interval& i, const ocl::Triangle& t) const override {
        return face_push(this->normal_length, this->center_height, this->xy_normal_length, f, i, t);
    }
};
using CylCutter = WallPush<ocl::CylCutter>;
using BallCutter = WallPush<ocl::BallCutter>;
using BullCutter = WallPush<ocl::BullCutter>;

// OpenCAMLib's ConeCutter::facetDrop (pinned commit 1a450b7, upstream issue #187) stops at
// the tip contact and places the rim `length` instead of `center_height` above the tip, so
// on a facet steeper than the cone it reports the tip touching and the cutter drops into
// the material. Against a plane the cone touches at the tip or at the uphill point of its
// rim, whichever needs the higher tip: take that one, and leave everything else (edges,
// vertices, push-cutter) to upstream.
class ExactConeCutter : public ocl::ConeCutter {
public:
    // Upstream puts `length` where its drop onto a sloped edge needs the height of the cone,
    // finds the contact in the wrong place and leaves the tip too low.
    ExactConeCutter(double d, double half_angle) : ocl::ConeCutter(d, half_angle) { length = center_height; }
    // As upstream, but the shank above the cone has no end.
    bool vertexPush(const ocl::Fiber& f, ocl::Interval& i, const ocl::Triangle& t) const override {
        bool hit = false;
        for (const ocl::Point& p : t.p) {
            if (p.z < f.p1.z) continue;
            const ocl::Point on = p.xyClosestPoint(f.p1, f.p2);
            const double q = (p - on).xyNorm(), w = width(p.z - f.p1.z);
            if (q > w) continue;
            const double reach = std::sqrt(w * w - q * q);
            ocl::CCPoint cc(p, ocl::VERTEX);
            ocl::Point ahead = on + reach * f.dir, behind = on - reach * f.dir;
            i.updateUpper(f.tval(ahead), cc);
            i.updateLower(f.tval(behind), cc);
            hit = true;
        }
        return hit;
    }
    bool facetPush(const ocl::Fiber& f, ocl::Interval& i, const ocl::Triangle& t) const override {
        const bool tip = face_push(0, 0, 0, f, i, t);
        const bool rim = face_push(0, center_height, radius, f, i, t);
        return tip || rim;
    }
    bool facetDrop(ocl::CLPoint& cl, const ocl::Triangle& t) const override {
        ocl::Point n = t.upNormal();
        if (ocl::isZero_tol(n.z)) return false;  // vertical facet: edges and vertices only
        const double a = n.x, b = n.y, c = n.z, d = -n.dot(t.p[0]);
        auto plane_z = [&](double x, double y) { return (-d - a * x - b * y) / c; };
        if (ocl::isZero_tol(n.x) && ocl::isZero_tol(n.y)) {
            ocl::CCPoint cc(cl.x, cl.y, t.p[0].z, ocl::FACET_TIP);
            return cl.liftZ_if_inFacet(cc.z, cc, t);
        }
        ocl::Point dir = n;
        dir.xyNormalize();  // downhill in XY; the rim touches uphill of the axis
        ocl::CCPoint tip(cl.x, cl.y, plane_z(cl.x, cl.y), ocl::FACET_TIP);
        ocl::CCPoint rim(cl.x - radius * dir.x, cl.y - radius * dir.y, 0.0, ocl::FACET_CYL);
        rim.z = plane_z(rim.x, rim.y);
        const double rim_tip_z = rim.z - center_height;
        if (rim_tip_z > tip.z) return cl.liftZ_if_inFacet(rim_tip_z, rim, t);
        return cl.liftZ_if_inFacet(tip.z, tip, t);
    }
};

// Tells whether a point lies inside a closed mesh, from the crossings of a ray going up from it.
class SolidTest {
public:
    explicit SolidTest(const TriMesh& m) : mesh_(m) {
        double hi = -1e300;
        for (const Vec3& v : m.verts) {
            lo_ = std::min(lo_, v.y);
            hi = std::max(hi, v.y);
        }
        // Strips along X, each with the triangles that reach into it.
        const int n = std::clamp(static_cast<int>(m.tris.size() / 16), 1, 1024);
        width_ = std::max((hi - lo_) / n, 1e-9);
        strips_.resize(n);
        for (std::size_t k = 0; k < m.tris.size(); ++k) {
            const auto [a, b] = std::minmax({m.verts[m.tris[k][0]].y, m.verts[m.tris[k][1]].y,
                                             m.verts[m.tris[k][2]].y});
            for (int s = strip(a - 1e-6), last = strip(b + 1e-6); s <= last; ++s) strips_[s].push_back(k);
        }
    }

    bool inside(double x, double y, double z) const {
        // Off-grid nudge so the ray does not run exactly through a shared edge or vertex.
        x += 1.234567e-7;
        y += 2.345678e-7;
        int crossings = 0;
        for (const std::size_t k : strips_[strip(y)]) {
            const auto& t = mesh_.tris[k];
            const Vec3& a = mesh_.verts[t[0]];
            const Vec3& b = mesh_.verts[t[1]];
            const Vec3& c = mesh_.verts[t[2]];
            const double d = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
            if (std::fabs(d) < 1e-15) continue;  // vertical or degenerate: the ray grazes it
            const double u = ((x - a.x) * (c.y - a.y) - (c.x - a.x) * (y - a.y)) / d;
            const double v = ((b.x - a.x) * (y - a.y) - (x - a.x) * (b.y - a.y)) / d;
            if (u < 0 || v < 0 || u + v > 1) continue;
            if (a.z + u * (b.z - a.z) + v * (c.z - a.z) > z) ++crossings;
        }
        return crossings % 2 == 1;
    }

private:
    int strip(double y) const {
        return static_cast<int>(std::clamp((y - lo_) / width_, 0.0, strips_.size() - 1.0));
    }

    const TriMesh& mesh_;
    double lo_ = 1e300, width_ = 1.0;
    std::vector<std::vector<std::size_t>> strips_;
};

// The closed loops a cutter's tip follows at one height while it touches the part, as
// ocl::Waterline finds them: push the cutter along a grid of lines in X and in Y, and each line
// has stretches where the cutter would be in the part. The ends of those are the points of the
// loops.
//
// Upstream joins them through a graph of every place where two stretches cross, over the whole
// area of the part (run()); its lighter graph (run2()) reads past the end of its lists on some
// parts. The graph is not needed: a loop goes from an end along its stretch to the first
// crossing, turns right there and at every crossing after it, and the next end it meets is its
// next point.
class Waterliner {
public:
    Waterliner(const ocl::STLSurf& surf, const ocl::MillingCutter& cutter) : surf_(surf), cutter_(cutter) {
        for (const ocl::Triangle& t : surf.tris) tris_.push_back(&t);
    }

    std::vector<std::vector<ocl::Point>> loops(double z, double sampling) const {
        const double r = cutter_.getRadius();
        const ocl::Point lo(surf_.bb.minpt.x - 2 * r, surf_.bb.minpt.y - 2 * r, z);
        const ocl::Point hi(surf_.bb.maxpt.x + 2 * r, surf_.bb.maxpt.y + 2 * r, z);
        // Everything above the tip counts, however high. Upstream looks only as far up as the
        // cutter's length, which its composite cutters never set.
        std::vector<const ocl::Triangle*> reach;
        for (const ocl::Triangle* t : tris_)
            if (t->bb.maxpt.z >= z) reach.push_back(t);
        const Lines lines[2] = {push(reach, lo, hi, sampling, true), push(reach, lo, hi, sampling, false)};
        std::vector<std::vector<ocl::Point>> out;
        std::vector<char> seen[2] = {std::vector<char>(lines[0].count * 2, 0),
                                     std::vector<char>(lines[1].count * 2, 0)};
        for (int axis = 0; axis < 2; ++axis)
            for (int k = 0; k < static_cast<int>(lines[axis].at.size()); ++k)
                for (const Stretch& s : lines[axis].on[k])
                    for (int up = 0; up < 2; ++up)
                        if (!seen[axis][s.id * 2 + up]) out.push_back(trace(lines, seen, axis, k, &s, up));
        return out;
    }

private:
    struct Stretch {
        double lo, hi;
        ocl::Point ends[2];
        std::size_t id;
    };
    struct Lines {
        std::vector<double> at;                // where each line lies across its own direction
        std::vector<std::vector<Stretch>> on;  // its stretches, in order along it
        std::size_t count = 0;
        // The stretch of line `k` that `v` lies in, or null.
        const Stretch* find(int k, double v) const {
            const auto& all = on[k];
            auto it = std::lower_bound(all.begin(), all.end(), v,
                                       [](const Stretch& s, double x) { return s.hi <= x; });
            return it != all.end() && it->lo < v ? &*it : nullptr;
        }
    };

    // Pushes the cutter along every line of one direction.
    Lines push(const std::vector<const ocl::Triangle*>& reach, const ocl::Point& lo, const ocl::Point& hi,
               double sampling, bool along_x) const {
        const double from = along_x ? lo.y : lo.x, to = along_x ? hi.y : hi.x, r = cutter_.getRadius();
        const double begin = along_x ? lo.x : lo.y, length = (along_x ? hi.x : hi.y) - begin;
        const int n = std::max(1, static_cast<int>((to - from) / sampling));
        Lines out;
        double at = from;
        for (int k = 0; k <= n; ++k, at += (to - from) / n) out.at.push_back(at);
        out.on.resize(out.at.size());
        // A few neighbouring lines at a time, which share most of their triangles.
        constexpr int kTogether = 8;
        pool::shared().parallel_for((n + kTogether) / kTogether, [&](int part) {
            const int first = part * kTogether, last = std::min(first + kTogether - 1, n);
            struct Near {
                double lo, hi;              // across the lines
                double along_lo, along_hi;  // and along them, from their start
                const ocl::Triangle* tri;
            };
            std::vector<Near> near;
            for (const ocl::Triangle* t : reach) {
                const double a = along_x ? t->bb.minpt.y : t->bb.minpt.x;
                const double b = along_x ? t->bb.maxpt.y : t->bb.maxpt.x;
                if (a <= out.at[last] + r && b >= out.at[first] - r) 
                    near.push_back({a, b, (along_x ? t->bb.minpt.x : t->bb.minpt.y) - begin,
                                    (along_x ? t->bb.maxpt.x : t->bb.maxpt.y) - begin, t});
            }
            std::vector<std::pair<double, double>> touch;  // where the cutter touches, apart from each other
            for (int k = first; k <= last; ++k) {
                const double v = out.at[k];
                const ocl::Fiber line = along_x ? ocl::Fiber({lo.x, v, lo.z}, {hi.x, v, lo.z})
                                                : ocl::Fiber({v, lo.y, lo.z}, {v, hi.y, lo.z});
                touch.clear();
                for (const Near& t : near) {
                    if (t.lo > v + r || t.hi < v - r) continue;
                    // The triangle can stop the cutter only this far along the line. Most of a
                    // part above the tip lies where something else stops it already.
                    const double off = std::max({t.lo - v, v - t.hi, 0.0});
                    const double half = std::sqrt(std::max(0.0, r * r - off * off)) + 1e-6;
                    const double t0 = (t.along_lo - half) / length, t1 = (t.along_hi + half) / length;
                    if (std::any_of(touch.begin(), touch.end(),
                                    [&](const auto& s) { return s.first <= t0 && t1 <= s.second; }))
                        continue;
                    ocl::Interval i;
                    cutter_.pushCutter(line, i, *t.tri);
                    if (i.empty()) continue;
                    std::pair<double, double> grown{i.lower, i.upper};
                    touch.erase(std::remove_if(touch.begin(), touch.end(), [&](const auto& s) {
                        if (s.first > grown.second || s.second < grown.first) return false;
                        grown = {std::min(grown.first, s.first), std::max(grown.second, s.second)};
                        return true;
                    }), touch.end());
                    touch.push_back(grown);
                }
                std::sort(touch.begin(), touch.end());
                for (const auto& [t0, t1] : touch) {
                    const ocl::Point p = line.point(t0), q = line.point(t1);
                    const double a0 = along_x ? p.x : p.y, a1 = along_x ? q.x : q.y;
                    if (a0 < a1) out.on[k].push_back({a0, a1, {p, q}, 0});  // nothing crosses a point
                }
            }
        });
        for (auto& on : out.on)
            for (Stretch& s : on) s.id = out.count++;
        return out;
    }

    // The loop through one end (`up`: the upper one) of stretch `s` on line `k`.
    static std::vector<ocl::Point> trace(const Lines (&lines)[2], std::vector<char> (&seen)[2],
                                         int axis, int k, const Stretch* s, int up) {
        std::vector<ocl::Point> loop;
        while (!seen[axis][s->id * 2 + up]) {
            seen[axis][s->id * 2 + up] = 1;
            loop.push_back(s->ends[up]);
            // Back along the stretch, from before the first line that crosses it.
            const auto& across = lines[1 - axis].at;
            int step = up ? -1 : 1;
            int m = static_cast<int>(
                up ? std::lower_bound(across.begin(), across.end(), s->hi) - across.begin()
                   : std::upper_bound(across.begin(), across.end(), s->lo) - across.begin() - 1);
            for (;;) {
                const Lines& other = lines[1 - axis];
                const Stretch* crossing = nullptr;
                for (m += step; m >= 0 && m < static_cast<int>(other.at.size()) &&
                                other.at[m] > s->lo && other.at[m] < s->hi; m += step)
                    if ((crossing = other.find(m, lines[axis].at[k]))) break;
                if (!crossing) break;
                // Right turn: +x to -y to -x to +y.
                if (axis == 0) step = -step;
                axis = 1 - axis;
                std::swap(k, m);
                s = crossing;
            }
            up = step > 0;
        }
        return loop;
    }

    const ocl::STLSurf& surf_;
    const ocl::MillingCutter& cutter_;
    std::vector<const ocl::Triangle*> tris_;
};

// The triangles a cutter of radius `reach` can touch from each cell of an XY grid, highest
// first, so a drop can stop at the first triangle that lies below the cutter.
//
// OpenCAMLib's BatchDropCutter copies a list of the nearby triangles for every point, drops
// against all of them, and wakes a thread per core for every batch. A draped path is many
// small batches, and over nine tenths of its CPU time went into threads waiting for each other.
class DropGrid {
public:
    DropGrid(const ocl::STLSurf& surf, double reach) {
        for (const ocl::Triangle& t : surf.tris) tris_.push_back(&t);
        std::stable_sort(tris_.begin(), tris_.end(), [](const auto* a, const auto* b) {
            return a->bb.maxpt.z > b->bb.maxpt.z;
        });
        double hi_x = -1e300, hi_y = -1e300;
        for (const ocl::Triangle* t : tris_) {
            x0_ = std::min(x0_, t->bb.minpt.x - reach);
            y0_ = std::min(y0_, t->bb.minpt.y - reach);
            hi_x = std::max(hi_x, t->bb.maxpt.x + reach);
            hi_y = std::max(hi_y, t->bb.maxpt.y + reach);
        }
        constexpr double kMaxCells = 256.0;  // along one side
        cell_ = std::max({reach * 0.5, (hi_x - x0_) / kMaxCells, (hi_y - y0_) / kMaxCells});
        // Coarser cells until the lists stay in proportion to the mesh.
        for (;; cell_ *= 2.0) {
            nx_ = static_cast<int>((hi_x - x0_) / cell_) + 1;
            ny_ = static_cast<int>((hi_y - y0_) / cell_) + 1;
            std::size_t entries = 0;
            for (const ocl::Triangle* t : tris_) {
                const Cells c = cells(*t, reach);
                entries += static_cast<std::size_t>(c.i1 - c.i0 + 1) * (c.j1 - c.j0 + 1);
            }
            if (entries <= 32 * tris_.size() + 65536 || nx_ * ny_ == 1) break;
        }
        start_.assign(static_cast<std::size_t>(nx_) * ny_ + 1, 0);
        const auto each_cell = [&](auto&& visit) {
            for (std::size_t k = 0; k < tris_.size(); ++k) {
                const Cells c = cells(*tris_[k], reach);
                for (int j = c.j0; j <= c.j1; ++j)
                    for (int i = c.i0; i <= c.i1; ++i)
                        visit(static_cast<std::size_t>(j) * nx_ + i, k);
            }
        };
        each_cell([&](std::size_t cell, std::size_t) { ++start_[cell + 1]; });
        for (std::size_t i = 1; i < start_.size(); ++i) start_[i] += start_[i - 1];
        items_.resize(start_.back());
        std::vector<std::size_t> next(start_.begin(), start_.end() - 1);
        each_cell([&](std::size_t cell, std::size_t k) { items_[next[cell]++] = tris_[k]; });
    }

    // The tip height of `cutter` dropped at (x, y) from below: `floor` where it touches nothing.
    double drop(const ocl::MillingCutter& cutter, double x, double y, double floor) const {
        const int i = index(x, x0_), j = index(y, y0_);
        if (i < 0 || j < 0 || i >= nx_ || j >= ny_) return floor;
        const std::size_t cell = static_cast<std::size_t>(j) * nx_ + i;
        ocl::CLPoint cl(x, y, floor);
        for (std::size_t k = start_[cell]; k < start_[cell + 1] && cl.below(*items_[k]); ++k)
            if (cutter.overlaps(cl, *items_[k])) cutter.dropCutter(cl, *items_[k]);
        return cl.z;
    }

private:
    struct Cells { int i0, i1, j0, j1; };
    int index(double v, double origin) const {
        // Clamped before the cast: a pattern point can be far outside the part.
        return static_cast<int>(std::floor(std::clamp((v - origin) / cell_, -1.0, 1e6)));
    }
    Cells cells(const ocl::Triangle& t, double reach) const {
        return {std::max(0, index(t.bb.minpt.x - reach, x0_)),
                std::min(nx_ - 1, index(t.bb.maxpt.x + reach, x0_)),
                std::max(0, index(t.bb.minpt.y - reach, y0_)),
                std::min(ny_ - 1, index(t.bb.maxpt.y + reach, y0_))};
    }

    std::vector<const ocl::Triangle*> tris_, items_;  // items_: the cells' lists, one after another
    std::vector<std::size_t> start_;                  // where each cell's list starts
    double x0_ = 1e300, y0_ = 1e300, cell_ = 1.0;
    int nx_ = 1, ny_ = 1;
};

}  // namespace

struct OclSurface::Impl {
    TriMesh mesh;
    ocl::STLSurf surf;
    // Every cutter part is owned here (a CompositeCutter keeps raw pointers to its parts).
    std::vector<std::unique_ptr<ocl::MillingCutter>> parts;
    const ocl::MillingCutter* cutter = nullptr;
    double lift = 0.0;  // the grown cutter's tip sits this far below the real tool's tip
    std::unique_ptr<DropGrid> grid;
    std::once_flag water_once;  // for the two below, built on first use
    std::unique_ptr<Waterliner> water;
    std::unique_ptr<SolidTest> solid;

    template <class C, class... A>
    C* own(A&&... args) {
        auto p = std::make_unique<C>(std::forward<A>(args)...);
        C* raw = p.get();
        parts.push_back(std::move(p));
        return raw;
    }
    // A ball of diameter d1 blended tangentially into a cone of half-angle `half` that
    // widens to diameter d2 (OpenCAMLib's BallConeCutter layout, built from owned parts).
    const ocl::MillingCutter* ball_cone(double d1, double d2, double half) {
        auto* comp = own<ocl::CompositeCutter>();
        auto* ball = own<BallCutter>(d1, kShank);
        auto* cone = own<ExactConeCutter>(d2, half);
        const double r1 = d1 * 0.5, r2 = d2 * 0.5;
        const double rcontact = r1 * std::cos(half);
        const double h1 = r1 - std::sqrt(r1 * r1 - rcontact * rcontact);
        const double cone_off = -(rcontact / std::tan(half) - h1);
        const double h2 = r2 / std::tan(half) + cone_off;
        comp->addCutter(*ball, rcontact, h1, 0.0);
        comp->addCutter(*cone, r2, h2, cone_off);
        return comp;
    }
};

bool OclSurface::available() { return true; }

std::unique_ptr<OclSurface> OclSurface::make(const TriMesh& mesh, const Tool& tool,
                                             double stock_to_leave) {
    if (mesh.tris.empty() || tool.diameter <= 0) return nullptr;
    auto impl = std::make_unique<Impl>();
    const double s = std::max(0.0, stock_to_leave);
    const double d = tool.diameter, r = d * 0.5;
    const double cr = std::clamp(tool.corner_radius, 0.0, r);
    switch (tool.type) {
        case ToolType::EndmillFlat: case ToolType::SlotMill: case ToolType::FaceMill:
            impl->cutter = s > 0 ? (ocl::MillingCutter*)impl->own<BullCutter>(d + 2 * s, s, kShank)
                                 : impl->own<CylCutter>(d, kShank);
            break;
        case ToolType::EndmillBall:
            if (tool.taper_angle > 0 && tool.taper_angle < 45 && tool.shank_diameter > d)
                impl->cutter = impl->ball_cone(d + 2 * s, tool.shank_diameter + 2 * s,
                                               tool.taper_angle * kPi / 180.0);
            else
                impl->cutter = impl->own<BallCutter>(d + 2 * s, kShank);
            break;
        case ToolType::EndmillBull:
            if (cr >= r - 1e-9)
                impl->cutter = impl->own<BallCutter>(d + 2 * s, kShank);
            else if (cr + s <= 1e-9)
                impl->cutter = impl->own<CylCutter>(d, kShank);
            else
                impl->cutter = impl->own<BullCutter>(d + 2 * s, cr + s, kShank);
            break;
        case ToolType::VBit: case ToolType::ChamferMill: case ToolType::SpotDrill:
        case ToolType::CenterDrill: {
            if (tool.tip_angle <= 0 || tool.tip_angle >= 180) return nullptr;
            const double half = tool.tip_angle * 0.5 * kPi / 180.0;
            impl->cutter = s > 0 ? impl->ball_cone(2 * s, d + 2 * s, half)
                                 : impl->own<ExactConeCutter>(d, half);
            break;
        }
        default:
            return nullptr;  // lathe inserts, drills, taps, cutting heads, probes
    }
    impl->lift = s;
    impl->mesh = mesh;
    for (const auto& t : mesh.tris) {
        const Vec3& p = mesh.verts[t[0]];
        const Vec3& q = mesh.verts[t[1]];
        const Vec3& w = mesh.verts[t[2]];
        const double ux = q.x - p.x, uy = q.y - p.y, uz = q.z - p.z;
        const double vx = w.x - p.x, vy = w.y - p.y, vz = w.z - p.z;
        const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
        if (cx * cx + cy * cy + cz * cz < 1e-20) continue;  // degenerate: no normal
        impl->surf.addTriangle(ocl::Triangle(ocl::Point(p.x, p.y, p.z), ocl::Point(q.x, q.y, q.z),
                                             ocl::Point(w.x, w.y, w.z)));
    }
    if (impl->surf.size() == 0) return nullptr;
    impl->grid = std::make_unique<DropGrid>(impl->surf, impl->cutter->getRadius());
    return std::unique_ptr<OclSurface>(new OclSurface(std::move(impl)));
}

OclSurface::OclSurface(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OclSurface::~OclSurface() = default;

std::vector<double> OclSurface::drop(const std::vector<Vec2>& xy, double floor_z) const {
    std::vector<double> out(xy.size(), floor_z);
    const double start = floor_z - impl_->lift;
    // Chunks big enough to be worth a thread; a short row runs right here.
    constexpr std::size_t kChunk = 256;
    const auto chunk = [&](int c) {
        const std::size_t first = c * kChunk, last = std::min(xy.size(), first + kChunk);
        for (std::size_t i = first; i < last; ++i)
            out[i] = std::max(floor_z, impl_->grid->drop(*impl_->cutter, xy[i].x, xy[i].y, start) +
                                           impl_->lift);
    };
    const int chunks = static_cast<int>((xy.size() + kChunk - 1) / kChunk);
    if (chunks == 1) chunk(0);
    else if (chunks > 1) pool::shared().parallel_for(chunks, chunk);
    return out;
}

std::vector<Vec3> OclSurface::drop_path(const Path2& path, double floor_z, double sampling,
                                        double tolerance, bool closed) const {
    std::vector<Vec3> out;
    if (path.empty()) return out;
    sampling = std::max(sampling, 1e-3);
    tolerance = std::max(tolerance, 1e-4);
    // Uniform samples first: every vertex, and no step longer than `sampling`.
    Path2 xy{path[0]};
    const size_t n = path.size(), segs = closed && n > 2 ? n : n - 1;
    for (size_t i = 0; i < segs; ++i) {
        const Vec2& a = path[i];
        const Vec2& b = path[(i + 1) % n];
        const double len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 1e-9) continue;
        const int steps = std::max(1, (int)std::ceil(len / sampling));
        for (int k = 1; k <= steps; ++k) {
            const double t = (double)k / steps;
            xy.push_back({a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)});
        }
    }
    std::vector<double> z = drop(xy, floor_z);
    out.reserve(xy.size());
    for (size_t i = 0; i < xy.size(); ++i) out.push_back({xy[i].x, xy[i].y, z[i]});
    // Then refine: the machine moves straight between points, so halve every step whose
    // midpoint on the cutter-location surface is more than `tolerance` off that line.
    // One parallel drop per pass; a step shorter than the tolerance is never split.
    std::vector<char> settled(out.size(), 0);
    for (int pass = 0; pass < 16; ++pass) {
        std::vector<size_t> at;
        Path2 mids;
        for (size_t i = 0; i + 1 < out.size(); ++i) {
            if (settled[i]) continue;
            const Vec3& a = out[i];
            const Vec3& b = out[i + 1];
            if (std::hypot(b.x - a.x, b.y - a.y) < 2 * tolerance) { settled[i] = 1; continue; }
            at.push_back(i);
            mids.push_back({(a.x + b.x) * 0.5, (a.y + b.y) * 0.5});
        }
        if (mids.empty()) break;
        const std::vector<double> mz = drop(mids, floor_z);
        std::vector<Vec3> next;
        std::vector<char> next_settled;
        next.reserve(out.size() + mids.size());
        size_t k = 0;
        for (size_t i = 0; i < out.size(); ++i) {
            next.push_back(out[i]);
            next_settled.push_back(settled[i]);
            if (k < at.size() && at[k] == i) {
                const double chord = (out[i].z + out[i + 1].z) * 0.5;
                if (std::fabs(mz[k] - chord) > tolerance) {
                    next.push_back({mids[k].x, mids[k].y, mz[k]});
                    next_settled.push_back(0);
                } else {
                    next_settled.back() = 1;
                }
                ++k;
            }
        }
        out.swap(next);
        settled.swap(next_settled);
    }
    return out;
}

std::vector<Path2> OclSurface::waterline(double z, double sampling) const {
    std::vector<Path2> out;
    std::call_once(impl_->water_once, [&] {
        impl_->water = std::make_unique<Waterliner>(impl_->surf, *impl_->cutter);
        impl_->solid = std::make_unique<SolidTest>(impl_->mesh);
    });
    const auto before = [](const Vec2& a, const Vec2& b) {
        return a.x != b.x ? a.x < b.x : a.y < b.y;
    };
    for (const auto& loop : impl_->water->loops(z - impl_->lift, std::max(sampling, 1e-3))) {
        Path2 p;
        p.reserve(loop.size());
        for (const auto& q : loop) {
            if (!p.empty() && std::hypot(p.back().x - q.x, p.back().y - q.y) < 1e-9) continue;
            p.push_back({q.x, q.y});
        }
        while (p.size() > 1 && std::hypot(p.front().x - p.back().x, p.front().y - p.back().y) < 1e-9)
            p.pop_back();
        if (p.size() < 3) continue;
        // Every loop starts at its lowest point in X, and the loops come in that order.
        size_t first = 0;
        for (size_t i = 1; i < p.size(); ++i)
            if (before(p[i], p[first])) first = i;
        std::rotate(p.begin(), p.begin() + first, p.end());
        out.push_back(std::move(p));
    }
    std::sort(out.begin(), out.end(), [&](const Path2& a, const Path2& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), before);
    });
    // OpenCAMLib works on surfaces, not solids: inside a closed part the tool also
    // "fits", and those loops come back too. A loop is real when the space on its free
    // side (outside a loop nested an even number of times, inside an odd one) is not
    // inside the part. Single edges can give the wrong answer where the loop runs along a
    // face at this very height, so most of the edges looked at decide.
    std::vector<Path2> real;
    for (size_t i = 0; i < out.size(); ++i) {
        const Path2& p = out[i];
        int depth = 0;
        for (size_t j = 0; j < out.size(); ++j)
            if (j != i && geo::loop_in_polygon(p, out[j])) ++depth;
        // Left normal of an edge points into a CCW loop.
        const double side = (geo::is_ccw(p) ? 1.0 : -1.0) * (depth % 2 == 1 ? 1.0 : -1.0);
        constexpr size_t kMajority = 4;  // of 7
        size_t inside = 0, free = 0;
        for (size_t k = 0; inside < kMajority && free < kMajority; ++k) {
            const size_t at = k * p.size() / (2 * kMajority - 1);
            const Vec2& a = p[at];
            const Vec2& b = p[(at + 1) % p.size()];
            const double len = std::hypot(b.x - a.x, b.y - a.y);
            const double eps = std::min(1e-3, len * 0.25);
            const double fx = (a.x + b.x) * 0.5 - side * eps * (b.y - a.y) / len;
            const double fy = (a.y + b.y) * 0.5 + side * eps * (b.x - a.x) / len;
            ++(impl_->solid->inside(fx, fy, z) ? inside : free);
        }
        if (free == kMajority) real.push_back(p);
    }
    return real;
}

#else  // !CHUDWARE_WITH_OCL

struct OclSurface::Impl {};
bool OclSurface::available() { return false; }
std::unique_ptr<OclSurface> OclSurface::make(const TriMesh&, const Tool&, double) { return nullptr; }
OclSurface::OclSurface(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OclSurface::~OclSurface() = default;
std::vector<double> OclSurface::drop(const std::vector<Vec2>& xy, double floor_z) const {
    return std::vector<double>(xy.size(), floor_z);
}
std::vector<Vec3> OclSurface::drop_path(const Path2&, double, double, double, bool) const { return {}; }
std::vector<Path2> OclSurface::waterline(double, double) const { return {}; }

#endif

}  // namespace cam
}  // namespace chudware
