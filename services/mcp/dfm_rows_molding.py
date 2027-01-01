"""Molding screens using a supplied/profile pull and cited process-profile limits.

Depth peeling is a finite-resolution two-sided straight-pull screen, not a mold
parting-line or side-action solver. Draft is judged for two halves opening along
the pull.
"""
from __future__ import annotations

import numpy as np

from services.mcp import core_bridge as cb
from services.dfam.geometry import BuildGeometry, depth_peel
from services.mcp.dfm_common import (
    DfmEvidenceError, MissingRule, fix_proposal, make_row,
    not_applicable, not_evaluated, num, op_edit_param, op_fillet, region, unit,
)

PROCESSES = frozenset({"injection", "cast"})
CHECKS = ("draft", "undercuts", "molding_wall", "rib_thickness_ratio",
          "boss_wall_ratio", "wall_uniformity", "corner_radius_molded")


def _rule(ctx, key):
    value = num(ctx.rule(key))
    source = ctx.rule_source(key)
    if value is None or value <= 0 or not source:
        raise DfmEvidenceError(f"{key} requires a positive numeric rule and cited rule source")
    return value, source


def _pull(ctx):
    if ctx.direction_source not in ("caller", "profile", "build_dir"):
        raise DfmEvidenceError("a pull_dir or build_dir is required; mold orientation is not assumed")
    try:
        return unit(ctx.direction)
    except ValueError as exc:
        raise DfmEvidenceError(str(exc)) from exc


def _pull_assumption(ctx):
    return {"caller": "Pull direction explicitly supplied by the caller.",
            "profile": "Pull direction taken from the process profile.",
            "build_dir": "The supplied build direction is used as an inferred mold pull."}[ctx.direction_source]


def _geometry(ctx):
    direction = _pull(ctx)
    return BuildGeometry(ctx.mesh(), direction)


def _face(mesh, triangle):
    index = int(mesh.tri_face[int(triangle)])
    if index < 0:
        return None, None
    face = mesh.faces[index]
    return face.sid, face.owner_feature


def _undercut(ctx):
    geom = _geometry(ctx)
    footprint = geom.bounds[1, :2] - geom.bounds[0, :2]
    # Sampling resolution, not a manufacturing rule. The cap bounds raster work.
    pitch = max(float(np.max(footprint)) / 200.0, 1e-6)
    peel = depth_peel(geom, cell=pitch, max_cells=40000)
    active = np.flatnonzero(peel._active_surface)
    if not len(active):
        raise DfmEvidenceError("depth peel found no material crossings")
    cells = peel.cells[active]
    starts = np.flatnonzero(np.r_[True, cells[1:] != cells[:-1]])
    ends = np.r_[starts[1:], len(active)]
    if any((end - start) % 2 for start, end in zip(starts, ends)):
        raise DfmEvidenceError("depth peel has unpaired material crossings; mesh may be open or misoriented")
    findings = {}
    crossing_count = 0
    for start, end in zip(starts, ends):
        # Internal surfaces cannot be reached by either straight-pulling mold half.
        for hit in active[start + 1:end - 1] if end - start > 2 else ():
            crossing_count += 1
            sid, owner = _face(geom.mesh, peel.tri[hit])
            key = (sid, owner, int(peel.tri[hit]) if sid is None else None)
            if key not in findings:
                xy = peel.xy_for_cells([peel.cells[hit]])[0]
                point = geom.model_points([[xy[0], xy[1], peel.z[hit]]])[0]
                findings[key] = region(faces=[sid], built_by=[owner], centroid=point)
    locations = list(findings.values())
    return make_row(
        "undercuts", "fail" if findings else "pass",
        f"{crossing_count} sampled internal crossings obstruct opposed straight pulls" if findings
        else "No internal crossing found in sampled straight-pull columns",
        basis="signed depth peel along selected pull", confidence="geometry_heuristic",
        assumptions=[_pull_assumption(ctx),
                     "Opposed straight-pulling mold halves; no side actions or parting geometry are modeled.",
                     "A finite mesh and center-sampled grid may miss narrow features."],
        metrics={"pull_dir": _pull(ctx), "direction_source": ctx.direction_source, "pitch_mm": float(peel.cell),
                 "sampled_columns": len(starts), "internal_crossings": crossing_count},
        regions=locations[:ctx.limit], omitted=max(0, len(locations) - ctx.limit), detail=ctx.detail,
        fix=["Change the obstructing geometry or design a side action and parting scheme."] if findings else [])


def _draft(ctx):
    geom = _geometry(ctx)
    draft = ctx.params.get("draft") or {}
    minimum = num(draft.get("min_deg")) if isinstance(draft, dict) else None
    source = ctx.rule_source("draft.min_deg") or ctx.rule_source("draft_min_deg")
    if minimum is None or minimum <= 0 or not source:
        raise DfmEvidenceError("draft.min_deg needs a positive value and cited rule source")
    # End caps normal to pull need no draft. Either mold half may release a face, so its taper
    # counts whichever way it leans; a face neither half can leave is an undercut.
    dots = np.clip(geom.normals[:, 2], -1.0, 1.0)
    angles = np.degrees(np.arcsin(np.abs(dots)))
    side = np.abs(dots) < 1.0 - 1e-10
    if not np.any(side):
        raise DfmEvidenceError("mesh has no draft-bearing side facets")
    mesh = geom.mesh
    corners = mesh.vertices[mesh.triangles]
    areas = np.linalg.norm(np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0]), axis=1) / 2
    heights = corners @ np.asarray(_pull(ctx), dtype=float)
    per_depth = num(ctx.rule_or_none("draft_min_deg_per_mm_depth")) or 0.0
    low, shallow, checked = [], [], 0
    for index in np.unique(mesh.tri_face[side]):
        own = np.flatnonzero(side & (mesh.tri_face == index))
        depth = float(np.ptp(heights[own]))
        needed = max(minimum, per_depth * depth)
        weak = own[angles[own] < needed - 1e-6]
        checked += 1
        # A curved face passes through zero draft where the mold parts; that thin band is fine.
        if areas[weak].sum() <= 0.1 * areas[own].sum():
            continue
        draft_deg = float(np.average(angles[weak], weights=areas[weak]))
        sid, owner = _face(mesh, own[0])
        found = region(faces=[sid], built_by=[owner],
                       centroid=np.average(corners[weak].mean(axis=1), axis=0, weights=areas[weak]).tolist(),
                       draft_deg=draft_deg, required_deg=needed, depth_mm=depth)
        (low if draft_deg < minimum - 1e-6 else shallow).append(found)
    findings = sorted(low, key=lambda f: -f["depth_mm"]) + sorted(shallow, key=lambda f: -f["depth_mm"])
    parts = ([f"{len(low)} faces have less than {minimum:g} deg draft"] if low else []) + (
        [f"{len(shallow)} deep faces have less than 1 deg draft per {1 / per_depth:.4g} mm of depth"] if shallow else [])
    return make_row(
        "draft", "fail" if low else "warn" if shallow else "pass",
        "; ".join(parts) + "." if parts else f"All {checked} side faces have at least the {minimum:g} deg draft they need.",
        basis="tessellated surface normals and face depth along the pull", confidence="geometry_heuristic",
        assumptions=[_pull_assumption(ctx),
                     "Two mold halves opening along the pull; each face leaves with the half it tapers towards.",
                     "Perpendicular end caps are excluded; tessellation approximates curved faces."],
        metrics={"pull_dir": _pull(ctx), "direction_source": ctx.direction_source, "side_faces": checked,
                 "min_draft_deg": min((f["draft_deg"] for f in findings), default=float(angles[side].min()))},
        limits={"min_draft_deg": minimum, **({"draft_deg_per_mm_depth": per_depth} if per_depth else {})}, rule=source,
        regions=findings[:ctx.limit], omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
        fix=["Taper these faces along the pull (draft feature), or choose another pull_dir."] if findings else [])


def _thickness(ctx, threshold):
    from services.mcp.cad_eval_tools import _eval_thickness_all_bodies
    result, _ = _eval_thickness_all_bodies(ctx.doc_id, threshold)
    if not isinstance(result, dict) or result.get("ok") is False:
        raise DfmEvidenceError("inscribed-sphere wall thickness evaluation failed")
    minimum = num(result.get("min_thickness_mm"))
    maximum = num(result.get("max_thickness_mm"))
    if minimum is None or minimum <= 0 or maximum is None or maximum <= 0:
        raise DfmEvidenceError("inscribed-sphere wall thickness has no measured minimum and maximum")
    return result, minimum, maximum


def _wall_regions(ctx, result):
    faces = {(int(f.get("body") or 1), int(f["topo"])): f
             for f in ctx.faces() if f.get("topo") is not None}
    out = []
    for item in result.get("thin_regions") or []:
        found = [faces.get((int(item.get("body") or 1), int(fid)), {})
                 for fid in item.get("face_ids") or []]
        point = item.get("centroid") or item.get("at")
        out.append(region(faces=[f.get("sid") for f in found],
                          built_by=[f.get("owner_feature") for f in found], centroid=point,
                          thickness_mm=num(item.get("min_thickness_mm"))))
    if not out:
        sample = result.get("minimum_sample") or {}
        face_id = sample.get("face_id")
        point = sample.get("at")
        if face_id is not None and point is not None:
            face = faces.get((int(sample.get("body") or 1), int(face_id)), {})
            out.append(region(faces=[face.get("sid")], built_by=[face.get("owner_feature")],
                              centroid=point, thickness_mm=num(result.get("min_thickness_mm"))))
    return out


def _wall_material(ctx):
    # The currently published profile wall tables are for ABS injection and
    # light-alloy sand casting, not generic plastic or all cast metals.
    key = ctx.material_key()
    if ctx.process == "injection" and key != "abs":
        raise DfmEvidenceError(f"The published wall range is for ABS; there is none here for {key!r}. "
                               "Compare wall_thickness with your supplier's range for it.")
    if ctx.process == "cast" and not key.startswith(("alu", "magnesium")):
        raise DfmEvidenceError(f"The published sand-casting wall is for light alloys; there is none here for {key!r}.")
    return key


def _wall(ctx):
    minimum, source = _rule(ctx, "wall_min_mm")
    material = _wall_material(ctx)
    result, actual_min, actual_max = _thickness(ctx, minimum)
    maximum = ctx.rule_or_none("wall_max_mm")
    if maximum is not None:
        maximum, max_source = _rule(ctx, "wall_max_mm")
        source += "; " + max_source
    low = actual_min < minimum
    high = maximum is not None and actual_max > maximum
    found = _wall_regions(ctx, result) if low else []
    status = "fail" if low else "warn" if high else "pass"
    return make_row("molding_wall", status,
                    "; ".join(([f"thinnest wall {actual_min:.2f} mm is below the {minimum:g} mm minimum"] if low else [])
                              + ([f"thickest section {actual_max:.2f} mm is above the {maximum:g} mm maximum, "
                                  "which risks sink marks and voids"] if high else []))
                    or f"walls measure {actual_min:.2f} to {actual_max:.2f} mm, within the process range",
                    basis="mesh inscribed-sphere thickness", confidence="geometry_heuristic",
                    assumptions=["Inscribed-sphere thickness is a mesh-based screen; where walls meet it reads thicker than the wall."],
                    metrics={"min_thickness_mm": actual_min, "max_thickness_mm": actual_max,
                             "applied_material": material},
                    limits={"wall_min_mm": minimum, **({"wall_max_mm": maximum} if maximum else {})},
                    regions=found[:ctx.limit], omitted=max(0, len(found) - ctx.limit), detail=ctx.detail,
                    fix=(["Thicken the thin regions."] if low else [])
                        + (["Core out thick sections to an even wall with ribs; wall_uniformity locates them."] if high else []),
                    rule=source)


def _wall_samples(ctx):
    """``(thickness, body, face, points, nominal)`` of every surface triangle, thinnest first;
    ``nominal`` is their area-weighted median."""
    return ctx._memo("wall_samples", lambda: _measured_wall_samples(ctx))


def _measured_wall_samples(ctx):
    from services.mcp.cad_eval_tools import _eval_thickness_all_bodies

    try:
        _, fields = _eval_thickness_all_bodies(ctx.doc_id, 0)
        parts = []
        for body_no, read in fields:
            field = read()
            for scalar in field.get("scalars") or []:
                if scalar.get("name") != "thickness":
                    continue
                body = next((b for b in field.get("bodies") or []
                             if b["body_id"] == scalar.get("body_id")), None)
                if body is None:
                    continue
                vertices = np.asarray(body["pos"], dtype=float).reshape(-1, 3)
                triangles = np.asarray(body["idx"], dtype=int).reshape(-1, 3)
                values = np.asarray(scalar["values"], dtype=float)
                if len(values) != len(vertices):
                    continue
                tri_faces = np.zeros(len(triangles), dtype=int)
                for face in body["faces"]:
                    start = face["first_tri"]
                    tri_faces[start:start + face["tri_count"]] = face["face_id"]
                xyz = vertices[triangles]
                area = np.linalg.norm(np.cross(xyz[:, 1] - xyz[:, 0], xyz[:, 2] - xyz[:, 0]), axis=1) / 2
                thick = values[triangles].mean(axis=1)
                kept = np.isfinite(thick) & (thick > 0) & (area > 0)
                parts.append((thick[kept], area[kept], np.full(int(kept.sum()), int(body_no)),
                              tri_faces[kept], xyz[kept].mean(axis=1)))
    except Exception as exc:
        raise DfmEvidenceError(f"thickness field unavailable: {exc}") from exc
    if not sum(len(p[0]) for p in parts):
        raise DfmEvidenceError("thickness field contains no finite surface samples")
    thick, area, body, face, points = (np.concatenate(column) for column in zip(*parts))
    order = np.argsort(thick, kind="stable")
    areas = np.cumsum(area[order])
    nominal = float(thick[order][int(np.searchsorted(areas, areas[-1] / 2))])
    return thick[order], body[order], face[order], points[order], nominal


def _nominal_wall(ctx):
    """``(wall, assumption)``: the caller's target_wall_mm, else the wall most of the part has."""
    target = ctx.options.get("target_wall_mm")
    if target is not None:
        if (num(target) or 0) <= 0:
            raise DfmEvidenceError("target_wall_mm must be positive")
        return num(target), "target_wall_mm is the adjacent nominal wall thickness."
    try:
        nominal = _wall_samples(ctx)[-1]
    except DfmEvidenceError as exc:
        raise DfmEvidenceError(f"pass target_wall_mm: the nominal wall could not be measured ({exc})") from exc
    return nominal, f"The nominal wall is the measured median, {nominal:.2f} mm; pass target_wall_mm to use another."


def _uniformity(ctx):
    table = ctx.rule("wall_uniformity_deviation_by_material")
    source = ctx.rule_source("wall_uniformity_deviation_by_material")
    key = ctx.material_key()
    deviation = num(table.get(key)) if isinstance(table, dict) else None
    if deviation is None or not 0 < deviation < 1 or not source:
        raise DfmEvidenceError(f"no cited uniformity rule for {key!r}; known: {', '.join(sorted(table)) if isinstance(table, dict) else 'none'}")
    thick, bodies, face_ids, points, nominal = _wall_samples(ctx)
    lower, upper = nominal * (1 - deviation), nominal * (1 + deviation)
    face_map = {(int(f.get("body") or 1), int(f["topo"])): f
                for f in ctx.faces() if f.get("topo") is not None}
    # The worst triangle of every face that leaves the range.
    outside = np.flatnonzero((thick < lower) | (thick > upper))
    score = np.abs(thick[outside] / nominal - 1)
    findings, seen = [], set()
    for i in outside[np.argsort(-score, kind="stable")]:
        place = (int(bodies[i]), int(face_ids[i]))
        if place in seen:
            continue
        seen.add(place)
        face = face_map.get(place, {})
        findings.append(region(faces=[face.get("sid")], built_by=[face.get("owner_feature")],
                               centroid=points[i].tolist(), thickness_mm=float(thick[i]), nominal_wall_mm=nominal))
    return make_row(
        "wall_uniformity", "warn" if findings else "pass",
        f"{len(findings)} faces differ more than {deviation:.0%} from the {nominal:.2f} mm nominal wall" if findings
        else "Sampled thicknesses are within the material's nominal-wall variation",
        basis="area-weighted median of inscribed-sphere thickness field triangles",
        confidence="geometry_heuristic",
        assumptions=["Median sampled surface thickness approximates nominal wall; fillets, bosses and non-wall geometry can affect the field.",
                     "Finite tessellation may miss local variations; confirm by sectional analysis."],
        metrics={"nominal_wall_mm": nominal, "sampled_triangles": len(thick), "material": key},
        limits={"minimum_mm": lower, "maximum_mm": upper, "deviation_fraction": deviation},
        regions=findings[:ctx.limit], omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
        fix=["Core out thick regions or transition wall thickness gradually."] if findings else [], rule=source)


def _rib(ctx):
    ribs = [f for f in ctx.features() if f.get("type") == "rib" and not f.get("suppressed")]
    if not ribs:
        if not ctx.faces():
            raise DfmEvidenceError("The part has no faces to measure.")
        return not_applicable("rib_thickness_ratio", "No rib feature. Ribs drawn as extrusions are not recognised; wall_uniformity screens their thickness.")
    ratio, source = _rule(ctx, "rib_thickness_ratio_max")
    nominal, assumed = _nominal_wall(ctx)
    matches = ctx.faces()
    findings, missing = [], []
    for feature in ribs:
        fid = feature.get("id")
        thickness = num((feature.get("params") or {}).get("thickness"))
        associated = [f for f in matches if f.get("owner_feature") == fid]
        located = next((f for f in associated if f.get("centroid") is not None), None)
        if thickness is None or thickness <= 0 or not fid or located is None:
            missing.append(str(fid or "unknown"))
            continue
        if thickness > nominal * ratio:
            findings.append((feature, thickness, associated, located))
    if not findings and missing:
        raise DfmEvidenceError("rib thickness or face location unavailable for " + ", ".join(missing))
    regions = [region(faces=[f.get("sid") for f in fs], built_by=[feature["id"]],
                      centroid=loc["centroid"], thickness_mm=thickness,
                      ratio=thickness / nominal) for feature, thickness, fs, loc in findings]
    proposals = [fix_proposal("Reduce rib thickness", [op_edit_param(feature["id"], thickness=nominal * ratio)],
                              rule=source, kind="edit_feature")
                 for feature, _, _, _ in findings[:ctx.limit]]
    status = "fail" if findings else "pass"
    note = f"{len(findings)} authored ribs exceed the thickness ratio" if findings else "Authored rib thicknesses meet the ratio"
    if missing:
        note += "; some ribs could not be evaluated: " + ", ".join(missing)
    return make_row("rib_thickness_ratio", status, note, basis="authored rib thickness / caller nominal wall",
                    confidence="authored_params", assumptions=[assumed,
                    "Only authored rib features are classified; rib height is not inferred from an unconstrained sketch."],
                    metrics={"nominal_wall_mm": nominal, "ribs_checked": len(ribs) - len(missing)},
                    limits={"rib_thickness_ratio_max": ratio}, rule=source,
                    regions=regions[:ctx.limit], omitted=max(0, len(regions) - ctx.limit), detail=ctx.detail,
                    fix=["Reduce the rib root thickness or change the adjacent nominal wall."] if findings else [],
                    fix_ops=proposals)


def _boss_wall(ctx):
    ratio, source = _rule(ctx, "boss_wall_ratio_max")
    faces = ctx.faces()
    if not faces:
        raise DfmEvidenceError("The part has no faces to measure.")
    graph = cb.call("doc_adjacency", {"doc_id": ctx.doc_id}) or {}
    neighbors = {}
    for edge in graph.get("edges") or []:
        pair = edge.get("between_sids") or []
        if len(pair) == 2:
            neighbors.setdefault(pair[0], set()).add(pair[1])
            neighbors.setdefault(pair[1], set()).add(pair[0])
    planar = {f.get("sid") for f in faces if f.get("surf") in ("plane", "flat")}
    bosses = [f for f in faces if f.get("surf") == "cylinder" and f.get("concavity") == "boss"]
    bores = [f for f in faces if f.get("surf") == "cylinder" and f.get("concavity") == "bore"]
    measured = []
    for boss in bosses:
        for bore in bores:
            if (not boss.get("sid") or not bore.get("sid") or boss.get("body") != bore.get("body")
                    or not (neighbors.get(boss["sid"], set()) & neighbors.get(bore["sid"], set()) & planar)):
                continue
            try:
                axis = np.asarray(unit(boss.get("axis")))
                bore_axis = np.asarray(unit(bore.get("axis")))
                offset = np.asarray(boss.get("axis_point"), dtype=float) - np.asarray(bore.get("axis_point"), dtype=float)
                outside, inside = num(boss.get("radius")), num(bore.get("radius"))
                if (offset.shape != (3,) or not np.all(np.isfinite(offset))
                        or abs(abs(float(axis @ bore_axis)) - 1) > 1e-6
                        or np.linalg.norm(np.cross(axis, offset)) > 1e-6
                        or outside is None or inside is None or inside <= 0 or outside <= inside
                        or boss.get("centroid") is None):
                    continue
            except (ValueError, TypeError):
                continue
            wall = outside - inside
            measured.append((wall, dict(faces=[boss["sid"], bore["sid"]],
                built_by=[boss.get("owner_feature"), bore.get("owner_feature")],
                centroid=boss["centroid"], boss_wall_mm=wall)))
    area = {f.get("sid"): num(f.get("area_or_len")) or 0.0 for f in faces}
    total = sum(area.values())
    # A round housing is itself a coaxial pair, and its wall is the nominal one, not a boss.
    measured = [(wall, r) for wall, r in measured
                if not total or sum(area[sid] for sid in r["faces"]) < total / 2]
    if not measured:
        return not_applicable("boss_wall_ratio", "The part has no hollow round boss.")
    nominal, assumed = _nominal_wall(ctx)
    findings = sorted((item for item in measured if item[0] > ratio * nominal),
                      key=lambda item: item[0], reverse=True)
    return make_row(
        "boss_wall_ratio", "warn" if findings else "pass",
        f"{len(findings)} of {len(measured)} boss walls are thicker than {ratio:.0%} of the {nominal:.2f} mm wall, "
        "which risks sink marks" if findings
        else "Screened boss walls meet the nominal-wall ratio",
        basis="coaxial cylindrical boss and bore sharing an end face",
        confidence="geometry_heuristic",
        assumptions=[assumed,
                     "Only coaxial annular bosses with an identifiable planar end are screened."],
        metrics={"bosses_checked": len(measured), "nominal_wall_mm": nominal},
        limits={"boss_wall_ratio_max": ratio}, regions=[
            region(**r, nominal_wall_mm=nominal, wall_ratio=wall / nominal) for wall, r in findings[:ctx.limit]],
        omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail, rule=source,
        fix=["Core the boss or adjust its outer diameter to reduce wall thickness."] if findings else [])


def _corner(ctx):
    ratio, source = _rule(ctx, "internal_corner_radius_wall_ratio")
    if ctx.options.get("status_only") and any(
            e.get("kind") == "concave" and e.get("mid") is not None
            for e in ctx.edge_analysis(kinds=("concave",))["edges"]):
        return make_row("corner_radius_molded", "warn", "A sharp internal corner is below any radius.",
                        basis="concave B-rep edges", confidence="geometry_heuristic")
    nominal, assumed = _nominal_wall(ctx)
    minimum = nominal * ratio
    analysis = ctx.edge_analysis(kinds=("concave",))
    if analysis.get("truncated"):
        raise DfmEvidenceError("concave edge analysis is truncated")
    findings, proposals, missing = [], [], False
    for edge in analysis.get("edges") or []:
        if edge.get("kind") != "concave":
            continue
        point = edge.get("mid")
        if point is None:
            missing = True
            continue
        owners = [edge.get("owner_feature")]
        findings.append(region(faces=edge.get("faces"), built_by=owners, centroid=point,
                               radius_mm=0.0))
        proposals.append(fix_proposal("Round the internal corner",
                                      [op_fillet("Mold corner", minimum, [point])],
                                      rule=source, kind="fillet"))
    for blend in analysis.get("concave_blends") or []:
        radius = num(blend.get("radius_mm"))
        face = ctx.face(blend.get("face_sid")) or {}
        if radius is None or face.get("centroid") is None:
            missing = True
            continue
        if radius < minimum:
            findings.append(region(faces=[blend.get("face_sid")],
                                   built_by=[blend.get("owner_feature") or face.get("owner_feature")],
                                   centroid=face["centroid"], radius_mm=radius))
    if missing and not findings:
        raise DfmEvidenceError("one or more concave corners lack radius or location evidence")
    return make_row(
        "corner_radius_molded", "warn" if findings else "pass",
        f"{len(findings)} internal corners fall below the recommended {minimum:.3g} mm radius" if findings
        else "Measured internal corners meet the recommended radius",
        basis="concave B-rep edges and blend radii", confidence="geometry_heuristic",
        assumptions=[assumed,
                     "Only identified concave edges and concave blends are evaluated."]
                    + (["Some corners lack radius or location evidence."] if missing else []),
        metrics={"nominal_wall_mm": nominal}, limits={"min_radius_mm": minimum}, rule=source,
        regions=findings[:ctx.limit], omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
        fix=["Increase the internal corner radius."] if findings else [],
        fix_ops=proposals[:ctx.limit])


def rows(ctx, names):
    handlers = {"draft": _draft, "undercuts": _undercut, "molding_wall": _wall,
                "rib_thickness_ratio": _rib, "boss_wall_ratio": _boss_wall,
                "wall_uniformity": _uniformity, "corner_radius_molded": _corner}
    result = []
    for name in names:
        try:
            row = handlers[name](ctx)
            if row.get("fix_ops"):
                if ctx.options.get("verify_fixes", True):
                    from services.mcp.dfm_fix_verify import verify_row_fixes
                    row = verify_row_fixes(ctx, row, lambda fresh: handlers[name](fresh))
                else:
                    row["fix_ops"] = []
            result.append(row)
        except MissingRule as exc:  # the process table leaves out limits nobody published
            result.append(not_applicable(name, str(exc)))
        except (DfmEvidenceError, ValueError) as exc:
            result.append(not_evaluated(name, str(exc)))
        except Exception as exc:  # keep failures isolated to the requested check
            result.append(not_evaluated(name, f"molding evidence unavailable: {exc}"))
    return result
