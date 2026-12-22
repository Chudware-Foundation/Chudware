"""What a study's selections and loads really are, computed from the model.

A solve answers the question the boundary conditions ask, not the one the caller meant, so
these helpers turn "face + pressure" into numbers and directions a reader can check: the
net force of a pressure on a curved face, the arrows that show it, and the warnings that
follow from a computed quantity (never from a guess about intent).

The solver's convention (core/sim/fea_run.cpp) is the one used here: positive pressure pushes
INTO the material, so a face element carries -p * area * outward normal. In a bore that is
radially outward from the axis, into the wall.
"""
from __future__ import annotations

import math
from typing import Optional

from .cad_common import _doc_mesh, _doc_topo_maps, _mesh_topo_index, cb

# Net force below this share of p*A is reported as balanced: the tessellation stores
# vertices as 32-bit floats, and a closed bore or sphere cancels only to that precision.
BALANCED_FRACTION = 1e-3
_MAX_RINGS = 3


def is_flat(match: dict) -> bool:
    """One outward normal describes the whole face (a curved match's `normal` is its axis)."""
    return match.get("surf") in (None, "plane") and bool(match.get("normal"))


def _dot(a, b) -> float:
    return sum(float(x) * float(y) for x, y in zip(a, b))


def face_triangles(doc_id: str, match: dict):
    """(n, 3, 3) world vertices of one face, wound outward, or None without a tessellation."""
    mesh = _doc_mesh(doc_id)
    topo = _doc_topo_maps(doc_id)["face_sid"].get(match.get("sid"))
    index = _mesh_topo_index(mesh)[0].get(topo) if mesh and topo else None
    if index is None:
        return None
    face = mesh["faces"][index]
    first = int(face["first_tri"])
    tris = mesh["pos"][mesh["idx"][first:first + int(face["tri_count"])]]
    return tris if len(tris) else None


def area_vector(tris) -> list:
    """Integral of the outward normal over the face. It depends only on the face's boundary,
    so a chordal tessellation gives it exactly (a half bore: diameter * length)."""
    import numpy as np
    v = 0.5 * np.cross(tris[:, 1] - tris[:, 0], tris[:, 2] - tris[:, 0]).sum(axis=0)
    return [float(c) for c in v]


def pressure_net(doc_id: str, matches: list, pressure: float) -> dict:
    """{area_mm2, net_n, balanced, unresolved} of one uniform pressure over its faces."""
    area, vec, unresolved = 0.0, [0.0, 0.0, 0.0], []
    for m in matches:
        try:
            a = float(m.get("area_or_len"))
        except (TypeError, ValueError):
            unresolved.append(str(m.get("sid") or "face"))
            continue
        area += a
        if is_flat(m):
            n = [float(c) for c in m["normal"]]
            size = math.sqrt(_dot(n, n)) or 1.0
            part = [a * c / size for c in n]
        else:
            tris = face_triangles(doc_id, m)
            if tris is None:
                unresolved.append(str(m.get("sid") or "face"))
                continue
            part = area_vector(tris)
        vec = [v - pressure * c for v, c in zip(vec, part)]
    total = abs(pressure) * area
    size = math.sqrt(_dot(vec, vec))
    balanced = not unresolved and size <= BALANCED_FRACTION * total
    return {"area_mm2": area, "net_n": [0.0, 0.0, 0.0] if balanced else vec,
            "balanced": balanced, "unresolved": unresolved}


def _ray_hits(tris, origins, dirs):
    """Distance along each ray to the first triangle, and which one; inf when it misses."""
    import numpy as np
    e1, e2 = tris[:, 1] - tris[:, 0], tris[:, 2] - tris[:, 0]
    dist, which = np.full(len(origins), np.inf), np.full(len(origins), -1)
    for i, (o, d) in enumerate(zip(origins, dirs)):
        q = np.cross(d, e2)
        det = (e1 * q).sum(axis=1)
        ok = np.abs(det) > 1e-14
        inv = np.where(ok, 1.0 / np.where(ok, det, 1.0), 0.0)
        s = o - tris[:, 0]
        u = (s * q).sum(axis=1) * inv
        r = np.cross(s, e1)
        v = (r @ d) * inv
        t = (e2 * r).sum(axis=1) * inv
        t = np.where(ok & (u >= -1e-9) & (v >= -1e-9) & (u + v <= 1 + 1e-9) & (t > 1e-6),
                     t, np.inf)
        k = int(np.argmin(t))
        if np.isfinite(t[k]):
            dist[i], which[i] = t[k], k
    return dist, which


def _round_samples(tris, normals, match: dict, toward_camera=None):
    """(points, normals, axis distance) in rings around a cylinder or cone, or None.

    In a hole the ring goes to the mouth that faces the camera: overlays are not hidden by the
    part, so a ring half way down would look as if it lay on the outside of it."""
    import numpy as np
    if match.get("surf") not in ("cylinder", "cone") or not match.get("axis_point"):
        return None
    axis = np.asarray(match["axis"], dtype=float)
    axis /= np.linalg.norm(axis)
    base = np.asarray(match["axis_point"], dtype=float)
    along = (tris.reshape(-1, 3) - base) @ axis
    lo, hi = float(along.min()), float(along.max())
    rel = tris.reshape(-1, 3) - base
    radius = float(np.linalg.norm(rel - np.outer(rel @ axis, axis), axis=1).max())
    if not (hi > lo and radius > 0):
        return None
    rings = max(1, min(_MAX_RINGS, int((hi - lo) / (2.5 * radius)) + 1))
    at = [(ring + 0.5) / rings for ring in range(rings)]
    mid = tris.mean(axis=1) - base
    inward = float((normals * (mid - np.outer(mid @ axis, axis))).sum()) < 0
    if inward and toward_camera is not None:
        depth = min(0.1, 0.05 * radius / (hi - lo))
        at = [1 - depth if float(np.dot(axis, toward_camera)) >= 0 else depth]
    u = np.cross(axis, [1.0, 0, 0] if abs(axis[0]) < 0.9 else [0, 1.0, 0])
    u /= np.linalg.norm(u)
    w = np.cross(axis, u)
    for around in (8, 32):  # a narrow sector needs a finer fan to be hit at all
        pts, nrm, rad = [], [], []
        for fraction in at:
            centre = base + axis * (lo + (hi - lo) * fraction)
            ang = 2 * math.pi * (np.arange(around) + 0.5) / around
            dirs = np.outer(np.cos(ang), u) + np.outer(np.sin(ang), w)
            dist, which = _ray_hits(tris, np.repeat(centre[None], around, axis=0), dirs)
            hit = np.flatnonzero(which >= 0)
            for i in hit[::max(1, math.ceil(len(hit) / 8))]:
                n, r = normals[which[i]], float(dist[i])
                if match["surf"] == "cylinder":  # the exact wall, not its chord
                    r = float(match.get("radius") or r)
                    n = dirs[i] * (1.0 if n @ dirs[i] > 0 else -1.0)
                pts.append(centre + dirs[i] * r)
                nrm.append(n)
                rad.append(r)
        if len(pts) >= 3:
            break
    return (np.asarray(pts), np.asarray(nrm), np.asarray(rad)) if pts else None


def _spread_samples(tris, normals, areas, count: int = 9):
    """Points far apart on any other curved face, starting from its largest facet."""
    import numpy as np
    pts = tris.mean(axis=1)
    chosen = [int(np.argmax(areas))]
    gap = np.linalg.norm(pts - pts[chosen[0]], axis=1)
    while len(chosen) < min(count, len(pts)):
        k = int(np.argmax(gap))
        if gap[k] <= 1e-9:
            break
        chosen.append(k)
        gap = np.minimum(gap, np.linalg.norm(pts - pts[k], axis=1))
    return pts[chosen], normals[chosen], np.full(len(chosen), np.inf)


def pressure_arrows(doc_id: str, match: dict, pressure: float, toward_camera=None) -> list:
    """Arrows over ONE curved face: [{"at": tip, "vec": unit push, "length": mm}].

    They lie on the open side of the face and stop short of the bore axis and of whatever
    the face looks at. Pressure ends ON the wall; suction starts there and points away.
    """
    import numpy as np
    tris = face_triangles(doc_id, match)
    if tris is None:
        return []
    tris = np.asarray(tris, dtype=float)
    cross = np.cross(tris[:, 1] - tris[:, 0], tris[:, 2] - tris[:, 0])
    size = np.linalg.norm(cross, axis=1)
    keep = size > 1e-12
    if not keep.any():
        return []
    tris, size = tris[keep], size[keep]
    normals = cross[keep] / size[:, None]
    pts, nrm, radius = (_round_samples(tris, normals, match, toward_camera)
                        or _spread_samples(tris, normals, size))
    mesh = _doc_mesh(doc_id)
    everything = np.asarray(mesh["pos"][mesh["idx"]], dtype=float)
    span = everything.reshape(-1, 3)
    diag = float(np.linalg.norm(span.max(axis=0) - span.min(axis=0)))
    gap, _ = _ray_hits(everything, pts + nrm * 1e-3 * diag, nrm)
    length = np.minimum(np.minimum(0.6 * radius, 0.45 * gap), 0.12 * diag)
    out = []
    for p, n, mm in zip(pts, nrm, length):
        push = -n if pressure > 0 else n
        out.append({"at": [float(c) for c in (p if pressure > 0 else p + n * mm)],
                    "vec": [float(c) for c in push], "length": float(mm)})
    return out


# ------------------------------------------------------------- selections and materials

#: Physical ceilings a real solid never passes, so a value above one is a unit slip:
#: (key, ceiling, the unit it was probably typed in, factor to divide by).
_UNIT_CEILINGS = (
    ("E_mpa", 1.3e6, "Pa", 1e6),               # diamond: 1.2e6 MPa
    ("yield_mpa", 2e4, "Pa", 1e6),
    ("ultimate_mpa", 2e4, "Pa", 1e6),
    ("endurance_mpa", 2e4, "Pa", 1e6),
    ("density_g_cm3", 23.0, "kg/m3", 1e3),     # osmium: 22.6 g/cm3
)


def check_material_units(material: dict) -> None:
    """Refuse a property no solid can have; the study would solve and answer nonsense."""
    for key, ceiling, unit, factor in _UNIT_CEILINGS:
        value = material.get(key)
        if isinstance(value, (int, float)) and value > ceiling:
            raise ValueError(
                f"material.{key}={value:g} is above any real solid (limit {ceiling:g}). It "
                f"looks like {unit}: pass {key}={value / factor:g}.")


def material_warning(material: dict) -> Optional[str]:
    """A dense solid softer than any metal, rock or glass: E was probably given in GPa."""
    e, rho = material.get("E_mpa"), material.get("density_g_cm3")
    if not (isinstance(e, (int, float)) and isinstance(rho, (int, float))):
        return None
    if rho < 2.5 or e >= 1000.0:
        return None
    return (f"material.E_mpa={e:g} with density {rho:g} g/cm3: solids this dense have "
            f"E above about 10000 MPa. If the value was in GPa pass E_mpa={e * 1000:g}; "
            "displacements and frequencies are wrong until then.")


def _leaves(faceset: dict) -> list:
    return faceset.get("facesets") or [faceset]


def _area(leaves: list) -> Optional[float]:
    areas = [f.get("cad_area_mm2") for f in leaves]
    return round(sum(areas), 3) if areas and all(areas) else None


def _face_key(leaf: dict) -> tuple:
    points = leaf.get("points") or [()]
    return (leaf.get("cad_area_mm2"), len(points), tuple(points[0]), tuple(points[-1]))


def _bearing(leaves: list, force: list) -> Optional[dict]:
    """A force across the axis of a whole cylinder, spread evenly all round by the solver.

    Real pin or shaft contact presses on one side only. For the usual cosine distribution
    over that half the peak is 4F/(pi d L), four times the uniform F/(pi d L) applied here.
    """
    groups: dict = {}
    for leaf in leaves:
        s = leaf.get("surface") or {}
        trim = s.get("cylinder_trim")
        if s.get("type") != "cylinder" or not trim:
            return None
        a = [float(c) for c in s["axis"]]
        o = [float(c) for c in s["origin"]]
        t = _dot(o, a)
        foot = tuple(round(x - t * y, 3) + 0.0 for x, y in zip(o, a))
        g = groups.setdefault((round(float(s["radius"]), 4), foot),
                              {"axis": a, "angle": 0.0, "length": 0.0})
        g["angle"] += 2 * float(trim["half_angle_rad"])
        g["length"] = max(g["length"], abs(trim["axial_mm"][1] - trim["axial_mm"][0]))
    if len(groups) != 1:
        return None
    (radius, _foot), g = next(iter(groups.items()))
    if g["angle"] < 2 * math.pi * 0.99:
        return None
    along = _dot(force, g["axis"])
    across = math.sqrt(max(0.0, _dot(force, force) - along * along))
    if across <= 1e-6 * math.sqrt(_dot(force, force)):
        return None
    d, length = 2 * radius, g["length"]
    return {"across_n": across, "d_mm": d, "length_mm": length,
            "uniform_mpa": across / (math.pi * d * length),
            "cosine_peak_mpa": 4 * across / (math.pi * d * length)}


def setup_check(doc_id: str, fixture_sets: list, load_specs: list) -> dict:
    """What the resolved selections cover and carry: {fixtures, loads, load_scale_n, warnings}.

    Everything in it is measured on the facesets the solver receives, so it reports the
    study that will run rather than the one that was described.
    """
    model = (cb.call("doc_query", {"doc_id": doc_id, "query": {"of": "face"}})
             or {}).get("matches") or []
    total = sum(float(m.get("area_or_len") or 0.0) for m in model)
    warnings: list = []
    rows: dict = {}
    for fs in fixture_sets:
        axes = fs.get("dofs")
        key = (fs.get("selector"), tuple(axes) if axes else None)
        rows.setdefault(key, []).extend(_leaves(fs))
    fixtures = [{"face": key[0], "faces": len(leaves), "area_mm2": _area(leaves),
                 "holds": "xyz" if key[1] is None else "".join("xyz"[a] for a in key[1])}
                for key, leaves in rows.items()]

    clamped = {_face_key(f): f for key, leaves in rows.items() if key[1] is None
               for f in leaves}
    held = _area(list(clamped.values()))
    if model and len(clamped) >= len(model):
        raise ValueError(
            f"the fixtures select all {len(model)} faces of the model, so nothing can move and "
            "the study has no answer. Check the face queries (query_geometry shows what each "
            "matches) and fix only the mounted faces.")
    if held and total and held > 0.5 * total:
        warnings.append(
            f"the fixtures hold {100 * held / total:.0f}% of the model's surface "
            f"({len(clamped)} of {len(model)} faces). Held faces cannot deform, so stress and "
            "displacement are too low if the real mount touches less.")

    loads, scale = [], 0.0
    for spec in load_specs:
        leaves = _leaves(spec["faces"])
        area = _area(leaves)
        row = {"face": spec["faces"].get("selector"), "faces": len(leaves), "area_mm2": area}
        if spec.get("type") == "pressure":
            row["pressure_mpa"] = spec["magnitude"]
            if area:
                row["pressure_times_area_n"] = round(abs(spec["magnitude"]) * area, 4)
                scale += abs(spec["magnitude"]) * area
        else:
            force = list(spec.get("vector") or [0.0, 0.0, 0.0])
            row["force_n"] = force
            scale += math.sqrt(_dot(force, force))
            # A load placed off the face is not spread evenly, so the pin figures do not apply.
            remote = {k: spec[k] for k in ("at", "moment") if spec.get(k)}
            row.update(remote)
            bearing = None if remote else _bearing(leaves, force)
            if bearing:
                row["bearing"] = {k: round(v, 4) for k, v in bearing.items()}
                warnings.append(
                    f"load on {row['face']}: {bearing['across_n']:.4g} N across the axis of a "
                    f"whole {bearing['d_mm']:.4g} mm cylinder is spread evenly all round "
                    f"({bearing['uniform_mpa']:.3g} MPa), so half of it pulls on the wall. A "
                    "real pin or shaft presses on one side with a peak near "
                    f"{bearing['cosine_peak_mpa']:.3g} MPa. Reactions and stress away from the "
                    "hole are right; stress at the hole is not. For that, load only the half "
                    "the pin touches, or model the pin and use run_fea_contact.")
        loads.append(row)
    return {"fixtures": fixtures, "loads": loads, "load_scale_n": round(scale, 6),
            "warnings": warnings}


def balance_note(check: Optional[dict], reactions: Optional[dict]) -> Optional[str]:
    """Explain equilibrium_error_pct when the loads cancel among themselves.

    The solver divides the residual by the NET applied force. For a pressurised bore that is
    rounding error over rounding error, and any percentage can come out of a perfect solve.
    """
    scale = (check or {}).get("load_scale_n") or 0.0
    if not scale or not isinstance(reactions, dict):
        return None
    applied, reaction = reactions.get("applied_force_n"), reactions.get("reaction_force_n")
    if not applied or not reaction or math.sqrt(_dot(applied, applied)) > 1e-6 * scale:
        return None
    left = [a + r for a, r in zip(applied, reaction)]
    share = 100 * math.sqrt(_dot(left, left)) / scale
    return (f"the loads balance among themselves (net about 0 of {scale:.4g} N applied), so "
            "reactions.equilibrium_error_pct divides rounding by rounding and means nothing "
            f"here. The unbalanced residual is {share:.2g}% of the applied load.")


def peak_note(hot_spots: list) -> Optional[str]:
    """Say when the reported peak lives in a few nodes the rest of the part does not support.

    Hot spots are nodal peaks at least one delivered element size apart, highest first. A step
    of 1.4 between two of them means every node farther than one element from the upper group
    is at least 1.4 times lower: the mesh does not resolve that peak, whatever caused it.
    """
    rows = [h for h in hot_spots or [] if h.get("included_in_summary", True)
            and isinstance(h.get("von_mises_mpa"), (int, float))]
    for i, (a, b) in enumerate(zip(rows, rows[1:]), 1):
        high, low = float(a["von_mises_mpa"]), float(b["von_mises_mpa"])
        if low > 0 and high >= 1.4 * low:
            at = ", ".join(f"{c:.4g}" for c in rows[0].get("location_mm") or [])
            return (f"the peak {float(rows[0]['von_mises_mpa']):.4g} MPa is confined to {i} "
                    f"spot(s) (first at [{at}] mm) no wider than about one element; the next "
                    f"highest stress anywhere else is {low:.4g} MPa. The mesh does not resolve "
                    "that peak: it can be a sharp edge, the edge of a load, or a distorted "
                    "element. Refine there or run run_fea_convergence before quoting it or "
                    "the factor of safety; fea_probe samples the stress beside it.")
    return None
