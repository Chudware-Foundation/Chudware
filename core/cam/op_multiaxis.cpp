// core/cam/op_multiaxis.cpp — 4- and 5-axis toolpaths.
//
//   generate_indexed    3+2: any operation whose WCS tilts the tool axis is generated
//                       in that work plane and mapped back with a fixed tool axis
//   gen_drill_axes      5-axis drilling: each hole along its own axis
//   gen_rotary_wrap     2D paths wrapped onto a cylinder about the part X axis
//   gen_rotary4         4-axis rotary roughing/finishing of a mesh about the part X axis
//   gen_swarf           flank milling along ruled rails
//   gen_multiaxis_finish ball-mill surface finishing with a tilted tool axis
//
// Moves carry the tool tip and the tool axis in part coordinates; the post turns them
// into rotary angles through cam/kinematics. OCCT-free.
#include <algorithm>
#include <cmath>
#include <limits>

#include "cam/kinematics.h"
#include "cam/op_common.h"

namespace chudware {
namespace cam {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 add(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double len(const Vec3& a) { return std::sqrt(dot(a, a)); }

GenResult fail(const std::string& why) {
    GenResult r;
    r.ok = false;
    r.error = why;
    return r;
}

bool rotary_machine(const OpContext& ctx) { return has_rotary(effective_kinematics(ctx.machine)); }

// ── move assembly with an explicit tool axis ──────────────────────────────────
struct AxisPath {
    std::vector<Move> moves;
    int rpm = 0;
    void push(MoveKind k, const Vec3& p, const Vec3& a, double feed) {
        Move m;
        m.kind = k;
        m.to = p;
        m.axis = normalized(a);
        m.feed = (k == MoveKind::Rapid) ? 0 : feed;
        if (moves.empty() && rpm > 0) m.spindle_rpm = rpm;
        moves.push_back(m);
    }
    GenResult finish(const Operation& op, const OpContext& ctx) {
        GenResult r;
        if (moves.empty()) return fail("operation " + op.id + ": no toolpath moves generated");
        r.path.op_id = op.id;
        r.path.tool_number = ctx.tool.number;
        r.path.moves = std::move(moves);
        r.path.update_stats(ctx.machine);
        return r;
    }
};

// ── triangle-mesh queries (uniform XY bins) ───────────────────────────────────
Vec3 closest_on_triangle(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c) {
    // Ericson, Real-Time Collision Detection 5.1.5
    const Vec3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    const double d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return a;
    const Vec3 bp = sub(p, b);
    const double d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) return b;
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return add(a, scale(ab, d1 / (d1 - d3)));
    const Vec3 cp = sub(p, c);
    const double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return c;
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return add(a, scale(ac, d2 / (d2 - d6)));
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0)
        return add(b, scale(sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6))));
    const double den = 1.0 / (va + vb + vc);
    return add(a, add(scale(ab, vb * den), scale(ac, vc * den)));
}

class MeshIndex {
public:
    MeshIndex(const TriMesh& m, double cell) : m_(m) {
        lo_ = {kInf, kInf};
        Vec2 hi{-kInf, -kInf};
        for (const Vec3& v : m.verts) {
            lo_.x = std::min(lo_.x, v.x); lo_.y = std::min(lo_.y, v.y);
            hi.x = std::max(hi.x, v.x); hi.y = std::max(hi.y, v.y);
        }
        if (m.verts.empty()) return;
        cell_ = std::max(cell, 1e-3);
        nx_ = std::max(1, (int)std::ceil((hi.x - lo_.x) / cell_) + 1);
        ny_ = std::max(1, (int)std::ceil((hi.y - lo_.y) / cell_) + 1);
        while ((double)nx_ * ny_ > 4e6) { cell_ *= 2; nx_ = nx_ / 2 + 1; ny_ = ny_ / 2 + 1; }
        bins_.assign((size_t)nx_ * ny_, {});
        for (int t = 0; t < (int)m.tris.size(); ++t) {
            const auto& tr = m.tris[t];
            double x0 = kInf, y0 = kInf, x1 = -kInf, y1 = -kInf;
            for (int k = 0; k < 3; ++k) {
                const Vec3& v = m.verts[tr[k]];
                x0 = std::min(x0, v.x); y0 = std::min(y0, v.y);
                x1 = std::max(x1, v.x); y1 = std::max(y1, v.y);
            }
            for (int j = cy(y0); j <= cy(y1); ++j)
                for (int i = cx(x0); i <= cx(x1); ++i) bins_[(size_t)j * nx_ + i].push_back(t);
        }
    }
    bool empty() const { return bins_.empty(); }

    // Highest triangle over (x,y) and its upward unit normal.
    bool top(double x, double y, double& z, Vec3& n) const {
        if (bins_.empty()) return false;
        const double fx = (x - lo_.x) / cell_, fy = (y - lo_.y) / cell_;
        if (fx < -1e-9 || fy < -1e-9 || fx > nx_ - 1 + 1e-9 || fy > ny_ - 1 + 1e-9) return false;
        bool hit = false;
        for (int t : bins_[(size_t)cy(y) * nx_ + cx(x)]) {
            const auto& tr = m_.tris[t];
            const Vec3 &a = m_.verts[tr[0]], &b = m_.verts[tr[1]], &c = m_.verts[tr[2]];
            const double d = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
            if (std::fabs(d) < 1e-14) continue;
            const double l1 = ((b.y - c.y) * (x - c.x) + (c.x - b.x) * (y - c.y)) / d;
            const double l2 = ((c.y - a.y) * (x - c.x) + (a.x - c.x) * (y - c.y)) / d;
            const double l3 = 1 - l1 - l2;
            if (l1 < -1e-9 || l2 < -1e-9 || l3 < -1e-9) continue;
            const double zz = l1 * a.z + l2 * b.z + l3 * c.z;
            if (!hit || zz > z) {
                z = zz;
                n = normalized(cross(sub(b, a), sub(c, a)));
                if (n.z < 0) n = scale(n, -1);
                hit = true;
            }
        }
        return hit;
    }

    // Distance from p to the nearest triangle within `reach` (kInf when none).
    double distance(const Vec3& p, double reach) const {
        if (bins_.empty()) return kInf;
        double best = kInf;
        for (int j = cy(p.y - reach); j <= cy(p.y + reach); ++j)
            for (int i = cx(p.x - reach); i <= cx(p.x + reach); ++i)
                for (int t : bins_[(size_t)j * nx_ + i]) {
                    const auto& tr = m_.tris[t];
                    const Vec3 q = closest_on_triangle(p, m_.verts[tr[0]], m_.verts[tr[1]],
                                                       m_.verts[tr[2]]);
                    best = std::min(best, len(sub(q, p)));
                }
        return best;
    }

private:
    int cx(double x) const { return std::max(0, std::min(nx_ - 1, (int)std::floor((x - lo_.x) / cell_))); }
    int cy(double y) const { return std::max(0, std::min(ny_ - 1, (int)std::floor((y - lo_.y) / cell_))); }
    const TriMesh& m_;
    Vec2 lo_;
    double cell_ = 1;
    int nx_ = 0, ny_ = 0;
    std::vector<std::vector<int>> bins_;
};

// Tip of a tool dropped vertically onto the mesh at (x,y): flat, ball or bull
// nose, sampled over the tool disc at `step` (kInf-free: -kInf when the disc misses).
double drop_tip(const MeshIndex& mi, double x, double y, double r, double cr, double step) {
    double best = -kInf;
    const int n = std::max(2, (int)std::ceil(r / std::max(step, 1e-3)));
    for (int j = -n; j <= n; ++j)
        for (int i = -n; i <= n; ++i) {
            const double dx = r * i / n, dy = r * j / n;
            const double rho = std::hypot(dx, dy);
            if (rho > r + 1e-9) continue;
            double z;
            Vec3 nn;
            if (!mi.top(x + dx, y + dy, z, nn)) continue;
            // how far above the tip the tool profile sits at this radius
            double lift = 0;
            const double flat = r - cr;
            if (rho > flat && cr > 0) {
                const double u = std::min(cr, rho - flat);
                lift = cr - std::sqrt(std::max(0.0, cr * cr - u * u));
            }
            best = std::max(best, z - lift);
        }
    return best;
}

TriMesh transformed(const TriMesh& m, const Frame& f) {
    TriMesh out = m;
    for (Vec3& v : out.verts) v = f.to_local(v);
    return out;
}

// Stock bounds in part coordinates (false when the stock is not resolved).
bool stock_bounds(const Stock& s, Vec3& lo, Vec3& hi) {
    if (s.type == StockType::Cylinder || s.type == StockType::CylinderOffset) {
        if (s.radius <= 0 || s.height <= 0) return false;
        lo = {s.base.x - s.radius, s.base.y - s.radius, s.base.z};
        hi = {s.base.x + s.radius, s.base.y + s.radius, s.base.z + s.height};
        return true;
    }
    if (s.type == StockType::FromSolid && !s.solid.verts.empty()) {
        lo = {kInf, kInf, kInf};
        hi = {-kInf, -kInf, -kInf};
        for (const Vec3& v : s.solid.verts) {
            lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
            hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
        }
        return true;
    }
    if (s.max.x <= s.min.x || s.max.y <= s.min.y || s.max.z <= s.min.z) return false;
    lo = s.min;
    hi = s.max;
    return true;
}

GenResult dispatch_local(const Operation& op, const OpContext& ctx);

}  // namespace

// ─────────────────────────────────────────────────────────── 3+2 indexing ──
// The op's 2D geometry (regions, contours) and its heights are read in the tilted
// work plane; meshes, points and axes are part coordinates and are mapped into it.
GenResult generate_indexed(const Operation& op, const OpContext& ctx) {
    if (!rotary_machine(ctx))
        return fail("operation " + op.id + ": the work coordinate system tilts the tool axis; "
                    "this needs a 4- or 5-axis machine (set the machine kind and kinematics)");
    const Frame f = frame_from_wcs(*op.wcs);
    Operation local = op;
    local.wcs.reset();
    if (op.geometry.contains("mesh"))
        local.geometry["mesh"] = to_json(transformed(op_mesh(op), f));
    if (op.geometry.contains("points")) {
        json pts = json::array();
        for (const Vec3& p : op_points(op)) pts.push_back(to_json(f.to_local(p)));
        local.geometry["points"] = pts;
    }
    if (op.geometry.contains("axes")) {
        json axes = json::array();
        for (const Vec3& a : op_axes(op)) axes.push_back(to_json(f.dir_to_local(a)));
        local.geometry["axes"] = axes;
    }
    OpContext lctx = ctx;
    lctx.wcs = WCS{};
    Vec3 lo, hi;
    if (stock_bounds(ctx.stock, lo, hi)) {
        Vec3 llo{kInf, kInf, kInf}, lhi{-kInf, -kInf, -kInf};
        for (int c = 0; c < 8; ++c) {
            const Vec3 p = f.to_local({c & 1 ? hi.x : lo.x, c & 2 ? hi.y : lo.y, c & 4 ? hi.z : lo.z});
            llo = {std::min(llo.x, p.x), std::min(llo.y, p.y), std::min(llo.z, p.z)};
            lhi = {std::max(lhi.x, p.x), std::max(lhi.y, p.y), std::max(lhi.z, p.z)};
        }
        lctx.stock.type = StockType::Box;
        lctx.stock.min = llo;
        lctx.stock.max = lhi;
        lctx.stock.solid = transformed(ctx.stock.solid, f);
    }
    GenResult r = dispatch_local(local, lctx);
    if (!r.ok) return r;
    for (Move& m : r.path.moves) {
        m.to = f.to_world(m.to);
        if (m.kind == MoveKind::Arc) m.center = f.to_world(m.center);
        m.axis = f.z;
    }
    r.path.update_stats(ctx.machine);
    return r;
}

// ──────────────────────────────────────────────────────── 5-axis drilling ──
// Each hole is drilled along its own axis (geometry.axes, one per point, pointing
// out of the material). Heights are measured along the hole axis from the hole
// entry point: top -> the point, bottom -> top - depth, retract/clearance above it.
GenResult gen_drill_axes(const Operation& op, const OpContext& ctx) {
    const std::vector<Vec3> pts = op_points(op), axes = op_axes(op);
    if (axes.size() != pts.size())
        return fail("drill: geometry.axes needs one axis per hole point");
    if (!rotary_machine(ctx))
        return fail("operation " + op.id + ": holes along tilted axes need a 4- or 5-axis machine");
    const double depth = op.heights.top - op.heights.bottom;
    if (depth <= 0) return fail("drill: bottom must be below top");
    GenResult all;
    all.path.op_id = op.id;
    all.path.tool_number = ctx.tool.number;
    const double safe = std::max(op.heights.clearance - op.heights.top, 1.0);
    for (size_t h = 0; h < pts.size(); ++h) {
        const Frame f = make_frame(pts[h], axes[h], {1, 0, 0});
        Operation one = op;
        one.geometry = json::object();
        one.geometry["points"] = json::array({to_json(Vec3{0, 0, 0})});
        one.heights.top = 0;
        one.heights.bottom = -depth;
        one.heights.retract = op.heights.retract - op.heights.top;
        one.heights.clearance = safe;
        OpContext lctx = ctx;
        lctx.wcs = WCS{};
        GenResult r = gen_drill(one, lctx);
        if (!r.ok) return r;
        all.warnings.insert(all.warnings.end(), r.warnings.begin(), r.warnings.end());
        for (Move m : r.path.moves) {
            m.to = f.to_world(m.to);
            m.axis = f.z;
            if (!all.path.moves.empty()) m.spindle_rpm = 0;
            all.path.moves.push_back(m);
        }
    }
    all.path.update_stats(ctx.machine);
    return all;
}

// ─────────────────────────────────────────────────────────── rotary wrap ──
// geometry.contours are drawn on the unrolled cylinder: x along the part X axis,
// y the arc length at `extra.wrap_radius` (default: the stock top). Heights are
// radial, relative to that surface (top = 0 is the surface).
GenResult gen_rotary_wrap(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    if (!rotary_machine(ctx))
        return fail("rotary_wrap: needs a machine with a rotary axis (mill4/mill5)");
    double R = op_num(op, "wrap_radius", ctx.stock.max.z > 0 ? ctx.stock.max.z : 0);
    if (R <= 0) return fail("rotary_wrap: extra.wrap_radius (the cylinder radius) is required");
    const std::vector<Path2> contours = op_contours(op);
    if (contours.empty()) return fail("rotary_wrap: no contours to wrap");
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial))
        return fail("rotary_wrap: bottom must be below top");
    const std::vector<double> levels = depth_levels(op.heights.top, op.heights.bottom,
                                                    op.multi_depth ? op.stepdown : 0,
                                                    op.stock_to_leave_axial);
    const double rc = R + (op.heights.clearance - op.heights.top);
    const double rr = R + (op.heights.retract - op.heights.top);
    const double tol = std::max(op.tolerance, 1e-3);
    auto at = [&](double x, double y, double r, Vec3& a) {
        const double th = y / R;
        a = {0, std::sin(th), std::cos(th)};
        return Vec3{x, r * std::sin(th), r * std::cos(th)};
    };
    AxisPath ap;
    ap.rpm = (int)std::lround(op.rpm);
    for (Path2 c : contours) {
        if (c.size() < 2) continue;
        if (c.size() >= 3 && std::fabs(geo::signed_area(c)) > 1e-9) c.push_back(c.front());
        // densify so each chord stays within tolerance on the smallest radius cut
        Path2 dense{c.front()};
        const double rmin = std::max(R + levels.back() - op.heights.top, 1e-3);
        const double max_dth = 2 * std::acos(std::max(0.0, 1 - tol / rmin));
        for (size_t i = 1; i < c.size(); ++i) {
            const double dth = std::fabs(c[i].y - c[i - 1].y) / R;
            const int n = std::max(1, (int)std::ceil(dth / std::max(max_dth, 1e-4)));
            for (int k = 1; k <= n; ++k)
                dense.push_back({c[i - 1].x + (c[i].x - c[i - 1].x) * k / n,
                                 c[i - 1].y + (c[i].y - c[i - 1].y) * k / n});
        }
        for (double z : levels) {
            const double r = R + (z - op.heights.top);
            Vec3 a;
            ap.push(MoveKind::Rapid, at(dense.front().x, dense.front().y, rc, a), a, 0);
            ap.push(MoveKind::Rapid, at(dense.front().x, dense.front().y, rr, a), a, 0);
            ap.push(MoveKind::Plunge, at(dense.front().x, dense.front().y, r, a), a, op.plunge);
            for (size_t i = 1; i < dense.size(); ++i) {
                const Vec3 p = at(dense[i].x, dense[i].y, r, a);
                ap.push(MoveKind::Cut, p, a, op.feed);
            }
            ap.push(MoveKind::Retract, at(dense.back().x, dense.back().y, rc, a), a, 0);
        }
    }
    return ap.finish(op, ctx);
}

// ─────────────────────────────────────────────────────────── rotary 4-axis ──
// The mesh is machined around the part X axis: for each angle the tool points
// radially at the axis and is dropped onto the mesh (rotated so that direction is
// +Z). extra.strategy: "finish" (default) or "rough" (radial levels from the stock
// radius, extra.stock_radius or the stock box). extra.pattern: "lines" (zig-zag
// along X at each angle) or "spiral" (continuous helix, stepover per turn).
GenResult gen_rotary4(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    if (!rotary_machine(ctx)) return fail("rotary4: needs a machine with a rotary axis (mill4/mill5)");
    const TriMesh mesh = op_mesh(op);
    if (mesh.tris.empty()) return fail("rotary4: geometry.mesh is required");
    const double r = std::max(ctx.tool.effective_radius(), 1e-3);
    const double cr = ctx.tool.type == ToolType::EndmillBall ? r
                      : ctx.tool.type == ToolType::EndmillBull ? std::min(ctx.tool.corner_radius, r) : 0;
    double xmin = kInf, xmax = -kInf, rmax = 0;
    for (const Vec3& v : mesh.verts) {
        xmin = std::min(xmin, v.x);
        xmax = std::max(xmax, v.x);
        rmax = std::max(rmax, std::hypot(v.y, v.z));
    }
    xmin = op_num(op, "x_min", xmin);
    xmax = op_num(op, "x_max", xmax);
    if (xmax <= xmin) return fail("rotary4: empty X range");
    const std::string strategy = op.extra.value("strategy", std::string("finish"));
    const std::string pattern = op.extra.value("pattern", std::string("lines"));
    const double stepover = op.stepover > 0 ? op.stepover : r * 0.5;
    const double stl = op.stock_to_leave;
    double stock_r = op_num(op, "stock_radius", 0);
    if (stock_r <= 0) {
        Vec3 lo, hi;
        if (stock_bounds(ctx.stock, lo, hi))
            stock_r = std::max({std::fabs(lo.y), std::fabs(hi.y), std::fabs(lo.z), std::fabs(hi.z)});
        else stock_r = rmax + 1;
    }
    const double clear_r = std::max(stock_r, rmax) + std::max(op.heights.clearance - op.heights.top, 2.0);
    const double dx = std::max(std::min({stepover, r * 0.5, 1.0}), 0.05);
    const double sample = std::max(r / 6, 0.05);

    const int nang = std::max(8, (int)std::ceil(2 * M_PI * std::max(rmax, stock_r) / stepover));
    const double dth = 2 * M_PI / nang;
    std::vector<double> xs;
    for (double x = xmin; x < xmax + 1e-9; x += dx) xs.push_back(std::min(x, xmax));
    if (xs.back() < xmax - 1e-9) xs.push_back(xmax);

    // radial tip position for every (angle, x) sample
    long misses = 0;
    std::vector<std::vector<double>> rho(nang, std::vector<double>(xs.size(), 0));
    for (int k = 0; k < nang; ++k) {
        const double th = k * dth;
        // rotate the part by +th about X so direction (0, sin th, cos th) is +Z
        TriMesh rm = mesh;
        const double c = std::cos(th), s = std::sin(th);
        for (Vec3& v : rm.verts) v = {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
        MeshIndex mi(rm, std::max(2 * r, 1.0));
        for (size_t i = 0; i < xs.size(); ++i) {
            const double z = drop_tip(mi, xs[i], 0, r, cr, sample);
            // no part under the tool: stay out at the clearance radius
            if (z == -kInf) { rho[k][i] = clear_r; ++misses; }
            else rho[k][i] = std::max(z + stl, 0.0);
        }
    }
    std::vector<double> levels;
    if (strategy == "rough") {
        const double sd = op.stepdown > 0 ? op.stepdown : r;
        for (double l = stock_r - sd; l > -1e-9; l -= sd) levels.push_back(l);
        levels.push_back(0);  // the final level rides the part (+ stock to leave)
    } else {
        levels.push_back(0);
    }
    auto pose = [&](double x, double th, double rad, Vec3& a) {
        a = {0, std::sin(th), std::cos(th)};
        return Vec3{x, rad * std::sin(th), rad * std::cos(th)};
    };
    AxisPath ap;
    ap.rpm = (int)std::lround(op.rpm);
    Vec3 a;
    for (double level : levels) {
        auto rad = [&](int k, size_t i) { return std::max(level, rho[k][i]); };
        if (pattern == "spiral") {
            // one sample per angle step; X advances one stepover per turn
            const double pitch = stepover;
            const long n = (long)std::ceil((xmax - xmin) / pitch * nang);
            ap.push(MoveKind::Rapid, pose(xmin, 0, clear_r, a), a, 0);
            ap.push(MoveKind::Plunge, pose(xmin, 0, rad(0, 0), a), a, op.plunge);
            for (long q = 1; q <= n; ++q) {
                const double x = std::min(xmax, xmin + pitch * q / nang);
                const int k = (int)(q % nang);
                const size_t i = std::min(xs.size() - 1, (size_t)std::lround((x - xmin) / dx));
                // the helix crosses the samples either side: stay above both
                const size_t i2 = std::min(xs.size() - 1, i + 1);
                const double rr = std::max({rad(k, i), rad(k, i2), rad((k + nang - 1) % nang, i)});
                ap.push(MoveKind::Cut, pose(x, q * dth, rr, a), a, op.feed);
            }
            ap.push(MoveKind::Retract, pose(xmax, n * dth, clear_r, a), a, 0);
            continue;
        }
        bool fwd = true;
        for (int k = 0; k < nang; ++k) {
            const double th = k * dth;
            const size_t n = xs.size();
            auto idx = [&](size_t j) { return fwd ? j : n - 1 - j; };
            if (k == 0) {
                ap.push(MoveKind::Rapid, pose(xs[idx(0)], th, clear_r, a), a, 0);
                ap.push(MoveKind::Plunge, pose(xs[idx(0)], th, rad(k, idx(0)), a), a, op.plunge);
            } else {
                // step to the next angle above both lines, then down
                const double up = std::max(rad(k - 1, idx(0)), rad(k, idx(0)));
                ap.push(MoveKind::Cut, pose(xs[idx(0)], (k - 1) * dth, up, a), a, op.feed);
                ap.push(MoveKind::Cut, pose(xs[idx(0)], th, up, a), a, op.feed);
                ap.push(MoveKind::Cut, pose(xs[idx(0)], th, rad(k, idx(0)), a), a, op.feed);
            }
            for (size_t j = 1; j < n; ++j)
                ap.push(MoveKind::Cut, pose(xs[idx(j)], th, rad(k, idx(j)), a), a, op.feed);
            fwd = !fwd;
        }
        const Move last = ap.moves.back();
        ap.push(MoveKind::Retract, {last.to.x, last.axis.y * clear_r, last.axis.z * clear_r},
                last.axis, 0);
    }
    GenResult out = ap.finish(op, ctx);
    if (misses > 0)
        out.warnings.push_back("rotary4: " + std::to_string(misses) +
                               " sample(s) see no part under the tool and stay at clearance");
    return out;
}

// ─────────────────────────────────────────────────────────────── swarf ──
// geometry.rails: [{"bottom": [[x,y,z]...], "top": [[x,y,z]...]}], matching point
// counts; each bottom->top pair is a ruling of the wall. The tool flank lies on the
// ruling, offset to comp_side (left/right of travel along the bottom rail) by the
// tool radius plus stock_to_leave; the tip runs on the bottom rail (extra.axial_offset
// moves it along the ruling). stepdown > 0 splits a tall wall into passes from the top.
GenResult gen_swarf(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    if (!is_five_axis(effective_kinematics(ctx.machine)))
        return fail("swarf: needs a 5-axis machine (mill5 with kinematics)");
    if (!op.geometry.contains("rails") || !op.geometry["rails"].is_array() || op.geometry["rails"].empty())
        return fail("swarf: geometry.rails is required");
    if (op.comp_side == CompSide::On)
        return fail("swarf: set comp_side to left or right (the side of the wall the tool runs on)");
    const double r = ctx.tool.effective_radius() + op.stock_to_leave;
    const double side = op.comp_side == CompSide::Left ? 1.0 : -1.0;
    const double axial = op_num(op, "axial_offset", 0);
    const double lead = std::max(op.lead_in.length, 1.0) + ctx.tool.effective_radius();
    GenResult res;
    AxisPath ap;
    ap.rpm = (int)std::lround(op.rpm);
    for (const json& rail : op.geometry["rails"]) {
        std::vector<Vec3> bot, top;
        if (rail.contains("bottom")) for (const json& p : rail["bottom"]) bot.push_back(vec3_from_json(p));
        if (rail.contains("top")) for (const json& p : rail["top"]) top.push_back(vec3_from_json(p));
        if (bot.size() < 2 || bot.size() != top.size())
            return fail("swarf: each rail needs matching bottom/top point lists (2+ points)");
        const size_t n = bot.size();
        double hmax = 0;
        std::vector<Vec3> ax(n), off(n);
        std::vector<double> h(n);
        for (size_t i = 0; i < n; ++i) {
            const Vec3 ruling = sub(top[i], bot[i]);
            h[i] = len(ruling);
            if (h[i] < 1e-6) return fail("swarf: a ruling has zero length");
            ax[i] = scale(ruling, 1 / h[i]);
            hmax = std::max(hmax, h[i]);
            const Vec3 t = normalized(sub(bot[std::min(i + 1, n - 1)], bot[i > 0 ? i - 1 : 0]));
            Vec3 left = cross(ax[i], t);
            if (len(left) < 1e-9) return fail("swarf: rail tangent is parallel to its ruling");
            off[i] = scale(normalized(left), side * r);
        }
        // flank milling takes the whole wall in one pass unless a stepdown is set
        // explicitly (the cutting-data stepdown is for pocketing, not flanks)
        const double sd = opIn.multi_depth ? opIn.stepdown : 0;
        if (hmax > ctx.tool.flute_length + 1e-6 && sd <= 0)
            res.warnings.push_back("swarf: wall (" + std::to_string(hmax) +
                                   " mm) is taller than the flute length; set a stepdown");
        int passes = 1;
        if (sd > 0) passes = std::max(1, (int)std::ceil(hmax / sd));
        for (int p = 1; p <= passes; ++p) {
            const double frac = 1.0 - (double)p / passes;  // 0 on the last (full-depth) pass
            auto tip = [&](size_t i) {
                return add(add(bot[i], off[i]), scale(ax[i], frac * h[i] + axial));
            };
            const Vec3 away0 = scale(normalized(off[0]), lead);
            const Vec3 start = add(tip(0), away0);
            ap.push(MoveKind::Rapid, {start.x, start.y, std::max(op.heights.clearance, start.z + lead)},
                    ax[0], 0);
            ap.push(MoveKind::Plunge, start, ax[0], op.plunge);
            ap.push(MoveKind::Lead, tip(0), ax[0], op.lead_feed > 0 ? op.lead_feed : op.feed);
            for (size_t i = 1; i < n; ++i) ap.push(MoveKind::Cut, tip(i), ax[i], op.feed);
            const Vec3 end = add(tip(n - 1), scale(normalized(off[n - 1]), lead));
            ap.push(MoveKind::Lead, end, ax[n - 1], op.lead_feed > 0 ? op.lead_feed : op.feed);
            ap.push(MoveKind::Retract, {end.x, end.y, std::max(op.heights.clearance, end.z + lead)},
                    ax[n - 1], 0);
        }
    }
    GenResult out = ap.finish(op, ctx);
    out.warnings.insert(out.warnings.end(), res.warnings.begin(), res.warnings.end());
    return out;
}

// ──────────────────────────────────────────────────── multi-axis finishing ──
// A parallel raster (op.angle, op.stepover) is projected down onto the mesh. At each
// contact the ball centre sits one radius off the surface; the tool axis follows
// extra.axis_mode:
//   "normal" (default)   the surface normal, leaned by extra.lead_deg along travel
//   "toward_point" / "away_from_point"  through extra.axis_point
//   "fixed"              extra.axis
// then is limited to extra.max_tilt_deg from +Z and to the machine's rotary travel.
// Where the shank or holder would touch the mesh the axis tilts back toward +Z (the
// ball centre, and so the contact, does not move); if even +Z collides the point
// is skipped and reported. A ball end mill is required.
GenResult gen_multiaxis_finish(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    const Kinematics kin = effective_kinematics(ctx.machine);
    if (!has_rotary(kin)) return fail("multiaxis_finish: needs a 4- or 5-axis machine");
    if (ctx.tool.type != ToolType::EndmillBall)
        return fail("multiaxis_finish: needs a ball end mill (the contact must not depend on the axis)");
    const TriMesh mesh = op_mesh(op);
    if (mesh.tris.empty()) return fail("multiaxis_finish: geometry.mesh is required");
    const double R = std::max(ctx.tool.effective_radius(), 1e-3);
    const double stepover = op.stepover > 0 ? op.stepover : R * 0.3;
    const double tol = std::max(op.tolerance, 1e-3);
    const std::string mode = op.extra.value("axis_mode", std::string("normal"));
    const double lead = op_num(op, "lead_deg", 0) * M_PI / 180;
    const double max_tilt = op_num(op, "max_tilt_deg", 90) * M_PI / 180;
    Vec3 apt{0, 0, 0}, fixed{0, 0, 1};
    if (op.extra.contains("axis_point")) apt = vec3_from_json(op.extra["axis_point"]);
    if (op.extra.contains("axis")) fixed = normalized(vec3_from_json(op.extra["axis"]));
    if (mode != "normal" && mode != "toward_point" && mode != "away_from_point" && mode != "fixed")
        return fail("multiaxis_finish: unknown axis_mode '" + mode + "'");

    const MeshIndex mi(mesh, std::max(2 * R, 1.0));
    const double shank_r = std::max(ctx.tool.shank_diameter * 0.5, R);
    const double holder_r = std::max(ctx.tool.holder_diameter * 0.5, shank_r);
    const double flute = std::max(ctx.tool.flute_length, 2 * R);
    const double stick = std::max(ctx.tool.shoulder_length, flute);
    const double holder_len = std::max(ctx.tool.holder_length, 0.0);

    double zmax = -kInf;
    for (const Vec3& v : mesh.verts) zmax = std::max(zmax, v.z);
    const std::vector<Region> regions = op_regions(op);

    // Does the non-cutting body (shank above the ball, holder above the shoulder)
    // come closer to the mesh than its radius?
    auto body_clear = [&](const Vec3& c, const Vec3& a) {
        const double step = std::max(R * 0.5, 0.5);
        for (double t = R; t <= stick + holder_len + 1e-9; t += step) {
            const Vec3 q = add(c, scale(a, t));
            if (q.z > zmax + holder_r) break;
            const double need = t <= stick ? (t <= flute ? 0.0 : shank_r) : holder_r;
            if (need <= 0) continue;
            if (mi.distance(q, need) < need - tol) return false;
        }
        return true;
    };
    auto tilt_toward_z = [&](const Vec3& a, double frac) {
        return normalized(add(scale(a, 1 - frac), scale(Vec3{0, 0, 1}, frac)));
    };

    const double ang = op.angle * M_PI / 180;
    const Vec2 u{std::cos(ang), std::sin(ang)}, w{-std::sin(ang), std::cos(ang)};
    // raster extents in the rotated frame
    double umin = kInf, umax = -kInf, wmin = kInf, wmax = -kInf;
    for (const Vec3& v : mesh.verts) {
        const double pu = v.x * u.x + v.y * u.y, pw = v.x * w.x + v.y * w.y;
        umin = std::min(umin, pu); umax = std::max(umax, pu);
        wmin = std::min(wmin, pw); wmax = std::max(wmax, pw);
    }
    const double du = std::max(std::min(stepover, R * 0.25), 0.05);
    AxisPath ap;
    ap.rpm = (int)std::lround(op.rpm);
    const double clear = std::max(op.heights.clearance, zmax + R + 1);
    int skipped = 0, reachable_fixes = 0;
    bool fwd = true;
    Joints prevj;
    bool have_prev = false;
    for (double pw = wmin; pw <= wmax + 1e-9; pw += stepover) {
        struct Sample { Vec3 tip, axis; };
        std::vector<std::vector<Sample>> runs(1);
        std::vector<double> us;
        for (double pu = umin; pu <= umax + 1e-9; pu += du) us.push_back(pu);
        if (!fwd) std::reverse(us.begin(), us.end());
        Vec3 prev_c{0, 0, 0};
        bool have_c = false;
        for (double pu : us) {
            const double x = u.x * pu + w.x * pw, y = u.y * pu + w.y * pw;
            if (!regions.empty()) {
                bool in = false;
                for (const Region& rg : regions) in = in || geo::point_in_region({x, y}, rg);
                if (!in) { if (!runs.back().empty()) runs.emplace_back(); continue; }
            }
            double sz;
            Vec3 n;
            if (!mi.top(x, y, sz, n)) { if (!runs.back().empty()) runs.emplace_back(); have_c = false; continue; }
            Vec3 c = add(Vec3{x, y, sz}, scale(n, R + op.stock_to_leave));
            // keep the ball off every other face: lift until clear
            for (int it = 0; it < 24 && mi.distance(c, R * 2) < R + op.stock_to_leave - tol; ++it)
                c.z += std::max(tol, R * 0.05);
            Vec3 travel = have_c ? normalized(sub(c, prev_c)) : Vec3{fwd ? u.x : -u.x, fwd ? u.y : -u.y, 0};
            prev_c = c;
            have_c = true;
            Vec3 a;
            if (mode == "normal") a = normalized(add(n, scale(travel, std::tan(lead))));
            else if (mode == "toward_point") a = normalized(sub(apt, c));
            else if (mode == "away_from_point") a = normalized(sub(c, apt));
            else a = fixed;
            if (a.z < 0) a = scale(a, -1);
            const double tilt = std::acos(std::max(-1.0, std::min(1.0, a.z)));
            if (tilt > max_tilt && tilt > 1e-9) {
                const Vec3 h = normalized({a.x, a.y, 0});
                a = normalized({h.x * std::sin(max_tilt), h.y * std::sin(max_tilt), std::cos(max_tilt)});
            }
            // inside the machine's rotary travel, else lean toward +Z until it is
            bool ok = false;
            for (int s = 0; s <= 10 && !ok; ++s) {
                const Vec3 cand = tilt_toward_z(a, s / 10.0);
                IkResult ik = inverse_kinematics(kin, c, cand, have_prev ? &prevj : nullptr, true);
                if (ik.ok && body_clear(c, cand)) {
                    if (s > 0) ++reachable_fixes;
                    a = cand;
                    prevj = ik.joints;
                    have_prev = true;
                    ok = true;
                }
            }
            if (!ok) { ++skipped; if (!runs.back().empty()) runs.emplace_back(); continue; }
            runs.back().push_back({sub(c, scale(a, R)), a});
        }
        for (const auto& run : runs) {
            if (run.empty()) continue;
            const Sample& s0 = run.front();
            ap.push(MoveKind::Rapid, {s0.tip.x, s0.tip.y, clear}, s0.axis, 0);
            ap.push(MoveKind::Plunge, s0.tip, s0.axis, op.plunge);
            for (size_t i = 1; i < run.size(); ++i)
                ap.push(MoveKind::Cut, run[i].tip, run[i].axis, op.feed);
            const Sample& s1 = run.back();
            ap.push(MoveKind::Retract, {s1.tip.x, s1.tip.y, clear}, s1.axis, 0);
        }
        fwd = !fwd;
    }
    GenResult out = ap.finish(op, ctx);
    if (skipped > 0)
        out.warnings.push_back("multiaxis_finish: " + std::to_string(skipped) +
                               " point(s) skipped: the tool body collides or the axis is out of reach");
    if (reachable_fixes > 0)
        out.warnings.push_back("multiaxis_finish: " + std::to_string(reachable_fixes) +
                               " point(s) tilted toward +Z to clear the holder or stay in rotary travel");
    return out;
}

namespace {
GenResult dispatch_local(const Operation& op, const OpContext& ctx) {
    Operation untilted = op;
    untilted.wcs.reset();
    return generate(untilted, ctx);
}
}  // namespace

}  // namespace cam
}  // namespace chudware
