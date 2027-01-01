// core/cam/cut/nest.cpp — true-shape sheet nesting.
//
// Placement is no-fit-polygon bottom-left fill in Clipper2's integer space:
//   * every part orientation is simplified (Ramer-Douglas-Peucker within the
//     tolerance) and grown by spacing/2 + tolerance, its holes shrunk the same;
//   * the sheet is shrunk by margin - spacing/2, exclusions grown by spacing/2;
//   * for a candidate shape B with reference vertex b0, the positions t that keep
//     B inside a region R are (R - b0) minus the Minkowski sweeps of R's
//     boundary paths by -B (the inner-fit polygon);
//   * a placed shape A forbids (A_outer - b0) united with the sweep of A's
//     outline by -B (the no-fit polygon), minus the inner-fit polygons of A's
//     holes when part-in-part is on;
//   * the chosen position is the feasible vertex that grows the used sheet length
//     least, then the lowest, then the leftmost one.
// Parts go largest first, so small parts fill holes and gaps last. Everything is
// integer arithmetic over a fixed order, so a request always nests the same way.
#include "cam/cut/nest.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

#include "cam/geometry.h"
#include "clipper2/clipper.h"
#include "clipper2/clipper.minkowski.h"
#include "util/thread_pool.h"

namespace chudware::cam::cut {
namespace {

namespace cl = Clipper2Lib;
constexpr double kS = geo::kScale;

cl::Path64 to64(const Path2& p) {
    cl::Path64 o;
    o.reserve(p.size());
    for (const Vec2& v : p)
        o.emplace_back(static_cast<int64_t>(std::llround(v.x * kS)),
                       static_cast<int64_t>(std::llround(v.y * kS)));
    return o;
}

Path2 from64(const cl::Path64& p) {
    Path2 o;
    o.reserve(p.size());
    for (const auto& v : p) o.push_back({static_cast<double>(v.x) / kS, static_cast<double>(v.y) / kS});
    return o;
}

Vec2 place_point(const Vec2& p, double c, double s, bool mirror, const Vec2& t) {
    const double x = mirror ? -p.x : p.x;
    return {c * x - s * p.y + t.x, s * x + c * p.y + t.y};
}

Path2 place_path(const Path2& p, double c, double s, bool mirror, const Vec2& t) {
    Path2 o;
    o.reserve(p.size());
    for (const Vec2& v : p) o.push_back(place_point(v, c, s, mirror, t));
    return o;
}

cl::Path64 positive(cl::Path64 p) {
    if (!cl::IsPositive(p)) std::reverse(p.begin(), p.end());
    return p;
}

double paths_area_mm2(const cl::Paths64& ps) {
    double a = 0;
    for (const auto& p : ps) a += cl::Area(p);
    return a / (kS * kS);
}

bool boxes_overlap(const cl::Rect64& a, const cl::Rect64& b) {
    return a.left <= b.right && b.left <= a.right && a.top <= b.bottom && b.top <= a.bottom;
}

// One orientation of a part in integer space.
struct Shape {
    int part = 0;
    double rotation = 0;
    bool mirrored = false;
    cl::Path64 outer;    // grown outline, positive orientation
    cl::Paths64 holes;   // shrunk holes, positive orientation
    cl::Rect64 box;
};

struct Prepared {
    const NestPart* src = nullptr;
    int index = 0;
    Path2 outline;                   // CCW
    std::vector<Path2> holes;        // CW
    double net_area = 0;
    std::vector<int> shapes;         // indices into the shape table
};

std::vector<double> rotation_angles(double step) {
    if (!(step > 1e-9) || step >= 360.0 - 1e-9) return {0.0};
    std::vector<double> a;
    for (int k = 0; k * step < 360.0 - 1e-6; ++k) a.push_back(k * step);
    return a;
}

// Positions of B (by its first outline vertex) keeping it inside the region bounded
// by `region` (outer paths positive, holes negative).
cl::Paths64 inner_fit(const cl::Paths64& region, const Shape& b) {
    if (region.empty()) return {};
    const cl::Point64 b0 = b.outer.front();
    cl::Paths64 sub = cl::TranslatePaths(region, -b0.x, -b0.y);
    cl::Paths64 sweep;
    for (const auto& path : region) {
        cl::Paths64 m = cl::MinkowskiDiff(b.outer, path, true);
        sweep.insert(sweep.end(), m.begin(), m.end());
    }
    return cl::Difference(sub, sweep, cl::FillRule::NonZero);
}

// Positions of B (by its first outline vertex) at which it overlaps A placed at the origin.
cl::Paths64 no_fit(const Shape& a, const Shape& b, bool part_in_part) {
    const cl::Point64 b0 = b.outer.front();
    cl::Paths64 solid = cl::MinkowskiDiff(b.outer, a.outer, true);
    solid.push_back(cl::TranslatePath(a.outer, -b0.x, -b0.y));
    solid = cl::Union(solid, cl::FillRule::NonZero);
    if (!part_in_part || a.holes.empty()) return solid;
    cl::Paths64 free;
    for (const auto& h : a.holes) {
        cl::Paths64 fit = inner_fit(cl::Paths64{h}, b);
        free.insert(free.end(), fit.begin(), fit.end());
    }
    if (free.empty()) return solid;
    return cl::Difference(solid, free, cl::FillRule::NonZero);
}

struct SheetKind {
    const NestSheet* src = nullptr;
    cl::Paths64 usable;              // shrunk outline minus grown exclusions
    cl::Paths64 raw;                 // outline minus exclusions (reporting)
    double area = 0;
    std::vector<cl::Paths64> ifp;    // inner-fit polygon of each shape
};

struct Placed {
    int shape = 0;
    cl::Point64 t;
};

struct Candidate {
    bool found = false;
    int shape = 0;
    cl::Point64 t;
    int64_t extent = 0, bottom = 0, left = 0;
    bool better_than(const Candidate& o) const {
        if (!o.found) return true;
        if (extent != o.extent) return extent < o.extent;
        if (bottom != o.bottom) return bottom < o.bottom;
        return left < o.left;
    }
};

}  // namespace

// ───────────────────────────────────────────────────── classification ──
bool contour_is_closed(const Path2& p) {
    return p.size() >= 3 && std::fabs(geo::signed_area(p)) > 1e-6;
}

Path2 strip_closing_point(const Path2& p) {
    Path2 o = p;
    while (o.size() >= 2 && std::hypot(o.front().x - o.back().x, o.front().y - o.back().y) < 1e-9)
        o.pop_back();
    return o;
}

std::vector<ContourInfo> classify_contours(const std::vector<Path2>& paths, size_t first_open) {
    const size_t n = paths.size();
    std::vector<ContourInfo> info(n);
    std::vector<Vec2> lo(n), hi(n);
    for (size_t i = 0; i < n; ++i) {
        info[i].closed = i < first_open && contour_is_closed(paths[i]);
        if (info[i].closed) {
            info[i].area = geo::area(paths[i]);
            geo::bbox(paths[i], lo[i], hi[i]);
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (paths[i].empty()) continue;
        // Open lines are judged by the middle of their first segment so a line that
        // starts on an outline still belongs to the region it runs into.
        Vec2 probe = paths[i].front();
        if (!info[i].closed && paths[i].size() >= 2)
            probe = {(paths[i][0].x + paths[i][1].x) * 0.5, (paths[i][0].y + paths[i][1].y) * 0.5};
        for (size_t j = 0; j < n; ++j) {
            if (j == i || !info[j].closed) continue;
            if (info[i].closed && info[j].area <= info[i].area) continue;
            if (probe.x < lo[j].x || probe.x > hi[j].x || probe.y < lo[j].y || probe.y > hi[j].y) continue;
            if (!geo::point_in_polygon(probe, paths[j])) continue;
            ++info[i].depth;
            if (info[i].parent < 0 || info[j].area < info[static_cast<size_t>(info[i].parent)].area)
                info[i].parent = static_cast<int>(j);
        }
    }
    return info;
}

std::vector<NestPart> parts_from_contours(const std::vector<Path2>& contours,
                                          const std::vector<Path2>& open_paths,
                                          std::string* error) {
    std::vector<Path2> all;
    for (const Path2& c : contours) all.push_back(strip_closing_point(c));
    const size_t first_open = all.size();
    for (const Path2& c : open_paths) all.push_back(c);
    const std::vector<ContourInfo> info = classify_contours(all, first_open);
    std::vector<NestPart> parts;
    std::map<size_t, size_t> part_of;  // outline contour -> part index
    for (size_t i = 0; i < first_open; ++i) {
        if (!info[i].closed || info[i].depth % 2 != 0) continue;
        part_of[i] = parts.size();
        NestPart p;
        p.id = "part" + std::to_string(parts.size() + 1);
        p.contours.push_back(all[i]);
        parts.push_back(std::move(p));
    }
    if (parts.empty()) {
        if (error) *error = "nest_no_closed_contours";
        return {};
    }
    for (size_t i = 0; i < first_open; ++i) {
        if (!info[i].closed || info[i].depth % 2 == 0) continue;
        parts[part_of[static_cast<size_t>(info[i].parent)]].contours.push_back(all[i]);
    }
    for (size_t i = first_open; i < all.size(); ++i) {
        // The innermost outline whose material the line lies in.
        int owner = info[i].parent;
        while (owner >= 0 && info[static_cast<size_t>(owner)].depth % 2 != 0)
            owner = info[static_cast<size_t>(owner)].parent;
        if (owner < 0 || info[i].depth % 2 == 0) {
            if (error) *error = "nest_open_path_outside_parts";
            return {};
        }
        parts[part_of[static_cast<size_t>(owner)]].open_paths.push_back(all[i]);
    }
    return parts;
}

// ─────────────────────────────────────────────────────────────── nest ──
NestResult nest(const std::vector<NestPart>& parts, const std::vector<NestSheet>& sheets,
                const NestOptions& opt) {
    NestResult res;
    const double grow = opt.spacing * 0.5 + opt.tolerance + 1e-3;
    const double rdp = opt.tolerance * kS;

    // ── prepare parts and their orientations ──
    std::vector<Prepared> prep;
    std::vector<Shape> shapes;
    for (size_t pi = 0; pi < parts.size(); ++pi) {
        const NestPart& part = parts[pi];
        if (part.quantity <= 0) continue;
        std::vector<Path2> loops;
        for (const Path2& c : part.contours) loops.push_back(strip_closing_point(c));
        const std::vector<ContourInfo> info = classify_contours(loops);
        Prepared p;
        p.src = &part;
        p.index = static_cast<int>(pi);
        int outlines = 0;
        for (size_t i = 0; i < loops.size(); ++i) {
            if (!info[i].closed) {
                res.ok = false;
                res.reason = "nest_part_contour_not_closed";
                res.warnings.push_back("part " + part.id + ": contour " + std::to_string(i) +
                                       " is not a closed loop; pass lines as open_paths");
                return res;
            }
            if (info[i].depth == 0) { ++outlines; p.outline = geo::ensure_ccw(loops[i]); }
            else if (info[i].depth == 1) p.holes.push_back(geo::ensure_cw(loops[i]));
            else {
                res.ok = false;
                res.reason = "nest_part_island_in_hole";
                res.warnings.push_back("part " + part.id +
                                       ": a loop inside a hole is a separate part; list it on its own");
                return res;
            }
        }
        if (outlines != 1) {
            res.ok = false;
            res.reason = "nest_part_needs_one_outline";
            res.warnings.push_back("part " + part.id + " has " + std::to_string(outlines) +
                                   " outlines; split it with parts_from_contours");
            return res;
        }
        p.net_area = geo::area(p.outline);
        for (const Path2& h : p.holes) p.net_area -= geo::area(h);

        // Grown outline and shrunk holes in the part's own frame.
        cl::Path64 o64 = cl::RamerDouglasPeucker(to64(p.outline), rdp);
        cl::Paths64 grown = cl::InflatePaths(cl::Paths64{o64}, grow * kS, cl::JoinType::Miter,
                                             cl::EndType::Polygon, 2.0);
        if (grown.empty()) {
            res.ok = false;
            res.reason = "nest_part_degenerate";
            res.warnings.push_back("part " + part.id + " has no area");
            return res;
        }
        std::sort(grown.begin(), grown.end(), [](const cl::Path64& a, const cl::Path64& b) {
            return std::fabs(cl::Area(a)) > std::fabs(cl::Area(b));
        });
        const Path2 outer_mm = from64(grown.front());
        std::vector<Path2> holes_mm;
        if (opt.part_in_part) {
            for (const Path2& h : p.holes) {
                cl::Path64 h64 = positive(cl::RamerDouglasPeucker(to64(h), rdp));
                for (const auto& s : cl::InflatePaths(cl::Paths64{h64}, -grow * kS, cl::JoinType::Miter,
                                                      cl::EndType::Polygon, 2.0))
                    if (s.size() >= 3) holes_mm.push_back(from64(s));
            }
        }
        const double step = part.rotation_step_deg >= 0 ? part.rotation_step_deg : opt.rotation_step_deg;
        const bool mirror = part.allow_mirror >= 0 ? part.allow_mirror == 1 : opt.allow_mirror;
        for (int m = 0; m <= (mirror ? 1 : 0); ++m) {
            for (double deg : rotation_angles(step)) {
                const double rad = deg * M_PI / 180.0;
                const double c = std::cos(rad), s = std::sin(rad);
                Shape sh;
                sh.part = static_cast<int>(prep.size());
                sh.rotation = deg;
                sh.mirrored = m == 1;
                sh.outer = positive(to64(place_path(outer_mm, c, s, sh.mirrored, {0, 0})));
                for (const Path2& h : holes_mm)
                    sh.holes.push_back(positive(to64(place_path(h, c, s, sh.mirrored, {0, 0}))));
                sh.box = cl::GetBounds(sh.outer);
                p.shapes.push_back(static_cast<int>(shapes.size()));
                shapes.push_back(std::move(sh));
            }
        }
        prep.push_back(std::move(p));
    }
    if (prep.empty()) {
        res.ok = false;
        res.reason = "nest_no_parts";
        return res;
    }

    // ── prepare sheet kinds ──
    std::vector<SheetKind> kinds;
    for (const NestSheet& sheet : sheets) {
        if (sheet.quantity <= 0) continue;
        SheetKind k;
        k.src = &sheet;
        const cl::Paths64 outline{positive(to64(strip_closing_point(sheet.outline)))};
        cl::Paths64 excl, excl_grown;
        for (const Path2& e : sheet.exclusions) excl.push_back(positive(to64(strip_closing_point(e))));
        if (!excl.empty())
            excl_grown = cl::InflatePaths(excl, opt.spacing * 0.5 * kS, cl::JoinType::Miter,
                                          cl::EndType::Polygon, 2.0);
        k.raw = excl.empty() ? outline : cl::Difference(outline, excl, cl::FillRule::NonZero);
        k.area = paths_area_mm2(k.raw);
        cl::Paths64 shrunk = cl::InflatePaths(outline, -(opt.margin - opt.spacing * 0.5) * kS,
                                              cl::JoinType::Miter, cl::EndType::Polygon, 2.0);
        k.usable = excl_grown.empty() ? shrunk : cl::Difference(shrunk, excl_grown, cl::FillRule::NonZero);
        if (k.area <= 0) {
            res.ok = false;
            res.reason = "nest_sheet_degenerate";
            res.warnings.push_back("sheet " + sheet.id + " has no area");
            return res;
        }
        kinds.push_back(std::move(k));
    }
    if (kinds.empty()) {
        res.ok = false;
        res.reason = "nest_no_sheets";
        return res;
    }
    for (SheetKind& k : kinds) {
        k.ifp.resize(shapes.size());
        pool::shared().parallel_for(static_cast<int>(shapes.size()), [&](int i) {
            const size_t shape = static_cast<size_t>(i);
            k.ifp[shape] = inner_fit(k.usable, shapes[shape]);
        });
    }

    // Parts too big for every sheet are reported, not retried on each sheet.
    std::vector<bool> fits_some_sheet(prep.size(), false);
    for (size_t p = 0; p < prep.size(); ++p)
        for (const SheetKind& k : kinds)
            for (int s : prep[p].shapes)
                if (!k.ifp[static_cast<size_t>(s)].empty()) fits_some_sheet[p] = true;

    // ── instance order: largest first, then input order ──
    struct Instance { int part; int copy; };
    std::vector<Instance> pending;
    std::vector<int> order(prep.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = static_cast<int>(i);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return prep[static_cast<size_t>(a)].net_area > prep[static_cast<size_t>(b)].net_area + 1e-9;
    });
    for (int p : order) {
        if (!fits_some_sheet[static_cast<size_t>(p)]) continue;
        for (int c = 0; c < prep[static_cast<size_t>(p)].src->quantity; ++c) pending.push_back({p, c});
    }

    // The no-fit polygons take nearly all the time. They do not depend on each other, so those
    // that a part needs are made together before it is placed.
    std::map<std::pair<int, int>, cl::Paths64> nfp;
    auto make_nfps = [&](const SheetKind& kind, const std::vector<Placed>& placed, const Prepared& part) {
        std::vector<std::pair<const std::pair<int, int>, cl::Paths64>*> missing;
        for (int s : part.shapes) {
            if (kind.ifp[static_cast<size_t>(s)].empty()) continue;
            for (const Placed& pl : placed) {
                const auto [it, fresh] = nfp.try_emplace({pl.shape, s});
                if (fresh) missing.push_back(&*it);
            }
        }
        pool::shared().parallel_for(static_cast<int>(missing.size()), [&](int i) {
            auto& [key, polygon] = *missing[static_cast<size_t>(i)];
            polygon = no_fit(shapes[static_cast<size_t>(key.first)], shapes[static_cast<size_t>(key.second)],
                             opt.part_in_part);
        });
    };

    // ── fill sheets in order ──
    for (SheetKind& kind : kinds) {
        for (int copy = 0; copy < kind.src->quantity && !pending.empty(); ++copy) {
            std::vector<Placed> placed;
            std::vector<Instance> left_over;
            std::vector<bool> part_failed(prep.size(), false);
            int64_t extent = std::numeric_limits<int64_t>::min();
            std::vector<int> sheet_placements;
            double sheet_parts_area = 0;
            for (const Instance& inst : pending) {
                if (part_failed[static_cast<size_t>(inst.part)]) { left_over.push_back(inst); continue; }
                Candidate best;
                make_nfps(kind, placed, prep[static_cast<size_t>(inst.part)]);
                for (int s : prep[static_cast<size_t>(inst.part)].shapes) {
                    const cl::Paths64& fit = kind.ifp[static_cast<size_t>(s)];
                    if (fit.empty()) continue;
                    const cl::Rect64 fit_box = cl::GetBounds(fit);
                    cl::Paths64 clips;
                    for (const Placed& pl : placed) {
                        const cl::Paths64& f = nfp.at({pl.shape, s});
                        cl::Rect64 fb = cl::GetBounds(f);
                        fb.left += pl.t.x; fb.right += pl.t.x; fb.top += pl.t.y; fb.bottom += pl.t.y;
                        if (!boxes_overlap(fb, fit_box)) continue;
                        for (const auto& path : f) clips.push_back(cl::TranslatePath(path, pl.t.x, pl.t.y));
                    }
                    const cl::Paths64 feasible =
                        clips.empty() ? fit : cl::Difference(fit, clips, cl::FillRule::NonZero);
                    const Shape& sh = shapes[static_cast<size_t>(s)];
                    for (const auto& path : feasible) {
                        for (const auto& t : path) {
                            Candidate c;
                            c.found = true;
                            c.shape = s;
                            c.t = t;
                            c.extent = std::max(extent, sh.box.right + t.x);
                            c.bottom = sh.box.top + t.y;
                            c.left = sh.box.left + t.x;
                            if (c.better_than(best)) best = c;
                        }
                    }
                }
                if (!best.found) {
                    part_failed[static_cast<size_t>(inst.part)] = true;
                    left_over.push_back(inst);
                    continue;
                }
                const Shape& sh = shapes[static_cast<size_t>(best.shape)];
                placed.push_back({best.shape, best.t});
                sheet_parts_area += prep[static_cast<size_t>(inst.part)].net_area;
                extent = std::max(extent, sh.box.right + best.t.x);

                const Prepared& p = prep[static_cast<size_t>(inst.part)];
                NestPlacement out;
                out.part_id = p.src->id;
                out.instance = inst.copy;
                out.sheet = static_cast<int>(res.sheets.size());
                out.rotation_deg = sh.rotation;
                out.mirrored = sh.mirrored;
                out.translation = {static_cast<double>(best.t.x) / kS, static_cast<double>(best.t.y) / kS};
                const double rad = sh.rotation * M_PI / 180.0;
                const double c = std::cos(rad), s = std::sin(rad);
                out.contours.push_back(geo::ensure_ccw(place_path(p.outline, c, s, sh.mirrored, out.translation)));
                for (const Path2& h : p.holes)
                    out.contours.push_back(geo::ensure_cw(place_path(h, c, s, sh.mirrored, out.translation)));
                for (const Path2& l : p.src->open_paths)
                    out.open_paths.push_back(place_path(l, c, s, sh.mirrored, out.translation));
                sheet_placements.push_back(static_cast<int>(res.placements.size()));
                res.placements.push_back(std::move(out));
            }
            pending.swap(left_over);
            if (sheet_placements.empty()) break;  // nothing left fits this sheet kind

            NestSheetReport rep;
            rep.index = static_cast<int>(res.sheets.size());
            rep.sheet_id = kind.src->id;
            rep.sheet_area = kind.area;
            rep.placements = sheet_placements;
            rep.parts_area = sheet_parts_area;
            bool first = true;
            for (int idx : sheet_placements) {
                const NestPlacement& pl = res.placements[static_cast<size_t>(idx)];
                Vec2 lo, hi;
                geo::bbox(pl.contours.front(), lo, hi);
                if (first) { rep.used_min = lo; rep.used_max = hi; first = false; }
                rep.used_min = {std::min(rep.used_min.x, lo.x), std::min(rep.used_min.y, lo.y)};
                rep.used_max = {std::max(rep.used_max.x, hi.x), std::max(rep.used_max.y, hi.y)};
            }
            rep.utilization = rep.parts_area / rep.sheet_area;
            rep.remnant_x = rep.used_max.x + opt.spacing;
            const cl::Rect64 bounds = cl::GetBounds(kind.raw);
            const int64_t rx = static_cast<int64_t>(std::llround(rep.remnant_x * kS));
            if (rx < bounds.right) {
                const cl::Path64 cut{{rx, bounds.top - 1}, {bounds.right + 1, bounds.top - 1},
                                     {bounds.right + 1, bounds.bottom + 1}, {rx, bounds.bottom + 1}};
                const cl::Paths64 rem = cl::Intersect(kind.raw, cl::Paths64{cut}, cl::FillRule::NonZero);
                rep.remnant_area = paths_area_mm2(rem);
                for (const auto& r : rem) rep.remnant.push_back(from64(r));
            }
            res.sheets.push_back(std::move(rep));
        }
    }

    // ── what could not be placed ──
    std::map<int, int> left_count;
    for (const Instance& inst : pending) ++left_count[inst.part];
    for (size_t p = 0; p < prep.size(); ++p) {
        if (!fits_some_sheet[p]) {
            res.unplaced.push_back({prep[p].src->id, prep[p].src->quantity, "nest_part_larger_than_sheet"});
        } else if (left_count.count(static_cast<int>(p))) {
            res.unplaced.push_back({prep[p].src->id, left_count[static_cast<int>(p)], "nest_sheets_exhausted"});
        }
    }
    return res;
}

// ─────────────────────────────────────────────────────────────── JSON ──
namespace {

double num_field(const json& j, const char* key, double dflt) {
    if (!j.contains(key)) return dflt;
    if (!j[key].is_number()) throw std::invalid_argument(std::string("nest: '") + key + "' must be a number");
    const double v = j[key].get<double>();
    if (!std::isfinite(v)) throw std::invalid_argument(std::string("nest: '") + key + "' must be finite");
    return v;
}

int count_field(const json& j, const char* key, int dflt) {
    if (!j.contains(key)) return dflt;
    if (!j[key].is_number_integer() || j[key].get<long long>() < 0 || j[key].get<long long>() > 100000)
        throw std::invalid_argument(std::string("nest: '") + key + "' must be an integer 0..100000");
    return j[key].get<int>();
}

std::vector<Path2> path_list(const json& j, const char* key) {
    std::vector<Path2> out;
    if (!j.contains(key)) return out;
    if (!j[key].is_array()) throw std::invalid_argument(std::string("nest: '") + key + "' must be a list of paths");
    for (const auto& p : j[key]) {
        Path2 path = path2_from_json(p);
        for (const Vec2& v : path)
            if (!std::isfinite(v.x) || !std::isfinite(v.y))
                throw std::invalid_argument(std::string("nest: '") + key + "' has a non-finite point");
        out.push_back(std::move(path));
    }
    return out;
}

json paths_json(const std::vector<Path2>& ps) {
    json a = json::array();
    for (const Path2& p : ps) a.push_back(to_json(p));
    return a;
}

}  // namespace

json nest_request(const json& params) {
    if (!params.is_object()) throw std::invalid_argument("nest: params must be an object");
    NestOptions opt;
    opt.spacing = num_field(params, "spacing", 0);
    opt.margin = num_field(params, "margin", 0);
    opt.rotation_step_deg = num_field(params, "rotation_step_deg", 90);
    opt.tolerance = num_field(params, "tolerance", 0.05);
    opt.allow_mirror = params.value("allow_mirror", false);
    opt.part_in_part = params.value("part_in_part", true);
    if (opt.spacing < 0 || opt.margin < 0) throw std::invalid_argument("nest: spacing and margin must be >= 0");
    if (opt.rotation_step_deg < 0) throw std::invalid_argument("nest: rotation_step_deg must be >= 0");
    if (opt.rotation_step_deg > 0 && opt.rotation_step_deg < 1)
        throw std::invalid_argument("nest: rotation_step_deg below 1 degree is not supported");
    if (!(opt.tolerance > 0) || opt.tolerance > 5) throw std::invalid_argument("nest: tolerance must be in (0, 5] mm");

    std::vector<NestPart> parts;
    if (params.contains("parts")) {
        if (!params["parts"].is_array()) throw std::invalid_argument("nest: 'parts' must be a list");
        for (const auto& pj : params["parts"]) {
            if (!pj.is_object()) throw std::invalid_argument("nest: each part must be an object");
            NestPart p;
            p.id = pj.value("id", "part" + std::to_string(parts.size() + 1));
            p.contours = path_list(pj, "contours");
            p.open_paths = path_list(pj, "open_paths");
            p.quantity = count_field(pj, "quantity", 1);
            if (pj.contains("rotation_step_deg")) {
                p.rotation_step_deg = num_field(pj, "rotation_step_deg", -1);
                if (p.rotation_step_deg < 0 || (p.rotation_step_deg > 0 && p.rotation_step_deg < 1))
                    throw std::invalid_argument("nest: part rotation_step_deg must be 0 or >= 1");
            }
            if (pj.contains("allow_mirror")) p.allow_mirror = pj.value("allow_mirror", false) ? 1 : 0;
            if (p.contours.empty())
                throw std::invalid_argument("nest: part '" + p.id + "' has no contours");
            parts.push_back(std::move(p));
        }
    }
    if (params.contains("contours")) {
        std::string error;
        std::vector<NestPart> split = parts_from_contours(path_list(params, "contours"),
                                                          path_list(params, "open_paths"), &error);
        if (!error.empty()) return json{{"schema", "aicad.cam_nest/1"}, {"ok", false}, {"reason", error}};
        const int qty = count_field(params, "quantity", 1);
        for (NestPart& p : split) {
            p.id = "part" + std::to_string(parts.size() + 1);
            p.quantity = qty;
            parts.push_back(std::move(p));
        }
    }
    if (parts.empty()) throw std::invalid_argument("nest: give 'parts' or 'contours'");
    long long instances = 0;
    for (const NestPart& p : parts) instances += p.quantity;
    if (instances > 20000) throw std::invalid_argument("nest: more than 20000 part instances");

    if (!params.contains("sheets") || !params["sheets"].is_array() || params["sheets"].empty())
        throw std::invalid_argument("nest: 'sheets' must be a non-empty list");
    std::vector<NestSheet> sheets;
    for (const auto& sj : params["sheets"]) {
        if (!sj.is_object()) throw std::invalid_argument("nest: each sheet must be an object");
        NestSheet s;
        s.id = sj.value("id", "sheet" + std::to_string(sheets.size() + 1));
        s.quantity = count_field(sj, "quantity", 1);
        if (sj.contains("contour")) {
            s.outline = strip_closing_point(path2_from_json(sj["contour"]));
            if (!contour_is_closed(s.outline))
                throw std::invalid_argument("nest: sheet '" + s.id + "' contour is not a closed loop");
        } else {
            const double w = num_field(sj, "width", 0), h = num_field(sj, "height", 0);
            if (!(w > 0) || !(h > 0))
                throw std::invalid_argument("nest: sheet '" + s.id + "' needs width and height > 0 or a contour");
            Vec2 o{0, 0};
            if (sj.contains("origin")) {
                const json& oj = sj["origin"];
                if (!oj.is_array() || oj.size() != 2 || !oj[0].is_number() || !oj[1].is_number())
                    throw std::invalid_argument("nest: sheet origin must be [x, y]");
                o = {oj[0].get<double>(), oj[1].get<double>()};
            }
            s.outline = {{o.x, o.y}, {o.x + w, o.y}, {o.x + w, o.y + h}, {o.x, o.y + h}};
        }
        s.exclusions = path_list(sj, "exclusions");
        sheets.push_back(std::move(s));
    }

    const NestResult r = nest(parts, sheets, opt);
    json out{{"schema", "aicad.cam_nest/1"}, {"ok", r.ok}, {"warnings", r.warnings}};
    if (!r.ok) {
        out["reason"] = r.reason;
        return out;
    }
    json placements = json::array();
    for (const NestPlacement& p : r.placements)
        placements.push_back({{"part_id", p.part_id}, {"instance", p.instance}, {"sheet", p.sheet},
                              {"rotation_deg", p.rotation_deg}, {"mirrored", p.mirrored},
                              {"translate", {p.translation.x, p.translation.y}}});
    json sheet_out = json::array();
    double parts_area = 0, sheet_area = 0;
    int placed = 0;
    for (const NestSheetReport& s : r.sheets) {
        std::vector<Path2> contours, open_paths;
        for (int idx : s.placements) {
            const NestPlacement& p = r.placements[static_cast<size_t>(idx)];
            contours.insert(contours.end(), p.contours.begin(), p.contours.end());
            open_paths.insert(open_paths.end(), p.open_paths.begin(), p.open_paths.end());
        }
        parts_area += s.parts_area;
        sheet_area += s.sheet_area;
        placed += static_cast<int>(s.placements.size());
        sheet_out.push_back({{"index", s.index}, {"sheet_id", s.sheet_id}, {"area", s.sheet_area},
                             {"parts_area", s.parts_area}, {"utilization", s.utilization},
                             {"part_count", s.placements.size()},
                             {"used_bbox", {{"min", {s.used_min.x, s.used_min.y}},
                                            {"max", {s.used_max.x, s.used_max.y}}}},
                             {"remnant", {{"x", s.remnant_x}, {"area", s.remnant_area},
                                          {"contours", paths_json(s.remnant)}}},
                             {"placements", s.placements},
                             {"contours", paths_json(contours)},
                             {"open_paths", paths_json(open_paths)}});
    }
    json unplaced = json::array();
    int missing = 0;
    for (const NestUnplaced& u : r.unplaced) {
        unplaced.push_back({{"part_id", u.part_id}, {"count", u.count}, {"reason", u.reason}});
        missing += u.count;
    }
    out["complete"] = r.unplaced.empty();
    out["placements"] = placements;
    out["sheets"] = sheet_out;
    out["unplaced"] = unplaced;
    out["stats"] = {{"sheets_used", r.sheets.size()}, {"parts_placed", placed},
                    {"parts_requested", placed + missing},
                    {"utilization", sheet_area > 0 ? parts_area / sheet_area : 0.0}};
    return out;
}

}  // namespace chudware::cam::cut
