"""Point sampling of actual FEA VTU fields and surface attribution of hot spots."""
from __future__ import annotations

import math
from typing import Optional

from .cad_common import _doc, _dumps, _err, cb, resolve_agent_path
from services.sim import result_version


def probe_vtu(path: str, point_mm: list) -> dict:
    """Interpolate point-data at a world-coordinate point inside the solved mesh."""
    return probe_vtu_points(path, [point_mm])[0]


def probe_vtu_points(path: str, points_mm: list) -> list:
    """probe_vtu for several points; the file, seconds to parse, is read once."""
    import pyvista as pv
    import numpy as np

    points = []
    for point_mm in points_mm:
        if not isinstance(point_mm, (list, tuple)) or len(point_mm) != 3:
            raise ValueError("point_mm must contain three finite coordinates in mm")
        point = [float(x) for x in point_mm]
        if not all(math.isfinite(x) for x in point):
            raise ValueError("point_mm must contain three finite coordinates in mm")
        points.append(point)
    path = resolve_agent_path(path, "vtu_path")
    if not path.lower().endswith(".vtu"):
        raise ValueError("vtu_path must name a VTU field written by the solver")
    mesh = pv.read(path)
    sampled = pv.PolyData(np.asarray(points, dtype=float)).sample(mesh)
    valid = sampled.point_data.get("vtkValidPointMask", [0] * len(points))
    for point, inside in zip(points, valid):
        if not inside:
            raise ValueError(f"point_mm {point} is outside the VTU mesh; no field value can be "
                             "interpolated")
    names = [(source, name) for source, name in (("von_mises", "von_mises_mpa"),
                                                 ("factor_of_safety", "factor_of_safety"),
                                                 ("displacement", "displacement_mm"))
             if source in mesh.point_data]
    if not names:
        raise ValueError("VTU contains none of the supported FEA point fields")
    return [{"ok": True, "vtu_path": path, "point_mm": point,
             "fields": {name: np.asarray(sampled.point_data[source][i]).tolist()
                        for source, name in names},
             "method": "element interpolation of VTU point data",
             "note": "A sampled FoS may be solver-capped at 15; stress can be mesh-sensitive."}
            for i, point in enumerate(points)]


def attribute_hot_spots(doc_id: str, spots: list, radius_mm: float) -> tuple:
    """Join nearest display triangle to a CAD face; report distance and approximation."""
    import numpy as np
    import pyvista as pv
    from .print_tools import load_doc
    from .dfm_common import DfmContext
    from .cad_common import _doc_mesh, _face_attribution

    mesh, _, _ = load_doc(doc_id)
    faces = np.column_stack((np.full(len(mesh.triangles), 3), mesh.triangles)).ravel()
    surface = pv.PolyData(mesh.vertices, faces)
    attribution = _face_attribution(doc_id)
    owners = {f.get("sid"): owner for f, owner in
              zip(attribution["faces"], attribution["owner"]) if f.get("sid")}
    context = DfmContext(doc_id, "", {}, [0, 0, 1], "default")
    try:
        edge_data = context.edge_analysis(kinds=("concave",))
    except Exception as exc:  # Preserve the independent tessellation attribution.
        edge_data = {"edges": [], "concave_blends": [], "error": str(exc)}
    edges = edge_data["edges"]
    raw_mesh = _doc_mesh(doc_id) or {}
    polylines = {(edge.get("body"), edge.get("edge_id")): np.asarray(edge.get("pts"))
                 for edge in raw_mesh.get("edges", [])}
    measured = []
    for edge in edges:
        polyline = polylines.get((edge.get("body"), edge.get("topo")))
        if (polyline is not None and polyline.ndim == 2 and len(polyline) >= 2
                and np.isfinite(polyline).all() and np.any(np.diff(polyline, axis=0))):
            measured.append((edge, polyline))
    complete = (not edge_data.get("error") and not edge_data.get("truncated")
                and len(measured) == len(edges))
    tolerance = max(radius_mm * 0.1, 1e-5)
    for spot in spots:
        cell, closest = surface.find_closest_cell(spot["location_mm"], return_closest_point=True)
        distance = float(np.linalg.norm(np.asarray(spot["location_mm"]) - closest))
        face_index = int(mesh.tri_face[cell])
        spot["nearest_surface_distance_mm"] = distance
        # Interior maxima are not claimed to lie on a CAD face.
        if face_index >= 0 and distance <= max(radius_mm * 0.1, 1e-5):
            face = mesh.faces[face_index]
            spot["face_sid"] = face.sid
            spot["owner_feature"] = owners.get(face.sid) or face.owner_feature
            spot["face_attribution"] = "nearest display triangle (tessellation approximation)"
        p = np.asarray(spot["location_mm"])
        distances = []
        for edge, polyline in measured:
            start, delta = polyline[:-1], polyline[1:] - polyline[:-1]
            length2 = np.einsum("ij,ij->i", delta, delta)
            valid = length2 > 0
            if not valid.any():
                continue
            start, delta, length2 = start[valid], delta[valid], length2[valid]
            t = np.clip(np.einsum("ij,ij->i", p - start, delta) / length2, 0, 1)
            distance = float(np.min(np.linalg.norm(p - (start + t[:, None] * delta), axis=1)))
            distances.append((distance, edge))
        if distances:
            distance, edge = min(distances, key=lambda item: item[0])
            spot["nearest_sharp_edge_distance_mm"] = distance
            spot["sharp_edge_tolerance_mm"] = tolerance
            if distance <= tolerance:
                spot["at_sharp_edge"] = True
                spot["sharp_edge_sid"] = edge.get("sid")
                spot["sharp_edge_warning"] = ("Peak is within the stated tolerance of a "
                    "tessellated concave sharp edge; assess refinement and fixture singularity.")
            else:
                spot["at_sharp_edge"] = False if complete else None
        else:
            spot["at_sharp_edge"] = False if complete and not edges else None
        if spot["at_sharp_edge"] is None:
            spot["sharp_edge_assessment_reason"] = "Concave-edge tessellation was unavailable or incomplete."
    return spots, edge_data


def _vtu_for_study(doc_id: Optional[str], study: Optional[str], vtu_path: Optional[str]):
    if study is not None and vtu_path is not None:
        raise ValueError("Pass study or vtu_path, not both.")
    if vtu_path is not None:
        return doc_id, vtu_path, None
    doc_id = _doc(doc_id)
    rows = (cb.call("sim_study_list", {"doc_id": doc_id}) or {}).get("studies") or []
    if study is not None:
        rows = [row for row in rows if row.get("id") == study or row.get("name") == study]
        if len(rows) != 1:
            raise ValueError("study must identify exactly one stored study by id or name.")
    else:
        rows = [row for row in rows if row.get("vtu_path")]
        rows = rows[-1:]
    if not rows or not rows[0].get("vtu_path"):
        raise ValueError("No VTU is stored for that study. Re-run FEA with vtu_path=... .")
    return doc_id, rows[0]["vtu_path"], rows[0]


def _name_study(result: dict, stored: Optional[dict]) -> None:
    """Say which saved study the values are from, and whether an earlier solver made them."""
    if stored is None:
        return
    if stored.get("id") is not None:
        result["study_id"] = stored["id"]
    if result_version.is_old(stored):
        result["warnings"] = [result_version.OLD_RESULT, *(result.get("warnings") or [])]


def _point3(value, label):
    if not isinstance(value, (list, tuple)) or len(value) != 3:
        raise ValueError(f"{label} must contain three finite coordinates in mm.")
    result = [float(x) for x in value]
    if not all(math.isfinite(x) for x in result):
        raise ValueError(f"{label} must contain three finite coordinates in mm.")
    return result


def probe_region(path: str, *, region: Optional[dict] = None,
                 doc_id: Optional[str] = None, face_sid: Optional[str] = None,
                 surface_tolerance_mm: float = 0.1) -> dict:
    """Reduce real VTU nodal fields over a box/sphere or a tessellated CAD face."""
    import numpy as np
    import pyvista as pv
    path = resolve_agent_path(path, "vtu_path")
    if not path.lower().endswith(".vtu"):
        raise ValueError("vtu_path must name a VTU field written by the solver")
    mesh = pv.read(path)
    points = np.asarray(mesh.points)
    if region is not None:
        if not isinstance(region, dict):
            raise ValueError("region must be a box {min_mm,max_mm} or sphere {center_mm,radius_mm}.")
        if set(region) == {"min_mm", "max_mm"}:
            lo, hi = _point3(region["min_mm"], "region.min_mm"), _point3(region["max_mm"], "region.max_mm")
            if any(a > b for a, b in zip(lo, hi)):
                raise ValueError("region.min_mm must not exceed region.max_mm.")
            selected = np.flatnonzero(np.all((points >= lo) & (points <= hi), axis=1))
        elif set(region) == {"center_mm", "radius_mm"}:
            center = _point3(region["center_mm"], "region.center_mm")
            radius = float(region["radius_mm"])
            if not math.isfinite(radius) or radius <= 0:
                raise ValueError("region.radius_mm must be finite and positive.")
            selected = np.flatnonzero(np.linalg.norm(points - center, axis=1) <= radius)
        else:
            raise ValueError("region must contain exactly min_mm/max_mm or center_mm/radius_mm.")
        method = "VTU nodes inside requested region"
    else:
        from .print_tools import load_doc
        tolerance = float(surface_tolerance_mm)
        if not math.isfinite(tolerance) or tolerance <= 0:
            raise ValueError("surface_tolerance_mm must be finite and positive.")
        doc_id = _doc(doc_id)
        cad, _, _ = load_doc(doc_id)
        ids = [i for i, f in enumerate(cad.faces) if f.sid == face_sid]
        if not ids:
            raise ValueError("face_sid does not identify a tessellated face in the current document.")
        tris = cad.triangles[np.isin(cad.tri_face, ids)]
        if not len(tris):
            raise ValueError("face_sid has no display triangles.")
        def surface(triangles):
            cells = np.column_stack((np.full(len(triangles), 3), triangles)).ravel()
            return pv.PolyData(cad.vertices, cells)
        target, whole = surface(tris), surface(cad.triangles)
        selected = []
        for i, p in enumerate(points):
            _, near = target.find_closest_cell(p, return_closest_point=True)
            dist = float(np.linalg.norm(p - near))
            if dist > tolerance:
                continue
            _, closest = whole.find_closest_cell(p, return_closest_point=True)
            if dist <= float(np.linalg.norm(p - closest)) + 1e-7:
                selected.append(i)
        selected = np.asarray(selected, dtype=int)
        method = ("VTU nodes near the current document's tessellated face; "
                  "ties at shared edges are included, not an exact CAD projection")
    if not len(selected):
        raise ValueError("No VTU nodes matched the requested region/face; adjust the region or "
                         "surface_tolerance_mm, and ensure the VTU matches the current geometry.")
    fields = {}
    for source, name in (("von_mises", "von_mises_mpa"), ("factor_of_safety", "factor_of_safety"),
                         ("displacement", "displacement_mm")):
        if source not in mesh.point_data:
            continue
        values = np.asarray(mesh.point_data[source])[selected]
        if source == "displacement" and values.ndim == 2:
            values = np.linalg.norm(values, axis=1)
            name = "displacement_magnitude_mm"
        elif values.ndim == 2 and values.shape[1] == 1:
            values = values[:, 0]
        valid = np.isfinite(values)
        if not valid.any():
            continue
        indices = selected[valid]
        vals = values[valid]
        imax, imin = int(np.argmax(vals)), int(np.argmin(vals))
        fields[name] = {"min": float(vals[imin]), "max": float(vals[imax]),
                        "max_location_mm": points[indices[imax]].tolist()}
    if not fields:
        raise ValueError("VTU contains no finite supported FEA point fields in this selection.")
    return {"ok": True, "vtu_path": path, "face_sid": face_sid, "region": region,
            "n_nodes": len(selected), "fields": fields, "method": method,
            "note": "Nodal extrema are mesh-dependent, not continuous face maxima; FoS may be capped at 15."}


# ── Stress linearization (ASME VIII-2 Annex 5-A) and Part 5 elastic checks ───────

_SCL_CATEGORIES = ("general_primary", "local_primary", "primary_plus_secondary")


def _von_mises(t) -> float:
    import numpy as np
    d = t - np.trace(t) / 3.0 * np.eye(3)
    return float(math.sqrt(1.5 * float(np.sum(d * d))))


def linearize_vtu(path: str, start_mm: list, end_mm: list, *, n_points: int = 41,
                  allowable_mpa: Optional[float] = None, yield_mpa: Optional[float] = None,
                  category: str = "general_primary") -> dict:
    """Linearize the solver's stress tensor along a stress classification line.

    VIII-2 Annex 5-A: membrane = through-wall mean of each component; bending =
    6/t² ∫ σ (t/2 − x) dx for the components tangent to the wall only (the
    component normal to the section and the transverse shears carry no bending);
    peak = total − (membrane + bending). Equivalent stresses are von Mises
    (VIII-2 5.2.2). With allowable_mpa (S at temperature) the Part 5 limits for
    ``category`` are applied.
    """
    import numpy as np
    import pyvista as pv

    a = np.asarray(_point3(start_mm, "start_mm"))
    b = np.asarray(_point3(end_mm, "end_mm"))
    t = float(np.linalg.norm(b - a))
    if not t > 0:
        raise ValueError("start_mm and end_mm must be distinct: the SCL spans the wall.")
    n_points = int(n_points)
    if not 11 <= n_points <= 401:
        raise ValueError("n_points must be between 11 and 401.")
    if category not in _SCL_CATEGORIES:
        raise ValueError(f"category must be one of {list(_SCL_CATEGORIES)}.")
    for value, label in ((allowable_mpa, "allowable_mpa"), (yield_mpa, "yield_mpa")):
        if value is not None and not (isinstance(value, (int, float)) and math.isfinite(value)
                                      and value > 0):
            raise ValueError(f"{label} must be a positive number in MPa.")
    path = resolve_agent_path(path, "vtu_path")
    if not path.lower().endswith(".vtu"):
        raise ValueError("vtu_path must name a VTU field written by the solver")
    mesh = pv.read(path)
    if "stress" not in mesh.point_data or np.asarray(mesh.point_data["stress"]).shape[1:] != (6,):
        raise ValueError("this VTU has no 6-component 'stress' tensor field; re-run the static "
                         "FEA with vtu_path=... on the current engine.")
    n = (b - a) / t
    # The end points sit on the wall surfaces, where a point query can fall a rounding
    # error outside the mesh; pull them in by a part-per-million of the wall.
    eps = 1e-6 * t
    xs = np.linspace(0.0, t, n_points)
    pts = a + np.outer(np.clip(xs, eps, t - eps), n)
    sampled = pv.PolyData(pts).sample(mesh)
    valid = np.asarray(sampled.point_data["vtkValidPointMask"]).astype(bool)
    if not valid.all():
        bad = xs[~valid]
        raise ValueError(f"{int((~valid).sum())} of {n_points} SCL points fall outside the mesh "
                         f"(first at {bad[0]:.3f} mm from start_mm); the line must lie wholly in "
                         "the solid wall.")
    v = np.asarray(sampled.point_data["stress"], dtype=float)
    tens = np.zeros((n_points, 3, 3))
    for k, (i, j) in enumerate(((0, 0), (1, 1), (2, 2), (0, 1), (1, 2), (0, 2))):
        tens[:, i, j] = v[:, k]
        tens[:, j, i] = v[:, k]
    mem = np.trapezoid(tens, xs, axis=0) / t
    # The moment integrand σ·(t/2 − x) is quadratic on each piecewise-linear segment:
    # Simpson's rule with the interpolated midpoint integrates it exactly.
    h = np.diff(xs)[:, None, None]
    w = (t / 2.0 - xs)[:, None, None]
    wm = (t / 2.0 - (xs[:-1] + xs[1:]) / 2.0)[:, None, None]
    sm = (tens[:-1] + tens[1:]) / 2.0
    moment = np.sum(h / 6.0 * (tens[:-1] * w[:-1] + 4.0 * sm * wm + tens[1:] * w[1:]), axis=0)
    bend = 6.0 / t ** 2 * moment
    # Local frame: n through the wall, t1/t2 tangent. Bending keeps only t1/t2 terms.
    helper = np.eye(3)[int(np.argmin(np.abs(n)))]
    t1 = np.cross(n, helper)
    t1 /= np.linalg.norm(t1)
    t2 = np.cross(n, t1)
    rot = np.vstack((n, t1, t2))
    bl = rot @ bend @ rot.T
    bl[0, :] = 0.0
    bl[:, 0] = 0.0
    bend = rot.T @ bl @ rot

    # Is the SCL actually a through-wall line? Just past each end should be outside.
    beyond = pv.PolyData(np.vstack((a - 0.05 * t * n, b + 0.05 * t * n))).sample(mesh)
    outside = ~np.asarray(beyond.point_data["vtkValidPointMask"]).astype(bool)
    warnings = []
    if not outside.all():
        warnings.append("an SCL end is not on a free surface (the mesh continues past it); a "
                        "classification line should span the full wall thickness.")
    pm = _von_mises(mem)
    pmb_start, pmb_end = _von_mises(mem + bend), _von_mises(mem - bend)
    total_start, total_end = _von_mises(tens[0]), _von_mises(tens[-1])
    peak_start, peak_end = (_von_mises(tens[0] - mem - bend), _von_mises(tens[-1] - mem + bend))
    rnd = lambda x: round(float(x), 3)  # noqa: E731
    local = lambda m: (rot @ m @ rot.T)  # noqa: E731
    lm, lb = local(mem), local(bend)
    out = {
        "ok": True, "vtu_path": path, "start_mm": a.tolist(), "end_mm": b.tolist(),
        "thickness_mm": rnd(t), "n_points": n_points,
        "method": "ASME VIII-2 Annex 5-A stress linearization of the node-averaged stress "
                  "tensor (exact for the piecewise-linear samples); equivalent stress = von Mises",
        "membrane": {"equivalent_mpa": rnd(pm),
                     "local_mpa": {"normal": rnd(lm[0, 0]), "t1": rnd(lm[1, 1]),
                                   "t2": rnd(lm[2, 2]), "t1_t2_shear": rnd(lm[1, 2])}},
        "bending": {"local_mpa_at_start": {"t1": rnd(lb[1, 1]), "t2": rnd(lb[2, 2]),
                                           "t1_t2_shear": rnd(lb[1, 2])}},
        "membrane_plus_bending": {"equivalent_mpa_start": rnd(pmb_start),
                                  "equivalent_mpa_end": rnd(pmb_end),
                                  "equivalent_mpa": rnd(max(pmb_start, pmb_end))},
        "total": {"equivalent_mpa_start": rnd(total_start), "equivalent_mpa_end": rnd(total_end)},
        "peak": {"equivalent_mpa_start": rnd(peak_start), "equivalent_mpa_end": rnd(peak_end)},
        "local_frame": {"normal": n.tolist(), "t1": t1.tolist(), "t2": t2.tolist()},
        "category": category,
    }
    if allowable_mpa is not None:
        s = float(allowable_mpa)
        pmb = max(pmb_start, pmb_end)
        checks = []
        if category == "general_primary":
            checks.append({"check": "Pm <= S", "value_mpa": rnd(pm), "limit_mpa": rnd(s)})
            checks.append({"check": "Pm + Pb <= 1.5S", "value_mpa": rnd(pmb), "limit_mpa": rnd(1.5 * s)})
        elif category == "local_primary":
            checks.append({"check": "PL <= 1.5S", "value_mpa": rnd(pm), "limit_mpa": rnd(1.5 * s)})
            checks.append({"check": "PL + Pb <= 1.5S", "value_mpa": rnd(pmb), "limit_mpa": rnd(1.5 * s)})
        else:
            sps = 3.0 * s if yield_mpa is None else max(3.0 * s, 2.0 * float(yield_mpa))
            checks.append({"check": "PL + Pb + Q <= SPS", "value_mpa": rnd(pmb), "limit_mpa": rnd(sps),
                           "sps_basis": "3S" if yield_mpa is None or sps == 3.0 * s else
                           "2Sy (VIII-2 5.5.6.1; use 3S instead when Sy/Su > 0.7 or the "
                           "allowable is time-dependent)"})
        for c in checks:
            c["ratio"] = round(c["value_mpa"] / c["limit_mpa"], 4) if c["limit_mpa"] else None
            c["ok"] = c["value_mpa"] <= c["limit_mpa"]
        out["allowable_mpa"] = s
        out["checks"] = checks
        out["passes"] = all(c["ok"] for c in checks)
        out["note"] = ("Stress categories are the analyst's call (VIII-2 Table 5.6): a general "
                       "membrane SCL is away from discontinuities; at nozzle and head junctions "
                       "the membrane is local primary (PL). The primary_plus_secondary check "
                       "applies to the stress RANGE, e.g. a 0-to-design-pressure run.")
    if warnings:
        out["warnings"] = warnings
    return out


def register_fea_probe(mcp) -> None:
    @mcp.tool()
    def fea_probe(study: Optional[str] = None, doc_id: Optional[str] = None,
                  vtu_path: Optional[str] = None, point_mm: Optional[list] = None,
                  points: Optional[list] = None, face_sid: Optional[str] = None,
                  region: Optional[dict] = None, surface_tolerance_mm: float = 0.1) -> str:
        """Sample a solver VTU by point(s), CAD face SID, or 3D box/sphere region.

        Select a stored study by id/name (or the latest with a VTU), or pass vtu_path.
        Supply exactly one of point_mm, points (up to 100 XYZ points), face_sid, or
        region={min_mm,max_mm} / {center_mm,radius_mm}. Points use element interpolation;
        face/region extrema are VTU nodal extrema, not continuous maxima. Face selection
        uses the current CAD tessellation and surface_tolerance_mm, so the field and
        current geometry must correspond. FoS may be capped at 15.
        """
        try:
            if sum(value is not None for value in (point_mm, points, face_sid, region)) != 1:
                raise ValueError("Specify exactly one of point_mm, points, face_sid or region.")
            d, path, stored = _vtu_for_study(doc_id, study, vtu_path)
            if points is not None:
                if not isinstance(points, list) or not 1 <= len(points) <= 100:
                    raise ValueError("points must be a list of 1 to 100 XYZ points.")
                result = {"ok": True, "samples": probe_vtu_points(path, points)}
            elif point_mm is not None:
                result = probe_vtu(path, point_mm)
            else:
                result = probe_region(path, region=region, doc_id=d, face_sid=face_sid,
                                      surface_tolerance_mm=surface_tolerance_mm)
            _name_study(result, stored)
            return _dumps(result)
        except Exception as exc:  # noqa: BLE001
            return _err(exc)

    @mcp.tool()
    def fea_linearize(start_mm: list, end_mm: list, study: Optional[str] = None,
                      doc_id: Optional[str] = None, vtu_path: Optional[str] = None,
                      n_points: int = 41, allowable_mpa: Optional[float] = None,
                      yield_mpa: Optional[float] = None,
                      category: str = "general_primary") -> str:
        """Linearize static-FEA stress through a wall (ASME VIII-2 Annex 5-A) and check Part 5 limits.

        The stress classification line runs from start_mm to end_mm (world mm), straight
        through the wall, surface to surface. Uses the 6-component stress tensor in the
        study's VTU (run_fea_static with vtu_path=...). Returns membrane, membrane+bending,
        total and peak von Mises equivalents at both surfaces. With allowable_mpa (the
        code allowable S at design temperature) applies VIII-2 5.2.2 limits for category:
        general_primary (Pm <= S, Pm+Pb <= 1.5S), local_primary (PL <= 1.5S, PL+Pb <= 1.5S)
        or primary_plus_secondary (range <= SPS = max(3S, 2*yield_mpa), 3S without yield).
        """
        try:
            _d, path, stored = _vtu_for_study(doc_id, study, vtu_path)
            result = linearize_vtu(path, start_mm, end_mm, n_points=n_points,
                                   allowable_mpa=allowable_mpa, yield_mpa=yield_mpa,
                                   category=category)
            _name_study(result, stored)
            return _dumps(result)
        except Exception as exc:  # noqa: BLE001
            return _err(exc)
