"""Siemens NX feature hints for Recon feature recognition (chudware.nx_hints/1).

The native NX reader (extern/sldprt/chudware_nx.js) writes, beside the exact STEP of a part,
what NX itself recorded about it: the type of every NX feature in the part (EXTRUDE, SIMPLE
HOLE, CHAMFER, ...), every face's surface and the NX feature tags that made it, and NX's chamfer
groups with their two setback distances. Chudware decodes no NX feature parameters, so the tree
is still recognized from the solid; the hints

  * seed chamfers the geometric pass misses (non-45-degree bridges, bevels next to curved or
    non-axis-aligned faces) with NX's exact distance, and correct the length of those it finds;
  * name the rebuilt features after the NX feature types the part holds ("Simple Hole 1",
    "Chamfer 1", "Extrude 1"), so the tree reads like the NX part navigator.

Faces are matched to the reference document's face cards by their surface: the hints and the
cards describe the same exact B-rep (the STEP was written from it), in the same millimetre frame.
"""
from __future__ import annotations

import json
import math
from typing import Optional

FORMAT = "chudware.nx_hints/1"

# Recon role -> the NX feature types that author it, most specific first.
_NX_TYPES = {
    "base_extrude": ("EXTRUDE", "BLOCK", "PF_BLOCK", "BOSS", "Base Tab"),
    "base_revolve": ("REVOLVED", "REVOLVE", "CYLINDER", "BOSS"),
    "shell": ("SHELL",),
    "pocket": ("RECT_POCKET", "POCKET", "EXTRUDE"),
    "opening": ("EXTRUDE", "RECT_POCKET", "POCKET"),
    "hole": ("SIMPLE HOLE", "CBORE_HOLE", "CSUNK_HOLE", "HOLE PACKAGE", "CYLINDER"),
    "pattern": ("Pattern Feature", "INSTANCE", "CIRCULAR_ISET", "LINEAR_ISET"),
    "fillet": ("BLEND",),
    "chamfer": ("CHAMFER",),
}


def load(path: Optional[str]) -> Optional[dict]:
    """The hints file the NX reader wrote, or None when there is none or it is not readable."""
    if not path:
        return None
    try:
        with open(path, encoding="utf-8") as fh:
            h = json.load(fh)
    except (OSError, ValueError):
        return None
    return h if isinstance(h, dict) and h.get("format") == FORMAT else None


def _v(rec: dict, key: str):
    v = rec.get(key)
    if isinstance(v, dict):
        v = [v.get("x"), v.get("y"), v.get("z")]
    if not isinstance(v, (list, tuple)) or len(v) != 3:
        return None
    try:
        return tuple(float(x) for x in v)
    except (TypeError, ValueError):
        return None


def _dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def _norm(a):
    return math.sqrt(_dot(a, a))


def _unit(a):
    n = _norm(a)
    return (a[0] / n, a[1] / n, a[2] / n) if n > 1e-12 else a


def _same_surface(card: dict, h: dict, tol: float = 0.01) -> bool:
    """Whether a doc_query face card lies on the hint face's surface (tol in mm)."""
    surf = card.get("surf")
    if surf != h.get("surf"):
        return False
    c = _v(card, "centroid")
    if surf == "plane":
        n, p, hn = _v(card, "normal"), _v(h, "point"), _v(h, "normal")
        return (n is not None and p is not None and hn is not None and c is not None
                and abs(abs(_dot(_unit(n), _unit(hn))) - 1.0) < 1e-5
                and abs(_dot(_sub(c, p), _unit(hn))) < tol)
    if surf in ("cylinder", "cone"):
        ax, p, hax = _v(card, "axis"), _v(h, "point"), _v(h, "axis")
        r = card.get("radius")
        if ax is None or p is None or hax is None or c is None or (r is None and surf == "cylinder"):
            return False
        if abs(abs(_dot(_unit(ax), _unit(hax))) - 1.0) > 1e-5:
            return False
        # the two axis lines coincide (a cone's card radius is not its hint's reference radius)
        ca = _v(card, "axis_point")
        if ca is None or _norm(_cross(_sub(ca, p), _unit(hax))) > tol:
            return False
        return surf == "cone" or abs(float(r) - float(h.get("radius") or 0.0)) < tol
    if surf == "sphere":
        return abs(float(card.get("radius") or 0.0) - float(h.get("radius") or 0.0)) < tol
    if surf == "torus":
        return (abs(float(card.get("major_radius") or 0.0) - float(h.get("major_radius") or 0.0)) < tol
                and abs(float(card.get("minor_radius") or 0.0) - float(h.get("minor_radius") or 0.0)) < tol)
    return False


def face_map(cards: list, hints: dict) -> dict:
    """sid -> index into hints["faces"] for every face card whose surface one hint face holds;
    among several (coplanar faces, split cylinders) the one whose vertex mean is nearest."""
    faces = hints.get("faces") or []
    out = {}
    for card in cards:
        sid, c = card.get("sid"), _v(card, "centroid")
        if not sid or c is None:
            continue
        best, best_d = None, math.inf
        for k, h in enumerate(faces):
            if not _same_surface(card, h):
                continue
            vm = _v(h, "vertex_mean")
            d = _norm(_sub(c, vm)) if vm is not None else 0.0
            if d < best_d:
                best, best_d = k, d
        if best is not None:
            out[sid] = best
    return out


def _edge_point(hints: dict, ch: dict) -> Optional[tuple]:
    """The point of the sharp edge the chamfer replaced nearest its face: the intersection line of
    the two side planes, closest to the chamfer face's vertex mean."""
    faces = hints.get("faces") or []
    try:
        a, b, f = (faces[k] for k in (ch["sides"][0], ch["sides"][1], ch["face"]))
    except (IndexError, KeyError, TypeError):
        return None
    if a.get("surf") != "plane" or b.get("surf") != "plane":
        return None
    n1, n2, p1, p2, c = (_v(a, "normal"), _v(b, "normal"), _v(a, "point"), _v(b, "point"),
                         _v(f, "vertex_mean"))
    if None in (n1, n2, p1, p2, c):
        return None
    n1, n2 = _unit(n1), _unit(n2)
    d = _cross(n1, n2)
    if _norm(d) < 1e-6:
        return None
    # point x on both planes nearest c: minimize |x-c| s.t. n1.x = n1.p1, n2.x = n2.p2
    h1, h2 = _dot(n1, p1) - _dot(n1, c), _dot(n2, p2) - _dot(n2, c)
    g = _dot(n1, n2)
    det = 1.0 - g * g
    l1, l2 = (h1 - g * h2) / det, (h2 - g * h1) / det
    return tuple(c[i] + l1 * n1[i] + l2 * n2[i] for i in range(3))


def seed_chamfers(plan: dict, cards: list, hints: dict, fmap: dict) -> list:
    """Bring Recon's chamfer candidates in line with NX's chamfers: a candidate on an NX chamfer
    face takes NX's distance; an NX chamfer the geometric pass missed is added. Returns notes."""
    notes = []
    by_face = {}
    for sid, k in fmap.items():
        by_face.setdefault(k, []).append(sid)
    cand_by_sid = {c["sids"][0]: c for c in plan.get("chamfer_candidates") or [] if c.get("sids")}
    seeded = corrected = asym = 0
    for ch in hints.get("chamfers") or []:
        dist = ch.get("distances_mm") or []
        if len(dist) != 2:
            continue
        sids = by_face.get(ch.get("face")) or []
        if not sids:
            continue
        if abs(float(dist[0]) - float(dist[1])) > 1e-6:
            asym += 1  # which distance runs along which side is not recorded: left to recognition
            continue
        length = round(float(dist[0]), 6)
        hit = next((cand_by_sid[s] for s in sids if s in cand_by_sid), None)
        if hit is not None:
            if hit.get("length") is None or abs(float(hit["length"]) - length) > 1e-4:
                hit["length"] = length
                corrected += 1
            hit["nx"] = "CHAMFER"
            continue
        near = _edge_point(hints, ch)
        if near is None:
            continue
        plan.setdefault("chamfer_candidates", []).append({
            "kind": "chamfer", "sids": [sids[0]], "length": length,
            "near": [round(x, 4) for x in near], "nx": "CHAMFER"})
        for s in sids:
            plan["claimed"][s] = "chamfer_candidate"
        seeded += 1
    plan["unclaimed"] = [u for u in plan.get("unclaimed") or [] if u.get("sid") not in plan["claimed"]]
    if seeded or corrected:
        notes.append(f"NX chamfer data: {seeded} chamfer(s) added and {corrected} length(s) "
                     "set from NX's own setback distances")
    if asym:
        notes.append(f"{asym} NX chamfer(s) have unequal distances: recognized from the geometry "
                     "alone")
    return notes


def _title(nx_type: str) -> str:
    return " ".join(w.capitalize() for w in nx_type.replace("_", " ").split())


def renames(applied: list, hints: dict) -> list:
    """`rename` ops giving each rebuilt feature the name of the NX feature type that authors its
    role in this part ("Simple Hole 2"), numbered per type in tree order. Features whose role the
    part holds no NX feature type for keep their Recon names."""
    present = set(hints.get("feature_types") or [])
    count: dict = {}
    ops = []
    for f in applied:
        role, ftype = f.get("role"), f.get("type")
        key = {"base": "base_revolve" if ftype == "revolve" else "base_extrude",
               "dressup": ftype}.get(role, role)
        nx_type = next((t for t in _NX_TYPES.get(key, ()) if t in present), None)
        if not nx_type or not f.get("id"):
            continue
        name = _title(nx_type)
        count[name] = count.get(name, 0) + 1
        new = f"{name} {count[name]}"
        ops.append({"op": "rename", "id": f["id"], "name": new})
        f["name"], f["nx_feature"] = new, nx_type
    return ops
