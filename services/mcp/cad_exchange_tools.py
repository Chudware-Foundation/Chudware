"""CAD import/export + standard-parts MCP tools (split out of cad_tools.py): export_part, import_part, list_standard_parts, make_standard_part."""
from __future__ import annotations

from mcp.server.fastmcp import FastMCP  # noqa: F401 — register signature
from typing import Optional
import copy
import os
import re
import tempfile
import zipfile
from services.agent.request_context import root_value

from .cad_common import (
    CoreError,
    forget_scratch_doc,
    mark_scratch_doc,
    open_drawings,
    _CUR,
    _autosave,
    _default_deliverable_path,
    _doc,
    _doc_revision,
    _dumps,
    _err,
    _note_session_saved,
    note_explicit_save,
    _part_has_mesh_references,
    _publish_current,
    _solve_sync_or_handoff,
    note_drawing_file_written,
    _sanitize_output_path,
    placement_warnings,
    resolve_agent_path,
    resolve_export_format,
    cb,
)

_PART_FORMATS = ("step", "step+", "draw+", "stl", "3mf", "iges", "brep", "obj", "ply", "gltf",
                 "glb", "3dm", "dxf", "dwg", "sat", "scad", "nx")

# A recognized rebuild of a natively imported SolidWorks part replaces the exact body only when
# it reproduces the source solid (Recon's match_pct = common volume / max volume, in %).
_RECOGNIZED_MATCH_PCT = 99.9
# Recognition on the way in gives up trying batches after this long, so an import never waits
# minutes on a part no pass explains; reverse_engineer itself has no such limit.
_RECOGNIZE_BUDGET_S = 60.0


def _recover_native_features(payload: dict, ref_doc: str, path: str,
                             com_reason: Optional[str]) -> dict:
    """Recon feature recognition over an exact native SolidWorks or NX import (no CAD needed).

    The exact import stays the reference. A rebuild that matches it becomes current
    (feature_resolved=True); a partial one is reported under ``feature_recovery`` so the
    caller can inspect or finish it, never silently swapped in."""
    from services.mcp.reveng_common import _call_reverse_engineer  # noqa: PLC0415
    stem = os.path.splitext(os.path.basename(path))[0]
    # The exact import keeps the file's name; a trailing-digit stem would otherwise be
    # renumbered by the engine's unique document naming.
    from services.mcp import recon_nx_hints  # noqa: PLC0415
    try:
        cards = cb.call("doc_query", {"doc_id": ref_doc, "query": {"of": "face"}}).get(
            "matches") or []
    except CoreError:
        cards = []
    bodies = {c.get("body") for c in cards if c.get("body") is not None}
    if len(bodies) > 1:
        # one rebuilt solid cannot stand in for several: the exact bodies stay
        _publish_current(ref_doc)
        return {**payload, "feature_resolved": False, "feature_recovery": {
            "ok": False, "ref_doc_id": ref_doc,
            "error": f"{len(bodies)} solid bodies: feature recognition rebuilds single-body "
                     "parts; the exact bodies stay current"}}
    native = recon_nx_hints.load((payload.get("nx_source") or {}).get("feature_hints"))
    res = _call_reverse_engineer(ref_doc, name=f"{stem}-features", native_hints=native,
                                 budget_s=_RECOGNIZE_BUDGET_S)
    rec = {"ok": bool(res.get("ok")), "ref_doc_id": ref_doc}
    for k in ("doc_id", "match_pct", "features", "rejected", "unexplained", "notes", "error"):
        if k in res:
            rec[k] = res[k]
    if com_reason:
        rec["solidworks_com"] = com_reason
    out = {**payload, "feature_recovery": rec}
    match = res.get("match_pct")
    rebuilt = res.get("doc_id")
    if res.get("ok") and rebuilt and isinstance(match, (int, float)) \
            and match >= _RECOGNIZED_MATCH_PCT:
        _CUR["doc_id"] = rebuilt
        _publish_current(rebuilt)
        out.update({"doc_id": rebuilt, "feature_resolved": True,
                    "feature_source": "recognized"})
    else:
        _publish_current(ref_doc)
        out["feature_resolved"] = False
    return out


def _resolve_native_tree(payload: dict, ref_doc: str, path: str) -> tuple[Optional[dict], str]:
    """Rebuild a SolidWorks part's own feature tree, read from the file (no SolidWorks), over
    its exact native import. Returns (reply, "") when the rebuild has the exact body's volume,
    else (None, why not)."""
    from services.sw_import.sw_translate import resolve_native  # noqa: PLC0415
    prov = (payload.get("solidworks_source") or {}).get("feature_provenance")
    try:
        plan = resolve_native(path, prov)
    except Exception as e:  # noqa: BLE001 — an unreadable tree falls back to recognition
        return None, f"SolidWorks feature tree unreadable: {e}"
    if plan["blocking"]:
        names = ", ".join(f"{b['sw_name']} ({b['reason']})" for b in plan["blocking"][:3])
        return None, (f"{len(plan['blocking'])} SolidWorks feature(s) not rebuilt yet: {names}")
    try:
        vol = cb.call("eval_mass", {"doc_id": ref_doc, "density_g_cm3": 1.0}).get("volume_mm3")
    except CoreError:
        vol = None
    if not vol:
        return None, "could not measure the exact body to check the rebuilt feature tree"
    ops, degraded = plan["ops"], list(plan["degraded"])
    # The exact body comes through STEP, where a face can come back bounded on the wrong side
    # of a closed surface; the volumes SolidWorks saved with the part vouch for a rebuild too.
    saved = [m["volume_mm3"] for m in ((payload.get("solidworks_source") or {}).get("saved")
                                       or {}).get("mass") or [] if m.get("volume_mm3")]
    if any("sw_local_body" in op for op in ops):
        ops, why = _fill_imported(ops, ref_doc, prov)
        if why:
            return None, why
    # A feature that left no face of its own was either suppressed or had its faces replaced by
    # later ones: it is rebuilt, and suppressed if the part comes out wrong with it.
    ops = copy.deepcopy(ops)
    optional = [(op, t) for op in ops if (t := op.pop("sw_optional", None))]
    stuck: list = []
    first_why = None    # a retry's failure is reported as the tree's own first one
    while True:
        d = cb.call("doc_new", {"name": plan["name"]}).get("doc_id")
        failed: list = []
        why = _rebuild_mismatch(d, ops, vol, failed, saved)
        if not why:
            break
        first_why = first_why or why
        cb.call("doc_close", {"doc_id": d})
        if optional:
            for op, sw_type in optional:
                op["feature"]["params"]["suppressed"] = True
                degraded.append({"sw_name": op["feature"].get("name"), "sw_type": sw_type,
                                 "reason": "it left no face in the part, so it is taken as "
                                           "suppressed"})
            optional = []
            continue
        # A sketch whose read relations conflict in the solver: its geometry is exact from its
        # coordinates, so it is rebuilt once more without them (reported as degraded).
        if stuck:
            return None, f"SolidWorks feature rebuild rejected: {first_why}"
        stuck = [fid for fid, err in failed if re.fullmatch(r"f\d+", str(fid))
                 and "sketch did not converge" in (err or "")]
        if not stuck:
            return None, f"SolidWorks feature rebuild rejected: {first_why}"
        for fid in stuck:
            feat = ops[int(fid[1:]) - 1]["feature"]
            feat["params"]["constraints"] = []
            degraded.append({"sw_name": feat.get("name"), "sw_type": "ProfileFeature",
                             "reason": "its sketch relations conflicted in Chudware's solver, "
                                       "so it is rebuilt from its exact coordinates without them"})
    _CUR["doc_id"] = d
    _publish_current(d)
    return {**payload, "doc_id": d, "ref_doc_id": ref_doc, "feature_resolved": True,
            "feature_source": "solidworks_tree", "feature_count": plan["feature_count"],
            "degraded": degraded, "volume_mm3": vol}, ""


def _fill_imported(ops: list, ref_doc: str, prov) -> tuple[list, str]:
    """The bodies of a tree's Imported features (ops marked ``sw_local_body``): one still whole
    in the part is the exact import itself; one a later feature used up is imported from its own
    STEP, which the body provenance keeps. Returns (ops, "") or ([], why not)."""
    from services.sw_import.sw_native import load_provenance  # noqa: PLC0415
    local = (load_provenance(prov) or {}).get("local_bodies") or []
    out = []
    for op in ops:
        if "sw_local_body" not in op:
            out.append(op)
            continue
        op = copy.deepcopy(op)
        k, whole = op.pop("sw_local_body"), op.pop("sw_in_part")
        src, tmp = ref_doc, None
        if not whole:
            step = local[k].get("step") if k < len(local) else None
            if not step:
                return [], f"the imported body {op['feature']['name']} has no geometry of its own"
            fd, tmp = tempfile.mkstemp(suffix=".step")
            with os.fdopen(fd, "w", encoding="utf-8", newline="") as fh:
                fh.write(step)
        try:
            if tmp:
                src = cb.call("import_file", {"path": tmp}).get("doc_id")
            feats = (cb.call("doc_tree", {"doc_id": src}).get("tree") or {}).get("features") or []
        except CoreError as e:
            return [], f"the imported body {op['feature']['name']} could not be read: {e}"
        finally:
            if tmp:
                if src != ref_doc:
                    cb.call("doc_close", {"doc_id": src})
                os.unlink(tmp)
        bodies = [f for f in feats if f.get("type") == "import"]
        if len(bodies) != 1 or len(feats) != 1:
            return [], f"the imported body {op['feature']['name']} is not one plain import"
        op["feature"]["params"] = {**bodies[0].get("params", {}),
                                   "original_name": op["feature"]["name"]}
        out.append(op)
    return out, ""


def _feature_edge_points(doc_id: str):
    """doc_feature_edges `mid` points of a fillet/chamfer's edges; [] if any element misses."""
    def points(fid: str) -> list:
        try:
            r = cb.call("doc_feature_edges", {"doc_id": doc_id, "feature_id": fid})
        except CoreError:
            return []
        out = []
        for row in r.get("refs") or []:
            if row.get("error"):
                return []
            for e in row.get("edges") or []:
                poly = e.get("points") or []
                p = e.get("mid") or (poly[len(poly) // 2] if poly else None)
                if p is None:
                    return []
                out.append(p)
        return out
    return points


def _sketch_frames(doc_id: str):
    """The engine's resolved frame of a sketch (doc_sketch_regions plane_frame), or None."""
    from services.sw_export.plan import frame_from_matrix  # noqa: PLC0415

    def frame(fid: str):
        try:
            r = cb.call("doc_sketch_regions", {"doc_id": doc_id, "sketch": fid})
        except CoreError:
            return None
        return frame_from_matrix(r.get("plane_frame"))
    return frame


def _solidworks_export_assembly(d: str, tree: dict, path: Optional[str], method: str) -> dict:
    """An assembly -> a folder of SolidWorks macros (and, with SolidWorks here, the .SLDASM
    and every part). See services/sw_export/assembly.py."""
    from services.formats.formats_solidworks import solidworks_available  # noqa: PLC0415
    from services.mcp.cad_asm_tools import open_component_part  # noqa: PLC0415
    from services.sw_export.assembly import AssemblyExport, run_all  # noqa: PLC0415
    from services.sw_export.com_build import run_macro, verify  # noqa: PLC0415

    if method == "auto":
        method = "com" if solidworks_available() else "macro"
    out = (_sanitize_output_path(os.path.expanduser(path)) if path
           else _default_deliverable_path(d, ".SLDASM"))
    out = os.path.splitext(out)[0] + ".SLDASM"
    out_dir, stem = os.path.dirname(os.path.abspath(out)), os.path.splitext(os.path.basename(out))[0]
    os.makedirs(out_dir, exist_ok=True)
    asm_path = ""
    for row in (cb.call("doc_list", {}) or {}).get("docs", []):
        if isinstance(row, dict) and row.get("doc_id") == d and isinstance(row.get("path"), str):
            asm_path = row["path"]
    job = AssemblyExport(cb.call, open_component_part, _feature_edge_points, out_dir,
                         sketch_frames=_sketch_frames)
    top = job.export(d, asm_path, stem)
    summary = {"doc_id": d, "method": method, "path": out, "folder": out_dir,
               "macro": os.path.join(out_dir, top.macro), "components": top.note["components"],
               "files": len(job.order),
               **({"skipped_components": job.skipped} if job.skipped else {}),
               **({"warnings": job.warnings} if job.warnings else {}),
               "degraded": ["Chudware mates are not re-created as SolidWorks mates: every "
                            "component is placed at its Chudware position and fixed there"]}
    plan_rows = [{"file": s.file, "kind": s.kind, **{k: v for k, v in s.note.items()
                                                     if k != "degraded"}}
                 for s in job.order if s.kind != "assembly"]
    if method == "macro":
        return {"ok": True, **summary, "parts": plan_rows, "verified": None,
                "next_step": f"Share the whole folder. In SolidWorks run {top.macro} (Tools > "
                             "Macro > Run): it builds every part and sub-assembly in that "
                             f"SolidWorks version, then saves {stem}.SLDASM and reports whether "
                             "it matches Chudware's assembly."}
    rows = run_all(job.order, out_dir, run_macro, verify)
    top_row = rows[-1]
    parts = rows[:-1]
    return {**summary, "ok": all(r.get("ok") for r in rows),
            "verified": top_row.get("verified"),
            **{k: top_row[k] for k in ("checks", "volume_rel_error", "com_error_mm",
                                       "inertia_rel_error", "error", "skipped")
               if k in top_row},
            "parts": parts,
            "fidelity_counts": {f: sum(1 for r in parts if r.get("fidelity") == f)
                                for f in {r.get("fidelity") for r in parts}}}


def _solidworks_export(d: str, path: Optional[str], method: str,
                       allow_body_fallback: bool) -> dict:
    from services.formats.formats_solidworks import solidworks_available  # noqa: PLC0415
    from services.sw_export.plan import build_plan  # noqa: PLC0415
    from services.sw_import.sw_feature_import import SolidWorksUnavailable  # noqa: PLC0415

    method = (method or "auto").lower()
    if method not in ("auto", "com", "macro"):
        raise ValueError("method must be 'auto', 'com' or 'macro'")
    tree = cb.call("doc_tree", {"doc_id": d}).get("tree") or {}
    if tree.get("schema") == "aicad.asm/1":
        return _solidworks_export_assembly(d, tree, path, method)
    if tree.get("schema") != "aicad.part/1":
        raise ValueError("SolidWorks export takes a part or assembly document")
    name = str(tree.get("name") or "Part")
    try:
        # Uniform density: SolidWorks measures the bare geometry (no Chudware materials).
        expected = cb.call("eval_mass", {"doc_id": d, "density_g_cm3": 1.0})
    except CoreError:
        expected = None
    plan = build_plan(tree.get("features") or [], name=name,
                      edge_points=_feature_edge_points(d), expected=expected,
                      sketch_frame=_sketch_frames(d)).as_dict()
    if method == "auto":
        method = "com" if solidworks_available() else "macro"
    ext = ".swb" if method == "macro" else ".SLDPRT"
    out = (_sanitize_output_path(os.path.expanduser(path)) if path
           else _default_deliverable_path(d, ext))
    if not out.lower().endswith(ext.lower()):
        out = os.path.splitext(out)[0] + ext
    summary = {"doc_id": d, "method": method, "path": out, "steps": len(plan["steps"]),
               "unsupported": plan["unsupported"], "degraded": plan["degraded"]}
    if plan["unsupported"] and not allow_body_fallback:
        return {"ok": False, **summary,
                "error": f"{len(plan['unsupported'])} feature(s) cannot be rebuilt as "
                         "SolidWorks features yet",
                "hint": "allow_body_fallback=True sends the exact solid as one imported "
                        "SolidWorks body instead (no feature tree)."}
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    stem = os.path.splitext(os.path.basename(out))[0]
    body_only = bool(plan["unsupported"])
    try:
        if body_only:
            step = os.path.splitext(out)[0] + ".step"
            cb.call("export_file", {"doc_id": d, "path": step, "format": "step"})
            summary["fidelity"] = "imported_body"
            summary["step"] = step
            why = "; ".join(f"{u['type']} {u.get('name') or u['id']}: {u['reason']}"
                            for u in plan["unsupported"][:3])
            if method == "macro":
                from services.sw_export.macro import write_body_macro  # noqa: PLC0415
                return {"ok": True, **summary,
                        "path": write_body_macro(name, step, out, expected=plan["expected"],
                                                 reason=why)}
            from services.sw_export.com_build import import_body  # noqa: PLC0415
            return {**summary, **import_body(step, out, expected=plan["expected"], reason=why)}
        summary["fidelity"] = "feature_tree"
        if method == "macro":
            from services.sw_export.macro import write_macro  # noqa: PLC0415
            return {"ok": True, **summary, "path": write_macro(plan, out),
                    "verified": None,
                    "next_step": "Run the macro in SolidWorks (Tools > Macro > Run). It saves "
                                 f"{stem}.SLDPRT beside itself, in that SolidWorks version, "
                                 "and reports whether it matches Chudware's part (volume, "
                                 "centre of mass, body count, inertia)."}
        from services.sw_export.com_build import build  # noqa: PLC0415
        return {**summary, **build(plan, out)}
    except SolidWorksUnavailable as e:
        return {"ok": False, **summary, "error": str(e),
                "hint": "method='macro' writes a macro a SolidWorks user can run instead."}


def _hole_bores(doc_id: str):
    """The cylinder faces a hole feature made ({centroid, dir, radius, area}, engine space),
    read with doc_query; [] when the engine cannot list them."""
    def bores(fid: str) -> list:
        try:
            r = cb.call("doc_query", {"doc_id": doc_id,
                                      "query": {"of": "face", "owner_feature": fid}})
        except CoreError:
            return []
        return [{"centroid": m.get("centroid"), "dir": m.get("axis"), "radius": m.get("radius"),
                 "area": m.get("area_or_len")}
                for m in r.get("matches") or []
                if m.get("owner_feature") == fid and m.get("surf") == "cylinder"]
    return bores


def _nx_export(d: str, path: Optional[str], allow_body_fallback: bool) -> dict:
    """A part -> an NX journal (`<stem>.nx.py`) that rebuilds it as NX features, with the exact
    STEP beside it as the fallback. See services/nx_export/journal.py."""
    from services.nx_export.journal import nx_rows, unwritten, write_journal  # noqa: PLC0415
    from services.sw_export.plan import build_plan  # noqa: PLC0415

    tree = cb.call("doc_tree", {"doc_id": d}).get("tree") or {}
    if tree.get("schema") != "aicad.part/1":
        raise ValueError("the NX journal export takes a part document (send an assembly to "
                         "NX as STEP: export_part(fmt='step'))")
    name = str(tree.get("name") or "Part")
    try:
        expected = cb.call("eval_mass", {"doc_id": d, "density_g_cm3": 1.0})
    except CoreError:
        expected = None
    plan = build_plan(tree.get("features") or [], name=name,
                      edge_points=_feature_edge_points(d), expected=expected,
                      sketch_frame=_sketch_frames(d), hole_bores=_hole_bores(d)).as_dict()
    out = (_sanitize_output_path(os.path.expanduser(path)) if path
           else _default_deliverable_path(d, ".nx.py"))
    if not out.lower().endswith(".nx.py"):
        out = (out[:-3] if out.lower().endswith(".py") else os.path.splitext(out)[0]) + ".nx.py"
    base = out[:-len(".nx.py")]
    unsupported = nx_rows(plan["unsupported"]) + unwritten(plan)
    summary = {"doc_id": d, "path": out, "steps": len(plan["steps"]),
               "unsupported": unsupported, "degraded": nx_rows(plan["degraded"]),
               "verified": None,
               "run_in_nx": False,
               "note": "The journal has not been run in real NX by Chudware: NX checks it when "
                       "it runs, and any feature NX refuses falls back to the exact solid."}
    if unsupported and not allow_body_fallback:
        return {"ok": False, **summary,
                "error": f"{len(unsupported)} feature(s) cannot be written as NX features yet",
                "hint": "allow_body_fallback=True writes a journal that imports the exact solid "
                        "instead (no feature tree)."}
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    step = base + ".step"
    cb.call("export_file", {"doc_id": d, "path": step, "format": "step"})
    why = "; ".join(f"{u['type']} {u.get('name') or u['id']}: {u['reason']}"
                    for u in unsupported[:3])
    write_journal(plan, out, fallback_step=step, body_only=why)
    stem = os.path.basename(base)
    return {"ok": True, **summary, "step": step,
            "fidelity": "imported_body" if unsupported else "feature_tree",
            "next_step": f"In Siemens NX run {stem}.nx.py (File > Execute > NX Open, or "
                         f"run_journal) with {stem}.step beside it. NX saves {stem}.prt and "
                         f"{stem}.report.json, which says whether the part matches Chudware's "
                         "(volume, centre of mass, body count) and which feature, if any, "
                         "fell back to the exact solid."}


def _then_z_up(xform16: list) -> list:
    """A component placement for a part kept in SolidWorks axes (Y-up): first turn it +90
    degrees about X (SolidWorks (x, y, z) -> engine (x, -z, y)), then place it."""
    m = [list(map(float, xform16[i:i + 4])) for i in (0, 4, 8, 12)]
    rx = [[1.0, 0, 0, 0], [0, 0, -1.0, 0], [0, 1.0, 0, 0], [0, 0, 0, 1.0]]
    return [sum(m[i][k] * rx[k][j] for k in range(4)) for i in range(4) for j in range(4)]


# A rebuilt SolidWorks part must reproduce SolidWorks' own volume this closely. SolidWorks
# keeps a helix, and what is swept along it, as fitted B-splines whose volume sits a few 1e-4
# off the exact sweep the engine builds, so a part built on a helix gets the looser bound.
_REBUILD_VOLUME_RTOL = 1e-4
_REBUILD_VOLUME_RTOL_HELIX = 5e-4


def _rebuild_mismatch(doc_id: str, ops: list, sw_volume: Optional[float],
                      failed_out: Optional[list] = None, saved=()) -> Optional[str]:
    """Apply a resolved feature tree to ``doc_id``; why it is not the SolidWorks part, or None.
    ``failed_out`` collects (feature id, error) of the features that failed to rebuild;
    ``saved`` are volumes SolidWorks stored with the part, which a rebuild may match instead.

    The translator can produce ops that rebuild without error yet build a different solid (a
    reference the engine reads differently), so the result is checked against the volume
    SolidWorks reports for the source part."""
    try:
        r = cb.call("doc_apply_ops", {"doc_id": doc_id, "ops": ops})
    except CoreError as e:
        return f"feature rebuild failed: {e}"
    bad = [(s.get("id"), s.get("error")) for s in ((r.get("rebuild") or {}).get("feature_status")
                                                     or []) if isinstance(s, dict) and not s.get("ok")]
    if failed_out is not None:
        failed_out.extend(bad)
    failed = [f"{fid} ({err or 'no reason given'})" for fid, err in bad]
    if failed:
        return f"features failed to rebuild: {'; '.join(failed[:3])}"
    if not sw_volume:
        return None
    try:
        v = cb.call("eval_mass", {"doc_id": doc_id, "density_g_cm3": 1.0}).get("volume_mm3")
    except CoreError:
        v = None
    rtol = (_REBUILD_VOLUME_RTOL_HELIX
            if any((o.get("feature") or {}).get("type") == "helix" for o in ops)
            else _REBUILD_VOLUME_RTOL)
    if not v or all(abs(v - w) > rtol * abs(w) for w in (sw_volume, *saved)):
        also = "".join(f", saved with it {w:.3f} mm^3" for w in saved[:1])
        return (f"the rebuilt features have volume {v or 0:.3f} mm^3, SolidWorks' part "
                f"{sw_volume:.3f} mm^3{also}")
    return None


class _SidecarSaveRefused(Exception):
    def __init__(self, reply: dict):
        super().__init__(reply.get("error") or reply.get("code") or "save refused")
        self.reply = reply


def _build_sw_assembly(plan: dict, sidecar: str, stats: dict, built: dict) -> str:
    """Build a resolved SolidWorks assembly (sw_translate) as Chudware documents: each
    distinct part once (its feature tree, or its exact solid when a feature cannot be rebuilt),
    each sub-assembly recursively, every instance placed by its SolidWorks transform. Returns
    the assembly doc_id; ``built`` maps a source file to its saved .step+."""
    os.makedirs(sidecar, exist_ok=True)
    sw_axes: set = built.setdefault("__sw_axes__", set())   # parts kept in SolidWorks axes
    for c in plan["components"]:
        key = c["part_key"]
        if key in built:
            continue
        stem = os.path.splitext(os.path.basename(key))[0]
        cpath = os.path.join(sidecar, stem + ".step+")
        if c["kind"] == "assembly":
            stats["assemblies"] += 1
            cd = _build_sw_assembly(c["sub"], os.path.join(sidecar, stem), stats, built)
        else:
            why = None
            if not c["blocking"]:
                cd = cb.call("doc_new", {"name": stem}).get("doc_id")
                why = _rebuild_mismatch(cd, c["ops"], c.get("sw_volume_mm3"))
                if why:
                    cb.call("doc_close", {"doc_id": cd})
            if c["blocking"] or why:
                # Not rebuildable, or rebuilt into a different solid: SolidWorks' own exact
                # solid (STEP, SolidWorks axes; the placement turns it Z-up below).
                from services.sw_import.sw_feature_import import save_step  # noqa: PLC0415
                step = save_step(key, os.path.join(sidecar, stem + ".step"))
                cd = cb.call("import_file", {"path": step}).get("doc_id")
                stats["exact_body"].append({"file": os.path.basename(key),
                                            "reason": why or "; ".join(
                                                f"{b['sw_type']} {b['sw_name']}: {b['reason']}"
                                                for b in c["blocking"][:3])})
                sw_axes.add(key)
            else:
                stats["feature_tree"].append(os.path.basename(key))
        saved = cb.call("doc_save", {"doc_id": cd, "path": cpath, "if_no_human_dirty": True})
        if saved.get("ok") is False:
            raise _SidecarSaveRefused({**saved, "ok": False, "doc_id": cd, "path": cpath,
                                       "hint": "Component save failed; its live document was "
                                               "retained."})
        cb.call("doc_close", {"doc_id": cd})
        built[key] = cpath
    ad = cb.call("doc_new", {"name": plan["name"], "kind": "assembly"}).get("doc_id")
    cb.call("doc_apply_ops", {"doc_id": ad, "ops": [
        {"op": "asm_insert_component", "name": c["name"], "source": {"path": built[c["part_key"]]},
         "transform": _then_z_up(c["xform16"]) if c["part_key"] in sw_axes else c["xform16"]}
        for c in plan["components"]]})
    try:
        cb.call("doc_solve_mates", {"doc_id": ad})
    except CoreError:
        pass
    return ad


def register_cad_exchange_tools(mcp: FastMCP) -> None:
    """CAD import/export + standard-parts MCP tools (split out of cad_tools.py): export_part, import_part, list_standard_parts, make_standard_part."""

    @mcp.tool()
    def scad_status() -> str:
        """Report actual OpenSCAD renderer and isolation availability."""
        try:
            return _dumps(cb.call("scad_status", {}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def scad_inspect(params: dict) -> str:
        """Inspect SCAD feature params and typed controls without rendering."""
        try:
            return _dumps(cb.call("scad_inspect", {"params": params}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def scad_convert(direction: str, doc_id: Optional[str] = None,
                     base_revision: Optional[int] = None,
                     mm_per_source_unit: Optional[float] = None) -> str:
        """Convert a supported native graph to managed SCAD or restore it to native.

        Conversion is atomic and revision-guarded. Unsupported or modified code is
        rejected with the native report; general SCAD does not recover native history.
        """
        try:
            d = _doc(doc_id)
            revision = base_revision if base_revision is not None else _doc_revision(d)
            if revision is None:
                raise ValueError("Cannot obtain document revision for SCAD conversion")
            op = {"op": "scad_convert", "direction": direction}
            if mm_per_source_unit is not None:
                op["mm_per_source_unit"] = mm_per_source_unit
            result = cb.call("doc_apply_ops", {"doc_id": d, "base_revision": revision,
                                                "ops": [op]})
            if result.get("ok") is not False:
                _publish_current(d)
            return _dumps(result)
        except Exception as e:  # noqa: BLE001
            return _err(e)


    @mcp.tool()
    def export_part(fmt: Optional[str] = None, path: Optional[str] = None,
                    doc_id: Optional[str] = None, allow_empty: bool = False,
                    units: Optional[str] = None) -> str:
        """Export the current part to an interchange/mesh file; returns the written path.

        fmt: "draw+" (standalone native drawing) | "step+" (native part) | "step" | "stl" |
             "3mf" | "iges" | "brep" | "obj" | "ply" | "gltf" | "glb" | "3dm" | "dxf" |
             "dwg" | "sat" | "scad" | "nx". Omitted = the extension of `path`, else "step"; an fmt
             that contradicts the extension is refused, and a missing extension is added.
             If `path` is omitted, the file is named from the document in
             CHUDWARE_PROJECT_SAVE_DIR; only clients with no configured project folder fall
             back to a temp file.
             STEP/IGES/BREP are exact B-rep; STL/OBJ/PLY/glTF are tessellated meshes.
             Assembly STEP exports flatten placements and retain safe component names
             as product labels. Names can repeat across solids. Keep the native file for mates.
             DXF/DWG (AutoCAD R2000): solids/shells become exact, editable ACIS 3DSOLID/BODY
             entities, 2D/wire bodies become LINE/ARC/CIRCLE/polylines, one layer per body
             (BODY1..N) when there are 2+. SAT: ACIS 7.0 solids (AutoCAD ACISIN/IMPORT).
             Use dwg to send a revision back to an AutoCAD user.
             nx (.prt): a Siemens NX part, written by the NX installed on this computer
             (AP242 STEP imported into a new millimetre part, then re-read here and checked
             solid by solid: `validated`); without NX it fails - send STEP, which NX opens.
             For a 2D drawing sheet use export_drawing instead.
        units (dxf/dwg/sat only): "mm" | "in" | "ft" | "cm" | "m" | ... Omitted = the drawing
             units of the part's DWG/DXF/SAT import (an inch drawing goes back in inches),
             else mm. The reply echoes the $INSUNITS code written (`units`).

        NOTE: plain STEP/STL/etc. carry geometry only — NO editable feature tree or simulation
        studies. To hand the user a part they can keep editing, use save_part() (native .step+).
        fmt="step+" here is accepted as an alias and routed to the native saver.

        On an assembly (or any doc with 2+ world bodies) the reply carries non-blocking
        `warnings:["placement_unverified: N component(s) placed by transform with no
        check_interference since last mutation"]` — the export still happened, but N
        component poses you asserted with asm_add_component(at=/rotate=) have not been
        re-validated since the last mutation. Run check_interference (and measure_between /
        list_world_bodies against the expected envelope) and export again.
        Empty geometry is refused before writing unless allow_empty=True. Use native step+
        to deliberately preserve an empty editable document.
        Mesh formats (stl/3mf/obj/ply/gltf/glb) have no B-rep to re-read: their
        ``validation_stages`` list the checks that ran (every source solid manifold; for STL
        also the serialized facets closed and consistently oriented) and ``validated`` is
        true when all of them passed. A solid with a non-manifold edge (an edge shared by
        four faces, e.g. two exactly tangent bores) is refused by every mesh format, and
        the error names the features that meet there. ``bytes`` is the file size (integer).
        """
        try:
            d = _doc(doc_id)
            fmt = resolve_export_format(fmt, path, _PART_FORMATS, "step")
            if fmt == "draw+":
                out = (_sanitize_output_path(os.path.expanduser(path)) if path
                       else _default_deliverable_path(d, ".draw+"))
                if not out.lower().endswith(".draw+"):
                    out += ".draw+"
                r = cb.call("drawing_save_standalone",
                            {"drawing_id": d, "path": out})
                written = r.get("path", out)
                note_drawing_file_written(d)
                return _dumps({"ok": os.path.exists(written), "format": "draw+",
                               "native": True, "drawing_id": d, "doc_id": d,
                               "path": written, "exists": os.path.exists(written),
                               **{k: r[k] for k in ("source_state", "warning") if k in r}})
            native_fmt = fmt == "step+"
            if fmt != "scad" and not allow_empty and not cb.call(
                    "asm_world_bodies", {"doc_id": d, "explode": False}).get("bodies") \
                    and not (native_fmt and _part_has_mesh_references(d)):
                # An unresolved assembly is not an empty design: let the strict
                # geometry census name the missing component and source path.
                cb.call("export_tess_estimate", {"doc_id": d})
                return _dumps({"ok": False, "reason": "no_bodies_empty_document",
                               "doc_id": d,
                               "content": "Export refused: document has 0 bodies. If an add_features "
                                          "batch was just rejected, nothing from it was kept: fix the "
                                          "failed feature and resend the whole batch, then export."})
            # The native editable container is written by doc_save, not the interchange writer.
            if native_fmt:
                # Resolve against the selected workspace, not either process's cwd,
                # before forwarding the guarded absolute destination to the engine.
                out = (_sanitize_output_path(os.path.expanduser(path)) if path
                       else _default_deliverable_path(d, ".step+"))
                if not out.lower().endswith(".step+"):
                    out += ".step+"
                # A save can preserve an unfinished tree; an export cannot omit a child.
                census = cb.call("export_tess_estimate", {"doc_id": d})
                try:
                    r = cb.call("doc_save", {"doc_id": d, "path": out,
                                             "if_no_human_dirty": True})
                except CoreError as exc:
                    if exc.code != "path_bound_to_other_doc":
                        raise
                    return _dumps({"ok": False, "code": exc.code, "detail": exc.detail,
                                   "hint": "Import this path to attach to its bound document and edit that document instead."})
                if r.get("ok") is False:
                    if r.get("code") == "path_bound_to_other_doc":
                        r["hint"] = "Import this path to attach to its bound document and edit that document instead."
                    return _dumps(r)
                written = r.get("path", out)
                _note_session_saved(d, written)
                note_explicit_save(d, written)
                res = {"ok": os.path.exists(written), "format": "step+",
                       "native": True, "doc_id": d, "path": written,
                       "exists": os.path.exists(written)}
                res.update({k: r[k] for k in ("saved_revision", "cache") if k in r})
                res["validated"] = False  # native tree save is not a geometry round-trip check
                if res["ok"] and census.get("bodies", 0):
                    with zipfile.ZipFile(written) as archive:
                        if ("geometry.step" not in archive.namelist() or
                                archive.getinfo("geometry.step").file_size == 0):
                            return _dumps({"ok": False, "doc_id": d, "path": written,
                                           "components": census.get("components", []),
                                           "content": "Export refused: native snapshot has no "
                                                      "geometry.step; resolve rebuild errors.",
                                           "reason": "native_geometry_missing"})
                res["components"] = census.get("components", [])
                res["content"] = f"Exported editable native document to {written}."
                warnings = placement_warnings(d)
                if warnings:
                    res["warnings"] = warnings
                return _dumps(res)
            # The same workspace-relative destination rule applies to interchange files.
            ext = ".prt" if fmt == "nx" else "." + fmt
            out = (_sanitize_output_path(os.path.expanduser(path)) if path
                   else _default_deliverable_path(d, ext))
            if resolve_export_format(None, out, _PART_FORMATS, "") != fmt:
                out += ext
            # The engine round-trips B-rep formats (re-reads + BRepCheck) and THROWS if the file is
            # truncated/malformed, so a returned ok:True means it actually re-opens. It echoes real
            # metadata (solid_count, valid_solids, bytes, validated) — surface it so the caller can
            # trust the export instead of a bare exists flag.
            call = {"doc_id": d, "path": out, "format": fmt}
            if units:
                call["units"] = units
            try:
                r = cb.call("export_file", call)
            except CoreError as exc:
                if exc.code != "export_failed" or "re-reading it recovered" not in str(exc):
                    raise
                # check_geometry_health runs BRepCheck on the live body; this check runs it
                # on the solids read back from the written file, so the two can disagree.
                detail = dict(exc.detail or {})
                detail["check"] = (
                    "BRepCheck_Analyzer on the solids re-read from the written file, not on "
                    "the live body that check_geometry_health inspects")
                return _dumps({
                    "ok": False, "code": exc.code, "error": str(exc), "doc_id": d,
                    "detail": detail,
                    "hint": "The live model can be sound while its translated copy is not; "
                            "heal_body on the live body does not change this. The file was "
                            "written but failed the read-back. Keep the native .step+ as "
                            "the source of record and report the read-back failure rather "
                            "than rebuilding a sound part."})
            if r.get("ok") is False:
                return _dumps(r)
            written = r.get("path", out)
            # Interchange geometry is not an editable native save.
            res = {**r, "ok": True, "format": fmt, "doc_id": d, "path": written,
                   "exists": os.path.exists(written)}
            res["content"] = f"Exported {fmt} geometry to {written}."
            for k in ("bytes", "solid_count", "valid_solids", "expected_solids", "validated",
                      "validation_skipped", "units", "components"):
                if k in r:
                    res[k] = r[k]
            if isinstance(res.get("bytes"), float) and res["bytes"].is_integer():
                res["bytes"] = int(res["bytes"])  # a file size (older engines sent a double)
            # Non-blocking placement provenance: a transform-placed component nobody
            # re-checked is exactly how a merged wheel ships off-frame.
            warnings = placement_warnings(d)
            if warnings:
                res["warnings"] = warnings
            return _dumps(res)
        except Exception as e:  # noqa: BLE001
            return _err(e)


    @mcp.tool()
    def export_flat_dxf(path: Optional[str] = None, doc_id: Optional[str] = None,
                        fmt: Optional[str] = None) -> str:
        """Export a sheet-metal flat pattern, not a 3D interchange model.

        First add an sm_flat_pattern feature; afterwards suppress it (set_suppressed) so
        the part is folded again. DXF/DWG output separates the
        blank boundary, bend lines and internal cutouts onto OUTLINE, BEND and
        CUTS layers respectively; PDF displays the same geometry without layers.
        Units are mm. BEND holds one centre line per bend and round holes are true
        circles. The reply's `bends` gives each line's direction, angle_deg, inner_radius
        and bend_allowance for the shop's bend notes; "up" folds toward the viewer, who
        looks at the side the `viewed_from` normal points out of.
        fmt is "dxf" | "dwg" | "pdf"; omitted = the extension of `path`, else dxf. Paths
        follow the same destination rules as export_part.
        """
        scratch_dir = None

        def cleanup_empty_scratch():
            if scratch_dir:
                try:
                    os.rmdir(scratch_dir)
                except OSError:
                    pass

        try:
            d = _doc(doc_id)
            flat_formats = ("dxf", "dwg", "pdf")
            fmt = resolve_export_format(fmt, path, flat_formats, "dxf")
            if path:
                out = _sanitize_output_path(os.path.expanduser(path))
                if resolve_export_format(None, out, flat_formats, "") != fmt:
                    out += "." + fmt
            elif root_value("CHUDWARE_PROJECT_SAVE_DIR"):
                out = _default_deliverable_path(d, "-flat." + fmt)
            else:
                # Unlike mkstemp, this does not pre-create a partial deliverable
                # when the engine refuses a document without a flat pattern.
                scratch_dir = tempfile.mkdtemp(prefix="chudware_flat_")
                out = os.path.join(scratch_dir, "flat." + fmt)
            r = cb.call("export_flat_dxf", {"doc_id": d, "path": out, "format": fmt})
            if r.get("ok") is False:
                cleanup_empty_scratch()
                return _dumps(r)
            written = r.get("path", out)
            exists = os.path.isfile(written) and os.path.getsize(written) > 0
            if not exists:
                cleanup_empty_scratch()
                return _dumps({"ok": False, "doc_id": d, "path": written,
                               "reason": "flat_export_missing_or_empty"})
            return _dumps({**r, "ok": True, "doc_id": d, "path": written,
                           "format": fmt, "exists": True,
                           "content": f"Exported sheet-metal flat pattern to {written}."})
        except Exception as e:  # noqa: BLE001
            cleanup_empty_scratch()
            return _err(e)



    @mcp.tool()
    def export_solidworks(path: Optional[str] = None, doc_id: Optional[str] = None,
                          method: str = "auto", allow_body_fallback: bool = False) -> str:
        """Send a part or an assembly to SolidWorks users as native, editable SolidWorks files.

        The export is ONE SolidWorks VBA macro that rebuilds the part feature by feature:
        sketches on any plane or face and 3D sketches; extrude/cut (blind, mid-plane,
        through-all, two-direction); revolve about a sketch centerline or a world axis; sweep
        along a sketch, 3D sketch or helix; loft; helix; constant fillet; equal chamfer;
        shell; linear and circular patterns; feature mirror across a default plane;
        box/cylinder/cone/sphere/torus primitives at any axis; transform (Move/Copy Body);
        boolean (Combine). Multibody parts keep their bodies, and a cut subtracts from the one
        body Chudware cuts.

          method="com"   (needs SolidWorks on this machine) runs the macro here: SolidWorks
                         saves `<path>.SLDPRT` (the macro stays beside it) and the reply
                         compares volume, centre of mass, body count and inertia with
                         Chudware's (`verified`, `checks`, `volume_rel_error`, ...).
          method="macro" only writes the macro (`.swb`). A teammate runs it (Tools > Macro >
                         Run) and THEIR SolidWorks writes the file in their own release
                         (2014 or newer) and reports the same check. Use this for teammates
                         on an older SolidWorks than yours: SolidWorks cannot save to an older
                         release.
          method="auto"  com when SolidWorks is installed, else macro.

        Part, strict fidelity: a feature it cannot rebuild exactly is listed in `unsupported`
        and the export is refused; `allow_body_fallback=True` sends the exact solid instead as
        one imported SolidWorks body (STEP beside the file; `fidelity="imported_body"`).
        `degraded` lists what is exact in geometry but carries less intent (sketch relations
        and dimensions are not re-created yet). `notes` lists cuts that removed nothing.

        Assembly: `path` names the .SLDASM; its folder receives one macro and one exact STEP
        per distinct part, one macro per sub-assembly and the top macro. Each part is rebuilt
        as features when it maps and matches, else saved as its exact solid (`parts[]` with
        `fidelity`, `fidelity_counts`); every component is placed at its Chudware pose and
        fixed (Chudware mates are not re-created as SolidWorks mates). For method="macro",
        share the whole folder; the teammate runs only the top macro.
        """
        try:
            return _dumps(_solidworks_export(_doc(doc_id), path, method, allow_body_fallback))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def export_nx(path: Optional[str] = None, doc_id: Optional[str] = None,
                  allow_body_fallback: bool = False) -> str:
        """Send a part to Siemens NX users as an NX journal that rebuilds it as NX features.

        Writes `<path>.nx.py` (an NXOpen Python journal) and `<path>.step` (the exact solid)
        side by side. Run in NX (File > Execute > NX Open, or run_journal), the journal builds
        `<stem>.prt` feature by feature: sketches (lines, arcs, circles, splines) on datum
        planes or model faces; extrude and revolve (new body, join, cut); edge blend; equal
        chamfer; shell; linear and circular feature patterns; mirror feature; general holes
        (simple, counterbored, countersunk; blind or through). Primitives come in as a sketch
        and an extrude or revolve. Each feature is wrapped on its own: the first one NX
        refuses ends the rebuild and the journal imports the exact STEP instead, so the part is
        never wrong geometry. At the end it compares volume, centre of mass and body count with
        Chudware's and writes `<stem>.report.json` (`fidelity` feature_tree | imported_body,
        `verified`, `checks`, `feature_error`).

        No NX is needed to write the journal; it is not run here (`verified` is null). The
        journal has not yet been run in real NX by Chudware: say so to the user.
        Strict fidelity: a feature it cannot write as an NX feature is listed in `unsupported`
        and the export is refused; `allow_body_fallback=True` writes a journal that imports the
        exact solid instead. `degraded` lists what is exact in geometry but carries less
        intent (sketch relations and dimensions are not re-created). Parts only; send an
        assembly as STEP. For a .prt with exact solids and no feature history through an
        installed NX, export_part(fmt='nx').
        """
        try:
            return _dumps(_nx_export(_doc(doc_id), path, allow_body_fallback))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def import_part(path: str, into: Optional[str] = None, as_solid: bool = False,
                    resolve_features: bool = True, keep_bodies: Optional[list] = None,
                    exclude_bodies: Optional[list] = None, resume: bool = False,
                    copy: bool = False, display_quality: Optional[str] = None) -> str:
        """Import a CAD/mesh file (STEP/IGES/BREP/STL/3MF/OBJ/PLY/glTF/3DM/DXF/DWG/
        STEP+/DRAW+/SCAD/…) as a body or SCAD source feature, or open a native standalone drawing.
        Lets you assemble components built or exported separately, or recover geometry from a file
        after a session reset. `into` = an existing doc_id to add the body to the CURRENT part
        (for assembly); omit it to open the file as a NEW part (made current). `as_solid` sews a
        mesh (STL/OBJ/…) into a solid on import; B-rep formats already import as solids. An open
        or non-manifold mesh over 50,000 triangles (a scan) is not sewn: STL/OBJ/PLY land as a
        mesh reference instead (`import_fidelity="mesh_reference"`, see cad_guide('scan_reference')),
        and glTF fails with `mesh_too_large`. The same happens to any mesh whose body needs more
        memory than is free (about 18 KB for each triangle of a curved surface, far less for flat
        ones): the `warnings` or the error give both figures. 3MF and the other formats fail then;
        import a coarser mesh, or an STL/OBJ/PLY as a mesh reference. An import too large for a
        part file is refused the same way, as `geometry_too_large` (from about 580,000 curved
        triangles), so what you can work on can be saved.
        Relative paths use the selected session workspace, not the worker's working
        directory. Without a configured workspace, supply an absolute path.

        For a large new .step/.stp part, display_quality="draft" speeds up the first
        display mesh while retaining exact geometry. Also accepts "standard" or "fine".
        Omit for the engine default. Existing documents keep their own setting.
        Long STEP imports return status="running". Poll get_job(job_id) for progress
        and the final result before using the document or submitting another import.

        Native files attach to the live document bound to that path, or open it bound
        if none exists. Use `copy=True` for an independent scratch copy (to try a variant or a
        study setup): it is never saved into the workspace automatically, save_part(path=...)
        keeps it, and close_part discards it.
        `resume` remains accepted for existing callers and has no effect.
        `into=<doc_id>` adds geometry to that document instead of opening one.
        Agent edits persist automatically unless human edits are pending; never ask the
        user to save AI work.

        DXF/DWG (AutoCAD, any version incl. 2013-2018+ files): ACIS 3DSOLID/BODY/REGION/SURFACE
        entities import as exact B-rep bodies (`<stem>_solidN` / `<stem>_surfaceN`), including
        R2013+ files whose ACIS lives in the DWG/DXF data storage. 2D entities import as planar
        wires; in a purely 2D drawing closed loops also become faces (profile geometry to
        extrude or dimension), while beside 3D content they stay construction curves exactly
        as AutoCAD shows them. INSERT block references are expanded, entity extrusion (OCS) is honored,
        3DFACE/POLYFACE meshes import as mesh bodies (grouped per layer), and $INSUNITS is
        applied (the drawing units are remembered for export). Any ACIS entity that cannot be
        read is named in `warnings` by type and handle. DWG 2D entities are converted by LibreDWG
        `dwg2dxf` (Chudware's tools folder or PATH); without it only the 3D
        solids/surfaces import, with that hint as a warning. SAT/SAB (ACIS) files import too.

        SOLIDWORKS (.sldprt/.sldasm) and PARASOLID (.x_t/.x_b): with `resolve_features=True`
        (default) and SolidWorks COM opted in (CHUDWARE_SOLIDWORKS_COM=1), Chudware first asks
        the installed SolidWorks to reconstruct sketches/features into a fully parametric
        native tree. Without SolidWorks (the default), a part
        (SolidWorks 2011 OLE2 or 2015+) or Parasolid file imports its OWN Parasolid body as an
        exact B-rep (`import_fidelity="exact_native_brep"`, no SolidWorks needed; provenance in
        `solidworks_source`: saved/created release, surface census). For a 2015+ part, the
        part's OWN SolidWorks feature tree is then read from the file (sketches with their
        relations, extrudes, cuts, revolves, fillets, chamfers, shells, patterns, mirrors) and
        rebuilt; it becomes the current document when it has the exact body's volume
        (`feature_resolved=true`, `feature_source="solidworks_tree"`, `ref_doc_id` = the exact
        import). Otherwise Recon feature recognition rebuilds an editable tree from the solid;
        that rebuild becomes current only when it matches the source volume
        (`feature_recovery.match_pct` >= 99.9, `feature_source="recognized"`), else the exact
        body stays current and `feature_recovery` names the rebuilt doc, what it missed and why
        the SolidWorks tree was not used.
        SIEMENS NX (.prt, any release from Unigraphics on): read without NX. A part imports its
        own Parasolid bodies as exact B-rep (`import_fidelity="exact_native_brep"`, provenance in `nx_source`: which transmit,
        bodies kept, surface census, `uncertaintyMM`); with `resolve_features=True` Recon then
        recognizes an editable feature tree exactly as for a native SolidWorks part
        (`feature_recovery`), seeded with NX's own face records (`nx_source.feature_hints`):
        NX's chamfer setbacks, and feature names after NX's types ("Simple Hole 2"). An NX
        assembly imports its components from the .prt files beside
        it (or in the folder NX recorded), placed and named per occurrence
        (`component_names`); missing or unreadable component files are listed in `warnings` and
        `nx_source.missing`/`failed`. Assembly positions are taken as millimetres
        (`nx_source.units_assumed`). A file the native reader rejects is exported to STEP by an
        installed NX (`import_fidelity="nx_journal_step"`); without NX the import fails with
        both reasons. A Creo/Pro-E .prt is refused (export STEP from Creo).
        Assemblies without SolidWorks, or parts the native reader rejects, fall back to the
        saved display tessellation (`import_fidelity="saved_display_tessellation"`, sewn into
        baked B-rep bodies, hierarchy/transforms kept; approximate). `resolve_features=False`
        skips feature-tree extraction and recognition and imports the exact body.

        TIP: pair with the `transform` feature (in add_features) to POSITION each imported body
        into a shared coordinate frame — translate:[x,y,z] and/or angle:<deg> with rotate:[ax,ay,az].

        MULTI-BODY SOURCES (a 760-body frame STEP, an 11-body wheel): the import lands as ONE
        feature holding every body, and describe_part prints an indexed roster of them
        (`embedded_body_names`) with the `ref` that addresses each: the first body is "<fid>"
        and the rest are "<fid>#1", "<fid>#2", … over the bodies that survived any filter.
        Select which ones come in AT IMPORT TIME — never by editing the source file:
          keep_bodies=[...]     keep ONLY these bodies
          exclude_bodies=[...]  drop these bodies (e.g. a legacy wheel that ships with a frame)
        Both take 1-based ordinal ints and/or body-name strings matched against
        `embedded_body_names` (import first with neither to read the roster, then re-import,
        or drop them from the import feature's params with edit_feature).

        POSITIONING an imported body uses the `transform` feature (add_features) and it moves
        exactly ONE body per call: body:"f5#3" names the 4th body of import feature f5 (the
        first is plain "f5"; omit `body` on a single-body part). The pivot is the ORIGIN
        unless you give one, and the
        order is ROTATE THEN TRANSLATE: angle:<deg> about rotate:[ax,ay,az] first, then
        translate:[x,y,z]. To move a whole multi-body import you issue one transform per body
        — or, better, place the parts as assembly COMPONENTS (asm_add_component + asm_mate),
        where one pose moves the whole component and mates derive it for you.
        NEVER hand-edit STEP/JSONL text to move geometry.
        """
        try:
            # The selected workspace is request-scoped; a shared worker cannot chdir
            # for each caller. Resolve once before either filesystem or engine access.
            path_abs = resolve_agent_path(path, "path")
            # K2: validate the path exists BEFORE calling the engine so we never open a
            # zombie doc.  The engine's import_file does not distinguish "file missing" from
            # "format unsupported" and may silently create an empty document.
            if not os.path.isfile(path_abs):
                return _dumps({"ok": False, "error": f"file not found: {path}",
                               "hint": f"looked for {path_abs} — relative paths resolve "
                                       "against the selected session workspace. Run fs_list "
                                       "on the containing directory for the exact name, "
                                       "or pass an absolute path."})
            is_step = path_abs.lower().endswith((".step", ".stp"))
            if display_quality is not None and (not is_step or into or
                                                 display_quality not in ("draft", "standard", "fine", "high")):
                raise ValueError("display_quality requires a new .step/.stp part and "
                                 "draft, standard or fine")
            # SolidWorks feature-tree resolution (opening as a NEW editable part/assembly).
            portable_fallback_reason: Optional[str] = None
            if resolve_features and not into and path_abs.lower().endswith((".sldprt", ".sldasm")):
                from services.sw_import.sw_feature_import import SolidWorksUnavailable
                from services.sw_import.sw_translate import resolve as _sw_resolve
                try:
                    plan = _sw_resolve(path_abs)
                except SolidWorksUnavailable as e:
                    # Portable modern-SolidWorks import lives in the C++ core. Keep going to the
                    # normal import_file call; its response explicitly labels tessellation
                    # fidelity, so this never masquerades as a resolved parametric tree.
                    plan = None
                    portable_fallback_reason = str(e)
                except Exception as e:  # noqa: BLE001
                    # A registered but failing SolidWorks (license prompt, hung instance) must
                    # not block the file: continue to the exact native import, reported.
                    plan = None
                    portable_fallback_reason = f"SolidWorks feature extraction failed: {e}"
                if plan is not None and plan["blocking"] and not plan.get("is_assembly"):
                    # Strict-fidelity contract: refuse rather than import a quietly-wrong model.
                    return _dumps({
                        "ok": False,
                        "error": "cannot fully resolve this SolidWorks part's feature tree — "
                                 f"{len(plan['blocking'])} feature(s) are not supported yet",
                        "unsupported": plan["blocking"],
                        "degraded": plan["degraded"],
                        "hint": "These features need importer support before this part can be "
                                "rebuilt faithfully. Use import_part(resolve_features=False) to "
                                "import the part's exact solid body in the meantime."})
                if plan is not None and plan.get("is_assembly"):
                    if not plan["components"]:
                        return _dumps({"ok": False, "error":
                                       "no placeable components in this assembly",
                                       "skipped": plan["blocking"]})
                    # Component .step+ sidecars live in a cache dir (NOT the user's source
                    # folder); the assembly references them, so they must persist.
                    sidecar = os.path.join(tempfile.gettempdir(), "chudware_sw_components",
                                           plan["name"])
                    stats: dict = {"feature_tree": [], "exact_body": [], "assemblies": 0}
                    try:
                        ad = _build_sw_assembly(plan, sidecar, stats, {})
                    except _SidecarSaveRefused as e:
                        return _dumps(e.reply)
                    _CUR["doc_id"] = ad
                    _publish_current(ad)
                    return _dumps({
                        "ok": True, "doc_id": ad, "imported_from": path, "format": "sldasm",
                        "is_assembly": True,
                        "feature_resolved": not stats["exact_body"],
                        "component_count": len(plan["components"]),
                        "parts_with_feature_tree": len(stats["feature_tree"]),
                        "parts_as_exact_solid": stats["exact_body"],
                        "sub_assemblies": stats["assemblies"],
                        "skipped": plan["blocking"], "degraded": plan["degraded"]})
                if plan is not None:
                    d = cb.call("doc_new", {"name": plan["name"]}).get("doc_id")
                    why = _rebuild_mismatch(d, plan["ops"], plan.get("sw_volume_mm3"))
                    if why:
                        # Never a quietly different part: continue to the exact solid below.
                        cb.call("doc_close", {"doc_id": d})
                        portable_fallback_reason = f"SolidWorks feature rebuild rejected: {why}"
                    else:
                        _CUR["doc_id"] = d
                        _publish_current(d)
                        return _dumps({
                            "ok": True, "doc_id": d, "imported_from": path, "format": "sldprt",
                            "feature_resolved": True, "feature_count": plan["feature_count"],
                            "degraded": plan["degraded"],
                            "volume_mm3": plan.get("sw_volume_mm3")})
            # A standalone drawing is its own native registry/session. It must never fall
            # through import_file (which would treat the ZIP as 3D geometry).
            if path_abs.lower().endswith(".draw+"):
                if into:
                    raise ValueError("a .draw+ opens as its own drawing; 'into' is not supported")
                r = cb.call("drawing_open_standalone", {"path": path_abs})
                drawing_id = r.get("drawing_id") or r.get("doc_id")
                return _dumps({"ok": True, "doc_id": drawing_id,
                               "drawing_id": drawing_id, "imported_from": path,
                               "format": "draw+", "native": True,
                               **{k: r[k] for k in ("name", "source_doc_id", "source_state")
                                  if k in r}})
            # Native files open through the engine's atomic path-identity lookup;
            # `into` instead embeds the source geometry in an existing part.
            if path_abs.lower().endswith(".step+") and not into:
                r = cb.call("doc_open", {"path": path_abs, "detach_path": copy,
                                         "reuse_open": not copy})
                new_id = r.get("doc_id")
                if new_id:
                    if copy:
                        mark_scratch_doc(new_id)
                    elif not r.get("reused"):
                        forget_scratch_doc(new_id)
                    _CUR["doc_id"] = new_id
                    _publish_current(new_id)
                # Drawings saved inside the .step+ open as their own dwg-… sessions
                # drawn from THIS doc; name them so they are never confused with the
                # drawings of another open copy of the same file.
                drawings = open_drawings(new_id) if new_id else None
                if drawings is None:
                    drawings = [w for w in r.get("drawings") or [] if isinstance(w, dict)]
                return _dumps({"ok": True, "doc_id": new_id, "imported_from": path,
                               "format": "step+", "native": True,
                               "reused": bool(r.get("reused", False)),
                               "content": f"Opened {'independent ' if copy else ''}native document {new_id}. "
                                          "It stays hidden in the app until you edit it; if it is "
                                          "what the user asked for, call show_in_app(doc_id).",
                               **{k: r[k] for k in ("revision", "name", "body_count")
                                  if k in r},
                               **({"drawings": [{"doc_id": w.get("doc_id"),
                                                 "name": w.get("name")} for w in drawings]}
                                  if drawings else {})})
            params: dict = {"path": path_abs, "as_solid": bool(as_solid)}
            if into:
                params["into"] = into
            # Body selection rides the import feature's params (contracts/feature_params.md):
            # dropping a legacy body is an IMPORT-TIME choice, never a source-file edit.
            if keep_bodies is not None:
                params["keep_bodies"] = list(keep_bodies)
            if exclude_bodies is not None:
                params["exclude_bodies"] = list(exclude_bodies)
            progress: dict = {}

            def run_import() -> dict:
                progress["phase"] = "import_file"
                try:
                    r = cb.call("import_file", params)
                except CoreError as exc:
                    if exc.code != "engine_connection_lost" or "source_bytes" not in progress:
                        raise
                    detail = dict(exc.detail or {})
                    unsent = detail.get("outcome") == "not_dispatched"
                    hint = ("STEP import did not start. Run list_parts() and recheck document IDs before retrying."
                            if unsent else
                            "STEP import may have applied. Run list_parts() and inspect the target before retrying.")
                    detail.update(source_bytes=progress["source_bytes"], into=into, hint=hint)
                    raise CoreError(f"{exc} {hint}", code=exc.code, detail=detail) from exc
                progress["phase"] = "processing_reply"
                if r.get("ok") is False:
                    return r
                new_id = r.get("doc_id") or into
                # An import feature that FAILS to compile (keep_bodies/exclude_bodies naming a
                # body the source does not have, an unreadable source, a filter that dropped
                # every body) still produces a DOCUMENT — an empty one. Reporting ok:true there
                # sent the model on to model against nothing, so carry the engine's per-feature
                # reasons the way add_features' fail_result does (cad_doc_tools.py).
                fs = (r.get("rebuild") or {}).get("feature_status") or []
                failed = [{"id": s.get("id"), "error": s.get("error")} for s in fs
                          if isinstance(s, dict) and not s.get("ok")]
                if failed:
                    if new_id:
                        _publish_current(new_id)   # mirror the (empty) doc, don't claim a part
                    parts = []
                    for f in failed:
                        why = str(f.get("error") or "").strip() or "no reason reported"
                        parts.append(f'{f.get("id") or "?"}: {why}')
                    return {
                        "ok": False, "doc_id": new_id, "imported_from": path, "into": into,
                        "error": "import failed, nothing was imported — " + "; ".join(parts),
                        "failed_features": failed, "feature_status": fs}
                if new_id and not into:
                    _CUR["doc_id"] = new_id
                if new_id:
                    _publish_current(new_id)
                payload = {**r, "ok": True, "doc_id": new_id, "imported_from": path,
                           "into": into}
                # The engine echoes the WHOLE document tree, and an import feature's params
                # carry the embedded source B-rep as base64: 430 KB of a 455 KB reply in the
                # HERC rover runs, so import_part(into=...) overflowed the client's result cap
                # (29x) and the agent could not tell whether the import landed. Name the
                # features instead; get_part(feature_ids=[...]) reads one in full.
                tree = payload.pop("tree", None)
                if isinstance(tree, dict) and isinstance(tree.get("features"), list):
                    payload["features"] = [
                        {k: f.get(k) for k in ("id", "name", "type") if k in f}
                        for f in tree["features"] if isinstance(f, dict)]
                # owner_map (every face/edge credited to its feature) was 22-33 KB of each
                # TBOT import reply (2026-11-17) and is read by tools, not the agent: query_geometry
                # and find-by-owner selectors resolve ownership on demand.
                owner_map = payload.pop("owner_map", None)
                if isinstance(owner_map, dict):
                    payload["owner_map_features"] = len(owner_map)
                if portable_fallback_reason and r.get("import_fidelity") == "saved_display_tessellation":
                    payload["feature_fallback_reason"] = portable_fallback_reason
                if (resolve_features and not into and new_id
                        and r.get("import_fidelity") == "exact_native_brep"
                        and path_abs.lower().endswith(".prt")
                        and "components" not in (r.get("nx_source") or {})):
                    # An NX part has no feature tree Chudware reads: recognize one from the exact
                    # body, kept current only when it matches (same rule as SolidWorks parts).
                    return _recover_native_features(payload, new_id, path_abs, None)
                if (resolve_features and not into and new_id
                        and r.get("import_fidelity") == "exact_native_brep"
                        and path_abs.lower().endswith(".sldprt")):
                    resolved, why = _resolve_native_tree(payload, new_id, path_abs)
                    if resolved is not None:
                        return resolved
                    payload = _recover_native_features(payload, new_id, path_abs,
                                                       "; ".join(x for x in (portable_fallback_reason,
                                                                             why) if x))
                return payload

            if not is_step:
                params["compact_tree"] = True  # the embedded geometry would come along
                return _dumps(run_import())
            params["compact_step"] = True
            if display_quality is not None:
                params["display_quality"] = display_quality
            progress.update(phase="queued", source_bytes=os.path.getsize(path_abs))
            reply = _solve_sync_or_handoff("import_part", run_import, progress, doc_id=into)
            if reply.get("auto_backgrounded"):
                reply["progress"] = dict(progress)
                reply["note"] = (f"STEP import is still running. Poll get_job('{reply['job_id']}') "
                                 "for the result in this session. Do not resubmit the import.")
            return _dumps(reply)
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def list_standard_parts(family: Optional[str] = None) -> str:
        """List the parametric standard-parts catalog (screws, nuts, washers, bearings, ...):
        each family's key, sizes, and lengths. Feed a family + size to make_standard_part.

        The default listing omits per-size provenance tables (`size_sources`, e.g. every
        AS568 O-ring's dimensions) and gives `size_sources_count` instead;
        family=<key> returns that one family in full, size_sources included.
        """
        try:
            catalog = cb.call("parts_catalog_list", {})
            families = [f for f in (catalog.get("families") or []) if isinstance(f, dict)]
            if family is not None:
                hit = [f for f in families if f.get("key") == family]
                if not hit:
                    raise ValueError(f"list_standard_parts: unknown family {family!r}; "
                                     f"families: {', '.join(str(f.get('key')) for f in families)}")
                return _dumps({**catalog, "families": hit})
            compact = []
            for row in families:
                row = dict(row)
                sources = row.pop("size_sources", None)
                if isinstance(sources, dict):
                    row["size_sources_count"] = len(sources)
                compact.append(row)
            return _dumps({**catalog, "families": compact})
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def make_standard_part(family: str, size: str, length_mm: Optional[float] = None,
                           name: Optional[str] = None, options: Optional[dict] = None) -> str:
        """Build a standard hardware part as a NEW editable part doc from the catalog.

        family : a catalog key from list_standard_parts (e.g. "shcs", "hex_nut", "washer").
        size   : a size string for that family (e.g. "M5"). length_mm where the family needs it.
        Returns the new part's doc_id (and makes it current) so you can drop it into an assembly
        or export it — PLUS `bbox` (min/max/size/center, mm) and a `datum` (base_center + axis)
        so you can position it with the `transform` feature WITHOUT a measure round-trip. Standard
        parts seat their base at z=0 with the axis along +Z, so translate `datum.base_center` to
        the seat point. (Tip: transform's `body` selector targets a named body — see cad_guide.)
        """
        try:
            params: dict = {"family": family, "size": size}
            if length_mm is not None:
                params["length_mm"] = length_mm
            if name:
                params["name"] = name
            if options:
                params["options"] = options
            r = cb.call("parts_make", params)
            if not r.get("ok"):
                return _dumps({"ok": False, "error": r.get("error", "parts_make failed")})
            _CUR["doc_id"] = r.get("doc_id")
            _publish_current(r.get("doc_id"))
            _autosave(r.get("doc_id"), r.get("name"))
            # bbox + datum let the caller position this part in an assembly without a
            # measure round-trip (A-1): standard parts seat base at z=0, axis +Z.
            return _dumps({"ok": True, "doc_id": r.get("doc_id"), "name": r.get("name"),
                           "meta": r.get("meta"), "volume": r.get("volume"),
                           "bbox": r.get("bbox"), "datum": r.get("datum")})
        except Exception as e:  # noqa: BLE001
            return _err(e)
