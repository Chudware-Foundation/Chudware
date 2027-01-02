// core/cam/stock_sim.cpp — material-removal simulation, cycle-time estimation,
// and the classified backplot. A top-down Z-dexel grid (HeightField) of the stock
// is lowered by each cutting move; removed volume = initial minus remaining.
#define _USE_MATH_DEFINES  // MSVC needs this before <cmath> for M_PI (mirrors geom/plane.cpp)
#include "cam/stock_sim.h"
#include "cam/kinematics.h"
#include "cam/toolpath.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>

namespace chudware {
namespace cam {

namespace {
// A flat plane mesh over [lo..hi] (expanded by `grow`) at height z, for seeding a
// stock HeightField at the stock top.
TriMesh flat_plane(const Vec2& lo, const Vec2& hi, double z, double grow) {
    double x0 = lo.x - grow, x1 = hi.x + grow, y0 = lo.y - grow, y1 = hi.y + grow;
    TriMesh m;
    m.verts = {{x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}};
    m.tris = {{0, 1, 2}, {0, 2, 3}};
    return m;
}

// std::hypot(dx, dy) <= r, which only a point on the very edge needs hypot for.
bool within(double dx, double dy, double r) {
    const double d2 = dx * dx + dy * dy, r2 = r * r;
    if (d2 < r2 * (1 - 1e-12)) return true;
    if (d2 > r2 * (1 + 1e-12)) return false;
    return std::hypot(dx, dy) <= r;
}

// Lowest tip Z while a moving disc covers this grid point. The closest XY
// pass alone misses the entire depth of a plunge and part of a ramp.
bool swept_disc_z(double x, double y, const Vec3& a, const Vec3& b, double radius, double& z) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double len2 = dx * dx + dy * dy;
    if (len2 < 1e-18) {
        z = std::min(a.z, b.z);
        return within(x - a.x, y - a.y, radius);
    }
    const double projection = ((x - a.x) * dx + (y - a.y) * dy) / len2;
    double t = std::clamp(projection, 0.0, 1.0);
    if (!within(x - (a.x + t * dx), y - (a.y + t * dy), radius)) return false;
    z = a.z;
    if (a.z == b.z) return true;

    // The disc covers an interval around the projection on the infinite
    // line. Take its lower end in Z, clipped to the actual move.
    const double ex = x - (a.x + projection * dx), ey = y - (a.y + projection * dy);
    const double half = std::sqrt(std::max(0.0, radius * radius - ex * ex - ey * ey) / len2);
    t = std::clamp(projection + (b.z < a.z ? half : -half), 0.0, 1.0);
    z = a.z + (b.z - a.z) * t;
    return true;
}

// Downsample a heightfield to ≤max_axis per side by strided sampling (frames payload only).
HeightField downsample_field(const HeightField& src, int max_axis, bool& clamped) {
    int nx = src.nx(), ny = src.ny();
    if (nx <= 0 || ny <= 0) return src;
    if (nx <= max_axis && ny <= max_axis) return src;
    int step_x = std::max(1, (nx + max_axis - 1) / max_axis);
    int step_y = std::max(1, (ny + max_axis - 1) / max_axis);
    int step = std::max(step_x, step_y);
    int nnx = std::max(1, (nx + step - 1) / step);
    int nny = std::max(1, (ny + step - 1) / step);
    double nres = src.res() * step;
    HeightField out = HeightField::empty(nnx, nny, nres, src.lo(), src.floor());
    for (int j = 0; j < nny; ++j)
        for (int i = 0; i < nnx; ++i)
            out.set_raw(i, j, src.raw(i * step, j * step));
    clamped = true;
    return out;
}

bool field_z_equal(const HeightField& a, const HeightField& b) {
    if (a.nx() != b.nx() || a.ny() != b.ny()) return false;
    for (int j = 0; j < a.ny(); ++j)
        for (int i = 0; i < a.nx(); ++i)
            if (a.raw(i, j) != b.raw(i, j)) return false;
    return true;
}

// What of a tool the sweep needs. The flutes cut from the tip up to flute_length at radius r.
// Above that the shank runs to the shoulder and the holder starts: stock that rises into those
// is a crash that a simulation of the tip alone misses.
struct SweepTool {
    double r = 1.0, shank_r = 0, holder_r = 0, flute_len = 0, shoulder_len = 0;
    // The cutting end. A flat end mill is a swept disc; a ball, bull nose or V-bit cuts with
    // its own shape (as discs they would cut away every slope of a 3D finish).
    double corner_r = 0, cone_slope = 0;

    bool shaped() const { return corner_r > 0 || cone_slope > 0; }
    // Height of the cutting end above the tip at distance d from the axis; it never falls as d
    // grows, and it is convex.
    double profile(double d) const {
        if (cone_slope > 0) return d * cone_slope;
        const double flat = r - corner_r;
        if (d <= flat) return 0.0;
        const double e = std::min(d - flat, corner_r);
        return corner_r - std::sqrt(corner_r * corner_r - e * e);
    }
};

SweepTool sweep_tool(const Tool* tool) {
    SweepTool t;
    if (!tool) return t;
    t.r = tool->effective_radius();
    t.shank_r = tool->shank_diameter * 0.5;
    t.holder_r = tool->holder_diameter * 0.5;
    t.flute_len = tool->flute_length;
    t.shoulder_len = tool->shoulder_length;
    if (tool->type == ToolType::EndmillBall) t.corner_r = t.r;
    else if (tool->type == ToolType::EndmillBull) t.corner_r = std::clamp(tool->corner_radius, 0.0, t.r);
    else if ((tool->type == ToolType::VBit || tool->type == ToolType::ChamferMill) &&
             tool->tip_angle > 0 && tool->tip_angle < 180)
        t.cone_slope = 1.0 / std::tan(tool->tip_angle * 0.5 * M_PI / 180.0);
    return t;
}

enum class SweepKind { Cut, Rapid, Tilted };

// A straight piece of a move, from tip a to tip b. A tilted one stands at a.
struct Stroke {
    Vec3 a, b, axis;
    SweepTool tool;
    SweepKind kind;
    bool holder;   // also look for stock in the way of the shank and the holder
    int toolpath;  // what cut_by gets
    int move = 0;
    int j0 = 0, j1 = -1;  // rows it can reach
};

// Lowers the field along strokes and counts rapids and holders that meet stock. What happens to
// a cell depends on that cell alone, so the strokes are collected and then run in their order
// over bands of rows, on all cores.
class FieldSweep {
public:
    FieldSweep(HeightField& field, std::vector<int>& cut_by, double field_top, double holder_tol)
        : field_(field), cut_by_(cut_by), field_top_(field_top), holder_tol_(holder_tol),
          res_(field.res()), nx_(field.nx()), ny_(field.ny()), lo_(field.lo()) {}

    void add(Stroke s) {
        const double reach = s.holder ? std::max({s.tool.r, s.tool.shank_r, s.tool.holder_r}) : s.tool.r;
        double y0 = std::min(s.a.y, s.b.y), y1 = std::max(s.a.y, s.b.y);
        if (s.kind == SweepKind::Tilted) {
            const double up = normalized(s.axis).y * (s.tool.r + tilted_length(s.tool));
            y0 += std::min(up, 0.0);
            y1 += std::max(up, 0.0);
        }
        s.j0 = first((y0 - reach - lo_.y) / res_);
        s.j1 = last((y1 + reach - lo_.y) / res_, ny_);
        s.move = moves_;
        if (s.j0 <= s.j1) strokes_.push_back(s);
    }
    // The strokes since the last call were one move: a holder that meets stock counts once.
    void end_move() {
        ++moves_;
        if (strokes_.size() >= 50000) flush();
    }
    void flush() {
        if (strokes_.empty()) { moves_ = 0; return; }
        const int bands = std::clamp(ny_ / 8, 1, 64);
        struct Hits { int rapid = 0; std::vector<int> holder; };
        std::vector<Hits> hits(bands);
        pool::shared().parallel_for(bands, [&](int band) {
            const int from = (int)((long long)ny_ * band / bands);
            const int to = (int)((long long)ny_ * (band + 1) / bands) - 1;
            Hits& h = hits[band];
            for (const Stroke& s : strokes_) {
                const int j0 = std::max(s.j0, from), j1 = std::min(s.j1, to);
                if (j0 > j1) continue;
                if (s.kind == SweepKind::Tilted) cut_tilted(s, j0, j1);
                else if (s.kind == SweepKind::Rapid) h.rapid += rapid(s, j0, j1);
                else if (s.tool.shaped()) cut_shaped(s, j0, j1);
                else cut_flat(s, j0, j1);
                if (s.holder && (h.holder.empty() || h.holder.back() != s.move) && holder_meets(s, j0, j1))
                    h.holder.push_back(s.move);
            }
        });
        std::vector<char> met(moves_ + 1, 0);
        for (const Hits& h : hits) {
            rapid_hits_ += h.rapid;
            for (const int move : h.holder) met[move] = 1;
        }
        holder_hits_ += (int)std::count(met.begin(), met.end(), 1);
        strokes_.clear();
        moves_ = 0;
    }
    int rapid_hits() const { return rapid_hits_; }
    int holder_hits() const { return holder_hits_; }

private:
    static int first(double at) { return std::max(0, (int)std::floor(at)); }
    static int last(double at, int n) { return std::min(n - 1, (int)std::ceil(at)); }

    // Calls f(i, j, x, y) for the cells of rows j0..j1 that lie within `reach` of the box a-b.
    template <class F> void cells(const Vec3& a, const Vec3& b, double reach, int j0, int j1, F&& f) const {
        j0 = std::max(j0, first((std::min(a.y, b.y) - reach - lo_.y) / res_));
        j1 = std::min(j1, last((std::max(a.y, b.y) + reach - lo_.y) / res_, ny_));
        const int i0 = first((std::min(a.x, b.x) - reach - lo_.x) / res_);
        const int i1 = last((std::max(a.x, b.x) + reach - lo_.x) / res_, nx_);
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) f(i, j, lo_.x + i * res_, lo_.y + j * res_);
    }
    void lower(int i, int j, double z, int toolpath) {
        float& cell = field_.at(i, j);
        if (!(z < cell)) return;
        cell = (float)z;
        if (!cut_by_.empty()) cut_by_[(size_t)j * nx_ + i] = toolpath;
    }

    void cut_flat(const Stroke& s, int j0, int j1) {
        const double low = std::min(s.a.z, s.b.z) - 1e-9;
        cells(s.a, s.b, s.tool.r, j0, j1, [&](int i, int j, double x, double y) {
            double z;
            if (field_.at(i, j) > low && swept_disc_z(x, y, s.a, s.b, s.tool.r, z))
                lower(i, j, z, s.toolpath);
        });
    }

    // The end is set down at n + 1 points along the stroke. Its height over a cell is convex along
    // the way (a straight line plus a convex profile), so the lowest of them is found by walking
    // downhill from the point nearest to the cell.
    void cut_shaped(const Stroke& s, int j0, int j1) {
        const Vec3 &a = s.a, &b = s.b;
        const double r = s.tool.r, vx = b.x - a.x, vy = b.y - a.y, l2 = vx * vx + vy * vy;
        const double step = std::max(std::min(res_ * 0.5, r * 0.25), 1e-3);
        const int n = std::max(1, (int)std::ceil(std::hypot(vx, vy) / step));
        const double low = std::min(a.z, b.z), beyond = (r + 1e-9) * (r + 1e-9);
        cells(a, b, r, j0, j1, [&](int i, int j, double x, double y) {
            const double stock = field_.at(i, j);
            if (stock <= low - 1e-9) return;
            const double t = l2 > 0 ? std::clamp(((x - a.x) * vx + (y - a.y) * vy) / l2, 0.0, 1.0) : 0.0;
            const double ex = x - a.x - vx * t, ey = y - a.y - vy * t, e2 = ex * ex + ey * ey;
            // Nowhere on the stroke does it come nearer than this, nor lower.
            if (e2 > beyond || low + s.tool.profile(std::sqrt(e2)) > stock + 1e-6) return;
            const auto height = [&](int k) {
                const double f = (double)k / n;
                const double d = std::hypot(x - (a.x + vx * f), y - (a.y + vy * f));
                return d > r ? std::numeric_limits<double>::infinity()
                             : a.z + (b.z - a.z) * f + s.tool.profile(d);
            };
            const int nearest = (int)std::lround(t * n);
            double z = height(nearest);
            for (const int way : {-1, 1})
                for (int k = nearest + way; k >= 0 && k <= n; k += way) {
                    const double next = height(k);
                    if (!(next < z)) break;
                    z = next;
                }
            lower(i, j, z, s.toolpath);
        });
    }

    static double tilted_length(const SweepTool& t) {
        return std::max(0.0, (t.flute_len > 0 ? t.flute_len : 4 * t.r) - t.r);
    }
    // A tilted tool (4/5-axis) is a chain of spheres along its axis: a ball-ended capsule over
    // the flute length, set into the top-down field.
    void cut_tilted(const Stroke& s, int j0, int j1) {
        const double r = s.tool.r;
        const Vec3 ax = normalized(s.axis);
        for (double t = 0; t <= tilted_length(s.tool) + 1e-9; t += std::max(r * 0.5, 1e-3)) {
            const Vec3 c{s.a.x + ax.x * (r + t), s.a.y + ax.y * (r + t), s.a.z + ax.z * (r + t)};
            if (c.z - r > field_top_) break;
            cells(c, c, r, j0, j1, [&](int i, int j, double x, double y) {
                const double dx = x - c.x, dy = y - c.y, d2 = dx * dx + dy * dy;
                if (d2 <= r * r) lower(i, j, c.z - std::sqrt(r * r - d2), s.toolpath);
            });
        }
    }

    int rapid(const Stroke& s, int j0, int j1) const {
        const Vec3 &a = s.a, &b = s.b;
        const double low = std::min(a.z, b.z);
        int hits = 0;
        cells(a, b, s.tool.r, j0, j1, [&](int i, int j, double x, double y) {
            const double stock = field_.at(i, j);
            double z;
            if (stock <= low + 0.01 - 1e-9 || !swept_disc_z(x, y, a, b, s.tool.r, z)) return;
            if (s.tool.shaped()) {
                // Its height over this cell where the move passes closest: a ball that lifts out
                // of its own groove is clear.
                const double vx = b.x - a.x, vy = b.y - a.y, l2 = vx * vx + vy * vy;
                const double t = l2 < 1e-12 ? 0
                    : std::clamp(((x - a.x) * vx + (y - a.y) * vy) / l2, 0.0, 1.0);
                z = low + s.tool.profile(std::hypot(x - a.x - vx * t, y - a.y - vy * t));
            }
            if (stock > z + 0.01) ++hits;
        });
        return hits;
    }

    // Stock above the end of the flutes meets the shank, and stock above the shoulder the holder.
    bool holder_meets(const Stroke& s, int j0, int j1) const {
        const SweepTool& t = s.tool;
        const double low = std::min(s.a.z, s.b.z) + holder_tol_ - 1e-9;
        bool met = false;
        cells(s.a, s.b, std::max(t.shank_r, t.holder_r), j0, j1, [&](int i, int j, double x, double y) {
            const double stock = field_.at(i, j);
            double tip;
            if (met) return;
            met = (t.shank_r > 0 && stock > low + t.flute_len &&
                   swept_disc_z(x, y, s.a, s.b, t.shank_r, tip) &&
                   stock > tip + t.flute_len + holder_tol_) ||
                  (t.holder_r > 0 && stock > low + t.shoulder_len &&
                   swept_disc_z(x, y, s.a, s.b, t.holder_r, tip) &&
                   stock > tip + t.shoulder_len + holder_tol_);
        });
        return met;
    }

    HeightField& field_;
    std::vector<int>& cut_by_;
    const double field_top_, holder_tol_, res_;
    const int nx_, ny_;
    const Vec2 lo_;
    std::vector<Stroke> strokes_;
    int moves_ = 0, rapid_hits_ = 0, holder_hits_ = 0;
};

std::string lineage_hash(const Stock& stock, const std::vector<Toolpath>& toolpaths) {
    std::string bytes = stock.lineage_id.empty() ? stock.to_json().dump() : stock.lineage_id;
    for (const auto& path : toolpaths) bytes += path.to_json().dump();
    uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << "stock:" << std::hex << std::setfill('0') << std::setw(16) << hash;
    return out.str();
}
}  // namespace

double estimate_time(const Toolpath& tp, const Machine& m) { return path_time_s(tp, m); }


json backplot(const Toolpath& tp) {
    json rapid = json::array(), cut = json::array(), lead = json::array(),
         plunge = json::array(), arc = json::array();
    Vec3 prev{0, 0, 0};
    bool have = false;
    auto push3 = [](json& a, const Vec3& p) { a.push_back(p.x); a.push_back(p.y); a.push_back(p.z); };
    for (const Move& m : tp.moves) {
        if (m.kind == MoveKind::Dwell || m.kind == MoveKind::ToolChange) continue;
        if (!have) { prev = m.to; have = true; continue; }
        switch (m.kind) {
            case MoveKind::Rapid:
            case MoveKind::Retract: push3(rapid, prev); push3(rapid, m.to); break;
            case MoveKind::Lead:    push3(lead, prev);  push3(lead, m.to);  break;
            case MoveKind::Plunge:  push3(plunge, prev); push3(plunge, m.to); break;
            case MoveKind::Cut:     push3(cut, prev);   push3(cut, m.to);   break;
            case MoveKind::Arc: {
                // tessellate into ~5deg segments for display
                double r = std::hypot(prev.x - m.center.x, prev.y - m.center.y);
                double a0 = std::atan2(prev.y - m.center.y, prev.x - m.center.x);
                double a1 = std::atan2(m.to.y - m.center.y, m.to.x - m.center.x);
                double sweep = a1 - a0;
                if (m.ccw) { while (sweep <= 0) sweep += 2 * M_PI; }
                else { while (sweep >= 0) sweep -= 2 * M_PI; }
                int n = std::max(2, (int)std::ceil(std::fabs(sweep) / (5.0 * M_PI / 180.0)));
                Vec3 p = prev;
                for (int i = 1; i <= n; ++i) {
                    double a = a0 + sweep * i / n;
                    double z = prev.z + (m.to.z - prev.z) * i / n;
                    Vec3 q{m.center.x + r * std::cos(a), m.center.y + r * std::sin(a), z};
                    push3(arc, p); push3(arc, q);
                    p = q;
                }
                break;
            }
            default: break;
        }
        prev = m.to;
    }
    return json{{"rapid", rapid}, {"cut", cut}, {"lead", lead}, {"plunge", plunge}, {"arc", arc}};
}

SimResult simulate_setup(const Setup& setup, const ToolLibrary& tools,
                         const std::vector<Toolpath>& toolpaths, const TriMesh& part_mesh,
                         const SimOptions& opt) {
    SimResult res;
    const Stock& st = setup.stock;
    res.stock_lineage_in = st.lineage_id.empty() ? "unbound_source_stock" : st.lineage_id;
    double res_mm = opt.resolution > 0 ? opt.resolution : 0.5;

    // resolve stock bounds + bottom + analytic volume
    Vec2 lo, hi;
    double top, bottom, stock_vol;
    bool cylinder = (st.type == StockType::Cylinder || st.type == StockType::CylinderOffset);
    Vec2 cyl_c{0, 0};
    double cyl_r = 0;
    if (cylinder) {
        cyl_c = {st.base.x, st.base.y};
        cyl_r = st.radius + (st.type == StockType::CylinderOffset ? st.off_radial : 0);
        lo = {cyl_c.x - cyl_r, cyl_c.y - cyl_r};
        hi = {cyl_c.x + cyl_r, cyl_c.y + cyl_r};
        bottom = st.base.z;
        top = st.base.z + st.height + (st.type == StockType::CylinderOffset ? 2 * st.off_axial : 0);
        stock_vol = M_PI * cyl_r * cyl_r * (top - bottom);
    } else if (st.type == StockType::FromSolid && !st.solid->verts.empty()) {
        HeightField hf = HeightField::from_mesh(st.solid, res_mm, 0, 0);
        lo = hf.lo(); hi = hf.hi();
        top = 0; bottom = 0;
        for (auto& v : st.solid->verts) { top = std::max(top, v.z); bottom = std::min(bottom, v.z); }
        stock_vol = 0;  // approximated from field below
    } else {
        lo = {std::min(st.min.x, st.max.x), std::min(st.min.y, st.max.y)};
        hi = {std::max(st.min.x, st.max.x), std::max(st.min.y, st.max.y)};
        bottom = std::min(st.min.z, st.max.z);
        top = std::max(st.min.z, st.max.z);
        stock_vol = (hi.x - lo.x) * (hi.y - lo.y) * (top - bottom);
    }
    if (hi.x <= lo.x || hi.y <= lo.y || top <= bottom) {
        res.ok = false; res.error = "stock has zero extent"; return res;
    }
    if (setup.machine.kind == MachineKind::Laser ||
        setup.machine.kind == MachineKind::Plasma ||
        setup.machine.kind == MachineKind::Waterjet) {
        res.ok = false;
        res.error = "cut_process_physics_unmodelled_use_vector_fidelity_only";
        return res;
    }

    // ── turning: axisymmetric radial-profile sim ──────────────────────────────
    // A top-down Z-dexel can't represent diameter reduction (removal is radial, the
    // dexel's height axis is the spindle axis). For a lathe + cylindrical stock, model
    // the stock as a radius profile R(z) and lower it as each turning pass cuts; removed
    // volume integrates π(R0²−R(z)²)dz along the axis.
    if (setup.machine.kind == MachineKind::Lathe && cylinder) {
        int nz = std::max(2, (int)std::ceil((top - bottom) / res_mm));
        double dz = (top - bottom) / nz;
        std::vector<double> rad(nz, cyl_r);   // outer radius per axial slice
        std::vector<double> rin(nz, 0.0);     // bore radius per axial slice
        for (const Toolpath& tp : toolpaths) {
            const Operation* op = nullptr;
            for (const Operation& o : setup.operations) if (o.id == tp.op_id) { op = &o; break; }
            const Tool* tl = tools.find(tp.tool_number);
            // ID ops open the bore; centre drills open it to the drill radius; grooving and
            // parting inserts cut their full width (programmed at the chuck-side corner).
            // Face grooves are annular in Z and are not representable in R(z): skipped.
            const bool internal = op && op->id_op;
            const bool centre = op && op->type == OpType::TurnDrill;
            bool face_groove = false;
            if (op && op->geometry.contains("grooves"))
                for (const auto& g : op->geometry["grooves"])
                    if (g.is_object() && g.value("face", false)) face_groove = true;
            if (face_groove) continue;
            const bool wide = tl && (tl->type == ToolType::GroovingTool || tl->type == ToolType::PartingTool);
            const double width = wide ? tl->diameter : 0.0;
            const double drill_r = tl ? tl->diameter * 0.5 : 0.0;
            Vec3 prev{0, 0, 0};
            bool have = false;
            for (const Move& m : tp.moves) {
                if (m.kind == MoveKind::Dwell || m.kind == MoveKind::ToolChange) continue;
                Vec3 to = m.to;
                if (!have) { prev = to; have = true; continue; }
                bool cutting = (m.kind == MoveKind::Cut || m.kind == MoveKind::Plunge ||
                                m.kind == MoveKind::Lead || m.kind == MoveKind::Arc);
                if (cutting) {
                    double z0 = std::min(prev.z, to.z), z1 = std::max(prev.z, to.z);
                    bool radial = std::fabs(to.z - prev.z) < 1e-9;  // pure infeed at one Z
                    for (int k = 0; k < nz; ++k) {
                        double zc = bottom + (k + 0.5) * dz;
                        if (zc < z0 - dz || zc > z1 + width + dz) continue;
                        if (centre) {
                            if (zc >= z0 - dz && zc <= z1 + dz) rin[k] = std::max(rin[k], drill_r);
                            continue;
                        }
                        if (zc > z1 + (wide ? width : 0.0) + dz) continue;
                        double xr;
                        if (radial) {
                            // a pure infeed reaches its deepest radius (outward for ID)
                            xr = internal ? std::max(std::fabs(prev.x), std::fabs(to.x))
                                          : std::min(std::fabs(prev.x), std::fabs(to.x));
                        } else {
                            double f = (zc - prev.z) / (to.z - prev.z);
                            f = std::max(0.0, std::min(1.0, f));
                            xr = std::fabs(prev.x + (to.x - prev.x) * f);
                        }
                        if (internal) rin[k] = std::max(rin[k], xr);
                        else if (xr < rad[k]) rad[k] = xr;   // tool leaves the smallest radius it reached
                    }
                }
                prev = to;
            }
        }
        double remaining = 0;
        for (int k = 0; k < nz; ++k)
            remaining += M_PI * std::max(0.0, rad[k] * rad[k] - std::min(rin[k], rad[k]) * std::min(rin[k], rad[k])) * dz;
        double removed = std::max(0.0, stock_vol - remaining);
        res.stock_volume_mm3 = stock_vol;
        res.removed_volume_mm3 = removed;
        res.remaining_volume_mm3 = std::max(0.0, remaining);
        res.machined_fraction = removed / std::max(1e-9, stock_vol);
        res.cycle_time_s = program_time_s(toolpaths, setup.machine, opt.spindle_dwell_s);
        res.stock_lineage_out = lineage_hash(st, toolpaths);
        res.gouge_reason = "turning simulation is an axisymmetric radial profile; part-gouge is not modelled";
        return res;
    }

    // seed the dexel field at the stock top
    HeightField field = HeightField::from_mesh(flat_plane(lo, hi, top, res_mm), res_mm, 0, bottom);
    int nx = field.nx(), ny = field.ny();
    double cell_area = res_mm * res_mm;
    Vec2 flo = field.lo();

    // mask cells outside a cylindrical stock (no material -> bottom)
    if (cylinder) {
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                double x = flo.x + i * res_mm, y = flo.y + j * res_mm;
                if (std::hypot(x - cyl_c.x, y - cyl_c.y) > cyl_r) field.set_raw(i, j, bottom);
            }
    }
    if (st.type == StockType::FromSolid && !st.solid->verts.empty()) {
        HeightField sf = HeightField::from_mesh(st.solid, res_mm, 0, bottom);
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                double x = flo.x + i * res_mm, y = flo.y + j * res_mm;
                field.set_raw(i, j, sf.height_at(x, y));
            }
    }

    auto field_sum = [&]() {
        double s = 0;
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) s += std::max(0.0, field.raw(i, j) - bottom);
        return s * cell_area;
    };
    double initial_sum = field_sum();
    if (st.type == StockType::FromSolid) stock_vol = initial_sum;

    // part surface heightfield for gouge checks
    HeightField part;
    bool has_part = !part_mesh.verts.empty();
    if (has_part) part = HeightField::from_mesh(part_mesh, res_mm, 0, bottom - 1e6);
    // Which toolpath last lowered each cell (the one that set its final height), so a gouge
    // can name the operation/tool. Only tracked when a part surface will be compared.
    std::vector<int> cut_by;
    if (has_part && opt.check_gouge) cut_by.assign((size_t)nx * ny, -1);
    int tp_index = -1;

    // lower the field along every cutting move; flag rapids through stock
    bool tilted_moves = false;
    double field_top = bottom;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) field_top = std::max(field_top, field.raw(i, j));
    FieldSweep sweep(field, cut_by, field_top, opt.gouge_tol);

    // ── frame snapshots (aicad.cam_sim_frames/1) ──────────────────────────
    // Total time up front with the same model the sweep accumulates, then
    // snapshot the field at equal time intervals as the sweep crosses them.
    int want_frames = opt.frames > 0 ? opt.frames : 0;
    if (want_frames > 64) { want_frames = 64; res.frames_clamped = true; }
    const double frame_total = want_frames > 0 ? program_time_s(toolpaths, setup.machine, opt.spindle_dwell_s) : 0.0;
    double elapsed = 0;
    int frames_taken = 0;
    auto push_frame = [&](double t) {
        sweep.flush();
        bool dc = false;
        HeightField snap = downsample_field(field, 128, dc);
        if (dc) res.frames_clamped = true;
        res.frames.push_back(std::move(snap));
        res.frame_times_s.push_back(t);
    };
    auto cross_frames = [&]() {
        if (want_frames <= 0 || frame_total <= 0) return;
        while (frames_taken < want_frames &&
               elapsed >= (double)(frames_taken + 1) * frame_total / want_frames) {
            ++frames_taken;
            push_frame(elapsed);
        }
    };
    int last_tool_frame = -999, last_rpm_frame = -1;
    for (const Toolpath& tp : toolpaths) {
        ++tp_index;
        if (want_frames > 0) {
            // tool change and spindle spin-up exactly as program_time_s counts them
            if (tp.tool_number != last_tool_frame) {
                elapsed += setup.machine.tool_change_s;
                last_tool_frame = tp.tool_number;
                last_rpm_frame = -1;
            }
            int rpm = 0;
            for (const Move& mv : tp.moves) if (mv.spindle_rpm > 0) { rpm = mv.spindle_rpm; break; }
            if (opt.spindle_dwell_s > 0 && rpm > 0 && rpm != last_rpm_frame &&
                setup.machine.kind != MachineKind::Laser && setup.machine.kind != MachineKind::Plasma &&
                setup.machine.kind != MachineKind::Waterjet)
                elapsed += opt.spindle_dwell_s;
            if (rpm > 0) last_rpm_frame = rpm;
            cross_frames();
        }
        const SweepTool tool = sweep_tool(tools.find(tp.tool_number));
        Vec3 prev{0, 0, 1e9};
        Vec3 prev_axis{0, 0, 1};
        bool have = false;
        for (const Move& m : tp.moves) {
            if (m.kind == MoveKind::Dwell || m.kind == MoveKind::ToolChange) {
                if (want_frames > 0) { elapsed += move_time_s(m, prev, setup.machine); cross_frames(); }
                continue;
            }
            Vec3 to = m.to;
            if (!have) { prev = to; have = true; continue; }
            double frame_from = elapsed;
            if (want_frames > 0) elapsed += move_time_s(m, prev, setup.machine);
            bool cutting = (m.kind == MoveKind::Cut || m.kind == MoveKind::Plunge ||
                            m.kind == MoveKind::Lead || m.kind == MoveKind::Arc);
            bool rapid = (m.kind == MoveKind::Rapid || m.kind == MoveKind::Retract);
            std::optional<SweepKind> kind;
            if (cutting) kind = SweepKind::Cut;
            else if (rapid && opt.check_rapid) kind = SweepKind::Rapid;
            bool check_holder = cutting && opt.check_holder && (tool.shank_r > 0 || tool.holder_r > 0);
            if (!axis_is_vertical(m.axis) || !axis_is_vertical(prev_axis)) {
                tilted_moves = true;
                if (cutting) {
                    std::vector<Vec3> pts{to};
                    if (m.kind == MoveKind::Arc)
                        pts = arc_chords(prev, to, m.center, m.ccw, m.axis, res_mm * 0.25);
                    Vec3 a = prev;
                    for (const Vec3& b : pts) {
                        const double d = std::hypot(std::hypot(b.x - a.x, b.y - a.y), b.z - a.z);
                        const int n = std::max(1, (int)std::ceil(d / std::max(res_mm * 0.5, 1e-3)));
                        for (int k = 1; k <= n; ++k) {
                            const double f = (double)k / n;
                            const Vec3 ax{prev_axis.x + (m.axis.x - prev_axis.x) * f,
                                          prev_axis.y + (m.axis.y - prev_axis.y) * f,
                                          prev_axis.z + (m.axis.z - prev_axis.z) * f};
                            const Vec3 tip{a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f,
                                           a.z + (b.z - a.z) * f};
                            sweep.add({tip, tip, ax, tool, SweepKind::Tilted, false, tp_index});
                        }
                        a = b;
                    }
                }
                sweep.end_move();
                prev = to;
                prev_axis = m.axis;
                cross_frames();
                continue;
            }
            if (m.kind == MoveKind::Arc) {
                // sweep the TRUE arc (center+radius carried on the Move), not the chord:
                // a chord bows inside a convex arc and under-removes near the midpoint,
                // which false-negatives the gouge check on curved passes.
                double cx = m.center.x, cy = m.center.y;
                double rad = std::hypot(prev.x - cx, prev.y - cy);
                double a0 = std::atan2(prev.y - cy, prev.x - cx);
                double a1 = std::atan2(to.y - cy, to.x - cx);
                double da = a1 - a0;
                if (m.ccw) { if (da <= 1e-9) da += 2 * M_PI; }
                else       { if (da >= -1e-9) da -= 2 * M_PI; }
                double arclen = std::fabs(da) * rad;
                // sample ~2 points per grid cell so the arc's mid-bulge is captured
                int segs = std::max(2, (int)std::ceil(arclen / std::max(1e-6, res_mm * 0.5)));
                segs = std::min(segs, 1440);
                Vec3 a = prev;
                for (int k = 1; k <= segs; ++k) {
                    double f = (double)k / segs;
                    Vec3 b = (k == segs) ? to
                             : Vec3{cx + rad * std::cos(a0 + da * f),
                                    cy + rad * std::sin(a0 + da * f),
                                    prev.z + (to.z - prev.z) * f};
                    if (kind) sweep.add({a, b, m.axis, tool, *kind, check_holder, tp_index});
                    a = b;
                }
            } else {
                if (kind) sweep.add({prev, to, m.axis, tool, *kind, check_holder, tp_index});
            }
            sweep.end_move();
            prev = to;
            prev_axis = m.axis;
            (void)frame_from;
            cross_frames();
        }
    }
    sweep.flush();
    const int rapid_hits = sweep.rapid_hits(), holder_hits = sweep.holder_hits();
    // guarantee the last frame is the final remnant field (never exceeding the 64 cap)
    if (want_frames > 0 && res.frames.size() < 64) {
        if (res.frames.empty() || !field_z_equal(res.frames.back(), field) ||
            res.frame_times_s.back() < frame_total) {
            push_frame(frame_total > 0 ? frame_total : elapsed);
        }
    }
    double final_sum = field_sum();
    double removed = std::max(0.0, initial_sum - final_sum);

    res.stock_volume_mm3 = stock_vol;
    res.removed_volume_mm3 = removed;
    res.remaining_volume_mm3 = std::max(0.0, stock_vol - removed);
    res.rapid_collisions = rapid_hits;
    if (rapid_hits > 0) res.warnings.push_back("rapid move(s) pass through remaining stock");
    if (tilted_moves)
        res.warnings.push_back("tilted-tool (4/5-axis) moves are approximated as a ball-ended "
                               "capsule in the top-down stock field; undercuts, rapids and "
                               "holder contact are not checked for them");
    res.holder_collisions = holder_hits;
    if (holder_hits > 0) res.warnings.push_back("tool holder/shank collides with remaining stock");

    // gouge: remaining material below the part surface
    if (!has_part) {
        res.gouge_reason = "no part mesh supplied";
    } else if (!opt.check_gouge) {
        res.gouge_reason = "check_gouge disabled";
    } else {
        int gouges = 0;
        double maxg = 0;
        long compared = 0;
        struct Agg { int cells = 0; double depth = 0, x = 0, y = 0, z = 0, pz = 0; };
        std::vector<Agg> agg(toolpaths.size());
        // A node on a wall reads the top of it, so a tool that only touches the wall looks as if
        // it cut that deep. The tolerance therefore applies sideways too.
        std::vector<char> deep((size_t)nx * ny, 0);
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i)
                deep[(size_t)j * nx + i] =
                    field.raw(i, j) < part.height_at(flo.x + i * res_mm, flo.y + j * res_mm) - opt.gouge_tol;
        const std::vector<float> beside =
            lowest_beside(part_mesh, flo, res_mm, nx, ny, deep, opt.gouge_tol);
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                double x = flo.x + i * res_mm, y = flo.y + j * res_mm;
                double pz = part.height_at(x, y);
                if (pz < bottom - 1e5) continue;  // outside the part footprint
                ++compared;
                double fz = field.raw(i, j);
                const size_t cell = (size_t)j * nx + i;
                if (deep[cell] && fz < beside[cell] - opt.gouge_tol) {
                    ++gouges; maxg = std::max(maxg, pz - fz);
                    int by = cut_by[(size_t)j * nx + i];
                    if (by >= 0) {
                        Agg& a = agg[(size_t)by];
                        ++a.cells;
                        if (pz - fz > a.depth) { a.depth = pz - fz; a.x = x; a.y = y; a.z = fz; a.pz = pz; }
                    }
                }
            }
        res.gouges = gouges;
        res.max_gouge_mm = maxg;
        res.gouge_cells_compared = compared;
        res.gouge_evaluated = compared > 0;
        if (compared == 0)
            res.gouge_reason = "part surface and stock grid share no cells (part mesh outside the stock footprint / frame mismatch)";
        for (size_t k = 0; k < agg.size(); ++k)
            if (agg[k].cells > 0) {
                SimResult::GougeHit h;
                h.op_id = toolpaths[k].op_id; h.tool_number = toolpaths[k].tool_number;
                h.cells = agg[k].cells; h.max_depth_mm = agg[k].depth;
                h.x = agg[k].x; h.y = agg[k].y; h.z = agg[k].z; h.part_z = agg[k].pz;
                res.gouge_hits.push_back(std::move(h));
            }
        std::sort(res.gouge_hits.begin(), res.gouge_hits.end(),
                  [](const SimResult::GougeHit& a, const SimResult::GougeHit& b) {
                      return a.max_depth_mm > b.max_depth_mm;
                  });
        if (res.gouge_hits.size() > 20) res.gouge_hits.resize(20);
        if (gouges > 0) {
            res.warnings.push_back("toolpath gouges below the part surface");
            if (setup.wcs.origin.z != 0) {
                std::ostringstream why;
                why << "heights and geometry are in part coordinates (stock spans Z" << bottom
                    << "..Z" << top << "), not relative to the work origin at Z"
                    << setup.wcs.origin.z << "; the origin only shifts the posted program";
                res.warnings.push_back(why.str());
            }
        }
    }

    double machinable = std::max(1e-9, stock_vol);
    if (has_part) {
        // ideal removable = stock - part volume (approx part vol from its field over footprint)
        // keep simple: machined_fraction = removed / stock
    }
    res.machined_fraction = removed / machinable;

    // cycle time
    res.cycle_time_s = program_time_s(toolpaths, setup.machine, opt.spindle_dwell_s);

    res.remaining = std::move(field);
    return res;
}

json SimResult::to_json(bool include_field) const {
    json j{{"ok", ok}, {"error", error}, {"removed_volume_mm3", removed_volume_mm3},
           {"remaining_volume_mm3", remaining_volume_mm3}, {"stock_volume_mm3", stock_volume_mm3},
           {"machined_fraction", machined_fraction}, {"cycle_time_s", cycle_time_s},
           {"gouges", gouges}, {"max_gouge_mm", max_gouge_mm}, {"rapid_collisions", rapid_collisions},
           {"holder_collisions", holder_collisions}, {"warnings", warnings},
           {"stock_lineage_in", stock_lineage_in}, {"stock_lineage_out", stock_lineage_out}};
    j["gouge_evaluated"] = gouge_evaluated;
    j["gouge_reason"] = !gouge_evaluated && gouge_reason.empty()
        ? (error.empty() ? "gouge comparison was not performed" : error) : gouge_reason;
    j["gouge_cells_compared"] = gouge_cells_compared;
    j["gouge_hits"] = json::array();
    for (const auto& hit : gouge_hits) {
        j["gouge_hits"].push_back(json{{"op_id", hit.op_id}, {"tool_number", hit.tool_number},
            {"cells", hit.cells}, {"max_depth_mm", hit.max_depth_mm},
            {"position_mm", json::array({hit.x, hit.y, hit.z})}, {"part_z_mm", hit.part_z}});
    }
    if (include_field && remaining.nx() > 0) {
        json zs = json::array();
        for (int jj = 0; jj < remaining.ny(); ++jj)
            for (int ii = 0; ii < remaining.nx(); ++ii) zs.push_back(remaining.raw(ii, jj));
        j["field"] = json{{"nx", remaining.nx()}, {"ny", remaining.ny()}, {"res", remaining.res()},
                          {"lo", json::array({remaining.lo().x, remaining.lo().y})}, {"z", zs}};
    }
    frames_to_json(j);
    return j;
}

void SimResult::frames_to_json(json& j) const {
    if (frames.empty()) return;
    json arr = json::array();
    for (size_t k = 0; k < frames.size(); ++k) {
        const HeightField& f = frames[k];
        json zs = json::array();
        for (int jj = 0; jj < f.ny(); ++jj)
            for (int ii = 0; ii < f.nx(); ++ii) zs.push_back(f.raw(ii, jj));
        arr.push_back(json{{"t_s", frame_times_s[k]},
                           {"field", json{{"nx", f.nx()}, {"ny", f.ny()}, {"res", f.res()},
                                          {"lo", json::array({f.lo().x, f.lo().y})}, {"z", zs}}}});
    }
    j["frames"] = arr;
    if (frames_clamped) j["frames_clamped"] = true;
}

}  // namespace cam
}  // namespace chudware
