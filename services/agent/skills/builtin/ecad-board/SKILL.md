---
name: ecad-board
description: Design schematics and PCBs with library symbols, net checks, mechanical clearance, visual inspection and manufacturing checks.
inject: auto
triggers:
  keywords: [schematic, pcb, ecad, board outline, footprint, netlist, kicad, route the board, autoroute, autoplace, ground plane, copper pour, silkscreen, solder mask]
  tools: [ecad_new_schematic, ecad_to_3d, ecad_plot, ecad_export, describe_board, ecad_status, ecad_autoroute, ecad_autoplace]
  phases: []
---

# ECAD Board

## Sequence

1. **Mechanical envelope first** when the board lives in a housing — measure keep-outs and
   connector heights from the CAD part (`measure_part` / mates). Do not invent board outline vs
   enclosure in parallel.
2. Schematic: start with library symbols/parts (`part_search` in ECAD domain / project libraries).
   Prefer standard passives and connectors.
3. Assign footprints; run ERC/net checks available on the ECAD tool surface before layout.
4. Derive the board outline from the mechanical design and place connectors first.
   Read the connectivity counts and findings after placement, routing and zone edits.
   Resolve crossings, courtyard overlaps and unconnected nets before continuing.
5. Inspect the KiCad board image from `ecad_export(kind="render")` when a visual
   deliverable is needed. Run `ecad_run_drc` and manufacturing checks before sign-off.
6. Call `ecad_to_3d(doc_id=board_id)` to export a STEP and import a new CAD part.
   Insert its returned `step_path` (or a saved native version) using
   `asm_add_component(path=step_path, doc_id=assembly_id)`, then mate it.
7. Validate: board-in-enclosure interference, connector mate alignment (`interface_check`),
   power budget if rails exist.
8. Request appropriate ECAD and power checks explicitly in `verify_battery`; inspect
   `coverage.ran` and `coverage.skipped`. The default battery only covers its reported checks.

## Rules

- Verify-before-done — no "schematic complete" without ERC + footprint assignment check.
- Interface-first: connector and mounting-hole positions come from the mechanical mating part.
- Search phrasing for electronics: `USB-C receptacle 16pin`, `M3 standoff 6mm`, not "power jack thing".
- Use `ecad_status` for refs and nets, `ecad_plot` for schematic plots and
  `describe_board` for layout details. Check the exported 3D part with `render_part`.

## Deeper docs

- `cad_guide('ecad')` when available; cheatsheet under agent prompts ECAD
- Mechanical mate workflow: `cad_skill("edit-assembly")`
