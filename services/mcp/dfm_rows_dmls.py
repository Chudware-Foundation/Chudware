"""DMLS rows that compare the order with what the supplier publishes: alloy, pins, corners
and whether the as-printed tolerances meet the dimensions that must fit."""
from __future__ import annotations

import math
import re

import numpy as np

from services.dfam.geometry import fit_cylinder
from services.mcp.dfm_common import make_row, not_evaluated, num, region
from services.research.fits import FitError, tolerance_band

PROCESSES = frozenset({"dmls"})
CHECKS = ("material_availability", "min_pin", "internal_corner_radius", "tolerance_feasibility")


def _suppliers(ctx) -> dict:
    """{id: supplier}: the chosen supplier alone, or every listed one."""
    every = ctx.params.get("suppliers") or {}
    chosen = ctx.params.get("supplier")
    return {chosen: every[chosen]} if chosen else every


def _material(ctx) -> dict:
    alloy = ctx.params.get("alloy")
    if not alloy:
        named = ctx.options.get("material")
        return not_evaluated("material_availability",
                             (f"{named!r} is not a DMLS alloy in the supplier lists." if named else
                              "No material is set.") + " Pass material=, for example 316L, AlSi10Mg or Ti-6Al-4V.")
    offers = {sid: alloy in s["rules"]["alloys"] for sid, s in _suppliers(ctx).items()}
    yes = [sid for sid, offered in offers.items() if offered]
    chosen = ctx.params.get("supplier")
    others = [sid for sid, s in ctx.params["suppliers"].items() if alloy in s["rules"]["alloys"]]
    return make_row("material_availability", "pass" if all(offers.values()) else "warn" if yes else "fail",
                    f"{alloy} is printed by: {', '.join(yes) or 'none of the checked suppliers'}.",
                    basis="supplier alloy lists", confidence="table", metrics={"alloy": alloy, "offered_by": offers},
                    fix=[] if yes else [f"Choose another alloy, or another supplier: {', '.join(others) or 'none listed'}."],
                    rule=ctx.rule_source("alloys") if chosen else None)


def _pins(ctx) -> dict:
    limit = ctx.rule("min_pin_mm")
    mesh = ctx.mesh()
    order = np.argsort(mesh.tri_face, kind="stable")
    starts = np.searchsorted(mesh.tri_face[order], np.arange(len(mesh.faces) + 1))
    pins: dict = {}
    for index, info in enumerate(mesh.faces):
        face = ctx.face(info.sid) or {}
        if face.get("surf") != "cylinder" or face.get("concavity") != "boss":
            continue
        corners = mesh.vertices[mesh.triangles[order[starts[index]:starts[index + 1]]]]
        cross = np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0])
        double_area = np.linalg.norm(cross, axis=1)
        corners, cross, double_area = (x[double_area > 0] for x in (corners, cross, double_area))
        fit = fit_cylinder(corners.reshape(-1, 3), np.repeat(cross / double_area[:, None], 3, axis=0))
        if fit is None:
            continue
        axis = fit["axis"]
        line = fit["center"] - (fit["center"] @ axis) * axis
        # A pin split into several faces shares its axis line.
        key = (face.get("body"), round(fit["radius"], 2), tuple(np.round(axis, 2)), tuple(np.round(line, 1)))
        entry = pins.setdefault(key, {"area": 0.0, "faces": [], "owners": [], "points": []})
        entry["area"] += double_area.sum() / 2
        entry["faces"].append(info.sid)
        entry["owners"].append(info.owner_feature)
        entry["points"].append(corners.reshape(-1, 3))
        entry["axis"], entry["diameter"] = axis, 2 * num(face.get("radius"))
    for entry in pins.values():
        points = np.concatenate(entry["points"])
        entry["centre"] = (points.min(axis=0) + points.max(axis=0)) / 2
        entry["full"] = math.pi * entry["diameter"] * float(np.ptp(points @ entry["axis"]))
    # Rounded edges are convex cylinders too, but cover only part of the circle.
    whole = [e for e in pins.values() if e["area"] >= 0.9 * e["full"]]
    thin = sorted((e for e in whole if e["diameter"] < limit - 1e-6), key=lambda e: e["diameter"])
    found = [region(faces=e["faces"], built_by=e["owners"], centroid=e["centre"],
                    diameter_mm=e["diameter"]) for e in thin]
    return make_row("min_pin", "fail" if thin else "pass",
                    f"{len(thin)} of {len(whole)} pins are thinner than {limit:g} mm.",
                    basis="convex cylindrical faces that close a full circle", confidence="geometry_heuristic",
                    limits={"min_pin_mm": limit}, regions=found[:ctx.limit],
                    omitted=max(0, len(found) - ctx.limit), detail=ctx.detail,
                    fix=["Thicken the pin, or print a hole and press in a bought pin."] if thin else [],
                    rule=ctx.rule_source("min_pin_mm"))


def _corners(ctx) -> dict:
    limit = ctx.rule("min_corner_radius_mm")
    data = ctx.edge_analysis(kinds=("concave",))
    sharp = [region(faces=e.get("faces"), built_by=[e.get("owner_feature")], centroid=e.get("mid"),
                    radius_mm=0.0) for e in data["edges"]]
    small = [region(faces=[b.get("face_sid")], built_by=[b.get("owner_feature")], radius_mm=num(b.get("radius_mm")))
             for b in data["concave_blends"] if (num(b.get("radius_mm")) or limit) < limit]
    found = sharp + small
    return make_row("internal_corner_radius", "warn" if found else "pass",
                    f"{len(sharp)} sharp inside corners and {len(small)} inside radii below {limit:g} mm concentrate thermal stress.",
                    basis="B-rep concave edges and blends", confidence="measured",
                    metrics={"sharp": len(sharp), "small_radius": len(small)},
                    limits={"min_corner_radius_mm": limit}, regions=found[:ctx.limit],
                    omitted=max(0, len(found) - ctx.limit), detail=ctx.detail,
                    fix=[f"Round inside corners to {limit:g} mm where the fit allows."] if found else [],
                    rule=ctx.rule_source("min_corner_radius_mm"))


def as_printed_tolerance(rules: dict, size: float, *, hole: bool = False, in_plane: bool = False):
    """The +/- mm a supplier publishes for one as-printed size; None when it publishes none."""
    bands = (rules.get("tolerance_bands_xy_mm") if in_plane else None) or rules.get("tolerance_bands_mm") or []
    band = next((b for b in bands if b["up_to_mm"] is None or size <= b["up_to_mm"]), None)
    if band is None:
        return None
    tolerance = band["base_mm"] + band["per_mm"] * max(0.0, size - band["from_mm"])
    return max(tolerance, rules.get("hole_tolerance_mm") or 0.0) if hole else tolerance


def _requested(dim: dict) -> tuple[float, float, bool]:
    """(size, +/- tolerance, is a hole) of one critical dimension."""
    size = num(dim.get("nominal_mm"))
    if size is None or size <= 0:
        raise ValueError("nominal_mm must be a positive number")
    fit, tolerance = dim.get("fit"), num(dim.get("tol_mm"))
    if fit:
        match = re.fullmatch(r"([A-Za-z]{1,2})(\d{1,2})", str(fit).strip())
        if not match:
            raise ValueError(f"fit {fit!r} must be one ISO 286 zone such as H7 or g6")
        letter, grade = match.groups()
        band = tolerance_band(size, grade, letter, "hole" if letter.isupper() else "shaft")
        if not band.get("ok", True):
            raise ValueError(band.get("hint") or band.get("reason"))
        zone = band["answer"]
        return size, (zone["upper_mm"] - zone["lower_mm"]) / 2, letter.isupper()
    if tolerance is None or tolerance <= 0:
        raise ValueError("give tol_mm (the +/- value) or fit (such as H7)")
    return size, tolerance, dim.get("feature") == "hole"


def _tolerances(ctx) -> dict:
    name = "tolerance_feasibility"
    dims = ctx.options.get("critical_dims")
    suppliers = _suppliers(ctx)
    corners = ctx.mesh().vertices
    longest = float(np.ptp(corners, axis=0).max())
    overall = {sid: as_printed_tolerance(s["rules"], longest) for sid, s in suppliers.items()}
    basis = "supplier as-printed tolerance tables"
    if dims is None:
        shown = ", ".join(f"{sid} +/-{t:.2f}" for sid, t in overall.items() if t is not None)
        return not_evaluated(name, f"No critical dimensions were given. As printed, this part's {longest:.0f} mm length holds: {shown} mm. "
                             "Pass critical_dims for every size that must fit, or [] when none does.",
                             basis=basis, metrics={"longest_mm": longest, "as_printed_mm": overall})
    machined_limit = ctx.rule("machined_tolerance_mm")
    results, fixes = [], []
    for index, dim in enumerate(dims):
        label = str((dim.get("name") if isinstance(dim, dict) else None) or f"dimension {index + 1}")
        try:
            if not isinstance(dim, dict):
                raise ValueError("each critical dimension must be an object")
            size, wanted, hole = _requested(dim)
        except (ValueError, FitError) as exc:
            results.append({"name": label, "status": "not_evaluated", "error": str(exc)})
            continue
        entry = {"name": label, "nominal_mm": size, "tolerance_mm": round(wanted, 4)}
        roughness = num(dim.get("ra_um"))
        if dim.get("machined"):
            ok = wanted >= machined_limit - 1e-9
            entry.update(status="pass" if ok else "warn", machined=True)
            if not ok:
                fixes.append(f"{label}: +/-{wanted:.3f} mm is tighter than the +/-{machined_limit:g} mm published for "
                             "machining printed parts; ask for a quote with grinding, honing or reaming.")
        else:
            printed = {sid: as_printed_tolerance(s["rules"], size, hole=hole, in_plane=dim.get("direction") == "xy")
                       for sid, s in suppliers.items()}
            meets = {sid: None if t is None else t <= wanted + 1e-9 for sid, t in printed.items()}
            if roughness is not None:
                rough = {sid: s["rules"].get("surface_ra_um") for sid, s in suppliers.items()}
                entry.update(ra_um=roughness, as_printed_ra_um=rough)
                for sid, ra in rough.items():
                    if meets[sid] and (ra is None or ra > roughness):
                        meets[sid] = None if ra is None else False
            values = list(meets.values())
            status = ("pass" if all(v is True for v in values) else "warn" if any(values) else
                      "fail" if False in values else "not_evaluated")
            entry.update(status=status, as_printed_mm=printed, met_by=[sid for sid, v in meets.items() if v])
            if status == "fail":
                fixes.append(f"{label}: order it machined after printing (set machined=true) and leave stock on the face; "
                             "ask the supplier how much. Or widen the tolerance.")
            elif status == "warn":
                fixes.append(f"{label}: only {', '.join(entry['met_by'])} publish a tolerance that meets this.")
        results.append(entry)
    order = {"fail": 0, "not_evaluated": 1, "warn": 2, "pass": 3}
    results.sort(key=lambda r: order[r["status"]])
    status = results[0]["status"] if results else "pass"
    bad = sum(r["status"] == "fail" for r in results)
    chosen = ctx.params.get("supplier")
    row = make_row(name, status, f"{bad} of {len(results)} critical dimensions cannot be held as printed."
                   if results else "No dimension was declared critical.",
                   basis=basis, confidence="table",
                   assumptions=["Each size is modeled at the middle of its tolerance zone.",
                                "Published tolerances are typical values, not guarantees; Xometry excludes the first order of a new design.",
                                "Flatness and warping are not covered by these tolerances."],
                   metrics={"longest_mm": longest, "as_printed_mm": overall}, limits={"machined_tolerance_mm": machined_limit},
                   fix=fixes, dimensions=results,
                   rule=ctx.rule_source("tolerance_bands_mm") if chosen else
                   "; ".join(s["rule_sources"]["tolerance_bands_mm"] for s in suppliers.values()))
    if status == "not_evaluated":
        row["error"] = "; ".join(f"{r['name']}: {r.get('error', 'no published tolerance')}" for r in results
                                 if r["status"] == "not_evaluated")
    return row


def rows(ctx, names):
    functions = {"material_availability": _material, "min_pin": _pins,
                 "internal_corner_radius": _corners, "tolerance_feasibility": _tolerances}
    result = []
    for name in names:
        try:
            result.append(functions[name](ctx))
        except Exception as exc:  # noqa: BLE001 - one missing measurement must not hide the others
            result.append(not_evaluated(name, str(exc)))
    return result
