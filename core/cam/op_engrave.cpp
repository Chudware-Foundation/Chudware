// core/cam/op_engrave.cpp — engraving / tracing along open or closed curves.
// For a V-bit the cut depth derives from the requested groove width and the tool
// included angle; otherwise it follows the curve at the operation depth. With
// `vcarve` a V-bit carves closed regions instead: it follows their medial axis
// (medial_axis.h), at each point as deep as the local width lets the cone touch both
// walls, so corners come out sharp and wide strokes deep.
#define _USE_MATH_DEFINES  // MSVC needs this before <cmath> for M_PI (mirrors geom/plane.cpp)
#include <algorithm>
#include <cmath>

#include "cam/medial_axis.h"
#include "cam/op_common.h"

namespace chudware {
namespace cam {

namespace {

GenResult gen_vcarve(const Operation& op, const OpContext& ctx) {
    GenResult res;
    const Tool& tool = ctx.tool;
    if (tool.type != ToolType::VBit || tool.tip_angle <= 0 || tool.tip_angle >= 180) {
        res.ok = false; res.error = "engrave: vcarve needs a vbit tool with a tip_angle"; return res;
    }
    std::vector<Region> regs = op_regions(op);
    if (regs.empty()) { res.ok = false; res.error = "engrave: vcarve needs regions"; return res; }
    const double tan_half = std::tan(tool.tip_angle * 0.5 * M_PI / 180.0);
    // Deepest cut: the full cone, or the op's floor if that is shallower.
    const double reach = tool.effective_radius() / tan_half;
    const double cap = std::min(reach, op.heights.top - op.heights.bottom);
    if (!(cap > 0)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    std::vector<double> levels = op.stepdown > 0
        ? depth_levels(op.heights.top, op.heights.top - cap, op.stepdown, 0.0)
        : std::vector<double>{op.heights.top - cap};
    const double step = std::clamp(tool.diameter * 0.02, 0.02, 0.25);

    std::vector<MedialBranch> chains;
    for (const Region& reg : regs) {
        auto c = chain_branches(medial_axis(reg, step), 1e-6);
        chains.insert(chains.end(), c.begin(), c.end());
    }
    if (chains.empty()) { res.ok = false; res.error = "engrave: vcarve found no medial axis"; return res; }
    bool too_wide = false;
    for (const auto& c : chains)
        for (double r : c.radius) too_wide = too_wide || r / tan_half > cap + 1e-6;
    if (too_wide)
        res.warnings.push_back("engrave: vcarve areas wider than the cut can reach are left at the "
                               "depth limit; clear their floors with pocket2d");

    PathBuilder pb(op.heights, op.feed, op.plunge, std::max(ctx.machine.rapid_xy, 1000.0));
    pb.set_spindle((int)std::lround(op.rpm));
    for (double level : levels) {
        for (const auto& c : chains) {
            if (c.points.size() < 2) continue;
            auto z_at = [&](size_t i) {
                return std::max(op.heights.top - c.radius[i] / tan_half, level);
            };
            pb.rapid_to_clearance();
            pb.rapid_xy(c.points[0]);
            pb.plunge_to(z_at(0));
            for (size_t i = 1; i < c.points.size(); ++i)
                pb.feed_to({c.points[i].x, c.points[i].y, z_at(i)});
        }
        pb.rapid_to_clearance();
    }
    res.path = pb.take(tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

}  // namespace

GenResult gen_engrave(const Operation& opIn, const OpContext& ctx) {
    GenResult res;
    Operation op = resolved_op(opIn, ctx);
    const json vc = op.extra.is_object() ? op.extra.value("vcarve", json(false)) : json(false);
    if ((vc.is_boolean() && vc.get<bool>()) || (vc.is_number() && vc.get<double>() != 0))
        return gen_vcarve(op, ctx);
    std::vector<Path2> curves = op_contours(op);
    for (auto& rg : op_regions(op)) {
        curves.push_back(rg.outer);
        for (auto& h : rg.holes) curves.push_back(h);
    }
    if (curves.empty()) { res.ok = false; res.error = "engrave: no curves"; return res; }

    // depth: explicit, else from V-bit width (depth = (width/2)/tan(half-angle))
    double z = op.heights.bottom;
    double width = op_num(op, "width", 0.0);
    if (width > 0 && ctx.tool.type == ToolType::VBit && ctx.tool.tip_angle > 0) {
        double half = ctx.tool.tip_angle * 0.5 * M_PI / 180.0;
        double d = (width * 0.5) / std::tan(half);
        z = op.heights.top - d;
    }
    if (!valid_depth_levels(op.heights.top, z, 0.0)) {
        res.ok = false; res.error = "depth_levels: final depth must be below top"; return res;
    }
    auto levels = depth_levels(op.heights.top, z, op.stepdown, 0.0);

    PathBuilder pb(op.heights, op.feed, op.plunge, std::max(ctx.machine.rapid_xy, 1000.0));
    pb.set_spindle((int)std::lround(op.rpm));
    for (const Path2& c : curves) {
        if (c.size() < 2) continue;
        bool closed = std::hypot(c.front().x - c.back().x, c.front().y - c.back().y) < 1e-6;
        for (double lz : levels) {
            pb.rapid_xy(c.front());
            pb.plunge_to(lz);
            for (size_t i = 1; i < c.size(); ++i) pb.feed_to(c[i], lz);
            if (closed && c.size() > 2) pb.feed_to(c.front(), lz);
            pb.rapid_to_clearance();
        }
    }
    res.path = pb.take(ctx.tool.number, ctx.machine);
    res.path.op_id = op.id;
    return res;
}

}  // namespace cam
}  // namespace chudware
