// Grid (Lee/A*) PCB autorouter.
//
// Connects the ratsnest airwires (see ecad/drc.h ratsnest) with orthogonal track
// segments + through-vias on a uniform grid per copper layer, respecting copper
// clearance against other-net copper. Each net is grown as a tree (a connection may
// land on copper the net already has); nets that fail are retried with negotiated
// congestion (PathFinder-style rip-up and reroute, keeping the best legal state). Nets
// with a copper pour are stitched to it instead of being routed as traces, power nets
// get a wider track where it fits, and differential pairs route parallel-offset with
// accordion length matching. What stays open gets one more try on a grid twice as fine
// (opts.fine_pass, default on). Bounded by opts.time_budget_s, and deterministic unless
// that budget cuts it short. PURE: `board` is never mutated; the returned tracks/vias are new
// dicts with ids allocated past the board's existing ids. OCCT-free.
#pragma once

#include <nlohmann/json.hpp>

namespace chudware::ecad {

// autoroute(board, opts) -> {"tracks": [...], "vias": [...], "report": {...}}.
// opts: pitch, max_grid_cells, ripup_passes, min_clearance, via_cost, bend_cost,
// diff_pairs, no_auto_diff, diff_gap, length_tol, power_width, stitch_pours, fine_pass,
// time_budget_s. The report names failed nets with a reason (failed_detail). PURE.
nlohmann::json autoroute(const nlohmann::json& board, const nlohmann::json& opts);

// route_diff_pair(board, net_p, net_n, opts) -> {"tracks", "vias", "report"}.
// Routes the pair's longest connection coupled. PURE.
nlohmann::json route_diff_pair(const nlohmann::json& board, const std::string& net_p,
                               const std::string& net_n, const nlohmann::json& opts);

}  // namespace chudware::ecad
