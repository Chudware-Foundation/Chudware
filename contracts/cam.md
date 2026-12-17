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

## 9. Sheet metal: `aicad.sheet_flat/1` and `aicad.bend_plan/1` (additive)

Producers: `core/cam/sheet_metal.{h,cpp}` (OCCT-free) and the OCCT adapter
`core/cam/sheet_extract.cpp`. Lengths mm, angles degrees, forces kN.

### 9.1 RPCs

| method | params | result |
|---|---|---|
| `cam_sheet_metal_flat` | `{doc_id, tolerance?=0.01, setup?}` | `aicad.sheet_flat/1`, plus `setup` (the `cam_sheet_setup` result) when `setup` is given |
| `cam_sheet_setup` | `{flat \| doc_id, process?="laser", cam_doc_id?, margin?=10, etch_bends?=false, kerf?, post?, name?, setup_name?}` | `{doc_id, created, revision, setup_id, op_ids[], tool_number, tree}` |
| `cam_bend_plan` | `{flat \| doc_id, punch?, die?, press?, min_flange_factor?=0.7, uts_mpa?, max_search?=20000}` | `aicad.bend_plan/1` |

`doc_id` names an open part. Its developed blank is the latest `sm_flat_pattern` result;
without one, a flat pattern is developed from a copy of the history (the part is not
changed) and `auto_flattened` is `true`. A part that cannot be flattened is refused with
`invalid_op`. Malformed `flat` or options are refused with `invalid_op` naming the field.

### 9.2 `aicad.sheet_flat/1`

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

### 9.3 Cutting setup

`cam_sheet_setup` adds one setup: machine kind `laser` | `plasma` | `waterjet` (kerf
0.2 / 1.5 / 0.9 mm unless `kerf` is given), stock `box` = blank bbox grown by `margin`
in X/Y and Z = 0..thickness with the blank's CAM material (`steel_mild` when unknown),
and `cut2d` operations in cutting order: `Cut holes` (comp right, when there are holes),
`Cut outline` (comp left), and with `etch_bends` `Etch bend lines` (open paths, comp on,
`power` 0.1, `extra.purpose: "bend_mark"`; only for heads with power control). The head
tool reuses a tool of the same type in the job or takes the next free number. Without
`cam_doc_id` a new CAM document is created (`created: true`).

### 9.4 `aicad.bend_plan/1`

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
