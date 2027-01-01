"""CAD document-lifecycle MCP tools (split out of cad_tools.py): new_part, add_features, get_part, undo/redo, save/close/recover, configurations, material, engine_profile, cad_guide."""
from __future__ import annotations

from mcp.server.fastmcp import FastMCP  # noqa: F401 — register signature
from typing import Annotated
from typing import Any
from typing import Optional
from typing import Union

from pydantic import Field  # noqa: TC002 — runtime-read by FastMCP's schema builder
import difflib
import json
import math
import os
import re
import time
import zipfile
from pathlib import Path
from uuid import uuid4
from services import file_lock
from .tool_registry import context_doc_unless, result_contract

from .cad_common import (
    _CUR,
    forget_scratch_doc,
    is_scratch_doc,
    MATERIAL_UNSET_HINT,
    _components_without_material,
    _components_without_material_warning,
    _tree_material_placeholder,
    open_drawings,
    _DOC_ALIASES,
    _PROCESS_DOCS,
    _JOBS,
    _JOB_LOCK,
    _DURABLE_JOB_PREFIX,
    _SID_RE,
    _autosave,
    _default_deliverable_path,
    _doc,
    _doc_new_scope,
    _doc_revision,
    _docs_in_version_series,
    _docs_named,
    _dumps,
    _err,
    _face_hist,
    _part_has_mesh_references,
    _pick_best_doc,
    _publish_current,
    _note_session_saved,
    persist_result,
    note_no_project_dir,
    forget_touched_doc,
    _resolve_alias,
    _resumable_docs,
    _resolve_appearance,
    _custom_material_key,
    _custom_material_spec,
    _is_look_name,
    _unknown_material_error,
    _material_candidates,
    _material_norm,
    _material_not_modelled,
    _assembly_appearance_id,
    _assembly_component,
    _auto_material_look,
    _component_volume_cm3,
    _material_look,
    _tree_body_material_key,
    _sanitize_output_path,
    _sid_match,
    durable_job_snapshot,
    _solve_sync_or_handoff,
    _start_job,
    _unpublish,
    _write_diff,
    is_geom_query,
    claim_process_doc,
    normalize_geom_query,
    note_harness_saved_path,
    forget_minted_scratch_file,
    mark_scratch_doc,
    note_explicit_save,
    note_new_part_doc,
    remove_minted_scratch_file,
    scratch_workspace_dir,
    throwaway_name_hint,
    placement_warnings,
    rollback_hidden_features,
    pose_to_transform16,
    cb,
    recover_autosaved,
    retire_harness_copy,
    recover_skipped,
    user_doc_open_at,
)

from .model_card import read_member
from .cad_guide import (
    cad_guide_text,
)

# ---------------------------------------------------------------------------
# Sketch-op shape normalizer (model-robustness).
#
# The engine's sketch schema is strict: entities under params with e<N> ids and
# p1/p2 point fields, constraints with c<N> ids + `refs` handles (eN.pM), the
# sketch plane under refs.plane. LLMs (esp. smaller ones) very naturally emit a
# flatter form instead — L1/L2 ids, start/end keys, a `constraints` list keyed on
# `entities`, a separate `dimensions` array, and a top-level `plane:"XY"`. That
# form is REJECTED wholesale by validate.cpp (invalid_op), which surfaces as a red
# "add_features failed" card mid-build. Normalize the common deviations into the
# canonical shape BEFORE doc_apply_ops so a natural sketch just works. Conservative:
# only rewrites a feature that shows the deviant form; canonical ops pass through
# untouched (byte-identical), and any failure falls back to the original op.
# The engine's RESERVED DATUMS (core/doc/validate.cpp::RESERVED_DATUMS) are the only bare
# strings a datum/plane/axis ref may carry besides an f<N> feature id — everything else is
# rejected as "'XZ' is neither a reserved datum nor a feature id". Models write the plane
# the way a person names it ("XZ", "front", "Top Plane"), so map every natural spelling onto
# the reserved token here, before the call.
_DATUM_TOKENS = frozenset({
    "origin", "point.origin",
    "plane.front", "plane.top", "plane.right",
    "axis.x", "axis.y", "axis.z",
})
_PLANE_ALIASES = {
    "xy": "plane.top", "yx": "plane.top", "top": "plane.top", "topplane": "plane.top",
    "plane.xy": "plane.top", "plane_xy": "plane.top", "top_plane": "plane.top",
    "xz": "plane.front", "zx": "plane.front", "front": "plane.front",
    "frontplane": "plane.front", "plane.xz": "plane.front", "plane_xz": "plane.front",
    "front_plane": "plane.front",
    "yz": "plane.right", "zy": "plane.right", "right": "plane.right",
    "rightplane": "plane.right", "plane.yz": "plane.right", "plane_yz": "plane.right",
    "right_plane": "plane.right", "side": "plane.right",
}
_AXIS_DATUM_ALIASES = {
    "x": "axis.x", "+x": "axis.x", "xaxis": "axis.x", "x_axis": "axis.x",
    "axis_x": "axis.x", "axis.x": "axis.x",
    "y": "axis.y", "+y": "axis.y", "yaxis": "axis.y", "y_axis": "axis.y",
    "axis_y": "axis.y", "axis.y": "axis.y",
    "z": "axis.z", "+z": "axis.z", "zaxis": "axis.z", "z_axis": "axis.z",
    "axis_z": "axis.z", "axis.z": "axis.z",
}
_DATUM_WORDS = {**_PLANE_ALIASES, **_AXIS_DATUM_ALIASES}
_CID_RE = re.compile(r"^c\d+$")
_EID_RE = re.compile(r"^e\d+$")
_FID_RE = re.compile(r"^f\d+$")
_BATCH_REF_RE = re.compile(r"^\$\d+$")
_DIM_CTYPES = frozenset({"distance", "signed_distance", "length", "angle", "radius", "diameter",
                         "arc_length", "rotate_point"})


def _xy(v: Any) -> Any:
    """Coerce a coordinate to the engine's 2D [x, y]; pass anything else through.

    Models write a point three ways: the canonical ``[x, y]``, and the object forms
    ``{"x":20,"y":8}`` / ``{"u":20,"v":8}``. The object forms USED to pass straight
    through to the engine, which reads a center only from an array — so
    ``{"type":"polygon","center":{"x":20,"y":8"},…}`` silently became a polygon at the
    ORIGIN. Seven hexagons stacked on top of each other instead of a pattern (live
    2026-07-28 kimi-keychain run). Silent wrong geometry is worse than a rejection, so
    the object forms are coerced here, at the one place every entity normalizes points.
    """
    if isinstance(v, list) and len(v) >= 2 and all(isinstance(x, (int, float)) for x in v[:2]):
        return [v[0], v[1]]
    if isinstance(v, dict):
        for xk, yk in (("x", "y"), ("u", "v")):
            p = _flat_point(v, xk, yk)
            if p is not None:
                return p
    return v


#: Flat radius-shaped keys a model plausibly writes instead of the canonical `radius`.
_RADIUS_KEYS = ("r", "radius")
#: Flat diameter-shaped keys — halved into the canonical radius.
_DIAMETER_KEYS = ("d", "dia", "diameter")


def _flat_point(e: dict, xk: str, yk: str) -> Optional[list]:
    """[x, y] from two flat numeric keys, or None.

    Only BOTH present resolves it: one flat coordinate with its twin missing is
    half-specified, not unambiguous, so it is left for the engine's own error.
    """
    x, y = e.get(xk), e.get(yk)
    if isinstance(x, (int, float)) and not isinstance(x, bool) \
            and isinstance(y, (int, float)) and not isinstance(y, bool):
        return [x, y]
    return None


def _flat_radius(e: dict) -> tuple[Optional[float], bool]:
    """(radius, was_diameter) for a circle/arc entity that names its size flat.

    r/radius is the radius itself; d/dia/diameter is a DIAMETER and is halved. Both a
    radius-shaped and a diameter-shaped key present is only resolved when they agree
    (r == d/2) — disagreeing values are genuinely ambiguous and left for the engine,
    never guessed away.
    """
    def _num(k: str) -> Optional[float]:
        v = e.get(k)
        return v if isinstance(v, (int, float)) and not isinstance(v, bool) else None

    r_val = next((v for k in _RADIUS_KEYS if (v := _num(k)) is not None), None)
    d_val = next((v for k in _DIAMETER_KEYS if (v := _num(k)) is not None), None)
    if r_val is not None and d_val is not None:
        return (r_val, False) if abs(r_val * 2 - d_val) < 1e-9 else (None, False)
    if r_val is not None:
        return r_val, False
    if d_val is not None:
        return d_val / 2.0, True
    return None, False


#: Spellings of the three-point ("through a point on the arc") arc the engine has no
#: separate type for. It is the SolidWorks/Fusion 3-point arc, so models reach for it
#: constantly; expanding it here is arithmetic on a fully specified shape, not a guess.
_ARC3_TYPES = frozenset({"arc3", "arc_3p", "arc3p", "3parc", "3p_arc",
                         "three_point_arc", "threepointarc", "point_arc"})
#: Mid-point ("through") spellings for that form.
_ARC_MID_KEYS = ("mid", "midpoint", "mid_point", "pm", "via", "through",
                 "through_point", "point_on_arc", "on_arc")
#: Endpoint spellings. p1/p2 come from the 3D sketch arc, from/to from the line dialect.
_ARC_START_KEYS = ("start", "start_point", "startpoint", "p1", "from", "a")
_ARC_END_KEYS = ("end", "end_point", "endpoint", "p2", "to", "b")
#: Angle spellings for the CANONICAL form (degrees about the centre).
_ARC_START_ANGLE_KEYS = ("start_angle", "startangle", "a0", "theta0", "theta1", "ang0")
_ARC_END_ANGLE_KEYS = ("end_angle", "endangle", "a1", "theta2", "ang1")
#: Sweep-direction words. The engine carries the direction in a bool `ccw`.
_ARC_CCW_WORDS = {"ccw": True, "counterclockwise": True, "counter_clockwise": True,
                  "anticlockwise": True, "anti_clockwise": True, "left": True,
                  "cw": False, "clockwise": False, "right": False}
_ARC_SWEEP_KEYS = ("sweep", "direction", "dir", "orientation", "winding")


def _pt2(v: Any) -> Optional[tuple[float, float]]:
    """(x, y) when *v* is a 2D numeric point in any accepted spelling, else None."""
    p = _xy(v)
    if isinstance(p, list) and len(p) >= 2:
        x, y = p[0], p[1]
        if isinstance(x, (int, float)) and not isinstance(x, bool) \
                and isinstance(y, (int, float)) and not isinstance(y, bool):
            return float(x), float(y)
    return None


def _first_key(e: dict, keys: tuple) -> Optional[str]:
    return next((k for k in keys if k in e), None)


def _arc_angle(center: tuple, p: tuple) -> float:
    return math.degrees(math.atan2(p[1] - center[1], p[0] - center[0])) % 360.0


def _normalize_arc_entity(ne: dict, label: str, sink: set) -> None:
    """Rewrite the arc dialects models actually write into the engine's canonical form.

    Canonical (validate.cpp): center + radius + start/end ANGLES IN DEGREES + ccw.
    Accepted here, because each is a complete and unambiguous specification:
      * endpoints as POINTS plus the centre  — the endpoint/centre arc every CAD UI draws;
      * endpoints plus a non-zero bulge (tan(signed sweep/4));
      * three points (start, a point on the arc, end) — the 3-point arc, incl. `arc3`;
      * start_angle / end_angle spellings of the canonical angles.
    Anything under-specified or self-contradictory raises a teaching ValueError naming
    the values received rather than silently building a different arc.
    """
    # Direction word -> the engine's bool, whichever dialect named it.
    if "ccw" not in ne or isinstance(ne.get("ccw"), str):
        word = ne.get("ccw") if isinstance(ne.get("ccw"), str) else None
        if word is None:
            sk = _first_key(ne, _ARC_SWEEP_KEYS)
            word = ne.get(sk) if isinstance(ne.get(sk), str) else None
            if word is not None:
                ne.pop(sk, None)
        if isinstance(word, str):
            flag = _ARC_CCW_WORDS.get(word.strip().lower().replace(" ", "_"))
            if flag is None:
                raise ValueError(
                    f"{label}: arc sweep {word!r} is neither clockwise nor "
                    f"counter-clockwise. Accepted: "
                    f"{', '.join(sorted(_ARC_CCW_WORDS))}.")
            ne["ccw"] = flag
            sink.add("arc_sweep_word")

    # Angle spellings of the canonical form.
    for keys, canon in ((_ARC_START_ANGLE_KEYS, "start"), (_ARC_END_ANGLE_KEYS, "end")):
        k = _first_key(ne, keys)
        if k is None:
            continue
        v = ne[k]
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            if isinstance(ne.get(canon), (int, float)) and not isinstance(
                    ne.get(canon), bool) and float(ne[canon]) != float(v):
                raise ValueError(
                    f"{label}: arc {canon}={ne[canon]!r} conflicts with {k}={v!r}.")
            ne[canon] = float(v)
            ne.pop(k, None)
            sink.add("arc_angle_key")

    s_key = _first_key(ne, _ARC_START_KEYS)
    e_key = _first_key(ne, _ARC_END_KEYS)
    s_pt = _pt2(ne.get(s_key)) if s_key else None
    e_pt = _pt2(ne.get(e_key)) if e_key else None
    m_key = _first_key(ne, _ARC_MID_KEYS)
    m_pt = _pt2(ne.get(m_key)) if m_key else None
    has_bulge = "bulge" in ne
    if s_pt is None and e_pt is None:
        if has_bulge:
            raise ValueError(
                f"{label}: arc bulge={ne.get('bulge')!r} needs point endpoints "
                f'from=[x,y] and to=[x,y] (or start/end). Canonical arcs use '
                f"center/radius/start/end angles.")
        return  # already angular (or nothing to work with) — engine reports the rest
    if s_pt is None or e_pt is None:
        raise ValueError(
            f"{label}: an arc given point endpoints needs BOTH of them; got "
            f"{s_key}={ne.get(s_key)!r}, {e_key}={ne.get(e_key)!r}.")

    center = _pt2(ne.get("center"))
    if has_bulge and m_pt is not None:
        raise ValueError(
            f"{label}: arc gives both bulge={ne.get('bulge')!r} and {m_key}="
            f"{ne.get(m_key)!r}. Use from/to plus bulge, OR start/mid/end.")
    if has_bulge:
        # A bulge is tan(signed sweep/4), the standard polyline-arc spelling. Endpoints
        # plus any non-zero bulge determine one circle and direction exactly. The live
        # 2026-08-04 IWB-holster run used this complete form; dropping it left an open
        # profile that could only fail later with "profile sketch has no closed face".
        raw_bulge = ne["bulge"]
        if not isinstance(raw_bulge, (int, float)) or isinstance(raw_bulge, bool):
            raise ValueError(
                f"{label}: arc bulge={raw_bulge!r} must be a non-zero number "
                f"(tan(signed sweep/4)); or use center=[x,y] with point endpoints.")
        bulge = float(raw_bulge)
        if bulge == 0.0:
            raise ValueError(
                f"{label}: arc bulge=0 describes a straight line. Use "
                f'{{"type":"line","p1":[x,y],"p2":[x,y]}} or a non-zero bulge.')
        dx, dy = e_pt[0] - s_pt[0], e_pt[1] - s_pt[1]
        chord = math.hypot(dx, dy)
        if chord == 0.0:
            raise ValueError(
                f"{label}: arc bulge endpoints are identical at {list(s_pt)}; "
                f"from/to must be distinct points.")
        offset = chord * (1.0 - bulge * bulge) / (4.0 * bulge)
        implied = ((s_pt[0] + e_pt[0]) / 2.0 - dy / chord * offset,
                   (s_pt[1] + e_pt[1]) / 2.0 + dx / chord * offset)
        if center is not None and math.dist(center, implied) > 1e-6 * max(
                1.0, math.dist(s_pt, implied)):
            raise ValueError(
                f"{label}: arc center={list(center)} disagrees with bulge={bulge}, "
                f"which implies {[round(v, 6) for v in implied]}. Give from/to plus "
                f"bulge, OR the centre, not both.")
        implied_ccw = bulge > 0.0
        if isinstance(ne.get("ccw"), bool) and ne["ccw"] != implied_ccw:
            raise ValueError(
                f"{label}: arc ccw={ne['ccw']} conflicts with bulge={bulge}; "
                f"{'positive' if implied_ccw else 'negative'} bulge means "
                f"{'counter-clockwise' if implied_ccw else 'clockwise'}.")
        center = implied
        ne["ccw"] = implied_ccw
        ne.pop("bulge")
        sink.add("arc_bulge")
    elif m_pt is not None:
        # Circumcentre of the three points.
        ax, ay = s_pt
        bx, by = m_pt
        cx_, cy_ = e_pt
        d = 2.0 * (ax * (by - cy_) + bx * (cy_ - ay) + cx_ * (ay - by))
        if abs(d) < 1e-9:
            raise ValueError(
                f"{label}: the three arc points {s_pt}, {m_pt}, {e_pt} are collinear, "
                f"so they define a straight line rather than an arc. Use a line, or "
                f"move the middle point off the chord.")
        ux = ((ax * ax + ay * ay) * (by - cy_) + (bx * bx + by * by) * (cy_ - ay)
              + (cx_ * cx_ + cy_ * cy_) * (ay - by)) / d
        uy = ((ax * ax + ay * ay) * (cx_ - bx) + (bx * bx + by * by) * (ax - cx_)
              + (cx_ * cx_ + cy_ * cy_) * (bx - ax)) / d
        computed = (ux, uy)
        if center is not None and math.dist(center, computed) > 1e-6 * max(
                1.0, math.dist(s_pt, computed)):
            raise ValueError(
                f"{label}: arc center={list(center)} disagrees with the centre implied "
                f"by start/mid/end ({[round(v, 6) for v in computed]}). Give the three "
                f"points OR the centre, not both.")
        center = computed
        # Traversal order start -> mid -> end fixes the sweep direction.
        ne["ccw"] = ((bx - ax) * (cy_ - ay) - (by - ay) * (cx_ - ax)) > 0
        ne.pop(m_key, None)
        sink.add("arc_three_point")
    elif center is None:
        raise ValueError(
            f"{label}: an arc through {list(s_pt)} and {list(e_pt)} needs a "
            f"center=[x,y], a third point on the arc (mid=[x,y]), or a non-zero "
            f"bulge — two endpoints alone describe infinitely many arcs.")

    r_start = math.dist(center, s_pt)
    r_end = math.dist(center, e_pt)
    if abs(r_start - r_end) > max(1e-6, 1e-4 * max(r_start, r_end)):
        raise ValueError(
            f"{label}: arc endpoints are not the same distance from the centre "
            f"({r_start:.6g} mm vs {r_end:.6g} mm), so they do not lie on one arc.")
    radius = (r_start + r_end) / 2.0
    declared = _flat_radius(ne)[0] if "radius" not in ne else ne.get("radius")
    if isinstance(declared, (int, float)) and not isinstance(declared, bool) \
            and abs(float(declared) - radius) > max(1e-6, 1e-4 * radius):
        raise ValueError(
            f"{label}: arc radius={declared!r} disagrees with the endpoints, which are "
            f"{radius:.6g} mm from the centre.")
    ne["center"] = [center[0], center[1]]
    ne["radius"] = radius
    ne["start"] = _arc_angle(center, s_pt)
    ne["end"] = _arc_angle(center, e_pt)
    for k in (s_key, e_key):
        if k not in ("start", "end"):
            ne.pop(k, None)
    for k in _RADIUS_KEYS + _DIAMETER_KEYS:
        if k != "radius":
            ne.pop(k, None)
    if "ccw" not in ne:
        # Centre + two endpoints are consistent with BOTH the arc and its complement, and
        # the engine has no default for the direction. A guess here builds the other arc.
        raise ValueError(
            f"{label}: an arc from {list(s_pt)} to {list(e_pt)} about center="
            f"{[center[0], center[1]]} needs its direction — ccw:true (counter-clockwise "
            f"from start to end) or ccw:false (clockwise), or a third point on the arc "
            f"(mid=[x,y]) — the two arcs between the endpoints are complements of each other.")
    sink.add("arc_endpoints")


def _norm_datum(v: Any) -> Optional[str]:
    """A plane/axis word -> the engine's reserved datum token. Non-strings -> None.

    An already-canonical token, an f<N> feature id and a same-batch "$N" placeholder are
    returned untouched; anything the map does not know is handed back verbatim so the
    engine (not this function) reports it.
    """
    if not isinstance(v, str) or not v.strip():
        return None
    s = v.strip()
    if s in _DATUM_TOKENS or _FID_RE.match(s) or _BATCH_REF_RE.match(s):
        return s
    return _DATUM_WORDS.get(s.lower().replace(" ", "").replace("-", "_"), s)


def _is_canon_datum(v: Any) -> bool:
    """True when a bare-string ref would satisfy validate_sel_or_datum as-is."""
    return isinstance(v, str) and (v in _DATUM_TOKENS or bool(_FID_RE.match(v))
                                   or bool(_BATCH_REF_RE.match(v)))


def _norm_dim_value(c: dict) -> dict:
    """Wrap a bare numeric dimension value in the engine's {value, expr} literal."""
    if c.get("type") in _DIM_CTYPES:
        val = c.get("value")
        if isinstance(val, (int, float)) and not isinstance(val, bool):
            c["value"] = {"value": val, "expr": None}
        elif isinstance(val, dict) and "value" in val and "expr" not in val:
            c["value"] = {"value": val["value"], "expr": val.get("expr")}
        c.setdefault("driven", False)
    return c


# A POLYLINE is how a model draws a revolve/extrude profile in one breath
# ({"type":"polyline","closed":true,"points":[[x,y],…]}) and the engine has no such
# entity type, so the whole batch died on «params.entities[0].type: not a sketch entity
# type» (live run 2026-07-27, "mudbucket"). Unlike `rectangle`/`polygon` — which
# session.cpp already expands from a size — a polyline carries its own coordinates, so
# turning it into the N `line` entities it names needs no geometry guessing at all.
_POLYLINE_TYPES = frozenset({"polyline", "poly_line", "polyline_closed"})


def _polyline_points(ent: dict) -> list:
    """The polyline's [x,y] points, consecutive duplicates dropped. [] = not expandable."""
    raw = ent.get("points")
    if not isinstance(raw, list):
        return []
    pts: list = []
    for p in raw:
        q = _xy(p)
        if not (isinstance(q, list) and len(q) == 2 and _is_num(q[0]) and _is_num(q[1])):
            return []
        if not pts or pts[-1] != q:
            pts.append(q)
    return pts


def _expand_polyline(ent: dict, start_id: int) -> list:
    """A polyline entity -> the `line` entities it means, ids e<start_id+1…>.

    `closed` adds the segment back to the first point (a repeated closing point is the
    same segment, so it is dropped first). [] when the shape is not unambiguously a
    polyline — a non-[x,y] point, or fewer than two distinct points — so the engine's
    own error still teaches instead of this inventing a profile.
    """
    pts = _polyline_points(ent)
    closed = bool(ent.get("closed", ent.get("close", False)))
    if closed and len(pts) > 1 and pts[0] == pts[-1]:
        pts = pts[:-1]
    if len(pts) < 2:
        return []
    constr = bool(ent.get("construction", False))
    segs = [(pts[i], pts[i + 1]) for i in range(len(pts) - 1)]
    if closed and len(pts) > 2:
        segs.append((pts[-1], pts[0]))
    return [{"id": f"e{start_id + i + 1}", "type": "line", "construction": constr,
             "p1": list(a), "p2": list(b)} for i, (a, b) in enumerate(segs)]


#: What a model calls the field naming a sketch entity's shape. The engine reads only
#: `type`; a live run (2026-07-28) sent a perfectly valid six-line hexagon as
#: {"kind":"line","p1":…,"p2":…} and every entity was rejected as "not a sketch entity
#: type" — a whole sketch lost to one synonym.
_ENTITY_TYPE_ALIASES = ("kind", "shape", "entity", "entity_type", "etype", "geom_type")

#: Sketch entity shapes the ENGINE can build from two opposite corners
#: (core/doc/session.cpp ~1403: `et == "rectangle" || et == "rect"`). It reads those
#: corners ONLY as arrays — corner1/corner2, p1/p2 or min/max — so the flat
#: coordinate dialect the `line` branch already understands (x1/y1/x2/y2) lands one
#: slot over and dies on "rectangle: expected center-form … or two-corner form".
#: Live run 2026-07-29 (lexus_f_keychain): all three regions of an embossed "F" were
#: written {"kind":"rect","x1":10,"y1":-6,"x2":16,"y2":12} and the whole sketch was
#: rejected — the model had to guess the canonical spelling on a second call.
_TWO_CORNER_TYPES = frozenset({"rectangle", "rect"})

#: Width/height spellings the engine's center-form accepts (session.cpp ~1440).
_RECT_W_KEYS = ("width", "w", "dx", "length")
_RECT_H_KEYS = ("height", "h", "dy", "depth")


def _flat_corners(e: dict) -> Optional[tuple[list, list]]:
    """(corner1, corner2) for a rectangle that names its corners flat, else None.

    Declines when either two-corner slot is already filled, and when the entity
    carries a width AND a height — that payload already satisfies the engine's
    center-form, so rewriting it would change a working call.
    """
    if any(k in e for k in ("corner1", "p1", "min")) and any(
            k in e for k in ("corner2", "p2", "max")):
        return None
    if any(k in e for k in _RECT_W_KEYS) and any(k in e for k in _RECT_H_KEYS):
        return None
    c1 = _flat_point(e, "x1", "y1")
    c2 = _flat_point(e, "x2", "y2")
    if c1 is None or c2 is None:
        return None
    return c1, c2


def _entity_type_alias(e: dict) -> Optional[str]:
    """The alias key carrying this entity's shape word, when `type` is missing."""
    if isinstance(e.get("type"), str) and e["type"].strip():
        return None
    for k in _ENTITY_TYPE_ALIASES:
        v = e.get(k)
        if isinstance(v, str) and v.strip():
            return k
    return None


# ---------------------------------------------------------------------------
# RELATION / DIMENSION dialect (model-robustness).
#
# validate.cpp::CONSTRAINT_SPECS is a CLOSED 20-word vocabulary and anything outside it
# kills the WHOLE batch («"perp" is not a constraint type»), taking the sketch and every
# feature that referenced it with it. Measured against the live engine 2026-07-30 over 40
# realistic relation payloads and 29 dimension payloads: 22 relations and 17 dimensions
# were rejected, and every single one was a pure SPELLING miss on a relation the solver
# already implements. Map the spellings a modeler actually writes onto the engine's.
#
# A value is either the canonical token, or (token, extra-fields) when the dialect word
# carries MEANING the canonical token needs a field to express — "horizontal_distance" is
# the engine's `distance` with axis:"h" (validate.cpp:1155), not a distinct relation.
_CONSTRAINT_TYPE_ALIASES: dict[str, Any] = {
    "coincidence": "coincident", "coinc": "coincident", "coincide": "coincident",
    "point_coincident": "coincident", "merge_points": "coincident", "connect": "coincident",
    "horiz": "horizontal", "hor": "horizontal", "horizontal_relation": "horizontal",
    "vert": "vertical", "vertical_relation": "vertical",
    "par": "parallel", "parallel_to": "parallel", "parallelism": "parallel",
    "perp": "perpendicular", "perpendicular_to": "perpendicular", "normal": "perpendicular",
    "orthogonal": "perpendicular", "perpendicularity": "perpendicular",
    "tangent_to": "tangent", "tangency": "tangent",
    "equal_length": "equal", "equal_radius": "equal", "same_length": "equal",
    "same_radius": "equal", "equals": "equal", "equality": "equal",
    "coaxial": "concentric", "concentric_with": "concentric", "same_center": "concentric",
    "colinear": "collinear", "co_linear": "collinear", "collinearity": "collinear",
    "mid": "midpoint", "midpoint_of": "midpoint", "mid_point": "midpoint",
    "symmetric_about": "symmetric", "symmetry": "symmetric", "mirror": "symmetric",
    "fixed": "fix", "lock": "fix", "locked": "fix", "anchor": "fix", "pin": "fix",
    "ground": "fix", "grounded": "fix",
    "point_on_line": "point_on", "point_on_entity": "point_on", "point_on_curve": "point_on",
    "on_line": "point_on", "on_curve": "point_on", "on_entity": "point_on",
    "rad": "radius", "radial": "radius", "radius_dimension": "radius",
    "radial_dimension": "radius", "radial_dim": "radius",
    "dia": "diameter", "diametral": "diameter", "diameter_dimension": "diameter",
    "dia_dimension": "diameter",
    "angular": "angle", "angle_dimension": "angle", "angular_dimension": "angle",
    "length_dimension": "length", "line_length": "length",
    "distance_between": "distance", "linear_dimension": "distance",
    "linear_dim": "distance", "distance_dimension": "distance",
    "horizontal_distance": ("distance", {"axis": "h"}),
    "horizontal_dimension": ("distance", {"axis": "h"}),
    "distance_x": ("distance", {"axis": "h"}), "dist_x": ("distance", {"axis": "h"}),
    "dx_distance": ("distance", {"axis": "h"}), "dim_horizontal": ("distance", {"axis": "h"}),
    "vertical_distance": ("distance", {"axis": "v"}),
    "vertical_dimension": ("distance", {"axis": "v"}),
    "distance_y": ("distance", {"axis": "v"}), "dist_y": ("distance", {"axis": "v"}),
    "dy_distance": ("distance", {"axis": "v"}), "dim_vertical": ("distance", {"axis": "v"}),
}

#: Type words that name "put a dimension here" without saying WHICH — SolidWorks' one
#: Smart Dimension button. The engine has no such type, so the concrete one is resolved
#: from the refs (a lone circle/arc -> radius, a lone line -> length, two refs ->
#: distance) and the model is told which it got.
_GENERIC_DIM_TYPES = frozenset({
    "dimension", "dim", "smart_dimension", "smartdimension", "measure", "size"})

#: Constraint ref-slot spellings, in the order the engine's `refs` list wants them.
#: `entities`/`handles` were already understood; the PAIRED forms below are what a model
#: reaches for when it thinks of a relation as "between A and B" rather than as a list,
#: and every one of them landed on «refs: coincident takes 2..2 refs» (live probe).
_CONSTRAINT_REF_PAIRS = (
    ("a", "b"), ("first", "second"), ("entity1", "entity2"), ("entity_1", "entity_2"),
    ("e1", "e2"), ("ref1", "ref2"), ("r1", "r2"), ("from", "to"),
)
#: Single-slot ref spellings for the 1-ref relations (fix/horizontal/radius/…).
_CONSTRAINT_REF_SINGLES = ("entity", "ref", "target", "handle", "on", "of")
#: List-shaped ref spellings beyond the two the normalizer already read.
_CONSTRAINT_REF_LISTS = ("refs", "entities", "handles", "elements", "items", "targets")
#: How many refs each relation needs (validate.cpp::CONSTRAINT_SPECS lower bound). Used
#: only to decide whether a relation is still SHORT after the first ref slot resolved, so
#: a payload that spread its two refs over two dialects is completed rather than lost.
_CONSTRAINT_ARITY = {
    "coincident": 2, "parallel": 2, "perpendicular": 2, "tangent": 2, "collinear": 2,
    "equal": 2, "concentric": 2, "coradial": 2, "midpoint": 2, "point_on": 2, "angle": 2,
    "symmetric": 3, "rotate_point": 3, "horizontal": 1, "vertical": 1, "fix": 1, "length": 1,
    "radius": 1, "diameter": 1, "distance": 2, "signed_distance": 2, "arc_length": 1,
    "intersection": 3, "equal_offset": 4, "smooth": 2, "equal_curve_length": 2,
}

#: What a model calls the axis a `distance` dimension projects onto. The engine takes only
#: 'h'/'v' (validate.cpp:1155) and rejects everything else, so the world-axis and prose
#: spellings are mapped on. Purely a rename: 'x' IS the horizontal projection here.
_DIM_AXIS_WORDS = {
    "x": "h", "+x": "h", "h": "h", "horizontal": "h", "horiz": "h", "u": "h", "dx": "h",
    "y": "v", "+y": "v", "v": "v", "vertical": "v", "vert": "v", "dy": "v",
}

#: Where a `symmetric` relation's MIRROR LINE hides when it is not the third ref. The
#: engine wants refs=[a, b, axis]; a model that writes the axis in its own slot loses the
#: relation to «refs: symmetric takes 3..3 refs». Read only for `symmetric` — `axis` on a
#: `distance` is the h/v projection selector and means something else entirely.
_SYMMETRY_AXIS_KEYS = ("axis", "about", "line", "mirror_line", "symmetry_line", "centerline")

#: Where a dimension's NUMBER hides when it is not under `value`. A model naming the
#: number after the quantity ({"type":"radius","radius":7}) got «value: required for
#: radius» and lost the batch.
_DIM_VALUE_KEYS = ("value", "distance", "length", "radius", "diameter", "angle",
                   "dim", "amount", "measure", "val", "size", "d")

#: Truthy under these and the dimension is a REFERENCE (driven) dimension: it reports the
#: geometry instead of forcing it. The engine spells that `driven`, and used to IGNORE
#: every other spelling in silence — the single worst outcome measured this session. Live
#: probe 2026-07-30: {"type":"length","refs":["e1"],"value":80,"reference":true} returned
#: ok and STRETCHED e1 from 40.1 mm to 80 mm. The model asked for a measurement and got
#: geometry it never requested, with nothing in the response saying so.
_DRIVEN_TRUE_KEYS = ("driven", "reference", "is_reference", "reference_dimension",
                     "readonly", "read_only")
#: …and the inverse spelling: driving:true means driven:false.
_DRIVING_KEYS = ("driving", "is_driving")

#: Point-handle suffix spellings. The engine's HANDLE_RE takes e<N> optionally followed by
#: one of its OWN sub-names (validate.cpp ENTITY_SUBS); everything else is «not a valid
#: handle», which names no alternative.
_HANDLE_SUB_ALIASES = {
    "centre": "center", "centerpoint": "center", "center_point": "center", "c": "center",
    "1": "p1", "2": "p2", "a": "p1", "b": "p2",
    "p": "p1", "point1": "p1", "point2": "p2", "pt1": "p1", "pt2": "p2",
    "startpoint": "start", "start_point": "start", "endpoint": "end", "end_point": "end",
}
#: A `line`/`slot` names its ends p1/p2, so .start/.end on one must become them (the
#: engine already accepts .start/.end on an arc, where they ARE the sub-names).
_LINE_END_SUBS = {"start": "p1", "end": "p2"}
#: The modeler's own entity alias ("l0"/"l5", session.cpp::sketch_entity_aliases) and the
#: case-shifted canonical id. `c<N>` is deliberately absent: that is a CONSTRAINT id.
_MODELER_EID_RE = re.compile(r"^[lLeE](\d+)$")
_DEG_NUM_RE = re.compile(r"^\s*(-?\d+(?:\.\d+)?)\s*(?:deg|degs|degree|degrees|°)\s*$",
                         re.IGNORECASE)


def _dim_number(v: Any, angular: bool) -> Optional[float]:
    """The plain number a dimension carries, or None when it is not unambiguously one.

    Accepts the bare number, the canonical {"value":N,"expr":null} wrapper, a mm-unit
    literal ("50mm" -> 50) and — for an ANGLE only — a degree literal ("90deg" -> 90).
    A real expression string ("width/2") is left alone: the engine evaluates those.
    """
    if _is_num(v):
        return float(v)
    if isinstance(v, dict) and not v.get("expr") and _is_num(v.get("value")):
        return float(v["value"])
    if isinstance(v, str):
        if angular:
            m = _DEG_NUM_RE.match(v)
            if m:
                return float(m.group(1))
        mm = _dim_mm(v)
        if mm is not None:
            return float(mm)
    return None


def _norm_handle(h: Any, etypes: dict[str, str]) -> Any:
    """One constraint ref -> the handle spelling validate.cpp's HANDLE_RE accepts.

    `etypes` maps entity id -> type for THIS sketch, which is what makes `.start` on a
    line resolvable to `.p1`. Anything not recognisably a handle is returned untouched so
    the caller (not this function) decides whether to teach or defer.
    """
    if not isinstance(h, str) or not h.strip():
        return h
    s = h.strip().replace(":", ".")
    base, _, sub = s.partition(".")
    m = _MODELER_EID_RE.match(base)
    if m:
        # "L1"/"E1"/"l1" — the modeler's own entity alias, and the case-shifted canonical
        # id. Both fail HANDLE_RE, which is case-sensitive on a lowercase `e`.
        base = "e" + m.group(1)
    if sub:
        low = sub.lower()
        sub = _HANDLE_SUB_ALIASES.get(low, low)
        if etypes.get(base) in ("line", "slot"):
            sub = _LINE_END_SUBS.get(sub, sub)
    return base + ("." + sub if sub else "")


def _constraint_dialect_keys(c: dict) -> bool:
    """True when a constraint carries any spelling the normalizer must rewrite.

    Read by _sketch_needs_norm so a sketch whose ENTITIES are already canonical still
    reaches the constraint pass — without this, {"type":"perp"} beside canonical geometry
    slipped past normalization entirely and died in validate.
    """
    if not isinstance(c, dict):
        return False
    ctype = _slug(c.get("type"))
    if ctype in _CONSTRAINT_TYPE_ALIASES or ctype in _GENERIC_DIM_TYPES:
        return True
    if any(k in c for k in _DRIVEN_TRUE_KEYS[1:]) or any(k in c for k in _DRIVING_KEYS):
        return True
    if not isinstance(c.get("refs"), list):
        return True
    if (ctype in ("distance", "signed_distance", "equal_offset")
            and isinstance(c.get("axis"), str)
            and _DIM_AXIS_WORDS.get(c["axis"].strip().lower(), c["axis"]) != c["axis"]):
        return True
    if ctype in _DIM_CTYPES and not _is_dim_object(c.get("value")):
        return True
    return False


def _natural_key(s: Any) -> tuple:
    """e2 < e10: an id roster listed lexicographically (e10, e11, e2…) reads as scrambled."""
    m = re.fullmatch(r"(.*?)(\d+)", s) if isinstance(s, str) else None
    return (m.group(1), int(m.group(2))) if m else (str(s), -1)


def _id_assignment_note(renamed: Optional[dict], expanded: Optional[dict]) -> str:
    """How this sketch's entity ids were actually assigned, for a dangling-ref refusal."""
    parts = ["an e<N> id you gave is kept; any other id takes the next free e<N> "
             "in list order"]
    moved = sorted(((k, v) for k, v in (renamed or {}).items() if k != v),
                   key=lambda kv: _natural_key(kv[1]))
    if moved:
        parts.append(", ".join(f'your "{k}" is {v}' for k, v in moved))
    for pid, segs in (expanded or {}).items():
        span = segs[0] if len(segs) == 1 else f"{segs[0]}..{segs[-1]}"
        parts.append(f'polyline "{pid}" became lines {span}')
    return "; ".join(parts)


def _normalize_one_constraint(c: dict, remap, etypes: Optional[dict], label: str,
                              rewrites: set, expanded: Optional[dict] = None,
                              renamed: Optional[dict] = None) -> dict:
    """One relation/dimension -> the engine's canonical constraint object.

    `remap` rewrites an AUTHORED entity id onto the e<N> the entity pass minted; `etypes`
    is the resulting id -> type map, which is what lets `.start` on a line resolve to
    `.p1` and what makes a dangling ref detectable HERE, where the valid ids can be named.
    Rewrites are accumulated in `rewrites` so a 30-constraint sketch emits one note per
    KIND of rewrite, not one per constraint.
    Raises ValueError for a ref that names nothing — a dangling relation is never dropped.
    `expanded` maps an expanded polyline's authored id -> its segment ids: a ref to it is
    not dangling (the caller fans a `fix` out or teaches), and it and `renamed` (authored
    id -> assigned e<N>) let the refusal state the id assignment that actually happened.
    """
    # etypes=None means "the entity roster is not in hand" — the standalone
    # sketch_add_constraint op names a sketch that is already in the document, so the
    # membership check belongs to the engine there. Type/ref/value normalization is
    # roster-independent and still runs.
    roster_known = etypes is not None
    etypes = etypes or {}
    nc = dict(c)

    # ---- type ---------------------------------------------------------------
    raw_type = nc.get("type")
    ctype = _slug(raw_type)
    alias = _CONSTRAINT_TYPE_ALIASES.get(ctype)
    if isinstance(alias, tuple):
        ctype, extras = alias
        nc.update(extras)
        rewrites.add(f'"{raw_type}" -> {ctype} + axis:"{extras["axis"]}"')
    elif isinstance(alias, str):
        rewrites.add(f'"{raw_type}" -> {alias}')
        ctype = alias
    generic = ctype in _GENERIC_DIM_TYPES
    if generic:
        # "Which dimension" named in a PARAM rather than in the type — the shape a model
        # writes when it thinks of the type as the category ({"type":"dimension",
        # "kind":"length"}). An explicit concrete kind settles it with no guessing.
        for key in ("kind", "dim_type", "dimension_type", "measure", "subtype"):
            named = _slug(nc.get(key))
            concrete = _CONSTRAINT_TYPE_ALIASES.get(named, named)
            if isinstance(concrete, tuple):
                concrete, extras = concrete
                nc.update(extras)
            if concrete in _DIM_CTYPES:
                rewrites.add(f'"{raw_type}" + {key}:"{nc[key]}" -> {concrete}')
                ctype = concrete
                generic = False
                nc.pop(key, None)
                break
    if ctype:
        nc["type"] = ctype

    # ---- refs ---------------------------------------------------------------
    refs = None
    for key in _CONSTRAINT_REF_LISTS:
        v = nc.get(key)
        if isinstance(v, list):
            refs = list(v)
            if key != "refs":
                rewrites.add(f"{key}[] -> refs[]")
            break
        if isinstance(v, str) and v.strip():
            # A 1-ref relation written without the list ({"type":"fix","refs":"e5"}).
            refs = [v]
            rewrites.add(f'{key}:"…" -> refs:["…"]')
            break
    # Slots not yet consumed may still hold the refs the relation is short of — a model
    # that wrote {"refs":"e1.p2","b":"e2.p1"} named both, one per dialect. Top up rather
    # than lose the relation to «coincident takes 2..2 refs».
    need = _CONSTRAINT_ARITY.get(ctype, 0)
    if refs is None or len(refs) < need:
        for a, b in _CONSTRAINT_REF_PAIRS:
            if isinstance(nc.get(a), str) and isinstance(nc.get(b), str):
                refs = (refs or []) + [nc[a], nc[b]]
                rewrites.add(f"{a}/{b} -> refs[]")
                break
            for key in (a, b):
                if refs and len(refs) < need and isinstance(nc.get(key), str) \
                        and nc[key].strip() and nc[key] not in refs:
                    refs = refs + [nc[key]]
                    rewrites.add(f"{key} -> refs[]")
    if refs is None or len(refs) < need:
        for key in _CONSTRAINT_REF_SINGLES:
            if isinstance(nc.get(key), str) and nc[key].strip():
                refs = (refs or []) + [nc[key]]
                rewrites.add(f"{key} -> refs[]")
                if len(refs) >= need:
                    break
    if refs is not None:
        if ctype == "symmetric" and len(refs) == 2:
            # The mirror line in its own slot. Only `symmetric` reads these keys — `axis`
            # on a distance is the h/v projection selector, a different thing entirely.
            for key in _SYMMETRY_AXIS_KEYS:
                v = nc.get(key)
                if isinstance(v, str) and v.strip():
                    refs.append(v)
                    nc.pop(key, None)
                    rewrites.add(f"symmetric {key} -> the third ref (refs=[a, b, axis])")
                    break
        out_refs = []
        for h in refs:
            h2 = _norm_handle(remap(h), etypes)
            if isinstance(h2, str) and h2 != h:
                rewrites.add(f'ref "{h}" -> "{h2}"')
            out_refs.append(h2)
        nc["refs"] = out_refs

    for key in _CONSTRAINT_REF_LISTS[1:] + _CONSTRAINT_REF_SINGLES:
        nc.pop(key, None)
    for a, b in _CONSTRAINT_REF_PAIRS:
        if a in nc and b in nc and a not in _DIM_VALUE_KEYS:
            nc.pop(a, None)
            nc.pop(b, None)

    # ---- dangling refs ------------------------------------------------------
    # A ref naming nothing is the one thing that must NEVER be quietly dropped: the sketch
    # then solves without the relation the model believes it placed. The engine does reject
    # it, but names no alternative («'e99' is not a valid handle»), so teach here where the
    # id roster is in hand.
    known = sorted(etypes, key=_natural_key)
    for h in (nc.get("refs") or []):
        if not isinstance(h, str):
            raise ValueError(
                f'{label}: constraint "{ctype or raw_type}" ref {h!r} is not an entity '
                f"handle. A relation references sketch entities by id — "
                f'{", ".join(known) if known else "(this sketch has no entities)"} — '
                f'optionally with a point suffix ("e1.p2", "e3.center").')
        if not roster_known:
            continue
        base = h.partition(".")[0]
        if h in ("axis.h", "axis.v") or base == "origin" or base in etypes or base in (expanded or {}):
            continue
        hint = ""
        if _BATCH_REF_RE.match(base):
            hint = ("  A \"$N\" placeholder names a FEATURE created earlier in this batch; "
                    "a sketch relation references entities INSIDE this sketch instead.")
        raise ValueError(
            f'{label}: constraint "{ctype or raw_type}" references entity "{base}", which '
            f"this sketch does not contain. Its entity ids are "
            f'{", ".join(known) if known else "(none — params.entities is empty)"} '
            f"({_id_assignment_note(renamed, expanded)}).{hint}")

    # ---- generic "put a dimension here" -------------------------------------
    if generic:
        refs_now = nc.get("refs") or []
        n = len(refs_now)
        first = refs_now[0] if n else ""
        # A 1-ref dimension measures a WHOLE entity (a line's length, a circle's radius);
        # a lone POINT handle ("e1.p1") measures nothing on its own, so it is the one shape
        # here that must not be guessed at.
        whole = isinstance(first, str) and "." not in first
        base_type = etypes.get(first, "") if whole else ""
        if n >= 2:
            ctype = "distance"
        elif base_type in ("circle", "arc"):
            ctype = "radius"
        elif base_type in ("line", "slot"):
            ctype = "length"
        elif not roster_known:
            raise ValueError(
                f'{label}: "{raw_type}" does not say WHICH dimension. On an existing '
                f"sketch this op cannot infer it, so name the concrete relation in "
                f'"type": length (one whole line), radius or diameter (one circle/arc), '
                f"distance (two refs), angle (two lines).")
        else:
            raise ValueError(
                f'{label}: "{raw_type}" does not say WHICH dimension, and refs='
                f"{refs_now} does not settle it. The engine names them explicitly: "
                f"distance (two refs), length (one whole line), radius/diameter (one "
                f"circle or arc), angle (two lines). A lone point handle like "
                f'"e1.p1" measures nothing — give the second point too.')
        nc["type"] = ctype
        rewrites.add(f'"{raw_type}" on {base_type or "2 refs"} -> {ctype}')

    # ---- axis and value -----------------------------------------------------
    if ctype in ("distance", "signed_distance", "equal_offset") and isinstance(nc.get("axis"), str):
        ax = _DIM_AXIS_WORDS.get(nc["axis"].strip().lower())
        if ax and ax != nc["axis"]:
            rewrites.add(f'axis:"{nc["axis"]}" -> "{ax}"')
            nc["axis"] = ax
    if ctype in _DIM_CTYPES:
        angular = ctype in ("angle", "rotate_point")
        num = _dim_number(nc.get("value"), angular)
        if num is None:
            for key in _DIM_VALUE_KEYS[1:]:
                if key not in nc:
                    continue
                num = _dim_number(nc[key], angular)
                if num is not None:
                    nc.pop(key, None)
                    rewrites.add(f"{ctype} value read from `{key}`")
                    break
        if num is not None:
            nc["value"] = {"value": _clean_num(num), "expr": None}
        elif isinstance(nc.get("value"), dict) and "value" in nc["value"]:
            nc["value"] = {"value": nc["value"]["value"], "expr": nc["value"].get("expr")}

        # driven / reference. Silently ignoring these made a REFERENCE dimension drive the
        # geometry (probe 2026-07-30: reference:true stretched a 40 mm line to 80 mm and
        # reported ok), so every spelling is resolved and echoed.
        driven = None
        for key in _DRIVEN_TRUE_KEYS:
            if key in nc and isinstance(nc[key], bool):
                driven = nc[key]
                if key != "driven":
                    nc.pop(key, None)
                    rewrites.add(f"{key}:{str(driven).lower()} -> driven:"
                                 f"{str(driven).lower()} (a reference dimension MEASURES "
                                 f"the geometry; it does not move it)")
                break
        if driven is None:
            for key in _DRIVING_KEYS:
                if key in nc and isinstance(nc[key], bool):
                    driven = not nc.pop(key)
                    rewrites.add(f"{key} -> driven:{str(driven).lower()} (the engine names "
                                 f"the INVERSE flag)")
                    break
        nc["driven"] = bool(driven)
    else:
        # A non-dimensional relation carrying a value is rejected outright
        # («value: parallel must not carry a value»); a null one is the same as absent.
        if nc.get("value") is None:
            nc.pop("value", None)

    return nc


#: What a model calls "this entity is construction geometry". The engine reads only
#: `construction`, and `bool(ne.get("construction", False))` silently swallowed every
#: other spelling — so a centreline written {"is_construction":true} became REAL profile
#: geometry, which is what the extrude then tries to sweep (live probe 2026-07-30: all
#: four alternative spellings produced construction=false with no note).
_CONSTRUCTION_ALIASES = ("is_construction", "for_construction", "construction_geometry",
                         "construction_line", "reference", "is_reference")
#: An entity type word that MEANS construction: SolidWorks' centreline, which every
#: mirror/revolve workflow starts with, is a `line` with construction:true. The engine has
#: no such entity type, so it was rejected outright as "not a sketch entity type".
_CONSTRUCTION_TYPES = {"centerline", "centreline", "construction_line", "axis_line"}
#: Words a model writes for a boolean it serialised as text. `bool("false")` is True, so
#: {"construction":"false"} silently INVERTED into construction geometry (probe verified).
_FALSE_WORDS = frozenset({"false", "no", "off", "0", "none", "null", ""})


def _as_bool(v: Any) -> Optional[bool]:
    """A flag however it is spelled — real bool, 0/1, or a serialised word. None = unknown."""
    if isinstance(v, bool):
        return v
    if isinstance(v, (int, float)):
        return bool(v)
    if isinstance(v, str):
        return v.strip().lower() not in _FALSE_WORDS
    return None


def _construction_alias_key(e: dict) -> Optional[str]:
    """The alias key carrying this entity's construction flag, when `construction` is not
    already a real bool. Also fires on the string form, which `bool()` inverts."""
    if isinstance(e.get("construction"), bool):
        return None
    if "construction" in e:
        return "construction"
    for k in _CONSTRUCTION_ALIASES:
        if k in e:
            return k
    return None


def _sketch_needs_norm(feat: dict, params: dict) -> bool:
    ents = params.get("entities") if isinstance(params.get("entities"), list) else feat.get("entities")
    cons = params.get("constraints") if isinstance(params.get("constraints"), list) else feat.get("constraints")
    if "entities" in feat or "constraints" in feat or "dimensions" in feat or "plane" in feat:
        return True
    if "dimensions" in params or "plane" in params:
        return True
    plane_ref = (feat.get("refs") or {}).get("plane")
    if not plane_ref:
        return True
    # A plane the model NAMED ("XZ", "Top Plane") is not a reserved datum, so the batch dies
    # on the dangling-ref guardrail even though every entity is already canonical. That path
    # never reached the normalizer before: fire on it too.
    if isinstance(plane_ref, str) and not _is_canon_datum(plane_ref):
        return True
    # `params.entities` / `params.constraints` are BOTH required for a sketch; a feature that
    # omits one is rejected outright ("params.constraints: required for sketch").
    if not isinstance(params.get("entities"), list) or not isinstance(
            params.get("constraints"), list):
        return True
    for e in (ents or []):
        if not isinstance(e, dict):
            continue
        if _entity_type_alias(e):
            return True
        # An object-form point ({"x":…,"y":…}) on an otherwise canonical entity: the
        # engine reads points only as arrays and would silently place the shape at the
        # origin, so this needs normalizing even though nothing else looks wrong.
        if any(isinstance(e.get(k), dict)
               for k in ("center", "p", "p1", "p2", "corner1", "corner2")):
            return True
        if _slug(e.get("type")) in _POLYLINE_TYPES:
            return True
        if not (isinstance(e.get("id"), str) and _EID_RE.match(e["id"])):
            return True
        if not isinstance(e.get("construction"), bool) or _construction_alias_key(e):
            return True
        if e.get("type") == "line" and ("p1" not in e or "p2" not in e):
            return True
        if e.get("type") in ("circle", "arc", "ellipse", "ellipse_arc") and "center" not in e:
            return True
        if e.get("type") in ("circle", "arc") and "radius" not in e:
            return True
        if e.get("type") == "arc" and "bulge" in e:
            return True
        if e.get("type") == "point" and "p" not in e:
            return True
        # A rectangle whose corners are flat numbers: canonical in every other respect,
        # but the engine reads corners only as arrays, so without this it never reaches
        # the normalizer and dies on the engine's center-form/two-corner rejection.
        if _slug(e.get("type")) in _TWO_CORNER_TYPES and _flat_corners(e) is not None:
            return True
    for c in (cons or []):
        if not isinstance(c, dict):
            continue
        if _constraint_dialect_keys(c):
            return True
        if not (isinstance(c.get("id"), str) and _CID_RE.match(c["id"])):
            return True
    return False

#: Side words a model uses when it names a face in prose, mapped to the engine's side token.
_FACE_SIDE_WORDS = {
    "top": "top", "upper": "top", "above": "top",
    "bottom": "bottom", "lower": "bottom", "under": "bottom", "underside": "bottom",
    "front": "front", "back": "back", "rear": "back",
    "left": "left", "right": "right",
}
_FACE_NOUNS = ("face", "surface", "facet")


def _face_phrase_query(v: Any) -> Optional[dict]:
    """'the top face' -> {"of": "face", "side": "top"}; anything else -> None.

    A prose FACE reference is not a datum. _norm_datum returns an unrecognized string
    UNCHANGED, so refs.plane="the top face" sailed through to the kernel and died on
    "'the top face' is neither a reserved datum nor a feature id" — which also stranded the
    extrude that referenced the sketch by name (live copilot run, 2026-07-28).

    Mapping it to the like-named ORIGIN DATUM would be wrong geometry, not a near miss:
    plane.top is z=0, while the top face of a 20mm boss is z=20. The geometry query resolves
    the actual face, so that is what a face phrase becomes. A phrase must name a face noun
    AND exactly one side, or it stays untouched for the datum path.
    """
    if not isinstance(v, str):
        return None
    words = re.findall(r"[a-z]+", v.lower())
    if not any(w in _FACE_NOUNS for w in words):
        return None
    sides = {_FACE_SIDE_WORDS[w] for w in words if w in _FACE_SIDE_WORDS}
    if len(sides) != 1:
        return None
    return {"of": "face", "side": sides.pop()}


#: Nouns that make a prose phrase name an EDGE (mirrors _FACE_NOUNS for the face path).
#: "corner" is deliberately NOT here: a corner is as often a vertex as an edge.
_EDGE_NOUNS = ("edge", "edges")
#: Words that mean "parallel to the Z axis". parse_axis_vec (core/doc/picks.cpp:585) reads
#: the literal "vertical" as Z too, so this is the engine's own vocabulary, not a guess.
_EDGE_VERTICAL_WORDS = ("vertical", "vertically", "upright")
#: "all edges" / "every edge" — an unfiltered query IS every edge, so it is unambiguous.
_EDGE_ALL_WORDS = ("all", "every", "each")


def _compact(v: Any) -> str:
    """A dict/value spelled the way the model should have written it (no stray spaces)."""
    return json.dumps(v, separators=(",", ":"), sort_keys=False)


def _edge_phrase_query(v: Any) -> Optional[dict]:
    """'the vertical edges' -> {"of":"edge","parallel":"z"}; anything ambiguous -> None.

    The EDGE twin of _face_phrase_query, and the same defect one slot over: a live copilot
    run (2026-07-28) asked for a fillet on "the vertical edges" and climbed four rejections
    — non-empty list, not-a-datum, kind not in [...], centroid missing — because prose is
    neither a selector nor a datum. The engine already resolves this exact geometry:
    picks.cpp::kQueryGrammar takes of/side/parallel, and parse_axis_vec reads "vertical"
    as the Z axis, so the phrase has one meaning and becomes that query.

    A phrase must name an EDGE noun and exactly one filter, or it stays untouched:
      * "horizontal edges" is TWO axes (x and y) — genuinely ambiguous, never guessed;
      * "the weird edges" names no filter the engine has;
    both keep the engine's teaching error instead of a silent wrong pick.
    """
    if not isinstance(v, str):
        return None
    words = re.findall(r"[a-z]+", v.lower())
    if not any(w in _EDGE_NOUNS for w in words):
        return None
    sides = {_FACE_SIDE_WORDS[w] for w in words if w in _FACE_SIDE_WORDS}
    vertical = any(w in _EDGE_VERTICAL_WORDS for w in words)
    if vertical and not sides:
        return {"of": "edge", "parallel": "z"}
    if sides and not vertical:
        if len(sides) != 1:
            return None
        return {"of": "edge", "side": sides.pop()}
    if not sides and not vertical and any(w in _EDGE_ALL_WORDS for w in words):
        return {"of": "edge"}
    return None


def _prose_geom_query(v: Any, kind: str) -> Optional[dict]:
    """The geometry query a prose FACE/EDGE phrase names, or None."""
    if kind == "face":
        return _face_phrase_query(v)
    if kind == "edge":
        return _edge_phrase_query(v)
    return None


#: A side token the ENGINE itself accepts under `side` (picks.cpp::kQueryGrammar), plus the
#: prose synonyms _FACE_SIDE_WORDS already knows. Used only where the ref SLOT has already
#: pinned the topology kind, so the face/edge noun a phrase would have to carry is implicit.
_BARE_SIDE_TOKENS = {
    **_FACE_SIDE_WORDS,
    "+x": "+x", "-x": "-x", "+y": "+y", "-y": "-y", "+z": "+z", "-z": "-z",
}


def _bare_side_query(v: Any, kind: str) -> Optional[dict]:
    """`refs.face="top"` -> `{"of":"face","side":"top"}`; anything else -> None.

    The phrase mappers need a face/edge NOUN ("the top face"), so the ONE-WORD form every
    model writes for the slot that already names the kind fell through to the datum path
    and died on «'top' is neither a reserved datum nor a feature id». Observed twice in one
    live sweep (claude-sonnet-5, 2026-08-04), on a plate and on a flange.
    """
    if kind not in ("face", "edge") or not isinstance(v, str):
        return None
    side = _BARE_SIDE_TOKENS.get(v.strip().lower())
    return {"of": kind, "side": side} if side else None


def _geom_ref_member(v: Any, kind: str) -> Optional[dict]:
    """One ref member -> the canonical geometry query it means, or None to leave it alone.

    Handles the prose phrase itself, the bare side word, and the {"query": …} wrapper the
    model reaches for ({"edges":{"query":"the vertical edges"}} — the live 2026-07-28
    rejection). A wrapper around a query DICT is just the query nested one level too deep,
    so it is unwrapped; a wrapper around prose that does not map is left in place so the
    engine still reports it.
    """
    q = _prose_geom_query(v, kind) or _bare_side_query(v, kind)
    if q is not None:
        return q
    if isinstance(v, dict) and set(v) == {"query"}:
        inner = v["query"]
        if isinstance(inner, dict) and inner:
            return dict(inner)
        return _prose_geom_query(inner, kind) or _bare_side_query(inner, kind)
    return None


#: Sketch params that legitimately hold a LIST and are not entity geometry.
_SKETCH_NON_GEOM_LISTS = frozenset({"entities", "constraints", "dimensions", "refs"})


def _stray_geometry_key(feat: dict, params: dict) -> Optional[str]:
    """A key holding what is unmistakably sketch geometry, that is not the entity list.

    "Unmistakably" = a non-empty list of dicts that each carry a geometry-shaped field.
    A list of strings, ids or numbers is NOT claimed — only a shape the caller clearly
    meant as entities, so this can reject without ever eating a legitimate param.
    """
    # Include every endpoint spelling the entity normalizer reads. In particular, the
    # live 2026-08-04 holster entities had `kind` plus from/to (no canonical `type`/p1/p2),
    # so omitting those fields let an unread list leak through to the engine.
    geom_fields = (
        "type", "points", "center", "radius",
        "p1", "p2", "start", "end", "from", "to", "a", "b",
        "start_point", "startpoint", "end_point", "endpoint",
        "x1", "y1", "x2", "y2",
    )
    for src in (params, feat):
        for key, val in src.items():
            if key in _SKETCH_NON_GEOM_LISTS or not isinstance(val, list) or not val:
                continue
            if all(isinstance(x, dict) and any(g in x for g in geom_fields) for x in val):
                return key
    return None


def _normalize_sketch_feature(feat: dict, notes: Optional[list] = None) -> dict:
    """Rewrite a natural/flat sketch add_feature into the engine's canonical shape."""
    params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
    sink = notes if isinstance(notes, list) else []

    def _pick(key: str) -> Any:
        if isinstance(params.get(key), list):
            return params[key]
        if isinstance(feat.get(key), list):
            return feat[key]
        return None

    # A sketch with no `entities` at all is still a sketch: the engine REQUIRES
    # params.entities and params.constraints on every one, so an empty profile must be
    # normalized into the canonical empty lists rather than skipped.
    ents_in = _pick("entities")
    ents_key = "entities"
    if ents_in is None:
        # Aliases for the entity list. `_pick` only accepts LIST values, so the singular
        # shape/profile/curve/element/entity/segment spellings are unambiguously entity
        # collections too. `outline` and `sketch` are deliberately excluded: an outline
        # may be a raw point chain, while sketch commonly names a profile reference.
        # `profile` is the verbatim live 2026-08-04 IWB-holster spelling; before this it
        # leaked into refs and the validator taught the model the wrong layer.
        for alias in (
                "shape", "shapes", "profile", "profiles", "geometry",
                "curve", "curves", "element", "elements", "entity",
                "segment", "segments"):
            alt = _pick(alias)
            if alt is not None:
                ents_in, ents_key = alt, alias
                sink.append(
                    f'{_feat_label(feat, "sketch")}: read params.{alias} as the sketch '
                    f"entity list — a sketch carries params.entities (each one a "
                    f"line/arc/circle/polygon/rectangle/polyline)")
                break
    ents_in = ents_in or []
    if not ents_in:
        # Geometry the model DID send, under a key nothing here reads. Creating the sketch
        # anyway is the worst outcome: the call reports ok, the sketch is empty, and the
        # extrude that references it dies later on "profile sketch has no closed face" —
        # an error that names neither the real cause nor a fix. Reject here, naming the key.
        stray = _stray_geometry_key(feat, params)
        if stray:
            raise ValueError(
                f'sketch "{_feat_label(feat, "sketch")}": params.{stray} holds geometry but '
                f"a sketch's entities live in params.entities — move them there. Each entity "
                f'is one shape: {{"type":"line","p1":[x,y],"p2":[x,y]}}, '
                f'{{"type":"circle","center":[x,y],"radius":r}}, '
                f'{{"type":"polygon","sides":6,"center":[x,y],"radius":r}}, '
                f'{{"type":"rectangle","center":[x,y],"width":w,"height":h}} or '
                f'{{"type":"polyline","closed":true,"points":[[x,y],…]}}.')
    if not _sketch_needs_norm(feat, params):
        return feat  # already canonical — leave byte-identical

    cons_in = _pick("constraints") or []
    dims_in = _pick("dimensions") or []

    id_map: dict[str, str] = {}
    norm_ents: list = []
    eid = 0
    reserved_eids = {e["id"] for e in ents_in if isinstance(e, dict)
                     and isinstance(e.get("id"), str) and _EID_RE.fullmatch(e["id"])}
    expanded_ids: dict[str, list[str]] = {}
    expanded_segs: dict[str, list[dict]] = {}
    # Flat shorthand a model writes instead of the engine's canonical entity fields
    # (cx/cy for center, r/d/dia/diameter for radius, x1/y1/x2/y2 for a line's
    # endpoints, x/y for a lone point) — tracked here so a 29-circle lattice sketch
    # emits ONE batch note, not one per entity.
    used_shorthand: set[str] = set()
    used_alias_keys: set[str] = set()
    for e in ents_in:
        if not isinstance(e, dict):
            norm_ents.append(e)
            continue
        alias = _entity_type_alias(e)
        if alias:
            # {"kind":"line",…} — the shape word is right, the FIELD name is a synonym.
            e = {"type": e[alias], **{k: v for k, v in e.items() if k != alias}}
            used_alias_keys.add(alias)
        if _slug(e.get("type")) in _POLYLINE_TYPES:
            # Expansion must not consume a canonical id belonging to another entity.
            start = max([eid] + [int(x[1:]) for x in reserved_eids])
            seg = _expand_polyline(e, start)
            if seg:
                pid = e.get("id")
                if isinstance(pid, str) and pid:
                    if pid in id_map or pid in expanded_ids:
                        raise ValueError(f'sketch "{_feat_label(feat, "sketch")}": '
                                         f"duplicate entity id {pid!r}")
                    expanded_ids[pid] = [x["id"] for x in seg]
                    expanded_segs[pid] = seg
                eid = start + len(seg)
                norm_ents.extend(seg)
                span = seg[0]["id"] if len(seg) == 1 else f'{seg[0]["id"]}..{seg[-1]["id"]}'
                sink.append(
                    f'{_feat_label(feat, "sketch")}: expanded the polyline into '
                    f"{len(seg)} line entities ({span}) — a sketch entity is one segment "
                    f"(line/arc/circle/spline), so a profile is a list of them")
                continue
            # < 2 distinct points, or a point that is not [x,y]: nothing unambiguous to
            # expand. Fall through and let the engine name what is wrong with it.
        eid += 1
        raw_id = e.get("id")
        if isinstance(raw_id, str) and _EID_RE.fullmatch(raw_id):
            new_id = raw_id
        else:
            while f"e{eid}" in reserved_eids:
                eid += 1
            new_id = f"e{eid}"
            reserved_eids.add(new_id)
        if isinstance(raw_id, str) and raw_id:
            if raw_id in id_map or raw_id in expanded_ids:
                raise ValueError(f'sketch "{_feat_label(feat, "sketch")}": duplicate entity id {raw_id!r}')
            id_map[raw_id] = new_id
        ne = dict(e)
        ne["id"] = new_id
        if _slug(ne.get("type")) in _CONSTRUCTION_TYPES:
            # A centreline IS a construction line — the engine has no separate type.
            ne["type"] = "line"
            ne["construction"] = True
            used_shorthand.add("centerline")
        else:
            ck = _construction_alias_key(ne)
            flag = _as_bool(ne.pop(ck)) if ck else None
            for k in _CONSTRUCTION_ALIASES:
                ne.pop(k, None)
            ne["construction"] = bool(flag) if flag is not None else bool(
                ne.get("construction", False))
            if ck and ck != "construction":
                used_shorthand.add("construction_alias")
            elif ck:
                used_shorthand.add("construction_word")
        if _slug(ne.get("type")) in _ARC3_TYPES:
            # The engine has one "arc" type; the three-point form is a spelling of it.
            ne["type"] = "arc"
            used_shorthand.add("arc_three_point_type")
        etype = ne.get("type")
        if etype == "line":
            # Endpoint aliases models write: p1/p2 canonical; start/end, from/to, and
            # a/b all seen in live rejected batches (a/b from a 2026-07-27 copilot run);
            # x1/y1/x2/y2 is the flat-coordinate dialect (the same shape a model reaches
            # for on circle/arc, one slot over).
            p1 = ne.get("p1", ne.get("start", ne.get("from", ne.get("a"))))
            p2 = ne.get("p2", ne.get("end", ne.get("to", ne.get("b"))))
            if p1 is None:
                p1 = _flat_point(ne, "x1", "y1")
                if p1 is not None:
                    used_shorthand.add("line_xy")
            if p2 is None:
                p2 = _flat_point(ne, "x2", "y2")
                if p2 is not None:
                    used_shorthand.add("line_xy")
            if p1 is not None:
                ne["p1"] = _xy(p1)
            if p2 is not None:
                ne["p2"] = _xy(p2)
            for k in ("start", "end", "from", "to", "a", "b", "x1", "y1", "x2", "y2"):
                ne.pop(k, None)
        elif etype == "point":
            if isinstance(ne.get("p"), list):
                ne["p"] = _xy(ne["p"])
            elif "p" not in ne:
                flat_p = _flat_point(ne, "x", "y")
                if flat_p is not None:
                    ne["p"] = flat_p
                    ne.pop("x", None)
                    ne.pop("y", None)
                    used_shorthand.add("point_xy")
        elif etype in ("circle", "arc", "ellipse", "ellipse_arc"):
            # cx/cy for the center — the live 2026-07-28 SIGSEGV payload
            # ({"type":"circle","cx":-23,"cy":0,"r":2.5}, a 29-circle keychain-hole
            # lattice) reached allocate_entity with no "center"/"radius" at all; the
            # crash is fixed, but the shape still needs normalizing or it just becomes
            # a clean rejection ("center: required for circle") instead of a build.
            if "center" in ne:
                ne["center"] = _xy(ne["center"])
            else:
                flat_c = _flat_point(ne, "cx", "cy")
                if flat_c is not None:
                    ne["center"] = flat_c
                    ne.pop("cx", None)
                    ne.pop("cy", None)
                    used_shorthand.add("center")
            for k in ("start", "end"):
                if isinstance(ne.get(k), list):
                    ne[k] = _xy(ne[k])
            if etype == "arc":
                _normalize_arc_entity(ne, _feat_label(feat, "sketch"), used_shorthand)
                if "ccw" not in ne:
                    raise ValueError(
                        f"{_feat_label(feat, 'sketch')}: arc {ne.get('id', '')} needs "
                        f"ccw:true (counter-clockwise from start to end) or ccw:false "
                        f"(clockwise) — the engine has no default direction, and start/end "
                        f"alone describe the arc and its complement.")
            if etype in ("circle", "arc") and "radius" not in ne:
                flat_r, was_diam = _flat_radius(ne)
                if flat_r is not None:
                    ne["radius"] = flat_r
                    for k in ("r",) + _DIAMETER_KEYS:
                        ne.pop(k, None)
                    used_shorthand.add("diameter" if was_diam else "radius")
        else:
            # Shape-primitive entities the ENGINE expands (polygon/ngon/hexagon/…,
            # rectangle/rect, slot): it reads their center and corners ONLY as arrays, so
            # an object point silently degrades to the origin instead of erroring. Coerce
            # every point-shaped slot here; the size keys stay for the engine to read.
            for k in ("center", "corner1", "corner2", "p1", "p2", "start", "end"):
                if k in ne:
                    coerced = _xy(ne[k])
                    # By VALUE: _xy hands back a fresh list even for an already-canonical
                    # [x,y], and an identity test made every polygon claim a rewrite that
                    # never happened — a note that teaches the model a lie.
                    if coerced != ne[k]:
                        ne[k] = coerced
                        used_shorthand.add("point_obj")
            if _slug(etype) in _TWO_CORNER_TYPES:
                corners = _flat_corners(ne)
                if corners is not None:
                    ne["corner1"], ne["corner2"] = corners
                    for k in ("x1", "y1", "x2", "y2"):
                        ne.pop(k, None)
                    used_shorthand.add("corner_xy")
            if "center" not in ne:
                flat_c = _flat_point(ne, "cx", "cy")
                if flat_c is not None:
                    ne["center"] = flat_c
                    ne.pop("cx", None)
                    ne.pop("cy", None)
                    used_shorthand.add("center")
        norm_ents.append(ne)

    if used_alias_keys:
        sink.append(
            f'{_feat_label(feat, "sketch")}: read the entity shape word from '
            f'{"/".join(sorted(used_alias_keys))} as `type` — a sketch entity names its '
            f'shape in "type" ({{"type":"line","p1":[x,y],"p2":[x,y]}})')
    if used_shorthand:
        rewrites = []
        if "center" in used_shorthand:
            rewrites.append('cx/cy -> center:[x,y]')
        if "radius" in used_shorthand:
            rewrites.append('r -> radius')
        if "diameter" in used_shorthand:
            rewrites.append('d/dia/diameter -> radius (halved)')
        if "line_xy" in used_shorthand:
            rewrites.append('x1/y1/x2/y2 -> p1/p2')
        if "corner_xy" in used_shorthand:
            rewrites.append('x1/y1/x2/y2 -> corner1/corner2')
        if "point_xy" in used_shorthand:
            rewrites.append('x/y -> p')
        if "point_obj" in used_shorthand:
            rewrites.append('{"x":…,"y":…} -> [x,y]')
        if "centerline" in used_shorthand:
            rewrites.append('type:"centerline" -> line + construction:true')
        if "construction_alias" in used_shorthand:
            rewrites.append('is_construction/for_construction/reference -> construction')
        if "construction_word" in used_shorthand:
            rewrites.append('construction:"true"/"false" -> a real boolean')
        if "arc_bulge" in used_shorthand:
            rewrites.append("from/to + bulge -> arc center/radius/start/end/ccw")
        elif "arc_endpoints" in used_shorthand:
            rewrites.append("arc point endpoints -> start/end angles")
        if "arc_three_point" in used_shorthand:
            rewrites.append("start/mid/end -> arc center/radius/start/end/ccw")
        if "arc_angle_key" in used_shorthand:
            rewrites.append("start_angle/end_angle -> start/end")
        if "arc_sweep_word" in used_shorthand:
            rewrites.append("arc sweep word -> ccw")
        sink.append(
            f'{_feat_label(feat, "sketch")}: expanded flat entity shorthand '
            f'({"; ".join(rewrites)}) into the engine\'s canonical entity fields '
            f"— one note for the whole sketch, not per entity")

    def _remap(h: Any) -> Any:
        if not isinstance(h, str) or h in ("origin", "origin.p"):
            return h
        base, _, sub = h.partition(".")
        base = id_map.get(base, base)
        return base + ("." + sub if sub else "")

    etypes = {e["id"]: e.get("type") for e in norm_ents
              if isinstance(e, dict) and isinstance(e.get("id"), str)}
    norm_cons = []
    all_cons = list(cons_in) + list(dims_in)
    reserved_cids = {c["id"] for c in all_cons if isinstance(c, dict)
                     and isinstance(c.get("id"), str) and _CID_RE.fullmatch(c["id"])}
    cn = 0
    con_rewrites: set = set()
    for c in all_cons:
        if not isinstance(c, dict):
            norm_cons.append(c)
            continue
        nc = _normalize_one_constraint(c, _remap, etypes,
                                       f'sketch "{_feat_label(feat, "sketch")}"',
                                       con_rewrites, expanded_ids, id_map)
        copies = [nc]
        for ref in nc.get("refs", []):
            pid = ref.partition(".")[0] if isinstance(ref, str) else None
            if pid not in expanded_ids:
                continue
            ctype = nc.get("type")
            if ctype != "fix" or "." in ref or len(nc["refs"]) != 1:
                which = ", ".join(f'{s["id"]} {s["p1"]}->{s["p2"]}'
                                  for s in expanded_segs[pid])
                raise ValueError(
                    f'sketch "{_feat_label(feat, "sketch")}": constraint "{ctype}" '
                    f'references {ref!r}, but polyline "{pid}" was expanded into '
                    f"{len(expanded_ids[pid])} line entities, segment by segment in point "
                    f"order: {which}. A \"fix\" whose only ref is the whole polyline pins "
                    f"every segment; any other relation must name the segment (or its "
                    f'endpoint, e.g. "{expanded_ids[pid][0]}.p1") it means.')
            copies = [{**nc, "refs": [sid]} for sid in expanded_ids[pid]]
            ids = expanded_ids[pid]
            sink.append(
                f'{_feat_label(feat, "sketch")}: "fix" on polyline "{pid}" -> one "fix" '
                f"per expanded segment ({ids[0]}..{ids[-1]}), which pins the whole "
                f"polyline")
            break
        for index, nc in enumerate(copies):
            cid = nc.get("id")
            if index or not (isinstance(cid, str) and _CID_RE.fullmatch(cid)):
                cn += 1
                while f"c{cn}" in reserved_cids:
                    cn += 1
                nc["id"] = f"c{cn}"
                reserved_cids.add(nc["id"])
            norm_cons.append(_norm_dim_value(nc))
    if con_rewrites:
        sink.append(
            f'{_feat_label(feat, "sketch")}: rewrote relations/dimensions onto the engine\'s '
            f"closed vocabulary ({'; '.join(sorted(con_rewrites))}) — one note for the whole "
            f'sketch. Canonical: {{"id":"c1","type":"<relation>","refs":["e1","e2.p1"]}}, and '
            f'a dimension adds {{"value":{{"value":N,"expr":null}},"driven":false}} '
            f"(driven:true MEASURES the geometry instead of forcing it)")

    refs_out = dict(feat.get("refs") or {})
    plane = None
    for src in (refs_out.get("plane"), params.get("plane"), feat.get("plane")):
        if src is None:
            continue
        # An already-resolved selector ({"of":"face","side":"top"}, a sid selector, …).
        # _norm_datum only speaks strings, so this used to fall through the whole loop and
        # land on the "plane.top" default — a SILENT swap of the real top face for the
        # origin datum, which is different geometry, not a near miss.
        if isinstance(src, dict):
            plane = src
            break
        query = _face_phrase_query(src)
        if query is not None:
            plane = query
            if notes is not None:
                notes.append(
                    f'{_feat_label(feat, "sketch")}: read plane="{src}" as '
                    f'{{"of":"face","side":"{query["side"]}"}} — a prose FACE reference '
                    f"resolves the real face of the body; the like-named origin datum "
                    f'("plane.{query["side"]}") is a different plane entirely')
            break
        p = _norm_datum(src)
        if p:
            plane = p
            break
    refs_out["plane"] = plane or "plane.top"

    new_feat = dict(feat)
    for k in ("entities", "constraints", "dimensions", "plane"):
        new_feat.pop(k, None)
    new_feat.pop(ents_key, None)
    # Models label a sketch with "id":"profile" intending to reference it later as the
    # extrude/revolve profile — but refs resolve by feature NAME (or "$N"/f-id), so the
    # label was dead weight and the batch died on "profile 'profile' not found" (live
    # copilot run, 2026-07-27). Promote it to the display name when none was given.
    if (not isinstance(new_feat.get("name"), str) or not new_feat["name"].strip()):
        sid = new_feat.get("id")
        if isinstance(sid, str) and sid.strip():
            new_feat["name"] = sid.strip()
    new_params = dict(params)
    new_params.pop("plane", None)
    new_params.pop("dimensions", None)
    new_params.pop(ents_key, None)   # consumed into `entities` above
    new_params["entities"] = norm_ents
    new_params["constraints"] = norm_cons
    new_feat["params"] = new_params
    new_feat["refs"] = refs_out
    return new_feat


def _normalize_sketch_ops(ops: Any, notes: Optional[list] = None,
                          doc_id: Optional[str] = None) -> Any:
    """Normalize creation and replacement geometry with one sketch convention.

    An edit is a patch, not a new sketch: merge the current feature first so omitted
    entities, constraints, plane and offset cannot be reset by creation defaults.
    """
    if not isinstance(ops, list):
        return ops
    edits_geometry = any(isinstance(op, dict) and op.get("op") == "edit_feature"
                         and isinstance(op.get("params"), dict)
                         and any(k in op["params"] for k in ("entities", "constraints", "dimensions"))
                         for op in ops)
    features = {}
    if edits_geometry and doc_id:
        tree = cb.call("doc_tree", {"doc_id": doc_id}).get("tree") or {}
        features = {f["id"]: f for f in tree.get("features", []) if isinstance(f, dict)}
    out = []
    for index, op in enumerate(ops):
        if not isinstance(op, dict):
            out.append(op)
            continue
        feat = op.get("feature")
        if op.get("op") == "add_feature" and isinstance(feat, dict):
            if feat.get("type") == "sketch":
                feat = _normalize_sketch_feature(feat, notes)
                op = {**op, "feature": feat}
            features[f"${index}"] = feat
        elif op.get("op") == "edit_feature":
            current = features.get(op.get("id"))
            params = op.get("params")
            if (isinstance(current, dict) and current.get("type") == "sketch"
                    and isinstance(params, dict)
                    and any(k in params for k in ("entities", "constraints", "dimensions"))):
                for key in ("entities", "constraints", "dimensions"):
                    if key in params and not isinstance(params[key], list):
                        raise ValueError(
                            f"edit_feature {op.get('id')}: params.{key} must be a JSON "
                            "array; omit the field to keep its current value")
                merged = {**current,
                          "params": {**current.get("params", {}), **params},
                          "refs": {**current.get("refs", {}), **op.get("refs", {})}}
                normalized = _normalize_sketch_feature(merged, notes)
                normalized_params = normalized["params"]
                # Read the current sketch for context, but send only the caller's patch
                # and handles the normalizer actually rewrote. Unrelated live parameters
                # must not be copied back from this earlier readback.
                patch = {key: normalized_params[key] for key in params
                         if key in normalized_params}
                for key in ("entities", "constraints"):
                    if normalized_params[key] != merged["params"].get(key):
                        patch[key] = normalized_params[key]
                op = {**op, "params": patch}
                if "plane" in params or "plane" in op.get("refs", {}):
                    op["refs"] = {**op.get("refs", {}), "plane": normalized["refs"]["plane"]}
                features[op["id"]] = normalized
            elif isinstance(current, dict):
                features[op["id"]] = {**current,
                    "params": {**current.get("params", {}), **(params or {})}}
        out.append(op)
    return out


# ---------------------------------------------------------------------------
# 2D EDITING-OP dialect (trim / extend / offset / fillet / chamfer / mirror /
# pattern / move / rotate / toggle-construction / set-dim).
#
# These ops are the advanced half of the sketcher and, unlike the sketch FEATURE, they had
# no Python normalizer at all — every payload went straight to session.cpp, whose key names
# are not even consistent with each other (trim/extend read `entity`, offset/mirror/pattern
# read `entities`, fillet/chamfer read `e1`/`e2`). Measured on the live engine 2026-07-30
# over 33 realistic payloads: 19 were rejected on a key name alone, and five FLAGS were
# accepted and then silently ignored, which is worse:
#   * sketch_move/sketch_rotate {"duplicate":true} DESTROYED the original instead of
#     copying it — the op reported ok and the source geometry was gone.
#   * a circular sketch_pattern_entities with angle:360 and no `equal_spacing` stacked all
#     four copies on top of the original (angle is PER STEP, so 360/720/1080° are each the
#     identity rotation) — the same "seven hexagons at the origin" failure the 2026-07-28
#     keychain run hit one layer up.
#   * {"keep_as_construction":true} on a trim deleted the span it was asked to keep.
#   * {"both_sides":true} on an offset produced one side.
_SKETCH_EDIT_KEY_ALIASES: dict[str, dict[str, str]] = {
    "sketch_trim": {"id": "entity", "target": "entity", "entity_id": "entity",
                    "curve": "entity", "at": "point", "pick": "point",
                    "pick_point": "point", "position": "point", "location": "point",
                    "uv": "point", "keep_as_construction": "keep_construction",
                    "as_construction": "keep_construction"},
    "sketch_extend": {"id": "entity", "target": "entity", "entity_id": "entity",
                      "curve": "entity", "which": "end", "which_end": "end", "side": "end"},
    "sketch_offset": {"offset": "distance", "dist": "distance", "amount": "distance",
                      "d": "distance", "direction": "side", "toward": "side",
                      "side_point": "side", "through": "side"},
    "sketch_fillet": {"r": "radius", "fillet_radius": "radius", "rad": "radius"},
    "sketch_chamfer": {"d": "distance", "size": "distance", "dist": "distance",
                       "length": "distance", "d2": "distance2", "distance_2": "distance2"},
    "sketch_mirror_entities": {"axis": "line", "mirror_line": "line", "about": "line",
                               "line_id": "line", "mirror_about": "line",
                               "centerline": "line"},
    "sketch_pattern_entities": {"type": "mode", "pattern_type": "mode", "kind": "mode",
                                "direction": "dir", "vector": "dir", "dir_vec": "dir",
                                "step": "spacing", "pitch": "spacing",
                                "distance": "spacing", "instances": "count",
                                "copies": "count", "num": "count", "total_angle": "angle",
                                "angle_deg": "angle", "equal": "equal_spacing",
                                "even_spacing": "equal_spacing",
                                "equally_spaced": "equal_spacing"},
    "sketch_move": {"duplicate": "copy", "keep_original": "copy", "as_copy": "copy"},
    "sketch_rotate": {"duplicate": "copy", "keep_original": "copy", "as_copy": "copy",
                      "angle_deg": "angle", "degrees": "angle", "rotation": "angle"},
    "sketch_toggle_construction": {"entity": "id", "entity_id": "id", "target": "id"},
    "sketch_set_dim": {"constraint": "id", "cid": "id", "dim": "id",
                       "constraint_id": "id", "dimension": "id", "dim_id": "id",
                       "dimension_id": "id", "reference": "driven",
                       "is_reference": "driven"},
}
#: Ops the engine reads as a LIST of entity ids, and the spellings a model puts them under.
_EDIT_ENTITY_LIST_OPS = frozenset({
    "sketch_offset", "sketch_mirror_entities", "sketch_pattern_entities", "sketch_move",
    "sketch_rotate", "sketch_delete_entity"})
_EDIT_ENTITY_LIST_ALIASES = ("entity", "ids", "entity_ids", "elements", "items",
                             "targets", "selection")
#: …and the two that read a SINGLE id, where a one-element list is the same intent.
_EDIT_ENTITY_SINGLE_OPS = frozenset({"sketch_trim", "sketch_extend"})
#: Ops whose value keys are coordinates the engine reads only as [x, y] arrays.
_EDIT_POINT_KEYS = ("point", "side", "dir", "center")
#: Pattern mode words -> the engine's closed pair.
_PATTERN_MODE_WORDS = {
    "linear": "linear", "line": "linear", "rectangular": "linear", "rect": "linear",
    "grid": "linear", "translate": "linear", "linear_pattern": "linear",
    "circular": "circular", "polar": "circular", "radial": "circular",
    "circle": "circular", "round": "circular", "rotational": "circular",
    "circular_pattern": "circular",
}
#: Which end of a curve `sketch_extend` grows.
_EXTEND_END_WORDS = {
    "start": "start", "p1": "start", "begin": "start", "beginning": "start",
    "first": "start", "head": "start",
    "end": "end", "p2": "end", "last": "end", "finish": "end", "tail": "end",
}


def _edit_op_label(op: dict) -> str:
    sk = op.get("sketch")
    return f'{op.get("op")} on sketch "{sk}"' if isinstance(sk, str) else str(op.get("op"))


#: Op-name spellings session.cpp does not have. The engine's own "closest:" hint already
#: names the right one, but a rejected batch costs a whole round trip for a synonym.
_SKETCH_OP_NAME_ALIASES = {
    "sketch_remove_constraint": "sketch_delete_constraint",
    "sketch_remove_entity": "sketch_delete_entity",
    "sketch_add_relation": "sketch_add_constraint",
    "sketch_add_dimension": "sketch_add_constraint",
    "sketch_set_dimension": "sketch_set_dim",
}
#: Op-level spellings of the refs a standalone constraint op needs INSIDE its constraint.
_CONSTRAINT_OP_REF_KEYS = ("refs", "entities", "handles", "elements", "targets")


def _normalize_constraint_op(op: dict, notes: list) -> dict:
    """`sketch_add_constraint` -> the canonical constraint object.

    The INLINE sketch path has run every relation through `_normalize_one_constraint`
    for a long time; this standalone op never did, so the same payload that builds
    inline was rejected by document validation once the sketch already existed
    (live probe-holster-5: `type:"dimension"` + `kind:"length"`, and refs written at
    op level where the engine does not read them). The entity roster is not in hand
    here — the sketch is already in the document — so membership stays the engine's
    call and only the roster-independent normalization runs.
    """
    con = op.get("constraint")
    if not isinstance(con, dict):
        return op
    nc = dict(op)
    con = dict(con)
    rewrites: set = set()
    # Refs written beside the constraint rather than inside it.
    if not any(k in con for k in _CONSTRAINT_OP_REF_KEYS):
        for key in _CONSTRAINT_OP_REF_KEYS:
            v = nc.get(key)
            if isinstance(v, list) and v:
                con["refs"] = list(v)
                nc.pop(key, None)
                rewrites.add(f"op-level {key}[] -> constraint.refs[]")
                break
            if isinstance(v, str) and v.strip():
                con["refs"] = [v]
                nc.pop(key, None)
                rewrites.add(f'op-level {key}:"…" -> constraint.refs[…]')
                break
    nc["constraint"] = _normalize_one_constraint(
        con, lambda h: h, None, _edit_op_label(op), rewrites)
    if rewrites:
        notes.append(f"{_edit_op_label(op)}: " + "; ".join(sorted(rewrites)))
    return nc


def _normalize_sketch_edit_op(op: dict, notes: list) -> dict:
    """One 2D editing op -> the exact key names session.cpp reads.

    Raises ValueError for a payload whose INTENT cannot be expressed in one op — those
    would otherwise apply a different edit and report success.
    """
    raw_name = op.get("op")
    name = _SKETCH_OP_NAME_ALIASES.get(raw_name, raw_name)
    if name != raw_name:
        op = {**op, "op": name}
        notes.append(f'op "{raw_name}" -> "{name}" (the engine\'s own spelling)')
    if name == "sketch_add_constraint":
        return _normalize_constraint_op(op, notes)
    aliases = _SKETCH_EDIT_KEY_ALIASES.get(name)
    if aliases is None:
        return op
    nc = dict(op)
    label = _edit_op_label(op)
    moved: list[str] = []
    for alias, canon in aliases.items():
        if alias in nc and canon not in nc:
            nc[canon] = nc.pop(alias)
            moved.append(f"{alias} -> {canon}")
        elif alias in nc:
            nc.pop(alias)

    # An OBJECT where the engine reads a constraint id reached nlohmann as
    # `type must be string, but is object` — a kernel exception, not a teaching
    # rejection (live probe-holster-5). Say what the slot takes instead.
    if name == "sketch_set_dim" and "id" in nc and not isinstance(nc["id"], str):
        raise ValueError(
            f"{label}: sketch_set_dim RETUNES an existing dimension, so `id` is that "
            f'dimension\'s constraint id ("c3") — got {nc["id"]!r}. To CREATE a '
            f"dimension use sketch_add_constraint with the concrete type "
            f'(length/radius/diameter/distance/angle) and its `value`.')

    # ---- entity selection ---------------------------------------------------
    if name in _EDIT_ENTITY_LIST_OPS and not isinstance(nc.get("entities"), list):
        for alias in _EDIT_ENTITY_LIST_ALIASES:
            v = nc.get(alias)
            if isinstance(v, str) and v.strip():
                nc["entities"] = [v]
                nc.pop(alias, None)
                moved.append(f'{alias}:"…" -> entities:["…"]')
                break
            if isinstance(v, list) and v:
                nc["entities"] = list(v)
                nc.pop(alias, None)
                moved.append(f"{alias}[] -> entities[]")
                break
    if name in _EDIT_ENTITY_SINGLE_OPS and not isinstance(nc.get("entity"), str):
        v = nc.get("entities")
        if isinstance(v, list) and len(v) == 1 and isinstance(v[0], str):
            nc["entity"] = v[0]
            nc.pop("entities", None)
            moved.append("entities:[id] -> entity:id")
        elif isinstance(v, list) and len(v) > 1:
            raise ValueError(
                f"{label}: {name} edits ONE entity per op (it takes `entity`, not a list) — "
                f"emit one {name} op per entity.")
    if name in ("sketch_fillet", "sketch_chamfer"):
        v = nc.get("entities")
        if isinstance(v, list) and len(v) == 2 and all(isinstance(x, str) for x in v) \
                and not (isinstance(nc.get("e1"), str) and isinstance(nc.get("e2"), str)):
            nc["e1"], nc["e2"] = v
            nc.pop("entities", None)
            moved.append("entities:[a,b] -> e1/e2")

    # ---- coordinates --------------------------------------------------------
    for key in _EDIT_POINT_KEYS:
        if key in nc:
            coerced = _xy(nc[key])
            if coerced != nc[key]:
                nc[key] = coerced
                moved.append(f'{key}:{{"x":…,"y":…}} -> [x, y]')
    for key, (kx, ky) in (("delta", ("dx", "dy")), ("translation", ("dx", "dy")),
                          ("center", ("cx", "cy")), ("pivot", ("cx", "cy")),
                          ("about", ("cx", "cy"))):
        if name not in ("sketch_move", "sketch_rotate"):
            break
        if name == "sketch_move" and key not in ("delta", "translation"):
            continue
        if name == "sketch_rotate" and key in ("delta", "translation"):
            continue
        v = _xy(nc.get(key))
        if isinstance(v, list) and len(v) == 2 and all(_is_num(x) for x in v) \
                and kx not in nc and ky not in nc:
            nc[kx], nc[ky] = v
            nc.pop(key, None)
            moved.append(f"{key}:[a, b] -> {kx}/{ky}")

    # ---- enums and flags ----------------------------------------------------
    if name == "sketch_extend" and isinstance(nc.get("end"), str):
        e = _EXTEND_END_WORDS.get(nc["end"].strip().lower())
        if e and e != nc["end"]:
            moved.append(f'end:"{nc["end"]}" -> "{e}"')
            nc["end"] = e
    if name == "sketch_pattern_entities" and isinstance(nc.get("mode"), str):
        m = _PATTERN_MODE_WORDS.get(_slug(nc["mode"]))
        if m and m != nc["mode"]:
            moved.append(f'mode:"{nc["mode"]}" -> "{m}"')
            nc["mode"] = m
    for key in ("copy", "keep_construction", "equal_spacing", "construction", "fix",
                "driven"):
        if key in nc and not isinstance(nc[key], bool):
            b = _as_bool(nc[key])
            if b is not None:
                moved.append(f"{key}:{nc[key]!r} -> {str(b).lower()}")
                nc[key] = b

    # ---- semantics the engine cannot express in one op ----------------------
    if name == "sketch_offset":
        if _as_bool(nc.pop("both_sides", None)):
            raise ValueError(
                f"{label}: sketch_offset offsets ONE side per op — `side`:[u, v] is a point "
                f"on the side you want. For a two-sided offset emit two ops with opposite "
                f'`side` points (e.g. [0, 1] and [0, -1]).')
        if "side" not in nc:
            raise ValueError(
                f"{label}: sketch_offset needs `side`:[u, v] — a sketch-plane point on the "
                f"side the copy goes, which is what picks between the two offsets of a "
                f"curve. `distance` is the gap; `side` is the direction.")
    if name == "sketch_pattern_entities" and nc.get("mode") == "circular" \
            and not nc.get("equal_spacing"):
        ang = nc.get("angle")
        if _is_num(ang) and abs(ang) >= 360.0 - 1e-9:
            # `angle` is the PER-STEP rotation, so a 360° step is the identity and every
            # copy lands exactly on the source. That is never what "arrange N of these
            # around a full circle" means, and it fails silently — the op reports ok and
            # produces N invisible duplicates stacked on the original.
            nc["equal_spacing"] = True
            moved.append(f'angle:{ang} read as the TOTAL sweep -> equal_spacing:true '
                         f"(angle is the PER-STEP rotation; a 360° step is the identity, "
                         f"so every copy would land on the original)")

    if moved:
        notes.append(f"{label}: {'; '.join(moved)} — the 2D editing ops name their "
                     f"arguments exactly: trim/extend take `entity`+`point`/`end`, "
                     f"offset/mirror/pattern/move/rotate take `entities`:[…], and "
                     f"fillet/chamfer take `e1`/`e2`")
    return nc


def _normalize_sketch_edit_ops(ops: Any, notes: Optional[list] = None) -> Any:
    """Normalize the 2D editing ops in a batch; return a new list."""
    if not isinstance(ops, list):
        return ops
    sink = notes if isinstance(notes, list) else []
    out = []
    for op in ops:
        try:
            if isinstance(op, dict) and op.get("op") in _SKETCH_EDIT_KEY_ALIASES:
                op = _normalize_sketch_edit_op(op, sink)
        except ValueError:
            raise   # a teachable rejection — see _normalize_sketch_ops
        except Exception as exc:  # noqa: BLE001 — a bug here must not break a valid call
            sink.append(_normalization_failed_note(op, exc))
        out.append(op)
    return out


# ---------------------------------------------------------------------------
# Primitive placement/orientation dialect normalizer (model-robustness).
#
# The canonical primitive add_feature carries placement + orientation as plain
# feature-level keys: at / at_offset / axis / centered / mode / merge. Frontier
# models instead reach for the shape they know from other CAD APIs — a nested
# `placement:{origin:[…],direction:[…]}` plus `boolean:"union"` — and those keys
# used to be DROPPED WHOLE: a spout meant to sit at x=200 pointing along +X was
# built centred on the origin pointing up, buried in the body, and surfaced only
# as the opaque "cylinder boss added no material". The engine now hard-errors on
# any unrecognised feature key, so the dialect is rewritten into the canonical
# keys HERE, before the call — and every dialect key this understands must be
# FULLY CONSUMED (popped, never left beside the rewritten form), because a
# leftover key is now a rejected batch. Conservative: primitives only; canonical ops
# pass through untouched, including native solid mode words.
_PRIMITIVE_TYPES = frozenset({"box", "cylinder", "sphere", "cone", "torus"})
#: Aliases for the canonical placement point `at`. `center`/`centre` are listed
#: separately because they are the ONE spelling whose meaning depends on `centered`:
#: a primitive is built centred on the origin and `at` moves its CENTRE
#: (core/doc/document.cpp:3049-3058), so `center` IS `at` — but only while `centered`
#: is true. With `centered:false` the same `at` names the BASE, so the two together are
#: a genuine contradiction and get taught, never guessed (see below).
#: Live 2026-07-28: a stepped shaft sent two coaxial cylinders as center:[0,0,0] then
#: center:[0,0,60]; `center` was not an alias, so the engine ignored it, built BOTH on
#: the origin, and reported only "cylinder boss added no material (it is buried inside
#: the existing solid)" — a placement word dropped on the floor, read back as a
#: modelling mistake.
_CENTER_AT_ALIASES = ("center", "centre")
_AT_ALIASES = ("position", "location", "origin") + _CENTER_AT_ALIASES
_AXIS_ALIASES = ("direction", "dir", "normal", "orientation")
_BOOLEAN_ALIASES = ("boolean", "operation")
# The same intent written as a FLAG rather than a value: {"subtract": true}. Live
# 2026-07-30 (run-13566637896867, sports_bike): the model asked for wheel pockets
# with {"type":"cylinder",…,"subtract":true} and the engine FUSED them instead —
# the key was consumed by nothing, so it never became mode:"cut". It then reported
# "cylinder boss added no material … this primitive lies entirely inside it",
# which is true of the boss it was silently turned into and says nothing about the
# cut that was asked for. Wrong geometry with a confident error is the worst
# outcome this normalizer can produce, so the flag spellings are honoured here.
# "merge" and "add" are NOT flags: `merge` is already the canonical new-body key
# and a bare `add` is too weak to override an explicit mode.
_BOOLEAN_FLAG_MODES = {
    "subtract": "cut", "cut": "cut", "difference": "cut", "remove": "cut",
    "union": "boss", "fuse": "boss", "boss": "boss",
}
_FLAG_WORDS = {"true": True, "yes": True, "1": True,
               "false": False, "no": False, "0": False}
_PLACEMENT_AT_KEYS = ("at", "origin", "position", "location", "point")
_PLACEMENT_AXIS_KEYS = ("axis", "direction", "normal", "dir")
_PRIM_DIALECT_KEYS = frozenset(
    ("placement",) + _AT_ALIASES + _AXIS_ALIASES + _BOOLEAN_ALIASES
    + tuple(_BOOLEAN_FLAG_MODES))
_AXIS_WORDS = frozenset({"x", "+x", "-x", "y", "+y", "-y", "z", "+z", "-z"})
_BOOLEAN_MODES = {
    "union": "boss", "add": "boss", "join": "boss", "fuse": "boss",
    "merge": "boss", "weld": "boss", "boss": "boss",
    "cut": "cut", "subtract": "cut", "difference": "cut", "remove": "cut",
}
_BOOLEAN_NEW_BODY = frozenset({"new", "none", "new_body", "newbody"})
_BOOLEAN_INTERSECT = frozenset({"intersect", "intersection"})
_BOOLEAN_VALUES = ('union|add|join|fuse|merge|weld -> mode:"boss"; '
                   'cut|subtract|difference|remove -> mode:"cut"; '
                   'new|none|new_body -> merge:false (a separate body)')
_NATIVE_SOLID_MODES = frozenset({"new", "add", "boss", "cut"})
_MISSING = object()


def _norm_axis_value(v: Any) -> Any:
    """Canonicalize an axis word ("+X " -> "+x"); a [x,y,z] vector passes through."""
    if isinstance(v, str):
        s = v.strip().lower()
        if s in _AXIS_WORDS:
            return s
    return v

def _norm_primitive_mode(v: Any) -> Any:
    """Use the known boolean words in a primitive mode without changing native modes."""
    if not isinstance(v, str):
        return v
    word = v.strip().lower()
    if word in _NATIVE_SOLID_MODES:
        return word
    if word in _BOOLEAN_NEW_BODY:
        return "new"
    return _BOOLEAN_MODES.get(word, v)


def _primitive_needs_norm(feat: dict, params: dict) -> bool:
    """True when a primitive carries a dialect key, mode alias, or un-canonical axis."""
    for k in _PRIM_DIALECT_KEYS:
        if k in feat or k in params:
            return True
    for src in (feat.get("axis"), params.get("axis")):
        if isinstance(src, str) and src.strip().lower() != src:
            return True
    # The engine hoists feature-level options only if params lacks that key.
    mode = params.get("mode", feat.get("mode", _MISSING))
    if _norm_primitive_mode(mode) != mode:
        return True
    return False


def _normalize_primitive_feature(feat: dict, notes: Optional[list] = None) -> dict:
    """Rewrite a dialect primitive add_feature into the canonical placement shape.

    placement/position/direction/boolean -> at / axis / mode / merge. A known
    mode synonym is mapped to the native mode, without changing merge. Pure:
    the caller's feature (and its params) are never mutated. When a dialect key
    and its canonical target disagree the canonical key wins.
    """
    out = dict(feat)
    params = feat.get("params")
    new_params = dict(params) if isinstance(params, dict) else {}

    def peek(key: str) -> Any:
        # `params` is merged into the feature by the engine, so either level counts.
        if key in out:
            return out[key]
        return new_params.get(key, _MISSING)

    def consume(key: str) -> Any:
        v = peek(key)
        out.pop(key, None)
        new_params.pop(key, None)
        return v

    # A mode word should describe the mode itself, not set merge:false: merge:true
    # cannot override mode:"new", whereas merge:false overrides any valid mode.
    # Only normalize the effective entry (params wins over the feature level).
    holder = new_params if "mode" in new_params else out
    mode = holder.get("mode", _MISSING)
    canonical_mode = _norm_primitive_mode(mode)
    if canonical_mode != mode:
        holder["mode"] = canonical_mode
        if notes is not None:
            key = "params.mode" if holder is new_params else "mode"
            notes.append(f'{_feat_label(feat, str(feat.get("type") or ""))}: '
                         f'read {key}={mode!r} as mode={canonical_mode!r}')

    at_val: Any = _MISSING
    axis_val: Any = _MISSING

    # placement:{origin|position|location|point:[x,y,z], direction|axis|normal|dir:…}
    # A non-dict `placement` is NOT consumed — we don't understand it, so let the
    # engine's unknown-key error name it rather than dropping the model's intent.
    place = peek("placement")
    if isinstance(place, dict):
        consume("placement")
        for k in _PLACEMENT_AT_KEYS:
            if place.get(k) is not None:
                at_val = place[k]
                break
        for k in _PLACEMENT_AXIS_KEYS:
            if place.get(k) is not None:
                axis_val = place[k]
                break

    at_from: Optional[str] = None
    for k in _AT_ALIASES:
        v = consume(k)
        if at_val is _MISSING and v is not _MISSING and v is not None:
            at_val = v
            at_from = k
    # `center` means the CENTRE, and `at` only means the centre while `centered` is true —
    # so center + centered:false says two contradictory things about the same point. The
    # engine would happily build the base at that point, which is silently NOT what was
    # asked for; the whole reason `center` is honoured at all is that dropping a placement
    # word is worse than rejecting it, and quietly relocating one is worse still.
    if at_from in _CENTER_AT_ALIASES and peek("centered") is False:
        raise ValueError(
            f"add_feature {feat.get('type')}: '{at_from}':{at_val!r} together with "
            f"'centered':false is contradictory — a primitive is built centred and "
            f"'at' moves its CENTRE, but with 'centered':false 'at' names the BASE "
            f"instead. Pick one: 'at':{at_val!r} (that point is the centre), or "
            f"'at':[…],'centered':false (that point is the base/corner).")
    for k in _AXIS_ALIASES:
        v = consume(k)
        if axis_val is _MISSING and v is not _MISSING and v is not None:
            axis_val = v

    if at_val is not _MISSING and peek("at") is _MISSING:
        out["at"] = at_val
    if axis_val is not _MISSING and peek("axis") is _MISSING:
        out["axis"] = axis_val

    # boolean|operation -> mode / merge. An unusable value is an ERROR, not a drop:
    # the model named an operation it believes in, and "intersect" in particular has
    # no primitive mode at all (it would silently fuse instead of intersecting).
    for k in _BOOLEAN_ALIASES:
        v = consume(k)
        if v is _MISSING or v is None:
            continue
        word = str(v).strip().lower()
        if word in _BOOLEAN_INTERSECT:
            raise ValueError(
                f"add_feature {feat.get('type')}: '{k}':'{v}' is not supported — the "
                f"engine has no intersect mode for primitives. Supported: "
                f"{_BOOLEAN_VALUES}")
        if word in _BOOLEAN_MODES:
            if peek("mode") is _MISSING:
                out["mode"] = _BOOLEAN_MODES[word]
        elif word in _BOOLEAN_NEW_BODY:
            if peek("merge") is _MISSING:
                out["merge"] = False
        else:
            raise ValueError(
                f"add_feature {feat.get('type')}: unknown '{k}':'{v}'. Supported: "
                f"{_BOOLEAN_VALUES}")

    # The flag spelling: {"subtract": true} rather than {"operation": "subtract"}.
    # A truthy flag sets the mode; an explicit `mode` already present wins. A value
    # that is neither a bool nor a yes/no word is left in place ON PURPOSE, so the
    # engine names it -- consuming a key we could not interpret would recreate the
    # silent drop this block exists to fix.
    for k in sorted(_BOOLEAN_FLAG_MODES):
        v = peek(k)
        if v is _MISSING:
            continue
        flag = v if isinstance(v, bool) else _FLAG_WORDS.get(str(v).strip().lower(),
                                                             _MISSING)
        if flag is _MISSING:
            continue
        consume(k)
        if flag and peek("mode") is _MISSING:
            out["mode"] = _BOOLEAN_FLAG_MODES[k]

    # Canonicalize the axis WORD wherever it ended up ("+X" -> "+x"); a [x,y,z]
    # vector passes through. Feature level is the canonical home (session.cpp's
    # op_add_feature hoists it into params alongside at/centered/mode/merge).
    axis_out = peek("axis")
    if axis_out is not _MISSING and axis_out is not None:
        if "axis" in out:
            out["axis"] = _norm_axis_value(axis_out)
        else:
            new_params["axis"] = _norm_axis_value(axis_out)

    if isinstance(params, dict) or new_params:
        out["params"] = new_params
    return out


# ---------------------------------------------------------------------------
# Dimension dialect: unit suffixes, diameter->radius, box `size` (model-robustness).
#
# The engine's MODEL SPACE IS MILLIMETRES — `units.system` ("MMGS"/"IPS") is a display
# setting read by the drawing formatter, never a geometry scale — and a dimension may
# reach it as a bare number, a numeric string, {"value":N,"expr":null}, or an EXPRESSION
# string evaluated by core/util/expr.cpp ("width/2"). What it cannot parse is the way a
# person actually states a size: "25mm", "1in", '2.5"' all die in the expression lexer as
# «syntax error in '25mm': trailing tokens». The same run also loses a cylinder spelled by
# `diameter` (the single most common way to describe a shaft or a bore) and a box spelled
# by `size:[l,w,h]`, both hard-rejected as a missing required param.
#
# All three are rewritten HERE, before the call, so the engine's grammar stays closed and
# still receives a clean number. Conservative on purpose:
#   * a string is converted ONLY when it is ENTIRELY a number plus a unit suffix — a real
#     expression ("width/2"), a bare number ("25") and a size code ("M8") pass through
#     untouched for the engine to evaluate;
#   * `diameter` is rewritten PER FEATURE TYPE, only where the engine wants a radius.
#     hole and bolt_circle take a REAL `diameter` param (core/doc/validate.cpp) — halving
#     it there would silently drill a bore at half size, so those types are never touched;
#   * every rewrite is ECHOED back in the response (`interpreted`) so the model learns the
#     canonical spelling instead of leaning on the alias forever.
_UNIT_TO_MM = {
    "mm": 1.0, "millimeter": 1.0, "millimeters": 1.0, "millimetre": 1.0, "millimetres": 1.0,
    "cm": 10.0, "centimeter": 10.0, "centimeters": 10.0, "centimetre": 10.0,
    "centimetres": 10.0,
    "m": 1000.0, "meter": 1000.0, "meters": 1000.0, "metre": 1000.0, "metres": 1000.0,
    "in": 25.4, "inch": 25.4, "inches": 25.4, '"': 25.4, "\u201d": 25.4, "\u2033": 25.4,
    "ft": 304.8, "foot": 304.8, "feet": 304.8, "'": 304.8, "\u2019": 304.8, "\u2032": 304.8,
    "thou": 0.0254, "mil": 0.0254, "mils": 0.0254,
    "um": 0.001, "\u00b5m": 0.001, "\u03bcm": 0.001, "micron": 0.001, "microns": 0.001,
}
# <number><unit>, the WHOLE string. `[^\W\d_]+` is the unicode letter run (so "µm" works);
# the alternation adds the prime marks, which are not letters.
_UNIT_NUM_RE = re.compile(
    r"^\s*(?P<n>[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?)"
    r"\s*(?P<u>[^\W\d_]+|[\"'\u2019\u201d\u2032\u2033])\s*$")
# The compound imperial form a person speaks: 5'6", 5 ft 6 in.
_FT_IN_RE = re.compile(
    r"^\s*(?P<ft>\d+(?:\.\d*)?)\s*(?:'|\u2019|\u2032|ft|foot|feet)"
    r"\s*(?P<in>\d+(?:\.\d*)?)\s*(?:\"|\u201d|\u2033|in|inch|inches)?\s*$")
# Params whose value is TEXT, never a dimension — a text feature that embosses the literal
# string "25mm" must not have it silently turned into the number 25.
_NON_DIM_KEYS = frozenset({
    "type", "name", "id", "text", "font", "label", "title", "note", "comment",
    "description", "code", "source", "script", "style", "end", "standard", "tap",
    "mode", "align", "material", "appearance", "system", "unit", "units", "format",
    "plane", "size", "of", "side", "surf", "pick", "op",
})
# diameter -> radius, PER PRIMITIVE TYPE (the engine's radius params, validate.cpp).
# Deliberately absent: hole and bolt_circle, whose `diameter` is the real param.
_DIAMETER_ALIASES = {
    "cylinder": {"diameter": "radius", "dia": "radius", "d": "radius"},
    "sphere": {"diameter": "radius", "dia": "radius", "d": "radius"},
    "cone": {"d1": "r1", "d2": "r2", "diameter": "r1", "dia": "r1",
             "base_diameter": "r1", "bottom_diameter": "r1", "top_diameter": "r2"},
    "torus": {"major_diameter": "major_r", "outer_diameter": "major_r", "od": "major_r",
              "minor_diameter": "minor_r", "tube_diameter": "minor_r",
              "diameter": "major_r"},
}
# Straight RENAMES (no halving): the same dimension under the name a model reaches
# for. Found 2026-07-30 by probing the siblings of the cylinder `depth` bug from
# run-21784882079258 — a cone given radius1/radius2 and a torus given tube_radius
# were both rejected for "required" params they had in fact supplied, and a box
# given length/width/depth was told params.height was missing.
#
# A rename only ever fills a MISSING canonical key (enforced below), so an ambiguous
# spelling can never overwrite what the model said explicitly: a box with
# length+depth+height keeps its height, `depth` stays unconsumed, and the engine
# names the real gap (width) instead of this pass inventing one.
#
# `cylinder` is deliberately absent: _check_cylinder_height already handles its
# height aliases and carries the cylinder-vs-hole teaching that belongs with them.
_PARAM_RENAMES = {
    "cone": {"radius1": "r1", "radius2": "r2", "base_radius": "r1",
             "bottom_radius": "r1", "top_radius": "r2", "radius": "r1",
             "depth": "height", "length": "height"},
    "torus": {"tube_radius": "minor_r", "minor_radius": "minor_r",
              "major_radius": "major_r", "ring_radius": "major_r",
              "radius": "major_r"},
    "box": {"depth": "height", "thickness": "height"},
    # The bolt-circle diameter is the ONE param nothing but the literal key `pcd`
    # reached. core/doc/document.cpp accepts `bolt_circle_d` at compile time, but
    # validate.cpp's required set is {diameter, count, pcd}, so that alias was dead on
    # arrival — the batch was rejected before the compiler ever saw it. Every spelling
    # here is the DIAMETER under another name, so nothing is scaled: a radius spelling
    # is deliberately absent, because filling `pcd` from a radius would silently place
    # the ring at half its size.
    "bolt_circle": {"bolt_circle_d": "pcd", "bolt_circle_diameter": "pcd",
                    "bcd": "pcd", "circle_diameter": "pcd",
                    "pitch_circle_diameter": "pcd", "pattern_diameter": "pcd",
                    "bolt_hole_circle": "pcd"},
}
#: Feature types the dimension-alias pass runs for. It started life as the primitive
#: set, which is why `_PARAM_RENAMES["bolt_circle"]` would otherwise never have fired:
#: the alias tables are keyed by feature type already, so the gate follows them rather
#: than a hand-kept list that has to be remembered twice.
_DIM_ALIAS_TYPES = _PRIMITIVE_TYPES | frozenset(_PARAM_RENAMES) | frozenset(_DIAMETER_ALIASES)
_SIZE_KEYS = ("size", "dimensions", "dimension", "dims")
_BOX_DIMS = ("length", "width", "height")
_MAX_INTERPRETED_NOTES = 8


def _clean_num(x: float) -> Union[int, float]:
    """Kill binary-float noise from a unit conversion; hand back an int when it is one."""
    v = round(x, 9)
    return int(v) if v == int(v) and abs(v) < 1e15 else v


def _dim_mm(s: Any) -> Optional[Union[int, float]]:
    """A plain "<number><unit>" string -> millimetres. None for anything else.

    None means "not a unit literal" — a bare number, an expression ("width/2"), a size
    code ("M8"), a word. Those are the engine's business, not ours.
    """
    if not isinstance(s, str) or not s.strip():
        return None
    m = _UNIT_NUM_RE.match(s)
    if m:
        factor = _UNIT_TO_MM.get(m.group("u").lower())
        if factor is None:
            return None
        return _clean_num(float(m.group("n")) * factor)
    m = _FT_IN_RE.match(s)
    if m:
        return _clean_num(float(m.group("ft")) * 304.8 + float(m.group("in")) * 25.4)
    return None


def _is_num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _plain_num(v: Any) -> Optional[float]:
    """The number a param carries, however it is spelled: bare, numeric string, or the
    canonical {"value":N,"expr":null} dim object. None for a real expression."""
    if _is_num(v):
        return float(v)
    if isinstance(v, str):
        try:
            return float(v.strip())
        except ValueError:
            return None
    if isinstance(v, dict) and not v.get("expr") and _is_num(v.get("value")):
        return float(v["value"])
    return None


def _is_dim_object(v: Any) -> bool:
    """The canonical dim shape {"value":…,"expr":…} (± an explicit unit field)."""
    return (isinstance(v, dict) and ("value" in v or "expr" in v)
            and not (set(v) - {"value", "expr", "unit", "units"}))


def _convert_units(val: Any, notes: list, label: str, key: str = "", depth: int = 0):
    """Recursively convert unit-suffixed dimension strings to mm. -> (value, changed).

    Pure: an unchanged subtree is returned BY IDENTITY, so a canonical op round-trips
    byte-for-byte and no caller dict is ever copied for nothing.
    """
    if depth > 6:
        return val, False
    where = f"{label}{key}" if key else label.rstrip(".")

    if isinstance(val, str):
        if val.lstrip().startswith("{"):
            try:
                dimension = json.loads(val)
            except (json.JSONDecodeError, ValueError):
                dimension = None
            if _is_dim_object(dimension):
                notes.append(f"{where}: decoded the JSON dimension object")
                converted, _ = _convert_units(dimension, notes, label, key, depth + 1)
                return converted, True
        mm = _dim_mm(val)
        if mm is None:
            return val, False
        notes.append(f"{where}: interpreted {val!r} as {mm} (document units are mm)")
        return mm, True

    if _is_dim_object(val):
        expr = val.get("expr")
        if isinstance(expr, str):
            mm = _dim_mm(expr)
            if mm is not None:
                notes.append(
                    f"{where}: interpreted expr {expr!r} as the value {mm} (mm)")
                return {"value": mm, "expr": None}, True
            return val, False  # a REAL expression — the engine evaluates it
        unit = val.get("unit") or val.get("units")
        if isinstance(unit, str) and _is_num(val.get("value")):
            factor = _UNIT_TO_MM.get(unit.strip().lower())
            if factor is not None:
                mm = _clean_num(float(val["value"]) * factor)
                notes.append(f"{where}: interpreted {val['value']} {unit} as {mm} (mm)")
                return {"value": mm, "expr": None}, True
        if isinstance(val.get("value"), str):
            mm = _dim_mm(val["value"])
            if mm is not None:
                notes.append(
                    f"{where}: interpreted {val['value']!r} as {mm} (document units are mm)")
                out = {k: v for k, v in val.items() if k not in ("unit", "units")}
                out["value"] = mm
                return out, True
        return val, False

    if isinstance(val, list):
        new: list = []
        changed = False
        for item in val:
            nv, ch = _convert_units(item, notes, label, key, depth + 1)
            changed = changed or ch
            new.append(nv)
        return (new, True) if changed else (val, False)

    if isinstance(val, dict):
        new = {}
        changed = False
        for k, v in val.items():
            if str(k).strip().lower() in _NON_DIM_KEYS:
                new[k] = v
                continue
            nv, ch = _convert_units(v, notes, label, str(k), depth + 1)
            changed = changed or ch
            new[k] = nv
        return (new, True) if changed else (val, False)

    return val, False


def _feat_label(feat: dict, ftype: str) -> str:
    """"Boss" / "cylinder" — names the feature a note is about."""
    name = feat.get("name")
    return name if isinstance(name, str) and name else (ftype or "feature")


def _split_two_levels(feat: dict):
    """(feature copy, params copy) plus peek/consume over BOTH levels.

    `params` is merged into the feature by session.cpp::op_add_feature, so a model may put
    a dimension at either level and mean the same thing.
    """
    out = dict(feat)
    params = feat.get("params")
    new_params = dict(params) if isinstance(params, dict) else {}

    def peek(key: str) -> Any:
        if key in out:
            return out[key]
        return new_params.get(key, _MISSING)

    def consume(key: str) -> Any:
        v = peek(key)
        out.pop(key, None)
        new_params.pop(key, None)
        return v

    return out, new_params, peek, consume


def _halve(v: Any):
    """diameter value -> radius value, preserving the shape it arrived in. None = can't."""
    if _is_num(v):
        return _clean_num(float(v) / 2.0)
    if isinstance(v, str):
        mm = _dim_mm(v)
        if mm is not None:
            return _clean_num(float(mm) / 2.0)
        try:
            return _clean_num(float(v.strip()) / 2.0)
        except (TypeError, ValueError):
            # A real expression ("shaft_d"): halve it AS an expression, still the engine's job.
            return {"value": 0.0, "expr": f"({v.strip()})/2"}
    if _is_dim_object(v):
        expr = v.get("expr")
        if isinstance(expr, str) and expr.strip():
            mm = _dim_mm(expr)
            if mm is None:
                return {"value": 0.0, "expr": f"({expr.strip()})/2"}
            return {"value": _clean_num(float(mm) / 2.0), "expr": None}
        inner = _halve(v.get("value"))
        if inner is None:
            return None
        return {"value": inner, "expr": None} if not isinstance(inner, dict) else inner
    return None


def _normalize_primitive_dims(feat: dict, ftype: str, notes: list) -> dict:
    """box `size` shorthand, diameter->radius aliases, and per-type param renames.
    Pure; identity when nothing applies."""
    aliases = _DIAMETER_ALIASES.get(ftype, {})
    renames = _PARAM_RENAMES.get(ftype, {})
    size_key = next((k for k in _SIZE_KEYS
                     if k in feat or (isinstance(feat.get("params"), dict)
                                      and k in feat["params"])), None) if ftype == "box" else None

    def _present(k: str) -> bool:
        return k in feat or (isinstance(feat.get("params"), dict) and k in feat["params"])

    hits = [k for k in aliases if _present(k)]
    rhits = [k for k in renames if _present(k)]
    # A cone with r1 and no r2 needs the apex default below even when no alias fired.
    apex_cone = (ftype == "cone" and _present("r1") and not _present("r2"))
    if not hits and not rhits and not size_key and not apex_cone:
        return feat

    label = _feat_label(feat, ftype)
    out, new_params, peek, consume = _split_two_levels(feat)

    if size_key:
        v = consume(size_key)
        dims: Optional[list] = None
        if isinstance(v, list) and len(v) == 3:
            dims = list(v)
        elif isinstance(v, list) and len(v) == 1:
            dims = [v[0]] * 3
        elif _is_num(v) or isinstance(v, str) or _is_dim_object(v):
            dims = [v] * 3
        if dims is None:
            # An unusable shape — hand it back so the engine names it rather than guessing.
            new_params[size_key] = v
        else:
            written = []
            for name, dv in zip(_BOX_DIMS, dims):
                if peek(name) is not _MISSING:
                    continue  # an explicit length/width/height wins over the shorthand
                # Convert a unit literal HERE so the split reads as one rewrite
                # ("size '1in' as a 25.4 cube") instead of one note per side.
                mm = _dim_mm(dv)
                new_params[name] = dv if mm is None else mm
                written.append(f"{name} {new_params[name]}")
            if written:
                shape = "a cube" if len(set(map(str, dims))) == 1 else "l/w/h"
                notes.append(f"{label}: interpreted {size_key} {v!r} as {shape}: "
                             + ", ".join(written) + " — a box takes length/width/height")

    for key in sorted(hits):
        target = aliases[key]
        v = consume(key)
        if v is _MISSING or v is None:
            continue
        if peek(target) is not _MISSING:
            notes.append(f"{label}: ignored {key} (the canonical {target} was also given)")
            continue
        r = _halve(v)
        if r is None:
            new_params[key] = v  # unusable — let the engine report it
            continue
        new_params[target] = r
        shown = r.get("expr") if isinstance(r, dict) and r.get("expr") else (
            r["value"] if isinstance(r, dict) else r)
        given = v["value"] if _is_dim_object(v) and "value" in v else v
        notes.append(f"{label}: interpreted {key} {given!r} as {target} {shown!r} "
                     f"— a {ftype} is dimensioned by radius, not diameter")

    for key in sorted(rhits):
        target = renames[key]
        if peek(target) is not _MISSING:
            continue  # the canonical name was given too — leave the spare alone
        v = consume(key)
        if v is _MISSING or v is None:
            continue
        new_params[target] = v
        notes.append(f"{label}: read {key} as {target} — a {ftype} is dimensioned by "
                     f"{target}")

    # A cone given ONE radius is the textbook cone: base r1, apex on top. The engine
    # requires both radii (it builds frustums too), so {"type":"cone","radius":20,
    # "height":40} was refused with "params.r1: required; params.r2: required" and no
    # hint that r2 is the TOP radius or that a point means 0. A model that wanted a
    # frustum states two radii, so one radius is unambiguous — but it is disclosed,
    # never silent.
    if ftype == "cone" and peek("r1") is not _MISSING and peek("r2") is _MISSING:
        new_params["r2"] = 0
        notes.append(f"{label}: read a single radius as a cone with a POINT on top "
                     f"(r1 = base, r2 = 0). Give r2 for a truncated cone/frustum")

    if isinstance(feat.get("params"), dict) or new_params:
        out["params"] = new_params
    return out


def _normalize_feature_dims(feat: dict, ftype: str, notes: list) -> dict:
    """Every dimension dialect on one feature: box size, then units, then diameter.

    ORDER MATTERS. `size:["40mm",…]` must be split before the unit pass can see its
    elements, and `diameter:"50mm"` must already be the number 50 before it is halved.
    """
    out = feat
    if ftype in _DIM_ALIAS_TYPES:
        out = _normalize_primitive_dims(out, ftype, notes)
    converted, changed = _convert_units(out, notes, _feat_label(feat, ftype) + ".")
    if changed:
        out = converted
    if ftype in _DIM_ALIAS_TYPES:
        out = _normalize_primitive_dims(out, ftype, notes)
    return out


def _normalize_feature_ops(ops: Any, notes: Optional[list] = None) -> Any:
    """Normalize dialect primitive placement/orientation + dimension + schema ops.

    `notes` (optional) collects a plain-English line per rewrite, echoed to the model as
    `interpreted` so it learns the canonical spelling. Returns a new list.
    """
    if not isinstance(ops, list):
        return ops
    sink = notes if isinstance(notes, list) else []
    out = []
    for op in ops:
        try:
            if isinstance(op, dict) and op.get("op") == "add_feature" and isinstance(
                    op.get("feature"), dict):
                feat = op["feature"]
                ftype = str(feat.get("type") or "").strip().lower()
                params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
                new = feat
                if ftype in _PRIMITIVE_TYPES and _primitive_needs_norm(feat, params):
                    new = _normalize_primitive_feature(feat, sink)
                new = _normalize_feature_dims(new, ftype, sink)
                # Last: the requirements the engine enforces and the model forgets
                # (hole style/end/face, boolean op, extrude/revolve mode + profile ref,
                # datum words, kind-less selectors, {"value":[…]} around a coordinate).
                new = _normalize_feature_schema(new, ftype, sink)
                if new is not feat:
                    op = {**op, "feature": new}
            elif (isinstance(op, dict) and op.get("op") == "edit_feature"
                    and isinstance(op.get("params"), dict)):
                # An edit carries bare params (no feature wrapper) and no type, so only the
                # type-independent unit pass applies — never the per-type diameter alias.
                label = str(op.get("id") or "edit_feature") + "."
                conv, changed = _convert_units(op["params"], sink, label)
                if changed:
                    op = {**op, "params": conv}
        except ValueError:
            raise  # an unsupported request (boolean:"intersect") — tell the model
        except Exception as exc:  # noqa: BLE001 — a bug here must not break a valid call
            sink.append(_normalization_failed_note(op, exc))
        out.append(op)
    return out


class _Assumption(str):
    """A note about a rewrite or fill-in that can CHANGE the geometry the model asked for.

    Appended to the same `notes` list as every other interpretation note, then split out
    by `_split_notes`: assumptions are reported under their own uncapped `assumptions`
    key, never folded into the capped `interpreted` list where a long batch would hide
    them behind a "+N more" tail.
    """


def _normalization_failed_note(op: Any, exc: Exception) -> "_Assumption":
    """The note for an op whose dialect normalization crashed: it goes to the engine
    exactly as the model wrote it, and the model is told so."""
    what = op.get("op") if isinstance(op, dict) else None
    return _Assumption(
        f"{what or 'an op'}: the dialect normalizer failed on it ({type(exc).__name__}: "
        f"{exc}) so it was sent to the engine EXACTLY as written — none of the usual "
        f"spelling repairs were applied; if the engine rejects it, fix the spelling "
        f"against cad_guide(topic=\"add_features\")")


def _split_notes(notes: list) -> tuple[list, list]:
    """-> (interpreted, assumptions), each de-duplicated in first-seen order.

    `interpreted` is capped so a large batch does not bury the reply; geometry-changing
    assumptions are reported separately without a cap.
    """
    interpreted: list = []
    assumptions: list = []
    for n in notes:
        bucket = assumptions if isinstance(n, _Assumption) else interpreted
        if n not in bucket:
            bucket.append(str(n))
    if len(interpreted) > _MAX_INTERPRETED_NOTES:
        extra = len(interpreted) - _MAX_INTERPRETED_NOTES
        interpreted = interpreted[:_MAX_INTERPRETED_NOTES] + [f"(+{extra} more notes omitted)"]
    return interpreted, assumptions


def _attach_notes(obj: dict, interpreted: Optional[list], assumptions: Optional[list]) -> None:
    """Put the two note lists on a reply (never overwriting what the reply already says)."""
    if interpreted:
        obj.setdefault("interpreted", interpreted)
    if assumptions:
        obj.setdefault("assumptions", assumptions)


# ---------------------------------------------------------------------------
# OP-ELEMENT + FEATURE-TYPE normalizer (model-robustness).
#
# The canonical batch element is {"op":"add_feature","feature":{"type":…}}. The single
# most common live rejection in the recorded corpus is one level flatter than that —
# ops=[{"type":"box","name":"Plate","params":{…}}], which dies as «op[0]: missing 'op'»
# — closely followed by the model using a feature TYPE as the op name
# ({"op":"box",…}) and by a type spelled the way a person says it ("cube", "cylindrical",
# "cut_cylinder"). All three are unambiguous, so they are rewritten here instead of
# rejected; each rewrite is echoed ONCE per batch in `interpreted` (the notes are
# de-duplicated, so a 20-element batch adds one line, not twenty).
#: A pattern names its own KIND in a param, and `_FEATURE_TYPE_ALIASES` blindly mapped the
#: generic word to linear_pattern. Live run 2026-07-28:
#: {"type":"pattern","params":{"mode":"circular","axis":"z","count":12,"angle":360}}
#: became a LINEAR pattern and was rejected for the four linear fields it never had
#: (count1/spacing1/dir1/features) — none of which the model had any reason to send.
_PATTERN_KIND_WORDS = {
    "circular": "circular_pattern", "polar": "circular_pattern",
    "radial": "circular_pattern", "angular": "circular_pattern",
    "revolved": "circular_pattern", "rotational": "circular_pattern",
    "axial": "circular_pattern",
    "linear": "linear_pattern", "rectangular": "linear_pattern",
    "rect": "linear_pattern", "grid": "linear_pattern", "row": "linear_pattern",
    "directional": "linear_pattern",
}
_GENERIC_PATTERN_WORDS = frozenset({"pattern", "array", "repeat", "duplicate"})
_PATTERN_KIND_KEYS = ("mode", "kind", "pattern_type", "pattern", "arrangement", "style",
                      "direction_type")
#: Engine feature types whose OWN canonical name contains a generic pattern word, and which
#: are therefore NOT dialect spellings of linear_pattern/circular_pattern. Live probe
#: 2026-07-30: {"type":"sm_flat_pattern"} — the exact type the sheetmetal cheatsheet tells
#: the model to send to unfold the blank — hit the generic branch below on the word
#: "pattern", was rewritten to a linear_pattern, and was then rejected for
#: count1/spacing1/dir1/features. The sheet-metal flat pattern could not be built AT ALL
#: through add_features. The two asm_*_pattern component patterns fall the same way (their
#: seeds live in refs.components, not refs.features), so they are guarded here too.
_PATTERN_NAMED_NON_PATTERN_TYPES = frozenset({
    "sm_flat_pattern", "asm_linear_pattern", "asm_circular_pattern",
})
#: What a model calls the thing being patterned. The engine wants refs.features, a LIST.
_PATTERN_SOURCE_KEYS = ("source", "seed", "feature", "features", "of", "target",
                        "targets", "entities", "items")
#: linear_pattern's params are count1/spacing1; circular_pattern's are count/angle.
_LINEAR_COUNT_KEYS = ("count1", "count", "instances", "n", "copies", "quantity", "num")
_LINEAR_SPACING_KEYS = ("spacing1", "spacing", "distance", "pitch", "step", "gap")
#: Direction 1 and direction 2 are DIFFERENT slots (refs.dir1 / refs.dir2), so their
#: spellings must stay apart — a dir1 lookup that swallowed "direction2" would build a
#: single row along the wrong axis. The numbered forms are what a model writes for a
#: two-way grid ("Direction 1"/"Direction 2" is the CAD-UI wording); without them the
#: only way to express the second direction was the literal key `dir2`, so a grid
#: pattern was unreachable in every dialect but the canonical one.
_LINEAR_DIR_KEYS = ("dir1", "dir", "direction", "axis", "along", "vector",
                    "direction1", "direction_1", "dir_1", "axis1")
_LINEAR_DIR2_KEYS = ("dir2", "direction2", "direction_2", "dir_2", "axis2")
_CIRCULAR_COUNT_KEYS = ("count", "count1", "instances", "n", "copies", "quantity", "num")
_CIRCULAR_ANGLE_KEYS = ("angle", "total_angle", "span", "sweep", "arc", "extent")
_CIRCULAR_AXIS_KEYS = ("axis", "about", "around", "axis1", "dir1", "direction")
_PATTERN_CONSUMED_KEYS = frozenset(
    _PATTERN_KIND_KEYS + _PATTERN_SOURCE_KEYS + _LINEAR_COUNT_KEYS + _LINEAR_SPACING_KEYS
    + _LINEAR_DIR_KEYS + _LINEAR_DIR2_KEYS + _CIRCULAR_COUNT_KEYS + _CIRCULAR_ANGLE_KEYS
    + _CIRCULAR_AXIS_KEYS)


def _param_or_ref(feat: dict, params: dict, key: str) -> Any:
    """A value from params or refs, whichever bag the model used."""
    v = params.get(key)
    if v is not None:
        return v
    refs = feat.get("refs")
    return refs.get(key) if isinstance(refs, dict) else None


def _pattern_kind(feat: dict, params: dict) -> Optional[str]:
    """The pattern feature type this feature MEANS, or None when it is not a pattern."""
    tword = _slug(feat.get("type"))
    if tword in ("linear_pattern", "circular_pattern"):
        return tword
    # A canonical engine type that merely CONTAINS a pattern word is itself, not a dialect
    # spelling of a part-level pattern. Checked against the live vocabulary too, so a future
    # `*_pattern` feature type is safe the day it lands.
    if tword in _PATTERN_NAMED_NON_PATTERN_TYPES:
        return None
    if tword in _feature_type_vocab():
        return None
    if tword in _PATTERN_KIND_WORDS:
        return _PATTERN_KIND_WORDS[tword]
    # A QUALIFIED spelling — "polar_pattern", "pattern_circular", "rectangular_array".
    # Strip the generic noun and read the qualifier that is left.
    words = [w for w in tword.split("_") if w]
    if any(w in _GENERIC_PATTERN_WORDS for w in words):
        for w in words:
            if w in _PATTERN_KIND_WORDS:
                return _PATTERN_KIND_WORDS[w]
    elif tword not in _GENERIC_PATTERN_WORDS:
        return None
    for k in _PATTERN_KIND_KEYS:
        kind = _PATTERN_KIND_WORDS.get(_slug(params.get(k)))
        if kind:
            return kind
    # A generic pattern naming an ANGLE is polar; otherwise linear, which is also what the
    # bare word aliased to before this existed — so nothing that worked before changes.
    if any(params.get(k) is not None for k in ("angle", "total_angle", "sweep")):
        return "circular_pattern"
    return "linear_pattern"


def _pattern_source_refs(feat: dict, params: dict) -> Optional[list]:
    """The feature list being patterned, from wherever the model put it."""
    refs = feat.get("refs") if isinstance(feat.get("refs"), dict) else {}
    for holder in (refs, params):
        for k in _PATTERN_SOURCE_KEYS:
            v = holder.get(k)
            if isinstance(v, str) and v.strip():
                return [v.strip()]
            if isinstance(v, list) and v:
                return list(v)
    return None


def _normalize_pattern_feature(feat: dict, notes: list) -> dict:
    """A pattern in any dialect -> linear_pattern/circular_pattern with its real schema."""
    params = dict(feat.get("params")) if isinstance(feat.get("params"), dict) else {}
    kind = _pattern_kind(feat, params)
    if kind is None:
        return feat
    label = _feat_label(feat, kind)
    refs_in = dict(feat.get("refs")) if isinstance(feat.get("refs"), dict) else {}
    src = _pattern_source_refs(feat, params)
    out_params: dict = {}
    out_refs: dict = {}
    if kind == "circular_pattern":
        for dest, keys in (("count", _CIRCULAR_COUNT_KEYS), ("angle", _CIRCULAR_ANGLE_KEYS)):
            val = next((v for k in keys if (v := _param_or_ref(feat, params, k)) is not None),
                       None)
            if val is not None:
                out_params[dest] = val
        # "pattern this 12 times around Z" means a full revolution, and `angle` is REQUIRED
        # — defaulting it beats rejecting a request that is otherwise complete.
        out_params.setdefault("angle", 360)
        axis = next((v for k in _CIRCULAR_AXIS_KEYS
                     if (v := _param_or_ref(feat, params, k)) is not None), None)
        if axis is not None:
            out_refs["axis"] = axis
    else:
        for dest, keys in (("count1", _LINEAR_COUNT_KEYS),
                           ("spacing1", _LINEAR_SPACING_KEYS)):
            val = next((v for k in keys if (v := _param_or_ref(feat, params, k)) is not None),
                       None)
            if val is not None:
                out_params[dest] = val
        d1 = next((v for k in _LINEAR_DIR_KEYS
                   if (v := _param_or_ref(feat, params, k)) is not None), None)
        if d1 is not None:
            out_refs["dir1"] = d1
        for k in ("count2", "spacing2"):
            if params.get(k) is not None:
                out_params[k] = params[k]
        d2 = next((v for k in _LINEAR_DIR2_KEYS
                   if (v := _param_or_ref(feat, params, k)) is not None), None)
        if d2 is not None:
            out_refs["dir2"] = d2
    # Strip every alias FIRST, then lay the canonical values on top — the destination key
    # is itself an alias (refs.axis, params.count), so cleaning last erased the answer.
    for k in _PATTERN_CONSUMED_KEYS:
        params.pop(k, None)
        refs_in.pop(k, None)
    refs = {**refs_in, **out_refs}
    if src is not None:
        refs["features"] = src
    out = {**feat, "type": kind, "params": {**params, **out_params}}
    if refs:
        out["refs"] = refs
    else:
        out.pop("refs", None)
    if out == feat:
        return feat
    shape = ("count+angle with refs.axis" if kind == "circular_pattern"
             else "count1+spacing1 with refs.dir1")
    notes.append(
        f"{label}: read this as a {kind} — moved its size onto that schema ({shape}) and "
        f"the patterned feature(s) into refs.features. A pattern names its kind in the "
        f'TYPE; the generic word "pattern" used to default to LINEAR regardless of mode')
    return out


_FEAT_ID_RE = re.compile(r"^f\d+$")


def _repair_merged_boolean_operands(ops: Any, doc_id: str, notes: list) -> Any:
    """Separate the bodies an EXISTING-feature boolean needs, before the engine refuses.

    A default primitive fuses into the running body, so a boolean naming it dies on
    «operand 'f3' was already merged into another body — build that body with
    "merge":false». A model cannot act on that: f3 is already built, and rebuilding it is
    not something it knows how to express. The engine's own instruction IS the fix, and
    edit_feature can apply it, so do that — keeping the EARLIEST operand as the base body
    and separating the later ones, which are the tools. Live run 2026-07-28: four
    consecutive batches died on this one sentence.
    """
    if not isinstance(ops, list):
        return ops
    wanted: set = set()
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict) or _slug(feat.get("type")) != "boolean":
            continue
        params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
        ids = [v.strip() for v in (params.get("a"), params.get("b"))
               if isinstance(v, str) and _FEAT_ID_RE.match(v.strip())]
        if len(ids) == 2:
            wanted.update(ids)
    if not wanted:
        return ops

    try:
        # doc_tree hands back BOTH the feature list and the live owner map in one call —
        # there is no doc_get/doc_owner_map method.
        snap = cb.call("doc_tree", {"doc_id": doc_id}) or {}
        tree = snap.get("tree") or {}
        owner = snap.get("owner_map") or {}
    except Exception as exc:  # noqa: BLE001
        if getattr(exc, "code", None) == "engine_connection_lost":
            raise
        return ops
    bodies_of = {fid: set(v.get("bodies") or ())
                 for fid, v in owner.items() if isinstance(v, dict)}
    order = {f.get("id"): i for i, f in enumerate(tree.get("features") or [])
             if isinstance(f, dict)}
    types = {f.get("id"): _slug(f.get("type")) for f in (tree.get("features") or [])
             if isinstance(f, dict)}
    # Operands sharing a body are ONE solid; the earliest is the base, the rest are tools.
    shared = [fid for fid in wanted
              if any(fid != other and bodies_of.get(fid)
                     and bodies_of.get(fid) == bodies_of.get(other) for other in wanted)]
    if len(shared) < 2:
        return ops
    tools = sorted(shared, key=lambda f: order.get(f, 0))[1:]
    fixes = [{"op": "edit_feature", "id": fid, "params": {"merge": False}}
             for fid in tools if types.get(fid) in _PRIMITIVE_TYPES]
    if not fixes:
        return ops
    notes.append(
        "separated " + ", ".join(f["id"] for f in fixes) + " into its own body with "
        'merge:false before the boolean — a primitive built with the default mode:"boss" '
        "fuses into the running solid, so a boolean naming it has no second operand left")
    shifts = {f"${i}": f"${i + len(fixes)}" for i in range(len(ops))}
    return fixes + [_shift_batch_placeholders(op, shifts) for op in ops]


# ------------------------------------------------------------------ assembly re-pose
# `asm_edit_component` writes ONLY transform / name / suppressed / fixed / hidden
# (core/doc/session.cpp::op_asm_edit_component) and silently ignores every other key, so
# the at/rotate pose dialect — which is asm_add_component's OWN public signature — applied
# "ok" and moved nothing. Translate it into the matrix the op actually reads.
_ASM_POSE_AT_KEYS = ("at", "position", "origin", "translate", "location", "xyz")
_ASM_POSE_AXIS_KEYS = ("rotate", "axis", "rotation_axis", "about")
_ASM_POSE_ANGLE_KEYS = ("angle", "degrees", "deg", "rotation_angle")


def _asm_pose_vec(op: dict, keys: tuple) -> Optional[list]:
    for k in keys:
        v = op.get(k)
        if isinstance(v, dict):
            v = v.get("value")
        if isinstance(v, (list, tuple)) and 2 <= len(v) <= 3 and all(_is_num(x) for x in v):
            return [float(x) for x in v] + [0.0] * (3 - len(v))
    return None


def _normalize_asm_component_pose(ops: Any, notes: list) -> Any:
    """`{"op":"asm_edit_component","id":"k2","at":[0,0,20]}` -> the `transform` matrix."""
    if not isinstance(ops, list):
        return ops
    out: list = []
    changed = False
    for op in ops:
        if not isinstance(op, dict) or _slug(op.get("op")) != "asm_edit_component":
            out.append(op)
            continue
        at = _asm_pose_vec(op, _ASM_POSE_AT_KEYS)
        axis = _asm_pose_vec(op, _ASM_POSE_AXIS_KEYS)
        angle = next((float(v) for k in _ASM_POSE_ANGLE_KEYS
                      if _is_num(v := op.get(k))), 0.0)
        if at is None and axis is None:
            out.append(op)
            continue
        fixed = dict(op)
        for k in _ASM_POSE_AT_KEYS + _ASM_POSE_AXIS_KEYS + _ASM_POSE_ANGLE_KEYS:
            fixed.pop(k, None)
        if isinstance(op.get("transform"), (list, tuple)) and len(op["transform"]) == 16:
            notes.append(
                f"asm_edit_component '{op.get('id')}': kept the explicit 16-value transform "
                f"and dropped the at/rotate keys beside it (the op reads only `transform`)")
        else:
            fixed["transform"] = pose_to_transform16(at, axis, angle)
            notes.append(
                f"asm_edit_component '{op.get('id')}': built its `transform` from "
                f"at={at} rotate={axis} angle={angle} — the op reads a row-major 4x4 and "
                f"IGNORES at/rotate, so that spelling used to apply cleanly and move nothing")
        out.append(fixed)
        changed = True
    return out if changed else ops


# The engine reads asm_add_mate ONLY as {"op":"asm_add_mate","mate":{type, align, refs, value}}
# with refs [{component, selector}], and a selector must be an engine match
# (core/doc/session.cpp::op_asm_add_mate). Live 2026-10-10 (six-axis arm): a flat op
# {op, type, align, refs} failed "requires a 'mate' object", then refs [{component, query}]
# failed "selector must be an object". asm_mate takes that exact operand, so the same
# resolver (cad_asm_tools.resolve_mate_ref) turns it into the engine selector here.
_MATE_REF_QUERY_KEYS = ("query", "sid")


def _normalize_asm_mate_ops(ops: Any, doc_id: Optional[str], notes: list) -> Any:
    """Wrap flat add-mates and resolve add/edit {component, query|sid} refs."""
    if not isinstance(ops, list):
        return ops
    out: list = []
    changed = False
    comps: Optional[dict] = None
    for index, op in enumerate(ops):
        if not isinstance(op, dict) or _slug(op.get("op")) not in ("asm_add_mate", "asm_edit_mate"):
            out.append(op)
            continue
        fixed = dict(op)
        adding = _slug(op.get("op")) == "asm_add_mate"
        if adding and "mate" not in fixed:
            body = {k: v for k, v in fixed.items() if k != "op"}
            if body:
                fixed = {"op": fixed["op"], "mate": body}
                notes.append(
                    f"asm_add_mate ${index}: put {sorted(body)} into the `mate` object. "
                    "The op reads only op.mate.")
        if not adding and isinstance(fixed.get("value"), dict) and any(
                key in fixed["value"] for key in ("axis", "reference_axis", "axis_point")):
            fixed.setdefault("axis_frame", "world")
            notes.append(f"asm_edit_mate ${index}: read the pin in {fixed['axis_frame']} coordinates.")
        mate = fixed.get("mate") if adding else fixed
        if adding and isinstance(mate, dict) and _is_num(mate.get("value")):
            # asm_mate's `value` is a number; the stored mate value is a dimension object.
            mate = {**mate, "value": {"value": float(mate["value"]), "expr": None}}
            fixed["mate"] = mate
            notes.append(f"asm_add_mate ${index}: stored the number `value` as "
                         "{value, expr}. A mate value is a dimension object.")
        refs = mate.get("refs") if isinstance(mate, dict) else None
        pending = [j for j, ref in enumerate(refs or ())
                   if isinstance(ref, dict) and "selector" not in ref
                   and isinstance(ref.get("component"), str)
                   and any(k in ref for k in _MATE_REF_QUERY_KEYS)]
        if pending and doc_id:
            from .cad_asm_tools import resolve_mate_ref  # noqa: PLC0415
            if comps is None:
                tree = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("tree") or {}
                comps = {c.get("id"): c for c in tree.get("components") or []
                         if isinstance(c, dict)}
            new_refs = list(refs)
            for j in pending:
                ref = refs[j]
                if ref["component"] not in comps:
                    continue  # a same-batch "$N" component: the engine names it
                resolved = resolve_mate_ref(doc_id, comps, f"{op['op']} ${index} refs[{j}]",
                                            ref)
                if "error" in resolved:
                    raise ValueError(resolved["error"] + (
                        f" Candidates: {json.dumps(resolved['candidates'])}"
                        if resolved.get("candidates") else ""))
                new_refs[j] = resolved["ref"]
            if new_refs != refs:
                if adding:
                    fixed["mate"] = {**mate, "refs": new_refs}
                else:
                    fixed["refs"] = new_refs
                notes.append(
                    f"{op['op']} ${index}: resolved the ref query against each component's "
                    "source part, as asm_mate does.")
        if fixed != op:
            changed = True
        out.append(fixed)
    return out if changed else ops


def _asm_transform_edits(ops: Any) -> dict:
    """{component_id: requested row-major 4x4} for every asm_edit_component pose in a batch."""
    edits: dict = {}
    if not isinstance(ops, list):
        return edits
    for op in ops:
        if not isinstance(op, dict) or _slug(op.get("op")) != "asm_edit_component":
            continue
        cid, tf = op.get("id"), op.get("transform")
        if isinstance(cid, str) and cid and isinstance(tf, (list, tuple)) and len(tf) == 16 \
                and all(_is_num(v) for v in tf):
            edits[cid] = [float(v) for v in tf]
    return edits


def _asm_repose_refusal(ops: Any, doc_id: str) -> Optional[dict]:
    """Refuse a transform edit the MATE SOLVER will immediately overwrite.

    A component that is not `fixed` and is referenced by a live mate owes its pose to
    ``mate::solve_mates``: the doc `transform` is only a solver SEED, and the rebuild that
    every ``doc_apply_ops`` runs writes the solved pose straight back over it
    (core/doc/session.cpp::rebuild_assembly). The op reports ok, the component never
    moves — the exact "asm_edit_component no-ops on this document" a live session hit.
    Say so, machine-readably, instead of succeeding at nothing.
    """
    edits = _asm_transform_edits(ops)
    if not edits:
        return None
    try:
        tree = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("tree") or {}
    except Exception as exc:  # noqa: BLE001
        if getattr(exc, "code", None) == "engine_connection_lost":
            raise
        return None
    # Project only the fields that affect ownership, in native operation order.
    # IDs for newly inserted objects are minted by the engine, not supplied by the
    # payload; use private placeholders and leave unknown IDs to native validation.
    comps = [dict(c) for c in (tree.get("components") or []) if isinstance(c, dict)]
    mates = [dict(m) for m in (tree.get("mates") or []) if isinstance(m, dict)]
    for index, op in enumerate(ops):
        if not isinstance(op, dict):
            continue
        kind = _slug(op.get("op"))
        cid = op.get("id")
        if kind == "asm_insert_component":
            comps.append({"id": None, "fixed": op.get("fixed", not comps),
                          "suppressed": False})
        elif kind in ("asm_edit_component", "set_suppressed", "asm_delete_component"):
            comp = next((c for c in comps if isinstance(cid, str) and cid
                         and c.get("id") == cid), None)
            if comp is None:
                return None  # Let native report unknown IDs, including unresolved $N.
            if kind == "asm_delete_component":
                referencing = [m for m in mates if isinstance(m.get("refs"), list) and any(
                    isinstance(r, dict) and r.get("component") == cid
                    for r in m["refs"])]
                if referencing and not op.get("cascade", False):
                    return None  # Preserve native's dependency_exists refusal.
                comps.remove(comp)
                mates = [m for m in mates if m not in referencing]
                if comps and not any(c.get("fixed", False) for c in comps):
                    comps[0]["fixed"] = True  # Native re-anchors after deletion.
            elif kind == "set_suppressed":
                value = op.get("value", False)
                if not isinstance(value, bool):
                    return None
                comp["suppressed"] = value
            else:
                for field in ("fixed", "suppressed"):
                    if op.get(field) is not None:
                        if not isinstance(op[field], bool):
                            return None
                        comp[field] = op[field]
        elif kind == "asm_add_mate":
            mate = op.get("mate")
            if not isinstance(mate, dict):
                return None
            mates.append({**mate, "id": None, "_batch_index": index})
        elif kind in ("asm_edit_mate", "asm_delete_mate"):
            mate = next((m for m in mates if isinstance(cid, str) and cid
                         and m.get("id") == cid), None)
            if mate is None:
                return None
            if kind == "asm_delete_mate":
                mates.remove(mate)
            elif op.get("suppressed") is not None:
                if not isinstance(op["suppressed"], bool):
                    return None
                mate["suppressed"] = op["suppressed"]
    mated: dict = {}
    for mate in mates:
        if mate.get("suppressed"):
            continue
        refs = mate.get("refs")
        if not isinstance(refs, list):
            continue
        label = mate.get("id") or f"new mate at op {mate.get('_batch_index')}"
        # Native component_is_mated uses only the first two mate refs.
        for ref in refs[:2]:
            if isinstance(ref, dict) and isinstance(ref.get("component"), str):
                labels = mated.setdefault(ref["component"], [])
                if label not in labels:
                    labels.append(label)
    by_id = {c.get("id"): c for c in comps if isinstance(c.get("id"), str)}
    blocked = {cid: mated[cid] for cid in edits
               if cid in mated and cid in by_id
               and not by_id[cid].get("fixed", False)
               and not by_id[cid].get("suppressed", False)}
    if not blocked:
        return None
    named = ", ".join(f"{cid} (mated by {', '.join(ms) or 'a mate'})"
                      for cid, ms in sorted(blocked.items()))
    first_mate = next((m.get("id") for m in mates if m.get("id")
                       and any(m["id"] in ms for ms in blocked.values())), "<mate_id>")
    return {
        "ok": False,
        "reason": "component_is_mated",
        "doc_id": doc_id,
        "components": blocked,
        "applied": False,
        "error": (
            f"asm_edit_component cannot re-pose {named}: a component that is not `fixed` "
            f"and carries a mate owes its pose to the mate solver. Its `transform` is only "
            f"a solver seed — the rebuild that follows the op writes the solved pose back "
            f"over it, so the edit applies 'ok' and the component never moves. Nothing was "
            f"changed."),
        "hint": (
            "to re-pose a MATED component, move the MATE, not the matrix: "
            f'(1) drive it — add_features(ops=[{{"op":"asm_edit_mate","id":"{first_mate}",'
            '"value":{"value":<mm|deg>}}]) then solve_mates(); '
            f'(2) explore a range without mutating the doc — simulate_motion(mate="{first_mate}", '
            "start=…, stop=…) returns a pose per step; "
            "(3) really want a free pose? suppress or delete every mate of the component "
            f'({{"op":"asm_edit_mate","id":"{first_mate}","suppressed":true}} '
            f'or {{"op":"asm_delete_mate","id":"{first_mate}"}}) before or in the same batch; '
            'or ground the component in the same batch with "fixed": true, which makes its '
            "transform authoritative."),
    }


def _asm_transform_rejects(ops: Any, tree: Any) -> list:
    """Components whose requested pose is NOT what the doc carries after the apply.

    The engine seeds each mate solve from ``Session::asm_warm`` (the previous solve's
    params) and that map wins over ``components[].transform`` for EVERY component, fixed
    ones included — so once any solve has run on the doc (i.e. after the first
    ``doc_apply_ops``), an authored transform is discarded on the very rebuild the op
    triggers. Verified against a private hostd. Never report success for that.
    """
    edits = _asm_transform_edits(ops)
    if not edits or not isinstance(tree, dict):
        return []
    live = {c.get("id"): c.get("transform") for c in (tree.get("components") or [])
            if isinstance(c, dict)}
    rejects = []
    for cid, want in edits.items():
        got = live.get(cid)
        if not isinstance(got, (list, tuple)) or len(got) != 16:
            continue
        if any(abs(float(a) - float(b)) > 1e-6 * max(1.0, abs(float(b)))
               for a, b in zip(got, want)):
            rejects.append({"component": cid, "requested": want,
                            "actual": [float(v) for v in got]})
    return rejects


def _normalize_pattern_ops(ops: Any, notes: list) -> Any:
    """Run the pattern normalizer over the batch, before the type alias table sees it."""
    if not isinstance(ops, list):
        return ops
    out, changed = [], False
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict):
            out.append(op)
            continue
        new = _normalize_pattern_feature(feat, notes)
        changed = changed or new is not feat
        out.append(op if new is feat else {**op, "feature": new})
    return out if changed else ops


#: True synonyms only: every word names the SAME feature type the engine would build, with
#: the same dimensions. A word that could mean a different solid (ring, circle, tube, pipe,
#: boss, prism, rectangle, taper, blend) is deliberately absent — see _AMBIGUOUS_TYPE_WORDS.
_FEATURE_TYPE_ALIASES = {
    "cube": "box", "cuboid": "box", "rect_prism": "box", "rectangular_prism": "box",
    "block": "box", "plate": "box", "slab": "box",
    "disc": "cylinder", "disk": "cylinder", "cylindrical": "cylinder",
    "rod": "cylinder", "shaft": "cylinder", "round_bar": "cylinder",
    "ball": "sphere", "spherical": "sphere",
    "conical": "cone", "frustum": "cone",
    "toroid": "torus", "donut": "torus",
    "bore": "hole", "drill": "hole", "counterbore": "hole", "countersink": "hole",
    "cbore": "hole", "csink": "hole", "tapped_hole": "hole", "clearance_hole": "hole",
    "pocket": "extrude", "profile": "sketch", "sketch2d": "sketch", "sketch_2d": "sketch",
    "round": "fillet", "bevel": "chamfer", "hollow": "shell",
    "pattern": "linear_pattern", "array": "linear_pattern",
    "polar_pattern": "circular_pattern", "revolved_pattern": "circular_pattern",
    "engrave": "text", "emboss": "text", "extrusion": "extrude", "revolution": "revolve",
}
#: Words a model uses as a feature type that each name SEVERAL different things. Mapping
#: one silently (ring -> torus, tube -> solid cylinder) built a different solid than the one
#: asked for, so they are refused with the choice spelled out.
_AMBIGUOUS_TYPE_WORDS = {
    "ring": 'a ring is a torus (type "torus": major_r + minor_r) or a flat washer/annulus '
            "(a sketch of two concentric circles, extruded)",
    "circle": '"circle" is a 2D sketch entity, not a solid: build a cylinder (radius + '
              "height), or a sketch containing a circle entity and extrude it",
    "tube": 'a tube is hollow: extrude a sketch of two concentric circles, or build a '
            'cylinder and cut a concentric cylinder (mode:"cut") for the bore',
    "pipe": 'a pipe is hollow: extrude a sketch of two concentric circles, or build a '
            'cylinder and cut a concentric cylinder (mode:"cut") for the bore',
    "boss": '"boss" is a mode, not a shape: build the shape you want (cylinder, box, '
            'extrude…) with mode:"boss"',
    "prism": 'a prism needs its base polygon: use a "box" for a rectangular one, or a '
             'sketch of the polygon + extrude (e.g. type "hexagonal_prism")',
    "rectangle": '"rectangle" is a 2D sketch entity, not a solid: use a "box" (length, '
                 "width, height), or a sketch containing a rectangle and extrude it",
    "taper": '"taper" is a draft or a cone: use type "cone" (r1, r2, height) for a tapered '
             'solid, or a "draft" feature to taper existing faces',
    "blend": '"blend" could be a fillet or a loft: use type "fillet" for a rounded edge, '
             'or "loft" to blend between sections',
}
# An alias that also implies a boolean MODE ("a pocket" is an extrude that removes material).
_TYPE_ALIAS_MODE = {"pocket": "cut"}
# An alias that also pins the hole STYLE the word names.
_TYPE_ALIAS_HOLE_STYLE = {
    "counterbore": "cbore", "cbore": "cbore",
    "countersink": "csink", "csink": "csink",
    "tapped_hole": "tap",
}
# "<something>_cut" / "cut_<something>" = that shape, subtracted.
_CUT_TYPE_PREFIXES = ("cut_", "remove_", "subtract_", "negative_")
_CUT_TYPE_SUFFIXES = ("_cut", "_pocket", "_subtract", "_removal")
# A boolean OPERATION written where a feature type belongs — never a type, always a mode.
_BOOLEAN_AS_TYPE = frozenset({
    "cut", "subtract", "difference", "remove", "union", "add", "join", "fuse", "merge",
    "intersect", "intersection", "common", "combine",
})
# Suffix noise a model adds to a real type ("box3D", "cylinder_solid").
_TYPE_NOISE_SUFFIXES = ("_3d", "3d", "_solid", "_feature", "_prim", "_primitive", "_shape")


def _feature_type_vocab() -> frozenset:
    """The engine's feature types, straight from `doc_list_ops` via op_vocab — the single
    source. Raises op_vocab.OpVocabUnavailable (a clear message, not a stale list) when the
    engine cannot be reached."""
    from services.mcp import op_vocab as _ov  # noqa: PLC0415
    return frozenset(str(t) for t in _ov.feature_types() if t)


def _doc_op_vocab() -> frozenset:
    """The engine's op names, straight from `doc_list_ops` via op_vocab."""
    from services.mcp import op_vocab as _ov  # noqa: PLC0415
    return frozenset(str(o) for o in _ov.doc_ops() if o)


def _slug(word: Any) -> str:
    return str(word or "").strip().lower().replace("-", "_").replace(" ", "_")


# The keys a leading {"op":"new_part"} in add_features understands.
_NEW_PART_OP_KEYS = frozenset({"op", "type", "name", "part", "fresh", "scratch"})


def _is_new_part_op(op: Any) -> bool:
    if not isinstance(op, dict):
        return False
    return _slug(op.get("op") if op.get("op") is not None else op.get("type")) == "new_part"


def _opens_new_part(args: Any) -> bool:
    """Whether an ``add_features`` batch starts by creating the part it builds in."""
    ops = args.get("ops")
    if isinstance(ops, str):
        try:
            ops = json.loads(ops)
        except ValueError:
            return False
    if isinstance(ops, dict):
        ops = ops.get("ops")
    return isinstance(ops, list) and bool(ops) and _is_new_part_op(ops[0])


def _canon_feature_type(word: Any, vocab: frozenset) -> Optional[str]:
    """A word -> an engine feature type, or None. Pure (alias table + suffix noise)."""
    w = _slug(word)
    if not w:
        return None
    if w in vocab:
        return w
    if w in _FEATURE_TYPE_ALIASES:
        return _FEATURE_TYPE_ALIASES[w]
    for suf in _TYPE_NOISE_SUFFIXES:
        if w.endswith(suf) and len(w) > len(suf):
            base = w[: -len(suf)]
            if base in vocab:
                return base
            if base in _FEATURE_TYPE_ALIASES:
                return _FEATURE_TYPE_ALIASES[base]
    if w.endswith("s") and len(w) > 1:  # "boxes" is not a thing, but "holes" is written
        base = w[:-1]
        if base in vocab:
            return base
        if base in _FEATURE_TYPE_ALIASES:
            return _FEATURE_TYPE_ALIASES[base]
    return None


def _feature_type_error(raw: Any, vocab: frozenset) -> str:
    """The unknown-feature-type message: closest matches FIRST, then the real vocabulary."""
    import difflib  # noqa: PLC0415 — failure path only
    known = sorted(vocab)
    near = difflib.get_close_matches(_slug(raw), known, n=4, cutoff=0.4)
    head = f'add_feature: "{raw}" is not a feature type.'
    if near:
        head += " Closest: " + ", ".join(near) + "."
    return (f"{head} A feature type goes in feature.type, never in op — "
            f'{{"op":"add_feature","feature":{{"type":"box","name":"Block",'
            f'"params":{{…}}}}}}. Feature types: ' + ", ".join(known) + ".")


def _retype_feature(feat: dict, vocab: frozenset, notes: list) -> dict:
    """Map a natural type word onto an engine feature type. Identity when already canonical."""
    raw = feat.get("type")
    if isinstance(raw, str) and raw.strip() in vocab:
        return feat  # canonical — byte-identical
    if not isinstance(raw, str) or not raw.strip():
        raise ValueError(
            'add_feature: the feature has no "type". Every feature needs one, e.g. '
            '{"op":"add_feature","feature":{"type":"cylinder","name":"Shaft",'
            '"params":{"radius":10,"height":40}}}. Feature types: '
            + ", ".join(sorted(vocab)) + ".")

    word = _slug(raw)
    if word in _BOOLEAN_AS_TYPE:
        raise ValueError(
            f'add_feature: "{raw}" is a boolean OPERATION, not a feature type. Subtract by '
            f'building the SAME shape with mode:"cut" (e.g. {{"type":"cylinder","params":'
            f'{{"radius":10,"height":40}},"at":[0,0,0],"mode":"cut"}}), fuse with '
            f'mode:"boss" (the default), or combine two existing bodies with '
            f'{{"type":"boolean","params":{{"op":"cut","a":"f1","b":"f2"}}}}.')

    base, cut = word, False
    for pre in _CUT_TYPE_PREFIXES:
        if base.startswith(pre) and len(base) > len(pre):
            base, cut = base[len(pre):], True
            break
    else:
        for suf in _CUT_TYPE_SUFFIXES:
            if base.endswith(suf) and len(base) > len(suf):
                base, cut = base[: -len(suf)], True
                break

    ftype = _canon_feature_type(base, vocab)
    if ftype is None:
        if base in _AMBIGUOUS_TYPE_WORDS:
            raise ValueError(f'add_feature: type "{raw}" is ambiguous — '
                             f"{_AMBIGUOUS_TYPE_WORDS[base]}.")
        raise ValueError(_feature_type_error(raw, vocab))

    out = dict(feat)
    out["type"] = ftype
    params = dict(out["params"]) if isinstance(out.get("params"), dict) else {}
    extra = ""
    if cut or _TYPE_ALIAS_MODE.get(word) == "cut":
        if out.get("mode") is None and params.get("mode") is None:
            out["mode"] = "cut"
            extra = ' with mode:"cut"'
    style = _TYPE_ALIAS_HOLE_STYLE.get(word)
    if style and ftype == "hole" and params.get("style") is None:
        params["style"] = style
        extra += f' (style "{style}")'
    if params or isinstance(out.get("params"), dict):
        out["params"] = params
    notes.append(f'{_feat_label(feat, ftype)}: interpreted type "{raw}" as "{ftype}"{extra}')
    return out


def _normalize_feature_types(ops: Any, notes: list) -> Any:
    """Map every add_feature's `type` onto the engine vocabulary. Runs FIRST, because the
    sketch/primitive/dimension normalizers downstream all branch on the canonical type —
    a sketch spelled "profile" used to slip past the sketch normalizer entirely."""
    if not isinstance(ops, list):
        return ops
    vocab = _feature_type_vocab()
    out = []
    for op in ops:
        if (isinstance(op, dict) and op.get("op") == "add_feature"
                and isinstance(op.get("feature"), dict)):
            new = _retype_feature(op["feature"], vocab, notes)
            op = op if new is op["feature"] else {**op, "feature": new}
        out.append(op)
    return out


# The op keys that name the feature an op acts on. The canonical spelling is `id`;
# `feature_id` in particular produced the silent «delete_feature: no feature ''».
_OP_TARGET_ALIASES = ("feature_id", "featureId", "feature", "target", "target_id", "fid")
_OP_TARGET_OPS = frozenset({
    "delete_feature", "set_suppressed", "reorder_feature", "rename", "set_folder",
    "copy_feature", "edit_feature",
})


# Natural verbs for the one canonical suppression mutation.  These are deliberately
# narrow: each action fixes the value, so accepting it cannot invert a model's intent.
_SUPPRESSION_OP_ALIASES = {
    "suppress_feature": True,
    "unsuppress_feature": False,
}


def _normalize_suppression_op(op: dict, kind: str, notes: list) -> dict:
    """Normalize explicit suppression verbs and the ``suppressed`` field alias.

    The core operation is ``set_suppressed(id, value)``.  Its former ``value`` default
    is false, so passing the natural ``suppressed:true`` spelling used to report success
    while doing nothing.  Never pick between contradictory action/value spellings.
    """
    implied = _SUPPRESSION_OP_ALIASES.get(kind)
    supplied = {key: op[key] for key in ("value", "suppressed") if key in op}
    if kind == "set_suppressed":
        if "suppressed" not in supplied:
            return op
        if any(type(value) is not bool for value in supplied.values()):
            raise ValueError(
                f'set_suppressed: "value" and "suppressed" must be booleans; got '
                f'{supplied!r}. Use {{"op":"set_suppressed","id":"f1","value":true}}.')
        if "value" in supplied and supplied["value"] != supplied["suppressed"]:
            raise ValueError(
                'set_suppressed has conflicting "value" and "suppressed" values. '
                'Send one boolean intent: {"op":"set_suppressed","id":"f1","value":true}.')
        out = dict(op)
        out.pop("suppressed")
        out["value"] = supplied["suppressed"]
        notes.append(
            'set_suppressed: interpreted "suppressed" as canonical "value" — '
            'suppression state is written with value:true or value:false')
        return out

    if implied is None:
        return op
    conflicts = {key: value for key, value in supplied.items()
                 if type(value) is not bool or value != implied}
    if conflicts:
        wanted = "true" if implied else "false"
        raise ValueError(
            f'{kind} means set_suppressed value:{wanted}, but got conflicting '
            f'{conflicts!r}. Send either {{"op":"{kind}","id":"f1"}} or '
            f'{{"op":"set_suppressed","id":"f1","value":{wanted}}}.')
    out = {key: value for key, value in op.items() if key not in ("value", "suppressed")}
    out["op"] = "set_suppressed"
    out["value"] = implied
    wanted = "true" if implied else "false"
    notes.append(
        f'interpreted op:"{kind}" as {{"op":"set_suppressed","id":…,"value":{wanted}}} '
        "— set_suppressed is the canonical suppression mutation")
    return out


#: Keys whose value is a STRUCTURE. A string here is a nested encoding, never data —
#: unlike name/mode/plane, where a string is exactly what belongs.
_STRUCTURE_KEYS = frozenset({
    "feature", "features", "params", "refs", "ops", "entities", "constraints",
    "dimensions", "equations", "profile", "profiles", "sections", "targets", "bodies"})


def _decode_one_structure(v: Any) -> Any:
    """A string encoding a dict/list -> that dict/list. Anything else, unchanged.

    JSON first, then `ast.literal_eval` — the live payload was a PYTHON repr (single
    quotes, bare `None`), which json.loads cannot read. Never raises: an unparseable
    string is data as far as this is concerned, and the caller's own validation owns it.
    """
    if not isinstance(v, str):
        return v
    s = v.strip()
    if not (s[:1] in "{[" and s[-1:] in "}]"):
        return v
    try:
        return json.loads(s)
    except ValueError:
        pass
    try:
        import ast  # noqa: PLC0415 — only reached on the repr dialect
        parsed = ast.literal_eval(s)
    except (ValueError, SyntaxError, MemoryError, RecursionError):
        return v
    return parsed if isinstance(parsed, (dict, list)) else v


def _decode_embedded_structures(v: Any, notes: list, _depth: int = 0) -> Any:
    """Decode every stringified structure in the batch, at any depth."""
    if _depth > 8:
        return v
    if isinstance(v, list):
        return [_decode_embedded_structures(x, notes, _depth + 1) for x in v]
    if not isinstance(v, dict):
        return v
    out = {}
    for k, val in v.items():
        if k in _STRUCTURE_KEYS:
            decoded = _decode_one_structure(val)
            if decoded is not val:
                notes.append(
                    f'decoded "{k}" from a string into the object it encodes — a '
                    f"structure slot takes real JSON, not a quoted dict")
                val = decoded
            if k == "refs" and isinstance(val, list):
                decoded_items = [_decode_one_structure(x) for x in val]
                if decoded_items != val:
                    notes.append('decoded stringified refs[] selectors into JSON objects')
                    val = decoded_items
            elif k == "refs" and isinstance(val, dict):
                decoded_slots = {slot: _decode_one_structure(item) for slot, item in val.items()}
                if decoded_slots != val:
                    notes.append('decoded stringified refs slots into JSON selectors')
                    val = decoded_slots
        out[k] = _decode_embedded_structures(val, notes, _depth + 1)
    return out


# Ops a model invents for "change this feature's parameter". Every one of them is
# edit_feature. Deliberately EXCLUDES set_dim/set_dimension: those genuinely could
# mean the sketch op `sketch_set_dim`, and guessing between two real ops is how a
# normalizer starts building the wrong thing confidently.
_PARAM_EDIT_OPS = frozenset({
    "set_param", "set_parameter", "set_params", "set_parameters",
    "update_param", "update_parameter", "change_param", "change_parameter",
    "modify_param", "modify_parameter", "set_feature_param",
})
_PARAM_EDIT_ID_KEYS = ("id", "feature", "feature_id", "target", "name")
_PARAM_EDIT_NAME_KEYS = ("param", "parameter", "key", "field")
_PARAM_EDIT_VALUE_KEYS = ("value", "to", "new_value", "val")


def _rewrite_param_edit(el: dict, index: int, notes: list) -> dict:
    """``{"op":"set_param","feature":F,"param":P,"value":V}`` -> canonical edit_feature.

    Also accepts the batched ``"params":{...}`` form. Refuses rather than guesses when
    the target or the value is absent — a parameter edit aimed at nothing is not
    something this pass can repair.
    """
    fid = next((el[k] for k in _PARAM_EDIT_ID_KEYS
                if el.get(k) is not None), None)
    if fid is None:
        raise ValueError(
            f'ops[{index}]: op:"{el.get("op")}" names no feature to edit. A parameter '
            f'edit is {{"op":"edit_feature","id":"f1","params":{{"radius":12}}}}.')
    params = el.get("params")
    if not isinstance(params, dict):
        pname = next((el[k] for k in _PARAM_EDIT_NAME_KEYS
                      if el.get(k) is not None), None)
        val = next((el[k] for k in _PARAM_EDIT_VALUE_KEYS if k in el), _MISSING)
        if pname is None or val is _MISSING:
            raise ValueError(
                f'ops[{index}]: op:"{el.get("op")}" needs either "params":{{…}} or a '
                f'"param" name with its "value". Got keys: {sorted(el)}.')
        params = {str(pname): val}
    notes.append(
        f'interpreted op:"{el.get("op")}" as {{"op":"edit_feature","id":"{fid}",'
        f'"params":{{…}}}} — changing a feature parameter is edit_feature')
    order = [k for k in _OP_ORDER_KEYS if k in el]
    if order:
        raise ValueError(
            f'ops[{index}]: op:"{el.get("op")}" carries {order}, which place a feature in the '
            f"history and cannot ride an edit. Edit the parameter in one op and move the "
            f'feature with {{"op":"reorder_feature","id":"{fid}","before":"f3"}}.')
    return {"op": "edit_feature", "id": fid, "params": params}


#: What op_edit_feature (core/doc/session.cpp) reads beside the target id. The engine
#: refuses any other op-level key (naming the stray key and where it belongs), and refuses
#: before/after on an edit (use reorder_feature). A `type` copied out of a {"feature":{…}}
#: wrapper is accepted when it only restates what the feature is.
_EDIT_FEATURE_OP_KEYS = frozenset({"op", "id", "params", "refs", "name", "type"})
#: add_feature's feature-envelope placement keys. The engine stores them IN params, so an
#: edit that sets one beside "params" means that param. The engine refuses them beside
#: params, so this hoist is the only thing that converts them.
_EDIT_FEATURE_PARAM_KEYS = ("at", "at_offset", "axis", "axis_dir", "centered", "mode", "merge")


def _hoist_edit_feature_keys(op: dict, index: int, notes: list) -> dict:
    """Move edit_feature's op-level placement keys into ``params``.

    Live c219: ``{"op":"edit_feature","id":"f8","at":[…],"params":{"height":…}}`` applied
    the height and silently dropped the move (preflight_ops passed it too); the sub-agent
    only noticed from a face count and spent three calls finding out why. Any OTHER stray
    op-level key is refused by the engine itself.
    """
    stray = [k for k in op if k in _EDIT_FEATURE_PARAM_KEYS and k not in _EDIT_FEATURE_OP_KEYS]
    if not stray:
        return op
    params = op.get("params")
    params = dict(params) if isinstance(params, dict) else {}
    for key in stray:
        if key in params and params[key] != op[key]:
            raise ValueError(
                f'ops[{index}] edit_feature: "{key}" is given both beside and inside "params" '
                f"with different values ({op[key]!r} vs {params[key]!r}) — send it once, "
                f'inside "params".')
        params[key] = op[key]
    out = {k: v for k, v in op.items() if k not in stray}
    out["params"] = params
    notes.append(f"edit_feature {op.get('id')}: moved {stray} into params — a feature's "
                 f"placement lives in its params, and edit_feature reads only params/refs/name")
    return out



def _normalize_op_elements(ops: list, notes: list, index_map: Optional[dict] = None) -> list:
    """Give every batch element a valid `op`. Raises ValueError with a teaching message
    for an element that names neither an op nor a feature type."""
    ftypes = _feature_type_vocab()
    docops = _doc_op_vocab()
    out: list = []
    if any(isinstance(op, dict) and op.get("op") == "edit_feature"
           and "suppressed" in op for op in ops):
        _validate_batch_placeholders(ops, check_producers=False)
    shifts: dict = {}
    for i, el in enumerate(ops):
        shifts[f"${i}"] = f"${len(out)}"
        if not isinstance(el, dict):
            pair = (' A ["<name>", "<value>"] pair is not an op: the op name and its data '
                    "live in ONE object, keyed."
                    if isinstance(el, (list, tuple)) else "")
            raise ValueError(
                f"ops[{i}] is {type(el).__name__}, not an object.{pair} Every element is "
                f'either {{"op":"<op name>", …}} from the op vocabulary or a bare feature '
                f'{{"type":"box","name":"Block","params":{{"length":40,"width":30,'
                f'"height":20}}}} (read as add_feature). Got: {el!r}')
        name = el.get("op")
        if isinstance(name, str) and name.strip():
            kind = name.strip()
            # {"op":"add_feature","type":"sketch","refs":{…}} — the feature keys sit BESIDE
            # the op instead of inside a "feature" object. Unambiguous, so wrap them.
            if (kind == "add_feature" and not isinstance(el.get("feature"), dict)
                    and el.get("type") is not None):
                order = {k: el[k] for k in _OP_ORDER_KEYS if k in el}
                inner = {k: v for k, v in el.items()
                         if k != "op" and k not in _OP_ORDER_KEYS and k != "feature"}
                out.append({"op": "add_feature", "feature": inner, **order})
                notes.append('read the feature keys sitting beside op:"add_feature" as its '
                             '"feature" object — an add_feature op is '
                             '{"op":"add_feature","feature":{"type":…,"params":{…}}}')
                continue
            # A string feature that survived _decode_embedded_structures unparsed (not
            # JSON, not a Python literal, or a literal that isn't a dict — e.g. a bare
            # number or a list) must never reach a downstream `.get()` and crash with a
            # bare AttributeError the way the live 2026-07-28 run did. Every other pass
            # below only ever normalizes a DICT feature (isinstance-guarded), so a feature
            # that is still not a dict here would otherwise ride silently to the engine.
            if kind == "add_feature" and el.get("feature") is not None and not isinstance(
                    el.get("feature"), dict):
                bad = el["feature"]
                text = bad if isinstance(bad, str) else repr(bad)
                if len(text) > 80:
                    text = text[:80] + "…"
                raise ValueError(
                    f'ops[{i}]["feature"] is a {type(bad).__name__} ({text!r}), not a JSON '
                    f"object — it did not decode into one either. feature must be a JSON "
                    f'object, e.g. {{"type":"cylinder","name":"PoleBore","params":{{...}}}}')
            # {"op":"set_param","feature":"f1","param":"center","value":[700,0,300]}
            # — a parameter edit written as its own op. That IS edit_feature, and the
            # payload says so unambiguously: a feature reference plus one param and
            # its value. Live 2026-07-30 (run-13566637896867, sports_bike): the model
            # tried to move two tires it had just mis-placed and got "unknown op
            # 'set_param'. closest: set_material, set_units, set_appearance,
            # set_folder, set_rollback" — five ops that share nothing but the `set_`
            # prefix, while edit_feature (the actual answer) was never suggested,
            # because _score_match only ever sees the NAME, not the payload shape.
            if kind in _PARAM_EDIT_OPS:
                out.append(_normalize_op_target(
                    _rewrite_param_edit(el, i, notes), "edit_feature", notes))
                continue
            if kind in _SUPPRESSION_OP_ALIASES:
                normalized = _normalize_suppression_op(el, kind, notes)
                out.append(_normalize_op_target(normalized, "set_suppressed", notes))
                continue
            if kind == "set_suppressed":
                normalized = _normalize_suppression_op(el, kind, notes)
                out.append(_normalize_op_target(normalized, kind, notes))
                continue
            if kind in docops or kind == "new_part":
                normalized = _normalize_op_target(el, kind, notes)
                if kind == "set_material":
                    normalized = _normalize_set_material_op(normalized, i, notes)
                if (kind == "rename" and isinstance(normalized.get("id"), str)
                        and re.fullmatch(r"k[1-9]\d*", normalized["id"])
                        and set(normalized) <= {"op", "id", "name"}):
                    # Component ids ("k3") are minted only for assembly components; the
                    # component's name lives on the component record, which
                    # asm_edit_component edits (HERC audit: «no feature 'k56'»).
                    normalized = {**normalized, "op": "asm_edit_component"}
                    notes.append(f'ops[{i}] rename: "{normalized["id"]}" is an assembly '
                                 "component, renamed with asm_edit_component")
                if kind == "sketch_fully_define" and "sketch" not in normalized and "id" in normalized:
                    normalized = dict(normalized)
                    normalized["sketch"] = normalized.pop("id")
                    notes.append('sketch_fully_define: interpreted "id" as "sketch"')
                if kind in ("asm_edit_component", "asm_insert_component") and "transform" in normalized:
                    transform = normalized["transform"]
                    if (isinstance(transform, (list, tuple)) and len(transform) == 4
                            and all(isinstance(row, (list, tuple)) and len(row) == 4
                                    and all(_is_num(value) for value in row) for row in transform)):
                        normalized = dict(normalized)
                        normalized["transform"] = [float(value) for row in transform for value in row]
                        notes.append(f"ops[{i}] {kind}: flattened 4x4 transform row-major")
                    elif not (isinstance(transform, (list, tuple)) and len(transform) == 16
                              and all(_is_num(value) for value in transform)):
                        raise ValueError(f"ops[{i}] {kind}: transform must be 16 numbers "
                                         "or four rows of four numbers (row-major)")
                if kind == "edit_feature" and "suppressed" in normalized:
                    value = normalized["suppressed"]
                    if type(value) is not bool:
                        raise ValueError(f"ops[{i}] edit_feature: suppressed must be a boolean")
                    normalized = {k: v for k, v in normalized.items() if k != "suppressed"}
                    normalized = _hoist_edit_feature_keys(normalized, i, notes)
                    if any(k not in ("op", "id") for k in normalized):
                        out.append(normalized)
                    out.append({"op": "set_suppressed", "id": normalized.get("id"), "value": value})
                    notes.append(f"ops[{i}] edit_feature: interpreted suppressed as set_suppressed")
                else:
                    if kind == "edit_feature":
                        normalized = _hoist_edit_feature_keys(normalized, i, notes)
                    out.append(normalized)
                continue
            ftype = _canon_feature_type(kind, ftypes)
            if ftype:
                rest = {k: v for k, v in el.items() if k != "op"}
                inner = rest.pop("feature", None)
                feature = dict(inner) if isinstance(inner, dict) else rest
                feature.setdefault("type", ftype)
                out.append({"op": "add_feature", "feature": feature})
                notes.append(
                    f'interpreted op:"{kind}" as {{"op":"add_feature","feature":'
                    f'{{"type":"{ftype}",…}}}} — a feature type is not an op name')
                continue
            out.append(el)  # a genuinely unknown op: the engine names it, with closest matches
            continue
        if isinstance(el.get("feature"), dict):
            out.append({"op": "add_feature", **el})
            notes.append('read an element carrying a "feature" but no "op" as op:"add_feature"')
            continue
        if el.get("type") is not None:
            out.append({"op": "add_feature", "feature": el})
            notes.append(
                'read bare feature dict(s) in ops as {"op":"add_feature","feature":{…}} — '
                'every ops element needs an "op"')
            continue
        raise ValueError(
            f'ops[{i}] has no "op". An ops element is either {{"op":"<name>", …}} from the op '
            f'vocabulary or a bare feature {{"type":"<feature type>","name":…,"params":{{…}}}} '
            f"(read as add_feature). Got keys: {sorted(el)}.")
    if index_map is not None:
        index_map.update(shifts)
    return (_shift_batch_placeholders(out, shifts)
            if any(old != new for old, new in shifts.items()) else out)


def _batch_material_refusal(ops: list) -> Optional[dict]:
    """Check the authored indices before new_part can create a doc or shorthand expands."""
    rows = ops[0] if len(ops) == 1 and isinstance(ops[0], list) else ops
    for i, op in enumerate(rows):
        if not isinstance(op, dict) or op.get("op") != "set_material":
            continue
        # Check the tool spelling too, before it is normalized to key.
        if all(isinstance(op.get(k), (str, type(None))) for k in ("key", "material")):
            continue
        return {
            "ok": False, "code": "invalid_op", "applied": False, "detail": {"op_index": i},
            "error": (f'ops[{i}] set_material needs a registry key string (e.g. "alu_6061") '
                      'or null to clear. Custom materials require standalone set_material.'),
            "hint": ("Retry add_features without the material op, adjusting any later $N indices. "
                     "Once the solid exists, pass the original object including mass_g and color "
                     "to set_material(material=..., doc_id=...). Use body= or component= "
                     "for a single target."),
        }
    return None


def _normalize_set_material_op(op: dict, index: int, notes: list) -> dict:
    """The set_material OP reads `key` (and `id` for one body); the top-level set_material
    TOOL takes `material` (and `body`). HERC audit: agents wrote the tool's spelling inside
    add_features and got «set_material reads only key … got key 'material'»."""
    out = dict(op)
    if "key" not in out and "material" in out:
        value = out.pop("material")
        out["key"] = value
        notes.append(f"ops[{index}] set_material: interpreted material={value!r} as "
                     "key — the set_material op names its registry material in `key`")
    if "id" not in out and "body" in out:
        body = out["body"]
        if type(body) is int and body >= 1:
            body = f"b{body}"
        if isinstance(body, str) and re.fullmatch(r"b[1-9]\d*", body.strip()):
            out.pop("body")
            out["id"] = body.strip()
            notes.append(f"ops[{index}] set_material: interpreted body={op['body']!r} as "
                         f'id="{out["id"]}" — the set_material op names one body in `id`')
    return out


def _normalize_op_target(op: dict, kind: str, notes: list) -> dict:
    """`{"op":"delete_feature","feature_id":"f2"}` -> the canonical `id` key."""
    if kind == "set_rollback":
        # The rollback bar is addressed by `after` (the feature it sits after), not `id`.
        # Every other spelling used to reach the engine as an ignored key and come back
        # ok:true with no change (c259 tried after/id/feature/feature_id in turn).
        if "after" in op:
            return op
        for alias in ("id",) + _OP_TARGET_ALIASES:
            v = op.get(alias)
            if isinstance(v, str) and v.strip():
                out = {k: x for k, x in op.items() if k != alias}
                out["after"] = v.strip()
                notes.append(f'set_rollback: interpreted {alias}="{v}" as after="{v}" '
                             f"— the bar is placed with `after` (null = at the end)")
                return out
        return op
    if kind not in _OP_TARGET_OPS or op.get("id") is not None:
        return op
    # The target (and its params) nested inside a `feature` wrapper — the shape a model
    # reaches for because add_feature has one. session.cpp reads the id at OP level, so
    # this arrived as «edit_feature: no feature ''» with the id sitting right there
    # (live probe-holster-7, after preflight_ops had accepted the flat spelling).
    inner = op.get("feature")
    if isinstance(inner, dict):
        for alias in ("id",) + _OP_TARGET_ALIASES:
            v = inner.get(alias)
            if isinstance(v, str) and v.strip():
                out = dict(op)
                out["id"] = v.strip()
                rest = {k: x for k, x in inner.items() if k != alias}
                if isinstance(rest.get("params"), dict) and "params" not in out:
                    out["params"] = rest.pop("params")
                for k, x in rest.items():
                    out.setdefault(k, x)
                out.pop("feature", None)
                notes.append(
                    f'{kind}: read the target out of feature.{alias}="{v}" — this op '
                    f'addresses its feature with a top-level `id` (and `params` beside it)')
                return out

    for alias in _OP_TARGET_ALIASES:
        v = op.get(alias)
        if isinstance(v, str) and v.strip():
            out = dict(op)
            out.pop(alias, None)
            out["id"] = v.strip()
            notes.append(f'{kind}: interpreted {alias}="{v}" as id="{v}" '
                         f"— the op addresses its feature with `id`")
            return out
    if kind == "rename":
        # {"op":"rename","name":"aa_battery_cassette"} with no target is a model naming the
        # PART (live c245 and c247 batch heads); session.cpp only answers «rename: no feature».
        raise ValueError(
            f'rename renames a FEATURE by id: {{"op":"rename","id":"f1","name":'
            f'"{op.get("name") or "NewName"}"}} (feature ids come from get_part(summary=true) '
            f"or an earlier add_features reply; on an assembly, a component id such as "
            f'"k3" renames that component). '
            f"This one names no feature, so nothing was applied. add_features has no op "
            f"that renames the open part/document: its name is set when it is created — "
            f'new_part(name="…"), or a leading {{"op":"new_part","name":"…"}} in a batch '
            f'that has no doc yet — and save_part(path="<name>.step+") writes the file '
            f"under the name you want. An already-saved .step+ can be copied under a new "
            f"display name with relocate_native_files.")
    return op


# ---------------------------------------------------------------------------
# FLAT FACE-POCKET expander (model-robustness).
#
# The shape a model writes when it wants a milled pocket in a face is flat:
#   {"op":"pocket","name":"DevicePocket","face":"top","shape":"rect",
#    "width":51.6,"height":22.5,"depth":72,"center":[0,0],"corner_radius":4}
# (live copilot run, 2026-07-28). `pocket` used to alias straight onto the `extrude`
# feature type, which then died on «refs.profile: required for extrude» — the flat spec
# names a profile in words but never builds one. It is nevertheless fully determined: a
# rectangle (or circle) of that size, centred at [u,v] on the named face, extruded `depth`
# as a cut. So it expands here into the canonical pair the engine wants, and the rewrite is
# echoed so the model learns the form.
_FACE_POCKET_OPS = frozenset({"pocket", "cut"})
_FACE_POCKET_SIDES = frozenset({"top", "bottom", "front", "back", "left", "right"})
_POCKET_RECT_SHAPES = frozenset({"rect", "rectangle", "rectangular", "slot", "square", "box"})
_POCKET_ROUND_SHAPES = frozenset({"circle", "circular", "round", "bore", "hole", "disc", "disk"})
_POCKET_DEPTH_KEYS = ("depth", "distance", "height_of_cut", "cut_depth")
_POCKET_CENTER_KEYS = ("center", "centre", "at", "position", "location", "origin")


def _pocket_num(el: dict, *keys) -> Optional[float]:
    """The first numeric among `keys`, reading a {"value":N} dimension wrapper too."""
    for k in keys:
        v = el.get(k)
        if isinstance(v, dict):
            v = v.get("value")
        if _is_num(v):
            return float(v)
    return None


def _pocket_face_side(v: Any) -> Optional[str]:
    """The face word a flat pocket names ("top", "the top face", {"side":"top"})."""
    if isinstance(v, dict):
        v = v.get("side") or v.get("face")
    q = _face_phrase_query(v)
    if q is not None:
        return q["side"]
    if isinstance(v, str):
        w = _slug(v)
        if w in _FACE_POCKET_SIDES:
            return w
    return None


def _pocket_center(el: dict) -> list:
    for k in _POCKET_CENTER_KEYS:
        v = el.get(k)
        if isinstance(v, (list, tuple)) and len(v) >= 2 and all(_is_num(x) for x in v[:2]):
            return [float(v[0]), float(v[1])]
    u, w = _pocket_num(el, "u", "cx", "x"), _pocket_num(el, "v", "cy", "y")
    if u is not None or w is not None:
        return [u or 0.0, w or 0.0]
    return [0.0, 0.0]  # the face CENTRE, matching the hole `positions` convention


def _face_pocket_entity(el: dict, kind: str, label: str, notes: list) -> dict:
    """The one sketch entity a flat pocket spec names. Raises a teaching ValueError for a
    shape word the sketch vocabulary has no profile for."""
    center = _pocket_center(el)
    raw = el.get("shape") or el.get("profile_shape") or el.get("cross_section")
    word = _slug(raw) if isinstance(raw, str) else ""
    w = _pocket_num(el, "width", "w", "size_x", "length_x")
    h = _pocket_num(el, "height", "h", "size_y", "length_y")
    dia = _pocket_num(el, "diameter", "dia", "d")
    rad = _pocket_num(el, "radius", "r")
    if not word:
        word = "rect" if (w is not None and h is not None) else "circle"
    if word in _POCKET_RECT_SHAPES:
        if w is None or h is None:
            raise ValueError(
                f'{kind} "{label}": shape "{raw or word}" needs a numeric width and height '
                f"(mm) on the face. Got width={w!r}, height={h!r}.")
        ent = {"type": "rectangle", "center": center, "width": w, "height": h}
        cr = _pocket_num(el, "corner_radius", "fillet_radius", "corner_r")
        if cr:
            # There is no rounded-rectangle sketch entity (line/arc/circle/spline only —
            # core/doc/sketch_geom.cpp), and rounding the corners after the fact means
            # picking the pocket's four vertical edges, which is geometry selection, not a
            # rewrite of what was written. So the radius is dropped, loudly.
            notes.append(
                f'{label}: dropped corner_radius={cr} — the sketch vocabulary has no '
                f"rounded-rectangle entity, so the pocket is sharp-cornered. Round it with a "
                f'separate {{"op":"add_feature","feature":{{"type":"fillet","refs":'
                f'{{"edges":[…the pocket\'s 4 vertical edges…]}},"params":{{"radius":{cr}}}}}}} '
                f"after this cut")
        return ent
    if word in _POCKET_ROUND_SHAPES:
        r = rad if rad is not None else (dia / 2.0 if dia is not None else None)
        if r is None and w is not None:
            r = w / 2.0
        if r is None:
            raise ValueError(
                f'{kind} "{label}": shape "{raw or word}" needs a numeric diameter or radius '
                f"(mm).")
        if rad is None and dia is not None:
            notes.append(f'{label}: read diameter={dia} as radius={r} — a sketch circle '
                         f"carries its RADIUS")
        return {"type": "circle", "center": center, "radius": r}
    raise ValueError(
        f'{kind} "{label}": shape "{raw}" is not a pocket profile. Use shape:"rect" '
        f'(rect|rectangle|slot, with width+height) or shape:"circle" (circle|round|bore, '
        f"with diameter or radius) — or write the profile yourself as a sketch feature and "
        f'extrude it with mode:"cut".')


def _pocket_footprint(ent: dict) -> tuple:
    """The entity's axis-aligned [u0,u1,v0,v1] extent on the face."""
    cu, cv = ent["center"]
    if ent["type"] == "rectangle":
        hu, hv = ent["width"] / 2.0, ent["height"] / 2.0
    else:
        hu = hv = ent["radius"]
    return (cu - hu, cu + hu, cv - hv, cv + hv)


def _face_pocket_pair(el: dict, kind: str, notes: list, prior: list) -> Optional[list]:
    """The flat face-pocket spec -> [sketch, extrude-cut], or None when `el` is not one.

    Deliberately conservative for `cut`: a bare {"op":"cut","a":…,"b":…} is a BOOLEAN and
    must keep going down its own path, so the flat spec has to be unmistakably present —
    a named planar face AND a numeric depth AND a profile size.
    """
    side = _pocket_face_side(el.get("face") if el.get("face") is not None else el.get("on"))
    depth = _pocket_num(el, *_POCKET_DEPTH_KEYS)
    if side is None or depth is None:
        return None
    has_size = any(_pocket_num(el, k) is not None for k in (
        "width", "w", "height", "h", "diameter", "dia", "d", "radius", "r"))
    if not has_size and not isinstance(el.get("shape"), str):
        return None
    name = el.get("name") if isinstance(el.get("name"), str) and el["name"].strip() else None
    name = (name or "Pocket").strip()
    label = name
    if kind == "cut":
        notes.append(f'{label}: read op:"cut" carrying a face/shape/depth spec as a POCKET '
                     f'— "cut" is not an op; removing material is an extrude with '
                     f'params.mode:"cut"')
    ent = _face_pocket_entity(el, kind, label, notes)
    sk_name = f"{name}Profile"
    # A second pocket whose profile sits INSIDE one this batch already cut into the same
    # face is a deeper STEP, and its depth is measured from that pocket's floor — cutting
    # only `depth` from the outer face plane would sweep pure void and the engine would
    # reject the whole batch with "extrude cut removed no material". The live batch is
    # exactly this: a 72-deep pocket in an 80 block, then a 14x10 slot 8 deep in the same
    # place, i.e. straight through the 8 mm floor left behind.
    u0, u1, v0, v1 = _pocket_footprint(ent)
    total, over = depth, None
    for p in prior:
        if (p["side"] == side and p["u0"] - 1e-9 <= u0 and u1 <= p["u1"] + 1e-9
                and p["v0"] - 1e-9 <= v0 and v1 <= p["v1"] + 1e-9):
            total, over = p["depth"] + depth, p
    if over is not None:
        notes.append(
            f'{label}: its profile sits inside "{over["name"]}", already cut {over["depth"]} '
            f'deep into the same {side} face, so depth={depth} is measured from THAT floor — '
            f"the extrude cuts {total} from the {side} face plane. A cut sketched on the "
            f"outer face but swept only through the void above an existing pocket removes "
            f"nothing and the engine rejects it")
    prior.append({"side": side, "u0": u0, "u1": u1, "v0": v0, "v1": v1,
                  "depth": total, "name": name})
    sketch = {"op": "add_feature", "feature": {
        "type": "sketch", "name": sk_name,
        "refs": {"plane": {"of": "face", "side": side}},
        "params": {"entities": [ent], "constraints": []}}}
    extrude = {"op": "add_feature", "feature": {
        "type": "extrude", "name": name,
        "refs": {"profile": [{"kind": "region", "sketch": sk_name, "hint_index": 0}]},
        "params": {"mode": "cut", "depth": total}}}
    shape_word = "rectangle" if ent["type"] == "rectangle" else "circle"
    notes.append(
        f'{label}: expanded the flat {kind} spec into the canonical pair — a sketch '
        f'"{sk_name}" on refs.plane={{"of":"face","side":"{side}"}} carrying the {shape_word}, '
        f'then {{"type":"extrude","params":{{"mode":"cut","depth":{total}}},'
        f'"refs":{{"profile":[{{"kind":"region","sketch":"{sk_name}"}}]}}}}. A pocket is '
        f"always those two features; center=[u,v] is FACE-LOCAL and [0,0] is the face centre")
    return [sketch, extrude]


def _shift_batch_placeholders(v: Any, table: dict) -> Any:
    """Renumber "$N" same-batch placeholders after ops were inserted ahead of them."""
    if isinstance(v, str):
        match = re.fullmatch(r"(\$\d+)((?:#\d+)?(?:\.[A-Za-z0-9_]+)?)", v.strip())
        return table.get(match[1], match[1]) + match[2] if match else v
    if isinstance(v, list):
        return [_shift_batch_placeholders(x, table) for x in v]
    if isinstance(v, dict):
        return {k: _shift_batch_placeholders(x, table) for k, x in v.items()}
    return v


def _append_sketch_auto_define(ops: list, *, auto_define: bool = True,
                               doc_id: Optional[str] = None,
                               notes: Optional[list] = None,
                               index_map: Optional[dict] = None) -> list:
    """Finish sketch-authoring runs in the same transaction, after explicit intent ops.

    Flush before the next feature consumes the sketch, not before caller-authored
    relations/dimensions. Renumber every downstream placeholder when inserting ops.
    Feature params retain auto_define:false so later sketch_add_entity batches respect it.
    """
    policies: dict[str, bool] = {}
    if auto_define and doc_id and any(
            isinstance(op, dict) and op.get("op") == "sketch_add_entity"
            and not str(op.get("sketch", "")).startswith("$") for op in ops):
        tree = cb.call("doc_tree", {"doc_id": doc_id}).get("tree") or {}
        policies.update({feature["id"]: (feature.get("params") or {}).get("auto_define") is not False
                         for feature in tree.get("features") or []
                         if isinstance(feature, dict) and feature.get("type") == "sketch"})
    pending: dict[str, bool] = {}
    out: list = []
    shifts: dict[str, str] = {}
    additions = 0

    def flush() -> None:
        nonlocal additions
        for sketch, enabled in pending.items():
            if enabled:
                # Exact: a rounding nobody asked for moves the authored geometry (19.05
                # became 19, and the mating part then overlapped by 0.05 mm).
                out.append({"op": "sketch_fully_define", "sketch": sketch, "round": False})
                additions += 1
        pending.clear()

    for index, original in enumerate(ops):
        if not isinstance(original, dict):
            flush()
            shifts[f"${index}"] = f"${len(out)}"
            out.append(original)
            continue
        op = {key: value for key, value in original.items() if key != "auto_define"}
        kind = op.get("op", "")
        if not kind.startswith("sketch_"):
            flush()
        shifts[f"${index}"] = f"${len(out)}"
        out.append(op)
        feature = op.get("feature") or {}
        if kind == "add_feature" and feature.get("type") == "sketch":
            sketch = f"${index}"
            enabled = (auto_define and original.get("auto_define") is not False
                       and feature.get("auto_define") is not False
                       and (feature.get("params") or {}).get("auto_define") is not False)
            policies[sketch] = enabled
            pending[sketch] = enabled
        elif kind == "sketch_add_entity":
            sketch = op.get("sketch")
            if isinstance(sketch, str):
                enabled = (auto_define and policies.get(sketch, True)
                           and original.get("auto_define") is not False)
                pending[sketch] = pending.get(sketch, True) and enabled
        elif kind == "sketch_fully_define":
            pending.pop(op.get("sketch"), None)
    flush()
    if additions and notes is not None:
        notes.append(_Assumption(
            f"appended sketch_fully_define for {additions} sketch-authoring run(s) in this same "
            "revision: it adds relations, then dimensions MEASURED from your coordinates (exact "
            "values, so the geometry stays where you put it) and tags every constraint it mints auto:true — confirm or "
            "retune the critical ones with sketch_set_dim. Override: add your own "
            "sketch_fully_define op (it rounds rough values, e.g. 39.98 -> 40), or pass "
            "auto_define:false to leave the sketch un-defined"))
    if index_map is not None:
        index_map.update(shifts)
    return _shift_batch_placeholders(out, shifts)


def _authored_batch_id_map(id_map: dict, index_map: dict) -> dict:
    """Keep caller op handles stable; automatic definition ops are implementation details."""
    original = {final: authored for authored, final in index_map.items()}
    out = {}
    for key, value in id_map.items():
        base, marker, suffix = key.partition("#")
        if base in original:
            out[original[base] + marker + suffix] = value
    return out


def _expand_face_pockets(ops: Any, notes: list) -> Any:
    """Expand every flat face-pocket element. Runs FIRST — ahead of _normalize_op_elements,
    which would otherwise alias op:"pocket" onto a bare, profile-less extrude."""
    if not isinstance(ops, list) or not any(
            isinstance(el, dict) and _slug(el.get("op")) in _FACE_POCKET_OPS for el in ops):
        return ops
    out: list = []
    shift: dict = {}
    changed = False
    prior: list = []
    for i, el in enumerate(ops):
        pair = None
        if isinstance(el, dict):
            kind = _slug(el.get("op"))
            if kind in _FACE_POCKET_OPS:
                pair = _face_pocket_pair(el, kind, notes, prior)
        if pair is None:
            shift[f"${i}"] = f"${len(out)}"
            out.append(el)
            continue
        changed = True
        shift[f"${i}"] = f"${len(out) + 1}"  # the pocket IS the extrude, not its sketch
        out.extend(pair)
    if not changed:
        return ops
    if any(k != v for k, v in shift.items()):
        out = [_shift_batch_placeholders(o, shift) for o in out]
    return out


# ---------------------------------------------------------------------------
# EXTRUDED-POLYGON sugar. The primitive vocabulary has box/cylinder/cone/sphere but no
# prism, so a model that wants a hexagonal slab writes the compound it wishes existed:
# {"type":"polygon_extrude","params":{"sides":6,"radius":30,"height":20}} (live run
# 2026-07-28, five stacked levels, rejected on the first op). The intent is complete and
# unambiguous — sides, size and height are all there — and a prism IS a polygon sketch
# plus an extrude, so build that pair instead of teaching the model to type it out.
_POLY_SIDE_WORDS = {"triangle": 3, "triangular": 3, "square": 4, "pentagon": 5,
                    "pentagonal": 5, "hexagon": 6, "hexagonal": 6, "hex": 6,
                    "heptagon": 7, "octagon": 8, "octagonal": 8, "nonagon": 9,
                    "decagon": 10}
_PRISM_TOKENS = ("extrude", "extrusion", "extruded", "prism", "prismatic")
_PRISM_SIDE_KEYS = ("sides", "n_sides", "num_sides", "side_count", "edges", "n")
_PRISM_HEIGHT_KEYS = ("height", "depth", "thickness", "length", "extent", "h")


def _prism_spec(ftype: str) -> Optional[int]:
    """Sides implied by a compound feature-type word, or 0 when it says "polygon" without
    naming a shape. None when the word is not an extruded-polygon request at all."""
    parts = set(_slug(ftype).split("_"))
    if not (parts & set(_PRISM_TOKENS)):
        return None
    for word in parts:
        if word in _POLY_SIDE_WORDS:
            return _POLY_SIDE_WORDS[word]
    if parts & {"polygon", "ngon", "poly"}:
        return 0
    return None


def _prism_pair(feat: dict, notes: list) -> Optional[list]:
    """[sketch, extrude] for an extruded-polygon feature, or None when `feat` is not one."""
    implied = _prism_spec(feat.get("type"))
    if implied is None:
        return None
    params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
    name = feat.get("name") if isinstance(feat.get("name"), str) and feat["name"] else "Prism"
    sides = next((int(n) for k in _PRISM_SIDE_KEYS
                  if (n := _plain_num(params.get(k))) is not None), implied or 0)
    radius = _plain_num(params.get("radius") if params.get("radius") is not None
                        else params.get("circumradius") or params.get("r"))
    if radius is None:
        dia = _plain_num(params.get("diameter") or params.get("d")
                         or params.get("across_corners"))
        if dia is not None:
            radius = dia / 2.0
    if radius is None and sides >= 3:
        # Across-flats/apothem is the inscribed radius: circumradius = a / cos(pi/n).
        flats = _plain_num(params.get("across_flats") or params.get("apothem")
                           or params.get("width"))
        if flats is not None:
            apothem = flats / 2.0 if params.get("apothem") is None else flats
            radius = apothem / math.cos(math.pi / sides)
    height = next((_plain_num(params[k]) for k in _PRISM_HEIGHT_KEYS
                   if _plain_num(params.get(k)) is not None), None)
    if sides < 3 or radius is None or height is None:
        raise ValueError(
            f'"{feat.get("type")}" is an extruded polygon, which this kernel builds as a '
            f"polygon SKETCH plus an extrude — but the spec is incomplete: got sides="
            f"{sides or None}, radius={radius}, height={height}. Give all three (radius "
            f"is to a CORNER; across_flats works too), or write the two features yourself.")
    center = _xy(params.get("center") or params.get("at") or [0, 0])
    plane = params.get("plane") or (feat.get("refs") or {}).get("plane") or "top"
    sk_name = f"{name}Profile"
    sketch = {"op": "add_feature", "feature": {
        "type": "sketch", "name": sk_name,
        "params": {"plane": plane, "entities": [
            {"type": "polygon", "sides": sides, "center": center,
             "radius": _clean_num(radius)}]}}}
    extrude = {"op": "add_feature", "feature": {
        "type": "extrude", "name": name,
        "refs": {"profile": [{"kind": "region", "sketch": sk_name, "hint_index": 0}]},
        "params": {"mode": params.get("mode") or "boss", "depth": _clean_num(height)}}}
    notes.append(
        f'{name}: expanded "{feat.get("type")}" into the canonical pair — a '
        f"{sides}-sided polygon sketch \"{sk_name}\" of radius {_clean_num(radius)} on "
        f"{plane}, then an extrude of depth {_clean_num(height)} through "
        f'refs.profile=[{{"kind":"region","sketch":"{sk_name}"}}]. There is no prism '
        f"primitive: every extruded profile is those two features")
    return [sketch, extrude]


def _expand_prisms(ops: Any, notes: list) -> Any:
    """Expand every extruded-polygon feature into its sketch+extrude pair."""
    if not isinstance(ops, list) or not any(
            isinstance(el, dict) and isinstance(el.get("feature"), dict)
            and _prism_spec((el["feature"] or {}).get("type")) is not None for el in ops):
        return ops
    out: list = []
    shift: dict = {}
    for i, el in enumerate(ops):
        pair = None
        if isinstance(el, dict) and isinstance(el.get("feature"), dict):
            pair = _prism_pair(el["feature"], notes)
        if pair is None:
            shift[f"${i}"] = f"${len(out)}"
            out.append(el)
            continue
        shift[f"${i}"] = f"${len(out) + 1}"  # the prism IS the extrude, not its sketch
        out.extend(pair)
    if any(k != v for k, v in shift.items()):
        out = [_shift_batch_placeholders(o, shift) for o in out]
    return out


# ---------------------------------------------------------------------------
# VALIDATION-MISS normalizer (model-robustness).
#
# These are the schema requirements a model reliably forgets, every one of them
# recovered from a real rejected batch in the run ledgers:
#   hole      params.style + params.end are REQUIRED and their vocabulary is
#             simple|tap|cbore|csink / through_all|blind (core/doc/document.cpp) — the
#             model writes "counterbore"/"through", or omits them entirely; it also omits
#             refs.face, which the compiler needs to know WHICH face to drill.
#   sketch    refs.plane must be a RESERVED DATUM, not "XZ" (handled in the sketch pass).
#   boolean   params.op must be fuse|cut|common with operands a/b, not
#             params.operation:"union" + params.targets:[…].
#   extrude/  params.mode is required, and the profile is a refs.region selector, not a
#   revolve   params.sketch name / an inline polyline.
#   any       at/axis/origin take a plain [x,y,z]; only SIZES take {"value":N,"expr":…}.
# Each rewrite is echoed in `interpreted`; anything genuinely ambiguous raises a teaching
# ValueError instead of guessing.
_HOLE_STYLES = frozenset({"simple", "tap", "cbore", "csink"})
_HOLE_STYLE_WORDS = {
    "simple": "simple", "plain": "simple", "straight": "simple", "drilled": "simple",
    "clearance": "simple", "standard": "simple", "normal": "simple", "none": "simple",
    "cbore": "cbore", "counterbore": "cbore", "c_bore": "cbore", "counter_bore": "cbore",
    "counterbored": "cbore", "socket": "cbore", "spotface": "cbore",
    "csink": "csink", "countersink": "csink", "c_sink": "csink", "counter_sink": "csink",
    "countersunk": "csink", "csk": "csink", "flathead": "csink", "chamfered": "csink",
    "tap": "tap", "tapped": "tap", "threaded": "tap", "thread": "tap",
}
_HOLE_ENDS = frozenset({"through_all", "blind"})
_HOLE_END_WORDS = {
    "through_all": "through_all", "through": "through_all", "thru": "through_all",
    "throughall": "through_all", "through_hole": "through_all", "all": "through_all",
    "full": "through_all", "fully": "through_all", "open": "through_all",
    "blind": "blind", "to_depth": "blind", "depth": "blind", "partial": "blind",
    "closed": "blind", "stopped": "blind",
}
_HOLE_STYLE_KEYS = ("style", "hole_style", "hole_type")
_HOLE_END_KEYS = ("end", "end_condition", "termination", "depth_type", "end_type")
_HOLE_DIR_KEYS = ("direction", "dir", "normal", "drill_direction")
_HOLE_AT_KEYS = ("origin", "position", "location", "at", "center", "centre")
# World side words, one per signed axis — the engine's own `side` vocabulary (picks.cpp:
# top=+Z bottom=-Z right=+X left=-X back=+Y front=-Y). Keyed (axis index, sign) of the
# face's OUTWARD normal.
_SIDE_OF_OUTWARD_NORMAL = {(0, 1): "right", (0, -1): "left", (1, 1): "back",
                           (1, -1): "front", (2, 1): "top", (2, -1): "bottom"}


def _vec3(v: Any) -> Optional[list]:
    if isinstance(v, list) and len(v) == 3 and all(_is_num(x) for x in v):
        return [float(x) for x in v]
    return None


def _vec3_list(v: Any) -> Optional[list]:
    """One [x,y,z] or a non-empty list of them -> a list of float triples; else None."""
    one = _vec3(v)
    if one is not None:
        return [one]
    if isinstance(v, list) and v:
        pts = [_vec3(p) for p in v]
        if all(p is not None for p in pts):
            return pts
    return None


def _hole_entry_side(key: str, v: Any, label: str) -> str:
    """The `side` word of the face a hole's drill direction enters through. SIGNED.

    `normal` is the entry face's outward normal ([0,0,1] = the top face). `direction`,
    `dir` and `drill_direction` are the way the drill TRAVELS, so the bore enters through
    the face whose outward normal points the other way ([0,0,-1], drilling down, enters
    the top face; [0,0,1] enters through the bottom). The old reading dropped the sign
    and drilled through the top whichever way the model pointed. A vector that is not
    exactly along ±X/±Y/±Z, or an unsigned axis word, names no single face: refused.
    """
    vec = _vec3(v)
    if vec is None and isinstance(v, str):
        m = re.fullmatch(r"\s*([+-])\s*([xyz])\s*", v.lower())
        if m:
            vec = [0.0, 0.0, 0.0]
            vec["xyz".index(m.group(2))] = 1.0 if m.group(1) == "+" else -1.0
    nonzero = [i for i, c in enumerate(vec) if c != 0] if vec is not None else []
    if len(nonzero) != 1:
        raise ValueError(
            f'hole "{label}": params.{key} {_compact(v)} does not name one entry face — a '
            f"drill direction must be a signed axis ([0,0,-1] or \"-z\": ±X/±Y/±Z, nothing "
            f"oblique, no bare axis word without a sign). Name the face directly instead: "
            f'refs.face={{"of":"face","side":"top"}} (top|bottom|left|right|front|back).')
    axis, sign = nonzero[0], (1 if vec[nonzero[0]] > 0 else -1)
    return _SIDE_OF_OUTWARD_NORMAL[(axis, sign if key == "normal" else -sign)]


def _normalize_hole_feature(feat: dict, notes: list) -> dict:
    """style/end defaults + synonyms, and the face the bore is entered through."""
    out, params, peek, consume = _split_two_levels(feat)
    label = _feat_label(feat, "hole")
    changed = False

    style_raw = _MISSING
    for k in _HOLE_STYLE_KEYS:
        v = consume(k)
        if style_raw is _MISSING and v is not _MISSING and v is not None:
            style_raw = v
    end_raw = _MISSING
    for k in _HOLE_END_KEYS:
        v = consume(k)
        if end_raw is _MISSING and v is not _MISSING and v is not None:
            end_raw = v

    # "depth":"through" — an END CONDITION written into the depth slot. The engine reads
    # `depth` as a number, so leaving it there is a hard parse failure later. It arrives
    # BARE and dim-WRAPPED ({"depth":{"value":"through_all"}}, live run 2026-07-28): the
    # model wraps every size the same way, and validate.cpp then rejects the whole batch
    # with "params.depth.value: missing or non-numeric" — a units complaint about
    # something that was never a number. `through_all` IS the engine's through-hole
    # representation (document.cpp:5459 sizes it as 1.1x the body diagonal), so it needs
    # no depth at all once it is read as the end condition.
    depth_v = peek("depth")
    depth_word = depth_v if isinstance(depth_v, str) else (
        depth_v.get("value") if _is_dim_object(depth_v) else None)
    if isinstance(depth_word, str) and _slug(depth_word) in _HOLE_END_WORDS:
        if end_raw is _MISSING:
            end_raw = depth_word
        consume("depth")
        changed = True
        wrapped = "" if depth_v is depth_word else " (wrapped as a dimension object)"
        notes.append(f'{label}: read depth="{depth_word}"{wrapped} as the end condition, not '
                     f'a distance — a hole takes end:"through_all"|"blind" plus a numeric '
                     f"depth when blind")
    elif isinstance(depth_word, str):
        # Neither a distance nor an end word, and _normalize_feature_dims already had its
        # go at "15mm". Bounce it HERE with the vocabulary — left alone it reaches
        # validate.cpp as "params.depth.value: missing or non-numeric", which reads as a
        # units problem for something that was never a number.
        raise ValueError(
            f'hole "{label}": params.depth "{depth_word}" is neither a distance in mm nor an '
            f"end condition. Give a number for a blind hole (depth:15), or "
            f'end:"through_all" to drill straight through.')

    style = None
    if style_raw is not _MISSING:
        w = _slug(style_raw)
        if w in _HOLE_STYLE_WORDS:
            style = _HOLE_STYLE_WORDS[w]
            if style != str(style_raw).strip():
                changed = True
                notes.append(f'{label}: interpreted style "{style_raw}" as "{style}" '
                             f"— hole styles are simple|tap|cbore|csink")
        elif w in _HOLE_END_WORDS and end_raw is _MISSING:
            end_raw = style_raw
            changed = True
            notes.append(f'{label}: "{style_raw}" is an END condition, not a style — moved to '
                         f"end; style defaulted to simple")
        else:
            raise ValueError(
                f'hole "{label}": style "{style_raw}" is not a hole style. Use simple (a plain '
                f'bore), tap (tapped), cbore (counterbored) or csink (countersunk).')
    if style is None:
        if peek("cbore_d") is not _MISSING or peek("cbore_depth") is not _MISSING:
            style = "cbore"
        elif peek("csink_d") is not _MISSING or peek("csink_angle") is not _MISSING:
            style = "csink"
        elif peek("tap") is not _MISSING or peek("thread") is not _MISSING:
            style = "tap"
        else:
            style = "simple"
        changed = True
        notes.append(f'{label}: params.style is required for a hole — defaulted to "{style}" '
                     f"(simple|tap|cbore|csink)")

    end = None
    if end_raw is not _MISSING:
        w = _slug(end_raw)
        if w in _HOLE_END_WORDS:
            end = _HOLE_END_WORDS[w]
            if end != str(end_raw).strip():
                changed = True
                notes.append(f'{label}: interpreted end "{end_raw}" as "{end}" — a hole ends '
                             f'"through_all" or "blind"')
        else:
            raise ValueError(
                f'hole "{label}": end "{end_raw}" is not an end condition. Use '
                f'end:"through_all" (drill straight through) or end:"blind" with a numeric '
                f"params.depth.")
    if end is None:
        raise ValueError(
            f'hole "{label}": params.end is required. Use end:"through_all" to drill '
            f'straight through, or end:"blind" with a numeric params.depth (mm).')
    if end == "blind" and not (_is_num(peek("depth")) or _is_dim_object(peek("depth"))):
        raise ValueError(
            f'hole "{label}": end:"blind" needs a numeric params.depth (mm). Give the depth, '
            f'or use end:"through_all" to drill through.')

    params["style"] = style
    params["end"] = end

    # A drill DIRECTION names the entry face: that is a rewrite of what the model wrote, so
    # it belongs here. A hole with no face at all is REFUSED, not given the top face — see
    # _require_hole_face.
    refs = dict(out.get("refs") or {})
    side = None
    side_key = None
    for k in _HOLE_DIR_KEYS:
        v = consume(k)
        if v is not _MISSING and v is not None and side is None:
            side = _hole_entry_side(k, v, label)
            side_key = (k, v)
            changed = True
    if side and refs.get("face"):
        notes.append(f'{label}: params.{side_key[0]} {_compact(side_key[1])} was not used — '
                     f"the entry face is already named by refs.face")
    elif side:
        refs["face"] = {"of": "face", "side": side}
        changed = True
        how = ("is the entry face's outward normal" if side_key[0] == "normal"
               else "is the direction the drill travels, so it enters through the face "
                    "whose outward normal points the other way")
        notes.append(_Assumption(
            f'{label}: read params.{side_key[0]} {_compact(side_key[1])} — {how} — as the '
            f'{side} face (refs.face={{"of":"face","side":"{side}"}}). To drill through '
            f"another face, name it in refs.face"))

    # A WORLD [x,y,z] (or a list of them) where the placement belongs. It is NOT a face-local
    # [u,v]: positions are measured from the face's outer-boundary centroid along u = world
    # +X projected, v = n×u (document.cpp hole_face_frame), so copying [x,y] across drilled
    # the wrong spot on any off-centre face and dropped z on a side face. world_points
    # carries the points as given: each names a point on the bore AXIS, which the engine
    # projects along the face normal onto refs.face (refusing one whose axis misses it).
    wp_now = peek("world_points")
    if (not refs.get("positions") and not refs.get("points")
            and (wp_now is _MISSING or wp_now is None)):
        placed = peek("positions")
        if placed is not _MISSING and placed is not None:
            pts = _vec3_list(placed)
            if pts is not None:
                consume("positions")
                params["world_points"] = pts
                changed = True
                notes.append(f"{label}: positions={placed} are [x,y,z] WORLD points, not "
                             f"face-local [u,v] pairs — sent as params.world_points={pts}; the "
                             f"engine projects each along refs.face's normal onto that face "
                             f"(a point on the bore axis)")
        else:
            for k in _HOLE_AT_KEYS:
                pts = _vec3_list(peek(k))
                if pts is None:
                    continue
                consume(k)
                changed = True
                params["world_points"] = pts
                notes.append(f"{label}: read {k}={pts if len(pts) > 1 else pts[0]} as a WORLD "
                             f"point on the bore axis — params.world_points={pts}; the engine "
                             f"projects it along refs.face's normal onto that face. Face-local "
                             f"positions [[u,v]] are measured from the face centre, not the "
                             f"world origin")
                break

    if not changed:
        return feat
    out["params"] = params
    out["refs"] = refs
    return out


def _normalize_bolt_circle_feature(feat: dict, notes: list) -> dict:
    """A WORLD [x,y,z] ring centre -> params.world_center.

    The engine centres the ring on the face centre and reads no other centre key, so a
    `center:[x,y,z]` used to be ignored and the ring landed on the face centre. Same
    projection rule as hole world_points (document.cpp): a point on the ring's axis,
    projected along refs.face's normal.
    """
    out, params, peek, consume = _split_two_levels(feat)
    wc = peek("world_center")
    if wc is not _MISSING and wc is not None:
        return feat
    for k in _HOLE_AT_KEYS:
        vec = _vec3(peek(k))
        if vec is None:
            continue
        consume(k)
        params["world_center"] = vec
        notes.append(f'{_feat_label(feat, "bolt_circle")}: read {k}={vec} as the ring centre '
                     f"WORLD point — params.world_center={vec}; the engine projects it along "
                     f"refs.face's normal onto that face")
        out["params"] = params
        return out
    return feat


_BOOLEAN_OP_WORDS = {
    "fuse": "fuse", "union": "fuse", "add": "fuse", "join": "fuse", "merge": "fuse",
    "combine": "fuse", "weld": "fuse", "boss": "fuse", "plus": "fuse",
    "cut": "cut", "subtract": "cut", "difference": "cut", "remove": "cut", "minus": "cut",
    "common": "common", "intersect": "common", "intersection": "common",
}
_BOOLEAN_OP_KEYS = ("op", "operation", "boolean", "mode", "action", "kind")
_BOOLEAN_OPERAND_KEYS = ("targets", "bodies", "operands", "inputs", "features", "tools")
# The SINGULAR operand pair. `{"op":"boolean","target":"body","tool":"boss","kind":"union"}`
# is the flat op a model writes for a boolean (live run 2026-07-27) and it died on «needs
# its two operands» because only the plural LIST spellings above were read. target = the
# body that is kept (params.a), tool = the body applied to it (params.b) — the roles are
# named, so there is nothing to guess.
_BOOLEAN_TARGET_KEYS = ("target", "targets", "base", "target_body", "base_body")
_BOOLEAN_TOOL_KEYS = ("tool", "tools", "tool_body", "cutter")


def _operand_name(v: Any) -> Optional[str]:
    if isinstance(v, str) and v.strip():
        return v.strip()
    if isinstance(v, dict):
        for k in ("owner_feature", "feature", "id", "body", "name"):
            s = v.get(k)
            if isinstance(s, str) and s.strip():
                return s.strip()
    return None


def _one_operand(v: Any) -> Optional[str]:
    """One operand name from a body reference, or a one-element list holding one."""
    if isinstance(v, list):
        return _one_operand(v[0]) if len(v) == 1 else None
    return _operand_name(v)


#: A selector slot the model explicitly EMPTIED. Live run 2026-07-28: a shell with
#: refs.faces:"none" and, on the retry, refs.remove:[] — both hard-rejected («'none' is
#: neither a reserved datum…», «must be a non-empty list»). The model was saying "remove
#: no faces", which is a legal closed shell; the slot should simply not be there.
_EMPTY_SLOT_WORDS = frozenset({"none", "null", "nil", "nothing", "no", "n/a", "n_a", "na",
                               "", "empty", "undefined", "no_faces", "not_applicable"})


def _is_empty_slot(v: Any) -> bool:
    if isinstance(v, str):
        return _slug(v) in _EMPTY_SLOT_WORDS
    if isinstance(v, list):
        return len(v) == 0 or all(_is_empty_slot(x) for x in v)
    return v is None


def _drop_empty_ref_slots(ops: Any, notes: list) -> Any:
    """Delete every ref slot the model emptied. An absent slot is a legal "no selection";
    an empty one is a rejection, and the two mean the same thing."""
    if not isinstance(ops, list):
        return ops
    out, hits = [], []
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        refs = feat.get("refs") if isinstance(feat, dict) else None
        if not isinstance(refs, dict):
            out.append(op)
            continue
        kept = {k: v for k, v in refs.items() if not _is_empty_slot(v)}
        if len(kept) == len(refs):
            out.append(op)
            continue
        dropped = sorted(set(refs) - set(kept))
        hits.extend(dropped)
        nf = {k: v for k, v in feat.items() if k != "refs"}
        if kept:
            nf["refs"] = kept
        out.append({**op, "feature": nf})
    if not hits:
        return ops
    notes.append(
        "dropped the empty ref slot(s) " + ", ".join(sorted(set(hits)))
        + " — an emptied selector slot means no selection, which is an ABSENT slot; "
          "a shell with no removed faces is a closed hollow, not an error")
    return out

def _normalize_closed_shell_flag(ops: Any, notes: list) -> Any:
    """Translate shell_all:true to the engine's closed-shell representation."""
    if not isinstance(ops, list):
        return ops
    out, changed = [], False
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        params = feat.get("params") if isinstance(feat, dict) else None
        if (not isinstance(feat, dict) or _slug(feat.get("type")) != "shell"
                or not isinstance(params, dict) or "shell_all" not in params):
            out.append(op)
            continue
        if params["shell_all"] is not True:
            raise ValueError("shell: params.shell_all must be true for a closed shell; "
                             "omit it and specify refs.remove for an open shell")
        refs = feat.get("refs")
        if isinstance(refs, dict) and any(
                key in refs and not _is_empty_slot(refs[key])
                for key in ("remove", "faces", "open_faces", "open", "remove_faces")):
            raise ValueError("shell: params.shell_all:true conflicts with removed faces")
        new_params = {key: value for key, value in params.items() if key != "shell_all"}
        out.append({**op, "feature": {**feat, "params": new_params}})
        notes.append("shell: interpreted params.shell_all:true as a closed shell "
                     "with no removed faces")
        changed = True
    return out if changed else ops


#: A primitive carrying its own boolean intent. Live run 2026-07-28:
#: {"type":"cylinder",…,"refs":{"boolean":"subtract","target":"f2"}} — the model wants the
#: cylinder subtracted, and the engine already does exactly that with params.mode:"cut".
#: No extra boolean feature is needed, and inventing one would add a body the part
#: does not want.
_INLINE_BOOLEAN_KEYS = ("boolean", "boolean_op", "operation", "bool_op", "combine")
_INLINE_BOOLEAN_MODE = {"subtract": "cut", "cut": "cut", "difference": "cut",
                        "remove": "cut", "minus": "cut", "union": "boss", "add": "boss",
                        "fuse": "boss", "join": "boss", "boss": "boss", "merge": "boss"}
_MODE_TYPES = frozenset({"box", "cylinder", "cone", "sphere", "torus", "extrude",
                         "revolve", "sweep", "loft", "rib"})


def _normalize_inline_boolean(ops: Any, notes: list) -> Any:
    """A boolean word attached to a PRIMITIVE -> params.mode, which is the same thing."""
    if not isinstance(ops, list):
        return ops
    out, hits = [], []
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict) or _slug(feat.get("type")) not in _MODE_TYPES:
            out.append(op)
            continue
        nf = dict(feat)
        params = dict(nf.get("params")) if isinstance(nf.get("params"), dict) else {}
        refs = dict(nf.get("refs")) if isinstance(nf.get("refs"), dict) else {}
        mode = None
        for holder in (refs, params):
            for k in _INLINE_BOOLEAN_KEYS:
                word = _INLINE_BOOLEAN_MODE.get(_slug(holder.get(k)))
                if word:
                    mode = mode or word
                    holder.pop(k, None)
        if mode is None:
            out.append(op)
            continue
        # The companion `target` names the body being cut. These types have no target slot
        # (keeping it would only re-raise "unknown ref slot"), and a mode:"cut" feature
        # subtracts from the single most recent body — see the note below.
        target = next((refs.pop(k) for k in ("target", "into", "target_body")
                       if k in refs), None)
        params.setdefault("mode", mode)
        nf["params"] = params
        if refs:
            nf["refs"] = refs
        else:
            nf.pop("refs", None)
        hits.append((_feat_label(feat, "feature"), mode, target))
        out.append({**op, "feature": nf})
    for label, mode, target in hits:
        note = (f'{label}: read the boolean word as params.mode="{mode}" — a primitive '
                f"removes material itself, so this is one feature, not a primitive plus a "
                f"boolean")
        if target:
            # What the engine really does (document.cpp solid_targets): a cut applies to the
            # most recent body only, never "every body it intersects", and merge:false
            # turns a cut into a NEW body that removes nothing. So the dropped target can
            # change which body is cut — an assumption, not a spelling repair.
            effect = ('a cut applies only to the most recent body; merge:false instead '
                      'creates a new body without cutting' if mode == "cut" else
                      'a boss merges with touching bodies, not a named target')
            notes.append(_Assumption(
                note + f'; dropped target "{target}": {effect}. To address a specific body, '
                       f'build the tool with merge:false and use a boolean with '
                       f'a:"{target}" and b:<tool id>.'))
        else:
            notes.append(note)
    return ops if not hits else out


def _current_boolean_operands(ops: list, notes: list) -> list:
    """Follow explicit moves and runs of unions on the same target within one batch.

    A copy stays independent. Never reinterpret a stored feature id, a consumed
    tool, a cut or an intersection as the current result of another operation.
    """
    owners: dict[str, str] = {}
    last_union = None
    out = list(ops)
    for i, op in enumerate(ops):
        previous, last_union = last_union, None
        f = op.get("feature") if isinstance(op, dict) and op.get("op") == "add_feature" else None
        if not isinstance(f, dict) or f.get("suppressed"):
            continue
        params = f.get("params") if isinstance(f.get("params"), dict) else {}
        if params.get("suppressed"):
            continue
        kind = _slug(f.get("type"))
        if kind == "transform" and params.get("copy", f.get("copy", False)) is False:
            src = params.get("body", f.get("body"))
            if isinstance(src, str) and _BATCH_REF_RE.fullmatch(src) and int(src[1:]) < i:
                while src in owners:
                    src = owners[src]
                owners[src] = f"${i}"
        if kind != "boolean":
            if (previous is not None and kind in _PRIMITIVE_TYPES and "body" not in f
                    and params.get("mode") == "cut" and params.get("body") == previous):
                # A bore immediately after A+B can still name A. Its tool B
                # is consumed, so only carry the explicit target forward.
                body = f"${i - 1}"
                out[i] = {**op, "feature": {**f, "params": {**params, "body": body}}}
                notes.append(_Assumption(f"used union result {body} for the cut on {previous}"))
            continue

        changes = {}

        def moved(ref):
            if not isinstance(ref, str) or ref not in owners:
                return ref
            current = owners[ref]
            while current in owners:
                current = owners[current]
            changes[ref] = current
            return current

        updated = dict(f)
        if "a" in params and "b" in params:
            a, b = moved(params["a"]), moved(params["b"])
            # Repeated adjacent fuses A+B, A+C need (A+B)+C. Preserve each
            # named feature, including indices used by subsequent operations.
            if (params.get("op") == "fuse" and not params.get("keep_tools")
                    and all(isinstance(s, str) and _BATCH_REF_RE.fullmatch(s) for s in (a, b))):
                last_union = a
                if previous == a:
                    changes[a] = f"${i - 1}"
                    a = changes[a]
            updated["params"] = {**params, "a": a, "b": b}
        elif owners and isinstance(f.get("refs"), dict):
            refs = dict(f["refs"])
            for key in ("targets", "tools"):
                if isinstance(refs.get(key), list):
                    refs[key] = [{**v, "owner_feature": moved(v["owner_feature"])}
                                 if isinstance(v, dict) and "owner_feature" in v else moved(v)
                                 for v in refs[key]]
            updated["refs"] = refs
        if changes:
            out[i] = {**op, "feature": updated}
            notes.append(_Assumption("used the current body for boolean "
                                     + ", ".join(f"{a} -> {b}" for a, b in changes.items())))
    return out


def _unmerge_boolean_operands(ops: Any, notes: list) -> Any:
    """A body this batch feeds to a boolean must stay a SEPARATE solid.

    Live run 2026-07-28: a sphere built inside a box to be subtracted was merged into it
    on creation, so it "added no material" and the boolean's operand did not exist —
    «ref 'b' -> 'f2' not found». The model cannot know this; the batch says it.
    """
    if not isinstance(ops, list):
        return ops
    wanted: set = set()
    by_name: dict = {}
    for i, op in enumerate(ops):
        feat = op.get("feature") if isinstance(op, dict) else None
        if isinstance(feat, dict) and isinstance(feat.get("name"), str):
            by_name.setdefault(feat["name"].strip(), i)
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict) or _slug(feat.get("type")) != "boolean":
            continue
        params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
        if feat.get("suppressed") or params.get("suppressed"):
            continue
        refs = feat.get("refs") if isinstance(feat.get("refs"), dict) else {}
        operands = [params.get("a"), params.get("b")]
        for slot in ("targets", "tools"):
            if isinstance(refs.get(slot), list):
                operands.extend(refs[slot])
        for operand in operands:
            v = _operand_name(operand)
            if not v:
                continue
            if _BATCH_REF_RE.match(v):
                wanted.add(int(v[1:]))
            elif v in by_name:
                wanted.add(by_name[v])
    hits = []
    out = list(ops)
    for i in sorted(wanted):
        feat = out[i].get("feature") if i < len(out) and isinstance(out[i], dict) else None
        # Copies made by transform already stand alone. Injecting merge into a
        # transform, pattern or other non-mergeable feature makes validation fail.
        kind = _slug(feat.get("type")) if isinstance(feat, dict) else ""
        if kind not in _PRIMITIVE_TYPES and kind not in _PROFILE_MODE_TYPES and kind != "mirror":
            continue
        params = dict(feat.get("params")) if isinstance(feat.get("params"), dict) else {}
        # merge:false overrides even mode:cut. Separate only an implicit
        # operand, never turn an intentional cut or boss into a new solid.
        if any(k in params or k in feat for k in ("merge", "mode", "body")):
            continue
        params["merge"] = False
        out[i] = {**out[i], "feature": {**feat, "params": params}}
        hits.append(_feat_label(feat, f"op {i}"))
    if not hits:
        return ops
    notes.append(_Assumption(
        "set merge:false on " + ", ".join(hits) + " — a body this batch hands to a "
        "boolean has to stay a separate solid, or it is absorbed on creation and the "
        "boolean's operand no longer exists"))
    return out


#: `{"op":"boolean_subtract","target":"f1","tool":"f2"}` (live run 2026-07-28). The op
#: name is invented, but it carries its operation AND both operands — a complete boolean.
_COMPOUND_BOOLEAN_RE = re.compile(
    r"^(?:boolean[_-]?)?(subtract|difference|minus|cut|union|add|fuse|join|"
    r"intersect|intersection|common)(?:[_-]?boolean)?$")


def _expand_compound_boolean_ops(ops: Any, notes: list) -> Any:
    """An invented `boolean_<word>` op -> the canonical boolean add_feature."""
    if not isinstance(ops, list):
        return ops
    out, hits = [], []
    for el in ops:
        m = _COMPOUND_BOOLEAN_RE.match(_slug(el.get("op"))) if isinstance(el, dict) else None
        if not m or isinstance(el.get("feature"), dict):
            out.append(el)
            continue
        word = m.group(1)
        rest = {k: v for k, v in el.items() if k != "op"}
        name = rest.pop("name", None)
        feat = {"type": "boolean", "params": {"op": word, **rest}}
        if name is not None:
            feat["name"] = name
        out.append({"op": "add_feature", "feature": feat})
        hits.append(_slug(el.get("op")))
    if not hits:
        return ops
    notes.append(
        'read op "' + '", "'.join(sorted(set(hits))) + '" as '
        '{"op":"add_feature","feature":{"type":"boolean","params":{"op":"cut|fuse|common",'
        '"a":…,"b":…}}} — a boolean is a FEATURE; the only ops are add_feature, '
        "edit_feature and delete_feature")
    return out


def _body_selectors(items: list) -> list:
    """Body selectors for a boolean's refs, from names or selectors."""
    return [{"kind": "body", "owner_feature": n} if (n := _operand_name(x)) else x
            for x in items]


def _normalize_boolean_feature(feat: dict, notes: list) -> dict:
    """params.operation:"union" + targets:[a,b] -> params.op:"fuse" + params.a/b."""
    out, params, peek, consume = _split_two_levels(feat)
    label = _feat_label(feat, "boolean")
    changed = False

    raw_op = _MISSING
    for k in _BOOLEAN_OP_KEYS:
        v = peek(k)
        if v is _MISSING or v is None:
            continue
        if k != "op":
            consume(k)
            changed = True
        raw_op = v
        break
    if raw_op is not _MISSING:
        word = _slug(raw_op)
        canon = _BOOLEAN_OP_WORDS.get(word)
        if canon is None:
            raise ValueError(
                f'boolean "{label}": op "{raw_op}" is not a boolean operation. Use '
                f'"fuse" (union), "cut" (subtract) or "common" (intersect).')
        if canon != str(raw_op).strip() or params.get("op") != canon:
            changed = changed or params.get("op") != canon
            if params.get("op") != canon:
                notes.append(f'{label}: interpreted boolean op "{raw_op}" as "{canon}" '
                             f"— the engine's operations are fuse|cut|common")
        params["op"] = canon

    # The short a/b form can identify copied bodies too. Keep lists in refs,
    # where the engine accepts several tools, and reserve params.a/b for pairs.
    refs = dict(out["refs"]) if isinstance(out.get("refs"), dict) else {}
    if any(k in refs or peek(k) is not _MISSING for k in ("a", "b")):
        if any(k in refs or peek(k) is not _MISSING for k in ("targets", "tools")):
            raise ValueError(f'{label}: use either a/b or targets/tools for a boolean, not both.')
    if any(k in refs or k in out or isinstance(params.get(k), (list, dict)) for k in ("a", "b")):
        sides = []
        for k in ("a", "b"):
            if sum(k in source for source in (out, params, refs)) > 1:
                raise ValueError(f'{label}: specify boolean operand "{k}" only once.')
            raw = refs.pop(k) if k in refs else consume(k)
            values = raw if isinstance(raw, list) else [raw]
            if any(isinstance(v, dict) and v.get("kind", "body") not in ("body", "feature")
                   for v in values):
                raise ValueError(f'{label}: boolean operand "{k}" accepts only bodies or features.')
            names = [_operand_name(item) for item in values]
            if not names or not all(names):
                raise ValueError(f'{label}: boolean operand "{k}" needs a body id or a nonempty '
                                 'list of body ids, e.g. a="$0", b=["$1","$2"].')
            sides.append(names)
        if max(map(len, sides)) > 1:
            refs["targets"], refs["tools"] = map(_body_selectors, sides)
            out["refs"], out["params"] = refs, params
            notes.append(f'{label}: converted a/b lists to refs.targets and refs.tools.')
            return out
        params["a"], params["b"] = sides[0][0], sides[1][0]
        if refs:
            out["refs"] = refs
        else:
            out.pop("refs", None)
        changed = True
        notes.append(f'{label}: used the two body references as params.a and params.b.')

    if params.get("a") is None or params.get("b") is None:
        operands: list = []
        for k in _BOOLEAN_OPERAND_KEYS:
            v = peek(k)
            if isinstance(v, list) and len(v) >= 2:
                if k in ("targets", "tools") and peek(
                        "tools" if k == "targets" else "targets") is not _MISSING:
                    break  # a target list AND a tool list: read together below
                operands = [_operand_name(x) for x in v]
                consume(k)
                break
        refs_in = dict(out["refs"]) if isinstance(out.get("refs"), dict) else {}
        if not operands and not refs_in.get("tools"):
            tv = refs_in.get("targets")
            if isinstance(tv, list) and len(tv) >= 2:
                operands = [_operand_name(x) for x in tv]
                refs_in["targets"], refs_in["tools"] = [tv[0]], tv[1:]
                out["refs"] = refs_in
        if len(operands) > 2 and all(operands):
            # The engine takes one target and any number of tools, through refs only.
            refs_in["targets"] = _body_selectors(operands[:1])
            refs_in["tools"] = _body_selectors(operands[1:])
            out["refs"], out["params"] = refs_in, params
            notes.append(f'{label}: interpreted the operand list as target "{operands[0]}" and '
                         f'tools {", ".join(operands[1:])}')
            return out
        if not operands:
            # Several tools for one target, in refs or params: pass the lists to the engine.
            sides = [refs_in.get(k) or (peek(k) if peek(k) is not _MISSING else None)
                     for k in ("targets", "tools")]
            sides = [v if isinstance(v, list) else [v] for v in sides if v]
            if len(sides) == 2 and max(map(len, sides)) > 1:
                for k in ("targets", "tools"):
                    if peek(k) is not _MISSING:
                        consume(k)
                refs_in["targets"], refs_in["tools"] = map(_body_selectors, sides)
                out["refs"], out["params"] = refs_in, params
                return out
        pair_note = None
        if not operands:
            # The pair may sit in `refs` instead of `params`: a live 2026-07-28 batch sent
            # refs.base=[{"kind":"feature","id":"f1"}] + refs.tool=[…], which reads as
            # exactly the two operands and died anyway because only params was consulted.
            refs_in = out.get("refs") if isinstance(out.get("refs"), dict) else {}

            def _peek_either(k: str) -> Any:
                v = peek(k)
                return refs_in.get(k, _MISSING) if v is _MISSING else v

            tgt = next((k for k in _BOOLEAN_TARGET_KEYS
                        if _one_operand(_peek_either(k)) is not None), None)
            tol = next((k for k in _BOOLEAN_TOOL_KEYS
                        if _one_operand(_peek_either(k)) is not None), None)
            if tgt and tol:
                def _take(k: str) -> Any:
                    if peek(k) is not _MISSING:
                        return consume(k)
                    return refs_in.pop(k)

                operands = [_one_operand(_take(tgt)), _one_operand(_take(tol))]
                out["refs"] = refs_in or None
                if out["refs"] is None:
                    out.pop("refs")
                pair_note = (f'{label}: read {tgt}="{operands[0]}" as params.a (the body '
                             f'kept) and {tol}="{operands[1]}" as params.b (the body '
                             f"applied to it) — a boolean's operands are params.a/params.b")
        if len(operands) == 2 and all(operands):
            params["a"], params["b"] = operands
            changed = True
            notes.append(pair_note or
                         f'{label}: interpreted the operand list as a="{operands[0]}", '
                         f'b="{operands[1]}"')
        elif params.get("op") is not None:
            raise ValueError(
                f'boolean "{label}": needs its two operands, target params.a and tool params.b. '
                'Use a feature id ("f1") or batch reference ("$0"). For several tools use '
                'a="$0", b=["$1","$2"]. Build primitives as separate solids with mode="new". '
                'A transform with copy=true already produces a separate body.')
    if not changed:
        return feat
    out["params"] = params
    return out


_PROFILE_MODE_TYPES = frozenset({"extrude", "revolve", "loft", "sweep"})
_PROFILE_SOURCE_KEYS = ("profile", "sketch", "section", "profile_sketch", "sketch_id",
                        "source_sketch", "sections")
# A loft's profiles live ONLY in refs.sections (validate.cpp: SelList, required). The
# plural spellings a model reaches for — profiles / sketches — name that same slot, so
# they are unambiguous aliases; a genuinely unknown slot keeps the engine's error.
_LOFT_SECTION_ALIASES = ("profiles", "sketches")
# Dict keys that wrap the real list one level too deep ({"sections":[…]}).
_LOFT_SECTION_WRAP_KEYS = ("sections",) + _LOFT_SECTION_ALIASES


def _loft_section_list(v: Any) -> Optional[list]:
    """A loft sections value in any unambiguous dialect -> the canonical selector LIST.

    A bare string is one sketch name; a selector dict is ONE section (the value should
    have been a list); a dict whose only key is sections/profiles/sketches is the list
    nested one level too deep. None when the shape says nothing certain — an empty list,
    a dict that is neither wrapper nor selector, a non-string/selector member — so the
    engine's error names it instead of this inventing sections.
    """
    if isinstance(v, str):
        name = v.strip()
        return [{"kind": "region", "sketch": name, "hint_index": 0}] if name else None
    if isinstance(v, dict):
        wrap = [k for k in _LOFT_SECTION_WRAP_KEYS if isinstance(v.get(k), list)]
        if len(wrap) == 1 and set(v) == {wrap[0]}:
            return _loft_section_list(v[wrap[0]])
        if v.get("kind") or v.get("of") or isinstance(v.get("sketch"), str):
            return [v]
        return None
    if isinstance(v, list):
        if not v:
            return None
        out: list = []
        for el in v:
            if isinstance(el, str) and el.strip():
                out.append({"kind": "region", "sketch": el.strip(), "hint_index": 0})
            elif isinstance(el, dict):
                out.append(el)
            else:
                return None
        return out
    return None
_AXIS_SOURCE_TYPES = frozenset({"revolve", "circular_pattern", "surf_revolve", "helix"})


def _is_inline_geometry(v: Any) -> bool:
    """True when a profile source carries COORDINATES instead of naming a sketch.

    A sketch is named ("Profile", "f1", "$0"); anything holding numbers is geometry
    the model inlined. Both shapes it writes count: {"points": …}/{"entities": …} and
    the bare point list [[335,0],[345,0],…] — the second used to slip through and
    resurface as the unhelpful "refs.profile: required for revolve"."""
    if isinstance(v, dict):
        return bool(v.get("points") or v.get("entities"))
    if isinstance(v, list):
        return any(isinstance(p, (list, tuple)) and len(p) >= 2
                   and all(isinstance(c, (int, float)) and not isinstance(c, bool)
                           for c in p[:2])
                   for p in v)
    return False


# The datum plane to sketch a profile on for a revolve about each axis: the plane must
# CONTAIN the axis (revolving about a plane's own NORMAL sweeps nothing and the engine
# rejects it as a zero-volume solid). Verified live against all nine combinations.
_PLANE_CONTAINING = {"axis.x": "plane.top", "axis.y": "plane.right", "axis.z": "plane.front"}


def _normalize_profile_feature(feat: dict, ftype: str, notes: list) -> dict:
    """`params.sketch:"Profile"` + `params.axis:"Z"` -> the refs the engine requires."""
    out, params, peek, consume = _split_two_levels(feat)
    refs = dict(out.get("refs") or {})
    label = _feat_label(feat, ftype)
    changed = False

    if not refs.get("profile") and not refs.get("sections"):
        keys = _PROFILE_SOURCE_KEYS + (
            ("profiles", "sketches") if ftype == "loft" else ())
        for k in keys:
            v = peek(k)
            if v is _MISSING or v is None:
                continue
            if _is_inline_geometry(v):
                av = peek("axis")
                plane = _PLANE_CONTAINING.get(
                    _norm_datum(av) if isinstance(av, str) else "", "plane.top")
                raise ValueError(
                    f'{ftype} "{label}": params.{k} carries INLINE geometry. A profile is '
                    f"always a sketch FEATURE, so this needs two ops in the same batch — "
                    f'{{"op":"add_feature","feature":{{"type":"sketch","name":"{label}Profile",'
                    f'"params":{{"plane":"{plane}","entities":[{{"type":"line","p1":[x1,y1],'
                    f'"p2":[x2,y2]}}, …closing the loop]}}}}}} first, then this {ftype} with '
                    f'refs.profile=[{{"kind":"region","sketch":"$<index of that sketch op>",'
                    f'"hint_index":0}}] and no params.{k}. Sketch coordinates are 2D on that '
                    f'plane — "{plane}" is one that CONTAINS the axis, which a revolve needs.')
            if ftype == "loft" and isinstance(v, (list, dict)):
                canon = _loft_section_list(v)
                if canon is None:
                    continue  # ambiguous shape — the engine names it better than a guess
                consume(k)
                refs["sections"] = canon
                changed = True
                notes.append(
                    f'{label}: interpreted params.{k} as refs.sections ({len(canon)} '
                    f"region selector(s)) — a loft's profiles are a LIST of "
                    f'{{"kind":"region","sketch":…}} selectors under refs.sections, '
                    f"not a params.{k} value")
                break
            if isinstance(v, str) and v.strip():
                consume(k)
                slot = "sections" if ftype == "loft" else "profile"
                refs[slot] = [{"kind": "region", "sketch": v.strip(), "hint_index": 0}]
                changed = True
                notes.append(
                    f'{label}: interpreted params.{k}="{v}" as refs.{slot}='
                    f'[{{"kind":"region","sketch":"{v}","hint_index":0}}] — a profile is a '
                    f"region selector on a sketch feature, not a param")
                break

    if ftype in _AXIS_SOURCE_TYPES and not refs.get("axis"):
        v = peek("axis")
        datum = _norm_datum(v) if isinstance(v, str) else None
        if datum in _DATUM_TOKENS:
            consume("axis")
            refs["axis"] = datum
            changed = True
            notes.append(f'{label}: interpreted params.axis="{v}" as refs.axis="{datum}" '
                         f"— the axis of revolution is a datum REF, not a param")

    if ftype in _PROFILE_MODE_TYPES and params.get("mode") is None:
        params["mode"] = "cut" if out.get("mode") == "cut" else "boss"
        out.pop("mode", None)
        changed = True
        notes.append(_Assumption(f'{label}: params.mode is required for a {ftype} — defaulted to '
                                 f'"{params["mode"]}" (boss adds material, cut removes it)'))

    # A revolve with no angle means a FULL revolution — the single most common revolve
    # intent (a bucket, a knob, a shaft); omitting it used to bounce the whole batch on
    # "params.angle: required for revolve" (live copilot run, 2026-07-27).
    if ftype == "revolve" and params.get("angle") is None:
        params["angle"] = 360
        changed = True
        notes.append(_Assumption(f'{label}: params.angle is required for a revolve — defaulted to 360 '
                                 f'(a full revolution; pass angle=180 etc. for a partial one)'))

    if not changed:
        return feat
    out["params"] = params
    out["refs"] = refs
    return out


# ---------------------------------------------------------------------------
# INLINE-SKETCH AUTO-SPLIT (model-robustness).
#
# The single most frequent modeling dialect failure in the live ledger: the model writes
# the whole profile INSIDE the feature that consumes it —
# {"type":"extrude","params":{"depth":…,"sketch":{"plane":"XY","entities":[…]}}} — because
# to a person that is one thought, not two. `_normalize_profile_feature` raises a good
# teaching error for it, but when the inline value names BOTH its plane and its geometry
# the transformation is purely MECHANICAL: lift it into its own sketch op ahead of the
# consumer and point the consumer's ref at it. Anything less than certain (no resolvable
# plane, a shapeless value) falls through UNTOUCHED so that teaching error still fires —
# an auto-split that builds the wrong geometry is far worse than a clear rejection.
#
# Covers every engine feature whose refs carry a profile/sections SelList
# (core/doc/validate.cpp::FEATURE_TYPES), not just extrude.
_INLINE_PROFILE_TYPES = frozenset({
    "extrude", "revolve", "sweep", "loft", "rib", "sm_base_flange",
    "surf_extrude", "surf_revolve", "surf_sweep", "surf_planar",
})
#: Where an inline sketch names the plane it is drawn on.
_INLINE_PLANE_KEYS = ("plane", "sketch_plane", "on", "datum", "reference_plane")


def _inline_plane(src: Any) -> Optional[str]:
    """The reserved datum token `src` names a sketch plane as, or None."""
    if not isinstance(src, dict):
        return None
    for k in _INLINE_PLANE_KEYS:
        v = src.get(k)
        tok = _norm_datum(v) if isinstance(v, str) else None
        if tok in _DATUM_TOKENS:
            return tok
    return None


def _inline_sketch_members(v: Any, ftype: str) -> Optional[list]:
    """The inline sketch dict(s) a profile slot carries, or None when it carries none.

    A canonical region selector ({"kind":"region","sketch":"P"}) holds no entities/points,
    so it is never mistaken for one. Only a loft may carry a LIST of them — its sections.
    """
    def _one(x: Any) -> bool:
        return isinstance(x, dict) and bool(x.get("entities") or x.get("points"))
    if _one(v):
        return [v]
    if ftype == "loft" and isinstance(v, list) and v and all(_one(x) for x in v):
        return list(v)
    return None


def _inline_sketch_feature(src: dict, name: str, plane: str) -> Optional[dict]:
    """A canonical sketch FEATURE for one inline profile, or None when it is ambiguous.

    None for anything the value does not say outright — an entity list that is not typed
    entity dicts and no usable point loop behind it — so the caller leaves the feature
    alone and the teaching error survives.
    """
    ents = src.get("entities")
    if isinstance(ents, list) and ents and all(
            isinstance(e, dict) and isinstance(e.get("type"), str) for e in ents):
        ents = [dict(e) for e in ents]
    else:
        pts = src.get("points")
        if not (isinstance(pts, list) and len(pts) >= 3 and all(
                isinstance(p, (list, tuple)) and len(p) >= 2
                and all(_is_num(c) for c in p[:2]) for p in pts)):
            return None
        # A closed polyline is what a bare point loop IS; _normalize_sketch_ops expands it
        # into the N `line` entities the engine's vocabulary actually has.
        ents = [{"type": "polyline", "closed": True,
                 "points": [[float(p[0]), float(p[1])] for p in pts]}]
    return {"type": "sketch", "name": name, "refs": {"plane": plane},
            "params": {"entities": ents, "constraints": []}}


def _split_inline_profile_sketches(ops: Any, notes: list,
                                   index_map: Optional[dict] = None) -> Any:
    """Lift an inline profile into its own sketch op AHEAD of the feature consuming it."""
    if not isinstance(ops, list):
        return ops
    used = set()
    for el in ops:
        f = el.get("feature") if isinstance(el, dict) else None
        if isinstance(f, dict) and isinstance(f.get("name"), str):
            used.add(f["name"].strip())
    out: list = []
    shift: dict = {}
    changed = False
    for i, op in enumerate(ops):
        feat = op.get("feature") if isinstance(op, dict) else None
        ftype = _slug(feat.get("type")) if isinstance(feat, dict) else ""
        made: list = []
        if (isinstance(op, dict) and op.get("op") == "add_feature"
                and isinstance(feat, dict) and ftype in _INLINE_PROFILE_TYPES):
            params = dict(feat.get("params") or {})
            refs = dict(feat.get("refs") or {})
            slot = "sections" if ftype == "loft" else "profile"
            keys = _PROFILE_SOURCE_KEYS + (
                _LOFT_SECTION_ALIASES if ftype == "loft" else ())
            label = _feat_label(feat, ftype)
            for k in keys:
                bag = params if k in params else (refs if k in refs else None)
                if bag is None:
                    continue
                members = _inline_sketch_members(bag[k], ftype)
                if members is None:
                    continue
                built: Optional[list] = []
                for n, src in enumerate(members):
                    # The plane may sit on the inline value or on the consuming feature;
                    # both say it outright. Nowhere else — a guessed plane is wrong
                    # geometry that builds successfully, the worst possible outcome.
                    plane = (_inline_plane(src) or _inline_plane(params)
                             or _inline_plane(refs))
                    base = f"{label}Profile" + (str(n + 1) if len(members) > 1 else "")
                    name, bump = base, 2
                    while name in used:
                        name, bump = f"{base}{bump}", bump + 1
                    sk = _inline_sketch_feature(src, name, plane) if plane else None
                    if sk is None:
                        built = None
                        break
                    used.add(name)
                    built.append(sk)
                if not built:
                    continue  # ambiguous — the teaching error names it better than a guess
                bag.pop(k)
                refs[slot] = [{"kind": "region", "sketch": s["name"], "hint_index": 0}
                              for s in built]
                made = [{"op": "add_feature", "feature": s} for s in built]
                op = {**op, "feature": {**feat, "params": params, "refs": refs}}
                changed = True
                names = ", ".join(f'"{s["name"]}"' for s in built)
                notes.append(
                    f'{label}: {"params" if bag is params else "refs"}.{k} carried the '
                    f"profile INLINE — lifted it into its own sketch feature {names} on "
                    f'{built[0]["refs"]["plane"]}, placed BEFORE this {ftype} in the same '
                    f"batch, and pointed refs.{slot} at it. A profile is always a sketch "
                    f"FEATURE the {ftype} references by its \"$<index>\" batch position")
                break
        shift[f"${i}"] = f"${len(out) + len(made)}"
        out.extend(made)
        out.append(op)
    if index_map is not None:
        index_map.update(shift)
    if not changed:
        return ops
    if any(k != v for k, v in shift.items()):
        out = [_shift_batch_placeholders(o, shift) for o in out]
    return out


# A ref slot -> the selector kind its members must carry.
_REF_SLOT_KIND = {
    "face": "face", "faces": "face", "target_face": "face", "middle_face": "face",
    "face_set_a": "face", "face_set_b": "face", "remove": "face", "parting": "face",
    "neutral": "face",
    "edges": "edge", "edge": "edge", "edge_a": "edge", "edge_b": "edge",
    "vertices": "vertex",
    "targets": "body", "tools": "body", "bodies": "body",
}
# Slots whose bare-string value must be a reserved datum / feature id.
_DATUM_REF_SLOTS = frozenset({"plane", "axis", "dir1", "dir2", "pull", "base", "path"})
# Ref slots the engine types Sel / SelOrDatum (validate.cpp::FEATURE_TYPES) — ONE selector
# object or datum string, never a list. A model that wraps the single selector in a list
# ("axis":[{"kind":"datum",…}]) died on «selector must be an object»; a ONE-element list
# says exactly one thing, so unwrap it. A multi-element list keeps the error — that is a
# real disagreement about the slot, not a spelling.
_SINGLE_REF_SLOTS = frozenset({
    "plane", "axis", "base", "second", "a", "b", "target", "origin", "x_dir", "y_dir",
    "offset", "at", "up_to", "up_to2", "start_ref", "end_ref", "end2_ref", "path",
    "centerline", "target_face", "middle_face", "reference_face", "neutral", "pull",
    "face", "positions_sketch", "dir1", "dir2", "edge", "sketch",
})
# Ref slots the engine types SelList (validate.cpp::FEATURE_TYPES) — a LIST of selectors or
# queries. A model that hands one bare selector/query to a list slot said exactly one thing,
# so wrap it; that is the first rung of the live 2026-07-28 fillet ladder
# («refs.edges: must be a non-empty list»). dir1/dir2 and `positions` are deliberately out:
# dir1/dir2 are SelList only on surf_boundary and SelOrDatum on asm_linear_pattern, and
# `positions` is a list of face-local [u,v] pairs, not selectors.
_LIST_REF_SLOTS = frozenset({
    "profile", "sections", "guides", "edges", "faces", "vertices", "remove", "parting",
    "face_set_a", "face_set_b", "targets", "tools", "bodies", "surfaces", "points",
})
# The keys that make a dict a geometry QUERY rather than a topology selector.
_QUERY_KEYS = frozenset({"side", "surf", "nearest", "largest", "smallest", "index", "at",
                         "all", "where", "contains", "min", "max"})


def _repair_selector(v: Any, kind: str) -> Any:
    """Give a kind-less ref member the shape validate_selector / validate_geom_query wants."""
    if isinstance(v, str) and v.strip() and kind == "body":
        return {"kind": "body", "owner_feature": v.strip()}
    if not isinstance(v, dict) or v.get("kind") or v.get("of"):
        return v
    if kind in ("face", "edge") and (set(v) & _QUERY_KEYS):
        return {"of": kind, **v}
    owner = _operand_name(v)
    if owner and kind == "body":
        return {"kind": "body", "owner_feature": owner}
    return v


def _repair_datum_selector(v: Any) -> Optional[dict]:
    """`{"kind":"datum","id":"Z"}` -> `{"kind":"datum","feature":"axis.z"}`.

    A datum selector names its datum under `feature` and validate_selector accepts nothing
    else; models reach for id/name/ref. None when there is nothing unambiguous to fix —
    already canonical, not a datum selector, or a word that is no datum the engine knows.
    """
    if not isinstance(v, dict) or _slug(v.get("kind")) != "datum":
        return None
    if _is_canon_datum(v.get("feature")):
        return None
    for k in ("feature", "datum", "id", "name", "ref"):
        token = _norm_datum(v.get(k))
        if token and _is_canon_datum(token):
            out = dict(v)
            if k != "feature":
                out.pop(k, None)
            out["feature"] = token
            return out
    return None

#: Direction-ish datum ref slots — the only members of _DATUM_REF_SLOTS where a [x,y,z]
#: vector names an axis. "plane"/"base"/"path" need a PLANE or a point/curve, not a
#: direction, so a vector there stays untouched.
_AXIS_DIRECTION_SLOTS = frozenset({"axis", "dir1", "dir2", "pull"})
#: Where a model writes the direction / through-point inside a wrapper object. These are
#: the engine's own keys for an explicit axis (document.cpp axis_from_explicit reads
#: `axis` plus `centroid`/`point`/`origin`), plus the plain-English spellings of the
#: direction. `centroid` is a POINT key, never a direction: the old pseudo-selector shape
#: {"centroid":[0,0,1]} carries no direction at all.
_AXIS_VECTOR_KEYS = ("direction", "dir", "vector", "axis")
_AXIS_POINT_KEYS = ("origin", "point", "centroid")
#: Assembly component patterns resolve their axis/direction through a reserved datum word
#: only (assembly.cpp world_axis_from_ref): no sign, no oblique vector, no through-point.
_DATUM_ONLY_AXIS_TYPES = frozenset({"asm_linear_pattern", "asm_circular_pattern"})


def _vec3_of(c: Any) -> Optional[list]:
    if isinstance(c, (list, tuple)) and len(c) == 3 and all(_is_num(x) for x in c):
        return [float(x) for x in c]
    return None


def _axis_vector_to_ref(v: Any, ftype: str, slot: str) -> Union[str, dict, None]:
    """A bare/mis-wrapped direction for an axis-ish ref slot -> what the engine accepts.

    The engine has no "arbitrary 3D direction" selector kind: a bare [0,0,1] dies with
    "selector must be an object" and a wrapper like {"origin":[…],"direction":[…]} dies on
    "refs.axis.kind: absent". What it DOES accept is a reserved datum ("axis.x") — positive,
    through the world origin — or the explicit form {"axis":[x,y,z],"point":[x,y,z]}
    (document.cpp axis_from_explicit), which carries any sign, any direction and any
    through-point. So: an exactly-cardinal, positive vector through the origin becomes the
    datum; EVERYTHING else is passed on in the explicit form with its numbers intact. The
    old snap-to-nearest-cardinal turned a diagonal pattern direction into X and a revolve
    about {origin:[30,0,0]} into a revolve about world Z, both ok:true.

    None when the value carries no usable vector (left for the engine's own error) or is
    already the canonical explicit form. Raises a teaching ValueError for assembly
    patterns, whose engine side takes a reserved datum word only.
    """
    vec: Optional[list] = _vec3_of(v)
    point: Optional[list] = None
    if vec is None and isinstance(v, dict):
        if all(_is_num(v.get(k)) for k in ("x", "y", "z")):
            vec = [float(v["x"]), float(v["y"]), float(v["z"])]
        else:
            for key in _AXIS_VECTOR_KEYS:
                vec = _vec3_of(v.get(key))
                if vec is not None:
                    break
        for key in _AXIS_POINT_KEYS:
            if key in v and v[key] is not None:
                point = _vec3_of(v[key])
                if point is None:
                    raise ValueError(f"refs.{slot}.{key}: expected a numeric [x,y,z] point")
                break
    if vec is None or not any(vec):
        return None
    at_origin = point is None or not any(point)
    nonzero = [i for i, c in enumerate(vec) if c != 0]
    cardinal_positive = len(nonzero) == 1 and vec[nonzero[0]] > 0
    if cardinal_positive and at_origin:
        return ("axis.x", "axis.y", "axis.z")[nonzero[0]]
    if ftype in _DATUM_ONLY_AXIS_TYPES:
        raise ValueError(
            f"{ftype}: refs.{slot} {_compact(v)} cannot be honoured — an assembly pattern "
            f"takes a reserved axis word only (axis.x / axis.y / axis.z, positive, through "
            f"the assembly origin). Pass one of those, or pattern the component with "
            f"asm_add_component(at=…, rotate=…, angle=…) per instance.")
    ref: dict = {"axis": vec}
    if not at_origin:
        ref["point"] = point
    return None if ref == v else ref


#: Features that turn about a line of a sketch (document_geometry.cpp turning_axis).
_SKETCH_LINE_AXIS_TYPES = frozenset({"revolve", "circular_pattern", "surf_revolve"})


def _sketch_line_axis(v: Any) -> Optional[dict]:
    """`{"kind":"edge","sketch":"$0","entity":"e5"}` and the like -> the engine's one form,
    {"kind":"sketch_entity","sketch":…,"entity":…}. None when `v` names no line of a sketch."""
    if not isinstance(v, dict) or not isinstance(v.get("sketch"), str):
        return None
    entity = next((v[k] for k in ("entity", "entity_id", "line", "id")
                   if isinstance(v.get(k), str)), None)
    if entity is None:
        return None
    ref = {"kind": "sketch_entity", "sketch": v["sketch"], "entity": entity}
    return None if ref == v else ref


#: A ref-slot synonym valid ONLY because the feature type has exactly one ref slot that
#: could plausibly mean it — mirrors validate.cpp's REF_SLOT_ALIASES (single-slot types),
#: but applied client-side so the "interpreted" note reaches the model the SAME turn
#: instead of round-tripping to the engine and back. shell's only ref slot is `remove`
#: (live 2026-07-28: refs.faces rejected with "unknown ref slot for shell"); extrude has
#: SEVERAL ref slots (profile/up_to/up_to2/…), so the engine deliberately does not guess
#: there — but "face" can only ever mean the sketch profile a model calls a face, so alias
#: it too (live: refs.face rejected the same way).
_TYPE_REF_ALIASES = {
    "shell": {"faces": "remove", "open_faces": "remove", "open": "remove",
              "remove_faces": "remove"},
    "extrude": {"face": "profile"},
    "surf_extrude": {"face": "profile"},
}


def _normalize_feature_refs(feat: dict, ftype: str, notes: list) -> dict:
    """Datum words + kind-less selectors in `refs`. Identity when everything is canonical."""
    refs = feat.get("refs")
    if not isinstance(refs, dict) or not refs:
        return feat
    label = _feat_label(feat, ftype)
    out_refs = dict(refs)
    changed = False
    alias_map = _TYPE_REF_ALIASES.get(ftype)
    if alias_map:
        for alias, target in alias_map.items():
            if alias in out_refs and target not in out_refs:
                out_refs[target] = out_refs.pop(alias)
                changed = True
                notes.append(f"{label}: interpreted refs.{alias} as refs.{target} — "
                             f"{ftype} accepts refs.{target}")
        refs = dict(out_refs)  # re-snapshot so the loop below reads the renamed keys
    for slot, v in refs.items():
        if (slot in _SINGLE_REF_SLOTS and isinstance(v, list) and len(v) == 1
                and isinstance(v[0], (dict, str))):
            v = v[0]
            out_refs[slot] = v
            changed = True
            notes.append(f"{label}: unwrapped the one-element list in refs.{slot} — that "
                         f"slot takes ONE selector; only a multi-selector slot "
                         f"(refs.profile, refs.edges, refs.faces) is a list")
        if slot in _DATUM_REF_SLOTS:
            if isinstance(v, str):
                datum = _norm_datum(v)
                if datum != v:
                    out_refs[slot] = datum
                    changed = True
                    notes.append(f'{label}: interpreted refs.{slot}="{v}" as the reserved '
                                 f'datum "{datum}" — the engine knows plane.top/plane.front/'
                                 f"plane.right and axis.x/axis.y/axis.z")
                continue
            fixed = _repair_datum_selector(v)
            if fixed is not None:
                out_refs[slot] = fixed
                changed = True
                notes.append(f"{label}: completed the datum selector in refs.{slot} into "
                             f'{{"kind":"datum","feature":"{fixed["feature"]}"}} — a datum '
                             f"selector names its datum under `feature`")
                continue
            line = _sketch_line_axis(v) if (
                slot == "axis" and ftype in _SKETCH_LINE_AXIS_TYPES) else None
            if line is not None:
                out_refs[slot] = line
                changed = True
                notes.append(f"{label}: read refs.axis {_compact(v)} as the sketch line "
                             f"{_compact(line)}")
                continue
            if slot in _AXIS_DIRECTION_SLOTS:
                axis_ref = _axis_vector_to_ref(v, ftype, slot)
                if axis_ref is not None:
                    out_refs[slot] = axis_ref
                    changed = True
                    if isinstance(axis_ref, str):
                        how = f'the reserved datum "{axis_ref}"'
                    else:
                        how = f"the explicit axis {_compact(axis_ref)} (numbers kept exactly)"
                    notes.append(
                        f"{label}: read refs.{slot} {_compact(v)} as {how} — a direction slot "
                        f"takes a reserved axis token (axis.x/axis.y/axis.z, positive, through "
                        f"the origin), a real selector, or {{\"axis\":[x,y,z],\"point\":[x,y,z]}}, "
                        f"never a bare vector")
            continue
        # Prose the model uses to NAME geometry ("the vertical edges", "the top face"),
        # and the {"query": …} wrapper it puts around it. Both are dialect for a geometry
        # query the engine already resolves — mapped here, never guessed: a phrase that
        # names no unambiguous filter is left for the engine's teaching error.
        kind = _REF_SLOT_KIND.get(slot)
        if kind in ("face", "edge"):
            members = v if isinstance(v, list) else [v]
            new_members = []
            rewrote = False
            for m in members:
                q = _geom_ref_member(m, kind)
                if q is None:
                    new_members.append(m)
                    continue
                new_members.append(q)
                rewrote = True
                notes.append(
                    f"{label}: read refs.{slot} {_compact(m)} as the geometry query "
                    f"{_compact(q)} — a ref slot takes a selector, a query, a reserved "
                    f'datum, an f<N> id or a "$N" placeholder, never a prose phrase')
            if rewrote:
                v = new_members if isinstance(v, list) else new_members[0]
                out_refs[slot] = v
                changed = True
        # One bare selector/query handed to a LIST slot says exactly one thing. Only a
        # dict that IS a selector/query is wrapped — a dict that merely nests the list one
        # level deeper ({"sections":[…]}) means something else entirely.
        #
        # The wrap is safe because the engine resolves a query in a face list exactly like the
        # bare query: normalize_feature_shape unwraps a one-element query list, and
        # resolve_face_picks routes every query ELEMENT of a longer list (shell remove top +
        # bottom) through the query resolver. Pinned end-to-end by
        # test_cad_tools.py::test_one_element_query_list_still_builds_a_shell and
        # test_modeling_repertoire.py::test_a_shell_opened_top_and_bottom_is_a_tube.
        if (slot in _LIST_REF_SLOTS and isinstance(v, dict)
                and (v.get("kind") or v.get("of") or v.get("sid") or (set(v) & _QUERY_KEYS))):
            notes.append(f"{label}: wrapped refs.{slot} {_compact(v)} in a list — "
                         f"refs.{slot} takes a LIST of selectors/queries, even for one")
            v = [v]
            out_refs[slot] = v
            changed = True
        if kind is None:
            continue
        if isinstance(v, list):
            new = [_repair_selector(x, kind) for x in v]
            if new != v:
                out_refs[slot] = new
                changed = True
                notes.append(f'{label}: completed refs.{slot} into {kind} selectors — every '
                             f'member needs a "kind" (or an "of" geometry query)')
        else:
            new = _repair_selector(v, kind)
            if new is not v and new != v:
                out_refs[slot] = new
                changed = True
                notes.append(f'{label}: read refs.{slot} as a {kind} query — a bare '
                             f'{{"side":…}} is not a topology selector')
    if ftype == "loft":
        # refs.sections is the ONLY profile slot a loft has — so refs.profiles /
        # refs.sketches can only mean it, a {"sections":[…]} wrapper is the list nested
        # one level too deep, and ONE bare selector/string is the list that should have
        # been. Remap/unwrap; anything ambiguous keeps the engine's error.
        src = "sections" if "sections" in out_refs else next(
            (a for a in _LOFT_SECTION_ALIASES if a in out_refs), None)
        if src is not None:
            canon = _loft_section_list(out_refs[src])
            if canon is not None and (src != "sections" or canon != out_refs[src]):
                if src != "sections":
                    out_refs.pop(src)
                out_refs["sections"] = canon
                changed = True
                notes.append(
                    f"{label}: read refs.{src} as refs.sections ({len(canon)} region "
                    f"selector(s)) — a loft's profiles are a LIST of "
                    f'{{"kind":"region","sketch":…}} selectors under refs.sections')
    # Every ref member the engine will resolve as a QUERY, checked before it gets there:
    # picks.cpp ignores a key it does not know, so {"of":"edge","sid":"…"} in refs.edges
    # filleted the entire body instead of one edge, silently. Runs last so the repairs
    # above have already put `of` where it belongs.
    for slot, v in list(out_refs.items()):
        members = v if isinstance(v, list) else [v]
        fixed: list = []
        touched = False
        for m in members:
            if not is_geom_query(m):
                fixed.append(m)
                continue
            q, qnotes = normalize_geom_query(m, where=f"{label}: refs.{slot}",
                                             defer_sid=True)
            notes.extend(qnotes)
            fixed.append(q)
            touched = touched or q != m
        if touched:
            out_refs[slot] = fixed if isinstance(v, list) else fixed[0]
            changed = True
    if not changed:
        return feat
    out = dict(feat)
    out["refs"] = out_refs
    return out


# Keys whose value is a COORDINATE, never a dimension: a {"value":[x,y,z]} wrapper around
# one of these is rejected outright ("params.at.value: missing or non-numeric").
_VECTOR_KEYS = frozenset({
    "at", "at_offset", "axis", "axis_dir", "dir", "direction", "normal", "translate",
    "rotate", "origin", "position", "location", "center", "centre", "point", "up",
})


def _unwrap_vector_dims(feat: dict, ftype: str, notes: list) -> dict:
    """`at:{"value":[0,0,-7.5],"expr":null}` -> `at:[0,0,-7.5]`."""
    out = dict(feat)
    params = dict(out["params"]) if isinstance(out.get("params"), dict) else None
    changed = False
    for holder in (out, params):
        if holder is None:
            continue
        for k in list(holder):
            if k not in _VECTOR_KEYS:
                continue
            v = holder[k]
            if (isinstance(v, dict) and isinstance(v.get("value"), list)
                    and set(v) <= {"value", "expr", "unit"}):
                holder[k] = v["value"]
                changed = True
    if not changed:
        return feat
    if params is not None:
        out["params"] = params
    notes.append(f'{_feat_label(feat, ftype)}: unwrapped a {{"value":[…]}} around a coordinate '
                 f"— at/axis/origin take a plain [x,y,z]; only SIZES take "
                 f'{{"value":N,"expr":…}}')
    return out


# A placement written as a WORD. `at` accepts a [x,y,z] or a geometry query, never a bare
# adjective — "location":"center" reached the engine as at:"center" and died on
# "'center' is neither a reserved datum nor a feature id".
_AT_CENTER_WORDS = frozenset({"center", "centre", "origin", "middle", "centered", "centred",
                              "0,0,0", "world_origin"})
_AT_SIDE_WORDS = frozenset({"top", "bottom", "left", "right", "front", "back",
                            "+x", "-x", "+y", "-y", "+z", "-z"})


def _normalize_placement_word(feat: dict, ftype: str, notes: list) -> dict:
    """`at:"center"` -> [0,0,0]; `at:"top"` -> the top-face geometry query."""
    out, params, peek, _consume = _split_two_levels(feat)
    v = peek("at")
    if not isinstance(v, str) or not v.strip():
        return feat
    word = _slug(v)
    label = _feat_label(feat, ftype)
    if word in _AT_CENTER_WORDS:
        new: Any = [0, 0, 0]
        why = "the world origin (which is also the default)"
    elif word.replace("_", "") in _AT_SIDE_WORDS or word in _AT_SIDE_WORDS:
        side = word if word in _AT_SIDE_WORDS else word.replace("_", "")
        new = {"of": "face", "side": side}
        why = f'the centroid of the {side} face'
    else:
        return feat  # not a word we can honour — let the engine name it
    if "at" in out:
        out["at"] = new
    else:
        params["at"] = new
        out["params"] = params
    notes.append(f'{label}: interpreted at="{v}" as {why} — placement is [x,y,z] or a '
                 f'geometry query like {{"of":"face","side":"top"}}')
    return out


# The extrude family's param NAMES, verified against the keys document.cpp actually reads
# on an extrude feature (depth, depth2, draft, draft_outward, end, end2, end_offset, flip,
# mid_plane, mode, offset, start, start_offset, start_ref, thin, thin_side, thin_thickness,
# up_to). Anything else the model writes for "how far" or "both ways" is inert: the batch
# died on a raw `key 'depth' not found` kernel exception with nothing to learn from.
_EXTRUDE_TYPES = frozenset({"extrude", "surf_extrude"})
_EXTRUDE_DEPTH_ALIASES = ("distance", "length", "extent", "amount", "height", "thickness")
_MID_PLANE_ALIASES = ("symmetric", "symmetrical", "both_directions", "both_sides",
                      "midplane", "centered")
_EXTRUDE_END_WORDS = {"through": "through_all", "thru": "through_all", "all": "through_all",
                      "midplane": "mid_plane", "symmetric": "mid_plane"}


def _normalize_extrude_params(feat: dict, ftype: str, notes: list) -> dict:
    """distance/length -> depth, symmetric/both_directions -> mid_plane, through -> the end."""
    out, params, peek, consume = _split_two_levels(feat)
    label = _feat_label(feat, ftype)
    changed = False

    if peek("depth") is _MISSING:
        for k in _EXTRUDE_DEPTH_ALIASES:
            v = peek(k)
            if v is _MISSING or v is None:
                continue
            if k == "thickness" and peek("thin") not in (_MISSING, None, False):
                continue  # a THIN feature's wall thickness (thin_thickness), not the run
            consume(k)
            params["depth"] = v
            changed = True
            notes.append(f'{label}: interpreted {k}={v!r} as params.depth — an {ftype} is '
                         f"dimensioned by `depth` along its direction")
            break

    for k in _MID_PLANE_ALIASES:
        v = peek(k)
        if v is _MISSING or v is None:
            continue
        consume(k)
        changed = True
        if peek("mid_plane") is _MISSING:
            flag = _as_bool(v)
            if flag is None:
                raise ValueError(
                    f"{label}: {k}={_compact(v)} is not a true/false flag — use "
                    f"params.mid_plane:true to split the run evenly either side of the "
                    f'sketch plane, or end:"mid_plane"')
            params["mid_plane"] = flag
            notes.append(f'{label}: interpreted {k}={v!r} as params.mid_plane={flag} — the '
                         f"run is split evenly either side of the sketch plane")

    end_v = peek("end")
    if isinstance(end_v, str) and _slug(end_v) in _EXTRUDE_END_WORDS:
        canon = _EXTRUDE_END_WORDS[_slug(end_v)]
        params["end"] = canon
        out.pop("end", None)
        changed = True
        notes.append(f'{label}: interpreted end "{end_v}" as "{canon}" — an {ftype} ends '
                     f'"blind" (depth), "through_all" or "mid_plane"')

    # A negative depth is how a model says "the other way" — overwhelmingly a pocket cut
    # DOWN from the sketch plane (params {"distance": -8, "mode": "cut"}, live copilot run
    # 2026-07-28). The kernel refuses it outright with "extrude depth must be > 0" and never
    # says how to reverse, so the whole batch died. The sign is direction, not magnitude:
    # take the magnitude and flip the run.
    depth_v = peek("depth")
    given = depth_v.get("value") if _is_dim_object(depth_v) else depth_v
    if _is_num(given) and float(given) < 0:
        magnitude = _clean_num(abs(float(given)))
        if _is_dim_object(depth_v):
            params["depth"] = {**depth_v, "value": magnitude}
        else:
            params["depth"] = magnitude
        flipped = not bool(peek("flip") not in (_MISSING, None, False))
        params["flip"] = flipped
        out.pop("depth", None)
        out.pop("flip", None)
        changed = True
        notes.append(f"{label}: read depth={given} as depth={magnitude} with flip="
                     f"{str(flipped).lower()} — the sign of an {ftype} is its DIRECTION; "
                     f"depth is a magnitude and must be > 0")

    if not changed:
        return feat
    out["params"] = params
    return out


# CAD extensions save_part REPLACES rather than stacks onto (see save_part). Derived from
# fs_tools.CAD_EXTS — the one canonical list — minus "step+" itself, which is the target.
def _cad_exts_for_save() -> frozenset:
    from services.mcp.fs_tools import CAD_EXTS  # noqa: PLC0415 — keep the import off module load
    return frozenset(e.lower().lstrip(".") for e in CAD_EXTS) - {"step+"}


_CAD_EXTS_FOR_SAVE = _cad_exts_for_save()


# Sketching on a FACE is core CAD and the engine supports it, but a ref slot only takes a
# reserved datum, an f<N> id, a "$N" placeholder or a selector OBJECT — so the bare stable
# sid describe_part/query_geometry hands the model back ("Ffa9a6e") is rejected outright.
# The sid grammar and the kind its leading letter implies are cad_common's (_SID_RE /
# _sid_match, core/doc/selectors.cpp::stable_sid); wrap it into the selector the slot wants,
# and VERIFY it against the live document first — a stale sid must name what does exist.
_SID_KINDS = {"f": "face", "e": "edge", "v": "vertex"}
_SID_REF_SLOTS = frozenset({
    "plane", "face", "faces", "target_face", "middle_face", "face_set_a", "face_set_b",
    "remove", "parting", "neutral", "reference_face", "edges", "edge", "edge_a", "edge_b",
    "vertices", "surface", "tool", "up_to", "start_ref", "end_ref", "base", "path", "axis",
})


#: Slots the engine reads from ``feature.refs``. A model that writes them under
#: ``params`` is not wrong about the GEOMETRY, only about which bag they live in.
#: Live 2026-07-27 (claude-haiku-4-5): it resolved the four real corner edges and
#: sent
#:     {"type":"fillet","params":{"radius":{...},"edges":[{"sid":"Ed7ec5d"},…]}}
#: three times in a row, each rejected with ".refs.edges: required for fillet" —
#: correct selectors, wrong bag, and nothing in the error said which bag.
_REFS_ONLY_SLOTS = frozenset({
    "edges", "edge", "edge_a", "edge_b", "faces", "face", "target_face",
    "middle_face", "face_set_a", "face_set_b", "vertices", "profile",
    "sections", "remove", "parting", "neutral", "reference_face", "surface",
    "tool", "guides", "up_to", "up_to2", "start_ref", "end_ref", "end2_ref",
    # The second half of the same bag problem, measured live 2026-07-30 by driving each
    # 3D feature with its selectors in `params`. Every one of these reached NO slot at
    # all, and three of them did it SILENTLY — the feature built and reported ok while
    # ignoring what the model asked for:
    #   pull      draft: params.pull:"axis.x" built the DEFAULT axis.z taper (22942.038
    #             mm^3 for all three axes); refs.pull:"axis.x" is correctly rejected.
    #   features  mirror: params.features:["f2"] left the mirror with no seed, so it fell
    #             through to the WHOLE-BODY branch and fused a reflection that filled the
    #             hole the model wanted mirrored — volume went UP, 23748.673 -> 24000.0.
    #   centerline loft: params.centerline was dropped, so the guide had no effect.
    # …and `path`/`plane`/`bodies` were rejected for a slot the model DID supply
    # («refs.path: required for sweep», «refs.plane: required for mirror»).
    "path", "centerline", "pull", "features", "bodies", "plane",
})


#: The word a model reaches for when it names a 3D feature's ONE defining size, mapped to
#: the key the engine actually reads (verified against the literals each compiler branch in
#: core/doc/document.cpp consumes — so no alias here shadows a key that already means
#: something else on that type). Only GENUINE synonyms live here: a word that names the same
#: quantity under another spelling (shell wall -> thickness, chamfer size -> length). A word
#: that could be a DIFFERENT quantity is not an alias — the engine now refuses an unknown
#: param key with the type's real key list (doc_list_ops `params`), so the model picks:
#:   rib `width` (the rib's extent, not its wall thickness), thread `depth` (the radial
#:   thread depth, not the axial run length), sheet-metal `gauge` (a gauge NUMBER such as 14,
#:   not millimetres).
#: The rest were clean rejections for a value the model DID supply — «params.thickness:
#: required for shell», «params.length: required for chamfer», «params.angle: required for
#: draft», «refs.plane: required for mirror», «refs.path: required for sweep».
_TYPE_PARAM_ALIASES: dict = {
    "shell": {"thickness": ("wall_thickness", "wall", "wall_t", "t")},
    "rib": {"thickness": ("rib_thickness", "wall_thickness", "wall", "t")},
    # chamfer's second leg is `length2`; d1/d2 are how a model spells an ASYMMETRIC one.
    "chamfer": {"length": ("size", "d", "d1", "width", "amount", "leg", "setback"),
                "length2": ("d2",)},
    "draft": {"angle": ("draft_angle", "taper", "taper_angle", "degrees", "deg")},
    "thread": {"length": ("thread_length", "run", "engagement"),
               "size": ("thread_size", "designation"),
               "major_dia": ("diameter", "major_diameter", "nominal_diameter",
                             "nominal_dia")},
    # These two are SELECTOR slots, not sizes — renamed here so _migrate_ref_slots (next
    # pass) can carry them into `refs`, which is where the engine reads them.
    "mirror": {"plane": ("about", "across", "mirror_plane", "symmetry_plane")},
    "sweep": {"path": ("spine", "trajectory", "rail", "along", "sweep_path")},
    # SHEET METAL. core/doc/document.cpp reads sm_base_flange (thickness / k_factor /
    # default_bend_radius) and the shared bend branch (length / angle / radius / k_factor /
    # offset / hem_type). Spellings of the same quantity are renamed here; a gauge number is
    # NOT a thickness and is refused in _normalize_type_param_aliases.
    "sm_base_flange": {
        "thickness": ("sheet_thickness", "material_thickness", "wall_thickness", "t"),
        "default_bend_radius": ("bend_radius", "radius", "inner_radius", "default_radius",
                                "bend_r"),
        "k_factor": ("kfactor", "k", "k_fac", "bend_k"),
    },
    "sm_edge_flange": {
        "length": ("height", "flange_length", "flange_height", "wall_length", "wall",
                   "leg", "leg_length"),
        "radius": ("bend_radius", "inner_radius", "bend_r"),
        "k_factor": ("kfactor", "k", "k_fac", "bend_k"),
        "angle": ("bend_angle", "fold_angle", "flange_angle"),
    },
    "sm_hem": {
        "length": ("height", "hem_length", "wall_length", "wall", "leg", "leg_length"),
        "radius": ("bend_radius", "inner_radius", "bend_r"),
        "k_factor": ("kfactor", "k", "k_fac", "bend_k"),
        "hem_type": ("hem_style", "style"),
    },
    "sm_jog": {
        "length": ("height", "flange_length", "wall_length", "wall", "leg", "leg_length"),
        "offset": ("jog_offset", "step", "step_offset", "z_offset"),
        "radius": ("bend_radius", "inner_radius", "bend_r"),
        "k_factor": ("kfactor", "k", "k_fac", "bend_k"),
        "angle": ("bend_angle", "fold_angle", "jog_angle"),
    },
}
#: A surface sweep is the same feature without the boolean, so it takes the same dialect.
_TYPE_PARAM_ALIASES["surf_sweep"] = _TYPE_PARAM_ALIASES["sweep"]


def _normalize_type_param_aliases(ops: Any, notes: list) -> Any:
    """Rename a feature's defining param/slot from the word the model used to the one the
    engine reads. Identity for a canonical batch; an explicit canonical key always wins."""
    if not isinstance(ops, list):
        return ops
    out, changed = [], False
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict):
            out.append(op)
            continue
        ftype = _slug(feat.get("type"))
        table = _TYPE_PARAM_ALIASES.get(ftype)
        if not table:
            out.append(op)
            continue
        new, params, peek, consume = _split_two_levels(feat)
        if ftype == "sm_base_flange" and peek("gauge") not in (_MISSING, None):
            raise ValueError(
                f'{_feat_label(feat, ftype)}: params.gauge {_compact(peek("gauge"))} is a '
                f"sheet GAUGE number (14 ga is about 1.9 mm steel, a different thickness for "
                f"every material), not a length. sm_base_flange reads params.thickness in "
                f"millimetres: look the gauge up for your material and pass that number.")
        hit = False
        for canon, aliases in table.items():
            if peek(canon) is not _MISSING:
                continue
            for alias in aliases:
                v = peek(alias)
                if v is _MISSING or v is None:
                    continue
                consume(alias)
                params[canon] = v
                hit = True
                notes.append(
                    f"{_feat_label(feat, ftype)}: read params.{alias} as params.{canon} — "
                    f"a {ftype} names that {'selection' if canon in _REFS_ONLY_SLOTS else 'value'}"
                    f" `{canon}`")
                break
        if not hit:
            out.append(op)
            continue
        new["params"] = params
        out.append({**op, "feature": new})
        changed = True
    return out if changed else ops


#: Structural feature keys — the ONLY ones a feature dict is allowed at its top level per
#: the engine's own schema (type/name/id/suppressed/params/refs/folder). Mirrors
#: core/doc/session.cpp's own hoist set (960-991) exactly.
_FEATURE_STRUCTURAL_KEYS = frozenset(
    {"type", "name", "id", "suppressed", "params", "refs", "folder"})


def _hoist_feature_sibling_keys(ops: Any, notes: Optional[list] = None) -> Any:
    """Move every non-structural TOP-LEVEL feature key into ``params``, mirroring the
    engine's own hoist (core/doc/session.cpp:960-991).

    A model routinely writes a feature's real data BESIDE params/refs instead of inside
    either — live 2026-07-28: ``{"type":"fillet","edges":[...],"params":{"radius":2}}``,
    ``{"type":"linear_pattern","dir1":"x","count1":4,"spacing1":10,"features":["f2"]}``.
    The C++ side already hoists any such sibling into ``params`` so nothing silently drops
    (a stray top-level option used to vanish — a cut cylinder fused, a hole built once
    instead of N times), but the Python normalizers that decide the FINAL shape run
    entirely client-side, before that hoist ever sees the batch. Two of them —
    ``_migrate_ref_slots`` (ref-only slot names -> refs) and ``_param_or_ref``/
    ``_normalize_pattern_feature`` (pattern params/refs) — each independently look in
    ``params``/``refs`` only, so a sibling key reached neither and the feature was rejected
    for a slot the model DID supply, just in the wrong (nonexistent, from the engine's
    normalizer's point of view) bag.

    Doing the hoist ONCE, here, before either of those passes runs, is the root fix: by
    the time they look, the value is already in ``params`` where they already know to look
    — neither needs its own copy of this lookup, so a THIRD slot added later cannot regress
    only one of them.

    Silent, deliberately: session.cpp's own docstring example for this tool already shows
    ``"at":[...],"axis":[...],"mode":"boss"`` living at a feature's top level as CANONICAL,
    documented dialect (session.cpp: "params is merged into the feature ... so a model may
    put a dimension at either level and mean the same thing") — the same reason
    ``_split_two_levels`` never notes a top-level peek either. A downstream pass that finds
    something to actually TEACH about a moved value (``_migrate_ref_slots``'s bag,
    ``_normalize_pattern_feature``'s kind) still adds its own note; this pass only makes
    the value visible to them.
    """
    if not isinstance(ops, list):
        return ops
    for op in ops:
        if not isinstance(op, dict):
            continue
        feat = op.get("feature")
        if not isinstance(feat, dict):
            continue
        siblings = [k for k in feat if k not in _FEATURE_STRUCTURAL_KEYS]
        if not siblings:
            continue
        params = feat.get("params")
        if not isinstance(params, dict):
            params = {}
        moved = []
        for key in siblings:
            if key in params:
                continue  # an explicit params entry always wins, same as the C++ hoist
            params[key] = feat[key]
            moved.append(key)
        if not moved:
            continue
        feat["params"] = params
        for key in moved:
            del feat[key]
    return ops


#: A ref-slot name that is ALSO a legitimate top-level dialect word for a DIFFERENT
#: feature type, where the two meanings disagree about which bag the value belongs in.
#: "tool" is a real ref slot for split/surf_trim (validate.cpp), but boolean's own flat
#: dialect ("tool":"drain_boss") names an OPERAND -> params.b, never a selector —
#: _normalize_boolean_feature (which runs later, off the top level itself via
#: _split_two_levels) already owns that reading, so this migration must not preempt it.
#:
#: `plane` is the sketch's own plane slot, but _normalize_sketch_ops reads it off
#: params/top-level and owns the whole "which datum is this drawn on" reading (including
#: the named-plane dialect "XZ"/"Top Plane"), so migrating it early would strand the
#: sketch on the default plane.top — the exact silent-wrong-datum failure that pass exists
#: to prevent. `features`/`bodies` are boolean's flat OPERAND dialect
#: (_BOOLEAN_OPERAND_KEYS -> params.a/params.b), same reasoning as `tool`.
_REFS_ONLY_SLOTS_TYPE_EXCLUDE = {
    "tool": frozenset({"boolean"}),
    "plane": frozenset({"sketch", "sketch3d"}),
    "features": frozenset({"boolean"}),
    "bodies": frozenset({"boolean"}),
    # weld_member's `profile` is the stock cross-section PARAM (square_tube, …), not a
    # region selector; moving it to refs made every weld_member batch fail validation.
    "profile": frozenset({"weld_member"}),
}


def _migrate_ref_slots(ops: Any, notes: Optional[list] = None) -> Any:
    """Move ref-only slots out of ``params`` into ``refs`` — including a whole nested
    ``params.refs`` sub-dict.

    Two distinct mistakes, one bag problem:

    * A ref-only slot written as a PARAM (``params.edges``). Only moved when ``refs``
      does not already define it, so an explicit ref always wins; ``params`` keeps
      everything else untouched.
    * The whole ``refs`` bag written one level too DEEP, inside ``params``. Live
      2026-07-28 a stepped-shaft build sent
      ``{"type":"extrude","params":{"refs":{"profile":[{"kind":"region","sketch":"$0",
      "hint_index":0}]},"depth":{"value":60},"mode":"boss"}}`` and was rejected with
      ``refs.profile: required for extrude`` — the profile WAS supplied, and the
      same-batch ``"$0"`` spelling was exactly right; only the nesting was wrong. The same
      batch also lost a sketch's ``params.refs.plane`` = ``"plane.front"``, which is
      WORSE than a rejection: ``_normalize_sketch_ops`` finds no plane anywhere and
      defaults to ``plane.top``, so the sketch silently lands on the wrong datum.
      Hoisting here makes the reserved datum visible again — every documented spelling
      (``plane.top``/``plane.front``/``plane.right``, ``axis.x``/``axis.y``/``axis.z``,
      core/doc/validate.cpp:31-35 RESERVED_DATUMS) is already accepted as a BARE STRING by
      validate_sel_or_datum (validate.cpp:900-911), so nothing further is needed once the
      value reaches ``feature.refs``.

    The nested bag MERGES: a slot already present at the top level wins (same rule as the
    per-slot migration above). A slot present in BOTH with a DIFFERENT value is a genuine
    contradiction — the model named two different pieces of geometry for one slot — so it
    raises a teaching error instead of picking one, and the whole batch is scanned for that
    before anything is mutated so a rejection leaves ``ops`` exactly as it arrived.
    """
    if not isinstance(ops, list):
        return ops

    def _nested_refs(feat: dict) -> dict:
        params = feat.get("params")
        nested = params.get("refs") if isinstance(params, dict) else None
        return nested if isinstance(nested, dict) and nested else {}

    # Pre-scan: a conflict anywhere rejects the batch with NOTHING mutated.
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not isinstance(feat, dict):
            continue
        nested = _nested_refs(feat)
        top = feat.get("refs") if isinstance(feat.get("refs"), dict) else {}
        clash = sorted(k for k, v in nested.items() if k in top and top[k] != v)
        if clash:
            label = feat.get("name") or feat.get("type") or "feature"
            details = "; ".join(
                f"refs.{k}={top[k]!r} vs params.refs.{k}={nested[k]!r}" for k in clash)
            raise ValueError(
                f"{label}: params.refs is the refs bag written one level too deep, but "
                f"{'this slot names' if len(clash) == 1 else 'these slots name'} DIFFERENT "
                f"geometry at each level — {details}. A ref slot holds exactly one "
                f"selection, so pick the one you meant and put it in the feature's "
                f"top-level refs (refs is a SIBLING of params, never a param).")

    for op in ops:
        if not isinstance(op, dict):
            continue
        feat = op.get("feature")
        if not isinstance(feat, dict):
            continue
        params = feat.get("params")
        if not isinstance(params, dict):
            continue
        refs = dict(feat.get("refs") or {})
        new_params = dict(params)
        label = feat.get("name") or feat.get("type") or "feature"

        nested = _nested_refs(feat)
        if nested:
            # Never leave a second refs bag in params. An EMPTY or non-dict params.refs is
            # not a bag we understand, so it stays put for the engine to name.
            new_params.pop("refs", None)
        hoisted = []
        for key, value in nested.items():
            if key in refs:
                continue  # identical (a conflict already raised above) — drop the copy
            refs[key] = value
            hoisted.append(key)

        ftype = feat.get("type")
        present = [k for k in list(new_params) if k in _REFS_ONLY_SLOTS
                  and ftype not in _REFS_ONLY_SLOTS_TYPE_EXCLUDE.get(k, ())]
        moved = []
        for key in present:
            value = new_params.pop(key)  # never leave a selector in params
            if isinstance(refs.get(key), (list, dict, str)):
                continue  # an explicit ref wins; the params copy is just dropped
            refs[key] = value
            moved.append(key)

        if not nested and not present:
            continue
        feat["refs"] = refs
        feat["params"] = new_params
        if notes is not None:
            if hoisted:
                notes.append(f"{label}: hoisted params.refs ({', '.join(sorted(hoisted))}) "
                             f"up to the feature's own refs — refs is a SIBLING of params, "
                             f"not a param, so a nested copy reached no slot at all")
            for key in moved:
                notes.append(f"{label}: "
                             f"moved {key!r} from params to refs (the engine reads "
                             f"geometry selectors from refs)")
    return ops


#: Feature types whose target body is params.body (an owning feature id, a "$N" batch
#: position or {"kind":"body","owner_feature":"f3"}) and which have NO ref slots
#: (core/doc/validate.cpp: {"transform", {{}, {}}}, {"heal", {{}, {}}}).
_PARAM_BODY_TYPES = frozenset({"transform", "heal"})
_BODY_REF_SPELLINGS = ("body", "target", "targets", "bodies", "feature", "features")
_DISPLAY_BODY_ID = re.compile(r"b[1-9]\d*")


def _normalize_transform_body(ops: Any, notes: list) -> Any:
    """One spelling for transform/heal's target body: params.body.

    HERC audit §6: refs.body "$3" -> «transform takes no refs», params.body "b1" -> «not a
    feature id», params.body "$3" worked — three spellings, contradictory errors. A ref
    slot naming the body moves to params.body; a b<N> display id (which names no feature)
    is refused here with the accepted forms."""
    if not isinstance(ops, list):
        return ops
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) and op.get("op") == "add_feature" else None
        if not isinstance(feat, dict):
            continue
        ftype = str(feat.get("type") or "").strip().lower()
        if ftype not in _PARAM_BODY_TYPES:
            continue
        label = feat.get("name") or ftype
        params = dict(feat.get("params") or {}) if isinstance(feat.get("params"), dict) else {}
        refs = dict(feat.get("refs") or {}) if isinstance(feat.get("refs"), dict) else {}
        for slot in _BODY_REF_SPELLINGS:
            if slot not in refs:
                continue
            value = refs.pop(slot)
            if isinstance(value, list) and len(value) == 1:
                value = value[0]
            if "body" not in params and "body" not in feat:
                params["body"] = value
                notes.append(f"{label}: moved refs.{slot} to params.body — {ftype} takes no "
                             "refs; its target is params.body (an owning feature id such as "
                             '"f3", or "$N" for a feature built earlier in this batch)')
            else:
                notes.append(f"{label}: dropped refs.{slot} — {ftype} takes no refs and "
                             "params.body already names the target")
        body = params.get("body", feat.get("body"))
        if isinstance(body, str) and _DISPLAY_BODY_ID.fullmatch(body.strip()):
            raise ValueError(
                f'{label}: body "{body}" is a display body id, which {ftype} cannot target. '
                f'params.body takes the OWNING FEATURE id of the body ("f3" — see '
                f'get_part(summary=True)), "$N" for a feature built earlier in this batch, '
                f'or {{"kind":"body","owner_feature":"f3"}}. With no body it moves the '
                f"current (most recently built) body.")
        if refs != (feat.get("refs") or {}) or params != (feat.get("params") or {}):
            if refs:
                feat["refs"] = refs
            else:
                feat.pop("refs", None)
            feat["params"] = params
    return ops


def _unwrap_enum_dims(ops: Any, notes: Optional[list] = None) -> Any:
    """Unwrap text/enum params a model dressed up as a dimension.

    validate.cpp treats ANY params entry shaped ``{value|expr: …}`` as a
    dimension and demands a numeric ``value``. Models habitually wrap an enum
    the same way they wrap a length — live 2026-07-27 an extrude arrived as
    ``params.mode = {"value": "blind"}`` and was rejected with
    "params.mode.value: missing or non-numeric", which reads as a units problem
    for something that was never a number. ``_NON_DIM_KEYS`` already names every
    param whose value is text, so unwrap those back to the bare value.
    """
    if not isinstance(ops, list):
        return ops
    for op in ops:
        if not isinstance(op, dict):
            continue
        feat = op.get("feature")
        if not isinstance(feat, dict):
            continue
        params = feat.get("params")
        if not isinstance(params, dict):
            continue
        for key in list(params):
            if key not in _NON_DIM_KEYS:
                continue
            val = params[key]
            if not isinstance(val, dict) or "value" not in val:
                continue
            inner = val.get("value")
            if isinstance(inner, bool) or not isinstance(inner, (int, float)):
                params[key] = inner
                if notes is not None:
                    notes.append(
                        f"{feat.get('name') or feat.get('type') or 'feature'}: "
                        f"unwrapped params.{key} from a dimension object to "
                        f"{inner!r} ({key} is an enum/text param, not a number)")
    return ops


def _bare_sid(v: Any) -> Optional[str]:
    """The stable sid this ref value IS, or None (a datum / f<N> id / selector is not one)."""
    if not isinstance(v, str):
        return None
    s = v.strip()
    if s in _DATUM_TOKENS or _BATCH_REF_RE.match(s):
        return None
    return s if _SID_RE.fullmatch(s) else None


def _ref_sid(v: Any) -> Optional[str]:
    """The sid a ref member names — bare, or carried inside a selector/query dict.

    A sid IS the identity of one face/edge, so wherever it appears the engine's own live
    match for it is the authoritative selector. Only the bare-string form used to be
    resolved, which is how the fabricated-centroid path opened: the validator rejected
    ``{"kind":"edge","sid":"E6b9abd"}`` for a missing centroid, and a live model
    (claude-sonnet-5, 2026-08-04) answered by inventing ``centroid:[0,0,0]``. That was
    ACCEPTED, and chamfered the rim at z=0 instead of the one at z=100 the sid named.
    """
    if isinstance(v, str):
        return _bare_sid(v)
    if isinstance(v, dict):
        sid = v.get("sid")
        if isinstance(sid, str) and _SID_RE.fullmatch(sid.strip()):
            return sid.strip()
    return None


def _walk_sid_refs(ops: Any):
    """Yield (refs dict, slot, index-or-None, sid) for every sid sitting in a ref slot."""
    for op in ops if isinstance(ops, list) else ():
        feat = op.get("feature") if isinstance(op, dict) else None
        refs = (op.get("refs") if isinstance(op, dict) and op.get("op") == "edit_feature"
                else feat.get("refs") if isinstance(feat, dict) else None)
        if not isinstance(refs, dict):
            continue
        for slot, v in refs.items():
            if slot not in _SID_REF_SLOTS:
                continue
            if isinstance(v, list):
                for i, x in enumerate(v):
                    sid = _ref_sid(x)
                    if sid:
                        yield refs, slot, i, sid
            else:
                sid = _ref_sid(v)
                if sid:
                    yield refs, slot, None, sid


def _sid_roster(doc_id: str, kind: str, limit: int = 12) -> list:
    """The document's live sids of one kind, for a teaching error."""
    try:
        res = cb.call("doc_query", {"doc_id": doc_id, "query": {"of": kind}}) or {}
    except Exception as exc:  # noqa: BLE001
        if getattr(exc, "code", None) == "engine_connection_lost":
            raise
        return []
    out = []
    for m in res.get("matches") or []:
        sid = m.get("sid")
        if not sid:
            continue
        bits = [b for b in (m.get("side"), m.get("surf")) if b]
        out.append(f"{sid} ({'/'.join(bits)})" if bits else str(sid))
        if len(out) >= limit:
            break
    return out


#: Substrings that mark a kernel error as a genuine RESOLUTION failure — a selector or
#: query that reached the engine but matched nothing/ambiguously — as opposed to a
#: SYNTAX failure (bad shape, unknown slot). The C++ validator already teaches syntax in
#: full (kQueryGrammar, unknown-ref-slot, "must be a non-empty list") and duplicating that
#: here would bloat every error; only these markers mean "the model was flying blind on
#: geometry it could not see" (core/doc/document.cpp / picks.cpp throw sites).
_REF_RESOLUTION_MARKERS = (
    "dangling", "matched no edge", "matched no face", "matched no geometry",
    "no edges matched", "no candidates of matching kind", "selector dangling",
    "query matched no",
)


def _ref_failure_kind(text: str) -> Optional[str]:
    """'edge'/'face' — the entity kind a kernel error's RESOLUTION failure was about.

    None when the text carries no resolution marker at all (a syntax rejection, which the
    C++ validator already teaches) — see _REF_RESOLUTION_MARKERS.
    """
    low = text.lower()
    if not any(marker in low for marker in _REF_RESOLUTION_MARKERS):
        return None
    has_edge, has_face = "edge" in low, "face" in low
    if has_edge and not has_face:
        return "edge"
    if has_face and not has_edge:
        return "face"
    if has_edge:  # both mentioned — fillet/chamfer (edge ops) are the common case
        return "edge"
    return None


def _declined_geom_phrases(ops: Any) -> list:
    """[(kind, slot, phrase), …] for every ref member that is STILL raw face/edge prose
    at apply time.

    By the time `ops` reaches here every normalizer pass (_geom_ref_member and friends)
    has already had its shot at rewriting prose into a query; a string that still names a
    face/edge noun ("horizontal edges") is one the normalizer looked at and deliberately
    declined to guess at (genuinely ambiguous, or names no filter the engine has) — never
    one it silently skipped, since anything unambiguous is rewritten in place.
    """
    out = []
    for op in ops if isinstance(ops, list) else ():
        feat = op.get("feature") if isinstance(op, dict) else None
        refs = feat.get("refs") if isinstance(feat, dict) else None
        if not isinstance(refs, dict):
            continue
        for slot, v in refs.items():
            kind = _REF_SLOT_KIND.get(slot)
            if kind not in ("face", "edge"):
                continue
            nouns = _FACE_NOUNS if kind == "face" else _EDGE_NOUNS
            for m in (v if isinstance(v, list) else [v]):
                if not isinstance(m, str):
                    continue
                if any(w in nouns for w in re.findall(r"[a-z]+", m.lower())):
                    out.append((kind, slot, m))
    return out


#: Exact labels _classify_edge_match emits for an axis-aligned bucket -> the `parallel`
#: letter query_geometry accepts. Kept as an explicit map (not string-parsed back out of
#: the label) so the label wording can change freely without silently breaking the
#: suggested-query text.
_AXIS_LABEL_LETTER = {
    "parallel to z (vertical)": "z",
    "parallel to x": "x",
    "parallel to y": "y",
}


def _classify_edge_match(m: dict) -> str:
    """One doc_query edge match -> a short orientation/surface bucket label."""
    surf = m.get("surf")
    axis = m.get("axis")
    if surf == "line" and isinstance(axis, list) and len(axis) == 3:
        ax, ay, az = (abs(c) for c in axis)
        if az > 0.999:
            return "parallel to z (vertical)"
        if ax > 0.999:
            return "parallel to x"
        if ay > 0.999:
            return "parallel to y"
        return "diagonal (non-axis-aligned)"
    return f"{surf} edges" if surf else "other edges"


def _classify_face_match(m: dict) -> str:
    """One doc_query face match -> a short side/surface bucket label."""
    side, surf = m.get("side"), m.get("surf")
    if side:
        return f"{side} ({surf})" if surf and surf != "plane" else side
    return f"{surf} faces" if surf else "other faces"


#: How many distinct orientation/side buckets a geometry-inventory hint enumerates before
#: rolling the rest into a single "N other" bucket — a lattice part can carry hundreds of
#: edges, and a full dump would be worse than no hint at all.
_INVENTORY_BUCKET_CAP = 6


def _geometry_inventory_line(doc_id: str, kind: str) -> Optional[str]:
    """A short, REAL, capped inventory of the doc's edges/faces for a ref-resolution error.

    Built from a live doc_query against the CURRENT document — never a guess or a
    hardcoded list. Bucketed by orientation (edges) or side (faces) so a model can act on
    it directly, e.g. "this body has 12 edges — 4 parallel to z (vertical), 4 parallel to
    x, 4 parallel to y".
    """
    try:
        res = cb.call("doc_query", {"doc_id": doc_id, "query": {"of": kind}}) or {}
    except Exception:  # noqa: BLE001
        return None
    matches = [m for m in (res.get("matches") or []) if isinstance(m, dict)]
    total = len(matches)
    if total == 0:
        return f"this body has no {kind}s at all — check the body/feature you targeted"
    classify = _classify_edge_match if kind == "edge" else _classify_face_match
    counts: dict[str, int] = {}
    for m in matches:
        label = classify(m)
        counts[label] = counts.get(label, 0) + 1
    ranked = sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))
    shown = ranked[:_INVENTORY_BUCKET_CAP]
    rest = sum(c for _, c in ranked[_INVENTORY_BUCKET_CAP:])
    parts = [f"{c} {label}" for label, c in shown]
    if rest:
        parts.append(f"{rest} other {kind}(s)")
    example = next((label for label, _ in shown if label in _AXIS_LABEL_LETTER), None)
    suggestion = ""
    if example:
        axis = _AXIS_LABEL_LETTER[example]
        suggestion = (f' — call query_geometry({{"of":"{kind}","parallel":"{axis}"}}) '
                      f"to select those")
    return f"this body has {total} {kind}s — {', '.join(parts)}{suggestion}"


def _enrich_ref_resolution_error(result: Any, doc_id: Optional[str], ops: Any) -> Any:
    """Append a real geometry inventory to a ref-RESOLUTION failure (dict form).

    Detect a thin kernel
    error, and only when it names a genuine resolution failure (never a syntax one — the
    C++ validator already teaches that), attach what the document ACTUALLY has so the
    model can act instead of guessing again. Live root cause: a fillet on "the vertical
    edges" was rejected four times and the model never once could see what edges the part
    had (2026-07-28).
    """
    if not isinstance(result, dict) or result.get("ok") is not False or not doc_id:
        return result
    if "geometry_hint" in result:
        return result
    text = str(result.get("error") or result.get("message") or "")
    if not text:
        return result
    kind = _ref_failure_kind(text)
    if kind is None:
        # Kernel text alone doesn't say "resolution" (e.g. the syntax path this batch
        # actually hit) — but a phrase our own normalizer declined to guess at, sitting in
        # exactly the ref slot this error names, is just as much "flying blind on
        # geometry" and deserves the same real inventory.
        for phrase_kind, slot, _phrase in _declined_geom_phrases(ops):
            if f".refs.{slot}" in text:
                kind = phrase_kind
                break
    if kind is None:
        return result
    line = _geometry_inventory_line(doc_id, kind)
    if not line:
        return result
    out = dict(result)
    out["geometry_hint"] = line
    out["error"] = f"{text.rstrip()} — {line}"
    return out


def _resolve_sid_refs(ops: Any, doc_id: str, notes: list) -> Any:
    """Wrap a bare stable sid in a ref slot into the selector the engine accepts.

    Costs one doc_query per sid KIND, and only when a bare sid is actually present — a
    canonical batch never touches the engine here. A sid the document does not carry is a
    teaching error naming the live roster, never a blind wrap (sids change on every edit).
    """
    found = list(_walk_sid_refs(ops))
    if not found:
        return ops
    resolved: dict = {}
    for _refs, slot, _i, sid in found:
        if sid in resolved:
            continue
        m = _sid_match(doc_id, sid)
        if m is None:
            kind = _SID_KINDS.get(sid[:1].lower(), "face")
            roster = _sid_roster(doc_id, "face" if kind == "vertex" else kind)
            extra = (" Vertex sids are not selectable — name the face or edge that carries it."
                     if kind == "vertex" else "")
            raise ValueError(
                f'refs.{slot}: no {kind} with sid "{sid}" in this document (sids change '
                f"whenever the model changes).{extra} Live {kind} sids: "
                + (", ".join(roster) if roster else "none — the part has no bodies yet")
                + ". Call describe_part(doc_id) for the current roster, or use a geometry "
                  'query like {"of":"face","side":"top"}.')
        # The LIVE doc_query match IS the canonical selector: validate_selector wants a
        # centroid on a face/edge/vertex, and the resolver already carries it (plus surf /
        # axis / owner_feature, which is what makes the pick survive a rebuild).
        sel = {"kind": m.get("kind") or _SID_KINDS.get(sid[:1].lower(), "face"),
               "sid": m.get("sid") or sid}
        for k in ("centroid", "surf", "axis", "owner_feature", "radius"):
            if m.get(k) is not None:
                sel[k] = m[k]
        resolved[sid] = sel
    out = []
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        editing = isinstance(op, dict) and op.get("op") == "edit_feature"
        refs = op.get("refs") if editing else feat.get("refs") if isinstance(feat, dict) else None
        if not isinstance(refs, dict):
            out.append(op)
            continue
        new_refs = dict(refs)
        touched = False
        for slot, v in refs.items():
            if slot not in _SID_REF_SLOTS:
                continue
            if isinstance(v, list):
                lst = [resolved.get(_ref_sid(x) or "", x) for x in v]
                if lst != v:
                    new_refs[slot], touched = lst, True
            else:
                sid = _ref_sid(v)
                if sid and resolved[sid] != v:
                    new_refs[slot], touched = resolved[sid], True
        if not touched:
            out.append(op)
            continue
        if editing:
            out.append({**op, "refs": new_refs})
        else:
            out.append({**op, "feature": {**feat, "refs": new_refs}})
    if resolved:
        shown = ", ".join(sorted(resolved))
        notes.append(
            f"resolved face/edge sid(s) {shown} against this document — the sid IS the "
            f"element's identity, so the engine's own measured selector (kind + centroid "
            f"+ surf) replaces whatever accompanied it. A centroid guessed to satisfy "
            f'"incomplete engine topology selector" would have picked a DIFFERENT element')
    return out


# A cylinder with no height cannot build. When the call also reads as a BORE, the model
# reached for the wrong feature type: a bore in existing material is a `hole`, which is
# dimensioned by diameter and drilled through a named face. Say that instead of letting the
# schema report a missing param — but never convert it silently: cylinder-vs-hole is a real
# modelling choice (a standalone post IS a cylinder).
_BORE_INTENT_WORDS = ("bore", "hole", "drill", "counterbore", "countersink", "pocket",
                      "clearance", "thru", "through")


# A cylinder's axial length, spelled the other ways a model states it. Every one of
# these is unambiguous for a cylinder specifically: there is exactly one linear
# dimension besides the radius. Live 2026-07-30 (run-21784882079258, a car): four
# wheels arrived as {"radius":325,"depth":220,...} and the whole batch was rejected
# with "params.height is required" — the spec was COMPLETE, just not in the spelling
# the schema wanted. `depth` in particular is the canonical key for the extrude this
# same model had just written, so the inconsistency is ours, not the model's.
_CYL_HEIGHT_ALIASES = ("depth", "length", "thickness", "extent", "h")


def _check_cylinder_height(feat: dict, ftype: str, notes: list) -> dict:
    if ftype != "cylinder":
        return feat
    out, params, peek, consume = _split_two_levels(feat)
    if peek("height") is not _MISSING:
        return feat
    for alias in _CYL_HEIGHT_ALIASES:
        v = peek(alias)
        if v is _MISSING or v is None:
            continue
        consume(alias)
        params["height"] = v
        out["params"] = params
        notes.append(
            f'{_feat_label(feat, ftype)}: read params.{alias} as the cylinder\'s '
            f"height — a cylinder is radius + height, and {alias} is its only other "
            f"linear dimension")
        return out
    label = _feat_label(feat, ftype)
    boreish = (str(peek("mode") or "").strip().lower() == "cut"
               or any(w in label.lower() for w in _BORE_INTENT_WORDS))
    msg = (f'cylinder "{label}": params.height is required (a cylinder is radius + height, '
           f"both in mm).")
    if boreish:
        msg += (' This reads like a BORE, and a bore in existing material is a `hole`, not a '
                'cylinder: {"op":"add_feature","feature":{"type":"hole","name":"' + label +
                '","params":{"diameter":20.042,"style":"simple","end":"through_all"},'
                '"refs":{"face":{"of":"face","side":"top"}}}} — a hole takes the DIAMETER '
                'directly and is drilled through a named face. Use a cylinder with '
                'mode:"cut" only when you want a free-standing tool solid.')
    raise ValueError(msg)


def _require_hole_face(ops: Any) -> Any:
    """Refuse a hole that names no entry face.

    A solid has six faces, the compiler refuses to pick one ("hole: 'face' selector is
    required (the planar face to drill into)"), and quietly drilling the top face put the
    bore on the wrong side of any part the model pictured from below. The model has to
    say which face; the error names the way to do it.
    """
    if not isinstance(ops, list):
        return ops
    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if not (isinstance(feat, dict) and op.get("op") == "add_feature"
                and str(feat.get("type") or "").strip().lower() == "hole"):
            continue
        refs = feat.get("refs") if isinstance(feat.get("refs"), dict) else {}
        if refs.get("face"):
            continue
        raise ValueError(
            f'hole "{_feat_label(feat, "hole")}": no entry face — a bore is drilled into one '
            f'named planar face. Add refs.face={{"of":"face","side":"top"}} '
            f"(top|bottom|left|right|front|back, or a face sid from query_geometry), or a "
            f"drill direction params.direction=[0,0,-1] (the way the drill travels).")
    return ops


def _normalize_feature_schema(feat: dict, ftype: str, notes: list) -> dict:
    """Every "the engine requires this and the model forgot" rewrite for one feature."""
    out = _unwrap_vector_dims(feat, ftype, notes)
    out = _normalize_placement_word(out, ftype, notes)
    out = _normalize_feature_refs(out, ftype, notes)
    if ftype in _PROFILE_MODE_TYPES or ftype in _AXIS_SOURCE_TYPES:
        out = _normalize_profile_feature(out, ftype, notes)
    if ftype in _EXTRUDE_TYPES:
        out = _normalize_extrude_params(out, ftype, notes)
    elif ftype == "hole":
        out = _normalize_hole_feature(out, notes)
    elif ftype == "bolt_circle":
        out = _normalize_bolt_circle_feature(out, notes)
    elif ftype == "boolean":
        out = _normalize_boolean_feature(out, notes)
    elif ftype == "cylinder":
        out = _check_cylinder_height(out, ftype, notes)
    return out


#: "the sketch I just made". A live run (2026-07-28) built five stacked hexagon levels as
#: sketch/extrude pairs, every extrude carrying params.sketch:"last", and the whole batch
#: was rejected — «profile 'last' -> 'last' not found» ×4 — because a profile ref must name
#: an f<N> id or a "$N" batch position. The word is unambiguous when this batch created a
#: sketch before that feature, so resolve it there and nowhere else.
_RELATIVE_PROFILE_WORDS = frozenset({
    "last", "latest", "previous", "prev", "prior", "above", "preceding", "current",
    "this", "it", "last_sketch", "previous_sketch", "prev_sketch", "current_sketch",
    "the_last_sketch", "last_one", "recent", "most_recent"})

#: Where a profile lives. Deliberately NOT every slot: "last" in refs.face/refs.edges is
#: not this sketch, and guessing there would silently pick the wrong geometry.
_PROFILE_SLOTS = ("profile", "profiles", "sections", "section", "sketch")


def _sub_relative_profile(v: Any, target: str) -> Any:
    """Swap a relative profile word for `target`, through a list or a region selector."""
    if isinstance(v, str):
        return target if _slug(v) in _RELATIVE_PROFILE_WORDS else v
    if isinstance(v, list):
        return [_sub_relative_profile(x, target) for x in v]
    if isinstance(v, dict) and isinstance(v.get("sketch"), str):
        sk = _sub_relative_profile(v["sketch"], target)
        return v if sk == v["sketch"] else {**v, "sketch": sk}
    return v


def _resolve_relative_profile_refs(ops: Any, notes: list) -> Any:
    """`params.sketch:"last"` -> the "$N" of the nearest sketch EARLIER in this batch."""
    if not isinstance(ops, list):
        return ops
    out, last_sketch, hits = [], None, []
    for i, op in enumerate(ops):
        feat = op.get("feature") if isinstance(op, dict) else None
        if not (isinstance(feat, dict) and op.get("op") == "add_feature"):
            out.append(op)
            continue
        if last_sketch is not None:
            nf = dict(feat)
            for holder in ("refs", "params"):
                src = nf.get(holder)
                if not isinstance(src, dict):
                    continue
                new = {k: (_sub_relative_profile(v, last_sketch) if k in _PROFILE_SLOTS else v)
                       for k, v in src.items()}
                if new != src:
                    nf[holder] = new
            if nf != feat:
                hits.append(feat.get("name") or f"op {i}")
                op = {**op, "feature": nf}
        if _slug(feat.get("type")) == "sketch":
            last_sketch = f"${i}"
        out.append(op)
    if not hits:
        return ops  # identity — nothing to renumber, nothing to say
    notes.append(
        "resolved the relative profile word on " + ", ".join(str(h) for h in hits)
        + ' to the sketch created earlier in this batch — a profile names an f<N> id '
          'or a "$N" position, never "last"/"previous"')
    return out


#: Where a feature reference can hide in ``params``. ``params`` holds plenty of strings that
#: are NOT references (mode:"cut", side:"top"), so there the sweep needs an allowlist. Inside
#: ``refs`` the opposite is true: EVERY string slot is a reference by definition, so a key
#: allowlist there can only ever miss one. It did: refs.profile held a bare "HexPattern"
#: (live 2026-07-28 kimi-keychain run) — `profile` was absent from the allowlist and the
#: value was a plain string, not a list, so the batch reached the engine with a display name
#: in a selector slot and died on the dangling-ref guardrail.
_NAME_REF_PARAM_KEYS = ("a", "b", "sketch", "profile", "targets", "bodies", "features")


def _sub_feature_names(v: Any, resolve, all_strings: bool = False) -> Any:
    """Walk one refs/params value, handing every string that could NAME a feature to
    ``resolve`` and swapping in whatever it hands back (None = leave the string alone).

    Shared by the same-batch and the already-in-the-document resolvers so both see exactly
    the same slots — a name reachable by one and not the other is the bug this shape avoids.
    """
    if isinstance(v, str):
        s = v.strip()
        if s and not _is_canon_datum(s):
            tgt = resolve(s)
            if tgt:
                return tgt
        return v
    if isinstance(v, list):
        return [_sub_feature_names(x, resolve, all_strings) for x in v]
    if isinstance(v, dict):
        # A geometry QUERY ({"of":"face","side":"top"}) is data, not a ref: its values
        # are enum words that could collide with a feature named "top" or "face".
        if "of" in v:
            return v
        ref_keys = ("feature", "owner_feature", "sketch", "a", "b", "id")
        return {k: (_sub_feature_names(x, resolve, all_strings)
                    if all_strings or k in ref_keys or isinstance(x, (list, dict))
                    else x)
                for k, x in v.items()}
    return v


def _rewrite_feature_name_refs(feat: dict, resolve) -> tuple:
    """(new refs, new params) for one feature with `resolve` applied to every name slot."""
    refs, params = feat.get("refs"), feat.get("params")
    new_refs = (_sub_feature_names(refs, resolve, all_strings=True)
                if isinstance(refs, dict) else refs)
    new_params = params
    if isinstance(params, dict):
        new_params = {k: (_sub_feature_names(v, resolve) if k in _NAME_REF_PARAM_KEYS else v)
                      for k, v in params.items()}
    return new_refs, new_params


def _apply_name_table(ops: list, table_for, hits: list) -> list:
    """Run ``table_for(index) -> {name: target}`` over the batch, rewriting name refs."""
    out = []
    for i, op in enumerate(ops):
        if not (isinstance(op, dict) and op.get("op") == "add_feature"
                and isinstance(op.get("feature"), dict)):
            out.append(op)
            continue
        feat = op["feature"]
        table = table_for(i)

        def resolve(name: str, _t=table) -> Optional[str]:
            tgt = _t.get(name)
            if tgt:
                hits.append(name)
            return tgt

        refs, params = feat.get("refs"), feat.get("params")
        new_refs, new_params = ((refs, params) if not table
                                else _rewrite_feature_name_refs(feat, resolve))
        if new_refs != refs or new_params != params:
            nf = dict(feat)
            if new_refs != refs:
                nf["refs"] = new_refs
            if new_params != params:
                nf["params"] = new_params
            op = {**op, "feature": nf}
        out.append(op)
    return out


def _batch_feature_names(ops: list) -> dict:
    """{display name: "$<index>"} for every feature this batch creates."""
    index: dict[str, str] = {}
    for i, op in enumerate(ops):
        if isinstance(op, dict) and op.get("op") == "add_feature":
            nm = (op.get("feature") or {}).get("name")
            if isinstance(nm, str) and nm.strip():
                index.setdefault(nm.strip(), f"${i}")
    return index


def _resolve_batch_name_refs(ops: Any, notes: list) -> Any:
    """Rewrite a reference to a feature this SAME batch creates, by NAME, into its "$N".

    Models name their features and then reference the name ("targets":["Barrel"]); the engine
    only knows f<N> ids and same-batch "$<index>" placeholders, so the batch died on the
    dangling-ref guardrail. Pure: only names created earlier in this very list are rewritten.
    """
    if not isinstance(ops, list):
        return ops
    index = _batch_feature_names(ops)
    if not index:
        return ops
    hits: list = []
    # A feature never references ITSELF, and its own `name` is not a ref.
    out = _apply_name_table(
        ops, lambda i: {k: v for k, v in index.items() if v != f"${i}"}, hits)
    if hits:
        notes.append("resolved same-batch feature name(s) " + ", ".join(sorted(set(hits)))
                     + ' to their "$<index>" placeholders — a ref names an f<N> id or a '
                       '"$N" position in THIS batch, never a display name')
    return out

def _validate_batch_placeholders(ops: Any, *, check_producers: bool = True) -> None:
    """Validate the final zero-based batch roster, including sketch producer types."""
    if not isinstance(ops, list) or not ops:
        return

    def _name(i: int) -> str:
        el = ops[i] if isinstance(ops[i], dict) else {}
        feat = el.get("feature") if isinstance(el.get("feature"), dict) else {}
        return str(feat.get("name") or el.get("name") or "")

    def _kind(i: int) -> str:
        el = ops[i] if isinstance(ops[i], dict) else {}
        feat = el.get("feature") if isinstance(el.get("feature"), dict) else {}
        return str(feat.get("type") or el.get("op") or "op")

    def _slot(i: int) -> str:
        return f"${i}={_name(i)} ({_kind(i)})" if _name(i) else f"${i}=({_kind(i)})"

    last = len(ops) - 1
    roster = ", ".join(_slot(i) for i in range(len(ops)))

    def _walk(v: Any, i: int, *, sketch_slot: bool = False) -> None:
        if isinstance(v, str):
            s = v.strip()
            if not _BATCH_REF_RE.match(s):
                return
            k = int(s[1:])
            if k > last:
                why = (f"is out of range — this batch has {len(ops)} op(s), so its "
                       f'placeholders are "$0".."${last}"')
            elif k == i:
                why = ("refers to ITSELF — a feature cannot be its own input"
                       + (f'; counting from 0 the op before it is "${i - 1}"' if i else ""))
            elif k > i:
                why = (f"names op {k}, which this batch creates LATER — a ref can only "
                       f"name a feature built EARLIER in the same batch")
            else:
                producer = ops[k] if isinstance(ops[k], dict) else {}
                producer_op = str(producer.get("op") or "")
                feature = producer.get("feature") or {}
                if check_producers and sketch_slot and not (
                        producer_op == "add_feature" and isinstance(feature, dict)
                        and _slug(feature.get("type")) == "sketch"):
                    why = (f"names {_slot(k)}, not an earlier sketch feature; "
                           "this sketch/profile slot requires an add_feature sketch")
                elif check_producers and ("delete" in producer_op or "remove" in producer_op):
                    why = f"names {_slot(k)}, a deletion that does not produce a reference"
                else:
                    return
            who = _name(i) or f"op {i}"
            raise ValueError(
                f'{who}: "{s}" {why}. "$N" is a ZERO-BASED index into THIS batch: '
                f"{roster}. To name a feature an EARLIER CALL built, use its f<N> id.")
        elif isinstance(v, list):
            for x in v:
                _walk(x, i, sketch_slot=sketch_slot)
        elif isinstance(v, dict):
            for key, x in v.items():
                _walk(x, i, sketch_slot=sketch_slot or key == "sketch")

    for i, el in enumerate(ops):
        if not isinstance(el, dict):
            continue
        feat = el.get("feature") if isinstance(el.get("feature"), dict) else {}
        # Top-level `sketch` is used by every sketch-edit op, including generated
        # sketch_fully_define ops. A profile/section is also a sketch producer.
        _walk(el.get("sketch"), i, sketch_slot=True)
        for holder in (el.get("refs"), feat.get("refs"), feat.get("params"), el.get("params")):
            if isinstance(holder, dict):
                for key, value in holder.items():
                    _walk(value, i, sketch_slot=key in ("sketch", "profile", "sections"))
            else:
                _walk(holder, i)
        for key in ("id", "before"):
            _walk(el.get(key), i)


def _resolve_doc_name_refs(ops: Any, doc_id: str, notes: list) -> Any:
    """Rewrite a reference to a feature an EARLIER CALL built, by NAME, into its f<N> id.

    The same-batch pass above only knows the names in the list it was handed, so the moment
    a model spreads its work across calls — the normal shape of an agent turn: sketch now,
    extrude next; boss now, mirror next — every reference by name died. Measured live
    2026-07-30 against a fresh engine, one call after the other:

      * a sketch named "Prof" extruded next call -> «profile 'Prof' -> 'Prof' not found»
      * refs.features:["pin"] on a mirror/pattern -> «refs.features[0]: not a feature id»
      * params.a:"blk" on a boolean                -> «ref 'a' -> 'blk' not found»

    The document knows every one of those names. Costs one doc_tree call, and only when an
    unresolved name is actually present — a canonical batch never touches the engine here.

    A name the document carries TWICE is ambiguous, so it is left for the engine's error
    rather than guessed at; a name THIS batch also creates belongs to the same-batch pass,
    which already ran, so it is never re-pointed at an older namesake.
    """
    if not isinstance(ops, list) or not ops:
        return ops
    candidates: set = set()

    def _collect(name: str) -> None:
        candidates.add(name)
        return None

    for op in ops:
        feat = op.get("feature") if isinstance(op, dict) else None
        if isinstance(op, dict) and op.get("op") == "add_feature" and isinstance(feat, dict):
            _rewrite_feature_name_refs(feat, _collect)
    # "$N" is this batch's own placeholder and a bare sid names topology, not a feature —
    # neither is a display name, and neither can appear in the tree's name column.
    candidates = {s for s in candidates
                  if not _BATCH_REF_RE.match(s) and not _bare_sid(s)}
    candidates -= set(_batch_feature_names(ops))
    if not candidates:
        return ops
    try:
        tree = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("tree") or {}
    except Exception as exc:  # noqa: BLE001
        if getattr(exc, "code", None) == "engine_connection_lost":
            raise
        return ops
    seen: dict = {}
    for f in tree.get("features") or []:
        if not isinstance(f, dict):
            continue
        nm, fid = f.get("name"), f.get("id")
        if isinstance(nm, str) and nm.strip() and isinstance(fid, str):
            seen[nm.strip()] = None if nm.strip() in seen else fid  # None = ambiguous
    table = {n: fid for n, fid in seen.items() if fid and n in candidates}
    if not table:
        return ops
    hits: list = []
    out = _apply_name_table(ops, lambda _i: table, hits)
    if hits:
        notes.append(
            "resolved feature name(s) " + ", ".join(
                f"{n} -> {table[n]}" for n in sorted(set(hits)))
            + " against the document — a ref names the f<N> id an EARLIER call created "
              '(or a "$N" position in THIS batch), never a display name; describe_part '
              "lists the ids")
    return out


# ---------------------------------------------------------------------------
# The sketch-space coordinate that measures a profile's distance from each revolve
# axis, per sketch plane (plane bases: top u=+X v=+Y, front u=+X v=+Z, right u=+Y
# v=+Z — core/geom/plane.h). 0 = the u ("x") coordinate, 1 = the v ("y") one. A
# plane that does not CONTAIN the axis has no single radial coordinate -> absent.
_RADIAL_COORD = {("plane.top", "axis.x"): 1, ("plane.top", "axis.y"): 0,
                 ("plane.front", "axis.x"): 1, ("plane.front", "axis.z"): 0,
                 ("plane.right", "axis.y"): 1, ("plane.right", "axis.z"): 0}


def _datum_token(v: Any) -> Optional[str]:
    """A ref-slot datum value (bare word or {"kind":"datum","feature":…}) -> token."""
    if isinstance(v, dict):
        v = v.get("feature")
    tok = _norm_datum(v)
    return tok if tok in _DATUM_TOKENS else None


def _sketch_radial_extent(sketch_feat: dict, plane: str, axis: str):
    """(min, max) of the profile's radial coordinate, or None when not cheaply known.

    Only reads points already written in THIS batch's sketch entities (line/arc
    p1/p2, circle/arc centre +/- radius) — never invents or repairs geometry.
    """
    idx = _RADIAL_COORD.get((plane, axis))
    if idx is None:
        return None
    ents = ((sketch_feat.get("params") or {}).get("entities")
            if isinstance(sketch_feat.get("params"), dict) else None)
    if not isinstance(ents, list):
        return None
    vals: list = []
    for e in ents:
        if not isinstance(e, dict):
            continue
        for pk in ("p1", "p2", "center"):
            p = e.get(pk)
            if (isinstance(p, list) and len(p) >= 2
                    and all(isinstance(c, (int, float)) and not isinstance(c, bool)
                            for c in p[:2])):
                vals.append(float(p[idx]))
                r = e.get("radius") if pk == "center" else None
                if isinstance(r, (int, float)) and not isinstance(r, bool) and r > 0:
                    vals.extend((float(p[idx]) - r, float(p[idx]) + r))
    return (min(vals), max(vals)) if vals else None


def _enrich_zero_volume_errors(fs: list, ops: list, idmap: dict) -> None:
    """Make a revolve zero-volume failure ACTIONABLE, in place on feature_status.

    The engine guard ("revolve produced a zero-volume solid") says WHAT is wrong but
    not WHERE the profile sits, and the model resent the identical batch (live k3
    run, 2026-07-27). This is a modelling mistake, never a dialect — no geometry is
    repaired; when the profile sketch is in the SAME batch its radial extent is
    cheap, so the message names the exact offset that clears the axis.
    """
    idx_of = {fid: int(k[1:]) for k, fid in idmap.items()
              if isinstance(k, str) and k.startswith("$")
              and k[1:].isdigit() and isinstance(fid, str)}
    for s in fs:
        err = str(s.get("error") or "")
        if s.get("ok") or "zero-volume" not in err or "revolve" not in err:
            continue
        i = idx_of.get(s.get("id"))
        feat = ops[i].get("feature") if i is not None and i < len(ops) else None
        if not isinstance(feat, dict) or feat.get("type") != "revolve":
            continue
        refs = feat.get("refs") if isinstance(feat.get("refs"), dict) else {}
        axis = _datum_token(refs.get("axis")) or "axis.y"
        prof = refs.get("profile")
        sel = prof[0] if isinstance(prof, list) and prof else prof
        sk_name = (sel.get("sketch") if isinstance(sel, dict)
                   else sel if isinstance(sel, str) else None)
        sketch = None
        if isinstance(sk_name, str) and sk_name.startswith("$") and sk_name[1:].isdigit():
            j = int(sk_name[1:])
            f = ops[j].get("feature") if j < len(ops) else None
            sketch = f if isinstance(f, dict) and f.get("type") == "sketch" else None
        elif sk_name is not None:
            sketch = next((o["feature"] for o in ops
                           if isinstance(o, dict)
                           and isinstance(o.get("feature"), dict)
                           and o["feature"].get("type") == "sketch"
                           and o["feature"].get("name") == sk_name), None)
        extent = None
        plane = "plane.top"
        if sketch is not None:
            srefs = sketch.get("refs") if isinstance(sketch.get("refs"), dict) else {}
            plane = (_datum_token(srefs.get("plane"))
                     or _datum_token((sketch.get("params") or {}).get("plane"))
                     or "plane.top")
            extent = _sketch_radial_extent(sketch, plane, axis)
        if extent is None:
            s["error"] = err + (" | fix: move the profile so it sits strictly to ONE "
                                "side of the axis — no point on or across it")
            continue
        lo, hi = extent
        coord = "xy"[_RADIAL_COORD[(plane, axis)]]
        if lo > 0:
            s["error"] = err + (f" | the profile already clears the axis "
                                f"({coord} in [{lo:g}, {hi:g}] mm on {plane}) — the "
                                f"cause is the angle; use an angle well above 0")
        else:
            shift = 1.0 - lo
            s["error"] = err + (
                f" | fix: on {plane} the profile spans {coord} in [{lo:g}, {hi:g}] mm "
                f"and the axis ({axis}) lies along the sketch {coord}=0 line — offset "
                f"the profile so its minimum {coord} is > 0 (e.g. add {shift:g} mm to "
                f"every point's {coord}, giving [{lo + shift:g}, {hi + shift:g}])")


# add_features ARGUMENT-SHAPE normalizer (model-robustness).
#
# `ops=[{"op":"add_feature","feature":{…}}]` is the documented call and is passed through
# byte-identical. Everything ELSE a model actually writes is rewritten into it here rather
# than rejected, because a teaching error still burns a whole turn:
#   ops={…} / ops="[…]"          one op, or the array as a JSON string
#   feature= features= op=       the batch under the name the model reached for
#   operations= actions= ops_json=
#   type=… name=… diameter=…     ONE feature spread over flat top-level kwargs
#   name= identifier= part=      the DOCUMENT, when no feature type is in sight
# add_features takes a var-keyword parameter for exactly this reason: agent_turn's
# _reconcile_kwargs hands a var-kw tool its arguments UNTOUCHED instead of rejecting the
# unknown names, so the tool owns its own input dialect. Every rewrite is echoed in
# `interpreted`; genuinely ambiguous input raises a teaching error that names the accepted
# forms, and nothing is ever silently dropped.
_BATCH_ALIASES = ("features", "feature", "operations", "actions", "ops_json", "op")
_DOC_HANDLE_ALIASES = ("identifier", "part_name", "part", "document_id", "document", "doc",
                       "part_id", "docid", "target_doc", "name")
_PARAMS_ALIASES = ("params", "parameters", "param", "properties", "props", "attributes")
_FEATURE_NAME_ALIASES = ("feature", "identifier", "feature_name", "label", "name")
_BACKGROUND_ALIASES = ("async", "in_background", "run_in_background", "defer")
# The feature envelope the engine accepts beside "type" (session.cpp::kPrimitiveKeys plus
# the structural keys). Anything else on a flat call is a param.
_FEATURE_ENVELOPE_KEYS = frozenset({
    "type", "name", "params", "refs", "at", "at_offset", "axis", "axis_dir", "centered",
    "mode", "merge", "folder", "id", "suppressed", "body", "dir",
})
_OP_ORDER_KEYS = ("before", "after")
# DESIGN INTENT, not geometry. A model routinely annotates its build call with why it chose
# a number; none of these is a parameter of anything. Failing the whole build over an
# annotation is the exact turn-burning behaviour this normalizer exists to kill — so they
# are accepted, ignored, and reported.
_COMMENTARY_KEYS = frozenset({
    "purpose", "basis", "rationale", "reason", "why", "intent", "design_intent",
    "justification", "note", "notes", "comment", "comments", "description", "summary",
    "explanation", "requirement", "requirements", "acceptance", "acceptance_criteria",
    "criteria", "context", "assumption", "assumptions", "citation", "confidence",
    "clearance", "goal", "objective", "source", "reference",
})
_ADD_FEATURES_ACCEPTS = (
    'add_features accepts ops=[{"op":"add_feature","feature":{"type":"box","name":"Block",'
    '"params":{"length":40,"width":30,"height":20}}}] (the canonical batch), '
    'doc_id="doc-…" (an open part\'s NAME also resolves) and background=true. The batch may '
    "also arrive as feature=/features=/op=/operations=/actions=/ops_json=, as one op dict, "
    "as a JSON string, or as ONE feature spread over top-level kwargs "
    '(type=…, name=…, params={…}). Call cad_guide(topic="ops") for the op vocabulary.'
)


def _jsonify(v: Any) -> Any:
    """Tuples/sets from a Python literal -> JSON-shaped lists."""
    if isinstance(v, (list, tuple, set)):
        return [_jsonify(x) for x in v]
    if isinstance(v, dict):
        return {str(k): _jsonify(x) for k, x in v.items()}
    return v


def _as_batch(value: Any, where: str) -> Optional[list]:
    """Any container a model reaches for -> a list of ops. None: not a batch at all."""
    if isinstance(value, list):
        return value
    if isinstance(value, dict):
        return [value]
    if isinstance(value, str):
        s = value.strip()
        if s[:1] not in ("[", "{"):
            return None  # a bare word — a NAME, not a batch
        try:
            parsed = json.loads(s)
        except ValueError as e:
            # A Python REPR of the same structure ("[{'op': 'add_feature', …}]") is the
            # other thing models emit when told "send JSON"; it is unambiguous, so read it
            # rather than burn the turn. Only genuine pseudo-code falls through to the error.
            import ast  # noqa: PLC0415 — failure path only
            try:
                lit = ast.literal_eval(s)
            except (ValueError, SyntaxError, TypeError, MemoryError, RecursionError):
                lit = None
            if not isinstance(lit, (list, tuple, dict)):
                raise ValueError(
                    f"{where} is a string that parses as neither JSON nor a Python literal "
                    f"({e}). Send a real JSON array: "
                    f'ops=[{{"op":"add_feature","feature":{{"type":"box","name":"Block",'
                    f'"params":{{"length":40,"width":30,"height":20}}}}}}].') from None
            parsed = _jsonify(lit)
        return parsed if isinstance(parsed, list) else [parsed]
    return None


def _batch_from_flat_kwargs(kw: dict, notes: list) -> Optional[list]:
    """ONE feature (or one op) spread over top-level kwargs -> a one-op batch.

    Consumes the keys it uses out of *kw*; returns None when the call names neither an op
    nor a feature type (the caller then reports the leftovers).
    """
    docops = _doc_op_vocab()
    ftypes = _feature_type_vocab()

    op_key = op_word = None
    for k in ("op", "operation", "action", "kind"):
        v = kw.get(k)
        if isinstance(v, str) and v.strip():
            op_key, op_word = k, v.strip()
            break
    type_word = kw.get("type") if isinstance(kw.get("type"), str) else None
    type_word = type_word.strip() if type_word and type_word.strip() else None
    if not op_word and not type_word:
        return None

    # A doc op spelled flat: {"op":"delete_feature","id":"f2"}.
    if op_word and op_word in docops and not type_word:
        kw.pop(op_key, None)
        rest = {k: kw.pop(k) for k in list(kw)}
        notes.append(f'interpreted the flat call as ops=[{{"op":"{op_word}", …}}] — '
                     f"add_features always takes a LIST of ops")
        return [_normalize_op_target({"op": op_word, **rest}, op_word, notes)]

    ftype = type_word or op_word
    if op_word and not type_word:
        kw.pop(op_key, None)
        # Canonicalize HERE so the echoed note names the type the engine will see; an
        # unresolvable word is left verbatim for _retype_feature's teaching error.
        ftype = _canon_feature_type(op_word, ftypes) or op_word
        notes.append(f'interpreted {op_key}="{op_word}" as feature type "{ftype}" — '
                     f"a feature type is not an op name")
    else:
        kw.pop("type", None)

    feature: dict = {"type": ftype}
    params: dict = {}
    for pk in _PARAMS_ALIASES:
        v = kw.pop(pk, None)
        if isinstance(v, dict):
            params.update(v)
            if pk != "params":
                notes.append(f"interpreted {pk}= as the feature's params")
        elif v is not None:
            kw[pk] = v  # not a mapping — fall through to the leftover report

    order = {k: kw.pop(k) for k in _OP_ORDER_KEYS if k in kw}
    for k in list(kw):
        if k in _FEATURE_ENVELOPE_KEYS and k != "type":
            feature[k] = kw.pop(k)
    if not feature.get("name"):
        for k in _FEATURE_NAME_ALIASES:
            v = kw.get(k)
            if isinstance(v, str) and v.strip():
                feature["name"] = v.strip()
                kw.pop(k)
                notes.append(f'interpreted {k}="{v}" as the feature name')
                break
    folded = sorted(kw)
    for k in folded:
        params[k] = kw.pop(k)
    if params or "params" in feature:
        feature["params"] = {**params, **(feature.get("params") or {})}
    if folded:
        notes.append("read top-level " + ", ".join(folded) + " as the feature's params")
    notes.append(
        'interpreted a bare feature spec as one add_feature op; the canonical form is '
        'ops=[{"op":"add_feature","feature":{…}}]')
    return [{"op": "add_feature", "feature": feature, **order}]


def _normalize_add_features_args(ops: Any, doc_id: Optional[str], extra: dict,
                                 notes: list) -> tuple:
    """-> (ops list, doc_id, background_override). Raises ValueError to TEACH, never guesses."""
    supplied = {k: v for k, v in (extra or {}).items() if v is not None}
    background = None
    for k in _BACKGROUND_ALIASES:
        if k in supplied:
            background = bool(supplied.pop(k))
            notes.append(f"interpreted {k}= as background=")

    batches: list = []
    if ops is not None:
        primary = _as_batch(ops, "ops")
        if primary is None:
            raise ValueError(
                f"ops must be a list of ops — got {type(ops).__name__} {ops!r}. "
                + _ADD_FEATURES_ACCEPTS)
        if not isinstance(ops, list):
            notes.append(f"read ops={type(ops).__name__} as a one-element op list"
                         if isinstance(ops, dict) else "parsed the ops JSON string")
        batches.append(("ops", primary))
    for key in _BATCH_ALIASES:
        if key not in supplied:
            continue
        batch = _as_batch(supplied[key], key)
        if batch is None:
            continue  # a bare word under an alias name — a NAME; resolved further down
        supplied.pop(key)
        batches.append((key, batch))
        notes.append(f"interpreted {key}= as ops= — the batch parameter is called `ops`")
    if len(batches) > 1:
        head_label, head = batches[0]
        clashing = [lbl for lbl, b in batches[1:] if b != head]
        if clashing:
            raise ValueError(
                f"add_features() got DIFFERENT op batches under "
                f"{', '.join([head_label] + clashing)} and cannot tell which one to build. "
                f"Send exactly one, under `ops`. " + _ADD_FEATURES_ACCEPTS)
        notes.append(f"ignored duplicate batch(es) under "
                     f"{', '.join(lbl for lbl, _ in batches[1:])} (identical to {head_label})")

    commentary = [k for k in sorted(supplied) if _slug(k) in _COMMENTARY_KEYS]
    for k in commentary:
        supplied.pop(k)
    if commentary:
        notes.append("ignored " + ", ".join(commentary) + " — design intent/commentary, not "
                     "modeling parameters; record reasoning with ledger_note()")

    final = batches[0][1] if batches else _batch_from_flat_kwargs(supplied, notes)

    for key in _DOC_HANDLE_ALIASES:
        v = supplied.get(key)
        if not (isinstance(v, str) and v.strip()):
            continue
        supplied.pop(key)
        if doc_id and str(doc_id).strip() != v.strip():
            raise ValueError(
                f'add_features() got doc_id="{doc_id}" AND {key}="{v}", which name different '
                f"documents. Pass the target part once, as doc_id (its id or its exact name).")
        if not doc_id:
            doc_id = v.strip()
            notes.append(
                f'interpreted {key}="{v}" as doc_id — add_features targets a DOCUMENT and an '
                f"open part's name resolves to its doc_id; a FEATURE's name goes in "
                f"feature.name inside an op")
        break

    if supplied:
        raise ValueError(
            f"add_features() got argument(s) it cannot place: {', '.join(sorted(supplied))}. "
            + _ADD_FEATURES_ACCEPTS)
    if final is None:
        raise ValueError("add_features() was called with no ops. " + _ADD_FEATURES_ACCEPTS)
    return final, doc_id, background



_NATIVE_FILE_REPLY_LIMIT = 32_768
_NATIVE_FILE_PLAN_LIMIT = 16 * 1024 * 1024


def _native_file_path(value: Any, field: str, *, native: bool = False) -> str:
    """Resolve and authorize a file through the existing filesystem jail.

    The jail is CHUDWARE_FS_ROOT, else the turn's project folder, as for
    add_features(ops_file=) (#441): with no FS root every native file tool refused."""
    from .fs_tools import _canonical_target, _project_root

    if not isinstance(value, str) or not value.strip() or "\0" in value:
        raise ValueError(f"{field} must be a non-empty path string")
    if not Path(value).is_absolute():
        raise ValueError(f"{field} must be an absolute path")
    target, blocked = _canonical_target(value, allow_missing=True, root=_project_root())
    if blocked:
        raise cb.CoreError(blocked["hint"], code=blocked["reason"],
                           detail={"field": field})
    assert target is not None
    if native and target.suffix.lower() != ".step+":
        raise ValueError(f"{field} must name a native .step+ file")
    return str(target)


def _native_report_path(value: str) -> str:
    if isinstance(value, str) and os.path.lexists(value):
        raise FileExistsError("output_path already exists; choose a new .json file")
    path = _native_file_path(value, "output_path")
    if Path(path).suffix.lower() != ".json":
        raise ValueError("output_path must end in .json (never a native CAD file)")
    if os.path.lexists(path):
        raise FileExistsError("output_path already exists; choose a new .json file")
    if not Path(path).parent.is_dir():
        raise ValueError("output_path parent directory must already exist")
    return path


def _apply_redundant(ops: list, redundant: Any, interpreted: list) -> list:
    """Give every primitive boss in the batch redundant=<value> unless it sets its own."""
    if redundant not in ("keep", "fail"):
        raise ValueError(f'add_features: redundant must be "keep" or "fail" (got {redundant!r})')
    tagged = 0
    for op in ops:
        if not isinstance(op, dict) or _slug(op.get("op")) != "add_feature":
            continue
        feature = op.get("feature")
        if not isinstance(feature, dict) or feature.get("type") not in _PRIMITIVE_TYPES:
            continue
        params = feature.get("params") if isinstance(feature.get("params"), dict) else {}
        mode = feature.get("mode", params.get("mode", "boss"))
        if mode == "cut" or "redundant" in feature or "redundant" in params:
            continue
        feature["redundant"] = redundant
        tagged += 1
    if tagged and redundant == "keep":
        interpreted.append(f'redundant="keep" on {tagged} primitive boss(es)')
    return ops


def _recipe_names(ops: list) -> list:
    """The feature names an add_features batch creates, in order (unnamed features skipped)."""
    names = []
    for op in ops:
        if not isinstance(op, dict):
            continue
        kind = _slug(op.get("op") if op.get("op") is not None else op.get("type"))
        if kind != "add_feature":
            continue
        feature = op.get("feature") if isinstance(op.get("feature"), dict) else op
        name = feature.get("name")
        if isinstance(name, str) and name.strip():
            names.append(name.strip())
    return names


def _recipe_match(names: list, entry: dict) -> dict:
    """Compare a saved file's feature tree with the features a recipe builds."""
    built = [str(f.get("name") or f.get("label") or "") for f in entry.get("features") or []
             if isinstance(f, dict)]
    have, want = set(built), set(names)
    missing = [n for n in names if n not in have]
    extra = [n for n in built if n and n not in want]
    return {"matches": not missing and not extra and len(built) == len(names),
            "recipe_features": len(names), "file_features": len(built),
            "missing": missing[:20], "missing_count": len(missing),
            "extra": extra[:20], "extra_count": len(extra)}


def _native_file_reply(result: dict, output_path: Optional[str] = None) -> str:
    """Keep native outcomes intact in an artifact; bound only the chat projection."""
    text = json.dumps(result, ensure_ascii=True, indent=2)
    report_error = None
    if output_path:
        try:
            # Recheck symlinks/root immediately before the exclusive report write.
            output_path = _native_report_path(output_path)
            with open(output_path, "x", encoding="utf-8") as stream:
                stream.write(text)
                stream.write("\n")
        except Exception as exc:  # noqa: BLE001 — native writes may already have succeeded
            report_error = str(exc)[:512]
    if not output_path and len(text) <= _NATIVE_FILE_REPLY_LIMIT:
        return _dumps(result)
    files = result.get("files", [])
    failures = result.get("failures", [])
    summary = {
        "ok": result.get("ok", False),
        "action": result.get("action"),
        "file_count": len(files),
        "succeeded_count": sum(isinstance(f, dict) and f.get("ok") is True for f in files),
        "failed_count": sum(isinstance(f, dict) and f.get("ok") is False for f in files),
        "failure_count": len(failures),
        "full_result_in_response": False,
    }
    preview = []
    for failure in failures[:5]:
        failure_text = json.dumps(failure)
        if len(failure_text) > 1024:
            preview.append({"preview": failure_text[:1024], "truncated": True})
        else:
            preview.append(failure)
    summary["failures_preview"] = preview
    summary["failures_omitted"] = max(0, len(failures) - len(preview))
    availability = result.get("direct_reference_availability")
    if isinstance(availability, dict):
        summary["direct_reference_availability"] = availability
        missing_preview = []
        for file in files:
            if not isinstance(file, dict) or file.get("status") != "written":
                continue
            for ref in file.get("dependency_rewrites", []):
                if (not isinstance(ref, dict) or not ref.get("required", True)
                        or ref.get("destination_exists") is not False):
                    continue
                if len(missing_preview) == 5:
                    break
                missing_preview.append({
                    "file": str(file.get("destination", ""))[:256],
                    "json_pointer": str(ref.get("json_pointer", ""))[:256],
                    "source_exists": ref.get("exists"),
                    "destination": str(ref.get("destination_resolved_path", ""))[:256],
                })
            if len(missing_preview) == 5:
                break
        summary["missing_direct_references_preview"] = missing_preview
        summary["missing_direct_references_omitted"] = max(
            0, availability.get("missing_count", 0) - len(missing_preview))
        if result.get("direct_reference_warning"):
            summary["direct_reference_warning"] = result["direct_reference_warning"]
    if output_path and report_error is None:
        summary.update(output_path=output_path, report_written=True)
    else:
        summary["report_written"] = False
        summary["hint"] = ("Full metadata omitted. Inspect smaller path batches or supply "
                           "a new guarded output_path to inspect_native_files.")
        if report_error:
            # Do not turn completed native relocations into an apparent no-write refusal.
            summary.update(native_ok=result.get("ok", False), ok=False,
                           report_error=report_error, requested_output_path=output_path)
            summary["hint"] = ("Native outcomes above remain valid; report persistence failed. "
                               "Inspect the destinations before retrying any relocation.")
    for key in ("error", "reason", "message", "code"):
        if key in result:
            summary[key] = str(result[key])[:512]
    return _dumps(summary)


def _native_file_error(exc: Exception, action: str) -> str:
    text = _err(exc)
    if len(text) <= _NATIVE_FILE_REPLY_LIMIT:
        return text
    return _dumps({"ok": False, "action": action, "error": str(exc)[:2048],
                   "code": str(getattr(exc, "code", ""))[:256], "error_detail_omitted": True})


def _material_save_warnings(doc_id: str) -> list:
    """material_unset warnings for a saved part or assembly (never blocks the save)."""
    try:
        tree = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("tree")
    except cb.CoreError as exc:
        if exc.code == "engine_connection_lost":
            raise
        return []
    if isinstance(tree, dict) and tree.get("components"):
        unset = _components_without_material(doc_id)
        return ([f"material_unset: {_components_without_material_warning(unset)}"]
                if unset else [])
    return [f"material_unset: {MATERIAL_UNSET_HINT}"] if _tree_material_placeholder(tree) else []


def _native_plan_object(pairs: list[tuple[str, Any]]) -> dict:
    """Reject duplicate JSON keys, especially silently overwritten path-map entries."""
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError(f"relocation plan contains a duplicate JSON key: {key[:200]}")
        obj[key] = value
    return obj


_NATIVE_READ_SECTIONS = (
    "features", "components", "mates", "explode", "material", "body_materials",
    "appearances", "face_appearances", "meta", "equations", "configurations",
    "rollback_after", "studies",
)


def _native_read_bounded(value: Any) -> Any:
    """Keep large embedded payloads out of the model's tool response."""
    if isinstance(value, str):
        return f"<{len(value)} chars omitted>" if len(value) > 2000 else value
    if isinstance(value, dict):
        return {key: _native_read_bounded(item) for key, item in value.items()}
    if isinstance(value, list):
        return [_native_read_bounded(item) for item in value]
    return value


def _native_read_rows(rows: Any, keys: tuple[str, ...],
                      ids: Optional[list[str]] = None) -> list[dict]:
    return [
        {key: row[key] for key in keys if key in row}
        for row in rows if isinstance(row, dict) and
        (ids is None or row.get("id") in ids)
    ]


def _native_read_file(path: str, sections: Optional[list[str]],
                      feature_ids: Optional[list[str]], component_ids: Optional[list[str]],
                      include_params: bool) -> str:
    if sections is not None and not isinstance(sections, list):
        return _dumps({"ok": False, "code": "unknown_section",
                       "error": f"sections must be a list of section names, got {sections!r}. "
                                f"Valid sections: {', '.join(_NATIVE_READ_SECTIONS)}",
                       "valid_sections": list(_NATIVE_READ_SECTIONS)})
    unknown = [section for section in sections or ()
               if not isinstance(section, str) or section not in _NATIVE_READ_SECTIONS]
    if unknown:
        suggestions = {
            str(section): close[0]
            for section in unknown
            if (close := difflib.get_close_matches(str(section), _NATIVE_READ_SECTIONS,
                                                   n=1, cutoff=0.5))
        }
        return _dumps({"ok": False, "code": "unknown_section",
                       "error": f"Unknown section(s): {unknown!r}"
                                + (f" (did you mean {suggestions!r}?)" if suggestions else "")
                                + f". Valid sections: {', '.join(_NATIVE_READ_SECTIONS)}",
                       "unknown_sections": unknown,
                       "did_you_mean": suggestions,
                       "valid_sections": list(_NATIVE_READ_SECTIONS)})
    try:
        if isinstance(path, str) and path.strip() and not Path(path).is_absolute():
            from .fs_tools import _canonical_target, _project_root
            target, blocked = _canonical_target(path, allow_missing=True, root=_project_root())
            if blocked:
                raise cb.CoreError(blocked["hint"], code=blocked["reason"],
                                   detail={"field": "path"})
            assert target is not None
            path = str(target)
        path = _native_file_path(path, "path", native=True)
        with file_lock.open_shared(path) as stream, zipfile.ZipFile(stream) as archive:
            try:
                document = json.loads(read_member(archive, "document.json"))
            except KeyError:
                return _dumps({"ok": False, "code": "missing_document",
                               "error": "Native file is missing document.json"})
            except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                return _dumps({"ok": False, "code": "bad_document_json",
                               "error": f"Invalid document.json: {exc}"})
    except (zipfile.BadZipFile, zipfile.LargeZipFile) as exc:
        return _dumps({"ok": False, "code": "invalid_zip",
                       "error": f"Not a valid .step+ ZIP container: {exc}"})
    except Exception as exc:  # noqa: BLE001
        return _err(exc)
    if not isinstance(document, dict):
        return _dumps({"ok": False, "code": "bad_document_json",
                       "error": "document.json must contain a JSON object"})
    schema = document.get("schema")
    if schema not in ("aicad.part/1", "aicad.asm/1"):
        return _dumps({"ok": False, "code": "unsupported_schema",
                       "error": f"Unsupported part/assembly document schema: {schema!r}"})
    selected = set(_NATIVE_READ_SECTIONS if sections is None else sections)
    features = document.get("features") or []
    components = document.get("components") or []
    mates = document.get("mates") or []
    result = {
        "ok": True, "path": path, "schema": schema, "id": document.get("id"),
        "name": document.get("name"), "units": document.get("units"),
        "kind": "assembly" if schema == "aicad.asm/1" else "part",
        "counts": {
            "features": len(features), "components": len(components),
            "mates": len(mates),
            "bodies_with_material": len(document.get("body_materials") or {}),
            "appearances": len(document.get("appearances") or {}),
        },
    }
    if "features" in selected:
        keys = ("id", "type", "name", "suppressed", "folder", "refs")
        if include_params:
            keys += ("params",)
        result["features"] = _native_read_rows(features, keys, feature_ids)
    if "components" in selected:
        from .cad_asm_tools import resolve_component_source  # noqa: PLC0415
        rows = _native_read_rows(
            components, ("id", "name", "source", "transform", "fixed",
                         "suppressed", "hidden"), component_ids)
        # A stored relative source is relative to THIS file's folder. Report the absolute
        # file next to it, so a caller can insert the same file into another assembly
        # (2026-10-10: `parts/redesign/...` copied into a new assembly missed the file).
        base = os.path.dirname(path)
        for row in rows:
            source = row.get("source")
            stored = source.get("path") if isinstance(source, dict) else None
            if isinstance(stored, str) and stored:
                row["source_resolved"] = resolve_component_source(stored, base)
        result["components"] = rows
    if "mates" in selected:
        result["mates"] = _native_read_rows(
            mates, ("id", "type", "align", "suppressed", "refs", "value"))
    for section in _NATIVE_READ_SECTIONS:
        if section in selected and section not in {
                "features", "components", "mates", "configurations", "studies"}:
            result[section] = document.get(section)
    if "configurations" in selected:
        result["configurations"] = document.get("configurations", [])
        result["active_configuration"] = document.get("active_configuration")
    if "studies" in selected:
        result["studies"] = [
            {"id": study.get("id"), "name": study.get("name"),
             "kind": study.get("kind", study.get("type"))}
            for study in (document.get("studies") or []) if isinstance(study, dict)
        ]
    return _dumps(_native_read_bounded(result))


#: get_part(summary=True): a list longer than _SUMMARY_LIST_MAX keeps its first
#: _SUMMARY_LIST_KEEP items, and the feature records the cut in `truncated_lists`.
_SUMMARY_LIST_MAX = 64
_SUMMARY_LIST_KEEP = 16
#: get_part(summary=True) size caps (JSON characters). A feature whose trimmed params
#: exceed _SUMMARY_PARAMS_MAX_CHARS keeps only params of at most _SUMMARY_PARAM_MAX_CHARS
#: each (the rest named in params_elided); once the page's params reach
#: _SUMMARY_BUDGET_CHARS, later features carry no params (params_omitted). HERC audit:
#: summaries of 115-230 KB overflowed the client.
_SUMMARY_PARAMS_MAX_CHARS = 4000
_SUMMARY_PARAM_MAX_CHARS = 200
_SUMMARY_BUDGET_CHARS = 20000


def _non_body_edit_context(ops: list, tree: dict, id_map: dict) -> Optional[dict]:
    """Describe sketch/mate-only edits and the sketches' actual current consumers."""
    features = tree.get("features")
    features = features if isinstance(features, list) else None
    by_id = {f.get("id"): f for f in features or [] if isinstance(f, dict)}
    operations = []
    sketch_ids = []
    for i, op in enumerate(ops):
        if not isinstance(op, dict):
            return None
        kind = str(op.get("op") or "")
        feature = op.get("feature")
        sid = op.get("sketch")
        sid = id_map.get(sid, sid) if isinstance(sid, str) else None
        if kind == "add_feature" and isinstance(feature, dict):
            ftype = _slug(feature.get("type"))
            if ftype not in ("sketch", "sketch3d"):
                return None
            kind = f"add_{ftype}"
            sid = id_map.get(f"${i}")
        elif kind == "edit_feature":
            target = op.get("id")
            target = id_map.get(target, target) if isinstance(target, str) else None
            if _slug((by_id.get(target) or {}).get("type")) not in ("sketch", "sketch3d"):
                return None
            sid = target
        elif not (kind.startswith("sketch_") or kind.startswith("asm_") and "mate" in kind):
            return None
        if kind not in operations:
            operations.append(kind)
        if isinstance(sid, str) and not sid.startswith("$") and sid not in sketch_ids:
            sketch_ids.append(sid)
    if not operations:
        return None
    context: dict = {"operations": operations}
    if sketch_ids and features is not None:
        from services.mcp.ascii2d import sketch_feeds_feature, sketch_profile_usage
        context["sketches"] = [
            {"id": sid, "feeds_feature": sketch_feeds_feature(features, sid),
             "usage": sketch_profile_usage(features, sid)} for sid in sketch_ids]
    return context


def _invalid_body_warning(exact: Any) -> Optional[str]:
    """Warning text when the engine's post-op validity pass flagged a body, else None."""
    bad = (exact or {}).get("invalid_bodies") if isinstance(exact, dict) else None
    if not isinstance(bad, list) or not bad:
        return None
    return ("result body invalid (brep_check): BRepCheck reports invalid topology on "
            f"{len(bad)} body(ies); it may not render or tessellate and downstream ops can "
            "fail. Run check_geometry_health, then undo/edit the last feature (smaller "
            "radius, different edges or tolerance).")


def _adjusted_dress(features: list) -> list:
    """Structured fillet auto-adjustments from the engine's feature `data.fillet` records."""
    rows = []
    for f in features:
        fil = (f.get("data") or {}).get("fillet") if isinstance(f.get("data"), dict) else None
        if not isinstance(fil, dict) or fil.get("adjustment") in (None, "none"):
            continue
        req = (fil.get("requested") or {}).get("radius")
        eff = (fil.get("effective") or {}).get("radius")
        if not (isinstance(req, (int, float)) and isinstance(eff, (int, float)) and req > 0):
            continue
        rows.append({"id": f.get("id"), "adjusted": True, "requested_radius": req,
                     "applied_radius": eff,
                     "change_fraction": round(abs(eff - req) / req, 4)})
    return rows


def _warning_changes(before: Optional[dict], features: list) -> dict:
    current = [{"id": f.get("id"), "warning": f["warning"]}
               for f in features if f.get("warning")]
    statuses = (before.get("rebuild") or {}).get("feature_status") if before else None
    if not isinstance(statuses, list):
        return {"warnings_unclassified": current} if current else {}
    previous = {(f.get("id"), str(f.get("warning"))) for f in statuses
                if isinstance(f, dict) and f.get("warning")}
    old = [f for f in current if (f["id"], str(f["warning"])) in previous]
    new = [f for f in current if (f["id"], str(f["warning"])) not in previous]
    return {key: value for key, value in
            (("new_warnings", new), ("preexisting_warnings", old)) if value}


def _physical_solid_count(world_bodies: Any) -> Optional[int]:
    """Count actual solids, including multiple solids in one compiled shape entry."""
    if not isinstance(world_bodies, dict) or not isinstance(world_bodies.get("bodies"), list):
        return None
    rows = world_bodies["bodies"]
    if any(not isinstance(row, dict) or not isinstance(row.get("source_ordinals"), list)
           for row in rows):
        return None
    return sum(len(row["source_ordinals"]) for row in rows)


def _engine_reply_failure(reply: Any) -> Optional[dict]:
    """The engine's refusal of an edit, or None when it accepted the edit.

    The engine reports a rejected edit IN-BAND instead of raising: ``rejected_tree`` (an
    atomic compile rejection — the document is unchanged), ``rebuild.ok: false``,
    ``geometry_state: "incomplete"``, or ``rebuild.feature_status`` rows with ``ok: false``.
    ``error`` carries the engine's own per-feature reasons verbatim; ``applied`` says whether
    the document kept the edit.
    """
    if not isinstance(reply, dict):
        return {"ok": False, "applied": None, "revision": None,
                "error": "the engine returned no reply, so the edit cannot be confirmed"}
    rebuild = reply.get("rebuild") if isinstance(reply.get("rebuild"), dict) else {}
    rows = rebuild.get("feature_status")
    failed = ([row for row in rows if isinstance(row, dict) and row.get("ok") is False]
              if isinstance(rows, list) else [])
    rejected = reply.get("rejected_tree") is not None
    if not (rejected or failed or reply.get("ok") is False or rebuild.get("ok") is False
            or reply.get("geometry_state") == "incomplete"):
        return None
    reasons = [f"{row.get('id') or '?'}: {str(row.get('error') or '').strip() or 'no reason reported'}"
               for row in failed]
    why = ("; ".join(reasons) or str(reply.get("error") or "").strip()
           or "no per-feature reason reported")
    head = ("the engine rejected the edit and left the document unchanged" if rejected
            else "the edit left the rebuild failing")
    return {"ok": False,
            "applied": not rejected and reply.get("ok") is not False,
            "revision": reply.get("revision"),
            "error": f"{head} — {why}"}


def _revision_mismatch(doc_id: str, expected: int, current: Any) -> dict:
    """add_features(expect_revision=…) refusal: the document moved since that revision."""
    return {
        "ok": False, "code": "revision_mismatch", "doc_id": doc_id, "applied": False,
        "expected_revision": expected, "current_revision": current,
        "error": (f"not applied: expect_revision={expected}, but the document is at revision "
                  f"{current}. It changed since then — an earlier attempt of this call may "
                  "already have landed."),
        "hint": ("read get_part(doc_id, summary=True) to see whether the edit is already "
                 "there; resend with expect_revision=<current_revision> only if it is still "
                 "needed."),
    }


#: add_features features[] rows keep `data` only up to this many JSON characters; the
#: fillet report (requested/effective radii) is always kept. HERC audit: batch replies
#: reached 65 KB, mostly per-feature data nobody reads in the reply.
_FEATURE_DATA_MAX_CHARS = 600
_FEATURE_DATA_ALWAYS = ("fillet",)
#: overlap_warnings.pairs kept in an add_features reply (pairs_total reports the rest).
_OVERLAP_PAIRS_MAX = 20
#: What each eval_feature_overlap `concern` means, for the add_features reply.
_OVERLAP_CONCERNS = {
    "boss_removed": "a later cut removes the whole boss",
    "cut_filled": "a later boss fills the whole cut",
    "boss_redundant": "one boss lies wholly inside the other, so it adds nothing",
    "cut_redundant": "one cut lies wholly inside the other, so it removes nothing more",
}


def _overlap_feedback(ov: dict, terminal_id: str) -> dict:
    """`overlap_warnings` for an add_features reply: only overlaps that make a feature moot.

    Fused bosses and cuts overlap their tools by design, so ordinary pairs are not reported
    here (check_feature_overlap lists them all). A pair is kept when the engine marks a
    `concern`: one tool lies wholly inside the other. `dead_features` means "owns no
    surviving face", and a later feature in the same batch legitimately takes ownership
    from upstream ones (box -> chamfer), so only the batch's last feature can be reported
    dead here."""
    pairs = [p for p in (ov.get("pairs") or []) if isinstance(p, dict) and p.get("concern")]
    dead = [fid for fid in (ov.get("dead_features") or []) if fid == terminal_id]
    if not pairs and not dead:
        return {}
    shown = pairs[:_OVERLAP_PAIRS_MAX]
    parts = []
    if pairs:
        first = pairs[0]
        parts.append(f"{len(pairs)} feature pair(s) where one tool lies wholly inside the other"
                     + (f" (showing {len(shown)})" if len(shown) < len(pairs) else "")
                     + f"; e.g. {first.get('a_name')} / {first.get('b_name')}: "
                     + _OVERLAP_CONCERNS.get(first["concern"], first["concern"]))
    if dead:
        parts.append(f"{dead[0]} owns no surviving face in the final part")
    return {"overlap_warnings": {
        "summary": "; ".join(parts) + ".",
        "pairs": [{k: p.get(k) for k in ("a", "b", "a_name", "b_name", "concern", "volume_mm3")}
                  for p in shown],
        **({"pairs_total": len(pairs)} if len(pairs) > len(shown) else {}),
        "dead_features": dead,
        "note": "Volumes are intersections of the pre-boolean tools. check_feature_overlap() "
                "lists every overlapping pair.",
    }}


def _attachment_feedback(att: dict) -> dict:
    """`attachment_warnings` for an add_features reply: the flagged features, plus the ids
    the check could not judge (its summary points at `not_checked`)."""
    bad = att.get("features") or []
    not_checked = att.get("not_checked") or []
    if att.get("ok") is not False or not bad:
        return {}
    warn = {"summary": att.get("summary"),
            "features": [{k: e.get(k) for k in ("feature_id", "verdict", "detail", "location")}
                         for e in bad]}
    if not_checked:
        warn["not_checked"] = not_checked
        reasons = att.get("not_checked_reasons")
        if isinstance(reasons, dict) and reasons:
            warn["not_checked_reasons"] = reasons
    fix = ("its at/axis placement or size" if bad[0].get("type") in _PRIMITIVE_TYPES
           else "its sketch plane/profile")
    warn["next"] = (f'render_part(target="{bad[0]["feature_id"]}") — perspective close-up '
                    f"of the flagged feature; fix {fix}, then re-check")
    return {"attachment_warnings": warn}


def _compact_feature_rows(rows: list) -> None:
    """Elide bulky per-feature `data` in place; get_part(feature_ids=…) has the full record."""
    for row in rows:
        if not isinstance(row, dict) or "data" not in row:
            continue
        data = row["data"]
        if data is None:
            del row["data"]
            continue
        try:
            size = len(json.dumps(data, default=str))
        except Exception:  # noqa: BLE001
            continue
        if size <= _FEATURE_DATA_MAX_CHARS:
            continue
        kept = ({k: data[k] for k in _FEATURE_DATA_ALWAYS if k in data}
                if isinstance(data, dict) else {})
        if kept:
            row["data"] = kept
        else:
            del row["data"]
        row["data_elided_chars"] = size


#: A reply lists every feature row only up to this many; beyond it, healthy rows the batch
#: did not touch collapse into `unchanged_ok_features`. TBOT audit (2026-11-17): an
#: 86-feature part re-sent all 86 rows on every one-field edit (~17 KB per reply).
_FEATURE_ROWS_FULL_MAX = 12


def _batch_touched_ids(ops: list, id_map: dict) -> set:
    """Feature ids a batch authored (id_map) or named in an op (edit/suppress/delete/...)."""
    touched = {v for v in (id_map or {}).values() if isinstance(v, str)}
    for op in ops or ():
        if not isinstance(op, dict):
            continue
        for key in ("id", "feature_id", "target", "feature"):
            value = op.get(key)
            if isinstance(value, str):
                touched.add((id_map or {}).get(value, value))
        for value in op.get("ids") or ():
            if isinstance(value, str):
                touched.add((id_map or {}).get(value, value))
    return touched


def _trim_untouched_rows(out: dict, ops: list, id_map: dict) -> None:
    """Drop healthy, untouched rows from a long features[] list (in place); count them."""
    rows = out.get("features")
    if not isinstance(rows, list) or len(rows) <= _FEATURE_ROWS_FULL_MAX:
        return
    touched = _batch_touched_ids(ops, id_map)
    kept = [row for row in rows if not isinstance(row, dict) or row.get("id") in touched
            or not row.get("ok", True) or row.get("error") or row.get("warning")
            or row.get("rolled_back")]
    if len(kept) < len(rows):
        out["features"] = kept
        out["unchanged_ok_features"] = len(rows) - len(kept)


#: Ops a "cut-only" batch may carry besides its cut features, for the cut safety net.
_CUT_CHECK_NEUTRAL_TYPES = frozenset({
    "sketch", "sketch3d", "datum", "datum_plane", "datum_axis", "datum_point",
    "plane", "axis", "point", "reference_plane"})


def _cut_batch_feature_ids(ops: list, id_map: dict) -> Optional[list]:
    """Ids of the mode:"cut" features when the batch only cuts (plus sketches/datums and
    their auto-define), else None — mixed batches change volume/solids for other reasons."""
    cuts = []
    for i, op in enumerate(ops):
        if not isinstance(op, dict):
            return None
        if op.get("op") == "sketch_fully_define":
            continue
        feat = op.get("feature") if op.get("op") == "add_feature" else None
        if not isinstance(feat, dict):
            return None
        ftype = str(feat.get("type") or "").strip().lower()
        params = feat.get("params") if isinstance(feat.get("params"), dict) else {}
        if str(params.get("mode") or "").strip().lower() == "cut":
            cuts.append(id_map.get(f"${i}") or f"${i}")
        elif ftype not in _CUT_CHECK_NEUTRAL_TYPES:
            return None
    return cuts or None


def _stray_near_picks(ops: list, id_map: dict, bbox: Any) -> dict:
    """Features whose ref is "whatever is nearest" a point well outside the part, by id.

    Such a pick is a guess about where the part is, and the engine still answers it: a fillet
    asked for the inside corner of a bracket that extends the other way landed on an outer
    edge, with nothing said. A query with any other condition may aim from outside on purpose.
    """
    if not isinstance(bbox, dict) or not (bbox.get("min") and bbox.get("max")):
        return {}
    lo, hi = bbox["min"], bbox["max"]
    stray: dict = {}
    for i, op in enumerate(ops):
        if not isinstance(op, dict) or op.get("op") not in ("add_feature", "edit_feature"):
            continue
        body = op["feature"] if isinstance(op.get("feature"), dict) else op
        refs = body.get("refs")
        fid = op.get("id") if op["op"] == "edit_feature" else id_map.get(f"${i}")
        for ref in (refs.values() if isinstance(refs, dict) else ()):
            for query in (ref if isinstance(ref, list) else [ref]):
                near = query.get("near") if isinstance(query, dict) else None
                if (not isinstance(near, list) or len(near) != 3
                        or not all(isinstance(v, (int, float)) for v in near)
                        or not set(query) <= {"of", "kind", "surf", "near", "count"}):
                    continue
                gap = math.dist(near, [min(max(v, a), b) for v, a, b in zip(near, lo, hi)])
                if gap > 0.1 * math.dist(lo, hi):
                    spans = ", ".join(f"{axis} {a:g}..{b:g}" for axis, a, b in zip(
                        "xyz", (round(v, 3) + 0.0 for v in lo), (round(v, 3) + 0.0 for v in hi)))
                    stray[fid] = (
                        f"near {near} is {gap:.3g} mm outside the part, which spans {spans}, so "
                        f"the nearest {query.get('of', 'face')} to it is a guess. Give a point "
                        "on the one you mean (plane.front extrudes toward -Y), or name it with "
                        "side / parallel / normal.")
    return stray


def _cut_warnings(cut_ids: list, rows: list, before_vol: Any, after_vol: Any,
                  before_solids: Any, after_solids: Any) -> Optional[dict]:
    """The Python safety net for cuts that hit the wrong body (HERC audit §5).

    mode:"cut" subtracts from the most recent body only, so a cut aimed at another body
    removes nothing, and a cut through a stack of plates splits them. Skipped when the
    engine already attached a warning to one of the cut features."""
    by_id = {row.get("id"): row for row in rows if isinstance(row, dict)}
    if any((by_id.get(fid) or {}).get("warning") for fid in cut_ids):
        return None
    problems = []
    if (isinstance(before_vol, (int, float)) and isinstance(after_vol, (int, float))
            and before_vol > 0):
        removed = before_vol - after_vol
        if removed <= max(1e-6 * before_vol, 1e-3):
            problems.append(
                f"the cut removed ~no material (volume {before_vol:.6g} -> {after_vol:.6g} mm^3)")
    if (type(before_solids) is int and type(after_solids) is int
            and after_solids > before_solids):
        problems.append(f"the solid count went UP ({before_solids} -> {after_solids}): the "
                        "cut split a body")
    if not problems:
        return None
    return {
        "features": cut_ids,
        "summary": "; ".join(problems),
        "hint": ('mode:"cut" subtracts from the CURRENT (most recently built) body only. '
                 "Check it hit the body you meant (render_part / list_world_bodies); to cut "
                 "a specific body use a boolean with explicit targets/tools."),
    }


def _round_cut_radii(tree: dict) -> dict:
    """{feature id: radii its tool cuts as a full circle, or None for any} for round cuts."""
    features = [f for f in tree.get("features") or [] if isinstance(f, dict)]
    by_id = {f.get("id"): f for f in features}
    cuts: dict = {}
    for f in features:
        params = f.get("params") if isinstance(f.get("params"), dict) else {}
        ftype = f.get("type")
        if f.get("suppressed"):
            continue
        if ftype in ("hole", "bolt_circle") or (
                ftype == "cylinder" and params.get("mode") == "cut"):
            cuts[f.get("id")] = None
        elif ftype == "extrude" and params.get("mode") == "cut":
            profile = (f.get("refs") or {}).get("profile")
            radii = set()
            for ref in profile if isinstance(profile, list) else [profile]:
                sketch = by_id.get(ref.get("sketch")) if isinstance(ref, dict) else None
                for ent in ((sketch or {}).get("params") or {}).get("entities") or []:
                    if ent.get("type") == "circle" and not ent.get("construction"):
                        radius = ent.get("radius")
                        radius = radius.get("value") if isinstance(radius, dict) else radius
                        if isinstance(radius, (int, float)):
                            radii.add(round(float(radius), 4))
            if radii:
                cuts[f.get("id")] = radii
    return cuts


def _open_bores(cuts: dict, faces: list, lines: list) -> list:
    """Round cuts whose wall goes more than half way round but not all the way.

    The hole then runs out through the side of the part: a bearing bore 40 mm up in a 55 mm
    block has no metal over it, and the block still builds, measures and checks clean. A
    closed wall is centred on its axis; an open one is not, and ends in two straight edges.
    Half a circle or less is a cradle, notch or scallop, which people cut on purpose, and a
    gap under 30 degrees is usually a keyway."""
    walls: dict = {}
    for face in faces:
        fid, radius, axis = face.get("owner_feature"), face.get("radius"), face.get("axis")
        if (fid not in cuts or face.get("concavity") != "bore" or not radius or not axis
                or not face.get("axis_point")):
            continue
        if cuts[fid] is not None and round(radius, 4) not in cuts[fid]:
            continue
        along = sum(a * b for a, b in zip(face["axis_point"], axis))
        foot = [p - along * a for p, a in zip(face["axis_point"], axis)]
        key = (fid, face.get("body"), round(radius, 3), *(round(c, 2) + 0.0 for c in foot))
        walls.setdefault(key, []).append((face, axis, foot))
    found = []
    for (fid, _body, radius, *_foot), parts in walls.items():
        _face, axis, foot = parts[0]

        def radial(point):
            off = [p - f for p, f in zip(point, foot)]
            along = sum(o * a for o, a in zip(off, axis))
            return [o - along * a for o, a in zip(off, axis)]

        area = sum(face["area_or_len"] for face, _a, _f in parts)
        mean = [sum(radial(face["centroid"])[i] * face["area_or_len"]
                    for face, _a, _f in parts) / area for i in range(3)]
        size = math.hypot(*mean)
        if size < 0.02 * radius:
            continue
        sides = []
        for line in lines:
            if not line.get("axis") or abs(sum(
                    a * b for a, b in zip(line["axis"], axis))) < 0.9999:
                continue
            rim = radial(line["centroid"])
            if abs(math.hypot(*rim) - radius) > 1e-3 * max(1.0, radius):
                continue
            cosine = sum(a * b for a, b in zip(rim, mean)) / (math.hypot(*rim) * size)
            sides.append(math.degrees(math.acos(max(-1.0, min(1.0, cosine)))))
        if len(sides) < 2:
            continue
        wall = 2 * max(sides)
        if 185 < wall < 330:
            # A ring just outside the wall, on the bore's mid-height, all the way round: the
            # rim edges this finds are any straight edges on the circle, so on a slab of
            # overlapping rods the opening it implies can point the wrong way.
            mid = sum(sum(c * a for c, a in zip(face["centroid"], axis)) * face["area_or_len"]
                      for face, _a, _f in parts) / area
            u = [m / size for m in mean]
            v = [axis[1] * u[2] - axis[2] * u[1], axis[2] * u[0] - axis[0] * u[2],
                 axis[0] * u[1] - axis[1] * u[0]]
            ring = [[f + mid * a + radius * 1.02 * (math.cos(t) * p + math.sin(t) * q)
                     for f, a, p, q in zip(foot, axis, u, v)]
                    for t in (math.radians(k * 10) for k in range(36))]
            # The ring's points in the opening, which faces away from the wall (k = 18).
            gap = [ring[k] for k in range(36) if abs(180 - k * 10) <= (360 - wall) / 2]
            found.append({"feature": fid, "diameter_mm": round(2 * radius, 3),
                          "wall_deg": round(wall), "_ring": ring, "_gap": gap})
    return found


_NAMED_AXES = {"x": (1, 0, 0), "+x": (1, 0, 0), "-x": (-1, 0, 0), "y": (0, 1, 0),
               "+y": (0, 1, 0), "-y": (0, -1, 0), "z": (0, 0, 1), "+z": (0, 0, 1),
               "-z": (0, 0, -1)}


def _number(v: Any) -> Optional[float]:
    v = v.get("value") if isinstance(v, dict) else v
    return float(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else None


def _inside_cut_tool(point: list, feature: dict, mode: str = "cut") -> bool:
    """`point` lies inside a primitive box or cylinder tool of `mode` (simple placement only)."""
    params = feature.get("params") if isinstance(feature.get("params"), dict) else {}
    get = lambda key: params.get(key, feature.get(key))  # noqa: E731
    # A primitive with no mode adds material, as the engine builds it.
    if (get("mode") or "boss") != mode or get("at_offset") is not None:
        return False
    at = get("at") if get("at") is not None else [0, 0, 0]
    if not (isinstance(at, list) and len(at) == 3 and all(_number(c) is not None for c in at)):
        return False
    at = [_number(c) for c in at]
    axis = get("axis") if get("axis") is not None else [0, 0, 1]
    axis = _NAMED_AXES.get(axis) if isinstance(axis, str) else axis
    if not (isinstance(axis, (list, tuple)) and len(axis) == 3):
        return False
    norm = math.sqrt(sum(float(a) ** 2 for a in axis))
    if norm <= 0:
        return False
    axis = [float(a) / norm for a in axis]
    centered = get("centered") is not False
    if feature.get("type") == "box":
        size = [_number(get(k)) for k in ("length", "width", "height")]
        if None in size or [round(a, 9) for a in axis] != [0, 0, 1]:
            return False  # rotated boxes are left to the warning
        lo = [c - (z / 2 if centered else 0) for c, z in zip(at, size)]
        return all(l < p < l + z for l, p, z in zip(lo, point, size))
    if feature.get("type") == "cylinder":
        radius, height = _number(get("radius")), _number(get("height"))
        if radius is None or height is None:
            return False
        base = [c - (a * height / 2 if centered else 0) for c, a in zip(at, axis)]
        off = [p - b for p, b in zip(point, base)]
        along = sum(o * a for o, a in zip(off, axis))
        radial = math.sqrt(max(0.0, sum(o * o for o in off) - along * along))
        return 0 < along < height and radial < radius
    return False


def _open_bore_warning(doc_id: str, ops: list, id_map: dict, tree: dict) -> Optional[dict]:
    """Warn when a bore this batch made, or may have uncovered, is open along its side."""
    cuts = _round_cut_radii(tree)
    if not any(isinstance(op, dict) and op.get("op") == "edit_feature" for op in ops):
        made = set(id_map.values())
        cuts = {fid: radii for fid, radii in cuts.items() if fid in made}
    if not cuts:
        return None
    faces = (cb.call("doc_query", {"doc_id": doc_id, "query": {
        "of": "face", "surf": "cylinder"}}) or {}).get("matches") or []
    lines = (cb.call("doc_query", {"doc_id": doc_id, "query": {
        "of": "edge", "surf": "line"}}) or {}).get("matches") or []
    bores = _open_bores(cuts, faces, lines)
    # A bore that opens into another cut of the part (the round ends of a slot made from two
    # cylinders and a box between them, the rods of a slab of overlapping round cuts) is the
    # designed shape, not a breakout.
    features = [f for f in tree.get("features") or []
                if isinstance(f, dict) and not f.get("suppressed")]
    bores = [b for b in bores if not any(
        f.get("id") != b["feature"] and _inside_cut_tool(point, f)
        for f in features for point in b["_ring"])]
    # Nor is one whose opening a LATER boss fills: a D-bore made as a round cut and then a
    # box boss across its flat (the hand session's motor bore, about 260 degrees of wall).
    order = {f.get("id"): i for i, f in enumerate(features)}
    bores = [b for b in bores if not (b["_gap"] and all(any(
        order.get(f.get("id"), -1) > order.get(b["feature"], len(features))
        and _inside_cut_tool(point, f, "boss") for f in features) for point in b["_gap"]))]
    for b in bores:
        b.pop("_ring", None)
        b.pop("_gap", None)
    if not bores:
        return None
    names = {f.get("id"): f.get("name") for f in tree.get("features") or []}
    return {
        "features": list(dict.fromkeys(b["feature"] for b in bores)),
        "open_bores": bores,
        "summary": "; ".join(
            f"{b['feature']} ({names.get(b['feature'])}): the {b['diameter_mm']:g} mm bore is "
            f"OPEN along its side, its wall covers about {b['wall_deg']} of 360 degrees"
            for b in bores),
        "hint": ("The body is too small around this bore, so it breaks out through a face and "
                 "cannot hold a bearing, bush or shaft all round. Unless an open channel was "
                 "asked for, enlarge the body or move the bore, then render_part to check."),
    }


def _prepare_add_features_ops(ops: list, doc_id: str, auto_define: bool,
                              notes: list) -> tuple[list, dict]:
    """Prepare an existing document's batch, without applying any operations."""
    # The agent's shell reads `--ops '[{…},{…}]'` as one value of a list, so the whole batch
    # arrives as its own only element.
    if len(ops) == 1 and isinstance(ops[0], list) and ops[0] and all(
            isinstance(op, dict) for op in ops[0]):
        ops = ops[0]
    # Expansion precedes vocabulary normalization; references are resolved only
    # after the feature and sketch dialects have been normalized.
    ops = _expand_face_pockets(ops, notes)
    ops = _expand_prisms(ops, notes)
    ops = _expand_compound_boolean_ops(ops, notes)
    normalized_indices: dict = {}
    ops = _normalize_op_elements(ops, notes, normalized_indices)
    ops = _hoist_feature_sibling_keys(ops, notes)
    ops = _normalize_asm_component_pose(ops, notes)
    ops = _normalize_asm_mate_ops(ops, doc_id, notes)
    ops = _normalize_pattern_ops(ops, notes)
    ops = _normalize_feature_types(ops, notes)
    ops = _normalize_type_param_aliases(ops, notes)
    ops = _migrate_ref_slots(ops, notes)
    ops = _normalize_transform_body(ops, notes)
    ops = _normalize_closed_shell_flag(ops, notes)
    ops = _drop_empty_ref_slots(ops, notes)
    ops = _normalize_inline_boolean(ops, notes)
    ops = _unwrap_enum_dims(ops, notes)
    inline_indices: dict = {}
    ops = _split_inline_profile_sketches(ops, notes, inline_indices)
    ops = _normalize_sketch_ops(ops, notes, doc_id)
    ops = _normalize_sketch_edit_ops(ops, notes)
    ops = _normalize_feature_ops(ops, notes)
    ops = _require_hole_face(ops)
    ops = _resolve_sid_refs(ops, doc_id, notes)
    ops = _resolve_batch_name_refs(ops, notes)
    ops = _resolve_relative_profile_refs(ops, notes)
    ops = _resolve_doc_name_refs(ops, doc_id, notes)
    # Catch invalid indices before insertion can turn them into references to generated ops.
    _validate_batch_placeholders(ops, check_producers=False)
    ops = _unmerge_boolean_operands(ops, notes)
    ops = _current_boolean_operands(ops, notes)
    original_count = len(ops)
    ops = _repair_merged_boolean_operands(ops, doc_id, notes)
    repair_count = len(ops) - original_count
    index_map: dict = {}
    ops = _append_sketch_auto_define(
        ops, auto_define=auto_define, doc_id=doc_id, notes=notes, index_map=index_map)
    if repair_count:
        index_map = {f"${i}": index_map[f"${i + repair_count}"]
                     for i in range(original_count)}
    if any(authored != normalized for authored, normalized in normalized_indices.items()):
        index_map = {authored: index_map[inline_indices[normalized]]
                     for authored, normalized in normalized_indices.items()}
    _validate_batch_placeholders(ops)
    return ops, index_map


_OPS_FILE_MAX_BYTES = 2 * 1024 * 1024


def _read_ops_file(raw_path: str) -> list:
    """The ops list of an add_features(ops_file=) JSON file, read under fs_read's jail."""
    from services.mcp.fs_tools import _canonical_target, _project_root  # noqa: PLC0415

    # The jail is CHUDWARE_FS_ROOT, else the turn's project folder (#441): a plain MCP session
    # with a project folder and no FS root refused every ops_file.
    path, blocked = _canonical_target(str(raw_path), read=True, root=_project_root())
    if blocked:
        raise ValueError(f"add_features(ops_file={raw_path!r}) refused: {blocked.get('reason')}"
                         f" ({blocked.get('hint') or 'see fs_read'}). Pass ops inline, or "
                         "give a path inside the project folder.")
    if not path.is_file():
        raise ValueError(f"add_features(ops_file={raw_path!r}): not a file")
    if path.stat().st_size > _OPS_FILE_MAX_BYTES:
        raise ValueError(f"add_features(ops_file={raw_path!r}): larger than 2 MB; split the "
                         "batch")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"add_features(ops_file={raw_path!r}) is not readable JSON: {exc}") \
            from None
    if isinstance(data, dict) and isinstance(data.get("ops"), list):
        data = data["ops"]
    if not isinstance(data, list):
        raise ValueError(f"add_features(ops_file={raw_path!r}) must hold a JSON list of ops or "
                         '{"ops": [...]}')
    return data


_DUPLICATE_NAME_NOTE = re.compile(r"(?:^|;\s*)duplicate feature name '[^']*' in this document")


def _without_name_notes(warning) -> str:
    """A feature warning without the engine's duplicate-name note. A reused name is a tree
    readability note (it stays in features[] and changes.new_warnings), not a geometry
    warning to lead changes.summary with."""
    return _DUPLICATE_NAME_NOTE.sub("", str(warning or "")).strip("; ").strip()


def _model_history_feedback(response: dict) -> Optional[dict]:
    """Compact native history diagnostics already returned with a feature batch."""
    rebuild = response.get("rebuild") or {}
    doc_status = rebuild.get("doc_status") or {}
    report = response.get("model_history") or doc_status.get("model_history")
    if not isinstance(report, dict):
        return None
    findings = report.get("findings")
    findings = findings if isinstance(findings, list) else []
    # Info-level findings (repeated literal sizes) are design-intent suggestions, not
    # problems: count them and leave the lines to check_model_history. The engine can
    # report two groups that print the same (two shared sizes on one feature pair), so
    # each line is shown once.
    lines: list = []
    info = 0
    for finding in findings:
        if not isinstance(finding, dict):
            continue
        severity = finding.get("severity") or "advisory"
        if severity == "info":
            info += 1
            continue
        code = finding.get("code") or "model_history"
        ids = finding.get("feature_ids") or []
        target = f" [{', '.join(str(fid) for fid in ids)}]" if ids else ""
        line = f"{severity} {code}{target}: {finding.get('message') or ''}"
        if finding.get("suggestion"):
            line += f" — {finding['suggestion']}"
        if line not in lines:
            lines.append(line)
    if not lines and not info and report.get("complete") is not False:
        return None
    out = {
        "summary": report.get("summary"),
        "complete": report.get("complete"),
        "findings": lines[:8],
        "finding_count": len(findings),
        "shown_findings": min(8, len(lines)),
        "findings_truncated": len(lines) > 8,
    }
    duplicates = len(findings) - info - len(lines)
    if duplicates:
        out["duplicate_findings"] = duplicates
    if len(lines) > 8:
        out["omitted_findings"] = len(lines) - 8
    if info:
        out["info_findings"] = info
    if lines:
        out["limitations"] = report.get("limitations") or []
    out["next"] = "check_model_history() returns all findings and eligible fixes."
    return out


def _mcp_call_budget_s() -> Optional[float]:
    """Seconds a blocking tool may take before the MCP client times the call out, or None.

    The stdio server sets CHUDWARE_MCP_CALL_BUDGET_S (derived from the client's
    MCP_TOOL_TIMEOUT); in-process hosts set nothing and keep their own limits."""
    raw = os.environ.get("CHUDWARE_MCP_CALL_BUDGET_S", "").strip()
    try:
        value = float(raw) if raw else 0.0
    except ValueError:
        return None
    return value if value > 0 else None


#: Job kinds as the person watching the chat knows them.
_JOB_NAMES = {
    "add_features": "Part rebuild",
    "simplify_part": "Part rebuild",
    "import_part": "Part import",
    "fea_static": "Strength study",
    "fea_modal": "Vibration study",
    "motion_fea_sweep": "Motion strength study",
}
#: Seconds between two progress lines of one wait: each one is saved with the chat.
_JOB_PROGRESS_EVERY_S = 5.0


def _job_progress_text(snapshot: dict) -> str:
    """One line on a running job for the person waiting: what it is, how long, what it is doing.

    No percentage: a mesh fill's counters restart with every pass, so none is known.
    """
    kind = str(snapshot.get("kind") or "")
    words = kind.removeprefix("fea_").replace("_", " ").strip().capitalize()
    parts = [_JOB_NAMES.get(kind) or
             (f"{words} study" if kind.startswith("fea_") else words) or "Background job"]
    elapsed = _number(snapshot.get("elapsed_s")) or 0.0
    if elapsed >= 60:
        parts.append(f"{elapsed / 60:.0f} min so far")

    progress = snapshot.get("progress")
    progress = progress if isinstance(progress, dict) else {}
    phase = str(progress.get("phase") or "")
    doing = ""
    if phase.startswith("mesh"):
        doing = "meshing"
    elif phase == "solve.complete":
        doing = "reading results"
    elif phase.startswith("solve"):
        doing = "solving"
    elif phase.startswith("contact."):
        doing = "finding contacts"
    elif phase == "setup":
        doing = "setting up"
    elements = _number(progress.get("elements"))
    if doing in ("meshing", "solving") and elements:
        doing += f", {int(elements):,} elements"

    rebuild = snapshot.get("rebuild")
    row = rebuild[0] if isinstance(rebuild, list) and rebuild else None
    if isinstance(row, dict) and row.get("feature_count"):
        doing = f"feature {row.get('feature_index')} of {row['feature_count']}"
    if doing:
        parts.append(doing)
    if progress.get("stalled"):
        idle = _number(progress.get("last_advance_s")) or 0.0
        parts.append(f"no progress for {idle / 60:.0f} min")
    return " \u00b7 ".join(parts)


def register_cad_doc_tools(mcp: FastMCP) -> None:
    """CAD document-lifecycle MCP tools (split out of cad_tools.py): new_part, add_features, get_part, undo/redo, save/close/recover, configurations, material, engine_profile, cad_guide."""


    # ---------------------------------------------------------------- knowledge

    @mcp.tool()
    @result_contract("Normally returns guidance text; structured refusals remain failures.")
    def cad_guide(topic: str = "") -> str:
        """Get modeling or simulation guidance by topic.

        Omit topic or pass an empty string for a compact topic index. Choose a
        feature name such as "hole", "fillet", or "sketch" for focused parameters.
        "overview", "ops" and "features" return a compact operation index with the live
        per-feature parameter keys; the full compendium is paged as "ops_workflow",
        "ops_features" and "ops_sketch" ("ops_full" for all of it). "planes",
        "primitives", "transform", "regions" (centroid), "material" and
        "asm_edit_component" cover the conventions agents most often got wrong.
        "add_features" returns the complete mutation reference. The result is text;
        embedded Eval's tool.cad_guide() details are already decoded, not JSON to parse.
        Hyphens and underscores are interchangeable in topics (edit-part = edit_part).
        "feature_history" covers insertion, reorder and rollback with exact op shapes.
        "sketch_fully_define", "sketch_add_constraint", "sketch_set_dim", "check_sketch"
        and "sketch_health" resolve to the existing 2D sketch guide.
        Other topics:
        "assembly" (new_assembly/asm_add_component/asm_mate/solve_mates — put saved parts
        together with mates so they actually fit; seating patterns + validation loop),
        "simulation" (FEA/CFD how-to), "motion" (simulate_motion — drive a mate to animate an
        assembly + swept interference, kinematics), "review" (how to read the annotated render), "gsl" (the
        progressive TEXT read of a part's geometry — describe_part/describe_sketch/
        describe_scene/hover/query_adjacency — including the non-vision self-review path),
        "narration" (how to use describe_toolpaths and describe_results to get compact
        text summaries of CAM jobs and FEA/CFD results instead of raw JSON dumps),
        "parts" (standard-parts library: search→get→place workflow, standard-before-custom
        bias, parts_taxonomy category browse + faceted part_search, domain routing,
        editability guarantee, sourcing), "reverse"
        (reverse-engineering an imported STEP/mesh into an editable feature tree),
        "requirements" (req_create/update/status/report — design-brief CRUD),
        "dag" (dag_plan/run/status/approve/abort/replan — multi-step mission orchestration),
        "verify" (verify_battery — done-check before declaring a design finished),
        "interaction" (ask_user elicitation seam — batch unknowns into one call),
        "sourcing" (part_source need→ranked candidates, artifact plans (place / scrape+import /
        make_standard_part), vendors_health login etiquette, cam_tool_import cutting tools,
        bom_rollup/bom_price + request_quote),
        "cost" (cam_cost_estimate/request_quote — made-part cost model),
        "spec" (match_part_number/spec_sheet_match — MPN resolution + datasheet extraction),
        "piping" (piping_solve/report/... — 1-D hydraulic solve + CFD handoff),
        "hydraulic" (hydraulic_new/add_component/... — ISO 1219 circuit design),
        "firmware" (fw_new_project/build/sim_run/flash/debug — embedded compile loop),
        "structural" (struct_analyze/check/estimate — member forces + failure screen),
        "composite_fea" (run_fea_composite — 3D solids and damage),
        "composites" (composite_layup — ply stresses, tooling and material takeoff),
        "mechanical" (bolt_select/machine_calc/gear_check/bearing_life — bolts, torque, welds, shafts, gears, springs),
        "regen" (regen_diagnose — diagnose + propose fix-ops on rebuild failure),
        "code_compliance" (code_check — building-code compliance with RAG citations),
        "design_review" (design_review — one-call geometry battery narrated verdict),
        "doc_diff" (doc_diff_tool — semantic feature-level diff between two revisions),
        "plm" (project-vault versioning),
        "tolerance_stackup" (stackup_analyze — 1D worst-case + RSS tolerance stack-up),
        "sketch3d" (sketch3d_new/add_curves/get/as_sweep_guide + render_sketch/
        sketch_preview_text/doc_sketch_contact_sheet — 3D free-space sketch curves
        usable as sweep spines/guide curves, and 2D sketch preview before extruding),
        or a single feature's cheatsheet by name ("hole", "fillet", "revolve", "loft",
        "sweep", "shell", "chamfer", "pattern", "mirror", "sketch", "airfoil",
        "drawing", "hardware", ...).
        """
        return cad_guide_text(topic)

    @mcp.tool()
    @result_contract("Normally returns guidance text; structured refusals remain failures.")
    def cad_skill(name: str, path: str | None = None) -> str:
        """Load a named CAD skill's procedure; path selects a resource within the pack.

        Use cad_skill, not skill://, for Chudware skills. An unknown name returns
        the available names.
        """
        # Lazy import: the skills catalog is agent-side and services/mcp must stay
        # importable without it (packaged MCP-only builds).
        from services.agent import skills as _agent_skills

        return _agent_skills.skill_reference_text(name, path)



    # ---------------------------------------------------------------- diagnostics

    @mcp.tool()
    def engine_profile(action: str = "status", hz: int = 0, mode: str = "modeling",
                       top: int = 40, min_samples: int = 0,
                       write_folded: str = "", write_speedscope: str = "") -> str:
        """Profile THIS engine process (the one your modeling RPCs run in) at runtime.

        The desktop app's profiler window only sees the GUI's own engine — a DIFFERENT process
        from this MCP server, where subagent modeling actually happens. This tool drives the
        engine's built-in sampling profiler + lock-contention meters in-process, so a heavy
        multi-subagent run can be measured without a restart. All modeling in one engine
        serialises under a single global lock; the `contention` action is what reveals time
        spent BLOCKED on that lock (which the CPU sampler cannot see).

        action:
          "start"       begin sampling. hz sets the rate (default ~1kHz); mode "modeling"
                        (default) samples only modeling ops, "all" samples every RPC.
          "stop"        stop sampling and return the symbolized report.
          "report"      return the report WITHOUT stopping (modules + hot frames + folded stacks).
          "status"      (default) is the sampler running? how many samples so far?
          "contention"  return g_mtx lock-wait/hold/queue-depth stats since last reset — the
                        primary multi-subagent bottleneck signal (%wall blocked, top callers).
          "reset_contention"  zero the contention counters (call before a measured run).
          "phases"      per-study simulation phase timings (always-on, no start needed):
                        every mesher / FEA static / modal / thermal / fatigue / LBM /
                        flow / overlay run as {domain, total_ms, phases:[{name,ms,pct}]}
                        — mesh vs assemble vs factorize vs post, per study. The same
                        breakdown also rides along on "stop"/"report" under "phases".
          "reset_phases"  clear the phase registry (call before a measured run).

        top/min_samples tune the sampling report. write_folded/write_speedscope (stop/report
        only) name output files: relative paths resolve under the project root, absolute
        paths are allowed, credential/key locations are refused.

        DISABLED unless the MCP server environment sets CHUDWARE_ENGINE_PROFILE=1: starting
        a sampler inside the shared engine process and writing files are diagnostics, not
        part of normal modeling. Every action is refused while it is unset.
        """
        try:
            if (os.environ.get("CHUDWARE_ENGINE_PROFILE") or "").strip().lower() not in (
                    "1", "true", "yes", "on"):
                return _err(ValueError(
                    "engine_profile is disabled: it samples the shared engine process and "
                    "can write files. Set CHUDWARE_ENGINE_PROFILE=1 in the MCP server "
                    "environment to enable it."))
            a = (action or "status").strip().lower()
            outputs = {}
            for key, raw in (("write_folded", write_folded), ("write_speedscope", write_speedscope)):
                if not raw:
                    continue
                if a not in ("stop", "report"):
                    raise ValueError(f"{key} only applies to action='stop' or 'report', "
                                     f"not {a!r}")
                from .tool_registry import RISK_WRITE, is_risk_denied
                if is_risk_denied(RISK_WRITE):
                    raise ValueError(f"{key} is denied by the active write-risk policy")
                outputs[key] = _sanitize_output_path(raw)
            report_args = {"top": top, "min_samples": min_samples,
                           "write_folded": outputs.get("write_folded"),
                           "write_speedscope": outputs.get("write_speedscope")}
            if a == "start":
                p = {"mode": mode}
                if hz and hz > 0:
                    p["hz"] = int(hz)
                return _dumps(cb.call("prof_start", p))
            if a == "stop":
                return _dumps(cb.call("prof_stop", report_args))
            if a == "report":
                return _dumps(cb.call("prof_report", report_args))
            if a == "status":
                return _dumps(cb.call("prof_status", {}))
            if a == "contention":
                return _dumps(cb.call("prof_contention", {}))
            if a == "reset_contention":
                return _dumps(cb.call("prof_contention", {"reset": True}))
            if a == "phases":
                return _dumps(cb.call("prof_phases", {}))
            if a == "reset_phases":
                return _dumps(cb.call("prof_phases", {"reset": True}))
            return _err(ValueError(
                f"unknown action {action!r}; use start|stop|report|status|contention|"
                f"reset_contention|phases|reset_phases"))
        except Exception as e:  # noqa: BLE001
            return _err(e)



    # ---------------------------------------------------------------- modeling

    def _doc_path_stem(entry: dict) -> str:
        """Case-folded file stem of a doc's backing path, or "".

        The app's native suffixes are two-part tokens (".step+", ".stl+"), so the
        stem is everything before the LAST '.' of the basename — "mudbucket.step+"
        stems to "mudbucket", and a dotted name like "v1.2_bracket" keeps its dot
        only if it also carries a real extension."""
        raw = entry.get("path") or entry.get("file_path") or ""
        if not isinstance(raw, str) or not raw.strip():
            return ""
        base = raw.strip().replace("\\", "/").rstrip("/").rsplit("/", 1)[-1]
        if "." in base:
            base = base.rsplit(".", 1)[0]
        return base.strip().casefold()

    def _resumed_reply(entry: dict, name: str, *, by_stem: str = "") -> dict:
        """The new_part reply for a document RESUMED instead of minted.

        `entry` is either the engine's doc_new(resume_if_open=True) reply or a doc_list
        row — both carry doc_id / name / revision / feature_count. A resumed part that
        ALREADY CARRIES features says so in the note: inheriting a half-built body
        silently is what produced twelve "boss added no material (it is buried inside the
        body)" failures, so the count always travels."""
        did = entry["doc_id"]
        # Path-stem resumes may only have read doc_list, and a cached
        # volume can skip every later engine call. Claim the selected doc now.
        cb.lease_document(did)
        cb.note_doc_identity(did, entry.get("name"), entry)
        _CUR["doc_id"] = did
        claim_process_doc(did)
        built = entry.get("feature_count")
        carries = (f"; it ALREADY CARRIES {built} feature(s) — build on them "
                   f"(get_part first), or call new_part(fresh=True) for a "
                   f"separate empty document"
                   if isinstance(built, int) and built > 0 else "")
        out = {
            "ok": True, "doc_id": did,
            "name": entry.get("name") or name,
            "revision": entry.get("revision", 0),
            "reused": True, "resumed": True,
            "feature_count": built,
            "note": f'resumed the open part "{name}" (doc_id={did}) instead of '
                    f"minting a duplicate document" + carries}
        if by_stem:
            out["resumed_by"] = by_stem
            src = entry.get("path") or entry.get("file_path") or ""
            out["note"] = (
                f'resumed the open part imported from "{src}" (doc_id={did}), '
                f'whose file stem is "{name}", instead of minting a duplicate '
                f"document" + carries)
        else:
            others = [str(o) for o in (entry.get("duplicate_doc_ids") or [])]
            if others:
                out["duplicates"] = len(others) + 1
                out["note"] += (
                    f'; {len(others) + 1} open documents answer to "{name}" '
                    f"({', '.join([did] + others)}) — pass doc_id= explicitly to work "
                    f"in a specific one, or new_part(fresh=True) for a deliberately "
                    f"separate document")
        return out

    def _in_name_series(doc_name: str, requested: str) -> bool:
        """True for `requested` itself and for the sibling names doc_new's
        unique_doc_name mints when it uniquifies a collision. Case-insensitive.

        MIRRORS core/doc/session.cpp unique_doc_name (~4983-5002): it strips a TRAILING
        INTEGER off the requested name to get the SERIES BASE, then appends N. So the
        siblings of "Part1" are "Part2"/"Part3" — they do NOT start with "Part1".
        Matching `requested` + digits therefore missed every name ENDING in a digit,
        which is the common case (Part1, bracket_v2, Rev3, and any name carrying a hex
        id whose last character happens to be a digit) and made the orphan sweep
        silently find nothing. Caught by test_new_part_resume_discards_unbuilt_orphans,
        which was passing or failing on the coin flip of its random suffix's last
        character."""
        n = (doc_name or "").strip().casefold()
        req = (requested or "").strip().casefold()
        if not n or not req:
            return False
        if n == req:
            return True
        base = req.rstrip("0123456789") or req  # all-digit name: the whole thing is base
        if not n.startswith(base):
            return False
        tail = n[len(base):]
        # `tail.size() > 9` is the engine's own guard against absurd suffixes.
        return bool(tail) and tail.isdigit() and len(tail) <= 9

    def _is_own_project_stub(path) -> bool:
        """True when `path` is absent, or is a file new_part's own _project_save wrote
        into CHUDWARE_PROJECT_SAVE_DIR. Anything else is a file the USER chose, and a
        document backed by one is never discarded by the orphan sweep."""
        if not path or not isinstance(path, str) or not path.strip():
            return True
        from services.agent.request_context import root_value
        root = root_value("CHUDWARE_PROJECT_SAVE_DIR")
        if not root:
            return False
        try:
            return os.path.dirname(os.path.realpath(path.strip())) == \
                os.path.realpath(root)
        except OSError:
            return False

    def _discard_unbuilt_orphans(name: str, keep: str) -> list:
        """Close leftover EMPTY documents in the "name", "name2", "name3", ... series.

        A worker SIGKILLed on the 5-minute run timeout never gets
        to close the document it minted, and the machine-wide daemon keeps it open: the
        GUI's read-only mirror attach clears hostd's orphan deadline, so its GC never
        reaps it either. The user's retry then meets a stale empty tab — or three (live
        2026-07-29, run-42508173312214: one requested part, three tabs).

        SAFETY — only a document with NOTHING TO LOSE is closed, judged from the engine's
        own doc_list summary: `empty` (its "no authored content worth recovering" flag)
        AND feature_count 0 (no geometry), revision 0 (never edited), not `dirty` (no
        unsaved work), kind "part", in this name series, and never `keep` or the current
        doc. Its `path` must be absent or be the .step+ stub new_part itself wrote into
        CHUDWARE_PROJECT_SAVE_DIR — a document backed by a file the USER chose is never
        touched, however empty it looks. (That stub file is left on disk: deleting a
        user-visible file is not this function's business, and an empty .step+ is
        harmless.) Attachment is deliberately NOT consulted — the engine exposes none —
        but a document passing every test above holds no content any attached client could
        lose, and closing it fans out doc.closed so a mirror tab follows. A document
        mid-operation is protected by the engine itself: doc_close try_locks and raises
        doc_busy rather than tearing down a live session, and that error is swallowed here
        so the doc simply stays open."""
        closed = []
        try:
            rows = (cb.call("doc_list", {}) or {}).get("docs", [])
        except Exception:  # noqa: BLE001 — cleanup must never fail the caller's mint
            return closed
        for e in rows:
            if not isinstance(e, dict):
                continue
            did = e.get("doc_id")
            if not did or did == keep or did == _CUR["doc_id"]:
                continue
            if e.get("kind", "part") != "part" or not _in_name_series(e.get("name"), name):
                continue
            if not e.get("empty") or e.get("feature_count") or e.get("component_count"):
                continue
            if e.get("dirty") or (e.get("revision") or 0) != 0:
                continue
            if not _is_own_project_stub(e.get("path")):
                continue
            try:
                cb.call("doc_close", {"doc_id": did})
            except Exception:  # noqa: BLE001 — doc_busy et al: leave it open
                continue
            _unpublish(did)
            closed.append(did)
        return closed

    @mcp.tool()
    def new_part(name: str = "part", *, fresh: bool = False, scratch: bool = False) -> str:
        """Create an editable part document named `name` and make it current.

        A part of that name that is ALREADY OPEN is RESUMED, never duplicated — and that
        holds however many open documents answer to the name, and however many callers ask
        at the same instant. A general agent that retries a brief, or a `model3d` worker
        that respawns per turn, calls new_part(name="Widget") again with no memory of the
        doc_id it got back; left to itself the engine's doc_new UNIQUIFIES the collision
        into "Widget2" and mints a second document, and every mint fans out doc.opened to
        the GUI, so copies of "the same part" pile up in the user's tab strip (observed
        live: one requested part produced CD-1400_TwistedLatticeSphere and five more
        numbered ...2 through ...6; and an import followed by two new_part("mudbucket")
        calls left mudbucket, mudbucket and mudbucket2 open at once).
        The name IS the identity an agent addresses a part by, so asking for one that exists
        means "resume it". The rules, exactly:

          * ONE OR MORE open parts named `name` -> resume the best of them (most features,
            then highest revision, then most recently opened). The reply reports
            `duplicates` and every colliding doc_id when there was more than one; pass
            `doc_id=` to a modeling tool to work in a specific one. The decision is made
            INSIDE doc_new (resume_if_open), under the engine's mint lock — two callers
            racing on the same name get one document, not two.
          * Any OTHER name is a NEW document under exactly that name. "bracket_v4"
            while "bracket" is open creates "bracket_v4" — asking for a new name is
            asking for a new file. The reply's `earlier_version` names the open part of
            the same design ("bracket", "bracket_v3"; an explicit "_v4"/"-rev2"/" gen3"
            token, not a bare trailing number) so a revision you meant to make in place
            can go there instead: revise one design IN PLACE (plm_timeline /
            plm_rollback hold its history) rather than bumping the name each round, or
            every round leaves another tab, .step+ file and PLM item behind.
          * NO name match, but exactly ONE open part whose FILE STEM is `name`
            (import_part("Projects/Testing/mudbucket.step+") often leaves the doc named
            after the file) -> resume that one; the reply carries `resumed_by="path_stem"`.
            Several parts stemming to the same name are ambiguous and are NOT guessed — a
            new document is minted instead, because editing the wrong part is worse.
          * A resume also closes any EMPTY same-name-series leftovers (`discarded_orphans`)
            — the zero-geometry documents a worker killed on the run timeout left behind.
          * `fresh=True` is the ONLY way to force a second document with a taken name, and
            it neither resumes nor discards anything. Open documents keep distinct names
            (the name is how later calls resume a part), so while the old one is open the
            new document is numbered ("ring_mc2"): the reply's `name` is the real name and
            `requested_name` the one asked for. A file name is free: save_part(path=...).
            The same applies to {"op":"new_part","name":...,"fresh":true} in add_features.

        `scratch=True` makes a TRIAL part: a test cut, a probe, a variant for a study, a
        reproduction of a failure. Use it for every part the user did not ask for. It is
        always a new document (as fresh=True), is saved in the reply's `scratch_dir` and never
        in the project folder, and is not listed as a result. close_part deletes it, and a
        file left behind goes after a week. Exports of it land there too when no path is
        given. To keep one, save_part(path="<project path>.step+"): it is an ordinary part from
        then on. In add_features: {"op":"new_part","name":...,"scratch":true}.

        A resumed part that already carries geometry says so in `feature_count` and `note`:
        build ON what is there. Ignoring that and placing the next body at the origin is what
        produces "boss added no material (it is buried inside the body)".

        Follow with add_features(...) to build geometry. Each part is a real parametric feature
        tree (undo/redo, editable parameters), not a one-shot mesh.

        A minted part is still empty, so no file is written yet: the reply carries
        persisted:false and a `persistence_note`, and the first add_features that gives it
        content saves it into the project folder when one is configured (persisted:true,
        saved_path). Without a project folder the reply carries a one-line `warning`; the
        part is still live and editable — save_part(path="….step+") writes it to a file
        when you need one. That auto-saved project file is scratch until it is saved on
        purpose: close_part(doc_id, discard=True) deletes it again (removed_files) unless
        it was saved by save_part/export_part or the app, or the document stays open.
        """
        try:
            # The name is minted VERBATIM: the engine's resume_if_open keys on it as given,
            # and a different name than any open document is a request for a new one.
            fresh = fresh or scratch  # a trial never continues a part the user has open
            earlier = None
            if not fresh:
                # The PATH-STEM resume still needs the doc list: the engine keys documents
                # by name, not by the file they were imported from. It never mints, so two
                # racing callers both land on the same imported document.
                docs = _resumable_docs()
                if not _docs_named(docs, name):
                    folded = (name or "").strip().casefold()
                    stemmed = [e for e in docs if folded and _doc_path_stem(e) == folded]
                    # Exactly one is an identification; several is a guess, and the wrong
                    # part edited is worse than one extra document.
                    if len(stemmed) == 1:
                        return _dumps(_resumed_reply(stemmed[0], name, by_stem="path_stem"))
                    earlier = _pick_best_doc(_docs_in_version_series(docs, name))
            # The NAME check is NOT made here. It used to be — an unlocked doc_list
            # "is it open?" followed by a separate doc_new mint, with nothing holding
            # across the two. When the user retried a request whose first worker was still
            # inside its 5-minute timeout, both attempts reached the ONE machine-wide
            # daemon, both saw the name free, and both minted: one requested part became
            # three tabs (live 2026-07-29, run-42508173312214 — lexus_f_keychain, ...2,
            # ...3). resume_if_open makes the engine do check-and-mint under its mint lock,
            # so a concurrent loser resumes the winner's document instead of minting.
            r = cb.call("doc_new", {"kind": "part", "name": name,
                                    "resume_if_open": not fresh, **_doc_new_scope()})
            did = r.get("doc_id")
            if r.get("reused"):
                out = _resumed_reply(r, name)
                # Sweep the empty documents a killed worker left in this name series
                # (never on fresh=True: that call explicitly asks for a document ALONGSIDE
                # whatever is open, so removing one would contradict it).
                dropped = _discard_unbuilt_orphans(name, did)
                if dropped:
                    out["discarded_orphans"] = dropped
                    out["note"] += (f"; closed {len(dropped)} empty leftover document(s) "
                                    f"of the same name ({', '.join(dropped)})")
                return _dumps(out)
            _CUR["doc_id"] = did
            claim_process_doc(did)
            # doc_new UNIQUIFIES a colliding name. Returning the requested name would be a
            # lie the caller then repeats in every later name-based lookup, so report what
            # the document is actually called.
            actual = r.get("name") or name
            out = {"ok": True, "doc_id": did, "name": actual,
                   "revision": r.get("revision", 0)}
            if earlier is not None:
                built = earlier.get("feature_count")
                out["earlier_version"] = {"doc_id": earlier["doc_id"],
                                          "name": earlier.get("name"),
                                          "feature_count": built}
                out["note"] = (
                    f'created "{actual}" as a NEW, EMPTY part alongside the open '
                    f'"{earlier.get("name")}" (doc_id={earlier["doc_id"]}, {built} '
                    f"feature(s)). If you meant to revise that design rather than start a "
                    f'new file, close this one and edit "{earlier.get("name")}" in place '
                    f"(plm_timeline keeps its history).")
            if fresh and actual != name:
                out["requested_name"] = name
                collision_note = (
                    f'a document named "{name}" was already open, so the engine '
                    f'numbered this fresh document "{actual}"; to iterate on the existing '
                    f'design instead of making a numbered sibling, use plm_checkpoint / '
                    f'plm_timeline')
                out["note"] = (f'{out["note"]}; {collision_note}'
                               if out.get("note") else collision_note)
            # An empty part gets no project file yet (persisted:false, persistence_note):
            # the first add_features that gives it content writes <project>/<name>.step+.
            note_new_part_doc(did)
            if scratch:
                mark_scratch_doc(did, autosave=True)
                out.update(scratch=True, scratch_dir=scratch_workspace_dir())
            elif hint := throwaway_name_hint(name):
                out["note"] = f'{out["note"]}; {hint}' if out.get("note") else hint
            persist_result(did, out, actual)
            if (out.get("persist_error") or {}).get("code") == "no_project_save_dir":
                # Expected without a configured project folder, not a failure: one short
                # line on how to persist instead of an error-shaped persist_error block.
                out.pop("persist_error")
                out["warning"] = ("not saved to disk yet (no project folder is configured); "
                                  'save_part(path="<name>.step+") writes it to a file')
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    @result_contract("Preview makes no edits; a running job is acceptance, not completion.")
    def simplify_part(doc_id: Optional[str] = None,
                      apply: Annotated[bool, Field(strict=True)] = False,
                      refine: Annotated[bool, Field(strict=True)] = False) -> str:
        """Preview or apply conservative, editable part-history simplifications.

        Default apply=False returns the native history report, its revision, and the exact
        proposed ops without modifying the part. Only candidates selected by the native
        analysis are included; other findings and limitations need manual review.
        apply=True obtains a fresh report and applies its eligible candidates in one
        undoable batch, guarded by that report's base revision. Concurrent edits cause a
        stale_revision error rather than a silent retry. No empty batch is submitted.

        refine=True also proposes an editable refine feature on the current body; it is
        not an import or a repair. The history preview does not test that operation:
        native compilation checks topology and geometry when applied and may refuse it.
        Adding the feature does not itself imply any faces or edges changed. A slow
        apply can return status="running" and job_id; inspect get_job/wait_job for the
        final result, and do not submit the batch a second time.
        """
        try:
            if type(apply) is not bool or type(refine) is not bool:
                raise ValueError("simplify_part: apply and refine must be true or false.")
            d = _doc(doc_id)
            report = cb.call("eval_model_history", {"doc_id": d})
            if report.get("ok") is not True:
                return _dumps({**report, "applied": False})
            revision = report.get("revision")
            fixes = report.get("safe_fixes")
            if type(revision) is not int or revision < 0 or not isinstance(fixes, list):
                return _dumps({
                    "ok": False, "doc_id": d, "applied": False,
                    "error": "Native history report lacks a valid revision or safe-fix list.",
                    "model_history": report,
                })

            # Combine only native-selected feature ids into the native cleanup op.
            ids, seen = [], set()
            for fix in fixes:
                feature_ids = fix.get("feature_ids") if isinstance(fix, dict) else None
                if (not isinstance(feature_ids, list) or not feature_ids
                        or any(not isinstance(fid, str) or not fid for fid in feature_ids)):
                    return _dumps({
                        "ok": False, "doc_id": d, "applied": False,
                        "error": "Native history report has an invalid safe-fix candidate.",
                        "model_history": report,
                    })
                for fid in feature_ids:
                    if fid not in seen:
                        seen.add(fid)
                        ids.append(fid)
            ops = ([{"op": "simplify_history", "features": ids}] if ids else [])
            if refine:
                ops.append({"op": "add_feature", "feature": {
                    "type": "refine", "name": "Refine", "params": {}}})
            blockers = list(report.get("blocked_fixes") or [])
            if report.get("complete") is not True:
                blockers.append("Native history analysis is incomplete; no batch can be applied.")
            if not ops:
                blockers.append("Native analysis found no eligible automatic history fixes.")
            preview = {
                "ok": True, "doc_id": d, "revision": revision, "base_revision": revision,
                "status": "preview", "applied": False, "proposed_ops": ops,
                "model_history": report, "blockers": blockers,
                "limitations": report.get("limitations") or [],
            }
            if refine:
                preview["refine_note"] = (
                    "Refine has not been attempted; native compilation will validate it on apply.")
            if not apply:
                return _dumps(preview)
            preview.pop("proposed_ops", None)
            if report.get("complete") is not True:
                preview.update(ok=False, status="incomplete",
                               error="Cannot apply an incomplete native history analysis.")
                return _dumps(preview)
            if not ops:
                preview["status"] = "no_changes"
                return _dumps(preview)

            def _apply_simplification() -> dict:
                result = cb.call("doc_apply_ops", {
                    "doc_id": d, "base_revision": revision, "ops": ops})
                preview.pop("refine_note", None)
                rebuild = result.get("rebuild") or {}
                current_history = result.get("model_history")
                doc_status = rebuild.get("doc_status")
                if isinstance(doc_status, dict):
                    nested_history = doc_status.pop("model_history", None)
                    if not isinstance(current_history, dict):
                        current_history = nested_history
                if isinstance(current_history, dict):
                    preview["model_history"] = current_history
                else:
                    preview.pop("model_history", None)
                statuses = rebuild.get("feature_status") or []
                failed = [row for row in statuses
                          if isinstance(row, dict) and row.get("ok") is False]
                if result.get("ok") is False or "rejected_tree" in result or failed:
                    reasons = [f"{row.get('id') or '?'}: {row.get('error') or 'compile failed'}"
                               for row in failed]
                    result_revision = result.get("revision")
                    changed = (False if "rejected_tree" in result else
                               result_revision > revision if type(result_revision) is int else None)
                    return {
                        **preview, "ok": False,
                        "status": "rejected" if changed is False else "failed",
                        "applied": changed,
                        "error": (result.get("error") or
                                  ("Native batch rejected: " + "; ".join(reasons)
                                   if reasons else "Native batch reported a failure.")),
                        "failed_features": failed, "rebuild": rebuild,
                        **{key: result[key] for key in ("code", "reason", "detail") if key in result},
                    }
                new_revision = result.get("revision")
                if type(new_revision) is not int or new_revision < revision:
                    return {
                        **preview, "ok": False, "status": "unknown", "applied": None,
                        "error": "Native batch returned no valid resulting revision.",
                    }
                if new_revision == revision:
                    return {**preview, "status": "no_changes"}
                out = {
                    **preview, "revision": new_revision, "status": "applied", "applied": True,
                    "applied_ops": ops, "id_map": result.get("id_map") or {},
                    "rebuild": rebuild,
                }
                # This is a committed edit, even when it only changes datum/history state.
                _publish_current(d)
                _autosave(d)
                persist_result(d, out)
                return out

            result = _solve_sync_or_handoff("simplify_part", _apply_simplification, doc_id=d)
            if result.get("status") == "running":
                result.update(doc_id=d, base_revision=revision, applied=None)
            return _dumps(result)
        except Exception as e:  # noqa: BLE001
            return _err(e)


    @mcp.tool()
    @result_contract("Running with job_id means acceptance, not completion; inspect the job result.")
    @context_doc_unless(when=_opens_new_part)
    def add_features(ops: Optional[list] = None, doc_id: Optional[str] = None,
                     background: bool = False, auto_define: bool = True,
                     expect_revision: Optional[int] = None, ops_file: Optional[str] = None,
                     redundant: Optional[str] = None,
                     **extra: Annotated[Any, Field(default=None)]) -> str:
        """Apply an atomic list of document ops to build or edit a part.

        Use ops=[{"op":"add_feature","feature":{"type":"box","name":"Block",
        "params":{"length":40,"width":30,"height":20}}}] or edit_feature with an id
        and changed params/refs. Selectors belong in feature.refs, beside params.
        {"op":"set_material","key":"alu_6061"} takes a registry key string or null
        to clear. For custom materials (including mass_g), build the solid first,
        then call standalone set_material(material={...}, doc_id=...).
        Reference earlier operations in this batch as "$<index>" (zero-based), or
        existing features by ID. Dimensions accept numbers, unit strings and expressions.
        Normalizations are reported in interpreted; validation failures reject the
        entire batch. Inspect error, failed_features and any structural_findings
        (model-free; add_features never calls a model) before retrying.
        If the batch's own features build but an existing later feature fails,
        the edit is kept with auto_rollback.after, broken and hidden_features in
        the reply. Those later features remain in the tree, unbuilt. Repair them
        and apply set_rollback after:null; repeat if another feature fails. A
        feature authored by this batch that fails or was not compiled in the
        attempted rebuild rejects the whole batch. On an already-broken tree,
        a partial repair is kept when it builds at least one formerly failed
        feature without introducing new failures; an earlier unresolved failure
        can leave that repaired feature behind the bar. Mixed batches with
        global/destructive operations are rejected on failure.
        auto_rollback.after is "start" when the bar is before every feature.

        For primitive add_feature ops, params.mode is "new" (independent body),
        "add"/"boss" (fuse touching bodies), or "cut" (subtract from the most recent
        body). "new_body" is accepted as "new". merge:false overrides any valid
        mode; merge:true does not override "new". Unknown modes are rejected even
        with merge:false.

        Face/edge SIDs in refs are checked against the current document before a batch
        and may change after a mutation. Refresh selections with query_geometry or
        describe_part between sequential edits; never guess a replacement for a stale
        SID. A "$N" refers to an earlier feature operation, not an edge generated by
        it. If a later step needs that new edge's SID, split the steps into calls and
        re-query. Alternatively use a geometry query that selects the intended edge
        from the target body at that feature.

        Completed responses include revision, body_count (physical solids),
        logical_member_count (compiled shape entries), volume_mm3 (the exact B-rep volume
        when volume_basis is "brep_exact"; changes.bbox_mm and the volume delta use the
        same exact basis) and feature status. `interpreted` lists spelling repairs;
        `assumptions` lists anything read into the batch that can change what is built —
        check it before moving on. An engine warning about an unevaluable global equation
        arrives as equation_errors.
        Native model-history diagnostics are included as compact compiler-style feedback;
        call check_model_history for the complete findings and eligible fixes.
        Successful fillet rows include features[].data.fillet with requested and effective
        radii in mm and selected/covered edge counts. A bounded correction may adjust
        the radii only if a valid result covers every selected edge; inspect the effective
        values instead of assuming the request was used. A rejected part batch is atomic;
        its candidate rows are diagnostics, not the live geometry.
        See cad_guide(topic="fillet") for supported modes, selectors and failure limits.
        Heavy operations may return status="running" with job_id: this is acceptance,
        not a completed result. Use get_job or wait_job and inspect its nested result.
        background=True requests immediate handoff; open docs are autosaved beforehand.

        A leading new_part followed by edits refuses an open name (part_name_taken).
        Use fresh:true on that op for a separate part, or pass doc_id to edit an open part.

        ops_file: read the ops list from a JSON file instead of passing ops inline: either
        the list itself or {"ops": [...]}, at most 2 MB. The path goes through the same
        project-root jail as fs_read (CHUDWARE_FS_ROOT; relative paths are root-relative), so
        without a project folder it is refused and ops must be passed inline.

        redundant="keep": a primitive boss that lies inside material already there (it adds
        no volume) stays in the tree with a warning instead of failing the batch. Use it for
        CSG-style recipes that union overlapping segments; a refused buried boss otherwise
        detaches the next boss of its chain, and later cuts then go to that fragment. Set
        per feature with "redundant":"keep" on a box/cylinder/sphere/cone/torus; an explicit
        per-feature value wins. Cuts are unaffected.

        RETRYING SAFELY: expect_revision=<revision> applies the batch only if the document
        is still at that revision (read it from get_part/list_parts or the previous reply's
        `revision`). A call that timed out or was cancelled mid-run may still have landed;
        resend it with the revision you read BEFORE the first attempt. If the batch landed
        meanwhile, the retry is refused with code "revision_mismatch",
        applied:false and current_revision — read the part instead of re-applying.

        Replies stay compact: features[] rows carry id/name/type/ok/error/warning and small
        `data` (fillet radii); bulky per-feature data is elided (data_elided_chars), so use
        get_part(feature_ids=[...]) or inspect_feature for the full record. On a long tree,
        healthy rows this batch did not touch are counted in unchanged_ok_features instead
        of listed; every touched, failed, warned or rolled-back feature is still listed. A batch with a
        mode:"cut" feature that removes ~no volume or splits the body adds a
        cut_warnings entry: the cut hit the most recent body, which may not be the one meant.
        `warnings` lists what this batch newly caused, such as a fillet radius reduced to fit.
        A round cut that breaks out through the side of the body is reported there too,
        unless its opening lies inside another box/cylinder cut (a slot's round ends).
        Sketch mutations return sketch_readbacks: read them before further sketch edits.
        VERIFY AT MILESTONES: do not render after every mutation. Measure/inspect once the
        features that realize a requirement are in (render when visual judgment is needed),
        and run verify_battery before delivery.

        Use cad_guide(topic="<feature>") for focused parameters and selectors;
        cad_guide(topic="ops") for the operation vocabulary, and
        cad_guide(topic="add_features") for the complete mutation reference.
        """
        interpreted: list = []
        assumptions: Optional[list] = None  # None until _split_notes runs on `interpreted`
        try:
            # FastMCP's schema builder turns a var-keyword parameter into a real (optional,
            # Annotated) field named after it, so a FastMCP call arrives carrying
            # {"extra": None}. Drop that artifact — and ONLY that artifact — before reading
            # anything the model actually wrote. The built-in agent path (_bind_tool ->
            # tool.fn) never sets it.
            if extra.get("extra", _MISSING) is None:
                extra.pop("extra", None)
            if extra.get("kwargs", _MISSING) is None:
                extra.pop("kwargs", None)
            if ops_file is not None:
                if ops is not None:
                    raise ValueError("add_features: pass ops= or ops_file=, not both")
                ops = _read_ops_file(ops_file)
                interpreted.append(f"read {len(ops)} op(s) from ops_file {ops_file}")
            # Accept the argument shapes models actually write (a bare feature spec, an
            # aliased batch, a JSON string, a lone document name) and rewrite them into the
            # canonical ops list. Canonical input is returned untouched with no notes.
            ops, doc_id, bg = _normalize_add_features_args(ops, doc_id, extra, interpreted)
            if bg is not None:
                background = bg
            ops = list(ops)
            # A model that nests a structure inside a STRING. Live run 2026-07-28 sent
            # {"op":"add_feature","feature":"{'type': 'cylinder', …, 'expr': None}"} —
            # a Python repr, not JSON — and every downstream pass called .get() on a str,
            # so the turn died on «'str' object has no attribute 'get'»: our crash, and a
            # message that taught the model nothing. Decode once, here, before any pass
            # touches the batch; anything that does not parse is left exactly as it came.
            ops = _decode_embedded_structures(ops, interpreted)
            refusal = _batch_material_refusal(ops)
            if refusal is not None:
                _attach_notes(refusal, *_split_notes(interpreted))
                return _dumps(refusal)
            if redundant is not None:
                ops = _apply_redundant(ops, redundant, interpreted)
            # Model-robustness: `new_part` is a top-level TOOL, not a batch op — but models
            # reliably open a build batch with {"op":"new_part","name":…} (or the bare
            # {"type":"new_part",…} — a real rejected batch from the field) because that
            # reads as the natural first step. Rejecting the whole batch over it (and over
            # the bare "No current part" that follows) burns a turn for nothing, so honour
            # the intent: mint the document here and apply the remaining ops to it.
            created: Optional[str] = None
            minted = False  # created_doc is reported only for a document this call minted
            while ops and _is_new_part_op(ops[0]):
                head = ops.pop(0)
                unknown = sorted(set(head) - _NEW_PART_OP_KEYS)
                scratch = head.get("scratch", False)
                bad = unknown or [f"{key}={head[key]!r}" for key in ("fresh", "scratch")
                                  if not isinstance(head.get(key, False), bool)]
                if bad:
                    raise ValueError(
                        f"add_features: the leading new_part op takes only name, fresh "
                        f"(true = a NEW document even when one of that name is open, as "
                        f"new_part(fresh=True)) and scratch (true = a trial part kept out of "
                        f"the project, as new_part(scratch=True)); got {bad}. "
                        "Nothing was created or changed.")
                if head.get("op") is None:
                    interpreted.append(
                        'read bare {"type":"new_part",…} as the leading {"op":"new_part"} '
                        "create — new_part is a tool/doc op, never a feature type")
                if doc_id or created:
                    interpreted.append(
                        f"created no part for the leading new_part: this batch builds in "
                        f"{doc_id or created}, the document it already names. Leave out doc_id "
                        "to build in a new part")
                    continue
                # Let doc_new decide atomically. A name lookup before the call would
                # race another client creating the same part.
                head_name = head.get("name") or head.get("part") or "part"
                fresh = head.get("fresh", False) or scratch
                # A different name is a new document, as for the tool; point out an
                # open earlier version of the same design in case a revision was meant.
                earlier = (None if fresh else _pick_best_doc(
                    _docs_in_version_series(_resumable_docs(), head_name)))
                r = cb.call("doc_new", {"kind": "part", "resume_if_open": not fresh,
                                        "name": head_name, **_doc_new_scope()})
                created = r.get("doc_id")
                minted = not r.get("reused")
                if not minted and ops:
                    return _dumps({
                        "ok": False, "code": "part_name_taken", "applied": False,
                        "doc_id": created, "revision": r.get("revision"),
                        "feature_count": r.get("feature_count"),
                        "error": (f'Part "{head_name}" is already open. No edits applied. '
                                  f'To edit it, inspect it and pass doc_id="{created}" without '
                                  'the leading new_part. To build a separate part, set '
                                  '"fresh":true on new_part.')})
                if minted:
                    note_new_part_doc(created)
                    if scratch:
                        mark_scratch_doc(created, autosave=True)
                    elif hint := throwaway_name_hint(head_name):
                        interpreted.append(hint)
                _CUR["doc_id"] = created
                claim_process_doc(created)
                if fresh and (r.get("name") or head_name) != head_name:
                    interpreted.append(
                        f'fresh=true created a NEW part; a document named "{head_name}" is '
                        f'still open, so the engine named this one "{r.get("name")}" '
                        f"(doc_id={created}). save_part(path=...) can still write any file name")
                if r.get("reused"):
                    # A resumed part can already contain geometry; do not seed a fake zero.
                    interpreted.append(
                        f'resumed the open part "{r.get("name") or head_name}" '
                        f'(doc_id={created}, {r.get("feature_count")} feature(s)) for this '
                        f"batch instead of minting a duplicate document")
                elif earlier is not None:
                    interpreted.append(
                        f'created "{r.get("name") or head_name}" as a NEW part alongside the '
                        f'open "{earlier.get("name")}" (doc_id={earlier["doc_id"]}, '
                        f'{earlier.get("feature_count")} feature(s)); to revise that design '
                        f"instead, build in it (doc_id=) and close this one")
            if created and not doc_id:
                doc_id = created
            d = _doc(doc_id)
            if created and not ops:
                out = {"ok": True, "doc_id": d,
                       **({"created_doc": created} if minted else {"resumed_doc": created}),
                       "note": ("created the part" if minted else "resumed the open part")
                       + "; send its build ops in the next call"}
                _attach_notes(out, *_split_notes(interpreted))
                return _dumps(out)
            if expect_revision is not None:
                if type(expect_revision) is not int or expect_revision < 0:
                    raise ValueError("expect_revision must be a nonnegative integer revision "
                                     "(the `revision` a previous reply or get_part reported)")
                current_revision = _doc_revision(d)
                if current_revision is not None and current_revision != expect_revision:
                    return _dumps(_revision_mismatch(d, expect_revision, current_revision))
            ops, auto_define_indices = _prepare_add_features_ops(
                ops, d, auto_define, interpreted)
            interpreted, assumptions = _split_notes(interpreted)
            # A transform edit on a component the mate solver owns is a guaranteed no-op
            # (the rebuild re-solves and writes the solved pose back). Refuse before
            # mutating anything, and name the ways to actually move it.
            _repose_refusal = _asm_repose_refusal(ops, d)
            if _repose_refusal is not None:
                _attach_notes(_repose_refusal, interpreted, assumptions)
                return _dumps(_repose_refusal)

            def _apply() -> dict:
                # Assemblies may retain failed features; rollback must preserve other writers.
                ckpt = None
                try:
                    ckpt = cb.call("doc_checkpoint", {"doc_id": d})
                except Exception as exc:  # noqa: BLE001
                    if getattr(exc, "code", None) == "engine_connection_lost":
                        raise
                    ckpt = None

                # The process-local volume cache is not revision-qualified: another writer,
                # undo or configuration change can make it stale. Read the current compiled
                # display snapshot instead, and compare revisions after the mutation.
                before = None
                try:
                    before = cb.call("doc_activate", {"doc_id": d})
                    if not isinstance(before, dict) or before.get("geometry_state") in (
                            "last_good", "incomplete"):
                        before = None
                except Exception as exc:  # noqa: BLE001
                    if getattr(exc, "code", None) == "engine_connection_lost":
                        raise
                before_exact = (before or {}).get("exact")
                before_count = (before_exact or {}).get("face_count") if isinstance(before_exact, dict) else None
                before_hist = ({"total": before_count} if isinstance(before_count, int)
                               else _face_hist(d))

                # Auto-preflight: dry-run on shadow clone before mutating.
                # Freedom rule: fail verdict never blocks — we proceed regardless;
                # if verdict==fail we log a preflight_overridden event after apply.
                _pf_result: dict = {}
                try:
                    from services.mcp.preflight_tools import run_auto_preflight
                    _pf_result = run_auto_preflight(d, "add_features", ops)
                except Exception as exc:  # noqa: BLE001
                    if getattr(exc, "code", None) == "engine_connection_lost":
                        raise
                    pass

                apply_params: dict = {"doc_id": d, "ops": ops}
                if expect_revision is not None:
                    # The engine's own compare-and-apply: atomic with the edit itself.
                    apply_params["base_revision"] = expect_revision
                try:
                    r = cb.call("doc_apply_ops", apply_params)
                except cb.CoreError as exc:
                    if expect_revision is None or getattr(exc, "code", None) != "stale_revision":
                        raise
                    current = (exc.detail or {}).get("current_revision") if isinstance(
                        exc.detail, dict) else None
                    return _revision_mismatch(d, expect_revision, current)
                fs = (r.get("rebuild") or {}).get("feature_status", [])
                try:
                    _enrich_zero_volume_errors(fs, ops, r.get("id_map") or {})
                except Exception as exc:  # noqa: BLE001
                    if getattr(exc, "code", None) == "engine_connection_lost":
                        raise
                    pass
                # doc_apply_ops already returns the rebuilt tree.  Match each status against
                # that authoritative tree instead of paying for a second doc_tree RPC just to
                # tell callers which feature their batch created or changed.
                tree = r.get("rejected_tree") or r.get("tree")
                tree = tree if isinstance(tree, dict) else {}
                feature_meta = {
                    feature.get("id"): {
                        "name": feature.get("name"),
                        "type": feature.get("type"),
                        "suppressed": bool(feature.get("suppressed", False)),
                    }
                    for feature in tree.get("features", [])
                    if isinstance(feature, dict) and isinstance(feature.get("id"), str)
                }
                feats = []
                for status in fs:
                    feature = {"id": status.get("id"), "ok": status.get("ok"),
                               "error": status.get("error"), "warning": status.get("warning"),
                               "data": status.get("data"),
                               "rolled_back": bool(status.get("rolled_back", False))}
                    meta = feature_meta.get(status.get("id"))
                    if meta:
                        feature.update(meta)
                    feats.append(feature)
                bodies = (r.get("tess") or {}).get("bodies", [])
                # An assembly's component rows report whether each SOURCE rebuilt. A source
                # that fails on a component this batch did not insert (a re-point, or one
                # already broken) is not this batch's failure: reverting the batch for it
                # left a copied assembly that could never be re-pointed. Those edits stay
                # and each failing component is named; a newly inserted one still rejects.
                inserted = {v for v in (r.get("id_map") or {}).values() if isinstance(v, str)}
                kept_ids = {c.get("id") for c in tree.get("components") or []
                            if isinstance(c, dict)} - inserted
                component_failures = [
                    {"component": f["id"], "error": f.get("error")} for f in feats
                    if f["id"] in kept_ids and not f.get("ok")]
                ok = (r.get("ok") is not False and "rejected_tree" not in r
                      and all(s.get("ok") for s in fs if s.get("id") not in kept_ids))

                if ok:
                    stray = _stray_near_picks(ops, r.get("id_map") or {},
                                              (r.get("exact") or {}).get("bbox"))
                    for feature in feats:
                        if feature["id"] in stray:
                            feature.update(ok=False, error=stray[feature["id"]])
                            ok = False

                # READBACK: the engine reports an asm_edit_component pose as applied even
                # when the mate-solve warm start (Session::asm_warm) overwrote it on the
                # rebuild this very call ran. `tree` IS the post-rebuild document, so the
                # requested matrix is checkable for free — never report a pose as set when
                # the document does not carry it.
                if ok:
                    rejected = _asm_transform_rejects(ops, tree)
                    if rejected:
                        _publish_current(d)
                        return {
                            "ok": False,
                            "reason": "transform_not_applied",
                            "doc_id": d,
                            "revision": r.get("revision"),
                            "components": rejected,
                            "applied": False,
                            "error": (
                                "asm_edit_component accepted the pose and the engine's "
                                "assembly rebuild discarded it: "
                                + ", ".join(str(x["component"]) for x in rejected)
                                + " still carries its previous transform (the mate solve is "
                                "seeded from the last solve's warm state, which wins over an "
                                "authored transform). Nothing moved."),
                            "hint": (
                                "place the component at insert time instead — "
                                "asm_add_component(path=…, at=…, rotate=…, angle=…) is honored "
                                "because the component is not in the warm state yet — or drive "
                                "its pose through a mate (asm_mate value / "
                                '{"op":"asm_edit_mate","id":…,"value":{"value":…}} + '
                                "solve_mates), which is the supported way to move a placed "
                                "component. Do not re-send the same transform: it will be "
                                "discarded again."),
                        }

                if not ok:
                    # PART compile rejection is atomic; other failures need a guarded rollback.
                    reverted = "rejected_tree" in r
                    if not reverted:
                        reverted = cb.revert_own_batch(d, ckpt, r.get("revision"))
                    _compact_feature_rows(feats)
                    fail = [feature for feature in feats if not feature.get("ok")]
                    _publish_current(d)  # mirror the rolled-back (or current) state to the app
                    # The agent card renders `error` TRUNCATED (~160 chars) and never
                    # reads `failed_features`, so a constant "batch rejected" told the
                    # model nothing and it resent the identical ops. Carry the engine's
                    # actual per-feature reasons — named by feature — in `error` itself.
                    parts = []
                    for f in fail:
                        fid = str(f.get("id") or "?")
                        why = str(f.get("error") or "").strip() or "no reason reported"
                        nm = f.get("name")
                        parts.append(f"{fid} ({nm}): {why}" if nm else f"{fid}: {why}")
                    # The cause is often an earlier feature that built with a warning.
                    parts += [f"{f.get('id')} ({f.get('name')}) warned: {f['warning']}"
                              for f in feats if f.get("ok") and f.get("warning")]
                    head = ("batch rejected, nothing was kept" if reverted
                            else "batch failed; failed features were left in the tree")
                    fail_result = {
                        "ok": False,
                        "doc_id": d,
                        "rolled_back": reverted,
                        "error": ((head + " — " + "; ".join(parts)) if parts
                                  else (r.get("error") or head)),
                        "failed_features": fail,
                        "features": feats,
                    }
                    # A transport failure says nothing about whether a smaller radius
                    # would fit. Keep the original feature errors for diagnostics.
                    if any("fillet isolation or result transport failed" in str(f.get("error") or "")
                           for f in fail):
                        fail_result["hint"] = (
                            "Check that the matching chudware-shape-build-worker can run beside "
                            "the CAD library. Preserve the radius and edge selection. A preview "
                            "can succeed while the isolated build fails."
                        )
                    # The batch failed, so the rewrite is now a SUSPECT: say what we read
                    # the ops as before the model re-sends the same spelling.
                    _attach_notes(fail_result, interpreted, assumptions)
                    # Rebuild failure: attach ONLY the model-free structural findings
                    # (pure analysis of the rejected tree; no provider/helper call).
                    # A proposed repair is opt-in via regen_diagnose, which calls a model.
                    # Best-effort: any error degrades to the plain failure dict.
                    try:
                        failed_tree = r.get("rejected_tree")
                        if failed_tree:
                            from services.agent.regen_diagnosis import diagnostic_failures
                            fail_result["structural_findings"] = {
                                "failures": [x.to_dict() for x in diagnostic_failures(
                                    {"revision": r.get("revision", 0), "tree": failed_tree,
                                     "owner_map": r.get("owner_map") or {},
                                     "rebuild": {"feature_status": fs}})],
                                "hint": fail_result.get(
                                    "hint", "no model was called; regen_diagnose(doc_id=...) "
                                    "can propose a fix on request (it calls a model)"),
                            }
                    except Exception:  # noqa: BLE001 — findings must never mask the failure
                        pass
                    return fail_result

                # The engine reports the exact B-rep volume and bbox (reply.exact) beside the
                # display-tessellation `volume`; prefer the exact figures and say which basis
                # a number has.
                exact_after = r.get("exact") if isinstance(r.get("exact"), dict) else None
                exact_vol_after = (exact_after or {}).get("volume_mm3")
                use_exact = isinstance(exact_vol_after, (int, float))
                vol_after = exact_vol_after if use_exact else r.get("volume")
                out = {
                    "ok": ok,
                    "doc_id": d,
                    "revision": r.get("revision"),
                    "body_count": None,
                    "logical_member_count": len(bodies),
                    "volume_mm3": vol_after,
                    "volume_basis": (("brep_exact" if use_exact
                                      else "approximate_display_tessellation")
                                     if isinstance(vol_after, (int, float)) else "unavailable"),
                    "features": feats,
                    "id_map": _authored_batch_id_map(r.get("id_map") or {}, auto_define_indices),
                }
                if use_exact:
                    out["bbox"] = exact_after.get("bbox")
                    out["bbox_basis"] = "brep_exact"
                if r.get("equation_errors"):
                    out["equation_errors"] = r["equation_errors"]
                if component_failures:
                    out["component_failures"] = component_failures
                    failed_text = (
                        f"{len(component_failures)} component(s) did not rebuild from their "
                        "source and are missing from the assembly: " + "; ".join(
                            f"{c['component']}: {str(c.get('error') or '')[:160]}"
                            for c in component_failures[:6]))
                    out["warning"] = (f"{out['warning']} | {failed_text}"
                                      if out.get("warning") else failed_text)
                if isinstance(r.get("warnings"), list) and r["warnings"]:
                    out["engine_warnings"] = r["warnings"]
                if r.get("auto_rollback"):
                    out["auto_rollback"] = r["auto_rollback"]
                    out["warning"] = (f"{r.get('warning')} | {out['warning']}"
                                      if out.get("warning") else r.get("warning"))
                invalid_text = _invalid_body_warning(exact_after)
                if invalid_text:
                    out["body_valid"] = False
                    out["warning"] = (f"{out['warning']} | {invalid_text}"
                                      if out.get("warning") else invalid_text)
                adjusted = _adjusted_dress(feats)
                if adjusted:
                    out["adjusted"] = True
                    out["adjustments"] = adjusted
                    big = [a for a in adjusted if a["change_fraction"] > 0.5]
                    if big:
                        adj_text = "; ".join(
                            f"{a['id']}: requested radius {a['requested_radius']:g} mm was "
                            f"auto-adjusted to {a['applied_radius']:g} mm "
                            f"({a['change_fraction'] * 100:.0f}% change)" for a in big)
                        adj_text = ("RADIUS CHANGED, NOT AS REQUESTED - " + adj_text +
                                    ". The geometry does not have the size you asked for; "
                                    "pick edges/geometry that allow it or revise the design.")
                        out["warning"] = (f"{out['warning']} | {adj_text}"
                                          if out.get("warning") else adj_text)
                history_feedback = _model_history_feedback(r)
                if history_feedback is not None:
                    out["model_history"] = history_feedback
                _attach_notes(out, interpreted, assumptions)
                # Only compare a pre-edit snapshot from the immediately preceding revision.
                # All writers increment the revision; unrelated writes invalidate the baseline.
                rev_before = before.get("revision") if before else None
                rev_after = r.get("revision")
                baseline_current = (isinstance(rev_before, int)
                                    and isinstance(rev_after, int)
                                    and rev_after == rev_before + 1)
                if use_exact:
                    exact_before = (before or {}).get("exact")
                    before_vol = ((exact_before or {}).get("volume_mm3")
                                  if baseline_current and isinstance(exact_before, dict)
                                  else None)
                else:
                    before_vol = before.get("volume") if baseline_current else None
                warning_changes = _warning_changes(before if baseline_current else None, feats)
                if ok:
                    bbox_after = None
                    after_hist = {}
                    physical_count = None
                    exact_bbox = (exact_after or {}).get("bbox")
                    if isinstance(exact_bbox, dict):
                        bbox_after = exact_bbox
                    else:
                        try:
                            bbox_after = cb.call("doc_bbox", {"doc_id": d})
                        except Exception as exc:  # noqa: BLE001
                            if getattr(exc, "code", None) == "engine_connection_lost":
                                raise
                    face_count = (exact_after or {}).get("face_count")
                    after_hist = ({"total": face_count} if isinstance(face_count, int)
                                  else _face_hist(d))
                    physical_count = (exact_after or {}).get("solid_count")
                    if not isinstance(physical_count, int):
                        try:
                            physical_count = _physical_solid_count(
                                cb.call("asm_world_bodies", {"doc_id": d}))
                        except Exception as exc:  # noqa: BLE001
                            if getattr(exc, "code", None) == "engine_connection_lost":
                                raise
                    try:
                        # These RPCs have no revision of their own. Do not attach snapshots
                        # from a later writer to this mutation's response.
                        observed_rev = (cb.call("doc_tree", {"doc_id": d}) or {}).get("revision")
                    except Exception as exc:  # noqa: BLE001
                        if getattr(exc, "code", None) == "engine_connection_lost":
                            raise
                        observed_rev = None
                    if not isinstance(rev_after, int) or observed_rev != rev_after:
                        bbox_after, after_hist, physical_count = None, {}, None
                    out["body_count"] = physical_count
                    out["body_count_basis"] = "physical_solids"
                    if physical_count and _tree_material_placeholder(tree):
                        out["material_unset"] = MATERIAL_UNSET_HINT
                    cut_ids = (_cut_batch_feature_ids(ops, r.get("id_map") or {})
                               if baseline_current else None)
                    if cut_ids:
                        before_solids = ((before or {}).get("exact") or {}).get("solid_count") \
                            if isinstance((before or {}).get("exact"), dict) else None
                        cut_warning = _cut_warnings(cut_ids, feats, before_vol, vol_after,
                                                    before_solids, physical_count)
                        if cut_warning:
                            out["cut_warnings"] = cut_warning
                    if physical_count is not None:
                        try:
                            open_bores = _open_bore_warning(d, ops, r.get("id_map") or {}, tree)
                        except Exception as exc:  # noqa: BLE001
                            if getattr(exc, "code", None) == "engine_connection_lost":
                                raise
                            open_bores = None
                        if open_bores:
                            earlier = out.get("cut_warnings")
                            if earlier:
                                open_bores["features"] = list(dict.fromkeys(
                                    earlier["features"] + open_bores["features"]))
                                for key in ("summary", "hint"):
                                    open_bores[key] = earlier[key] + " | " + open_bores[key]
                            out["cut_warnings"] = open_bores
                    # Scripts check a reply's top level; a radius the engine had to reduce was
                    # only in changes.new_warnings and went unseen until the mass was off.
                    noticed = [f'{f["id"]}: {text}' for f in warning_changes.get("new_warnings", [])
                               if (text := _without_name_notes(f["warning"]))]
                    if noticed:
                        out["warnings"] = noticed
                    try:
                        out["changes"] = _write_diff(
                            before_hist if baseline_current else {}, after_hist,
                            before_vol, vol_after,
                            warnings=[w for w in (_without_name_notes(f["warning"])
                                                  for f in warning_changes.get("new_warnings", []))
                                      if w],
                            bbox=bbox_after, exact=use_exact,
                            edit_context=_non_body_edit_context(ops, tree, r.get("id_map") or {}))
                        out["changes"].update(warning_changes)
                        if use_exact and baseline_current and isinstance(exact_before, dict):
                            before_box = exact_before.get("bbox")
                            after_box = exact_after.get("bbox")
                            if isinstance(before_box, dict) and isinstance(after_box, dict):
                                sizes_before, sizes_after = before_box.get("size"), after_box.get("size")
                                if (isinstance(sizes_before, list) and len(sizes_before) == 3
                                        and isinstance(sizes_after, list) and len(sizes_after) == 3):
                                    out["changes"]["bbox_size_delta_mm"] = [
                                        b - a for a, b in zip(sizes_before, sizes_after)]
                    except Exception as exc:  # noqa: BLE001
                        if getattr(exc, "code", None) == "engine_connection_lost":
                            raise
                        out["changes"] = {
                            "summary": "body geometry comparison unavailable",
                            "faces_delta": None, **warning_changes,
                        }
                    # Check batch-local feature-tool intersections, not material removal.
                    added_ids = [fid for i, op in enumerate(ops)
                                 if isinstance(op, dict) and op.get("op") == "add_feature"
                                 for fid in [(r.get("id_map") or {}).get(f"${i}")] if fid]
                    if added_ids:
                        try:
                            ov = cb.call("eval_feature_overlap",
                                         {"doc_id": d, "features": added_ids})
                            out.update(_overlap_feedback(ov, added_ids[-1]))
                        except Exception as exc:  # noqa: BLE001
                            if getattr(exc, "code", None) == "engine_connection_lost":
                                raise
                            pass
                        # A rib/boss that floats, overhangs, or barely touches the body reads
                        # as "ok" in feature_status; name it in this reply (no extra call).
                        try:
                            att = cb.call("eval_feature_attachment",
                                          {"doc_id": d, "features": added_ids, "budget_s": 3.0})
                            out.update(_attachment_feedback(att))
                        except Exception as exc:  # noqa: BLE001
                            if getattr(exc, "code", None) == "engine_connection_lost":
                                raise
                # Refresh a previously presented legacy handoff; persistence is independent.
                if ok:
                    if bodies or r.get("auto_rollback"):
                        _publish_current(d)
                    _autosave(d)  # sketch-only batches persist too, so recover_parts finds them
                # Refresh the deliverable .step+ in the user's project folder so the file on
                # disk tracks the latest revision (no-op unless the workspace is configured).
                if ok:
                    persist_result(d, out)
                    note_no_project_dir(d, out)
                # Attach preflight advisory items and log override event.
                if _pf_result:
                    adv_items = _pf_result.get("advisory_items") or []
                    if ok:
                        # The applied batch's features[] carry the real rebuild warnings;
                        # the dry run's prediction of them only repeats those lines.
                        adv_items = [a for a in adv_items
                                     if not (isinstance(a, dict)
                                             and a.get("check") == "rebuild_predict")]
                    if adv_items:
                        out["preflight_advisory"] = adv_items
                    pf_verdict = _pf_result.get("verdict", "skipped")
                    if pf_verdict == "fail":
                        # Applied despite failed preflight — log audit trigger (§11).
                        try:
                            from services.mcp.preflight_tools import log_preflight_override
                            log_preflight_override(d, "add_features", _pf_result)
                        except Exception:  # noqa: BLE001
                            pass
                # Keep exact sketch diagnostics on edits. Images are requested at
                # inspection milestones, with grid addressing reserved for legacy clients.
                # Best-effort: never fails the batch if the live sketch load is unavailable.
                if ok:
                    try:
                        from services.agent.tool_categories import LEGACY_ASCII_VIEWS
                        from services.mcp.ascii2d import (  # noqa: PLC0415
                            sketch_ids_from_ops, live_sketch_readback, sketch_define_additions,
                        )
                        sids = sketch_ids_from_ops(ops)
                        # Also pick up newly-created sketch features referenced as $N
                        # once id_map has resolved them for sketch-bearing add_feature.
                        id_map = r.get("id_map") or {}
                        for i, op in enumerate(ops or []):
                            if not isinstance(op, dict):
                                continue
                            if op.get("op") != "add_feature":
                                continue
                            feat = op.get("feature") or {}
                            if (feat.get("type") or "").lower() != "sketch":
                                continue
                            fid = id_map.get(f"${i}")
                            if isinstance(fid, str) and fid not in sids:
                                sids.append(fid)
                        readback_cap = 4
                        readbacks = [live_sketch_readback(d, sid, include_ascii=LEGACY_ASCII_VIEWS)
                                     for sid in sids[:readback_cap]]
                        if sids[readback_cap:]:
                            # Never a silent cap: name the sketches that got no readback.
                            out["sketch_readbacks_omitted"] = len(sids) - readback_cap
                            out["sketch_readbacks_omitted_ids"] = sids[readback_cap:]
                        good = [rb for rb in readbacks if rb.get("ok")]
                        if readbacks:
                            out["sketch_readbacks"] = readbacks
                            hint = ("Check sketch_readbacks for constraints and findings. "
                                    "Use render_sketch for a profile and render_part() "
                                    "for annotated views of the resulting solid.")
                            if LEGACY_ASCII_VIEWS and good:
                                hint = str(good[0].get("hint") or hint)
                            failed_ids = [rb.get("sketch_id") for rb in readbacks
                                          if not rb.get("ok")]
                            if failed_ids:
                                hint += (f" READBACK FAILED for {failed_ids} (ok:false entries "
                                         "carry the error) — call check_sketch/sketch_health "
                                         "on them before trusting their state.")
                            if "sketch_readbacks_omitted_ids" in out:
                                hint += (f" NO readback for {out['sketch_readbacks_omitted_ids']} "
                                         "(cap of 4 per batch) — call check_sketch on them.")
                            out["readback_hint"] = hint
                        by_sketch = {rb["sketch_id"]: rb for rb in good}
                        # op_reports[].index is the ENGINE batch position (after auto-define
                        # ops were appended); map it back to the caller's op index.
                        authored_of = {int(final[1:]): int(authored[1:])
                                       for authored, final in auto_define_indices.items()
                                       if isinstance(authored, str) and isinstance(final, str)
                                       and authored[1:].isdigit() and final[1:].isdigit()}
                        reports = {row["index"]: row for row in r.get("op_reports") or []
                                   if isinstance(row, dict) and isinstance(row.get("index"), int)}
                        definitions = []
                        for index, op in enumerate(ops):
                            if not isinstance(op, dict) or op.get("op") != "sketch_fully_define":
                                continue
                            sid = id_map.get(op.get("sketch"), op.get("sketch"))
                            feature = next((row for row in tree.get("features") or []
                                            if row.get("id") == sid), {})
                            constraints = (feature.get("params") or {}).get("constraints") or []
                            added = sketch_define_additions(id_map, index, constraints)
                            rb = by_sketch.get(sid)
                            health = rb
                            health_error = None
                            if health is None:
                                try:
                                    health = cb.call("sketch_health", {"doc_id": d, "sketch": sid})
                                except Exception as exc:  # noqa: BLE001
                                    if getattr(exc, "code", None) == "engine_connection_lost":
                                        raise
                                    health, health_error = {}, str(exc) or type(exc).__name__
                            report = reports.get(index, {})
                            definition = {"sketch": sid, **added, "dof": health.get("dof"),
                                          **{key: report[key] for key in
                                             ("relations_added", "dimensions_added", "dof_before",
                                              "dof_after", "notes", "rounded")
                                             if key in report}}
                            if index in authored_of:
                                definition["op_index"] = authored_of[index]
                            else:
                                definition["auto_appended"] = True
                            if health_error:
                                definition["health_error"] = health_error
                            definitions.append(definition)
                            if rb is not None:
                                rb.setdefault("definition", []).append(definition)
                        if definitions:
                            out["sketch_definitions"] = definitions
                        # Everything else the engine reported about sketch ops: delete
                        # reports (dropped_constraints) and normalisation notes.
                        others = [{**row, "index": authored_of.get(row["index"], row["index"])}
                                  for row in reports.values() if row.get("op") != "sketch_fully_define"]
                        if others:
                            out["sketch_op_reports"] = others
                    except Exception as exc:  # noqa: BLE001
                        if getattr(exc, "code", None) == "engine_connection_lost":
                            raise
                        out["sketch_readbacks_error"] = (
                            f"{type(exc).__name__}: {exc}" if str(exc) else type(exc).__name__)
                _compact_feature_rows(out.get("features") or [])
                _trim_untouched_rows(out, ops, r.get("id_map") or {})
                return out

            if background:
                jid = _start_job("add_features", _apply, doc_id=d)
                out = {"ok": True, "doc_id": d, "job_id": jid, "status": "running",
                       **({"created_doc": created} if minted else
                          {"resumed_doc": created} if created else {}),
                       "note": f"applying {len(ops)} op(s) in the background — "
                               f"poll get_job('{jid}')."}
                return _dumps(out)
            # Run on a worker thread with auto-handoff: a fast batch returns inline exactly as
            # before; a heavy one that overruns the budget keeps running and returns a job_id so
            # the transport call returns in time and the session survives.
            raw = _solve_sync_or_handoff("add_features", _apply, doc_id=d)
            if isinstance(raw, dict) and raw.get("code") == "engine_connection_lost":
                _attach_notes(raw, interpreted, assumptions)
                return _dumps(raw)
            if created and isinstance(raw, dict):
                raw["created_doc" if minted else "resumed_doc"] = created
            # _solve_sync_or_handoff CATCHES an engine throw and hands it back as
            # {"ok":false,"error":…}, so the outer `except` never sees a rejected batch. Echo
            # the rewrites here too: a validation rejection is exactly when the model needs to
            # know how its arguments were read before it re-sends the same spelling.
            if isinstance(raw, dict) and raw.get("ok") is False:
                _attach_notes(raw, interpreted, assumptions)
            # A ref that never RESOLVED (no such edge/face, a query matching zero/many, a
            # prose phrase the normalizer declined to guess at) is exactly when the model
            # is flying blind: attach a real, capped inventory of what the document
            # actually has so it can act instead of guessing again (live root cause,
            # 2026-07-28 — see _enrich_ref_resolution_error).
            try:
                raw = _enrich_ref_resolution_error(raw, d, ops)
            except Exception:  # noqa: BLE001
                pass
            return _dumps(raw) if not isinstance(raw, str) else raw
        except Exception as e:  # noqa: BLE001
            # A rejected batch is exactly when the model most needs to see how its arguments
            # were read: an interpretation it did not expect is the first thing to check
            # before it re-sends the identical spelling.
            raw_err = _err(e)
            if assumptions is None:  # the failure came before the notes were split
                notes, assumed = _split_notes(interpreted)
            else:
                notes, assumed = interpreted, assumptions
            if not notes and not assumed:
                return raw_err
            try:
                obj = json.loads(raw_err)
                _attach_notes(obj, notes, assumed)
                return _dumps(obj)
            except Exception:  # noqa: BLE001
                return raw_err



    @mcp.tool()
    @result_contract("Features are at tree.features; summary is lossy, including omitted refs.")
    def get_part(doc_id: Optional[str] = None, summary: bool = False,
                 feature_ids: Optional[list[str]] = None, limit: int = 100,
                 cursor: int = 0) -> str:
        """Return a part's revision and feature tree at tree.features.

        summary=True is a size-capped overview: every feature's id/name/type/status
        (active, suppressed or rolled_back), type_counts for the whole tree, and its params
        with large geometry and strings elided and long lists truncated (truncated_lists).
        A feature with bulky params keeps only the small ones (params_elided names the
        rest); once the page's params reach ~20 KB, later features omit params
        (params_omitted, params_omitted_from). Never use summary parameters for edits.
        The default returns complete data and owner_map for round-trip editing.
        feature_ids selects complete matching records in document order, omitting
        other tree sections and owner_map; unknown IDs fail and [] selects none.
        Summary remains lossy with feature_ids. Both forms retain rollback_after
        when active, indicating later features are not built.

        Page using limit (1..500), zero-based cursor and next_cursor. Pages are
        not snapshots; restart if revision changes.
        """
        try:
            if type(limit) is not int or not 1 <= limit <= 500 or type(cursor) is not int or cursor < 0:
                raise ValueError("limit must be an integer from 1 to 500 and cursor a nonnegative integer")
            d = _doc(doc_id)
            cb.lease_document(d)
            r = cb.call("doc_tree", {"doc_id": d})
            source_tree = r.get("tree") or {}
            rollback = ({"rollback_after": source_tree["rollback_after"]}
                        if source_tree.get("rollback_after") is not None else {})
            if feature_ids is not None:
                requested = set(feature_ids)
                feats = (r.get("tree") or {}).get("features") or []
                present = {f.get("id") for f in feats if isinstance(f, dict)}
                missing = list(dict.fromkeys(fid for fid in feature_ids if fid not in present))
                if missing:
                    return _dumps({"ok": False, "doc_id": d, "revision": r.get("revision"),
                                   "error": "Unknown feature IDs", "missing_feature_ids": missing})
                selected = [f for f in feats if isinstance(f, dict) and f.get("id") in requested]
                r = {"revision": r.get("revision"), "tree": {"features": selected, **rollback}}
            tree = r.get("tree") or {}
            features = tree.get("features") or []
            total = len(features)
            page = features[cursor:cursor + limit]
            page_info = {"total": total, "cursor": cursor, "limit": limit,
                         "next_cursor": cursor + len(page) if cursor + len(page) < total else None}
            r = {**r, "tree": {**tree, "features": page}, "feature_page": page_info}
            if not summary:
                return _dumps({"ok": True, "doc_id": d, **r})

            def _trim(value: Any, path: str, truncated: dict) -> Any:
                # Elide base64 geometry blobs / very long strings that bloat the tree but carry
                # no design intent the caller would read in a summary. A long list stays a
                # list (c243: the old "<list of N elided>" string was iterated as characters);
                # its cut is recorded in `truncated` under the value's path in the feature.
                if isinstance(value, str) and len(value) > 200:
                    return f"<{len(value)} chars elided>"
                if isinstance(value, dict):
                    return {k: ("<elided>" if k == "embedded_brep"
                                else _trim(v, f"{path}.{k}", truncated))
                            for k, v in value.items()}
                if isinstance(value, list):
                    if len(value) <= _SUMMARY_LIST_MAX:
                        return [_trim(v, f"{path}[{i}]", truncated) for i, v in enumerate(value)]
                    truncated[path] = {"kept": _SUMMARY_LIST_KEEP, "total": len(value)}
                    return [_trim(v, f"{path}[{i}]", truncated)
                            for i, v in enumerate(value[:_SUMMARY_LIST_KEEP])]
                return value

            tree = r.get("tree") or {}
            feats = tree.get("features") or []
            # Status without a rebuild: suppressed, or behind the rollback bar.
            all_feats = [f for f in (source_tree.get("features") or []) if isinstance(f, dict)]
            rolled: set = set()
            bar = source_tree.get("rollback_after")
            if bar is not None:
                ids = [f.get("id") for f in all_feats]
                rolled = set(ids[ids.index(bar) + 1:] if bar in ids else
                             (ids if bar == "start" else []))
            type_counts: dict = {}
            for f in all_feats:
                key = str(f.get("type") or "?")
                type_counts[key] = type_counts.get(key, 0) + 1
            out_feats = []
            used = 0
            omitted_from = None
            for f in feats:
                if not isinstance(f, dict):
                    continue
                entry = {
                    "id": f.get("id"),
                    "name": f.get("name"),
                    "type": f.get("type"),
                    "suppressed": bool(f.get("suppressed", False)),
                    "status": ("suppressed" if f.get("suppressed") else
                               "rolled_back" if f.get("id") in rolled else "active"),
                }
                truncated: dict = {}
                params = _trim(f.get("params") or {}, "params", truncated)
                size = len(json.dumps(params, default=str))
                if size > _SUMMARY_PARAMS_MAX_CHARS and isinstance(params, dict):
                    # Keep the scalar design values; drop the bulky ones by name.
                    small = {k: v for k, v in params.items()
                             if len(json.dumps(v, default=str)) <= _SUMMARY_PARAM_MAX_CHARS}
                    entry["params_elided"] = sorted(k for k in params if k not in small)
                    truncated = {p: c for p, c in truncated.items()
                                 if p.split(".")[1].split("[")[0] in small}
                    params = small
                    size = len(json.dumps(params, default=str))
                if used + size > _SUMMARY_BUDGET_CHARS:
                    omitted_from = omitted_from or f.get("id")
                    entry["params_omitted"] = True
                else:
                    used += size
                    entry["params"] = params
                    if truncated:
                        entry["truncated_lists"] = truncated
                out_feats.append(entry)
            # Same nesting as the full form: a caller that read one form reads the other
            # (2026-10-10: summary reads taught `["features"]`, then a full read raised
            # KeyError; c237 hit the reverse with `["tree"]`).
            out = {"ok": True, "doc_id": d, "revision": r.get("revision"),
                   "summary": True, "feature_count": total, "feature_page": page_info,
                   "type_counts": type_counts,
                   "tree": {"features": out_feats, **rollback}}
            if omitted_from is not None:
                out["params_omitted_from"] = omitted_from
                out["note"] = (f"summary size cap: params are omitted from feature "
                               f"{omitted_from} on (params_omitted); read them with "
                               f"get_part(feature_ids=[...]) or a smaller limit/cursor page")
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)






    @mcp.tool()
    def set_material(material: Union[str, dict, list],
                     body: Optional[Union[str, int]] = None,
                     doc_id: Optional[str] = None,
                     faces: Optional[list[Union[str, dict]]] = None,
                     component: Optional[str] = None) -> str:
        """Set physical material identity (and with it the default look) for a part, body or
        assembly component. For a catalog mass, build the solid first, then call
        set_material(material={"name":"motor","mass_g":10}, doc_id=...) separately.
        Inside add_features, set_material takes a registry key string or null to clear.

        A material NAME resolves through the engineering material registry. With body=,
        its key is saved in body_materials for only that body; the document material
        remains the default for other bodies. Without body=, the whole part receives
        the material and previous body overrides are cleared. Every registry material
        brings its own default appearance (aluminium bright metallic, steel darker, brass
        gold, FR-4 green, carbon fibre near-black satin, PLA/PETG/ABS/TPU/nylon/rubber,
        glass, wood, ...): the viewport and render_part show it with no colour call. An
        explicit appearance (dict/RGB, or a look word) set on a body is kept when its
        material changes; {"color": None} on the body returns it to the material's look.

        material: registry name/designation (A36, 4140, 6061-T6, PETG, PETG-CF, PAHT-CF,
                  FR-4, carbon fiber plate, LiPo, ...), an explicit appearance
                  {"color":[r,g,b], "metallic"?:0..1, "roughness"?:0..1}, or a CUSTOM
                  material {"name": "...", "mass_g": <catalog g> | "density_g_cm3": <g/cm3>,
                  "E_mpa"?, "nu"?, "yield_mpa"?, "ultimate_mpa"?, "color"?, ...} for a
                  purchased-part stand-in or a datasheet the registry lacks. mass_g sets the
                  density from the modelled volume (of `body`, else the whole part) so mass
                  roll-ups carry the catalog mass; measure_part warns if the geometry later
                  drifts from it. E_mpa, nu and yield_mpa together make it solvable by FEA;
                  without them FEA refuses it. Without a color the look follows the name
                  ("carbon fibre plate" reads as carbon fibre) or stays as it was.
                  A designation the registry lacks (e.g. "5754-H22") is refused with the
                  nearest registry names; only look words ("black", "wood", "plastic")
                  change the appearance alone.
        body: "b1", "b2", ... or ordinal; default all bodies.
        component: on an ASSEMBLY, the component id ("k3") or name whose material this
                  sets. An assembly has no material of its own, so set_material on one
                  needs component= (body= is read as the component too). It overrides what
                  the source part carries for mass, FEA and look — the way to give a plain
                  STEP/mesh stand-in (a bought battery, a board) its material. A custom
                  material with mass_g weighs that component's modelled volume.
        measure_part (and the Mass Properties panel) weigh each body with its applied
        material, and run_fea_* without material= solve with it. Set one on every part you
        build: a new part only carries a placeholder 6061, which add_features, save_part
        and measure_part report as material_unset until a material is chosen.
        A name returns density_known (and density_g_cm3 when true). density_known=false
        with a warning means only a look was applied (e.g. "plastic"): mass does not
        reflect that name, so give measure_part density_g_cm3= or name a registry grade.
        The native tree exposes both the document default and body_materials overrides.

        faces: nonempty face SID strings (e.g. "F123abc") or complete face selector
        dicts from query_geometry, scoped to the required body. Face assignment accepts
        ONLY an explicit appearance dict/RGB and is visual-only. A SID must be unique;
        a complete fingerprint can distinguish faces sharing a SID by exact geometry.
        Ordinal hints and partial/fuzzy fingerprints cannot disambiguate a face.
        {"color": None} with a full selector clears only that exact override; a SID
        clears all stored overrides bearing that SID, including stale records.
        Stored face_appearances are exposed by get_part; stale fingerprints never paint
        a different face after a geometry edit. Assembly finishes belong in source parts.
        """
        try:
            d = _doc(doc_id)
            tree = (cb.call("doc_tree", {"doc_id": d}) or {}).get("tree") or {}
            is_assembly = (tree.get("schema") == "aicad.asm/1"
                           or isinstance(tree.get("components"), list))
            if is_assembly and faces is not None:
                raise ValueError("set_material: face finishes belong in the source part, not "
                                 "an assembly")
            if faces is not None:
                if body is None or not isinstance(faces, list) or not faces:
                    raise ValueError("set_material: faces requires a body and nonempty explicit list")
                if not isinstance(material, (dict, list)):
                    raise ValueError("set_material: faces accepts explicit appearance dict/RGB only, not a material name")
            clear_faces = (faces is not None and isinstance(material, dict)
                           and "color" in material and material["color"] is None)
            custom = None if faces is not None else _custom_material_spec(material)
            material_key = None
            registry_material = False
            unsupported_identity = None
            look_only = False
            if isinstance(material, str) and material.strip():
                for candidate in _material_candidates(material):
                    resolved = cb.call("material_resolve_key", {"name": candidate})
                    material_key = resolved.get("result")
                    if isinstance(material_key, dict):
                        material_key = material_key.get("key")
                    if material_key is not None:
                        material_key = str(material_key).strip() or None
                    if material_key:
                        registry_material = True
                        break
                if not material_key and _material_not_modelled(material):
                    # The registry lacks solve properties for this known designation (e.g.
                    # 316L), but the document can and should still preserve the user's exact
                    # engineering identity instead of silently retaining default 6061.
                    material_key = _material_norm(material).replace(" ", "_")
                    unsupported_identity = material_key
                if not material_key and not _is_look_name(material):
                    # Never a silent look-only change for a designation the registry lacks
                    # (live: "5052-H32" painted aluminium and stored no material).
                    raise ValueError(_unknown_material_error(material))
                look_only = not material_key
            # Explicit looks: an appearance dict/RGB, a look word, a custom colour. A material
            # name brings the engine's own default look for it (doc_ops §40) instead.
            if custom is not None:
                ap = custom["appearance"]
            elif clear_faces:
                ap = {"color": None}
            elif isinstance(material, (dict, list)) or look_only:
                ap = _resolve_appearance(material)
            else:
                ap = None
            if is_assembly:
                comp = _assembly_component(tree, component if component is not None else body)
                targets = [comp["id"]]
            else:
                if component is not None:
                    raise ValueError("set_material: component= is for an assembly; this is a "
                                     "part — use body= for one of its bodies")
                # Resolve the live body inventory before accepting a selected-body identity.
                info = cb.call("asm_world_bodies", {"doc_id": d})
                bodies = info.get("bodies", [])
                if body is None:
                    n = len(bodies) or 1
                    targets = [f"b{i + 1}" for i in range(n)]
                elif isinstance(body, int):
                    targets = [f"b{body}"]
                else:
                    targets = [str(body)]
                if body is not None and not clear_faces and targets[0] not in {
                        f"b{i + 1}" for i in range(len(bodies))}:
                    raise ValueError(f"set_material: body {targets[0]!r} is not present in this part")
            custom_density = None
            if custom is not None:
                custom_density = custom.get("density_g_cm3")
                if "mass_g" in custom:
                    params = {"doc_id": d, "density_g_cm3": 1.0}
                    if is_assembly:
                        volume_cm3 = _component_volume_cm3(d, comp["id"])
                    else:
                        if body is not None:
                            params["body"] = int(targets[0][1:])
                        volume_cm3 = cb.call("eval_mass", params).get("mass_g")
                    if not isinstance(volume_cm3, (int, float)) or volume_cm3 <= 0:
                        raise ValueError("set_material: mass_g needs a solid with volume; build "
                                         "the part first or give density_g_cm3")
                    custom_density = custom["mass_g"] / volume_cm3
                if not 0 < custom_density <= 25:
                    raise ValueError(
                        f"set_material: {custom_density:.4g} g/cm^3 is not a physical density "
                        "(0..25)" + (" — the catalog mass over this modelled volume; model the "
                                     "part's real envelope or check mass_g is in grams"
                                     if "mass_g" in custom else ""))
                resolved = cb.call("material_resolve_key", {
                    "name": _custom_material_key(custom, custom_density)}).get("result")
                if not resolved:
                    raise ValueError("set_material: the engine refused this custom material "
                                     "(check nu is in (-1, 0.5) and the values are positive)")
                material_key = str(resolved)
            ops = []
            kept_explicit: list = []
            if material_key:
                identity = {"op": "set_material", "key": material_key}
                if unsupported_identity:
                    # No registry row: the engine stores such a key verbatim only when told it
                    # is an identity record, and rejects unknown keys otherwise.
                    identity["identity_only"] = True
                if is_assembly:
                    identity["id"] = targets[0]
                elif body is not None:
                    identity["id"] = targets[0]
                ops.append(identity)
                if ap is None and not is_assembly:
                    # A look an older set_material wrote for the previous material is not a
                    # user choice: clear it so the new material's look shows. A different
                    # stored look is the user's and stays.
                    for key in targets:
                        stored = (tree.get("appearances") or {}).get(key)
                        if stored is None:
                            continue
                        if _auto_material_look(stored, _tree_body_material_key(tree, key)):
                            ops.append({"op": "set_appearance", "id": key, "color": None})
                        else:
                            kept_explicit.append(key)
            if ap is not None:
                appearance_ids = ([_assembly_appearance_id(tree, targets[0])] if is_assembly
                                  else targets)
                ops.extend({"op": "set_appearance", "id": key, **ap,
                            **({"faces": faces} if faces is not None else {})}
                           for key in appearance_ids)
            r = cb.call("doc_apply_ops", {"doc_id": d, "ops": ops})
            failure = _engine_reply_failure(r)
            if failure:
                return _dumps({**failure, "doc_id": d, "bodies": targets,
                               "material_key": material_key})
            out = {"ok": True, "doc_id": d, "bodies": targets,
                   "appearance": ap, "material_key": material_key,
                   "engineering_material_set": bool(material_key),
                   "material_registry_resolved": registry_material,
                   "revision": r.get("revision")}
            if is_assembly:
                out.pop("bodies")
                out["component"] = targets[0]
            if ap is not None:
                out["appearance_source"] = "explicit"
            elif material_key:
                look = _material_look(material_key)
                out["appearance"] = look
                out["appearance_source"] = "material" if look else "unchanged"
                if kept_explicit:
                    out["appearance_kept_explicit"] = kept_explicit
                    out["note"] = (f"bodies {kept_explicit} keep their explicit appearance; "
                                   "set_material({'color': None}, body=...) returns one to "
                                   "the material's look")
            if faces is not None:
                out["faces"] = faces
            if custom is not None:
                out["custom_material"] = True
                out["density_known"] = True
                out["density_g_cm3"] = round(custom_density, 6)
                if "mass_g" in custom:
                    out["target_mass_g"] = custom["mass_g"]
                if "E_mpa" not in custom:
                    out["note"] = ("custom material carries density only: mass and look are "
                                   "set; FEA needs E_mpa, nu and yield_mpa")
            if isinstance(material, str) and material.strip():
                # Whether measure_part can weigh this identity from the registry. False means
                # mass would come from an unrelated prior/default density, never this name.
                from .cad_common import _material_registry_density  # noqa: PLC0415
                density = (_material_registry_density(material_key)
                           if registry_material else None)
                out["density_known"] = density is not None
                if density is not None:
                    out["density_g_cm3"] = density
            if unsupported_identity:
                out["warning"] = (
                    f"stored engineering material identity {unsupported_identity!r}, but the "
                    "registry has no solve-property row for it; analysis needs an explicit "
                    "material property dict, and measure_part leaves its mass unweighed "
                    "(pass density_g_cm3=)")
            elif isinstance(material, str) and not material_key:
                out["warning"] = (
                    f"{material!r} has a visual preset but no engineering registry identity; "
                    "appearance changed, document material metadata did not. measure_part "
                    "mass will NOT reflect this material (it keeps the previous material): "
                    "name a registry grade or pass density_g_cm3= to measure_part")
            elif isinstance(material, str) and not out.get("density_known"):
                out["warning"] = (
                    f"registry row {material_key!r} carries no density; measure_part mass "
                    "needs density_g_cm3=")
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)


    if os.environ.get("CHUDWARE_UNDO_AGENTS") == "1":
        # The switch the daemon itself reads (core/hostd/doc_registry.cpp, preCall): without
        # it the daemon denies doc_undo/doc_redo to mcp/agent clients, so a registered tool
        # could only ever fail. Read at registration time, like the daemon's own env.
        @mcp.tool()
        def undo(doc_id: Optional[str] = None) -> str:
            """Undo the last edit on the current part.

            Registered only because CHUDWARE_UNDO_AGENTS=1 is set (the same switch the daemon
            reads); by default the daemon denies undo to mcp/agent connections (``undo_denied``)
            and this tool is not offered. Without it: add_features(ops=[{"op":
            "delete_feature"|"edit_feature", ...}]) removes/alters a feature you just added,
            and plm_timeline() / plm_rollback(to="-1") roll the whole document back.

            After undo, confirm the rolled-back state with get_part / measure_part.
            """
            try:
                d = _doc(doc_id)
                r = cb.call("doc_undo", {"doc_id": d})
                _publish_current(d)
                return _dumps(r)
            except Exception as e:  # noqa: BLE001
                return _err(e)

        @mcp.tool()
        def redo(doc_id: Optional[str] = None) -> str:
            """Redo the last undone edit on the current part.

            Registered only because CHUDWARE_UNDO_AGENTS=1 is set (the same switch the daemon
            reads); by default the daemon denies redo to mcp/agent connections (``undo_denied``)
            and this tool is not offered. See undo for the alternatives.

            After redo, confirm the restored state with get_part / measure_part.
            """
            try:
                d = _doc(doc_id)
                r = cb.call("doc_redo", {"doc_id": d})
                _publish_current(d)
                return _dumps(r)
            except Exception as e:  # noqa: BLE001
                return _err(e)



    @mcp.tool()
    def show_in_app(doc_id: Optional[str] = None) -> str:
        """Request presentation of an open document without changing the user's focus.

        In daemon mode the shared document remains live. In legacy in-process mode
        a handoff copy is published and refreshed after later edits. A successful
        request does not imply that an app is connected or that a dismissed tab reopened.
        """
        try:
            d = _doc(doc_id)
            if cb.active_daemon_mode():
                return _dumps(cb.call("doc_present", {"doc_id": d}))
            pub = _publish_current(d, _present=True)
            if not pub:
                return _dumps({"ok": False, "doc_id": d,
                               "error": "could not publish (no geometry or handoff failed)"})
            return _dumps({"ok": True, "doc_id": d, **pub})
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def list_parts(limit: int = 100, cursor: int = 0, detail: bool = False) -> str:
        """List open documents in pages; cursor is a zero-based offset and limit is 1..500.

        Each row has doc_id, name, kind, feature_count, dirty, path and revision,
        plus flags that are set (empty, presented, other_writer, …); detail=True
        returns the engine's full rows (save revisions, file stamps, writers).
        held_by lists other_writer and/or unsaved_human_edits; such a document survives
        close_part(discard=True) (document_still_open) and keeps its file path bound.
        path is null and saved_revision -1 until save_part (or an open from a file) binds
        a file; such a part exists only in the engine.

        `drawings` lists every open drawing (dwg-… ids, including those a .step+ restored
        when it opened) with its source_doc_id and source_state: "closed" means its part
        was closed and the drawing is a frozen copy, not the drawing of a reopened part."""
        try:
            if type(limit) is not int or not 1 <= limit <= 500 or type(cursor) is not int or cursor < 0:
                raise ValueError("limit must be an integer from 1 to 500 and cursor a nonnegative integer")
            result = cb.call("doc_list", {})
            docs = result.get("docs") or []
            page = docs[cursor:cursor + limit]
            for row in page:
                if isinstance(row, dict):
                    row["held_by"] = _doc_holders(row)
            cb.lease_documents(page)
            # The caller now sees what each id names: refresh the doc-identity guard.
            cb.note_doc_identities(page)
            if not detail:
                from services.mcp.workspace_tools import compact_doc_row
                shown = [compact_doc_row(row) for row in page]
            else:
                shown = page
            out = {**result, "docs": shown, "total": len(docs), "cursor": cursor,
                   "limit": limit, "next_cursor": (
                       cursor + len(page) if cursor + len(page) < len(docs) else None)}
            drawings = open_drawings()
            if drawings is not None:
                names = {e.get("doc_id"): e.get("name") for e in docs if isinstance(e, dict)}
                out["drawings"] = [
                    {**row, **({"source_name": names[row["source_doc_id"]]}
                               if row.get("source_doc_id") in names else {})}
                    for row in drawings]
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)



    def _release_drawings_of(rows: Optional[list]) -> dict:
        """Close the drawings of a just-closed part that had nothing unsaved.

        The engine keeps a closed part's drawings as frozen copies (still readable by
        id), so every reopen of the same .step+ left one more set of dwg ids alive beside
        the new ones. A clean drawing is already in the part's file; only one with unsaved
        edits is kept, and named, so it is not lost. *rows* is open_drawings(part) read
        BEFORE the close: freezing bumps each drawing's revision, so after it every one
        reads as dirty."""
        if not rows:
            return {}
        closed, kept = [], []
        for row in rows:
            wid = row.get("doc_id")
            if row.get("dirty"):
                kept.append({"doc_id": wid, "name": row.get("name"),
                             "reason": "unsaved drawing edits; export_drawing it or "
                                       "close_part(doc_id=<it>, discard=True)"})
                continue
            try:
                if (cb.call("drawing_close", {"doc_id": wid}) or {}).get("closed"):
                    closed.append(wid)
            except Exception as exc:  # noqa: BLE001
                kept.append({"doc_id": wid, "name": row.get("name"), "reason": str(exc)})
        out: dict = {}
        if closed:
            out["closed_drawings"] = closed
        if kept:
            out["kept_drawings"] = kept
        return out

    def _close_drawing(drawing_id: str, discard: bool) -> str:
        rows = open_drawings()
        row = next((r for r in rows or [] if r.get("doc_id") == drawing_id), None)
        if rows is not None and row is None:
            return _dumps({"ok": False, "code": "document_not_found", "doc_id": drawing_id,
                           "drawings": [r.get("doc_id") for r in rows]})
        if row is not None and row.get("dirty") and not discard:
            return _dumps({"ok": False, "code": "unsaved_changes", "doc_id": drawing_id,
                           "dirty": True,
                           "message": "This drawing has unsaved edits: save its part "
                                      "(save_part) or export_drawing it first, or pass "
                                      "discard=True to close it anyway."})
        r = cb.call("drawing_close", {"doc_id": drawing_id}) or {}
        if not r.get("closed"):
            return _dumps({"ok": False, "code": "document_not_found", "doc_id": drawing_id})
        _unpublish(drawing_id)
        if _CUR["doc_id"] == drawing_id:
            _CUR["doc_id"] = None
        return _dumps({"ok": True, "closed": True, "doc_id": drawing_id, "kind": "drawing",
                       **({"discarded": True} if discard else {})})

    def _doc_holders(row: dict) -> list:
        """The holders hostd's doc_list row reveals: other_writer (another client attached
        read-write, e.g. the app tab in edit mode or another agent) and unsaved_human_edits.
        hostd does not list another agent's running turn or an edit hold."""
        return ([h for h, on in (("other_writer", row.get("other_writer")),
                                 ("unsaved_human_edits", row.get("human_dirty"))) if on])

    def _still_open_holders(row: Optional[dict]) -> dict:
        """held_by for a document a close left open. Holders doc_list cannot show read as
        user_document (a user's part stays open under any viewer) or agent_run_or_edit_hold."""
        if not isinstance(row, dict):
            return {"held_by": ["unknown"]}
        held = _doc_holders(row) or [
            "user_document" if row.get("origin_kind") == "gui" else "agent_run_or_edit_hold"]
        return {"held_by": held, "origin_kind": row.get("origin_kind")}

    @mcp.tool()
    def close_part(doc_id: Optional[str] = None, discard: bool = False) -> str:
        """Close a part document and free it. Clears the current part if it was current.

        Agent changes are saved automatically when possible. A document with outstanding
        human edits is not automatically saved or destroyed. discard=True releases this
        exact document (an assembly, a scratch document or a copy alike) and frees its name:
        your own agent run and the app's read-only view of it do not keep it open. Another
        agent or a human editing it does; dirty work may be retained for recovery.

        ok:true means the document closed (closed:true). When another holder keeps it open
        the reply is ok:false, code:"document_still_open", detached:true, closed:false with
        held_by (other_writer = another client has it read-write, unsaved_human_edits,
        user_document = the user's part, which a viewer keeps open, or
        agent_run_or_edit_hold): your client let go, but its name and
        path stay bound. Build a replacement with new_part(name, fresh=True) and save it to
        a new path, or keep editing that doc_id.

        Closing a part also closes its drawings (dwg-… ids) that have nothing unsaved,
        so a reopened copy's drawings are the only ones left; a drawing with unsaved edits
        stays open, frozen, and is listed under kept_drawings. doc_id may also name one
        drawing (a dwg-… id) to close just it; discard=True closes it even with
        unsaved edits. A scratch document (new_part/new_assembly(scratch=True) or
        import_part(copy=True)) is always discarded.

        discard=True also deletes the .step+ file new_part created and auto-saved for this
        document in the project folder, listed in removed_files, when the document really
        closed and nothing else wrote that file: a file that existed before, or that
        save_part, export_part or the app saved, is never deleted, and a
        document_still_open reply keeps it.
        """
        try:
            if isinstance(doc_id, str) and doc_id.strip().lower().startswith("dwg"):
                return _close_drawing(doc_id.strip(), discard)
            d = _doc(doc_id)
            if is_scratch_doc(d):
                discard = True  # a scratch copy has nothing to keep: release it whole
            if not discard:
                rows = (cb.call("doc_list", {}) or {}).get("docs", [])
                entry = next((e for e in rows if isinstance(e, dict)
                              and e.get("doc_id") == d), None)
                if entry is None:
                    return _dumps({"ok": False, "code": "document_not_found", "doc_id": d})
                rev, saved_rev = entry.get("revision"), entry.get("saved_revision")
                unsaved = bool(entry.get("dirty") or entry.get("human_dirty") or (
                    type(rev) is int and type(saved_rev) is int and rev > saved_rev))
                if unsaved:
                    result = {"ok": True, "doc_id": d}
                    persist_result(d, result)
                    if result.get("persist_error"):
                        return _dumps({"ok": False, "code": "unsaved_changes", "doc_id": d,
                                       "dirty": True, "persist_error": result["persist_error"]})
                    current = next((e for e in (cb.call("doc_list", {}) or {}).get("docs", [])
                                    if isinstance(e, dict) and e.get("doc_id") == d), {})
                    if not current:
                        return _dumps({"ok": False, "code": "document_not_found", "doc_id": d})
                    rev, saved_rev = current.get("revision"), current.get("saved_revision")
                    if (current.get("dirty") or current.get("human_dirty") or
                            (type(rev) is int and type(saved_rev) is int and rev > saved_rev)):
                        return _dumps({"ok": False, "code": "unsaved_changes", "doc_id": d,
                                       "dirty": True, "message": "Document changed during save."})
            bound_path = None
            if discard:
                bound_path = next((e.get("path") for e in
                                   (cb.call("doc_list", {}) or {}).get("docs", [])
                                   if isinstance(e, dict) and e.get("doc_id") == d), None)
            drawings_before = open_drawings(d)
            method = "doc_discard" if discard and cb.active_daemon_mode() else "doc_close"
            # The agent is done with the part: a connection that another tool call of this
            # server used does not keep it open.
            r = cb.call(method, {"doc_id": d, **({"own_process": True} if method == "doc_close"
                                                 and cb.active_daemon_mode() else {})})
            if r.get("ok") is False:
                return _dumps({**r, "doc_id": d})
            # A completed close (including daemon detach while another client keeps the
            # document alive) ends this process's ownership. Drop every per-doc cache now;
            # the unsaved-changes refusal above returns before reaching this point.
            _PROCESS_DOCS.discard(d)
            forget_touched_doc(d)
            forget_scratch_doc(d)
            if r.get("detached"):
                forget_minted_scratch_file(d)  # still open elsewhere: its file stays
                _unpublish(d)
                if _CUR["doc_id"] == d:
                    _CUR["doc_id"] = None
                still = open_drawings(d)
                # Not closed is not success: this client let go, but the document, its name
                # and its file binding live on. ok:false + a code an agent can branch on.
                row = next((e for e in (cb.call("doc_list", {}) or {}).get("docs", [])
                            if isinstance(e, dict) and e.get("doc_id") == d), None)
                return _dumps({"ok": False, "code": "document_still_open",
                               "detached": True, "closed": False, "doc_id": d,
                               **({"discarded": r.get("discarded", False)} if discard else {}),
                               **({"drawings": [w.get("doc_id") for w in still]}
                                  if still else {}),
                               **_still_open_holders(row),
                               "error": (r.get("note") or "document remains open").strip(),
                               "hint": (
                                   "This client detached, but the document stays open (see "
                                   "held_by), so its name and path stay bound: new_part(<same "
                                   "name>) would RESUME it with its old features, and "
                                   "save_part to its path from another doc is refused "
                                   "(path_bound_to_other_doc). Build the replacement with "
                                   "new_part(<name>, fresh=True) and save it under a new "
                                   "path, or edit this doc_id in place.")})
            _unpublish(d)  # drop its mirror tab in the app
            if _CUR["doc_id"] == d:
                _CUR["doc_id"] = None
            # Prune recovery aliases that resolve to this now-closed doc. The bridge
            # outlives daemon restarts (which reset the doc-id counter), so a stale
            # old_id -> d alias could later misroute an agent's call to a REUSED d.
            for k in [k for k in _DOC_ALIASES if k == d or _resolve_alias(k) == d]:
                _DOC_ALIASES.pop(k, None)
            out = {"ok": True, "closed": r.get("closed", True), "doc_id": d,
                   **({"discarded": r.get("discarded", True)} if discard else {})}
            removed = (remove_minted_scratch_file(d, bound_path)
                       if discard and out["closed"] is not False else [])
            forget_minted_scratch_file(d)
            if removed:
                out["removed_files"] = removed
            out.update(_release_drawings_of(drawings_before))
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def inspect_native_files(paths: list[str], output_path: Optional[str] = None,
                             ops_file: Optional[str] = None) -> str:
        """Inspect native .step+ metadata WITHOUT opening a document or evaluating geometry.

        paths: absolute native file paths inside CHUDWARE_FS_ROOT. Returns native schema,
        document name/id, canonical document_hash (FNV, NOT SHA256), feature ids/labels/types,
        component ids/names/sources/transforms/fixed flags and literal/resolved dependencies.
        Unsupported dependency formats and per-file errors are reported, never guessed.
        Dependencies are metadata only: their files are not imported, compiled or solved.

        For large inventories supply output_path: a NEW absolute .json report path inside
        the project root, with an existing parent. Persists the FULL native result and
        returns counts, bounded failure previews and output_path. Existing files are never
        overwritten. Without output_path, replies above 32 KiB become an explicit summary;
        repeat with output_path or smaller batches for full metadata. Native CAD is read-only.

        ops_file: an add_features recipe (the same JSON ops_file add_features takes). Each
        file then carries recipe_match: matches, recipe_features / file_features counts and
        the feature names the recipe builds that the file lacks (missing) or the file has that
        the recipe does not (extra). A file saved from an older recipe shows up as
        matches:false without opening it.
        """
        try:
            if not isinstance(paths, list) or not paths:
                raise ValueError("paths must be a non-empty list of absolute .step+ paths")
            guarded = [_native_file_path(p, f"paths[{i}]", native=True)
                       for i, p in enumerate(paths)]
            report = _native_report_path(output_path) if output_path is not None else None
            names = _recipe_names(_read_ops_file(ops_file)) if ops_file is not None else None
            result = cb.call("doc_file_operations", {"action": "inspect", "paths": guarded})
            if names is not None and isinstance(result, dict):
                for entry in result.get("files") or []:
                    if isinstance(entry, dict) and entry.get("ok") is not False:
                        entry["recipe_match"] = _recipe_match(names, entry)
            return _native_file_reply(result, report)
        except Exception as exc:  # noqa: BLE001
            return _native_file_error(exc, "inspect")

    @mcp.tool()
    def read_native_file(path: str, sections: Optional[list[str]] = None,
                         feature_ids: Optional[list[str]] = None,
                         component_ids: Optional[list[str]] = None,
                         include_params: bool = True) -> str:
        """Read a saved .step+ file's feature tree, components, mates, materials and metadata WITHOUT opening it.

        Path may be absolute or relative to CHUDWARE_FS_ROOT, but must remain inside it.
        Choose sections or feature_ids/component_ids to narrow the reply. sections:
        features, components, mates, explode, material, body_materials, appearances,
        face_appearances, meta, equations, configurations, rollback_after, studies. Large strings
        (including embedded BREP) are omitted; the saved file is never modified.
        Each component carries its stored `source` and `source_resolved`, the absolute file
        path. To insert the same file into another assembly, use `source_resolved`.
        """
        return _native_read_file(path, sections, feature_ids, component_ids, include_params)

    @mcp.tool()
    def relocate_native_files(plan_path: str) -> str:
        """Copy native .step+ files with metadata-only renames/rebased references; NEVER solve.

        plan_path: absolute, project-jailed UTF-8 JSON file (at most 16 MiB), containing
        {"entries":[{"path":"/old.step+","destination":"/new.step+","name":"Human name",
                     "component_names":{"component_id":"Human component name"}}],
         "path_map":{"/old/dependency.step+":"/new/dependency.step+"}}.
        name/component_names are optional; path_map may be empty. All source, destination,
        and map key/value paths must be absolute and inside CHUDWARE_FS_ROOT. The wrapper
        supplies action="relocate". Do not include feature edits or feature-name renames.

        Native preflight checks the WHOLE plan for malformed maps/collisions/overwrites
        before writing any CAD. Original files remain untouched. Each copy changes ONLY
        document/component display names and declared file-reference strings: resolve old
        relative references at the old parent, apply path_map, then rebase at the new
        parent, including unmapped dependencies. IDs, feature parameters except file refs,
        materials/finishes, mates, reference frames, poses and embedded model data survive;
        stale optional display/BREP caches are invalidated, not re-provenanced.
        Unsupported dependency forms are surfaced rather than guessed. No geometry
        compilation, assembly solve, flattening, or Python native-container editing occurs.

        I/O failures can leave honest partial copies; inspect failures before retrying.
        The full native outcome is saved to a unique .result-<id>.json beside the plan;
        reply contains counts, bounded failures and missing required direct-reference
        previews and output_path. Existence is checked after this batch, not promised for
        later mappings; it does not establish transitive closure. Optional embedded and
        documentary provenance is not required. A report-write failure preserves
        native_ok/counts and must NOT be treated as proof nothing was copied.
        """
        try:
            source = _native_file_path(plan_path, "plan_path")
            if not Path(source).is_file():
                raise ValueError("plan_path must name an existing regular JSON file")
            with open(source, "rb") as stream:
                data = stream.read(_NATIVE_FILE_PLAN_LIMIT + 1)
            if len(data) > _NATIVE_FILE_PLAN_LIMIT:
                raise ValueError("relocation plan exceeds 16 MiB")
            plan = json.loads(data.decode("utf-8"), object_pairs_hook=_native_plan_object)
            if not isinstance(plan, dict) or set(plan) != {"entries", "path_map"}:
                raise ValueError("plan must contain exactly entries and path_map")
            if not isinstance(plan["entries"], list) or not plan["entries"]:
                raise ValueError("entries must be a non-empty list")
            if not isinstance(plan["path_map"], dict):
                raise ValueError("path_map must be an object of absolute paths")
            entries = []
            for i, entry in enumerate(plan["entries"]):
                if (not isinstance(entry, dict) or not {"path", "destination"} <= set(entry)
                        or set(entry) - {"path", "destination", "name", "component_names"}):
                    raise ValueError(f"entries[{i}] requires path/destination; only name/"
                                     "component_names are optional")
                if "name" in entry and not isinstance(entry["name"], str):
                    raise ValueError(f"entries[{i}].name must be a string")
                names = entry.get("component_names", {})
                if not isinstance(names, dict) or any(
                        not isinstance(v, str) for v in names.values()):
                    raise ValueError(f"entries[{i}].component_names must map ids to strings")
                source_path = _native_file_path(
                    entry["path"], f"entries[{i}].path", native=True)
                destination = _native_file_path(
                    entry["destination"], f"entries[{i}].destination", native=True)
                if os.path.lexists(entry["destination"]):
                    raise FileExistsError(
                        f"entries[{i}].destination already exists; no files were copied")
                entries.append({**entry, "path": source_path, "destination": destination})
            path_map = {}
            for old, new in plan["path_map"].items():
                guarded_old = _native_file_path(old, "path_map key")
                guarded_new = _native_file_path(new, "path_map value")
                if guarded_old in path_map:
                    raise ValueError("path_map contains duplicate normalized source paths")
                path_map[guarded_old] = guarded_new
            report = _native_report_path(str(
                Path(source).with_name(f"native-relocation.result-{uuid4().hex}.json")))
            result = cb.call("doc_file_operations", {
                "action": "relocate", "entries": entries, "path_map": path_map,
            })
            return _native_file_reply(result, report)
        except Exception as exc:  # noqa: BLE001
            return _native_file_error(exc, "relocate")

    def _path_bound_refusal(d: str, path: str, other: Optional[str], open_docs: list) -> dict:
        """save_part's reply when `path` is the file another open document is bound to."""
        name = next((e.get("name") for e in open_docs if e.get("doc_id") == other), None)
        who = f"{other} ({name!r})" if name else str(other or "another open document")
        return {
            "ok": False, "code": "path_bound_to_other_doc", "doc_id": d, "path": path,
            "other_doc_id": other, "other_doc_name": name,
            "error": (f"Save refused: {os.path.basename(path)} is bound to open document "
                      f"{who}, which was opened from or saved to it. Nothing was written."),
            "hint": (f"Edit {other} in place and save_part(doc_id={other!r}), or free the "
                     f"path with close_part(doc_id={other!r}, discard=True) and save again. "
                     "If that close returns document_still_open, another holder keeps "
                     f"{other} open: save this document under a new path instead.")}

    @mcp.tool()
    def save_part(path: Optional[str] = None, doc_id: Optional[str] = None,
                  allow_empty: bool = False, cache: Optional[str] = None) -> str:
        """Save the part as Chudware's NATIVE .step+ — the editable, reopenable format. PREFER THIS.

        .step+ is the only format that round-trips the full PARAMETRIC feature tree (so the user
        can keep editing parameters/features), its SIMULATION STUDIES (FEA/CFD setups + results),
        and any associated 2D drawings — all in one file the desktop app opens fully editable. Use
        this to deliver a part the user will keep working on. (export_part writes flat interchange
        or mesh files: a plain STEP/STL has geometry only, no feature history or studies.)
        A drawing_doc_id is not a part: save it separately with
        export_part(fmt="draw+", doc_id=drawing_doc_id, path=...), or save its open
        source part with save_part to preserve the associated drawing in the .step+.


        path : where to write. Omitting it saves an established native file in place;
               a detached native import receives an unused project filename, even after
               authored edits. A scratch document goes to the scratch folder. Other new
               docs use CHUDWARE_PROJECT_SAVE_DIR and the document name; without a project
               or bound native file, an explicit save falls back to a temp .step+.
               A ".step+" extension is added when absent; another CAD extension is REPLACED,
               so save_part("bracket.step") writes "bracket.step+", never
               "bracket.step.step+". Returns the written path and bytes, plus a note when
               the requested extension was rewritten. An explicit path may save a scratch
               import back to its source, subject to the user-tab protection below.

        Explicit paths are destinations, not design names: save_part(path="arm_revD_final5.step+")
        writes that exact requested filename (subject only to path canonicalization and the
        native .step+ extension rule above). Version-token normalization applies only when
        MINTING a new document, not to saved files or already-open documents. Saving never
        renames or removes a user-authored revision file; an explicit destination can retire
        only a stale copy this harness itself placed for the SAME document. To revise an
        existing design, open/edit that document and save it in place; an explicitly chosen
        different path is not silently merged with or redirected to the series base.

        On an assembly (or any doc with 2+ world bodies) the reply carries non-blocking
        `warnings:["placement_unverified: N component(s) placed by transform with no
        check_interference since last mutation"]`: the save happened, but N component poses
        asserted via asm_add_component(at=/rotate=) have not been re-validated since the last
        mutation. Run check_interference plus measure_between / list_world_bodies against the
        expected envelope, then save again.
        Saving with an active rollback bar succeeds but reports `rollback.after`,
        `rollback.hidden_features`, and a loud warning listing the unbuilt suffix.
        Restore the full history before presenting it as complete.
        A part still on the placeholder material (or an assembly with such component parts)
        saves with a `material_unset: ...` warning: set_material on those parts.

        Agent edits are automatically persisted to their native file or project destination.
        The system reports persistence errors and does not silently save unsaved human edits.
        cache= picks the rebuild caches a part's file carries: "full" (default: build
        checkpoints and display mesh), "result" (no build checkpoints: the first edit after
        reopen rebuilds the tree) or "none" (no checkpoints and no display mesh). Use "result"
        for a part kept in version control: a long tree's checkpoints can exceed 100 MB. The
        choice holds for that document's later saves until another is given.
        Empty documents (no bodies, studies or mesh references) are refused without
        writing; allow_empty=True explicitly saves one. A document containing only
        studies, mesh references, or an unbuilt rollback suffix is not empty.
        A file the user has open in a tab is refused too (`path_open_in_user_tab`, naming the
        open doc_id): edit that document in place so the user sees the change live, then save
        it — never rebuild it in a second document and save that over its file.
        A path another open document is bound to (it was opened from or saved there) is
        refused with `path_bound_to_other_doc`, naming that other_doc_id: edit and save that
        document in place, or close_part(other_doc_id, discard=True) and retry; if that close
        reports document_still_open, another holder keeps it, so save under a new path.
        """
        try:
            d = _doc(doc_id)
            if isinstance(d, str) and d.startswith("dwg-"):
                drawing = cb.call("drawing_get", {"doc_id": d, "lines": False})
                source = drawing.get("source_doc_id") or drawing.get("source")
                return _dumps({
                    "ok": False, "code": "drawing_requires_export",
                    "reason": "drawing_requires_export", "doc_id": d,
                    "source_doc_id": source,
                    "error": ("save_part saves a part or assembly as .step+, not a drawing. "
                              "No file was written."),
                    "hint": (f'For a standalone drawing use export_part(fmt="draw+", '
                             f'doc_id="{d}", path=...). To embed an associated drawing, '
                             "save its open source part with save_part instead."),
                })
            if not allow_empty and not cb.call(
                    "asm_world_bodies", {"doc_id": d, "explode": False}).get("bodies") \
                    and not (cb.call("sim_study_list", {"doc_id": d}) or {}).get("studies") \
                    and not _part_has_mesh_references(d):
                tree = (cb.call("doc_tree", {"doc_id": d}) or {}).get("tree")
                if not rollback_hidden_features(tree):
                    return _dumps({"ok": False, "reason": "no_bodies_empty_document",
                                   "doc_id": d,
                                   "content": "Save refused: document has no bodies, studies or mesh references. "
                                              "If an add_features batch was just rejected, nothing from it was kept: "
                                              "fix the failed feature and resend the whole batch, then save."})
            # K3: canonicalise the caller-supplied path so any '..' traversal sequences are
            # fully resolved before we pass them to the engine.  This means the caller sees
            # exactly where the file will be written (no hidden navigation).
            out = (_sanitize_output_path(path) if path
                   else _default_deliverable_path(d, ".step+"))
            open_docs = [e for e in (cb.call("doc_list", {}) or {}).get("docs", [])
                         if isinstance(e, dict)]
            prior_path = next((e.get("path") for e in open_docs if e.get("doc_id") == d), None)
            note = None
            if not out.lower().endswith(".step+"):
                # A caller who wrote "bracket.step" asked for a CAD file by name and gets the
                # native format regardless — but blindly APPENDING produced "bracket.step.step+"
                # (measured live 2026-07-29; the user has a lexus_f_keychain.step.step+ from a
                # real session). A doubled extension is confusing in a file browser and makes the
                # part look like two nested formats. So: REPLACE a recognised CAD extension,
                # APPEND when there is none. A dotted base name that is not a known extension
                # ("v1.2_bracket") is left intact by construction, because only CAD_EXTS match.
                stem, dot, ext = out.rpartition(".")
                if dot and stem and ext.lower() in _CAD_EXTS_FOR_SAVE:
                    out = f"{stem}.step+"
                    note = (f"requested extension '.{ext}' replaced with '.step+' — save_part "
                            f"always writes the native editable format (use export_part for a "
                            f"flat .{ext.lower()})")
                else:
                    out += ".step+"
            # One design is one document: the file the USER has open in a tab is edited in
            # place, never replaced from a second document. Overwriting it from another doc left
            # the user's tab showing the old model (no revision of THAT doc ever changed, so
            # nothing reached the viewport) and a later save of the tab would silently put the
            # old model back over the agent's file (2026-09-27: a new "sixaxis_arm_revD"
            # assembly was saved over sixaxis_arm.step+ while the user watched rev C for 80 min).
            holder = user_doc_open_at(open_docs, out, d)
            if holder is not None:
                return _dumps({
                    "ok": False, "reason": "path_open_in_user_tab", "doc_id": d,
                    "path": out, "open_doc_id": holder.get("doc_id"),
                    "open_doc_name": holder.get("name"),
                    "content": (
                        f"Save refused: {os.path.basename(out)} is open in the user's tab as "
                        f"{holder.get('doc_id')}. Apply your changes to {holder.get('doc_id')} "
                        f"in place (add_features / asm_* with doc_id={holder.get('doc_id')}) so "
                        "the user sees them live, then save_part(doc_id="
                        f"{holder.get('doc_id')}); or save this document under a new name.")})
            try:
                save_params = {"doc_id": d, "path": out, "if_no_human_dirty": True}
                if cache is not None:
                    if cache not in ("full", "result", "none"):
                        return _dumps({"ok": False, "code": "invalid_cache",
                                       "error": 'cache must be "full", "result" or "none"'})
                    save_params["cache"] = cache
                r = cb.call("doc_save", save_params)
            except cb.CoreError as exc:
                if exc.code != "path_bound_to_other_doc":
                    raise
                r = {"ok": False, "code": exc.code,
                     "other_doc_id": (exc.detail or {}).get("other_doc_id")
                     if isinstance(exc.detail, dict) else None}
            if r.get("ok") is False and r.get("code") == "path_bound_to_other_doc":
                return _dumps(_path_bound_refusal(d, out, r.get("other_doc_id"), open_docs))
            if r.get("ok") is False:
                return _dumps({**r, "ok": False, "doc_id": d, "path": out})
            written = r.get("path", out)
            ok = os.path.exists(written)
            retired = None
            if ok:
                _note_session_saved(d, written)
                note_explicit_save(d, written)
                if path:
                    # An explicit destination supersedes a copy the harness placed itself —
                    # only the file THIS doc lived in until now (doc ids are reused across
                    # engine restarts, so the record alone never authorizes a delete).
                    retired = retire_harness_copy(d, written, prior_path)
                elif prior_path != written:
                    note_harness_saved_path(d, written)
            res = {"ok": ok, "format": "step+", "native": True, "doc_id": d,
                   "path": written, "saved_revision": r.get("saved_revision"),
                   "cache": r.get("cache"), "bytes": (os.path.getsize(written) if ok else 0)}
            if retired:
                res["removed_stale_copy"] = retired
            if note:
                res["note"] = note
            # Non-blocking placement provenance (assembly-merge discipline): a
            # transform-placed component nobody re-checked is how a merge ships off-frame.
            warnings = placement_warnings(d)
            if r.get("rollback"):
                res["rollback"] = r["rollback"]
                res["warning"] = r["warning"]
                warnings = [r["warning"], *warnings]
            warnings.extend(_material_save_warnings(d))
            if warnings:
                res["warnings"] = warnings
            return _dumps(res)
        except Exception as e:  # noqa: BLE001
            return _err(e)


    # Document edit jobs: their work is one engine rebuild, unlike a long simulation solve.
    _DOC_REBUILD_JOBS = frozenset({"add_features", "simplify_part"})

    def _rebuild_progress() -> Optional[list]:
        """The engine's rebuilds in flight; None when the engine cannot say (older build)."""
        try:
            reply = cb.call("prof_compile_progress", {})
        except Exception:
            return None
        compiles = reply.get("compiles") if isinstance(reply, dict) else None
        return compiles if isinstance(compiles, list) else None
    _DOC_REBUILD_OVERDUE_S = 300.0

    @mcp.tool()
    @result_contract("Job completion does not imply operation success; inspect the nested result.")
    def get_job(job_id: str) -> str:
        """Poll a background job including a long STEP import_part or simulation.

        Returns {status: "running"|"done"|"error", elapsed_s}; when done, the solve `result`
        is included. A document edit job still running after 5 min sets overdue:true;
        sim_cancel(job_id) gives such an edit up and leaves the document unchanged.
        A running STEP import reports progress.source_bytes and rebuild rows for active
        compiles, including body_index and body_key during display tessellation.
        A running add_features/simplify_part job reports rebuild: the engine's live position
        in each rebuild in flight (feature_index of feature_count, feature id/type/name,
        feature_elapsed_s on that feature and compile_elapsed_s).
        "done" means execution finished, not that it succeeded: a result with ok:false
        also sets this reply's ok:false and exposes its error, code, reason and detail.
        Polling a long solve this way never trips the per-call transport timeout that would
        otherwise drop the whole session.
        For durable simulation jobs, progress.probe contains the live fill counters.
        progress.last_advance_s is time since counters or phase last changed, not
        time since a heartbeat. progress.stalled is true only while running with
        more than 120 seconds without advancement and without solver CPU use;
        progress.summary/fill name the mesh fill the counters belong to (a fill's
        sub_phase "complete" is not the job finishing). Cancel for lack of progress
        only when stalled is true, not for a healthy long mesh probe.
        """
        # The process-local mapping lookup is the only work allowed under _JOB_LOCK.
        # Durable lookup can touch SQLite; a DONE snapshot can additionally wait for a
        # cross-process collect claim, call the engine, and persist a study.
        with _JOB_LOCK:
            thread_job = _JOBS.get(job_id)
            snap = dict(thread_job) if thread_job is not None else None
        if snap is None and isinstance(job_id, str) and job_id.startswith(
                _DURABLE_JOB_PREFIX):
            durable_job = durable_job_snapshot(job_id)
            snap = dict(durable_job) if durable_job is not None else None
        if snap is None:
            if isinstance(job_id, str) and not job_id.startswith(_DURABLE_JOB_PREFIX):
                return _dumps({
                    "ok": False, "code": "job_not_in_this_process",
                    "error": f"unknown job_id {job_id!r} in this MCP server",
                    "hint": ("job-* ids are in-process jobs of the MCP server that started "
                             "them and do not survive a server restart; the edit may "
                             "already be applied — read get_part(doc_id, summary=True) or "
                             "list_parts before resending. Simulation (durable) job ids "
                             "survive restarts.")})
            return _dumps({"ok": False, "error": f"unknown job_id {job_id!r}"})
        out = {"ok": True, "job_id": job_id, "status": snap["status"], "kind": snap["kind"]}
        if snap.get("started_at"):
            out["elapsed_s"] = round((snap.get("done_at") or time.time()) - snap["started_at"], 1)
            if (snap["status"] == "running" and snap["kind"] in _DOC_REBUILD_JOBS
                    and out["elapsed_s"] > _DOC_REBUILD_OVERDUE_S):
                out["overdue"] = True
                out["note"] = (
                    f"This document rebuild has run {out['elapsed_s'] / 60:.0f} min; rebuilds "
                    "normally take seconds. Waiting longer rarely helps, and later edits to "
                    f"this document queue behind it. sim_cancel('{job_id}') gives the edit up "
                    "and leaves the document as it was; then build that step another way. The "
                    "engine gives up by itself on a step that takes longer than 20 min.")
        if snap["status"] == "running" and (snap["kind"] in _DOC_REBUILD_JOBS
                                             or snap["kind"] == "import_part"):
            rebuild = _rebuild_progress()
            if rebuild is not None:
                out["rebuild"] = rebuild
        if snap.get("progress"):
            progress = dict(snap["progress"])  # retain the final phase on done/error, too
            # LBM reports progress via a file the engine writes each checkpoint — fold it in so the
            # built-in CFD path gets an ETA-style readout like OpenFOAM (report footnote).
            pf = progress.pop("progress_file", None)
            if pf:
                try:
                    with open(pf, encoding="utf-8") as fh:
                        progress.update(json.load(fh))
                except (OSError, ValueError):
                    pass  # not written yet / mid-write — keep the seed
            out["progress"] = progress
        if snap["status"] == "done":
            out["result"] = snap["result"]
            result = snap["result"]
            if isinstance(result, dict) and result.get("ok") is False:
                out["ok"] = False
                out["error"] = (result.get("error") or result.get("message")
                                or result.get("reason") or "background operation failed")
                out.update({key: result[key] for key in ("code", "reason", "detail")
                            if key in result})
        elif snap["status"] == "error":
            out["ok"] = False
            out["error"] = snap["error"]
            out.update({key: snap[key] for key in ("code", "detail") if key in snap})
        return _dumps(out)



    @mcp.tool()
    @result_contract("Job completion does not imply operation success; inspect the nested result.")
    def wait_job(job_id: str, timeout_s: float = 120.0, poll_s: float = 2.0,
                 cancel=None, wake=None, progress=None) -> str:
        """Block until a background job (get_job id) finishes or timeout_s passes — use instead of sleep/poll loops.

        Waiting does not cancel the underlying job. A host-supplied cancel callable
        interrupts only this wait; call wait_job again to retrieve its eventual result.
        A host-supplied wake callable (the user sent a message) ends the wait early with
        woken_by set: read the message first, then decide whether the job still matters.
        timeout_s is clamped to 0..900 s, and to the MCP client's request budget when one
        is set (CHUDWARE_MCP_CALL_BUDGET_S; ~50 s under Claude Code), so the wait returns
        still_running:true instead of the client timing the call out. still_running:true
        means the job is still going: call wait_job again.

        Call wait_job as its OWN tool call, not from eval code. An eval cell's timeout counts
        time spent inside tool calls (and the runtime may clamp the timeout you ask for), so
        a long wait interrupts the cell before the job finishes. The finished result stays
        retrievable (get_job(job_id)), so read it in a short eval afterwards.
        """
        try:
            timeout_s = float(timeout_s)
            poll_s = float(poll_s)
        except (TypeError, ValueError):
            raise ValueError("wait_job: timeout_s and poll_s must be numbers of seconds") from None
        timeout_s = max(0.0, min(900.0, timeout_s))
        budget = _mcp_call_budget_s()
        clamped_to_budget = budget is not None and timeout_s > budget
        if clamped_to_budget:
            timeout_s = budget
        poll_s = max(0.5, min(30.0, poll_s))
        start = time.monotonic()
        deadline = start + timeout_s
        next_poll = next_line = start
        shown = ""
        while True:
            now = time.monotonic()
            if now >= next_poll:
                snapshot = json.loads(get_job(job_id))
                if "status" not in snapshot or snapshot["status"] != "running":
                    return _dumps({**snapshot, "waited_s": time.monotonic() - start})
                if progress is not None and now >= next_line:
                    line = _job_progress_text(snapshot)
                    if line != shown:
                        progress({"progress_text": line})
                        shown, next_line = line, now + _JOB_PROGRESS_EVERY_S
                next_poll = time.monotonic() + poll_s
            if cancel is not None and cancel():
                snapshot = json.loads(get_job(job_id))
                return _dumps({**snapshot, "waited_s": time.monotonic() - start,
                               "cancelled_wait": True})
            woken_by = wake() if wake is not None else None
            if woken_by:
                snapshot = json.loads(get_job(job_id))
                result = {**snapshot, "waited_s": time.monotonic() - start,
                          "woken_by": woken_by}
                if snapshot.get("status") == "running":
                    result.update(
                        still_running=True,
                        hint=(f"Wait ended early because the user sent a message; the job "
                              f"keeps running. Read the message, then call "
                              f"wait_job('{job_id}') again only if its result still matters."))
                return _dumps(result)
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                snapshot = json.loads(get_job(job_id))
                result = {**snapshot, "waited_s": time.monotonic() - start}
                if snapshot.get("status") == "running":
                    result.update(still_running=True,
                                  hint=f"Call wait_job('{job_id}') again for the result.")
                    if clamped_to_budget:
                        result["timeout_clamped_s"] = timeout_s
                return _dumps(result)
            time.sleep(min(remaining, max(0.0, next_poll - time.monotonic()), 0.1))

    @mcp.tool()
    def recover_parts(all: bool = False, limit: int = 0) -> str:
        """Reopen auto-saved parts after a server restart (recover a dropped session).

        Every successful add_features auto-persists the part to a recoverable .step+; if the
        server was restarted (e.g. a client timeout killed it) the in-memory docs are gone — call
        this to reload them (each gets a fresh doc_id). list_parts() then shows them.

        By default this recovers ONLY the most-recent prior session's parts (the one that was
        dropped) — not the entire autosave history, so you don't drag in unrelated old docs.
        Pass all=True to reach every autosaved part. In daemon mode this also reopens parts the
        daemon retired (unclosed docs from ended sessions — they were saved and closed instead of
        lingering forever; nothing reopens them except this call or the GUI's recovery prompt).
        Each entry returns its fresh `doc_id` plus the saved `name` and `original_doc_id` so you
        can re-map old handles. Unconsumed snapshots are retained regardless of age.

        limit: at most this many docs are reopened, NEWEST FIRST (0 = the default bound,
        CHUDWARE_RECOVER_MAX_DOCS, 8). Recovery is BOUNDED because a big autosave pile made
        this tool a footgun: one real session held 270 snapshots and all=True reached 1,803,
        and once the engine holds hundreds of similarly-named parts no later call can resolve
        "the part". `skipped` reports how many were left ON DISK (nothing is deleted) — raise
        `limit` to reach them, or name a specific part after a first small recovery.
        """
        try:
            recovered = recover_autosaved(scope="all" if all else "recent",
                                          include_orphaned=True, limit=limit)
            skipped = recover_skipped()
            out = {"ok": True, "recovered": recovered, "count": len(recovered),
                   "scope": "all" if all else "recent", "skipped": skipped}
            if skipped:
                out["note"] = (f"{skipped} older autosaved doc(s) were NOT reopened (they are "
                               "still on disk). Reopening them all leaves no way to identify "
                               "'the part'. Call recover_parts(limit=N) if you need more.")
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)



    # ---------------------------------------------------------------- configurations

    @mcp.tool()
    def list_configurations(doc_id: Optional[str] = None) -> str:
        """List the part's configurations (parametric variants) and which one is active.

        A configuration is a named variant of the SAME feature tree with its own parameter
        overrides and feature suppressions — e.g. "Long" / "Short" of one bracket, or a family of
        sizes. Returns {configurations:[names], active, detail:[{name, param_overrides,
        suppressions}]}. A fresh part has just the implicit "Default". Build variants with
        add_configuration + set_config_override / set_config_suppression, switch with
        activate_configuration; measure_part/render_part then reflect the active variant.
        """
        try:
            return _dumps(cb.call("config_list", {"doc_id": _doc(doc_id)}))
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def add_configuration(name: str, copy_from: Optional[str] = None,
                          doc_id: Optional[str] = None) -> str:
        """Add a new configuration (a named parametric variant) to the current part.

        name      : the new configuration's name (must be unique).
        copy_from : an existing configuration name to seed its overrides/suppressions from
                    (omit to start empty = identical to the base part). Then tailor it with
                    set_config_override / set_config_suppression, and activate_configuration to
                    make it current. The new config is created but NOT activated.
        """
        try:
            d = _doc(doc_id)
            r = cb.call("config_add", {"doc_id": d, "name": name, "copy_from": copy_from})
            failure = _engine_reply_failure(r)
            if failure:
                if failure["applied"]:
                    _publish_current(d)
                return _dumps({**failure, "doc_id": d, "config": name})
            _publish_current(d)
            return _dumps({"ok": True, "doc_id": d, "added": name,
                           "active": (r.get("tree") or {}).get("active_configuration"),
                           "configurations": [c.get("name") for c in
                                              (r.get("tree") or {}).get("configurations", [])]})
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def activate_configuration(name: str, doc_id: Optional[str] = None) -> str:
        """Switch the active configuration. The part rebuilds to that variant's parameters.

        After this, measure_part / render_part / export_part reflect the chosen variant. Returns
        the new active configuration name, the rebuilt body_count (physical solids, the same
        basis as add_features; logical_member_count is the compiled-member count) and
        volume_mm3 with its volume_basis, so you can confirm the switch took (e.g. a suppressed
        feature drops a body, an override changes the volume). If the engine rejects the
        rebuild the result is ok:false with the engine's per-feature reasons.
        """
        try:
            d = _doc(doc_id)
            r = cb.call("config_activate", {"doc_id": d, "name": name})
            failure = _engine_reply_failure(r)
            if failure:
                if failure["applied"]:
                    _publish_current(d)
                return _dumps({**failure, "doc_id": d, "config": name})
            _publish_current(d)
            _autosave(d)
            physical_count = None
            try:
                physical_count = _physical_solid_count(
                    cb.call("asm_world_bodies", {"doc_id": d}))
            except Exception as exc:  # noqa: BLE001
                if getattr(exc, "code", None) == "engine_connection_lost":
                    raise
            exact = r.get("exact") if isinstance(r.get("exact"), dict) else {}
            if isinstance(exact.get("volume_mm3"), (int, float)):
                volume, basis = exact["volume_mm3"], exact.get("basis") or "brep_exact"
            elif isinstance(r.get("volume"), (int, float)):
                volume, basis = r["volume"], "approximate_display_tessellation"
            else:
                volume, basis = None, "unavailable"
            return _dumps({"ok": True, "doc_id": d, "active": name,
                           "body_count": physical_count,
                           "body_count_basis": ("physical_solids" if physical_count is not None
                                                else "unavailable"),
                           "logical_member_count": len((r.get("tess") or {}).get("bodies", [])),
                           "volume_mm3": volume, "volume_basis": basis,
                           "revision": r.get("revision")})
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def set_config_override(config: str, feature_id: str, param: str,
                            value: Optional[Union[float, list]] = None, clear: bool = False,
                            doc_id: Optional[str] = None) -> str:
        """Override one feature parameter in a configuration (the parametric-variant edit).

        config     : the configuration name to edit (see list_configurations).
        feature_id : the feature's id from get_part (e.g. "f1").
        param      : the parameter name on that feature (e.g. "length", "radius", "translate").
        value      : the override value for this configuration only — a plain NUMBER for a scalar
                     param (length/radius/angle…) OR a LIST for a vector param, e.g.
                     translate:[x,y,z] on a `transform` feature (so one assembly file can hold a
                     Default and a STOWED config that differ only in a placement vector).
        clear      : pass True (and omit value) to REMOVE the override so the config falls back to
                     the base value. Exactly one of value / clear=True is required.
        The base/Default config and other configurations are untouched. Activate the configuration
        (or it may already be active) and measure_part to see the effect. If the override
        breaks the build the engine rejects it: the result is ok:false with the engine's
        per-feature reasons and the document keeps its previous overrides.
        """
        try:
            if clear and value is not None:
                return _err(ValueError(
                    "set_config_override: pass value=… to set the override OR clear=true to "
                    "remove it, not both"))
            if not clear and value is None:
                return _err(ValueError(
                    "set_config_override: pass value=… to set the override, or clear=true "
                    "to remove it"))
            d = _doc(doc_id)
            params: dict = {"doc_id": d, "name": config, "feature_id": feature_id,
                            "param": param}
            if clear:
                params["clear"] = True
            elif isinstance(value, (list, tuple)):
                # Vector/array param (e.g. transform.translate): the engine reads it as a raw
                # array (opt_vec3), so the override must be the bare list — NOT wrapped in a
                # {value, expr} scalar object. Coerce numeric components to float.
                params["value"] = [float(x) if isinstance(x, (int, float)) else x for x in value]
            else:
                # Scalar params are {value, expr} objects in the engine; wrap a bare number.
                params["value"] = {"value": float(value), "expr": None}
            r = cb.call("config_set_override", params)
            failure = _engine_reply_failure(r)
            if failure:
                if failure["applied"]:
                    _publish_current(d)
                return _dumps({**failure, "doc_id": d, "config": config,
                               "feature_id": feature_id, "param": param})
            _publish_current(d)
            _autosave(d)
            echoed = None
            if not clear:
                echoed = (params["value"] if isinstance(value, (list, tuple)) else float(value))
            return _dumps({"ok": True, "doc_id": d, "config": config,
                           "feature_id": feature_id, "param": param,
                           "value": echoed,
                           "cleared": bool(clear)})
        except Exception as e:  # noqa: BLE001
            return _err(e)



    @mcp.tool()
    def set_config_suppression(config: str, feature_id: str, suppressed: bool = True,
                               doc_id: Optional[str] = None) -> str:
        """Suppress (or un-suppress) a feature in a configuration — turn a feature ON/OFF per variant.

        config     : the configuration name (see list_configurations).
        feature_id : the feature id from get_part (e.g. "f3" — a fillet, a hole, a boss).
        suppressed : True to remove that feature in this configuration; False to bring it back.
        Lets one variant include a feature (a mounting boss, a chamfer) that another omits, without
        forking the feature tree. Activate the configuration + render_part to confirm.
        """
        try:
            d = _doc(doc_id)
            r = cb.call("config_set_suppression", {"doc_id": d, "name": config,
                                                   "feature_id": feature_id,
                                                   "suppressed": bool(suppressed)})
            failure = _engine_reply_failure(r)
            if failure:
                if failure["applied"]:
                    _publish_current(d)
                return _dumps({**failure, "doc_id": d, "config": config,
                               "feature_id": feature_id})
            _publish_current(d)
            _autosave(d)
            return _dumps({"ok": True, "doc_id": d, "config": config,
                           "feature_id": feature_id, "suppressed": bool(suppressed)})
        except Exception as e:  # noqa: BLE001
            return _err(e)
