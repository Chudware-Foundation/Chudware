#include "doc/explode_plan.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

namespace chudware::doc {

using Eigen::Matrix3d;
using Eigen::Vector3d;

Vector3d ExplodePlan::offset(const std::string& id, double factor) const {
    Vector3d out = Vector3d::Zero();
    const auto it = parts.find(id);
    if (it == parts.end()) return out;
    const double at = std::clamp(factor, 0.0, 1.0) * std::max(stages, 1);
    for (const ExplodeLeg& leg : it->second)
        out += leg.vector * std::clamp(at - leg.stage, 0.0, 1.0);
    return out;
}

std::map<std::string, Vector3d> ExplodePlan::offsets(double factor) const {
    std::map<std::string, Vector3d> out;
    for (const auto& [id, legs] : parts) out.emplace(id, offset(id, factor));
    return out;
}

std::map<std::string, std::string> explode_parents(
    const std::map<std::string, std::vector<ExplodeLeg>>& parts) {
    // A part shares every leg of the part it was fitted to, so its parent is the component
    // with the most legs among those whose legs all appear in its own.
    const auto same = [](const ExplodeLeg& a, const ExplodeLeg& b) {
        return a.stage == b.stage && (a.vector - b.vector).norm() < 1e-6;
    };
    std::map<int, std::vector<const std::string*>> by_last_stage;
    for (const auto& [id, legs] : parts)
        if (!legs.empty()) by_last_stage[legs.back().stage].push_back(&id);
    std::map<std::string, std::string> out;
    for (const auto& [id, legs] : parts) {
        std::size_t best = 0;
        std::string parent;
        for (const ExplodeLeg& own : legs) {
            const auto group = by_last_stage.find(own.stage);
            if (group == by_last_stage.end()) continue;
            for (const std::string* other : group->second) {
                const auto& theirs = parts.at(*other);
                if (*other == id || theirs.size() >= legs.size() || theirs.size() <= best) continue;
                if (std::all_of(theirs.begin(), theirs.end(), [&](const ExplodeLeg& leg) {
                        return std::any_of(legs.begin(), legs.end(),
                                           [&](const ExplodeLeg& l) { return same(l, leg); });
                    })) {
                    best = theirs.size();
                    parent = *other;
                }
            }
        }
        out.emplace(id, parent);
    }
    return out;
}

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
using Corner = std::array<float, 3>;

// A part's triangles seen along one direction: (x, y) across it, h along it, with the
// facing triangles binned on an x/y grid so a ray only meets the few in its cell.
struct View {
    std::vector<Corner> pts;
    std::vector<std::array<uint32_t, 3>> tris;  // edge-on triangles dropped
    std::vector<int8_t> up;                     // +1: outward normal along +h, -1: against it
    float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    int nx = 1, ny = 1;
    double cx = 1.0, cy = 1.0;  // cell size
    std::vector<uint32_t> start, items;

    int col(double x) const { return static_cast<int>(std::clamp((x - lo[0]) / cx, 0.0, nx - 1.0)); }
    int row(double y) const { return static_cast<int>(std::clamp((y - lo[1]) / cy, 0.0, ny - 1.0)); }
    std::size_t bytes() const {
        return pts.size() * 12 + tris.size() * 13 + (start.size() + items.size()) * 4;
    }
};

double cross2(const Corner& a, const Corner& b, double x, double y) {
    return (static_cast<double>(b[0]) - a[0]) * (y - a[1]) -
           (static_cast<double>(b[1]) - a[1]) * (x - a[0]);
}

// Side of the directed edge a->b, computed from the same end whichever triangle asks, so a
// ray through a shared edge belongs to exactly one of its two triangles.
double edge_side(const Corner& a, const Corner& b, double x, double y) {
    if (b[0] < a[0] || (b[0] == a[0] && b[1] < a[1])) return -cross2(b, a, x, y);
    return cross2(a, b, x, y);
}

bool covers(const Corner& a, const Corner& b, const Corner& c, double x, double y) {
    const auto in = [&](const Corner& p, const Corner& q) {
        const double s = edge_side(p, q, x, y);
        if (s != 0.0) return s > 0.0;
        return q[1] < p[1] || (q[1] == p[1] && q[0] < p[0]);
    };
    return cross2(a, b, c[0], c[1]) > 0.0 ? in(a, b) && in(b, c) && in(c, a)
                                         : in(a, c) && in(c, b) && in(b, a);
}

View make_view(const ExplodeInput& part, const Matrix3d& basis) {
    View v;
    for (const ExplodePiece& piece : part.pieces) {
        if (!piece.pos || !piece.idx) continue;
        const Matrix3d m = basis * piece.linear;
        const Vector3d t = basis * piece.origin;
        const bool mirrored = m.determinant() < 0.0;
        const auto base = static_cast<uint32_t>(v.pts.size());
        const auto& pos = *piece.pos;
        for (std::size_t i = 0; i + 2 < pos.size(); i += 3) {
            const Vector3d p = m * Vector3d(pos[i], pos[i + 1], pos[i + 2]) + t;
            v.pts.push_back({static_cast<float>(p.x()), static_cast<float>(p.y()),
                             static_cast<float>(p.z())});
        }
        const auto& idx = *piece.idx;
        for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
            const std::array<uint32_t, 3> tri{base + idx[i], base + idx[i + 1], base + idx[i + 2]};
            const auto &a = v.pts[tri[0]], &b = v.pts[tri[1]], &c = v.pts[tri[2]];
            const double area = cross2(a, b, c[0], c[1]);
            const double reach = std::max({std::abs(double(b[0]) - a[0]), std::abs(double(b[1]) - a[1]),
                                           std::abs(double(c[0]) - a[0]), std::abs(double(c[1]) - a[1])});
            if (std::abs(area) <= 1e-9 * reach * reach) continue;
            v.tris.push_back(tri);
            v.up.push_back((area > 0.0) != mirrored ? 1 : -1);
        }
    }
    if (v.pts.empty()) return v;
    for (int k = 0; k < 3; ++k) v.lo[k] = v.hi[k] = v.pts.front()[k];
    for (const auto& p : v.pts)
        for (int k = 0; k < 3; ++k) {
            v.lo[k] = std::min(v.lo[k], p[k]);
            v.hi[k] = std::max(v.hi[k], p[k]);
        }
    const double w = std::max(1e-6, double(v.hi[0]) - v.lo[0]);
    const double h = std::max(1e-6, double(v.hi[1]) - v.lo[1]);
    const double cells = std::clamp(0.5 * static_cast<double>(v.tris.size()), 1.0, 65536.0);
    v.nx = static_cast<int>(std::clamp(std::sqrt(cells * w / h), 1.0, 512.0));
    v.ny = static_cast<int>(std::clamp(cells / v.nx, 1.0, 512.0));
    v.cx = w / v.nx;
    v.cy = h / v.ny;
    v.start.assign(static_cast<std::size_t>(v.nx) * v.ny + 1, 0);
    const auto each_cell = [&](std::size_t t, const auto& fn) {
        const auto &a = v.pts[v.tris[t][0]], &b = v.pts[v.tris[t][1]], &c = v.pts[v.tris[t][2]];
        const int x0 = v.col(std::min({a[0], b[0], c[0]})), x1 = v.col(std::max({a[0], b[0], c[0]}));
        const int y0 = v.row(std::min({a[1], b[1], c[1]})), y1 = v.row(std::max({a[1], b[1], c[1]}));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) fn(static_cast<std::size_t>(y) * v.nx + x);
    };
    for (std::size_t t = 0; t < v.tris.size(); ++t)
        each_cell(t, [&](std::size_t c) { ++v.start[c + 1]; });
    for (std::size_t c = 1; c < v.start.size(); ++c) v.start[c] += v.start[c - 1];
    v.items.resize(v.start.back());
    std::vector<uint32_t> at(v.start.begin(), v.start.end() - 1);
    for (std::size_t t = 0; t < v.tris.size(); ++t)
        each_cell(t, [&](std::size_t c) { v.items[at[c]++] = static_cast<uint32_t>(t); });
    return v;
}

using Spans = std::vector<std::pair<double, double>>;
using Hits = std::vector<std::pair<double, int>>;

// The solid stretches of a part along the ray at (x, y).
void cast(const View& v, double x, double y, Hits& hits, Spans& out) {
    hits.clear();
    out.clear();
    if (v.start.empty() || x < v.lo[0] || x > v.hi[0] || y < v.lo[1] || y > v.hi[1]) return;
    const std::size_t cell = static_cast<std::size_t>(v.row(y)) * v.nx + v.col(x);
    for (uint32_t k = v.start[cell]; k < v.start[cell + 1]; ++k) {
        const uint32_t t = v.items[k];
        const auto &a = v.pts[v.tris[t][0]], &b = v.pts[v.tris[t][1]], &c = v.pts[v.tris[t][2]];
        if (!covers(a, b, c, x, y)) continue;
        const double area = cross2(a, b, c[0], c[1]);
        const double wb = cross2(c, a, x, y) / area, wc = cross2(a, b, x, y) / area;
        hits.emplace_back(a[2] + wb * (double(b[2]) - a[2]) + wc * (double(c[2]) - a[2]), v.up[t]);
    }
    std::sort(hits.begin(), hits.end());
    int depth = 0;
    double from = 0.0;
    for (const auto& [h, up] : hits) {
        if (up < 0 && depth++ == 0) from = h;
        if (up > 0 && --depth == 0) out.emplace_back(from, h);
        if (depth < 0) break;
    }
    if (depth == 0) return;
    // An open mesh has no inside: every sheet the ray meets counts by itself.
    out.clear();
    for (const auto& hit : hits) out.emplace_back(hit.first, hit.first);
}

// The part of a triangle inside a rectangle (Sutherland-Hodgman); x, y, h per corner.
void clip(const Corner& a, const Corner& b, const Corner& c, const double rect[4],
          std::vector<Vector3d>& poly, std::vector<Vector3d>& tmp) {
    poly = {Vector3d(a[0], a[1], a[2]), Vector3d(b[0], b[1], b[2]), Vector3d(c[0], c[1], c[2])};
    for (int side = 0; side < 4 && !poly.empty(); ++side) {
        const int k = side & 1;
        const double sign = side < 2 ? 1.0 : -1.0, limit = rect[side];
        tmp.clear();
        for (std::size_t i = 0; i < poly.size(); ++i) {
            const Vector3d &p = poly[i], &q = poly[(i + 1) % poly.size()];
            const double dp = sign * (p[k] - limit), dq = sign * (q[k] - limit);
            if (dp >= 0.0) tmp.push_back(p);
            if ((dp >= 0.0) != (dq >= 0.0)) tmp.push_back(p + (q - p) * (dp / (dp - dq)));
        }
        poly.swap(tmp);
    }
}

// How far along +h (-h when `flip`) the part reaches inside a rectangle.
double reach_in(const View& v, const double rect[4], bool flip) {
    double best = -kInf;
    std::vector<Vector3d> poly, tmp;
    for (const auto& tri : v.tris) {
        const auto &p = v.pts[tri[0]], &q = v.pts[tri[1]], &r = v.pts[tri[2]];
        if (std::max({p[0], q[0], r[0]}) < rect[0] || std::min({p[0], q[0], r[0]}) > rect[2] ||
            std::max({p[1], q[1], r[1]}) < rect[1] || std::min({p[1], q[1], r[1]}) > rect[3])
            continue;
        clip(p, q, r, rect, poly, tmp);
        for (const Vector3d& c : poly) best = std::max(best, flip ? -c.z() : c.z());
    }
    return best;
}

// What stands between two parts when the first slides towards the second.
struct Pair {
    double hit = kInf;   // free travel before they meet
    double clear = 0.0;  // travel that takes the first entirely past the second
    bool touch = false;  // they overlap where they are
};

// Does the solid `a`, pushed along +h, run into `b`? Parts modelled overlapping (a screw in
// its tapping bore) may slide apart or along each other, but not deeper into each other.
double ray_hit(const Spans& a, const Spans& b, double shift, double tol, bool& overlap) {
    double hit = kInf;
    for (const auto& [a0, a1] : a)
        for (const auto& [lo, hi] : b) {
            const double b0 = lo + shift, b1 = hi + shift;
            if (b1 - a0 <= tol) continue;  // behind
            if (a1 - b0 <= tol) {
                hit = std::min(hit, std::max(0.0, b0 - a1));
                continue;
            }
            overlap = true;
            if (a1 < b1 - tol && a0 < b0 - tol) hit = 0.0;
        }
    return hit;
}

// `a` slides along +h (or -h when `flip`) towards `b`, which sits at `shift` relative to
// where its view puts it. Contacts narrower than `eps` are ignored: they are the facets of
// a round pin in a round hole, not a collision.
Pair test_pair(const View& a, const View& b, const Vector3d& shift, bool flip, double eps, double tol) {
    Pair out;
    const double rect[4] = {std::max<double>(a.lo[0], b.lo[0] + shift.x()) + eps,
                            std::max<double>(a.lo[1], b.lo[1] + shift.y()) + eps,
                            std::min<double>(a.hi[0], b.hi[0] + shift.x()) - eps,
                            std::min<double>(a.hi[1], b.hi[1] + shift.y()) - eps};
    if (rect[0] >= rect[2] || rect[1] >= rect[3]) return out;
    const double sign = flip ? -1.0 : 1.0;
    const double rear = flip ? -double(a.hi[2]) : double(a.lo[2]);  // the moving part's back end
    if ((flip ? -(b.lo[2] + shift.z()) : b.hi[2] + shift.z()) - rear <= tol) return out;

    // One sample per grid cell and part, on the largest facing triangle there, so a thin
    // wall seen edge-on is met by rays however coarse the grid is; plus an even grid.
    constexpr int kGrid = 40, kEven = 14;
    struct Sample { double area = 0.0, x = 0.0, y = 0.0; };
    std::vector<Sample> cells(2 * kGrid * kGrid);
    std::vector<Vector3d> poly, tmp;
    const double sx = kGrid / (rect[2] - rect[0]), sy = kGrid / (rect[3] - rect[1]);
    const auto collect = [&](const View& v, const Vector3d& at, int facing, std::size_t base, bool top) {
        const double local[4] = {rect[0] - at.x(), rect[1] - at.y(), rect[2] - at.x(), rect[3] - at.y()};
        const int x0 = v.col(local[0]), x1 = v.col(local[2]), y0 = v.row(local[1]), y1 = v.row(local[3]);
        const bool all = static_cast<double>(x1 - x0 + 1) * (y1 - y0 + 1) > 0.5 * v.nx * v.ny;
        std::vector<uint32_t> list;
        if (!all) {
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const std::size_t c = static_cast<std::size_t>(y) * v.nx + x;
                    list.insert(list.end(), v.items.begin() + v.start[c], v.items.begin() + v.start[c + 1]);
                }
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
        }
        const std::size_t count = all ? v.tris.size() : list.size();
        for (std::size_t i = 0; i < count; ++i) {
            const uint32_t t = all ? static_cast<uint32_t>(i) : list[i];
            const auto &p = v.pts[v.tris[t][0]], &q = v.pts[v.tris[t][1]], &r = v.pts[v.tris[t][2]];
            const auto [mnx, mxx] = std::minmax({p[0], q[0], r[0]});
            const auto [mny, mxy] = std::minmax({p[1], q[1], r[1]});
            if (mxx < local[0] || mnx > local[2] || mxy < local[1] || mny > local[3]) continue;
            Vector3d mid = Vector3d::Zero();
            double area = 0.0;
            if (mnx >= local[0] && mxx <= local[2] && mny >= local[1] && mxy <= local[3]) {
                mid = Vector3d(double(p[0]) + q[0] + r[0], double(p[1]) + q[1] + r[1], 0) / 3.0;
                area = std::abs(cross2(p, q, r[0], r[1]));
                if (top) {
                    const float far = flip ? std::min({p[2], q[2], r[2]}) : std::max({p[2], q[2], r[2]});
                    out.clear = std::max(out.clear, sign * (far + at.z()) - rear);
                }
            } else {
                clip(p, q, r, local, poly, tmp);
                if (poly.size() < 3) continue;
                for (std::size_t k = 0; k < poly.size(); ++k) {
                    mid += poly[k] / static_cast<double>(poly.size());
                    if (top) out.clear = std::max(out.clear, sign * (poly[k].z() + at.z()) - rear);
                    const Vector3d &e = poly[k], &f = poly[(k + 1) % poly.size()];
                    area += e.x() * f.y() - e.y() * f.x();
                }
                area = std::abs(area);
            }
            if (v.up[t] * sign * facing <= 0) continue;
            const double x = mid.x() + at.x(), y = mid.y() + at.y();
            const int cx = static_cast<int>(std::clamp((x - rect[0]) * sx, 0.0, kGrid - 1.0));
            const int cy = static_cast<int>(std::clamp((y - rect[1]) * sy, 0.0, kGrid - 1.0));
            Sample& s = cells[base + static_cast<std::size_t>(cy) * kGrid + cx];
            if (area > s.area) s = {area, x, y};
        }
    };
    collect(a, Vector3d::Zero(), +1, 0, false);
    collect(b, shift, -1, kGrid * kGrid, true);
    for (int i = 0; i < kEven * kEven; ++i)
        cells.push_back({1.0, rect[0] + (rect[2] - rect[0]) * (i % kEven + 0.5) / kEven,
                         rect[1] + (rect[3] - rect[1]) * (i / kEven + 0.5) / kEven});

    Hits hits;
    Spans sa, sb;
    const auto probe = [&](double x, double y) {
        cast(a, x, y, hits, sa);
        if (sa.empty()) return kInf;
        cast(b, x - shift.x(), y - shift.y(), hits, sb);
        if (sb.empty()) return kInf;
        if (flip)
            for (Spans* s : {&sa, &sb})
                for (auto& span : *s) span = {-span.second, -span.first};
        return ray_hit(sa, sb, sign * shift.z(), tol, out.touch);
    };
    std::vector<std::array<double, 3>> found;
    for (const Sample& s : cells) {
        if (s.area <= 0.0) continue;
        const double t = probe(s.x, s.y);
        if (t < kInf) found.push_back({t, s.x, s.y});
    }
    std::sort(found.begin(), found.end());
    const double around[4][2] = {{eps, 0.0}, {-eps, 0.0}, {0.0, eps}, {0.0, -eps}};
    for (const auto& [t, x, y] : found) {
        if (t >= out.hit) break;
        double worst = t;
        for (const auto& step : around) {
            worst = std::max(worst, probe(x + step[0], y + step[1]));
            if (worst >= out.hit) break;
        }
        out.hit = std::min(out.hit, worst);
    }
    return out;
}

struct Planner {
    const std::vector<ExplodeInput>& in;
    const ExplodeParallel& parallel;
    const int n;
    double size = 1.0, gap = 1.0;  // assembly diagonal; free space left between parts

    struct Part {
        Vector3d lo, hi;
        double diag = 0.0, volume = 0.0;
        std::vector<int> directions;                  // candidates, own geometry first
        std::set<int> guided;                         // those its shared bores and faces suggest
        std::map<std::pair<int, int>, double> bores;  // (neighbour, axis) -> shared radius
    };
    std::vector<Part> parts;
    std::vector<Vector3d> axes;   // direction d = axes[d / 2] * (d % 2 ? -1 : 1)
    std::vector<Matrix3d> bases;  // rows x, y, axis
    std::vector<Vector3d> off;

    // Parts still together share a unit; unit 0 holds the part that never moves.
    std::vector<int> unit;
    struct Unit {
        std::vector<int> members;
        int rides = -1;   // the part it was fitted to, once that moved
        int origin = -1;  // the base of the unit it was taken from
    };
    std::vector<Unit> units;

    struct Move { int round; Vector3d vector; std::vector<int> parts; };
    std::vector<Move> moves;
    std::set<int> tight;
    std::vector<int> axis_use;

    // Views are rebuilt on demand; a large assembly's do not all fit at once.
    struct Cached { std::shared_ptr<const View> view; uint64_t used = 0; };
    std::mutex mtx;
    std::map<std::pair<int, int>, Cached> views;
    std::size_t view_bytes = 0;
    uint64_t clock = 0;

    struct Row { int other; Pair pair; };
    std::map<std::tuple<int, int, int>, std::vector<Row>> rows;  // (part, direction, loose)
    std::map<std::array<int64_t, 6>, double> moved_hits;         // parts no longer as assembled
    std::map<std::tuple<int, int, int>, double> rims;            // (part, neighbour, direction)

    Planner(const std::vector<ExplodeInput>& inputs, double spacing, const ExplodeParallel& par)
        : in(inputs), parallel(par), n(static_cast<int>(inputs.size())), parts(inputs.size()),
          off(inputs.size(), Vector3d::Zero()), unit(inputs.size(), 0), units(1) {
        Vector3d lo = Vector3d::Constant(kInf), hi = -lo;
        for (int i = 0; i < n; ++i) {
            units[0].members.push_back(i);
            Part& p = parts[i];
            p.lo = Vector3d::Constant(kInf);
            p.hi = -p.lo;
            for (const ExplodePiece& piece : in[i].pieces) {
                if (!piece.pos) continue;
                for (std::size_t k = 0; k + 2 < piece.pos->size(); k += 3) {
                    const Vector3d w = piece.linear * Vector3d((*piece.pos)[k], (*piece.pos)[k + 1],
                                                               (*piece.pos)[k + 2]) + piece.origin;
                    p.lo = p.lo.cwiseMin(w);
                    p.hi = p.hi.cwiseMax(w);
                }
            }
            lo = lo.cwiseMin(p.lo);
            hi = hi.cwiseMax(p.hi);
            p.diag = (p.hi - p.lo).norm();
        }
        size = std::max((hi - lo).norm(), 1e-6);
        gap = 0.05 * size * spacing;
        for (Part& p : parts)
            p.volume = (p.hi - p.lo).cwiseMax(Vector3d::Constant(1e-3 * size)).prod();
        for (int k = 0; k < 3; ++k) add_axis(Vector3d::Unit(k));
    }

    int add_axis(Vector3d d) {
        d.normalize();
        for (int k = 0; k < 3; ++k)
            if (std::abs(d[k]) > 1.0 - 1e-5) d = Vector3d(Vector3d::Unit(k) * (d[k] > 0 ? 1.0 : -1.0));
        for (std::size_t i = 0; i < axes.size(); ++i)
            if (std::abs(axes[i].dot(d)) > 1.0 - 1e-6) return static_cast<int>(i);
        const Vector3d x = d.unitOrthogonal();
        Matrix3d b;
        b.row(0) = x;
        b.row(1) = d.cross(x);
        b.row(2) = d;
        axes.push_back(d);
        bases.push_back(b);
        axis_use.push_back(0);
        return static_cast<int>(axes.size()) - 1;
    }
    Vector3d dir(int d) const { return axes[d / 2] * (d % 2 ? -1.0 : 1.0); }

    bool boxes_near(int i, int j, double pad) const {
        return ((parts[i].lo.array() - pad <= parts[j].hi.array()) &&
                (parts[j].lo.array() - pad <= parts[i].hi.array())).all();
    }
    void box_of(const std::vector<int>& list, Vector3d& lo, Vector3d& hi) const {
        lo = Vector3d::Constant(kInf);
        hi = -lo;
        for (int i : list) {
            lo = lo.cwiseMin(parts[i].lo);
            hi = hi.cwiseMax(parts[i].hi);
        }
    }

    // Directions worth trying: the axes of bores a part shares with a neighbour, the normals
    // of oblique faces it lies against, then the world axes.
    void find_directions() {
        const double slack = std::max(1e-3 * size, 0.05);
        for (int i = 0; i < n; ++i) {
            std::map<int, int> votes;
            for (int j = 0; j < n; ++j) {
                if (j == i || !boxes_near(i, j, slack)) continue;
                for (const ExplodeGuide& a : in[i].guides)
                    for (const ExplodeGuide& b : in[j].guides) {
                        const double c = a.direction.dot(b.direction);
                        const Vector3d between = b.point - a.point;
                        if (a.radius > 0.0 && b.radius > 0.0) {
                            const double small = std::min(a.radius, b.radius);
                            if (std::abs(c) < 1.0 - 1e-5 || small < 0.65 * std::max(a.radius, b.radius) ||
                                between.cross(a.direction).norm() > 0.05 * small + 0.02)
                                continue;
                            const int axis = add_axis(a.direction);
                            ++votes[axis];
                            double& r = parts[i].bores[{j, axis}];
                            r = std::max(r, small);
                        } else if (a.radius <= 0.0 && b.radius <= 0.0) {
                            if (c < -1.0 + 1e-5 && std::abs(between.dot(a.direction)) <= slack)
                                ++votes[add_axis(a.direction)];
                        }
                    }
            }
            std::vector<std::pair<int, int>> ranked;
            for (const auto& [axis, count] : votes) ranked.emplace_back(-count, axis);
            std::sort(ranked.begin(), ranked.end());
            if (ranked.size() > 5) ranked.resize(5);
            for (const auto& [count, axis] : ranked) {
                (void)count;
                for (int d : {2 * axis, 2 * axis + 1})
                    if (parts[i].guided.insert(d).second) parts[i].directions.push_back(d);
            }
            for (int d : {4, 5, 2, 3, 0, 1})
                if (!parts[i].guided.count(d)) parts[i].directions.push_back(d);
        }
    }

    std::shared_ptr<const View> view(int i, int axis) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            const auto it = views.find({i, axis});
            if (it != views.end()) {
                it->second.used = ++clock;
                return it->second.view;
            }
        }
        auto made = std::make_shared<const View>(make_view(in[i], bases[axis]));
        std::lock_guard<std::mutex> lock(mtx);
        auto [it, added] = views.emplace(std::pair{i, axis}, Cached{made, ++clock});
        if (!added) return it->second.view;
        view_bytes += made->bytes();
        while (view_bytes > (std::size_t{384} << 20) && views.size() > 32) {
            auto old = std::min_element(views.begin(), views.end(), [](const auto& a, const auto& b) {
                return a.second.used < b.second.used;
            });
            view_bytes -= old->second.view->bytes();
            views.erase(old);
        }
        return made;
    }

    // Can part i, moving along d, meet part j at all? Boxes only; `rel` is how far j has
    // moved relative to i since both were assembled.
    bool ahead(int i, int j, int d, const Vector3d& rel, double limit = kInf) const {
        const Matrix3d& b = bases[d / 2];
        const Vector3d between = 0.5 * (parts[j].lo + parts[j].hi - parts[i].lo - parts[i].hi) + rel;
        const Vector3d half = 0.5 * (parts[i].hi - parts[i].lo + parts[j].hi - parts[j].lo);
        const Vector3d c = b * between, r = b.cwiseAbs() * half;
        if (std::abs(c.x()) >= r.x() || std::abs(c.y()) >= r.y()) return false;
        const double along = d % 2 ? -c.z() : c.z();
        return along + r.z() > 0.0 && along - r.z() < limit;
    }

    double facet(int i, int j) const {
        return std::clamp(0.002 * std::min(parts[i].diag, parts[j].diag), 0.02, 0.15);
    }
    Pair meet(int i, int j, int d, const Vector3d& rel, bool loose) {
        const double tol = facet(i, j);
        double eps = tol;
        if (loose) {
            // Past a modelled thread or a snap lip: contacts this narrow do not hold it.
            eps = std::max(eps, std::min(0.012 * std::min(parts[i].diag, parts[j].diag), 2.0));
            const auto bore = parts[i].bores.find({j, d / 2});
            if (bore != parts[i].bores.end()) eps = std::max(eps, 0.16 * bore->second);
        }
        return test_pair(*view(i, d / 2), *view(j, d / 2), bases[d / 2] * rel, d % 2 != 0, eps, tol);
    }
    double moved_hit(int i, int j, int d, const Vector3d& rel) {
        const std::array<int64_t, 6> key{i, j, d, std::llround(rel.x() * 1e4),
                                         std::llround(rel.y() * 1e4), std::llround(rel.z() * 1e4)};
        const auto found = moved_hits.find(key);
        if (found != moved_hits.end()) return found->second;
        return moved_hits.emplace(key, meet(i, j, d, rel, false).hit).first->second;
    }

    void run(int count, const std::function<void(int)>& body) const {
        if (parallel && count > 1) parallel(count, body);
        else for (int k = 0; k < count; ++k) body(k);
    }
    // Part i against every other part, all in their assembled places.
    const std::vector<Row>& home(int i, int d, bool loose = false) {
        const auto key = std::make_tuple(i, d, static_cast<int>(loose));
        const auto found = rows.find(key);
        if (found != rows.end()) return found->second;
        std::vector<Row> out;
        for (int j = 0; j < n; ++j)
            if (j != i && ahead(i, j, d, Vector3d::Zero())) out.push_back({j, {}});
        run(static_cast<int>(out.size()), [&](int k) {
            out[k].pair = meet(i, out[k].other, d, Vector3d::Zero(), loose);
        });
        return rows.emplace(key, std::move(out)).first->second;
    }
    void warm() {  // the rows every part needs, side by side, one axis at a time
        struct Task { int i, d; std::vector<Row> out; };
        std::vector<Task> todo;
        for (int a = 0; a < static_cast<int>(axes.size()); ++a)
            for (int i = 0; i < n; ++i)
                for (int d : {2 * a, 2 * a + 1})
                    if (std::count(parts[i].directions.begin(), parts[i].directions.end(), d))
                        todo.push_back({i, d, {}});
        run(static_cast<int>(todo.size()), [&](int k) {
            Task& t = todo[k];
            for (int j = 0; j < n; ++j)
                if (j != t.i && ahead(t.i, j, t.d, Vector3d::Zero()))
                    t.out.push_back({j, meet(t.i, j, t.d, Vector3d::Zero(), false)});
        });
        for (Task& t : todo) rows.emplace(std::make_tuple(t.i, t.d, 0), std::move(t.out));
    }

    bool fitted(int i, int j) {  // in contact where they are assembled
        if (!boxes_near(i, j, 1e-3 * size)) return false;
        for (const auto& bore : parts[i].bores)
            if (bore.first.first == j) return true;
        const double near = std::max(facet(i, j), std::min(0.01 * std::min(parts[i].diag, parts[j].diag), 1.0));
        for (int d = 0; d < 6; ++d)
            for (const Row& r : home(i, d))
                if (r.other == j && (r.pair.touch || r.pair.hit <= near)) return true;
        return false;
    }

    double part_gap(int i, int d) const {
        const double reach = (parts[i].hi - parts[i].lo).dot(axes[d / 2].cwiseAbs());
        return std::clamp(0.35 * reach, 0.35 * gap, gap);
    }

    // A part, and everything riding on it.
    void add_moving(int part, std::set<int>& moving, std::vector<int>& fresh) const {
        if (!moving.insert(part).second) return;
        fresh.push_back(part);
        for (std::size_t u = 1; u < units.size(); ++u)
            if ((units[u].rides >= 0 ? units[u].rides : units[u].origin) == part)
                for (int m : units[u].members) add_moving(m, moving, fresh);
    }

    // Everything that moves when `seed` slides `travel` along d: what rides on it, and the
    // loose parts in its way. False when something that has to stay is in the way.
    bool gather(const std::vector<int>& seed, int d, double travel, std::set<int>& moving) {
        std::vector<int> fresh;
        const int own = unit[seed.front()];
        for (int s : seed) add_moving(s, moving, fresh);
        for (std::size_t at = 0; at < fresh.size(); ++at) {
            const int m = fresh[at];
            for (int q = 0; q < n; ++q) {
                if (moving.count(q)) continue;
                const Vector3d rel = off[q] - off[m];
                if (unit[q] == unit[m] && rel.squaredNorm() < 1e-12) continue;  // way_out's job
                const bool stays = unit[q] == own || unit[q] == 0;
                const double reach = travel + (stays ? 0.3 * gap : gap);
                if (!ahead(m, q, d, rel, reach) || moved_hit(m, q, d, rel) >= reach) continue;
                if (stays) return false;
                for (int k : units[unit[q]].members) add_moving(k, moving, fresh);
            }
        }
        return true;
    }

    struct Option {
        std::vector<int> seed;
        int d = -1;
        double travel = 0.0, score = kInf;
        std::set<int> moving;
    };

    // A part walled in by `j` on all four sides, like a gear in its housing, is only out once
    // it is past the walls, not once it is off the floor. The travel that takes, else 0.
    double over_rim(int i, int j, int d) {
        if (d >= 6) return 0.0;
        const auto key = std::make_tuple(i, j, d);
        const auto found = rims.find(key);
        if (found != rims.end()) return found->second;
        double& out = rims[key];
        out = 0.0;
        const auto mine = view(i, d / 2), walls = view(j, d / 2);
        double rect[4] = {mine->lo[0], mine->lo[1], mine->hi[0], mine->hi[1]};
        const double far = 2.0 * std::max(rect[2] - rect[0], rect[3] - rect[1]);
        for (int side = 0; side < 6; ++side) {
            if (side / 2 == d / 2) continue;
            double hit = kInf;
            for (const Row& r : home(i, side))
                if (r.other == j) hit = r.pair.hit;
            if (hit > far) return out;
            const Vector3d to = bases[d / 2] * dir(side);
            const int k = std::abs(to.x()) > 0.5 ? 0 : 1;
            const double step = hit + 2.0 * facet(i, j) + 0.01 * far;
            if (to[k] > 0.0) rect[k + 2] += step;
            else rect[k] -= step;
        }
        const bool flip = d % 2 != 0;
        const double rear = flip ? -double(mine->hi[2]) : double(mine->lo[2]);
        return out = std::max(0.0, reach_in(*walls, rect, flip) - rear);
    }

    // How far `seed` has to go along d to be out of the parts it is still together with;
    // false when one of them is in the way.
    bool way_out(const std::vector<int>& seed, int d, bool loose, double& travel) {
        const int own = unit[seed.front()];
        const auto stays = [&](int j) {
            return unit[j] == own && std::find(seed.begin(), seed.end(), j) == seed.end();
        };
        double clear = 0.0, extra = 0.0;
        for (int s : seed) {
            extra = std::max(extra, part_gap(s, d));
            for (const Row& r : home(s, d, loose))
                if (stays(r.other)) clear = std::max({clear, r.pair.clear, over_rim(s, r.other, d)});
        }
        travel = std::max(travel, clear + extra);
        for (int s : seed)
            for (const Row& r : home(s, d, loose))
                if (stays(r.other) && r.pair.hit < travel + 0.3 * extra) return false;
        return true;
    }

    bool try_option(Option& o, bool loose) {
        o.moving.clear();
        return way_out(o.seed, o.d, loose, o.travel) && gather(o.seed, o.d, o.travel, o.moving);
    }

    // Lower is better: short ways, outwards, along the part's own axis and the axes already
    // in use, without pushing others about.
    double rate(const Option& o, const Vector3d& mid, double span) const {
        Vector3d c = Vector3d::Zero();
        bool guided = false;
        std::vector<int> fresh;
        std::set<int> riding;
        for (int s : o.seed) {
            c += 0.5 * (parts[s].lo + parts[s].hi) / static_cast<double>(o.seed.size());
            guided |= parts[s].guided.count(o.d) > 0;
            add_moving(s, riding, fresh);
        }
        int used = 1;
        for (int a : axis_use) used += a;
        const Vector3d d = dir(o.d);
        return o.travel / size - 0.15 * (c - mid).dot(d) / span - (guided ? 0.08 : 0.0) -
               0.05 * axis_use[o.d / 2] / used + (d.z() < -0.9 ? 0.02 : 0.0) +
               (o.moving.size() > riding.size() ? 0.25 : 0.0);
    }

    Option best_way(int p, bool loose, const Vector3d& mid, double span) {
        Option best;
        for (int d : parts[p].directions) {
            Option o;
            o.seed = {p};
            o.d = d;
            if (!try_option(o, loose)) continue;
            o.score = rate(o, mid, span);
            if (o.score < best.score - 1e-9) best = std::move(o);
        }
        return best;
    }

    // Parts already off that were fitted to `seed` go with it from now on.
    std::vector<int> attach(const std::vector<int>& seed, int d) {
        std::vector<int> made;
        const auto area = [&](const std::vector<int>& list) {
            Vector3d lo, hi;
            box_of(list, lo, hi);
            const Vector3d e = bases[d / 2].cwiseAbs() * (hi - lo);
            return e.x() * e.y();
        };
        for (std::size_t u = 1; u < units.size(); ++u) {
            Unit& loose_unit = units[u];
            if (loose_unit.rides >= 0 || static_cast<int>(u) == unit[seed.front()]) continue;
            if (area(loose_unit.members) > 8.0 * area(seed)) continue;  // a cover does not ride on its dowel
            for (int s : seed)
                if (std::any_of(loose_unit.members.begin(), loose_unit.members.end(),
                                [&](int m) { return fitted(m, s); })) {
                    loose_unit.rides = s;
                    made.push_back(static_cast<int>(u));
                    break;
                }
        }
        return made;
    }

    bool take_off(Option& o, int base, int round, bool loose, bool as_one) {
        const std::vector<int> attached = attach(o.seed, o.d);
        if (!try_option(o, loose)) {
            // What rides along may itself be in the way of something: leave it where it is.
            for (int u : attached) units[u].rides = -1;
            if (attached.empty() || !try_option(o, loose)) return false;
        }
        const Vector3d v = dir(o.d) * o.travel;
        for (int m : o.moving) off[m] += v;
        axis_use[o.d / 2] += static_cast<int>(o.seed.size());
        moves.push_back({round, v, {o.moving.begin(), o.moving.end()}});
        const int own = unit[o.seed.front()];
        for (std::size_t k = 0; k < o.seed.size(); ++k) {
            const int s = o.seed[k];
            if (k == 0 || !as_one) {
                units.emplace_back();
                units.back().origin = base;
            }
            auto& from = units[own].members;
            from.erase(std::find(from.begin(), from.end(), s));
            units.back().members.push_back(s);
            unit[s] = static_cast<int>(units.size()) - 1;
            if (loose) tight.insert(s);
        }
        return true;
    }

    // Every part that can leave now, copies of one part in the same direction together.
    bool singles(int u, int base, int& round, bool loose) {
        Vector3d lo, hi;
        box_of(units[u].members, lo, hi);
        const Vector3d mid = 0.5 * (lo + hi);
        const double span = std::max((hi - lo).norm(), 1e-6);
        std::vector<Option> ways;
        for (int p : units[u].members) {
            if (p == base) continue;
            Option o = best_way(p, loose, mid, span);
            if (o.d < 0) continue;
            const auto twin = std::find_if(ways.begin(), ways.end(), [&](const Option& w) {
                return w.d == o.d && !in[p].kind.empty() && in[w.seed.front()].kind == in[p].kind;
            });
            if (twin == ways.end()) {
                ways.push_back(std::move(o));
                continue;
            }
            twin->seed.push_back(p);
            twin->travel = std::max(twin->travel, o.travel);
        }
        std::stable_sort(ways.begin(), ways.end(), [&](const Option& a, const Option& b) {
            return parts[a.seed.front()].volume < parts[b.seed.front()].volume;
        });
        bool any = false;
        for (Option& o : ways) {
            // Copies in line with each other cannot leave as one.
            const bool abreast = std::none_of(o.seed.begin(), o.seed.end(), [&](int a) {
                return std::any_of(o.seed.begin(), o.seed.end(),
                                   [&](int b) { return a != b && ahead(a, b, o.d, Vector3d::Zero()); });
            });
            const std::vector<int> seed = o.seed;
            if (abreast && take_off(o, base, round, loose, false)) {
                any = true;
                continue;
            }
            for (int p : seed) {
                Option one = best_way(p, loose, mid, span);
                if (one.d >= 0 && take_off(one, base, round, loose, false)) any = true;
            }
        }
        if (any) ++round;
        return any;
    }

    // No part can leave alone: the smallest group that can, as one.
    bool group(int u, int base, int& round, bool loose) {
        const std::vector<int> list = units[u].members;
        std::vector<Option> ways;
        for (int p : list) {
            if (p == base) continue;
            for (int d : parts[p].directions) {
                std::set<int> held{p};
                double travel = 0.0;
                bool ok = true;
                for (bool grew = true; grew && ok;) {
                    grew = false;
                    double extra = 0.0;
                    for (int s : held) {
                        extra = std::max(extra, part_gap(s, d));
                        for (const Row& r : home(s, d, loose))
                            if (unit[r.other] == u && !held.count(r.other))
                                travel = std::max(travel, r.pair.clear);
                    }
                    for (int s : std::vector<int>(held.begin(), held.end()))
                        for (const Row& r : home(s, d, loose))
                            if (unit[r.other] == u && r.pair.hit < travel + 1.3 * extra &&
                                held.insert(r.other).second)
                                grew = true;
                    ok = !held.count(base) && held.size() < 0.7 * list.size();
                }
                if (!ok || held.size() < 2) continue;
                Option o;
                o.seed.assign(held.begin(), held.end());
                o.d = d;
                if (std::none_of(ways.begin(), ways.end(),
                                 [&](const Option& w) { return w.d == o.d && w.seed == o.seed; }))
                    ways.push_back(std::move(o));
            }
        }
        Vector3d lo, hi;
        box_of(list, lo, hi);
        for (Option& o : ways)
            if (try_option(o, loose))
                o.score = static_cast<double>(o.seed.size()) +
                          std::clamp(rate(o, 0.5 * (lo + hi), std::max((hi - lo).norm(), 1e-6)), -0.49, 0.49);
        std::stable_sort(ways.begin(), ways.end(),
                         [](const Option& a, const Option& b) { return a.score < b.score; });
        for (Option& o : ways)
            if (o.score < kInf && take_off(o, base, round, loose, true)) {
                ++round;
                return true;
            }
        return false;
    }

    // Fewer, clearer steps. stages[s][i] is what part i does in step s. A step may run with an
    // earlier one when every pair of parts then still goes along the line it was checked on:
    // for each pair the relative moves it joins and jumps over must point the same way, or one
    // of them be zero. The same parts moving on always become one step; beyond kSteps, steps
    // about different parts join first and those that would hide an order last.
    static void join_steps(std::vector<std::vector<Vector3d>>& stages) {
        constexpr std::size_t kSteps = 12;
        const auto same_way = [](const std::vector<Vector3d>& a, const std::vector<Vector3d>& b) {
            std::vector<std::pair<Vector3d, Vector3d>> kinds;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (std::none_of(kinds.begin(), kinds.end(), [&](const auto& k) {
                        return k.first == a[i] && k.second == b[i];
                    }))
                    kinds.emplace_back(a[i], b[i]);
            for (std::size_t i = 0; i < kinds.size(); ++i)
                for (std::size_t j = 0; j < i; ++j) {
                    const Vector3d p = kinds[i].first - kinds[j].first;
                    const Vector3d q = kinds[i].second - kinds[j].second;
                    const double scale = p.norm() * q.norm();
                    if (scale > 1e-12 && (p.dot(q) < 0 || p.cross(q).norm() > 1e-6 * scale)) return false;
                }
            return true;
        };
        const auto likeness = [](const std::vector<Vector3d>& a, const std::vector<Vector3d>& b) {
            double both = 0, any = 0;
            for (std::size_t i = 0; i < a.size(); ++i) {
                const bool x = !a[i].isZero(0), y = !b[i].isZero(0);
                both += x && y;
                any += x || y;
            }
            const double share = any > 0 ? both / any : 1.0;
            return share > 0 ? share : 0.85;
        };
        std::vector<std::vector<char>> ok(stages.size(), std::vector<char>(stages.size(), 0));
        const auto look = [&](std::size_t a, std::size_t b) {
            ok[std::max(a, b)][std::min(a, b)] = same_way(stages[std::min(a, b)], stages[std::max(a, b)]);
        };
        for (std::size_t b = 0; b < stages.size(); ++b)
            for (std::size_t a = 0; a < b; ++a) look(a, b);
        while (stages.size() > 1) {
            double best = stages.size() > kSteps ? 0.0 : 0.999;
            std::size_t into = 0, from = 0;
            for (std::size_t b = 1; b < stages.size(); ++b)
                for (std::size_t a = b; a-- > 0 && ok[b][a];) {
                    const double like = likeness(stages[a], stages[b]);
                    if (like > best) { best = like; into = a; from = b; }
                }
            if (from == 0) return;
            for (std::size_t i = 0; i < stages[into].size(); ++i) stages[into][i] += stages[from][i];
            stages.erase(stages.begin() + from);
            ok.erase(ok.begin() + from);
            for (auto& row : ok) row.erase(row.begin() + from);
            for (std::size_t s = 0; s < stages.size(); ++s)
                if (s != into) look(s, into);
        }
    }

    ExplodePlan plan() {
        find_directions();
        warm();
        int round = 0;
        std::vector<int> stuck;
        for (int u = 0; u < static_cast<int>(units.size()); ++u) {  // grows while groups split off
            if (units[u].members.size() < 2) continue;
            const auto weight = [&](int i) { return parts[i].volume * (in[i].fixed ? 3.0 : 1.0); };
            int base = units[u].members.front();
            for (int i : units[u].members)
                if (weight(i) > weight(base)) base = i;
            while (units[u].members.size() > 1 &&
                   (singles(u, base, round, false) || group(u, base, round, false) ||
                    singles(u, base, round, true) || group(u, base, round, true))) {
            }
            for (int i : units[u].members)
                if (i != base) stuck.push_back(i);
        }

        // Moves of one round run together when they cannot meet on the way.
        ExplodePlan out;
        struct Swept { int part; Vector3d lo, hi; };
        std::vector<Swept> busy;
        std::vector<Vector3d> at(n, Vector3d::Zero());
        std::vector<std::vector<Vector3d>> stages;
        int stage_round = -1;
        for (const Move& m : moves) {
            std::vector<Swept> swept;
            for (int i : m.parts) {
                const Vector3d a = parts[i].lo + at[i], b = parts[i].hi + at[i];
                swept.push_back({i, a.cwiseMin(a + m.vector), b.cwiseMax(b + m.vector)});
            }
            const bool together = m.round == stage_round &&
                std::none_of(swept.begin(), swept.end(), [&](const Swept& s) {
                    return std::any_of(busy.begin(), busy.end(), [&](const Swept& o) {
                        return s.part == o.part || ((s.lo.array() < o.hi.array()) &&
                                                    (o.lo.array() < s.hi.array())).all();
                    });
                });
            if (!together) {
                stages.emplace_back(n, Vector3d::Zero());
                busy.clear();
                stage_round = m.round;
            }
            busy.insert(busy.end(), swept.begin(), swept.end());
            for (int i : m.parts) {
                stages.back()[i] += m.vector;
                at[i] += m.vector;
            }
        }
        const auto legs = [&] {
            std::map<std::string, std::vector<ExplodeLeg>> parts_out;
            for (int s = 0; s < static_cast<int>(stages.size()); ++s)
                for (int i = 0; i < n; ++i)
                    if (!stages[s][i].isZero(0)) parts_out[in[i].id].push_back({s, stages[s][i]});
            return parts_out;
        };
        out.parents = explode_parents(legs());
        join_steps(stages);
        out.stages = std::max<int>(static_cast<int>(stages.size()), 1);
        out.parts = legs();
        for (int i : stuck) out.stuck.push_back(in[i].id);
        for (int i : tight) out.tight.push_back(in[i].id);
        return out;
    }
};

}  // namespace

ExplodePlan plan_explode(const std::vector<ExplodeInput>& inputs, double spacing,
                         const ExplodeParallel& parallel) {
    std::vector<ExplodeInput> usable;
    for (const ExplodeInput& part : inputs)
        if (std::any_of(part.pieces.begin(), part.pieces.end(), [](const ExplodePiece& p) {
                return p.pos && p.idx && p.pos->size() >= 9 && p.idx->size() >= 3;
            }))
            usable.push_back(part);
    if (usable.size() < 2) return {};
    return Planner(usable, std::clamp(spacing, 0.05, 20.0), parallel).plan();
}

}  // namespace chudware::doc
