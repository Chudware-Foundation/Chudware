"""Sheet-metal DfM measured on the finished part.

A bend is a pair of coaxial cylinder faces one sheet thickness apart with a flat tangent to
each side, whoever made it: edge flanges, jogs, hems and imported sheet are all found, and
what was cut or added later is seen. Construction records only add the K-factor, and prove
that no recorded bend was overlooked.

Each side of a bend is described from its tangent line: ``away`` points along the flat, away
from the bend, and ``normal`` from the flat's inner surface to the bend axis.
"""
from __future__ import annotations

from dataclasses import dataclass
import math

import numpy as np

from services.mcp import core_bridge as cb
from services.mcp.dfm_common import (
    DfmEvidenceError, MissingRule, fix_proposal, make_row, not_applicable, not_evaluated, num, op_edit_param, r3,
    region,
)

PROCESSES = frozenset({"sheet_metal"})
CHECKS = ("sheet_thickness", "bend_radius", "flange_length", "bend_relief", "hole_size",
          "hole_to_bend", "hole_to_edge", "k_factor")
_BASIS = "bend and flat faces of the finished part"


@dataclass
class _Side:
    sid: str
    owner: str
    normal: np.ndarray
    away: np.ndarray
    extent: float  # flat length from the tangent line


@dataclass
class _Bend:
    faces: list
    built_by: list
    axis: np.ndarray
    point: np.ndarray
    radius: float
    thickness: float
    pieces: list  # (from, to) along the axis; a cut across the bend leaves several
    sides: list
    centroid: list

    @property
    def angle(self) -> float:
        first, second = self.sides
        return math.degrees(math.atan2(second.away @ first.normal, -(second.away @ first.away))) % 360

    @property
    def zone(self) -> float:
        """How far the bend reaches past its tangent line: the relief depth it needs."""
        return self.radius + self.thickness

    def at(self, u: float) -> np.ndarray:
        return self.point + (u - self.point @ self.axis) * self.axis


def _positive(value, name):
    value = num(value)
    if value is None or value <= 0:
        raise DfmEvidenceError(f"{name} is not a positive finite number")
    return value


def _records(ctx) -> list:
    def make():
        try:
            answer = cb.call("eval_sheet_metal_bends", {"doc_id": ctx.doc_id})
        except Exception as exc:  # noqa: BLE001
            raise DfmEvidenceError(f"eval_sheet_metal_bends unavailable: {exc}") from exc
        if not isinstance(answer, dict) or not isinstance(answer.get("records"), list):
            raise DfmEvidenceError("eval_sheet_metal_bends failed")
        return answer["records"]
    return ctx._memo("bend_records", make)


def _face_points(ctx, face) -> np.ndarray:
    """The mesh vertices of one face; its straight edges end on them exactly."""
    def make():
        mesh = ctx.mesh()
        order = np.argsort(mesh.tri_face, kind="stable")
        starts = np.searchsorted(mesh.tri_face[order], np.arange(len(mesh.faces) + 1))
        return {(info.body, info.sid): mesh.vertices[mesh.triangles[order[starts[i]:starts[i + 1]]].reshape(-1)]
                for i, info in enumerate(mesh.faces)}
    points = ctx._memo("sheet_face_points", make).get((face.get("body") or 1, face.get("sid")))
    if points is None or not len(points):
        raise DfmEvidenceError(f"face {face.get('sid')} has no measurable extent")
    return points


def _bends(ctx) -> list[_Bend]:
    return ctx._memo("sheet_bends", lambda: _find_bends(ctx))


def _find_bends(ctx) -> list[_Bend]:
    faces = {f["sid"]: f for f in ctx.faces() if f.get("sid")}
    if not faces:
        raise DfmEvidenceError("the faces of the part could not be read")
    round_faces = [f for f in faces.values() if f.get("surf") == "cylinder" and num(f.get("radius"))
                   and f.get("axis_point") is not None]
    outer = [f for f in round_faces if f.get("concavity") == "boss"]
    if not outer:
        return []
    beside: dict = {}
    for edge in (cb.call("doc_adjacency", {"doc_id": ctx.doc_id}) or {}).get("edges") or []:
        pair = edge.get("between_sids") or []
        if len(pair) == 2:
            beside.setdefault(pair[0], set()).add(pair[1])
            beside.setdefault(pair[1], set()).add(pair[0])
    found: list[_Bend] = []
    for face in round_faces:
        if face.get("concavity") != "bore":
            continue
        radius, axis = float(face["radius"]), np.asarray(_unit(face["axis"]))
        point = np.asarray(face["axis_point"], dtype=float)
        along = _face_points(ctx, face) @ axis
        low, high = float(along.min()), float(along.max())
        gaps = []
        for other in outer:
            gap = float(other["radius"]) - radius
            if (gap > 1e-6 and other.get("body") == face.get("body")
                    and abs(abs(axis @ np.asarray(_unit(other["axis"]))) - 1) < 1e-9
                    and np.linalg.norm(np.cross(np.asarray(other["axis_point"]) - point, axis)) < 1e-4):
                reach = _face_points(ctx, other) @ axis
                if min(high, reach.max()) - max(low, reach.min()) > 1e-6:
                    gaps.append((gap, other))
        if not gaps:
            continue
        thickness, back = min(gaps, key=lambda g: g[0])
        # The rounded corner of a flat ring lies the other way round: wide and only one sheet long.
        if high - low <= thickness + 1e-6:
            continue
        sides = []
        for sid in sorted(beside.get(face["sid"], ())):
            flat = faces.get(sid, {})
            if flat.get("surf") not in ("plane", "flat") or not flat.get("normal"):
                continue
            normal = np.asarray(_unit(flat["normal"]))
            reach = _face_points(ctx, flat) - point
            if abs(normal @ axis) > 1e-6 or abs(float((reach @ normal).mean()) + radius) > 1e-4:
                continue
            away = np.cross(axis, normal)
            far = reach @ away
            if abs(far.min()) > abs(far.max()):
                away, far = -away, -far
            sides.append(_Side(sid, flat.get("owner_feature"), normal, away, float(far.max())))
        if len(sides) != 2:
            continue
        same = next((b for b in found if abs(b.radius - radius) < 1e-6 and abs(abs(b.axis @ axis) - 1) < 1e-9
                     and np.linalg.norm(np.cross(b.point - point, axis)) < 1e-4
                     and all(any(s.normal @ t.normal > 1 - 1e-9 for t in b.sides) for s in sides)), None)
        built_by = [face.get("owner_feature")]
        if same:
            if same.axis @ axis < 0:
                low, high = -high, -low
            same.pieces.append((low, high))
            same.faces += [face["sid"], back["sid"]]
            same.built_by += built_by
            for side in same.sides:
                twin = next(s for s in sides if s.normal @ side.normal > 1 - 1e-9)
                side.extent = max(side.extent, twin.extent)
            continue
        found.append(_Bend([face["sid"], back["sid"]], built_by, axis, point, radius, thickness,
                           [(low, high)], sides, face.get("centroid")))
    return found


def _bent_features(ctx) -> list:
    return [f for f in ctx.features() if f.get("type") in ("sm_edge_flange", "sm_hem", "sm_jog")
            and not f.get("suppressed")]


def _checked_bends(ctx) -> list[_Bend]:
    """Every bend of the part; raises when one that the history made was not found on it."""
    bends = _bends(ctx)
    missing = [f for f in _bent_features(ctx) if not any(f["id"] in b.built_by for b in bends)]
    if missing:
        if any(f.get("type") == "sm_flat_pattern" and not f.get("suppressed") for f in ctx.features()):
            raise DfmEvidenceError("The part is unfolded: suppress its flat pattern to check the bends.")
        raise DfmEvidenceError("The bend of " + ", ".join(str(f.get("name") or f["id"]) for f in missing)
                               + " could not be recognised on the finished part: a later feature reshaped it.")
    return bends


def _plate(ctx):
    """The thickness of a flat sheet: its largest face times that thickness is its volume."""
    def make():
        flats = [f for f in ctx.faces() if f.get("surf") == "plane" and f.get("normal") and num(f.get("area_or_len"))]
        if not flats:
            return None
        top = max(flats, key=lambda f: num(f["area_or_len"]))
        normal = np.asarray(_unit(top["normal"]))
        depths = [float((np.asarray(top["centroid"]) - np.asarray(f["centroid"])) @ normal) for f in flats
                  if np.asarray(_unit(f["normal"])) @ normal < -1 + 1e-9]
        thickness = max(depths, default=0.0)
        volume = num((cb.call("eval_mass", {"doc_id": ctx.doc_id}) or {}).get("volume_mm3"))
        area = num(top["area_or_len"])
        # Countersinks and embossed marks take little; pockets and ribs are no longer a sheet.
        if thickness <= 0 or not volume or abs(volume - area * thickness) > 0.03 * volume:
            return None
        return thickness if thickness < 0.5 * math.sqrt(area) else None
    return ctx._memo("sheet_plate", make)


def _thickness(ctx) -> float:
    values = [b.thickness for b in _bends(ctx)]
    flat = None if values else _plate(ctx)
    if flat:
        return flat
    if not values:
        if _bent_features(ctx):
            _checked_bends(ctx)
        raise DfmEvidenceError("The part is not one sheet of constant thickness: no bends or flat plate were "
                               "found. Model it with sm_base_flange and sm_edge_flange, or pick another process.")
    if max(values) - min(values) > 1e-3 * max(values):
        raise DfmEvidenceError(f"The bends have different thicknesses, {min(values):.3f} to {max(values):.3f} mm: "
                               "one sheet has one thickness.")
    return values[0]


def _unit(value):
    if not isinstance(value, (list, tuple)) or len(value) != 3 or any(num(x) is None for x in value):
        raise DfmEvidenceError("face direction is unavailable")
    length = math.hypot(*(float(x) for x in value))
    if length < 1e-12:
        raise DfmEvidenceError("face direction is zero")
    return [float(x) / length for x in value]


def _dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def _vector(value):
    if not isinstance(value, (list, tuple)) or len(value) != 3 or any(num(x) is None for x in value):
        raise DfmEvidenceError("bore position is unavailable")
    return [float(x) for x in value]


def _row(ctx, check, findings, passed, *, rule, limits=None, metrics=None, fix_ops=None, assumptions=None):
    """One row from ``(severity, shortfall, note, region, fix)`` findings; the worst leads."""
    findings = sorted(findings, key=lambda f: (f[0] != "fail", -f[1]))
    source = ctx.rule_source(rule)
    if not findings:
        return make_row(check, "pass", passed, basis=_BASIS, confidence="measured", limits=limits,
                        metrics=metrics, assumptions=assumptions, rule=source)
    note = findings[0][2] + (f" {len(findings) - 1} more like it." if len(findings) > 1 else "")
    return make_row(check, findings[0][0], note, basis=_BASIS, confidence="measured", limits=limits,
                    metrics={**(metrics or {}), "findings": len(findings)}, assumptions=assumptions,
                    regions=[f[3] for f in findings[:ctx.limit]], omitted=max(0, len(findings) - ctx.limit),
                    detail=ctx.detail, fix=list(dict.fromkeys(f[4] for f in findings[:ctx.limit])),
                    fix_ops=fix_ops, rule=source)


def _bend_region(bend, **numbers):
    return region(faces=bend.faces, built_by=bend.built_by, centroid=bend.centroid, **numbers)


def _no_bends(check):
    return not_applicable(check, "Flat sheet: the part has no bends.")


def _sheet_thickness(ctx):
    low, high = ctx.rule("min_thickness_mm"), ctx.rule("max_thickness_mm")
    least, most = ctx.rule("min_thickness_limit_mm"), ctx.rule("max_thickness_limit_mm")
    thickness = _thickness(ctx)
    findings = []
    if not low - 1e-6 <= thickness <= high + 1e-6:
        possible = least - 1e-6 <= thickness <= most + 1e-6
        where = _bends(ctx)[0].centroid if _bends(ctx) else max(
            (f for f in ctx.faces() if f.get("surf") == "plane"), key=lambda f: num(f.get("area_or_len")) or 0)["centroid"]
        findings.append(("warn" if possible else "fail", 0.0,
                         f"The sheet is {thickness:.2f} mm thick; common shops bend {low:g} to {high:g} mm"
                         + (", so ask the supplier first." if possible
                            else f" and even specialised ones only {least:g} to {most:g} mm."),
                         region(centroid=where, thickness_mm=thickness),
                         f"Use sheet between {low:g} and {high:g} mm thick."))
    return _row(ctx, "sheet_thickness", findings, f"The sheet is {thickness:.2f} mm thick, within {low:g} to {high:g} mm.",
                rule="min_thickness_mm", limits={"minimum_mm": low, "maximum_mm": high},
                metrics={"thickness_mm": thickness},
                assumptions=["Thickness is read at the bends, or from the flat plate. A part welded or machined from "
                             "several thicknesses needs a separate check."])


def _bend_radius(ctx):
    bends = _checked_bends(ctx)
    if not bends:
        _thickness(ctx)
        return _no_bends("bend_radius")
    good = ctx.rule("min_bend_radius_per_thickness")
    key = ctx.material_key()
    if key not in good:
        raise DfmEvidenceError(f"No bend radius is published here for {key!r}. Ask the shop, or pass material= with the "
                               f"closest of: {', '.join(sorted(good))}")
    try:
        limit = ctx.rule("crack_bend_radius_per_thickness").get(key, good[key])
    except MissingRule:
        limit = good[key]
    findings, ops = [], []
    types = {f["id"]: f.get("type") for f in ctx.features() if f.get("id")}
    for bend in bends:
        want, least = good[key] * bend.thickness, limit * bend.thickness
        if bend.radius >= want - 1e-6:
            continue
        cracks = bend.radius < least - 1e-6
        if bend.angle > 165 and not cracks:
            continue  # a hem is pressed tight on purpose
        findings.append(("fail" if cracks else "warn", want - bend.radius,
                         f"The inside bend radius is {bend.radius:.2f} mm; {key} {bend.thickness:g} mm thick "
                         + (f"cracks below {least:.2f} mm" if cracks else "may crack, depending on grain and tooling")
                         + f", and {want:.2f} mm is safe.",
                         _bend_region(bend, bend_radius_mm=bend.radius, minimum_mm=want),
                         f"Bend with an inside radius of at least {want:.2f} mm, or use a softer alloy."))
        ops += [op_edit_param(fid, radius=want) for fid in dict.fromkeys(bend.built_by)
                if str(types.get(fid)).startswith("sm_")]
    ops = list({op["id"]: op for op in ops}.values())
    rule = ctx.rule_source("min_bend_radius_per_thickness") or "min_bend_radius_per_thickness"
    return _row(ctx, "bend_radius", findings, f"All {len(bends)} bends have a safe inside radius for {key}.",
                rule="min_bend_radius_per_thickness", limits={"radius_per_thickness": good[key]},
                metrics={"bends_checked": len(bends)},
                fix_ops=[fix_proposal("Increase the bend radius", ops, rule=rule, kind="edit_feature")] if ops else [],
                assumptions=["Bends across the grain; confirm grain direction, temper and tooling with the shop."])


def _is_free(bends, bend, side):
    """Whether the flat runs to a free edge instead of into the next bend."""
    return not any(other is not bend and theirs.sid == side.sid and abs(theirs.away @ side.away) > 0.99
                   for other in bends for theirs in other.sides)


def _flange_length(ctx):
    bends = _checked_bends(ctx)
    if not bends:
        _thickness(ctx)
        return _no_bends("flange_length")
    factor = _positive(ctx.rule("min_flange_length_thickness_factor"), "min_flange_length_thickness_factor")
    lengths = {r.get("feature_id"): num(r.get("wall_length_mm")) for r in _records(ctx)}
    findings, ops, measured, hems = [], [], [], 0
    for bend in bends:
        if bend.angle > 165:
            hems += 1  # pressed flat in a second step, not held by the die
            continue
        # Drawn length: to the corner of the outer faces, or the outside of a bend past square.
        corner = bend.zone * min(1.0, math.tan(math.radians(min(bend.angle, 90)) / 2))
        for side in bend.sides:
            if not _is_free(bends, bend, side):
                continue
            length = side.extent + corner
            measured.append(length)
            least, want = factor * bend.thickness, factor * bend.thickness + bend.radius
            if length >= want - 1e-6:
                continue
            findings.append(("fail" if length < least - 1e-6 else "warn", want - length,
                             f"A flange is {length:.2f} mm long, measured outside the bend; the press brake needs "
                             + (f"at least {least:.2f} mm" if length < least - 1e-6 else "more than that for a clean bend")
                             + f" and {want:.2f} mm is safe.",
                             _bend_region(bend, flange_length_mm=length, minimum_mm=want),
                             f"Lengthen the flange by {want - length:.2f} mm, or cut it shorter after bending."))
            recorded = lengths.get(side.owner)
            if recorded and abs(recorded - side.extent) < 1e-4:
                ops.append(op_edit_param(side.owner, length=recorded + want - length))
    if not measured:
        return not_applicable("flange_length", "Every bend is a hem." if hems else "No bend has a free flange.")
    rule = ctx.rule_source("min_flange_length_thickness_factor") or "min_flange_length_thickness_factor"
    return _row(ctx, "flange_length", findings, f"The shortest flange is {min(measured):.2f} mm long, outside the bend.",
                rule="min_flange_length_thickness_factor",
                limits={"thickness_factor": factor}, metrics={"flange_length_mm": min(measured), "flanges_checked": len(measured)},
                fix_ops=[fix_proposal("Lengthen the flange", ops, rule=rule, kind="edit_feature")] if ops else [],
                assumptions=["The longest line of each flange is measured; hems are left out."])


# ---------------------------------------------------------------- bend relief

_ACROSS = (np.arange(24) + 0.37) / 24  # beside the bend end, 0 .. one relief width
_DEPTH = (np.arange(12) + 0.41) / 12   # past the tangent line, 0 .. the bend zone


def _solid_at(ctx, points, normal):
    """Whether each of the points, all in one plane, lies in material: rays along its normal."""
    mesh = ctx.mesh()
    helper = np.eye(3)[int(np.argmin(np.abs(normal)))]
    a = np.cross(normal, helper)
    a /= np.linalg.norm(a)
    b = np.cross(normal, a)
    triangles = mesh.vertices[mesh.triangles]
    flat = np.stack((triangles @ a, triangles @ b), axis=-1)
    xy = np.stack((points @ a, points @ b), axis=-1)
    level = float(points[0] @ normal)
    near = np.all((flat.min(axis=1) <= xy.max(axis=0)) & (flat.max(axis=1) >= xy.min(axis=0)), axis=1)
    flat, height = flat[near], triangles[near] @ normal
    p, q, r = flat[:, 0], flat[:, 1], flat[:, 2]
    area = (q[:, 0] - p[:, 0]) * (r[:, 1] - p[:, 1]) - (q[:, 1] - p[:, 1]) * (r[:, 0] - p[:, 0])
    keep = np.abs(area) > 1e-12
    p, q, r, area, height = p[keep], q[keep], r[keep], area[keep], height[keep]
    x, y = xy[:, None, 0], xy[:, None, 1]
    wp = ((q[:, 0] - x) * (r[:, 1] - y) - (q[:, 1] - y) * (r[:, 0] - x)) / area
    wq = ((r[:, 0] - x) * (p[:, 1] - y) - (r[:, 1] - y) * (p[:, 0] - x)) / area
    hit = (wp >= 0) & (wq >= 0) & (wp + wq <= 1)
    z = wp * height[:, 0] + wq * height[:, 1] + (1 - wp - wq) * height[:, 2]
    return (hit & (z > level)).sum(axis=1) % 2 == 1


def _meets(bends, bend, point) -> float:
    """How wide the bend zone is that a point just past the end of ``bend`` lies in; 0 for none."""
    for other in bends:
        if other is bend or abs(other.axis @ bend.axis) > 0.99:
            continue
        offset, along = point - other.point, float(point @ other.axis)
        if any(low - other.zone < along < high + other.zone for low, high in other.pieces) and any(
                -1e-3 < -(offset @ s.away) < other.zone and other.radius < -(offset @ s.normal) < other.zone
                for s in other.sides):
            return other.zone
    return 0.0


def _bend_relief(ctx):
    bends = _checked_bends(ctx)
    if not bends:
        _thickness(ctx)
        return _no_bends("bend_relief")
    factor = _positive(ctx.rule("relief_width_min_thickness_factor"), "relief_width_min_thickness_factor")
    extra = num(ctx.rule("relief_depth_over_bend_radius_extra")) or 0.0
    findings, cuts, ends = [], [], 0
    for bend in bends:
        width, depth = factor * bend.thickness, bend.zone + extra
        for low, high in bend.pieces:
            for end, out in ((low, -1.0), (high, 1.0)):
                if any(0 <= out * ((a if out > 0 else b) - end) and (a, b) != (low, high) for a, b in bend.pieces):
                    continue  # the same bend goes on behind a cut
                ends += 1
                worst = None
                for side in bend.sides:
                    grid = [(s, x) for s in _ACROSS for x in _DEPTH]
                    corner = bend.at(end) - side.normal * (bend.radius + bend.thickness / 2)
                    points = np.array([corner + out * s * width * bend.axis - x * depth * side.away for s, x in grid])
                    solid = _solid_at(ctx, points, side.normal).reshape(len(_ACROSS), len(_DEPTH))
                    if not solid.any():
                        continue
                    gap = 0.0 if solid[0].any() else float(_ACROSS[int(np.argmax(solid.any(axis=1)))]) * width
                    if gap > 0.97 * width:
                        continue
                    if worst is None or gap < worst[0]:
                        worst = (gap, side)
                if worst is None:
                    continue
                gap, side = worst
                where = bend.at(end) + out * width / 2 * bend.axis - side.normal * (bend.radius + bend.thickness / 2) \
                    - side.away * depth / 2
                corners = [bend.at(end) + 0.05 * width * out * bend.axis - s.normal * (bend.radius + bend.thickness / 2)
                           - s.away * 0.05 * depth for s in bend.sides]
                other = max(_meets(bends, bend, p) for p in corners)
                # Where two bends meet, the notch clears both of them.
                cut = max(width, other + 0.1 if other else 0.0)
                need = (f"cut a corner notch {cut:.2f} x {depth:.2f} mm through both bends, up to where they start" if other else
                        f"cut a relief at least {width:.2f} mm wide and {depth:.2f} mm deep, up to where the bend starts")
                at = ", ".join(f"{v:.1f}" for v in where)
                text = (f"Two bends meet at [{at}] without a corner relief, so the sheet tears or bulges there."
                        if gap == 0 and other else
                        f"The bend end at [{at}] is still joined to material that does not bend with it, so it tears or "
                        "bulges there: the relief is missing or too shallow." if gap == 0 else
                        f"The relief at [{at}] is only about {gap:.2f} mm wide.")
                findings.append(("fail" if gap == 0 else "warn", width - gap, f"{text} To fold cleanly, {need}.",
                                 region(faces=bend.faces, built_by=bend.built_by, centroid=where, relief_width_mm=gap,
                                        minimum_width_mm=width, minimum_depth_mm=depth),
                                 f"At [{at}] {need}."))
                # The whole square around the bend, so that a neighbouring bend is cleared as well.
                notch = bend.at(end) + out * cut / 2 * bend.axis - (side.normal + side.away) * depth / 2
                sizes = np.abs(bend.axis) * cut + (np.abs(side.away) + np.abs(side.normal)) * depth
                if all(np.max(np.abs(v)) > 1 - 1e-9 for v in (bend.axis, side.away, side.normal)):
                    cuts.append(cb.feat("box", "Bend relief", {
                        "length": r3(float(sizes[0])), "width": r3(float(sizes[1])), "height": r3(float(sizes[2])),
                        "at": r3(notch.tolist()), "mode": "cut"}))
    rule = ctx.rule_source("relief_width_min_thickness_factor") or "relief_width_min_thickness_factor"
    return _row(ctx, "bend_relief", findings, f"All {ends} bend ends are free or have a large enough relief.",
                rule="relief_width_min_thickness_factor", limits={"width_thickness_factor": factor,
                                                                  "depth_mm": max(b.zone for b in bends) + extra},
                metrics={"bend_ends_checked": ends},
                fix_ops=[fix_proposal("Cut the bend reliefs", cuts, rule=rule, kind="add_feature")]
                if cuts and len(cuts) == len(findings) else [])


# ---------------------------------------------------------------- holes and slots

def _openings(ctx) -> list[dict]:
    """Round holes and rounded slot ends through the sheet, without the bends themselves."""
    def make():
        bend_faces = {sid for b in _bends(ctx) for sid in b.faces}
        return [g for g in ctx._round_features("bore", around_deg=170) if not bend_faces & set(g["faces"])]
    return ctx._memo("sheet_openings", make)


def _hole_size(ctx):
    factor = _positive(ctx.rule("min_hole_dia_thickness_factor"), "min_hole_dia_thickness_factor")
    openings = _openings(ctx)
    if not openings:
        return not_applicable("hole_size", "The part has no round holes or rounded slots.")
    thickness = _thickness(ctx)
    least = factor * thickness
    findings = [("warn", least - o["diameter_mm"],
                 f"A hole or slot is {o['diameter_mm']:.2f} mm wide in {thickness:g} mm sheet; punches break below "
                 f"{least:.2f} mm.",
                 region(faces=o["faces"], built_by=[o["built_by"]], centroid=o["centroid"],
                        diameter_mm=o["diameter_mm"], minimum_mm=least),
                 f"Make the hole at least {least:.2f} mm wide, or have it laser cut or drilled.")
                for o in openings if o["diameter_mm"] < least - 1e-6]
    return _row(ctx, "hole_size", findings, f"All {len(openings)} holes are at least as wide as the sheet is thick.",
                rule="min_hole_dia_thickness_factor", limits={"minimum_mm": least},
                metrics={"holes_checked": len(openings)},
                assumptions=["Slots with square ends are not measured."])


def _hole_to_bend(ctx):
    openings = _openings(ctx)
    if not openings:
        return not_applicable("hole_to_bend", "The part has no round holes.")
    bends = _checked_bends(ctx)
    if not bends:
        _thickness(ctx)
        return _no_bends("hole_to_bend")
    factor = _positive(ctx.rule("hole_to_bend_thickness_factor"), "hole_to_bend_thickness_factor")
    features = {f.get("id"): f for f in ctx.features() if f.get("id")}
    findings, ops, nearest = [], [], None
    for bend in bends:
        least = factor * bend.thickness + bend.radius
        for hole in openings:
            centre, radius = np.asarray(hole["centroid"]), hole["diameter_mm"] / 2
            u = float(centre @ bend.axis)
            # A round relief at the end of the bend is not a hole in its way.
            if not any(low + 1e-6 < u < high - 1e-6 for low, high in bend.pieces):
                continue
            for side in bend.sides:
                offset = centre - bend.point
                depth, across = -float(offset @ side.normal), float(offset @ side.away)
                if (abs(np.asarray(hole["axis"]) @ side.normal) < 1 - 1e-6 or across > side.extent
                        or across + radius < 0 or not bend.radius - 1e-3 < depth < bend.zone + 1e-3):
                    continue
                distance = across - radius
                nearest = distance if nearest is None else min(nearest, distance)
                if distance >= least - 1e-6:
                    continue
                move = least - distance
                findings.append(("warn", move,
                                 (f"A hole edge is {distance:.2f} mm from the start of a bend" if distance > 0 else
                                  "A hole reaches into a bend") + f"; closer than {least:.2f} mm it stretches out of round.",
                                 region(faces=hole["faces"] + bend.faces, built_by=[hole["built_by"], *bend.built_by],
                                        centroid=hole["centroid"], hole_to_bend_mm=distance, minimum_mm=least),
                                 f"Move the hole {move:.2f} mm away from the bend, or drill it after bending."))
                points = ((features.get(hole["built_by"]) or {}).get("params") or {}).get("world_points")
                if isinstance(points, list) and len(points) == 1:
                    ops.append({"op": "edit_feature", "id": hole["built_by"], "params": {
                        "world_points": [r3((np.asarray(_vector(points[0])) + move * side.away).tolist())]}})
    rule = ctx.rule_source("hole_to_bend_thickness_factor") or "hole_to_bend_thickness_factor"
    return _row(ctx, "hole_to_bend", findings,
                "No hole lies beside a bend." if nearest is None else
                f"The nearest hole is {nearest:.2f} mm from the start of a bend.",
                rule="hole_to_bend_thickness_factor",
                limits={"minimum_mm": max(factor * b.thickness + b.radius for b in bends)},
                metrics={"holes_checked": len(openings), "nearest_mm": nearest},
                fix_ops=[fix_proposal("Move the hole away from the bend", [op], rule=rule, kind="edit_feature")
                         for op in ops],
                assumptions=["Round holes and rounded slot ends are measured; square cutouts are not."])


def _k_factor(ctx):
    low, high = num(ctx.rule("k_factor_min")), num(ctx.rule("k_factor_max"))
    if low is None or high is None or low > high:
        raise DfmEvidenceError("invalid k_factor_min/k_factor_max rules")
    records = _records(ctx)
    if not records:
        if _bends(ctx):
            return not_applicable("k_factor", "The bends carry no K-factor: they were not made with sheet metal "
                                              "features, so the shop works out the flat size.")
        return _no_bends("k_factor")
    findings, ops, values = [], [], []
    for record in records:
        t, r = _positive(record.get("thickness_mm"), "thickness"), _positive(record.get("radius_mm"), "bend radius")
        angle = _positive(record.get("angle_deg"), "bend angle")
        allowance = _positive(record.get("bend_allowance_mm"), "bend allowance")
        k = (allowance / math.radians(angle) - r) / t
        values.append(k)
        if low - 1e-6 <= k <= high + 1e-6:
            continue
        target = min(high, max(low, k))
        findings.append(("warn", abs(k - target), f"The K-factor is {k:.3f}; shops use {low:g} to {high:g}, so the flat "
                         "pattern comes out the wrong size.",
                         region(built_by=[record.get("feature_id")], centroid=record.get("start"), k_factor=k),
                         f"Set the K-factor between {low:g} and {high:g}, or to the value the shop gives."))
        ops.append(op_edit_param(record["feature_id"], k_factor=target))
    rule = ctx.rule_source("k_factor_min") or "k_factor_min"
    return _row(ctx, "k_factor", findings, f"The K-factor is {min(values):.3f} to {max(values):.3f}; shops use {low:g} to {high:g}.",
                rule="k_factor_min", limits={"minimum": low, "maximum": high}, metrics={"k_factor": values[0]},
                fix_ops=[fix_proposal("Set a usual K-factor", ops, rule=rule, kind="edit_feature")] if ops else [])


def _is_corner_blend(entities, center, radius):
    """Whether a bore-like face meets the plane in less than half a circle.

    That is the rounded corner of a pocket, not a hole. Slot ends (half circles) count as holes.
    """
    for entity in entities:
        if (entity.get("type") != "arc" or abs(entity["radius"] - radius) > 1e-4
                or math.dist(entity["center"], center) > 1e-4):
            continue
        sweep = entity["end"] - entity["start"]
        if (sweep if entity.get("ccw", True) else -sweep) % 360 < 179:
            return True
    return False


def _centred(entity, point):
    return entity.get("type") in ("arc", "circle") and math.dist(entity["center"], point) < 1e-4


def _edge_distance(entity, point):
    """Distance from a point to one line, arc or circle of a face outline."""
    kind = entity.get("type")
    if kind == "line":
        a, b = entity["p1"], entity["p2"]
        dx, dy = b[0]-a[0], b[1]-a[1]
        length2 = dx*dx + dy*dy
        if length2 <= 0:
            raise ValueError("zero-length boundary edge")
        t = max(0, min(1, ((point[0]-a[0])*dx + (point[1]-a[1])*dy) / length2))
        return math.hypot(point[0]-a[0]-t*dx, point[1]-a[1]-t*dy)
    if kind not in ("arc", "circle"):
        raise ValueError(f"unsupported outline edge {kind}")
    center, radius = entity["center"], entity["radius"]
    if kind == "arc":
        start, end = entity["start"], entity["end"]
        if not entity.get("ccw", True):
            start, end = end, start
        angle = math.degrees(math.atan2(point[1]-center[1], point[0]-center[0]))
        if (angle - start) % 360 > (end - start) % 360:
            return min(math.dist(point, [center[0] + radius * math.cos(math.radians(a)),
                                         center[1] + radius * math.sin(math.radians(a))]) for a in (start, end))
    return abs(math.dist(point, center) - radius)


def _on_bend(bends, origin, u, v, line):
    """Whether an outline edge is the tangent line where its flat meets a bend."""
    ends = [np.asarray(origin) + p[0] * np.asarray(u) + p[1] * np.asarray(v) for p in (line["p1"], line["p2"])]
    return any(all(abs((e - b.point) @ side.away) < 1e-4
                   and min(abs(-(e - b.point) @ side.normal - depth) for depth in (b.radius, b.zone)) < 1e-4 for e in ends)
               for b in bends for side in b.sides)


def _hole_to_edge(ctx):
    machining = ctx.process in ("cnc_mill", "lathe")
    key = "hole_to_edge_diameter_factor" if machining else "hole_to_edge_thickness_factor"
    factor = _positive(ctx.rule(key), key)
    source = ctx.rule_source(key)
    if not source:
        raise DfmEvidenceError("hole-to-edge rule has no citation")
    thickness = None if machining else _thickness(ctx)
    bends = [] if machining else _bends(ctx)
    faces = ctx.faces()
    if len({f.get("body") for f in faces if f.get("body") is not None}) > 1:
        raise DfmEvidenceError("face-wire measurement currently supports a single body")
    by_sid = {f.get("sid"): f for f in faces if f.get("sid")}
    graph = cb.call("doc_adjacency", {"doc_id": ctx.doc_id}) or {}
    adjacent = {}  # in the model's order: of two equally near faces, every run names the same one
    for edge in graph.get("edges") or []:
        pair = edge.get("between_sids") or []
        if len(pair) == 2:
            adjacent.setdefault(pair[0], {})[pair[1]] = None
            adjacent.setdefault(pair[1], {})[pair[0]] = None
    bent = {sid for b in bends for sid in b.faces}
    bores = [f for f in faces if f.get("surf") == "cylinder" and f.get("concavity") == "bore" and f.get("sid") not in bent]
    if not bores:
        if not faces:
            raise DfmEvidenceError("no cylindrical bore faces were identified")
        return not_applicable("hole_edge_distance" if machining else "hole_to_edge", "The part has no round holes.")
    measurements, incomplete, corners = [], 0, 0
    wires_of = {}
    for bore in bores:
        found, corner = [], False
        try:
            axis = _unit(bore.get("axis"))
            origin = _vector(bore.get("axis_point"))
            radius = _positive(bore.get("radius"), "hole radius")
            for sid in adjacent.get(bore.get("sid"), ()):
                face = by_sid.get(sid, {})
                if face.get("surf") not in ("plane", "flat"):
                    continue
                try:
                    if abs(abs(_dot(axis, _unit(face.get("normal")))) - 1) > 1e-6:
                        continue
                    if sid not in wires_of:  # a plate's holes share its two faces
                        wires_of[sid] = cb.call("doc_face_wires", {"doc_id": ctx.doc_id, "face": {"sid": sid}}) or {}
                    wires = wires_of[sid]
                    if wires.get("approx"):
                        continue
                    matrix = wires.get("plane_frame")
                    if not isinstance(matrix, list) or len(matrix) < 16:
                        continue
                    frame_origin = [matrix[3], matrix[7], matrix[11]]
                    u, v = [matrix[0], matrix[4], matrix[8]], [matrix[1], matrix[5], matrix[9]]
                    delta = [x-y for x, y in zip(origin, frame_origin)]
                    point = [_dot(delta, u), _dot(delta, v)]
                    outer = next((w for w in wires.get("wires") or [] if w.get("outer")), None)
                    entities = {e.get("id"): e for e in wires.get("entities") or []}
                    if _is_corner_blend(entities.values(), point, radius):
                        corner = True
                        break
                    boundary = [entities.get(i) for i in (outer or {}).get("entity_ids", [])]
                    if not boundary or any(not e for e in boundary):
                        continue
                    if any(_centred(e, point) for e in boundary):
                        corner = True  # the bore of a round part: min_wall measures that ring
                        break
                    # The line where a flat runs into a bend is no edge: hole_to_bend measures that.
                    distances = [_edge_distance(e, point) for e in boundary
                                 if not (e.get("type") == "line" and _on_bend(bends, frame_origin, u, v, e))]
                    if distances:
                        found.append((min(distances) - radius, face))
                except (ValueError, KeyError, TypeError):
                    continue
        except DfmEvidenceError:
            incomplete += 1
            continue
        if corner:
            corners += 1
            continue
        if not found:
            incomplete += 1
            continue
        distance, face = min(found, key=lambda item: item[0])
        # The machining rule counts from the hole's centre, the sheet rule from its edge.
        threshold = (2 * factor - 1) * radius if machining else factor * thickness
        measurements.append((distance, threshold, region(faces=[bore.get("sid"), face.get("sid")],
            built_by=[bore.get("owner_feature"), face.get("owner_feature")],
            centroid=bore.get("centroid"), hole_edge_distance_mm=distance, minimum_mm=threshold)))
    if corners == len(bores):
        return not_applicable("hole_edge_distance" if machining else "hole_to_edge",
                              "No holes near an edge: the concave cylinders are rounded pocket corners or the bore of a round part.")
    findings = sorted((item for item in measurements if item[0] < item[1]), key=lambda x: x[0])
    if not findings and incomplete:
        raise DfmEvidenceError(f"{incomplete} bore faces do not open on a flat face with a line and arc outline")
    if not measurements:
        raise DfmEvidenceError("no hole-to-edge distance could be measured")
    return make_row("hole_edge_distance" if machining else "hole_to_edge", "warn" if findings else "pass",
                    f"{len(findings)} of {len(measurements)} holes are close to the part edge; the least material between "
                    f"hole and edge is {findings[0][0]:.2f} mm, recommended {findings[0][1]:.2f} mm" if findings
                    else "Identified bores meet the screened edge distance",
                    basis="cylindrical bore adjacency and exact planar outlines of lines and arcs",
                    confidence="measured",
                    assumptions=["Only single-body holes on planar faces outlined by lines and arcs are assessed."]
                                + ([f"{incomplete} bore faces could not be assessed."] if incomplete else []),
                    metrics={"holes_checked": len(measurements), "holes_unassessed": incomplete},
                    limits={("diameter_factor" if machining else "minimum_mm"):
                            factor if machining else factor * thickness},
                    regions=[r for _, _, r in findings[:ctx.limit]],
                    omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
                    fix=["Move the hole farther from the part edge."] if findings else [], rule=source)


def rows(ctx, names):
    producers = {"sheet_thickness": _sheet_thickness, "bend_radius": _bend_radius, "flange_length": _flange_length,
                 "bend_relief": _bend_relief, "hole_size": _hole_size, "hole_to_bend": _hole_to_bend,
                 "hole_to_edge": _hole_to_edge, "k_factor": _k_factor}
    out = []
    for name in names:
        try:
            row = producers[name](ctx)
            if row.get("fix_ops"):
                if ctx.options.get("verify_fixes", True):
                    from services.mcp.dfm_fix_verify import verify_row_fixes
                    row = verify_row_fixes(ctx, row, lambda fresh: producers[name](fresh))
                else:
                    row["fix_ops"] = []
            out.append(row)
        except MissingRule as exc:  # the process table leaves out limits nobody published
            out.append(not_applicable(name, str(exc)))
        except Exception as exc:  # noqa: BLE001 - each missing source affects only its own row
            out.append(not_evaluated(name, str(exc) or exc.__class__.__name__))
    return out
