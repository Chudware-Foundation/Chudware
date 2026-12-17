# Contract: CAM simulation frames, audit, machines, job diff

> **Frozen seam.** Append-only; changes require maintainer sign-off + a version bump
> (see `contracts/README.md`). Executable producers live in `core/cam/` (`stock_sim`,
> `audit`, `feeds`/`MachineDB`, `session`) with thin MCP wrappers under `services/mcp/`.

## 1. Purpose & scope

Manufacture-tab simulation, AI CAM tooling, and deterministic G-code verification share
four JSON envelopes:

| schema | produced by | consumed by |
|---|---|---|
| `aicad.cam_sim_frames/1` | `cam_simulate` (appended fields) | host viewport playhead, MCP |
| `aicad.cam_audit/1` | `cam_audit` | GUI G-code tab, `cam_programmer`, narration |
| `aicad.machines/1` | `cam_machines` / `machines.json` | setup profiles, feeds clamps, audit envelope |
| `aicad.cam_job_diff/1` | `cam_job_diff` (MCP) | agent revision review |

Non-goals: 5-axis kinematics, rest-roughing region limiting, full RS-274 interpreter.

## 2. Conventions

- Envelopes are plain JSON objects. Unknown keys are ignored by consumers; producers
  MUST NOT remove documented keys once shipped.
- Lengths are millimetres, feeds mm/min, spindle rpm, times seconds unless noted.
- Height-field `z` arrays are row-major `j*nx+i` (same as `SimResult::to_json` field).

## 3. `aicad.cam_sim_frames/1` — simulation frame snapshots

Appended on each entry of `cam_simulate` → `results[]` when `options.frames > 0`.
Existing `cam_simulate` fields are unchanged.

```jsonc
{
  // …existing SimResult keys (ok, cycle_time_s, field?, …)…
  "frames": [
    {
      "t_s": 1.25,                    // cumulative seconds at snapshot
      "field": {
        "nx": 64,
        "ny": 64,
        "res": 0.5,                   // mm
        "lo": [ -25.0, -25.0 ],       // world XY of node (0,0)
        "z": [ /* nx*ny floats, row-major j*nx+i */ ]
      }
    }
  ],
  // present only when the core reduced requested frame count or downsampled grids
  "frames_clamped": true
}
```

Rules:

- Request via `cam_simulate` params `options.frames` (integer). `0` / omitted → no `frames` key.
- Core clamps requested count to **≤ 64**; when reduced, set `frames_clamped: true`.
- Snapshot grids with `nx*ny > 128*128` are **downsampled** to ≤128 per axis (strided
  sampling) for the `frames[]` payloads only; the full-resolution `field` / `remaining`
  (when `include_field`) is untouched. Downsample also sets `frames_clamped: true`.
- Frame times are strictly increasing; the final remaining field is guaranteed as the
  last frame (extra append if the last equal-interval snapshot is not bit-identical).
- Equal-interval targets are `k * cycle_time_s / N` for `k = 1..N` using the same
  feed-limited move timing as `estimate_time` / `cycle_time_s`.

## 4. `aicad.cam_audit/1` — deterministic G-code audit

Result of `cam_audit`:

```jsonc
{
  "schema": "aicad.cam_audit/1",
  "ok": true,                         // false iff errors non-empty
  "errors": [ "…" ],
  "warnings": [ "…" ],
  "stats": {
    "lines": 1204,
    "tool_changes": 3,
    "tools_used": [ 1, 2, 6 ],
    "bounds": {
      "x": [ -12.0, 88.5 ],
      "y": [ -5.0, 40.0 ],
      "z": [ -15.0, 25.0 ]
    },
    "feed_range_mm_min": [ 100.0, 2400.0 ],
    "rpm_range": [ 800.0, 12000.0 ],
    "est_time_s": 312.4
  },
  "provenance": {
    "dialect": "grbl",
    "machine_profile": "benchtop_vmc",
    "source": "cam_post"              // or "supplied"
  }
}
```

Checks (deterministic modal subset; no LLM): units (G20 → error), machine envelope,
feeds/speeds vs profile + CuttingDB chipload warnings, tool numbers ∈ job library,
toolpath bbox round-trip, rapids below clearance (warning).

## 5. `aicad.machines/1` — machine profile records

Canonical store: `services/research/data/machines.json`

```jsonc
{
  "schema": "aicad.machines/1",
  "machines": [
    {
      "id": "benchtop_vmc",
      "label": "Benchtop VMC",
      "kind": "mill3",                  // MachineKind string
      "travel_mm": [ 300.0, 300.0, 150.0 ],
      "rapid_xy_mm_min": 5000.0,
      "rapid_z_mm_min": 3000.0,
      "max_rpm": 15000.0,
      "min_rpm": 100.0,
      "max_feed_mm_min": 5000.0,
      "tool_change_s": 6.0,
      "accel_mm_s2": 0.0,
      "post_dialect": "grbl",
      "notes": ""
    }
  ]
}
```

Core `cam_machines` returns the same records (built-ins + optional
`CHUDWARE_MACHINES_REGISTRY` override file). Wire field names on the C++ `Machine`
struct (`rapid_xy`, `travel`, …) may differ at the RPC edge; adapters map to this
schema for JSON files and cross-checks.

## 6. `aicad.cam_job_diff/1` — job tree diff

Result of MCP `cam_job_diff`:

```jsonc
{
  "schema": "aicad.cam_job_diff/1",
  "ok": true,
  "ops_added": [ "op_pocket_2" ],
  "ops_removed": [],
  "ops_changed": [ { "op_id": "op_face_1", "fields": [ "feed", "rpm" ] } ],
  "tools_added": [ 3 ],
  "tools_removed": [],
  "setups_added": [],
  "setups_removed": [],
  "summary": "1 op added, 1 op changed (feed, rpm), tools +1"
}
```

## 7. Related RPCs

| RPC | notes |
|---|---|
| `cam_simulate` | `options.frames`, `include_field`; results carry frames schema |
| `cam_audit` | core RPC; MCP thin wrapper |
| `cam_machines` | lists profiles |
| `cam_feeds` | CuttingDB lookup for GUI autofill |
| `cam_tree` | each setup may include `machine_detail` (full `Machine::to_json`) alongside kind string `machine` |
| `cam_job_diff` | MCP-only |

## 8. CAM operation-generation completeness (additive)

`cam_post`, `cam_setup_sheet`, and each `cam_simulate.results[]` entry carry
`incomplete: boolean`. It is `true` if any unsuppressed operation in the
corresponding setup scope failed to generate a toolpath. Their `warnings` arrays
contain a readable `"operation <id>: <reason>"` string for each refusal; post
and simulation preserve any existing warnings and partial results. Consumers
MUST NOT export an incomplete posted program as a complete machining job.
`cam_setup_sheet` now includes a `warnings: string[]` field. `cam_audit`
also adds each generation refusal to both `warnings` and `errors`, making
`ok: false` even when the remaining G-code passes its modal checks.

All generated toolpath feeds remain mm/min internally. A turning operation's
explicit `feed` in `extra.feed_mode: "per_rev"` is entered in mm/rev and resolved
to mm/min before toolpath generation; the post converts emitted F words back
to mm/rev under G95. `cam_audit.stats.feed_range_mm_min` continues to report
effective mm/min, including G95 moves.
For a selected turning operation in G95 mode, `cam_feeds.feed` is returned in
mm/rev (with an additive `feed_mode: "per_rev"`); its other rate fields remain
mm/min. Without that mode, `cam_feeds.feed` remains mm/min.
`cam_audit` tracks G94/G95 modally, checks G95 F words against
0.001–2.0 mm/rev, and rejects cutting motion with the spindle off or without
a positive programmed S on spindle-based machines. Laser, plasma, and
waterjet machine profiles are exempt from the spindle requirement.

## 9. Sheet cutting: `aicad.cam_nest/1`, cut2d process rules, cut-head posts (additive)

### 9.1 `cam_nest` — true-shape nesting (stateless core RPC, MCP `cam_nest`)

Request (mm, degrees):

```jsonc
{
  "parts": [ { "id": "bracket", "contours": [ [[x,y],...] /* outline */, [[x,y],...] /* holes */ ],
               "open_paths": [ [[x,y],...] ],      // optional mark / cut lines, move with the part
               "quantity": 4, "rotation_step_deg": 90, "allow_mirror": false } ],
  "contours": [ ... ],      // alternative: a flat closed-loop list; every even-depth loop is an
  "open_paths": [ ... ],    //   outline with its child holes; quantity applies to each
  "quantity": 1,
  "sheets": [ { "id": "S1", "width": 3000, "height": 1500, "origin": [0, 0], "quantity": 2,
                "exclusions": [ [[x,y],...] ] },   // defects / clamps
              { "id": "R7", "contour": [[x,y],...] } ],   // remnant of any shape
  "spacing": 3,             // part-to-part gap (>= kerf)
  "margin": 10,             // part-to-sheet-edge gap
  "rotation_step_deg": 90,  // 0 = no rotation
  "allow_mirror": false,
  "part_in_part": true,     // small parts may sit in holes of larger ones
  "tolerance": 0.05         // outline simplification for placement only
}
```

Response:

```jsonc
{
  "schema": "aicad.cam_nest/1", "ok": true, "complete": true, "warnings": [],
  "placements": [ { "part_id": "bracket", "instance": 0, "sheet": 0, "rotation_deg": 90,
                    "mirrored": false, "translate": [x, y] } ],   // p' = R·M·p + translate
  "sheets": [ { "index": 0, "sheet_id": "S1", "area": 4.5e6, "parts_area": 1.2e6,
                "utilization": 0.27, "part_count": 12,
                "used_bbox": { "min": [x,y], "max": [x,y] },
                "remnant": { "x": 812.5, "area": 3.3e6, "contours": [ [[x,y],...] ] },
                "placements": [0, 1, ...],
                "contours": [ ... ],      // placed outlines (CCW) + holes (CW): cut2d geometry.contours
                "open_paths": [ ... ] } ],// placed open lines: cut2d geometry.open_paths
  "unplaced": [ { "part_id": "x", "count": 1,
                  "reason": "nest_part_larger_than_sheet | nest_sheets_exhausted" } ],
  "stats": { "sheets_used": 1, "parts_placed": 12, "parts_requested": 13, "utilization": 0.27 }
}
```

`ok: false` carries `reason` (`nest_part_needs_one_outline`, `nest_part_island_in_hole`,
`nest_part_contour_not_closed`, `nest_open_path_outside_parts`, `nest_no_closed_contours`,
`nest_part_degenerate`, `nest_sheet_degenerate`, `nest_no_parts`, `nest_no_sheets`) and
readable `warnings`. Malformed requests raise the `invalid_params` error envelope. Placement
is deterministic: the same request always returns the same JSON. Placed parts keep at least
`spacing` between them and `margin` from the sheet edge (and `spacing` from exclusions).

### 9.2 cut2d geometry and process fields

- `geometry.open_paths`: open polylines, never treated as closed loops (cut on the line, or
  marked when `extra.etch_open_paths`). `geometry.contours` keeps its meaning.
- `comp_side`: `left` kerf-compensates per contour (outlines outside, holes inside, by
  nesting depth); `right` does the same with the top-level loops treated as openings;
  `on` cuts on the line. Previously a single side applied to every contour.
- Cut order: marking pass first, then part by part (nearest neighbour), every contour inside a
  loop before that loop. `direction: climb` keeps the part on the right of travel.
- `extra` keys (all optional): `small_hole_diameter`, `small_hole_feed_scale` (plasma
  defaults 32 mm, 0.6), `corner_feed_scale`, `corner_angle_deg` (30), `corner_slow_distance`,
  `overcut`, `microjoint_count`, `microjoint_width` (0.5), `pierce_clearance` (kerf),
  `travel` (`auto` | `clearance`), `etch_open_paths`, `etch_feed`, `mark_power` (0.1),
  `plasma_material` (integer).
- Toolpath moves gain `mark: true` (omitted when false) for marking-pass feed moves.

### 9.3 Cut-head post dialects

`cam_post_dialects()` entries gain `process` (`""`, `laser`, `plasma`, `waterjet`). New ids:
`grbl_laser`, `qtplasmac`, `mach3_plasma`, `waterjet`. A dialect with a `process` refuses
other machine kinds (`post_dialect_requires_cut_head`, `post_dialect_process_mismatch`).
For every laser/plasma/waterjet machine the beam/torch/jet now fires at the pierce (pierce
dwell, settle to cut height, or first feed move) instead of before the descent, and the pierce
dwell is emitted once (from the toolpath). `cam_post` `options.overrides` accepts `torch_on`,
`torch_off`, `mark_on`, `mark_off`, `power_max`, `power_word`, `head_z`, `controller_pierce`,
`program_begin`. A marking move on a dialect with no marking tool refuses the post.
