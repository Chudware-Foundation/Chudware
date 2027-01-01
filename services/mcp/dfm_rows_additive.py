"""Additive strength screening using measured sharp concave edges and authored pins."""
from __future__ import annotations

import math

from services.mcp.dfm_common import (
    DfmEvidenceError, fix_proposal, make_row, not_applicable, not_evaluated, num, op_fillet, region,
)

PROCESSES = frozenset({"fdm", "sla", "sls", "mjf"})
CHECKS = ("sharp_internal_corners", "layer_anisotropy", "min_pin")


def _sharp(ctx):
    from services.mcp.cad_eval_tools import _eval_thickness_all_bodies
    from services.mcp.dfm_fix_tools import _local_field_min

    data = ctx.edge_analysis(kinds=("concave",))
    # The bottom rim of a drilled hole is sharp by nature and carries little load.
    drilled = {sid for bore in ctx.bores() for sid in bore["faces"]}
    edges = [e for e in data["edges"] if drilled.isdisjoint(e.get("faces") or [])]
    wall = num(ctx.params.get("min_wall_mm"))
    ratio = num(ctx.rule_or_none("internal_corner_radius_wall_ratio"))
    if not edges:
        return make_row("sharp_internal_corners", "pass", "No sharp concave edges found.",
                        basis="B-rep signed edge dihedral", confidence="geometry_heuristic")
    if ratio is None:
        return not_applicable("sharp_internal_corners", f"{len(edges)} sharp inside corners; no corner radius limit is published for {ctx.process}.")
    if wall is None or wall <= 0 or ratio <= 0:
        return not_evaluated("sharp_internal_corners", "Profile needs a positive internal_corner_radius_wall_ratio and minimum wall.")
    components = ctx.components()
    if not components:
        thickness, fields = _eval_thickness_all_bodies(ctx.doc_id, wall)
        spacing = num((thickness.get("measurement_basis") or {}).get("spacing_mm"))
        if not spacing or spacing <= 0:
            return not_evaluated("sharp_internal_corners", "Local wall sampling spacing is unavailable.")
    regions, fixes, trials = [], [], []
    for e in edges[:ctx.limit]:
        at = e.get("mid")
        if not isinstance(at, list) or len(at) != 3:
            continue
        if components:  # an assembly has no features of its own that a fillet could change
            regions.append(region(faces=e.get("faces"), centroid=at, edge_sid=e.get("sid"),
                dihedral_deg=e.get("dihedral_deg"), component=components.get(e.get("body")),
                fix_unavailable_reason="Run dfm_check on this component as its own document to size a fillet."))
            continue
        local, samples = _local_field_min(fields, {"body": e.get("body", 1),
            "bbox": {"min": at, "max": at}}, 2 * spacing)
        finding = region(faces=e.get("faces"), built_by=[e.get("owner_feature")],
            centroid=at, edge_sid=e.get("sid"), dihedral_deg=e.get("dihedral_deg"),
            local_wall_mm=local, local_samples=samples)
        regions.append(finding)
        if ctx.options.get("verify_fixes", True) is False:
            finding["fix_unavailable_reason"] = "Fix verification disabled."
            continue
        if len(regions) > 5:
            finding["fix_unavailable_reason"] = "Fix verification cap reached."
            continue
        if local is None or local <= 0:
            finding["fix_unavailable_reason"] = "No local wall samples."
            continue
        radius = max(ratio * local, 0.5 * local)
        trials.append((finding, radius, op_fillet("Internal strength fillet", radius, [at])))
    for (finding, radius, op), verified in zip(trials, ctx.fix_trials().builds([[t[2]] for t in trials])):
        status = (verified["side_effects"].get("feature_status") or [{}])[-1]
        report = (status.get("data") or {}).get("fillet") or {}
        effective = num((report.get("effective") or {}).get("radius"))
        if (verified["builds"] is not True or effective is None or effective + 1e-9 < radius
                or report.get("selected_edges") != 1 or report.get("covered_edges") != 1):
            finding["fix_unavailable_reason"] = verified.get("error") or "Fillet failed or was clamped below the requested radius."
            finding["fillet_result"] = report
            continue
        fixes.append(fix_proposal("Add internal corner fillet", [op],
            rule=ctx.rule_source("internal_corner_radius_wall_ratio") or "profile internal corner guidance",
            kind="fillet", verified=True, requested_radius_mm=radius,
            effective_radius_mm=effective, adjustment=report.get("adjustment"),
            effect="Built on a detached clone; load and fit remain unverified."))
    return make_row("sharp_internal_corners", "warn", f"{len(edges)} sharp inside corners concentrate stress; round the ones that carry load.",
                    basis="B-rep signed dihedral and sampled local wall; fillet builds on an internal detached clone",
                    confidence="geometry_heuristic", metrics={"sharp_edges": len(edges)},
                    regions=regions, fix_ops=fixes, omitted=max(0, len(edges)-ctx.limit),
                    fix=["Round loaded inside corners to about the wall thickness; corners without load can stay sharp."],
                    detail=ctx.detail, rule=ctx.rule_source("internal_corner_radius_wall_ratio"))


def _pins(ctx):
    threshold = num(ctx.rule_or_none("min_pin_mm"))
    if threshold is None:
        return not_evaluated("min_pin", "Process profile has no sourced minimum pin diameter.")
    if not ctx.faces():
        return not_evaluated("min_pin", "The part has no faces to measure.")
    pins = ctx.pins()
    if not pins:
        return not_applicable("min_pin", "The part has no round pins.")
    bad = sorted((p for p in pins if p["diameter_mm"] < threshold - 1e-6), key=lambda p: p["diameter_mm"])
    found = [region(faces=p["faces"], built_by=[p["built_by"]], centroid=p["centroid"],
                    diameter_mm=p["diameter_mm"], length_mm=p["depth_mm"]) for p in bad]
    return make_row("min_pin", "fail" if bad else "pass", f"{len(bad)} of {len(pins)} round pins are thinner than {threshold:g} mm.",
                    basis="B-rep convex cylindrical faces that go around", confidence="geometry_heuristic",
                    limits={"min_pin_mm": threshold}, regions=found[:ctx.limit], omitted=max(0,len(found)-ctx.limit),
                    fix=["Increase the controlling pin diameter or use an inserted pin."] if bad else [], rule=ctx.rule_source("min_pin_mm"))


def _anisotropy(ctx):
    # Prusa Research, "Modeling with 3D printing in mind", orientation and layer
    # adhesion: https://help.prusa3d.com/article/modeling-with-3d-printing-in-mind_164135
    # This is a geometry screen, not an inference of the actual service load.
    import numpy as np

    mesh = ctx.mesh()
    direction = np.asarray(ctx.direction, dtype=float)
    candidates = []
    evaluated = 0
    if not ctx.faces():
        raise DfmEvidenceError("The part has no faces to measure.")
    round_faces = {sid for pin in ctx.pins() for sid in pin["faces"]}
    by_sid = {}
    for face in ctx.faces():
        by_sid.setdefault(face.get("sid"), face)
    order = np.argsort(mesh.tri_face, kind="stable")
    starts = np.searchsorted(mesh.tri_face[order], np.arange(len(mesh.faces) + 1))
    for index, info in enumerate(mesh.faces):
        face = by_sid.get(info.sid)
        if not face or info.sid not in round_faces:
            continue
        radius = num(face.get("radius"))
        axis = face.get("axis")
        if not radius or not isinstance(axis, (list, tuple)) or len(axis) != 3:
            continue
        axis = np.asarray(axis, dtype=float)
        magnitude = np.linalg.norm(axis)
        triangles = mesh.triangles[order[starts[index]:starts[index + 1]]]
        if not magnitude or not len(triangles):
            continue
        axis /= magnitude
        projected = mesh.vertices[triangles.reshape(-1)] @ axis
        length = float(np.ptp(projected))
        diameter = 2 * radius
        if length <= 0:
            continue
        evaluated += 1
        # More parallel than perpendicular is a geometric distinction, not a
        # material-specific allowable angle or an assertion of a safe orientation.
        alignment = abs(float(axis @ direction))
        if length <= diameter or alignment <= math.sqrt(0.5):
            continue
        in_plane = axis - float(axis @ direction) * direction
        if np.linalg.norm(in_plane) < 1e-10:
            seed = np.eye(3)[int(np.argmin(np.abs(direction)))]
            in_plane = seed - float(seed @ direction) * direction
        in_plane /= np.linalg.norm(in_plane)
        rotation_axis = np.cross(axis, in_plane)
        owner = info.owner_feature
        if not owner and face.get("body") is not None and face.get("topo") is not None:
            pair = [face["body"], face["topo"]]
            owner = next((fid for fid, data in (ctx.tree().get("owner_map") or {}).items()
                          if pair in (data.get("faces") or [])), None)
        rotation_axis /= np.linalg.norm(rotation_axis)
        candidates.append(region(faces=[info.sid], built_by=[owner],
            centroid=face.get("centroid"), axis=axis.tolist(), diameter_mm=diameter,
            length_mm=length, slenderness=length / diameter, build_alignment=alignment,
            suggested_rotation={"axis": rotation_axis.tolist(),
                "angle_deg": math.degrees(math.acos(float(np.clip(axis @ in_plane, -1, 1))))}))
    wall_limit = num(ctx.params.get("min_wall_mm"))
    assembly = bool(ctx.components())
    if assembly and not candidates:
        raise DfmEvidenceError("Thin regions are measured on one part at a time, and this is an assembly: "
                               "run dfm_check on each component as its own document.")
    if wall_limit and wall_limit > 0 and not assembly:
        from services.mcp.cad_eval_tools import _eval_thickness_all_bodies, _wall_thickness_result
        from services.mcp.dfm_fix_tools import _region_points
        try:
            wall_regions = _wall_thickness_result(ctx.doc_id, wall_limit).get("thin_regions") or []
            _, wall_fields = _eval_thickness_all_bodies(ctx.doc_id, wall_limit)
            for thin in wall_regions:
                thickness = num(thin.get("min_thickness_mm"))
                points = _region_points(thin, wall_fields)
                if not thickness or thickness <= 0 or len(points) < 3:
                    continue
                center = points.mean(axis=0)
                _, vectors = np.linalg.eigh((points-center).T @ (points-center))
                axis = vectors[:, -1]
                length = float(np.ptp(points @ axis))
                if length <= thickness:
                    continue
                evaluated += 1
                alignment = abs(float(axis @ direction))
                if alignment <= math.sqrt(0.5):
                    continue
                in_plane = axis - float(axis @ direction) * direction
                if np.linalg.norm(in_plane) < 1e-10:
                    seed = np.eye(3)[int(np.argmin(np.abs(direction)))]
                    in_plane = seed - float(seed @ direction) * direction
                in_plane /= np.linalg.norm(in_plane)
                rotation_axis = np.cross(axis, in_plane)
                rotation_axis /= np.linalg.norm(rotation_axis)
                candidates.append(region(faces=thin.get("faces"),
                    built_by=[x.get("id") for x in thin.get("built_by", []) if isinstance(x, dict)],
                    centroid=center.tolist(), axis=axis.tolist(), section_mm=thickness,
                    length_mm=length, slenderness=length / thickness, build_alignment=alignment,
                    suggested_rotation={"axis": rotation_axis.tolist(),
                        "angle_deg": math.degrees(math.acos(float(np.clip(axis @ in_plane, -1, 1))))}))
        except Exception as exc:  # noqa: BLE001 -- do not erase measured cylindrical findings
            if not candidates:
                raise DfmEvidenceError(f"Thin regions could not be measured: {exc}") from exc
    return make_row("layer_anisotropy", "warn" if candidates else "pass",
                    f"{len(candidates)} slender pins or thin regions stand along the build direction and may break between layers."
                    if candidates else "No slender pin or thin region stands along the build direction.",
                    basis="Tessellated cylinder axial extent / diameter, or principal thin-region sample extent / inscribed-sphere thickness; axis compared with build direction. Prusa Research, Modeling with 3D printing in mind: https://help.prusa3d.com/article/modeling-with-3d-printing-in-mind_164135",
                    confidence="geometry_heuristic",
                    assumptions=["Actual load direction and whether a thin region is a cantilever are unknown; unsampled regions are not assessed.",
                                 *(["Only round pins were assessed: thin regions need each component as its own document."] if assembly else [])],
                    metrics={"build_dir": ctx.direction, "regions_evaluated": evaluated},
                    regions=candidates[:ctx.limit], omitted=max(0,len(candidates)-ctx.limit),
                    fix=["Lay the feature axis in the build plane or reinforce locally; check optimize_print_orientation with the actual load direction."] if candidates else [])


def rows(ctx, names):
    functions = {"sharp_internal_corners": _sharp, "min_pin": _pins, "layer_anisotropy": _anisotropy}
    result = []
    for name in names:
        try:
            result.append(functions[name](ctx))
        except Exception as exc:  # noqa: BLE001
            result.append(not_evaluated(name, str(exc)))
    return result
