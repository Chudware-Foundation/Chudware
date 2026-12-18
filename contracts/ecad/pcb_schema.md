# Contract: PCB / Board Document Schema — v3

> `BoardDocument` (`schema: "aicad.pcb/1"`). JSON-serializable. Canonical units **mm internally**.
> Ids assigned, never reused. Unknown keys preserved. Net assignments reference netlist net names
> (see `netlist.md`). Changes require a version bump.

## 1. Top-level

```json
{
  "schema": "aicad.pcb/1",
  "id": "uuid4",
  "name": "Astable 555",
  "linked_sch": "uuid4|null",               // schematic this board is annotated from
  "stackup": Stackup,
  "outline": Outline,
  "footprints": [Footprint, ...],
  "tracks": [Track, ...],
  "vias": [Via, ...],
  "zones": [Zone, ...],
  "graphics": [Graphic, ...],               // silk/fab/courtyard/edge text & shapes not in footprints
  "rules": DesignRules,
  "nets": [{"name":"GND","class":"default"}, ...],   // net registry (mirrors netlist net names)
  "net_classes": {"default": NetClass, "power": NetClass},
  "origin": [x, y]                          // drill/place origin
}
```

## 2. Layers & stackup

Layer ids are canonical strings (KiCad-compatible names eased import):

- Copper: `"F.Cu"`, `"In1.Cu"`, `"In2.Cu"`, ..., `"B.Cu"`.
- Technical: `"F.SilkS"`,`"B.SilkS"`,`"F.Mask"`,`"B.Mask"`,`"F.Paste"`,`"B.Paste"`,
  `"F.Fab"`,`"B.Fab"`,`"F.CrtYd"`,`"B.CrtYd"`,`"Edge.Cuts"`,`"Cmts.User"`,`"Dwgs.User"`.

```json
Stackup: {
  "copper_layers": 2,                       // 1,2,4,6,...
  "thickness": 1.6,                         // total board mm
  "layers": [                               // physical order top->bottom (copper + dielectric)
    {"id":"F.Cu","type":"copper","thickness":0.035},
    {"id":"diel1","type":"core","thickness":1.53,"er":4.5},
    {"id":"B.Cu","type":"copper","thickness":0.035}
  ]
}
```

## 3. Outline

```json
Outline: {"shapes":[{"type":"line","p1":[x,y],"p2":[x,y]},
                    {"type":"arc","center":[x,y],"radius":r,"a0":deg,"a1":deg},
                    {"type":"circle","center":[x,y],"radius":r}],
          "closed": true}
```
Must form one closed loop (validator checks endpoint chaining within tol). Lives on `Edge.Cuts`.

## 4. Footprint (placed) & Pad

```json
Footprint: {
  "id":"fp1", "fpid":"Resistor_SMD:R_0603_1608Metric",
  "ref":"R1", "value":"10k",
  "pos":[x,y], "angle":0, "side":"top|bottom",
  "pads":[Pad, ...],
  "graphics":[Graphic, ...],               // silk/fab/courtyard in footprint-local mm
  "model_3d":"path or libref|null",        // STEP/WRL model for the 3D bridge
  "attr":"smd|tht|virtual|other",           // other: no assembly type, e.g. a mounting hole
  "attr_flags":["exclude_from_bom","exclude_from_pos_files"],  // optional: KiCad's other attr tokens, verbatim
  "linked_symbol":"s1"                      // back-link to schematic instance (annotation)
}

Pad: {
  "id":"p1", "number":"1",
  "pos":[x,y], "angle":0,                   // footprint-local
  "shape":"rect|roundrect|circle|oval|trapezoid|custom",
  "size":[w,h], "roundrect_ratio":0.25,
  "type":"smd|tht|np_tht|connector",
  "layers":["F.Cu","F.Mask","F.Paste"],     // smd: one side; tht: F.Cu,B.Cu + drill
  "drill":{"diameter":0.6,"shape":"round|oval","offset":[0,0]}|null,
  "net":"GND|null",                         // net name (from netlist)
  "pin":"3"                                 // schematic pin this pad maps to
}
```

Pad world position = footprint `pos` + rotate/mirror(side) of local `pos`. Helper in `schema.py`.

## 5. Track / Via / Zone

```json
Track: {"id":"t1","net":"GND","layer":"F.Cu","width":0.25,
        "kind":"segment","p1":[x,y],"p2":[x,y]}          // kind "arc": +center,a0,a1
Via:   {"id":"v1","net":"GND","at":[x,y],"drill":0.4,"diameter":0.8,
        "layers":["F.Cu","B.Cu"],"type":"through|blind|buried|micro"}
Zone:  {"id":"z1","net":"GND","layer":"F.Cu","polygon":[[x,y],...],
        "clearance":0.3,"min_width":0.25,"fill":"solid|hatch",
        "thermal":{"gap":0.3,"spoke_width":0.3},"filled_polys":[[...]]}   // filled_polys cached by compile
```

A KiCad zone that covers several copper layers is read as one Zone per layer, all with the same
`uuid`, and saved as one zone again. A Zone edited away from the others is saved as its own zone.
Rule areas and zones without copper are not Zones; they stay in `kicad.extra` and are saved unchanged.

## 6. Design rules

```json
DesignRules: {
  "clearance": 0.2,                         // min copper-copper (mm)
  "track_width_min": 0.15,
  "via_diameter_min": 0.45, "via_drill_min": 0.2,
  "annular_ring_min": 0.13,
  "hole_to_hole_min": 0.25,
  "edge_clearance": 0.3,
  "silk_to_mask_min": 0.15
}
NetClass: {"clearance":0.2,"track_width":0.25,"via_diameter":0.8,"via_drill":0.4}
```

DRC (see `drc.py` in `ECAD_PLAN §3.3`) reports violations as
`{rule, severity, locs:[[x,y,layer]], items:[id,...], message}`; net-class values override globals
per net. Unrouted nets are reported via the **ratsnest** (board compile emits airwire segments
between the geometric nearest unconnected pads of each net).

## 7. Validation (`schema.py`)

- `validate_board(doc) -> []|[errors]`: schema tag; id uniqueness & prefixes (`fp/p/t/v/z/g`);
  every `pad.net`/`track.net`/`via.net`/`zone.net` either `null` or present in `nets`; layer ids in
  the stackup's valid set; outline closes; via layers subset of copper layers; smd pad has no drill,
  tht pad has drill.
- Net binding to schematic is advisory in the doc but enforced by the **board compile** (which
  re-derives expected nets from the linked netlist and flags mismatches as warnings, never rejects).

## KiCad round trip — contract revision v2

The in-memory schema identifier remains `aicad.pcb/1`; KiCad project files, not this
JSON representation, are the persisted authority. Imported objects retain `uuid` and
`kicad_extra` (unmodelled child S-expression nodes as parsed JSON), including raw
footprint library bodies. The root `kicad` object retains `version`, `generator`,
`generator_version`, `uuid` and `extra` (unmodelled top-level nodes). Copies drop their
UUID; newly created objects receive RFC-4122 v4 UUIDs on write, stored back in the
session for stable subsequent saves. The KiCad 10 writer converts +y-up document
coordinates to KiCad +y-down and resolves absent footprint bodies from installed libraries,
then native definitions. Unedited KiCad content must round-trip losslessly.
The writer emits KiCad board version `20260206`, generator `chudware` and
generator version `10.0`. KiCad CLI load and import/write/import fidelity are
the acceptance oracles; repeated writes are byte-stable.

A pad drill with `"shape":"oval"` is a slot: `diameter` is its x size and the optional `width`
its y size (mm, pad-local), as in KiCad's `(drill oval x y)`.

## Board specs and electrical net-class keys — contract revision v3

Added by `ecad_set_board_specs`, `ecad_stackup_solve` and `ecad_set_net_class`; all optional,
all persisted with the KiCad project. Lengths in mm.

```
rules.fab           {name, limits, sources, read?, outer_copper_oz?}; limits keys are
                    services/ecad/fab_check.py LIMIT_KEYS. Applying a house only raises rules.
rules.layer_roles   {copper layer id: "signal" | "plane_gnd" | "plane_pwr"}
rules.solder_mask   {thickness, over_copper, er, loss_tangent} | false
rules.etch_mm       trace base width minus top width
rules.roughness_um  RMS copper roughness
rules.coated        conformally coated board (IPC-2221 coated spacing)
NetClass            z0_target (ohm), z0_type "se"|"diff", z0_tol_pct, pair_skew_mm,
                    match_tolerance_mm, rise_time_ps, max_crosstalk (fraction), voltage_v,
                    current_a, temp_rise_c, interface, termination
```

Two nets of different classes keep the larger of their classes' clearances, as in KiCad, in DRC,
zone fill and autorouting. Analysis replies carry `unchecked`: rules the board gave no data for,
which are never a pass. `field2d.solve`, `board_em` and `fab_check` are pure functions over this
document.

## Pad frame and the back side — contract revision v4

Clarifies section 4; no key changes. `pad.pos`, `pad.angle` and `footprint.graphics` are in the
library footprint's own frame: front side, unturned, on both sides of the board. A footprint
with `"side":"bottom"` is turned over the **x axis** (y negated), as KiCad flips parts.
With footprint position `P` and angle `F`:

| | front | back |
|---|---|---|
| world point of local `(x, y)` | `P + R(F)·(x, y)` | `P + R(F)·(x, -y)` |
| world angle of local `a` | `F + a` | `F - a` |

Consumers take these from `schema::pad_world` / `pad_world_angle` (C++) or the functions of the
same names in `services/ecad/schema.py`; they never add the two angles themselves. `pad.layers`
and graphic layers name the layers the copper is really on, so `pcb_add_footprint` and
`pcb_edit_footprint` exchange front and back layers when the side changes.

A KiCad file holds absolute pad angles and back-side positions already flipped; the importer and
the writer convert, and nothing else does. Retained raw nodes stay in the file's own frame.

Boards are now written with generator version `10.1` (schematics stay `10.0`). A board by generator
`chudware` at an earlier version may hold pad angles that the older writer left footprint-local;
opening it corrects them, reports what it did in `warnings`, and leaves the document dirty until
it is saved. Parts an older version moved to the other side keep their pads on the first side's
copper until the side is set again; `warnings` names them, and names parts whose pad direction
could not be checked. Files by any other generator are taken as they are.

## Rule areas and DRC minimums — contract revision v5

No key changes. A KiCad rule area with keepouts stays a retained raw node (`kicad.extra`, or a
footprint's `kicad_extra` for a rule area inside a footprint; KiCad stores both in board
coordinates) and is saved unchanged. `keepout_areas` (`core/ecad/drc.h`) reads them with their
copper layers and their five switches (tracks, vias, pads, copper pour, footprints). Chudware's
pour leaves a rule area that forbids copper pours empty, the autorouter keeps tracks and vias out
of one that forbids them, and the quick check reports a `keepout` error for a track, via, pad or
filled pour inside one that forbids it. A footprint's own rule area does not apply to that
footprint's pads, as in KiCad. Footprint placement against a rule area is not checked.

Supersedes section 6 on one point: a NetClass's `track_width`, `via_diameter` and `via_drill` are
the sizes new copper of that class gets, as in KiCad, not DRC minimums. The quick check holds
copper to the board's DesignRules minimums (KiCad's Constraints); a NetClass `clearance` is still
a minimum, and DesignRules `clearance` is a floor under every class's, as KiCad's minimum
clearance is, in DRC and autorouting (zone fill already did so).

The quick check follows KiCad's reading of the copper: rectangular and rounded-rectangle pads
are their turned outline, an arc track is measured as the arc, an unplated hole no larger than
its pad is not copper, a plated slot's annular ring is measured along each of its axes, and a
gap short of a clearance by no more than KiCad's DRC epsilon (0.0005 mm) passes.
