"""tool_guidance.ecad — curated options for the ecad tool family."""
from __future__ import annotations

from typing import Any

ENTRIES: dict[str, dict[str, Any]] = {
    "ecad_annotate": {
        "prompt_note": (
            "Use after placement or before BOM/export. Exact dialect: "
            "ecad_annotate(scope='all'|'sheet', mode='keep'|'reset', "
            "sheet='<sheet-id>'|None, doc_id=''). 'keep' fills unresolved "
            "refs; 'reset' renumbers the selected scope. Next: ecad_status "
            "to read the assigned refs."
        ),
    },
    "ecad_bom": {
        "prompt_note": (
            "Schematic BOM output via KiCad CLI. Exact dialect: "
            "ecad_bom(doc_id='', fmt=None|'csv'|'json', "
            "exclude_dnp=True, path=None). Next: ecad_plot for the drawing deliverable."
        ),
    },
    "ecad_bus": {
        "prompt_note": (
            "Create the named bus polyline. Exact dialect: "
            "ecad_bus(name='D[0..7]', points=[[x,y],[x,y],...], doc_id=''); "
            "coordinates are schematic mm. Next: ecad_bus_entry for each used "
            "member, then ecad_lint_schematic."
        ),
    },
    "ecad_bus_entry": {
        "prompt_note": (
            "Connect one wire to one expanded bus member. Exact dialect: "
            "ecad_bus_entry(x, y, bus='D[0..7]', member='D0', doc_id=''); "
            "(x,y) is the bus-side endpoint. Next: ecad_netlist to confirm "
            "the member binding; lint catches unresolved entries."
        ),
    },
    "ecad_delete": {
        "prompt_note": (
            "Delete a schematic entity by internal id, or a symbol by ref. "
            "Exact dialect: ecad_delete(id_or_ref='w3'|'R1', doc_id=''). "
            "Use the id returned by the edit or a confirmed symbol reference. "
            "Check the returned net and ERC changes."
        ),
    },
    "ecad_edit_symbol": {
        "prompt_note": (
            "Edit in place by ref or symbol id; omitted slots stay unchanged. "
            "Exact dialect: ecad_edit_symbol(ref_or_id, value=None, ref=None, "
            "footprint=None, dnp=None, in_bom=None, on_board=None, "
            "datasheet=None, unit=None, angle=None, mirror=None, x=None, "
            "y=None, fields=None, doc_id=''). Next: ecad_status and read the "
            "returned pin/net/ERC readback."
        ),
    },
    "ecad_find_footprint": {
        "prompt_note": "Search installed KiCad footprints with ecad_find_footprint(query='', limit=30); use the returned fpid rather than guessing.",
    },
    "ecad_kicad_status": {
        "prompt_note": "Use ecad_kicad_status() to inspect the KiCad installation and available libraries before checks or exports.",
    },
    "ecad_open": {
        "prompt_note": "Open a KiCad project, schematic, or board with ecad_open(path). Agent edits are saved to the bound KiCad files; resolve lock or external-change errors rather than overwriting another editor.",
    },
    "ecad_junction": {
        "prompt_note": (
            "Electrically join crossing/T wires at exact world coordinates. "
            "Exact dialect: ecad_junction(x, y, doc_id=''). Do not use it "
            "for a visual crossing that should remain separate. Next: "
            "ecad_netlist to confirm membership."
        ),
    },
    "ecad_netlist": {
        "prompt_note": (
            "Compiled connectivity readback. Exact dialect: "
            "ecad_netlist(doc_id='', fmt='summary'|'json'|'kicad', "
            "path=None). summary is bounded names/counts; json is the full "
            "structured netlist; a path produces a KiCad CLI netlist artifact."
        ),
    },
    "ecad_no_connect": {
        "prompt_note": (
            "Mark one intentionally open pin at its exact world xy from the "
            "placed pin list. Exact dialect: ecad_no_connect(x, y, doc_id=''). "
            "Never use it to hide an unknown connection. Next: ecad_status "
            "and confirm that specific pin clears honestly."
        ),
    },
    "ecad_note": {
        "prompt_note": (
            "Add non-electrical sheet text. Exact dialect: "
            "ecad_note(x, y, text, size=1.27, doc_id=''). It does not name or "
            "connect a net; use ecad_label for that. Next: ecad_plot to verify "
            "the note in the deliverable."
        ),
    },
    "ecad_plot": {
        "prompt_note": (
            "Produce the deliverable vector drawing. Exact dialect: "
            "ecad_plot(doc_id='', fmt=None|'svg'|'pdf', path=None, sheet=None, "
            "title_block=True). It always writes confirmed artifact path(s); "
            "sheet=None plots all sheets. Next: include returned paths/bytes "
            "in the handoff."
        ),
    },
    "ecad_load_symbol_library": {
        "prompt_note": (
            "Escape hatch when the native catalog genuinely lacks a part and "
            "you were handed a vendor .kicad_sym file. Exact dialect: "
            "ecad_load_symbol_library(path). It registers every symbol in the "
            "file and reports the added libids. Do NOT reach for this to "
            "invent a part you have no file for — use ecad_make_part with a "
            "real pinout instead. Next: ecad_symbols to confirm the exact "
            "imported libid, then ecad_place_symbol."
        ),
    },
    "ecad_symbols": {
        "prompt_note": (
            "Native catalog discovery; use this instead of guessing libids. "
            "Exact dialect: ecad_symbols(query='', limit=20), limit 1..100. "
            "Results carry exact libid/pin metadata. Next: feed an exact libid "
            "to ecad_place_symbol."
        ),
    },
    "ecad_lint_schematic": {
        "prompt_note": (
            "Drawing/bus self-check BEFORE ecad_run_erc, which catches "
            "electrical faults: symbol overlap, dangling ends, wires through "
            "bodies, floating labels, unresolved bus entries, bus labels "
            "without member wires, and unnamed buses. Names exact ids/xy/text; "
            "next action is fix each finding and rerun lint."
        ),
    },
    "ecad_make_part": {
        "prompt_note": (
            "Creates a real symbol+footprint from a pinout YOU supply — "
            "this is what ecad_find_part routes to when it refuses to "
            "substitute a >3-pin part. Requires name + pins (each "
            "{number,name,type,side}) + package "
            "(chip/soic/qfn/qfp/sot/dip/header/module_castellated) with its "
            "pitch/body dims. It will NOT invent a pinout from a part name: "
            "no pins means refusal. Pin type must be the exact KiCad enum — "
            "'power'/'vcc'/'gnd' are refused as ambiguous, use power_in or "
            "power_out. Then ecad_place_symbol by the returned libid."
        ),
    },
    "ecad_route_diff_pair": {
        "prompt_note": (
            "Routes ONE coupled pair on an already-routed board — use this "
            "instead of ecad_autoroute when you only need to add or redo a "
            "pair, since autoroute rips up every other net. Exact dialect: "
            "ecad_route_diff_pair(net_p, net_n, opts=None), opts keys "
            "diff_gap/length_tol/pitch/max_grid_cells/via_cost/bend_cost/"
            "min_clearance. Width comes from the net class — there is no "
            "width or layer option here. Never assume matching succeeded: "
            "read routed, then compare skew_mm against your length_tol and "
            "check coupled_pct. Next: ecad_run_drc."
        ),
    },
    "ecad_route_pad_to_pad": {
        "prompt_note": (
            "Hand-routes the nets ecad_autoroute reported as failed. Needs "
            "from_ref/from_pad/to_ref/to_pad. The net is READ off the pads "
            "— pads on different nets are refused, never shorted. Width "
            "comes from the ecad_stackup_solve net class unless you pass "
            "width. It keeps clearance to other nets' copper: straight when "
            "clear, else routed around it with vias where they fit "
            "(allow_vias=False: one layer); if nothing clears it adds "
            "nothing and names the blockers. to_layer finishes on another "
            "layer; via_at pins the via (checked). Real tracks, so "
            "ecad_run_drc sees them."
        ),
    },
    "board_from_schematic": {
        "prompt_note": (
            "One-call layout on the wired schematic. By default creates a sibling "
            "board file; if it already exists, ecad_open it and use "
            "ecad_update_from_sch instead. pcb_name or pcb_path selects a "
            "separate board without overwrite. Pass ERC first and inspect DRC."
        ),
        "timeout_s": 300,
    },
    "ecad_add_power": {
        "prompt_note": (
            "Drop on a pin's world xy (from ecad_place_symbol's pin list) to "
            "bond it to the rail wire-free; undriven-power ERC clears only "
            "via a port."
        ),
    },
    "ecad_add_zone": {
        "prompt_note": (
            "Common case: net='GND' with no geometry floods the board "
            "outline. The pour is preview-only until ecad_fill_zones — fill "
            "before export/DRC."
        ),
    },
    "ecad_airflow_handoff": {
        "prompt_note": (
            "Minutes-long OpenFOAM CHT — only when convection presets look "
            "wrong (enclosure/fan). dry_run=True inspects the case; verify "
            "after with ecad_verify_airflow."
        ),
        "timeout_s": 600,
    },
    "ecad_autoplace": {
        "prompt_note": (
            "Run after ecad_update_from_sch and before routing; "
            "deterministic at seed 0. board_from_schematic already includes "
            "this step."
        ),
    },
    "ecad_autoroute": {
        "prompt_note": (
            "Needs a ratsnest — ecad_update_from_sch first; run ecad_run_erc before "
            "routing. Failed nets are named; check net classes and placement "
            "density, give them room or route by hand. After moving parts on a "
            "routed board pass clear_existing=True: old tracks stay put and "
            "block the new ones. ecad_optimize_traces polishes after."
        ),
        "timeout_s": 180,
    },
    "ecad_import_ses": {
        "prompt_note": (
            "Only for a .ses an external router wrote from ecad_export(kind='dsn'); "
            "ecad_autoroute(engine='freerouting') already does that round trip. Pass "
            "dsn_path when the .dsn is not beside the .ses. Locked copper stays."
        ),
        "timeout_s": 180,
    },
    "ecad_check_diff_impedance": {
        "prompt_note": (
            "Both nets must already be routed. To CHANGE geometry toward a "
            "target, solve first with ecad_stackup_solve — this only "
            "measures."
        ),
    },
    "ecad_check_impedance": {
        "prompt_note": (
            "Solves every routed segment; omit net_or_ref to scan all "
            "nets. Passes only with filled plane copper under the trace. "
            "Enter the fab's Er, mask and etch with ecad_set_board_specs."
        ),
    },
    "ecad_design": {
        "prompt_note": (
            "Front door for a new circuit: plain-English request -> "
            "verified schematic + sim, offline via recipes. It becomes the "
            "active doc; board_from_schematic is next."
        ),
        "timeout_s": 300,
    },
    "ecad_export": {
        "prompt_note": (
            "KiCad CLI generates fabrication outputs; without KiCad the "
            "error names the native alternative (ecad_to_3d for STEP, "
            "render_part for images). Use "
            "ecad_export(kind='gerber', path=..., opts=None); fabrication "
            "kinds run DRC and DFM first and are refused on errors. "
            "allow_errors=True only when the user accepts them."
        ),
    },
    "ecad_fill_zones": {
        "prompt_note": (
            "Fill copper zones after routing and re-run after copper edits. "
            "KiCad fills KiCad-file zones when installed; otherwise the "
            "native filler pours every zone (a warning says so). KiCad's "
            "DRC also refills zones for its check."
        ),
    },
    "ecad_find_part": {
        "prompt_note": (
            "Always search before placing — never invent a libid/fpid. Feed "
            "the exact libid of a hit to ecad_place_symbol."
        ),
    },
    "ecad_fpga_check": {
        "prompt_note": (
            "Schematic-side (not board) bank/pin checks; pass io= to declare "
            "IOSTANDARDs or VCCIO inference is a guess."
        ),
    },
    "ecad_label": {
        "prompt_note": (
            "Same text+scope merges nets — the clean wire-free connect "
            "across a sheet (scope='global' crosses sheets). Names feed "
            "ERC, netlist, and SPICE probes."
        ),
    },
    "ecad_make_board": {
        "prompt_note": (
            "One-shot sync->route->fill->DRC from the active schematic. By "
            "default creates a sibling board; if it exists, ecad_open it and "
            "use ecad_update_from_sch. pcb_name or pcb_path selects a separate "
            "board without overwrite; hostcheck=True adds the MCU rule pack."
        ),
        "timeout_s": 300,
    },
    "ecad_new_pcb": {
        "prompt_note": (
            "Manual board path: new PCB -> footprints (fpids via "
            "ecad_find_part) -> route -> ecad_run_drc. For a "
            "schematic-driven board use board_from_schematic instead."
        ),
    },
    "ecad_new_schematic": {
        "prompt_note": (
            "Becomes the active doc — omit doc_id afterwards. Next moves: "
            "ecad_find_part, then ecad_place_symbol with value set."
        ),
    },
    "ecad_optimize_traces": {
        "prompt_note": (
            "Run after autoroute. Use organic=True for tangent bends, targets={net: ohms} "
            "to restrict organic changes and tune single-ended widths. Refill and check "
            "DRC, lengths and impedance."
        ),
        "timeout_s": 180,
    },
    "ecad_place_symbol": {
        "prompt_note": (
            "libid must come from ecad_symbols or ecad_find_part. Set value "
            "now ('1k', '5') for simulation, and keep the returned pin xy "
            "list — ecad_wire needs it."
        ),
    },
    "ecad_run_dfm": {
        "prompt_note": (
            "Fab-readiness pass once DRC is clean; fix courtyard_overlap "
            "first, then drill_min. Set the board house first with "
            "ecad_set_board_specs; `unchecked` entries are not passes."
        ),
    },
    "ecad_run_drc": {
        "prompt_note": (
            "KiCad CLI runs the authoritative board DRC when installed; "
            "otherwise Chudware's native DRC runs (source:'native'). "
            "Pour (zone_clearance) errors there mean a stale fill: "
            "ecad_fill_zones, then check again. Pair it with ecad_run_dfm "
            "before export."
        ),
    },
    "ecad_run_erc": {
        "prompt_note": (
            "KiCad CLI runs the authoritative schematic ERC before board "
            "sync when installed; otherwise the native ERC runs "
            "(source:'native'). Inspect violations."
        ),
    },
    "ecad_run_hostcheck": {
        "prompt_note": (
            "Catches board-bricking MCU/FPGA issues DRC can't (decoupling, "
            "sequencing, crystal, straps); needs eng metadata — seed via "
            "sim_params.eng."
        ),
    },
    "ecad_run_pdn": {
        "prompt_note": (
            "DC IR-drop on routed copper. Currents come from rail metadata "
            "or sink_overrides — unknown draws are reported, never "
            "modelled as 0 A."
        ),
        "timeout_s": 180,
    },
    "ecad_run_sicheck": {
        "prompt_note": (
            "Fires only from ecad_set_net_class declarations — declare "
            "z0_target/rise_time/match/skew/termination first or nothing "
            "runs. `unchecked` entries mean incomplete, not passed."
        ),
    },
    "ecad_set_board_specs": {
        "prompt_note": (
            "Call before routing with the board house and any Er, loss "
            "tangent, copper, mask or etch figures it publishes; every DRC, "
            "DFM and impedance check then uses them. Never invent figures."
        ),
    },
    "ecad_set_net_class": {
        "prompt_note": (
            "THE SI-rule declaration path (params merge additively, same "
            "schema ecad_stackup_solve writes); ecad_run_sicheck reads "
            "these classes."
        ),
    },
    "ecad_simulate": {
        "prompt_note": (
            "Start with 'op', then tran/ac; omitting probes returns a "
            "bounded ~12-node set. netlist_source='native' is the default; "
            "netlist_source='kicad' uses KiCad-exported SPICE models and "
            "includes with ngspice and never falls back to MNA. Inspect the "
            "reported netlist_source and actual backend."
        ),
        "timeout_s": 180,
    },
    "ecad_stackup_solve": {
        "prompt_note": (
            "Solve BEFORE routing so autoroute/DRC inherit solved "
            "widths/gaps via net classes; net_map binds existing nets. "
            "Works boardless for design-ahead."
        ),
    },
    "ecad_status": {
        "prompt_note": (
            "First call when unsure — compact counts plus prioritized "
            "next_actions. erc_available=false means ERC failed and is NEVER "
            "a clean result. Drill down with detail='list'/'full' + "
            "include='pins,members' only when wiring."
        ),
    },
    "ecad_sweep": {
        "prompt_note": (
            "One parameter, explicit values list (no start/stop/step); "
            "re-runs the analysis per value — keep the list short on "
            "transient runs."
        ),
        "timeout_s": 180,
    },
    "ecad_tf": {
        "prompt_note": (
            "DC gain + Rin + Rout in one shot — the amp gain/loading "
            "check. backend='ngspice' only matters for vendor .SUBCKT "
            "parts."
        ),
    },
    "ecad_thermal_handoff": {
        "prompt_note": (
            "Board->thermal FEA in one call; unpowered components get no "
            "source (coverage.unpowered_refs). dry_run inspects BCs; "
            "ecad_verify_thermal gives the verdict."
        ),
        "timeout_s": 300,
    },
    "ecad_to_3d": {
        "prompt_note": (
            "Run once the board has an outline; writes STEP plus the "
            "boardphys sidecar that thermal/PDN/power_budget consume, and "
            "opens the board as a part (part_doc_id). KiCad's export with "
            "real models when installed, else engine:'native' (drilled "
            "board + one box per component). render_part(part_doc_id) "
            "shows it; use it for enclosure design."
        ),
    },
    "ecad_update_from_sch": {
        "prompt_note": (
            "The schematic->board sync: run after ERC-clean wiring, before "
            "routing; re-run to re-sync after schematic edits. Sim "
            "sources/power symbols skip by design."
        ),
    },
    "ecad_verify_airflow": {
        "prompt_note": (
            "Follow-up to ecad_airflow_handoff (uses the session's last "
            "solves by default); an optimistic preset returns an "
            "effective-h to re-run with."
        ),
    },
    "ecad_verify_thermal": {
        "prompt_note": (
            "Verdict step after ecad_thermal_handoff: Tj vs limits + "
            "theta_ja cross-check. The 75% tolerance is deliberate — "
            "catches setup blunders, not layout accuracy."
        ),
    },
    "ecad_vibe_check": {
        "prompt_note": (
            "Screening, not sign-off: default flat PSD is a NAVMAT-class "
            "level — pass psd_breakpoints for a spec-true run. dry_run "
            "shows mounts/mass model first."
        ),
        "timeout_s": 300,
    },
    "ecad_wire": {
        "prompt_note": (
            "Pins accept numbers or names from ecad_place_symbol's pin "
            "list; confirm the join in the returned net_members. For rails "
            "prefer ecad_add_power."
        ),
    },
    "heatsink_select": {
        "prompt_note": (
            "Run ecad_thermal_handoff FIRST — this re-solves on its "
            "cached mesh, one solve per candidate. Impossible targets "
            "name the best achievable, never fake a win."
        ),
        "timeout_s": 600,
    },
    "power_budget": {
        "prompt_note": (
            "Bookkeeping, not SPICE: feed board_path from ecad_to_3d's "
            "sidecar and power_profile_path from fw_power_profile, else "
            "it runs degraded (labelled)."
        ),
    },
}
