# Contract: Feature Parameters — v1

> The single source of truth for every feature's `params`/`refs`, consumed by THREE parties:
> Python compilers (`engine/doc/features/*`), C++ PropertyManager forms, and the M9 AI modeler's
> few-shot examples. Field order here IS the PM form order.
>
> Notation: `dim` = dimension value object `{value, expr}` (doc_schema §0). `sel(kinds…)` =
> selector restricted to those kinds. `[x]` = array. Defaults in parentheses.

## Datums

### `plane`
- params: `method: "offset"|"angle"|"three_point"|"midplane"` ("offset") · `offset: dim` (10) ·
  `angle: dim` (45, method=angle) · `flip: bool` (false)
- refs: `base: sel(face[plane], datum)` (offset/angle/midplane #1) · `second: sel(face, datum,
  edge)` (angle hinge edge; midplane #2) · `points: [sel(vertex)]×3` (three_point)
- compiler: `core/doc/document.cpp::compile_plane` → build123d `Plane`
- errors: non-planar base; colinear points.

### `axis`
- params: `method: "cylinder"|"two_points"|"edge"|"plane_intersect"` ("cylinder")
- refs: `a: sel(face[cylinder,cone], vertex, edge, datum)` · `b: sel(vertex, datum)?`
- compiler: `compile_axis` → `Axis`

### `point`
- params: `method: "vertex"|"center"|"on_face"` · `uv: [f,f]?` (on_face)
- refs: `target: sel(vertex, edge[circle], face)`

### `csys`
- params: — · refs: `origin: sel(vertex, datum)` · `x_dir: sel(edge, datum)?` · `y_dir: …?`

## Sketch

### `sketch`
- params: `entities: [Entity]` · `constraints: [Constraint]` (doc_schema §3) ·
  `external_refs: [ExternalRef]?` (doc_schema §3.5 — associative Convert Entities records;
  written by the `sketch_convert` op, re-projected on every rebuild, `stale:true` on a
  non-resolving source with last-good geometry kept + a feature-status warning)
- refs: `plane: sel(face[plane], datum)`
- compiler: `core/doc/document.cpp` — solve → wire graph → closed-loop region detection →
  pickable region faces (AICM pseudo-body `sketch:<id>`).

### `sketch3d` (3D free-space sketch)
- params: `entities: [Entity3D]` · `constraints: [Constraint3D]` (doc_schema §3B) — world-mm
  coordinates, NO plane ref (free space).
- refs: — (none).
- compiler: C++ only — `core/sketch/sketch3d.cpp` (solve) + `core/geom/profile3d.cpp` (chain
  non-construction line/arc/spline entities into 3D wires by endpoint proximity, tol 1e-4).
  Never a body; produces ordered wire chains a downstream `sweep` consumes as `path` or
  `guides[]` entry (loft guides: reserved — the loft compiler does not consume guides yet).
- referencing a wire: a bare feature-id ref takes the single chain (a multi-chain sketch3d is
  rejected loudly); `{"feature":"<fid>","wire":<k>}` selects chain k (deterministic order:
  wire 0 = the chain containing the earliest-authored entity).
- errors: non-convergent solve; a consuming sweep raises on no/ambiguous wire.
- GUI/RPC contract: [sketch3d_gui_contract.md](sketch3d_gui_contract.md) (health/drag RPCs,
  entity/constraint JSON, examples).

## Primitives (AI/quick-start path; SolidWorks purists use sketch+extrude)

### `box`
- params: `length: dim` (20) · `width: dim` (20) · `height: dim` (20) · `centered: bool` (true)
- refs: `at: sel(datum, vertex)?` (default origin)
### `cylinder` — `radius: dim` (10) · `height: dim` (20) · `centered: bool` (true); refs `at?`
### `sphere` — `radius: dim` (10); refs `at?`
### `cone` — `r1: dim` (10) · `r2: dim` (0) · `height: dim` (20); refs `at?`
### `torus` — `major_r: dim` (15) · `minor_r: dim` (3); refs `at?`
- compiler: `core/doc/document.cpp`; first solid-producing feature creates Body1, later ones
  default `merge:true` (fuse) — params include `merge: bool` (true) · `mode: "boss"|"cut"` ("boss").

## Sketched features

### `extrude`
- params: `mode: "boss"|"cut"` ("boss") · `end: "blind"|"through_all"|"mid_plane"` ("blind") ·
  `depth: dim` (10, blind) · `flip: bool` (false) · `draft: dim` (0) · `draft_outward: bool`
  (false) · `merge: bool` (true)
- refs: `profile: [sel(region, face[plane])]` (≥1)
- compiler: `core/doc/document.cpp` → `extrude(...)`; draft via `BRepOffsetAPI_DraftAngle` post-op;
  cut = boolean subtract; through_all = 1.05× bbox extent both ways as needed.
- errors: open profile (region detection failed); cut removes nothing (warn).

#### `extrude` — C26-B additions (implemented; supersede where noted)
- Start condition (W-overhaul): `start: "sketch_plane"|"offset"|"from_reference"|
  "offset_from_reference"` ("sketch_plane") · `start_offset: dim` (0, used by `offset` and
  `offset_from_reference`). `refs.start_ref: sel(face[plane], datum)` is required by the
  reference start modes. V1 accepts only planar faces/datum planes parallel to the sketch plane;
  non-planar targets produce a contained error.
- `end` extended: now `"blind"|"through_all"|"mid_plane"|"up_to_next"`. `up_to_next` extrudes
  until the first surface of the existing body along the direction (requires a body — clean
  error `"extrude: up_to_next requires an existing body"` otherwise).
- Reference end conditions (W-overhaul): `end` and `end2` also accept `"up_to_reference"` and
  `"offset_from_reference"`. `refs.end_ref` / `refs.end2_ref` are planar face/datum targets;
  `end_offset` / `end2_offset` are used only for the offset-from-reference variants. V1 requires
  reference planes parallel to the profile plane and computes depth as signed distance along the
  extrusion direction plus the optional offset.
- Second direction (opposite of direction 1, which `flip` controls):
  `end2: "none"|"blind"|"through_all"|"up_to_next"|"up_to_reference"|
  "offset_from_reference"` ("none") · `depth2: dim` (10, used when `end2 == "blind"`). When
  `end2 != "none"` a second tool is built from the same profiles along the negated direction and
  applied together (boss: union both; cut: subtract both).
- `mid_plane` semantics confirmed/normative: `depth` is the TOTAL height (±depth/2 each side of
  the sketch plane). (Implementation already did this; verified, kept.)
- Draft is now IMPLEMENTED (no longer deferred) via build123d `extrude(..., taper=°)`
  (`Solid.extrude_taper`). Sign convention: default inward draft (`draft_outward=false`) →
  POSITIVE taper (profile narrows toward the extrude direction, smaller top, matching SolidWorks
  default); `draft_outward=true` → NEGATIVE taper (profile grows). Draft applies to `blind` and
  `mid_plane` only; for `through_all`/`up_to_next` it is IGNORED with a resolved note
  `resolved._draft_note` (SolidWorks greys it out there too).
- `resolved` (echoed for the PM to display) is extended: `{"depth": effective_amount,
  "taper": <signed °>, "depth2": <amount2 when end2 != none>, "_draft_note": <when ignored>}`.
- up_to_next realization: boss uses the library path `extrude(face, until=Until.NEXT,
  target=body, dir=…)` (void-fill to next face); cut uses a manual nearest-solid-slab subtract
  (a full-length linear column ∩ body, nearest slab along the cut direction) because the library
  `Until.NEXT` fills the next void and isn't directly subtractable.

### `revolve`
- params: `mode: "boss"|"cut"` · `angle: dim` (360) · `flip: bool` (false) · `merge: bool` (true)
- refs: `profile: [sel(region)]` · `axis: sel(edge[line], datum, region-line)` — axis must not
  cross profile interior (error).
- compiler: `core/doc/document.cpp` → `revolve(...)`

### `sweep`
- params: `mode: "boss"|"cut"` · `orientation: "follow_path"|"frenet"|"keep_normal"`
  ("follow_path") · `merge: bool`
- refs: `profile: [sel(region)]` · `path: sel(edge, region-chain) | <sketch/curve/sketch3d
  feature id> | {"feature":fid,"wire":k}` (a 2D sketch wire, a helix/spiral curve feature, or a
  `sketch3d` wire chain) · `guides: [sel(region) | {"feature":fid,"wire":k}]?` (0 or 1 — a
  single guide curve; a 2D sketch, curve feature, or `sketch3d` chain. The guide overrides the
  orientation law and drives profile orientation + SCALING along the path; must differ from the
  path; >1 guide rejected loudly).
- compiler: C++ `core/doc/document.cpp` sweep branch → `geom::sweep_profile`
  (`BRepOffsetAPI_MakePipeShell`; guided mode uses `SetMode(guide, CurvilinearEquivalence,
  BRepFill_ContactOnBorder)` so the profile scales to follow the guide).
- errors: self-intersecting sweep; zero-volume sweep (profile not at path start — gap distance
  named); guide == path; ambiguous multi-chain sketch3d ref without a `wire` index.

### `loft`
- params: `mode: "boss"|"cut"` · `ruled: bool` (false) · `merge: bool`
- refs: `sections: [sel(region, face)]` (≥2, ordered; PM well preserves pick order)
- compiler: `core/doc/document.cpp` → `loft()` / `ThruSections`

### `helix` (curve feature; consumed by sweep)
- params: `pitch: dim` (5) · `height: dim` (20) · `turns: dim?` (null → height/pitch) ·
  `taper: dim` (0) · `start_angle: dim` (0) · `ccw: bool` (true)
- refs: `base: sel(edge[circle], face[cylinder])`
- compiler: `core/doc/document.cpp` → `Helix(...)`; produces an edge body (pickable as sweep path).

## Dress-up

### `fillet`
- params: `radius: dim` (2)
- refs: `edges: [sel(edge)]` (≥1)
- compiler: `core/doc/document.cpp::compile_fillet`; **auto-clamp retry** (halve ×3, floor 0.2 mm,
  warning surfaced) — generalizes the proven `kernel._wrap_edge_op` behavior.

#### `fillet` — C30-A additions (implemented; variable size)
- Optional `radius2: dim` (absent/0/equal-to-radius → constant path, untouched). When present and
  `!= radius`, the fillet becomes **variable size**: `radius` applies at each edge's START vertex,
  `radius2` at its END vertex, with a linear radius law between them. build123d has no
  variable-radius wrapper, so this path drops to raw OCP `BRepFilletAPI_MakeFillet.Add(r1, r2,
  edge)` and re-wraps the result as a build123d `Solid`.
- Edge START/END come from OCCT topology direction and may feel arbitrary (SolidWorks shows a
  draggable handle per vertex; v1 exposes the two numbers and documents this honestly — to flip
  which end gets which radius, swap the two values).
- Auto-clamp retry: on OCCT failure, BOTH radii halve in lockstep (×3, floor 0.2 mm on either).
- `resolved` gains `radius2` (effective end radius after any clamping) on the variable path.

### `chamfer`
- params: `length: dim` (1) · `kind: "equal"` (frozen v1; `two_dist`/`dist_angle` reserved)
- refs: `edges: [sel(edge)]`

### `shell`
- params: `thickness: dim` (2) · `outward: bool` (false)
- refs: `remove: [sel(face)]` (may be empty = hollow closed shell)
- compiler: `offset(solid, -t, openings=faces)`; OCCT failures get the guidance string
  ("shell before fillet often succeeds where after fails").

### `draft`
- params: `angle: dim` (2)
- refs: `neutral: sel(face[plane], datum)` · `pull: sel(face[plane], datum, edge)` (direction
  source; its normal/dir) · `faces: [sel(face)]`
- compiler: `BRepOffsetAPI_DraftAngle` (NOT build123d `Draft` — that's a 2D helper).

### `hole`
- params: `style: "simple"|"cbore"|"csink"|"tap"` ("simple") · `standard: "M2"…"M12"|"custom"`
  ("M3"; table sets diameter, cbore/csink dims per ISO) · `diameter: dim` (3.4, custom) ·
  `end: "through_all"|"blind"` · `depth: dim` (10, blind) · `cbore_d: dim?` · `cbore_depth: dim?`
  · `csink_d: dim?` · `csink_angle: dim` (90) · `thread_callout: str?` (cosmetic, BOM/callout only)
- refs: `face: sel(face[plane])` · `positions: sel(region) | [sel(vertex)]` — a sketch of points
  on that face (preferred: `positions_sketch: feature-id`)
- params may also carry `positions: [[u,v], …]` (mm, face-local; the common agent form). The
  [u,v] frame is **normative and deterministic** (W2): origin = the area centroid of the face's
  **outer boundary only** (already-cut holes never shift it); `u` = world **+X** projected into
  the face plane (world **+Y** when the plane is ⟂X); `v` = `n×u`, right-handed around the
  **outward** normal. Top face: u=+X, v=+Y; front (−Y) face: u=+X, v=+Z. `bolt_circle` uses
  the same frame (`start_angle` measured from `u`).
- params may instead carry `world_points: [[x,y,z], …]` (mm, WORLD frame; mutually exclusive
  with `positions`/`points` — both refuse by name). A world point names the bore **axis**:
  the compiler projects it along the face normal onto the face plane and maps it into the
  [u,v] frame above (`u = (p−origin)·u`, `v = (p−origin)·v`). A point more than **0.01 mm**
  off the plane is projected and the distance reported in the feature warning. When the axis
  misses the resolved face and `refs.face` is a WORD query (no `sid`), the bore enters the
  planar face of the body with the same outward normal (within 1e-6 rad) whose interior holds
  the axis crossing and that lies furthest along the normal (the face the drill meets first);
  the substitution is named in the warning, so one feature can drill several boss tops at one
  or several heights. A `sid` query or a concrete pick stays strict. An axis that enters no
  such face is refused by name (`hole: world_points[k] …: the bore axis through it crosses …
  OUTSIDE the face`). `bolt_circle` takes `world_center: [x,y,z]` for the ring centre under
  the same projection (omitted = the face centre; the centre may sit in an opening; no face
  substitution).
- compiler: `core/doc/document.cpp` → `Hole/CounterBoreHole/CounterSinkHole` at each point.

## Patterns & mirror — tool-body semantics (normative)

The compiler caches each feature's **tool body** (the solid it fused or subtracted). Patterns
transform the SEED FEATURES' tool bodies and re-apply the same boolean per instance — this is
"geometry pattern" semantics: fast, robust, no per-instance re-solve.

### `linear_pattern`
- params: `count1: int` (2, ≥1) · `spacing1: dim` (20) · `count2: int` (1) · `spacing2: dim` (20).
  Use negative spacing or a negative direction to reverse a pattern.
- refs: `dir1: sel(edge[line], datum-axis)` · `dir2: …?` · `features: [feature-id]` (≥1, must
  precede this feature)

### `circular_pattern`
- params: `count: int` (4) · `angle: dim` (360, total) · `equal_spacing: bool` (true) ·
  `reverse: bool`
- refs: `axis: sel(edge, face[cylinder], datum-axis)` · `features: [feature-id]`

### `mirror`
- params: `merge: bool` (true)
- refs: `plane: sel(face[plane], datum)` · `features: [feature-id]` OR `bodies: [sel(body)]`
  (exactly one of the two)

### Assembly patterns: `asm_linear_pattern` / `asm_circular_pattern`
- Same params; refs `components: [component-id]` instead of features. Live in
  `AssemblyDocument.features`.

## Multi-body

### `boolean`
- params: `op: "combine"|"subtract"|"intersect"` · `keep_tools: bool` (false)
- refs: `targets: [sel(body)]` (≥1) · `tools: [sel(body)]` (≥1, subtract/intersect)

## Sheet Metal

The first sheet-metal feature (`sm_base_flange`) establishes the part as sheet metal: a
uniform-thickness sheet with a stored thickness + k-factor that later flanges inherit. Flanges
build TRUE solid geometry (a cylindrical bend region of the given inner radius + a flat tangent
wall, both at sheet thickness) and additionally record per-bend data for a future flat-pattern
unfold.

**Bend math** (canonical mm/deg). For inner radius `R`, thickness `T`, k-factor `K` (neutral fibre
at `K·T` into the thickness), and bend interior angle `θ`:
- neutral radius `Rn = R + K·T`
- **bend allowance** `BA = θ_rad · (R + K·T)` — the developed (flat) arc length of the neutral
  fibre through the bend; what the flat pattern consumes per bend.
- bend deduction `BD = 2·(R+T)·tan(θ/2) − BA` (the outside-setback convention; stored too).

### `sm_base_flange`
- params: `thickness: dim` (2) · `k_factor: dim` (0.45, 0..1) · `default_bend_radius: dim`
  (= thickness)
- refs: `profile: [sel(region)]` (≥1 closed sketch region)
- compiler: `core/doc/document.cpp::compile_sm_base_flange` → extrude the region(s) by
  `thickness`. Stores part-level `{thickness, k_factor, default_bend_radius}` on the body so edge
  flanges inherit them. `resolved`: `{thickness, k_factor, default_bend_radius, volume}`.
- errors: missing/open profile (no closed region); `thickness ≤ 0`; `k_factor` outside 0..1.

### `sm_edge_flange`
- params: `angle: dim` (90, in (0,180)) · `length: dim` (20, flat-wall length, EXCLUDING the bend
  region) · `radius: dim` (inner bend radius, default = sheet `default_bend_radius`) · `k_factor:
  dim` (inherited from the base flange) · `position: "material_inside"|"material_outside"|
  "bend_outside"` ("material_inside") · `flip: bool` (false)
- refs: `edge: sel(edge[line])` — a STRAIGHT edge on the sheet's thickness (side) face: the bend
  line.
- compiler: `core/doc/document.cpp::compile_sm_edge_flange` → builds a bend arc (inner radius `R`,
  sweep `angle`) tangent to the parent face + a flat wall of `length` tangent to the bend, at sheet
  thickness, as a cross-section prismed along the bend edge, then FUSED to the sheet body.
- `position` (mirrors SolidWorks "Flange Position", measured against the picked thickness-face
  plane): `material_inside` = the wall's OUTER surface is flush with that plane (bend eats inward,
  outside envelope unchanged); `material_outside` = the wall's INNER surface is flush (flange sits
  outside the original envelope); `bend_outside` = the bend's inner arc starts at the plane (bulges
  outward the most).
- `flip` reverses which side of the parent face the wall folds toward.
- amendment (v0.3.2): the sheet is cut back to the bend's start line before the fuse, so no square
  edge stays outside the bend arc, and a flipped fold (edge flange, hem and jog) starts on the sheet's
  opposite face, one thickness from the picked edge. A flipped `bend_outside` flange therefore connects. A sheet with
  no material left behind the bend start is a `FeatureError`.
- Stored bend record (per flange, for the future flat pattern): `{feature, angle, radius,
  thickness, k_factor, neutral_radius, bend_allowance, bend_deduction, wall_length, position, flip,
  bend_line:[[x,y,z],[x,y,z]], e_dir, length_dir, fold_dir}`. `resolved`: `{angle, length, radius,
  k_factor, bend_allowance, bend_deduction, neutral_radius, volume}`.
- errors (all contained `FeatureError`): no base flange / non-sheet part; dangling or curved
  (non-straight) bend edge; edge not on a `~thickness`-wide face; `radius ≤ 0`; `length ≤ 0`;
  `angle ∉ (0,180)`; degenerate placement where the flange is not connected to the sheet (e.g.
  `bend_outside` folded away — the union stays disjoint).

### `sm_hem`
- params: `type: "closed"|"open"|"teardrop"` ("closed") · `length: dim` (hem return length,
  ~5·thickness; clamped to ≥1.5·thickness) · `radius: dim` (inner bend radius; default ≈
  thickness/2 for `closed` so the two skins sit a material-thickness apart, else = thickness) ·
  `k_factor: dim` (inherited from the base flange) · `flip: bool` (false; which side the hem folds
  toward).
- refs: `edge: sel(edge[line])` — a STRAIGHT thickness-face edge (the fold line), resolved exactly
  like the edge flange's bend edge.
- compiler: `core/doc/document.cpp::compile_sm_hem` → walks a CONSTANT-THICKNESS strip centerline
  (a lead-in run, one bend, a return wall) in the bend-edge frame and prisms it along the edge, then
  FUSES it to the sheet. Hem types differ only in the bend sweep + radius: `closed` = 180° fold at a
  tiny radius (≈ T/2) so the return wall folds flat back against the sheet (gap ≈ thickness);
  `open` = 180° bend at the requested `radius`, leaving a visible standoff (≈ 2·radius + T);
  `teardrop` = the bend curls PAST 180° (≈ 235°) at `radius` to nearly close a round teardrop.
- amendment (v0.3.2): a teardrop's `length` is limited to 90 % of the distance at which its return
  wall would reach the sheet, `radius·(1 − cos 235°)/|sin 235°|`.
- Stored bend record (one, same shape as the edge flange) with `angle` = the bend sweep
  (180° / 235°) and `BA = θ_rad·(R+K·T)`, so the flat pattern develops the hem. `resolved`:
  `{_type, angle, length, radius, k_factor, bend_allowance, neutral_radius, volume}`.
- errors (contained `FeatureError`): no base flange / non-sheet part; dangling or curved bend edge;
  edge not on a `~thickness`-wide face; `radius ≤ 0`; bad `type`; degenerate placement (the hem is
  not connected to / adds no material to the sheet).

### `sm_jog`
- params: `angle: dim` (90, the jog bend angle, in (0, 90]) · `offset: dim` (10, the Z-step the end
  flange is raised by) · `length: dim` (20, the flat end-flange length after the jog) · `radius:
  dim` (inner bend radius, default = sheet `default_bend_radius`) · `k_factor: dim` (inherited) ·
  `position: "material_inside"|"material_outside"|"bend_outside"` ("material_inside") · `flip: bool`
  (false).
- refs: `edge: sel(edge[line])` — the STRAIGHT thickness-face bend line (as the edge flange).
- compiler: `core/doc/document.cpp::compile_sm_jog` → TWO opposing bends: bend UP by `angle`, a
  short inclined connector that climbs the `offset`, then bend BACK by `angle` so the end flange is
  PARALLEL to the original face but offset from it by `offset`, then a flat run of `length`. Built as
  a constant-thickness strip centerline and fused to the sheet. The connector length is solved so
  the net perpendicular rise (the two bend arcs' rise + the inclined run) equals `offset`; if
  `offset` is smaller than the two bend radii already produce, the connector is clamped tiny and the
  achievable step is echoed in `resolved.offset`.
- Stores TWO bend records (the up bend + the back bend), each `BA = θ_rad·(R+K·T)`, so the flat
  pattern develops BOTH. `resolved`: `{angle, offset (achieved), length, radius, k_factor,
  bend_allowance, neutral_radius, volume}`.
- errors (contained `FeatureError`): no base flange / non-sheet part; dangling or curved bend edge;
  edge not on a `~thickness`-wide face; `radius ≤ 0`; `length ≤ 0`; `angle ∉ (0, 90]`; bad
  `position`; degenerate placement.

### `sm_flat_pattern`
- params: `{}` (none). refs: none. Operates on the RUNNING sheet-metal body plus the per-bend
  records the edge flanges stored (`ctx.datums["_sheet_metal_bends"]`).
- compiler: `core/doc/document.cpp::compile_sm_flat_pattern` → UNFOLDS the folded part into
  its flat blank. The base flange is the fixed face; each flange is developed flat in the base
  plane. The bend records are SUFFICIENT — they carry `bend_allowance` (BA), the `bend_line`
  endpoints, and the `e_dir`/`length_dir`/`fold_dir` frame — so no re-derivation from the solid is
  needed. Method: rebuild the flat base block from the base broad face (the largest planar face ∥
  the base normal `e_dir × length_dir`; for `material_inside` it still spans the whole base), then
  for each bend lay a developed strip in that plane starting at the bend tangent line
  `tangent = bend_line[0] + length_dir·x0` and extending along `length_dir` by `BA + wall_length`
  (the bend region develops to BA; the wall keeps its length), at sheet thickness. `x0` is the
  flange-position setback mirroring the flange builder: `material_inside → −(R+T)`,
  `material_outside → −R`, `bend_outside → 0`. The result is a single planar sheet of `thickness`.
- **developed length** (the SolidWorks check): for one bend, the flat length along the flange
  direction = `base_length_to_bend + BA + wall_length`, where `base_length_to_bend` is the base
  extent minus the `|x0|` setback. The bend's projected/outer corner length is REPLACED by BA. For
  the canonical 60×40×2 + 90° flange (R=2, K=0.45, wall=20, `material_inside`): `x0 = −4`,
  base_to_bend = 36, `BA = (π/2)(2 + 0.45·2) = 4.5553`, `L_flat = 36 + 4.5553 + 20 = 60.5553 mm`.
- outputs: the FLAT solid (planar sheet) becomes the body. `resolved`:
  `{bend_count, thickness, flat_area, flat_volume, volume}` (`flat_area` = developed one-side broad
  area; `flat_volume` = `flat_area·thickness`). For the later flat-DXF / flat-view wave it stores
  `ctx.datums["_sheet_metal_flat"][fid] = {feature, thickness, bend_lines:[{feature, angle,
  bend_allowance, radius, line_start:[[x,y,z],[x,y,z]], line_end:[…]}], outline:[[x,y,z],…],
  flat_area, flat_volume, n_base, multibend}` — `bend_lines` are the per-bend flat lines (start =
  bend tangent, end = +BA), `outline` is the flat-blank boundary polyline.
- single vs multi-bend: single-level flanges (base + one or more edge flanges) unfold exactly. A
  flange off a flange (multi-level) is detected (its tangent line is off the base plane) and noted
  in `multibend`; it is developed at the correct size but its placement is best-effort.
- errors (contained `FeatureError`): no body / non-sheet-metal part; no bends (a flat sheet is
  already its own flat pattern — nothing to unfold); empty developed body.

## Weldments

A `weld_member` sweeps a structural PROFILE from the small profile library along the segments of a
sketch, producing weldment members (one solid per segment) with mitre corner trim and a stored
per-member length for the future cut list. Gusset / end-cap / weld-bead and the cut-list TABLE are
later waves. Canonical units mm/deg.

### Profile library (`core/geom/weldment.cpp`)
Each profile is a 2-D cross-section (outer boundary minus any inner void — hollow tubes are
genuinely hollow), drawn centred on its local origin and swept along +Z by the member compiler.
Dimension keys (mm) with their defaults:
- `square_tube`: `size` (20) · `thickness` (2) — hollow square. area = `size² − (size−2t)²`.
- `rect_tube`: `w` (40) · `h` (20) · `thickness` (2) — hollow rectangle. area = `w·h − (w−2t)(h−2t)`.
- `round_tube`: `od` (20) · `thickness` (2) — hollow round. area = `π((od/2)² − (od/2−t)²)`.
- `angle_L`: `leg` (30) · `thickness` (3) — equal-leg L (true L, not a filled square).
  area = `2·leg·t − t²`.
- `flat_bar`: `w` (40) · `thickness` (6) — solid bar. area = `w·t`.
- `c_channel`: `h` (50) · `w` (25) · `thickness` (3) — open C-channel (opening +X).
  area = `h·w − (h−2t)(w−t)`.

The analytic area of every profile matches its built-face area exactly (the cut-list mass roll-up
depends on this).

### `weld_member`
- params: `profile: str` (a library name; required) · per-profile dimension keys (mm; missing keys
  fall back to the library default) · `angle: dim` (0; profile rotation about the path) ·
  `justify: "center"|"corner"` ("center"; SolidWorks "Locate Profile" — `center` centres the
  section on the segment, `corner` hangs its lower-left bbox corner on the segment) ·
  `trim_corners: bool` (true).
- refs: `sketch: feature-id` (the source sketch; its raw OPEN line/arc segments become the member
  paths — closed loops like circles are skipped) · `segments: [entity-id]?` (default ALL segments).
- compiler: `core/doc/document.cpp::compile_weld_member`. Per segment: build the profile face,
  orient it perpendicular to the segment at its start (profile plane normal = path tangent), sweep
  along that one segment via OCCT `BRepOffsetAPI_MakePipe` → one member solid. Members are kept as
  SEPARATE bodies (an assembly of members), each appended to the rolling body list so it is
  individually addressable for the cut list.
- corner trim (joint type = **mutual mitre**): where two STRAIGHT members share a sketch vertex,
  both are cut by the mitre plane through that vertex (the plane bisecting the two outgoing
  tangents); each member is subtracted by the half-space on the OTHER member's side, so neither
  crosses the plane — a clean mitre with no interpenetration (pairwise intersection volume ≈ 0).
  Best-effort: a kernel hiccup leaves the member untrimmed rather than failing the feature.
  Limitations: straight (line) segments only (arcs sweep but butt at their ends); a 3+-member
  vertex trims each adjacent pair independently (no single fitted gusset); near-collinear members
  (≈180°) are left untrimmed.
- cut-list data: per-member records `{segment_id, profile, length, start, end, area, volume}` are
  stashed in `ctx.datums["_weld_members"][feature_id]` (`{profile, dims, members:[…]}`); the
  summary `{_member_count, _total_length, _total_volume, _section_area}` is echoed in `resolved`.
- errors (all contained `FeatureError`): unknown profile name; sketch missing / not compiled;
  sketch has no usable (open) segments; degenerate (zero-length) segment; degenerate profile
  dimensions (e.g. wall ≥ half the tube).

### `weld_gusset` (dress)
A triangular/polygonal reinforcing plate welded into an L-corner between two members. It is a
SEPARATE weldment body (welded in, not fused into a member).
- params: `thickness: dim` (5) · `d1: dim` (30; leg along member 1) · `d2: dim` (30; leg along
  member 2) · `type: "triangular"|"polygonal"` ("triangular"; polygonal clips the outer hypotenuse
  tip to a cut-corner pentagon) · `location: "centered"|"inner"|"outer"` ("centered"; shifts the
  plate ±½·thickness off the shared plane) · `offset: dim` (0; extra shift along the plane normal).
- refs: `faces: [sel(face)]` — **exactly two** planar face selectors, one on each member at the
  corner (the two coplanar faces facing into the corner, e.g. the members' top faces). Faces resolve
  against ALL current member bodies (members are separate bodies).
- compiler: `core/doc/document.cpp::compile_weld_gusset`. Recovers each member's axis as the picked
  face's longest in-plane edge; the corner apex = the near-intersection of the two axis lines; each
  leg points from the apex toward its face centre; the plate (right triangle `apex, apex+d1·leg1,
  apex+d2·leg2`, or the cut-corner pentagon for `polygonal`) is extruded by `thickness` along the
  shared-plane normal and appended as a new body. `resolved`: `{thickness, d1, d2, _plate_area,
  _triangle_area, volume}`.
- supported: the common L-corner of two non-parallel members (any orientation, recovered from the
  picks). Limitation: a member-to-face or 3-member junction is not specially fitted — pick the two
  faces whose shared plane you want the gusset to lie in.
- errors (contained): not exactly two faces; a non-planar pick; faces whose member axes are
  parallel/collinear (not a corner); a face selector that resolves on no body (dangling);
  thickness/leg ≤ 0; degenerate plate.

### `weld_end_cap` (dress)
A plate closing the open END of a hollow member (a tube). SEPARATE weldment body.
- params: `thickness: dim` (5) · `type: "outer"|"inner"` ("outer" mounts a plate covering the whole
  tube end ON the end face and extrudes outward; "inner" insets a plate matching the bore INTO the
  tube) · `offset: dim` (0; shift along the member axis) · `overhang: dim` (0; outer only — grows the
  plate past the profile on every side).
- refs: `face: sel(face)` — one planar member END face (its outline is the member's cross-section).
  Resolves against all member bodies.
- compiler: `core/doc/document.cpp::compile_weld_end_cap`. Outer: a plate from the end face's OUTER
  boundary (covers the whole end incl. the bore), optionally grown by `overhang`, extruded outward by
  `thickness`. Inner: a plate from the end face's INNER boundary (the bore), inset into the tube by
  `thickness`. `resolved`: `{thickness, overhang, _cap_area, volume}`.
- supported: square/rect/round hollow tubes (outer + inner) and solid sections (outer only).
- errors (contained): missing/dangling face; non-planar face; `inner` on a solid section (no bore);
  thickness ≤ 0; negative overhang; bad `type`.

## Escape hatches

### `script`
- params: `code: str` (build123d; executes in the existing forgiving kernel namespace; its
  `result`/`parts` become this feature's bodies — the legacy agent path lands here unchanged)
- refs: —

### `import`
- params: `source_path: str` · `format: "step"|"iges"|"brep"|"stl"` · `original_name: str?`
- refs: — · bodies are frozen (no upstream params).
- appended (code-level reality, `core/doc/session.cpp doc_import_file` / `core/doc/document.cpp`
  import compiler): `embedded_brep: str?` — base64 BRep blob of the imported solids, written at
  import time and PREFERRED over `source_path` at compile; each contained `TopoDS_SOLID`
  becomes its own body `<feature-id>#k`. Observed `format` values also include the mesh/foreign
  families (`3mf`, `obj`, `ply`, `gltf`/`glb`, `3dm`, `x_t`/`x_b`); mesh formats are sewn to a
  shell/solid at import (`formats.cpp mesh_to_shape`).

## Stretch: `rib`, `split` (implemented)

### `rib`
- params: `thickness: dim` (3) · `side: "both"|"one"` ("both"; both = the wall is centred on the
  sketch, one = grown to one side) · `draft: dim` (0; tapers the rib sides) · `flip: bool` (false;
  flips the one-sided thicken direction)
- refs: `profile: [sel(region)]` — a region selector naming the SKETCH whose **open** contour (a
  line, or a chain of lines/arcs near the gap it bridges) is the rib's silhouette trace. The PM
  profile well emits a 1-list (parity with extrude); the engine reads that sketch's raw open
  contour (NOT closed-region detection — a rib needs an open contour).
- compiler: `core/doc/document.cpp::compile_rib`. Robust v1: lift the open contour into its sketch plane,
  extrude it along the in-plane **drop direction** (perpendicular to the contour, toward the body's
  bbox centre) by 1.5× the body diagonal to make the rib **silhouette** face; **thicken** that face
  by `thickness` across the sketch-plane normal (centred for `both`, one-sided for `one`; `draft`
  tapers via build123d `extrude(..., taper=)`); **trim** the slab to the body's bounding box and
  **fuse** it to the running body. Gets a real connected rib on the common case (a line bridging two
  wall tops of a U-channel — the rib touches both walls, fuse-verified by a volume increase). `op` =
  "add"; `resolved`: `{thickness, draft, _rib_volume}`.
- supported: an OPEN planar contour whose drop direction reaches the body (line, or open
  line/arc chain). rejected (contained `FeatureError`): closed contour ("use an extrude/boss");
  no existing body; a contour that adds no material inside the part envelope ("does not bridge the
  body").
- limitation: the trim is to the body BOUNDING BOX (not the exact body silhouette), so the fuse —
  not the trim — defines the final rib boundary; the contour must overlap/bridge the existing walls.

### `split`
- params: `keep: "both"|"above"|"below"` ("both")
- refs: `tool: sel(face[plane], datum)` — a planar model face or a datum plane that divides the
  body. `+normal` of the plane defines "above".
- compiler: `core/doc/document.cpp::compile_split`. Realises the plane's two half-spaces as a large box
  on the +normal side: per running body `above = body ∩ half_space`, `below = body − half_space`.
  `keep="both"` → the body becomes TWO bodies; `above`/`below` → one. Every running body is split;
  a body the plane misses passes through unchanged. `resolved`: `{_split_bodies, _pieces_kept,
  keep_above, keep_below}`.
- supported: a single planar tool through one or more running bodies. rejected (contained
  `FeatureError`): no body; non-planar tool (via the plane resolver); a tool plane that intersects
  no body ("does not intersect any body").

## PM form conventions (all features)

Title = feature display name; header buttons OK (✓ accent) / Cancel (✗). Selector wells show
pick count + kind chips, active well highlights, right-click → clear. `dim` fields accept unit
suffixes (`25`, `1.5in`, `3/8in`) and `=expr` to bind an expression. Tab order = field order
above. Live preview: PM edits issue transient rebuilds (same path as `edit_feature`, not
committed until OK; Cancel restores via worker undo of the preview op).

## Assembly-merge primitives (append-only, 2026-09-04)

### `import` — body sub-selection (adds to the `import` params above)
- params (both optional): `keep_bodies: [int|str]` · `exclude_bodies: [int|str]`
- an entry is either a **1-based body ordinal** (matching the `<fid>`, `<fid>#1`, `<fid>#2`, …
  body order of the import) or a **body-name string** matched against `embedded_body_names`
  (written by `doc_import_file`; a name may repeat, and then every match is selected).
- semantics: with `keep_bodies` present, ONLY the listed bodies survive; `exclude_bodies` is
  applied afterwards and drops from whatever survived. Kept bodies are renumbered over the
  surviving set, so the first survivor is `<fid>` and the rest `<fid>#k`.
- dropped bodies are never registered: a downstream feature referencing one fails through the
  ordinary missing-body path, not silently.
- errors (compile): an unknown ordinal or name, a non-int/non-string entry, an empty
  `keep_bodies`, or a filter that drops EVERY body. Each message lists the full roster
  (`1:"Wheel", 2:"Hub", …`) — a silently ignored filter is how the wrong body ships.
- wire-through: `import_file` accepts both as TOP-LEVEL RPC params and copies them onto the
  feature; `edit_feature` on the same params re-filters on the next recompute (the filter is
  in the compiler, not the import call).

### `transform`
- params: `translate: [x,y,z]` ([0,0,0]) · `angle: dim` (0, DEGREES) ·
  `rotate: [x,y,z]` \| `axis: [x,y,z]` ([0,0,1]; `rotate` wins when both are given) ·
  `pivot: [x,y,z]` ([0,0,0] — a WORLD point, not body-relative) · `copy: bool` (false)
- `body: str?` — a top-level feature id read by the compiler (not a ref slot), defaulting to the
  current running body. Sub-body addressing uses the import/split body ids: `"<fid>#k"`.
  **One call moves ONE body** — placing N components takes N `transform` features.
- order: **rotate about `pivot`, then translate** ("orient, then place"). A rigid move is
  applied as a shared location (an instance), so N identical placed bodies still share one
  underlying shape.
- `copy:false` (default) moves the body IN PLACE and consumes the source; a later `transform`
  on the same source id composes on the moved result. `copy:true` keeps the original and adds
  the transformed duplicate as a NEW body (assembly instancing).
- zero motion (no `translate`, no `angle`) SUCCEEDS and records the body at its current pose,
  with a warning — it is the way to place an at-origin component explicitly.
- errors (contained): no `body` ref and no current body; a rotation with a zero-length axis; an
  empty result shape.

### `refine`
- `refs.body` is an optional body feature id or body selector; `params.body` is also accepted.
  Omit it to refine the current running body, including in a multibody part. There are no
  other parameters. The current-body restriction on explicit targets prevents reordering
  ordinal-based body material and appearance assignments.
- This editable, undoable feature replaces and supersedes its input, like an in-place
  `transform`. It unifies same-domain faces and edges on a topology copy without ShapeFix,
  sewing, BREP replacement, or B-spline concatenation. A successful no-change refinement
  retains the original shape and records a warning.
- `feature_status[].data` reports `attempted`, `changed`, `candidate_changed`,
  `before`/`after` face, edge and solid counts, validity, volume and bounds, the maximum
  bounding-box difference and tolerance, and `material_difference_mm3` with independent
  `removed`, `added` and `tolerance` values. `material_difference_checks` records each
  directional algorithm's completion, errors, warnings and residual validity, including
  available kernel diagnostics. In a refusal, available evidence and `refusal` remain on the
  failed status; `changed` means a result was actually accepted.
- Refuses invalid/non-solid inputs, incomplete or warning-bearing directional checks, invalid
  residuals, material or bounds drift, changed solid count or analytic types, missing operation
  history, and topology references or face finishes that cannot be shown to survive uniquely.
  Face finishes use final surviving-body ordinals; downstream operations whose final finish
  mapping cannot be established are refused rather than silently dropping a finish. Refine
  also refuses a downstream explicit modifier targeting its superseded input (including a
  no-change input); target the refine feature instead. Transform, heal and refine already
  follow in-place supersession. The directional boolean checks are tolerance-based validation,
  not an engineering certification of the part.

## Geometry repair (append-only, 2026-09-05)

### `heal`
A RECORDED ShapeFix repair of a broken body. Exists because a topologically invalid solid — the
motivating case was an imported STEP spine failing `check_geometry_health` with
`bad_orientation_of_subshape` — previously had no op at all, so the only moves available were
booleans, BREP round-trips and STL sewing: all wrong, all lossy, none recorded. The repair must
be a feature so it re-runs on every rebuild and is auditable; **never analyze an unrecorded
repair**.
- params (both optional): `tolerance: dim` (mm, default `1e-7` = OCCT `Precision::Confusion`;
  raise to `0.01`–`0.1` for a coarse import whose gaps are real) · `fix_small_edges: bool`
  (false — also runs `ShapeFix_Wireframe` to drop tiny edges and close wire gaps; opt-in
  because it REMOVES topology)
- `body: str?` — a top-level feature id read by the compiler (not a ref slot), defaulting to the
  current running body; sub-body ids (`"<fid>#k"`) work as for `transform`.
- pipeline: `ShapeFix_Shape` (precision = `tolerance`, max tolerance = `max(100*tolerance, 0.01)`)
  → optional `ShapeFix_Wireframe` → `ShapeFix_Solid` on each solid (the shell-orientation pass
  that fixes `bad_orientation_of_subshape`; a compound of solids is rebuilt from the healed
  members). `BRepCheck_Analyzer` runs before and after.
- semantics: the healed body REPLACES the input (`copy:false` semantics, exactly like
  `transform`) — the source id is consumed and superseded, so a later `transform`/`heal` composes
  on the healed result. Leaving the broken original alive would keep exporting the broken one.
- result record — `feature_status[].data`:
  `{fixed: bool, before: {valid: bool, issues: [str]}, after: {valid: bool, issues: [str]},`
  `volume_before: float, volume_after: float, tolerance: float, fix_small_edges: bool}`.
  `issues[]` are BRepCheck status NAMES (`bad_orientation_of_subshape`, `not_closed`,
  `free_edge`, …), de-duplicated in first-seen order; `fixed` is true only when the body was
  invalid before and is valid after.
- never regresses a body: if the input was already BRep-valid and ShapeFix made it worse, the
  body is left UNCHANGED with a warning. A partial repair (invalid before AND after) succeeds
  and warns, naming the residual issue count.
- errors (contained): no `body` ref and no current body; `tolerance <= 0`; an empty result shape.

### `heal` — escalation ladder and refusal (append-only, 2026-09-05)

ShapeFix alone is not sufficient. The live CD-100 Stage 5 frame spine (body 47) imported with
144 of its 344 edges traversed the SAME way by both adjacent faces; the five-point tolerance
ladder above either changed nothing or, at `0.1`, destroyed 99 mm^3 and invented three new
defect kinds. `heal` therefore takes four further OPT-IN repairs, each recorded, applied in this
fixed order after the ShapeFix pass:
- `sew_tolerance_mm: dim?` (null = off) — `BRepBuilderAPI_Sewing` over the FACES, so edge
  sharing is re-derived from geometry instead of preserving the stored (wrong) one.
- `fix_orientation: bool` (false) — flood-fill the face-orientation graph (every manifold edge
  must be traversed oppositely by its two faces), then re-wrap each shell outward. Purely
  topological: no surface is rebuilt, so area and analytic surface types survive exactly.
  Records `orientation: {faces_flipped: int, conflicts: int}`; `conflicts > 0` means the input's
  edge sharing is self-CONTRADICTORY and no flag repair can satisfy it.
- `rebuild_solid: bool` (false) — re-derive the solid from its faces with `BOPAlgo_MakerVolume`
  (intersect + rebuild every enclosed cell with a geometrically-derived orientation). The
  `conflicts > 0` answer. Records `rebuild: {lumps: int, kept_volume_mm3, discarded_volume_mm3,
  discarded_pct}`; the principal lump is kept.
- `unify_faces: bool` (false) — `ShapeUpgrade_UnifySameDomain` over the result, to merge the
  same-domain faces a rebuild leaves split.
- `max_volume_change_pct: dim?` (0.5) — the refusal budget, in percent.

The volume budget is judged on ORIENTATION-NORMALIZED volume, never on the raw integral: a
signed integral over a shell whose faces disagree about which side is material is not a volume
(one reversed face on a 24000 mm^3 box reads 16000). Each side whose BRepCheck issues include an
orientation defect is therefore re-measured after a flood-orientation of a COPY (topology only),
and the budget applies to that. Added to `feature_status[].data`:
`{material_volume_before, material_volume_after, material_change_pct,
volume_reading_trustworthy_before, volume_reading_trustworthy_after, volume_change_pct,
area_mm2/bbox/bad_edges inside before|after, area_change_pct, bbox_shift_mm,
sew_tolerance_mm, fix_orientation, rebuild_solid, unify_faces, max_volume_change_pct}`.

REFUSAL supersedes the "left UNCHANGED with a warning" line above: a repair that hands back
something worse FAILS the feature, so the batch rolls back and the document is untouched, while
`data` survives the throw. The four refusals: more defect KINDS than were found; the bounding
box moved by more than `max(1e-6 mm, 10*tolerance, 1e-5*diagonal)`; `rebuild_solid` would
discard more than the budget in secondary lumps; normalized material changed by more than the
budget. A repair that clears some but not all defects still succeeds and WARNS, naming the next
rung to try.

### `heal` — `rebuild_fuzzy_mm` and meshability evidence (append-only, 2026-09-05)

- `rebuild_fuzzy_mm: dim?` (null = OCCT's own intersection tolerance) — the merge distance
  `BOPAlgo_MakerVolume::SetFuzzyValue` uses during `rebuild_solid`. At the default tolerance
  every pair of near-coincident input faces yields its own intersection line and the rebuild
  leaves RAZOR STRIP faces: body 47's rebuild was BRep-valid carrying two 0.011 mm crescents,
  and polymesh refused the entire fill at h = 8 mm and again at 4.8 mm (the quoted
  CAD-to-mesh distance IS that width; its "reduce -h" hint halves forever). At 0.05 mm the
  same faces merge during the intersection, the strips are never created, and the body meshes.
- `rebuild.narrowest_face_mm` — min over faces of `2*area/perimeter` (a strip's mean width) on
  the healed result, reported whenever `rebuild_solid` ran. A face narrower than `1e-4 *
  bbox_diagonal` raises a WARNING on an otherwise successful heal, naming `rebuild_fuzzy_mm`:
  the body is valid and no volume mesher can use it, which nothing else in the record says.
- the envelope-movement budget becomes `max(1e-6 mm, 10*max(tolerance, sew_tolerance_mm,
  rebuild_fuzzy_mm), 1e-5*diagonal)`. Authorizing a 0.05 mm merge authorizes movement on that
  scale; without the fuzzy term the guard refused body 47's own fix over an 18 micron shift.

### `transform` — body ownership and assembly placement (2026-09-08)

`copy` defaults to `false`: a transform consumes its live source and replaces it;
only `copy:true` duplicates. An explicit `body` never falls back to another body.
An unknown, malformed, or consumed non-transform owner is refused by name instead
of resurrecting historical geometry. Repeated transforms of the same original
owner continue along its in-place transform lineage.

Rotation accepts `rotate:[ax,ay,az], angle:degrees` or
`rotate:{"axis":[ax,ay,az],"angle":degrees}`. Rotation about `pivot` precedes
`translate`. On assemblies, `body` names a component, and the operation composes
this world-space delta with its current placement, without adding a part feature.
`copy:true` explicitly inserts a placed component copy. An unfixed component
referenced by an active mate refuses with `component_is_mated`; a missing component
refuses with `component_not_found`. Authored poses use the existing assembly warm
start invalidation and grounded-island transport path.

## Dress-up modes (append-only, 2026-09-23)

### `chamfer` — selectable edge, vertex, and distance-angle variants (append-only, 2026-09-23)

`params.type` selects `"symmetric"`, `"asymmetric"`, `"distance_angle"`, or `"vertex"`.
`params.length` is the primary distance (the legacy `distance` alias remains accepted).
`refs.edges` selects the edges for the first three variants; `refs.vertices` selects
corners for `"vertex"`. On each convex three-edge corner, a planar triangular face
through points at `length` along its incident straight edges cuts off the corner
(a right-angle box corner loses `length³/6` volume). Non-linear, short, or non-trihedral
corners refuse rather than beveling full edges. `"asymmetric"` uses `params.length2`
for the second face setback.
`"distance_angle"` uses `params.angle` in degrees (strictly between 0 and 90) and
optionally `refs.reference_face: sel(face)`, which must touch every selected edge.
The distance is measured on that face; without it, each edge uses its first
adjacent face in stable topology order. An omitted `params.type` preserves the
legacy distance/length2 and whole-body edge-selection behavior.

### `fillet` and `draft` — unsupported variants (append-only, 2026-09-23)

`fillet` supports `params.type: "constant"|"variable"`; `"full_round"` and
`"face"` fail by name rather than silently rounding other edges. No fillet type
keeps the legacy whole-body/selected-edge path. `draft` supports
`params.mode: "neutral_plane"` (or omitted mode); `"parting_line"` and `"step"`
fail by name rather than applying neutral-plane draft.

### `import` — partial STEP/IGES transfer warnings (append-only, 2026-09-23)

`doc_import_file` responses may carry `warnings: [str]`. A STEP or IGES file whose
translator transfers fewer roots than it contains still imports the translated bodies,
and the response names the shortfall (for example `"2 of 5 STEP roots translated"`).
Absent `warnings` means every root translated.

### `extrude` — unknown params (append-only, 2026-10-10)

`add_feature` and `edit_feature` refuse an extrude param key that the compiler does not read
(`invalid_op`, `detail.reason: "unknown_param"`). The error names the key and gives a hint,
for example `reverse`: set `"flip": true`. It also lists the accepted params: depth, depth2,
dir, draft, draft_outward, end, end2, end2_offset, end_offset, flip, merge, mid_plane, mode,
offset, offset2, start, start_offset, suppressed, thin, thin_side, thin_thickness. Ref-slot
names are also accepted. Whole-document validation does not apply this rule. Thus saved
documents with legacy keys still open and accept edits. Depth is a magnitude (> 0). To
reverse the direction, set `flip`.

## Fillet parameters and correction v2 (append-only)

This semantic version supersedes the native fillet retry and effective-radius
claims in §`fillet` and its C30-A addition above. In particular, the historical
“halve ×3, floor 0.2 mm” and `resolved.radius2` descriptions are not the native
fillet contract. The separate legacy `run_model` script wrapper is not changed
by this native-feature amendment. The supported fillet modes remain constant
and variable; chamfer behavior is unchanged.

- `params.type:"constant"` and `"variable"` require `refs.edges`: a nonempty
  selector or edge query, or a list of selectors/queries. Variable requires
  `params.radius2`. `radius` is the START radius and `radius2` the END radius
  of each selected edge. The variable law follows the OCCT contour spine; no
  stronger claim about its interior interpolation is made here. Explicit
  variable mode retains endpoint intent for equal, close, zero or negative
  finite requests rather than silently converting to constant. Topological edge
  direction determines START/END; swapping the values reverses the endpoints.
- Variable fillets can use multi-edge open or closed contours when their
  per-vertex radius demands are compatible. Conflicting demands at a shared
  contour vertex, unequal endpoint radii on a single closed edge, and requests
  whose two endpoints are both positive, unequal and separated by at most OCCT
  `Precision::Confusion()` fail explicitly rather than silently altering the
  law. Correction of a nonpositive unequal request requires distinct effective
  endpoints beyond that resolution, or fails. Variable contact joins are
  unsupported even when the endpoints are equal.
- An omitted subtype keeps the legacy explicit-selection or implicit whole-body/
  `dir` selection path. On that path only, a picked nonzero `radius2` unequal
  to `radius` selects the variable path, including negative and very close
  unequal endpoints, subject to the precision refusal above. Absent, zero or
  equal `radius2` is constant. `"full_round"` and
  `"face"` remain unsupported.
- Explicit queries and selectors resolve against the current body. Concrete
  selectors use the existing unique-edge assignment; query results and mixed
  query/selector unions are deduplicated by resolved edge. A dangling selector,
  an empty query or selection, a seam, a degenerate, a foreign/unmappable edge, or
  unsupported topology fails rather than silently dropping a requested edge.
  Implicit selection enumerates the blendable edges, optionally filtered by
  direction. A successful result covers **every** edge in that selection and
  contains real blend geometry: neither a subset nor an unchanged sub-tolerance
  pass-through is a successful fillet. Solid inputs still pass the full
  closed-solid and dress-geometry validation gates.
- Straight/circular shared-edge contact joins remain supported for constant
  fillets, including the existing restrictions in
  [doc_schema.md](doc_schema.md); variable contact joins fail explicitly.
  The historical claim there that an oversize join necessarily fails is
  superseded when a verified all-edge correction can be built.

Positive finite requested radii are tried first without alteration; nonpositive
endpoints enter the lower-correction search without a kernel build at that
value. When the requested result cannot be accepted, bounded search can correct
finite too-small (including zero/negative) or too-large requests to a verified
feasible candidate, with no fixed 0.2 mm floor. Constant mode refines toward
the requested radius from observed feasible candidates. Equal-endpoint
variable requests are refined together and stay equal. Unequal-endpoint
requests use a deterministic coordinate order: refine one endpoint toward its
request with the other fixed, then refine the other, repeating in that order.
This can preserve an endpoint at its request when feasible and does not collapse
an unequal law to equal. Neither mode promises a global optimum; OCCT
feasibility can be non-monotonic, so the returned
candidate is verified and the reported `tolerance_mm` is search resolution,
not proof of a mathematical global optimum. For an individual search the
resolution is the maximum of twice OCCT `Precision::Confusion()`, twice the
largest selected-edge tolerance, and `1e-5` times the longest body bounding-box
extent, in mm; an unchanged fast path reports zero. A stabilized result reports
the maximum resolution of its participating stages. If no valid
all-edge candidate is found within the search budget, the feature fails rather
than committing a partial result.

Nonfinite active radii, invalid selections, unsupported topology, isolation
failures, isolated child crashes and timeouts remain explicit failures. A
candidate failing geometry validation is never accepted; no crash or timeout
is evidence that a radius is too large. Each geometry search has at most 72
probes and a 30-second elapsed budget checked between calls; an isolated probe
is limited to the smaller of
five seconds and the remaining budget. Windows and disabled/retired isolation
run in-process, where an in-flight native call has no hard wall-clock deadline
or crash containment. Transaction-level literal stabilization can invoke the
geometry search more than once.

On success the feature status reports requested and effective radii, correction
direction, coverage, probes and resolution in `data.fillet` (including the
uncorrected fast path). Literal corrections commit in the same transaction;
expressions remain authored and any needed derived effective record is separate.
See [worker_rpc.md](worker_rpc.md), [doc_schema.md](doc_schema.md) and
[doc_ops.md](doc_ops.md) for the exact result and state contracts.

## Fillet endpoint resolution v3 (append-only)

This amendment supersedes C30-A's linear-law claim and v2's unspecified endpoint
resolution details. All other v2 selection, correction and result rules remain.
Native variable fillets constrain the radii at each selected edge's oriented
START/END vertices. OCCT interpolates along its contour spine; the interior law
is not guaranteed to be linear.

Each variable candidate must have resolvable endpoints. The source bound at
each endpoint includes `Precision::Confusion()` and the local selected-edge,
endpoint-vertex and incident-face tolerances. After construction, the local
generated-face, boundary-edge and boundary-vertex tolerances also contribute.
Straight-edge boundaries are assigned to their nearer endpoint; curved or
ambiguous boundaries conservatively contribute to both endpoints. Each
candidate endpoint must strictly exceed its applicable bound.

A below-resolution endpoint is eligible for the bounded lower-correction
search, retaining a resolvable opposite endpoint when feasible. Positive unequal
requests separated by at most `Precision::Confusion()` fail immediately only
when both already exceed their source bounds; corrections must otherwise
retain the unequal endpoint intent specified in v2. No unresolvable endpoint
may be accepted merely because the result is closed or has generated faces.

This certifies resolvability of the endpoint law, not independent metrology of
the final trimmed radius. `tolerance_mm` remains the reported search resolution,
not the per-endpoint bound or a radius-measurement accuracy claim.

## Real Thread acceptance v4 (append-only)

This amendment defines acceptance for the native `thread` feature; it does not
change earlier frozen sections. The compiler is
[`core/doc/document.cpp`](../core/doc/document.cpp) and real geometry is built by
[`core/geom/thread.cpp`](../core/geom/thread.cpp).

- `mode:"cut"` and raised modes MUST produce sound, actual material-changing
  thread geometry over the complete requested axial run, or report a native
  feature failure. An unchanged body, an incomplete run, a failed sweep or
  boolean, or invalid resulting geometry MUST NOT be accepted as a successful
  real thread, with or without a warning.
- The supported `turns` parameter is a hard cap on swept turns, including end
  extensions; the default cap is 24 when it is not positive. If the complete run
  requires more than the cap, the feature MUST fail rather than shorten the run.
- Explicit `mode:"cosmetic"` intentionally leaves the body unchanged and is
  distinct from a failed real thread. Draft or preview geometry is provisional;
  a proxy MUST NOT be presented or persisted as the successful final real
  thread.

See [stepplus.md §25](stepplus.md#25-real-thread-geometry-cache-epoch) for
cache invalidation and failed-rebuild persistence.

## Large open mesh imports (append-only, 2026-11-06)

Amends the `import` feature for mesh files. A mesh that is not one closed, consistently wound
shell is sewn face by face, and sewing is super-linear in triangle count, so:

- A mesh file (`stl`, `obj`, `ply`, `gltf`, `glb`) that needs sewing and has more than
  `kMaxSewnMeshTriangles` (50,000, `core/doc/formats.h`) triangles MUST NOT be sewn.
  `mesh_to_shape` refuses it with `OpError("mesh_too_large")`, details `{triangles, limit}`.
- `doc_import_file` (File > Open, drag and drop, `doc_open` of a non-native path, `import_part`)
  then adds an STL, OBJ or PLY as a mesh reference (`doc_mesh_ref_add` semantics, identity
  transform, named after the file stem) instead of an `import` feature. The response carries
  `import_fidelity: "mesh_reference"`, the reference `id`, `triangles`, `bbox_mm` and a
  `warnings` entry. A NEW document that fails to take the reference is discarded.
- glTF and GLB have no mesh-reference format and fail with `mesh_too_large`.
- Closed single-shell meshes keep the direct solid lane at any size.

## Fillet run-off (append-only, 2026-11-07)

Amends §Fillet parameters and correction v2. A constant-radius fillet whose selected edges
are all inside (concave) corners is retried at the SAME radius, before any radius correction,
when the unchanged request fails and the blend is too wide for an end of its support:

- **ring**: a planar support the blend overruns (a rib standing nearer a plate edge than the
  radius) is extended past its open rim, blended, and cut back flush with the rim;
- **cap**: the planar face ending a prism-shaped support (a boss or rib shorter than the
  radius, an inside corner beside a wall that is too short) is extruded outward, blended, and
  cut back flush with that face;
- **separate**: blends that only collide with each other (two bosses closer than a radius)
  are built one contour at a time and the material each adds is united.

An open rim is a convex edge meeting its neighbour at a right angle, within two radii of a
selected edge's interior. Slanted, rounded or tangent rims, outside-edge fillets, variable
radii, contact joins, several solids, and a radius larger than the body do not run off; they
keep the correction search. A successful run-off reports `effective == requested` and
`adjustment: "none"`. A failed run-off never ends the search: the correction proceeds, and
the failure at the requested radius carries the run-off reason.

The result is built from booleans of the original body, so it is validated like any other
fillet result (closed solid, BRepCheck, document-solid policy) and its face provenance chains
through the recorded boolean histories.

## Swept blends (append-only, 2026-11-08)

Amends §Fillet parameters and correction v2, §Fillet run-off, and the chamfer edge-dropping
behaviour. The kernel blend builder closes each end of a blend together with the faces that
meet there, and fails where an end vertex joins more than one face besides the two supports
(a hook's rounded tip meeting a wall where a second curved face of the hook also ends): it
refuses the edge at every size, or reports success with a vertex tolerance as wide as the gap.

- A kernel fillet or chamfer result with a vertex or edge tolerance above
  max(10 × the source body's largest tolerance, 5% of the blend size, 0.001 mm) is rejected.
  A fillet names the corner it could not close; a chamfer treats it as a failed build.
- A **prismatic edge** is straight, borders two faces that are not tangent along it, and each
  face is a plane containing its direction, a cylinder whose axis is parallel to it, or a
  linear extrusion along it. Its blend has one exact cross-section along its whole length.
- When the unchanged constant-radius request fails (after run-off), the fillet is retried at
  the SAME radius as a **swept blend**, before any radius correction: first the prismatic
  selected edges that share no vertex with another selected edge, then every prismatic
  selected edge. Each is built as the cross-section (the region between the two faces and the
  rolling-ball arc) swept along the edge, trimmed where the surfaces of the faces ending the
  edge cross it, and cut from (outside edge) or fused to (inside edge) the body, one edge at a
  time; the kernel builder then blends the remaining selected edges on that body. Like the
  kernel's contour, a swept blend runs on along sharp edges continuing its edge in a straight
  line between faces of the same cross-section (a long edge split by an imprint), and covers
  selected edges on that run. New end faces lying on a face's surface are merged into it.
- A chamfer whose kernel build fails tries the same two swept attempts (symmetric,
  two-distance and distance-angle profiles) before dropping edges.
- A swept blend refuses, with a reason, when the blend is wider than a face it rests on,
  another face or pocket lies inside its region (the exchanged volume differs from the blend's),
  an edge continues in a straight line into a sharp edge whose faces have another
  cross-section, no face ends the edge, or the faces
  ending it turn both ways around it. A refusal never ends the search; the failure at the
  requested radius carries the swept-blend reason.

A successful swept fillet reports `effective == requested` and `adjustment: "none"`, and is
validated like any other fillet result. Its face provenance chains through the recorded
boolean and face-merge histories. [`blend_sweep.cpp`](../core/geom/blend_sweep.cpp) owns the
construction.

## SolidWorks / Parasolid import lanes (append-only, 2026-11-11)

Amends the `import` feature for `sldprt`, `sldasm`, `x_t` and `x_b` sources
(`core/doc/sldprt_native.h`, `resolve_solidworks_source`):

- `.sldprt`, `.x_t`, `.x_b` MUST first try the native reader (the part's own Parasolid body
  written as exact STEP by the vendored `extern/sldprt` converter), then SolidWorks COM → STEP;
  `.sldasm` starts at COM. Modern `.sldprt`/`.sldasm` then fall back to the saved display
  tessellation; Parasolid with no working lane fails with `import_failed` naming every lane.
- `params.import_fidelity` records the lane: `"exact_native_brep"`, `"solidworks_com_step"`, or
  (unchanged) `"saved_display_tessellation"` with `editable_as: "baked_brep"`. `source_path` is
  the intermediate STEP for the first two; the geometry is baked in `embedded_brep` as before.
- The `doc_import_file` response carries the same `import_fidelity`, `feature_resolved: false`,
  `solidworks_source` (native lane: `{reader, saved:{version, release, created, container},
  uncertaintyMM, faces, bodies, surfaces}`) and one `warnings` entry per lane that was skipped.

## Cut targets and cut warnings (append-only, 2026-11-13)

Amends `extrude`, `revolve`, `sweep`, `loft` and the primitives (`box`, `cylinder`, `sphere`,
`cone`, `torus`):

- `body: str | sel(body)?` — the body a `mode:"cut"` feature subtracts from: an owning feature
  id (`"f3"`, `"<fid>#k"`) or `{"kind":"body","owner_feature":"f3"}`. Omitted, a cut subtracts
  from the current (last-built) body, unchanged. An in-place `transform` source id resolves to
  its moved descendant. A consumed or unknown id is refused by name (never a fallback to the
  current body). `body` on a non-cut mode is refused: an add/boss merges into every body it
  touches.
- A successful cut (any feature whose tool is recorded with the `cut` role, including
  `hole`/`bolt_circle`) carries a `warning` (not an error) when it (a) splits its target into
  more solids than it had, (b) removes less than 0.01 % of the target's volume, or (c) its tool
  also overlaps another live body that it did not cut (named, at most 3 checked).
- `transform` errors name the body to target: an unknown `body` lists the live bodies; a
  consumed `body` names its live owner (the consumer chain, else the newest live body whose
  bounds hold it).

## SolidWorks assemblies and export (append-only, 2026-11-15)

Amends the SolidWorks import lanes above and adds the export contract (`services/sw_export/`):

- `import_part` of a `.sldasm` through SolidWorks COM MUST NOT refuse the assembly because one
  component part has a feature the importer cannot rebuild: that part imports as its exact
  solid (the `.sldprt` lane order above) and is named in `parts_as_exact_solid`; sub-assemblies
  import as nested assembly documents. Mates are not converted; components keep their
  SolidWorks transforms. A single `.sldprt` keeps the strict refusal.
- `export_solidworks` writes ONE `.swb` VBA macro per part (the only rebuild implementation;
  `method="com"` runs it through `ISldWorks.RunMacro2`). The macro saves `<stem>.SLDPRT` beside
  itself and `<stem>.report.txt` (`key=value` lines: `ok`, `stage`, `built`, `volume_mm3`,
  `com_sw_mm`, `body_count`, `inertia_sw_mm5`, `close`, `match`, `fidelity`, `saved`,
  `save_ok`, optional `notes`, `error`, `feature_error`). Expected values are the part's
  `eval_mass` at `density_g_cm3: 1.0` in SolidWorks axes (engine `(x, y, z)` = SolidWorks
  `(x, z, -y)`); `verified` holds at volume 1e-5 relative, centre of mass 0.01 mm, exact body
  count and inertia diagonal 1e-4 of its largest entry; `close` at 100x those.
- An exact-solid part (no feature tree) is Chudware's STEP opened by SolidWorks and turned -90
  degrees about X into the same SolidWorks axes as a rebuilt part.
- An assembly exports to a folder: one macro and one STEP per distinct part (the macro falls
  back to the STEP solid when SolidWorks refuses a feature or the rebuild misses `close`), one
  macro per sub-assembly, and the top macro, which saves `<stem>.SLDASM` with every component
  fixed at its Chudware pose. Chudware mates are not re-created.

## Cut line-contact warning (append-only, 2026-11-15)

- A primitive, extrude or revolve cut whose result has more non-manifold edges (edges used by
  more than two face boundaries) than its target had carries a `warning` naming the count: the
  tool only touched a body face along a line (tangent or flush), leaving material that meets
  itself with zero thickness. The cut still applies; other CAD systems (SolidWorks) refuse it.

## SolidWorks native feature provenance (append-only, 2026-12-09)

Amends the SolidWorks / Parasolid import lanes above for `.sldprt` on the native lane:

- The native reader also writes a feature-provenance sidecar beside its intermediate STEP
  (`extern/sldprt/chudware_provenance.js`), and `solidworks_source.feature_provenance` names
  it. It lists every face of the part's Parasolid body with its surface, area, an interior
  sample point and outward normal (SolidWorks model space, mm), its neighbouring faces, and the
  SolidWorks feature records of its `FACE_ID_2001` attribute (`records: [{tag, feature,
  index}]`, outermost first; `feature` is the FeatureManager id). It also carries the raw
  `swXmlContents/KeyWords` XML (`keywords`, `null` for OLE2 parts).
- Provenance is informative: when it cannot be read the import still succeeds and
  `solidworks_source.feature_provenance_error` says why. Parasolid sources have none.
- SolidWorks COM lanes run only with `CHUDWARE_SOLIDWORKS_COM=1`; otherwise they are skipped
  and named in `warnings` like any other lane.

## `hole` — drill point (append-only, 2026-12-09)

- `tip_angle: dim` (absent = flat bottom): the included angle (degrees, in (0, 180); 0 also
  means flat) of a drill-point cone below a **blind** hole's bore, apex on the axis, as
  SolidWorks' Hole Wizard cuts (118° by default). `depth` stays the bore's (shoulder) depth.
  Given with any other `end`, the hole fails: `"hole: tip_angle applies to blind holes only"`.

## `extrude` — one-sided through-all (append-only, 2026-12-09)

- `one_sided: bool` (false): with `end: "through_all"` and an existing body, the extrusion
  spans the body along its direction only (`flip` reverses it), as SolidWorks' Through All
  does. The default still spans both ways from the sketch plane. Other `end` values ignore it.

## `mirror` — plane by point and normal (append-only, 2026-12-09)

- `plane_point: [x,y,z]` + `plane_normal: [x,y,z]` (mm, model axes) may stand in for
  `refs.plane`: the mirror plane through that point with that normal (any plane, such as one
  offset from a principal plane). With both given, `refs.plane` is optional.

## SolidWorks imported bodies (append-only, 2026-12-09)

Amends the native feature provenance above:

- The sidecar also carries `local_bodies`: the solid bodies of the part's Imported features
  (`Config-N-FeatureBodies/LocalBodies`), in file order, as `{in_part, step}`. `in_part` is
  false for a body a later feature used up (its `BODY_IN_LIGHTWEIGHT_PERM` is 0); such a body
  carries its own exact geometry as AP214 STEP text (mm, SolidWorks model space) in `step`,
  `null` otherwise.
- A rebuilt SolidWorks tree turns an Imported, Mirror Part, Insert Part or derived-part body
  into an `import` feature (`embedded_brep` of that body) and a `transform` of 90° about +X
  (SolidWorks Y-up to engine Z-up). A body still whole in the part is taken from the exact
  import only when no other feature builds geometry.

## Patterns & mirror — several seeds, primitives (append-only, 2026-12-13)

Amends "Patterns & mirror — tool-body semantics":

- Every id in `refs.features` is copied, in build order whatever the listed order, so a hole
  listed before the boss it goes through still cuts the copied boss. Duplicates count once.
- A primitive (`box`, `cylinder`, `sphere`, `cone`, `torus`), boss or cut, is a valid seed.
- An id with no tool body (a sketch, fillet, chamfer, shell) is an error naming that id,
  wherever it is in the list.
- A pattern whose seeds are all cuts is itself subtractive as a seed; otherwise it is additive.

## `boolean` — several tools, `keep_tools` (append-only, 2026-12-13)

Amends `boolean`:

- `refs.tools` takes any number of bodies, applied in turn to the target. `combine` and
  `intersect` also take several `refs.targets`; `subtract` makes one result per target.
- `keep_tools: true` leaves the tool bodies in the part. The target is always replaced by the
  result.
- `mirror` reflects every body in `refs.bodies`, or the current body without it.
- A feature that makes several bodies names them `<id>#0`, `<id>#1`, … in list order.
- `sm_edge_flange`, `sm_hem` and `sm_jog` accept a geometry query in `refs.edge`; it must match
  exactly one edge.
- `helix` needs `pitch` with `height` or `turns`; `turns` alone for a spiral; or a `pitch_table`.
- `sm_jog` `position` places the riser as `sm_edge_flange` places its wall: the sheet is cut back
  to where the first bend starts. Before, all three values built the same shape.

## `fillet` — `exact` (append-only, 2026-12-14)

Amends `fillet`:

- `exact: bool` (false). When true the correction search never runs: the fillet is built at the
  requested radius on every selected edge, including the run-off and swept builds, or the
  feature fails with the reason at that radius. For callers that would reject a smaller radius.

## Edge queries — direction (append-only, 2026-12-14)

`parallel` and `perpendicular` on `{"of": "edge"}` read the way the edge runs. A circle is parallel
to no direction and perpendicular to its own axis only. Before, its axis was read as its direction,
so "the vertical edges" of a drilled block included the rims of its holes. `axis` still selects
circles by their axis.

## `fillet` — queries and seams (append-only, 2026-12-14)

Amends "Explicit queries and selectors":

- A query (`{"of": "edge", …}`) that matches seam or degenerate edges along with edges that can
  be rounded selects the latter; `data.fillet.seams_left_out` counts the others. So "the vertical
  edges" of a drilled block are its corners, not the seams of its holes. A query that matches only
  seams, and a selector naming one, still fail.

## Sheet metal in multi-body parts (append-only, 2026-12-16)

Amends “Sheet Metal” for parts containing more than one solid.

- Each `sm_base_flange` establishes thickness, K-factor and default bend radius
  for its own sheet. `sm_edge_flange`, `sm_hem`, `sm_jog` and `sm_flat_pattern`
  follow the active solid back through its input features, including cuts.
  An unrelated solid remains ineligible even if it has the same thickness.
- `sm_flat_pattern` develops only the active sheet's bends. A new bend on the
  resulting blank starts from the flat outline and inherits the sheet settings.
  `eval_sheet_metal_bends` still lists all bends in document order, with
  feature IDs and parent indices preserved across saves and reopens.

## Solid loft sections (append-only, 2026-12-16)

- `loft.refs.sections` follows pick order. Each entry selects one closed
  sketch region or one planar face. A whole sketch with several material
  regions needs an explicit region pick.
- Each section must have the same number of holes. A single bore follows
  the sections. Multiple bores match by nearest boundary center relative
  to the outer boundary center, scaled by the outer perimeter. The match
  must be unique at each step. Add an intermediate section or cut the
  holes separately if positions are ambiguous.
- Inner boundaries follow the same `ruled` setting as the outside. A loft
  cut removes the wall of a hollow profile and leaves its core in place.

## Weldment plate outlines (append-only, 2026-12-16)

An omitted `params.type` selects the outer end cap or triangular gusset.
The polygonal gusset spans both specified legs. Form the parallelogram
on those legs and clip its opposite corner 70% of the way back along
each side. The five remaining edges bound a single plate.

## Surface regions and disconnected panels (append-only, 2026-12-16)

- `surf_planar` keeps every selected profile region in one surface body.
  `surf_loft` uses the outer wire of one region per section. An unqualified
  section with several material faces requires a more specific selection.
- `surf_knit` keeps the whole sewn surface if any panel is loose or any
  shell is open. Separate watertight shells become solids together. Nested
  or intersecting shells remain a surface when a union would lose a shell.
- `surf_thicken` offsets each component of a compound sheet and combines
  the material. A failed component leaves the input surface in place.

## Live sheet references (append-only, 2026-12-16)

`surf_trim.surface`, `surf_thicken.surface` and each `surf_knit.surfaces`
entry refer to the whole surviving sheet. A face can retain the name of
an earlier feature after a trim, move or face deletion. Follow recorded
replacements to the current sheet. If the sheet has become a solid or no
replacement survives, the operation fails and preserves the input bodies.

Knit needs at least two distinct sheets. Trim accepts one sketch region,
a picked face, or a separate single-face sheet as its tool. Keeping both
sides of a trim still produces a single sheet.

## Sweep path selections (append-only, 2026-12-16)

`sweep.path`, the optional single `sweep.guides` entry and `surf_sweep.path` accept the same
wire sources. Use a sketch, a curve feature, a wire of a 3D sketch, a picked body edge or a
query matching exactly one edge. A picked edge follows its named body through replacements.
An ownerless edge uses the current body. An open edge starts at the endpoint nearer the first
profile's center. Two different edges of the same body can be the path and guide.

## Surface rails and patch edges (append-only, 2026-12-16)

`surf_ruled.edge_a`, `surf_ruled.edge_b` and each entry of `surf_fill.edges`,
`surf_boundary.dir1` or `surf_boundary.dir2` accept a solved sketch, region,
picked edge or geometry query that returns one edge. A region uses the whole
sketch wire. An edge with an owner follows that body's recorded replacements.
An ownerless edge uses the current body. A missing owner or ambiguous query
fails the feature.

For two open single-edge rails the ruled face uses the shorter sum of endpoint
connections. Reversing a parallel line therefore preserves the sheet. Reusing
the same edge for both rails, producing a zero-area face or folding a planar
sheet between two straight rails fails the feature. The rails can share an
endpoint to form a triangle or cross in projection at different heights.

## Surface patch perimeters (append-only, 2026-12-16)

`surf_fill.edges` and the union of `surf_boundary.dir1` and `dir2` each describe
one closed perimeter. A single closed curve is sufficient. Edge order and
direction can vary. Incomplete, repeated, disconnected or self-crossing planar
boundaries fail the feature. Use `surf_ruled` to connect two open rails.

With default `continuity: "g0"`, planar boundaries produce an exact planar face.
Nonplanar boundaries use a fitted patch. Tangency (`"g1"`) requires free edges,
each with exactly one supporting face. Use `"g0"` for sketch curves and shared
solid edges. Both continuity values also accept an uppercase G.

## `fillet` — deterministic search (append-only, 2026-12-16)

Supersedes the elapsed-time rules of the fillet correction search above ("a 30-second elapsed
budget", "limited to the smaller of five seconds and the remaining budget", and a run-off or
swept build's quarter of the budget):

- The search is bounded by work only: at most 72 probes, with the unchanged request, run-off
  and swept builds tried first in a fixed order. The same body, selection and radii give the
  same result, effective radius and probe count on any machine and under any load.
- A wall-clock safety stop (600 s per search) remains for pathological input. When it stops a
  search, or a probe or its validation does not finish in time, the fillet fails as
  `timed_out` with no shape. It never returns an earlier candidate or a smaller radius, and a
  run-off or swept build that runs out of time ends the search instead of letting the radius
  correction continue. Reaching the probe limit after a verified candidate still returns that
  candidate with a conservative `tolerance_mm`.
- A run-off or swept build whose worker crashes, or could not start or answer, ends the search
  with `isolation_failed`, as any other probe does. Such a crash can come from the machine
  (memory, a killed process) rather than the geometry, so it is not read as "this way of
  building the blend fails" and followed by a radius correction.
- A best-effort chamfer whose build runs out of time fails instead of dropping edges.

## Single-loop loft sections (append-only, 2026-12-17)

Amends "Solid loft sections": a region section whose sketch is one closed loop
(one material region, no holes) is that region. Its `centroid` and `hint_index`
are not checked, as before 2026-12-16, so saved lofts that used the template
pick `{"centroid":[0,0],"hint_index":0}` for sections away from the origin keep
rebuilding. An explicit `index`, and any sketch with several loops, still
resolves and validates the pick.

## NX feature journal export (append-only, 2026-12-19)

Adds the NX export contract (`services/nx_export/`, MCP `export_nx`):

- `export_nx` takes a part and writes `<stem>.nx.py`, ONE NXOpen Python journal, and
  `<stem>.step`, Chudware's exact solid, side by side. Chudware never runs it (`verified`
  null, `run_in_nx` false). Run in NX, the journal saves `<stem>.prt` beside itself and
  `<stem>.report.json` (`ok`, `fidelity` = `feature_tree` | `imported_body` | `failed`,
  `built_features`, `expected_features`, `nx_feature_count`, `volume_mm3`, `com_mm`,
  `body_count`, `volume_rel_error`, `com_error_mm`, `checks`, `verified`, `close`, `expected`,
  and on a fallback `feature_error` + `failed_step`).
- The journal is built from the SolidWorks export's build plan (`build_plan`), the same
  strictness and body policy; points and directions are in NX/engine axes (engine
  `(x, y, z)` = plan `(x_sw, -z_sw, y_sw)`). Steps without an NX writer are `unsupported`.
  `build_plan(hole_bores=...)` adds `hole` steps (bore mouths and drill directions read from
  the hole's cylinder faces); without it a `hole` stays unsupported, as for SolidWorks.
- Each feature runs in its own try/except. The first one NX refuses ends the rebuild: the
  part is closed and the STEP imported into a new `<stem>.prt` (`fidelity: imported_body`).
  The checks are volume 1e-4 relative, centre of mass 0.01 mm and exact body count against
  `eval_mass` at `density_g_cm3: 1.0`; a rebuild outside 100x those (`close: false`) is
  replaced by the STEP the same way.

### Compact STEP import responses

The optional top-level `import_file` flag `compact_step: true` affects only neutral
STEP replies. It returns `features` (id, name, type) and `owner_map_features` in
place of `tree` and `owner_map`. It includes `body_count` and replaces `tess.bodies`
with `tess.bodies_omitted` (a count) above 64 display bodies. The flag never enters
the feature parameters. Other formats and the default reply are unchanged.

`compact_tree: true` (append-only) makes the same replacement of `tree` and `owner_map` in the
reply of an import of any format, for a caller that only names the features: the tree of an
imported mesh carries the whole solid as text, 30 MB for 60,000 triangles. It changes nothing
else in the reply and never enters the feature parameters.

While the compiler tessellates bodies, `prof_compile_progress` rows also report
`phase: "tessellation"`, a one-based `body_index` and the current `body_key`.

### Rebuild steps that hang or crash (append-only)

A step that runs longer than `CHUDWARE_BUILD_STEP_S` (seconds, default 1200; 0 turns the
limit off) or crashes fails like any other feature: an edit that adds or changes it is
refused and the document is as it was, an opened file shows the failed step. The daemon and
every other document carry on. `doc_stop_edit {doc_id}` stops the rebuild running for a
document at once and replies `{ok, stopped: [row]}`. It never waits for the edit it stops.
A step is also given up once it has run 5 minutes and the client that asked for it is gone.

`prof_compile_progress` adds `stopped`, the last 16 steps given up (the row fields plus
`reason`: `timed_out`, `crashed` or `requested`, `fault` for a crash, and an increasing
`serial`), and `abandoned`, how many of them still run in the background.

A crash on a helper thread, where the kernel or the engine shares out part of the work, reaches
the step as an ordinary error whose text starts "the geometry kernel crashed on this step". Such
a step is not in `stopped`, and it is tried again when it is sent again.

Crashes are survived on Windows and on x86-64 Linux. On other systems only a crash the kernel
catches itself is; any other ends the daemon. The time limit works everywhere.

For a new neutral STEP part, `import_file(display_quality="draft"|"standard"|"fine")`
sets the initial display tessellation tier. The optional flag keeps the engine
default when omitted and is rejected with `into` on STEP. Compact STEP replies
include the effective `display_quality`. The source B-rep stays unchanged.

### STEP product names (append-only)

For new STEP imports, `embedded_body_names` retains a source product name when
the reader binds it to an exact solid at the same location. Assembly containers
do not name their children. Absent, conflicting, generic or unsafe names and
names over 120 UTF-8 bytes fall back to `BodyN` with the original 1-based
ordinal. Body order and references stay unchanged. Repeated names can select
multiple bodies, so use source ordinals to select individual occurrences.
Product names are untrusted file metadata. Existing saved imports keep their
embedded roster.

### STEP export of an assembly that repeats a part (append-only, 2026-12-30)

`export_file` with `format: "step"` and `doc_export_step` write a solid that an
assembly places more than once a single time, and each occurrence as an assembly
usage of it (`NEXT_ASSEMBLY_USAGE_OCCURRENCE`) with its own placement, like the
`geometry.step` of a saved assembly ([stepplus.md](stepplus.md)). The body name is
the usage's name and reference designator. The importer takes a usage's reference
designator before the name of its product, under the rules above. The file reads
back as the same placed solids, in the same order and with the same names. An
assembly in which no solid repeats, and a part document, are written as before.

## `plane` — point and normal (append-only, 2026-12-21)

`method: "point_normal"` places a plane from literal world values: `origin: [x,y,z]` and
`normal: [x,y,z]`. Its sketch u axis is world +X projected onto the plane (+Y when X is
parallel to the normal). The optional `x_dir: [x,y,z]` sets the u axis instead, projected
onto the plane; v is `normal × u`. An `x_dir` that is zero or parallel to the normal is
refused (`plane point_normal: x_dir is zero or parallel to the normal`).

## `extrude` — flat faces as the profile (append-only, 2026-12-21)

`refs.profile` accepts flat faces of the model, as `{"kind":"face"}` selectors or geometry queries
(`{"of":"face","side":"top"}`). The face, with its holes, is the profile and its outward normal the
direction, exactly as for a sketch drawn on it: a boss grows away from the body and a blind cut goes
into it (with no `dir`, a cut starts against the face's normal, and `flip` reverses it). A cut without `body` cuts the body that owns the face. Several faces must belong to one body,
lie in one plane and face the same way. Refused by name: a curved face, and a list that mixes faces
with sketch regions.

## Turning axes of `revolve`, `circular_pattern` and `surf_revolve` (append-only, 2026-12-23)

`refs.axis` of these three features takes one of:

- a reserved datum `axis.x`/`axis.y`/`axis.z`, or an explicit `{"axis":[x,y,z],"point":[x,y,z]}`
  (unchanged);
- the id of an `axis` datum feature (before this, `circular_pattern` and `surf_revolve` refused it);
- a straight line of a sketch, `{"kind":"sketch_entity","sketch":"f2","entity":"e5"}`. The line may
  be a construction line and the sketch may be the profile sketch or another one. The axis follows
  the solved sketch. A bare sketch id names the sketch's only line, else its only construction
  line; otherwise the feature fails and lists the sketch's lines;
- one straight edge of the current body, as an `edge` selector or a geometry query
  (`{"of":"edge",...}`). A curved edge is refused.

## `body` on an add or boss (append-only, 2026-12-23)

Amends "Cut targets and cut warnings". On `mode:"add"`/`"boss"`, `body` names the one body the new
solid joins, with the same spellings and the same refusal of an unknown or consumed id. Other
bodies it touches stay separate, and the feature carries a `warning` naming them. A new solid that
does not touch the named body is refused. `body` with `mode:"new"` or `merge:false` is refused.

## `fillet`: order of the correction search (append-only, 2026-12-24)

Amends "`fillet` — deterministic search". Once a constant radius below the request has built, the
search first tries the sizes on either side of up to four radii at which a selected edge's faces
run out of room (another edge, the blend of another selected edge, a side between two corners, the
centre of a round edge). They are steps of the same halving search, which then continues with what
is left. The rules above stay as they are: every size is built and checked, `tolerance_mm` and the
limit of 72 probes are unchanged, and the result does not depend on the machine or its load.

- `probes` is lower than before for the same fillet.
- Where every size up to the limit builds and none above it does, `effective` is the same as
  before. Where sizes in between fail too, it can be another verified size below the request.
- The rebuild that follows a literal correction can reuse the verified result of the search
  instead of building it again. It reports the one probe that found it.

## Mesh imports that do not fit in memory (append-only, 2027-01-02)

Amends "Large open mesh imports". That section let a closed single-shell mesh become a solid at any
size. Before the engine builds a body from a mesh file, it now estimates the memory for it from the
faces, edges and triangles the body will have, added up over the bodies of the file, and compares it
with the memory that is free (`governor::free_bytes`).

- When it does not fit, `mesh_to_shape` refuses it with `OpError("mesh_too_large")` and the details
  `{reason: "memory", need, triangles, faces, needed_bytes, free_bytes}` (`need` is the text with both
  figures). The refusal for an open mesh over `kMaxSewnMeshTriangles` keeps its details, without
  `reason`.
- STL, OBJ and PLY files then open as a mesh reference, as in that section, and the `warnings` entry
  states both figures. All other formats that hold meshes fail with `mesh_too_large`.
- `CHUDWARE_GOVERNOR=0` switches the estimate off.

## Imports too large for a file (append-only, 2027-01-02)

A file holds at most `kMaxGeometryTextBytes` (960 MiB) of imported geometry above the limit of an entry
(stepplus.md §50), and a part no more than that in all. So that nobody works on a part that cannot be saved:

- An import, or any other edit, that takes the `embedded_brep` text of a part past the limit fails with
  `OpError("geometry_too_large")` and the details `{reason: "file_size", bytes, limit}`. The part stays as it was.
- STL, OBJ and PLY files open as a mesh reference instead, as in "Large open mesh imports", and the `warnings`
  entry says that the part would be too large to save.
