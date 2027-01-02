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

## 9. Multi-axis (4/5-axis) machining (additive)

§1 lists 5-axis kinematics as a non-goal; this section adds them without changing any
existing envelope. Consumers that ignore the new keys see the same 3-axis behaviour.

### 9.1 Tool axis on moves

Every `Move` may carry `"axis": [i, j, k]`, the unit tool axis from the tip toward the
spindle, in part coordinates. It is omitted when it is +Z, so 3-axis toolpaths serialize
exactly as before. `to` stays the tool tip.

### 9.2 Machine kinematics

`Machine` (core wire shape, `cam_tree.machine_detail`) and `aicad.machines/1` records gain
`kinematics`:

```jsonc
"kinematics": {
  "type": "table_table",            // none | table_table | head_table | head_head
  "primary":   { "letter": "A", "direction": [1,0,0], "point": [0,0,0],
                 "min_deg": -120, "max_deg": 30, "continuous": false },
  "secondary": { "letter": "C", "direction": [0,0,1], "point": [0,0,0],
                 "min_deg": -360, "max_deg": 360, "continuous": true },
  "tcp": true                        // the controller has tool-centre-point control
}
```

- `primary` is the outer axis (it carries `secondary`); on `head_table` it is the head axis
  and `secondary` the table axis. A 4th-axis machine leaves `secondary.letter` empty.
- Directions are the rotation axes at zero position, right-handed. Table axis `point`s are in
  program coordinates; head axis `point`s are relative to the spindle gauge point.
- A `mill4` machine without `kinematics` uses one continuous table rotary named by
  `rotary_axis` (A → X, B → Y, C → Z) through program zero.
- Built-in profiles `vmc_4th_a` (mill4) and `trunnion_5ax` (mill5, table-table A/C, TCP).

### 9.3 Operations

New `OpType` ids (appended):

| id | geometry | notes |
|---|---|---|
| `rotary_wrap` | `contours` on the unrolled cylinder (x along part X, y = arc length) | `extra.wrap_radius`; heights radial from that surface |
| `rotary4` | `mesh` | about part X; `extra.strategy` finish\|rough, `extra.pattern` lines\|spiral, `extra.stock_radius` |
| `swarf` | `rails: [{bottom:[[x,y,z]…], top:[…]}]` | flank on the rulings; `comp_side` left\|right required |
| `multiaxis_finish` | `mesh`, optional `regions` | ball mill only; `extra.axis_mode` normal\|toward_point\|away_from_point\|fixed, `lead_deg`, `axis_point`, `axis`, `max_tilt_deg` |

3+2: any other operation whose `wcs.z_dir` is not +Z is generated in that work plane. Its
`regions`/`contours` and `heights` are read in the plane's local frame (origin
`wcs.origin`, Z along `z_dir`); `mesh`, `points` and `axes` stay in part coordinates.
`drill` with `geometry.axes` (one per point, out of the material) drills each hole along its
axis; heights are measured along that axis from the point. Without a rotary machine these
operations refuse with a readable `error`.

### 9.4 Post and audit

- `cam_post_dialects` entries gain `multiaxis` ("" \| "tcp" \| "machine") and `tilt_plane`
  (bool). `cam_post` / `cam_audit` `options` accept `multiaxis_mode` ("" = dialect default,
  "tcp", "machine", "plane") and `multiaxis_tolerance` (mm).
- `tcp`: tool tip + rotary angles under the dialect's TCP code (Fanuc `G43.4 H`, Haas `G234 H`).
  `machine`: joint positions from the kinematics; moves are split until the tip stays within
  `multiaxis_tolerance` of the straight path, and feeds go out as `G93` inverse time while the
  rotaries move. `plane`: `G68.2 X Y Z I J K` (ZXZ Euler) + `G53.1` … `G69` for a fixed axis.
- Every reorientation outside `rotary_wrap`/`rotary4` is preceded by the dialect's
  `safe_retract`; the rotaries return to zero before a 3-axis operation and at program end.
- A dialect with no rotary output (`grbl`, `marlin`) refuses multi-axis operations.
- `cam_audit` tracks the kinematics' rotary letters, `G93`, `G68.2`/`G69` and TCP codes, maps
  positions back to the tool tip for the stock and round-trip checks, keeps machine positions
  for the travel envelope, and errors on rotary positions outside their travel.
- `cam_simulate` stamps tilted tools as a ball-ended capsule into the top-down field and adds a
  warning saying so; undercuts, rapids and holder contact are not checked for those moves.

## 10. Sheet cutting: `aicad.cam_nest/1`, cut2d process rules, cut-head posts (additive)

### 10.1 `cam_nest` — true-shape nesting (stateless core RPC, MCP `cam_nest`)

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

### 10.2 cut2d geometry and process fields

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

### 10.3 Cut-head post dialects

`cam_post_dialects()` entries gain `process` (`""`, `laser`, `plasma`, `waterjet`). New ids:
`grbl_laser`, `qtplasmac`, `mach3_plasma`, `waterjet`. A dialect with a `process` refuses
other machine kinds (`post_dialect_requires_cut_head`, `post_dialect_process_mismatch`).
For every laser/plasma/waterjet machine the beam/torch/jet now fires at the pierce (pierce
dwell, settle to cut height, or first feed move) instead of before the descent, and the pierce
dwell is emitted once (from the toolpath). `cam_post` `options.overrides` accepts `torch_on`,
`torch_off`, `mark_on`, `mark_off`, `power_max`, `power_word`, `head_z`, `controller_pierce`,
`program_begin`. A marking move on a dialect with no marking tool refuses the post.

## 11. `aicad.cam_library/1` — machining library (additive)

A persistent library of reusable **tools**, **holders**, operation **templates** and
**machines**, shared by every job. Producer: `core/cam/library.*`; MCP wrappers
`cam_library_*` in `services/mcp/cam_tools.py`.

### 11.1 Layers and locations

| layer | location | writable |
|---|---|---|
| builtin | `MachineDB` presets (§5), listed as `kind: machine` | no |
| starter | `core/data/cam/library.json`, installed as `<exe dir>/assets/cam/library.json`; hostd exports it as `CHUDWARE_BUNDLED_CAM_LIBRARY` | no |
| user | `CHUDWARE_CAM_LIBRARY`, else `<data root>/cam/library.json` (`%APPDATA%/Chudware` on Windows, `$XDG_DATA_HOME/Chudware` or `~/.local/share/Chudware` elsewhere) | yes |

Entries merge by `id` per kind in the order builtin → starter → user; a later layer
shadows an earlier one. A missing file is an empty layer. A malformed user file is
reported in `warnings` when listing and makes every write fail with `parse_error`; the
file is never overwritten.

### 11.2 File shape

```jsonc
{
  "schema": "aicad.cam_library/1",
  "name": "…", "description": "…",            // optional
  "tools": [
    {
      "id": "endmill_flat_6",                    // [A-Za-z0-9_.-]{1,64}; defaults to a slug of name
      "name": "Flat end mill 6 mm, 3 flute, carbide",
      "description": "…", "tags": ["endmill", "flat"],
      "holder_id": "er16_collet_chuck",          // optional, a holder id
      "vendor": "…", "product_id": "…",          // optional, kept from imports
      "source": "fusion360:<guid>",              // optional provenance of imports
      "offsets": { "z": 35.12 },                 // optional, LinuxCNC tool-table offsets (mm)
      "tool": {                                  // Tool::to_json (model.h); number 0 = unassigned
        "type": "endmill_flat", "diameter": 6, "flutes": 3, "corner_radius": 0,
        "tip_angle": 0, "flute_length": 13, "overall_length": 57, "shank_diameter": 6,
        "thread_pitch": 0, "tool_material": "carbide", "number": 0, "pocket": 0,
        "insert": { },                           // turning tools, §11.3
        "head": { }                              // laser / plasma / waterjet heads, §11.3
      },
      "cutting_data": {                          // keyed by CuttingDB material id, group, or "default"
        "aluminum": { "vc": 280, "fz": 0.05 },
        "steel":    { "sfm": 400, "fz": 0.03, "stepover": 2.4, "stepdown": 6 }
      }
    }
  ],
  "holders": [
    { "id": "er20_collet_chuck", "name": "…", "interface": "ER20",
      "diameter": 34, "length": 50,              // collision envelope (mm)
      "segments": [ { "length": 20, "lower_diameter": 22, "upper_diameter": 28 } ] }  // optional
  ],
  "templates": [
    { "id": "adaptive_rough_6", "name": "…", "tags": [],
      "tool_id": "endmill_flat_6",               // a library tool, or
      "tool_type": "drill",                      // a required job tool type (caller passes number)
      "consumable": "45A",                       // optional default 2D-head consumable id
      "operation": { "type": "adaptive2d", "stepover": 0.6, "stepdown": 12 },  // Operation fields
      "cutting_data": { "steel": { "vc": 150, "fz": 0.035 } } }
  ],
  "machines": [ /* aicad.machines/1 records (§5) */ ]
}
```

`cutting_data` fields (all optional, ≥ 0): `vc` (m/min) or `sfm`, `fz` (mm/tooth), `fpr`
(mm/rev, drills and turning), `stepover`, `stepdown` (mm), `feed` (mm/min, 2D heads). When a
library tool is copied into a job they become `Tool.cutting_overrides`; feed resolution
(`compute_feeds`) looks a tool's overrides up by material id, then the material's group, then
`"default"`, and they win over the CuttingDB row.

### 11.3 Tool `insert` and `head` (additive `Tool` fields)

`Tool::to_json` gains two optional objects, omitted when empty:

- `insert` (turning): `iso` (e.g. `"CNMG 120408"`), `shape` (ISO shape letter),
  `included_angle`, `clearance`, `tolerance`, `ic_mm`, `thickness_mm`, `nose_radius_mm`,
  `insert_width_mm`, `orientation` (`external_right|external_left|internal_right|internal_left`),
  `orientation_code` (LinuxCNC `Q` 1–9), `front_angle`, `back_angle`, `profile_angle`,
  `pitch_min_mm`, `pitch_max_mm`, `max_depth_mm`, `min_bore_mm`, `max_reach_mm`, `bar_diameter_mm`.
  For turning tools `diameter` is the insert IC (general/boring/threading) or the cutting
  width (grooving/parting), and `corner_radius` repeats the nose radius.
- `head` (2D cutting): `process` (`laser|plasma|waterjet`), `kerf_mm`, `thc`, and
  `consumables[]` of `{id, kerf_mm, cut_height_mm, pierce_height_mm, pierce_delay_s,
  amperage_a, max_thickness_mm, nozzle_mm, assist_gas, orifice_mm, mixing_tube_mm,
  pressure_mpa, abrasive_g_min}` (fields as applicable). A head tool's `diameter` is its kerf.

### 11.4 RPCs

All errors use the CAM `OpError` envelope. Kinds accept singular or plural
(`tool|holder|template|machine`); anything else is `invalid_params`.

| RPC | params | result |
|---|---|---|
| `cam_library_list` | `kind?`, `origin?` | `{schema, user_path, starter_path, tools[], holders[], templates[], machines[], counts{}, warnings[]}` (summaries) |
| `cam_library_search` | `query?` (all words must match), `kind?`, `type?` (tool or op type), `diameter?` ± `tolerance?` (0.01), `diameter_min?`, `diameter_max?`, `material?`, `origin?`, `limit?` (50) | `{results[], total, truncated, warnings[]}` |
| `cam_library_get` | `kind`, `id` | the full entry + `origin`, `kind` (`unknown_entry` if absent) |
| `cam_library_save` | `kind`, `entry`, `replace?` (true) | `{id, kind, origin:"user", replaced, path, entry}`; invalid data → `invalid_entry` (unknown tool/op type or cutting-data key, non-positive diameter, unknown holder/tool reference) |
| `cam_library_delete` | `kind`, `id` | `{deleted, kind, path, now_visible}`; starter/builtin ids → `read_only` |
| `cam_library_import` | `path`, `format?` (`auto|fusion360|linuxcnc|freecad|chudware`), `units?` (`mm|inch`, LinuxCNC), `save?` (true), `replace?` (false), `id_prefix?` | `{format, saved, imported[], warnings[], path?, entries? (when save=false)}` |
| `cam_library_export` | `path`, `format?` (by extension: `.tbl` linuxcnc, `.fctl/.fctb` freecad, `.tools` fusion360, else chudware), `ids?`, `origin?` | `{format, path, count, files[], warnings[]}` |
| `cam_library_apply` | `doc_id`, `kind`, `id`, `number?`, `setup_id?`, `replace?`, `consumable?`, `operation?` | `{kind, id, number?/tool_number?, setup_id?, op_id?, feeds?, material?, consumable?, post_dialect?, revision, notes[]}` |
| `cam_feeds` (extended) | `library_tool` instead of `tool_number` | feeds for that library tool on the setup's machine/material, without adding it |

`cam_library_apply` edits the job through `cam_apply_ops` (one undo step):
- `tool`: adds the tool with its holder envelope and cutting data as T`number`, else its
  library number when free, else the next free number. Without `number`, a job tool with the
  same name, type and diameter is reused. An occupied `number` needs `replace: true` (`exists`).
- `holder`: sets `holder_diameter/holder_length` on job tool `number`.
- `machine`: sets the setup's `Machine` and, unless `set_post: false`, the job post dialect.
- `template`: adds the operation to the setup (first setup by default) on job tool `number`, or
  on the template's library tool (added or reused). A `tool_type` mismatch is `invalid_params`.
  `operation` fields merge over the preset. Template `cutting_data` is resolved for the setup's
  stock material and machine and pins `rpm/feed/plunge/lead_feed/ramp_feed/stepover/stepdown`
  that the preset leaves at 0. For a 2D head the chosen consumable (`consumable`, else the
  template's, else the first) fills `kerf_override`, `pierce_height`, `cut_height` and
  `pierce_delay` left at 0; an unknown consumable is `invalid_params`.

`cam_library_search` `material` must be a cutting-data key (a material id, a material group or
`default`), else `invalid_params`. It keeps tools and templates whose own `cutting_data` has
that id, its group or `default`. When it alone leaves no results, `warnings` gains one entry
naming how many entries matched the other filters (their feeds come from the cutting database
when applied).

### 11.5 Format mapping

Readers are clean-room implementations of the published file layouts. Every field without a
Chudware equivalent, and every entry that cannot be mapped, is reported in `warnings`; nothing
is substituted silently.

- **Fusion 360** (`{"data":[…]}`, `.tools` = ZIP with `tools.json`): `type` (end mills, drills,
  spot/centre drills, taps, reamers, chamfer/face/slot/dovetail/thread mills, boring bar, probe,
  turning general/boring/grooving/threading; counter sink, left-hand tap, parting and 2D heads on
  import only), `unit` (inches scaled to mm), `geometry` `DC NOF LCF LB shoulder-length OAL SFDM
  RE SIG TA TP IC` (chamfer `TA` is per side → `tip_angle = 2·TA`), `BMC`, `post-process.number`,
  `holder.segments`, standalone `holder` entries, `start-values.presets` (`v_c f_z f_n stepover
  stepdown`, keyed by the preset or material name).
- **LinuxCNC** `.tbl`: `T P D X..W I J Q ;remark`. The remark names the tool type (the first
  keyword wins; none → `endmill_flat` with a warning). `Q` 1–9 marks a lathe tool: `D` is the
  nose diameter, `I/J/Q` go to `insert.front_angle/back_angle/orientation_code`. Non-zero
  offsets land in `offsets`.
- **FreeCAD** `.fctb` (`{name, shape, parameter}`) and `.fctl` (`{tools:[{nr, path}]}`, bits
  resolved next to the library, then in `../Bit`): shapes `endmill ballend bullnose torus chamfer
  v-bit drill dovetail thread-mill slittingsaw probe tap reamer countersink`; quantities with
  `mm`, `in`, `cm`, `°` units; `Chipload` becomes `cutting_data.default.fz`.

## 12. Sheet metal: `aicad.sheet_flat/1` and `aicad.bend_plan/1` (additive)

Producers: `core/cam/sheet_metal.{h,cpp}` (OCCT-free) and the OCCT adapter
`core/cam/sheet_extract.cpp`. Lengths mm, angles degrees, forces kN.

### 12.1 RPCs

| method | params | result |
|---|---|---|
| `cam_sheet_metal_flat` | `{doc_id, tolerance?=0.01, setup?}` | `aicad.sheet_flat/1`, plus `setup` (the `cam_sheet_setup` result) when `setup` is given |
| `cam_sheet_setup` | `{flat \| doc_id, process?="laser", cam_doc_id?, margin?=10, etch_bends?=false, kerf?, post?, name?, setup_name?}` | `{doc_id, created, revision, setup_id, op_ids[], tool_number, tree}` |
| `cam_bend_plan` | `{flat \| doc_id, punch?, die?, press?, min_flange_factor?=0.7, uts_mpa?, max_search?=20000}` | `aicad.bend_plan/1` |

`doc_id` names an open part. Its developed blank is the latest `sm_flat_pattern` result;
without one, a flat pattern is developed from a copy of the history (the part is not
changed) and `auto_flattened` is `true`. A part that cannot be flattened is refused with
`invalid_op`. Malformed `flat` or options are refused with `invalid_op` naming the field.

### 12.2 `aicad.sheet_flat/1`

```
{schema, thickness, material, cam_material, uts_mpa|null,
 outer:[[x,y]...],            // CCW, closed (no repeated point)
 holes:[[[x,y]...]...],       // CW
 contours:[outer, holes...],  // the same loops, ready for a cut2d op or a nesting call
 bbox:{min:[x,y,0], max:[x,y,thickness]},
 bends:[{id:"B1", feature_id, line:[[x,y],[x,y]], length, direction:"up"|"down",
         angle_deg, inner_radius, bend_allowance, bend_deduction, outside_setback, k_factor}],
 // from a part only:
 doc_id, auto_flattened, flat_feature_id|null,
 frame:{origin, x_dir, y_dir, z_dir}}   // flat (x,y,z) -> model point
```

The flat frame puts the blank's lower-left corner at the origin and the sheet on
Z = 0..thickness. `line` is the bend-zone centreline. `direction: "up"` means the flange
folds toward +Z of the flat frame. `angle_deg` is the bend angle (90 = square);
`bend_deduction = 2 * outside_setback - bend_allowance`, `outside_setback =
(R + T) tan(angle/2)`, `k_factor = (bend_allowance / angle_rad - R) / T`. As input, a
bend needs `line`, and takes `direction` or `up` (default up), `angle_deg` (default 90),
`inner_radius` (default T) and `bend_allowance` or `k_factor` (default 0.45).
`uts_mpa` is the material registry's `ultimate_mpa` when known.

The `sm_flat_pattern` compile side channel gains `thickness` and `bends[]`
(`{feature_id, angle_deg, inner_radius, bend_allowance, up, line:[[x,y,z],[x,y,z]]}`,
model coordinates); existing fields are unchanged.

### 12.3 Cutting setup

`cam_sheet_setup` adds one setup: machine kind `laser` | `plasma` | `waterjet` (kerf
0.2 / 1.5 / 0.9 mm unless `kerf` is given), stock `box` = blank bbox grown by `margin`
in X/Y and Z = 0..thickness with the blank's CAM material (`steel_mild` when unknown),
and `cut2d` operations in cutting order: `Cut holes` (comp right, when there are holes),
`Cut outline` (comp left), and with `etch_bends` `Etch bend lines` (open paths, comp on,
`power` 0.1, `extra.purpose: "bend_mark"`; only for heads with power control). The head
tool reuses a tool of the same type in the job or takes the next free number. Without
`cam_doc_id` a new CAM document is created (`created: true`).

A CAM document `cam_sheet_setup` creates has `post` `grbl_laser`, `mach3_plasma` or
`waterjet` for its process unless `post` is given; appending to a job leaves its `post`
alone. Posting a laser, plasma or waterjet setup with a dialect that has no `process` (other
than a `laser_mode` one such as `marlin`) adds a `post_dialect_not_cut_head: ...` warning.

On a laser, `Cut holes` and `Cut outline` carry `power` 1, which posts write as the S word
on the beam-on line (`S1000` on GRBL). Plasma and waterjet cuts leave `power` 0: their
current or pressure is set at the head.

### 12.4 `aicad.bend_plan/1`

```
{schema, ok, thickness, material, uts_mpa, uts_source,
 tooling:{punch:{height, tip_angle_deg, body_width, custom_profile},
          die:{v_opening, v_rule, angle_deg, width, height, custom_profile,
               air_bend_radius, min_flange},
          min_flange_factor},
 sequence:[{step, bend_id, feature_id, orientation:"up"|"down", flip, angle_deg,
            inner_radius, bend_length, flange_flat:[minus_side, plus_side],
            flange_outside:[minus_side, plus_side],
            backgauge:{distance, direction:[x,y]}, force_kn, force_tonnes,
            max_punch_length|null, warnings:[string]}],
 refused:[{bend_id, code, reason}],
 max_force_kn, warnings:[string],
 search:{evaluated, complete, limit_hit}, rules:{force, v_opening, min_flange}}
```

`ok` is `true` only when every bend is in `sequence`. `orientation` names the flat face
toward the punch ("up" = +Z); `flip` marks a turn-over from the previous step.
`backgauge.direction` is the flat-frame unit vector from the bend line toward the gauged
edge; `distance` is from the die centre to the farthest point of that side, formed
flanges as they stand. Flange sides are the minus / plus side of the bend line's left
normal. Defaults: punch 100 mm high, 86 deg tip, 26 mm body; die 88 deg, 60 mm high,
`width = 1.6 V + 10`; V = the standard size in 6..12 x T whose air-bend radius
(0.16 V) is nearest the smallest inner radius. `punch.profile` / `die.profile` replace
the standard outlines (`[[x,z]...]`, punch tip / V centre at the origin). Air-bend force
is `F = 1.33 * UTS * L * T^2 / V`; `uts_source` is `blank`, `option` or `assumed <family>`
(with a warning).

Order search is depth-first, short flanges first, then fewer flips. Each step is checked
in the 2D cross section through the bends parallel to it, at load and at the bottom of
the stroke, against the punch, punch holder, die and lower beam; formed bends that cross
it are checked on the plan view. `refused[].code`: `short_flange` (outside flange <
`min_flange_factor * V`), `acute` (included angle sharper than the punch or die),
`too_long` (longer than `press.max_length`), `off_blank`, and, when no order places the
bend, the last reason seen: `short_leg` (too close to a formed bend), `collision`,
`force` (above `press.max_force_kn`), `no_order` or `search_limit`. A warning on a step
names a needed sectional punch, a back-gauge distance outside
`press.backgauge_min..max` (default 0..1000), or a designed radius far from the
air-bend radius.

## 13. Turning job fields and lathe posts (additive)

Lathe setups (`machine.kind: "lathe"`) gain these keys; all are optional and default to the
behaviour before this section.

- `Setup.workholding`: `{kind: "three_jaw_chuck"|"four_jaw_chuck"|"collet"|"between_centers",
  grip_radius, body_face_z, jaw_length, safety_margin, tailstock, tailstock_z,
  tailstock_radius}` in part Z (mm). `{}` = undeclared. Turning generators refuse a toolpath
  that goes below the chuck's minimum safe Z (`body_face_z + jaw_length + safety_margin`,
  collet/centres: `body_face_z + safety_margin`) or into `tailstock_radius + safety_margin`
  at `Z >= tailstock_z - safety_margin`; `turn_rough` stops at the chuck with a warning.
- `Tool.lead_angle` (deg, 0 = 95 for turning/boring inserts). For turning inserts
  `corner_radius` is the nose radius, `tip_angle` the included angle (0 = 80), and for
  grooving/parting tools `diameter` is the insert width.
- `Operation` turning fields: `back_turn` (feed toward +Z), `chamfer`, `thread_starts`,
  `thread_taper` (radius change start→end), `thread_angle` (60), `infeed_angle` (flank infeed,
  deg), `infeed_mode` (`constant_area` | `constant_depth`; anything else is rejected),
  `slow_radius`, `slow_feed_scale`. `cycle` on turning ops: `canned` (turn_rough → G71/G70),
  `longhand` (turn_thread → G32/G33), `tap` | `chipbreak` | `peck` | `drill` (turn_drill).
- `geometry.profile` points are `[z, radius]` or `[z, radius, bulge]` (bulge = tan(sweep/4),
  positive counter-clockwise with +Z right and +X up). `geometry.grooves` (turn_groove):
  `[{z_lo, z_hi, bottom_r, top_r?}]` radial or `[{face: true, r_in, r_out, z_bottom, z_top?}]`.
  `extra.bore_radius` gives ID operations their starting bore.

Toolpath semantics: turning/boring moves are the insert's imaginary tip (nose radius
compensated in CAM unless `comp_in_control`); grooving/parting moves are the insert's
chuck-side corner (face grooves: inner corner). Material an insert cannot reach is left and
reported in `warnings`; a finish path it cannot follow is a generation refusal.

Post dialects `linuxcnc_lathe`, `fanuc_lathe` and `haas_lathe` are listed by
`cam_post_dialects` with `lathe: true`. `PostConfig` (and its JSON) adds `thread_style`,
`thread_longhand`, `thread_lead_word`, `rough_cycle`, `rigid_tap` and `turret_offset_word`.
A lathe post emits the css-off word before a fixed-rpm `S` after CSS. `cam_post.warnings`
names any canned cycle that was posted long-hand instead. `cam_audit` recognises G7/G8,
G32/G33 (lead words are not feeds), G70/G71/G76 cycle blocks, system-A G98/G99 and turret
`T0101` words on lathe dialects.

`cam_extract(kind="profile")` returns the outside profile chained from the free end (its face
included) to the chuck-side corner instead of all section points sorted by Z, and adds
`bore_profile` for a bored part.

## 14. Machine profiles, toolheads and controller dialects (additive)

### 14.1 Profile fields

`aicad.machines/1` records (§5) and library `machines` entries (§11) gain these optional keys;
a record without them behaves as before.

- `based_on`: id of another machine. Fields the entry leaves out come from it; `kinematics`
  and `post_overrides` merge (JSON merge patch), `heads` merge by `id`. `origin`, `verified`
  and `sources` are not inherited. `cam_library_save` stores the resolved machine whole; the
  starter library resolves `based_on` when it is read, against entries above it. A save whose
  `based_on` names no machine is `invalid_params`.
- `heads`: `[{id, label, type, ...machine fields}]`, `type` one of `spindle | router | laser |
  plasma | waterjet`. Fitting a head applies its fields over the machine; a `laser`/`plasma`/
  `waterjet` head sets the machine kind to that process and clears coolant unless the head
  sets it; a `spindle`/`router` head on a cut-head machine makes it a `router`. The fitted
  label is `"<machine> - <head>"`. `default_head` names the head fitted when none is asked
  for (must exist; head ids are unique).
- `speed_dial`: `[[dial, rpm], ...]` for a hand-set router. Feeds round rpm to the nearest
  setting; the post stops the spindle, comments `set the router speed dial to N (about R rpm),
  then resume` and emits `M0` before the spindle starts (and at a manual tool change).
- `post_overrides`: `PostConfig` fields applied over the machine's dialect (§14.3); unknown
  keys are refused at save time.
- `verified` (bool, default false), `sources` (`[url]`), `tags` (`[string]`). Starter profiles
  are `verified: false`: published figures, not measured.
- Records now carry every `Machine` field: coolant flags, `kerf`, `rotary_axis`,
  `rotary_center`, `kinematics`, and the kind given by `machine_kind` (a saved machine no
  longer collapses to `mill3`).

Saves are validated: positive travel (a lathe may have Y 0), `0 <= min_rpm <= max_rpm`,
positive feeds and rapids, positive dial rpm, rotary `min < max` unless continuous. The base
machine and each head are checked against their post (§14.4); an error refuses the save
(prefixed `toolhead '<id>': ` for a head) and warnings come back in `warnings`.

### 14.2 RPC additions

| RPC | Addition |
|-----|----------|
| `cam_library_get` (machine) | param `head`; result adds `machine_kind`, `head`, `machine` (core wire `Machine`), `post_dialect`, `post_overrides`, `fit` (warnings); `kind` stays `"machine"` |
| `cam_library_save` | result adds `warnings` |
| `cam_library_apply` (machine) | param `head`; sets the post with `post_options.overrides` = the profile's `post_overrides`; result adds `head`, `warnings` and a `note` when the profile is unverified |
| `cam_library_list`/`search` (machine) | summaries add `verified`, `based_on`, `heads` |
| `cam_post` | starts from the job's `post_options.overrides` when it posts with the job's dialect; call `options.overrides` merge over them |

An unknown head id is `invalid_params`.

### 14.3 PostConfig fields and dialects

`PostConfig` (and `cam_post_dialects` JSON) adds `first_line` (emitted before `%`),
`program_trailer` (after the closing `%`; `{max_feed}` = the highest feed posted), `max_line`
(0 = no limit), `ihs` (initial-height-sense block before each pierce; `{top}` = stock top in
the work frame), `thc_on`/`thc_off` (torch height control around cutting moves), and lists
`dwell_seconds`, `length_offset`, `arc_full_circle_ijk`. When `arc_full_circle_ijk` is false a
full circle is posted as two half arcs. A canned drill cycle is used only when
`drill_cycle_code` is set.

Dialects added: `carbide_motion`, `grblhal`, `fluidnc`, `masso` (G4 in milliseconds),
`uccnc` (G4 in milliseconds), `grbl_plasma` (cut head, plasma) and `firecontrol` (cut head,
plasma: `(v1.6-af)` first line, G38.2 IHS, H1/H0 THC, `(PS<feed>)` trailer, split circles).
`grbl` now matches stock Grbl 1.1: no mist code (an op asking for mist posts without it and
warns), no cutter compensation, `max_line` 80.

### 14.4 Post fit and refusals

`cam_post` refuses an unknown dialect (`unknown_post_dialect: <id>`) instead of posting
GRBL, and a program with a line longer than `max_line` (`post_line_too_long: line N has X
characters; <dialect> accepts M`). An override key that is not a post setting is ignored with
a warning. Fit errors: `turn_dialect_not_lathe`, `turn_dialect_requires_lathe`,
`post_dialect_requires_cut_head`, `post_dialect_process_mismatch`. Fit warnings:
`post_dialect_not_cut_head`, `post_dialect_no_rotary` (4/5-axis machine, 3-axis post),
`post_machine_no_tcp` (simultaneous 5-axis machine without TCP).

## 15. Exact 3D finishing, V-carve and medial-axis entry (additive)

No envelope changes shape; these are behaviour guarantees of existing operations.

- `parallel3d`, `contour3d`, `radial3d`, `spiral_finish3d` and `scallop3d` place the tool by
  exact cutter-to-triangle contact (OpenCAMLib drop-cutter; `contour3d` uses its waterline)
  when the engine is built with it (`CHUDWARE_WITH_OCL`, the default for native builds).
  Every cut point then touches the mesh within floating-point error and never enters it;
  between points the path is refined until the chord stays within `tolerance`. Builds
  without it (WASM) keep the height-field placement.
- Tool shapes used for contact: flat (`endmill_flat`, `slot_mill`, `face_mill`), ball
  (`endmill_ball`, with a tapered shank when `taper_angle` and `shank_diameter` are set),
  bull nose (`endmill_bull` with `corner_radius`), and cones (`vbit`, `chamfer_mill`,
  `spot_drill`, `center_drill` from `tip_angle`). Any other tool type
  falls back to the height field.
- `stock_to_leave` on these operations offsets the cutter itself, so the left skin is a
  true offset of the surface, not a vertical lift.
- `contour3d` loops come from the waterline of the mesh at each level, outside the solid
  only; loops inside a closed solid are dropped.
- `engrave` gains `extra.vcarve` (`0|1`): with a `vbit` that has `tip_angle`, it cuts the
  closed `geometry.regions` along their medial axis, depth from the local width
  (`r / tan(tip_angle / 2)`), capped by the bit and by `top_z - bottom_z`. Areas wider than
  the cap are left at the cap depth with a warning; other tools are a generation refusal.
- `adaptive2d` enters at the centre of the largest circle inscribed in the region, and
  shrinks the entry helix to fit it (warning when it has to).
- `cam_simulate` removes stock with the tool's profile (ball, bull nose, cone), so a ball
  finish no longer reports gouges a flat disc would have made.

## 16. Cutter and stock editing (additive)

Job tools and stocks are validated by the core whenever an op writes them.

- `add_tool` and `update_tool` refuse with `invalid_tool` when `cam::tool_problem` reports one:
  `number < 1`, `diameter <= 0`, `corner_radius` outside `[0, diameter/2]`, `tip_angle` outside
  `[0, 180)`, `flutes < 0`, a negative length or diameter (flute, shoulder, overall, shank,
  holder), or a flute/shoulder length longer than a positive `overall_length`. Messages start
  `T<n>: `.
- `add_setup`, `update_setup` (with `stock`) and `set_stock` (except `from_sim`) refuse with
  `invalid_stock` when `cam::stock_problem` reports one: a negative or non-finite allowance, an
  empty material, a `box`/`box_offset` whose `max` is not above `min` on every axis (an all-zero
  `box_offset` is an unresolved allowance and passes), or a `cylinder` (or a `cylinder_offset`
  with a radius or height set) without `radius > 0` and `height > 0`.
- `cam_tree` tool rows carry `detail`: the full tool record (`Tool::to_json`).
- The machining library gains the kind `stocks` (`kind: "stock"` in search/save/get/apply).
  An entry is `{id, name, stock}` where `stock.type` is `box`, `box_offset`, `cylinder` or
  `cylinder_offset`; `from_solid` is refused. Summaries report `stock_type`, `material` and
  `allowance` (`{off_xy, off_ztop, off_zbot}`), `size` (box) or `radius`/`height` (cylinder).
- `cam_library_apply(kind: "stock", setup_id?, material?)` emits one `set_stock`. A fixed
  stock is set as saved. An allowance stock is sized around the setup's part, taken from its
  current resolved `box_offset` (extent less its allowances); without one it is `invalid_op`.
  A `cylinder_offset` becomes a `cylinder` around that part (radius = half the larger XY span +
  `off_radial`, height = Z span + 2 x `off_axial`).
- The MCP `cam_set_stock`/`cam_new_job` part allowance now stays `type: "box_offset"` with its
  resolved `min`/`max` (it was written as `box`, which dropped the allowances on read).

## 17. Operations from the part (additive)

- `cam_auto_operation {doc_id, part_doc_id, type | template, setup_id?, tool_number?, operation?,
  vcarve?, process?, part?}` → `{revision, tree, setup_id, setup_created, op_ids, tool_number,
  notes[]}` adds an operation from the part document `part_doc_id`: it extracts the geometry the
  type needs, uses `setup_id` when its machine can run the type (else another setup that can, else
  a new one), picks or adds a cutter of the right kind and fills in heights.
  - `tool_number` is a preference; a cutter of the wrong kind is not used. `operation` fields are
    written over the planned ones. `process` is `laser`, `plasma` or `waterjet` for `cut2d`.
  - `template` is a library template id: its recipe, cutter and cutting data go on this part's
    geometry. Holes the template's cutter does not fit are skipped with a note.
  - `drill` and `bore2d` split holes by diameter and may add several operations.
  - A setup whose `box_offset` stock was never measured takes this part's size.
  - `face`, and 3D roughing in a setup without a `face` operation, start at the top of the stock;
    other milling starts at the top of the part. Clearance and retract are above the stock.
  - One call is one undo step (one per operation with a `template`). A refusal, `no_geometry` when
    the part has nothing for the type, leaves the job as it was.
- `cam_tree` operation rows carry `detail`: the operation record with its geometry reduced to
  counts. Setup rows carry `workholding`.
- `cam_redo` advances the job revision, as `cam_undo` does.
- `cam_extract` gains the kinds `walls` (`{rails:[{bottom, top}..]}`, slanted ruled walls for
  `swarf`) and `wrap` (`{radius, contours, depth}`, outlines on the largest cylinder about X,
  unrolled for `rotary_wrap`). Neither is part of `all`.
- `pocket3d` and `adaptive_clear3d` rough a part: at every depth they clear the setup's stock
  outline (grown by the cutter diameter; the mesh's box when the stock has no size) less the part
  seen from above. A mesh wound around air (a bare cavity surface) is still cleared inside its
  slices. Before, the inside of every slice was cleared, which for a solid is the part.
  They also stop at the part's upward flat faces, skip a depth where no stock is left outside the
  part, and fail with "nothing to clear" when no depth has any.
- Simulated rapids of ball, bull-nose and V cutters use the tool's profile, not its full diameter.
- `incomplete` on simulate and post results means an operation was left out. `warnings` alone do not.
- Clearing rings of `pocket2d` and `adaptive2d` link at depth only where the cutter stays inside
  the region; otherwise they retract over the island between.
- `cam_generate` takes `include_moves` (default true). With false each toolpath has `move_count` and
  `moves_by_kind` (`{kind: count}`) instead of `moves`; its other fields are the same.
- A mesh whose triangles use vertices it does not have is refused (`invalid_geometry` when an operation
  is added or changed). The MCP tool `cam_add_operation` takes `geometry.extract`, a kind (`mesh`,
  `section`, `profile`, `walls`) or `{kind, z, deflection}`, and reads that from the job's part.
- `cam_generate` takes `pack_moves` (default false), for a caller that draws the paths. Each toolpath then
  has the fields of `include_moves` false and `packed_moves` instead of `moves`, a fraction of the size:
  - `kinds`, one letter per move: `R` rapid, `L` lead, `C` cut, `P` plunge, `2` and `3` arcs (G2, G3),
    `U` retract, `D` dwell, `T` tool change;
  - `to`, `[x, y, z, ...]` of every move; `centers`, `[x, y, z, ...]` of the arcs in order; `dwells`, the
    seconds of the dwells in order;
  - `feeds`, `[count, feed, count, feed, ...]`: that many moves in a row have this feed (0 = none).
  Spindle speed, tool axis and marking are not in it. An engine without `pack_moves` sends `moves`.
- `cam_post` takes `include_gcode` (default true). With false the reply has `gcode_digest` instead of
  `gcode`: `{lines, bounds: {x, y, z: [min, max]}, feed_min, feed_max, tool_changes}`.
- `cam_simulate` takes `part_doc_id`, an open part whose mesh the gouge check compares against, in place
  of `part_mesh`. When it has no mesh, the reply says why in `part_mesh_error` and the simulation runs
  without the check.
- `cam_save` refuses a job that `cam_open` would refuse, with an `io_error` that says "not saved", and the
  file that was there stays as it was. The archive is written beside the target and then put in its place.
- `job.json` may hold 256 MB less 64 KB of text (it was 64 MB), 512 MB as parsed values and 128 levels. Values
  count as 16 bytes each, plus the length of strings and keys and a fixed part for every string (48), key (80),
  object (64) and array (32). This replaces the limit of 1,000,000 values, which a plate with about 600 holes
  and two 3D operations exceeded. All other limits of the archive are unchanged.
