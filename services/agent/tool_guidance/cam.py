"""tool_guidance.cam — curated options for the cam tool family."""
from __future__ import annotations

from typing import Any

ENTRIES: dict[str, dict[str, Any]] = {
    # ------------------------------------------------------------------ job lifecycle
    "cam_new_job": {
        "prompt_note": (
            "Entry point of every CAM workflow — call first; all siblings "
            "act on the job it makes current. Then cam_add_tool/setup/op."
        ),
    },
    "cam_job_tree": {
        "prompt_note": (
            "Cheap state read — use it to recover setup_id / op_id / tool "
            "numbers after context loss instead of re-creating the job."
        ),
    },
    "cam_undo": {
        "prompt_note": (
            "Reverts the last job edit (ops, tools, setups, stock) — not "
            "toolpath generation. Prefer cam_update_operation to fix a bad "
            "param."
        ),
    },
    "cam_redo": {
        "prompt_note": (
            "Re-applies the last undone edit — only meaningful right after "
            "cam_undo."
        ),
    },
    # ------------------------------------------------------------------ tools / stock / setup
    "cam_add_tool": {
        "prompt_note": (
            "Define tools before ops — cam_add_operation references them by "
            "tool_number, and reusing a number replaces. cam_tool_types lists "
            "valid types."
        ),
    },
    "cam_library_search": {
        "prompt_note": (
            "Search the machining library before cam_add_tool — standard tools, "
            "inserts, 2D heads, holders and op templates; filter by kind/type/"
            "diameter/material."
        ),
    },
    "cam_library_get": {
        "prompt_note": (
            "Full record of one library entry (insert ISO fields, consumables, "
            "cutting data) — read it before applying an unfamiliar entry."
        ),
    },
    "cam_library_apply": {
        "prompt_note": (
            "Copies a library tool/holder/machine/template into the current job; "
            "templates need a setup and take cam_extract geometry via operation=."
        ),
    },
    "cam_library_save": {
        "prompt_note": (
            "Stores a user tool/holder/template/machine for later jobs; only "
            "save geometry the user gave or confirmed."
        ),
    },
    "cam_library_delete": {
        "prompt_note": (
            "Removes a user library entry; starter and builtin entries are "
            "read-only."
        ),
    },
    "cam_library_import": {
        "prompt_note": (
            "Brings in Fusion 360 / LinuxCNC .tbl / FreeCAD libraries — use "
            "save=False to preview and report its warnings to the user."
        ),
    },
    "cam_library_export": {
        "prompt_note": (
            "Writes library tools for Fusion 360, LinuxCNC or FreeCAD; tools a "
            "format cannot carry come back in warnings."
        ),
    },
    "cam_add_setup": {
        "prompt_note": (
            "Needs an active job — cam_new_job first. Stock defaults to a bbox "
            "box-offset; pass cam_extract(kind='stock') output for tighter "
            "stock."
        ),
    },
    "cam_set_stock": {
        "prompt_note": (
            "from_sim chains setups: cam_simulate setup 1, then reuse its "
            "remaining stock as setup 2's stock for a flip/second-side op."
        ),
    },
    # ------------------------------------------------------------------ operations
    "cam_add_operation": {
        "prompt_note": (
            "Get geometry from cam_extract first; omit rpm/feed in params to "
            "auto-resolve from material+tool. Call cam_generate after adding "
            "ops."
        ),
    },
    "cam_update_operation": {
        "prompt_note": (
            "Merge-patch — only the keys you pass change. Edits do not "
            "regenerate toolpaths; call cam_generate afterwards."
        ),
    },
    "cam_remove_operation": {
        "prompt_note": (
            "Undoable via cam_undo. Check cam_job_tree for current op_ids "
            "before removing."
        ),
    },
    # ------------------------------------------------------------------ extraction
    "cam_extract": {
        "prompt_note": (
            "Reads the CURRENT part (build/open one first) unless path= is "
            "given. kind='holes' feeds drill geometry, 'pockets' feeds "
            "pocket2d/adaptive2d (z = floor = heights.bottom), 'stock' feeds "
            "cam_add_setup."
        ),
        "timeout_s": 180,
    },
    # ------------------------------------------------------------------ sheet metal
    "cam_sheet_metal": {
        "prompt_note": (
            "For a SHEET-METAL part on a laser/plasma/waterjet: develops the flat "
            "pattern and adds the cutting setup to the current job, then "
            "cam_generate -> cam_post. Bends are not cut; plan them with "
            "cam_bend_plan."
        ),
        "timeout_s": 300,
    },
    "cam_bend_plan": {
        "prompt_note": (
            "Press-brake order, back gauge and tonnage for the current sheet-metal "
            "part. Report every `refused` bend and its reason; a refusal means "
            "other tooling, never a skipped bend."
        ),
        "timeout_s": 300,
    },
    # ------------------------------------------------------------------ generate / sim / post
    "cam_generate": {
        "prompt_note": (
            "Needs a setup with stock first (cam_add_setup, cam_set_stock). Run after "
            "all ops are added, before cam_simulate/cam_post — its "
            "warnings (e.g. tool too large for a pocket) beat simulation "
            "failures."
        ),
        "timeout_s": 300,
    },
    "cam_simulate": {
        "prompt_note": (
            "Needs a current part for gouge comparison; inspect gouge_evaluated and "
            "gouge_reason before treating zero gouges as evidence. The comparison is a "
            "top-down heightfield, not a full 3D collision check. Generate toolpaths first; "
            "smaller resolution is finer/slower. check_holder needs holder geometry."
        ),
        "timeout_s": 600,
    },
    "cam_post": {
        "prompt_note": (
            "Final step once cam_simulate is clean; verify the output with "
            "cam_audit before shipping it to a machine."
        ),
        "timeout_s": 180,
    },
    "cam_audit": {
        "prompt_note": (
            "Deterministic G-code verify — run after cam_post before "
            "shipping; ok=false means errors, but review warnings too. Works "
            "job-free via gcode=."
        ),
        "timeout_s": 180,
    },
    "cam_setup_sheet": {
        "prompt_note": (
            "Operator-facing summary for the machine floor — needs generated "
            "toolpaths (cam_generate first) for cut lengths and times."
        ),
    },
    "cam_nest": {
        "prompt_note": (
            "Nest flat parts on laser/plasma/waterjet sheets before cut2d; "
            "spacing must cover the kerf. add_cut_ops=True adds one cut2d op "
            "per sheet instead of echoing every contour."
        ),
    },
    # ------------------------------------------------------------------ persistence
    "cam_save": {
        "prompt_note": (
            "Persists the job tree (not G-code) to .cam+; reopen with "
            "cam_open, review changes later with cam_job_diff."
        ),
    },
    "cam_open": {
        "prompt_note": (
            "Replaces the active job — cam_save any unsaved work first."
        ),
    },
    "cam_job_diff": {
        "prompt_note": (
            "Run before cam_save to review what changed since the last save, "
            "or to sanity-check a hand-edited .cam+ against the live job."
        ),
    },
    # ------------------------------------------------------------------ reference data
    "cam_post_dialects": {
        "prompt_note": (
            "Static list — one call suffices. Pick the dialect at "
            "cam_new_job(post=...) or override it at cam_post."
        ),
    },
    "cam_materials": {
        "prompt_note": (
            "Valid material ids for cam_add_setup and feeds_speeds; the "
            "CuttingDB group ids are what the feeds/speeds priors key on."
        ),
    },
    "cam_op_types": {
        "prompt_note": (
            "Valid type strings for cam_add_operation; the op type decides "
            "which geometry key (regions/contours/points/profile/mesh) it "
            "needs."
        ),
    },
    "cam_tool_types": {
        "prompt_note": (
            "Valid type strings for cam_add_tool, each with the cutting-data "
            "class that feeds/speeds auto-resolution uses."
        ),
    },
    # ------------------------------------------------------------------ feeds/speeds calc
    "cam_check_feeds_envelope": {
        "prompt_note": (
            "Range-checks caller-pinned rpm/feed/stepdown against the table "
            "envelope; use feeds_speeds when you want the envelope itself."
        ),
    },
    "feeds_speeds": {
        "prompt_note": (
            "Look up the envelope before pinning params in cam_add_operation; "
            "pass machine= to clamp to a real machine's rpm/feed limits."
        ),
    },
    "tap_drill": {
        "prompt_note": (
            "Quick drill size for a thread string; feeds_speeds(thread=...) "
            "returns the same value alongside cutting data."
        ),
    },
    # ------------------------------------------------------------------ additive (3D print)
    "slice_part": {
        "prompt_note": (
            "Before slicing, load cad_skill(name='design-for-manufacturability') "
            "for the complete printing and media safety rules. "
            "The only way to make G-code: never download a slicer or hand-write "
            ".ini keys. Run dfm_check and fix fails first; report print_ready and "
            "gcode_check issues honestly. For copies=N (N>1) or parts=[{doc_id|path, "
            "copies}], check plate.objects and split jobs that cannot fit. "
            "complete_individual_objects=True "
            "prints them one at a time (clearance-spaced, height-ordered; refusals name "
            "the objects that break it)."
        ),
    },
    "optimize_print_orientation": {
        "prompt_note": (
            "Measured ranking (support, time, tip risk, bed fit). Pass "
            "strength_dir for loaded parts and preserve_faces for cosmetic or "
            "precision faces; slice_part(orientation='auto') uses the same scorer."
        ),
    },
    "verify_gcode": {
        "prompt_note": (
            "Run on any G-code before it goes to a printer (slice_part already "
            "does); floating_extrusion fails mean mid-air plastic — reorient, "
            "enable supports, or redesign, never ship it."
        ),
    },
    "list_print_profiles": {
        "prompt_note": (
            "Resolve the user's printer words to a vendor preset and see layer "
            "heights/filaments; pin names via slice_part print_preset/filament_preset."
        ),
    },
    "slicer_status": {
        "prompt_note": (
            "If no slicer is installed, give the user the returned install "
            "command (Linux: per-user flatpak) instead of improvising one."
        ),
    },
    "print_media_inventory": {
        "prompt_note": (
            "First load cad_skill(name='design-for-manufacturability') for safe media delivery. "
            "Read-only; call it the moment a USB/SD delivery is asked for, and again after "
            "publishing. Compare its printable rows with the complete job set; the printer "
            "shows no timestamps, so never pick 'current' by mtime. Pass inventory_token to "
            "publish_print_media."
        ),
    },
    "publish_print_media": {
        "prompt_note": (
            "First load cad_skill(name='design-for-manufacturability') for safe media delivery. "
            "The only way G-code goes onto printer media — never cp/fs_write it there. "
            "jobs = the COMPLETE project set of print_ready slice_part manifests; a job that "
            "is not print_ready goes on only when the user explicitly says to put it there "
            "anyway: pass that job's user_override=<their words> and report its failed "
            "checks — never refuse that instruction or hand-copy instead. "
            "media_idle=True only after the user confirms no printer is using the media. "
            "Default to raw files at drive root; layout='project' permits ONE top-level "
            "project folder, never nested delivery trees or CAD/review packets. "
            "Delete deprecated G-code, never archive it; keep only temporary rollback staging. "
            "Report returned filenames and unmanaged printables left; never call the media "
            "clean while they remain."
        ),
    },
}
