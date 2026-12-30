// core/cam/op_3d.cpp — 3D milling generators: parallel raster, Z-level
// contour, waterline pocket roughing, adaptive clearing, scallop, pencil,
// radial, and spiral finish. The finishing ops drape onto OpenCAMLib's exact
// drop-cutter / waterline (ocl_bridge.h) when the build links it, and onto the
// sampled HeightField otherwise (the WASM build); roughing and pencil use the
// HeightField / mesh-section substrate from heightfield.{h,cpp}. OCCT-free.
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "cam/heightfield.h"
#include "cam/ocl_bridge.h"
#include "cam/op_common.h"
#include "util/thread_pool.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace chudware {
namespace cam {

namespace {

// ── shared local helpers ──────────────────────────────────────────────────────

PathBuilder make_builder(const Operation& op) {
    return PathBuilder(op.heights, op.feed, op.plunge, 5000.0);
}

// Choose a heightfield resolution appropriate for the op quality requirements.
double hf_res_for(double stepover, double tol) {
    double r = std::min(stepover * 0.25, tol * 4.0);
    return std::max(0.1, std::min(r, 1.0));
}

// Build a rectangular Region from the mesh XY bounding box.
Region mesh_bbox_region(const TriMesh& mesh) {
    if (mesh.verts.empty()) return {};
    double xmin = mesh.verts[0].x, xmax = xmin;
    double ymin = mesh.verts[0].y, ymax = ymin;
    for (auto& v : mesh.verts) {
        if (v.x < xmin) xmin = v.x;  if (v.x > xmax) xmax = v.x;
        if (v.y < ymin) ymin = v.y;  if (v.y > ymax) ymax = v.y;
    }
    Region r;
    r.outer = {{xmin, ymin}, {xmax, ymin}, {xmax, ymax}, {xmin, ymax}};
    return r;
}

// Corner radius the height field models for a tool: a ball is all corner, whatever
// corner_radius says (generated tools often leave it 0).
double hf_corner(const Tool& t) {
    double r = t.effective_radius();
    if (t.type == ToolType::EndmillBall) return r;
    return std::clamp(t.corner_radius, 0.0, r);
}

// The cutter-location surface the finishing ops drape their 2D patterns onto: the
// tool's tip Z wherever it rests on the part, with the op's stock_to_leave kept off
// the surface. Exact (OpenCAMLib) when built in and the tool has a cutter shape there;
// else the sampled height field at `hf_res`.
class DropSurface {
public:
    DropSurface(const TriMesh& mesh, const Operation& op, const Tool& tool, double hf_res)
        : floor_(op.heights.bottom), tol_(op.tolerance > 0.0 ? op.tolerance : 0.01),
          stl_(std::max(0.0, op.stock_to_leave)) {
        r_ = tool.effective_radius();
        ocl_ = OclSurface::make(mesh, tool, stl_);
        if (ocl_) {
            // Exact contacts: sample coarsely and let drop_path refine where the
            // straight moves would leave the surface by more than the tolerance.
            step_ = std::clamp(r_ * 0.25, std::max(tol_, 0.05), 0.5);
            lo_ = {1e300, 1e300};
            hi_ = {-1e300, -1e300};
            for (const Vec3& v : mesh.verts) {
                lo_ = {std::min(lo_.x, v.x), std::min(lo_.y, v.y)};
                hi_ = {std::max(hi_.x, v.x), std::max(hi_.y, v.y)};
            }
            lo_ = {lo_.x - r_, lo_.y - r_};
            hi_ = {hi_.x + r_, hi_.y + r_};
        } else {
            hf_ = HeightField::from_mesh(mesh, hf_res, r_, floor_);
            cr_ = hf_corner(tool);
            step_ = std::max(hf_res, tol_);
            lo_ = hf_.lo();
            hi_ = hf_.hi();
        }
    }
    double floor() const { return floor_; }
    Vec2 lo() const { return lo_; }
    Vec2 hi() const { return hi_; }
    // XY spacing to generate pattern points at (refinement adds more where needed).
    double step() const { return step_; }
    bool inside(double x, double y) const {
        return x >= lo_.x && x <= hi_.x && y >= lo_.y && y <= hi_.y;
    }
    // Tip points along the path, starting at path[0] (and back to it when closed).
    std::vector<Vec3> drape(const Path2& path, bool closed = false) const {
        if (ocl_) return ocl_->drop_path(path, floor_, step_, tol_, closed);
        std::vector<Vec3> out;
        if (path.empty()) return out;
        out.push_back({path[0].x, path[0].y, hf_drop(path[0].x, path[0].y)});
        size_t n = path.size(), limit = closed ? n + 1 : n;
        Vec2 prev = path[0];
        for (size_t si = 1; si < limit; ++si) {
            Vec2 cur = (si < n) ? path[si] : path[0];
            double seg = std::hypot(cur.x - prev.x, cur.y - prev.y);
            int steps = std::max(1, (int)std::ceil(seg / step_));
            for (int k = 1; k <= steps; ++k) {
                double t = (double)k / steps;
                double x = prev.x + t * (cur.x - prev.x);
                double y = prev.y + t * (cur.y - prev.y);
                out.push_back({x, y, hf_drop(x, y)});
            }
            prev = cur;
        }
        return out;
    }
    // Every path draped, side by side. A few long ones go one by one, each on all cores.
    std::vector<std::vector<Vec3>> drape_all(const std::vector<Path2>& paths, bool closed = false) const {
        std::vector<std::vector<Vec3>> out(paths.size());
        const auto one = [&](int i) { out[i] = drape(paths[i], closed); };
        const int n = static_cast<int>(paths.size());
        if (n < 8)
            for (int i = 0; i < n; ++i) one(i);
        else
            pool::shared().parallel_for(n, one);
        return out;
    }

private:
    // A tool grown by stock_to_leave, dropped, then raised by it: the same allowance
    // OpenCAMLib keeps with its offset cutter.
    double hf_drop(double x, double y) const {
        double z = hf_.drop_tool(x, y, r_ + stl_, cr_ + stl_);
        return z <= hf_.floor() ? z : z + stl_;
    }
    std::unique_ptr<OclSurface> ocl_;
    HeightField hf_;
    double floor_, tol_, stl_;
    double r_ = 0, cr_ = 0, step_ = 0.1;
    Vec2 lo_{0, 0}, hi_{0, 0};
};

// Distance from `cen` to the farthest corner of the surface's XY bounds — the maximum
// radius for radial / spiral ops.
double max_corner_dist(const DropSurface& s, const Vec2& cen) {
    Vec2 lo = s.lo(), hi = s.hi();
    auto d2 = [&](double cx, double cy) {
        double dx = cx - cen.x, dy = cy - cen.y;
        return dx * dx + dy * dy;
    };
    return std::sqrt(std::max({d2(lo.x, lo.y), d2(hi.x, lo.y),
                               d2(hi.x, hi.y), d2(lo.x, hi.y)}));
}

// Feed through the draped points; the caller positioned the tool at pts[0].
void feed_points(PathBuilder& pb, const std::vector<Vec3>& pts) {
    for (size_t i = 1; i < pts.size(); ++i) pb.feed_to(pts[i]);
}

// Rapid to clearance, position XY over the first path point, plunge onto the
// surface, follow the draped points, and retract.
void cut_draped(PathBuilder& pb, const std::vector<Vec3>& pts) {
    if (pts.empty()) return;
    pb.rapid_to_clearance();
    pb.rapid_xy({pts[0].x, pts[0].y});
    pb.plunge_to(pts[0].z);
    feed_points(pb, pts);
    pb.rapid_to_clearance();
}

// ── roughing: what is stock and what is part at each depth ───────────────────

// Regions covered by a slice: its loops nest (outline, hole, island in the hole, ...).
std::vector<Region> slice_regions(const std::vector<Path2>& loops) {
    std::vector<Region> each;
    for (const Path2& loop : loops)
        if (loop.size() >= 3) { Region r; r.outer = geo::ensure_ccw(loop); each.push_back(r); }
    if (each.empty()) return each;
    return geo::boolean_op(geo::ClipOp::Union, each, {}, /*even_odd=*/true);
}

// Whether the mesh is wound around material (a part), not around air (a bare cavity surface).
bool encloses_material(const TriMesh& mesh) {
    const Region box = mesh_bbox_region(mesh);
    const Vec2 c{(box.outer[0].x + box.outer[2].x) * 0.5, (box.outer[0].y + box.outer[2].y) * 0.5};
    double flux = 0;   // sideways outward flux of (p - c)
    for (const auto& t : mesh.tris) {
        const Vec3 &p = mesh.verts[t[0]], &q = mesh.verts[t[1]], &r = mesh.verts[t[2]];
        const double nx = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y);
        const double ny = (q.z - p.z) * (r.x - p.x) - (q.x - p.x) * (r.z - p.z);
        flux += nx * ((p.x + q.x + r.x) / 3 - c.x) + ny * ((p.y + q.y + r.y) / 3 - c.y);
    }
    return flux >= 0;
}

// Seen from above, the stock at this setup; the part's own box when the stock has no size.
Region stock_outline(const Stock& stock, const TriMesh& mesh) {
    Vec3 lo, hi;
    if (!stock_bounds(stock, lo, hi) || hi.x <= lo.x || hi.y <= lo.y) return mesh_bbox_region(mesh);
    Region r;
    if (stock.type == StockType::Cylinder) {
        for (int i = 0; i < 90; ++i) {
            const double a = 2 * M_PI * i / 90;
            r.outer.push_back({stock.base.x + stock.radius * std::cos(a), stock.base.y + stock.radius * std::sin(a)});
        }
    } else {
        r.outer = {{lo.x, lo.y}, {hi.x, lo.y}, {hi.x, hi.y}, {lo.x, hi.y}};
    }
    return r;
}

// Also stop at the part's own flat faces, or up to a stepdown of stock is left on them.
void add_flat_levels(std::vector<double>& levels, const TriMesh& mesh, double top, double leave,
                     double min_area) {
    if (levels.empty()) return;
    std::map<long long, double> flats;   // Z in 0.001 mm -> area facing up
    for (const auto& t : mesh.tris) {
        const Vec3 &p = mesh.verts[t[0]], &q = mesh.verts[t[1]], &r = mesh.verts[t[2]];
        const double nz = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
        if (nz > 0 && std::max({p.z, q.z, r.z}) - std::min({p.z, q.z, r.z}) < 1e-6)
            flats[std::llround(p.z * 1000)] += nz / 2;
    }
    const double bottom = levels.back();
    for (const auto& [mz, area] : flats) {
        const double z = mz / 1000.0 + leave;
        if (area < min_area || z >= top - 0.01 || z <= bottom + 0.01) continue;
        if (std::none_of(levels.begin(), levels.end(), [&](double l) { return std::fabs(l - z) < 0.01; }))
            levels.push_back(z);
    }
    std::sort(levels.begin(), levels.end(), std::greater<double>());
}

struct Box {
    Vec2 lo{1e300, 1e300}, hi{-1e300, -1e300};
    bool meets(const Box& o) const {
        return lo.x <= o.hi.x && o.lo.x <= hi.x && lo.y <= o.hi.y && o.lo.y <= hi.y;
    }
};

Box box_of(const Region& r) {
    Box b;
    for (const Vec2& p : r.outer) {
        b.lo = {std::min(b.lo.x, p.x), std::min(b.lo.y, p.y)};
        b.hi = {std::max(b.hi.x, p.x), std::max(b.hi.y, p.y)};
    }
    return b;
}

// Z-level roughing: at every depth, clear the stock that is not part and not under it, as a
// one-level 2D pocket cut by `clear` (gen_pocket2d or gen_adaptive2d).
GenResult rough_levels(Operation op, const OpContext& ctx, const char* name,
                       GenResult (*clear)(const Operation&, const OpContext&)) {
    GenResult res;
    const TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) { res.ok = false; res.error = std::string(name) + ": no mesh"; return res; }
    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    const double r = ctx.tool.effective_radius();
    auto levels = depth_levels(op.heights.top, op.heights.bottom, op.stepdown, op.stock_to_leave_axial);
    const bool part = encloses_material(mesh);
    if (part) add_flat_levels(levels, mesh, op.heights.top, op.stock_to_leave_axial, M_PI * r * r);
    const Region outline = stock_outline(ctx.stock, mesh);
    // The cutter may run past the stock edge, so the edge itself is cut clean.
    const std::vector<Region> stock = geo::offset_region(outline, 2 * r);

    Operation layer = op;
    layer.geometry = json::object();  // each level brings its own, not the mesh
    layer.stock_to_leave_axial = 0;   // already in the levels
    std::vector<Region> shadow;       // the part, seen from above, down to this depth
    double top = op.heights.top;
    // Slices between the levels catch a bulge that no level passes through. A hair
    // above each plane: a shelf exactly at the cutting depth is not in the way.
    constexpr int kSlices = 4;
    std::vector<std::vector<Region>> slices(part ? levels.size() * kSlices : 0);
    pool::shared().parallel_for(static_cast<int>(slices.size()), [&](int i) {
        const double z = levels[i / kSlices], above = i < kSlices ? op.heights.top : levels[i / kSlices - 1];
        const double plane = above + (z - above) * (i % kSlices + 1) / kSlices + 1e-3;
        slices[i] = slice_regions(waterline_sections(mesh, {plane}, op.tolerance).front());
    });
    std::vector<Operation> layers;           // each level as its own pocket
    std::vector<std::vector<Region>> areas;  // and what is open there
    for (size_t level = 0; level < levels.size(); ++level) {
        const double z = levels[level];
        std::vector<Region> open;
        if (part) {
            for (int k = 0; k < kSlices; ++k)
                shadow = geo::boolean_op(geo::ClipOp::Union, shadow, slices[level * kSlices + k]);
            open = geo::boolean_op(geo::ClipOp::Difference, stock, shadow);
            // Skip what holds no more than the allowance (0.1 mm for a mesh's own error): that is air.
            std::vector<Region> metal;
            for (const Region& left : geo::boolean_op(geo::ClipOp::Difference, {outline}, shadow))
                for (Region& core : geo::offset_region(left, -(op.stock_to_leave / 2 + 0.05)))
                    metal.push_back(std::move(core));
            std::vector<Box> metal_box;
            for (const Region& m : metal) metal_box.push_back(box_of(m));
            open.erase(std::remove_if(open.begin(), open.end(), [&](const Region& o) {
                const Box box = box_of(o);
                for (size_t m = 0; m < metal.size(); ++m)
                    if (box.meets(metal_box[m]) &&
                        !geo::boolean_op(geo::ClipOp::Intersection, {o}, {metal[m]}).empty())
                        return false;
                return true;
            }), open.end());
        } else {
            open = slice_regions(waterline_sections(mesh, {z}, op.tolerance).front());
        }
        layer.heights.top = top;
        layer.heights.bottom = z;
        top = z;
        layers.push_back(layer);
        areas.push_back(std::move(open));
    }
    std::vector<GenResult> cuts(layers.size());
    pool::shared().parallel_for(static_cast<int>(layers.size()), [&](int i) {
        json regions = json::array();
        for (const Region& a : areas[i])
            if (!geo::machinable_region(a, r, op.stock_to_leave).empty()) regions.push_back(to_json(a));
        if (regions.empty()) return;
        layers[i].geometry = json{{"regions", regions}};
        cuts[i] = clear(layers[i], ctx);
    });
    for (const GenResult& cut : cuts) {
        if (!cut.ok) return cut;
        for (const std::string& w : cut.warnings)
            if (std::find(res.warnings.begin(), res.warnings.end(), w) == res.warnings.end())
                res.warnings.push_back(w);
        res.path.moves.insert(res.path.moves.end(), cut.path.moves.begin(), cut.path.moves.end());
    }
    if (res.path.moves.empty()) {
        res.ok = false;
        res.error = std::string(name) + ": nothing to clear; the stock is no larger than the part here, "
                    "or the cutter is too wide for the gaps";
        return res;
    }
    res.path.op_id = op.id;
    res.path.tool_number = ctx.tool.number;
    res.path.update_stats(ctx.machine);
    return res;
}

}  // namespace

// ─────────────────────────────────────── parallel (raster) 3D finish ──
GenResult gen_parallel3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "parallel3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double stepover = op.stepover > 0.0 ? op.stepover : tool_r * 0.7;
    double tol      = op.tolerance > 0.0 ? op.tolerance : 0.01;
    DropSurface surf(mesh, op, ctx.tool, hf_res_for(stepover, tol));

    std::vector<Region> regs = op_regions(op);
    if (regs.empty()) regs.push_back(mesh_bbox_region(mesh));

    auto strokes = geo::raster_fill(regs, stepover, op.angle,
                                    op.pattern != CutPattern::OneWay);
    if (strokes.empty()) {
        res.ok = false; res.error = "parallel3d: no raster strokes"; return res;
    }

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    strokes.erase(std::remove_if(strokes.begin(), strokes.end(), [](const Path2& s) { return s.empty(); }),
                  strokes.end());
    // Each stroke and, where the next one starts close by, the link that leads to it.
    std::vector<Path2> links(strokes.size());
    for (size_t i = 1; i < strokes.size(); ++i) {
        const Vec2 from = strokes[i - 1].back(), to = strokes[i].front();
        if (std::hypot(to.x - from.x, to.y - from.y) <= stepover * 2.5) links[i] = {from, to};
    }
    const auto draped = surf.drape_all(strokes), linked = surf.drape_all(links);
    for (size_t i = 0; i < strokes.size(); ++i) {
        const std::vector<Vec3>& pts = draped[i];
        const Vec2 start = strokes[i].front();
        if (links[i].empty()) {
            // Full retract + reposition between non-adjacent strokes.
            pb.rapid_to_clearance();
            pb.rapid_xy(start);
            pb.plunge_to(pts[0].z);
        } else {
            // Zigzag link: follow the surface across the stepover gap.
            feed_points(pb, linked[i]);
        }
        feed_points(pb, pts);
    }
    pb.rapid_to_clearance();

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ──────────────────────────────── Z-level (waterline) contour finish ──
GenResult gen_contour3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "contour3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double stepdown = op.stepdown > 0.0 ? op.stepdown
                                        : std::fabs(op.heights.top - op.heights.bottom);
    if (stepdown <= 0.0) stepdown = 1.0;

    if (!valid_depth_levels(op.heights.top, op.heights.bottom, op.stock_to_leave_axial)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels   = depth_levels(op.heights.top, op.heights.bottom, stepdown,
                                 op.stock_to_leave_axial);

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    bool climb = op.direction == CutDirection::Climb;
    // Exact: OpenCAMLib's waterline gives the closed loops the tool tip follows at each
    // Z while touching the part, for any cutter shape (a ball rides higher on a slope
    // than its flat-tool offset would put it).
    if (auto ocl = OclSurface::make(mesh, ctx.tool, std::max(0.0, op.stock_to_leave))) {
        double sampling = std::clamp(tool_r * 0.1, 0.05, 0.5);
        struct Loop { Path2 points; bool material_inside; };
        std::vector<std::vector<Loop>> at(levels.size());
        pool::shared().parallel_for(static_cast<int>(levels.size()), [&](int level) {
            const std::vector<Path2> loops = ocl->waterline(levels[level], sampling);
            for (size_t i = 0; i < loops.size(); ++i) {
                // Nested an even number of times: the loop goes around material.
                int depth = 0;
                for (size_t j = 0; j < loops.size(); ++j)
                    if (j != i && geo::loop_in_polygon(loops[i], loops[j])) ++depth;
                const bool material_inside = depth % 2 == 0;
                at[level].push_back({geo::orient_for_cut(loops[i], material_inside, climb, op.spindle_dir),
                                     material_inside});
            }
        });
        for (size_t level = 0; level < levels.size(); ++level) {
            const double z = levels[level];
            for (const auto& [oriented, material_inside] : at[level]) {
                pb.cut_loop(oriented, z, geo::fit_lead(op.lead_in, oriented, material_inside),
                            geo::fit_lead(op.lead_out, oriented, material_inside),
                            geo::away_is_left(oriented, material_inside),
                            0, 0.0, 0.0, op.heights.top);
            }
        }
        res.path = pb.take(ctx.tool.number, ctx.machine);
        res.path.op_id = op.id;
        return res;
    }

    auto sections = waterline_sections(mesh, levels, op.tolerance);
    for (size_t li = 0; li < levels.size(); ++li) {
        double z = levels[li];
        for (const Path2& loop : sections[li]) {
            if (loop.size() < 3) continue;
            // Offset the waterline boundary outward by tool_r so the tool edge
            // just grazes the material silhouette at this Z level.
            Region reg;
            reg.outer = geo::ensure_ccw(loop);
            auto offs = geo::offset_region(reg, tool_r + op.stock_to_leave);
            for (auto& o : offs) {
                if (o.outer.size() < 3) continue;
                // The material silhouette lies inside the grown loop.
                Path2 oriented = geo::orient_for_cut(o.outer, true, climb, op.spindle_dir);
                pb.cut_loop(oriented, z, op.lead_in, op.lead_out,
                            geo::away_is_left(oriented, true),
                            0, 0.0, 0.0, op.heights.top);
            }
        }
    }

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ──────────────────────────────────── waterline pocket roughing ──
GenResult gen_pocket3d(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    const double tool_r = ctx.tool.effective_radius();
    if (op.stepover <= 0) op.stepover = tool_r * 0.8;
    if (op.stepdown <= 0) op.stepdown = tool_r;
    return rough_levels(op, ctx, "pocket3d", gen_pocket2d);
}

// ─────────────────────────────── adaptive-clearing (engagement-limited) ──
GenResult gen_adaptive_clear3d(const Operation& opIn, const OpContext& ctx) {
    Operation op = resolved_op(opIn, ctx);
    const double tool_r = ctx.tool.effective_radius();
    // Engagement-limited: a small fraction of the tool radius (30 % vs. 80 % for pocket3d).
    if (op.stepover <= 0) op.stepover = tool_r * 0.3;
    if (op.stepdown <= 0) op.stepdown = tool_r * 0.5;
    return rough_levels(op, ctx, "adaptive_clear3d", gen_adaptive2d);
}

// ──────────────────────────────────── constant-stepover scallop finish ──
GenResult gen_scallop3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "scallop3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double stepover = op.stepover > 0.0 ? op.stepover : tool_r * 0.5;
    double tol      = op.tolerance > 0.0 ? op.tolerance : 0.01;
    DropSurface surf(mesh, op, ctx.tool, hf_res_for(stepover, tol));

    std::vector<Region> regs = op_regions(op);
    if (regs.empty()) regs.push_back(mesh_bbox_region(mesh));

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    // Offset the region boundary inward by stepover repeatedly until it
    // collapses, draping each closed loop onto the surface.
    std::vector<Path2> loops;
    std::vector<Region> current = regs;
    while (!current.empty()) {
        for (auto& reg : current) {
            if (reg.outer.size() < 3) continue;
            Path2 loop = geo::resample_max_seg(geo::ensure_ccw(reg.outer), surf.step());
            if (loop.size() < 3) continue;
            loops.push_back(std::move(loop));
        }
        current = geo::offset_regions(current, -stepover);
    }
    for (const auto& pts : surf.drape_all(loops, /*closed=*/true)) cut_draped(pb, pts);

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ─────────────────────────────────────── pencil (corner/edge) pass ──
//
// Strategy: scan the heightfield for nodes where the slope is high (≥ ~30°).
// Those nodes identify steep walls and silhouette edges — exactly the
// surfaces the pencil pass is meant to clean up.  Emit scanline-ordered
// 3D feed segments draped at the drop-tool height.
GenResult gen_pencil3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "pencil3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double corner_r = hf_corner(ctx.tool);
    double tol      = op.tolerance > 0.0 ? op.tolerance : 0.01;
    double hfres    = std::max(0.1, std::min(tool_r * 0.4, tol * 4.0));

    HeightField hf = HeightField::from_mesh(mesh, hfres, tool_r, op.heights.bottom);

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    double floor_z = hf.floor();
    // Slope threshold ~30° (tangent ≈ 0.58) — catches both box vertical edges
    // and dome perimeter regions where the pencil tool contacts two faces.
    const double slope_thr = 0.5;

    for (int j = 1; j < hf.ny() - 1; ++j) {
        bool in_pass = false;
        for (int i = 1; i < hf.nx() - 1; ++i) {
            double h00 = hf.raw(i,     j    );
            double hp  = hf.raw(i + 1, j    );
            double hm  = hf.raw(i - 1, j    );
            double hup = hf.raw(i,     j + 1);
            double hdn = hf.raw(i,     j - 1);

            bool on_surf = h00 > floor_z + 1e-6;
            // Central-difference slope magnitude in X and Y.
            double sx = std::fabs(hp - hm) / (2.0 * hfres);
            double sy = std::fabs(hup - hdn) / (2.0 * hfres);
            bool steep = on_surf && (sx > slope_thr || sy > slope_thr);

            if (steep) {
                double x = hf.lo().x + i * hfres;
                double y = hf.lo().y + j * hfres;
                double z = hf.drop_tool(x, y, tool_r, corner_r);
                if (!in_pass) {
                    pb.rapid_to_clearance();
                    pb.rapid_xy({x, y});
                    pb.plunge_to(z);
                    in_pass = true;
                } else {
                    pb.feed_to({x, y, z});
                }
            } else if (in_pass) {
                pb.rapid_to_clearance();
                in_pass = false;
            }
        }
        if (in_pass) pb.rapid_to_clearance();
    }

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ──────────────────────────── radial finish (lines from region centroid) ──
GenResult gen_radial3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "radial3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double stepover = op.stepover > 0.0 ? op.stepover : tool_r * 0.5;
    double tol      = op.tolerance > 0.0 ? op.tolerance : 0.01;
    DropSurface surf(mesh, op, ctx.tool, hf_res_for(stepover, tol));

    std::vector<Region> regs = op_regions(op);
    Region region = regs.empty() ? mesh_bbox_region(mesh) : regs[0];
    Vec2 center = region_centroid(region);

    double max_r = max_corner_dist(surf, center);
    if (max_r < 1e-6) {
        res.ok = false; res.error = "radial3d: degenerate region"; return res;
    }

    // Angular step: arc length at the mean radius equals one stepover.
    double mean_r = max_r * 0.5;
    double da = (mean_r > 1e-6) ? stepover / mean_r : M_PI / 8.0;
    da = std::min(da, M_PI / 4.0);  // at most 8 spokes per quadrant

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    std::vector<Path2> spokes;
    for (double theta = 0.0; theta < 2.0 * M_PI; theta += da) {
        double dx = std::cos(theta), dy = std::sin(theta);
        // The spoke from the centre to where it leaves the surface bounds.
        double reach = max_r;
        Vec2 lo = surf.lo(), hi = surf.hi();
        if (dx > 1e-12) reach = std::min(reach, (hi.x - center.x) / dx);
        if (dx < -1e-12) reach = std::min(reach, (lo.x - center.x) / dx);
        if (dy > 1e-12) reach = std::min(reach, (hi.y - center.y) / dy);
        if (dy < -1e-12) reach = std::min(reach, (lo.y - center.y) / dy);
        if (reach <= 0.0 || !surf.inside(center.x, center.y)) continue;
        spokes.push_back({center, {center.x + reach * dx, center.y + reach * dy}});
    }
    for (const std::vector<Vec3>& pts : surf.drape_all(spokes)) {
        bool in_cut = false;
        for (size_t k = 0; k < pts.size(); ++k) {
            const Vec3& p = pts[k];
            // Skip points that landed at floor (no material).
            if (p.z <= surf.floor() + 1e-6 && k > 0) {
                if (in_cut) { pb.rapid_to_clearance(); in_cut = false; }
                continue;
            }
            if (!in_cut) {
                pb.rapid_to_clearance();
                pb.rapid_xy({p.x, p.y});
                pb.plunge_to(p.z);
                in_cut = true;
            } else {
                pb.feed_to(p);
            }
        }
        if (in_cut) pb.rapid_to_clearance();
    }

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

// ──────────────────────────────── Archimedean spiral finish ──
//
// r(θ) = stepover · θ / (2π), so radial advance equals stepover per full turn.
// Arc-length step ≈ samp: dθ = samp / max(r, samp).
GenResult gen_spiral_finish3d(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);

    TriMesh mesh = op_mesh(op);
    if (mesh.verts.empty()) {
        res.ok = false; res.error = "spiral_finish3d: no mesh"; return res;
    }

    double tool_r   = ctx.tool.effective_radius();
    double stepover = op.stepover > 0.0 ? op.stepover : tool_r * 0.5;
    double tol      = op.tolerance > 0.0 ? op.tolerance : 0.01;
    DropSurface surf(mesh, op, ctx.tool, hf_res_for(stepover, tol));

    std::vector<Region> regs = op_regions(op);
    Region region = regs.empty() ? mesh_bbox_region(mesh) : regs[0];
    Vec2 center = region_centroid(region);

    double max_r = max_corner_dist(surf, center);
    if (max_r < 1e-6) {
        res.ok = false; res.error = "spiral_finish3d: degenerate region"; return res;
    }

    PathBuilder pb = make_builder(op);
    pb.set_spindle((int)std::lround(op.rpm));

    // The spiral in XY from the centre; points outside the surface bounds are
    // skipped (no gouge risk), then the whole spiral is draped in one pass.
    double samp     = surf.step();
    Path2 spiral{center};
    double theta    = 0.0;
    double spiral_r = 0.0;
    while (spiral_r < max_r) {
        // Variable angular step so arc length ≈ samp regardless of radius.
        double dt = samp / std::max(spiral_r, samp);
        theta    += dt;
        spiral_r  = stepover * theta / (2.0 * M_PI);
        double x  = center.x + spiral_r * std::cos(theta);
        double y  = center.y + spiral_r * std::sin(theta);
        if (surf.inside(x, y)) spiral.push_back({x, y});
    }
    cut_draped(pb, surf.drape(spiral));

    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

}  // namespace cam
}  // namespace chudware
