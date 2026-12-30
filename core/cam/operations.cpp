// core/cam/operations.cpp — the generate() dispatch over operation types. Each
// op type routes to its generator (op_*.cpp). The dispatch grows per CAM wave;
// types not yet wired in this build return a clear, non-throwing error envelope
// (never call an undefined generator).
#include "cam/operations.h"

#include <stdexcept>

#include "cam/kinematics.h"
#include "cam/op_common.h"

namespace chudware {
namespace cam {

static GenResult generate_type(const Operation& op, const OpContext& ctx) {
    if (op.suppressed) {
        GenResult r;
        r.ok = true;
        r.path.op_id = op.id;
        r.warnings.push_back("operation suppressed");
        return r;
    }
    // Feeds/speeds come from the setup material's cutting data. An unknown material is
    // refused here rather than machined with another material's numbers.
    if (op.type != OpType::Probe && !CuttingDB::builtin().find(ctx.material_id)) {
        GenResult r;
        r.ok = false;
        std::string ids;
        for (const auto& id : CuttingDB::builtin().material_ids()) ids += (ids.empty() ? "" : ", ") + id;
        r.error = "no cutting data for material '" + ctx.material_id +
                  "'; set the setup stock material to one of: " + ids;
        return r;
    }
    // 3+2: a work plane that tilts the tool axis (turning frames are XZ, not tilts)
    if (op.wcs && !axis_is_vertical(op.wcs->z_dir) && ctx.machine.kind != MachineKind::Lathe &&
        op.type != OpType::RotaryWrap && op.type != OpType::Rotary4 && op.type != OpType::Swarf &&
        op.type != OpType::MultiAxisFinish)
        return generate_indexed(op, ctx);
    switch (op.type) {
        // ── 2.5D milling + hole-making (this wave) ──
        case OpType::Face:       return gen_face(op, ctx);
        case OpType::Contour2D:  return gen_contour2d(op, ctx);
        case OpType::Pocket2D:   return gen_pocket2d(op, ctx);
        case OpType::Slot:       return gen_slot(op, ctx);
        case OpType::Chamfer2D:  return gen_chamfer2d(op, ctx);
        case OpType::Bore2D:     return gen_bore2d(op, ctx);
        case OpType::Adaptive2D: return gen_adaptive2d(op, ctx);
        case OpType::Engrave:
        case OpType::Trace:      return gen_engrave(op, ctx);
        case OpType::Drill:      return gen_drill(op, ctx);
        case OpType::ThreadMill: return gen_threadmill(op, ctx);
        // ── 3D milling ──
        case OpType::AdaptiveClear3D: return gen_adaptive_clear3d(op, ctx);
        case OpType::Pocket3D:        return gen_pocket3d(op, ctx);
        case OpType::Parallel3D:      return gen_parallel3d(op, ctx);
        case OpType::Contour3D:       return gen_contour3d(op, ctx);
        case OpType::Scallop3D:       return gen_scallop3d(op, ctx);
        case OpType::Pencil3D:        return gen_pencil3d(op, ctx);
        case OpType::Radial3D:        return gen_radial3d(op, ctx);
        case OpType::SpiralFinish3D:  return gen_spiral_finish3d(op, ctx);
        // ── turning ──
        case OpType::TurnFace:   return gen_turn_face(op, ctx);
        case OpType::TurnRough:  return gen_turn_rough(op, ctx);
        case OpType::TurnFinish: return gen_turn_finish(op, ctx);
        case OpType::TurnGroove: return gen_turn_groove(op, ctx);
        case OpType::TurnThread: return gen_turn_thread(op, ctx);
        case OpType::TurnPart:   return gen_turn_part(op, ctx);
        case OpType::TurnDrill:  return gen_turn_drill(op, ctx);
        // ── 2D cutting + metrology ──
        case OpType::Cut2D:  return gen_cut2d(op, ctx);
        case OpType::Probe:  return gen_probe(op, ctx);
        // ── multi-axis ──
        case OpType::RotaryWrap:      return gen_rotary_wrap(op, ctx);
        case OpType::Rotary4:         return gen_rotary4(op, ctx);
        case OpType::Swarf:           return gen_swarf(op, ctx);
        case OpType::MultiAxisFinish: return gen_multiaxis_finish(op, ctx);
    }
    GenResult r;
    r.ok = false;
    r.error = std::string("unknown operation type: ") + to_string(op.type);
    return r;
}

GenResult generate(const Operation& op, const OpContext& ctx) {
    try {
        return generate_type(op, ctx);
    } catch (const std::invalid_argument& e) {  // geometry that cannot be machined, as a cut-off mesh
        GenResult r;
        r.ok = false;
        r.error = std::string(to_string(op.type)) + ": " + e.what();
        return r;
    }
}

}  // namespace cam
}  // namespace chudware
