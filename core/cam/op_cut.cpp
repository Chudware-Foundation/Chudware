// core/cam/op_cut.cpp — 2D cutting-head generators (laser / plasma / waterjet)
// and metrology (touch-probe).
//
// Both generators are OCCT-free: geometry arrives as Path2 / Vec3 lists through
// op_common helpers; arithmetic is plain <cmath> / Clipper2-backed geo::.
#include <algorithm>
#include <cmath>
#include <functional>

#include "cam/cut/nest.h"
#include "cam/op_common.h"

namespace chudware {
namespace cam {

// ──────────────────────────────────────────────── 2D cutting head ──

namespace {

// Normalise a 2-D delta into a unit vector; returns {0,1} if degenerate.
Vec2 unit2(double dx, double dy) {
    const double len = std::hypot(dx, dy);
    return (len > 1e-9) ? Vec2{dx / len, dy / len} : Vec2{0.0, 1.0};
}

double dist2(const Vec2& a, const Vec2& b) { return std::hypot(a.x - b.x, a.y - b.y); }

double seg_dist(const Vec2& p, const Vec2& a, const Vec2& b) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double l2 = dx * dx + dy * dy;
    double t = l2 > 1e-18 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(p.x - (a.x + t * dx), p.y - (a.y + t * dy));
}

double loop_dist(const Vec2& p, const Path2& loop) {
    double d = 1e300;
    for (size_t i = 0; i < loop.size(); ++i)
        d = std::min(d, seg_dist(p, loop[i], loop[(i + 1) % loop.size()]));
    return d;
}

double cross2(const Vec2& o, const Vec2& a, const Vec2& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

// Proper or touching intersection of segments ab and cd.
bool segments_meet(const Vec2& a, const Vec2& b, const Vec2& c, const Vec2& d) {
    const double d1 = cross2(c, d, a), d2 = cross2(c, d, b);
    const double d3 = cross2(a, b, c), d4 = cross2(a, b, d);
    return ((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0));
}

bool op_flag(const Operation& op, const char* key) {
    return op.extra.contains(key) && op.extra[key].is_boolean() && op.extra[key].get<bool>();
}

// One closed contour, kerf-compensated and oriented for cutting.
struct Loop {
    Path2 raw;            // programmed contour
    Path2 cut;            // head-centre path
    bool material_inside; // part material inside raw (outline) vs outside (hole)
    bool small = false;   // small hole: slowed feed, leads shortened
    Vec2 lo, hi;          // raw bbox
};

// A lead-in candidate: the start point and the lead polyline from the pierce.
struct Entry {
    bool ok = false;
    size_t seg = 0;       // loop starts on cut[seg] -> cut[seg+1] ...
    double t = 0;         // ... at this fraction of the segment
    Path2 lead;           // pierce point first, start point excluded
};

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// gen_cut2d — laser / plasma / waterjet
//
// Contours are classified by nesting depth: even-depth loops bound part material
// on their inside (outlines), odd-depth loops are holes (comp_side right flips
// this for programs whose top-level loops are openings in the sheet). Then:
//   1. Kerf: outlines are cut outside, holes inside (comp_side != on); open
//      paths are cut on the line.
//   2. Order: optional marking pass over open paths first; then part by part
//      (nearest neighbour between parts), every contour inside a loop before the
//      loop itself, so parts in holes and hole slugs come out before the
//      material holding them is cut free.
//   3. Direction: with climb the part stays on the right of travel (outlines
//      clockwise, holes counter-clockwise; the good side of a CW swirl arc).
//   4. Lead-in: on a long straight segment or a part corner near the head,
//      checked against the material and the kerf; shortened, then switched to a
//      centre pierce (holes) or dropped with a warning when it does not fit.
//   5. Process rules: small-hole feed scale, corner slowdown, microjoints on
//      outlines, overcut, lead-out; travel at the retract height unless the move
//      crosses an already cut loop, which raises the head to clearance.
//
// Z heights: cut_z = heights.top + cut_height (head standoff during cutting).
//            pierce_z = heights.top + pierce_height (standoff for arc strike).
// ─────────────────────────────────────────────────────────────────────────────
GenResult gen_cut2d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    const bool head = ctx.machine.kind == MachineKind::Laser ||
                      ctx.machine.kind == MachineKind::Plasma ||
                      ctx.machine.kind == MachineKind::Waterjet;
    if (!head) {
        res.ok = false;
        res.error = "cut_head_machine_required";
        return res;
    }
    if (op.pierce_height + 1e-9 < op.cut_height) {
        res.ok = false;
        res.error = "cut_pierce_height_below_cut_height";
        return res;
    }

    std::vector<Path2> paths;
    for (const Path2& c : op_contours(op)) {
        Path2 p = cut::strip_closing_point(c);
        if (p.size() >= 2) paths.push_back(std::move(p));
    }
    const size_t first_open = paths.size();
    if (op.geometry.contains("open_paths"))
        for (const auto& j : op.geometry["open_paths"]) {
            Path2 p = path2_from_json(j);
            if (p.size() >= 2) paths.push_back(std::move(p));
        }
    if (paths.empty()) {
        res.ok = false;
        res.error = "cut2d: no contours in geometry";
        return res;
    }
    const std::vector<cut::ContourInfo> info = cut::classify_contours(paths, first_open);

    // ── settings ──
    const bool plasma = ctx.machine.kind == MachineKind::Plasma;
    const double kerf     = op.kerf_override > 0.0 ? op.kerf_override : ctx.machine.kerf;
    const double cut_feed = op.feed_rate > 0.0 ? op.feed_rate : op.feed;
    const double lf       = op.lead_feed  > 0.0 ? op.lead_feed  : cut_feed;
    const double plunge_f = op.plunge     > 0.0 ? op.plunge     : cut_feed * 0.5;
    const double cut_z    = op.heights.top + op.cut_height;
    const double pierce_z = op.heights.top + op.pierce_height;
    const double clear_z  = op.heights.clearance;
    const double travel_z = std::max({op.heights.retract, pierce_z, cut_z});
    const bool travel_low = op.extra.value("travel", std::string("auto")) != "clearance" &&
                            travel_z < clear_z - 1e-9;
    const bool etch       = op_flag(op, "etch_open_paths");
    const double etch_feed = op_num(op, "etch_feed", cut_feed);
    // Plasma defaults follow the common controller hole rule (32 mm at 60 %).
    const double small_d  = op_num(op, "small_hole_diameter", plasma ? 32.0 : 0.0);
    const double small_k  = std::clamp(op_num(op, "small_hole_feed_scale", plasma ? 0.6 : 1.0), 0.05, 1.0);
    const double corner_k = std::clamp(op_num(op, "corner_feed_scale", 1.0), 0.05, 1.0);
    const double corner_a = op_num(op, "corner_angle_deg", 30.0) * M_PI / 180.0;
    const double corner_d = std::max(0.0, op_num(op, "corner_slow_distance", std::max(1.0, 2.0 * kerf)));
    const double overcut  = std::max(0.0, op_num(op, "overcut", 0.0));
    const int mj_count    = std::max(0, static_cast<int>(op_num(op, "microjoint_count", 0.0)));
    const double mj_width = std::max(0.0, op_num(op, "microjoint_width", 0.5));
    const double pierce_clear = std::max(0.0, op_num(op, "pierce_clearance", kerf));
    // A laser restarts mid-material without a pierce dwell; plasma and waterjet re-pierce.
    const bool repierce = ctx.machine.kind != MachineKind::Laser || op.pierce_delay > 0;
    const bool climb = op.direction == CutDirection::Climb;     // part on the right of travel
    const CompSide scrap_side = climb ? CompSide::Left : CompSide::Right;
    const bool base_inside = op.comp_side != CompSide::Right;
    const int pass_count = std::max(1, op.passes);

    // ── closed loops: kerf side, orientation ──
    std::vector<Loop> loops(paths.size());
    for (size_t i = 0; i < first_open; ++i) {
        if (!info[i].closed) continue;
        Loop& L = loops[i];
        L.raw = paths[i];
        L.material_inside = ((info[i].depth % 2) == 0) == base_inside;
        geo::bbox(L.raw, L.lo, L.hi);
        L.cut = L.raw;
        if (kerf > 0.0 && op.comp_side != CompSide::On) {
            Region reg;
            reg.outer = geo::ensure_ccw(L.raw);
            auto offs = geo::offset_region(reg, L.material_inside ? kerf * 0.5 : -kerf * 0.5);
            if (offs.empty()) {
                res.warnings.push_back("cut2d: contour " + std::to_string(i) +
                                       " is narrower than the kerf; cut on the line");
            } else {
                size_t big = 0;
                for (size_t k = 1; k < offs.size(); ++k)
                    if (geo::area(offs[k].outer) > geo::area(offs[big].outer)) big = k;
                if (offs.size() > 1)
                    res.warnings.push_back("cut2d: kerf offset splits contour " + std::to_string(i) +
                                           "; cutting its largest piece");
                L.cut = offs[big].outer;
            }
        }
        const bool want_ccw = climb ? !L.material_inside : L.material_inside;
        L.cut = want_ccw ? geo::ensure_ccw(L.cut) : geo::ensure_cw(L.cut);
        if (!L.material_inside && small_d > 0) {
            const double per = geo::perimeter(L.raw);
            L.small = per > 1e-9 && 4.0 * geo::area(L.raw) / per < small_d;
        }
    }

    // Material test: inside an odd number of closed loops (or an even one when the
    // top-level loops are openings).
    auto in_material = [&](const Vec2& p) {
        int count = 0;
        for (size_t i = 0; i < first_open; ++i) {
            const Loop& L = loops[i];
            if (L.raw.empty() || p.x < L.lo.x || p.x > L.hi.x || p.y < L.lo.y || p.y > L.hi.y) continue;
            if (geo::point_in_polygon(p, L.raw)) ++count;
        }
        return (count % 2 == 1) == base_inside;
    };
    // Clearance of a point from every programmed loop near it (own loop optional).
    auto clearance_ok = [&](const Vec2& p, double need, size_t skip) {
        if (need <= 0) return true;
        for (size_t i = 0; i < first_open; ++i) {
            const Loop& L = loops[i];
            if (L.raw.empty() || i == skip) continue;
            if (p.x < L.lo.x - need || p.x > L.hi.x + need || p.y < L.lo.y - need || p.y > L.hi.y + need)
                continue;
            if (loop_dist(p, L.raw) < need) return false;
        }
        return true;
    };
    // A lead (pierce point first, ending at `end` on the cut path) is valid when it
    // runs through scrap, keeps its kerf off every edge, and the pierce has room.
    auto lead_ok = [&](const Path2& lead, const Vec2& end, size_t own, bool pierces) {
        if (lead.empty()) return true;
        if (pierces && !clearance_ok(lead.front(), pierce_clear, static_cast<size_t>(-1))) return false;
        Path2 pts = lead;
        pts.push_back(end);
        const double near_end = kerf + 0.1;
        const double need = std::max(0.0, kerf * 0.5 - 0.02);
        for (size_t s = 0; s + 1 < pts.size(); ++s) {
            const double len = dist2(pts[s], pts[s + 1]);
            const int steps = std::min(64, std::max(1, static_cast<int>(std::ceil(len / 0.25))));
            for (int k = 0; k <= steps; ++k) {
                const double t = static_cast<double>(k) / steps;
                const Vec2 q{pts[s].x + (pts[s + 1].x - pts[s].x) * t, pts[s].y + (pts[s + 1].y - pts[s].y) * t};
                const bool at_end = dist2(q, end) < near_end;
                if (!at_end && in_material(q)) return false;
                if (!clearance_ok(q, need, own)) return false;
                if (!at_end && need > 0 && loop_dist(q, loops[own].raw) < need) return false;
            }
        }
        return true;
    };
    auto make_lead_in = [&](const Vec2& p0, const Vec2& d, double scale) {
        Lead l = op.lead_in;
        l.radius *= scale;
        l.length *= scale;
        if (l.type == LeadType::Line) {
            const double s = scrap_side == CompSide::Left ? 1.0 : -1.0;
            const Vec2 n{-d.y * s, d.x * s};
            const double r = l.length * std::sqrt(0.5);
            return Path2{{p0.x + (n.x - d.x) * r, p0.y + (n.y - d.y) * r}};
        }
        return geo::lead_in_path(p0, d, l, scrap_side, true);
    };
    auto make_lead_out = [&](const Vec2& p1, const Vec2& d, double scale) {
        Lead l = op.lead_out;
        l.radius *= scale;
        l.length *= scale;
        if (l.type == LeadType::Line) {
            const double s = scrap_side == CompSide::Left ? 1.0 : -1.0;
            const Vec2 n{-d.y * s, d.x * s};
            const double r = l.length * std::sqrt(0.5);
            return Path2{{p1.x + (n.x + d.x) * r, p1.y + (n.y + d.y) * r}};
        }
        // geo::lead_out_path mirrors a lead-in run backwards, which swaps the side.
        return geo::lead_out_path(p1, d, l, scrap_side == CompSide::Left ? CompSide::Right : CompSide::Left,
                                  true);
    };

    PathBuilder pb(op.heights, cut_feed, plunge_f, 5000.0);
    pb.set_spindle(0);   // laser / plasma / waterjet: no spindle
    bool started = false;
    std::vector<size_t> cut_done;   // closed loops already cut free

    // ── travel: low over scrap, raised over anything already cut ──
    auto travel_to = [&](const Vec2& target) {
        const Vec3 cur = pb.pos();
        if (!started || !travel_low) {
            pb.rapid_to_clearance();
            pb.rapid_xy(target);
            started = true;
            return;
        }
        const Vec2 a{cur.x, cur.y};
        const Vec2 mid{(a.x + target.x) * 0.5, (a.y + target.y) * 0.5};
        bool crosses = false;
        for (size_t i : cut_done) {
            const Loop& L = loops[i];
            if (std::max(a.x, target.x) < L.lo.x || std::min(a.x, target.x) > L.hi.x ||
                std::max(a.y, target.y) < L.lo.y || std::min(a.y, target.y) > L.hi.y) continue;
            if (geo::point_in_polygon(mid, L.raw)) { crosses = true; break; }
            for (size_t k = 0; k < L.raw.size() && !crosses; ++k)
                crosses = segments_meet(a, target, L.raw[k], L.raw[(k + 1) % L.raw.size()]);
            if (crosses) break;
        }
        const double z = crosses ? clear_z : travel_z;
        if (cur.z < z - 1e-9) pb.rapid_to({cur.x, cur.y, z});
        pb.rapid_to({target.x, target.y, std::max(z, std::min(cur.z, clear_z))});
    };
    auto descend = [&]() {   // rapid down to the travel height above the pierce
        const Vec3 at = pb.pos();
        if (at.z > travel_z + 1e-9) pb.rapid_to({at.x, at.y, travel_z});
    };
    auto pierce = [&]() {
        descend();
        pb.plunge_to(pierce_z);                  // head descends to pierce standoff
        if (op.pierce_delay > 0.0) pb.dwell(op.pierce_delay);
        if (pierce_z - cut_z > 1e-6) pb.plunge_to(cut_z);   // settle to cutting standoff
    };

    // ── open paths ──
    auto cut_open = [&](size_t i, bool mark) {
        Path2 p = paths[i];
        const Vec3 cur = pb.pos();
        if (started && dist2({cur.x, cur.y}, p.back()) < dist2({cur.x, cur.y}, p.front()))
            std::reverse(p.begin(), p.end());
        travel_to(p.front());
        pb.set_mark(mark);
        if (mark) {
            descend();
            pb.plunge_to(cut_z);
            pb.set_feed(etch_feed);
        } else {
            pierce();
            pb.set_feed(cut_feed);
        }
        for (size_t k = 1; k < p.size(); ++k) pb.feed_to(p[k], cut_z);
        pb.set_mark(false);
    };

    // ── closed loops ──
    auto choose_entry = [&](size_t i) {
        const Loop& L = loops[i];
        const Path2& c = L.cut;
        const size_t n = c.size();
        const Vec3 cur3 = pb.pos();
        const Vec2 cur = started ? Vec2{cur3.x, cur3.y} : c.front();
        const double lead_extent = std::max(op.lead_in.radius, op.lead_in.length);
        const double seg_min = std::max({1.0, 3.0 * kerf, 2.0 * lead_extent});
        std::vector<std::pair<double, Entry>> segs, corners, verts;
        for (size_t k = 0; k < n; ++k) {
            const Vec2& a = c[k];
            const Vec2& b = c[(k + 1) % n];
            const double len = dist2(a, b);
            Entry e;
            e.seg = k;
            if (len >= seg_min) {
                e.t = 0.5;
                segs.push_back({dist2(cur, {(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}), e});
            }
            e.t = 0;
            const Vec2& prev = c[(k + n - 1) % n];
            const Vec2 din = unit2(a.x - prev.x, a.y - prev.y);
            const Vec2 dout = unit2(b.x - a.x, b.y - a.y);
            const double turn = std::atan2(din.x * dout.y - din.y * dout.x, din.x * dout.x + din.y * dout.y);
            const bool toward_part = climb ? turn < 0 : turn > 0;
            if (toward_part && std::fabs(turn) >= M_PI / 6) corners.push_back({dist2(cur, a), e});
            verts.push_back({dist2(cur, a), e});
        }
        auto by_dist = [](const auto& x, const auto& y) { return x.first < y.first; };
        std::stable_sort(segs.begin(), segs.end(), by_dist);
        std::stable_sort(corners.begin(), corners.end(), by_dist);
        std::stable_sort(verts.begin(), verts.end(), by_dist);
        const double scales[] = {1.0, 0.5, 0.25};
        if (op.lead_in.type != LeadType::None) {
            for (const auto* list : {&segs, &corners, &verts}) {
                for (size_t k = 0; k < list->size() && k < 16; ++k) {
                    Entry e = (*list)[k].second;
                    const Vec2& a = c[e.seg];
                    const Vec2& b = c[(e.seg + 1) % n];
                    const Vec2 p0{a.x + (b.x - a.x) * e.t, a.y + (b.y - a.y) * e.t};
                    const Vec2 d = unit2(b.x - a.x, b.y - a.y);
                    for (double s : scales) {
                        Path2 lead = make_lead_in(p0, d, L.small ? s * 0.5 : s);
                        if (lead_ok(lead, p0, i, true)) {
                            e.lead = std::move(lead);
                            e.ok = true;
                            return e;
                        }
                    }
                }
            }
            // Small holes: pierce in the middle and run straight to the nearest vertex.
            if (!L.material_inside) {
                Region hole;
                hole.outer = geo::ensure_ccw(L.raw);
                const Vec2 centre = region_inside_point(hole);
                Entry e;
                double best = 1e300;
                for (size_t v = 0; v < n; ++v) {
                    const double dd = dist2(centre, c[v]);
                    if (dd < best) { best = dd; e.seg = v; }
                }
                Path2 lead{centre};
                if (lead_ok(lead, c[e.seg], i, true)) {
                    e.lead = std::move(lead);
                    e.ok = true;
                    return e;
                }
            }
            res.warnings.push_back("cut2d: no lead-in fits contour " + std::to_string(i) +
                                   "; piercing on the contour");
        }
        Entry e = segs.empty() ? verts.front().second : segs.front().second;
        e.ok = true;
        return e;
    };

    auto cut_loop = [&](size_t i) {
        const Loop& L = loops[i];
        const size_t n = L.cut.size();
        if (n < 3) return;
        const double f = cut_feed * (L.small ? small_k : 1.0);
        const double lead_f = lf * (L.small ? small_k : 1.0);
        for (int pass = 0; pass < pass_count; ++pass) {
            const Entry e = choose_entry(i);
            // Loop starting (and closing) at the entry point.
            Path2 loop;
            const Vec2& a = L.cut[e.seg];
            const Vec2& b = L.cut[(e.seg + 1) % n];
            const Vec2 p0{a.x + (b.x - a.x) * e.t, a.y + (b.y - a.y) * e.t};
            loop.push_back(p0);
            for (size_t k = 1; k <= n; ++k) {
                const Vec2& v = L.cut[(e.seg + k) % n];
                if (k == n && e.t <= 1e-12) break;
                loop.push_back(v);
            }
            // Traversal: around the loop back to p0, then the overcut.
            Path2 trav = loop;
            trav.push_back(p0);
            std::vector<double> s_at{0.0};
            for (size_t k = 1; k < trav.size(); ++k) s_at.push_back(s_at.back() + dist2(trav[k - 1], trav[k]));
            const double perim = s_at.back();

            // Microjoint gaps (outlines only) and slow zones around sharp corners.
            std::vector<std::pair<double, double>> slow, gaps;
            if (mj_count > 0 && L.material_inside && mj_width > 0) {
                if (mj_width * 4.0 * mj_count < perim) {
                    for (int j = 0; j < mj_count; ++j) {
                        const double c = perim * (j + 0.5) / mj_count;
                        gaps.push_back({c - mj_width * 0.5, c + mj_width * 0.5});
                    }
                } else if (pass == 0) {
                    res.warnings.push_back("cut2d: contour " + std::to_string(i) +
                                           " is too short for its microjoints; cut without them");
                }
            }
            // The overcut retraces the start of the loop, short of the first joint.
            if (overcut > 0 && perim > 1e-9) {
                double left = std::min(overcut, perim * 0.5);
                if (!gaps.empty()) left = std::min(left, std::max(0.0, gaps.front().first));
                for (size_t k = 0; k < loop.size() && left > 1e-9; ++k) {
                    const Vec2& u = loop[k];
                    const Vec2& v = loop[(k + 1) % loop.size()];
                    const double seg = dist2(u, v);
                    if (seg <= 1e-12) continue;
                    const double t = std::min(1.0, left / seg);
                    const Vec2 q{u.x + (v.x - u.x) * t, u.y + (v.y - u.y) * t};
                    left -= seg * t;
                    s_at.push_back(s_at.back() + dist2(trav.back(), q));
                    trav.push_back(q);
                }
            }
            const double total = s_at.back();

            if (corner_k < 1.0 && corner_d > 0) {
                for (size_t k = 0; k < loop.size(); ++k) {
                    const Vec2& prev = loop[(k + loop.size() - 1) % loop.size()];
                    const Vec2& v = loop[k];
                    const Vec2& next = loop[(k + 1) % loop.size()];
                    const Vec2 din = unit2(v.x - prev.x, v.y - prev.y);
                    const Vec2 dout = unit2(next.x - v.x, next.y - v.y);
                    const double turn = std::fabs(std::atan2(din.x * dout.y - din.y * dout.x,
                                                             din.x * dout.x + din.y * dout.y));
                    if (turn < corner_a) continue;
                    slow.push_back({s_at[k] - corner_d, s_at[k] + corner_d});
                    if (k == 0) slow.push_back({perim - corner_d, perim + corner_d});
                }
            }
            auto in_any = [](const std::vector<std::pair<double, double>>& zones, double s) {
                for (const auto& z : zones) if (s > z.first && s < z.second) return true;
                return false;
            };
            auto point_at = [&](double s) {
                const size_t k = static_cast<size_t>(std::upper_bound(s_at.begin(), s_at.end(), s) - s_at.begin());
                if (k == 0) return trav.front();
                if (k >= s_at.size()) return trav.back();
                const double span = s_at[k] - s_at[k - 1];
                const double t = span > 1e-12 ? (s - s_at[k - 1]) / span : 1.0;
                return Vec2{trav[k - 1].x + (trav[k].x - trav[k - 1].x) * t,
                            trav[k - 1].y + (trav[k].y - trav[k - 1].y) * t};
            };
            std::vector<double> breaks(s_at.begin(), s_at.end());
            for (const auto* zones : {&slow, &gaps})
                for (const auto& z : *zones)
                    for (double s : {z.first, z.second})
                        if (s > 0 && s < total) breaks.push_back(s);
            std::sort(breaks.begin(), breaks.end());

            // ── pierce, lead-in ──
            const Vec2 pierce_pt = e.lead.empty() ? p0 : e.lead.front();
            travel_to(pierce_pt);
            pierce();
            if (!e.lead.empty()) {
                Path2 lead = e.lead;
                lead.push_back(p0);      // the lead polyline excludes p0
                pb.lead(lead, cut_z, lead_f);
            }
            // ── loop, microjoint gaps, overcut ──
            bool in_gap = false;
            for (size_t k = 1; k < breaks.size(); ++k) {
                const double s0 = breaks[k - 1], s1 = breaks[k];
                if (s1 - s0 <= 1e-9) continue;
                const double mid = (s0 + s1) * 0.5;
                const Vec2 q = point_at(s1);
                if (in_any(gaps, mid)) {
                    pb.rapid_to({q.x, q.y, cut_z});   // beam off across the joint
                    in_gap = true;
                    continue;
                }
                if (in_gap) {
                    in_gap = false;
                    if (repierce) {
                        const Vec3 at = pb.pos();
                        if (pierce_z - cut_z > 1e-6) pb.rapid_to({at.x, at.y, pierce_z});
                        if (op.pierce_delay > 0.0) pb.dwell(op.pierce_delay);
                        if (pierce_z - cut_z > 1e-6) pb.plunge_to(cut_z);
                    }
                }
                pb.set_feed(in_any(slow, mid) ? f * corner_k : f);
                pb.feed_to(q, cut_z);
            }
            // ── lead-out ──
            if (op.lead_out.type != LeadType::None && trav.size() >= 2) {
                const Vec2& end = trav.back();
                const Vec2& before = trav[trav.size() - 2];
                const Vec2 dout = unit2(end.x - before.x, end.y - before.y);
                for (double s : {1.0, 0.5, 0.25}) {
                    Path2 lout = make_lead_out(end, dout, L.small ? s * 0.5 : s);
                    Path2 rev(lout.rbegin(), lout.rend());
                    if (!lout.empty() && lead_ok(rev, end, i, false)) {
                        pb.lead(lout, cut_z, lead_f);
                        break;
                    }
                }
            }
            if (pass == 0) cut_done.push_back(i);
        }
    };

    // ── order: marking pass, then part by part, inside out ──
    std::vector<std::vector<size_t>> children(paths.size());
    std::vector<size_t> roots, marks;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (etch && !info[i].closed) { marks.push_back(i); continue; }
        if (info[i].parent >= 0) children[static_cast<size_t>(info[i].parent)].push_back(i);
        else roots.push_back(i);
    }
    auto entry_distance = [&](size_t i) {
        const Vec3 c3 = pb.pos();
        const Vec2 c{c3.x, c3.y};
        if (!started) return std::hypot(paths[i].front().x, paths[i].front().y);
        if (!info[i].closed) return std::min(dist2(c, paths[i].front()), dist2(c, paths[i].back()));
        double best = 1e300;
        for (const Vec2& v : loops[i].cut) best = std::min(best, dist2(c, v));
        return best;
    };
    std::function<void(std::vector<size_t>)> cut_group = [&](std::vector<size_t> group) {
        while (!group.empty()) {
            size_t pick = 0;
            double best = 1e300;
            for (size_t k = 0; k < group.size(); ++k) {
                const double d = entry_distance(group[k]);
                if (d < best - 1e-9) { best = d; pick = k; }
            }
            const size_t i = group[pick];
            group.erase(group.begin() + static_cast<std::ptrdiff_t>(pick));
            if (info[i].closed) {
                cut_group(children[i]);
                cut_loop(i);
            } else {
                for (int pass = 0; pass < pass_count; ++pass) cut_open(i, false);
            }
        }
    };
    {
        std::vector<size_t> group = marks;
        while (!group.empty()) {
            size_t pick = 0;
            double best = 1e300;
            for (size_t k = 0; k < group.size(); ++k) {
                const double d = entry_distance(group[k]);
                if (d < best - 1e-9) { best = d; pick = k; }
            }
            cut_open(group[pick], true);
            group.erase(group.begin() + static_cast<std::ptrdiff_t>(pick));
        }
    }
    cut_group(roots);
    pb.rapid_to_clearance();

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ──────────────────────────────────────────────────── probing ──

// gen_probe — touch-probe surface measurement
//
// Algorithm per point:
//   1. Rapid to clearance, position XY.
//   2. Plunge (Plunge-kind move) toward the expected surface at heights.bottom
//      (or the per-point Z when the Vec3 carries one).  The POST converts this
//      Plunge move to G38.2 for probe operations.
//   3. Retract to clearance (Retract move).
//   4. Optional XY edge probe when op.extra["direction"] is present:
//      back up in the opposite direction, descend to the surface level, feed
//      laterally across the nominal edge position.  Retract.
// ─────────────────────────────────────────────────────────────────────────────
GenResult gen_probe(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    std::vector<Vec3> pts = op_points(op);
    if (pts.empty()) {
        res.ok = false;
        res.error = "probe: no probe points";
        return res;
    }

    // Optional XY edge-probe direction: op.extra["direction"] = [dx, dy].
    bool   has_dir    = false;
    Vec2   xy_dir     {1.0, 0.0};
    double probe_dist = op_num(op, "probe_dist", 5.0);  // lateral travel each side (mm)

    if (op.extra.contains("direction")) {
        const auto& d = op.extra["direction"];
        if (d.is_array() && d.size() >= 2) {
            const double dx  = d[0].get<double>();
            const double dy  = d[1].get<double>();
            const double len = std::hypot(dx, dy);
            if (len > 1e-9) {
                xy_dir  = {dx / len, dy / len};
                has_dir = true;
            }
        }
    }

    PathBuilder pb(op.heights, op.feed, op.plunge, 5000.0);
    pb.set_spindle(0);   // probe: no spindle

    for (const Vec3& p : pts) {
        const Vec2 xy{p.x, p.y};
        // Per-point Z takes priority; fall back to heights.bottom (part surface).
        const double probe_z = (std::fabs(p.z) > 1e-9) ? p.z : op.heights.bottom;

        // ── Z surface probe ─────────────────────────────────────────────────
        pb.rapid_to_clearance();       // safe height above point
        pb.rapid_xy(xy);               // position XY at clearance
        pb.plunge_to(probe_z);         // Plunge → POST: G38.2 Z<probe_z>
        pb.rapid_to_clearance();       // Retract after touch

        // ── optional XY edge probe ──────────────────────────────────────────
        // Approach from the opposite side of the expected edge at surface level,
        // feed through the nominal edge position in the probe direction.
        if (has_dir) {
            const Vec2 start{xy.x - xy_dir.x * probe_dist,
                             xy.y - xy_dir.y * probe_dist};
            pb.rapid_xy(start);                // move to approach position at clearance
            pb.plunge_to(op.heights.top);      // descend to surface level for lateral probe
            pb.feed_to({xy.x + xy_dir.x * probe_dist,
                        xy.y + xy_dir.y * probe_dist},
                       op.heights.top);        // lateral feed — POST emits G38.2 in XY
            pb.rapid_to_clearance();
        }
    }

    pb.rapid_to_clearance();
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

}  // namespace cam
}  // namespace chudware
