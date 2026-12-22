// core/cam/auto_op.h — add a machining operation the way a person asks for one: by type.
// Extracts the geometry that type needs from the bound part, puts it on a setup whose
// machine can run it (adding one when the job has none), picks or adds a cutter of the
// right kind and fills in heights. The Manufacture ribbon calls this for every operation
// button (contracts/cam.md §17).
//
// OCCT-free: extraction is injected, so the planner is testable without a B-rep.
#pragma once

#include <functional>

#include <nlohmann/json.hpp>

namespace chudware {
namespace cam {

// Runs cam_extract on the source part for {kind, z_rel?, deflection?, ...}.
using ExtractFn = std::function<nlohmann::json(const nlohmann::json& params)>;

// {doc_id, type | template, setup_id?, tool_number?, operation?, vcarve?, process?, part?}
//   -> {revision, tree, setup_id, setup_created, op_ids, tool_number, notes[]}
// `tool_number` is a preference: a cutter of the wrong kind for the type is not used.
// `template` is a library template id: its recipe, tool and cutting data on this part's geometry.
// One call is one undo step (with a template, one per operation). Throws OpError (`no_geometry` when the part has nothing for
// this operation) and then leaves the job as it was.
nlohmann::json cam_auto_operation(const nlohmann::json& params, const ExtractFn& extract);

}  // namespace cam
}  // namespace chudware
