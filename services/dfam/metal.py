"""Checks that only metal powder bed printing (process ``dmls``) needs.

Limits come from PrintParams, which carries the supplier's published values.
"""
from __future__ import annotations

import math
import numpy as np
from scipy import ndimage

from services.mcp import core_bridge

from .checks import CheckContext, _air_components, _ranked, _voxel_region, row
from .geometry import voxelize

CHECK_NAMES = ("thin_wall_risk", "min_gap", "powder_escape")


def _unpublished(check: str, what: str) -> dict:
    return row(check, "not_evaluated", f"The process profile publishes no {what}.")


def thin_wall_risk(ctx: CheckContext) -> dict:
    """Walls above the hard minimum that still tend to warp: thin, or tall for their thickness."""
    g, p = ctx.geom, ctx.params
    if p.wall_risk_mm is None and p.max_wall_aspect is None:
        return _unpublished("thin_wall_risk", "wall risk thickness or height ratio")
    points, normals, tids, weights, measured = ctx.walls
    thickness = np.asarray(measured["thickness"], dtype=float)
    opposing = np.asarray(measured["opposing_cos"], dtype=float)
    z = np.array([d[2] if d is not None else n for d, n in zip(measured["wall_direction"], normals[:, 2])])
    wall = np.isfinite(thickness) & (opposing <= -0.9)
    if not wall.any():
        return row("thin_wall_risk", "not_evaluated", "No opposing wall was measured.")
    regions, worst = [], 0.0
    for group in ctx.groups(np.unique(tids[wall])):
        mine = wall & np.isin(tids, group)
        t = float(thickness[mine].min())
        # Height of the thin part of an upright wall, not of the whole face it belongs to.
        upright = mine & (np.abs(z) < 0.5) & (thickness <= 1.5 * t)
        height = float(np.ptp(g.triangles[np.unique(tids[upright]), :, 2])) if upright.any() else 0.0
        ratio = height / t
        worst = max(worst, ratio)
        thin = p.wall_risk_mm is not None and t < p.wall_risk_mm - 1e-6
        tall = p.max_wall_aspect is not None and ratio > p.max_wall_aspect
        if thin or tall:
            regions.append(ctx.region(group, center=np.average(points[mine], axis=0, weights=weights[mine]),
                                      thickness_mm=t, height_mm=height, height_to_thickness=ratio,
                                      classification="tall_wall" if tall else "thin_wall", status="warn"))
    shown, omitted = _ranked(regions, ctx.limit, lambda r: r["thickness_mm"])
    return row("thin_wall_risk", "warn" if regions else "pass",
               f"{len(regions)} walls are thin or tall enough to risk warping; largest height to thickness {worst:.1f}.",
               {"max_height_to_thickness": worst},
               {"wall_risk_mm": p.wall_risk_mm, "max_wall_aspect_ratio": p.max_wall_aspect}, shown,
               ["thicken the wall, shorten it, or brace it with ribs or gussets"] if regions else [],
               omitted, ctx.detail)


def min_gap(ctx: CheckContext) -> dict:
    """Slots and clearances that powder would fuse shut.

    The inscribed-sphere wall measurement on the part turned inside out measures the air
    between facing surfaces. Round holes belong to small_holes and are left out."""
    g, p = ctx.geom, ctx.params
    if p.min_gap_mm is None:
        return _unpublished("min_gap", "minimum gap")
    points, normals, tids, weights, _ = ctx.walls
    measured = core_bridge.call("mesh_wall_thickness", {
        "vertices": g.vertices.ravel().tolist(),
        "triangles": g.mesh.triangles[:, ::-1].ravel().tolist(),
        "points": points.ravel().tolist(),
        "normals": (-normals).ravel().tolist(),
    })
    gap = np.asarray(measured["thickness"], dtype=float)
    opposing = np.asarray(measured["opposing_cos"], dtype=float)
    bores = np.concatenate([h["tids"] for h in ctx.holes]) if ctx.holes else np.empty(0, dtype=int)
    facing = np.isfinite(gap) & (opposing <= -0.9) & ~np.isin(tids, bores)
    narrow = facing & (gap < p.min_gap_mm - 1e-6)
    regions = []
    for group in ctx.groups(np.unique(tids[narrow])):
        mine = narrow & np.isin(tids, group)
        regions.append(ctx.region(group, center=np.average(points[mine], axis=0, weights=weights[mine]),
                                  gap_mm=float(gap[mine].min()), area_mm2=float(weights[mine].sum()),
                                  status="fail"))
    shown, omitted = _ranked(regions, ctx.limit, lambda r: r["gap_mm"])
    value = float(gap[facing].min()) if facing.any() else None
    return row("min_gap", "fail" if regions else "pass",
               f"Narrowest gap {value:.3f} mm; required {p.min_gap_mm:g} mm." if value is not None else
               f"No facing surfaces form a gap; required {p.min_gap_mm:g} mm.",
               {"min_gap_mm": value, "spacing_mm": measured["spacing_mm"]}, {"min_gap_mm": p.min_gap_mm}, shown,
               [f"widen the gap to >= {p.min_gap_mm:g} mm, or cut it after printing"] if regions else [],
               omitted, ctx.detail)


def powder_escape(ctx: CheckContext) -> dict:
    """Chambers that open to the outside only through holes narrower than the escape limit.

    A chamber is air that a ball of the escape diameter fits into but cannot leave.
    Fully sealed cavities belong to internal_voids."""
    p = ctx.params
    if p.escape_hole_mm is None:
        return _unpublished("powder_escape", "powder escape hole diameter")
    radius = p.escape_hole_mm / 2
    vox = voxelize(ctx.geom, cell=p.escape_hole_mm / 6, max_cells=12_000_000)
    if vox.cell > p.escape_hole_mm / 4:
        return row("powder_escape", "not_evaluated",
                   f"The part is too large to resolve {p.escape_hole_mm:g} mm openings (grid {vox.cell:.2f} mm); check its cavities by hand.",
                   {"voxel_mm": vox.cell}, {"min_escape_hole_mm": p.escape_hole_mm})
    air_labels, sealed = _air_components(vox)
    pad = math.ceil(radius / vox.cell) + 2
    air = np.pad(~vox.solid & ~np.isin(air_labels, sealed), pad, constant_values=True)
    distance = ndimage.distance_transform_edt(air) * vox.cell
    grid = CheckContext(ctx.geom, p, ctx.detail, _vox=vox)

    def chambers(probe: float, status: str) -> list:
        """Places a ball of radius `probe` fits but cannot leave. Under 8 cells is grid noise."""
        labels, count = ndimage.label(distance >= probe, structure=np.ones((3, 3, 3), dtype=bool))
        sizes = np.bincount(labels.ravel(), minlength=count + 1)
        found = []
        for label, bounds in enumerate(ndimage.find_objects(labels), 1):
            if label != labels[0, 0, 0] and sizes[label] >= 8:
                indexes = np.argwhere(labels[bounds] == label) + [s.start - pad for s in bounds]
                found.append(_voxel_region(grid, indexes, classification="powder_trap", status=status))
        return found

    # Grid distances are good to about a cell, so an opening that close to the limit warns.
    regions = chambers(radius - 0.75 * vox.cell, "fail")
    status = "fail" if regions else "pass"
    note = f"{len(regions)} chambers empty only through openings below {p.escape_hole_mm:g} mm."
    if not regions:
        regions = chambers(radius, "warn")
        if regions:
            status = "warn"
            note = f"{len(regions)} chambers empty through openings within {1.5 * vox.cell:.2f} mm of the {p.escape_hole_mm:g} mm limit."
    shown, omitted = _ranked(regions, ctx.limit, lambda r: -r["volume_mm3"])
    return row("powder_escape", status, note,
               {"chambers": len(regions), "voxel_mm": vox.cell}, {"min_escape_hole_mm": p.escape_hole_mm}, shown,
               [f"open each chamber with at least two holes >= {p.escape_hole_mm:g} mm so loose powder can be blown out"] if regions else [],
               omitted, ctx.detail)
