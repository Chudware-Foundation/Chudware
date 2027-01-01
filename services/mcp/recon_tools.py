"""Recon MCP tools — reverse-engineer an imported STEP/mesh body into an EDITABLE parametric
feature tree, verified against the source solid by boolean comparison.

  reverse_engineer(source)        -> import (path) or take a doc_id, run the deterministic
                                     recognizer, rebuild base/holes/patterns/fillets as real
                                     features in a NEW part, verify every batch with
                                     eval_compare, and report match % + what was NOT explained.
  compare_parts(doc_a, doc_b)     -> thin wrapper over the core's eval_compare (boolean
                                     common/missing/extra between two docs' solids).
  convert_face_to_sketch(face)    -> "convert entities": one planar face's wire loops as a new
                                     editable sketch feature ON that face.

Design contract: DETERMINISTIC passes
first; heuristics never suppress the raw face list — unclaimed faces are always reported, and
every applied batch is verified against the source solid (regression -> revert -> `rejected`).

The recognizer (`_recognize`) runs 5 deterministic passes over the doc_query face cards
(sid/surf/side/normal/concavity/radius/centroid/area) + doc_adjacency + doc_bbox:
  0. split cylinders — seam-split halves (native SolidWorks/Parasolid) merge back into one
                       cylinder card per axis/radius/span before any pass reads them.
  1. prismatic base  — largest planar face + antiparallel partner at distance d, with
                       perpendicular/parallel laterals explaining >=80% of the remaining area;
                       profile pulled from doc_face_wires (outer wire, fillet arcs un-rounded
                       and blend-setback cap edges pushed back onto their walls so dress-ups
                       stay separate features). A constant-wall box hollow adds a shell.
     When the laterals fall short, the base is the STOCK (the biggest cap outline over the
     full extent) and pockets, steps and through openings are cut extrudes, one per floor
     level (`_level_cuts`).
  2. turned body     — every curved face coaxial on a principal axis through the origin ->
                       ANALYTIC revolve profile from the face params (radius + span from
                       area/(2*pi*r)); no sectioning.
  3. holes           — bore-concavity cylinders -> hole {d=2r, depth|through} entered from the
                       planar cap the bore opens onto (directly or through a 45 deg rim
                       chamfer cone), with a drill-point cone as tip_angle.
  4. patterns        — an exact ring fit (any axis line) over same-radius hole groups -> ONE
                       seed hole + circular pattern (a collinear equal-spacing fallback ->
                       linear pattern).
  5. fillet/chamfer  — CANDIDATES only: small convex cylinders/tori (fillets) and 45 deg +/- 2
                       planar bridges (chamfers). Applied only when a plain-word edge query
                       resolves on the REBUILT body AND the match does not regress; otherwise
                       reported under `candidates` for the caller to try.
"""
from __future__ import annotations

import math
import os
import json
import tempfile
import time
from collections import defaultdict
from contextvars import ContextVar
from typing import TYPE_CHECKING, Optional, Union

from services.mcp import core_bridge as cb
from services.mcp.cad_common import _CUR, _doc, _dumps, _err, _publish_current
from services.mcp.cad_guide import _read_prompt
from services.mcp import recon_nx_hints

if TYPE_CHECKING:
    from mcp.server.fastmcp import FastMCP

# What the source CAD file itself recorded about its features (recon_nx_hints, an NX part's
# chudware.nx_hints/1 document): set by import_part around its reverse_engineer call, never an
# agent-facing parameter.
NATIVE_HINTS: ContextVar = ContextVar("recon_native_hints", default=None)
# Seconds after which reverse_engineer tries no further batch (None: no limit). An import that
# recognizes features on the way in sets it, so a part no pass explains cannot hold the import.
BATCH_BUDGET_S: ContextVar = ContextVar("recon_batch_budget_s", default=None)

# ---------------------------------------------------------------------------
# Hypothesis-ranker hook (flag-gated, default OFF)
#
# Set env var CHUDWARE_RECON_RANKER=1 to enable.  The ranker re-orders the
# `candidates` list only — it never generates new candidates.  Falls back to
# deterministic order whenever weights are missing or the import fails.
# ---------------------------------------------------------------------------

import os as _os

_RANKER_ENABLED: bool = _os.environ.get("CHUDWARE_RECON_RANKER", "0").strip() == "1"
_RANKER_WEIGHTS: dict = {}  # loaded lazily on first use


def _load_ranker_weights() -> dict:
    """Lazily load ranker weights from the canonical JSON path."""
    global _RANKER_WEIGHTS
    if _RANKER_WEIGHTS:
        return _RANKER_WEIGHTS
    import json as _json
    from pathlib import Path as _Path
    candidates = [
        _Path(__file__).resolve().parent.parent.parent
        / "tools" / "gsl_gnn" / "ranker_weights.json",
    ]
    for p in candidates:
        if p.exists():
            try:
                _RANKER_WEIGHTS = _json.loads(p.read_text(encoding="utf-8"))
                return _RANKER_WEIGHTS
            except Exception:  # noqa: BLE001
                pass
    return {}


def _reorder_candidates(candidates: list, ref_faces: list, diag: float) -> list:
    """Re-order `candidates` by ranker score (desc).  Deterministic fallback on
    any failure or when flag is off."""
    if not _RANKER_ENABLED or not candidates:
        return candidates
    try:
        weights = _load_ranker_weights()
        if not weights:
            return candidates
        from tools.gsl_gnn.ranker import rank_candidates as _rank  # noqa: PLC0415
        faces_by_sid = {f.get("sid"): f for f in ref_faces if f.get("sid")}
        return _rank(candidates, faces_by_sid, diag, weights)
    except Exception:  # noqa: BLE001
        return candidates  # silent fallback — deterministic order preserved


# cad_guide("reverse") lazy-imports this name; the guide text ships as a normal cheatsheet so
# cad_guide("reverse_engineer") auto-discovers it too. Fallback keeps the import safe when the
# prompts dir is missing (e.g. a bare checkout without staged prompts).
_RE_GUIDE = _read_prompt("shared/cheatsheets/reverse_engineer.md") or (
    "REVERSE-ENGINEERING: reverse_engineer(source) imports a STEP/mesh (or takes an open "
    "doc_id), recognizes prismatic/turned bases, holes, patterns and fillet/chamfer candidates "
    "deterministically, rebuilds them as an editable feature tree in a new part, and verifies "
    "each batch with a boolean compare against the source. Read `match_pct`, `candidates`, "
    "`unexplained` and `next_steps` in the result; compare_parts / convert_face_to_sketch "
    "cover manual workflows.")


# ---------------------------------------------------------------- small vector helpers
_AXES = {"x": (1.0, 0.0, 0.0), "y": (0.0, 1.0, 0.0), "z": (0.0, 0.0, 1.0)}


def _dot(a, b) -> float:
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _add(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def _scale(a, s: float):
    return (a[0] * s, a[1] * s, a[2] * s)


def _norm(a) -> float:
    return math.sqrt(_dot(a, a))


def _unit(a):
    n = _norm(a)
    return _scale(a, 1.0 / n) if n > 1e-12 else (0.0, 0.0, 0.0)


def _principal_axis(v, tol: float = 1e-3) -> Optional[str]:
    """The principal axis letter v is (anti)parallel to, or None."""
    u = _unit(v)
    for letter, w in _AXES.items():
        if abs(abs(_dot(u, w)) - 1.0) < tol:
            return letter
    return None


def _perp(a, w):
    """Component of `a` perpendicular to unit direction `w`."""
    return _sub(a, _scale(w, _dot(a, w)))


def _f3(rec: dict, key: str):
    v = rec.get(key)
    return tuple(float(x) for x in v) if isinstance(v, list) and len(v) == 3 else None


# ---------------------------------------------------------------- reserved-plane frames
# Verified against the engine (see geom/plane.h + an empirical probe): a sketch with params
# `offset` sits at (normal * offset) and a blind extrude runs along +normal.
#   plane.top   u=+X v=+Y n=+Z      plane.front u=+X v=+Z n=-Y      plane.right u=+Y v=+Z n=+X
_RESERVED = {
    "z": {"plane": "plane.top", "u": (1.0, 0.0, 0.0), "v": (0.0, 1.0, 0.0),
          "n": (0.0, 0.0, 1.0)},
    "y": {"plane": "plane.front", "u": (1.0, 0.0, 0.0), "v": (0.0, 0.0, 1.0),
          "n": (0.0, -1.0, 0.0)},
    "x": {"plane": "plane.right", "u": (0.0, 1.0, 0.0), "v": (0.0, 0.0, 1.0),
          "n": (1.0, 0.0, 0.0)},
}


def _frame_of(plane_frame: list) -> Optional[dict]:
    """Decode doc_face_wires' 16-float row-major plane_frame into {origin, u, v, n}."""
    if not isinstance(plane_frame, list) or len(plane_frame) < 16:
        return None
    m = plane_frame
    return {
        "u": (m[0], m[4], m[8]), "v": (m[1], m[5], m[9]),
        "n": (m[2], m[6], m[10]), "origin": (m[3], m[7], m[11]),
    }


def _entities_to_reserved(entities: list, face_frame: dict, res: dict) -> Optional[list]:
    """Re-express face_wires 2D entities (authored in the face's own plane frame) in a RESERVED
    plane's frame, so they can be re-authored as a sketch on plane.top/front/right + offset.

    Both frames are orthonormal and share the same plane (face normal is +/- the reserved
    normal), so the map is a rigid/reflective 2D transform p -> M p + t with det(M) = +/-1;
    a negative determinant flips arc sweep direction (ccw). Returns None on an entity type the
    transform can't carry exactly (ellipse_arc) so the caller can fall back to unclaimed."""
    fu, fv, fo = face_frame["u"], face_frame["v"], face_frame["origin"]
    ru, rv = res["u"], res["v"]
    m00, m01 = _dot(ru, fu), _dot(ru, fv)
    m10, m11 = _dot(rv, fu), _dot(rv, fv)
    tx, ty = _dot(ru, fo), _dot(rv, fo)
    det = m00 * m11 - m01 * m10

    def pt(p):
        return [m00 * p[0] + m01 * p[1] + tx, m10 * p[0] + m11 * p[1] + ty]

    def ang(a_deg: float, center) -> float:
        d = (math.cos(math.radians(a_deg)), math.sin(math.radians(a_deg)))
        w = (m00 * d[0] + m01 * d[1], m10 * d[0] + m11 * d[1])
        return math.degrees(math.atan2(w[1], w[0])) % 360.0

    out = []
    for e in entities:
        t = e.get("type")
        ne = {"id": e["id"], "type": t, "construction": bool(e.get("construction"))}
        if t == "line":
            ne["p1"], ne["p2"] = pt(e["p1"]), pt(e["p2"])
        elif t == "circle":
            ne["center"], ne["radius"] = pt(e["center"]), e["radius"]
        elif t == "arc":
            ne["center"], ne["radius"] = pt(e["center"]), e["radius"]
            ne["start"], ne["end"] = ang(e["start"], e["center"]), ang(e["end"], e["center"])
            ne["ccw"] = bool(e.get("ccw", True)) ^ (det < 0)
        elif t == "ellipse":
            ne["center"], ne["rx"], ne["ry"] = pt(e["center"]), e["rx"], e["ry"]
            ne["rot"] = ang(e.get("rot", 0.0), e["center"])
        else:  # ellipse_arc (or anything new): trim parameters don't survive a reflection
            return None
        out.append(ne)
    return out


def _defillet_wire(entity_ids: list, ents_by_id: dict, radii: list, tol: float = 1e-2) -> list:
    """Un-round a wire: replace each line-ARC-line corner whose arc radius matches a detected
    vertical fillet candidate with the sharp line intersection, so the fillet is NOT baked into
    the base profile (it stays recoverable as a separate, editable fillet feature).

    Works on the wire's cyclic entity order (face_wires emits entities in traversal order).
    Arcs that don't match a candidate radius, or whose neighbours are parallel/not lines, are
    kept as-is. Returns the surviving entity list (mutated copies)."""
    ents = [dict(ents_by_id[eid]) for eid in entity_ids]
    n = len(ents)
    if n < 3 or not radii:
        return ents
    drop = set()
    for i, e in enumerate(ents):
        if e.get("type") != "arc":
            continue
        r = float(e.get("radius") or 0.0)
        if not any(abs(r - rr) <= max(tol, 0.01 * rr) for rr in radii):
            continue
        a, b = ents[(i - 1) % n], ents[(i + 1) % n]
        if a.get("type") != "line" or b.get("type") != "line" or (i - 1) % n in drop:
            continue
        p1, p2, q1, q2 = a["p1"], a["p2"], b["p1"], b["p2"]
        da = (p2[0] - p1[0], p2[1] - p1[1])
        db = (q2[0] - q1[0], q2[1] - q1[1])
        den = da[0] * db[1] - da[1] * db[0]
        if abs(den) < 1e-9 * (math.hypot(*da) * math.hypot(*db) + 1e-12):
            continue  # near-parallel lines (e.g. a slot end cap) — keep the arc
        s = ((q1[0] - p1[0]) * db[1] - (q1[1] - p1[1]) * db[0]) / den
        x = [p1[0] + s * da[0], p1[1] + s * da[1]]
        a["p2"] = list(x)
        b["p1"] = list(x)
        drop.add(i)
    return [e for i, e in enumerate(ents) if i not in drop]


def _reid(entities: list) -> list:
    for i, e in enumerate(entities):
        e["id"] = f"e{i + 1}"
    return entities


def _dim(v: float) -> dict:
    return {"value": round(float(v), 6), "expr": None}


# ---------------------------------------------------------------- split-cylinder merging
# A Parasolid/SolidWorks B-rep (and many STEP writers) splits every full cylinder at its seam
# into two half-cylinder faces. Each half's centroid then sits OFF the axis by 2r/pi and
# carries half the area, which defeats every pass that reads a cylinder card as "the bore"
# (hole centre = centroid, depth = area/(2 pi r)). The angular sweep of a rectangular
# cylinder patch is recoverable exactly from its card: centroid offset d = r sin(s/2)/(s/2)
# for sweep s, so faces that share an axis line, radius, concavity and axial span merge
# back into one logical cylinder whose sweeps add up.
_FULL_SWEEP_TOL = math.radians(1.0)


def _sweep_from_offset(d: float, r: float) -> float:
    """Invert d/r = sin(s/2)/(s/2) for the sweep s in [0, 2 pi] (monotone; bisection)."""
    q = max(0.0, min(1.0, d / r)) if r > 0 else 0.0
    lo, hi = 0.0, 2.0 * math.pi
    for _ in range(60):
        mid = 0.5 * (lo + hi)
        if (math.sin(mid / 2.0) / (mid / 2.0) if mid > 1e-12 else 1.0) > q:
            lo = mid
        else:
            hi = mid
    return 0.5 * (lo + hi)


def _cyl_patch(f: dict) -> Optional[dict]:
    """Axis line, sweep and axial span of one cylinder face card, or None."""
    if f.get("surf") != "cylinder":
        return None
    r = float(f.get("radius") or 0.0)
    area = float(f.get("area_or_len") or 0.0)
    c, ax, ap = _f3(f, "centroid"), _f3(f, "axis"), _f3(f, "axis_point")
    if r <= 0 or area <= 0 or c is None or ax is None or ap is None:
        return None
    a = _unit(ax)
    if max(a, key=abs) < 0:
        a = _scale(a, -1.0)  # canonical direction so antiparallel cards group together
    off = _perp(_sub(c, ap), a)
    sweep = _sweep_from_offset(_norm(off), r)
    h = area / (r * sweep) if sweep > 1e-9 else 0.0
    t = _dot(c, a)
    return {"a": a, "ap": ap, "r": r, "sweep": sweep, "h": h, "t0": t - h / 2.0,
            "t1": t + h / 2.0, "off": off}


def _merge_split_cylinders(faces: list) -> list:
    """Collapse seam-split cylinder halves into one logical card per cylinder.

    A merged card keeps the first member's sid, lists every source sid under `member_sids`,
    sums `area_or_len`, records `sweep_deg`, and (when the sweeps close the circle) moves its
    centroid onto the axis — the card a single unsplit cylinder face would have had. Faces
    that are not cylinders, or whose patch can't be derived, pass through untouched."""
    out: list = []
    groups: list = []  # [(patch, [face, ...])]
    for f in faces:
        p = _cyl_patch(f)
        if p is None:
            out.append(f)
            continue
        tol = max(1e-3, 1e-5 * p["r"])
        for gp, members in groups:
            if (abs(gp["r"] - p["r"]) <= tol and abs(_dot(gp["a"], p["a"]) - 1.0) < 1e-6 and
                    f.get("concavity") == members[0].get("concavity") and
                    _norm(_perp(_sub(p["ap"], gp["ap"]), gp["a"])) <= tol and
                    abs(gp["t0"] - p["t0"]) <= 1e-2 and abs(gp["t1"] - p["t1"]) <= 1e-2):
                members.append(f)
                gp["sweep"] += p["sweep"]
                break
        else:
            groups.append((dict(p), [f]))
            out.append(None)  # placeholder keeps the first member's position
    it = iter(groups)
    merged_out = []
    for f in out:
        if f is not None:
            merged_out.append(f)
            continue
        gp, members = next(it)
        card = dict(members[0])
        card["sweep_deg"] = round(math.degrees(min(gp["sweep"], 2.0 * math.pi)), 4)
        if len(members) > 1:
            card["member_sids"] = [m.get("sid") for m in members]
            card["area_or_len"] = sum(float(m.get("area_or_len") or 0.0) for m in members)
        if abs(gp["sweep"] - 2.0 * math.pi) <= _FULL_SWEEP_TOL * len(members):
            tm = 0.5 * (gp["t0"] + gp["t1"])
            ap = gp["ap"]
            card["centroid"] = list(_add(_perp(ap, gp["a"]), _scale(gp["a"], tm)))
        elif len(members) > 1:
            wsum = sum(float(m.get("area_or_len") or 0.0) for m in members)
            card["centroid"] = [sum(_f3(m, "centroid")[k] * float(m.get("area_or_len") or 0.0)
                                    for m in members) / wsum for k in range(3)]
        merged_out.append(card)
    return merged_out


def _is_full_cylinder(f: dict) -> bool:
    """True unless the card's sweep is known and falls short of a full revolution."""
    s = f.get("sweep_deg")
    return s is None or s >= 359.0


def _blend_edge_point(f: dict) -> Optional[tuple]:
    """The SHARP edge a fillet cylinder replaced, at the fillet's axial midpoint: on the
    sweep bisector at r / cos(sweep/2) from the fillet axis (r*sqrt(2) for a 90 deg blend)."""
    p = _cyl_patch(f)
    if p is None or _norm(p["off"]) < 1e-9 or p["sweep"] >= math.pi - 1e-6:
        return None
    bis = _unit(p["off"])
    tm = 0.5 * (p["t0"] + p["t1"])
    base = _add(_perp(p["ap"], p["a"]), _scale(p["a"], tm))
    return _add(base, _scale(bis, p["r"] / math.cos(p["sweep"] / 2.0)))


def _unset_cap_profile(prof: list, laterals2d: list, setbacks: list,
                       tol: float = 1e-3) -> list:
    """Push cap-profile LINES that a dress-up set back from the cap's sharp outline back onto
    their lateral wall plane, then re-intersect the corners.

    When an edge between the cap and a lateral wall is filleted/chamfered, the cap face's
    outline sits `setback` inside the wall (a box with every edge rounded r3 shows a cap
    6 mm smaller). Each line is moved outward only onto a parallel lateral plane at exactly
    a detected dress-up setback, so the base stays the SHARP prism and the blend stays a
    separate feature. `laterals2d` = [(n2 (unit, outward), d)] with the wall at n2 . p = d.
    Arcs between two moved lines (a corner blend seen edge-on) are dropped."""
    if not setbacks or not laterals2d:
        return prof
    ents = [dict(e) for e in prof]
    moved = [False] * len(ents)
    for i, e in enumerate(ents):
        if e.get("type") != "line":
            continue
        p1, p2 = e["p1"], e["p2"]
        dv = (p2[0] - p1[0], p2[1] - p1[1])
        ln = math.hypot(*dv)
        if ln < 1e-9:
            continue
        best = None
        for n2, d in laterals2d:
            if abs(n2[0] * dv[0] + n2[1] * dv[1]) > 1e-3 * ln:
                continue
            s = d - (n2[0] * p1[0] + n2[1] * p1[1])
            if abs(s) <= tol:
                best = None  # the line already lies on a wall: it is sharp, keep it
                break
            if s > tol and any(abs(s - sb) <= max(tol, 1e-3 * sb) for sb in setbacks):
                if best is None or s < best[0]:
                    best = (s, n2)
        if best is not None:
            s, n2 = best
            e["p1"] = [p1[0] + n2[0] * s, p1[1] + n2[1] * s]
            e["p2"] = [p2[0] + n2[0] * s, p2[1] + n2[1] * s]
            moved[i] = True
    if not any(moved):
        return prof
    n = len(ents)
    keep = [True] * n
    for i in range(n):
        if ents[i].get("type") == "arc" and moved[(i - 1) % n] and moved[(i + 1) % n]:
            keep[i] = False
    idx = [i for i in range(n) if keep[i]]
    for k, i in enumerate(idx):
        j = idx[(k + 1) % len(idx)]
        a, b = ents[i], ents[j]
        if a.get("type") != "line" or b.get("type") != "line" or not (moved[i] or moved[j]):
            continue
        p1, p2, q1, q2 = a["p1"], a["p2"], b["p1"], b["p2"]
        da = (p2[0] - p1[0], p2[1] - p1[1])
        db = (q2[0] - q1[0], q2[1] - q1[1])
        den = da[0] * db[1] - da[1] * db[0]
        if abs(den) < 1e-9 * (math.hypot(*da) * math.hypot(*db) + 1e-12):
            continue
        s = ((q1[0] - p1[0]) * db[1] - (q1[1] - p1[1]) * db[0]) / den
        x = [p1[0] + s * da[0], p1[1] + s * da[1]]
        a["p2"], b["p1"] = list(x), list(x)
    return [ents[i] for i in idx]


def _detect_shell(planar: list, bbox: dict) -> Optional[dict]:
    """A constant-wall hollow of an axis-aligned box: every planar face is axis-aligned; the
    OUTER faces lie on the bounding box; every INNER face is an antiparallel copy of one outer
    face at the same wall thickness t; the outer faces with no inner partner are the OPEN
    faces, and no open face is opposite another (two opposed openings are a tube/L-profile,
    which a plain extrude explains). Returns {thickness, inner_sids, open} or None."""
    lo, hi = bbox.get("min"), bbox.get("max")
    if not lo or not hi or len(planar) < 7:
        return None
    outer, inner = [], []
    for f in planar:
        n, c = _f3(f, "normal"), _f3(f, "centroid")
        letter = _principal_axis(n) if n else None
        if letter is None or c is None:
            return None
        k = "xyz".index(letter)
        sgn = 1 if n[k] > 0 else -1
        ext = hi[k] if sgn > 0 else lo[k]
        (outer if abs(c[k] - ext) < 1e-4 else inner).append((f, k, sgn, c[k]))
    if len(inner) < 3:
        return None
    t = None
    partnered = set()
    for f, k, sgn, pos in inner:
        part = [o for o in outer if o[1] == k and o[2] == -sgn]
        if len(part) != 1:
            return None
        o = part[0]
        tt = abs(pos - o[3])
        if t is None:
            t = tt
        elif abs(tt - t) > 1e-4:
            return None
        if o[0].get("sid") in partnered:
            return None
        partnered.add(o[0].get("sid"))
    open_ = [o for o in outer if o[0].get("sid") not in partnered]
    if not open_ or not t or t <= 0:
        return None
    for o in open_:
        if any(p[1] == o[1] and p[2] == -o[2] for p in open_):
            return None
    dims = [hi[i] - lo[i] for i in range(3)]
    if t >= 0.5 * min(dims):
        return None
    mid = [0.5 * (lo[i] + hi[i]) for i in range(3)]
    opens = []
    for f, k, sgn, pos in open_:
        near = list(mid)
        near[k] = pos  # the open face's plane, centred on the box: inside its full outline
        opens.append({"sid": f.get("sid"), "near": [round(x, 4) for x in near],
                      "normal": list(_f3(f, "normal"))})
    return {"thickness": round(t, 6), "inner_sids": [f.get("sid") for f, *_ in inner],
            "open": opens}


def _ring_fit(centers: list, axis) -> Optional[dict]:
    """Exact circular-pattern fit: hole centres on ONE circle in the plane normal to their
    common axis, at uniform 360/n spacing. The pattern axis need not be a principal datum or
    pass through the origin (a SolidWorks pattern about a face/edge rarely does). Returns
    {point, axis, radius} with the axis line through the circle centre, or None."""
    n = len(centers)
    if n < 3:
        return None
    a = _unit(axis)
    ref = (1.0, 0.0, 0.0) if abs(a[0]) < 0.9 else (0.0, 1.0, 0.0)
    e1 = _unit(_perp(ref, a))
    e2 = (a[1] * e1[2] - a[2] * e1[1], a[2] * e1[0] - a[0] * e1[2],
          a[0] * e1[1] - a[1] * e1[0])
    pts = [(_dot(c, e1), _dot(c, e2)) for c in centers]
    t_ax = [_dot(c, a) for c in centers]
    if max(t_ax) - min(t_ax) > 1e-3:
        return None  # not coplanar across the axis
    # circumcentre of three well-spread members
    (x1, y1), (x2, y2), (x3, y3) = pts[0], pts[n // 3], pts[(2 * n) // 3]
    den = 2.0 * (x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2))
    if abs(den) < 1e-9:
        return None
    s1, s2, s3 = x1 * x1 + y1 * y1, x2 * x2 + y2 * y2, x3 * x3 + y3 * y3
    ux = (s1 * (y2 - y3) + s2 * (y3 - y1) + s3 * (y1 - y2)) / den
    uy = (s1 * (x3 - x2) + s2 * (x1 - x3) + s3 * (x2 - x1)) / den
    radii = [math.hypot(x - ux, y - uy) for x, y in pts]
    r = sum(radii) / n
    if r < 1e-6 or max(abs(q - r) for q in radii) > max(1e-4, 1e-5 * r):
        return None
    angs = sorted(math.degrees(math.atan2(y - uy, x - ux)) % 360.0 for x, y in pts)
    step = 360.0 / n
    if any(abs(((angs[(i + 1) % n] - angs[i]) % 360.0) - step) > 0.05 for i in range(n)):
        return None
    point = _add(_add(_scale(e1, ux), _scale(e2, uy)), _scale(a, t_ax[0]))
    return {"point": [round(x, 6) for x in point], "axis": [round(x, 9) for x in a],
            "radius": round(r, 6)}


# ---------------------------------------------------------------- the 5-pass recognizer

def _cone_groups(curved: list) -> list:
    """Cone face cards (split halves merged): axis line, axial centroid, total area, sids."""
    out: list = []
    for f in curved:
        if f.get("surf") != "cone":
            continue
        ax, ap, c = _f3(f, "axis"), _f3(f, "axis_point"), _f3(f, "centroid")
        area = float(f.get("area_or_len") or 0.0)
        if ax is None or ap is None or c is None or area <= 0:
            continue
        a = _unit(ax)
        if max(a, key=abs) < 0:
            a = _scale(a, -1.0)
        t = _dot(c, a)
        for g in out:
            if (abs(_dot(g["a"], a) - 1.0) < 1e-6 and abs(g["t"] - t) < 1e-3 and
                    _norm(_perp(_sub(ap, g["ap"]), a)) < 1e-3):
                g["area"] += area
                g["sids"].append(f.get("sid"))
                break
        else:
            out.append({"a": a, "ap": ap, "t": t, "area": area, "sids": [f.get("sid")]})
    return out


def _cone_beyond(cones: list, e, out, r: float, claimed: dict) -> Optional[dict]:
    """The coaxial cone continuing a bore of radius r past its end `e` (direction `out`): an
    edge chamfer widening to a cap ({kind: "chamfer", depth = axial = radial setback}) or a
    drill point closing on the axis ({kind: "tip", angle_deg}). None when there is none, or
    when the cone is neither (an unequal-setback chamfer stays unclaimed)."""
    te = _dot(e, out)
    for g in cones:
        if any(s in claimed for s in g["sids"]):
            continue
        if abs(abs(_dot(g["a"], out)) - 1.0) > 1e-6:
            continue
        if _norm(_perp(_sub(g["ap"], e), g["a"])) > 1e-3:
            continue
        delta = _dot(g["a"], out) * g["t"] - te  # axial centroid past the bore end
        if delta <= 1e-6 or delta > 2.0 * r + 1.0:
            continue
        A = g["area"]
        # drill point: lateral area pi r s, centroid L/3 from the base
        s_tip = A / (math.pi * r)
        if s_tip > r:
            L = math.sqrt(s_tip * s_tip - r * r)
            if abs(L / 3.0 - delta) <= max(1e-3, 0.02 * L):
                return {"kind": "tip", "angle_deg": math.degrees(2.0 * math.atan2(r, L)),
                        "sids": g["sids"]}
        # 45 degree edge chamfer of setback d: frustum r -> r + d over axial d, area
        # pi (2r + d) d sqrt 2, centroid (3r + 2d) d / (3 (2r + d)) past the end
        d = (-2.0 * r + math.sqrt(4.0 * r * r + 4.0 * A / (math.pi * math.sqrt(2.0)))) / 2.0
        if d > 0:
            cen = (3.0 * r + 2.0 * d) * d / (3.0 * (2.0 * r + d))
            if abs(cen - delta) <= max(1e-3, 0.02 * d):
                return {"kind": "chamfer", "depth": d, "sids": g["sids"]}
    return None


def _face_loops(ref_doc_id: str, f: dict, res: dict) -> Optional[list]:
    """A planar face's wires as [(outer, entities in the reserved frame `res`)], or None when
    the wires cannot be read exactly: an edge the reserved frame cannot hold, or a spline edge
    face_wires can only sample into a polyline (`approx`), whose walls would come out as
    facets."""
    try:
        fw = cb.call("doc_face_wires", {"doc_id": ref_doc_id, "face": {"sid": f.get("sid")}})
    except Exception:  # noqa: BLE001
        return None
    if fw.get("approx"):
        return None
    frame = _frame_of(fw.get("plane_frame"))
    if not frame:
        return None
    ents_by_id = {e["id"]: e for e in fw.get("entities", [])}
    loops = []
    for wr in fw.get("wires", []):
        ents = [ents_by_id[i] for i in wr.get("entity_ids") or [] if i in ents_by_id]
        e2 = _entities_to_reserved(ents, frame, res)
        if not e2:
            return None
        loops.append((bool(wr.get("outer")), e2))
    return loops


def _loop_bbox(ents: list) -> tuple:
    """(umin, vmin, umax, vmax) of a loop; arcs count their whole circle (conservative)."""
    us, vs = [], []
    for e in ents:
        if e["type"] == "line":
            for p in (e["p1"], e["p2"]):
                us.append(p[0])
                vs.append(p[1])
        else:
            c, r = e["center"], float(e.get("radius") or max(e.get("rx", 0), e.get("ry", 0)))
            us += [c[0] - r, c[0] + r]
            vs += [c[1] - r, c[1] + r]
    return min(us), min(vs), max(us), max(vs)


def _loop_circle(ents: list) -> Optional[tuple]:
    """(centre (u, v), radius) when the loop is one full circle, possibly split into arcs."""
    if not ents or any(e["type"] not in ("circle", "arc") for e in ents):
        return None
    c, r = ents[0]["center"], float(ents[0]["radius"])
    for e in ents[1:]:
        if abs(float(e["radius"]) - r) > 1e-6 or \
                math.hypot(e["center"][0] - c[0], e["center"][1] - c[1]) > 1e-6:
            return None
    return (c[0], c[1]), r


def _is_drilled(circle: tuple, t: float, res: dict, w, curved: list) -> bool:
    """True when this circle is a hole's: coaxial with a full bore cylinder along w and no
    smaller than it (the bore itself, or its chamfered, countersunk or counterbored mouth).
    It is the hole pass's material, so pocket and through-opening profiles leave it out."""
    (cu, cv), r = circle
    p = _add(_add(_scale(res["u"], cu), _scale(res["v"], cv)), _scale(w, t))
    for f in curved:
        if f.get("surf") != "cylinder" or f.get("concavity") != "bore":
            continue
        ax, ap = _f3(f, "axis"), _f3(f, "axis_point") or _f3(f, "centroid")
        if ax is None or ap is None or abs(abs(_dot(_unit(ax), w)) - 1.0) > 1e-6:
            continue
        if r < float(f.get("radius") or 0.0) - 1e-3:
            continue
        if _norm(_perp(_sub(p, ap), w)) < 1e-3 and _is_full_cylinder(f):
            return True
    return False


def _stock_base(plan: dict, planar: list, bbox: dict, ref_doc_id: str) -> None:
    """Base extrude from the stock: the outer wire of the cap with the largest outline,
    extruded over the body's whole extent along that cap's normal. Pockets, steps and through
    openings are then `_level_cuts` of it, so their walls need no lateral gate."""
    f_big = max(planar, key=lambda f: float(f.get("area_or_len") or 0.0))
    n_big = _f3(f_big, "normal")
    letter = _principal_axis(n_big) if n_big else None
    if letter is None:
        return
    w, res = _AXES[letter], _RESERVED[letter]
    size, center = bbox.get("size") or [0.0] * 3, bbox.get("center") or [0.0] * 3
    t0 = _dot(center, w) - 0.5 * _dot(size, w)
    t1 = _dot(center, w) + 0.5 * _dot(size, w)
    if t1 - t0 < 1e-6:
        return
    best = None
    for f in planar:
        n, c = _f3(f, "normal"), _f3(f, "centroid")
        if n is None or c is None or abs(abs(_dot(_unit(n), w)) - 1.0) > 1e-6:
            continue
        t = _dot(c, w)
        if min(abs(t - t0), abs(t - t1)) > 1e-3:
            continue
        loops = _face_loops(ref_doc_id, f, res)
        outer = next((le for o, le in loops or [] if o), None)
        if outer is None:
            continue
        u0, v0, u1, v1 = _loop_bbox(outer)
        key = ((u1 - u0) * (v1 - v0), float(f.get("area_or_len") or 0.0))
        if best is None or key > best[0]:
            best = (key, f, outer, (u0, v0, u1, v1))
    if best is None:
        return
    _key, f, outer, (u0, v0, u1, v1) = best
    s = _dot(res["n"], w)
    plan["kind"] = "prismatic"
    plan["base"] = {
        "type": "extrude", "axis": letter, "plane": res["plane"],
        "offset": round(t0 if s > 0 else -t1, 6), "depth": round(t1 - t0, 6),
        "t0": t0, "t1": t1, "entities": _reid(outer), "stock": True,
        "region_centroid": [round(0.5 * (u0 + u1), 4), round(0.5 * (v0 + v1), 4)],
    }
    plan["claimed"].setdefault(f.get("sid"), "base")
    plan["notes"].append(f"stock base: the outline of cap {f.get('sid')} over the full "
                         f"{t1 - t0:g} mm along {letter}; pockets and steps are cut from it")


# A part with more cut levels than this is modelled by features no level cut explains (ribs,
# lettering, knurls): its stock-and-cuts tree is not tried, the exact import stands.
_MAX_CUT_LEVELS = 12


def _level_cuts(plan: dict, planar: list, curved: list, ref_doc_id: str) -> None:
    """Cut-extrudes that carve a prismatic base down to its pockets, steps and openings.

    The planar floors perpendicular to the base axis, strictly between the base's caps, are
    grouped by level and side: each group is ONE cut whose sketch holds every floor's outline
    at that level (islands kept, drilled circles left to the hole pass), cut through
    everything on its open side. Inner loops of the caps that no floor closes are through
    openings, one cut per cap. Each cut is its own verified batch."""
    base = plan["base"]
    letter, t0, t1 = base["axis"], base["t0"], base["t1"]
    w, res = _AXES[letter], _RESERVED[letter]
    claimed = plan["claimed"]
    s_w = _dot(w, res["n"])
    levels = []
    for f in planar:
        n, c = _f3(f, "normal"), _f3(f, "centroid")
        if n is None or c is None or abs(abs(_dot(_unit(n), w)) - 1.0) > 1e-6:
            continue
        levels.append((f, _unit(n), c, _dot(c, w)))
    groups: dict = {}
    for f, n, c, t in levels:
        if not (t0 + 1e-3 < t < t1 - 1e-3) or claimed.get(f.get("sid")) not in (None, "base"):
            continue
        groups.setdefault((round(t, 3), _dot(n, w) > 0), []).append((f, n, c, t))
    if len(groups) > _MAX_CUT_LEVELS:
        plan["notes"].append(f"{len(groups)} floor levels along {letter} (more than "
                             f"{_MAX_CUT_LEVELS}) — no pocket cuts tried")
        return
    cuts = []
    for (_tk, _up), members in groups.items():
        ents, regions, sids = [], [], []
        for f, n, c, t in members:
            loops = _face_loops(ref_doc_id, f, res)
            if not loops:
                plan["notes"].append(f"floor {f.get('sid')}: wires not re-authorable — "
                                     "left out of its pocket cut")
                continue
            outer = next((le for o, le in loops if o), None)
            circ = _loop_circle(outer) if outer else None
            if circ and _is_drilled(circ, t, res, w, curved):
                continue  # the flat bottom of a blind hole: the hole pass drills it
            for outer, le in loops:
                circ = None if outer else _loop_circle(le)
                if circ and _is_drilled(circ, t, res, w, curved):
                    continue
                ents += le
            regions.append([round(_dot(res["u"], c), 4), round(_dot(res["v"], c), 4)])
            sids.append(f.get("sid"))
        if not sids:
            continue
        f, n, c, t = members[0]
        cuts.append({"kind": "floor", "sids": sids, "t": round(t, 6),
                     "offset": round(t * s_w, 6), "flip": _dot(n, res["n"]) < 0,
                     "entities": _reid(ents), "regions": regions,
                     "area": sum(float(m[0].get("area_or_len") or 0.0) for m in members)})
        for sid in sids:
            claimed[sid] = "pocket"
    floors2d = [(n, (_dot(res["u"], c), _dot(res["v"], c))) for f, n, c, t in levels
                if t0 + 1e-3 < t < t1 - 1e-3]
    seen = []
    for f, n, c, t in levels:
        if min(abs(t - t0), abs(t - t1)) > 1e-3:
            continue
        ents, regions = [], []
        for outer, le in _face_loops(ref_doc_id, f, res) or []:
            if outer:
                continue
            circ = _loop_circle(le)
            if circ and _is_drilled(circ, t, res, w, curved):
                continue
            u0, v0, u1, v1 = _loop_bbox(le)
            # a floor facing the same way inside the opening closes it: a blind pocket, cut
            # by that floor's own batch, not a through opening
            if any(_dot(nf, n) > 0.999 and u0 < p[0] < u1 and v0 < p[1] < v1
                   for nf, p in floors2d):
                continue
            if any(max(abs(a - b) for a, b in zip(sb, (u0, v0, u1, v1))) < 1e-3
                   for sb in seen):
                continue  # the same opening seen from the other cap
            seen.append((u0, v0, u1, v1))
            ents += le
            regions.append([round(0.5 * (u0 + u1), 4), round(0.5 * (v0 + v1), 4)])
        if not ents:
            continue
        into = _scale(n, -1.0)
        cuts.append({"kind": "through", "sids": [f.get("sid")], "t": round(t, 6),
                     "offset": round(t * s_w, 6), "flip": _dot(into, res["n"]) < 0,
                     "entities": _reid(ents), "regions": regions,
                     "area": float(f.get("area_or_len") or 0.0)})
    if not cuts:
        return
    plan["level_cuts"] = sorted(cuts, key=lambda k: -k["area"])
    # partial bores along w are pocket corners and slot ends: the cuts' outlines carry them
    for f in curved:
        ax = _f3(f, "axis")
        if f.get("surf") == "cylinder" and f.get("concavity") == "bore" and ax is not None \
                and abs(abs(_dot(_unit(ax), w)) - 1.0) < 1e-6 and not _is_full_cylinder(f):
            claimed.setdefault(f.get("sid"), "pocket")


def _recognize(ref_doc_id: str) -> dict:
    """Run the 5 deterministic recognition passes over `ref_doc_id`'s active body.

    Returns a PLAN (no geometry is written): {kind, base, holes, patterns, fillet_candidates,
    chamfer_candidates, claimed, unclaimed, notes}. Heuristics never suppress data — every
    source face lands either in `claimed` (with the pass that owns it) or in `unclaimed`."""
    raw_faces = cb.call("doc_query", {"doc_id": ref_doc_id,
                                      "query": {"of": "face"}}).get("matches", [])
    if not raw_faces:
        raise ValueError(f"document {ref_doc_id!r} has no solid bodies to recognize")
    faces = _merge_split_cylinders(raw_faces)
    try:
        adj = cb.call("doc_adjacency", {"doc_id": ref_doc_id})
    except Exception:  # noqa: BLE001
        adj = {}
    bbox = cb.call("doc_bbox", {"doc_id": ref_doc_id})
    size = bbox.get("size") or [0.0, 0.0, 0.0]
    center = bbox.get("center") or [0.0, 0.0, 0.0]
    dims = sorted(float(s) for s in size)
    diag = _norm(size)

    plan: dict = {"kind": None, "base": None, "shell": None, "level_cuts": [], "holes": [],
                  "patterns": [],
                  "fillet_candidates": [], "chamfer_candidates": [],
                  "claimed": {}, "unclaimed": [], "notes": [],
                  "face_count": len(raw_faces), "bbox_mm": [round(s, 3) for s in size]}
    claimed = plan["claimed"]

    planar = [f for f in faces if f.get("surf") == "plane"]
    curved = [f for f in faces if f.get("surf") != "plane"]

    # ---- pass 5 (detection first — pass 1 needs the fillet radii to un-round the profile).
    # Dress-up size bound: the handoff spec says r <= 20% of the MIN bbox dim, but that
    # under-fires on thin plates (its own acceptance part is an 8 mm plate with an r3 fillet:
    # 3 > 0.2*8), so the bound uses the MEDIAN bbox dim — same intent (a fillet is small
    # relative to the part), calibrated so the spec's acceptance geometry is representable.
    r_max = 0.2 * dims[1] if dims[1] > 0 else 0.0
    for f in curved:
        surf, r = f.get("surf"), f.get("radius")
        if surf not in ("cylinder", "torus") or not r or r > r_max:
            continue
        if f.get("concavity") == "bore":
            continue  # concave/bore cylinders are the hole pass's material
        if surf == "cylinder" and f.get("sweep_deg") is not None and _is_full_cylinder(f):
            continue  # a full revolution is a boss/pin, never an edge blend
        c, ax = _f3(f, "centroid"), _f3(f, "axis")
        if c is None:
            continue
        near = list(c)
        edge_pt = _blend_edge_point(f) if surf == "cylinder" else None
        if edge_pt is not None:
            near = list(edge_pt)
        elif surf == "cylinder" and ax is not None:
            out = _unit(_perp(_sub(c, center), _unit(ax)))
            near = [c[i] + out[i] * 0.6 * float(r) for i in range(3)]
        plan["fillet_candidates"].append({
            "kind": "fillet", "surf": surf, "radius": float(r), "sids": [f.get("sid")],
            "axis": list(ax) if ax else None, "near": [round(x, 4) for x in near],
        })
        claimed[f.get("sid")] = "fillet_candidate"

    # chamfer candidates: a planar face whose normal sits 45 deg (+/-2) off two PERPENDICULAR
    # planar neighbours — the classic edge-break bridge.
    adj_faces = adj.get("faces") or []
    neighbors = {af.get("ord"): af.get("neighbors") or [] for af in adj_faces
                 if isinstance(af, dict)}
    for i, f in enumerate(raw_faces):
        if f.get("surf") != "plane":
            continue
        n_i = _f3(f, "normal")
        if n_i is None or _principal_axis(n_i, 5e-2) is not None:
            continue  # axis-aligned planes are base/lateral material, not chamfer bridges
        bridged = []
        for j in neighbors.get(i, []):
            if not (0 <= j < len(raw_faces)) or raw_faces[j].get("surf") != "plane":
                continue
            n_j = _f3(raw_faces[j], "normal")
            if n_j is None:
                continue
            angle = math.degrees(math.acos(max(-1.0, min(1.0, abs(_dot(_unit(n_i),
                                                                       _unit(n_j)))))))
            if abs(angle - 45.0) <= 2.0:
                bridged.append(j)
        if len(bridged) >= 2:
            na, nb = (_f3(raw_faces[bridged[0]], "normal"),
                      _f3(raw_faces[bridged[1]], "normal"))
            if na is None or nb is None or abs(_dot(_unit(na), _unit(nb))) > 5e-2:
                continue  # the two bridged planes must be perpendicular to each other
            width = None
            try:
                fw = cb.call("doc_face_wires", {"doc_id": ref_doc_id,
                                                "face": {"sid": f.get("sid")}})
                pts = [p for e in fw.get("entities", []) for p in (e.get("p1"), e.get("p2"))
                       if isinstance(p, list)]
                if pts:
                    w = min(max(p[0] for p in pts) - min(p[0] for p in pts),
                            max(p[1] for p in pts) - min(p[1] for p in pts))
                    width = w
            except Exception:  # noqa: BLE001
                width = None
            c = _f3(f, "centroid")
            length = width * math.cos(math.radians(45.0)) if width else None
            if c is not None and length:
                # the sharp edge the 45 deg bridge replaced sits length/sqrt(2) out along
                # the bridge's normal from its midline
                c = _add(c, _scale(_unit(n_i), length / math.sqrt(2.0)))
            plan["chamfer_candidates"].append({
                "kind": "chamfer", "sids": [f.get("sid")],
                "length": round(length, 4) if length else None,
                "near": [round(x, 4) for x in c] if c else None,
            })
            claimed[f.get("sid")] = "chamfer_candidate"

    # Corner blends: where three blended edges meet, the kernel closes the corner with a
    # sphere (fillets) or a small non-axis-aligned triangle (chamfers). They are produced by
    # the blend feature itself, so they belong to it — not to the base, not unexplained.
    fillet_rs = sorted({fc["radius"] for fc in plan["fillet_candidates"]})
    for f in faces:
        if f.get("surf") == "sphere" and f.get("sid") not in claimed and any(
                abs(float(f.get("radius") or 0.0) - rr) <= 1e-3 for rr in fillet_rs):
            claimed[f.get("sid")] = "fillet_corner"
    chamfer_sids = {cc["sids"][0] for cc in plan["chamfer_candidates"]}
    if chamfer_sids:
        for i, f in enumerate(raw_faces):
            if f.get("surf") != "plane" or f.get("sid") in claimed:
                continue
            n_i = _f3(f, "normal")
            nb_sids = {raw_faces[j].get("sid") for j in neighbors.get(i, [])
                       if 0 <= j < len(raw_faces)}
            if n_i is not None and _principal_axis(n_i, 5e-2) is None and                     len(nb_sids) >= 3 and nb_sids <= chamfer_sids:
                claimed[f.get("sid")] = "chamfer_corner"
    # Setback of each blend from the sharp edge it replaced (fillet r; symmetric chamfer
    # length): the distance the cap outline is pulled in from its lateral walls.
    blend_setbacks = fillet_rs + sorted({cc["length"] for cc in plan["chamfer_candidates"]
                                         if cc.get("length")})
    dressup_sids = {sid for sid, tag in claimed.items()
                    if tag in ("fillet_candidate", "chamfer_candidate", "fillet_corner",
                               "chamfer_corner")}

    fillet_radii_by_axis: dict = defaultdict(list)
    for fc in plan["fillet_candidates"]:
        if fc["surf"] == "cylinder" and fc.get("axis"):
            letter = _principal_axis(fc["axis"])
            if letter:
                fillet_radii_by_axis[letter].append(fc["radius"])

    # ---- pass 2: turned body — checked BEFORE prismatic (a shaft's end cap would otherwise
    # masquerade as a prismatic base). Signature: every curved face coaxial on one principal
    # axis THROUGH THE ORIGIN, every planar face perpendicular to it, and at least one convex
    # (outer) curved face.
    turned_axis = None
    if curved:
        for letter, w in _AXES.items():
            if not all((ax := _f3(f, "axis")) and abs(abs(_dot(_unit(ax), w)) - 1.0) < 1e-3
                       for f in curved):
                continue
            if not all((c := _f3(f, "centroid")) and
                       _norm(_perp(c, w)) < max(0.05, 1e-4 * diag) for f in curved):
                continue
            if not all((n := _f3(f, "normal")) and abs(abs(_dot(_unit(n), w)) - 1.0) < 1e-3
                       for f in planar):
                continue
            if not any(f.get("concavity") != "bore" for f in curved):
                continue
            turned_axis = letter
            break

    if turned_axis:
        w = _AXES[turned_axis]
        segs, bores = [], []
        for f in curved:
            if f.get("surf") != "cylinder" or not _is_full_cylinder(f):
                continue
            r = float(f.get("radius") or 0.0)
            area = float(f.get("area_or_len") or 0.0)
            c = _f3(f, "centroid")
            if r <= 0 or area <= 0 or c is None:
                continue
            h = area / (2.0 * math.pi * r)
            tc = _dot(c, w)
            (bores if f.get("concavity") == "bore" else segs).append(
                {"t0": tc - h / 2.0, "t1": tc + h / 2.0, "r": r, "sid": f.get("sid")})
        segs.sort(key=lambda s: s["t0"])
        bores.sort(key=lambda s: s["t0"])
        cap_ts = sorted({round(_dot(_f3(f, "centroid"), w), 3) for f in planar
                         if _f3(f, "centroid")})
        if segs and cap_ts:

            def snap(t: float) -> float:
                best = min(cap_ts, key=lambda ct: abs(ct - t))
                return best if abs(best - t) < 0.5 else t

            for s in segs:
                s["t0"], s["t1"] = snap(s["t0"]), snap(s["t1"])
            # merge same-radius contiguity, then close residual gaps at the midpoint (a small
            # shoulder fillet/chamfer eats into the neighbouring spans).
            merged = [segs[0]]
            for s in segs[1:]:
                p = merged[-1]
                if abs(s["r"] - p["r"]) < 1e-6 and s["t0"] <= p["t1"] + 0.5:
                    p["t1"] = max(p["t1"], s["t1"])
                    p["sid"] = p["sid"]
                else:
                    merged.append(s)
            for a, b in zip(merged, merged[1:]):
                if b["t0"] - a["t1"] > 1e-6:
                    mid = 0.5 * (a["t1"] + b["t0"])
                    a["t1"], b["t0"] = mid, mid
            merged[0]["t0"] = min(merged[0]["t0"], cap_ts[0])
            merged[-1]["t1"] = max(merged[-1]["t1"], cap_ts[-1])
            # Coaxial bores are the profile's INNER boundary (a tube is ONE revolve of an
            # annulus, not a solid plus a hole). Spans snap to the caps like the outer ones.
            for s in bores:
                s["t0"], s["t1"] = snap(s["t0"]), snap(s["t1"])
            plan["kind"] = "turned"
            plan["base"] = {"type": "revolve", "axis": turned_axis, "segments": [
                {"t0": round(s["t0"], 6), "t1": round(s["t1"], 6), "r": round(s["r"], 6)}
                for s in merged], "bore_segments": [
                {"t0": round(s["t0"], 6), "t1": round(s["t1"], 6), "r": round(s["r"], 6)}
                for s in bores]}
            for f in curved:
                if f.get("surf") == "cylinder" and _is_full_cylinder(f):
                    claimed[f.get("sid")] = "base"
            for f in planar:
                claimed.setdefault(f.get("sid"), "base")
            # On a turned body every coaxial non-bore CYLINDER is a profile segment, so it
            # must not double as a fillet candidate (turned fillets are the TORI); keep the
            # candidate list consistent with the claims just made.
            plan["fillet_candidates"] = [
                fc for fc in plan["fillet_candidates"]
                if not (fc["surf"] == "cylinder" and
                        claimed.get(fc["sids"][0]) == "base")]
        else:
            plan["notes"].append("turned signature detected but no cylinder/cap data to "
                                 "build a profile from")

    # ---- pass 1: prismatic base (when the turned pass didn't claim the body).
    # A constant-wall hollow (shell) hides the prism behind its inner walls: the largest
    # face's nearest antiparallel partner is the cavity floor, not the far cap. Recognize the
    # SHARP outer prism from the outer faces alone and carry the hollow as a shell feature.
    shell = _detect_shell(planar, bbox) if plan["kind"] is None and not curved else None
    inner_sids = set(shell["inner_sids"]) if shell else set()
    base_planar = [p for p in planar if p.get("sid") not in inner_sids]
    if plan["kind"] is None and base_planar:
        f_base = max(base_planar, key=lambda f: float(f.get("area_or_len") or 0.0))
        n_base = _f3(f_base, "normal")
        letter = _principal_axis(n_base) if n_base else None
        if letter is None:
            plan["notes"].append("largest planar face is not axis-aligned — no deterministic "
                                 "base recognized")
        else:
            nb = _unit(n_base)
            partners = []
            for p in base_planar:
                np_ = _f3(p, "normal")
                if np_ is None or _dot(_unit(np_), nb) > -0.999:
                    continue
                d = abs(_dot(_sub(_f3(p, "centroid"), _f3(f_base, "centroid")), nb))
                if d > 1e-3:
                    partners.append((p, d))
            if not partners:
                plan["notes"].append("no antiparallel partner face for the largest planar "
                                     "face — no deterministic base recognized")
            else:
                partners.sort(key=lambda pd: (-float(pd[0].get("area_or_len") or 0.0),
                                              -pd[1]))
                f_part, depth = partners[0]
                # blend faces (fillets/chamfers and their corners) and the shell's inner
                # walls are explained by their own features, not by the extrude's laterals
                rest = [f for f in faces if f.get("sid") not in
                        (f_base.get("sid"), f_part.get("sid")) and
                        f.get("sid") not in dressup_sids and f.get("sid") not in inner_sids]
                rest_area = sum(float(f.get("area_or_len") or 0.0) for f in rest)
                lateral = []
                for f in rest:
                    if f.get("surf") == "plane":
                        n = _f3(f, "normal")
                        if n is not None and abs(_dot(_unit(n), nb)) < 0.05:
                            lateral.append(f)
                    else:
                        ax = _f3(f, "axis")
                        if ax is not None and abs(abs(_dot(_unit(ax), nb)) - 1.0) < 1e-3:
                            lateral.append(f)
                lat_area = sum(float(f.get("area_or_len") or 0.0) for f in lateral)
                if rest_area > 1e-9 and lat_area < 0.8 * rest_area:
                    plan["notes"].append(
                        f"laterals explain only {100.0 * lat_area / rest_area:.0f}% of the "
                        "non-cap area (<80%) — no deterministic prismatic base")
                else:
                    try:
                        fw = cb.call("doc_face_wires", {"doc_id": ref_doc_id,
                                                        "face": {"sid": f_base.get("sid")}})
                    except Exception as e:  # noqa: BLE001
                        fw = None
                        plan["notes"].append(f"doc_face_wires failed on the base face: {e}")
                    if fw:
                        ents_by_id = {e["id"]: e for e in fw.get("entities", [])}
                        outer = next((wr for wr in fw.get("wires", []) if wr.get("outer")),
                                     None)
                        frame = _frame_of(fw.get("plane_frame"))
                        if outer and frame:
                            prof = _defillet_wire(outer.get("entity_ids") or [], ents_by_id,
                                                  fillet_radii_by_axis.get(letter, []))
                            res = _RESERVED[letter]
                            prof2 = _entities_to_reserved(prof, frame, res)
                            if prof2 is not None and blend_setbacks:
                                walls = []
                                for f in lateral:
                                    n, c = _f3(f, "normal"), _f3(f, "centroid")
                                    if f.get("surf") != "plane" or n is None or c is None:
                                        continue
                                    n = _unit(n)
                                    walls.append(((_dot(n, res["u"]), _dot(n, res["v"])),
                                                  _dot(n, c)))
                                prof2 = _unset_cap_profile(prof2, walls, blend_setbacks)
                            if prof2 is None:
                                plan["notes"].append("base profile contains trimmed-ellipse "
                                                     "edges — not re-authorable exactly; base "
                                                     "left unclaimed")
                            else:
                                w = _AXES[letter]
                                t_f = _dot(_f3(f_base, "centroid"), w)
                                t_p = _dot(_f3(f_part, "centroid"), w)
                                t0, t1 = min(t_f, t_p), max(t_f, t_p)
                                # sketch sits at (reserved_normal * offset); extrude runs
                                # along +reserved_normal (empirically verified).
                                s = _dot(res["n"], w)
                                offset = t0 if s > 0 else -t1
                                cen = _f3(f_base, "centroid")
                                plan["kind"] = "prismatic"
                                plan["base"] = {
                                    "type": "extrude", "axis": letter,
                                    "plane": res["plane"], "offset": round(offset, 6),
                                    "depth": round(t1 - t0, 6), "t0": t0, "t1": t1,
                                    "entities": _reid(prof2),
                                    "region_centroid": [round(_dot(res["u"], cen), 4),
                                                        round(_dot(res["v"], cen), 4)],
                                }
                                claimed.setdefault(f_base.get("sid"), "base")
                                claimed.setdefault(f_part.get("sid"), "base")
                                for f in lateral:
                                    # planar walls, and convex curved walls (a disc's rim):
                                    # the profile's outer wire sweeps both. Bores stay the
                                    # hole pass's material.
                                    if f.get("surf") == "plane" or                                             f.get("concavity") == "boss":
                                        claimed.setdefault(f.get("sid"), "base")
                                if shell:
                                    plan["shell"] = shell
                                    for sid in inner_sids:
                                        claimed[sid] = "shell"

    # ---- pass 2: pockets, steps and through openings of a prismatic part. When the lateral
    # gate refused the base (pocket walls are laterals of no single extrude), the base is the
    # STOCK instead: the outline of the biggest cap, over the part's whole extent along w.
    if plan["kind"] is None and base_planar and not shell:
        _stock_base(plan, base_planar, bbox, ref_doc_id)
    if plan["kind"] == "prismatic" and not shell:
        _level_cuts(plan, planar, curved, ref_doc_id)

    # ---- pass 3: holes — bore-concavity cylinders entered from a planar cap, directly or
    # through a coaxial edge chamfer (cone), with an optional drill-point cone at a blind end.
    caps = [(f, _unit(_f3(f, "normal"))) for f in planar if _f3(f, "normal")]
    cones = _cone_groups(curved)

    def cap_at(pt, a, outward) -> Optional[tuple]:
        for q, nq in caps:
            if abs(abs(_dot(nq, a)) - 1.0) > 1e-3:
                continue
            if abs(_dot(_sub(_f3(q, "centroid"), pt), nq)) > 0.2:
                continue
            if _dot(nq, outward) <= 0:
                continue  # cap's outward normal must point away from the bore interior
            return q, nq
        return None

    for f in curved:
        if f.get("surf") != "cylinder" or f.get("concavity") != "bore":
            continue
        if f.get("sid") in claimed:
            continue  # a coaxial bore the turned profile already carries
        if not _is_full_cylinder(f):
            plan["notes"].append(f"bore {f.get('sid')} sweeps only {f.get('sweep_deg'):g} deg "
                                 "— not a drilled hole; left unclaimed")
            continue
        r = float(f.get("radius") or 0.0)
        area = float(f.get("area_or_len") or 0.0)
        c, ax = _f3(f, "centroid"), _f3(f, "axis")
        if r <= 0 or area <= 0 or c is None or ax is None:
            continue
        a = _unit(ax)
        h = area / (2.0 * math.pi * r)
        ends = [_add(c, _scale(a, h / 2.0)), _sub(c, _scale(a, h / 2.0))]
        openings, edge_chamfers, tip = [], [], None
        for e in ends:
            out = _unit(_sub(e, c))
            hit = cap_at(e, a, out)
            if hit:
                openings.append((e, hit[0], hit[1]))
                continue
            cone = _cone_beyond(cones, e, out, r, claimed)
            if cone is None:
                continue
            if cone["kind"] == "tip":
                tip = cone
                continue
            e_cap = _add(e, _scale(out, cone["depth"]))
            hit = cap_at(e_cap, a, out)
            if not hit:
                continue
            openings.append((e_cap, hit[0], hit[1]))
            edge_chamfers.append((e_cap, cone))
        if not openings:
            plan["notes"].append(f"bore {f.get('sid')} (r{r:.3g}) has no planar opening face "
                                 "— left unclaimed")
            continue
        e_entry, q_entry, n_entry = openings[0]
        through = len(openings) >= 2
        # blind depth runs from the entry cap (past any entry chamfer) to the bore's floor
        depth = None if through else round(h + _norm(_sub(e_entry, min(
            ends, key=lambda x: _norm(_sub(x, e_entry))))), 6)
        hole = {
            "sid": f.get("sid"), "face": f, "diameter": round(2.0 * r, 6),
            "radius": round(r, 6), "center": [round(x, 6) for x in c],
            "axis": [round(x, 6) for x in a], "depth": depth,
            "through": through,
            "entry": {"point": [round(x, 6) for x in e_entry],
                      "face_centroid": list(_f3(q_entry, "centroid")),
                      "normal": [round(x, 6) for x in n_entry],
                      "sid": q_entry.get("sid")},
        }
        if tip is not None and not through:
            hole["tip_angle"] = round(tip["angle_deg"], 4)
            for sid in tip["sids"]:
                claimed[sid] = "hole"
        plan["holes"].append(hole)
        claimed[f.get("sid")] = "hole"
        for e_cap, cone in edge_chamfers:
            # the rim the chamfer broke: radius r on the cap plane, off the principal
            # directions (a drilled bore's seam line runs along one and would resolve instead)
            u = _unit(_perp((0.8, 0.5, 0.33) if abs(a[0]) < 0.9 else (0.5, 0.8, 0.33), a))
            near = _add(e_cap, _scale(u, r))
            plan["chamfer_candidates"].append({
                "kind": "chamfer", "sids": list(cone["sids"]), "length": round(cone["depth"], 4),
                "near": [round(x, 4) for x in near], "on": "hole_rim"})
            for sid in cone["sids"]:
                claimed[sid] = "chamfer_candidate"
        if not through and tip is None:
            # claim the flat bottom disc of a blind bore, if present
            bottom = ends[1] if _norm(_sub(ends[0], e_entry)) < _norm(_sub(ends[1], e_entry)) \
                else ends[0]
            for q, nq in caps:
                if (abs(abs(_dot(nq, a)) - 1.0) < 1e-3 and
                        _norm(_sub(_f3(q, "centroid"), bottom)) < max(0.2, r) and
                        float(q.get("area_or_len") or 0.0) <= 1.2 * math.pi * r * r):
                    claimed.setdefault(q.get("sid"), "hole")

    # ---- pass 4: patterns — same-radius/same-class hole groups.
    groups: dict = defaultdict(list)
    for idx, hl in enumerate(plan["holes"]):
        key = (round(hl["radius"], 3), hl["through"],
               None if hl["depth"] is None else round(hl["depth"], 2),
               _principal_axis(hl["axis"]) or "?", hl.get("tip_angle"))
        groups[key].append(idx)
    for key, idxs in groups.items():
        if len(idxs) < 3:
            continue
        members = [plan["holes"][i]["face"] for i in idxs]
        ring = _ring_fit([tuple(plan["holes"][i]["center"]) for i in idxs],
                         plan["holes"][idxs[0]]["axis"])
        if ring is not None:
            letter = _principal_axis(ring["axis"])
            on_datum = letter is not None and _norm(_perp(tuple(ring["point"]),
                                                          _AXES[letter])) < 1e-4
            plan["patterns"].append({"type": "circular",
                                     "axis": letter if on_datum else None,
                                     "axis_line": {"point": ring["point"],
                                                   "axis": ring["axis"]},
                                     "radius": ring["radius"],
                                     "count": len(idxs), "holes": idxs, "seed": idxs[0]})
            continue
        from services.mcp.gsl_tools import _axis_order  # noqa: PLC0415 - loads the CAD tool modules

        rot = _axis_order(members)
        if rot and rot.get("order") == len(idxs):
            plan["patterns"].append({"type": "circular", "axis": rot["axis"],
                                     "count": len(idxs), "holes": idxs, "seed": idxs[0]})
            continue
        # linear fallback: collinear + equal spacing along a principal direction
        cs = [_f3(plan["holes"][i]["face"], "centroid") for i in idxs]
        d0 = _sub(cs[1], cs[0])
        letter = _principal_axis(d0, 5e-3)
        if letter is None:
            continue
        w = _AXES[letter]
        order = sorted(range(len(cs)), key=lambda k: _dot(cs[k], w))
        cs_sorted = [cs[k] for k in order]
        gaps = [_sub(b_, a_) for a_, b_ in zip(cs_sorted, cs_sorted[1:])]
        spacing = _dot(gaps[0], w)
        if spacing <= 1e-6:
            continue
        if all(_norm(_perp(g, w)) < 0.05 and abs(_dot(g, w) - spacing) < 0.05 for g in gaps):
            plan["patterns"].append({"type": "linear", "axis": letter, "count": len(idxs),
                                     "spacing": round(spacing, 6), "holes": idxs,
                                     "seed": idxs[order[0]]})

    # ---- always report what nothing claimed (the §3.4 rule: heuristics never suppress the
    # raw face list).
    for f in faces:  # a merged split cylinder's claim covers every source half
        tag = claimed.get(f.get("sid"))
        if tag:
            for m in f.get("member_sids") or ():
                claimed.setdefault(m, tag)
    faces = raw_faces
    plan["unclaimed"] = [
        {"sid": f.get("sid"), "surf": f.get("surf"), "side": f.get("side"),
         "concavity": f.get("concavity"), "radius": f.get("radius"),
         "area_mm2": f.get("area_or_len"),
         "centroid": [round(x, 3) for x in (_f3(f, "centroid") or (0, 0, 0))]}
        for f in faces if f.get("sid") not in claimed]
    if plan["unclaimed"]:
        plan["notes"].append(f"{len(plan['unclaimed'])}/{len(faces)} face(s) unclaimed by "
                             "the deterministic passes")
    return plan


# ---------------------------------------------------------------- rebuild helpers

def _feature_ok(r: dict):
    fs = (r.get("rebuild") or {}).get("feature_status", [])
    bad = [{"id": s.get("id"), "error": s.get("error")} for s in fs if not s.get("ok")]
    return (not bad), bad


def _query_faces(doc_id: str) -> list:
    return cb.call("doc_query", {"doc_id": doc_id, "query": {"of": "face"}}).get("matches", [])


def _compare(ref_doc: str, new_doc: str) -> dict:
    """eval_compare with the SOURCE as A: `missing` = source material the rebuild lacks,
    `extra` = rebuild material the source never had."""
    return cb.call("eval_compare", {"doc_a": ref_doc, "doc_b": new_doc})


# ------------------------------------------------------- RE-14: fitted-primitive hints

# A hinted primitive is only worth trying when the deterministic passes did NOT already
# recover the geometry it describes. Cylinder fits are the useful case: a large convex
# boss (r > pass-5's fillet bound, not a bore so not a hole) falls through every frozen
# pass and lands in `unclaimed`, and a scanned bore the passes never saw is a real hole —
# exactly the gaps a RANSAC cylinder fit fills.
#
# ---- WHY `confidence` IS NOT THE QUALITY GATE -----------------------------------------
# `services/vision/segment_fit.py` computes `confidence = inliers / total_points`: the
# share of the MESH a fit owns, NOT how well its inliers match the primitive. On a real
# multi-feature scan one cylinder owns roughly 3-31% of the cloud, so ANY quality
# threshold compared against `confidence` silently discards every genuine fit and passes
# only synthetic single-primitive fixtures (~0.9). A 4 mm bore in a 200 mm bracket is an
# excellent fit with a tiny mesh share — mesh share must never decide acceptance.
#
# contracts/reveng.md §3's example shows `confidence: 0.92` for a lone cylinder, which
# reads as a fit-quality score; the contract wording and the producer therefore disagree.
# Until the contract redefines the field, treat `confidence` here as a mesh-share ratio
# and NEVER compare it to a quality threshold.
#
# The gate instead uses the two signals that do measure quality, both emitted per entry
# from `fits_revision: 2` onwards (contracts/reveng.md §12.2 / segment_fit `_emit_*`):
#   `residual_mm` — RMS deviation of the inliers from the fitted primitive, in mm
#   `inliers`     — absolute count of points supporting the fit

_HINT_MAX_RESIDUAL_MM = 0.6
"""Absolute residual ceiling (mm). segment_fit's RANSAC inlier band defaults to 0.3 mm, so
a well-conditioned patch sits well inside it; 2x that is the slop a hand-held scan can
carry and still yield a printable feature. Above it the primitive is not that surface."""

_HINT_MAX_RESIDUAL_FRAC = 0.05
"""Residual ceiling relative to the feature's own radius — the scale-free companion to the
absolute cap. 0.5 mm of wobble is nothing on a 60 mm boss and fatal on a 4 mm bore."""

_HINT_MIN_INLIERS = 24
"""Absolute support floor. A cylinder has 5 DOF; two dozen points over-determine it many
times over. Fewer is noise that happened to satisfy RANSAC, not a recognised feature."""

_HINT_MIN_CONFIDENCE = 0.5
"""LEGACY-ONLY confidence gate. A `fits_revision: 1` doc (or a hand-authored hints dict)
carries no `residual_mm`/`inliers` at all, and under v1 semantics `confidence` WAS the
quality score — so for those docs, and only those, it stays the gate. It is never applied
to an entry that ships a real quality signal."""

_HINT_THROUGH_OVERSHOOT_MM = 0.5
_HINT_THROUGH_OVERSHOOT_FRAC = 0.05
"""Per-end overshoot for a THROUGH bore (max of the two). A through cut must actually
penetrate: OCCT booleans on coincident faces are the classic "cut removed no material"
failure, and the fitted patch stops a threshold short of the wall by construction (the
plane peel claims the bore points nearest the end faces first). Material outside the body
is not removed, so overshooting a through bore cannot over-cut. A BLIND bore gets no
overshoot at all — there, extra length is extra depth, i.e. a wrong part."""

_HINT_ADDITIVE_ROLES = ("boss", "shaft")
_HINT_SUBTRACTIVE_ROLES = ("hole",)


def _hint_skip(fit: dict, code: str, reason: str) -> dict:
    """One entry for the `skipped` report: a fit that was RECOGNISED but not authored."""
    p = fit.get("params_mm")
    p = p if isinstance(p, dict) else {}
    out = {"fit_kind": fit.get("kind"), "code": code, "reason": reason}
    role = fit.get("role")
    if isinstance(role, str) and role:
        out["role"] = role
    for key in ("radius", "height"):
        v = p.get(key)
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            out[key] = round(float(v), 6)
    return out


def _num(rec: dict, key: str) -> Optional[float]:
    """`rec[key]` as a float when it is a real number (bools are not numbers here)."""
    v = rec.get(key)
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None
    return float(v)


def _hint_quality(fit: dict, radius: float) -> tuple:
    """Is this fit good enough to author geometry from? Returns ``(ok, reason)``.

    Gates on FIT QUALITY (`residual_mm`, `inliers`), never on `confidence` — see the block
    comment above for why the latter is a mesh-share ratio. An entry carrying neither
    quality signal is a `fits_revision: 1` / hand-written doc, where `confidence` was the
    documented quality score, so that (and only that) falls back to `_HINT_MIN_CONFIDENCE`.
    """
    graded = False
    residual = _num(fit, "residual_mm")
    if residual is not None:
        graded = True
        if residual > _HINT_MAX_RESIDUAL_MM:
            return False, (f"fit residual {residual:.3f} mm exceeds the "
                           f"{_HINT_MAX_RESIDUAL_MM} mm quality tolerance")
        if radius > 0.0 and residual > _HINT_MAX_RESIDUAL_FRAC * radius:
            return False, (f"fit residual {residual:.3f} mm is more than "
                           f"{_HINT_MAX_RESIDUAL_FRAC:.0%} of the {radius:.3f} mm radius")
    inliers = _num(fit, "inliers")
    if inliers is not None:
        graded = True
        if inliers < _HINT_MIN_INLIERS:
            return False, (f"only {int(inliers)} point(s) support the fit — "
                           f"{_HINT_MIN_INLIERS} are needed to trust it")
    if graded:
        return True, ""
    conf = _num(fit, "confidence") or 0.0
    if conf < _HINT_MIN_CONFIDENCE:
        return False, (f"legacy fit carries no residual_mm/inliers and its confidence "
                       f"{conf:.2f} is below {_HINT_MIN_CONFIDENCE}")
    return True, ""


def _fit_hint_specs(hints: Optional[dict], claimed_cyl_axes: list) -> tuple:
    """Pure-Python: turn an ``aicad.reveng_fits/1`` doc (contracts/reveng.md §3, additions
    in §12.2) into authorable feature specs, dropping fits the deterministic passes already
    explain. Engine-free and side-effect-free so it is unit-testable without libchudware.

    hints             : the fits doc, or None (returns ``([], [])``).
    claimed_cyl_axes  : (axis_unit, origin) pairs the passes already own (base/holes) —
                        a fit coaxial+coincident with one of these is a duplicate, skipped.

    Returns ``(specs, skipped)``.

    ``specs`` are candidate features, NOT yet verified — reverse_engineer routes each
    through apply_batch (checkpoint -> eval_compare -> keep/revert), so a bad hint can only
    revert, never regress the match. Each spec is::

        {kind: "cylinder", mode: "boss" | "cut", role, radius, height, axis, start,
         origin, through, depth_mm, fit_height_mm, confidence, residual_mm, inliers,
         face_ids}

    ``mode`` is the point of the role routing. A fit classified ``role: "hole"`` is a BORE
    and is emitted subtractive. Emitting it additively (what this helper did before
    ``fits_revision: 2`` existed) INVERTS the geometry — a recess becomes a protrusion,
    which prints as an unusable part. ``boss``/``shaft`` stay additive; ``unknown`` is
    excluded and reported, never guessed into a bucket (contracts/reveng.md §0).

    ``height`` is the length of the primitive to author and is NOT always the fitted patch
    extent: a through bore is grown past both wall faces so the cut actually penetrates,
    and a blind bore runs exactly ``depth_mm``. The raw patch extent stays on
    ``fit_height_mm``. ``start`` is the axial START of the authored feature — ``params_mm
    .base`` (the low-t end of the patch) when the producer supplies it, else the v1
    ``origin``; ``origin`` is passed through unchanged and is NOT the same point.

    ``skipped`` is every fit recognised but deliberately NOT authored, as
    ``{fit_kind, code, reason, role?, radius?, height?}``, so the caller can report it
    rather than let the user believe it was applied. Codes: ``already_recovered``,
    ``degenerate``, ``low_quality``, ``role_unknown``, ``kind_unsupported``.

    Deliberately not hints at all: ``plane`` and ``box`` fits. Those are the deterministic
    prismatic / turned-base passes' own domain, and hinting them would double-build the
    body. hints=None -> ``([], [])`` -> no behaviour change.
    """
    specs: list = []
    skipped: list = []
    if not isinstance(hints, dict) or not hints:
        return specs, skipped
    fits = hints.get("fits")
    if not isinstance(fits, list):
        return specs, skipped
    revision = _num(hints, "fits_revision") or 1.0

    for fit in fits:
        if not isinstance(fit, dict):
            continue
        kind = fit.get("kind")
        if kind == "sphere":
            # A real `sphere` primitive exists in the engine, but a sphere fit carries no
            # `role` (contracts/reveng.md §12.2): a scanned ball-end and a spherical socket
            # produce the SAME fit, and choosing between them is exactly the silent guess
            # §0 forbids. Reported, not applied, not funnelled into the cylinder path.
            skipped.append(_hint_skip(fit, "kind_unsupported",
                                      "sphere fits carry no role — a dome and a spherical "
                                      "socket are indistinguishable here, so it is not "
                                      "applied; author it by hand"))
            continue
        if kind == "cone":
            skipped.append(_hint_skip(fit, "kind_unsupported",
                                      "cone fits carry no role — a countersink/chamfer "
                                      "(subtractive) and a taper (additive) are "
                                      "indistinguishable here, so it is not applied; "
                                      "author it by hand"))
            continue
        if kind != "cylinder":
            continue

        p = fit.get("params_mm")
        p = p if isinstance(p, dict) else {}
        r = _num(p, "radius") or 0.0
        h = _num(p, "height") or 0.0
        ax = _f3(p, "axis")
        origin = _f3(p, "origin")
        if r <= 0.0 or h <= 0.0 or ax is None or origin is None:
            skipped.append(_hint_skip(fit, "degenerate",
                                      "radius/height/axis/origin missing or non-positive"))
            continue
        a = _unit(ax)
        if _norm(a) < 0.5:
            skipped.append(_hint_skip(fit, "degenerate", "fit axis is not a direction"))
            continue

        ok, why = _hint_quality(fit, r)
        if not ok:
            skipped.append(_hint_skip(fit, "low_quality", why))
            continue

        role = fit.get("role")
        if not isinstance(role, str) or not role:
            # A revision-1 producer never CLASSIFIED anything, and v1's only hint semantics
            # were "a cylinder the passes missed is a boss candidate" — honour that so a
            # legacy doc behaves exactly as before. From revision 2 on, a missing role is
            # the producer declining to classify, i.e. `unknown`, which is never guessed.
            role = "boss" if revision < 2.0 else "unknown"
        if role not in _HINT_ADDITIVE_ROLES and role not in _HINT_SUBTRACTIVE_ROLES:
            skipped.append(_hint_skip(fit, "role_unknown",
                                      f"role {role!r}: the fitter could not tell a bore "
                                      "from a protrusion, and guessing would invert the "
                                      "geometry — not applied (contracts/reveng.md §0)"))
            continue

        # skip a fit the passes already recovered: coaxial (parallel axes) AND the fit's
        # origin sits on that axis line (perpendicular offset ~0).
        dup = False
        for cax, corg in claimed_cyl_axes:
            cau = _unit(cax)
            if abs(abs(_dot(a, cau)) - 1.0) > 1e-2:
                continue
            if _norm(_perp(_sub(origin, corg), cau)) < max(0.5, 0.1 * r):
                dup = True
                break
        if dup:
            skipped.append(_hint_skip(fit, "already_recovered",
                                      "coaxial with a feature the deterministic passes "
                                      "already rebuilt"))
            continue

        # `base` is the axial start of the patch; `origin` is only an axis point, so it is
        # the wrong anchor whenever the producer gives us `base`.
        start = _f3(p, "base") or origin
        through = bool(fit.get("through"))
        depth = _num(fit, "depth_mm")
        depth = depth if depth is not None and depth > 0.0 else h
        if role in _HINT_SUBTRACTIVE_ROLES:
            mode = "cut"
            if through:
                over = max(_HINT_THROUGH_OVERSHOOT_MM,
                           _HINT_THROUGH_OVERSHOOT_FRAC * depth)
                start = _sub(start, _scale(a, over))
                length = depth + 2.0 * over
            else:
                length = depth
        else:
            mode = "boss"
            length = h

        specs.append({"kind": "cylinder", "mode": mode, "role": role,
                      "radius": r, "height": length, "axis": a,
                      "start": list(start), "origin": list(origin),
                      "through": through, "depth_mm": depth, "fit_height_mm": h,
                      "confidence": _num(fit, "confidence") or 0.0,
                      "residual_mm": _num(fit, "residual_mm"),
                      "inliers": _num(fit, "inliers"),
                      "face_ids": fit.get("face_ids") or []})
    return specs, skipped


# How far off a world axis a plane-fit normal may sit and still be treated as axis-aligned.
# Stated as an ANGLE because that is the quantity that matters: the block's extents are read
# as dot(plane_origin, axis), so a tilted face reports a station it does not have. The probe
# block's six fits landed within 0.85 deg; 2 deg keeps that margin without accepting a face
# that is visibly skew (a |dot| tolerance of 0.02, which reads tight, is 11.5 deg).
_PLANE_HINT_AXIS_COS = math.cos(math.radians(2.0))


def _plane_hint_block(hints: Optional[dict]) -> tuple:
    """Pure-Python: derive a prismatic ``extrude`` base from the PLANE fits of an
    ``aicad.reveng_fits/1`` doc, in the exact shape ``_recognize`` puts on
    ``plan["base"]``. Engine-free and side-effect-free so it is unit-testable without
    libchudware.

    Returns ``(base, reason)`` — at most one is non-None; ``(None, None)`` means there
    were no plane fits to reason about at all.

    WHY this exists: mesh input is the ONLY input that reaches the primitive fitter, and
    on mesh input the deterministic prismatic pass provably claims NOTHING. A sewn STL is
    per-TRIANGLE faces, so the pass's "largest planar face + antiparallel partner +
    laterals >= 80% of the remaining area" test measures triangles instead of faces: a
    40x30x20 block with one 8 mm through bore scored 73% and rebuilt zero features
    (``match_pct`` 0.0) even though ``segment_fit`` had already recovered all six bounding
    planes to 0.02 mm and the bore to 0.01 mm. ``_fit_hint_specs`` drops plane fits on the
    grounds that they are the deterministic pass's domain — which is true only when that
    pass SUCCEEDS, so this runs only when ``plan["base"]`` came back None.

    Deliberately narrow: all three world axes must be bounded by axis-aligned plane fits,
    i.e. the evidence really is a closed rectangular block. A turned part (one capped
    axis) or a scan sitting at an angle is REFUSED with the reason, never bent into a
    block — the caller reports it rather than let the model believe a bounding box is its
    part. What the block does explain is still measured by the caller's eval_compare
    keep-or-revert gate, exactly like every other batch.
    """
    if not isinstance(hints, dict) or not hints:
        return None, None
    fits = hints.get("fits")
    if not isinstance(fits, list):
        return None, None
    planes = [f for f in fits if isinstance(f, dict) and f.get("kind") == "plane"]
    if not planes:
        return None, None

    spans: dict = {}
    n_skew = 0
    for fit in planes:
        p = fit.get("params_mm")
        p = p if isinstance(p, dict) else {}
        n = _f3(p, "normal")
        o = _f3(p, "origin")
        if n is None or o is None or _norm(n) < 0.5:
            continue
        nu = _unit(n)
        letter = next((k for k, w in _AXES.items()
                       if abs(_dot(nu, w)) >= _PLANE_HINT_AXIS_COS), None)
        if letter is None:
            n_skew += 1
            continue
        # A RANSAC plane normal is UNORIENTED — the same patch fits +n and -n equally
        # well (segment_fit emitted normal (0,0,+1) for both the z=0 and the z=20 face of
        # the probe block), so the sign cannot say which side the material is on. Bound
        # each axis by the extreme stations instead; a pocket floor or a pad top sits
        # strictly between the bounding pair, so min/max keeps the OUTER faces.
        t = _dot(o, _AXES[letter])
        lo, hi = spans.get(letter, (t, t))
        spans[letter] = (min(lo, t), max(hi, t))

    unbounded = [k for k in ("x", "y", "z")
                 if k not in spans or spans[k][1] - spans[k][0] <= 1e-3]
    if unbounded:
        if n_skew:
            return None, (f"{n_skew} plane fit(s) are not world-axis-aligned and axis "
                          f"{','.join(unbounded)} is unbounded — reverse_engineer authors "
                          "in the source's own coordinates, so align the scan to the "
                          "world axes (or model the base by hand)")
        bounded = [k for k in ("x", "y", "z") if k not in unbounded]
        return None, (f"plane fits bound only axis {','.join(bounded) or '(none)'} "
                      "— a prismatic base needs all of x,y,z bounded, so this is not a "
                      "block; author the base by hand")

    # Extrude along +Z: plane.top carries the XY profile, which is also the frame the
    # downstream Z-axis bore hints are authored in.
    letter = "z"
    res = _RESERVED[letter]
    w = _AXES[letter]
    t0, t1 = spans[letter]
    # Same convention as the deterministic extrude base: the sketch sits at
    # reserved_normal * offset and the extrude runs along +reserved_normal.
    offset = t0 if _dot(res["n"], w) > 0 else -t1
    ul, vl = _principal_axis(res["u"]), _principal_axis(res["v"])
    u0, u1 = spans[ul]
    v0, v1 = spans[vl]
    corners = [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]
    ents = _reid([{"id": "e0", "type": "line", "construction": False,
                   "p1": [round(a[0], 6), round(a[1], 6)],
                   "p2": [round(b[0], 6), round(b[1], 6)]}
                  for a, b in zip(corners, corners[1:] + corners[:1])])
    return {"type": "extrude", "axis": letter, "plane": res["plane"],
            "offset": round(offset, 6), "depth": round(t1 - t0, 6),
            "entities": ents,
            "region_centroid": [round(0.5 * (u0 + u1), 4), round(0.5 * (v0 + v1), 4)],
            "source": "plane_fit_hint",
            "extents_mm": {"x": round(spans["x"][1] - spans["x"][0], 4),
                           "y": round(spans["y"][1] - spans["y"][0], 4),
                           "z": round(spans["z"][1] - spans["z"][0], 4)}}, None


_UNCLAIMED_EXAMPLE_LIMIT = 100


def _recognition_evidence(unclaimed: list) -> dict:
    """Store the complete face records in actor-owned storage, return bounded examples."""
    from services.mcp.reveng_common import _reveng_dir

    directory = _reveng_dir() / "recognition"
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", prefix="unclaimed-",
                                     suffix=".json", dir=directory, delete=False) as stream:
        json.dump(unclaimed, stream)
        path = stream.name
    return {"unclaimed": unclaimed[:_UNCLAIMED_EXAMPLE_LIMIT],
            "unclaimed_count": len(unclaimed), "unclaimed_path": path}


# ---------------------------------------------------------------- registration

def attach_reference(session_id: str, doc_id: str, name: Optional[str] = None,
                     approximate: bool = False) -> dict:
    """Attach a session surface, applying its reconstruction transform exactly once."""
    from services.mcp.reveng_common import _load_session
    from services.mcp.cad_reference_tools import add_reference
    from services.vision.recon_transform import ReconTransform

    session = _load_session(session_id)
    if session is None:
        return {"ok": False, "reason": "session_not_found"}
    artifacts = session.get("artifacts") or {}
    path = artifacts.get("mesh_path")
    if not path:
        return {"ok": False, "reason": "no_mesh"}
    data = session.get("recon_transform")
    transform = ReconTransform.from_json(data) if data else ReconTransform.identity()
    if not transform.confirmed and not approximate:
        return {"ok": False, "reason": "scale_unconfirmed",
                "hint": "Confirm the scale, or set approximate=True for an explicitly approximate reference."}
    is_approximate = approximate or not transform.confirmed or bool(
        (session.get("honesty") or {}).get("approximate"))
    label = name or "Scan reference"
    if is_approximate and "approximate" not in label.lower():
        label = f"{label} (approximate)"
    placement = ReconTransform.identity() if artifacts.get("mesh_transform_applied") else transform
    pose = {key: getattr(placement, key) for key in ("mm_per_unit", "rotation", "translation_mm")}
    return add_reference(doc_id, path, name=label, transform=pose,
                         approximate=is_approximate,
                         provenance={"reveng_session": session_id, "method": transform.source},
                         authorize=False)


def register_recon_tools(mcp: FastMCP) -> None:
    """Attach the reverse-engineering tools to the FastMCP server."""

    @mcp.tool()
    def reveng_attach_reference(session_id: str, doc_id: str, name: Optional[str] = None,
                                approximate: bool = False) -> str:
        """Embed a reconstruction in an existing part, requiring confirmed scale unless approximate."""
        try:
            return _dumps(attach_reference(session_id, doc_id, name, approximate))
        except Exception as exc:
            return _err(exc)

    @mcp.tool()
    def measure_mesh_reference(doc_id: str, id: str, n_samples: int = 20000,
                               alignment: str = "world") -> str:
        """Measure sampled deviation from a mesh reference to the part's B-rep in mm."""
        try:
            from services.vision.deviation import compute_deviation
            doc = _doc(doc_id)
            return _dumps(compute_deviation(None, brep_doc_id=doc, mesh_ref_doc_id=doc,
                                            query_mesh_ref_id=id, n_samples=n_samples,
                                            alignment=alignment))
        except Exception as exc:
            return _err(exc)

    @mcp.tool()
    def reverse_engineer(source: str, name: Optional[str] = None,
                         hints: Optional[dict] = None) -> str:
        """Rebuild an imported solid (STEP/IGES/BREP/STL/...) as an EDITABLE parametric
        feature tree, verified against the source by boolean comparison.

        source : a file path (imported first; meshes are sewn to a solid) OR the doc_id of an
                 already-open document (e.g. from import_part).
        name   : optional name for the NEW rebuilt part (default "<source>-rebuilt").
        hints  : OPTIONAL ``aicad.reveng_fits/1`` doc (contracts/reveng.md §3, §12.2) from
                 reveng_fit_primitives — RANSAC/segmentation primitive fits. When present,
                 cylinder fits the deterministic passes could NOT recover are authored AFTER
                 the deterministic rebuild, ROUTED BY the fit's `role`: `boss`/`shaft` become
                 additive bosses, `hole` becomes a subtractive bore (with `through`/
                 `depth_mm` deciding its extent), and `unknown` is reported, never guessed
                 into either — see `candidates[kind="fit_hint_skipped"]`. Sphere and cone
                 fits carry no role and are likewise reported, not applied. Each authored
                 hint is verified by the same eval_compare keep-or-revert gate, so a hint can
                 only improve or be reverted, never regress the match. Fits are accepted on
                 FIT QUALITY (`residual_mm`, `inliers`), not on `confidence` — segment_fit
                 computes that as a mesh-share ratio. Omitting hints leaves the pipeline
                 byte-for-byte unchanged. New fit documents also report `approximate`, units,
                 calibration provenance, per-primitive residuals and uncertainty. An
                 approximate fit or one in reconstruction units is not evidence of metric
                 accuracy; obtain a confirmed scale before relying on any rebuilt dimension.

        Pipeline: import -> deterministic recognition (prismatic/turned base, shell, holes,
        patterns, fillet/chamfer candidates) -> rebuild in batches (base -> shell -> holes ->
        patterns -> dress-ups), running eval_compare against the source after EVERY batch; a
        batch that fails to build or makes the match WORSE is reverted and listed under
        `rejected`. Dress-ups are applied only when a plain-word edge query resolves on the
        rebuilt body (same-size blends as ONE feature over all their edges); otherwise they
        stay in `candidates` for you to try by hand.

        Returns {ok, doc_id, ref_doc_id, match_pct, features, rejected, candidates,
        unexplained:{missing_mm3, extra_mm3, regions}, next_steps, notes, recognition}.
        match_pct is common_volume / max(volume) between the two solids (100 = identical);
        `unexplained` localizes the residual (largest missing/extra regions with centers).
        The comparison is WORLD-FRAME (no alignment/ICP) — the rebuild is authored in the
        source's own coordinates so this is exact, but comparing to a moved copy will not
        match. Mesh input (STL/OBJ/...) is faceted: expect a low deterministic yield — the
        result honestly reports the source faces the passes could not claim.
        """
        try:
            notes: list = []
            if isinstance(hints, dict) and hints.get("approximate"):
                notes.append("Approximate, unconfirmed-scale fits supplied: reconstructed "
                             "dimensions are not verified metric measurements.")
            src = source.strip()
            path = src
            is_mesh_src = False
            if os.path.isfile(src) or (os.path.sep in src and
                                       os.path.isfile(os.path.abspath(src))):
                path = os.path.abspath(src)
                ext = os.path.splitext(path)[1].lower()
                is_mesh_src = ext in (".stl", ".obj", ".ply", ".3mf", ".amf", ".off")
                imp = cb.call("import_file", {"path": path,
                                              "as_solid": bool(is_mesh_src)})
                ref_doc = imp.get("doc_id")
                if not ref_doc:
                    return _dumps({"ok": False, "error": f"import of {path!r} produced no "
                                   "document"})
                if is_mesh_src:
                    notes.append("mesh input: coplanar regions may recover planar features; "
                                 "curved facets do not recover exact analytic surfaces")
            else:
                ref_doc = _doc(src)

            # doc_query RAISES "document has no bodies to query" on a bodyless document
            # rather than returning no matches (same engine behaviour gsl_tools._empty_part_text
            # exists for), so the refusal below was dead code and an empty STL surfaced the raw
            # CoreError instead — `{"ok": false, "error": "document has no bodies to query",
            # "code": "invalid_op"}`, which names neither the file nor a next step.
            try:
                ref_faces = _query_faces(ref_doc)
            except Exception:  # noqa: BLE001
                ref_faces = []
            if not ref_faces:
                what = (f"{path!r} imported to an empty document" if is_mesh_src
                        else f"document {ref_doc!r} has no solid bodies")
                extra = (" — it carries no triangles the sewer could close into a solid "
                         "(an empty export, or a vertices-only point cloud). "
                         "reverse_engineer VERIFIES every batch by boolean comparison "
                         "against this solid, so there is nothing to rebuild against: "
                         "mesh the cloud (or re-export the surface) first. "
                         "reveng_fit_primitives DOES read a bare point cloud, so its "
                         "primitive fits are still available"
                         if is_mesh_src else
                         " — open or import a part with a solid body first")
                return _dumps({"ok": False, "error": what + extra +
                               ". Nothing was reverse-engineered.", "doc_id": ref_doc})

            plan = _recognize(ref_doc)
            notes.extend(plan["notes"])
            native = NATIVE_HINTS.get()
            if native:
                fmap = recon_nx_hints.face_map(ref_faces, native)
                notes.append(f"NX feature hints: {len(fmap)}/{len(ref_faces)} face(s) matched "
                             "to NX's own face records")
                notes.extend(recon_nx_hints.seed_chamfers(plan, ref_faces, native, fmap))

            # A mesh source never satisfies the exact-surface prismatic pass (its faces
            # are triangles), so when the deterministic passes claimed no base, fall back
            # to the fitted PLANES for one. Without this a fully-recovered scan — six
            # planes to 0.02 mm plus a bore to 0.01 mm — still rebuilt zero features,
            # because the only hint the pipeline consumed was the bore and a cut needs a
            # body to cut into.
            if plan.get("base") is None:
                plane_base, plane_why = _plane_hint_block(hints)
                if plane_base is not None:
                    plan["base"] = plane_base
                    ex = plane_base["extents_mm"]
                    notes.append(
                        "no deterministic base — authored one from the fitted planes "
                        f"instead: a {ex['x']:g} x {ex['y']:g} x {ex['z']:g} mm bounding "
                        "block extruded along +Z. It goes through the same eval_compare "
                        "keep-or-revert gate as every other batch; read `match_pct` and "
                        "`unexplained` for how much of the part it actually explains")
                elif plane_why:
                    notes.append("plane fit hints were not usable as a base: "
                                 + plane_why)

            try:
                ref_name = (cb.call("doc_tree", {"doc_id": ref_doc}).get("tree")
                            or {}).get("name") or "import"
            except Exception:  # noqa: BLE001
                ref_name = "import"
            new_doc = cb.call("doc_new", {"kind": "part",
                                          "name": name or f"{ref_name}-rebuilt"})["doc_id"]

            # "compare" is the comparison of the rebuilt body as it stands, None when unknown
            state = {"match": 0.0, "degraded": False, "compare": None}
            rejected: list = []
            candidates: list = []
            applied: list = []

            budget = BATCH_BUDGET_S.get()
            deadline = None if budget is None else time.monotonic() + float(budget)

            def apply_batch(label: str, ops: list) -> Optional[dict]:
                """Checkpoint -> apply -> verify (eval_compare) -> keep or revert."""
                if deadline is not None and applied and time.monotonic() > deadline:
                    if "out_of_time" not in state:
                        state["out_of_time"] = {"batch": label, "reason": "time budget spent",
                                                "batches_not_tried": 0}
                        rejected.append(state["out_of_time"])
                        notes.append(f"time budget of {budget:g} s spent — the remaining "
                                     "batches were not tried")
                    state["out_of_time"]["batches_not_tried"] += 1
                    return None
                try:
                    ck = cb.call("doc_checkpoint", {"doc_id": new_doc})
                except Exception:  # noqa: BLE001
                    ck = None

                def revert() -> None:
                    if not cb.revert_own_batch(new_doc, ck, r.get("revision")):
                        state["compare"] = None

                try:
                    r = cb.call("doc_apply_ops", {"doc_id": new_doc, "ops": ops})
                except Exception as e:  # noqa: BLE001 — a refused batch applied nothing
                    rejected.append({"batch": label, "reason": str(e)})
                    return None
                ok, bad = _feature_ok(r)
                if not ok:
                    revert()
                    rejected.append({"batch": label, "reason": "feature build failed",
                                     "failed_features": bad})
                    return None
                try:
                    cmp_res = _compare(ref_doc, new_doc)
                except Exception as e:  # noqa: BLE001
                    revert()
                    rejected.append({"batch": label,
                                     "reason": f"verification compare failed: {e}"})
                    return None
                m = cmp_res.get("match_pct")
                if m is None:
                    state["degraded"] = True
                    state["compare"] = cmp_res
                    notes.append(f"batch {label!r}: compare degraded to volume/bbox "
                                 "agreement — kept without a boolean verdict")
                    return r
                if m + 1e-9 < state["match"] - 0.01:
                    revert()
                    rejected.append({"batch": label, "reason": "match regressed",
                                     "match_before": round(state["match"], 3),
                                     "match_after": round(m, 3)})
                    return None
                state["match"] = m
                state["compare"] = cmp_res
                return r

            # ---------------- batch 1: the base (extrude or revolve)
            base = plan.get("base")
            if base and base["type"] == "extrude":
                ops = [
                    {"op": "add_feature", "feature": {
                        "type": "sketch", "name": "BaseProfile",
                        "params": {"entities": base["entities"], "constraints": [],
                                   "offset": _dim(base["offset"])},
                        "refs": {"plane": base["plane"]}}},
                    {"op": "add_feature", "feature": {
                        "type": "extrude", "name": "Base",
                        "params": {"mode": "boss", "end": "blind",
                                   "depth": _dim(base["depth"])},
                        "refs": {"profile": [{"kind": "region", "sketch": "$0",
                                              "centroid": base["region_centroid"],
                                              "hint_index": 0}]}}},
                ]
                r = apply_batch("base extrude", ops)
                if r:
                    applied.append({"id": (r.get("id_map") or {}).get("$1"),
                                    "type": "extrude", "name": "Base", "role": "base",
                                    "depth_mm": base["depth"]})
            elif base and base["type"] == "revolve":
                letter = base["axis"]
                segs = base["segments"]
                t_lo, t_hi = segs[0]["t0"], segs[-1]["t1"]
                # inner boundary: the coaxial bores, with the axis (r=0) filling any span no
                # bore covers — a solid shaft is the special case of no bores at all
                inner, t_at = [], t_lo
                for s in base.get("bore_segments") or []:
                    if s["t0"] > t_at + 1e-9:
                        inner.append({"t0": t_at, "t1": s["t0"], "r": 0.0})
                    inner.append(s)
                    t_at = max(t_at, s["t1"])
                if t_at < t_hi - 1e-9:
                    inner.append({"t0": t_at, "t1": t_hi, "r": 0.0})
                pts = []
                for s in segs:
                    pts.append((s["r"], s["t0"]))
                    pts.append((s["r"], s["t1"]))
                for s in reversed(inner):
                    pts.append((s["r"], s["t1"]))
                    pts.append((s["r"], s["t0"]))
                # (radius, axis-position) -> sketch (u, v) on the reserved plane CONTAINING
                # the axis: z -> plane.front (u=r along +X, v=t along +Z); x -> plane.front
                # (u=t, v=r); y -> plane.top (u=r along +X, v=t along +Y).
                if letter == "z":
                    plane, uv = "plane.front", [(r_, t_) for r_, t_ in pts]
                elif letter == "x":
                    plane, uv = "plane.front", [(t_, r_) for r_, t_ in pts]
                else:
                    plane, uv = "plane.top", [(r_, t_) for r_, t_ in pts]
                ents = _reid([{"id": "e0", "type": "line", "construction": False,
                               "p1": [round(a[0], 6), round(a[1], 6)],
                               "p2": [round(b[0], 6), round(b[1], 6)]}
                              for a, b in zip(uv, uv[1:] + uv[:1])
                              if math.hypot(b[0] - a[0], b[1] - a[1]) > 1e-9])
                # region pick: mid-wall of the longest outer span
                s_pick = max(segs, key=lambda s: s["t1"] - s["t0"])
                mid = 0.5 * (s_pick["t0"] + s_pick["t1"])
                r_in = next((s["r"] for s in inner if s["t0"] <= mid <= s["t1"]), 0.0)
                r_mid = 0.5 * (r_in + s_pick["r"])
                cen = ((r_mid, mid) if letter == "z" else
                       (mid, r_mid) if letter == "x" else (r_mid, mid))
                ops = [
                    {"op": "add_feature", "feature": {
                        "type": "sketch", "name": "TurnProfile",
                        "params": {"entities": ents, "constraints": []},
                        "refs": {"plane": plane}}},
                    {"op": "add_feature", "feature": {
                        "type": "revolve", "name": "Turned",
                        "params": {"mode": "boss", "angle": _dim(360)},
                        "refs": {"profile": [{"kind": "region", "sketch": "$0",
                                              "centroid": [round(cen[0], 4),
                                                           round(cen[1], 4)],
                                              "hint_index": 0}],
                                 "axis": {"kind": "datum",
                                          "feature": f"axis.{letter}"}}}},
                ]
                r = apply_batch("base revolve", ops)
                if r:
                    applied.append({"id": (r.get("id_map") or {}).get("$1"),
                                    "type": "revolve", "name": "Turned", "role": "base",
                                    "axis": letter})
            else:
                notes.append("no deterministic base recognized — nothing was rebuilt; see "
                             "`recognition` for the raw face evidence")

            # ---------------- batch 1b: shell (hollow the sharp prism, opening its faces)
            shell = plan.get("shell")
            if shell and applied:
                op = {"op": "add_feature", "feature": {
                    "type": "shell", "name": "Shell",
                    "params": {"thickness": _dim(shell["thickness"])},
                    "refs": {"remove": [{"of": "face", "surf": "flat", "near": o["near"],
                                         "count": 1} for o in shell["open"]]}}}
                if len(shell["open"]) == 1:  # a lone geometry query is the documented form
                    op["feature"]["refs"]["remove"] = op["feature"]["refs"]["remove"][0]
                r = apply_batch(f"shell t{shell['thickness']:g}", [op])
                if r:
                    applied.append({"id": (r.get("id_map") or {}).get("$0"), "type": "shell",
                                    "name": "Shell", "role": "shell",
                                    "thickness_mm": shell["thickness"],
                                    "open_faces": len(shell["open"])})
                else:
                    candidates.append({"kind": "shell", "thickness": shell["thickness"],
                                       "open": shell["open"],
                                       "note": "shell batch was rejected — see rejected"})

            # ---------------- batch 1c: pockets, steps and through openings, one cut each
            if applied and plan["base"] and plan["base"]["type"] == "extrude":
                plane = plan["base"]["plane"]
                n_cut = 0
                for cut in plan.get("level_cuts") or []:
                    label = "Pocket" if cut["kind"] == "floor" else "Opening"
                    params = {"mode": "cut", "end": "through_all", "one_sided": True}
                    if cut["flip"]:
                        params["flip"] = True
                    ops = [
                        {"op": "add_feature", "feature": {
                            "type": "sketch", "name": f"{label}Profile{n_cut + 1}",
                            "params": {"entities": cut["entities"], "constraints": [],
                                       "offset": _dim(cut["offset"])},
                            "refs": {"plane": plane}}},
                        {"op": "add_feature", "feature": {
                            "type": "extrude", "name": f"{label}{n_cut + 1}",
                            "params": params,
                            "refs": {"profile": [{"kind": "region", "sketch": "$0",
                                                  "centroid": rc}
                                                 for rc in cut["regions"]]}}},
                    ]
                    r = apply_batch(f"{cut['kind']} cut at {cut['t']:g}", ops)
                    if r:
                        n_cut += 1
                        applied.append({"id": (r.get("id_map") or {}).get("$1"),
                                        "type": "extrude", "name": f"{label}{n_cut}",
                                        "role": "pocket" if cut["kind"] == "floor"
                                        else "opening", "sids": cut["sids"]})
                    else:
                        candidates.append({"kind": "pocket", "t": cut["t"],
                                           "sids": cut["sids"],
                                           "note": "cut batch was rejected — see rejected"})

            # ---------------- batch 2: holes (pattern seeds + singles)
            hole_ids: dict = {}
            if plan["holes"] and applied:
                pattern_holes = {i for p in plan["patterns"] for i in p["holes"]}
                seeds = {p["seed"] for p in plan["patterns"]}
                to_drill = [i for i in range(len(plan["holes"]))
                            if i not in pattern_holes or i in seeds]

                new_faces = _query_faces(new_doc)
                entry_face: dict = {}  # entry key -> (query, rebuilt centroid)
                specs: list = []      # (hole idx, entry key, positions)
                skipped: list = []
                for i in to_drill:
                    hl = plan["holes"][i]
                    a = tuple(hl["axis"])
                    e_pt = tuple(hl["entry"]["point"])
                    key = (round(_dot(e_pt, a), 3),
                           tuple(round(x, 3) for x in hl["entry"]["normal"]))
                    if key not in entry_face:
                        n_entry = tuple(hl["entry"]["normal"])
                        cands = []
                        for g in new_faces:
                            if g.get("surf") != "plane":
                                continue
                            ng, cg = _f3(g, "normal"), _f3(g, "centroid")
                            if ng is None or cg is None or _dot(_unit(ng), n_entry) < 0.999:
                                continue
                            if abs(_dot(_sub(cg, e_pt), n_entry)) > 0.2:
                                continue
                            cands.append(g)
                        if not cands:
                            entry_face[key] = None
                        else:
                            g = max(cands, key=lambda f: float(f.get("area_or_len") or 0.0))
                            q = {"of": "face", "surf": "flat",
                                 "near": [round(x, 4) for x in _f3(g, "centroid")],
                                 "count": 1}
                            entry_face[key] = (q, _f3(g, "centroid"))
                    if entry_face[key] is None:
                        skipped.append((i, "entry face not found on the rebuilt body"))
                        continue
                    # the bore axis as a world point on the entry plane: no face-frame
                    # calibration, and the cuts and holes before it cannot move it
                    specs.append((i, key, [round(x, 6) for x in e_pt]))
                # ONE hole feature per (entry face, diameter, end/depth) with all its
                # positions, the way a designer drills a hole pattern on one face. Pattern
                # SEEDS stay solo features so the pattern repeats exactly one bore.
                drill_ops: list = []
                op_hole_idxs: list = []  # per op: the hole indices it drills
                grouped: dict = {}
                for i, key, pos in specs:
                    hl = plan["holes"][i]
                    gkey = ("seed", i) if i in seeds else (
                        key, round(hl["diameter"], 6), hl["through"],
                        None if hl["depth"] is None else round(hl["depth"], 4),
                        hl.get("tip_angle"))
                    if gkey in grouped:
                        k = grouped[gkey]
                        drill_ops[k]["feature"]["params"]["world_points"].append(pos)
                        op_hole_idxs[k].append(i)
                        continue
                    params = {"style": "simple", "standard": "custom",
                              "diameter": _dim(hl["diameter"]),
                              "end": "through_all" if hl["through"] else "blind",
                              "world_points": [pos]}
                    if not hl["through"]:
                        params["depth"] = _dim(hl["depth"])
                    if hl.get("tip_angle"):
                        params["tip_angle"] = _dim(hl["tip_angle"])
                    grouped[gkey] = len(drill_ops)
                    drill_ops.append({"op": "add_feature", "feature": {
                        "type": "hole", "name": f"Hole{len(drill_ops) + 1}",
                        "params": params, "refs": {"face": entry_face[key][0]}}})
                    op_hole_idxs.append([i])
                for i, why in skipped:
                    hl = plan["holes"][i]
                    candidates.append({"kind": "hole", "diameter": hl["diameter"],
                                       "center": hl["center"], "axis": hl["axis"],
                                       "through": hl["through"], "depth": hl["depth"],
                                       "sids": [hl["sid"]], "note": why})
                def drilled(r: dict, ks: list) -> None:
                    id_map = r.get("id_map") or {}
                    for j, k in enumerate(ks):
                        fid = id_map.get(f"${j}")
                        idxs = op_hole_idxs[k]
                        hl = plan["holes"][idxs[0]]
                        for i in idxs:
                            hole_ids[i] = fid
                        applied.append({"id": fid, "type": "hole",
                                        "name": f"Hole{k + 1}", "role": "hole",
                                        "diameter_mm": hl["diameter"],
                                        "through": hl["through"],
                                        "positions": len(idxs)})

                if drill_ops:
                    r = apply_batch("holes", drill_ops)
                    if r:
                        drilled(r, list(range(len(drill_ops))))
                    # one refused hole must not cost the others: drill them one by one
                    for k in (range(len(drill_ops)) if not r and len(drill_ops) > 1 else ()):
                        rk = apply_batch(f"hole {k + 1}", [drill_ops[k]])
                        if rk:
                            drilled(rk, [k])
                            continue
                        for i in op_hole_idxs[k]:
                            hl = plan["holes"][i]
                            candidates.append({"kind": "hole",
                                               "diameter": hl["diameter"],
                                               "center": hl["center"],
                                               "sids": [hl["sid"]],
                                               "note": "hole batch was rejected"})
                    if not r and len(drill_ops) == 1:
                        for i in op_hole_idxs[0]:
                            hl = plan["holes"][i]
                            candidates.append({"kind": "hole",
                                               "diameter": hl["diameter"],
                                               "center": hl["center"],
                                               "sids": [hl["sid"]],
                                               "note": "holes batch was rejected"})

            # ---------------- batch 3: patterns (each references its drilled seed)
            for p in plan["patterns"]:
                seed_fid = hole_ids.get(p["seed"])
                if not seed_fid:
                    candidates.append({"kind": f"{p['type']}_pattern", "count": p["count"],
                                       "note": "seed hole was not applied"})
                    continue
                if p["type"] == "circular":
                    op = {"op": "add_feature", "feature": {
                        "type": "circular_pattern", "name": "HoleRing",
                        "params": {"count": p["count"], "angle": _dim(360),
                                   "equal_spacing": True},
                        "refs": {"axis": ({"kind": "datum", "feature": f"axis.{p['axis']}"}
                                          if p.get("axis") else p["axis_line"]),
                                 "features": [seed_fid]}}}
                else:
                    op = {"op": "add_feature", "feature": {
                        "type": "linear_pattern", "name": "HoleRow",
                        "params": {"count1": p["count"], "spacing1": _dim(p["spacing"])},
                        "refs": {"dir1": {"kind": "datum", "feature": f"axis.{p['axis']}"},
                                 "features": [seed_fid]}}}
                r = apply_batch(f"{p['type']} pattern", [op])
                if r:
                    applied.append({"id": (r.get("id_map") or {}).get("$0"),
                                    "type": op["feature"]["type"], "name":
                                    op["feature"]["name"], "role": "pattern",
                                    "count": p["count"], "seed": seed_fid})
                else:
                    candidates.append({"kind": f"{p['type']}_pattern", "count": p["count"],
                                       "seed": seed_fid,
                                       "note": "pattern batch was rejected"})

            # ---------------- batch 4: dress-ups (fillets, then chamfers) — applied only
            # when a plain-word edge query RESOLVES on the rebuilt body (the spec's gate).
            # Same-size blends go in as ONE feature over all their edges, the way a designer
            # picks them: blending edges one feature at a time leaves different corner
            # geometry than one simultaneous blend (the sphere/triangle corners of a box with
            # every edge broken), so the per-edge form is only the fallback.
            for group, feat_type, param_key in (("fillet_candidates", "fillet", "radius"),
                                                ("chamfer_candidates", "chamfer", "length")):
                by_size: dict = {}
                for cand in plan[group]:
                    val = cand.get(param_key)
                    near = cand.get("near")
                    if not applied or val is None or near is None:
                        candidates.append({**{k: v for k, v in cand.items() if k != "axis"},
                                           "note": "no rebuilt body / underdetermined "
                                                   "parameters — not applied"})
                        continue
                    edge_q = {"of": "edge", "near": [round(x, 4) for x in near], "count": 1}
                    resolved = None
                    try:
                        em = cb.call("doc_query", {"doc_id": new_doc,
                                                   "query": edge_q}).get("matches", [])
                        resolved = em[0] if em else None
                    except Exception:  # noqa: BLE001
                        resolved = None
                    if resolved and feat_type == "fillet" and cand.get("axis") and                             resolved.get("surf") == "line":
                        eax = _f3(resolved, "axis")
                        if eax is not None and                                 abs(abs(_dot(_unit(eax), _unit(cand["axis"]))) - 1.0) > 1e-2:
                            resolved = None  # resolved a stray edge, not the sharp corner
                    if not resolved:
                        candidates.append({**{k: v for k, v in cand.items() if k != "axis"},
                                           "note": "edge query did not resolve on the "
                                                   "rebuilt body — try applying by hand"})
                        continue
                    if any(x.get("sid") == resolved.get("sid") and x.get("sid")
                           for _c, _q, x in by_size.get(round(val, 4), [])):
                        continue  # two blend faces (a split fillet) over the same edge
                    by_size.setdefault(round(val, 4), []).append((cand, edge_q, resolved))

                def blend_op(val: float, qs: list) -> dict:
                    return {"op": "add_feature", "feature": {
                        "type": feat_type, "name": f"{feat_type.capitalize()}"
                                                   f"{len(applied) + 1}",
                        "params": {param_key: _dim(val)},
                        "refs": {"edges": qs[0] if len(qs) == 1 else qs}}}

                for val, items in by_size.items():
                    tries = [items] if len(items) == 1 else [items] + [[it] for it in items]
                    for k, chunk in enumerate(tries):
                        op = blend_op(val, [q for _c, q, _r in chunk])
                        r = apply_batch(f"{feat_type} {param_key[0]}{val:g}"
                                        f" x{len(chunk)}", [op])
                        if r:
                            applied.append({"id": (r.get("id_map") or {}).get("$0"),
                                            "type": feat_type,
                                            "name": op["feature"]["name"], "role": "dressup",
                                            param_key: val, "edge_count": len(chunk),
                                            "edges": [x.get("sid") for _c, _q, x in chunk]})
                            if k == 0:
                                break  # the grouped blend held: no per-edge fallback
                        else:
                            for cand, _q, _r in chunk if (k > 0 or len(items) == 1) else ():
                                candidates.append(
                                    {**{kk: v for kk, v in cand.items() if kk != "axis"},
                                     "note": "applied but the build failed or the match "
                                             "regressed — reverted (see rejected)"})

            # ---------------- batch 5 (RE-14): fitted-primitive HINTS.
            # Cylinder fits the frozen passes could not recover are authored AFTER the
            # deterministic rebuild, ROUTED BY ROLE: a `boss`/`shaft` fit is an additive
            # boss, a `hole` fit is a subtractive bore (authoring a bore additively would
            # invert real geometry), and `unknown` is reported, never guessed. Each goes
            # through apply_batch (checkpoint -> eval_compare -> keep/revert), so this can
            # only raise or leave match_pct — never lower it. hints=None -> no specs -> no-op.
            claimed_cyl_axes: list = []
            for hi, hl in enumerate(plan["holes"]):
                # Only a hole the pass actually DRILLED claims its axis (`hole_ids` is
                # populated on apply). A hole that was merely recognised and then failed to
                # build — the "entry face not found on the rebuilt body" candidate — leaves
                # that geometry unrecovered, so a fit hint on its axis is filling a real gap,
                # not double-building; treating it as claimed silently swallowed the hint.
                if hi not in hole_ids:
                    continue
                a_h, o_h = _f3(hl, "axis"), _f3(hl, "center")
                if a_h is not None and o_h is not None:
                    claimed_cyl_axes.append((a_h, o_h))
            base = plan.get("base")
            if base and base.get("type") == "revolve":
                w = _AXES.get(base.get("axis"))
                if w is not None:
                    claimed_cyl_axes.append((list(w), [0.0, 0.0, 0.0]))
            hint_specs, hint_skipped = _fit_hint_specs(hints, claimed_cyl_axes)
            # Bosses before bores: add material, then remove it — the order a human authors
            # the tree, and the only order in which a bore through a hinted boss can cut.
            hint_specs.sort(key=lambda s: 0 if s["mode"] == "boss" else 1)
            if hint_specs:
                n_cut = sum(1 for s in hint_specs if s["mode"] == "cut")
                notes.append(f"{len(hint_specs)} fitted cylinder hint(s) not already "
                             f"recovered — trying {len(hint_specs) - n_cut} additive boss "
                             f"and {n_cut} subtractive bore batch(es)")
            n_dup = 0
            for sk in hint_skipped:
                if sk.get("code") == "already_recovered":
                    n_dup += 1
                    continue  # not a candidate: a deterministic pass already built it
                candidates.append({"kind": "fit_hint_skipped", **sk,
                                   "note": "recognised in the fit hints but NOT applied — "
                                           + sk["reason"]})
            if n_dup:
                notes.append(f"{n_dup} fitted cylinder hint(s) already recovered by the "
                             "deterministic passes — not re-applied")
            for si, spec in enumerate(hint_specs):
                letter = _principal_axis(spec["axis"])
                # The `cylinder` primitive is Z-aligned and centered, placed by an absolute
                # `at:[x,y,z]` (core/doc/document.cpp) — so only a Z-axis fit is authorable
                # today. Non-Z fits are surfaced as candidates, not applied.
                if letter != "z":
                    candidates.append({"kind": "cylinder_hint", "mode": spec["mode"],
                                       "role": spec["role"], "radius": spec["radius"],
                                       "height": spec["height"], "axis": spec["axis"],
                                       "note": "fit axis is not +Z — the cylinder primitive "
                                               "is Z-aligned; author this feature by hand"})
                    continue
                if spec["mode"] == "cut" and not applied:
                    # `cut` needs a running body (document.cpp: "cut mode requires an
                    # existing body"). Nothing was rebuilt, so report the bore instead of
                    # provoking a confusing rejected-batch error.
                    candidates.append({"kind": "cylinder_hint", "mode": "cut",
                                       "role": spec["role"], "radius": spec["radius"],
                                       "height": spec["height"], "axis": spec["axis"],
                                       "note": "a bore was recognised but nothing was "
                                               "rebuilt to bore into — author it by hand"})
                    continue
                w = _AXES[letter]
                o = spec["start"]
                # Centered cylinder: `at` is the mid-point = the feature's axial START
                # (params_mm.base when the fitter supplied it) + axis*(height/2).
                mid = [o[i] + w[i] * spec["height"] / 2.0 for i in range(3)]
                nm = f"HintBore{si + 1}" if spec["mode"] == "cut" else f"HintBoss{si + 1}"
                ops = [{"op": "add_feature", "feature": {
                    "type": "cylinder", "name": nm,
                    "params": {"radius": _dim(spec["radius"]),
                               "height": _dim(spec["height"]), "mode": spec["mode"],
                               "at": [round(x, 6) for x in mid]}}}]
                r = apply_batch(f"hint {spec['mode']} r{spec['radius']:g}", ops)
                if r:
                    applied.append({"id": (r.get("id_map") or {}).get("$0"),
                                    "type": "cylinder", "name": nm,
                                    "role": "hint", "hint_role": spec["role"],
                                    "mode": spec["mode"], "radius_mm": spec["radius"],
                                    "height_mm": spec["height"],
                                    "through": spec["through"],
                                    "depth_mm": spec["depth_mm"],
                                    "confidence": spec["confidence"],
                                    "residual_mm": spec["residual_mm"]})
                else:
                    candidates.append({"kind": "cylinder_hint", "mode": spec["mode"],
                                       "role": spec["role"], "radius": spec["radius"],
                                       "height": spec["height"], "axis": spec["axis"],
                                       "confidence": spec["confidence"],
                                       "note": f"hint {spec['mode']} did not build or "
                                               "regressed the match — reverted "
                                               "(see rejected)"})

            # ---------------- NX names (cosmetic: renaming changes no geometry)
            if native and applied:
                ren = recon_nx_hints.renames(applied, native)
                if ren:
                    try:
                        cb.call("doc_apply_ops", {"doc_id": new_doc, "ops": ren})
                    except Exception as e:  # noqa: BLE001
                        notes.append(f"NX feature names not applied: {e}")

            # ---------------- final verification + report
            has_body = bool(applied) and bool(
                cb.call("asm_world_bodies", {"doc_id": new_doc, "explode": False}).get("bodies"))
            if has_body:
                try:
                    final = state["compare"] or _compare(ref_doc, new_doc)
                except Exception as e:  # noqa: BLE001
                    final = {"match_pct": None, "summary": f"final compare failed: {e}"}
            else:
                final = {"match_pct": None, "summary": (
                    "rebuilt features produced no bodies; see recognition.unclaimed"
                    if applied else
                    "no features rebuilt — the deterministic passes claimed nothing; "
                    "see recognition.unclaimed")}
            match_pct = final.get("match_pct")
            unexplained = {"missing_mm3": final.get("missing_mm3"),
                           "extra_mm3": final.get("extra_mm3"),
                           "regions": final.get("residual_regions", [])}

            steps = []
            if match_pct is not None and match_pct < 99.5:
                steps.append("inspect `unexplained.regions` (world-space centers of the "
                             "residual volumes) and model the missing features by hand")
            if candidates:
                steps.append("try the `candidates` (fillets/chamfers/holes the recognizer "
                             "saw but could not safely apply) with add_features, re-checking "
                             "with compare_parts after each")
            if plan["unclaimed"]:
                steps.append("hover(sid) the `recognition.unclaimed` faces on the SOURCE doc "
                             "to understand what geometry the passes could not explain")
            if has_body:
                steps.append("edit any recovered feature's params with add_features "
                             "(edit_feature) — the tree recompiles parametrically; verify edits "
                             "with compare_parts(ref, rebuilt)")
                _CUR["doc_id"] = new_doc
                try:
                    _publish_current(new_doc)
                except Exception:  # noqa: BLE001
                    pass
            else:
                try:
                    cb.call("doc_close", {"doc_id": new_doc})
                except Exception as exc:  # noqa: BLE001
                    notes.append(f"could not close empty rebuild document: {exc}")

            # Re-order candidates by ranker score (flag-gated, default OFF)
            _bbox = plan.get("bbox_mm") or [1.0, 1.0, 1.0]
            _diag = math.sqrt(sum(float(s) ** 2 for s in _bbox)) or 1.0
            candidates = _reorder_candidates(candidates, ref_faces, _diag)

            return _dumps({
                "ok": has_body,
                **({} if has_body else {"reason": "no_features_rebuilt"}),
                "doc_id": new_doc if has_body else None,
                "ref_doc_id": ref_doc,
                "match_pct": round(match_pct, 3) if match_pct is not None else None,
                "summary": final.get("summary"),
                "features": applied,
                "rejected": rejected,
                "candidates": candidates,
                "unexplained": unexplained,
                "next_steps": steps,
                "notes": notes,
                "recognition": {"kind": plan["kind"], "face_count": plan["face_count"],
                                "bbox_mm": plan["bbox_mm"],
                                "holes": len(plan["holes"]),
                                "patterns": plan["patterns"],
                                **_recognition_evidence(plan["unclaimed"])},
            })
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def compare_parts(doc_a: str, doc_b: str, body_a: Optional[str] = None,
                      body_b: Optional[str] = None, alignment: str = "world") -> str:
        """Boolean-compare two documents' solids: how much volume they share and where they
        differ. The ground-truth check behind reverse_engineer — use it after ANY manual
        rebuild/edit to prove the geometry still matches a reference.

        doc_a / doc_b : the two document ids (doc_a is treated as the REFERENCE: `missing` =
                        material in A that B lacks, `extra` = material in B that A never had).
        body_a/body_b : optional body/feature name to pick ONE body out of a multi-body doc
                        (default: the fused union of all bodies).

        Returns {ok, match_pct, volume_a_mm3, volume_b_mm3, common_mm3, missing_mm3,
        extra_mm3, residual_regions:[{side, volume_mm3, center, bbox}], summary}. match_pct =
        common / max(volumes). Boolean volumes ALWAYS compare WORLD-FRAME placement.
        alignment="world" (default) does only that exact boolean comparison.
        alignment="icp" additionally tessellates both entire documents and reports
        `aligned_surface_deviation`, including the rigid 4x4 transform mapping B to A,
        registration fitness and sampled RMS/max deviation in mm. It does NOT change
        placement or the world-frame boolean volumes. ICP cannot determine scale,
        can be ambiguous for symmetric/incomplete shapes, and sampled/tessellated
        distances are approximate. Both documents must already be metric. ICP cannot
        select individual bodies; omit body_a/body_b or use world mode.
        method is "boolean" (exact) or "lines": measured along a fine grid of lines, because the
        boolean failed or lost volume, or the parts have over 1000 faces together. Those volumes
        and regions are estimates, usually within 0.1% of the volume. If neither can be trusted
        (sick imported geometry) the result degrades to volume/bbox agreement with degraded:true
        and match_pct:null rather than guessing.
        """
        try:
            if alignment not in ("world", "icp"):
                return _dumps({"ok": False, "error": "alignment must be 'world' or 'icp'"})
            if alignment == "icp" and (body_a or body_b):
                return _dumps({"ok": False, "error": "ICP compares complete documents; "
                               "omit body_a/body_b or use world alignment."})
            params: dict = {"doc_a": _doc(doc_a), "doc_b": _doc(doc_b)}
            if body_a:
                params["body_a"] = body_a
            if body_b:
                params["body_b"] = body_b
            res = cb.call("eval_compare", params)
            if alignment == "icp" and res.get("ok", True):
                from services.vision.deviation import (
                    _temporary_mesh_directory, _tessellate_document, compute_deviation,
                )

                with _temporary_mesh_directory() as directory:
                    query = _tessellate_document(params["doc_b"], f"{directory}/query.stl")
                    surface = compute_deviation(query, brep_doc_id=params["doc_a"],
                                                alignment="icp")
                if not surface.get("ok"):
                    return _dumps({"ok": False, "error": "aligned surface comparison failed",
                                   "details": surface, "world_comparison": res})
                surface["mesh_path"] = None  # the internal STL has been deleted
                surface["query_doc_id"] = params["doc_b"]
                res["aligned_surface_deviation"] = surface
            return _dumps({"ok": res.get("ok", True), **res})
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def convert_face_to_sketch(face: Union[str, dict], doc_id: Optional[str] = None,
                               sketch_name: Optional[str] = None,
                               associative: bool = True) -> str:
        """"Convert entities": trace a planar face's boundary wires into a NEW editable sketch
        ON that face — the manual reverse-engineering primitive (grab an imported body's face
        outline, then extrude/cut/revolve it yourself).

        face : the face to trace — a stable sid from describe_part/query_geometry (e.g.
               "Fdb31d2"), a side word ("top"), or a full plain-word query dict
               ({"of":"face","side":"top","pick":"largest"}). Must be PLANAR.
        doc_id : the document (default: current part).
        sketch_name : name for the new sketch feature (default "FaceSketch").
        associative : True (default) stores a persistent external reference on the sketch
               (params.external_refs) — the traced entities re-project on every rebuild when
               the source face moves/changes, keeping stable entity ids so constraints
               attached to them survive; if the face stops resolving the ref goes stale
               (last-good geometry kept, rebuild still succeeds, warning surfaced). False =
               legacy one-shot copy (entities baked, never updated).

        The sketch is created on the face's own plane (refs.plane = the face selector) with
        one entity per boundary edge — lines/arcs/circles/ellipses exactly, anything else
        (splines) as a sampled polyline with `approx: true`. Outer and inner (hole) loops are
        all included. Returns {ok, doc_id, sketch, entity_count, wires, approx, associative,
        external_refs:[{id, stale, entity_ids}]}.
        """
        try:
            d = _doc(doc_id)
            if isinstance(face, str):
                fs = face.strip()
                matches = _query_faces(d)
                rec = next((m for m in matches if m.get("sid") == fs), None)
                if rec is None:
                    q = {"of": "face", "side": fs}
                    got = cb.call("doc_query", {"doc_id": d, "query": q}).get("matches", [])
                    if not got:
                        return _dumps({"ok": False, "error": f"no face with sid or side "
                                       f"{fs!r} (call describe_part for current sids)"})
                    rec = got[0]
                wires_ref: dict = {"sid": rec.get("sid")}
            else:
                got = cb.call("doc_query", {"doc_id": d, "query": face}).get("matches", [])
                if not got:
                    return _dumps({"ok": False, "error": "face query matched nothing"})
                rec = got[0]
                wires_ref = {"sid": rec.get("sid")}
            fw = cb.call("doc_face_wires", {"doc_id": d, "face": wires_ref})
            ents = fw.get("entities", [])
            if not ents:
                return _dumps({"ok": False, "error": "face has no boundary wires"})
            if associative:
                # Empty sketch ON the face, then an associative Convert Entities of the
                # SAME face into it — face_wires and the projector share the face-centroid
                # frame convention, so the traced loop lands identically, but now with a
                # persistent external_ref that re-projects on every rebuild.
                ops = [
                    {"op": "add_feature", "feature": {
                        "type": "sketch", "name": sketch_name or "FaceSketch",
                        "params": {"entities": [], "constraints": []},
                        "refs": {"plane": rec}}},
                    {"op": "sketch_convert", "sketch": "$0",
                     "refs": [{"kind": "face", "selector": rec}],
                     "construction": False, "associative": True},
                ]
            else:
                ops = [{"op": "add_feature", "feature": {
                    "type": "sketch", "name": sketch_name or "FaceSketch",
                    "params": {"entities": ents, "constraints": []},
                    "refs": {"plane": rec}}}]
            r = cb.call("doc_apply_ops", {"doc_id": d, "ops": ops})
            ok, bad = _feature_ok(r)
            if not ok:
                return _dumps({"ok": False, "error": "sketch feature failed to build",
                               "failed_features": bad})
            sk = (r.get("id_map") or {}).get("$0")
            ext_refs = _external_refs_of(r, sk, []) if associative else []
            return _dumps({"ok": True, "doc_id": d, "sketch": sk,
                           "entity_count": len(ents),
                           "wires": [{"outer": w.get("outer"),
                                      "entities": len(w.get("entity_ids") or [])}
                                     for w in fw.get("wires", [])],
                           "approx": bool(fw.get("approx")),
                           "associative": associative, "external_refs": ext_refs,
                           "note": "entities are 2D in the face's plane frame; extrude/"
                                   "revolve the sketch's regions to build on this face"})
        except Exception as e:  # noqa: BLE001
            return _err(e)

    def _external_refs_of(resp: dict, sketch_fid: str, new_entity_ids: list) -> list:
        """Pull the external_refs rows created by THIS call out of a doc_apply_ops
        response tree: rows on `sketch_fid` whose entity_ids intersect the ids we just
        inserted (a sketch may already carry earlier refs)."""
        new_set = set(new_entity_ids or [])
        out: list = []
        for feat in ((resp.get("tree") or {}).get("features") or []):
            if not isinstance(feat, dict) or feat.get("id") != sketch_fid:
                continue
            xrs = ((feat.get("params") or {}).get("external_refs") or [])
            for xr in xrs:
                if not isinstance(xr, dict):
                    continue
                eids = xr.get("entity_ids") or []
                if not new_set or new_set.intersection(eids):
                    out.append({"id": xr.get("id"), "stale": bool(xr.get("stale")),
                                "entity_ids": eids})
        return out

    @mcp.tool()
    def project_into_sketch(sketch: str, refs: Union[list, dict, str],
                            doc_id: Optional[str] = None,
                            construction: bool = False,
                            associative: bool = True) -> str:
        """"Convert entities" INTO an existing sketch — SolidWorks-style edge/face projection that
        appends real (or construction) geometry to a sketch you are already working in.

        DISTINCT FROM convert_face_to_sketch, which creates an entirely NEW sketch on one planar
        face's own plane.  Use THIS tool when you have an open sketch and want to trace edges or
        faces from the surrounding solid into it — the way SolidWorks "Convert Entities" works.

        Behaviour:
          * Each projected entity is appended as a real sketch entity (lines/arcs/circles/
            ellipses; oblique circular edges become ellipses; near-perpendicular edges collapse to
            a point; unclassifiable curves fall back to a 24-seg polyline with approx:true).
          * Every new entity is immediately pinned with a whole-entity `fix` relation so it
            cannot drift during sketch solving; you can still constrain/dimension OTHER
            entities TO the converted geometry.
          * ASSOCIATIVE by default (associative=True): each ref is stored on the sketch as a
            persistent external reference (params.external_refs, id "x<N>"). On every rebuild
            the engine re-resolves the source selector and re-projects, updating the converted
            entities IN PLACE (stable entity ids — constraints attached to them survive). If
            the source stops resolving (owner feature deleted / geometry moved too far), the
            ref is marked stale: the last-good geometry is kept, the rebuild still succeeds,
            and the sketch's feature status / sketch_health carries a stale warning.
          * Pass associative=False for a legacy one-shot copy (no link stored; converted
            geometry never updates).

        construction : if True the projected entities are flagged construction (blue in the app);
                       they define references but are excluded from extruded regions.

        refs grammar (a single ref or a list of refs):
          Datum plane:  "front" | "top" | "right"
                        OR  {"datum": "front"}   — the plane's intersection with the sketch plane
                        becomes a line.
          Face:         "F<sid>"  (a face sid from describe_part, e.g. "Fdb31d2")
                        OR  a side word ("top"/"bottom"/"left"/"right"/"front"/"back") — resolved
                        via doc_query to the matching face sid
                        OR  {"kind": "face", "selector": {"sid": "Fdb31d2"}}
                        A face ref projects ALL its boundary wires (outer + hole loops).
          Edge:         "E<sid>"  (an edge sid from describe_part, e.g. "E4a7c9")
                        OR  {"kind": "edge", "selector": {"sid": "E4a7c9"}}
          Vertex:       "V<sid>" OR {"kind":"vertex","selector":{"sid":"V..."}}
                        -> a projected point.
          Pierce:       {"kind":"edge","selector":{"sid":"E..."},"mode":"pierce",
                         "near":[u,v]} -> the curve/plane crossing nearest near (optional).
                        A curve with no crossing fails, rather than projecting a fake point.
          Datum axis:   {"datum":"axis.x"|"axis.y"|"axis.z"} (or that string);
                        {"datum":"origin"} -> projected model origin.
          Other sketch: {"kind":"sketch_entity","sketch":"f1","entity":"e2"}.
        Use construction=True for references, then coincident/point_on/tangent/distance
        relations from your profile to the returned entity_ids; external fix pins are legitimate.

        Examples:
          project_into_sketch("s2", "front")
              -> projects the front datum plane intersection line into sketch s2
          project_into_sketch("s2", ["Fdb31d2", "E4a7c9"])
              -> projects a face's full wire loop + one edge into sketch s2
          project_into_sketch("s2", {"kind":"face","selector":{"sid":"Fdb31d2"}},
                              construction=True)
              -> appends construction geometry tracing the face's wires

        Returns {ok, doc_id, sketch, entity_ids, construction, associative,
                 external_refs:[{id, stale, entity_ids}]} (external_refs empty when
        associative=False; use sketch_health to re-check stale status later, and the
        sketch_break_external_ref doc-op to sever a link).
        entity_ids lists the ids of every appended entity in order (first is "$0", rest are
        "$0#1", "$0#2", … from the engine id_map).
        """
        try:
            d = _doc(doc_id)

            # ---- normalise to a list ----
            raw = refs if isinstance(refs, list) else [refs]
            norm_refs: list = []

            _DATUMS = {"front", "top", "right", "axis.x", "axis.y", "axis.z", "origin"}
            _SIDES = {"top", "bottom", "left", "right", "front", "back"}

            for ref in raw:
                # Already a well-formed dict — pass through unchanged
                if isinstance(ref, dict):
                    norm_refs.append(ref)
                    continue

                # String shorthand
                s = ref.strip()
                if s in _DATUMS:
                    # Datum plane takes priority over face-side words for front/top/right
                    norm_refs.append({"datum": s})
                elif s.startswith("F"):
                    # Face sid — verify it exists
                    got = cb.call("doc_query", {"doc_id": d,
                                                "query": {"of": "face"}}).get("matches", [])
                    match = next((m for m in got if m.get("sid") == s), None)
                    if match is None:
                        return _dumps({"ok": False, "error":
                                       f"no face with sid {s!r} (call describe_part for current "
                                       f"sids, or use a side word for the face-side lookup)"})
                    norm_refs.append({"kind": "face", "selector": match})
                elif s.startswith("E"):
                    # Edge sid — verify it exists
                    got = cb.call("doc_query", {"doc_id": d,
                                                "query": {"of": "edge"}}).get("matches", [])
                    match = next((m for m in got if m.get("sid") == s), None)
                    if match is None:
                        return _dumps({"ok": False, "error":
                                       f"no edge with sid {s!r} (call describe_part or "
                                       f"query_geometry to list edge sids)"})
                    norm_refs.append({"kind": "edge", "selector": match})
                elif s.startswith("V"):
                    got = cb.call("doc_query", {"doc_id": d,
                                                "query": {"of": "vertex"}}).get("matches", [])
                    match = next((m for m in got if m.get("sid") == s), None)
                    if match is None:
                        return _dumps({"ok": False, "error":
                                       f"no vertex with sid {s!r}; use query_geometry(of='vertex')"})
                    norm_refs.append({"kind": "vertex", "selector": match})
                elif s in _SIDES:
                    # Side word for a face — resolve via doc_query
                    got = cb.call("doc_query", {"doc_id": d,
                                                "query": {"of": "face", "side": s}
                                                }).get("matches", [])
                    if not got:
                        return _dumps({"ok": False, "error":
                                       f"no face with side {s!r} — check describe_part; for "
                                       f"datum planes use 'front'/'top'/'right' directly"})
                    norm_refs.append({"kind": "face", "selector": got[0]})
                else:
                    return _dumps({"ok": False, "error":
                                   f"unrecognised ref {s!r} — expected a datum plane/axis/origin, "
                                   f"face/edge/vertex sid, side word, or a ref dict "
                                   f"(including edge mode:'pierce' and kind:'sketch_entity')"})

            op = {"op": "sketch_convert", "sketch": sketch, "refs": norm_refs,
                  "construction": construction, "associative": associative}
            r = cb.call("doc_apply_ops", {"doc_id": d, "ops": [op]})
            ok, bad = _feature_ok(r)
            if not ok:
                return _dumps({"ok": False, "error": "sketch_convert op failed to build",
                               "failed_features": bad})

            # Collect entity ids: "$0" is the first; "$0#1", "$0#2", … are the rest
            id_map = r.get("id_map") or {}
            first = id_map.get("$0")
            entity_ids: list = []
            if first is not None:
                entity_ids.append(first)
                k = 1
                while True:
                    nxt = id_map.get(f"$0#{k}")
                    if nxt is None:
                        break
                    entity_ids.append(nxt)
                    k += 1

            ext_refs = _external_refs_of(r, sketch, entity_ids) if associative else []
            note = ("associative: converted geometry re-projects on every rebuild; a "
                    "non-resolving source marks the ref stale (see sketch_health)"
                    if associative else
                    "one-shot projection: converted geometry does NOT update if the "
                    "source model changes")
            return _dumps({"ok": True, "doc_id": d, "sketch": sketch,
                           "entity_ids": entity_ids, "construction": construction,
                           "associative": associative, "external_refs": ext_refs,
                           "note": note})
        except Exception as e:  # noqa: BLE001
            return _err(e)


# ---------------------------------------------------------------- photo-capture + photogrammetry entry path

_SESSIONS: dict = {}  # port -> CaptureSession; module-level, no global state leaks


def register_photo_recon_tools(mcp: FastMCP) -> None:
    """Photo capture session + photogrammetry entry path for reverse_engineer.

    DEFAULT OFF — the local HTTP listener only starts when start_capture_session is called
    with explicit params. Offline mode (reverse_engineer on a file) is completely unaffected.
    """

    @mcp.tool()
    def start_capture_session(
        port: int = 8742,
        scale_marker_mm: Optional[float] = None,
    ) -> str:
        """Start a local photo-capture server. Returns QR code URL + upload instructions.

        The phone scans the QR code and opens a guided upload page. Photos go into a
        temporary directory. Call stop_capture_session() when done to get the paths and
        optionally trigger reconstruction. The link stops working then, or after 30 minutes
        without use; photos already received are kept for stop_capture_session().

        scale_marker_mm: if you placed a known-size fiducial marker in the scene,
        specify its size in mm for automatic scale normalization.
        """
        try:
            # Lazy import so a missing qrcode/open3d can't break server startup
            from services.vision.capture_server import start_session

            if port in _SESSIONS:
                existing = _SESSIONS[port]
                if existing.closed:
                    return _dumps({
                        "ok": False,
                        "expired": True,
                        "reason": "the phone link expired after 30 minutes without use",
                        "hint": "call stop_capture_session to get the photos received so far, "
                                "then start a new capture",
                        "photo_count": len(existing.received),
                    })
                return _dumps({
                    "ok": False,
                    "reason": f"a capture session is already running on port {port}",
                    "hint": "call stop_capture_session first, or use a different port",
                    "upload_url": existing.upload_url,
                    "photo_count": len(existing.received),
                })

            session = start_session(port=port)
            port = session.port                       # resolved (port=0 -> ephemeral pick)
            # Store scale_marker_mm alongside the session
            session._scale_marker_mm = scale_marker_mm  # type: ignore[attr-defined]
            _SESSIONS[port] = session

            return _dumps({
                "ok": True,
                "port": port,
                "upload_url": session.upload_url,
                "qr": session.qr,
                "shot_names": session.shot_names,
                "scale_marker_mm": scale_marker_mm,
                "instructions": (
                    "Scan the QR code with your phone (or open the upload_url in a mobile browser). "
                    f"Upload one photo per guided angle ({len(session.shot_names)} angles). "
                    "When done, call stop_capture_session(port=" + str(port) + ") to "
                    "run reconstruction and get the mesh path for reverse_engineer()."
                ),
            })
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def stop_capture_session(
        port: int = 8742,
        run_reconstruction: bool = True,
    ) -> str:
        """Stop the capture session and optionally run photogrammetry reconstruction.

        Returns {ok, photo_count, reconstruction, mesh_path, next_steps}.
        Pass the returned mesh_path to reverse_engineer(source=<mesh_path>) to complete
        the round-trip from photos to an editable parametric feature tree.
        """
        try:
            from services.vision.capture_server import stop_session
            from services.vision import photogrammetry as _pg
            from services.vision import mesh_cleanup as _mc
            import os as _os
            import shutil as _shutil
            import tempfile

            session = _SESSIONS.pop(port, None)
            if session is None:
                return _dumps({
                    "ok": False,
                    "reason": f"no capture session is running on port {port}",
                    "hint": "call start_capture_session first",
                })

            photo_count = len(session.received)
            work_dir = session.work_dir
            stop_session(session)

            result: dict = {
                "ok": True,
                "photo_count": photo_count,
                "photos": session.received,
            }

            if not run_reconstruction or photo_count == 0:
                result["reconstruction"] = None
                result["mesh_path"] = None
                result["next_steps"] = (
                    ["capture more photos and try again"] if photo_count == 0
                    else ["pass the photo paths to your preferred photogrammetry tool "
                          "and then call reverse_engineer(source=<mesh_path>)"]
                )
                # Clean up work_dir only if we're not handing it off
                if work_dir is not None and photo_count == 0:
                    _shutil.rmtree(work_dir, ignore_errors=True)
                return _dumps(result)

            # Run photogrammetry reconstruction
            recon_dir = tempfile.mkdtemp(prefix="chudware_recon_")
            # The marker's own physical edge length. It is NOT a mm-per-reconstruction-unit
            # ratio and NOT the part's longest dimension, so it cannot be handed to
            # cleanup_mesh as either — recovering scale from it needs the marker triangulated
            # against the sparse model, which is what reveng_set_scale(method="aruco_mat")
            # does. reconstruct() only records it alongside the result.
            scale_marker_mm = getattr(session, "_scale_marker_mm", None)
            recon = _pg.reconstruct(
                image_dir=work_dir,
                out_dir=recon_dir,
                scale_mm=scale_marker_mm,
            )
            result["reconstruction"] = recon

            mesh_path = None
            if recon.get("ok") and recon.get("mesh_path"):
                raw_mesh = recon["mesh_path"]
                cleaned_path = _os.path.join(recon_dir, "cleaned_mesh.obj")
                cleanup = _mc.cleanup_mesh(
                    raw_mesh,
                    cleaned_path,
                    mm_per_unit=None,
                    target_longest_mm=None,
                )
                result["cleanup"] = cleanup
                if cleanup.get("ok"):
                    mesh_path = cleanup["mesh_path"]
                    if cleanup.get("notes"):
                        result["warnings"] = cleanup["notes"]
                else:
                    # Fallback to raw mesh if cleanup fails (e.g. open3d not installed)
                    mesh_path = raw_mesh
                    result["cleanup_skipped"] = cleanup.get("reason")

            result["mesh_path"] = mesh_path
            result["mesh_units"] = "reconstruction"
            result["scale_marker_mm"] = scale_marker_mm

            steps = []
            if mesh_path:
                steps.append(
                    "the mesh is in reconstruction units, NOT millimetres — start a reveng "
                    "session and call reveng_set_scale(method='aruco_mat') (or 'two_point' / "
                    "'known_dim') before using any dimension off it"
                )
                steps.append(
                    f"call reverse_engineer(source={mesh_path!r}) to convert the mesh "
                    "into an editable parametric feature tree"
                )
            else:
                steps.append(
                    "photogrammetry did not produce a mesh — check reconstruction.reason; "
                    "ensure MESHROOM_BIN or COLMAP_BIN is set"
                )
            result["next_steps"] = steps

            # Clean up photo work_dir now that mesh is written to recon_dir
            if work_dir is not None:
                _shutil.rmtree(work_dir, ignore_errors=True)

            return _dumps(result)
        except Exception as e:  # noqa: BLE001
            return _err(e)
