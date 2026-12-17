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

## 9. `aicad.cam_library/1` — machining library (additive)

A persistent library of reusable **tools**, **holders**, operation **templates** and
**machines**, shared by every job. Producer: `core/cam/library.*`; MCP wrappers
`cam_library_*` in `services/mcp/cam_tools.py`.

### 9.1 Layers and locations

| layer | location | writable |
|---|---|---|
| builtin | `MachineDB` presets (§5), listed as `kind: machine` | no |
| starter | `core/data/cam/library.json`, installed as `<exe dir>/assets/cam/library.json`; hostd exports it as `CHUDWARE_BUNDLED_CAM_LIBRARY` | no |
| user | `CHUDWARE_CAM_LIBRARY`, else `<data root>/cam/library.json` (`%APPDATA%/Chudware` on Windows, `$XDG_DATA_HOME/Chudware` or `~/.local/share/Chudware` elsewhere) | yes |

Entries merge by `id` per kind in the order builtin → starter → user; a later layer
shadows an earlier one. A missing file is an empty layer. A malformed user file is
reported in `warnings` when listing and makes every write fail with `parse_error`; the
file is never overwritten.

### 9.2 File shape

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
        "insert": { },                           // turning tools, §9.3
        "head": { }                              // laser / plasma / waterjet heads, §9.3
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

### 9.3 Tool `insert` and `head` (additive `Tool` fields)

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

### 9.4 RPCs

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

### 9.5 Format mapping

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
