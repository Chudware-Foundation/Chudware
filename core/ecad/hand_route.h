// One clearance-aware connection between two pads of the same net (ecad_route_pad_to_pad).
//
// Separate from the autorouter: it routes a single pad pair the agent asked for, against the
// board's other-net copper (pads, tracks, vias), the board edge and drilled holes, and never
// touches anything else. A straight track is used when it already clears everything;
// otherwise a grid A* over the copper layers (8-way moves, through vias where a via fits) finds
// a path, which is shortened by line of sight and then verified exactly with the DRC's own
// clearance measure. Pours of other nets are not obstacles: they refill around new copper.
// OCCT-free; pure JSON / geometry. PURE: `board` is never mutated.
#pragma once

#include <nlohmann/json.hpp>

namespace chudware::ecad {

// request: {
//   "net": str,
//   "from": {"footprint": fp id, "pad": pad id}, "to": {...},
//   "layer": start copper layer, "to_layer": end copper layer or "" (any layer of the to pad),
//   "width": track width mm (> 0),
//   "allow_vias": bool (default true),
//   "via_at": [x, y] (optional: fixed layer-change point, checked rather than searched)
// }
// result: {
//   "ok": bool, "mode": "straight" | "routed" | "manual",
//   "segments": [{"layer", "p1", "p2"}], "vias": [{"at": [x, y], "diameter", "drill"}],
//   "blockers": [{"item", "kind", "description", "net", "layer", "at", "gap", "required"}],
//   "message": str
// }
nlohmann::json route_connection(const nlohmann::json& board, const nlohmann::json& request);

}  // namespace chudware::ecad
