"""CAM (computer-aided machining) MCP tools — toolpath generation, feeds & speeds,
material-removal simulation, and post-processed G-code, driven through the C++ core
(libchudware ``cam_*`` RPCs). Mirrors the in-app CAM workspace.

Call ``cad_guide("cam")`` for the workflow. The typical loop:
    cam_new_job -> cam_add_tool -> cam_extract (stock/holes/regions from the part)
    -> cam_add_setup -> cam_add_operation -> cam_generate -> cam_simulate -> cam_post.

Registered onto the FastMCP instance by ``register_cam_tools(mcp)``.
"""
from __future__ import annotations

import html
import os
import re
from typing import Any, Optional

from mcp.server.fastmcp import FastMCP

from services.paths import scratch_file

from . import core_bridge as cb
from ._envelopes import dumps as _dumps, error_payload
from .core_bridge import CoreError
from .cad_common import (  # engine-side registry env default + model-dialect guards
    _describe_type, _sanitize_output_path, _wire_materials_registry,
    coerce_json_or_repr, require_mapping,
)
from .cad_tools import _CUR  # the "current part" doc_id (shared with the modeling tools)

# The "current CAM job" so single-argument calls just work.
_CAM: dict = {"doc_id": None}
# Every job this process created or opened, oldest first, except a reopened one that does
# not say which file it machines. The engine cannot list its CAM jobs, and
# cam_cost_estimate needs the ones that machine a given part.
_KNOWN_JOBS: list[str] = []


def _set_job(doc_id: Optional[str], part_known: bool = True) -> None:
    """Make `doc_id` the current CAM job."""
    _CAM["doc_id"] = doc_id
    if doc_id and part_known and doc_id not in _KNOWN_JOBS:
        _KNOWN_JOBS.append(doc_id)

# Point the C++ core at the bundled materials registry at IMPORT time:
# the CuttingDB folds the registry's ``cam`` sub-sections in, and material_cam_id /
# material_resolve_key (used by _resolve_cam_material) read it. Import time matters — the
# core caches the registry once per process, so the env must be set before the first
# engine RPC can spawn/attach an engine without it.
_wire_materials_registry()


def _cam_material_ids() -> list[str]:
    """The engine CuttingDB ids (cam_materials): the one list of machinable materials."""
    rows = cb.call("cam_materials", {}).get("materials") or []
    return [str(r.get("id")) for r in rows if isinstance(r, dict) and r.get("id")]


def _resolve_cam_material(material: str) -> tuple[str, Optional[str]]:
    """Map a material id/alias to the CuttingDB group id the feeds calculator resolves.

    Accepts a CuttingDB id (``cam_materials``: aluminum, carbon_fiber, g10, ...) or any
    registry material ID/alias that folds onto one ("6061", "CFRP plate", "FR4"). Anything
    else is REFUSED with the valid ids: machining one material with another's cutting data
    (the old silent fallback) is how a carbon-fibre job got aluminium-derived numbers.
    Returns (resolved_id, note); note is always None now and kept for callers."""
    m = str(material or "").strip() or "aluminum"
    # A registry cam fold-in always names a CuttingDB group (the core refuses any other).
    gid = cb.call("material_cam_id", {"name": m}).get("result")
    if gid:
        return gid, None
    ids = _cam_material_ids()
    if m in ids:
        return m, None
    low = m.lower().replace("-", "_").replace(" ", "_")
    for i in ids:
        if low == i or low.replace("fibre", "fiber") == i:
            return i, None
    known = cb.call("material_resolve_key", {"name": m}).get("result")
    why = (f"registry material '{known}' has no cutting data" if known
           else f"unknown material '{m}'")
    raise ValueError(f"{why}; nothing was changed. Use a cam_materials id: {', '.join(ids)} "
                     "(or a registry alias of one, e.g. 6061, CFRP, FR4)")


def _err(e: Exception) -> str:
    if isinstance(e, CoreError):
        return _dumps(error_payload(str(e), code=e.code, detail=e.detail))
    return _dumps(error_payload(f"{type(e).__name__}: {e}"))


def _job_stats(tree: Optional[dict]) -> Optional[dict]:
    """Dense counts from a cam_apply_ops/cam_tree ``tree`` blob — tools/setups/operations —
    so mutating tools can confirm a measurable job size instead of echoing the whole nested
    tree (which cam_job_tree already exists to fetch on demand)."""
    if not isinstance(tree, dict):
        return None
    setups = tree.get("setups") or []
    n_ops = sum(len((su or {}).get("operations") or []) for su in setups if isinstance(su, dict))
    return {"tools": len(tree.get("tools") or []), "setups": len(setups), "operations": n_ops}


def _job() -> str:
    d = _CAM["doc_id"]
    if not d:
        raise ValueError("No current CAM job. Call cam_new_job first.")
    return d


def _apply(ops: list) -> dict:
    """Apply a batch of cam_apply_ops edits and trim the (potentially large) echoed job
    ``tree`` down to dense ``job_stats`` counts — callers layer a specific ``changes``
    summary on top of this (see cam_add_tool / cam_add_setup / etc.)."""
    r = cb.call("cam_apply_ops", {"doc_id": _job(), "base_revision": -1, "ops": ops})
    stats = _job_stats(r.pop("tree", None))
    if stats is not None:
        r["job_stats"] = stats
    return r


def add_tool_from_dict(tool: dict) -> dict:
    """Add (or replace by number) one tool in the current CAM job's library.

    Module-level seam shared by ``cam_add_tool`` and the parts-library
    ``cam_tool_import`` tool (services/mcp/parts_tools.py). Fills the same
    defaults cam_add_tool historically applied; raises when no CAM job is
    current, or when ``type`` is not a tool type the engine knows (callers
    surface both as data)."""
    # LIVE-DIALECT guard: `dict(tool or {})` crashes on a stringified tool dict (a bare
    # ValueError with no naming of the offence) — this seam is shared with parts_tools.py's
    # cam_tool_import, which forwards a model-supplied `tool` verbatim. Coerce first.
    t = dict(require_mapping(tool, "tool", "a tool dict, e.g. {'number':1,'type':'endmill_flat'}")) if tool else {}
    number = int(t.get("number", 0))
    # VALUE guard (not a shape guard): tool_type_from_string falls back to a FLAT ENDMILL
    # for anything it does not recognise, so a wrong-but-plausible type silently rewrites
    # the tool AND the cutting-data class feeds/speeds resolves from it. Canonicalize here,
    # before the name is derived from it, so the record and its label agree.
    t["type"] = _resolve_tool_type(t.get("type") or "endmill_flat")
    t.setdefault("diameter", 6.0)
    t.setdefault("flutes", 2)
    t.setdefault("corner_radius", 0.0)
    t.setdefault("tool_material", "carbide")
    t.setdefault("tip_angle", 0.0)
    t.setdefault("thread_pitch", 0.0)
    if not t.get("name"):
        t["name"] = f"T{number} {t['type']}"
    t["number"] = number
    r = _apply([{"op": "add_tool", "tool": t}])
    stats = r.get("job_stats") or {}
    r["changes"] = (f"tool #{number} added ({t['type']}, \u2300{t['diameter']:g}mm, "
                     f"{t['flutes']}fl); library now has {stats.get('tools', '?')} tool(s)")
    return r


def existing_tool_numbers() -> list[int]:
    """Tool numbers already present in the current CAM job's library (sorted).

    Reads the same job tree ``cam_job_tree`` renders. Raises when no CAM job
    is current."""
    r = cb.call("cam_tree", {"doc_id": _job()})
    tree = r.get("tree") if isinstance(r.get("tree"), dict) else r
    nums: list[int] = []
    for t in (tree.get("tools") or []):
        try:
            nums.append(int(t.get("number")))
        except (TypeError, ValueError, AttributeError):
            continue
    return sorted(set(nums))


# ───────────────── tool `type` value guard (silent-fall-through class) ────────────────────
#
# core/cam/model.cpp:100 resolves the string with
#     ToolType tool_type_from_string(const std::string& s)
#         { return lookup_rev(kTool, s, ToolType::EndmillFlat); }
# — an unknown value falls back to a FLAT ENDMILL, silently. Nothing downstream ever sees
# the string the caller wrote, so the tool record, the cutting-data class the feeds/speeds
# calculator resolves, and every rpm/feed derived from it are all wrong while the call
# reports success. Measured against this engine (2026-07-29), stored `type` in cam_tree:
#     "drill"     -> drill          (correct)
#     "ball"      -> endmill_flat   (a ball nose became a flat endmill)
#     "DRILL"     -> endmill_flat   (case alone silently changed the tool)
#     "driller"   -> endmill_flat   name kept "T5 driller", type did not
# `cutter_type='drill'` reconciles onto this parameter, so the plausible-but-wrong value is
# exactly what arrives. A rejection costs one turn; wrong feeds/speeds cost a part, so the
# value is validated strictly here.
#
#: Mirror of core/cam/model.cpp's kTool table (all 24 rows, in table order). Used as the
#: floor when the engine is unreachable; the live ``cam_tool_types`` RPC is folded in below
#: so a type the engine gains is never rejected by a stale copy of this list.
_TOOL_TYPES_KTOOL = (
    "endmill_flat", "endmill_ball", "endmill_bull", "chamfer_mill", "face_mill", "vbit",
    "slot_mill", "dovetail_mill", "thread_mill", "drill", "spot_drill", "center_drill",
    "tap", "reamer", "boring_bar", "turning_general", "grooving_tool", "threading_tool",
    "parting_tool", "boring_bar_id", "laser_head", "plasma_torch", "waterjet_head", "probe",
)
#: Equivalent spellings a caller plausibly writes for a type that exists. Every entry maps
#: to the tool the words plainly mean — never a near-miss guess (a bare "mill" or "cutter"
#: names no specific tool and stays rejected, because picking one would be the very silent
#: substitution this guard exists to stop).
_TOOL_TYPE_ALIASES = {
    "flat": "endmill_flat", "endmill": "endmill_flat", "end_mill": "endmill_flat",
    "flat_endmill": "endmill_flat", "endmill_square": "endmill_flat",
    "square_endmill": "endmill_flat", "flatmill": "endmill_flat",
    "ball": "endmill_ball", "ballnose": "endmill_ball", "ball_nose": "endmill_ball",
    "ballmill": "endmill_ball", "ball_endmill": "endmill_ball",
    "ball_end_mill": "endmill_ball", "endmill_ballnose": "endmill_ball",
    "bull": "endmill_bull", "bullnose": "endmill_bull", "bull_nose": "endmill_bull",
    "torus": "endmill_bull", "toroidal": "endmill_bull", "corner_radius": "endmill_bull",
    "chamfer": "chamfer_mill", "chamfermill": "chamfer_mill",
    "facemill": "face_mill", "shell_mill": "face_mill",
    "v_bit": "vbit", "vcarve": "vbit", "engraver": "vbit", "engraving_bit": "vbit",
    "slotmill": "slot_mill", "slotting_mill": "slot_mill",
    "dovetail": "dovetail_mill",
    "threadmill": "thread_mill", "thread_milling_cutter": "thread_mill",
    "drill_bit": "drill", "twist_drill": "drill", "driller": "drill", "jobber": "drill",
    "spotdrill": "spot_drill", "spotting_drill": "spot_drill",
    "centerdrill": "center_drill", "centre_drill": "center_drill",
    "tapping_tool": "tap", "thread_tap": "tap",
    "boringbar": "boring_bar", "boring": "boring_bar",
    "id_boring_bar": "boring_bar_id", "internal_boring_bar": "boring_bar_id",
    "turning_tool": "turning_general", "turning": "turning_general",
    "grooving": "grooving_tool", "groover": "grooving_tool",
    "threading": "threading_tool",
    "parting": "parting_tool", "parting_blade": "parting_tool", "cutoff": "parting_tool",
    "laser": "laser_head", "plasma": "plasma_torch", "waterjet": "waterjet_head",
    "probe_tool": "probe", "touch_probe": "probe",
}
#: Engine-reported ids, folded in on first use (the RPC is authoritative; the mirror above
#: only guarantees the guard still works when the engine cannot be reached).
_TOOL_TYPES_CACHE: dict = {"ids": None}


def _tool_type_vocabulary() -> tuple[str, ...]:
    """Accepted ``type`` ids: the engine's own ``cam_tool_types`` list unioned with the
    kTool mirror.

    The engine's answer is cached (the enum cannot change while it runs), but ONLY when the
    RPC actually answered — a momentarily-unreachable engine must not pin the mirror-only
    floor for the rest of the process."""
    ids = _TOOL_TYPES_CACHE["ids"]
    if ids is not None:
        return ids
    live: list[str] = []
    try:
        for row in (cb.call("cam_tool_types", {}).get("tool_types") or []):
            tid = row.get("id") if isinstance(row, dict) else row
            if isinstance(tid, str) and tid:
                live.append(tid)
    except Exception:  # noqa: BLE001 — engine unreachable; the mirror alone is the floor
        return tuple(_TOOL_TYPES_KTOOL)
    ids = tuple(_TOOL_TYPES_KTOOL) + tuple(t for t in live if t not in _TOOL_TYPES_KTOOL)
    _TOOL_TYPES_CACHE["ids"] = ids
    return ids


def _resolve_tool_type(value: Any) -> str:
    """Validate a CAM tool ``type``, case/whitespace-insensitively.

    A canonical id passes through unchanged; a plain equivalent spelling is mapped. Anything
    else raises ValueError naming the whole vocabulary, because the engine would otherwise
    substitute a flat endmill and feed the wrong cutting-data class to feeds/speeds."""
    raw = value if isinstance(value, str) else ("" if value is None else str(value))
    word = raw.strip().lower()
    vocab = _tool_type_vocabulary()
    if word in vocab:
        return word
    canon = _TOOL_TYPE_ALIASES.get(word)
    if canon in vocab:
        return canon
    raise ValueError(
        f"unknown tool type {raw!r} — no tool was added. Use one of: "
        + ", ".join(vocab)
        + " (cam_tool_types() lists them with their cutting-data class). Short forms are "
        "accepted too: flat|endmill -> endmill_flat; ball|ballnose -> endmill_ball; "
        "bull|bullnose -> endmill_bull; chamfer -> chamfer_mill; facemill -> face_mill; "
        "v_bit|vcarve -> vbit; drill_bit|twist_drill -> drill. An unrecognised type does "
        "NOT error in the engine: it silently becomes endmill_flat, so the feeds/speeds "
        "you get back would be a flat endmill's.")


# ───────────────── extract `kind` value guard (same silent-fall-through) ───────────────────
#
# core/cam/extract.cpp:343-366 chains if/else-if on `kind` and its final ``else`` is the
# "all" payload — so an unrecognised kind quietly returns "all" instead of what was asked
# for. Measured (2026-07-29) on a 50x50x10 plate, response keys:
#     kind="section"  -> [bbox, regions]                    the planar regions asked for
#     kind="regions"  -> [bbox, holes, mesh, points, stock]  NO regions at all
#     kind="STOCK"    -> [bbox, holes, mesh, points, stock]  case alone changed the answer
# The consequence is milder than a wrong tool (a caller reading ["regions"] gets a KeyError
# rather than bad geometry), but it is the same defect, so it gets the same treatment.
_EXTRACT_KINDS = ("all", "stock", "mesh", "section", "sections", "pockets", "holes", "profile",
                  "walls", "wrap")
_EXTRACT_KIND_ALIASES = {
    "pocket": "pockets", "cavities": "pockets",
    "regions": "section", "region": "section", "slice": "section",
    "cross_section": "section", "z_section": "section",
    "levels": "sections", "waterline": "sections", "z_levels": "sections",
    "slices": "sections",
    "drill_points": "holes", "drills": "holes", "hole": "holes", "points": "holes",
    "silhouette": "profile", "turning_profile": "profile",
    "bbox": "stock", "bounds": "stock", "stock_bounds": "stock",
    "triangles": "mesh", "tessellation": "mesh", "tris": "mesh",
    "everything": "all", "": "all",
}


def _resolve_extract_kind(value: Any) -> str:
    """Validate a ``cam_extract`` kind, case/whitespace-insensitively."""
    raw = value if isinstance(value, str) else ("" if value is None else str(value))
    word = raw.strip().lower()
    if word in _EXTRACT_KINDS:
        return word
    canon = _EXTRACT_KIND_ALIASES.get(word)
    if canon:
        return canon
    raise ValueError(
        f"unknown extract kind {raw!r} — nothing was extracted. Use one of: "
        + " | ".join(_EXTRACT_KINDS)
        + ". Also accepted: regions|slice -> section; levels|waterline -> sections; "
        "drill_points|points -> holes; silhouette -> profile; bounds -> stock; "
        "triangles -> mesh. An unrecognised kind does NOT error in the engine: it returns "
        "the 'all' payload, which carries no `regions` and no `profile`.")


#: Geometry containers `cam_add_operation` forwards to the engine. An operation whose
#: geometry dict carries ONLY empty ones cannot generate a single move.
_GEOMETRY_SLOTS = ("regions", "contours", "open_paths", "points", "profile", "mesh")


#: What geometry={"extract": ...} can take from the part, and the slot each kind fills.
_EXTRACT_SLOTS = {"mesh": "mesh", "section": "regions", "profile": "profile", "walls": "rails"}


def _geometry_from_part(spec: Any) -> dict:
    """The geometry that ``{"extract": spec}`` stands for, read from the job's part in full. A
    cam_extract reply is cut at the result limit, which a mesh of a real part always exceeds."""
    spec = {"kind": spec} if isinstance(spec, str) else require_mapping(
        spec, "geometry.extract", 'a kind or a dict, e.g. {"kind": "section", "z": 5}')
    unknown = sorted(set(spec) - {"kind", "z", "deflection"})
    kind = _resolve_extract_kind(spec.get("kind"))
    if unknown or kind not in _EXTRACT_SLOTS:
        raise ValueError(f"geometry.extract takes kind ({'|'.join(_EXTRACT_SLOTS)}), z and deflection"
                         + (f", not {', '.join(unknown)}" if unknown else f"; kind was {kind!r}"))
    part = _job_part_doc()
    if not part:
        raise ValueError("geometry.extract reads the job's part, but there is none: build or open it first")
    params = {"doc_id": part, "kind": kind, "deflection": spec.get("deflection", 0.1)}
    if spec.get("z") is not None:
        params["z"] = spec["z"]
    slot = _EXTRACT_SLOTS[kind]
    found = cb.call("cam_extract_from_doc", params).get(slot)
    if not found:
        raise ValueError(f"geometry.extract found no {kind} in the job's part"
                         + (f" at z={spec['z']}" if "z" in params else ""))
    return {slot: found}


def _job_part_doc() -> Optional[str]:
    """The part document the current CAM job machines: its bound part, else the part file
    the job was saved with, opened, else (for a job with no binding, or no job yet) the
    current part."""
    d = _CAM.get("doc_id")
    if d:
        try:
            part = (cb.call("cam_tree", {"doc_id": d}).get("tree") or {}).get("part") or {}
        except Exception:  # noqa: BLE001
            part = {}
        bound = part.get("doc_id") if isinstance(part, dict) else None
        if bound:
            return str(bound)
        # A job opened from a .cam+ names its part by file (contracts/doc_ops.md §45).
        path = part.get("path") if isinstance(part, dict) else None
        if path and part.get("found"):
            try:
                opened = cb.call("doc_open", {"path": str(path), "reuse_open": True})
                if opened.get("doc_id"):
                    return str(opened["doc_id"])
            except Exception:  # noqa: BLE001
                pass
    return _CUR.get("doc_id")


def _step_from_document_file(path: str) -> str:
    """A .step+ (Chudware document) exported to a temp STEP the extractor reads. The file
    is opened privately (internal, detached: no GUI tab, no claim on its save path)."""
    from .cad_asm_tools import open_component_part  # noqa: PLC0415 - avoid an import cycle
    out = scratch_file("cam_doc.step")
    with open_component_part(path) as did:
        cb.call("export_file", {"doc_id": did, "path": out, "format": "step"})
    return out


def _materialize_offset_stock(st: dict) -> tuple[dict, Optional[str]]:
    """Turn an OFFSET stock into a concrete box around the current part's bbox.

    ``box_offset`` is the engine's default stock type AND the default this tool hands the
    core, but core/cam/stock_sim.cpp 181-190 resolves it from ``min``/``max`` — which a
    standalone CAM job (cam_new_job carries no model) never has. Measured live 2026-07-30:
    a setup created with the tool's own default stock simulated as
    ``{ok: false, error: "stock has zero extent", stock_volume_mm3: 0}`` while the SAME job
    with an explicit box gave stock 120000.0 / removed 41936.0 / machined 0.349. So the
    documented default ("a box-offset of the model bbox") silently produced an unsimulatable
    setup. Resolve the bbox here, which is exactly what the docstring already promises.
    """
    kind = str(st.get("type") or "").strip().lower()
    if kind not in ("box_offset", "cylinder_offset"):
        return st, None
    if st.get("min") is not None and st.get("max") is not None:
        return st, None            # the caller already pinned the extent
    try:
        doc = _job_part_doc()
        if not doc:
            return st, ("stock type 'box_offset' needs a part to offset and there is no "
                        "current part — simulation will report 'stock has zero extent'. "
                        "Build/open the part first, or pass an explicit "
                        "stock={'type':'box','min':[...],'max':[...]}.")
        box = ((cb.call("cam_extract_from_doc", {"doc_id": doc, "kind": "stock"})
                .get("stock") or {}).get("box") or {})
        lo, hi = box.get("min"), box.get("max")
        if not (isinstance(lo, list) and isinstance(hi, list) and len(lo) == 3 == len(hi)):
            return st, None
    except Exception as e:  # noqa: BLE001
        return st, (f"could not measure the current part to resolve the '{kind}' stock "
                    f"({type(e).__name__}: {e}); simulation may report a zero-extent stock")
    oxy = float(st.get("off_xy") or 0.0)
    otop = float(st.get("off_ztop") or 0.0)
    obot = float(st.get("off_zbot") or 0.0)
    out = dict(st)
    out["type"] = "box_offset"   # resolved extent; the allowances stay readable
    out["min"] = [lo[0] - oxy, lo[1] - oxy, lo[2] - obot]
    out["max"] = [hi[0] + oxy, hi[1] + oxy, hi[2] + otop]
    return out, (f"stock '{kind}' resolved against the current part's bbox to "
                 f"box min={out['min']} max={out['max']} (off_xy={oxy}, off_ztop={otop}, "
                 f"off_zbot={obot}) — an unresolved offset stock has no extent and "
                 f"simulates as 0 mm^3")


#: A posted line that commands machine motion: a G0/G1/G2/G3 word, or a bare axis word on a
#: modal-motion line (every dialect here emits `X1.234 Y5.678` continuation lines).
_MOTION_RE = re.compile(r"^\s*(?:N\d+\s+)?(?:G0*[0-3](?![\d.])|[XYZABCUVW]-?[\d.])")


def _motion_line_count(gcode: str) -> int:
    return sum(1 for ln in str(gcode or "").splitlines() if _MOTION_RE.match(ln))


def _cam_display(value: Any) -> str:
    if isinstance(value, float):
        return f"{value:g}"
    if isinstance(value, (list, tuple)):
        return "[" + ", ".join(_cam_display(item) for item in value) + "]"
    if isinstance(value, dict):
        return ", ".join(f"{key}={_cam_display(item)}" for key, item in value.items())
    return str(value)


def _wcs_display(wcs: Any) -> str:
    if not isinstance(wcs, dict):
        return _cam_display(wcs) if wcs not in (None, "") else ""
    offset = wcs.get("offset")
    label = f"G{int(offset)}" if isinstance(offset, (int, float)) else ""
    sub = wcs.get("offset_sub")
    if sub:
        label += f".1 P{int(sub)}"
    origin = wcs.get("origin")
    if origin is not None:
        label += (": " if label else "") + f"origin {_cam_display(origin)}"
    return label


def _stock_display(stock: Any) -> str:
    if not isinstance(stock, dict):
        return _cam_display(stock) if stock not in (None, "") else ""
    pieces = []
    stock_type = stock.get("type")
    if stock_type:
        pieces.append(str(stock_type))
    lo, hi = stock.get("min"), stock.get("max")
    if (isinstance(lo, (list, tuple)) and isinstance(hi, (list, tuple))
            and len(lo) >= 3 and len(hi) >= 3):
        try:
            size = [float(hi[i]) - float(lo[i]) for i in range(3)]
            pieces.append(" x ".join(f"{axis:g}" for axis in size) + " mm")
        except (TypeError, ValueError):
            pieces.append(f"min {_cam_display(lo)} / max {_cam_display(hi)}")
    elif stock.get("radius") is not None and stock.get("height") is not None:
        pieces.append(
            f"diameter {2 * float(stock['radius']):g} x {_cam_display(stock['height'])} mm")
    material = stock.get("material")
    if material:
        pieces.append(str(material))
    return " — ".join(pieces)


def _first_present(mapping: Any, names: tuple[str, ...]) -> Any:
    if not isinstance(mapping, dict):
        return None
    for name in names:
        value = mapping.get(name)
        if value not in (None, "", [], {}):
            return value
    for container in ("extra", "cutting_overrides"):
        nested = mapping.get(container)
        if not isinstance(nested, dict):
            continue
        for name in names:
            value = nested.get(name)
            if value not in (None, "", [], {}):
                return value
    return None

def _tool_holder_display(tool: dict) -> str:
    holder = _first_present(tool, ("holder", "holder_name", "holder_id"))
    if holder is not None:
        return _cam_display(holder)
    dims = []
    for key, label in (("holder_diameter", "diameter"), ("holder_length", "length")):
        value = tool.get(key)
        if isinstance(value, (int, float)) and value > 0:
            dims.append(f"{label} {_cam_display(value)} mm")
    return ", ".join(dims)


def _tool_stickout_display(tool: dict) -> str:
    value = _first_present(
        tool, ("stickout", "stickout_mm", "tool_stickout", "tool_stickout_mm"))
    return f"{_cam_display(value)} mm" if value is not None else ""


def _setup_sheet_details(tree: dict) -> tuple[str, str]:
    html_parts = [
        "<section class='operator-details'><h2>Setup, Stock &amp; Fixture Details</h2>"
    ]
    text_parts = ["", "SETUP, STOCK & FIXTURE DETAILS"]
    wrote = False
    for setup in tree.get("setups") or []:
        if not isinstance(setup, dict):
            continue
        name = str(setup.get("name") or setup.get("id") or "Setup")
        wcs = _wcs_display(setup.get("wcs"))
        datum = _first_present(setup, ("datum", "datum_notes", "datum_note"))
        fixture = _first_present(
            setup, ("fixturing", "fixture", "fixture_notes", "fixture_note"))
        stock = _stock_display(setup.get("stock"))
        html_parts.append(f"<h3>{html.escape(name)}</h3><dl>")
        text_parts.append(f"  {name}")
        for label, value in (
            ("WCS", wcs),
            ("Datum", datum),
            ("Stock", stock),
            ("Fixture notes", fixture),
        ):
            if value not in (None, ""):
                shown = _cam_display(value)
                html_parts.append(
                    f"<dt><b>{html.escape(label)}</b></dt><dd>{html.escape(shown)}</dd>")
                text_parts.append(f"    {label}: {shown}")
                wrote = True
        html_parts.append("</dl>")
        operations = [op for op in (setup.get("operations") or []) if isinstance(op, dict)]
        if operations:
            html_parts.append(
                "<table><tr><th>#</th><th>Operation</th><th>WCS</th><th>Datum</th>"
                "<th>Fixture notes</th></tr>")
            text_parts.append("    OPERATIONS — WCS / DATUM / FIXTURE")
            for index, operation in enumerate(operations, 1):
                op_name = str(operation.get("name") or operation.get("id") or f"Operation {index}")
                op_wcs = _wcs_display(operation.get("wcs") or setup.get("wcs"))
                op_datum = _first_present(
                    operation, ("datum", "datum_notes", "datum_note")) or datum or ""
                op_fixture = _first_present(
                    operation, ("fixturing", "fixture", "fixture_notes", "fixture_note"),
                ) or fixture or ""
                values = [str(index), op_name, op_wcs, _cam_display(op_datum),
                          _cam_display(op_fixture)]
                html_parts.append("<tr>" + "".join(
                    f"<td>{html.escape(value)}</td>" for value in values) + "</tr>")
                text_parts.append(
                    f"      {index}. {op_name} | WCS: {op_wcs} | Datum: "
                    f"{_cam_display(op_datum)} | Fixture: {_cam_display(op_fixture)}")
                wrote = True
            html_parts.append("</table>")
    tools = [tool for tool in (tree.get("tools") or []) if isinstance(tool, dict)]
    tool_rows = []
    for tool in tools:
        holder = _tool_holder_display(tool)
        stickout = _tool_stickout_display(tool)
        if holder or stickout:
            tool_rows.append((tool, holder, stickout))
    if tool_rows:
        html_parts.append(
            "<h2>Tool Holder &amp; Stickout</h2><table><tr><th>T#</th><th>Tool</th>"
            "<th>Holder</th><th>Stickout</th></tr>")
        text_parts.extend(["", "TOOL HOLDER & STICKOUT"])
        for tool, holder, stickout in tool_rows:
            number = _cam_display(tool.get("number", ""))
            name = str(tool.get("name") or tool.get("type") or "")
            html_parts.append("<tr>" + "".join(
                f"<td>{html.escape(value)}</td>"
                for value in (number, name, holder, stickout)) + "</tr>")
            text_parts.append(
                f"  T{number} {name} | Holder: {holder} | Stickout: {stickout}")
            wrote = True
        html_parts.append("</table>")
    html_parts.append("</section>")
    if not wrote:
        return "", ""
    return "".join(html_parts), "\n".join(text_parts) + "\n"


def _enrich_setup_sheet(result: Any, tree_response: Any) -> Any:
    if not isinstance(result, dict):
        return result
    tree = tree_response.get("tree") if isinstance(tree_response, dict) else None
    if not isinstance(tree, dict) and isinstance(tree_response, dict):
        tree = tree_response
    if not isinstance(tree, dict):
        return result
    html_detail, text_detail = _setup_sheet_details(tree)
    if not html_detail and not text_detail:
        return result
    enriched = dict(result)
    base_html = enriched.get("html")
    if isinstance(base_html, str) and html_detail:
        marker = "</body>"
        enriched["html"] = (
            base_html.replace(marker, html_detail + marker, 1)
            if marker in base_html else base_html + html_detail
        )
    base_text = enriched.get("text")
    if isinstance(base_text, str) and text_detail:
        enriched["text"] = base_text.rstrip() + "\n" + text_detail
    return enriched


def register_cam_tools(mcp: FastMCP) -> None:
    """Attach the CAM toolpath/post/sim tools to the FastMCP server."""

    # Point the core's CuttingDB at the bundled materials registry before any cam RPC
    # triggers the lazy CuttingDB::builtin() singleton, so cam_materials reflects the registry.
    _wire_materials_registry()

    # ------------------------------------------------------------------ job lifecycle
    @mcp.tool()
    def cam_new_job(name: str = "CAM Job", post: str = "grbl", part_doc_id: str = "") -> str:
        """Create a new CAM machining job and make it current. `post` is the default
        controller dialect (grbl|linuxcnc|fanuc|haas|mach3|marlin|siemens|centroid;
        see cam_post_dialects). The job is BOUND to the part it machines: `part_doc_id`,
        or the current part when omitted. cam_extract (without path=) and cam_simulate's
        gouge check read that part, whichever part is current later. Returns the job tree
        + doc_id."""
        try:
            part = str(part_doc_id or "").strip() or _CUR.get("doc_id") or ""
            params: dict = {"name": name, "post": post}
            if part:
                params["part"] = {"doc_id": part}
            r = cb.call("cam_new", params)
            _set_job(r.get("doc_id"))
            r["changes"] = (f"created CAM job '{name}' (post={post}, doc_id={r.get('doc_id')}"
                             + (f", part={part}" if part else ", no part bound") + ")")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_job_tree() -> str:
        """The current CAM job tree: setups, their stock/wcs/machine, operations, and the
        tool library, plus counts. Read this to see the job state."""
        try:
            return _dumps(cb.call("cam_tree", {"doc_id": _job()}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_undo() -> str:
        """Undo the last CAM edit on the active job (ops, tools, setups, stock)."""
        try:
            r = cb.call("cam_undo", {"doc_id": _job()})
            stats = _job_stats(r.pop("tree", None))
            if stats is not None:
                r["job_stats"] = stats
            r["changes"] = ("nothing to undo" if r.get("noop")
                             else f"undid last CAM edit -> revision {r.get('revision')}")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_redo() -> str:
        """Redo the last undone CAM edit on the active job."""
        try:
            r = cb.call("cam_redo", {"doc_id": _job()})
            stats = _job_stats(r.pop("tree", None))
            if stats is not None:
                r["job_stats"] = stats
            r["changes"] = ("nothing to redo" if r.get("noop")
                             else f"redid last undone CAM edit -> revision {r.get('revision')}")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ tools / stock / setup
    @mcp.tool()
    def cam_add_tool(number: int, type: str = "endmill_flat", diameter: float = 6.0,
                     flutes: int = 2, corner_radius: float = 0.0, name: str = "",
                     tool_material: str = "carbide", tip_angle: float = 0.0,
                     thread_pitch: float = 0.0, lead_angle: float = 0.0) -> str:
        """Add (or replace by number) a tool in the library. type: endmill_flat|endmill_ball|
        endmill_bull|chamfer_mill|face_mill|vbit|slot_mill|dovetail_mill|thread_mill|drill|
        spot_drill|center_drill|tap|reamer|boring_bar|boring_bar_id|turning_general|
        grooving_tool|threading_tool|parting_tool|laser_head|plasma_torch|waterjet_head|
        probe (cam_tool_types lists all, with each one's cutting-data class).

        Turning inserts: corner_radius = nose radius, tip_angle = the insert's included angle
        (80 C, 55 D, 35 V; default 80) and lead_angle = the main edge's approach angle (default
        95). Together they set how steeply the insert can dive into a profile; a grooving or
        parting tool's diameter is its insert width.

        An unknown type is REJECTED, naming the vocabulary: the engine would otherwise
        substitute a flat endmill without a word, and every feed/speed derived from the
        tool would be a flat endmill's. Plain short forms are mapped (ball|ballnose ->
        endmill_ball, flat|endmill -> endmill_flat, chamfer -> chamfer_mill, ...)."""
        try:
            tool = {"number": number, "type": type, "diameter": diameter, "flutes": flutes,
                    "corner_radius": corner_radius, "name": name,
                    "tool_material": tool_material, "tip_angle": tip_angle, "thread_pitch": thread_pitch,
                    "lead_angle": lead_angle}
            return _dumps(add_tool_from_dict(tool))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_add_setup(name: str = "Setup1", machine: str = "mill3", material: str = "aluminum",
                      stock: Optional[dict] = None, wcs: Optional[dict] = None,
                      machine_profile: str = "", kinematics: Optional[dict] = None,
                      has_coolant: Optional[bool] = None,
                      workholding: Optional[dict] = None, machine_head: str = "",
                      set_post: bool = True) -> str:
        """Add a machining setup (a stock + WCS + machine/platform). machine: mill3|mill4|mill5|
        router|lathe|millturn|laser|plasma|waterjet. `material` accepts any engine materials
        registry ID/alias (e.g. "aluminum_6061_t6", "6061", "CFRP plate", "FR4") or a CuttingDB id
        from cam_materials ("aluminum", "steel_mild", "carbon_fiber", "g10") — a registry id is
        translated to the group whose feeds/speeds the calculator uses. A material with no cutting
        data is REFUSED with the valid ids (never machined with another material's numbers). `stock` is a stock dict (e.g. from cam_extract(kind="stock")["stock"]["box"]
        -> {"type":"box","min":[...],"max":[...]}), defaulting to a box-offset of the model bbox.
        `wcs` {"origin":[x,y,z]} is the point, in part coordinates, that the posted program calls
        zero; it does not move the stock, geometry or heights, which stay in part coordinates.
        `machine_profile` (optional): a machine id from the machining library
        (cam_library_search(kind="machine"): shipped profiles such as "shapeoko3_xl_hdz",
        "haas_umc750", "langmuir_crossfire_pro", the built-ins "haas_vf2"/"trunnion_5ax", and the
        user's own) — the setup gets that machine's full envelope (travel, rapids, rpm/feed
        clamps, coolant, kerf, speed dial, rotary `kinematics`), and unless `set_post=False` the
        job posts with the machine's controller dialect and its controller settings.
        `machine_head`: which toolhead of the profile is fitted (e.g. "plasma_torch",
        "vfd_65mm", "diode_laser"); default = the profile's default head. A laser/plasma head
        turns the setup into that kind of machine. `kinematics` (optional) describes the machine's rotaries directly:
        {"type":"table_table"|"head_table"|"head_head", "primary":{letter,direction,point,min_deg,
        max_deg,continuous}, "secondary":{...} (omit for a 4th axis), "tcp":bool} — table axis
        points are in program coordinates, head axis points relative to the spindle gauge point.
        `has_coolant`: whether the machine has flood/mist coolant. Routers, lasers,
        plasma and waterjets default to none, mills and lathes to yes; operation coolant is posted
        only when the machine has it (cam_post warns when it drops one).
        `workholding` (lathes, optional): {"kind": "three_jaw_chuck"|
        "four_jaw_chuck"|"collet"|"between_centers", "body_face_z", "jaw_length", "grip_radius",
        "safety_margin", "tailstock", "tailstock_z", "tailstock_radius"} in part Z; turning
        toolpaths that would enter the jaws or the tailstock centre are refused (roughing stops
        short with a warning).
        Returns the new setup_id (+ a material_note when the id has no dedicated feeds row)."""
        try:
            resolved, note = _resolve_cam_material(material)
            # LIVE-DIALECT guard: `dict(stock or {...})` crashes on a stringified stock dict.
            stock = require_mapping(stock, "stock", "a stock dict, e.g. {'type':'box_offset'}") if stock else None
            st = dict(stock or {"type": "box_offset", "off_ztop": 1.0})
            st["material"] = resolved
            mach: dict = {"kind": machine}
            if has_coolant is not None:
                mach["has_coolant"] = bool(has_coolant)
            mp = str(machine_profile or "").strip()
            profile: dict = {}
            if mp:
                try:
                    profile = cb.call("cam_library_get", {"kind": "machine", "id": mp,
                                                          "head": str(machine_head or "").strip()})
                except Exception as e:  # noqa: BLE001
                    raise ValueError(
                        f"machine profile '{mp}' unavailable: {e} (cam_library_search(kind='machine') "
                        "lists the profiles)") from e
                if not isinstance(profile, dict) or not isinstance(profile.get("machine"), dict):
                    raise ValueError(f"machine profile '{mp}' unavailable: cam_library_get returned no machine")
                # The profile's Machine with its toolhead fitted; explicit arguments win.
                mach = dict(profile["machine"])
                if has_coolant is not None:
                    mach["has_coolant"] = bool(has_coolant)
            if kinematics:
                mach["kinematics"] = require_mapping(
                    kinematics, "kinematics",
                    "a kinematics dict, e.g. {'type':'table_table','primary':{'letter':'A'}}")
            st, stock_note = _materialize_offset_stock(st)
            setup = {"name": name, "machine": mach, "stock": st}
            if wcs:
                # LIVE-DIALECT guard: a stringified `wcs` would otherwise pass through
                # untouched to the engine and produce a contentless engine-side rejection.
                setup["wcs"] = require_mapping(wcs, "wcs", "a WCS dict, e.g. {'origin':[x,y,z]}")
            if workholding:
                setup["workholding"] = require_mapping(
                    workholding, "workholding", "a workholding dict, e.g. {'kind':'three_jaw_chuck'}")
            ops = [{"op": "add_setup", "setup": setup, "ref": "_s"}]
            if profile and set_post and profile.get("post_dialect"):
                ops.append({"op": "set_post", "post": profile["post_dialect"],
                            "post_options": {"overrides": profile.get("post_overrides") or {}}})
            r = _apply(ops)
            r["setup_id"] = r.get("id_map", {}).get("_s")
            if profile:
                r["machine_profile"] = {"id": mp, "head": profile.get("head") or "",
                                        "post_dialect": profile.get("post_dialect"),
                                        "verified": bool(profile.get("verified")),
                                        "fit_warnings": profile.get("fit") or []}
                if not profile.get("verified"):
                    r["machine_note"] = ("profile limits are starting values from public specs; "
                                         "measure the machine and save a copy with verified=true")
            if note:
                r["material_note"] = note
            if stock_note:
                r["stock_note"] = stock_note
            stats = r.get("job_stats") or {}
            r["changes"] = (f"setup '{name}' added (machine={mach.get('kind')}, "
                             f"material={resolved}, stock={st.get('type')}); "
                             f"job now has {stats.get('setups', '?')} setup(s)")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_set_stock(setup_id: str, stock: dict) -> str:
        """Set/replace a setup's stock. stock types: box | box_offset | cylinder |
        cylinder_offset | from_solid | from_sim (see cad_guide('cam')).
        from_sim form: {"type":"from_sim","setup_id":"<id>"} uses the remaining
        stock mesh from a prior cam_simulate of that setup."""
        try:
            # LIVE-CRASH guard (identical shape to run-97813015264134's `'str' object has
            # no attribute 'get'`): `stock.get(...)` below blows up on a stringified stock
            # dict with a bare AttributeError. Coerce/type-check first.
            stock = require_mapping(stock, "stock", "a stock dict, e.g. {'type':'box',...}")
            stock, stock_note = _materialize_offset_stock(stock)
            r = _apply([{"op": "set_stock", "setup_id": setup_id, "stock": stock}])
            if stock_note:
                r["stock_note"] = stock_note
            r["changes"] = f"stock on setup {setup_id} set to type={stock.get('type', '?')}"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ operations
    @mcp.tool()
    def cam_add_operation(type: str, tool_number: int, setup_id: Optional[str] = None,
                          name: str = "", geometry: Optional[dict] = None,
                          heights: Optional[dict] = None, params: Optional[dict] = None) -> str:
        """Add a machining operation to a setup. type: face|contour2d|pocket2d|slot|chamfer2d|
        bore2d|engrave|adaptive2d|drill|thread_mill|parallel3d|contour3d|scallop3d|pencil3d|
        pocket3d|adaptive_clear3d|radial3d|spiral_finish3d|turn_face|turn_rough|turn_finish|
        turn_groove|turn_thread|turn_part|turn_drill|cut2d|probe|rotary_wrap|rotary4|swarf|
        multiaxis_finish (cam_op_types lists all).
        `geometry`: {regions|contours|open_paths|points|profile|mesh} (use cam_extract to get it;
        cam_nest for nested cut2d sheets), or {"extract": "mesh"} / {"extract": {"kind": "section",
        "z": 5}} (mesh|section|profile|walls) to read it from the job's part in full. Use that for
        every mesh, and whenever a cam_extract reply says it was cut; drill also
        takes `axes` (one per point, out of the material) for 5-axis holes, swarf `rails`
        [{"bottom":[[x,y,z]...],"top":[...]}]. 3+2: put params.wcs={"origin","z_dir","x_dir"} with
        a tilted z_dir on a mill4/mill5 setup; that op's regions/contours and heights are then in
        the tilted plane (meshes and points stay in part coordinates).
        `heights`: {clearance,retract,top,bottom}, absolute Z in PART coordinates, like the stock
        and the cam_extract geometry: an 8 mm pocket in a part whose top is Z20 is top=20,
        bottom=12, retract=25, clearance=35, wherever the WCS origin is. `params`: op fields
        (cam_op_types lists every name, per type, with units). Common ones: stepover, stepdown,
        stock_to_leave, direction (climb|conventional), rpm, feed, plunge (Z feed), ramp_feed,
        comp_side (outside|inside|on: outside keeps the part, cutting a region's boundary outside
        it and its holes inside them), lead_in/lead_out ({type:arc|line|tangent|none, radius,
        length}, or "none"/0/false, or a number = arc radius), ramp ({type:helix|zigzag|plunge,
        angle, diameter}: the helix diameter is clamped to fit the pocket), tab_count/tab_width/
        tab_height. bore2d takes `diameter` (or geometry.holes [{x,y,dia}] from
        cam_extract(kind="holes")) and helixes out to it. engrave with a vbit takes
        extra={"vcarve": 1} to V-carve geometry.regions (depth from the local width). An unknown name is REFUSED with the
        valid ones (plunge_feed -> plunge, helix_radius -> ramp.diameter, ...), never dropped.
        `params.extra` may carry `datum` and `fixture_notes`; cam_setup_sheet prints them beside
        this operation's effective WCS. Feeds/speeds auto-resolve from material+tool unless you
        pin rpm/feed/etc in params.
        """
        try:
            # LIVE-DIALECT guard: `geometry.get(k)` below (and the bare `op.update(params)`)
            # crash on stringified dicts — same shape as the run-97813015264134 'str' object
            # has no attribute 'get' failure. Coerce each optional structured arg up front.
            geometry = require_mapping(geometry, "geometry", "a geometry dict") if geometry else None
            if geometry and "extract" in geometry:
                geometry = {**geometry, **_geometry_from_part(geometry["extract"])}
                del geometry["extract"]
            heights = require_mapping(heights, "heights", "a heights dict, e.g. {'clearance':5}") if heights else None
            params = require_mapping(params, "params", "an op-params dict, e.g. {'stepover':2}") if params else None
            # An operation whose geometry dict names its slots but leaves every one EMPTY
            # is guaranteed to cut nothing. Measured live 2026-07-30: geometry={"regions":[]}
            # (what cam_extract returns when the section Z misses the part) was accepted with
            # "pocket2d operation added (tool #1)", cam_generate then warned "pocket: no
            # regions", and cam_post still answered ok:true with a 9-line header-only
            # program. Reject at the point the mistake is still cheap and locatable.
            named = sorted(k for k in _GEOMETRY_SLOTS if k in geometry) if geometry else []
            if named and not any(geometry.get(k) for k in named):
                raise ValueError(
                    f"{type} operation NOT added: `geometry` carries no geometry — "
                    f"{'/'.join(named)} is empty. An operation with empty geometry generates "
                    "zero toolpaths and posts a header-only program. Get real geometry first: "
                    "cam_extract(kind='section', z=<a Z INSIDE the part>) for regions, "
                    "kind='holes' for drill points, kind='profile' for a turning profile — "
                    "cam_extract(kind='stock') reports the part's bbox so you can pick a Z "
                    "inside it.")
            op: dict = {"type": type, "tool_number": tool_number}
            if name:
                op["name"] = name
            if geometry:
                op["geometry"] = geometry
            if heights:
                op["heights"] = heights
            if params:
                op.update(params)
            o = {"op": "add_operation", "operation": op, "ref": "_o"}
            if setup_id:
                o["setup_id"] = setup_id
            r = _apply([o])
            r["op_id"] = r.get("id_map", {}).get("_o")
            stats = r.get("job_stats") or {}
            geo_kinds = sorted(k for k in _GEOMETRY_SLOTS
                                if geometry and geometry.get(k)) if geometry else []
            r["changes"] = (f"{type} operation added (tool #{tool_number}"
                             + (f", geometry={'+'.join(geo_kinds)}" if geo_kinds else "")
                             + f"); job now has {stats.get('operations', '?')} operation(s)")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_update_operation(op_id: str, params: dict) -> str:
        """Update fields on an existing operation (merge). e.g. {"stepover":2,"feed":900}.
        Same names as cam_add_operation params (cam_op_types); an unknown one is refused."""
        try:
            # LIVE-CRASH guard: `params.keys()` blows up on a stringified params dict.
            params = require_mapping(params, "params", "an op-params dict, e.g. {'stepover':2}")
            r = _apply([{"op": "update_operation", "op_id": op_id, "operation": params}])
            keys = ", ".join(sorted(params.keys())) if params else "(no fields given)"
            r["changes"] = f"operation {op_id} updated: {keys}"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_remove_operation(op_id: str) -> str:
        """Remove an operation from the active CAM job by *op_id*."""
        try:
            r = _apply([{"op": "remove_operation", "op_id": op_id}])
            stats = r.get("job_stats") or {}
            r["changes"] = (f"operation {op_id} removed; job now has "
                             f"{stats.get('operations', '?')} operation(s)")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ extraction
    @mcp.tool()
    def cam_extract(kind: str = "all", z: Optional[float] = None,
                    z_levels: Optional[list] = None, path: Optional[str] = None,
                    deflection: float = 0.1) -> str:
        """Extract CAM geometry FROM THE CAM JOB'S PART (the part bound by cam_new_job, else the
        current part), or from a `path` to a STEP/IGES/BREP/STL or a Chudware .step+ document.
        kind: all | stock | mesh | section (at z) | sections (at z_levels) | pockets | holes | profile
        | walls | wrap.
        "pockets" gives each enclosed pocket open to +Z as a region plus its floor `z` (use it as
        heights.bottom). "holes" describes round bores. Only "points" and holes with
        top_accessible=true have a clear vertical bore from +Z. Check tool and fixture clearance.
        "walls" gives rails of slanted walls for swarf; "wrap" gives outlines unrolled from the
        largest cylinder about X (radius, contours, depth) for rotary_wrap.
        An unknown kind is REJECTED rather than silently answered with the "all" payload
        (which carries no `regions` and no `profile`); plain equivalents are mapped
        (regions -> section, levels|waterline -> sections, drill_points -> holes).
        Returns stock bounds, a mesh, planar Z-section regions, Z-axis drill points, and/or a
        turning profile — feed these straight into cam_add_setup/cam_add_operation geometry."""
        try:
            # Validate before anything else: a bad kind should cost nothing.
            kind = _resolve_extract_kind(kind)
            params: dict = {"kind": kind, "deflection": deflection}
            method = "cam_extract"
            if path:
                params["path"] = (_step_from_document_file(str(path))
                                  if str(path).lower().endswith(".step+") else path)
            else:
                doc = _job_part_doc()
                if not doc:
                    raise ValueError("No CAM job part, no current part and no path=. Build/open a "
                                     "part first, or pass path=.")
                method = "cam_extract_from_doc"
                params["doc_id"] = doc
            if z is not None:
                params["z"] = z
            if z_levels is not None:
                params["z_levels"] = z_levels
            return _dumps(cb.call(method, params))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ sheet metal
    @mcp.tool()
    def cam_sheet_metal(process: str = "laser", etch_bends: bool = False, margin: float = 10.0,
                        kerf: Optional[float] = None, new_job: bool = False,
                        tolerance: float = 0.01, flat: Optional[dict] = None) -> str:
        """Cut a SHEET-METAL part on a laser / plasma / waterjet (process=). Develops the
        current part's flat pattern (its Flatten feature, or one developed from a copy of the
        history; the part is not changed) into closed contours (outline CCW, holes CW, mm, flat
        frame with the sheet on Z=0..thickness) plus bend lines with up/down, angle, inner
        radius, allowance, deduction and k-factor, and adds a cutting setup to the current
        CAM job (a new job when there is none or new_job=True): holes cut inside-compensated
        first, then the outline outside-compensated, then an optional low-power bend-line etch
        (etch_bends=True, needs a head with power control). `kerf` overrides the process
        default. Pass `flat` (an aicad.sheet_flat/1 dict) instead of using the current part.
        Then cam_generate -> cam_post. A job it creates posts with the process's cut-head
        dialect (grbl_laser, mach3_plasma or waterjet). For the press brake call cam_bend_plan."""
        try:
            setup: dict = {"process": process, "margin": margin, "etch_bends": etch_bends}
            if kerf is not None:
                setup["kerf"] = kerf
            if _CAM["doc_id"] and not new_job:
                setup["cam_doc_id"] = _CAM["doc_id"]
            if flat is not None:
                r = {"flat": require_mapping(flat, "flat")}
                r["setup"] = cb.call("cam_sheet_setup", {**setup, "flat": r["flat"]})
            else:
                doc = _CUR.get("doc_id")
                if not doc:
                    raise ValueError("No current part. Open or build a sheet-metal part, or pass flat=.")
                r = cb.call("cam_sheet_metal_flat", {"doc_id": doc, "tolerance": tolerance,
                                                     "setup": setup})
                r = {"flat": r, "setup": r.pop("setup")}
            out_setup = r["setup"]
            _set_job(out_setup.get("doc_id"))
            stats = _job_stats(out_setup.pop("tree", None))
            if stats is not None:
                out_setup["job_stats"] = stats
            f = r["flat"]
            r["changes"] = (f"{process} setup {out_setup.get('setup_id')} with "
                            f"{len(out_setup.get('op_ids') or [])} cut operation(s) for a "
                            f"{f.get('thickness')} mm blank with {len(f.get('holes') or [])} hole(s) "
                            f"and {len(f.get('bends') or [])} bend line(s); CAM job "
                            f"{out_setup.get('doc_id')}")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_bend_plan(punch: Optional[dict] = None, die: Optional[dict] = None,
                      press: Optional[dict] = None, uts_mpa: Optional[float] = None,
                      min_flange_factor: Optional[float] = None,
                      flat: Optional[dict] = None) -> str:
        """Press-brake BEND PLAN for the current sheet-metal part (or an aicad.sheet_flat/1
        `flat`): bend sequence (short flanges first, part flips minimized, each step checked
        for flange collisions with the punch, punch holder, die and lower beam in 2D cross
        section), per step the part orientation, back-gauge distance and direction, flange
        lengths, air-bend force F = 1.33*UTS*L*T^2/V (kN and t), and `refused` bends with a
        reason (flange shorter than min_flange_factor*V, acute angle beyond the tooling,
        collision in every order, force above the press). punch={height, tip_angle_deg,
        body_width, profile?}, die={v_opening, angle_deg, width, height, profile?} (V is
        picked from 6..12 x thickness when omitted), press={max_force_kn, max_length,
        backgauge_min, backgauge_max}. UTS comes from the part material; uts_mpa overrides."""
        try:
            params: dict = {}
            for key, value in (("punch", punch), ("die", die), ("press", press)):
                if value is not None:
                    params[key] = require_mapping(value, key)
            if uts_mpa is not None:
                params["uts_mpa"] = uts_mpa
            if min_flange_factor is not None:
                params["min_flange_factor"] = min_flange_factor
            if flat is not None:
                params["flat"] = require_mapping(flat, "flat")
            else:
                doc = _CUR.get("doc_id")
                if not doc:
                    raise ValueError("No current part. Open or build a sheet-metal part, or pass flat=.")
                params["doc_id"] = doc
            return _dumps(cb.call("cam_bend_plan", params))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ generate / sim / post
    @mcp.tool()
    def cam_generate(setup_id: Optional[str] = None, op_id: Optional[str] = None) -> str:
        """Generate toolpaths for the job (or one setup / one op). Returns a per-toolpath
        DIGEST — bbox, cut length, cycle time, move count and a per-kind move breakdown —
        plus any warnings (e.g. a tool too large for a pocket). The individual moves are not
        echoed: one pocket on a 100x60 block is ~4,500 of them. Post the job for the actual
        motion (cam_post)."""
        try:
            # The moves stay in the engine: one pocket has thousands, and cam_post writes them out.
            params: dict = {"doc_id": _job(), "include_moves": False}
            if setup_id:
                params["setup_id"] = setup_id
            if op_id:
                params["op_id"] = op_id
            r = cb.call("cam_generate", params)
            paths = r.get("toolpaths") if isinstance(r, dict) else None
            if isinstance(paths, list):
                moves = sum(int(tp.get("move_count") or 0) for tp in paths)
                warns = r.get("warnings") or []
                # A generate that produced NOTHING is the head of the false-green chain that
                # ends in a header-only posted program — say so here, in the summary the
                # caller reads, not only in a `warnings` list that is easy to skim past.
                r["changes"] = (
                    f"generated {len(paths)} toolpath(s), {moves} move(s)"
                    if paths and moves else
                    "generated NO toolpaths — nothing will be posted"
                ) + (f"; {len(warns)} warning(s): "
                     + "; ".join(str(w.get("error") if isinstance(w, dict) else w)
                                 for w in warns[:5]) if warns else "")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_simulate(setup_id: Optional[str] = None, resolution: float = 0.5,
                     check_gouge: bool = True, check_rapid: bool = True,
                     check_holder: bool = False) -> str:
        """Material-removal simulation and cycle time per setup. Gouge comparison uses a
        mesh of the CAM job's part (bound by cam_new_job; the current part only for a job
        with no binding) in model coordinates; inspect gouge_evaluated
        and gouge_reason before interpreting counts. The engine uses a top-down heightfield,
        not a complete 3D collision test. check_holder requires holder/shank geometry."""
        try:
            params: dict = {"doc_id": _job(),
                            "options": {"resolution": resolution, "check_gouge": check_gouge,
                                        "check_rapid": check_rapid, "check_holder": check_holder}}
            if setup_id:
                params["setup_id"] = setup_id
            reason = None
            if check_gouge:
                try:
                    part = _job_part_doc()
                    if not part:
                        raise ValueError("no current part document")
                    extracted = cb.call("cam_extract_from_doc", {"doc_id": part, "kind": "mesh",
                                                                 "deflection": 0.1})
                    if not isinstance(extracted, dict):
                        raise ValueError("mesh extraction returned no result")
                    if extracted.get("error"):
                        raise ValueError(str(extracted["error"]))
                    mesh = extracted.get("mesh")
                    if not isinstance(mesh, dict) or not mesh.get("verts") or not mesh.get("tris"):
                        raise ValueError("mesh extraction returned no triangles")
                    params["part_mesh"] = mesh
                except Exception as e:  # noqa: BLE001
                    reason = f"part mesh unavailable: {e}"
            else:
                reason = "check_gouge disabled"
            result = cb.call("cam_simulate", params)
            for row in result.get("results", []):
                if reason:
                    row["gouge_evaluated"] = False
                    row["gouge_reason"] = reason
                elif "gouge_evaluated" not in row:
                    row["gouge_evaluated"] = False
                    row["gouge_reason"] = "engine did not report gouge comparison evidence"
                if not row["gouge_evaluated"]:
                    row["gouges"] = None
                    row["max_gouge_mm"] = None
            return _dumps(result)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_post(dialect: Optional[str] = None, setup_id: Optional[str] = None,
                 program_name: str = "Chudware", program_number: int = 1000,
                 sequence_numbers: bool = False, multiaxis_mode: str = "") -> str:
        """Post-process to controller G-code. `dialect` overrides the job default. Returns the
        NC program text + line count, MOTION line count, tool changes, and estimated time.
        `multiaxis_mode` (4/5-axis only): "" = the dialect's default, "tcp" (tool tip + angles
        under tool-centre-point control), "machine" (joint positions from the kinematics with
        G93 inverse-time feed) or "plane" (G68.2 tilted work plane for a fixed 3+2 axis).

        A program with no motion at all is reported as a FAILURE, not a success: the posted
        text would be a header and an M30 with nothing between them."""
        try:
            params: dict = {"doc_id": _job(),
                            "options": {"program_name": program_name,
                                        "program_number": program_number,
                                        "sequence_numbers": sequence_numbers}}
            if multiaxis_mode:
                params["options"]["multiaxis_mode"] = multiaxis_mode
            if dialect:
                params["dialect"] = dialect
            if setup_id:
                params["setup_id"] = setup_id
            r = cb.call("cam_post", params)
            gcode = r.get("gcode") if isinstance(r, dict) else None
            if isinstance(gcode, str):
                motion = _motion_line_count(gcode)
                r["motion_line_count"] = motion
                if motion == 0:
                    # THE classic false green. Measured live 2026-07-30: an operation whose
                    # geometry produced no regions posted ok:true / line_count:9 /
                    # warnings:[] and a program that is G21 G90 G17 G40 M5 M9 M30 — a valid
                    # NC file that machines nothing. cam_generate DID warn ("pocket: no
                    # regions"); the post swallowed it and answered success.
                    r["ok"] = False
                    r["error"] = (
                        f"posted program has {r.get('line_count', len(gcode.splitlines()))} "
                        "line(s) but NOT ONE motion command — it is a header and an end-of-"
                        "program with nothing between them, and it machines nothing. The "
                        "toolpaths are empty: run cam_generate and read its warnings (a "
                        "pocket with no regions, a tool larger than the pocket, an operation "
                        "with no geometry). Fix the operation, regenerate, then post again.")
                r["changes"] = (f"posted {r.get('line_count', '?')} line(s) of "
                                f"{dialect or 'job-default'} G-code, {motion} motion line(s), "
                                f"{r.get('tool_changes', '?')} tool change(s), "
                                f"est {round(float(r.get('est_time_s') or 0.0), 1)} s")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_setup_sheet(dialect: Optional[str] = None) -> str:
        """Generate the operator setup sheet as backward-compatible HTML + text.

        In addition to the established tool list, per-operation cut length/time, and total time,
        the sheet includes each setup/operation's available WCS and datum, stock and fixture notes,
        plus holder/stickout columns when those fields exist in the CAM job.
        """
        try:
            doc_id = _job()
            params: dict = {"doc_id": doc_id}
            if dialect:
                params["dialect"] = dialect
            result = cb.call("cam_setup_sheet", params)
            try:
                tree = cb.call("cam_tree", {"doc_id": doc_id})
                enriched = _enrich_setup_sheet(result, tree)
            except Exception:  # noqa: BLE001 - enrichment must never erase a valid legacy sheet
                return _dumps(result)
            return _dumps(enriched)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ persistence
    @mcp.tool()
    def cam_save(path: str) -> str:
        """Save the active CAM job to a .cam+ file at *path*. Relative paths use the
        selected project root, never the worker or daemon cwd; without a project root,
        pass an absolute path. The response confirms the resolved path, file existence,
        and size."""
        try:
            out_path = _sanitize_output_path(path)
            r = cb.call("cam_save", {"doc_id": _job(), "path": out_path})
            exists = os.path.exists(out_path)
            size = os.path.getsize(out_path) if exists else 0
            r["path"] = out_path
            r["exists"] = exists
            r["size_bytes"] = size
            r["changes"] = (f"CAM job saved to {out_path} ({size} bytes)" if exists else
                             f"cam_save reported ok but {out_path} was not found on disk after write")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_open(path: str) -> str:
        """Open a .cam+ file and make it the current job."""
        try:
            in_path = _sanitize_output_path(path)
            r = cb.call("cam_open", {"path": in_path})
            # A part stored without its file is a document id of the run that saved the job;
            # in this run the same id may name another part.
            part = (r.get("tree") or {}).get("part") or {}
            _set_job(r.get("doc_id"), part_known=bool(part.get("path")))
            stats = _job_stats(r.pop("tree", None))
            r["path"] = in_path
            if stats is not None:
                r["job_stats"] = stats
                r["changes"] = (f"opened CAM job from {in_path} ({stats['setups']} setup(s), "
                                 f"{stats['tools']} tool(s), {stats['operations']} operation(s))")
            else:
                r["changes"] = f"opened CAM job from {in_path}"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ sheet nesting
    @mcp.tool()
    def cam_nest(sheets: list, parts: Optional[list] = None, contours: Optional[list] = None,
                 open_paths: Optional[list] = None, quantity: int = 1, spacing: float = 0.0,
                 margin: float = 0.0, rotation_step_deg: float = 90.0, allow_mirror: bool = False,
                 part_in_part: bool = True, tolerance: float = 0.05, add_cut_ops: bool = False,
                 tool_number: int = 1, setup_id: Optional[str] = None,
                 op_params: Optional[dict] = None) -> str:
        """True-shape nest flat parts on sheets for laser / plasma / waterjet cutting.

        `sheets`: [{id?, width, height, quantity?, origin?:[x,y]} | {id?, contour:[[x,y]...]}],
        optional `exclusions` (defect loops) per sheet; filled in order. Parts: either
        `parts` [{id, contours:[outline, holes...], open_paths?, quantity?, rotation_step_deg?,
        allow_mirror?}] or a plain `contours` list (every outline with its holes becomes a part,
        `quantity` copies each; `open_paths` mark lines go with the part they lie in).
        `spacing` is the part-to-part gap (make it >= kerf), `margin` the gap to the sheet edge,
        `rotation_step_deg` 90 tries 0/90/180/270 (0 = keep orientation), `part_in_part` puts
        small parts in the holes of big ones. Deterministic.

        Returns placements (part, sheet, rotation, mirror, translate), per-sheet utilization,
        used bbox and the reusable remnant right of the parts, and `unplaced` with reasons.
        With `add_cut_ops=True` it adds one cut2d operation per sheet to the current CAM job
        (geometry = that sheet's placed contours, comp_side left = kerf outside outlines /
        inside holes; `op_params` merges extra op fields such as feed_rate, lead_in or extra)
        and leaves the raw contours out of the reply."""
        try:
            sheets = coerce_json_or_repr(sheets)
            params: dict = {"sheets": sheets, "spacing": spacing, "margin": margin,
                            "rotation_step_deg": rotation_step_deg, "allow_mirror": allow_mirror,
                            "part_in_part": part_in_part, "tolerance": tolerance}
            if parts:
                params["parts"] = coerce_json_or_repr(parts)
            if contours:
                params["contours"] = coerce_json_or_repr(contours)
                params["quantity"] = quantity
                if open_paths:
                    params["open_paths"] = coerce_json_or_repr(open_paths)
            op_params = require_mapping(op_params, "op_params", "an op-params dict") if op_params else {}
            r = cb.call("cam_nest", params)
            if not r.get("ok") or not add_cut_ops:
                return _dumps(r)
            ops = []
            for sheet in r.get("sheets", []):
                geometry = {"contours": sheet.get("contours", [])}
                if sheet.get("open_paths"):
                    geometry["open_paths"] = sheet["open_paths"]
                op = {"type": "cut2d", "tool_number": tool_number, "comp_side": "left",
                      "name": f"Sheet {sheet.get('index', len(ops)) + 1}", "geometry": geometry}
                op.update(op_params)
                o = {"op": "add_operation", "operation": op, "ref": f"_s{len(ops)}"}
                if setup_id:
                    o["setup_id"] = setup_id
                ops.append(o)
            applied = _apply(ops) if ops else {}
            id_map = applied.get("id_map", {})
            for i, sheet in enumerate(r.get("sheets", [])):
                sheet.pop("contours", None)
                sheet.pop("open_paths", None)
                sheet["op_id"] = id_map.get(f"_s{i}")
            r["job_stats"] = applied.get("job_stats")
            r["changes"] = f"{len(ops)} cut2d operation(s) added, one per nested sheet"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ reference data
    @mcp.tool()
    def cam_post_dialects() -> str:
        """List the available post-processor controller dialects."""
        try:
            return _dumps(cb.call("cam_post_dialects", {}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_materials() -> str:
        """List the cutting-data material database (the feeds & speeds priors)."""
        try:
            return _dumps(cb.call("cam_materials", {}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ feeds/speeds tools

    @mcp.tool()
    def feeds_speeds(
        material: str,
        tool_type: str,
        tool_dia: float,
        operation: str,
        max_rpm: Optional[float] = None,
        min_rpm: Optional[float] = None,
        max_feed: Optional[float] = None,
        min_feed: Optional[float] = None,
        thread: str = "",
        machine: str = "",
    ) -> str:
        """Compute table-driven rpm / feed / stepdown / stepover envelope for a
        material + tool type + operation (aicad.calc/1, contracts/advisor.md §7).

        Returns a recommended midpoint and the full [min, max] envelope so the
        advisory engine can range-check caller-supplied params. Use
        ``cam_check_feeds_envelope`` to get an advisory item when params are outside
        this range.

        Parameters
        ----------
        material : str
            Material id or alias — any id from ``cam_materials()`` or the simulation
            materials list (``alu_6061``, ``steel_1018``, ``ti_6al4v``, ``abs``,
            ``pla``, ``nylon_pa12``, ``cast_iron_gray``, ``inconel_718``, …).
        tool_type : str
            One of: ``endmill_flat``, ``endmill_ball``, ``drill``, ``tap``,
            ``face_mill``.
        tool_dia : float
            Tool diameter in mm.
        operation : str
            One of: ``roughing``, ``finishing``, ``slotting``, ``drilling``.
        max_rpm, min_rpm, max_feed, min_feed : float, optional
            Machine envelope overrides (mm/min for feeds, RPM for speed). Unset fields
            use conservative benchtop-VMC defaults (max_rpm=15000, max_feed=5000), or
            the selected ``machine`` profile when given.
        thread : str, optional
            When non-empty, include ``answer.tap_drill_mm`` from the tap-drill table
            (e.g. ``M10x1.5`` → 8.5). Prefer this over a separate tap_drill call.
        machine : str, optional
            Machine profile id (``haas_vf2``, ``tormach_770``, …) — clamps rpm/feed
            to that machine's envelope from machines.json / cam_machines().
        """
        from services.research import machining as _m  # noqa: PLC0415
        lim: dict = {}
        if max_rpm  is not None: lim["max_rpm"]  = max_rpm
        if min_rpm  is not None: lim["min_rpm"]  = min_rpm
        if max_feed is not None: lim["max_feed"] = max_feed
        if min_feed is not None: lim["min_feed"] = min_feed
        try:
            mat, note = _resolve_cam_material(material)
        except Exception as e:  # noqa: BLE001
            return _dumps({"schema": "aicad.calc/1", "calc": "feeds_speeds", "ok": False,
                           "error": str(e)})
        result = _m.feeds_speeds(
            mat, tool_type, tool_dia, operation, lim or None,
            thread=thread or "", machine=machine or "",
        )
        if note:
            result.setdefault("notes", []).append(note)
        return _dumps(result)

    @mcp.tool()
    def cam_check_feeds_envelope(
        material: str,
        tool_type: str,
        tool_dia: float,
        operation: str,
        rpm: Optional[float] = None,
        feed: Optional[float] = None,
        stepdown: Optional[float] = None,
        stepover: Optional[float] = None,
        max_rpm: Optional[float] = None,
        min_rpm: Optional[float] = None,
        max_feed: Optional[float] = None,
        min_feed: Optional[float] = None,
    ) -> str:
        """Check whether supplied cutting params fall within the feeds/speeds table
        envelope. Returns an ``aicad.advisory/1`` item (contracts/advisor.md §3) with
        ``severity=hint`` and clamped ``candidate_fixes`` when any param is out of range,
        or ``{ok: true, in_envelope: true}`` when everything is within bounds.

        This is the CAM advisor seam: the CAM stage check battery calls this after
        ``cam_add_operation``; out-of-envelope params are surfaced as advisory hints
        before simulation discovers gouges.
        """
        from services.research import machining as _m  # noqa: PLC0415
        lim: dict = {}
        if max_rpm  is not None: lim["max_rpm"]  = max_rpm
        if min_rpm  is not None: lim["min_rpm"]  = min_rpm
        if max_feed is not None: lim["max_feed"] = max_feed
        if min_feed is not None: lim["min_feed"] = min_feed
        try:
            mat, _note = _resolve_cam_material(material)
        except Exception as e:  # noqa: BLE001
            return _dumps({"ok": False, "error": str(e)})
        adv = _m.check_envelope(
            mat, tool_type, tool_dia, operation, lim or None,
            rpm=rpm, feed=feed, stepdown=stepdown, stepover=stepover,
        )
        if adv is None:
            return _dumps({"ok": True, "in_envelope": True,
                           "message": "All supplied params are within the feeds/speeds table envelope."})
        return _dumps(adv)

    @mcp.tool()
    def tap_drill(thread: str) -> str:
        """Return the standard tap drill diameter for a thread designation
        (aicad.calc/1, contracts/advisor.md §7).

        Accepts metric coarse (``M6x1.0``, ``M8``), metric fine, UNC
        (``1/4-20``, ``#10-24``) and UNF designations. Returns
        ``answer.tap_drill_mm`` (mm) and ``answer.pct_thread`` (thread height left by that drill, usually 68 to 80%).
        Use ``research_thread_spec`` for full thread geometry (minor/pitch diameter,
        tensile stress area, etc.).
        """
        from services.research import machining as _m  # noqa: PLC0415
        return _dumps(_m.tap_drill(thread))

    @mcp.tool()
    def cam_tool_types() -> str:
        """List the supported tool types and their cutting-data class."""
        try:
            return _dumps(cb.call("cam_tool_types", {}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_op_types() -> str:
        """The operation types for cam_add_operation and every parameter they take: per type
        its geometry and specific params (e.g. bore2d `diameter`), plus `common_params` (name,
        type/unit, meaning) shared by all. Any other parameter name is refused."""
        try:
            return _dumps(cb.call("cam_op_types", {}))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------------------------ machining library
    @mcp.tool()
    def cam_library_search(query: str = "", kind: str = "", type: str = "",
                           diameter: float = 0.0, diameter_min: float = 0.0,
                           diameter_max: float = 0.0, material: str = "", origin: str = "",
                           limit: int = 25) -> str:
        """Find reusable tools, holders, operation templates, machines and stocks in the machining
        library (the shipped starter library plus the user's own). All filters combine:
        query = words that must all appear (name, tags, ISO insert code, ...); kind = tool |
        holder | template | machine | stock; type = a tool type or operation type; diameter (±0.01)
        or diameter_min/max in mm; material = a cam_materials() id or group (entries with
        their own cutting data for it; most starter tools have none and take feeds from the
        cutting database, and a warning says when this filter alone emptied the result; an
        unknown material is refused); origin = starter | user | builtin. No filters lists everything
        (up to limit). Pick from here instead of inventing tool geometry, then
        cam_library_apply."""
        try:
            params: dict = {"limit": int(limit)}
            for key, value in (("query", query), ("kind", kind), ("material", material),
                               ("origin", origin)):
                if value:
                    params[key] = value
            if type:
                try:
                    params["type"] = _resolve_tool_type(type)
                except ValueError:
                    params["type"] = str(type).strip().lower()  # an operation type
            for key, value in (("diameter", diameter), ("diameter_min", diameter_min),
                               ("diameter_max", diameter_max)):
                if value:
                    params[key] = float(value)
            return _dumps(cb.call("cam_library_search", params))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_get(id: str, kind: str = "tool", head: str = "") -> str:
        """Full record of one machining-library entry: a tool's geometry, insert/head detail
        and per-material cutting data, a holder envelope, a template's operation preset, or
        a machine profile. `origin` says whether it is a starter, user or builtin entry.
        For a machine, `machine_kind` is its kind, `heads` its swappable toolheads, and
        `machine`/`post_dialect`/`post_overrides` what a job gets with toolhead `head` (default
        head when empty) fitted; `fit` lists what the post cannot output for it."""
        try:
            params = {"kind": kind, "id": id}
            if head:
                params["head"] = head
            return _dumps(cb.call("cam_library_get", params))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_save(entry: dict, kind: str = "tool", replace: bool = True) -> str:
        """Save an entry to the user's machining library (aicad.cam_library/1). A tool entry
        is {id?, name, tags?, holder_id?, tool:{type, diameter, flutes, corner_radius,
        tip_angle, thread_pitch, flute_length, overall_length, shank_diameter, insert?,
        head?}, cutting_data?:{<material id|group|"default">:{vc|sfm, fz, fpr, stepover,
        stepdown, feed}}}; a holder {id?, name, interface, diameter, length}; a template
        {id?, name, tool_id? | tool_type?, operation:{type, ...preset fields}, cutting_data?};
        a machine an aicad.machines/1 record; a stock {id?, name, stock:{type: box |
        box_offset | cylinder | cylinder_offset, min/max (box), off_xy/off_ztop/off_zbot
        (allowances around the part), base/radius/height (cylinder), material}}. The id defaults to a slug of the name. Saving
        a starter id stores a user copy that overrides it. Invalid data is refused, never
        silently substituted.
        Machines: copy a profile and change only what differs with `based_on`, e.g. a spindle
        upgrade {"name":"My Shapeoko","based_on":"shapeoko3_xl_hdz","heads":[{"id":"amb_1050",
        "type":"spindle","min_rpm":5000,"max_rpm":25000}],"default_head":"amb_1050"}; heads merge
        by id. A head {id, label, type: spindle|router|laser|plasma|waterjet, ...} carries the
        fields that change when it is fitted (min/max_rpm, speed_dial [[dial,rpm],...] for
        hand-set routers, kerf, post_dialect, post_overrides). `post_overrides` holds controller
        settings (e.g. {"dwell_seconds": false}, {"ihs": "G38.2 ..."} for plasma height
        sensing). A profile whose post cannot drive it (a plasma dialect on a router, a lathe
        post on a mill) is refused; `warnings` lists what the post cannot output. Set
        verified=true once the travel and limits are measured on the real machine."""
        try:
            e = dict(require_mapping(entry, "entry", "a library entry dict, e.g. {'name':..., 'tool':{...}}"))
            if str(kind).strip().lower() in ("tool", "tools") and isinstance(e.get("tool"), dict):
                tool = dict(e["tool"])
                tool["type"] = _resolve_tool_type(tool.get("type") or "")
                e["tool"] = tool
            r = cb.call("cam_library_save", {"kind": kind, "entry": e, "replace": bool(replace)})
            r["changes"] = (f"{r.get('kind')} '{r.get('id')}' "
                            f"{'updated' if r.get('replaced') else 'saved'} in {r.get('path')}")
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_delete(id: str, kind: str = "tool") -> str:
        """Delete an entry from the user's machining library. Starter and builtin entries
        are read-only (deleting a user copy that shadowed one makes the original visible
        again)."""
        try:
            r = cb.call("cam_library_delete", {"kind": kind, "id": id})
            r["changes"] = f"{r.get('kind')} '{id}' deleted from the user library"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_import(path: str, format: str = "auto", units: str = "mm",
                           save: bool = True, replace: bool = False,
                           id_prefix: str = "") -> str:
        """Import an existing tool library into the user's machining library. Formats:
        fusion360 (Fusion 360 tool library .json or zipped .tools), linuxcnc (.tbl tool
        table; units = mm | inch), freecad (.fctb toolbit or .fctl library, bits found next
        to it or in ../Bit), chudware (aicad.cam_library/1 .json). format="auto" detects it.
        save=False previews without writing. Fields without a Chudware equivalent are listed
        in `warnings`, never guessed; clashing ids get a numeric suffix unless replace=True."""
        try:
            in_path = _sanitize_output_path(path)
            r = cb.call("cam_library_import", {
                "path": in_path, "format": format or "auto", "units": units or "mm",
                "save": bool(save), "replace": bool(replace), "id_prefix": id_prefix or ""})
            n = len(r.get("imported") or [])
            r["changes"] = (f"{n} entr{'y' if n == 1 else 'ies'} imported from {in_path} "
                            f"({r.get('format')})" + ("" if r.get("saved") else " — preview only, nothing saved"))
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_export(path: str, format: str = "", ids: Optional[list] = None,
                           origin: str = "") -> str:
        """Export machining-library tools to another program. format: chudware (default for
        .json; tools + their holders + templates + machines), fusion360 (.json or .tools),
        linuxcnc (.tbl), freecad (.fctl library + one .fctb per tool beside it, or a single
        .fctb). The extension picks the format when it is omitted. ids limits the export;
        origin = user exports only the user's own entries. Tools a format cannot represent
        are listed in `warnings`."""
        try:
            out_path = _sanitize_output_path(path)
            params: dict = {"path": out_path}
            if format:
                params["format"] = format
            if ids:
                params["ids"] = [str(i) for i in ids]
            if origin:
                params["origin"] = origin
            r = cb.call("cam_library_export", params)
            r["changes"] = f"{r.get('count')} entr{'y' if r.get('count') == 1 else 'ies'} written to {out_path}"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def cam_library_apply(id: str, kind: str = "tool", number: int = 0,
                          setup_id: Optional[str] = None, replace: bool = False,
                          consumable: str = "", operation: Optional[dict] = None,
                          head: str = "") -> str:
        """Copy a machining-library entry into the current CAM job. tool: adds it (holder
        envelope and per-material cutting data included) as T`number`, or the library's own
        number / the next free one; an identical tool already in the job is reused.
        holder: sets the holder envelope on job tool `number`. machine: sets the setup's
        machine with toolhead `head` fitted (default head when empty), and the job post with
        the machine's controller settings. template: adds the preset operation to the setup, adding
        its library tool if needed (or pass `number` of a job tool), with feeds resolved for
        the setup's material from the template's cutting data; stock: sets the setup's stock (an
        allowance stock is sized from the part the setup's current box_offset stock was made
        from); `operation` merges extra
        fields such as geometry/heights from cam_extract, `consumable` picks a
        laser/plasma/waterjet consumable (kerf, pierce and cut heights)."""
        try:
            params: dict = {"doc_id": _job(), "kind": kind, "id": id, "number": int(number or 0),
                            "replace": bool(replace)}
            if setup_id:
                params["setup_id"] = setup_id
            if consumable:
                params["consumable"] = consumable
            if head:
                params["head"] = head
            if operation:
                params["operation"] = dict(require_mapping(operation, "operation",
                                                           "operation fields, e.g. {'geometry': {...}}"))
            r = cb.call("cam_library_apply", params)
            notes = list(r.get("notes") or [])
            if r.get("op_id"):
                notes.append(f"operation {r['op_id']} added on T{r.get('tool_number')}")
            r["changes"] = "; ".join(notes) or f"{kind} '{id}' applied"
            return _dumps(r)
        except Exception as e:  # noqa: BLE001
            return _err(e)
