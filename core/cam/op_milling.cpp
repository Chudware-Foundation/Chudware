// core/cam/op_milling.cpp — 2.5D milling generators: face, contour/profile,
// pocket (with islands), slot, 2D chamfer, helical bore.
#define _USE_MATH_DEFINES  // MSVC needs this before <cmath> for M_PI (mirrors geom/plane.cpp)
#include <algorithm>
#include <cmath>

#include "cam/op_common.h"

namespace chudware {
namespace cam {

namespace {
// Orient a loop for the requested cut direction. We treat the geometric CCW
// orientation as "climb" for an outer boundary; conventional reverses it.
Path2 orient(const Path2& loop, CutDirection dir) {
    bool ccw = geo::is_ccw(loop);
    bool want_ccw = (dir == CutDirection::Climb);
    if (ccw != want_ccw) { Path2 r(loop.rbegin(), loop.rend()); return r; }
    return loop;
}
PathBuilder make_builder(const Operation& op) {
    return PathBuilder(op.heights, op.feed, op.plunge, 5000.0);
}

// Distance from p to the nearest edge of the region (outer boundary or a hole).
double boundary_distance(const Vec2& p, const Region& reg) {
    double best = 1e300;
    auto scan = [&](const Path2& loop) {
        const size_t n = loop.size();
        for (size_t i = 0; i < n; ++i) {
            const Vec2& a = loop[i];
            const Vec2& b = loop[(i + 1) % n];
            const double vx = b.x - a.x, vy = b.y - a.y;
            const double len2 = vx * vx + vy * vy;
            double t = len2 > 1e-18 ? ((p.x - a.x) * vx + (p.y - a.y) * vy) / len2 : 0.0;
            t = std::clamp(t, 0.0, 1.0);
            best = std::min(best, std::hypot(p.x - (a.x + t * vx), p.y - (a.y + t * vy)));
        }
    };
    scan(reg.outer);
    for (const Path2& h : reg.holes) scan(h);
    return best;
}

// The inside point farthest from every wall (a grid search refined around the best
// sample), so a helical entry gets as much room as the region allows.
Vec2 roomiest_point(const Region& reg, double& room) {
    Vec2 best = region_inside_point(reg);
    room = geo::point_in_region(best, reg) ? boundary_distance(best, reg) : 0.0;
    Vec2 lo, hi;
    geo::bbox(reg.outer, lo, hi);
    double sx = (hi.x - lo.x) / 24.0, sy = (hi.y - lo.y) / 24.0;
    for (int pass = 0; pass < 3; ++pass) {
        const Vec2 c = best;
        for (int j = 0; j <= 24; ++j)
            for (int i = 0; i <= 24; ++i) {
                const Vec2 p = pass == 0 ? Vec2{lo.x + i * sx, lo.y + j * sy}
                                         : Vec2{c.x + (i - 12) * sx, c.y + (j - 12) * sy};
                if (!geo::point_in_region(p, reg)) continue;
                const double d = boundary_distance(p, reg);
                if (d > room) { room = d; best = p; }
            }
        sx /= 6.0; sy /= 6.0;
    }
    return best;
}

// Helical descent (two semicircular arcs per turn, so the post emits G2/G3 with Z)
// from z_from to z_to on a circle about c, ending with a flat revolution at z_to. The
// tool must already be at c + (radius, 0) at z_from.
void helix_arcs(PathBuilder& pb, const Vec2& c, double radius, double z_from, double z_to,
                double pitch, bool ccw, double ramp_feed) {
    const double cut_feed = pb.feed();
    pb.set_feed(ramp_feed);
    const Vec2 a{c.x + radius, c.y}, b{c.x - radius, c.y};
    const double descent = z_from - z_to;
    const int turns = descent > 1e-9 ? std::max(1, (int)std::ceil(descent / std::max(1e-3, pitch))) : 0;
    for (int t = 0; t < turns; ++t) {
        const double z0 = z_from - descent * t / turns;
        const double z1 = z_from - descent * (t + 1) / turns;
        pb.arc_to(b, c, ccw, 0.5 * (z0 + z1));
        pb.arc_to(a, c, ccw, z1);
    }
    pb.set_feed(cut_feed);
    pb.arc_to(b, c, ccw, z_to);
    pb.arc_to(a, c, ccw, z_to);
}
}  // namespace

// ───────────────────────────────────────────────────────────────── facing ──
GenResult gen_face(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    // region to face: explicit regions, else the stock top rectangle
    std::vector<Region> regs = op_regions(op);
    if (regs.empty()) {
        Region r;
        const Stock& s = ctx.stock;
        r.outer = {{s.min.x, s.min.y}, {s.max.x, s.min.y}, {s.max.x, s.max.y}, {s.min.x, s.max.y}};
        if (r.outer[0].x == r.outer[2].x) { res.ok = false; res.error = "face: no region and empty stock bbox"; return res; }
        regs.push_back(r);
    }
    double r = ctx.tool.effective_radius();
    // grow region by tool radius so passes clear the edges of the stock
    std::vector<Region> area = geo::offset_regions(regs, r * 0.9);
    if (area.empty()) area = regs;
    double stepover = op.stepover > 0 ? op.stepover : r;
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);
    for (double z : levels) {
        auto strokes = geo::raster_fill(area, stepover, op.angle, op.pattern != CutPattern::OneWay);
        if (strokes.empty()) { res.warnings.push_back("face: no strokes at a level"); continue; }
        // link strokes: rapid to first, then feed across each, feed-link to the next
        pb.rapid_xy(strokes.front().front());
        pb.plunge_to(z);
        Vec2 last = strokes.front().front();
        for (auto& st : strokes) {
            if (std::hypot(st.front().x - last.x, st.front().y - last.y) > stepover * 2.5) {
                pb.rapid_to_clearance();
                pb.rapid_xy(st.front());
                pb.plunge_to(z);
            } else {
                pb.feed_to(st.front(), z);  // stepover link at depth
            }
            pb.feed_to(st.back(), z);
            last = st.back();
        }
        pb.rapid_to_clearance();
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ─────────────────────────────────────────────────────────── contour/profile ──
// comp_side outside keeps the material: a region's outer boundary is cut outside it and
// its holes inside them; a bare contour is cut outside itself. inside is the reverse,
// and on runs the tool centre along the line. Each cut loop knows which side its
// material is on, which sets the climb direction and puts the leads off the part.
GenResult gen_contour2d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    std::vector<Region> shapes = op_regions(op);
    for (const Path2& c : op_contours(op)) shapes.push_back(Region{c, {}});
    if (shapes.empty()) { res.ok = false; res.error = "contour: no contours/regions"; return res; }

    double r = ctx.tool.effective_radius();
    double off = r + op.stock_to_leave;
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);
    const bool climb = op.direction == CutDirection::Climb;

    struct CutLoop { Path2 pts; bool material_inside; };
    int too_small = 0;  // holes the tool does not fit into
    for (const Region& shape : shapes) {
        if (shape.outer.size() < 2) continue;
        Region reg{geo::ensure_ccw(shape.outer), {}};
        for (const Path2& h : shape.holes) reg.holes.push_back(geo::ensure_cw(h));
        std::vector<CutLoop> cut_loops;
        const bool centred = op.comp_side == CompSide::On || op.comp_in_control;
        // Outside/on: the region is material, so it lies inside outer loops and outside
        // hole loops. Inside: the region is the void being cut round.
        const bool region_is_material = op.comp_side != CompSide::Right;
        if (centred) {
            cut_loops.push_back({reg.outer, region_is_material});
            for (auto& h : reg.holes) cut_loops.push_back({h, !region_is_material});
        } else {
            auto offs = geo::offset_region(reg, region_is_material ? off : -off);
            for (auto& o : offs) {
                cut_loops.push_back({o.outer, region_is_material});
                for (auto& h : o.holes) cut_loops.push_back({h, !region_is_material});
            }
            if (cut_loops.empty()) { res.warnings.push_back("contour: offset collapsed a loop"); continue; }
            if (region_is_material)
                for (const Path2& h : reg.holes)
                    if (geo::offset_region(Region{geo::ensure_ccw(h), {}}, -off).empty()) ++too_small;
        }
        for (const CutLoop& cl : cut_loops) {
            if (cl.pts.size() < 2) continue;
            Path2 oriented = geo::orient_for_cut(cl.pts, cl.material_inside, climb, op.spindle_dir);
            const bool away_left = geo::away_is_left(oriented, cl.material_inside);
            const Lead lin = geo::fit_lead(op.lead_in, oriented, cl.material_inside);
            const Lead lout = geo::fit_lead(op.lead_out, oriented, cl.material_inside);
            size_t nlev = levels.size();
            for (size_t li = 0; li < nlev; ++li) {
                double z = levels[li];
                bool last = (li + 1 == nlev);
                pb.cut_loop(oriented, z, lin, lout, away_left,
                            last ? op.tab_count : 0, op.tab_width, op.tab_height,
                            op.heights.top);
            }
            // spring/finish passes at final depth, no stock-to-leave
            for (int fp = 0; fp < op.finish_passes; ++fp)
                pb.cut_loop(oriented, levels.back(), lin, lout, away_left, 0, 0, 0, op.heights.top);
        }
    }
    if (too_small > 0)
        res.warnings.push_back("contour: " + std::to_string(too_small) +
                               (too_small == 1 ? " hole is" : " holes are") +
                               " too small for the tool and not cut; drill them or use a smaller tool");
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ─────────────────────────────────────────────────── pocket clearing (islands) ──
GenResult gen_pocket2d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    std::vector<Region> regs = op_regions(op);
    if (regs.empty()) { res.ok = false; res.error = "pocket: no regions"; return res; }
    double r = ctx.tool.effective_radius();
    double stepover = op.stepover > 0 ? op.stepover : r * 0.8;
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);

    for (const Region& reg : regs) {
        // concentric clearing loops (outer wall inward)
        auto pocket_levels = geo::pocket_offsets(reg, r, stepover, op.stock_to_leave);
        if (pocket_levels.empty()) { res.warnings.push_back("pocket: tool too large for region"); continue; }
        // Helical entry about the roomiest inside point. Its radius (ramp.diameter / 2, or
        // the stepover by default) is clamped so the tool never reaches past the walls
        // less the finishing allowance: a 2.2 mm hole with a 2 mm tool gets a 0.1 mm helix.
        double room = 0;
        Vec2 entry = roomiest_point(reg, room);
        const double want_r = op.ramp.diameter > 0 ? op.ramp.diameter * 0.5 : std::min(r * 0.9, stepover);
        const double fit_r = room - r - op.stock_to_leave;
        const double helix_r = std::max(0.0, std::min(want_r, fit_r));
        if (op.ramp.type == RampType::Helix && op.ramp.diameter > 0 && helix_r + 1e-6 < want_r)
            res.warnings.push_back("pocket: helix diameter " + std::to_string(op.ramp.diameter) +
                                   " mm does not fit the region; reduced to " +
                                   std::to_string(2 * helix_r) + " mm");
        // Where the cutter's centre may go, with a little slack for the offsets' own tolerance.
        const auto open_regions = geo::machinable_region(reg, r, op.stock_to_leave - 0.02);
        const geo::RegionIndex open(open_regions);
        for (double z : levels) {
            if (op.ramp.type == RampType::Helix && helix_r > 1e-3)
                pb.helix_entry(entry, helix_r, op.heights.top, z, op.ramp_feed,
                               std::max(0.05, 2 * M_PI * helix_r *
                                                  std::tan(std::max(0.5, op.ramp.angle) * M_PI / 180.0)));
            else {
                // straight-plunge entry: rapid over the entry point at clearance FIRST,
                // then plunge — else the tool plunges from wherever the previous loop/level
                // ended, air-cutting or diving into a wall. rapid_xy retracts to
                // the clearance plane internally before the XY traverse.
                pb.rapid_xy(entry);
                pb.plunge_to(z);
            }
            // cut concentric loops inner->outer (climb-friendly) at this Z
            Vec2 at = entry;
            for (auto it = pocket_levels.rbegin(); it != pocket_levels.rend(); ++it) {
                for (Path2& loop : *it) {
                    if (loop.size() < 3) continue;
                    Path2 oriented = orient(loop, op.direction);
                    // approach: feed to the loop start at depth, or over an island in the way
                    link_or_lift(pb, at, oriented.front(), z, open);
                    at = oriented.front();
                    for (size_t i = 1; i <= oriented.size(); ++i)
                        pb.feed_to(oriented[i % oriented.size()], z);
                }
            }
            pb.rapid_to_clearance();
        }
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ───────────────────────────────────────────────────────────────────── slot ──
GenResult gen_slot(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    std::vector<Path2> center = op_contours(op);
    if (center.empty()) { res.ok = false; res.error = "slot: no centerline contour"; return res; }
    double dia = ctx.tool.diameter;
    double width = op_num(op, "width", dia);
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);

    if (width <= dia + 1e-6) {
        // single pass along the centerline at each depth (ramped entry)
        for (const Path2& c : center) {
            if (c.size() < 2) continue;
            for (double z : levels) {
                pb.rapid_xy(c.front());
                if (op.ramp.type != RampType::Plunge && c.size() >= 2)
                    pb.zigzag_entry(c[0], c[1], op.heights.top, z, op.ramp_feed);
                else
                    pb.plunge_to(z);
                for (size_t i = 1; i < c.size(); ++i) pb.feed_to(c[i], z);
                pb.rapid_to_clearance();
            }
        }
    } else {
        // wide slot -> pocket the stadium region(s)
        auto ribbons = geo::offset_open(center, width * 0.5, geo::JoinType::Round, true);
        Operation pk = op;
        pk.geometry = json::object();
        json regs = json::array();
        for (auto& rb : ribbons) regs.push_back(to_json(Region{rb, {}}));
        pk.geometry["regions"] = regs;
        pk.type = OpType::Pocket2D;
        return gen_pocket2d(pk, ctx);
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ────────────────────────────────────────────────────────────── 2D chamfer ──
GenResult gen_chamfer2d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    // Each edge loop with the side its material is on: inside a contour or a region's
    // outer boundary, outside a region's hole.
    std::vector<std::pair<Path2, bool>> loops;
    for (auto& c : op_contours(op)) loops.push_back({c, true});
    for (auto& rg : op_regions(op)) {
        loops.push_back({rg.outer, true});
        for (auto& h : rg.holes) loops.push_back({h, false});
    }
    if (loops.empty()) { res.ok = false; res.error = "chamfer: no edges"; return res; }
    double width = op_num(op, "width", 1.0);              // chamfer width (mm)
    double tip_off = op_num(op, "tip_offset", ctx.tool.effective_radius() * 0.0);
    double z = op.heights.top - width;                    // 45deg chamfer depth ~= width
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    const bool climb = op.direction == CutDirection::Climb;
    for (const auto& [loop, material_inside] : loops) {
        if (loop.size() < 2) continue;
        Path2 path = loop;
        if (tip_off != 0) {
            Region reg{geo::ensure_ccw(loop), {}};
            auto offs = geo::offset_region(reg, (op.comp_side == CompSide::Right ? -tip_off : tip_off));
            if (!offs.empty()) path = offs.front().outer;
        }
        Path2 oriented = geo::orient_for_cut(path, material_inside, climb, op.spindle_dir);
        pb.cut_loop(oriented, z, geo::fit_lead(op.lead_in, oriented, material_inside),
                    geo::fit_lead(op.lead_out, oriented, material_inside),
                    geo::away_is_left(oriented, material_inside), 0, 0, 0, op.heights.top);
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ─────────────────────────────────────────────────────────── helical bore ──
// Each bore takes its diameter from geometry.holes[i].dia (cam_extract kind="holes") or
// the operation's `diameter`. The tool helixes down on a small circle about the centre,
// then steps out in full circles to the finished radius, level by level, so no core is
// left standing; when the bore is under twice the tool diameter the helix is the bore.
GenResult gen_bore2d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    struct Bore { Vec2 c; double dia; };
    std::vector<Bore> bores;
    const double common = op_num(op, "diameter", 0.0);
    if (op.geometry.contains("holes") && op.geometry["holes"].is_array())
        for (const auto& h : op.geometry["holes"]) {
            if (!h.is_object()) continue;
            double dia = common;
            if (h.contains("dia") && h["dia"].is_number()) dia = h["dia"].get<double>();
            else if (h.contains("diameter") && h["diameter"].is_number()) dia = h["diameter"].get<double>();
            bores.push_back({{h.value("x", 0.0), h.value("y", 0.0)}, dia});
        }
    for (const Vec3& p : op_points(op)) bores.push_back({{p.x, p.y}, common});
    if (bores.empty()) { res.ok = false; res.error = "bore: no center points"; return res; }
    for (const Bore& b : bores)
        if (!(b.dia > 0)) {
            res.ok = false;
            res.error = "bore: no bore diameter; pass `diameter` (mm) or geometry.holes with "
                        "`dia` from cam_extract(kind=\"holes\")";
            return res;
        }
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    const double r = ctx.tool.effective_radius();
    const double so = std::min(op.stepover > 0 ? op.stepover : r * 0.8, 1.8 * r);
    const bool ccw = (op.direction == CutDirection::Climb) == (op.spindle_dir >= 0);
    const double tan_a = std::tan(std::max(0.5, op.ramp.angle) * M_PI / 180.0);
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);
    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));
    for (const Bore& b : bores) {
        const double final_r = b.dia * 0.5 - r - op.stock_to_leave;
        if (final_r <= 1e-4) {
            res.ok = false;
            res.error = "bore: tool diameter " + std::to_string(ctx.tool.diameter) +
                        " mm does not fit a " + std::to_string(b.dia) + " mm bore";
            return res;
        }
        // A helix of radius <= r clears its own centre; step out from there.
        double r0 = op.ramp.diameter > 0 ? op.ramp.diameter * 0.5 : 0.5 * r;
        r0 = std::min(final_r, std::min(r0, r));
        const double pitch = std::max(0.05, 2 * M_PI * r0 * tan_a);
        double zprev = op.heights.top;
        for (size_t li = 0; li < levels.size(); ++li) {
            const double z = levels[li];
            const Vec2 start{b.c.x + r0, b.c.y};
            if (li == 0) {
                pb.rapid_xy(start);
                pb.plunge_to(zprev);
            } else {
                pb.feed_to(start, zprev);
            }
            helix_arcs(pb, b.c, r0, zprev, z, pitch, ccw, op.ramp_feed);
            for (double rho = r0; rho < final_r - 1e-6;) {
                rho = std::min(final_r, rho + so);
                pb.feed_to(Vec2{b.c.x + rho, b.c.y}, z);
                pb.arc_to({b.c.x - rho, b.c.y}, b.c, ccw, z);
                pb.arc_to({b.c.x + rho, b.c.y}, b.c, ccw, z);
            }
            pb.feed_to(b.c, z);  // off the wall before the next level or the retract
            zprev = z;
        }
        pb.rapid_to_clearance();
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

}  // namespace cam
}  // namespace chudware
