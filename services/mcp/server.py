"""Chudware MCP server.

Exposes the Chudware modeling engine — the SAME C++ core (`libchudware.dll`) the desktop app
runs — as MCP tools, so an MCP client (Claude in cowork/chat or Claude Code) can drive
real parametric CAD and simulation: build an editable feature tree with the plain-English
geometry vocabulary, render an annotated image to self-review, run FEA (static/modal) and
wind-tunnel CFD, make 2D drawings, pull standard hardware, and export STEP/STL/3MF/etc.

This is parity with the in-app AI agent — except YOU (the model calling these tools) are the
brain. `cad_guide()` lists focused topics; request only the needed topic, then model → render →
iterate → simulate exactly like the app does.

Mechanical CAD + simulation tools live in the `cad_*_tools` family modules (driven through
`core_bridge`, the ctypes bridge to the staged DLL). ECAD (schematic/PCB) tools live in the
`ecad_*_tools` family modules.
Runs over stdio; the desktop host registers it into the machine's MCP client configs.
"""
from __future__ import annotations

import atexit
import functools
import glob
import os
import signal
import sys
import tempfile
import threading
import time
from weakref import WeakValueDictionary

_MALLOC_CHECKED = False


def _reexec_with_fast_malloc() -> None:
    """Re-exec THIS process with a fast allocator preloaded (tcmalloc), then return in the child.

    OCCT's booleans/meshing are allocation-heavy; tcmalloc cuts modeling time ~5-10% vs glibc
    malloc (measured, tools/perf_regression.py) with no logic change and ctest still green. The
    engine is dlopened via ctypes, so linking an allocator into libchudware wouldn't override the
    already-resolved glibc malloc — LD_PRELOAD before the process allocates is the only reliable
    way, hence this early self-reexec. Opt out with CHUDWARE_NO_FAST_MALLOC=1. Loop-guarded + fully
    best-effort: any problem just continues on the default allocator.

    With the shared daemon, which links tcmalloc itself, this process runs Python only: the
    preload gained no time there and held 20-28 MB more. Then only the processes started from
    here get it, since a simulation job runs an engine of its own.
    """
    global _MALLOC_CHECKED
    if _MALLOC_CHECKED:
        return  # already decided in this process (the __main__ guard below runs it first)
    _MALLOC_CHECKED = True
    if os.name == "nt":
        return
    from services.packaged import packaged

    if packaged():
        return  # no interpreter to re-exec; the sidecar rejects its own path as an argument
    if os.environ.get("CHUDWARE_NO_FAST_MALLOC") or os.environ.get("_CHUDWARE_MALLOC_REEXEC"):
        return
    pre = os.environ.get("LD_PRELOAD", "")
    if "tcmalloc" in pre or "jemalloc" in pre:
        return  # an allocator is already preloaded (by a launcher) — respect it
    import ctypes.util
    lib = None
    for cand in ("/lib64/libtcmalloc_minimal.so.4", "/usr/lib64/libtcmalloc_minimal.so.4",
                 "/usr/lib/x86_64-linux-gnu/libtcmalloc_minimal.so.4"):
        if os.path.exists(cand):
            lib = cand
            break
    if lib is None:
        found = ctypes.util.find_library("tcmalloc_minimal") or ctypes.util.find_library("jemalloc")
        lib = found
    if not lib:
        return
    os.environ["LD_PRELOAD"] = (lib + (":" + pre if pre else ""))
    os.environ["_CHUDWARE_MALLOC_REEXEC"] = "1"  # sentinel: never re-exec twice
    if os.environ.get("CHUDWARE_ENGINE_DAEMON", "1") != "0":
        return
    try:
        os.execv(sys.executable, [sys.executable] + sys.argv)
    except Exception:  # noqa: BLE001
        pass  # exec failed -> fall through and run on the default allocator


if __name__ == "__main__":
    # `python -m services.mcp.server` starts the stdio supervisor, which runs this module
    # again as its worker child (CHUDWARE_MCP_WORKER=1) and swaps that child for current
    # code on reload_server. Decided before the tool imports so the relay stays small.
    from services.mcp import supervisor as _supervisor
    if _supervisor.should_supervise():
        raise SystemExit(_supervisor.run())
    # The serving process (worker child, or an unsupervised run) re-execs onto the fast
    # allocator HERE, before the tool imports, so they are not paid twice. main() calls it
    # again for entry points that import this module (the compiled build); that call is a
    # no-op once this one has run.
    _reexec_with_fast_malloc()

from mcp.server.fastmcp import FastMCP

from services.mcp.lazy_tools import LazyToolManager
from services.mcp.modelling_notes import CONVENTIONS, GEOMETRY_PITFALLS, MATERIALS
from services.windows_process import sync_std_handle

# Profile selects how much scaffolding the server exposes + how prescriptive its instructions
# are. `full` (default) is the supervised experience tuned for small local models: the long
# how-to instructions plus the DAG/mission/buildgraph/advisory/ledger/workspace orchestration
# families. `lite` is for capable models (e.g. mythos) that drive themselves: it keeps EVERY
# capability + calculator + sourcing helper but drops the orchestration/supervision families
# and swaps in a short, non-prescriptive instruction block, so the model runs freer and we
# don't spend input tokens on a workflow it won't follow.  Switch with CHUDWARE_MCP_PROFILE=lite.
# WI-16: capability letter also influences the default — C (frontier) prefers lite; A/B full.
# Explicit CHUDWARE_MCP_PROFILE always wins. CHUDWARE_CAPABILITY=A|B|C or CHUDWARE_TIER can select.
_PROFILE_ENV = os.environ.get("CHUDWARE_MCP_PROFILE", "").strip().lower()


def _capability_letter_from_env() -> str:
    return (os.environ.get("CHUDWARE_CAPABILITY") or "").strip().upper()


def _resolve_mcp_profile() -> str:
    """full | lite — explicit env wins; else capability letter C → lite (WI-16)."""
    if _PROFILE_ENV in ("full", "lite"):
        return _PROFILE_ENV
    letter = _capability_letter_from_env()
    if letter not in ("A", "B", "C"):
        # Best-effort: map active tier → capability letter without hard-importing
        # the full agent package at MCP import time when unavailable.
        try:
            from services.agent.capability import resolve_capability  # noqa: PLC0415
            tier = (os.environ.get("CHUDWARE_TIER") or "").strip()
            if tier:
                letter = resolve_capability(tier).letter
        except Exception:  # noqa: BLE001
            letter = ""
    if letter == "C":
        return "lite"
    if letter in ("A", "B"):
        return "full"
    return "full"  # historical default


_PROFILE = _resolve_mcp_profile()
_LITE = _PROFILE == "lite"

# WI-16 SOFT phrasing tails (capability dial). Lite carries C (minimal); full
# carries A mandatory discipline when the server is in supervised mode. B uses
# full + suggestive block when CHUDWARE_CAPABILITY=B. The buildgraph/plan-template
# sentence is appended only in the full profile: lite does not register buildgraph_*.
_SOFT_A = (
    "\n[CAPABILITY_SOFT] A — MANDATORY DISCIPLINE (local scaffold)\n"
    "calculate-before-model: never invent load-bearing numbers — run fit_calc / "
    "research_* / the matching calculator before dimensioned features.\n"
    "datum-first; fillet-last within a region; read-back after every mutation "
    "(describe_part / check_sketch) before the next mutate; "
)
_SOFT_A_FULL_TAIL = "use plan/buildgraph templates rather than free-forming the tree.\n"
_SOFT_A_LITE_TAIL = "do not free-form the tree without a feature plan.\n"
_SOFT_B = (
    "\n[CAPABILITY_SOFT] B — RECOMMENDED DISCIPLINE (budget)\n"
    "Suggested build order: datums → solids → secondary → patterns → blends. "
    "Verify after feature groups (not necessarily every call). Name features. "
    "Preflight recommended on non-trivial ops. Calculate when uncertain.\n"
)
_SOFT_C = (
    "\n[CAPABILITY_SOFT] C — HARD FLOORS ONLY (frontier freedom)\n"
    "Prefer verify_battery before done; checkpoint before irreversible ops. "
    "No prescribed build order beyond those process floors.\n"
)


def _soft_tail_for_profile() -> str:
    letter = _capability_letter_from_env()
    if letter not in ("A", "B", "C"):
        letter = "C" if _LITE else "A"
    if letter == "A":
        return _SOFT_A + (_SOFT_A_LITE_TAIL if _LITE else _SOFT_A_FULL_TAIL)
    if letter == "B":
        return _SOFT_B
    return _SOFT_C


_TOOL_CALL_GUIDANCE = (
    "\nTOOL CALL CONTRACTS: In the app, list_tool_categories searches the tools available "
    "to this runtime, including inactive tools. Running an inactive CAD "
    "tool (as a bash command or Eval tool.<name>()) enables it for the conversation, subject "
    "to tool policy; then run it again. When explicitly calling enable_tools, wait for it to "
    "succeed before running that tool in another call; do not batch them together. "
    "For wiring harnesses use cad_guide('harness') and the harness tool category: "
    "define connectivity and placements, route, inspect checks and electrical assumptions, "
    "then produce geometry and formboard as needed. When a route fails, fix the named "
    "connector with harness_edit(action='edit_connector') and re-route with reroute=True "
    "rather than creating new harnesses or probing; a grown bundle with no room names its "
    "bundle_wires and required bend radius; delete scratch harnesses with "
    "harness_edit(action='delete_harness'). Place board connectors with "
    "harness_add_connector(footprint={ecad_doc_id, ref, board_to_world, height_mm}) and "
    "give harness_route the cable's bundle_bend_radius_mm; separate cables keep clear of "
    "each other. harness_build_geometry builds coloured wire leads (each wire's color), "
    "jackets and nominal housings. Formboard drawing-sheet integration "
    "is not supported. "
    "Use cad_guide('eval-helper') for the awaited helper with a positional-only tool selector. "
    "A result's details are already decoded. A refused call returns {ok:false, error, ...} so check ok first. "
    "A reply with status:'running' and a job_id is still pending. Call wait_job(job_id). "
    "Oversized results are at details._truncated.full_result. Recover _truncated.full_result "
    "JSON before using fields, never repeat a mutation to recover its reply. "
    "Face/edge SIDs are revision-scoped: requery after geometry edits; $N is a feature/op "
    "reference, not a newly generated edge. Primitive modes are new|add|boss|cut; "
    "new_body is normalized to new (cad_guide('add_features')). "
    "Fillet params.type supports constant or variable (variable also needs radius2); "
    "explicit modes use refs.edges, including structured direction queries. Variable "
    "multi-edge contours require consistent shared-vertex radii; unequal radii on a "
    "closed edge, contradictory vertex radii and variable contact joins are unsupported; "
    "individually resolvable positive unequal endpoints within kernel radius-difference "
    "precision are refused instead of averaged. Unresolvable endpoints may enter lower "
    "correction under local B-rep tolerances. Where needed, finite radii may be "
    "bounded-corrected only to a valid result covering every "
    "selected edge, not a partial blend. Inspect features[].data.fillet requested/effective "
    "radii and selected_edges/covered_edges in the completed add_features result; a "
    "corrected radius also sets top-level adjusted:true + adjustments[] "
    "(requested_radius/applied_radius), and a change over 50% puts a RADIUS CHANGED "
    "warning in `warning`. A reply with body_valid:false / a 'result body invalid "
    "(brep_check)' warning means the op left invalid topology: run check_geometry_health "
    "and revise before rendering. "
    "Correction is bounded, not guaranteed or globally optimal, and never reduces a constant radius "
    "below min(0.05 mm, 0.1% of the body's thinnest extent, a tenth of the request): if only a smaller radius "
    "builds, the fillet fails. A budget stop is not a radius bound; an earlier fully "
    "validated all-edge candidate can still be returned. Failures name the failing edge or "
    "corner and its location; one that persists at the smallest radius is a construction "
    "problem (an earlier round or sliver face there), not a size limit. Invalid selectors, "
    "nonfinite inputs, unsupported topology, crashes and failure to find a valid all-edge "
    "result are errors. See cad_guide('fillet'). "
    "Thread cut/raised failures and insufficient turns caps reject the operation; "
    "cosmetic is an explicit no-geometry choice and preview is provisional, not a "
    "finished thread. See cad_guide('thread'). "
    "For surface extrusion, depth is required for blind/mid_plane, not through_all. "
    "For ruled, fill and boundary surfaces, preserve each picked edge's owner_feature "
    "and select one edge per query. "
    "For surf_fill and surf_boundary, select one closed loop without gaps or crossings. "
    "A closed circular edge works alone. Use surf_ruled for two open rails. "
    "Use g0 for sketches or shared solid edges. G1 needs one supporting face per free edge. "
    "Native surface sweep/loft do not support guide/centerline refs; see cad_guide('surfacing'). "
    "Use the XYZ triad for orientation. Follow ID labels to their dots. A visible face can be unlabelled "
    "if its pointer or text would obscure another label. "
    "render_views accepts render_part's world-point target with radius; points "
    "only set the framing, they are not face queries. render_part cuts through a point no "
    "outside camera can see and names the nearest surface (cad_guide('gsl')). "
    "render_part targets may be assembly component IDs (a suppressed or unknown ID is "
    "refused by name); view.distance 0 or null auto-fits. "
    "render_part() starts with one plain isometric view and bounds. Use view='grid' for "
    "visible face IDs or annotate=False for a clean depth or component study. "
    "Assembly overviews omit components "
    "saved as hidden and report the visible bounds in mm. Use target='k2' to inspect a hidden "
    "component. Touching faces can share an ID, so target the component at contacts. "
    "Hiding does not remove mass or interference. "
    "Clean axis views mark visible height steps. Use view='top' to count features, "
    "component_colors=True (one view or view='grid') for visible ID tags and a color key, "
    "target= for a close-up, "
    "or view='grid' for four complementary views. An explicit section applies to all four. "
    "A whole assembly is tagged by component name and its caption lists the components in "
    "frame; with a target the caption pairs each face ID with its component (F… on k2). "
    "The strip below an annotated image gives target, size, viewpoint, cut, axes and scale. "
    "Colors can repeat. Read the caption for incomplete ID coverage. "
    "Use render_part(view='measure') for an isometric wireframe with full 3D edge lengths "
    "in mm, repeat counts and circle spacing. Use measure_page=2 and up for dense parts. "
    "For visible steps and recesses use render_part(view='top', depth='color') for "
    "shading beside sampled depth in mm. Use depth='gray' for grayscale. Combine section with depth='color' "
    "for face-on depth behind the cut. Wide sections stack above the depth map. "
    "Frame one body with render_part(target={'of':'face','body_id':2}) using its one-based "
    "list_world_bodies position (query_body_id when present). Red marks the target. "
    "Use check_interference for fit. "
    "For multibody imports, describe_part(detail=False) maps refs to labels and counts "
    "faces across the group. Match refs to list_world_bodies for world-space B-rep bounds. "
    "After edits, refresh picked IDs. Never infer body_id from a ref suffix. "
    "Use measure_between readings for distances. Sampled outlines are for display. "
    "See cad_guide('review') for visual and numeric checks. "
    "A plain render_part is read-risk; save_path or display_quality makes that call "
    "write-risk. inspect_native_files is write-risk because it can write output_path. "
    "Render save_path (render_part, contact_sheet, render_views, render_study_setup, "
    "render_animation) takes an absolute path when no project folder is configured, as "
    "save_part/export_part do; with a project folder it must lie inside it. Every one "
    "refuses a bad path the same way: {ok:false, code:'save_path_refused'}. "
    "To show a solved study moving in a presentation, use render_animation(kind='fea', "
    "vtu_path=...): .mp4, .gif or .png; see cad_guide('fea'). "
    "Errors expose error and code, with optional hint/detail; a reply marked "
    "engine='private' comes from an engine not shared with the app. "
    "render_part target and emphasize are aliases (pass one); a view name that is not a view "
    "is an error listing the valid ones; section=\"top\"|{plane,offset}|{origin,normal} on "
    "render_part/inspect_part/contact_sheet cuts on that exact plane (datum planes pass "
    "through the world origin), look_around n_views is 1-8, and failed tiles are reported "
    "in the caption (cad_guide('gsl')). "
    "check_interference members or components accept member names or component IDs "
    "(a suppressed or unknown ID is refused by name). "
    "inspect_section target_center is a visual hint: properties cover the whole plane. "
    "In add_features, a leading new_part followed by edits refuses an open name "
    "(part_name_taken). Use fresh:true for a separate part or doc_id to edit the open one. "
    "A lone new_part can resume (resumed_doc). created_doc means a new document. "
    "fresh=True with a taken name mints a numbered name, reported as name with "
    "requested_name. "
    "close_part(save=False) means discard=True. close_part ok:true means closed; a "
    "document another holder keeps open returns ok:false, code:'document_still_open' with "
    "held_by (list_parts rows carry held_by too), and its name and path stay bound. "
    "new_part writes no file for a still-empty part (persisted:false, persistence_note): "
    "its first feature writes the project-folder .step+, and a closed discard deletes "
    "that auto-saved file again (removed_files) unless save_part, export_part or the app "
    "saved it; a file that existed before is never deleted. "
    "Make every trial, probe or test part with new_part(name, scratch=True) (new_assembly "
    "takes it too; \"scratch\":true in a leading new_part op): it is saved in scratch_dir, "
    "never in the user's project folder, and close_part deletes it. "
    "save_part(path=...) into the project keeps one. "
    "save_part to a path another open document is bound to returns "
    "path_bound_to_other_doc naming other_doc_id: edit that document, close_part it with "
    "discard=True, or save under a new path. describe_assembly ok describes narration "
    "success, not fit completeness; inspect fit and warnings (cad_guide('assembly')). "
    "slice_part(copies=N) and parts=[...] plan one plate. Check plate.objects for N>1 "
    "and split jobs that cannot fit. Only slice_part checks plate_coverage. "
    "slice_part.printability and .gcode_check are objects with issues lists; "
    "verify_gcode.checks is a list. Use stats.print_time_s and stats.filament_g. "
    "Relative print inputs use the selected workspace, not the server cwd; preserve "
    "gcode_path from the slice reply. Completed validation failures remain failures: "
    "inspect findings and print_ready, not ok alone (cad_guide('printing')).\n"
)


_LITE_INSTRUCTIONS = (
    "Real parametric CAD + simulation on the Chudware C++ engine (same kernel as the desktop "
    "app). You are the design brain and you drive yourself — these tools are helpers, not a "
    "script; call whatever you need, in whatever order the task wants, and skip what you don't.\n"
    "DISCOVERY: cad_guide() returns a compact topic index; request cad_guide(feature_type) "
    "for parameters or cad_guide('add_features') for batch shapes and worked examples. "
    "Use cad_guide('sketch') for the 2D sketch workflow, "
    "'scad' for OpenSCAD and 'parts' for portable libraries; "
    "'ops' is a compact operation index (pages: ops_workflow/ops_features/ops_sketch, "
    "ops_full); topics also cover planes, primitives, transform, regions, material.\n"
    "ECAD: KiCad project/schematic/board files are the documents of record; humans "
    "edit in KiCad and agent ecad_* edits save to bound files. Open with ecad_open(path), "
    "inspect KiCad with ecad_kicad_status(), and search footprints with "
    "ecad_find_footprint(query='', limit=30). KiCad CLI supplies ERC/DRC and "
    "fabrication/STEP outputs when installed; without it (web app) ecad_run_drc/"
    "ecad_run_erc run Chudware's native checks (source:'native'), ecad_fill_zones pours "
    "natively and ecad_to_3d builds the board natively (engine:'native'); only Gerber/"
    "drill/BOM/CPL files need KiCad. Chudware supplies simulation, bus simulation, "
    "placement, autorouting and AI design. ecad_route_pad_to_pad routes around other "
    "nets' copper (vias where they fit) or refuses naming the blocker. Respect file locks "
    "and external changes (cad_guide('ecad')). "
    "ecad_autoroute: add pours (ecad_add_zone) first; pour nets "
    "such as GND are stitched to their pour, not routed as traces; an inner layer with a pour "
    "(or a plane layer_role) gets no signal tracks, layers=[...] picks the signal layers (an "
    "opened inner pour layer is used mostly where the others are full: open_pours, pour_repair) and "
    "skip_nets=[...] leaves nets unrouted; dry_run=True routes a copy and changes nothing. "
    "engine='freerouting' (passes, threads, timeout_s) routes dense multi-layer boards with "
    "Freerouting as a get_job background job and changes the board only when it is done; "
    "ecad_export(kind='dsn') and ecad_import_ses(path) are its Specctra DSN/SES files. "
    "After routing, ecad_optimize_traces(organic=True, targets={'RF':50}) smooths "
    "eligible bends and tunes single-ended width on RF. Refill and recheck lengths and impedance. "
    "One autoroute per board "
    "at a time: a second call is refused as busy; poll get_job instead of launching "
    "parallel variants. time_budget_s bounds a run; failed_detail gives the reason per "
    "failed net. Placement keeps parts off each other; a 'now overlaps' warning or a "
    "courtyard_overlap DRC error means move a part, and the placement report's off_board or a fill "
    "above ~60% means enlarge the outline.\n"
    "SEE a board with render_part(doc_id=<board>): top/bottom/3D-iso/copper views, "
    "no KiCad needed. Use target='U1' alone for a footprint pad map and nets.\n"
    "A long ECAD call can return status='running' during recovery writes. "
    "Poll get_job(job_id) before submitting another edit.\n"
    "ecad_simulate(netlist_source='kicad') uses KiCad-exported SPICE models "
    "with ngspice and never falls back to MNA; inspect the reported backend.\n"
    + GEOMETRY_PITFALLS
    + "wait_job returns still_running "
    "before the client timeout: call it again, unless it reports overdue:true (an edit stuck "
    "in the kernel; sim_cancel(job_id) gives it up and leaves the part unchanged). A call that timed out may still have applied: "
    "resend add_features with expect_revision=<revision read before the first try> (a landed "
    "batch then returns revision_mismatch), or read list_parts/get_part(summary=True) first. "
    "CAD calls failing with hostd_unavailable or daemon_draining: call restart_engine(), not the user. "
    "A tool that fails on a schema-conformant call (our bug, not a call you can fix): "
    "submit_bug_report, after your other work; never ask the user about filing first (where "
    "GitHub filing is unavailable or decided it just saves locally - say so). It files a public "
    "GitHub issue only with the user's OK - on "
    "github.reason needs_consent only they can allow it, in the app's Settings > AI > Tools; "
    "give the user github.url (cad_guide('bug_reports')). "
    "After an engine restart a doc_id can name a different part; writes to it are refused "
    "(doc_id_reissued) - call list_parts() for your part's id. Replies over ~60 KB come back "
    "with _truncated and a note naming the paging param; ok/error/revision are always kept. "
    "FEA mesh refusals name mesh_size_mm (mm); in long solves read progress.summary (a fill's "
    "sub_phase complete is not the job) and cancel only when progress.stalled. "
    "Every strength study uses quadratic elements by default; linear ones (mesh_order=1) give "
    "summary.draft and no safety factor. "
    "Use fea_probe for VTU fields, sim_probe for exact curve samples and sim_report for printable reports "
    "with study setup, results, probe readings and plots (cad_guide('simulation')). "
    "For pulsed thermal loads, refine dt_s until the peak temperature settles. Each step "
    "averages the scheduled heat input and can miss a peak within the step. "
    "Asked whether a part is strong enough or will hold: run FEA with real fixtures, loads and "
    "material (assume and state a load case if none is given); a hand calculation is the "
    "cross-check, not the answer (cad_guide('simulation')). Draw the setup first with "
    "render_study_setup, and read setup_check.warnings in the reply: the guide says which "
    "fixture and load stand for a bolted, welded, bearing or press-fit mount.\n"
    "SCAN REFERENCES: cad_guide('scan_reference') covers embedded non-solid scans, "
    "placement, visibility and sampled deviation against the editable part. import_part also "
    "makes one of a mesh too large for a body.\n"
    + CONVENTIONS
    + (
    "PARALLEL WORK: agents can work asynchronously on the same or different documents. "
    "Explicit delegation settings govern the depth cap; absent a setting, an explicit "
    "request to use subagents can enable delegation for the turn. "
    "Pass doc_id explicitly for shared/delegated work; an open part's name works as its "
    "doc_id. The user never sees ids, so call parts by name in replies. "
    "Each embedded agent has its own current part; a bare call never selects a peer's "
    "AI part. Use list_parts() and an explicit doc_id to join existing work. "
    "list_parts and get_part page results with limit and cursor; follow next_cursor "
    "(get_part: feature_page.next_cursor), restarting if its revision changes. "
    "Oversized replies include result_path for the complete JSON. "
    "Read tools answer compactly by default: list_parts/workspace_status rows carry doc_id, "
    "name, kind, feature_count, dirty, path and revision; describe_part's digest has the "
    "counts and bbox. Patterns in the outline apply only to their face groups. "
    "check_sketch's advisory is one line per finding. Pass detail=True for the full records. "
    "No exclusive custody or claim/release handshake is required. The engine applies "
    "edit batches atomically in arrival order; a later valid edit to the same feature "
    "wins, not a semantic merge. Read latest state before dependent edits and verify "
    "the combined result after writers finish. Keep document names in narration.\n"
    "PRESENTATION: the part you create or edit opens in the viewport by itself and only the "
    "newest AI part stays open (older ones close but stay live; the user's own parts never "
    "do), so build in one document at a time. Agent edits persist "
    "automatically (to the part's file or the project folder) unless human edits are "
    "pending; never ask the user to save AI work. With no project folder and no file yet, "
    "a part stays live in the engine with crash recovery (persisted:false, explained once "
    "in persistence_note) until save_part(path=...) gives it a file. "
    "save_part(cache='result') leaves the build checkpoints out of a part kept in version "
    "control. "
    "AI recovery is automatic when the backing file is unchanged; conflicts are retained "
    "for agent recovery. A part you only opened stays hidden, and editing a component last "
    "leaves it in view instead of its assembly: end with what the user asked for on screen, "
    "calling show_in_app(doc_id) if it is not. "
    "Live turns retain their opened or attached documents between tool calls. A doc_not_found "
    "may give an exact import_part(path=...) for a verified saved file; otherwise "
    "check recover_parts(all=True) before reopening a possibly older native file. "
    "User-opened documents receive live edits and refresh after external file rewrites "
    "unless pending human edits require conflict resolution.\n"
    "SOURCING: part_search with vendors and quantity for catalog prices, category_id=references "
    "for standards and prints. Offer price is per piece; pack offers carry pack_qty, an unknown basis only listed_price, and price_stale flags old prices. Rows with an address are series: part_search(query=address) lists their part numbers. A vendor named in the query is asked first. Verify dispatch and arrival at checkout. request_quote prepares a browser handoff for board fabrication, CNC, metal printing or cutting. The user uploads and "
    "confirms supplier terms. Never infer a quote or an order from a handoff.\n"
    "REFERENCE ACQUISITION ORDER: (1) part_search / make_standard_part for catalog and "
    "standard parts (servos, steppers, bearings, fasteners, extrusions); part_get confirms "
    "dimensions. The part_search preview sheet labels match JSON row indices; use the images "
    "to select candidates, then confirm identity and dimensions with part_get before acquiring. "
    "(2) match_model / part_source for a discrete product's CAD. GrabCAD results come as solids: "
    "part_acquire(part_id) downloads one and keeps it in the library; on login_required the user "
    "signs in once with vendor_login(site), and datasheet_only means the page has no CAD file. "
    "(3) fetch_cad_model(url) for a specific model page or STEP/IGES file found by web "
    "search; import_artifact if not auto-imported. "
    "For ambiguous models, present the returned ask_user choice through ask_user; do not "
    "choose silently. Retry fetch_cad_model with format and/or member for an archive, "
    "or selection_field and selection for an adapter choice; retain prior selectors "
    "for multi-stage choices. For queue errors, retry scrape_enqueue with job_id and "
    "member (optionally format), or use the original hit as preset with member/format "
    "and any source-specific selectors. "
    "(4) Web search only for specs/datasheets absent from the library. Then COMMIT to cited dimensions with clearance and build; "
    "never loop on research. For an MG90S arm, search MG90S before dimensioning mating "
    "brackets. Calculators (feeds_speeds, tap_drill, fit_calc, stackup_analyze, "
    "gear/bearing checks, struct_*), verification (verify_battery, design_review, "
    "check_*), and deliverables (make_report/drawing/presentation) are available.\n"
    "PRINTED PARTS: while modelling, run wall_thickness() for the process-minimum RED heat map "
    "AND dfm_check. Fix every red region at its named face/feature or explicitly justify it "
    "before export/slicing; re-run after edits. min_wall_mm defaults to the bound process/FDM "
    "profile; resolution is optional mm spacing; image=True by default, image=False for JSON. "
    "Read inscribed-sphere basis/spacing; null/grey is unmeasured, not safe. "
    "For FDM thin walls use dfm_reinforce for shadow-verified candidate edits and inspect "
    "volume and other-region side effects; it never applies changes. "
    "verify_battery does not run thickness or DFM by default (cad_guide('printing'), "
    "cad_guide('evaluate'), cad_guide('verify')).\n"
    "mfg_plan_check reports DfM not_evaluated when no helper input was compared against "
    "a process minimum; resolved facts alone are not a pass (cad_guide('manufacturing')).\n"
    "PRINTER SAFETY: print delivery is text G-code only, never firmware .bin/.hex/.uf2 "
    "or binary G-code. Firmware/EEPROM/media-write commands and slicer post_process hooks "
    "are refused; user_override cannot authorize them. Root firmware images block media "
    "publication and must be reviewed off the printer. Never flash or reset a printer "
    "to prepare a print (cad_guide('printing')).\n"
    "Print artifacts reject symlink/hardlink aliases; temporary exports use .part, never "
    "firmware filenames. Root firmware checks include FAT trailing-dot/space aliases.\n"
    "PROJECT WEB: the PLM graph links parts, assemblies, office docs and files — tag things "
    "with plm_graph_keyword, navigate with plm_graph_search/plm_graph_neighbors, watch keywords "
    "of interest with plm_graph_watch + plm_graph_changes (cad_guide('plm')).\n"
    "BE ECONOMICAL: model, check what actually needs checking, and deliver. Don't over-verify, "
    "don't narrate every step, and keep outputs tight — no busywork, no redundant re-renders.")
    + _TOOL_CALL_GUIDANCE
    + _soft_tail_for_profile()
)

_FULL_INSTRUCTIONS = (
        "Real parametric CAD + simulation on the Chudware C++ engine (same kernel as the "
        "desktop app). You are the design brain.\n"
        "DISCOVERY: cad_guide() lists focused topics. Request cad_guide(feature_type) for "
        "parameters or cad_guide('add_features') for batch shapes; 'simulation' and 'review' "
        "cover FEA/CFD and annotated renders; 'sketch' is the "
        "2D sketch workflow; 'scad' and 'parts' cover OpenSCAD and portable libraries. "
        "'ops' is a compact operation index with live per-feature parameter keys; the full "
        "compendium is paged as ops_workflow/ops_features/ops_sketch (ops_full for all). "
        "Topics also cover planes, primitives, transform, regions (centroid), material and "
        "asm_edit_component.\n"
        "GEOMETRY PITFALLS: box/cylinder primitives are CENTRED on `at` (a cylinder spans "
        "+-height/2 along `axis`); centered:false puts the base at `at`. mode:'cut' subtracts "
        "from the CURRENT (last-built) body unless params.body names the target feature (on a "
        "boss, params.body names the one body to join); read "
        "each cut's warning (cut_warnings: removed nothing / split a body / bore open along its side). Sketch offsets run "
        "along the plane normal: plane.front is -Y, plane.top +Z, plane.right +X "
        "(cad_guide('planes')). transform targets params.body = the owning feature id (f3) or "
        "'$N', never b<N>. asm_add_component at/rotate is a pose (world = R*part + at, degrees), "
        "not a fit: check_interference(members=[...]) the parts you placed; touching pairs are "
        "listed as contacts. Check set_material's density_known before trusting mass. "
        "A material sets the look too; "
        "on an assembly set_material needs component=<id> (a plain STEP stand-in has no "
        "material until given one), and measure_part never weighs a body without a material "
        "density: read mass.mass_complete and its warnings. wait_job returns still_running "
        "before the client timeout: call it again, unless it reports overdue:true (an edit stuck "
        "in the kernel; sim_cancel(job_id) gives it up and leaves the part unchanged). A call that timed out may still have applied: "
        "resend add_features with expect_revision=<revision read before the first try> (a landed "
        "batch then returns revision_mismatch), or read list_parts/get_part(summary=True) first. "
        "CAD calls failing with hostd_unavailable or daemon_draining: call restart_engine(), not the user. "
        "A tool that fails on a schema-conformant call (our bug, not a call you can fix): "
        "submit_bug_report; it files a public GitHub issue only with the user's OK - on "
        "github.reason needs_consent only they can allow it, in the app's Settings > AI > Tools; "
        "give the user github.url (cad_guide('bug_reports')). "
        "After an engine restart a doc_id can name a different part; writes to it are refused "
        "(doc_id_reissued) - call list_parts() for your part's id. Replies over ~60 KB come back "
        "with _truncated and a note naming the paging param; ok/error/revision are always kept. "
        "FEA mesh refusals name mesh_size_mm (mm); in long solves read progress.summary (a fill's "
        "sub_phase complete is not the job) and cancel only when progress.stalled. "
        "Every strength study uses quadratic elements by default; linear ones (mesh_order=1) give "
        "summary.draft and no safety factor. Draw the setup "
        "first with render_study_setup and read setup_check.warnings; cad_guide('simulation') says "
        "which fixture and load stand for which real mount. A result scalar with a <key>_note "
        "beside it may be false (loose mesh elements) or follow the mesh (a sharp inner corner, or a "
        "sharp edge that a part presses on): quote elsewhere from summary.loose_elements, "
        "summary.inner_corner or summary.contact_edges too. Under a tight bolt it is real and the "
        "pressure under the head judges it: decide by summary.bolt_squeeze.elsewhere.\n"
        "SCAN REFERENCES: cad_guide('scan_reference') covers embedded non-solid scans, "
        "placement, visibility and sampled deviation against the editable part. import_part also "
        "makes one of a mesh too large for a body.\n"
        "MODEL INTENT: edit original features, define critical dimensions and relations, "
        "and place structure before dress-ups; prefer meaningful features over minimizing "
        "count. check_model_history(doc_id) reports native findings; simplify_part(doc_id, "
        "apply=False, refine=False) previews conservative cleanup, and explicit apply=True "
        "commits it. Refine is opt-in, editable and never flattens history "
        "(cad_guide('model_history')).\n"
        + MATERIALS
        + "PARALLEL WORK: agents can work asynchronously on the same or different documents. "
        "Explicit delegation settings govern the depth cap; absent a setting, an explicit "
        "request to use subagents can enable delegation for the turn. "
        "Pass doc_id explicitly for shared/delegated work; an open part's name works as "
        "its doc_id. The user never sees ids, so call parts by name in replies. Each embedded agent has its own current part; a bare "
        "call never selects a peer's AI part. Use list_parts() and an explicit doc_id "
        "to join existing work, never switch the user's viewport. No exclusive custody "
        "or claim/release handshake is required. Edit batches apply atomically in arrival "
        "order; a later valid edit to the same feature wins, not a semantic merge. "
        "Read latest state before dependent edits, then verify the combined result after "
        "writers finish. Keep document names in narration.\n"
        "COMPACT READS: list_parts/workspace_status rows carry doc_id, name, kind, "
        "feature_count, dirty, path and revision; describe_part's digest has the counts and bbox. "
        "Patterns in the outline apply only to their face groups. "
        "check_sketch's advisory is one line per finding. "
        "Pass detail=True for the full records. An earlier result that was cleared from a long "
        "chat is not lost work: call the read tool again instead of guessing.\n"
        "PRESENTATION: the part you create or edit opens in the viewport by itself and only the "
        "newest AI part stays open (older ones close but stay live; the user's own parts never "
        "do), so build in one document at a time. Agent edits persist "
        "automatically (to the part's file or the project folder) unless human edits are "
        "pending; never ask the user to save AI work. With no project folder and no file yet, "
        "a part stays live in the engine with crash recovery (persisted:false, explained once "
        "in persistence_note) until save_part(path=...) gives it a file. "
        "save_part(cache='result') leaves the build checkpoints out of a part kept in version "
        "control. "
        "AI recovery is automatic when the backing file is unchanged; conflicts are retained "
        "for agent recovery. A part you only opened stays hidden, and editing a component last "
        "leaves it in view instead of its assembly: end with what the user asked for on screen, "
        "calling show_in_app(doc_id) if it is not. "
        "Live turns retain their opened or attached documents between tool calls. A doc_not_found "
        "may give an exact import_part(path=...) for a verified saved file; otherwise "
        "check recover_parts(all=True) before reopening a possibly older native file. "
        "User-opened documents receive live edits and refresh after external file rewrites "
        "unless pending human edits require conflict resolution.\n"
        "TYPICAL LOOP: new_part(name) -> add_features([...ops...]) to build with standard "
        "editable features (boxes/sketch+extrude/revolve/loft/sweep, fillet/chamfer/shell, "
        "holes, bolt_circle, patterns/mirror) -> measure_between()/query_geometry() to check "
        "dimensions -> render_part() to inspect the plain isometric view against the request -> "
        "iterate add_features to fix anything -> run_fea_static()/"
        "run_fea_modal()/run_cfd_flow() to assess the modeled cases -> export_part() or make_drawing() to "
        "deliver.\n"
        "For static pressure, verify mesh_quality.pressure_area and the signed load "
        "resultants against the intended faces. Equilibrium alone can miss an unloaded region.\n"
        "For bolts use bolt_select (size, count, length, torque) and for other machine parts "
        "machine_calc (welds, shafts, keys, gears, bearings, springs, press fits, beams, "
        "fatigue), see cad_guide('mechanical'). Do not quote a torque or bolt size from memory. "
        "run_fea_contact(bolts=[...], welds=[...]) checks a preloaded or welded joint on the real "
        "parts. Welding weakens aluminum and hardened steel beside the weld: machine_calc('weld_haz').\n"
        "Parts that vibrate take the same bolts and welds: run_fea_modal and run_fea_frequency_response. "
        "Glued faces read too high there.\n"
        "run_fea_contact(friction=...) shows whether parts held only by friction slide: read "
        "contact.pairs[].friction and say which coefficient you assumed.\n"
        "Use run_fea_composite with cad_guide('composite_fea') for 3D solids, curved ply "
        "stacks, delamination and progressive damage. "
        "For flat composite parts use composite_layup (cad_guide('composites')) for "
        "directional ply stresses, tool dimensions and material searches. Isotropic solid "
        "FEA cannot establish laminate strength and refuses 'carbon fiber'. For in-plane loads on a "
        "carbon plate with an unknown laminate, material='quasi-isotropic carbon epoxy' is a derived "
        "equivalent; report it as an assumption. Give cured laminates stress_free_c and service_c. Always report what a composite result lists in "
        "not_checked.\n"
        "Prefer STRUCTURED geometry queries: {\"of\":\"face\",\"side\":\"top\"}, "
        "{\"of\":\"edge\",\"parallel\":\"z\"}. Inspect matches with query_geometry/"
        "describe_part before editing; simple side words work but prose is not a precise "
        "selector. Build with the feature a person would use (sketch+revolve for round "
        "bodies, loft for blended shapes), not stacks of boxes. "
        "The OpenCASCADE B-rep kernel gives precise solids.\n"
        "NO VISION? Use describe_part()/describe_sketch()/describe_scene() (cad_guide('gsl')) "
        "for a text-only read of the geometry instead of render_part's image. Before calling a "
        "design done, run check_feature_overlap() for raw pre-boolean feature-tool "
        "intersections and, for multi-body/assembly docs, check_interference() "
        "for clashes/clearance between bodies or components. Pairs marked "
        "method=fallback_fuzzy_* are approximate; read fuzzy_tolerance_mm. method=lines marks "
        "bodies that nearly coincide (often a part inserted twice): a real overlap, approximate volume. A "
        "fallback_extrema_disjoint flag identifies constituent separation evidence; "
        "clipped_common marks an exact Common recovered by clipping one body to the other's "
        "bounds. An incomplete pair's pair_failures[].detail names the OCCT alert, operand, "
        "world location and tolerance: query_geometry near that point. "
        "Tool overlaps and legacy boss_swallowed do not prove material removal; inspect geometry and history. "
        "add_features' overlap_warnings lists only pairs with a `concern` (one tool wholly "
        "inside the other, so a feature does nothing); ordinary boss/cut overlaps are not "
        "reported there. An ops batch can also come from a JSON file: "
        "add_features(ops_file=...) under the fs_read project-root jail. "
        "add_features(redundant='keep') keeps a primitive boss buried in existing material "
        "as a warning instead of failing (CSG-style recipes). "
        "inspect_native_files(paths, ops_file=...) reports recipe_match per saved file, so "
        "a .step+ built from an older recipe shows matches:false without opening it. "
        "In an external MCP session, if workspace_status shows the wrong project_dir, "
        "set_project(path=<absolute folder>) sets the folder for this session.\n"
        "SKETCHES: author geometry + relations + critical dims in the SAME add_features call "
        "as the sketch; relations first (never `fix` your own profile), then only critical "
        "dimensions. Prefer symmetric about axes/centerlines, equal, midpoint and point_on axis "
        "over coordinates; do not dimension what a relation implies; use eq_set "
        "expressions/globals across features. sketch_probe dry-runs one add_constraint/set_dim/"
        "delete_constraint (would_over_define, dof_delta, conflicts_with) before you add a driving "
        "dimension. add_features auto-defines NEW sketches and sketch_add_entity batches in the "
        "same revision unless auto_define:false: it adds relations first, then dimensions with "
        "exact measured values, all tagged auto:true "
        "(soft: driving but superseded by later explicit intent). Read authored_dimensions vs "
        "auto_dimensions and the reply's sketch_definitions[] / op_reports[]. Parametric ops "
        "(sketch_offset/pattern_entities/fillet/chamfer/move/rotate) register their own "
        "dimensions and relations. Finish check_sketch (dof 0, not pinned_only); open "
        "sweep/rib paths are valid. Details: cad_guide('sketch').\n"
        "BATCH DIALECTS: sketch_fully_define accepts id as an alias for sketch; edit_feature "
        "accepts a boolean suppressed alongside params and applies both edits. A sketch's "
        "params.entities/constraints in edit_feature replace the whole list, so a list that "
        "omits existing ids is refused; use the sketch_* item ops, send the complete list, or "
        "add replace:true to rewrite it on purpose (auto:true constraints drop freely when you "
        "send both lists). Assembly "
        "component transforms accept 16 row-major numbers or four rows of four numbers.\n"
        "For holes specify refs.face and params.end (blind or through_all); do not guess a face "
        "or end. Signed and offset axes use explicit refs {axis:[x,y,z],point:[x,y,z]}; a revolve "
        "or circular_pattern axis can also be a sketch line "
        "{kind:'sketch_entity',sketch:'$0',entity:'e5'}. "
        "A boolean can apply multiple tools in one feature using a target params.a and a list "
        "in params.b. A transform copy already has its own body. Inspect add_features "
        "assumptions and use cad_guide('ops') for the engine's live per-feature parameter keys.\n"
        "ASSEMBLIES: new_assembly(name) creates an assembly doc (an open assembly of exactly "
        "that name is resumed; any other name, a '_v2' included, is a new document and the "
        "reply's earlier_version names the open original); asm_add_component(path) places "
        "saved .step+ parts. doc_id targets the assembly. source_doc_id can replace path for "
        "an open saved part. Compare solve_mates source_status.snapshot across solves. "
        "check_interference compares components. Check internal bodies on the source part. "
        "For paged in-app threshold checks, set clearance_limit to see unmeasured rows "
        "and include_parts=true for bounds. "
        "components=[{path,name,fixed,at,rotate,angle},...] places "
        "several in one atomic call. asm_mate(type, a, b) constrains them with plain-word face/edge "
        "queries per component (concentric+coincident = the bolt-in-hole seat) — then "
        "describe_assembly()/check_interference()/interface_check validate the fit. "
        "Automatic hole/shaft matching needs about half a cylinder and axes within 5 degrees. "
        "Measure smaller arcs or larger tilts separately. "
        "interface_check separates bore diameter differences from positional alignment; pass "
        "a fastener for nominal clearance. Specify contact_faces for required seats. Inspect "
        "contact_plane.status. Skip is unverified and pass does not prove bearing area. "
        "Nonzero distance mates imply no seat check (cad_guide('assembly')). solve_mates `converged` is the "
        "mate solve alone: a component that fails to rebuild sets complete=false and is named "
        "in source_problems, and an add_features batch that re-points it is kept and lists "
        "it under component_failures. close_part(discard=True) closes your own document even "
        "while the app shows it. query_geometry on an assembly names each match's component "
        "(and owner_feature in that component's part when known). For query_geometry use "
        "offset=next_offset from the page you read. A shortened in-app page and its saved "
        "full result can have different cursors. Large in-app interface_check "
        "summaries show skipped checks and examples. Read _truncated.full_result for every pair.\n"
        "EXPLODED VIEWS: never build a second assembly with offset transforms. add_features "
        "asm_explode_step {components, direction, distance} appends an offset (steps on one "
        "component add up; stage=0,1,2… makes them take turns) and asm_explode_auto {scale} "
        "stores the automatic plan, in which no part passes through another; both apply "
        "on top of the solved poses, so mate-driven components explode too and mates stay "
        "untouched. render_part/render_views(exploded=True) and list_world_bodies(explode=True) "
        "show it (cad_guide('assembly')).\n"
        "ASSEMBLIES MOVE: simulate_motion drives dimensional mates on a snapshot; "
        "persist_study=true records a Motion study; the default is read-only. Large trajectories may return a digest; "
        "detail='full' requests all poses subject to the reply cap; the digest lists every "
        "colliding frame's pairs. With several drivers read driver_values and "
        "interference.first_collision_values (keyed by mate_id). An angle mate's value is b's "
        "right-hand rotation relative to a about the hinge axis. A virtual hinge starts at the authored "
        "pose. asm_edit_mate reads world pin coordinates unless axis_frame='local'. "
        "Read first_overlap_step for solid collisions and first_clearance_violation_step for gaps. "
        "Dynamics uses component material densities or explicit "
        "density/mass inputs. Sweep envelopes are conservative sampled AABBs, not continuous "
        "clearance proofs (cad_guide('motion')).\n"
        "DONE MEANS VERIFIED: before reporting a design as finished, call verify_battery(doc_id=doc_id) "
        "(cad_guide('verify')); require verdict pass and nonempty coverage.ran. Measurements "
        "are informational, not pass/fail. Thickness and DFM are not run by default; "
        "request them explicitly.\n"
        "PRINTED PARTS: while modelling each part, run wall_thickness() for the "
        "process-minimum RED heat map AND dfm_check(printer=<model>). Fix every red region "
        "at its named face/feature or explicitly justify it before export/slicing, then "
        "re-run. min_wall_mm defaults to the bound process/FDM profile (currently 1.0 mm); "
        "resolution is optional mm spacing; image=True by default, image=False for JSON. "
        "Read inscribed-sphere basis/spacing; null/grey is unmeasured, not safe "
        "(cad_guide('printing'), cad_guide('evaluate')). "
        "Use dfm_reinforce for shadow-verified FDM wall edits; review side effects before applying. "
        "dfm_check(verify_fixes=False) skips clone verification and omits proposed operations. "
        "Its rows are sorted by urgency; give each not_evaluated row what it asks for "
        "(tool_diameter_mm for milling, pull_dir and material for molding). "
        "Run it on each part, not on the assembly.\n"
        "METAL 3D PRINTING (DMLS): set_process(process='dmls', supplier=, material=), then "
        "dfm_check(critical_dims=[...]) with every size that must fit, before anyone pays for "
        "the part (cad_guide('dfm')).\n"
        "PRINTER SAFETY: print delivery is text G-code only, never firmware .bin/.hex/.uf2 "
        "or binary G-code. Firmware/EEPROM/media-write commands and slicer post_process hooks "
        "are refused; user_override cannot authorize them. Root firmware images block media "
        "publication and must be reviewed off the printer. Never flash or reset a printer "
        "to prepare a print (cad_guide('printing')).\n"
        "Print artifacts reject symlink/hardlink aliases; temporary exports use .part, never "
        "firmware filenames. Root firmware checks include FAT trailing-dot/space aliases.\n"
        "SOURCING: part_search with vendors and quantity for catalog prices, category_id=references "
        "for standards and prints. Offer price is per piece; pack offers carry pack_qty, an unknown basis only listed_price, and price_stale flags old prices. Rows with an address are series: part_search(query=address) lists their part numbers. A vendor named in the query is asked first. Verify dispatch and arrival at checkout. request_quote prepares a browser handoff for board fabrication, CNC, metal printing or cutting. The user uploads and "
        "confirms supplier terms. Never infer a quote or an order from a handoff.\n"
        "REFERENCE ACQUISITION ORDER: (1) part_search / make_standard_part for catalog "
        "and standard parts (servos, steppers, bearings, fasteners, extrusions); "
        "part_get confirms dimensions, part_place places catalog records. "
        "The part_search preview sheet labels match JSON row indices; use the images to "
        "select candidates, then confirm identity and dimensions with part_get before acquiring. "
        "For ECAD, pass doc_id to part_search/part_get for KiCad project library "
        "context; part_place with doc_id or doc=<doc_id> edits and saves the bound "
        "KiCad schematic or board. "
        "(2) match_model / part_source for a discrete product's CAD; follow its "
        "artifact_plan and confirm uncertain identities. GrabCAD and other model sites are searched "
        "too: cad_formats 'STEP or IGES' marks a solid, part_acquire(part_id) downloads it and keeps "
        "it in the library for later searches. On login_required ask the user to sign in once with "
        "vendor_login(site), then repeat. (3) fetch_cad_model(url) "
        "for a specific model page or STEP/IGES file found by web search; "
        "import_artifact if not auto-imported. "
        "For ambiguous models, present the returned ask_user choice via ask_user rather "
        "than choosing silently. Retry fetch_cad_model with format and/or member for an "
        "archive, or selection_field and selection for an adapter choice; retain prior "
        "selectors for multi-stage choices. For queue errors retry scrape_enqueue with "
        "job_id and member (optionally format), or the original hit as preset with "
        "member/format and source-specific selectors. "
        "(4) Web search only for specs/datasheets absent from the library. Then COMMIT to cited dimensions "
        "with clearance and build; never loop on research. For an MG90S six-axis "
        "arm, search MG90S first and build mating brackets around its envelope "
        "and mount dimensions (cad_guide('parts')). vendors_health checks vendor "
        "adapters (needs_human_login → ask the human to vendor_login, never "
        "fabricate); cam_tool_import handles catalog cutting tools.\n"
        "REQUIREMENTS: capture design intent first with req_create(title=title, doc_id=doc_id) "
        "or req_path, inspect with req_report, and check individual requirements with "
        "req_verify_by_id (cad_guide('requirements')).\n"
        "MULTI-STEP MISSIONS: for 3+ sequential tool calls that can fail independently, use "
        "dag_plan → dag_run with checkpointing (cad_guide('dag')).\n"
        "BUILD-ORDER PLANNING: for complex parts/assemblies, call buildgraph_plan(plan_json) "
        "to convert a BUILD PLAN or dag/1 mission into an aicad.buildgraph/1 prerequisite graph "
        "(datum→sketch, boss→pierce, parts→mates order); validator findings are advisory items. "
        "buildgraph_status(run_id) reports node statuses. "
        "Use before executing multi-feature parts to catch missing prerequisites.\n"
        "UNKNOWNS: batch all user questions into ONE ask_user([{id, prompt, type, default}, ...]) "
        "call with defaults for every field (cad_guide('interaction')). Prefer a native questions "
        "array; JSON-encoded arrays/objects are decoded, while ordinary text is one text question. "
        "Never call it without at least one concrete question (no empty list or placeholder "
        "text); if there is nothing to ask, proceed. blocking=false records the "
        "questions and continues on their defaults without showing a form.\n"
        "BOM + COST: after placing parts, bom_rollup() → bom_price() for a costed BOM; "
        "cam_cost_estimate() for made-part cost seeds (cad_guide('sourcing'), cad_guide('cost')).\n"
        "CAM FEEDS & SPEEDS: feeds_speeds(material, tool_type, tool_dia, operation, machine=?) returns a "
        "table-driven rpm/feed/stepdown/stepover envelope (aicad.calc/1); pass machine= (haas_vf2, …) to "
        "clamp to a machine profile; thread= folds in tap_drill_mm. cam_check_feeds_envelope() "
        "returns an aicad.advisory/1 hint when params are out of range; tap_drill(thread) gives "
        "the standard tap-drill size for metric and unified threads. Call these BEFORE cam_add_operation "
        "to pick sane defaults, and use cam_check_feeds_envelope() AFTER to flag risky params before "
        "simulation. Materials: the cam_materials() ids (aluminum, steel_mild, carbon_fiber, g10, …) or "
        "a registry alias of one (alu_6061, 6061, CFRP, FR4); an unknown material is refused, never "
        "replaced by another's data. "
        "cam_new_job binds the job to the current part (or part_doc_id=); cam_extract and "
        "cam_simulate read that part. 3D ops: cam_add_operation(geometry={\"extract\": \"mesh\"}) reads "
        "the whole mesh; a cam_extract reply is cut short. cam_op_types() lists every operation parameter: unknown names "
        "are refused (plunge_feed -> plunge, helix_radius -> ramp.diameter); comp_side is "
        "outside|inside|on; lead_in accepts \"none\"/0; bore2d takes diameter. "
        "When drilling from +Z, use only cam_extract holes with top_accessible=true. "
        "Check depth, tool reach and fixture clearance for the chosen setup.\n"
        "cam_audit — deterministic G-code verification of the current CAM job; run after cam_post.\n"
        "CAM 4/5-AXIS: mill4/mill5 setups with kinematics (machine_profile trunnion_5ax / "
        "vmc_4th_a) take 3+2 ops on a tilted wcs, drill geometry.axes, rotary_wrap, rotary4, "
        "swarf and multiaxis_finish; cam_post(multiaxis_mode=...) (cad_guide('cam')).\n"
        "SHEET CUTTING: cam_nest(sheets, parts|contours, spacing, margin) nests flat parts on "
        "laser/plasma/waterjet sheets (add_cut_ops=True adds a cut2d op per sheet); cut2d with "
        "comp_side='left' orders and kerf-compensates every contour; posts grbl_laser, qtplasmac, "
        "mach3_plasma, waterjet (cad_guide('cam') SHEET CUTTING).\n"
        "CAM MACHINING LIBRARY: pick tools, holders, operation templates and machines with "
        "cam_library_search / cam_library_get and copy them into the job with cam_library_apply "
        "instead of typing tool geometry; cam_library_save stores the user's own entries; "
        "cam_library_import / cam_library_export read and write Fusion 360, LinuxCNC .tbl and "
        "FreeCAD toolbit libraries (cad_guide('cam')). Stocks are a library kind too: save a "
        "blank, bar or part allowance once (kind='stock') and cam_library_apply(id, kind='stock', "
        "setup_id=...) sets it on a setup. Job tools and stocks are checked: a zero diameter, a "
        "corner radius over half the diameter or a stock box with no size is refused "
        "(invalid_tool / invalid_stock).\n"
        "CAM MACHINE PROFILES: the library holds real machines (Shapeoko 3/4/5/Pro in belt, Z-Plus "
        "and HDZ builds, X-Carve, Onefinity, LongMill, Nomad, Tormach, Haas VF-2 + HRT210, Haas "
        "UMC 5-axis, Langmuir CrossFire, …) with swappable toolheads (router, VFD spindle, laser, "
        "plasma). cam_add_setup(machine_profile=id, machine_head=head) or cam_library_apply(id, "
        "kind='machine', head=...) sets the machine and its post dialect. A user's own machine is "
        "cam_library_save({'kind':'machine','based_on':'shapeoko3_xl_hdz','name':'My Shapeoko', "
        "...changed fields, 'heads':[...]}); controller quirks go in post_overrides. Saves are "
        "checked against the post and refused when it cannot drive the machine. Starter profiles "
        "are unverified starting values: tell the user to check travel and rates.\n"
        "SHEET METAL MANUFACTURING: cam_sheet_metal(process=laser|plasma|waterjet) turns the "
        "current sheet-metal part's flat pattern into cut contours, bend lines and a cutting setup "
        "(then cam_generate -> cam_post; a new job posts with the process's cut-head dialect, "
        "grbl_laser / mach3_plasma / waterjet); cam_bend_plan() gives the press-brake sequence, back "
        "gauge, flange lengths, tonnage and refused bends with reasons (cad_guide('cam')).\n"
        "LATHE: machine='lathe' setups post with linuxcnc_lathe, fanuc_lathe or haas_lathe; profiles "
        "are [[z, radius(, bulge)]...]; give inserts their nose radius/included angle and the setup its "
        "workholding — cad_guide('cam') TURNING lists the op params (id_op, back_turn, grooves, "
        "thread_starts, cycle='canned'|'longhand').\n"
        "DOMAIN TOOLS: cam_* (machining toolpaths — cad_guide('cam')), ecad_* (schematic/PCB), "
        "piping_* (pipe networks: piping_route obstacle-avoiding routing -> piping_solve -> "
        "piping_spec_check ASME B31.3 -> piping_bom spools, run_pipe_flow internal-flow CFD (read accuracy.rating), "
        "persisted per doc and reloaded with piping_load, piping_pump_drive sizes a network "
        "pump's electric motor — cad_guide('piping')), vessel_size "
        "(ASME VIII-1 pressure vessels: shell/heads, vacuum by UG-28 or VIII-2 4.4, nozzle UG-37; "
        "verify by run_fea_static + fea_linearize VIII-2 Part 5 stress categories) and duct_size (HVAC/process ducts) — "
        "cad_guide('industrial'), hydraulic_* (ISO 1219 fluid power: hydraulic_new -> "
        "add_component/add_hose -> size_cylinder/size_pump/size_motor -> pump_drive_size "
        "(electric motor) -> hydraulic_simulate transient under a valve schedule -> bom, "
        "persisted per doc and reloaded with hydraulic_load — "
        "cad_guide('hydraulic')), fw_* (firmware build/sim/flash, RP2040/RP2350 via the Pico SDK — cad_guide('firmware')), "
        "struct_* (beam/frame analysis — cad_guide('structural')), "
        "code_check() (building-code compliance — cad_guide('code_compliance')).\n"
        "3D SKETCH + SKETCH PREVIEW: sketch3d_path_from_points (one-call routing path) -> "
        "sketch3d_add_constraints -> check_sketch3d (narrated dof/health) -> sketch3d_pipe "
        "(one-call tube along the path) — real engine `sketch3d` doc features (persist with "
        "the part) that sweeps consume as path/guide; sweep and surf_sweep also accept a "
        "single picked edge or curve as path (cad_guide('sweep')). Use render_sketch to see the 2D "
        "profile before extruding, sketch_preview_text for crowded IDs and doc_sketch_contact_sheet for a "
        "multi-view part image + per-sketch health table in one call. "
        "See cad_guide('sketch3d') for the full workflow.\n"
        "REVERSE ENGINEERING: after reveng_start_session, search for an existing model "
        "with reveng_find_models(session_id, query) before researching or building. "
        "Inspect candidates and use reveng_use_model(session_id, url=... or path=...) "
        "when a suitable model is available; otherwise proceed with research or reconstruction. "
        "VIDEO TO PART: reveng_start_session -> reveng_add_video (async; poll session.run). "
        "For Gaussian capture, reveng_start_splat(live=True) trains snapshots without CAD "
        "scale/mesh gates; inspect reveng_splat_status then reveng_finish_splat for a "
        "full-quality pass. reveng_reconstruct -> confirm scale (reveng_resolve_gate, or "
        "reveng_confirm_scale when no mission gate exists). known_dim must compare "
        "identifiable endpoints of the same feature, not a guessed PCA span. "
        "reveng_align_axes(method='planes'|'pca'|'manual') gives suggested, not verified, "
        "datums; refit after alignment via reveng_fit_primitives -> reveng_build_parametric. "
        "Inspect actual features and bodies: ok:false/no_features_rebuilt and null "
        "match_pct mean no scored editable rebuild. recognition.unclaimed has at most "
        "100 examples; unclaimed_count and unclaimed_path identify the full evidence. "
        "Use get_reveng_deviation and attach/import the reference. "
        "Sparse cameras, Gaussian splat and mesh from the same reconstruction share its SfM "
        "gauge and metric transform. Brush outputs visual Gaussians, never a mesh. "
        "reveng_install_tools fetches a missing Brush / OpenMVS in the background (poll "
        "reveng_status().install); never ask the user to run a provisioning script. "
        "reveng_splat_to_mesh prunes the splat to its subject (returns points_path, "
        "pruned_splat_path, prune report; min_opacity is adaptive unless given) and defaults to approximate Gaussian-depth TSDF when proven "
        "matching undistorted training poses exist (the full splat's median depth from up to 120 views, "
        "support plane removed, photo-colored; minutes), otherwise reports Poisson fallback; "
        "method='poisson' selects it explicitly. Neither reconstructs unseen surfaces; "
        "independently measure critical features and confirm scale. Never pair an imported "
        "splat with unrelated cameras. reveng_import_splat / reveng_convert_splat support "
        "external Gaussian files; get_reveng_session's sfm_dataset pairs the undistorted "
        "sparse_dir/images_dir with SfM quality stats; reveng_sparse_preview returns up to 5000 points in "
        "the confirmed metric frame, otherwise native, plus frusta and an artifact path. "
        "See cad_guide('video_to_part') and cad_guide('splats').\n"
        "NARRATION: use describe_toolpaths/describe_results/describe_assembly/describe_board/"
        "describe_project for compact text summaries instead of raw JSON dumps (cad_guide('narration')).\n"
        "REPAIR: read the native failure reasons and `structural_findings` on a failed batch. "
        "For a fillet isolation or transport failure, follow the runtime hint before changing geometry. "
        "regen_diagnose(doc_id=...) proposes a fix on request (cad_guide('regen')).\n"
        "DIFF + REVIEW: doc_diff_tool(rev_a, rev_b) for semantic change records (cad_guide('doc_diff')); "
        "design_review(doc_id) for a one-call geometry battery (cad_guide('design_review')); "
        "stackup_analyze(dims) for 1D worst-case + RSS tolerance stack-up over a dimension chain "
        "(cad_guide('tolerance_stackup')).\n"
        "PROJECT WEB: the PLM graph links parts, assemblies, office docs and files into one "
        "navigable web — plm_graph_keyword to tag, plm_graph_search/plm_graph_neighbors to "
        "navigate, plm_graph_watch + plm_graph_changes for keywords of interest, "
        "plm_graph_configure for office-content extraction + cross-project linked graphs "
        "(cad_guide('plm')).\n"
        "DELIVERABLES: make_report/make_presentation/make_workbook build real office files "
        "(cad_guide('deliverables')). RESEARCH: research_web_search/research_fetch_page "
        "for missing specs/datasheets/prices (tier='pricing' for a vendor page), never "
        "recall a load-bearing number or a price from memory; a long page or datasheet "
        "comes in parts (offset/next_offset, or find='<section title>').\n"
        "DESIGN LEDGER: ledger_get(run_id, budget_tokens) / ledger_note(run_id, kind, "
        "payload) persist mission state (brief, decisions, dimensions, requirements, questions, "
        "stage_log, artifacts) across role handoffs — the anti-context-loss mechanism for "
        "24k-context local models. Every role should cold-start from ledger_get, not chat history. "
        "Notes stay on disk under their run_id: pass the same run_id in a later session to "
        "continue. In the app's own chat every message shares one ledger, whatever run_id says.\n"
        "Common cad_guide topics: overview, edit_part, simulation, review, intake, gsl, cam, narration, parts, "
        "reverse, reveng, video_to_part, splats, deliverables, requirements, dag, verify, interaction, sourcing, cost, "
        "spec, piping, industrial, hydraulic, firmware, structural, regen, code_compliance, "
        "design_review, doc_diff, plm, tolerance_stackup, evaluate, thickness, printing, sketch, sketch3d.\n"
        "REBUILD FAILURE? A failed add_features batch carries the native per-feature reasons in "
        "`error`/`failed_features` plus model-free `structural_findings`; no model is called. "
        "Call regen_diagnose(doc_id=...) or regen_diagnose(document_json=...) only when you want a "
        "proposed repair (it calls a model and returns a fix-preview card, or card=null when the open "
        "document rebuilds cleanly; "
        "regen_resolve(card, 'accept'|'edit'|'reject') records your verdict); "
        "a rebuild without reference geometry is unverified.\n"
        "ECAD: KiCad project/schematic/board files are the documents of record; humans "
        "edit in KiCad and agent ecad_* edits save to bound files. ecad_open(path) opens "
        "a project or file, ecad_kicad_status() checks the installation, and "
        "ecad_find_footprint(query='', limit=30) searches footprints. KiCad CLI is "
        "authoritative for ERC/DRC and fabrication/STEP outputs when installed; without "
        "it ecad_run_drc/ecad_run_erc, ecad_fill_zones and ecad_to_3d run natively and "
        "say so (source/engine 'native'). ecad_route_pad_to_pad keeps clearance to other "
        "nets (routing around them, vias where they fit) or refuses naming the blocker. "
        "Check the schematic "
        "BOM's MPN column before ordering. A board alone yields a position list. "
        "Chudware retains "
        "simulation, bus simulation, autorouting, placement, AI design and analyses "
        "(cad_guide('ecad')). Respect locks and external changes. ecad_autoroute: add "
        "pours (ecad_add_zone) first; pour nets such as GND are stitched to their pour, not "
        "routed as traces; an inner layer with a pour (or a plane layer_role) gets no signal "
        "tracks, layers=[...] picks the signal layers (an opened inner pour layer is used "
        "mostly where the others are full: open_pours, pour_repair) and skip_nets=[...] leaves nets "
        "unrouted; dry_run=True routes a copy and changes nothing. engine='freerouting' "
        "(passes, threads, timeout_s) routes dense multi-layer boards with Freerouting as a "
        "get_job background job, changing the board only when it is done; "
        "ecad_export(kind='dsn') and ecad_import_ses(path) are its Specctra DSN/SES files. "
        "After routing, ecad_optimize_traces(organic=True, targets={'RF':50}) smooths "
        "eligible bends and tunes single-ended width on RF. Refill and recheck lengths and impedance. "
        "One autoroute per board "
        "at a time: a second call is refused as "
        "busy; poll get_job instead of launching parallel variants. time_budget_s bounds a "
        "run; failed_detail gives the reason per failed net. Placement keeps parts off "
        "each other; a 'now overlaps' warning or a courtyard_overlap DRC error means move a "
        "part, and the placement report's off_board or a fill above ~60% means enlarge the outline. "
        "ASCII courtyard warnings use same-side bounds. Confirm them with ecad_run_drc. "
        "Quick clearance messages name pads as REF.PAD. "
        "Preview PCB antennas with ecad_antenna_design. Set array_count, spacing_mm and "
        "steer_deg for a linear array. Only place=True with doc_id writes copper. "
        "ecad_antenna_analyze (or verify=True) simulates the copper with openEMS: judge a design by its "
        "fullwave block, with the board's real ground size, not by analytic. "
        "Antenna sizes need trimming against a measurement. "
        "Missing S11 means no match result. See cad_guide('antenna'). "
        "Enter the board "
        "house and material figures with ecad_set_board_specs before routing. Pre-fab checks: "
        "ecad_run_drc / ecad_run_dfm / ecad_run_sicheck / ecad_check_impedance / "
        "ecad_run_hostcheck / ecad_fpga_check / ecad_run_pdn; `unchecked` entries are gaps, not "
        "passes, and ecad_export refuses fabrication files while DRC or DFM has errors; "
        "ecad_export('bom'|'cpl', opts={'format': 'jlcpcb'}) writes JLCPCB's assembly "
        "columns (the default on a JLC fab profile); "
        "cross-sim handoffs via cad_guide('simulation').\n"
        "SEE a board with render_part(doc_id=<board>): a 2x2 grid of top, bottom, 3D iso "
        "and all-copper views (view='top'|'bottom'|'iso'|'copper' for one); no KiCad needed. "
        "Crowded labels are omitted. Pass target='U1' alone for its pad map and nets.\n"
        "SENSOR-NODE DEMO: scripts/demo_sensor_node.py is the end-to-end worked "
        "example (sensor-node board → verify ladder → firmware → thermal → heatsink → budget → "
        "make_report); see docs/reference/SENSOR_NODE_DEMO.md and "
        "cad_guide('simulation').\n"
        + _TOOL_CALL_GUIDANCE
        + _soft_tail_for_profile()
)

mcp = FastMCP(
    "Chudware",
    instructions=(_LITE_INSTRUCTIONS if _LITE else _FULL_INSTRUCTIONS) + (
        "\nTOOL CALLS: await embedded eval calls (tool.<name>(...) is async; un-awaited it is a coroutine that never ran) and check ok:false before indexing results. "
        "Python forwarding helpers must use a positional-only tool selector, "
        "e.g. async def cad(tool_name, /, **args), so name= remains a CAD argument. "
        "Read each tool's actual reply shape instead of assuming shared success keys. "
        "Embedded Eval's tool.<name>(args) returns {text, details}; details is already decoded, "
        "so do not JSON-decode returned strings. cad_guide and cad_skill return plain text through the same checked helper. "
        "For existing native parts, see cad_guide('edit_part'): import_part(path) "
        "attaches to the live document; copy=True opens an independent scratch copy (never auto-saved into the workspace; save_part(path) keeps it, close_part discards it). get_part features are in tree.features; "
        "feature_ids selects complete records without dumping the whole tree. "
        "cad_guide('feature_history') covers insertion, reorder and rollback. "
        "Compact reads retain tree.rollback_after; mutation features[].rolled_back marks "
        "uncompiled suffix features, not successful builds. "
        "When a valid feature edit breaks existing downstream history, add_features keeps "
        "the edit and returns auto_rollback with the bar, broken features and hidden suffix. "
        "Repair the listed features and set_rollback after:null to rebuild; repeat if needed. "
        "A batch-authored feature that fails or was not compiled in the attempted rebuild "
        "still rejects the batch atomically. Already-broken histories can retain a partial "
        "repair with no new failures, even behind an earlier unresolved rollback. "
        "auto_rollback.after='start' means the bar is before every feature. "
        "Do not silently deliver a rolled-back model: save_part warns, and an intentional "
        "incomplete handoff must disclose the rollback and all hidden feature IDs. "
        "A raw add_features running reply is a handoff, not final geometry. The edit-part "
        "checked helper returns it as is: call wait_job(job_id) as its own tool call and inspect "
        "the result before accessing body_count, features or id_map. For get_job/wait_job, "
        "status=done means finished, not successful: a failed operation sets top-level "
        "ok:false and preserves result. Recover recorded results or current state after "
        "reporting errors; never replay successful mutations. "
        "For costly Eval edits, request add_features(background=True), record job_id and "
        "wait outside Eval. Aborting a CAD call abandons its hostd connection; queued work "
        "is abandoned, but an already-running native operation may still finish. Inspect "
        "document state before retrying. A Python kernel reset does not reset CAD documents. "
        "preflight_ops shares add_features normalization and auto_define policy; pass the same "
        "auto_define setting to prediction and apply. "
        "MODELING TRUTH: rib and sweep paths may be open; revolutions may close to the "
        "axis. Rib considers both drop directions against support and rejects ambiguous "
        "or detached webs. sketch_fillet radius is driving and clamps to the valid corner "
        "range (op_reports requested_radius/applied_radius). Clamped expressions retain the "
        "original inside min/max bounds snapshotted from the corner; later geometry changes "
        "can invalidate the frozen upper bound. Conflicts reject atomically. "
        "Do not delete a partially dependent relation wholesale. Blind cuts start along "
        "the sketch normal; params.flip reverses it. Only a simple blind cut without an "
        "explicit direction or flip can retry the opposite side when it removes no material; "
        "a wrong-side cut that intersects material never auto-corrects. "
        "Mutation volumes/deltas are approximate display statistics; without a "
        "revision-correct baseline no delta is reported. bore_faces_delta counts faces, "
        "not holes; body_count counts physical solids and logical_member_count compiled "
        "members. measure_part returns volume_mm3 both at top level and under result['mass'], "
        "which also contains mass_g, plus the exact whole-part bbox add_features reports. Expression literals are not evaluated dimensions. "
        "check_feature_overlap pairs are pre-boolean tool intersections, not material "
        "loss; dead_features means no surviving owned faces. Read completeness and inspect "
        "geometry. Every mesh export (STL/3MF/OBJ/PLY/GLB) refuses a body with a non-manifold "
        "edge and names the features meeting there; on success validated:true means every "
        "check in validation_stages passed (a mesh has no B-rep round trip). For interference read clearance_status/clearance_tolerance_mm: "
        "within_tolerance is uncertain, not a definite pass or violation. "
        "Use cad_guide('rib'), cad_guide('eq_set'), cad_guide('split'), "
        "cad_guide('assembly') and cad_guide('sm_relief'). "
        "Planar coincident aligned uses opposite outward normals; parallel aligned uses "
        "the same direction. Planar distance satisfies normal · (point_b − point_a) = "
        "sign × value (aligned +1, anti −1); normal is the first planar reference's, "
        "else the second's. A concentric mate created without align takes the branch "
        "nearest the current poses (reply align/align_chosen; asm_edit_mate align flips it). "
        "A mate face whose SID still names one face on the same plane or axis is accepted "
        "when a nearby blend changed its area by up to 10% (reported as reference_drift and "
        "refreshed by the solve); a larger change is unresolved with needs_review. "
        "Source-frame candidates are suggestions, never remaps. "
        "A standard SHCS has an editable nominal-key-width socket to minimum full-hex "
        "depth, not modeled threads/broach point/corner radii or certified properties; "
        "inspect part_place.detail.geometry_quality and omissions. Catalog-backed assembly "
        "BOM components are bought with saved catalog part_id as part_ref; vendor, MPN "
        "and price remain unknown unless separately available. "
        "For flat sheet metal add sm_flat_pattern before export_flat_dxf (DXF/DWG layers "
        "OUTLINE, BEND, CUTS), then suppress it to leave the part folded. For static/contact/thermal FEA fill-guard failures use "
        "smaller mesh_size_mm and, if needed, min_size_mm, then check mesh quality/convergence; "
        "CLI -h is metres, MCP sizes are millimetres. "
        "STRENGTH: use find_stress_risers and wall_thickness to inspect load paths, "
        "reinforce thin regions and smooth re-entrant corners when feasible. A dry-run "
        "only proves a feature builds, not strength; check effective radius and rerun "
        "the load cases. run_fea_sensitivity gives the range of an answer when stiffness, density, loads, "
        "damping or dimensions are uncertain. Compare local mesh convergence (run_fea_convergence: three sizes, "
        "quote its gci_pct error band) and do not treat a sharp-corner "
        "singularity as a converged stress. Kt depends on the chart's geometry, loading "
        "and nominal stress; do not apply a notch factor twice to a resolved FEA field. "
        "DRAWINGS: review a requested draft before export; a non-release draft does not "
        "require a release audit and must not be presented as certified. For release, "
        "audit_drawing against real manufacturing requirements; empty specs are refused. "
        "Clear review_drawing text_findings on every sheet: separate overlapping or tight "
        "labels by at least 1 mm and move text clear of crossing lines. "
        "Pair view_id with annotation_id, use a=[x,y] sheet mm at/near the projected "
        "circle for add_hole_callout; thread/depth and non-simple hole details require a "
        "matching feature_ref. Chamfer dimensions use a model edge SID or sheet anchor, "
        "with an optional feature_ref; symmetric and distance-angle sizes come from the model. "
        "For angular_dim supply a,b,c,d sheet points or two straight edge SIDs in a,b. "
        "Linear/aligned dimensions accept one line edge SID or two parallel planar face SIDs "
        "in a view that exposes their true separation. "
        "set_view x/y are a view's geometry centre for base, section and detail views alike; "
        "make_drawing(model_items=false) also omits automatic hole notes. "
        "Check make_drawing auto_dimensions_added, sections_added and warnings; model "
        "annotations whose anchors cannot resolve are stale. A lost model reference blocks "
        "export of that sheet, and the error lists each one. Delete it and place it again, then "
        "review again. Audit all sheets and inspect "
        "model-derived missing dimensions, hole callouts, and mismatched text overrides. "
        "Unevaluated assembly component schemes and equation-driven feature nominals remain "
        "missing critical requirements, not release evidence. "
        "suggest_dimension_scheme requires process and live sketch health; review and apply "
        "its geometric relation rows first, then re-plan before adding dimensions. "
        "Use positions={'x': [...], 'y': [...]} for ordinate axis='both'; set_titleblock "
        "uses sheet_id or the active sheet. Set geometric scale rather than only title text. "
        "Save a standalone drawing with export_part(fmt='draw+', doc_id=<drawing_id>, "
        "path='sheet.draw+'); save_part accepts its open source part/assembly instead. "
        "Export STL/3MF/STEP deliverables from the native .step+ source, never by converting "
        "another export file; stale_export/stale_sources in an import_part/export_part reply "
        "means that file predates its source - export the named source instead. "
        "Assembly STEP exports label placed solids with component names when possible. "
        "Names can repeat. Check the describe_part roster and placement after import. "
        "For large new STEP parts, import_part(display_quality='draft') speeds up display meshing. "
        "For a running STEP import_part, poll get_job(job_id) before using the result. "
        "After engine connection loss, check list_parts() before retrying. "
        "SolidWorks interop: import_part opens .sldprt/.x_t/.x_b as an exact B-rep without "
        "SolidWorks, then rebuilds a part's own SolidWorks feature tree read from the file "
        "(feature_source='solidworks_tree') or recognizes one (import_fidelity, "
        "feature_recovery), and a .sldasm as a Chudware assembly; "
        "export_solidworks sends a part or an assembly back as native SolidWorks features "
        "(COM or a teammate-run macro) - cad_guide('solidworks'). "
        "Siemens NX interop: import_part opens an NX .prt part as an exact B-rep without NX "
        "(nx_source; resolve_features=True rebuilds a feature tree named after NX's own "
        "features) and an NX assembly with its placed components from the .prt files beside "
        "it; export_nx writes an NXOpen journal that "
        "rebuilds a part as NX features when an NX user runs it (not yet run in real NX; "
        "exact-STEP fallback per feature), export_part(fmt='nx') a .prt of exact solids "
        "through an installed NX - cad_guide('nx'). "
        "Relative import_part/save_part/export_part/asm_add_component paths use the selected "
        "session workspace, not the worker cwd or assembly folder; without a workspace, "
        "use absolute paths. Vault-backed plm_* tools default path to that exact workspace "
        "and resolve explicit relative paths beneath it, never an ancestor project. "
        "Assembly edit/delete ops require id as a nonempty string, not a component/mate object. "
        "Assembly pose ownership uses the final batch state: delete/suppress all live mates "
        "and transform the freed component in one batch, or drive its remaining mates. "
        "Mate residual_dof uses the accepted constraint rank, not a separate scale-sensitive "
        "rank estimate; mechanism dof = residual_dof + driven_dof (angle mates with an axis "
        "line), reported together from the first mate. "
        "Open path-backed source parts update direct and nested assemblies immediately, "
        "including unsaved edits and undo/redo; saving is for persistence, not refresh. "
        "Collision checks, measurements, rendering and activation also refresh changed "
        "disk-only descendants without a manual solve.\n"
    ),
)
mcp._tool_manager = LazyToolManager()

# Tool registry (contracts/providers.md §6): tag every tool with {family, risk} and enforce
# a per-context allow-list at dispatch. `view(mcp, family)` stamps each register_*_tools()
# call site with its family and wraps its tools in the single shared dispatch guard. Default
# policy = everything allowed, so this is behavior-neutral until a DAG node / env sets a list.
from services.mcp import tool_registry as _reg

# Mechanical CAD + simulation (C++ feature engine via libchudware.dll).
# Per-family modules (split out of the former cad_tools.py); all register
# under the stable registry family "cad" EXCEPT cad_sim_tools (FEA/CFD solves), which
# is genuinely "sim" so the Settings -> AI -> Tools toggle matches real ownership.
from services.mcp.cad_doc_tools import register_cad_doc_tools
from services.mcp.cad_reference_tools import register_cad_reference_tools
from services.mcp.cad_eval_tools import register_cad_eval_tools
from services.mcp.cad_render_tools import register_cad_render_tools
from services.mcp.cad_exchange_tools import register_cad_exchange_tools
from services.mcp.cad_sim_tools import register_cad_sim_tools
from services.mcp.cad_asm_tools import register_cad_asm_tools
from services.mcp.cad_motion_tools import register_cad_motion_tools
from services.mcp.cad_drawing_tools import register_cad_drawing_tools
register_cad_doc_tools(_reg.view(mcp, "cad"))
register_cad_reference_tools(_reg.view(mcp, "cad"))
register_cad_eval_tools(_reg.view(mcp, "cad"))
from services.mcp.stress_tools import register_stress_tools
register_stress_tools(_reg.view(mcp, "cad"))
register_cad_render_tools(_reg.view(mcp, "cad"))
# render_animation (turntable/explode/motion/fea films) — the render family's moving half;
# same engine render helpers, same save-path containment, so it registers beside it.
from services.mcp.cad_animation_tools import register_cad_animation_tools; register_cad_animation_tools(_reg.view(mcp, "cad"))
register_cad_exchange_tools(_reg.view(mcp, "cad"))
register_cad_sim_tools(_reg.view(mcp, "sim"))
from services.mcp.fea_probe import register_fea_probe
register_fea_probe(_reg.view(mcp, "sim"))
# Release-evidence packets (sim_evidence_packet) + the independent Polyhedral-FEA CLI
# cross-check lane (polymesh_cli). Same "sim" family as the solves they document.
from services.mcp.sim_evidence_tools import register_sim_evidence_tools
register_sim_evidence_tools(_reg.view(mcp, "sim"))
# Topology optimization: native capability matrix + the durable sim_run_topology study run
# (persisted type "topology" study the GUI opens; collector registered at import).
from services.mcp.topology_tools import register_topology_tools
register_topology_tools(_reg.view(mcp, "sim"))
register_cad_asm_tools(_reg.view(mcp, "cad"))
# Kinematic evidence (swept envelope/solid, Ackermann turning radius, batched motion->FEA).
# Composes the shared motion implementations directly; registered in the "sim" family.
register_cad_motion_tools(_reg.view(mcp, "sim"))
# cad_asm mixes assembly authoring (cad) with kinematics (sim): retag the two motion
# tools post-registration so the Settings 'sim' family toggle governs them.
for _n in ("simulate_motion", "motion_fea_handoff"):
    if _n in _reg.catalog():
        _reg.catalog()[_n]["family"] = "sim"
register_cad_drawing_tools(_reg.view(mcp, "cad"))

# Nested-tree profiler (mission master): engine_profile_tree drills a call-tree / phase-tree
# by path so an agent reads root + hot children first (context-frugal). Over prof/tree.{h,cpp}.
from services.mcp.profile_tools import register_profile_tools
register_profile_tools(_reg.view(mcp, "cad"))

# GSL — Geometry-Semantics Layer: compact named part outline (describe_part), face-adjacency
# graph (query_adjacency), and stable-id hover. The progressive-pull view of the geometry.
from services.mcp.gsl_tools import register_gsl_tools
register_gsl_tools(_reg.view(mcp, "gsl"))

# Recon — reverse-engineering: import a STEP/mesh → deterministic feature recognition → an
# EDITABLE parametric tree, verified against the source solid by boolean comparison
# (reverse_engineer / compare_parts / convert_face_to_sketch / project_into_sketch;
# guide: cad_guide("reverse")).
from services.mcp.recon_tools import register_recon_tools
register_recon_tools(_reg.view(mcp, "recon"))

# Intake — photo-measurement + manufacturing-clarification + first-try-fit. resolve/set process,
# request/submit photos, confirm critical dims, dfm_check, fit_report, make_fit_coupon.
from services.mcp.intake_tools import register_intake_tools
register_intake_tools(_reg.view(mcp, "intake"))

# Interaction — the ONE ask_user seam (contracts/interaction.md): typed questions
# with suggested defaults surface as MCP elicitations; answers persist + replay via the shared
# interaction core (services/agent/interaction.py) that intake clarify and DAG gates share.
from services.mcp.interaction_tools import register_interaction_tools
register_interaction_tools(_reg.view(mcp, "intake"))

# ECAD (schematic / PCB / native circuit sim) — per-family modules (split out of the
# former ecad_tools.py god file); all register under the stable registry family "ecad".
from services.mcp.ecad_sch_tools import register_ecad_sch_tools
from services.mcp.ecad_pcb_tools import register_ecad_pcb_tools
from services.mcp.ecad_sim_tools import register_ecad_sim_tools
register_ecad_sch_tools(_reg.view(mcp, "ecad"))
register_ecad_pcb_tools(_reg.view(mcp, "ecad"))
register_ecad_sim_tools(_reg.view(mcp, "ecad"))
# ECAD schematic DRAWING-quality self-check (geometric, pre-ERC): ecad_lint_schematic.
from services.mcp.ecad_qa_tools import register_ecad_qa_tools
register_ecad_qa_tools(_reg.view(mcp, "ecad"))

# Wiring harness design and its electrical analyses share the ECAD policy family.
from services.mcp.harness_tools import register_harness_tools
from services.mcp.harness_electrical_tools import register_harness_electrical_tools
register_harness_tools(_reg.view(mcp, "ecad"))
register_harness_electrical_tools(_reg.view(mcp, "ecad"))

# ECAD -> thermal FEA handoff (aicad.simhandoff/1 coupling ecad_to_thermal_fea):
# one call from a routed board to a solved board-level thermal study + Tj/limits verify.
from services.mcp.ecad_thermal import register_ecad_thermal_tools
register_ecad_thermal_tools(_reg.view(mcp, "ecad"))

# ECAD -> CHT airflow handoff (aicad.simhandoff/1 coupling ecad_to_cht):
# board + powered components as separate CHT solid regions -> OpenFOAM conjugate heat
# transfer, verifying the thermal handoff's preset-h film-coefficient assumption.
from services.mcp.ecad_thermal import register_ecad_airflow_tools
register_ecad_airflow_tools(_reg.view(mcp, "ecad"))
# ECAD -> vibration reliability screen (aicad.simhandoff/1 coupling
# ecad_to_structural_fea): mounted-board modal solve + excitation-band flagging +
# Steinberg deflection-limit solder-joint risk screen (cited heuristic).
from services.mcp.ecad_reliability import register_ecad_reliability_tools
register_ecad_reliability_tools(_reg.view(mcp, "ecad"))
# Heatsink selection loop: parts-library + parametric candidates re-solved
# to a Tj/case target on the cached ecad_thermal_handoff study (verify envelope
# coupling ecad_heatsink_to_thermal_fea).
from services.mcp.heatsink import register_heatsink_tools
register_heatsink_tools(_reg.view(mcp, "ecad"))

# CAM (computer-aided machining): toolpaths, feeds & speeds, material-removal sim, G-code post.
from services.mcp.cam_tools import register_cam_tools
register_cam_tools(_reg.view(mcp, "cam"))
from services.mcp.cam_audit import register_cam_audit_tools
register_cam_audit_tools(_reg.view(mcp, "cam"))
# Additive CAM: deterministic printability/orientation, stock-PrusaSlicer slicing (subprocess
# only, vendor presets read from the installed slicer) and G-code verification.
from services.mcp.print_tools import register_print_tools
register_print_tools(_reg.view(mcp, "cam"))

# Manufacture gateway: read/propose/request-only surface over chudware-hostd's
# single-owner lane. The family is known but default-off; no approval-create,
# resume, jog, override, unlock, or safety-class tool is registered.
from services.mcp.mfg_tools import register_mfg_tools
register_mfg_tools(_reg.view(mcp, "manufacture"))

# Doc diff — semantic feature-level diff between two document revisions.
from services.mcp.doc_diff_tools import register_doc_diff_tools
register_doc_diff_tools(_reg.view(mcp, "cad"))
# PLM vault (aicad.plm/1): hidden git-backed version history —
# Project/History/Checkpoint/Release/Restore. Schema: contracts/plm.md.
# Engine: services/plm/. Zero user-facing git vocabulary (contract §8).
from services.mcp.plm_tools import register_plm_tools
register_plm_tools(_reg.view(mcp, "plm"))
# Office documents (T-office, contracts/office.md): read+edit .pptx/.xlsx/.xlsm/.csv/.pdf/
# .doc/.docx over python-pptx/openpyxl/python-docx/pypdfium2/pypdf + the LibreOffice-headless
# bridge for legacy .doc. office_extract is the FROZEN contract also exposed as a worker RPC
# (services/agent/worker_rpc.py) for the host AI-tab docs_panel.
from services.mcp.office_tools import register_office_tools
register_office_tools(_reg.view(mcp, "office"))
# General-purpose coding-harness tools (fs_tools.py): the tool-calling agent (agent_turn
# DAG/mission/subagent + external MCP clients) can read/organize files on disk, search, and
# run commands. fs_read/list/glob/grep/write/edit under "files"; run_shell under "shell"
# (separate family so shell can be toggled off independently). fs_read is context-safe
# (line-numbered, offset/limit, byte/column caps, selectors) and routes documents through
# office_extract, so large files/docs never overflow the model context.
from services.mcp.fs_tools import register_fs_tools, register_shell_tools
register_fs_tools(_reg.view(mcp, "files"))
register_shell_tools(_reg.view(mcp, "shell"))
# CAD link graph (1D): cad_graph traversal + cad_graph_link (AI overlay) +
# assembly_plan_review. Over services/plm/cad_graph.py + graph_links.py.
from services.mcp.graph_tools import register_graph_tools
register_graph_tools(_reg.view(mcp, "cad"))
# Requirements (aicad.req/1): CRUD + markdown projection for design briefs.
# Schema: contracts/requirements.md  Brain: services/requirements/requirements.py
from services.mcp.req_tools import register_req_tools
register_req_tools(_reg.view(mcp, "cad"))

# Layout-first planning helper — capture envelope + critical dims + interfaces
# BEFORE modeling; coverage gate (layout_coverage) surfaces in design_review.
from services.mcp.layout_plan_tools import register_layout_plan_tools
register_layout_plan_tools(_reg.view(mcp, "cad"))

# Typed, run-ledger manufacturing plan (design-only; physical device tools remain
# isolated in the default-off manufacture family).
from services.mcp.mfg_plan_tools import register_mfg_plan_tools
register_mfg_plan_tools(_reg.view(mcp, "cad"))

# Verify battery — deterministic check dispatcher for RL reward + CI gate.
from services.mcp.verify_tools import register_verify_tools
register_verify_tools(_reg.view(mcp, "cad"))

# Research: look-it-up-instead-of-recall. web_search + fetch_page return the
# provenance-stamped answer envelope; per-user local cache; offline-safe degradation.
# Also registers fit_calc + recommend_fit (ISO 286, aicad.calc/1 envelope).
# Rule: call fit_calc BEFORE hole_sizing / bore decisions; recommend_fit to choose the class.
from services.mcp.research_tools import register_research_tools
register_research_tools(_reg.view(mcp, "research"))

# Dimension scheme planner: suggest_dimension_scheme reads a sketch
# entity roster and emits an ordered process-aware dimension plan (IT-grade tolerances,
# bolt-pattern datum rules, needs_user_confirm flags for function-critical dims).
from services.mcp.dimension_scheme_tools import register_dimension_scheme_tools
register_dimension_scheme_tools(_reg.view(mcp, "cad"))

# Deliverables — spec-driven office artifacts (contract deliverables/1): make_presentation /
# make_report / make_workbook build real .pptx/.docx/.pdf/.xlsx from a JSON spec with the
# provenance rule (the model never types a load-bearing number); render_document previews any
# supported file; list_artifacts reads the artifact registry. Guide: cad_guide('deliverables').
from services.deliverables import register_deliverables_tools
register_deliverables_tools(_reg.view(mcp, "cad"))

# Sourcing — unified BOM roll-up (made/bought) + approved-provider price resolution.
from services.mcp.sourcing_tools import register_sourcing_tools
register_sourcing_tools(_reg.view(mcp, "parts"))

# Cost-out — made-part cost model (material + machining) + approved quote-out APIs.
from services.mcp.cost_tools import register_cost_tools
register_cost_tools(_reg.view(mcp, "parts"))

# Spec-sheet matching — deterministic part-number → standard-part model (BOLTS/KiCad).
from services.mcp.spec_tools import register_spec_tools
register_spec_tools(_reg.view(mcp, "parts"))

# Piping (routed pipe networks): steady-state 1-D hydraulic solve + pressure-drop report.
from services.mcp.piping_tools import register_piping_tools
register_piping_tools(_reg.view(mcp, "sim"))

# Hydraulic (ISO 1219 circuit design + component sizing).
from services.mcp.hydraulic_tools import register_hydraulic_tools
register_hydraulic_tools(_reg.view(mcp, "sim"))

# Civil / site / utility infrastructure (contracts/civil_schema.md, aicad.civil/1): terrain,
# alignments, water + gravity networks, hydrology, structures, QTO and the piping tie-in.
from services.mcp.civil_tools import register_civil_tools
register_civil_tools(_reg.view(mcp, "sim"))
from services.mcp.civil_hydro_tools import register_civil_hydro_tools
register_civil_hydro_tools(_reg.view(mcp, "sim"))
from services.mcp.civil_link_tools import register_civil_link_tools
register_civil_link_tools(_reg.view(mcp, "sim"))

# Photo capture + photogrammetry entry path for reverse_engineer.
# DEFAULT OFF — start_capture_session MCP tool starts the local listener on demand.
from services.mcp.recon_tools import register_photo_recon_tools
register_photo_recon_tools(_reg.view(mcp, "recon"))

# Firmware (embedded compile loop): fw_new_project / fw_build / fw_sources / fw_sim_run — auto-selects
# the MCU target, generates a pinmap.h header from the linked ECAD board's netlist, and runs
# the ELF through Renode or QEMU with assertion checks.
from services.mcp.firmware_tools import register_firmware_tools
register_firmware_tools(_reg.view(mcp, "ecad"))

# Full-wave EM (eigenmode / driven / timedomain) — builtin-fdfd + analytic adapters;
# openEMS when installed. Compact summary-first envelopes (field arrays behind detail=).
from services.mcp.em_tools import register_em_tools
register_em_tools(_reg.view(mcp, "em"))

# PCB antenna design + EM bridge (mission master): ecad_antenna_design (patch/monopole/IFA/PIFA
# calculators + board copper geometry) + ecad_antenna_analyze (the same copper simulated by openEMS).
from services.mcp.antenna_tools import register_antenna_tools
register_antenna_tools(_reg.view(mcp, "em"))


from services.mcp.power_budget import register_power_budget_tools
register_power_budget_tools(_reg.view(mcp, "ecad"))

# Structural: PyNite member forces & deflections for aicad.structure/1 docs.
from services.mcp.structural_tools import register_structural_tools
register_structural_tools(_reg.view(mcp, "sim"))

# Preflight: dry-run plan validation on shadow doc clones.
# preflight_ops is read-only; never mutates the live doc.
from services.mcp.preflight_tools import register_preflight_tools
register_preflight_tools(_reg.view(mcp, "cad"))

# Unified parts library: federated search across all standard-parts catalogs.
# part_search / part_get over the aicad.parts/1 FTS hub (contracts/parts.md).
from services.mcp.parts_tools import register_parts_tools
register_parts_tools(_reg.view(mcp, "parts"))
# Regen diagnosis (IP-18): on a rebuild failure, diagnose + propose editable fix-ops as
# an accept/edit/reject card, logged as an IP-18 correction trace. Live:
# add_features attaches only model-free structural_findings on rebuild failure; regen_diagnose
# (explicit call) proposes the fix; regen_resolve records the accept/edit/
# reject action trace (journaled to CACHE/telemetry/events.jsonl).
from services.mcp.regen_tools import register_regen_tools
register_regen_tools(_reg.view(mcp, "cad"))
# Code compliance: deterministic rule engine + agentic RAG for building-code checks.
from services.mcp.code_compliance_tools import register_code_compliance_tools
register_code_compliance_tools(_reg.view(mcp, "cad"))
# Design ledger: persistent mission state (aicad.ledger/1).
# ledger_get / ledger_note let any agent role read or write the design ledger without
# holding the full chat history — the anti-context-loss mechanism for 24k local models.
# ledger_get is risk-class READ; ledger_note is WRITE (auto-classified by tool_registry).
#
# NOT lite-gated (2026-08-27). It used to live inside the orchestration block below, but
# `lite` is the profile services/installer/setup_mcp_clients.py RECOMMENDS for the capable
# external clients (Claude Code, opencode, Cowork) — which run the LONGEST multi-step
# sessions, i.e. exactly the ones that lose context and most need a durable place to put
# findings. The ledger is a two-tool note store, not orchestration scaffolding: it
# prescribes no workflow and costs a self-driving model nothing it does not ask for.
# The genuinely heavy orchestration families (dag / mission / buildgraph / advisor /
# workspace) stay gated below, where the "runs freer" argument does apply.
from services.mcp.ledger_tools import register_ledger_tools
register_ledger_tools(_reg.view(mcp, "ledger"))
# ---------------------------------------------------------------------------
# Orchestration / supervision families — the DAG supervisor, mission phase
# machine, build-order planner, advisory engine, and workspace lease registry.
# These are the "pre-designed plans / workflows" scaffolding tuned for small
# local models. The `lite` profile omits them so a capable self-driving model
# runs unconstrained (all real capabilities above stay registered).
# ---------------------------------------------------------------------------
if not _LITE:
    # DAG orchestrator MCP tools: dag_plan / dag_run / dag_status / dag_approve / dag_abort.
    # These five tools expose the services/dag executor to MCP clients so a model or UI can
    # start/resume/inspect/gate DAG missions without a bespoke integration layer.
    from services.dag.mcp_tools import register_dag_tools
    register_dag_tools(_reg.view(mcp, "mission"))
    # DAG replan: dag_replan splices new nodes into a running checkpointed DAG run.
    # Validates end_condition + retry_budget on every spliced node (DoD enforcement), merges
    # into the persisted graph sidecar, and resumes via executor.resume().
    from services.dag.mcp_tools import register_dag_replan_tools
    register_dag_replan_tools(_reg.view(mcp, "mission"))
    # Mission pipeline: mission_start / mission_status / replan_request.
    # The copilot's mission front door — INTAKE→DELIVER phase machine on top of the
    # ledger + roles + buildgraph + DAG.  mission_status renders phase state from the
    # ledger stage_log (what mission control + the GUI consume); replan_request routes
    # an aicad.replan/1 request per contract §17.
    from services.mcp.mission_tools import register_mission_tools
    register_mission_tools(_reg.view(mcp, "mission"))
    # Build-order DAG planner: buildgraph_plan / buildgraph_status.
    # LLM-free planner converts BUILD PLAN / dag/1 mission into aicad.buildgraph/1 graph
    # with prerequisite edges; validator findings are aicad.advisory/1 items.
    # ready_nodes() surface for multi-doc fan-out.
    from services.agent.buildgraph.mcp_tools import register_buildgraph_tools
    register_buildgraph_tools(_reg.view(mcp, "mission"))
    # Advisory engine: advise / stage_set / advisory_dispute.
    # advise runs a stage's read-only check battery over a doc on demand (aicad.advisory/1);
    # the dag node runner already runs the advisory engine automatically after each node. advise is
    # risk-class READ; stage_set / advisory_dispute are WRITE (ledger-logged, §9.3).
    from services.mcp.advisor_tools import register_advisor_tools
    register_advisor_tools(_reg.view(mcp, "advisor"))
    # Workspace: multi-doc lease registry + per-doc event streams.
    # workspace_status / workspace_doc_events are risk-class READ (named in _READ_EXACT);
    # no write-lease required to poll status.
    from services.mcp.workspace_tools import register_workspace_tools
    register_workspace_tools(_reg.view(mcp, "workspace"))
    # delegate is deliberately not registered here: it is a mission-scoped
    # pseudo-tool supplied by MissionDispatch, not a global registry callable.
    # Two tests pin that distinction:
    #   test_tool_binding_gaps.py::test_delegate_is_correctly_diagnosed_as_mission_scoped_not_dead
    #   test_prompt_preview_autolearn.py::test_tool_catalog_covers_registry_and_guidance
    # Both exist because of a live forensics incident (2026-07-29): when an unbindable tool
    # got a fabricated cause, it "sends an engineer to mission plumbing and away from the
    # actual break". Outside a mission, `delegate` MUST stay unbound so
    # _unresolved_tool_error can say precisely "mission-scoped", instead of binding to a
    # callable with no delegation tree behind it. MissionDispatch.resolve owns the
    # run-scoped handler and is consulted first (agent_turn.py:1802-1817), so a real
    # mission is unaffected either way -- registering it here would only change the
    # OUT-of-mission case, and only for the worse.
    #
    # So an external MCP client genuinely cannot spawn sub-agents today. Closing that for
    # real is not a registry line: it needs an external-facing mission entry point that
    # binds a run_id + ledger + delegation tree for a client that has none, which is a
    # design task, not a wiring one.

# Design review battery: one-call battery dispatching through DISPATCH_TABLE
# (verify.py) + battery._get_fn for feature_overlap/dfm.  Returns a narrated verdict
# card per contracts/narration.md — never a raw JSON dump.  On-demand helper (kept in lite).
from services.mcp.design_review_tools import register_design_review_tools
register_design_review_tools(_reg.view(mcp, "cad"))
# design_recipe — NL intent → ordered tool steps (always-on helper).
from services.agent.design_recipe import design_recipe as _design_recipe_fn
_ws = _reg.view(mcp, "workspace")

@_ws.tool()
def design_recipe(query: str = "", max_results: int = 3) -> dict:
    """Map a natural-language intent to an ordered tool recipe (or list the catalog).

    Empty query returns {ok, recipes:[{id,title,summary}...]}. Non-empty returns
    ranked full recipes with steps[{tool,params,note}] and verify[].
    """
    return _design_recipe_fn(query=query, max_results=max_results)

# Bug reports (Settings → AI → Tools "Send bug reports"): submit_bug_report lets the
# agent file a markdown report (Documents/Chudware/Bug-Reports/) when it hits a tool
# error that looks like our bug, and — given a gh login or token and the user's consent
# (agent.bug_reports_github: unset asks once, true/false remember the answer), outside
# offline / compliance modes and the web demo — the same report as a GitHub issue (or a
# comment on the open issue with the same fingerprint), services.agent.bugreport_github.
# Self-gates on agent.bug_reports at call time; failure context is auto-captured by
# agent_turn via services.agent.bugreport_context.
from services.mcp.bugreport_tools import register_bugreport_tools
register_bugreport_tools(_reg.view(mcp, "workspace"))
# task_list (contracts/agent_events.md §plan_state) — the LIVE plan the copilot's Task
# list panel renders. It too existed only in reviewer_exec's private catalog, so an
# external MCP client could never publish one and the panel stayed empty for the whole
# session however long the external agent worked. NOT lite-gated: it is a cheap always-on
# helper like design_recipe in the same family, it spawns nothing, and plan visibility
# matters MOST during the long unattended external sessions `lite` exists to serve.
from services.mcp.task_list_tools import register_task_list_tools
register_task_list_tools(_reg.view(mcp, "workspace"))


# reload_server: listed here so clients see it; under `python -m services.mcp.server` the
# stdio supervisor (services/mcp/supervisor.py) answers the call itself by swapping this
# worker process for one on the current code, so this body runs only when nothing
# supervises the server (compiled build, CHUDWARE_MCP_SUPERVISOR=0, in-app agent).
@_reg.view(mcp, "workspace").tool()
def reload_server() -> dict:
    """Restart the Chudware MCP worker on the CURRENT services/mcp code, keeping this
    connection. Use after the Chudware Python tools were changed (a fix landed) while
    this session was open. Open documents stay in chudware-hostd: call list_parts()
    afterwards for their ids. Calls in flight during the reload fail and need a retry."""
    return {"ok": False, "error": "not_supervised",
            "hint": ("This server runs without the stdio supervisor (compiled build, "
                     "CHUDWARE_MCP_SUPERVISOR=0, or the in-app agent), so it cannot swap "
                     "its own code. Reconnect the 'chudware' MCP server in the client "
                     "(/mcp -> Reconnect) to load new code.")}

@_reg.view(mcp, "workspace").tool()
def restart_engine(force: bool = False) -> dict:
    """Restart the shared CAD engine daemon (chudware-hostd) without the user.

    Call it when CAD tools fail with hostd_unavailable ("rendezvous broken", spawn
    failures) or daemon_draining: the daemon is wedged and nobody can use it, so it is
    stopped and a fresh one started. A daemon that still answers is restarted only with
    force=True: do that when an edit is stuck (wait_job overdue:true and later edits
    queue behind it) or the engine keeps failing. A restart ends every session on the
    daemon (the Chudware app's and other agents') and their in-flight edits; unsaved
    work comes back from autosave. Afterwards call list_parts() for current doc ids."""
    from services.mcp import core_bridge, daemon_bridge

    if not core_bridge._daemon_mode():
        return {"ok": False, "code": "no_daemon",
                "message": "This server runs a private in-process engine "
                           "(CHUDWARE_ENGINE_DAEMON=0); there is no shared daemon to restart."}
    if daemon_bridge.agent_turn_active():
        # The in-app agent and hostd cells run under hostd: stopping it ends this turn.
        return {"ok": False, "code": "restart_unavailable_in_app",
                "message": "This agent runs inside the engine daemon, so it cannot restart "
                           "it. Tell the user the engine needs a restart (tray: Quit, or "
                           "restart Chudware)."}
    return daemon_bridge.restart_daemon(force=force)

# Interface alignment checker: interface_check inspects mating component pairs for
# hole-pattern registration, bore coaxiality, contact-plane flushness, and fastener pass-through
# — the layout errors that pass check_interference (no clash) but are still wrong.  Reuses
# doc_query (per-body faces), asm_world_bodies, cam_extract holes, research_thread_spec.
from services.mcp.interface_check_tools import register_interface_check_tools
register_interface_check_tools(_reg.view(mcp, "cad"))
from services.mcp.assembly_check_tools import register_assembly_check_tools
register_assembly_check_tools(_reg.view(mcp, "cad"))
# Tolerance stack-up analysis: 1D worst-case + RSS over a chain of feature
# dimensions.  Pure-Python; no C++ engine required.  See cad_guide('tolerance_stackup').
from services.mcp.tolerance_tools import register_tolerance_tools
register_tolerance_tools(_reg.view(mcp, "cad"))
# Mechanical engineering checks: AGMA gear tooth stress + ISO 281 bearing life.
from services.mcp.mechanical_tools import register_mechanical_tools
register_mechanical_tools(_reg.view(mcp, "sim"))
# 3D sketch + sketch preview tools: sketch3d_new/add_curves/get/clear/as_sweep_guide,
# render_sketch, sketch_preview_text, doc_sketch_contact_sheet, sketch3d_preview.
# These give an AI driver the same 3D-sketch and 2D-sketch-preview capabilities the GUI
# provides in the Sketch3D workspace + sketch overlay (no C++ build required — Python only).
from services.mcp.sketch3d_tools import register_sketch3d_tools
register_sketch3d_tools(_reg.view(mcp, "cad"))

# Preserve explicit external MCP calls. The in-app catalog exposes the grid
# tools only with CHUDWARE_LEGACY_ASCII=1.
from services.mcp.ascii2d import register_ascii2d_tools
register_ascii2d_tools(_reg.view(mcp, "gsl"))

# Reverse Engineering MCP family (contracts/reveng.md §8) — per-family modules (split out
# of the former reveng_tools.py); all register under "reveng".
from services.mcp.reveng_session_tools import register_reveng_session_tools
from services.mcp.reveng_build_tools import register_reveng_build_tools
from services.mcp.reveng_splat_tools import register_reveng_splat_tools
register_reveng_session_tools(_reg.view(mcp, "reveng"))
register_reveng_build_tools(_reg.view(mcp, "reveng"))
register_reveng_splat_tools(_reg.view(mcp, "reveng"))

# Freeze what a full server import contributes to the process-wide catalog, so
# tool_registry.warm_catalog() can genuinely RE-register after a clear_catalog()
# instead of relying on a one-shot import side effect. See tool_registry.warm_catalog.
_reg.mark_warm_baseline()

# ---------------------------------------------------------------------------
# Argument teaching (bench evidence: ~40 recorded run failures were "unexpected
# keyword argument" / opaque pydantic dumps, plus a silent-drop class that never
# failed at all). ONE wrapper at the FastMCP dispatch seam, so EVERY registered tool
# gets it without touching a single tool module (485 in the default `full` profile,
# 468 in `lite` — counted 2026-08-27 from mcp._tool_manager._tools).
#
# Seam: ``FastMCP._tool_manager.call_tool``. Both entry points funnel through it —
# the wire path (``Server.call_tool`` handler registered in FastMCP.__init__ with
# ``validate_input=False`` -> ``FastMCP.call_tool`` -> ``self._tool_manager.call_tool``,
# see mcp/server/fastmcp/server.py:308,343-346) and every in-process
# ``server.mcp.call_tool(...)`` caller. Wrapping ``Tool.fn`` instead would be too
# late: FastMCP's generated arg model has pydantic's default ``extra="ignore"``
# (mcp/server/fastmcp/utilities/func_metadata.py ArgModelBase), so an invented
# kwarg is stripped BEFORE fn ever runs — that is exactly bug (b) below.
#
# Two failures this fixes:
#  (a) opaque validation: fit_calc(shaft_diameter=10) used to raise
#      "2 validation errors ... nominal Field required" — it named the MISSING
#      field but never the invented one, and never listed what fit_calc accepts.
#  (b) silent drop: add_features(doc_id=..., ops=[], operation="union") returned
#      ok:True with `operation` discarded. The model's intent vanished silently.
#
#  (b') the same silent drop on a ``**kwargs``-WIDENED tool, which this wrapper
#      used to skip entirely: query_geometry(query="top", return_sparkles=True)
#      returned ok:True with one matching face while the built-in agent path
#      refused the identical call with a teaching error. Widened tools already
#      own that refusal in-body (cad_eval_tools._reject_unknown); they were just
#      never handed the key. ``_open_varkw_arg_model`` reopens their arg model
#      so extras are FORWARDED into the real ``**kwargs`` instead of dropped.
#
# A correct call is untouched: no unknown key + no validation error means we hand
# the exact same arguments to the exact same original with the same
# ``convert_result`` flag, and return its result object unmodified.
import json as _json
import inspect as _inspect

from pydantic import ValidationError as _ValidationError
from mcp.server.fastmcp.exceptions import ToolError as _ToolError

from services.agent.arg_reconciliation import (
    annotation_admits as _annotation_admits,
    attach_warnings as _attach_warnings,
    bind_value as _bind_value,
    drop_descriptive as _drop_descriptive,
    dropped_note as _dropped_note,
    norm_arg as _norm_arg,
    resolve_unknown as _resolve_unknown,
    synonyms_for as _synonyms_for,
    unknown_arg_payload as _unknown_arg_payload,
)

_ARG_TEACHING = os.environ.get("CHUDWARE_MCP_ARG_TEACHING", "1").strip() != "0"
# tool name -> (tool object identity, metadata dict). Re-derived if the registry
# swaps the Tool out from under us; otherwise this is one dict hit per call.
_ARG_META_CACHE: dict[str, tuple] = {}


def _param_type(schema: dict, wire: str) -> str:
    prop = (schema.get("properties") or {}).get(wire) or {}
    t = prop.get("type")
    if isinstance(t, str):
        return t
    for variant in prop.get("anyOf") or ():
        vt = variant.get("type")
        if isinstance(vt, str) and vt != "null":
            return vt
    return "any"


def _arg_meta(tool) -> dict:
    """Per-tool parameter metadata, cached (hot path must stay a dict lookup)."""
    cached = _ARG_META_CACHE.get(tool.name)
    if cached is not None and cached[0] is tool:
        return cached[1]

    fields = tool.fn_metadata.arg_model.model_fields
    names: list[str] = []
    required: list[str] = []
    ann: dict[str, str] = {}
    listing: list[str] = []
    for fname, finfo in fields.items():
        # func_metadata aliases params that shadow a BaseModel attribute
        # (field_json/alias="json"); the alias is the on-the-wire name.
        wire = finfo.alias or fname
        names.append(wire)
        req = finfo.is_required()
        if req:
            required.append(wire)
        ptype = _param_type(tool.parameters, wire)
        ann[wire] = ptype
        listing.append(f"{wire} ({'required' if req else 'optional'}, {ptype})")

    # A tool taking **kwargs owns its own input dialect — never second-guess it
    # here. But the extras it exists to receive must actually REACH it; see
    # _open_varkw_arg_model.
    varkw = False
    try:
        for p in _inspect.signature(_inspect.unwrap(tool.fn)).parameters.values():
            if p.kind is _inspect.Parameter.VAR_KEYWORD:
                varkw = True
                break
    except (TypeError, ValueError):  # builtins / unintrospectable callables
        pass

    meta = {
        "names": names,
        "accepted": frozenset(names),
        "required": required,
        "ann": ann,
        "listing": listing,
        "varkw": varkw,
    }
    _ARG_META_CACHE[tool.name] = (tool, meta)
    return meta


def _open_varkw_arg_model(tool) -> None:
    """Let a ``**kwargs`` tool's arg model FORWARD unrecognised keys instead of
    eating them.

    Measured asymmetry (2026-07-29, this repo, doc-cpp0000000d):

        query_geometry(query="top", doc_id=..., return_sparkles=True)
          agent path -> ok:False "query_geometry() got unknown argument(s)
                        return_sparkles=True — it takes query=, doc_id=, …"
          MCP path   -> ok:True, one matching face, `return_sparkles` GONE

    Cause: FastMCP turns a var-keyword parameter into ONE ordinary pydantic
    field named after it ("kwargs"/"extra") and the generated model keeps
    pydantic's default ``extra="ignore"``, so every key the tool's own dialect
    normaliser was supposed to see is stripped by ``arg_model.model_validate``
    before ``fn`` runs (func_metadata.py ArgModelBase / call_fn_with_arg_validation).
    A loud ``unknown_argument`` refusal became a silently WRONG call.

    The fix is not a second guard: these tools already refuse unknown names
    correctly (cad_eval_tools._reject_unknown and friends) — they were simply
    never handed the evidence. So flip the model to ``extra="allow"`` and make
    ``model_dump_one_level`` (the only thing FastMCP feeds to ``fn(**…)``)
    include the extras, which lands them in the tool's own ``**kwargs`` FLAT —
    byte-identical to what the built-in agent path passes. Every existing
    in-body synonym, note and refusal therefore applies unchanged on both paths.

    Deliberately NOT ``extra="forbid"``: for a widened tool the extras ARE the
    dialect (``query_geometry(of="face", side="top")``,
    ``measure_part(density=2.7)``), so forbidding them would refuse the very
    calls the family was widened to accept.

    Idempotent, once per tool. The advertised JSON schema (``tool.parameters``)
    was generated at registration and is not touched, so nothing the client
    sees changes.
    """
    model = tool.fn_metadata.arg_model
    if model.__dict__.get("_chudware_varkw_open"):
        return
    base_dump = model.model_dump_one_level

    def model_dump_one_level(self) -> dict:
        out = base_dump(self)
        for key, value in (self.__pydantic_extra__ or {}).items():
            # setdefault: an alias collision must never become a duplicate
            # keyword argument to fn().
            out.setdefault(key, value)
        return out

    try:
        model.model_config["extra"] = "allow"
        model.model_rebuild(force=True)
    except Exception:  # noqa: BLE001 - a model we cannot reopen keeps old behaviour
        model.model_config.pop("extra", None)
        return
    model.model_dump_one_level = model_dump_one_level
    model._chudware_varkw_open = True


def _short_val(v) -> str:
    r = repr(v)
    return r if len(r) <= 40 else r[:37] + "..."


def _corrected_call(tool_name: str, meta: dict, known: dict, dropped=()) -> str:
    """The call the model should have written."""
    parts = []
    for wire in meta["names"]:
        if wire in known:
            parts.append(f"{wire}={_short_val(known[wire])}")
        elif wire in meta["required"]:
            parts.append(f"{wire}=...")
    call = f"{tool_name}({', '.join(parts)})"
    if dropped:
        call += "   # drop " + ", ".join(repr(d) for d in dropped)
    return call


def _validation_payload(tool, meta, arguments, exc) -> dict | None:
    """Rewrite a pydantic arg-model failure into the teaching shape.

    Returns None when *exc* is not an argument-validation failure (a tool body
    that raises must keep propagating untouched).
    """
    cause = exc.__cause__
    if not isinstance(cause, _ValidationError):
        return None
    if getattr(cause, "title", None) != tool.fn_metadata.arg_model.__name__:
        return None  # some pydantic model INSIDE the tool blew up — not our business
    try:
        errs = cause.errors(include_url=False)
    except TypeError:  # pragma: no cover - older pydantic
        errs = cause.errors()

    missing, detail = [], []
    for e in errs:
        arg = ".".join(str(p) for p in e.get("loc") or ()) or "<root>"
        if e.get("type") == "missing":
            missing.append(arg)
        detail.append({"argument": arg, "problem": e.get("msg"), "type": e.get("type")})

    if missing:
        why = "missing required argument(s): " + ", ".join(missing)
    else:
        why = "; ".join(f"{d['argument']}: {d['problem']}" for d in detail)
    return {
        "ok": False,
        "error": f"{tool.name}: invalid arguments — {why}",
        "supplied": list(arguments),
        "missing_required": missing,
        "parameters": meta["listing"],
        "required": list(meta["required"]),
        "hint": _corrected_call(tool.name, meta, arguments),
        "detail": detail,
    }


def _emit_payload(tool, payload: dict, convert_result: bool):
    """Return *payload* in whatever shape this tool's own results take.

    423 of the 485 tools are ``-> str`` (wrap_output, {"result": string}); the other 62
    return dict/list/Any (images/content blocks, no wrapper). Feeding the wrong one to
    ``convert_result`` would trip the output model, so try the tool's native shape
    first and fall back.
    """
    fm = tool.fn_metadata
    as_text = _json.dumps(payload, indent=2)
    if not convert_result:
        return as_text if fm.wrap_output else payload
    for candidate in ((as_text, payload) if fm.wrap_output else (payload, as_text)):
        try:
            return fm.convert_result(candidate)
        except Exception:  # noqa: BLE001 - try the other shape
            continue
    raise _ToolError(as_text)  # last resort: the teaching text still reaches the model


def _annotate_interpreted(result, notes: list[str]):
    """Echo the canonical spelling back in the result so the model learns it."""
    line = "; ".join(notes)
    if isinstance(result, str):
        stripped = result.lstrip()
        if stripped.startswith("{"):
            try:
                obj = _json.loads(stripped)
            except ValueError:
                obj = None
            if isinstance(obj, dict):
                obj["interpreted"] = notes
                return _json.dumps(obj, indent=2)
        return f"{result}\n\n[interpreted] {line}"
    if isinstance(result, dict):
        return {**result, "interpreted": notes}
    if isinstance(result, (list, tuple)):
        return [*result, f"[interpreted] {line}"]
    return [result, f"[interpreted] {line}"]


def _install_arg_teaching(server) -> None:
    """Wrap ``ToolManager.call_tool`` — the external-MCP dispatch path's own seam.

    NOT "the one seam both dispatch paths cross": the built-in agent
    (``services/agent/agent_turn.py::_bind_tool``) calls tool functions
    directly and never goes through ``ToolManager`` at all. What IS shared is
    the reconciliation logic itself — the synonym tables, name-matching, and
    teaching-payload shape live once in ``services.agent.arg_reconciliation``
    and both this wrapper and ``agent_turn._reconcile_kwargs`` call into it,
    so a fix here (or there) reaches both paths without being reapplied.
    """
    # A stubbed FastMCP (test_mcp_freshness patches the module) has no manager —
    # teaching is a bonus layer, never a hard import dependency.
    manager = getattr(server, "_tool_manager", None)
    if manager is None or getattr(manager, "_chudware_arg_teaching", False):
        return
    original = manager.call_tool

    async def call_tool(name, arguments, context=None, convert_result=False):
        tool = manager.get_tool(name)
        if tool is None:
            return await original(name, arguments, context=context,
                                  convert_result=convert_result)
        meta = _arg_meta(tool)
        notes: list[str] = []
        dropped: list[str] = []
        if meta["varkw"]:
            # The tool owns its dialect — but only if the keys reach it.
            _open_varkw_arg_model(tool)
        elif arguments and not meta["accepted"].issuperset(arguments):
            known, unresolved = {}, []
            for k, v in arguments.items():
                if k in meta["accepted"]:
                    known[k] = v
                else:
                    unresolved.append(k)
            taken = set(known)
            synonyms = _synonyms_for(name)
            still_unknown = []
            for k in unresolved:
                target = _resolve_unknown(k, arguments[k], meta["names"], meta["ann"],
                                          taken, synonyms)
                if target is None:
                    if _drop_descriptive(k, arguments[k], meta["names"], taken, synonyms):
                        # Purely-cosmetic label with no free slot: ignore it
                        # instead of refusing an otherwise-correct call. It goes
                        # in `warnings` here, while the built-in agent path
                        # reports the same drop through `arg_interpretation`;
                        # that asymmetry is deliberate (agent_turn's
                        # _reconcile_kwargs has only its notes channel and a
                        # 3-tuple a dozen callers unpack). Never silent, either way.
                        dropped.append(_dropped_note(k, name))
                        continue
                    still_unknown.append(k)
                else:
                    known[target] = _bind_value(target, meta["ann"].get(target, ""),
                                                arguments[k], tool=name, supplied=k)
                    taken.add(target)
                    notes.append(f"interpreted {k!r} as {target!r}")
            if still_unknown:
                return _emit_payload(
                    tool, _unknown_arg_payload(name, meta["names"], meta["required"],
                                               arguments, still_unknown),
                    convert_result)
            arguments = known

        try:
            result = await original(name, arguments, context=context,
                                    convert_result=convert_result
                                    and not notes and not dropped)
        except _ToolError as exc:
            payload = _validation_payload(tool, meta, arguments, exc)
            if payload is None:
                raise
            return _emit_payload(tool, payload, convert_result)

        if dropped:
            result = _attach_warnings(result, dropped)
        if notes:
            result = _annotate_interpreted(result, notes)
        if (notes or dropped) and convert_result:
            try:
                return tool.fn_metadata.convert_result(result)
            except Exception:  # noqa: BLE001 - never lose a good result over a note
                return tool.fn_metadata.convert_result(await original(
                    name, arguments, context=context, convert_result=False))
        return result

    manager.call_tool = call_tool
    manager._chudware_arg_teaching = True


if _ARG_TEACHING:
    _install_arg_teaching(mcp)


_PROJECT_ROOT_VARS = ("CHUDWARE_PROJECT_SAVE_DIR", "CHUDWARE_PROJECT_DIR", "CHUDWARE_FS_ROOT")


def _default_project_dir_from_cwd() -> None:
    """Use the client's working directory as the project when none is configured.

    Claude Code starts stdio servers with cwd = the user's project (HERC-Rover), but sets
    none of the project variables, so new_part could not persist, render_part(save_path=…)
    and plm_*(".") were refused (HERC rover audit: ~141 persisted:false replies). A cwd
    that is not a project — a drive root, the home folder, this checkout, or the Windows
    system dir that Claude Desktop uses — is never adopted.
    """
    if any((os.environ.get(k) or "").strip() for k in _PROJECT_ROOT_VARS):
        return
    try:
        cwd = os.getcwd()
    except OSError:
        return
    if _project_candidate(cwd):
        _adopt_project_dir(str(cwd))


def _project_candidate(path: str) -> bool:
    """Whether a folder the client started us in, or reported as a root, can be the project.

    A drive root, the home folder, this checkout (or a folder inside it) and the Windows
    system dir are not projects: adopting the checkout autosaved user parts into the
    Chudware git tree (#388, #389). An unwritable folder is an install dir, not a project:
    Claude Desktop on Linux starts its servers in /usr/lib/claude-desktop-unofficial, and
    adopting that made every new_part unpersistable and every relative path resolve into
    the app (TBOT audit, 2026-11-17).
    """
    from pathlib import Path

    from services.mcp import core_bridge as cb

    try:
        folder = Path(path).resolve()
        repo = cb._repo_root().resolve()
        system = Path(os.environ.get("SystemRoot") or r"C:\Windows").resolve()
        home = Path.home().resolve()
    except OSError:
        return False
    return not (folder == Path(folder.anchor) or folder == home or folder == repo
                or repo in folder.parents or folder == system or system in folder.parents
                or not folder.is_dir() or not os.access(folder, os.W_OK)
                or _inside_chudware_checkout(folder))


def _inside_chudware_checkout(folder) -> bool:
    """Whether `folder` is, or lies in, ANY Chudware source checkout, not just this one.

    A session working in a second checkout (~/Desktop/Chudware beside the server's own
    ~/Repositories/CAD) listed it as its first root, and the hand-modelling session's
    project became that checkout instead of its own folder: ops_file and new_part were
    jailed in the wrong tree."""
    for candidate in (folder, *folder.parents):
        if ((candidate / "services" / "mcp" / "server.py").is_file()
                and (candidate / "core" / "CMakeLists.txt").is_file()):
            return True
    return False


def _adopt_project_dir(path: str) -> None:
    os.environ["CHUDWARE_PROJECT_DIR"] = path
    os.environ["CHUDWARE_PROJECT_SAVE_DIR"] = path


_roots_checked = False


async def _default_project_dir_from_roots(server) -> None:
    """Adopt the client's first file:// root that can be a project (_project_candidate) when
    no project root is configured.

    Runs once, on the first tool call: a server the client launched outside the project
    (Claude Desktop's config, shared by its Code sessions) still learns the session's
    folder from the MCP roots the client reports.
    """
    global _roots_checked
    if _roots_checked:
        return
    _roots_checked = True
    from services.mcp import workspace_tools  # noqa: PLC0415

    if workspace_tools.restore_set_project():  # a reloaded worker keeps the session's choice
        return
    if any((os.environ.get(k) or "").strip() for k in _PROJECT_ROOT_VARS):
        return
    from urllib.parse import unquote, urlparse

    try:
        session = server.get_context().session
        caps = session.client_params.capabilities if session.client_params else None
        if caps is None or caps.roots is None:
            return
        roots = (await session.list_roots()).roots
    except Exception:  # noqa: BLE001 — roots are optional; never fail the tool call
        return
    for root in roots:
        uri = urlparse(str(root.uri))
        path = unquote(uri.path) if uri.scheme == "file" else ""
        if os.name == "nt":  # file:///C:/x has the path /C:/x, file://server/share its host apart
            path = f"//{uri.netloc}{path}" if uri.netloc not in ("", "localhost") else path.lstrip("/")
        if path and _project_candidate(path):
            _adopt_project_dir(os.path.normpath(path))
            return


def _client_call_budget_s() -> float:
    """How long one tool call may block before the client gives up, minus headroom.

    Claude Code times a call out after MCP_TOOL_TIMEOUT ms (60 s by default) and inherits
    that variable into this process; blocking waits (wait_job) stop 10 s short of it."""
    try:
        client_s = float(os.environ.get("MCP_TOOL_TIMEOUT", "") or 60000) / 1000.0
    except ValueError:
        client_s = 60.0
    return max(5.0, client_s - 10.0)


# Tools that skip the serial gate: job polls plus every read-class tool (tool_registry's
# risk classifier). Reads already run concurrently under the in-app agent, and each worker
# thread holds its own daemon connection, so only mutations need serializing here. Under
# one gate, a subagent's cad_guide/list_parts/render waited behind another subagent's 45 s
# rebuild (HERC session 2026-11-13: cad_guide p90 54 s, list_parts up to 89 s).
_UNGATED_TOOLS = frozenset({"wait_job", "get_job"})
# Mutations serialize per document (the doc_id they name; "" for calls that name none, such
# as new_part/import_part). The engine already orders edits per document, and the in-app
# agent runs edits on different documents side by side; one process-wide lock made
# subagents building different parts wait on each other (a one-op transform took 86 s).
# Weak: a gate lives exactly as long as some call holds or waits on it.
_DOC_GATES: "WeakValueDictionary[str, threading.Lock]" = WeakValueDictionary()
_DOC_GATES_LOCK = threading.Lock()


def _gate_for(kwargs: dict) -> threading.Lock:
    doc_id = kwargs.get("doc_id")
    key = doc_id if isinstance(doc_id, str) else ""
    with _DOC_GATES_LOCK:
        gate = _DOC_GATES.get(key)
        if gate is None:
            gate = _DOC_GATES[key] = threading.Lock()
        return gate


def _tool_is_gated(name: str) -> bool:
    if name in _UNGATED_TOOLS:
        return False
    from services.mcp import tool_registry
    return tool_registry._risk_of(name) != tool_registry.RISK_READ


def _install_threaded_dispatch(server) -> None:
    """Run every synchronous tool on a worker thread instead of the event loop.

    FastMCP calls a sync tool function inline, ON the event loop. A 60 s import_part then
    stalls the whole stdio session: other calls queue behind it and time out, and the
    client's notifications/cancelled for the timed-out request cannot be processed — under
    Claude Code the server then stopped answering and was dropped ("Connection closed"),
    taking every in-flight call and the hostd connection with it (HERC rover audit,
    2026-11-13: 38 connection drops, each 2-4 s after a request timeout).

    Mutating bodies run one at a time per document (``_gate_for``: the doc_id they name, or
    one shared gate for calls naming none); read-class tools and job polls run beside them
    (``_tool_is_gated``). A call
    cancelled while it waits for the gate never runs — a timed-out mutation must not land
    minutes later behind the client's back. A call cancelled mid-body runs to completion
    (Python threads cannot be interrupted) and keeps the gate until it does.
    """
    import anyio
    from services.mcp import idle_memory

    manager = getattr(server, "_tool_manager", None)
    tools = getattr(manager, "_tools", None)
    if not tools or getattr(manager, "_chudware_threaded", False):
        return
    idle = idle_memory.QuietTimer((
        (idle_memory.TRIM_AFTER_S, idle_memory.return_free_pages),
        (idle_memory.DROP_AFTER_S, idle_memory.drop_geometry)))
    idle.start()

    def wrap(name, fn):
        gated = _tool_is_gated(name)

        @functools.wraps(fn)
        async def run_off_loop(**kwargs):
            await _default_project_dir_from_roots(server)
            abandoned = threading.Event()

            @idle.call()
            def body():
                if not gated:
                    return fn(**kwargs)
                gate = _gate_for(kwargs)  # keep a reference: the registry's is weak
                with gate:
                    if abandoned.is_set():
                        return None  # cancelled while queued: never run it
                    return fn(**kwargs)

            try:
                return await anyio.to_thread.run_sync(body, abandon_on_cancel=True)
            except anyio.get_cancelled_exc_class():
                abandoned.set()
                raise
        return run_off_loop

    for name, tool in tools.items():
        if tool.is_async:
            continue
        tool.fn = wrap(name, tool.fn)
        tool.is_async = True
    manager._chudware_threaded = True


_NATIVE_LOG_MAX_BYTES = 32 * 1024 * 1024
_NATIVE_LOG_CHECK_S = 60.0


def _remove_dead_native_logs(directory: str) -> None:
    """Delete the native logs of MCP servers that are gone."""
    for path in glob.glob(os.path.join(glob.escape(directory), "chudware-mcp-native-*.log")):
        try:
            pid = int(os.path.basename(path)[len("chudware-mcp-native-"):-len(".log")])
            if os.name == "nt":
                from services.windows_process import process_start
                if process_start(pid) is not None:
                    continue
            else:
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    pass
                else:
                    continue
            os.unlink(path)
        except (OSError, ValueError, OverflowError):
            continue


def _cap_native_log(log_fd: int) -> None:
    """Empty the native log once it is too big. fd 1 is never touched: it shares this
    append-mode file, so its next write simply lands at the new end."""
    try:
        if os.fstat(log_fd).st_size > _NATIVE_LOG_MAX_BYTES:
            os.ftruncate(log_fd, 0)
    except OSError:
        pass


def _watch_native_log(log_fd: int) -> None:
    while True:
        time.sleep(_NATIVE_LOG_CHECK_S)
        _cap_native_log(log_fd)


def _install_clean_stdin():
    """Keep the transport's pending pipe read off the Windows standard input handle.

    A native extension loaded by a tool (e.g. SciPy during stress reporting) can
    block on fd 0 until the client sends another request. Give the transport its
    own copy of the pipe and leave native stdin at EOF. Preserve consoles and files.
    """
    if os.name != "nt":
        return None

    import stat

    import anyio

    try:
        if not stat.S_ISFIFO(os.fstat(0).st_mode):
            return None
        with open(os.devnull, "rb") as empty:
            pipe = os.fdopen(os.dup(0), "r", encoding="utf-8", errors="replace")
            try:
                reader = anyio.wrap_file(pipe)
                os.dup2(empty.fileno(), 0)
                sync_std_handle(0)
            except Exception:
                pipe.close()
                raise
            return reader
    except OSError:
        return None  # retain the default transport if redirection isn't available


def _install_clean_stdout():
    """Point the process's native stdout (fd 1) at a log file and return a private handle to
    the REAL stdout pipe for the MCP transport.

    Why: the C++ core (OCCT) prints statistics straight to fd 1 — which is the MCP JSON-RPC
    channel. Those bytes corrupt the protocol, and on a slow-drained pipe a big native write
    can even BLOCK and hang the call ("request timed out"). Redirecting fd 1 to a file once,
    here at startup, makes that impossible without any per-call fd toggling (which would race
    the transport's off-thread response writer). The transport is handed an explicit stream
    bound to the preserved pipe. Returns an ``anyio`` async file, or None if the dup dance
    isn't supported (then we fall back to the default transport).
    """
    try:
        import anyio
        from io import FileIO, TextIOWrapper

        real_fd = os.dup(1)  # the genuine JSON-RPC pipe to the MCP client
        _remove_dead_native_logs(tempfile.gettempdir())
        log_path = os.path.join(tempfile.gettempdir(),
                                f"chudware-mcp-native-{os.getpid()}.log")
        log_fd = os.open(log_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_APPEND
                         | getattr(os, "O_NOFOLLOW", 0), 0o600)
        os.dup2(log_fd, 1)  # fd 1 -> log; sys.stdout follows, so stray prints are harmless too
        sync_std_handle(1)
        real_stream = anyio.wrap_file(TextIOWrapper(FileIO(real_fd, mode="w"), encoding="utf-8"))
        threading.Thread(target=_watch_native_log, args=(log_fd,),
                         name="chudware-native-log-cap", daemon=True).start()
        return real_stream
    except Exception:
        return None


def _warm_core() -> None:
    """Load libchudware.dll up front (in the background) so the FIRST tool call doesn't eat the
    cold load (DLL + OCCT/gmsh deps can take many seconds) inside the client's call timeout."""
    # Recover ECAD sessions from autosave before warming the remaining services.
    # Bound KiCad files are the persistent documents of record.
    try:
        from services.mcp.ecad_common import enable_ecad_autosave, recover_ecad_autosaved
        enable_ecad_autosave()
        recover_ecad_autosaved()
    except Exception:
        pass
    try:
        from services.mcp import core_bridge
        # Only the in-process engine benefits from a warm DLL. In daemon mode (the default)
        # loading it pinned a private copy of the whole engine in every MCP server and
        # kept dist\Chudware\libchudware.dll locked, so restaging failed while any
        # agent session was open (eight servers held it on 2026-11-13).
        if not core_bridge._daemon_mode():
            core_bridge.available()
        # Learn the new ids of documents hostd itself recovered. A private engine starts empty:
        # recover_parts reopens an earlier session's documents when the agent asks.
        try:
            from services.mcp.cad_common import (recover_autosaved, start_periodic_autosave,
                                               sweep_stale_handoff)
            # Prune dead-session handoff fragments FIRST: if the last publisher crashed
            # (atexit never ran), docs.json still advertises its docs and the GUI shows
            # ghost mirror tabs until someone re-merges — which is us, right now.
            sweep_stale_handoff()
            if core_bridge.active_daemon_mode():
                recover_autosaved()
            # Arm the periodic autosave timer AFTER recovery (so we don't re-save stale files).
            start_periodic_autosave()
        except Exception:
            pass
    except Exception:
        pass
    # Install crash-bundle handler AFTER recovery so a crash on first load still
    # writes a useful bundle with the autosave references from this session.
    try:
        from services.mcp import crash_bundle
        crash_bundle.install()
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Terminal persistence sweep — an external client's disconnect IS our turn boundary
# ---------------------------------------------------------------------------
# The in-app agent promotes AI-authored documents to real project files at its turn
# boundary: mission_dispatch.run_linear_role_turn and worker_rpc._agent_admin_turn both
# call cad_common.save_touched_docs(), the ONLY code that writes a doc into
# CHUDWARE_PROJECT_SAVE_DIR rather than a crash-recovery autosave.
#
# This entry point — the standalone external MCP server — had no such boundary, and so
# never called it. An external client (Claude Code / Cowork / Cursor) opened a part, kept
# building, and disconnected; the project file (if any) still held whatever the doc looked
# like at its LAST explicit save, and everything after that existed only in hostd memory
# and in the periodic crash-recovery autosave — a temp directory reachable solely through
# the `recover_parts` tool the now-disconnected client will never call. That is the same
# silent-loss class the in-app agent was explicitly fixed for.
#
# A connection-scoped server's turn boundary is its shutdown, so that is where the sweep
# goes. Every realistic disconnect path is covered:
#   * stdio EOF / main() returning normally   -> the `finally` in main()
#   * SIGTERM / SIGINT / SIGHUP               -> _install_shutdown_savers
#   * anything else that unwinds the process  -> atexit (same function)
#   * parent died without closing our pipes   -> _start_orphan_watchdog, below
# The sweep runs at most once per process: a signal followed by EOF must not save twice.
#
# It is BOUNDED on purpose. save_touched_docs() talks to hostd and may drain a Box mirror
# with a 90 s budget of its own; a shutdown that waits for that is, from the client's side,
# a server that will not die. So the work runs on a worker thread and the caller waits at
# most CHUDWARE_MCP_SHUTDOWN_SAVE_S (default 20 s) before letting the process go. A slow
# save beats lost work; a hung server beats neither.
_SHUTDOWN_SAVE_BUDGET_S: float = float(
    os.environ.get("CHUDWARE_MCP_SHUTDOWN_SAVE_S", "20") or 20)

_SAVE_LOCK = threading.Lock()
_SAVE_STARTED = False
_SAVE_FINISHED = threading.Event()
_SAVE_STATUS: dict = {}
# Set once a caller's budget expires. Later callers on the same shutdown (a signal
# handler that chains into KeyboardInterrupt, then main()'s finally, then atexit) must
# NOT each spend a fresh budget waiting on the same wedged sweep — that is how a 20 s
# bound turns into a minute of "the server will not die".
_SAVE_TIMED_OUT = False


def _run_terminal_save(reason: str) -> None:
    """Worker body: sweep once, publish the status, always set the done event."""
    try:
        from services.mcp.cad_common import save_touched_docs
        status = save_touched_docs() or {}
    except BaseException as exc:  # noqa: BLE001 — a shutdown sweep never raises
        status = {"saved": [], "errors": [f"{type(exc).__name__}: {exc}"]}
    if reason == "stdio_eof":
        # The client closed the connection in order. Every other reason may be a kill the
        # client follows with a restart, which gets its open boards back from the snapshots.
        try:
            from services.ecad.autosave import discard_saved
            discard_saved()
        except Exception as exc:  # noqa: BLE001 — a shutdown sweep never raises
            status.setdefault("warnings", []).append(f"ECAD snapshots kept: {exc}")
    status["reason"] = reason
    _SAVE_STATUS.clear()
    _SAVE_STATUS.update(status)
    _SAVE_FINISHED.set()
    # stderr ONLY: fd 1 is the JSON-RPC channel (see _install_clean_stdout).
    saved = status.get("saved") or []
    failure = status.get("persistence_failure")
    if saved or failure or status.get("errors") or status.get("warnings"):
        print(f"[services.mcp] terminal save ({reason}): "
              f"saved={[s.get('path') for s in saved]} "
              f"errors={status.get('errors') or []} warnings={status.get('warnings') or []} "
              f"failure={failure}",
              file=sys.stderr, flush=True)


def terminal_save(reason: str, budget_s: float | None = None) -> dict:
    """Persist this connection's unsaved AI-authored documents. Runs at most once.

    Returns the ``save_touched_docs()`` status, or ``{"reason": ..., "timeout": True}``
    when the sweep did not finish inside the budget. Never raises and never blocks
    longer than *budget_s* — every caller is a shutdown path, including a signal
    handler and the orphan watchdog's last act before ``os._exit``.

    The sweep considers only documents touched by the standalone connection's scope;
    crash recovery is handled independently by hostd.
    """
    global _SAVE_STARTED, _SAVE_TIMED_OUT
    with _SAVE_LOCK:
        first = not _SAVE_STARTED
        _SAVE_STARTED = True
    if first:
        threading.Thread(target=_run_terminal_save, args=(reason,),
                         name="chudware-terminal-save", daemon=True).start()
    if _SAVE_TIMED_OUT:
        return {"reason": reason, "timeout": True}
    if not _SAVE_FINISHED.wait(
            _SHUTDOWN_SAVE_BUDGET_S if budget_s is None else budget_s):
        _SAVE_TIMED_OUT = True
        print(f"[services.mcp] terminal save ({reason}) exceeded its "
              "CHUDWARE_MCP_SHUTDOWN_SAVE_S budget — exiting anyway",
              file=sys.stderr, flush=True)
        return {"reason": reason, "timeout": True}
    return dict(_SAVE_STATUS)


def _install_shutdown_savers() -> None:
    """Arm the atexit + signal terminal sweeps. Called from main(), on the main thread.

    Signal handlers CHAIN: the previous handler still runs (SIGINT's default is
    ``signal.default_int_handler``, so Ctrl-C still raises KeyboardInterrupt and anyio
    still unwinds normally), and a non-callable previous handler (SIG_DFL/SIG_IGN) is
    restored and re-raised so the process still dies with the right disposition. The
    save itself happens on the worker thread, so the handler only waits.
    """
    atexit.register(terminal_save, "atexit")
    if threading.current_thread() is not threading.main_thread():
        return  # only the main thread may install signal handlers
    for name in ("SIGTERM", "SIGINT", "SIGHUP"):
        sig = getattr(signal, name, None)
        if sig is None:
            continue  # not on this platform (SIGHUP on Windows)
        try:
            previous = signal.getsignal(sig)
        except (OSError, ValueError):
            continue

        def _saver(signum, frame, _sig=sig, _prev=previous, _name=name):
            terminal_save(f"signal:{_name}")
            if callable(_prev):
                _prev(signum, frame)
                return
            signal.signal(_sig, signal.SIG_DFL)
            os.kill(os.getpid(), signum)

        try:
            signal.signal(sig, _saver)
        except (OSError, ValueError):
            continue  # handler install refused (embedded/non-main interpreter)


def _start_orphan_watchdog() -> None:
    """Save, then exit, when the client that spawned us is gone.

    stdio MCP servers are children of their client (Claude Desktop/Code, Cursor,
    the GUI copilot). When that parent dies without closing our pipes cleanly —
    crash, SIGKILL, session teardown bugs — this process used to linger forever,
    holding a live connection into chudware-hostd: the daemon never idle-exited,
    its docs never GC'd, and orphaned bridges piled up one per dead session
    (observed: 5 on one box). The parent can't be relied on to clean us up, so
    we watch it ourselves. POSIX reparents the child to init/a subreaper.
    Windows retains the original parent PID, so check its creation time to
    distinguish PID reuse. Opt out with CHUDWARE_ORPHAN_WATCHDOG=0.

    ``os._exit(0)`` is kept — it is the whole point of the watchdog that nothing,
    including a wedged transport or a stuck atexit handler, can stop us from going
    away. But it bypasses atexit entirely, which is why it used to be the one exit
    path that guaranteed the client's work was never persisted. So it is no longer
    the FIRST thing we do: we run the bounded terminal sweep, then hard-exit
    regardless of whether the sweep finished. A save that hangs still exits."""
    if os.environ.get("CHUDWARE_ORPHAN_WATCHDOG") == "0":
        return
    parent = os.getppid()
    if parent <= 1:
        return  # already init-parented (launched by a supervisor) — no signal to watch
    if os.name == "nt":
        from services.windows_process import process_start
        try:
            started = process_start(parent)
        except OSError:
            return  # Cannot attest this parent. Rely on transport disconnect.

        def parent_gone() -> bool:
            try:
                return started is None or process_start(parent) != started
            except OSError:
                return False  # A failed query isn't evidence of an exit.
    else:
        def parent_gone() -> bool:
            return os.getppid() != parent

    def _watch() -> None:
        while True:
            time.sleep(15.0)
            if parent_gone():
                print("[services.mcp] parent client died — saving, then exiting "
                      "orphan bridge", file=sys.stderr, flush=True)
                terminal_save("orphan_watchdog")
                _exit_now_after_engine_drain()

    threading.Thread(target=_watch, name="chudware-orphan-watchdog", daemon=True).start()


def _exit_now_after_engine_drain() -> None:
    """Exit at once, after at most a short wait for an in-process engine's write-backs.

    ``os._exit`` still unloads the engine on Windows, and its static destructors wait
    for any write-back that exit has already ended, so a drain that does not finish
    in time ends the process without them.
    """
    from services.mcp import core_bridge

    if core_bridge.drain_in_process_tasks_within(20.0) or os.name != "nt":
        os._exit(0)
    import ctypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetCurrentProcess.restype = ctypes.c_void_p
    kernel32.TerminateProcess.argtypes = [ctypes.c_void_p, ctypes.c_uint]
    kernel32.TerminateProcess(kernel32.GetCurrentProcess(), 0)
    os._exit(0)


def main() -> None:
    _reexec_with_fast_malloc()  # fast-allocator preload (best-effort, before any core alloc)
    from services.mcp import idle_memory
    idle_memory.limit_free_heap()
    from services.paths import use_private_temp_folder
    use_private_temp_folder()
    # Arm the sweeps AFTER the possible re-exec (execve does not run atexit handlers)
    # and BEFORE anything can build geometry.
    _install_shutdown_savers()
    _start_orphan_watchdog()  # a dead client must never leave a zombie bridge pinning hostd
    real_stream = _install_clean_stdout()
    real_input = _install_clean_stdin()
    _install_threaded_dispatch(mcp)  # keep the event loop free for cancels/pings
    os.environ.setdefault("CHUDWARE_MCP_CALL_BUDGET_S", str(_client_call_budget_s()))
    _default_project_dir_from_cwd()
    # Warm the core only AFTER fd 1 is redirected, so its load-time prints land in the log,
    # never on the protocol pipe.
    threading.Thread(target=_warm_core, name="chudware-warm", daemon=True).start()

    try:
        if real_stream is None and real_input is None:
            mcp.run()  # fallback (fd redirect unsupported) — stdio transport on sys.stdout
            return

        import anyio
        from mcp.server.stdio import stdio_server

        async def _serve() -> None:
            async with stdio_server(stdin=real_input, stdout=real_stream) as (read_stream, write_stream):
                await mcp._mcp_server.run(
                    read_stream, write_stream,
                    mcp._mcp_server.create_initialization_options(),
                )

        anyio.run(_serve)
    finally:
        # The client closing our pipes (stdio EOF) lands here, as does any exception
        # that unwinds the transport. atexit would catch it too, but sweeping on the
        # normal path keeps persistence inside the server's own shutdown instead of
        # depending on interpreter-teardown ordering.
        terminal_save("stdio_eof")


if __name__ == "__main__":
    from services.net import tls

    tls.install()
    main()
