// core/cam/op_turn.cpp - turning operation generators: face, rough, finish,
// groove, thread, part, drill. All toolpath moves live in the XZ plane:
//   Move.to.x = radius, Move.to.z = axial position, Move.to.y = 0.
// Turning/boring moves program the insert's imaginary tip (nose radius compensated in
// CAM unless comp_in_control); grooving/parting moves program the insert's chuck-side
// (-Z) corner, or its inner corner for face grooves, and the insert width is
// Tool::diameter. See turn/plan.h for the shared geometry.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "cam/op_common.h"
#include "cam/turn/plan.h"
#include "cam/turn/process.h"

namespace chudware {
namespace cam {

namespace {

using turn::Cutter;
using turn::Envelope;
using turn::WU;
using turn::ZR;

constexpr double kPi = 3.14159265358979323846;

std::string fmt(const char* f, double a, double b = 0, double c = 0) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), f, a, b, c);
    return buf;
}

std::vector<ZR> profile_of(const Operation& op, const char* key, std::string* error) {
    if (!op.geometry.contains(key) || op.geometry[key].empty()) return {};
    return turn::read_profile(op.geometry[key], op.tolerance > 0 ? op.tolerance : 0.01, error);
}

double prof_max_r(const std::vector<ZR>& p) {
    double m = 0;
    for (auto& t : p) m = std::max(m, t.r);
    return m;
}

// Stock outer radius: cylindrical stock radius first, box max.x, then fallback.
double stock_od(const OpContext& ctx, double prof_r, double stl) {
    if (ctx.stock.radius > 0) return std::max(ctx.stock.radius, prof_r);
    if (ctx.stock.max.x > 0) return std::max(ctx.stock.max.x, prof_r);
    return prof_r + stl + 2.0;
}

// Axial extent of the stock bar, if the setup says.
bool stock_z_range(const Stock& st, double& lo, double& hi) {
    if ((st.type == StockType::Cylinder || st.type == StockType::CylinderOffset) && st.height > 0) {
        lo = st.base.z;
        hi = st.base.z + st.height;
        return true;
    }
    if (st.max.z > st.min.z) {
        lo = st.min.z;
        hi = st.max.z;
        return true;
    }
    return false;
}

// ── move emitters (turning XZ plane, y always 0) ──────────────────────────────
void t_move(Toolpath& tp, MoveKind kind, double r, double z, double feed) {
    Move m;
    m.kind = kind;
    m.to   = Vec3(r, 0.0, z);
    m.feed = kind == MoveKind::Rapid ? 0.0 : feed;
    tp.moves.push_back(m);
}
void t_rapid(Toolpath& tp, double r, double z) { t_move(tp, MoveKind::Rapid, r, z, 0); }
void t_feed(Toolpath& tp, double r, double z, double feed) { t_move(tp, MoveKind::Cut, r, z, feed); }

void t_dwell(Toolpath& tp, double s) {
    if (s <= 0) return;
    Move m;
    m.kind    = MoveKind::Dwell;
    m.dwell_s = s;
    tp.moves.push_back(m);
}

// Normalized-frame emitters for the turning/boring generators.
struct NormPath {
    Toolpath& tp;
    const Cutter& c;
    void rapid(double w, double u) { ZR q = turn::to_real(c, w, u); t_rapid(tp, q.r, q.z); }
    void feed(double w, double u, double f, MoveKind k = MoveKind::Cut) {
        ZR q = turn::to_real(c, w, u);
        t_move(tp, k, q.r, q.z, f);
    }
    // Corner roll-arcs go out as chords within `tol`: the axisymmetric stock sim, the
    // backplot and the time estimate all measure arcs in the XY plane.
    void arc(const WU& from, const turn::PathNode& n, double f, double tol) {
        const double r = std::hypot(from.w - n.center.w, from.u - n.center.u);
        const double a0 = std::atan2(from.u - n.center.u, from.w - n.center.w);
        double sweep = std::atan2(n.to.u - n.center.u, n.to.w - n.center.w) - a0;
        if (n.ccw) { while (sweep <= 0) sweep += 2 * kPi; }
        else { while (sweep >= 0) sweep -= 2 * kPi; }
        const double step = 2.0 * std::acos(std::max(-1.0, 1.0 - tol / std::max(r, tol)));
        const int k = std::max(1, (int)std::ceil(std::fabs(sweep) / std::max(1e-6, step)));
        for (int i = 1; i < k; ++i) {
            const double a = a0 + sweep * i / k;
            feed(n.center.w + r * std::cos(a), n.center.u + r * std::sin(a), f);
        }
        feed(n.to.w, n.to.u, f);
    }
};

// Refuse a path that enters the declared chuck jaws or tailstock centre.
bool workholding_clear(const Toolpath& tp, const OpContext& ctx, std::string& error) {
    const Workholding& w = ctx.workholding;
    if (!w.declared) return true;
    const double z_min = turn::minimum_safe_z(w);
    const bool tail = w.tailstock || w.kind == WorkholdingKind::BetweenCenters;
    const double margin = w.safety_margin_mm;
    for (const Move& m : tp.moves) {
        if (m.kind == MoveKind::Dwell || m.kind == MoveKind::ToolChange) continue;
        if (m.to.z < z_min - 1e-6) {
            error = fmt("toolpath reaches Z%.3f at X radius %.3f, inside the workholding "
                        "(minimum safe Z is %.3f: chuck face + jaw length + margin)",
                        m.to.z, m.to.x, z_min);
            return false;
        }
        if (tail && m.to.z > w.tailstock_z_mm - margin - 1e-6 &&
            std::fabs(m.to.x) < w.tailstock_radius_mm + margin - 1e-6) {
            error = fmt("toolpath reaches X radius %.3f at Z%.3f, inside the tailstock centre "
                        "zone (centre at Z%.3f)", m.to.x, m.to.z, w.tailstock_z_mm);
            return false;
        }
    }
    return true;
}

// Attach spindle RPM to the first non-dwell move, check workholding, compute stats.
void finalize(GenResult& res, Toolpath& tp, const Operation& op,
              const OpContext& ctx, int rpm) {
    for (auto& m : tp.moves)
        if (m.kind != MoveKind::Dwell && m.kind != MoveKind::ToolChange) {
            m.spindle_rpm = rpm;
            break;
        }
    std::string err;
    if (!workholding_clear(tp, ctx, err)) {
        res.ok = false;
        res.error = std::string(to_string(op.type)) + ": " + err;
        return;
    }
    tp.op_id       = op.id;
    tp.tool_number = ctx.tool.number;
    tp.warnings    = res.warnings;
    tp.update_stats(ctx.machine);
    res.path = std::move(tp);
}

GenResult fail(const std::string& why) {
    GenResult r;
    r.ok = false;
    r.error = why;
    return r;
}

// Profile in the normalized frame, ordered in the feed direction (from high w).
std::vector<WU> norm_profile(const std::vector<ZR>& prof, const Cutter& c) {
    std::vector<WU> poly;
    for (const ZR& p : prof) poly.push_back(turn::to_norm(c, p.z, p.r));
    if (poly.front().w < poly.back().w) std::reverse(poly.begin(), poly.end());
    return poly;
}

// Radial top of the material in the normalized frame (OD: stock radius; ID: -bore radius),
// or NaN when an ID operation has no bore to start from.
double stock_top_u(const OpContext& ctx, const Operation& op, const Cutter& c, double prof_r) {
    if (!c.internal) return stock_od(ctx, prof_r, op.stock_to_leave);
    const double bore = op_num(op, "bore_radius", 0.0);
    return bore > 0 ? -bore : std::nan("");
}

}  // namespace

// ─────────────────────────────────────────────────────────── gen_turn_face ──
// Radial passes from the stock OD across the centre at each Z step from heights.top down
// to heights.bottom; each pass lifts off the face before returning.
GenResult gen_turn_face(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    std::string err;
    auto prof = profile_of(op, "profile", &err);
    if (!err.empty()) return fail("turn_face: " + err);
    double od = stock_od(ctx, prof_max_r(prof), 0);

    double clr   = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    double stepz = op.stepdown       > 0 ? op.stepdown       : 0.5;
    double feed  = op.feed           > 0 ? op.feed           : 100.0;
    double z_top = op.heights.top;
    double z_end = op.heights.bottom;
    if (z_top < z_end) std::swap(z_top, z_end); // ensure top > end
    // Past the centre by the nose radius so the nose leaves no pip; a tube stops in its bore.
    const double bore = op_num(op, "bore_radius", 0.0);
    const double x_end = bore > 0 ? std::max(0.0, bore - clr) : -std::max(0.0, ctx.tool.corner_radius);

    Toolpath tp;
    t_rapid(tp, od + clr, z_top + clr);

    for (double z = z_top; ; z = std::max(z_end, z - stepz)) {
        t_rapid(tp, od + clr, z);
        t_feed(tp,  od,       z, feed);
        t_feed(tp,  x_end,    z, feed); // radial sweep across the centre
        t_rapid(tp, x_end,    z + clr);
        t_rapid(tp, od + clr, z + clr);
        if (z <= z_end + 1e-6) break;
    }

    t_rapid(tp, od + clr, z_end + clr);
    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

// ──────────────────────────────────────────────────────────── gen_turn_rough ──
// Level passes toward the chuck (or away from it with back_turn), OD or ID, over the
// region the insert can actually reach: profile pockets are entered along their wall, the
// insert's dive/climb limits are respected, and a final pass follows the reachable floor
// so the finish op sees uniform stock. Material the insert cannot reach is left and
// reported in the warnings.
GenResult gen_turn_rough(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    std::string err;
    auto prof = profile_of(op, "profile", &err);
    if (prof.empty()) return fail(err.empty() ? "turn_rough: no profile" : "turn_rough: " + err);
    auto stk = profile_of(op, "stock_profile", &err);
    if (!err.empty()) return fail("turn_rough: stock_profile: " + err);

    const Cutter cut = turn::cutter_for(ctx.tool, op);
    const double stl    = std::max(0.0, op.stock_to_leave);
    const double stl_ax = std::max(0.0, op.stock_to_leave_axial);
    const double clr    = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    const double doc    = op.stepdown       > 0 ? op.stepdown       : 0.5;
    const double feed   = op.feed           > 0 ? op.feed           : 100.0;
    const double tol    = std::max(1e-3, op.tolerance);
    const double h      = std::max(0.005, std::min(0.05, op.tolerance));

    std::vector<WU> poly = norm_profile(prof, cut);
    double wmin = poly.front().w, wmax = poly.front().w;
    for (const WU& q : poly) { wmin = std::min(wmin, q.w); wmax = std::max(wmax, q.w); }
    for (size_t i = 0; i + 1 < poly.size(); ++i)
        if (poly[i + 1].w > poly[i].w + 1e-6) {
            res.warnings.push_back(fmt("turn_rough: the profile turns back on itself near Z%.3f "
                                       "(an overhang the insert cannot reach); the material under "
                                       "it is left - use back_turn or a face/OD groove there",
                                       cut.sz() * poly[i].w));
            break;
        }

    // Entry side: the free end of the bar (stock may extend past the profile there).
    double w_free = wmax, zlo = 0, zhi = 0;
    if (stock_z_range(ctx.stock, zlo, zhi)) w_free = std::max(w_free, cut.left_hand ? -zlo : zhi);
    // Chuck side: never past the profile, nor into declared workholding.
    double w_stop = wmin;
    if (ctx.workholding.declared) {
        const double zsafe = turn::minimum_safe_z(ctx.workholding);
        if (!cut.left_hand && zsafe > w_stop) {
            res.warnings.push_back(fmt("turn_rough: the profile reaches Z%.3f but the chuck allows "
                                       "only Z >= %.3f; roughing stops there", wmin, zsafe));
            w_stop = zsafe;
        } else if (cut.left_hand && -zsafe < w_free) {
            w_free = -zsafe;
        }
    }
    if (w_free - w_stop < h) return fail("turn_rough: nothing to cut between the profile and the workholding");

    const Envelope part  = turn::sample_envelope(poly, w_stop, w_free, h);
    const Envelope floor = turn::tip_floor(part, stl, stl_ax, cut.nose_r);
    const Envelope reach = turn::reach_limited(floor, cut.dive_deg, cut.climb_deg);
    const size_t n = reach.size();

    // Top of the material per cell.
    Envelope top = part;
    if (!stk.empty()) {
        top = turn::sample_envelope(norm_profile(stk, cut), w_stop, w_free, h);
        if (top.size() != n) top.v.resize(n, top.v.empty() ? 0.0 : top.v.back());
    } else {
        const double u = stock_top_u(ctx, op, cut, prof_max_r(prof));
        if (std::isnan(u))
            return fail("turn_rough: ID roughing needs the existing bore - give geometry.stock_profile "
                        "[[z, r], ...] or extra.bore_radius");
        std::fill(top.v.begin(), top.v.end(), u);
    }
    double u_top = -1e300, u_min = 1e300;
    for (size_t k = 0; k < n; ++k) {
        u_top = std::max(u_top, top.v[k]);
        u_min = std::min(u_min, reach.v[k]);
    }
    if (!std::isfinite(u_min) || !std::isfinite(u_top)) return fail("turn_rough: profile envelope is empty");
    double u_safe = u_top + clr;
    if (cut.internal) u_safe = std::min(u_safe, 0.0);

    // Report what the insert cannot reach.
    {
        double worst = 0;
        size_t k0 = n, k1 = 0;
        for (size_t k = 0; k < n; ++k) {
            const double left = std::min(reach.v[k], top.v[k]) - floor.v[k];
            if (left > std::max(0.02, tol)) {
                worst = std::max(worst, left);
                k0 = std::min(k0, k);
                k1 = std::max(k1, k);
            }
        }
        if (worst > 0) {
            const double za = cut.sz() * reach.lo(k0), zb = cut.sz() * reach.hi(k1);
            res.warnings.push_back(
                fmt("turn_rough: up to %.3f mm of material is left between Z%.3f", worst,
                    std::min(za, zb)) +
                fmt(" and Z%.3f: the insert dives at most %.1f deg", std::max(za, zb), cut.dive_deg) +
                " - cut it with back_turn, a groove operation or a sharper insert");
        }
    }

    Toolpath tp;
    NormPath np{tp, cut};
    const double c_ret = std::min(clr, doc * 0.5);
    np.rapid(w_free + clr, u_safe);

    bool parked_free = false;  // tool sits just above the last free-end pass, ready to return
    double parked_u = 0, parked_w = 0;
    double prev = u_top;
    for (double u = u_top - doc; u > u_min + 1e-6; prev = u, u -= doc) {
        // intervals where the tip may sit at level u, highest w first
        std::vector<std::pair<size_t, size_t>> spans;
        for (size_t k = n; k-- > 0;) {
            if (!(reach.v[k] < u - 1e-9)) continue;
            size_t hi = k;
            while (k > 0 && reach.v[k - 1] < u - 1e-9) --k;
            spans.push_back({k, hi});
        }
        for (size_t si = 0; si < spans.size(); ++si) {
            size_t ka = spans[si].first, kb = spans[si].second;
            const bool free = kb == n - 1;
            // trim cells with no material above this level
            size_t ta = ka, tb = kb;
            while (ta <= kb && !(top.v[ta] > u + 1e-9)) ++ta;
            while (tb > ta && !(top.v[tb] > u + 1e-9)) --tb;
            if (ta > kb) continue;
            const double a = reach.lo(ta), b = reach.hi(tb);
            const bool resume = parked_free && si == 0 && free;
            if (parked_free && !resume) np.rapid(parked_w, u_safe);
            parked_free = false;
            if (free) {
                if (resume) {
                    np.rapid(w_free + clr, parked_u);
                } else {
                    np.rapid(w_free + clr, u_safe);
                }
                np.rapid(w_free + clr, u);
                if (b < w_free - 1e-9) np.rapid(std::min(w_free + clr, b + c_ret), u);
            } else {
                // enter down the pocket wall from where the floor meets the previous level
                size_t ks = kb + 1;
                while (ks < n && reach.v[ks] < prev - 1e-9) ++ks;
                WU start = ks < n ? WU{reach.mid(ks - 1), prev} : WU{w_free + clr, prev};
                std::vector<WU> wall = turn::staircase(reach, ks - 1, kb + 1, u);
                wall.push_back({b, u});
                wall = turn::simplify_above(wall, tol);
                np.rapid(start.w, u_safe);
                np.rapid(start.w, std::min(u_safe, prev + c_ret));
                np.feed(start.w, prev, feed);
                for (const WU& q : wall) np.feed(q.w, std::max(q.u, u), feed);
            }
            np.feed(b, u, feed);
            np.feed(a, u, feed);
            const double back = std::min(c_ret, b - a);
            np.feed(a + back, u + c_ret, feed);
            parked_free = free && spans.size() == 1;
            parked_u = u + c_ret;
            parked_w = a + back;
            if (!parked_free) np.rapid(a + back, u_safe);
        }
    }
    if (parked_free) np.rapid(parked_w, u_safe);

    // Final pass along the reachable floor (removes the level steps, leaves stock_to_leave).
    std::vector<WU> floor_path = turn::simplify_above(turn::staircase(reach, n - 1, 0, -1e300), tol);
    np.rapid(w_free + clr, u_safe);
    np.rapid(w_free + clr, floor_path.front().u);
    for (const WU& q : floor_path) np.feed(q.w, q.u, feed);
    np.feed(floor_path.back().w, std::min(u_safe, floor_path.back().u + clr), feed);
    np.rapid(floor_path.back().w, u_safe);

    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

// ─────────────────────────────────────────────────────────── gen_turn_finish ──
// One pass along the profile at finish feed. With comp_in_control the path is the
// profile itself and the post switches G41/G42 on; otherwise the nose radius is
// compensated here (nose-centre offset, rolled around corners, shifted to the tip).
GenResult gen_turn_finish(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    std::string err;
    auto prof = profile_of(op, "profile", &err);
    if (prof.empty()) return fail(err.empty() ? "turn_finish: no profile" : "turn_finish: " + err);

    const Cutter cut = turn::cutter_for(ctx.tool, op);
    const double clr  = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    const double feed = op.feed           > 0 ? op.feed           : 100.0;
    const double stl  = std::max(0.0, op.stock_to_leave);
    const double nose = op.comp_in_control ? 0.0 : cut.nose_r;

    std::vector<turn::PathNode> path;
    if (!turn::finish_path(norm_profile(prof, cut), nose + stl, nose, cut, path, err))
        return fail("turn_finish: " + err);

    double u_hi = -1e300;
    for (const auto& n : path) u_hi = std::max(u_hi, n.to.u);
    double u_top = stock_top_u(ctx, op, cut, prof_max_r(prof));
    if (std::isnan(u_top)) u_top = u_hi;
    double u_safe = std::max(u_top, u_hi) + clr;
    if (cut.internal) u_safe = std::min(u_safe, 0.0);

    Toolpath tp;
    NormPath np{tp, cut};
    const WU s = path.front().to;
    np.rapid(s.w + clr, u_safe);
    np.rapid(s.w + clr, std::min(u_safe, s.u + clr));
    np.feed(s.w, s.u, feed, MoveKind::Lead);  // compensation start-up move
    const double tol = std::max(1e-3, op.tolerance);
    for (size_t i = 1; i < path.size(); ++i) {
        if (path[i].arc) np.arc(path[i - 1].to, path[i], feed, tol);
        else np.feed(path[i].to.w, path[i].to.u, feed);
    }
    const WU e = path.back().to;
    np.feed(e.w, std::min(u_safe, e.u + clr), feed, MoveKind::Lead);
    np.rapid(e.w, u_safe);

    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

namespace {

// One rectangular groove in a (lat, dep) frame: the insert spans [ref, ref + width] in lat
// and plunges toward -dep from the top `top`. Walls at lat0/lat1, floor at `bottom`.
struct GrooveFrame {
    // map (lat, dep) to real (r, z)
    int kind = 0;  // 0 = OD radial, 1 = ID radial, 2 = face
    ZR real(double lat, double dep) const {
        if (kind == 0) return {lat, dep};
        if (kind == 1) return {lat, -dep};
        return {dep, lat};
    }
};

bool cut_groove(Toolpath& tp, const GrooveFrame& f, double lat0, double lat1, double top,
                double bottom, double width, const Operation& op, double feed, double plunge,
                std::string& err) {
    auto rapid = [&](double lat, double dep) { ZR q = f.real(lat, dep); t_rapid(tp, q.r, q.z); };
    auto cutto = [&](double lat, double dep, double fr) { ZR q = f.real(lat, dep); t_feed(tp, q.r, q.z, fr); };
    const double clr = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    const double chamfer = std::max(0.0, op.chamfer);
    const bool finish = op.finish_passes > 0 || chamfer > 0;
    const double stl = finish ? std::max(0.0, op.stock_to_leave) : 0.0;
    if (bottom >= top - 1e-9) { err = "groove floor is not below its top"; return false; }
    if (lat1 - lat0 - 2 * stl < width - 1e-9) {
        err = fmt("groove is %.3f mm wide but the insert is %.3f mm", lat1 - lat0 - 2 * stl, width);
        return false;
    }
    const double floor_dep = bottom + stl;
    const double peck = op.infeed > 0 ? op.infeed : 0.5;
    const double step = op.stepover > 0 ? std::min(op.stepover, width * 0.95) : width * 0.8;
    const double first = lat1 - stl - width, last = lat0 + stl;
    for (double p = first;; p = std::max(last, p - step)) {
        rapid(p, top + clr);
        for (double cur = top; cur > floor_dep + 1e-9;) {
            cur = std::max(floor_dep, cur - peck);
            cutto(p, cur, plunge);
            if (cur <= floor_dep + 1e-9) t_dwell(tp, op.dwell);
            rapid(p, top + clr);
        }
        if (p <= last + 1e-9) break;
    }
    if (!finish) return true;
    // finish: down the high wall (with its chamfer), across the floor, up the low wall
    const double c = std::min(chamfer, top - bottom);
    rapid(lat1 - width + c, top + clr);
    cutto(lat1 - width + c, top, feed);
    if (c > 0) cutto(lat1 - width, top - c, feed);
    cutto(lat1 - width, bottom, feed);
    cutto(lat0, bottom, feed);
    cutto(lat0, top - c, feed);
    if (c > 0) cutto(lat0 - c, top, feed);
    rapid(lat0 - c, top + clr);
    return true;
}

}  // namespace

// ─────────────────────────────────────────────────────────── gen_turn_groove ──
// Grooves: geometry["grooves"] = [{z_lo, z_hi, bottom_r, top_r?}] (OD, or ID with id_op)
// and [{face: true, r_in, r_out, z_bottom, z_top?}] (face grooves, plunging toward -Z).
// A groove wider than the insert is roughed with overlapping plunges; finish_passes > 0
// or chamfer > 0 adds a finish pass with the top edges chamfered. Legacy
// geometry["points"] = [[z, target_radius], ...] plunges once at each tool position.
GenResult gen_turn_groove(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    std::string err;
    auto prof = profile_of(op, "profile", &err);
    const double od = stock_od(ctx, prof_max_r(prof), 0);
    const bool groover = ctx.tool.type == ToolType::GroovingTool || ctx.tool.type == ToolType::PartingTool;
    const double width = ctx.tool.diameter > 0 ? ctx.tool.diameter : 3.0;
    const double feed   = op.feed   > 0 ? op.feed   : 50.0;
    const double plunge = op.plunge > 0 ? op.plunge : feed * 0.4;
    double zlo = 0, zhi = 0;
    const bool zknown = stock_z_range(ctx.stock, zlo, zhi);

    Toolpath tp;
    if (op.geometry.contains("grooves")) {
        if (!groover)
            return fail("turn_groove: grooves need a grooving_tool or parting_tool (its diameter is the insert width)");
        for (const auto& g : op.geometry["grooves"]) {
            if (!g.is_object()) return fail("turn_groove: each groove must be an object");
            GrooveFrame f;
            double lat0, lat1, top, bottom;
            if (g.value("face", false)) {
                f.kind = 2;
                lat0 = g.value("r_in", 0.0);
                lat1 = g.value("r_out", 0.0);
                top = g.value("z_top", zknown ? zhi : op.heights.top);
                bottom = g.value("z_bottom", op.heights.bottom);
            } else {
                f.kind = op.id_op ? 1 : 0;
                lat0 = g.value("z_lo", 0.0);
                lat1 = g.value("z_hi", 0.0);
                const double bore = op_num(op, "bore_radius", 0.0);
                const double r_top = g.value("top_r", op.id_op ? bore : od);
                const double r_bot = g.value("bottom_r", -1.0);
                if (op.id_op && !(r_top > 0))
                    return fail("turn_groove: an ID groove needs top_r (the bore radius) or extra.bore_radius");
                if (r_bot < 0) return fail("turn_groove: groove bottom_r is required");
                top = op.id_op ? -r_top : r_top;
                bottom = op.id_op ? -r_bot : r_bot;
            }
            if (lat1 < lat0) std::swap(lat0, lat1);
            if (!cut_groove(tp, f, lat0, lat1, top, bottom, width, op, feed, plunge, err))
                return fail("turn_groove: " + err);
        }
    } else {
        std::vector<std::pair<double, double>> gpts;  // {z_axial, target_radius}
        if (op.geometry.contains("points"))
            for (auto& p : op.geometry["points"])
                gpts.push_back({p[0].get<double>(), p[1].get<double>()});
        if (gpts.empty())
            gpts.push_back({op.heights.top, 0.0});  // default: plunge to center
        const double bore = op_num(op, "bore_radius", 0.0);
        for (auto& [gz, gr] : gpts) {
            GrooveFrame f;
            f.kind = op.id_op ? 1 : 0;
            if (op.id_op && !(bore > 0))
                return fail("turn_groove: an ID groove needs extra.bore_radius");
            const double top = op.id_op ? -bore : od;
            const double bottom = op.id_op ? -gr : gr;
            if (!cut_groove(tp, f, gz, gz + width, top, bottom, width, op, feed, plunge, err))
                return fail("turn_groove: " + err);
        }
    }

    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

// ─────────────────────────────────────────────────────────── gen_turn_thread ──
// Long-hand threading passes (the toolpath for simulation and for G32/G33 posting; the
// post emits the dialect's canned cycle from the same plan). Constant-area or
// constant-depth infeed, radial or flank infeed, internal/external, tapered, multi-start.
GenResult gen_turn_thread(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    if (op.surface_speed_mode == "css")
        return fail("turn_thread: threading needs a fixed spindle speed (surface_speed_mode rpm); "
                    "CSS would change the lead");
    turn::ThreadPlan plan = turn::plan_thread(op, ctx.stock);
    if (!plan.ok) return fail(plan.error);
    if (!(op.rpm > 0)) return fail("turn_thread: spindle rpm is required for a synchronised feed");
    const double tf = plan.lead * op.rpm;  // mm/min of the synchronised Z motion
    const double away = plan.left_hand ? -1.0 : 1.0;
    const double toward = -away;

    Toolpath tp;
    t_rapid(tp, plan.drive_at(plan.approach_z), plan.approach_z);
    for (int s = 0; s < plan.starts; ++s) {
        const double zs0 = plan.approach_z + away * s * plan.pitch;
        for (const auto& pass : plan.passes) {
            const double zs = zs0 + toward * pass.z_shift;
            t_rapid(tp, plan.drive_at(zs), zs);
            t_rapid(tp, plan.cut_r(zs, pass.depth), zs);
            t_feed(tp, plan.cut_r(plan.z_end, pass.depth), plan.z_end, tf);  // synchronised
            t_rapid(tp, plan.drive_at(plan.z_end), plan.z_end);
        }
    }
    t_rapid(tp, plan.drive_at(plan.approach_z), plan.approach_z);
    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

// ──────────────────────────────────────────────────────────── gen_turn_part ──
// Parting/cutoff: radial plunge from OD to part_off radius with peck retracts, the feed
// reduced inside slow_radius, and an optional chamfer on the part's back edge.
// geometry["points"][0] = [z, final_radius] is the insert's chuck-side corner, so the
// part's back face is at z + insert width.
GenResult gen_turn_part(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    double part_z    = op_num(op, "part_x", op.heights.top);
    double part_off_r = 0.0;
    if (op.geometry.contains("points") && !op.geometry["points"].empty()) {
        auto& pt  = op.geometry["points"][0];
        part_z    = pt[0].get<double>();
        part_off_r = pt.size() > 1 ? pt[1].get<double>() : 0.0;
    }

    std::string err;
    auto prof = profile_of(op, "profile", &err);
    const double od = stock_od(ctx, prof_max_r(prof), 0);
    const double width = ctx.tool.diameter > 0 ? ctx.tool.diameter : 3.0;

    double clr    = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    double peck   = op.peck           > 0 ? op.peck           : od * 0.3;
    double feed   = op.feed           > 0 ? op.feed           : 30.0;
    double plunge = op.plunge         > 0 ? op.plunge         : feed * 0.5;
    double dwell  = op.dwell;
    const double slow_r = op.slow_radius > 0 ? op.slow_radius : std::max(1.0, width);
    const double slow = std::max(0.05, std::min(1.0, op.slow_feed_scale > 0 ? op.slow_feed_scale : 0.5));
    const double c = std::max(0.0, std::min(op.chamfer, od - part_off_r));

    Toolpath tp;
    t_rapid(tp, od + clr, part_z);
    double cur = od;
    if (c > 0) {
        // relieve the groove to the chamfer depth, then roll the back edge with the
        // insert's +Z corner
        t_feed(tp, od - c, part_z, plunge);
        t_rapid(tp, od + clr, part_z);
        t_rapid(tp, od + clr, part_z + c);
        t_feed(tp, od, part_z + c, plunge);
        t_feed(tp, od - c, part_z, plunge);
        cur = od - c;
    }
    while (cur > part_off_r + 1e-6) {
        const double next = std::max(part_off_r, cur - peck);
        if (cur > slow_r && next < slow_r) t_feed(tp, slow_r, part_z, plunge);
        t_feed(tp, next, part_z, next < slow_r - 1e-9 ? plunge * slow : plunge);
        cur = next;
        if (cur <= part_off_r + 1e-6) {
            t_dwell(tp, dwell);
        } else {
            t_rapid(tp, od + clr, part_z); // chip-break retract
            t_rapid(tp, std::min(od, cur + 0.5), part_z);
        }
    }

    t_rapid(tp, od + clr, part_z);
    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

// ──────────────────────────────────────────────────────────── gen_turn_drill ──
// Drilling and tapping on the spindle axis (r = 0) along -Z. cycle: drill|peck (full
// retract pecks), chipbreak (short break_chip retracts), tap (synchronised in and out at
// pitch * rpm; the post reverses the spindle at depth).
GenResult gen_turn_drill(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    double z_top   = op.heights.top;
    double z_final = op.heights.bottom - op.tip_through;
    if (z_top < z_final) std::swap(z_top, z_final); // drilling goes in -Z direction

    double clr    = op.turn_clearance > 0 ? op.turn_clearance : 1.0;
    double peck   = op.peck > 0 ? op.peck
                  : (ctx.tool.diameter > 0 ? ctx.tool.diameter : 3.0);
    double plunge = op.plunge > 0 ? op.plunge : (op.feed > 0 ? op.feed * 0.5 : 60.0);
    double dwell  = op.dwell;
    double ret_z  = z_top + clr;

    Toolpath tp;
    t_rapid(tp, 0.0, ret_z);

    if (op.cycle == "tap" || op.cycle == "rigidtap") {
        const double pitch = ctx.tool.thread_pitch > 0 ? ctx.tool.thread_pitch : op.thread_pitch;
        if (!(pitch > 0)) return fail("turn_drill: tapping needs the tap's thread_pitch");
        if (!(op.rpm > 0)) return fail("turn_drill: tapping needs a fixed spindle rpm");
        if (op.surface_speed_mode == "css") return fail("turn_drill: tapping needs surface_speed_mode rpm");
        const double tf = pitch * op.rpm;
        t_feed(tp, 0.0, z_final, tf);
        t_dwell(tp, dwell);
        t_feed(tp, 0.0, ret_z, tf);  // spindle reversed by the post
        finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
        return res;
    }
    const bool chipbreak = op.cycle == "chipbreak";
    const double back = op.break_chip > 0 ? op.break_chip : 0.5;

    double z = z_top;
    while (z > z_final + 1e-6) {
        double next_z = std::max(z_final, z - peck);
        t_feed(tp, 0.0, next_z, plunge);
        if (next_z <= z_final + 1e-6) {
            t_dwell(tp, dwell);
        } else if (chipbreak) {
            t_rapid(tp, 0.0, next_z + back);  // break the chip, stay in the hole
        } else {
            t_rapid(tp, 0.0, ret_z);           // full retract (clears chips)
            t_rapid(tp, 0.0, next_z + 0.5);    // re-approach to near last depth
        }
        z = next_z;
    }

    t_rapid(tp, 0.0, ret_z);
    finalize(res, tp, op, ctx, (int)std::lround(op.rpm));
    return res;
}

}  // namespace cam
}  // namespace chudware
