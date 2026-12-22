# Contract: Schematic Document Schema — v1

> `SchematicDocument` (`schema: "aicad.sch/1"`). JSON-serializable, the **authority for
> connectivity**. Mirrors the conventions of `contracts/doc_schema.md`: canonical units are
> **mm internally** (display/grid in C++ only), ids are assigned and never reused, unknown keys are
> preserved on resave. Changes require a version bump.

## 1. Top-level

```json
{
  "schema": "aicad.sch/1",
  "id": "uuid4",
  "name": "Astable 555",
  "units": {"grid": 2.54},                 // mm; default 2.54 (100 mil)
  "sheets": [Sheet, ...],                   // at least one ("root")
  "symbols": [Symbol, ...],                 // placed component instances (flat list; each has sheet)
  "wires": [Wire, ...],
  "junctions": [Junction, ...],
  "labels": [Label, ...],
  "buses": [Bus, ...],
  "power": [PowerPort, ...],
  "no_connect": [NoConnect, ...],
  "graphics": [Graphic, ...],               // notes/lines/rects/text (non-electrical)
  "lib_cache": {libid: SymbolDef, ...},     // embedded copies so the doc is self-contained
  "annotations": {"next_ref": {"R": 3}}     // ref-des auto-number bookkeeping (advisory)
}
```

## 2. Coordinates & ids

- All positions are `[x, y]` in **mm**, sheet-local. +x right, +y **up** (math convention; the C++
  canvas flips for screen). Angles in **degrees CCW**.
- Id prefixes (never reused, per-document counters): symbols `s1`, pins are addressed
  `"s1.3"` (symbol id + pin number/name), wires `w1`, junctions `j1`, labels `l1`, buses `bus1`,
  power ports `pw1`, no-connects `nc1`, sheets `sh1`, graphics `g1`, sheet symbols `hs1`.

## 3. SymbolDef (library definition; in `lib_cache` and library files)

```json
{
  "libid": "Device:R",                      // "<lib>:<name>"
  "name": "R", "description": "Resistor",
  "keywords": "res resistor",
  "reference_prefix": "R",                  // default ref-des prefix
  "value": "R",                             // default value text
  "footprint_filters": ["R_*"],
  "pins": [Pin, ...],
  "graphics": [Graphic, ...],               // body drawing in symbol-local mm
  "units_count": 1,                         // multi-unit parts (e.g. quad op-amp = 4)
  "power": false,                           // true for power symbols (VCC/GND)
  "sim": {"model": "R", "pin_order": ["1","2"]}  // optional: maps to engine/sim device (see sim.md)
}
```

### 3.1 Pin

```json
{
  "number": "3",                            // pin number (string; "3", "A1", ...)
  "name": "OUT",
  "pos": [x, y], "angle": 0,                // root at body; angle points AWAY from body
  "length": 2.54,
  "type": "input|output|bidirectional|tri_state|passive|power_in|power_out|open_collector|open_emitter|unspecified|no_connect|free",
  "shape": "line|inverted|clock|...",       // cosmetic
  "unit": 1                                 // which sub-unit (multi-unit parts)
}
```

Pin `type` drives ERC (see `netlist.md`). `passive` for R/L/C; `power_in` for IC supply pins;
`power_out` for regulator outputs and power symbols.

## 4. Symbol (placed instance)

```json
{
  "id": "s1",
  "libid": "Device:R",
  "sheet": "sh1",
  "ref": "R1",                              // ref-des; "R?" if unannotated
  "value": "10k",
  "footprint": "Resistor_SMD:R_0603_1608Metric",  // footprint assoc (links to pcb)
  "pos": [x, y], "angle": 0, "mirror": "none|x|y",
  "unit": 1,
  "fields": {"MPN": "...", "Tolerance": "1%"},      // arbitrary user fields (BOM-visible)
  "sim_params": {"value": "10k"},           // optional override of SymbolDef.sim params
  "in_bom": true, "on_board": true, "dnp": false    // do-not-populate flag
}
```

Pin world position = symbol `pos` + rotate/mirror(SymbolDef pin `pos`). The compiler precomputes a
`pin_world` map; tools never hand-roll the transform (helper provided in `schema.py`).

## 5. Wire / Junction / Label / Bus / Power / NoConnect

```json
Wire:      {"id":"w1","sheet":"sh1","pts":[[x,y],[x,y],...],"bus":false}   // orthogonal polyline
Junction:  {"id":"j1","sheet":"sh1","pos":[x,y]}                           // explicit dot (4-way+ connect)
Label:     {"id":"l1","sheet":"sh1","pos":[x,y],"text":"CLK","scope":"local|global|hier","angle":0}
Bus:       {"id":"bus1","sheet":"sh1","pts":[...],"members":["D0","D1",...]}  // bus expansion
PowerPort: {"id":"pw1","sheet":"sh1","pos":[x,y],"net":"GND","symbol":"GND|VCC|+5V|..."}
NoConnect: {"id":"nc1","sheet":"sh1","pos":[x,y]}                          // marks a pin intentionally open
```

Connectivity (full rules in `netlist.md`): two endpoints connect when **coincident** (within
`1e-6` mm after grid snap). A wire crossing another wire's *midpoint* connects **only** if a
`Junction` sits there. A pin connects to a wire when the pin's world endpoint is coincident with a
wire vertex/endpoint. Labels of equal `text` (respecting scope/sheet) merge nets. Power ports of
equal `net` merge globally.

## 6. Sheet (hierarchy)

```json
{"id":"sh1","name":"root","parent":null,"size":[297,210],
 "instances_of":null,                       // non-null => this sheet embeds another sheet file/def (reserved)
 "ports":[{"name":"CLK","type":"input","pos":[x,y]}]}  // reserved per-sheet port list
```

A document carries a flat `sheets` list (at least one root). Hierarchy is layered on top via a
separate top-level **`sheet_symbols`** list (NOT by overloading the sheet object — keeping it a
distinct list mirrors how `symbols`/`wires`/etc. are flat, sheet-tagged lists, and keeps sheet-object
round-tripping unchanged):

```json
SheetSymbol: {
  "id":"hs1",                               // id prefix "hs" (never reused)
  "sheet":"sh1",                            // PARENT sheet this symbol is drawn on
  "child":"sh2",                            // the child sheet it instantiates
  "pos":[x,y],
  "pins":[{"name":"CLK","pos":[x,y],"shape":"input|output|bidirectional|tri_state|passive"}]
}
```

A sheet symbol is the parent-side instantiation of a child sheet; its **sheet pins** are named
connection points placed in the parent (like a component's pins). The child sheet exposes matching
**hierarchical labels** (`Label` with `scope:"hier"`) of the same name. Connectivity bridges the
two: a parent net touching sheet pin `"CLK"` of a symbol instantiating child `C` is the SAME net as
the `hier` label `"CLK"` in sheet `C` (see `netlist.md` §2). `global` labels and power still merge
across all sheets; `local` labels stay per-sheet.

Additive + backward-compatible: a document with no `sheet_symbols` (or none with `scope:"hier"`
labels) validates and netlists byte-identically to the pre-hierarchy flat behavior. `instances_of`
and the per-sheet `ports` list remain reserved.

## 7. Validation (`schema.py`)

- `validate_schematic(doc) -> []|[errors]`. Checks: schema tag, id uniqueness & prefix, every
  `symbol.libid` resolves in `lib_cache`, pin `unit` in range, wire `pts` length ≥2 and orthogonal
  (warn-only if diagonal), label scope enum, power `net` non-empty, sheet parent acyclic. Sheet
  symbols (`sheet_symbols`, prefix `hs`): `child` is a known sheet id, `pos` is `[x,y]`, each pin
  has a non-empty unique `name`, a `[x,y]` `pos`, and a valid `shape`. Absent `sheet_symbols`
  validates exactly as before.
- Numeric values stored as plain floats (mm). No expressions in v1 (CAD's equation engine is not
  wired into ECAD yet — reserved).
- Forward-compat: unknown top-level/object keys preserved verbatim on load→save round-trip.
## 8. v1.1 additions (additive; a v1 document validates unchanged)

Three top-level arrays and one object join §1. Every one of them either already appeared in a
KiCad import or was implied by §5 without ever being creatable or validated.

```json
{
  "bus_entries": [BusEntry, ...],   // the short diagonal tapping one member out of a bus
  "texts":       [Text, ...],       // schematic notes (was previously conflated with `graphics`)
  "title_block": {"title":"","company":"","rev":"","date":"",
                  "comment1":"","comment2":"","comment3":"","comment4":"","paper":"A4"}
}
```

```json
BusEntry { "id":"be1", "sheet":"sh1", "pos":[x,y], "size":[2.54,2.54],
           "bus":"b1"|null, "member":"D3"|null }
Text     { "id":"tx1", "sheet":"sh1", "pos":[x,y], "text":"...", "size":1.27, "angle":0 }
Graphic  { "id":"g1", "sheet":"sh1", "kind":"line|rect|circle|arc|polyline",
           "pts":[[x,y],...], "radius":0, "a0":0, "a1":0, "width":0.15, "filled":false }
Bus      { "id":"b1", "sheet":"sh1", "name":"D[0..7]", "pts":[[x,y],...] }
```

`validate_schematic` now checks id uniqueness/prefix for `buses` (`b`), `bus_entries` (`be`),
`texts` (`tx`), `graphics` (`g`) and `sheets` (`sh`) — v1 validated only symbols/wires/junctions/
labels/power/no-connect/sheet-symbols, so a malformed bus or graphic passed silently. Graphic
`kind` is checked against `schema::graphic_kinds()`; a `BusEntry.bus` must name an existing bus;
a sheet symbol's `child` must name an existing sheet.

**Multi-unit references.** Two symbols may share a non-`?` `ref` when their `libid` matches and
their `unit` differs — that is one physical part drawn as several units, and the netlist emits it
as ONE component. v1's validator rejected any shared ref outright, which made multi-unit parts
unrepresentable. A shared ref with equal units is still an error (`unit_ref_conflict` in ERC).

**Symbol assembly flags.** `in_bom` and `on_board` are first-class and settable (v1 hard-coded
both to `true` at creation and offered no edit path), and `datasheet` is promoted out of `fields`
into its own slot so the KiCad importer stops discarding it.

## KiCad round trip — contract revision v2

The in-memory schema identifier remains `aicad.sch/1`; KiCad project files, not this
JSON representation, are the persisted authority. Imported objects retain `uuid` and
`kicad_extra` (unmodelled child S-expression nodes as parsed JSON). The root `kicad`
object retains `version`, `generator`, `generator_version`, `uuid`, `extra` (unmodelled
top-level nodes) and `lib_symbols` mapping library IDs to raw symbol nodes. Copies drop
their UUID; newly created objects receive RFC-4122 v4 UUIDs on write, stored back in
the session for stable subsequent saves. The KiCad 10 writer converts +y-up document
coordinates to KiCad +y-down and resolves embedded symbols from retained nodes, installed
libraries, then native definitions. Unedited KiCad content must round-trip losslessly.
The writer emits KiCad schematic version `20260306`, generator `chudware` and
generator version `10.0`. KiCad CLI load and import/write/import fidelity are
the acceptance oracles; repeated writes are byte-stable.

## KiCad hierarchy — contract revision v3

`instances_of` (§6, reserved in v1) now holds a sheet's KiCad `Sheetfile`, relative to the
folder of the file that holds its sheet symbol. Opening a root `.kicad_sch` imports every
sheet file it reaches, recursively, onto the sheet its symbol instantiates; their objects carry
that sheet's `id`, and their hierarchical labels meet the symbol's sheet pins as in §6.

A sub-sheet's `Sheet` gains a `kicad` object with the same keys as the root `kicad` object of
revision v2 (`uuid`, `version`, `generator`, `generator_version`, `extra`, `lib_symbols`) for
its own file. A sheet whose file is not read (missing on disk, or inline text) carries
`"kicad_missing": true`, stays empty, and the import adds the warning
`kicad_missing_sheet: <path>`; a file that includes itself adds `kicad_sheet_cycle: <path>`;
one on a network share the root sheet is not on is not opened and adds
`kicad_network_sheet_refused: <path>`.

**Shared sheet files.** KiCad can show one file through several sheet symbols. Each instance
is its own `Sheet` with a full copy of the file's objects, so the netlist, ERC and board sync
see every instance. A copy keeps the file's KiCad `uuid`s; its `ref` and `unit` are that
instance's, read from the symbol's `(instances (project .. (path "/<root>/<sheet>..")))` entry.
The file is written from its first instance in `sheets` order; every other instance adds only
its references and units to the instance paths. Saving refuses an instance other than the
first whose objects differ from the file in anything else (an edit, an addition or a deletion),
since one file cannot hold both.

**Files.** Saving writes the root file and each sub-sheet file beside it (`write_kicad_sch_files`),
rewriting only files whose bytes change and never a file the session did not read. A sheet that no
sheet symbol shows is written into the root file, as before. A native sheet with no
`instances_of` is saved as `<name>.kicad_sch` (`<name>_<id>.kicad_sch` when that name is taken).
A recovery snapshot keeps its sub-sheet files in its metadata under `sheet_files`.
