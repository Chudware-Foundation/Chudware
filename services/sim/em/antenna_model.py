"""Full-wave model of the copper an antenna design puts on a board, for openEMS.

:func:`simulate` lays the tracks, zones, pads and vias of ``design["geometry"]`` on a mesh, drives
the feed pads and returns match, gain and efficiency. The model is the bare board: smooth copper of
the stated thickness, one homogeneous lossy laminate, air to the absorbing walls. The laminate's
loss is a conductivity, so its loss tangent is exact at the design frequency only.
"""
from __future__ import annotations

import math
from typing import Optional, Sequence

import numpy as np

from . import openems
from .openems import C0, EPS0, PML_CELLS, Case

#: Half width of the driven band, over the design frequency.
BAND = 0.45
_BOARD_MARGIN_MM = 3.0


def _rectangles(geometry: dict, layer: str) -> list[list[list[float]]]:
    """Polygons of the copper on one layer; a track is a rectangle with its ends extended."""
    shapes = [[list(p) for p in z["polygon"]] for z in geometry["zones"] if z["layer"] == layer]
    for track in (t for t in geometry["tracks"] if t["layer"] == layer):
        (x1, y1), (x2, y2), half = track["p1"], track["p2"], track["width"] / 2
        length = math.hypot(x2 - x1, y2 - y1) or 1.0
        ux, uy = (x2 - x1) / length * half, (y2 - y1) / length * half
        if length and x1 == x2 and y1 == y2:
            ux, uy = half, 0.0
        shapes.append([[x1 - ux - uy, y1 - uy + ux], [x2 + ux - uy, y2 + uy + ux],
                       [x2 + ux + uy, y2 + uy - ux], [x1 - ux + uy, y1 - uy - ux]])
    for pad in (p for p in geometry["pads"] if layer in p["layers"]):
        (x, y), (w, h) = pad["pos"], pad["size"]
        shapes.append([[x - w / 2, y - h / 2], [x + w / 2, y - h / 2],
                       [x + w / 2, y + h / 2], [x - w / 2, y + h / 2]])
    return shapes


def _covered(shapes: list, x: float, y: float) -> bool:
    for shape in shapes:
        odd = False
        for (x1, y1), (x2, y2) in zip(shape, shape[1:] + shape[:1]):
            if (y1 > y) != (y2 > y) and x < (x2 - x1) * (y - y1) / (y2 - y1) + x1:
                odd = not odd
        if odd:
            return True
    return False


def _edges(layers: Sequence[list], axis: int) -> dict[float, set[int]]:
    """Where copper ends along one axis -> the sides (-1, +1) its copper is on."""
    found: dict[float, set[int]] = {}
    for shapes in layers:
        for shape in shapes:
            for a, b in zip(shape, shape[1:] + shape[:1]):
                if abs(a[axis] - b[axis]) > 1e-6 or abs(a[1 - axis] - b[1 - axis]) < 1e-6:
                    continue
                for part in (0.03, 0.5, 0.97):
                    point = [a[0] + part * (b[0] - a[0]), a[1] + part * (b[1] - a[1])]
                    sides = []
                    for side in (-1, 1):
                        point[axis] = a[axis] + side * 1e-3
                        if _covered(shapes, *point):
                            sides.append(side)
                    if len(sides) == 1:
                        found.setdefault(round(a[axis], 4), set()).add(sides[0])
    return found


def _anchors(edges: dict[float, set[int]], fine: float, finest: float) -> tuple[list[float], list[float]]:
    """Mesh lines a third of a cell inside and two thirds outside each copper edge, which is where
    the field there is represented best, with the cell size at each."""
    at, size = [], []
    kept = sorted(edges)
    for i, e in enumerate(kept):
        near = min([abs(e - other) for other in kept[max(0, i - 1):i + 2] if other != e] or [math.inf])
        step = min(fine, near / 2)
        if step < finest:
            if not at or e - at[-1] >= finest / 2:
                at.append(e)
                size.append(max(step, finest))
            continue
        sides = edges[e]
        offsets = (-0.5, 0.5) if len(sides) == 2 else (-1 / 3, 2 / 3) if sides == {-1} else (-2 / 3, 1 / 3)
        for offset in offsets:
            at.append(e + offset * step)
            size.append(step)
    return at, size


def build(design: dict, geometry: dict, *, ground_mm: Optional[Sequence[float]] = None,
          refine: float = 1.0, air_wavelengths: float = 0.25, end_db: float = -50.0,
          drive: Optional[Sequence[complex]] = None, record: bool = True) -> tuple[Case, list[str]]:
    """The openEMS case for a design, and its port names.

    ``ground_mm`` is the (width, length) of the board's ground; the antenna stands at the middle of its
    top edge. Left out, a patch keeps the ground it was designed with and the others get a square of a
    third of a wavelength. ``drive`` weights each feed by a complex amplitude at the design frequency.
    """
    dims = design["dimensions"]
    f0, er, h = float(dims["freq_hz"]), float(dims["substrate_er"]), float(dims["substrate_h_mm"])
    wave = C0 / f0 * 1e3
    top, bottom = geometry["layer"], geometry["ground_layer"]
    copper = _rectangles(geometry, top)
    ground = _rectangles(geometry, bottom)
    gx = [p[0] for shape in ground for p in shape]
    gy = [p[1] for shape in ground for p in shape]
    x0, x1, y0, y1 = min(gx), max(gx), min(gy), max(gy)
    if ground_mm is None and dims["kind"] != "patch":
        ground_mm = (wave / 3 + (geometry["pads"][-1]["pos"][0] - geometry["pads"][0]["pos"][0]), wave / 3)
    if ground_mm is not None:
        width, length = (float(v) for v in ground_mm)
        if width < x1 - x0 - 1e-6 or length < y1 - y0 - 1e-6:
            raise ValueError(f"the ground must be at least {x1 - x0:.1f} by {y1 - y0:.1f} mm")
        middle = (x0 + x1) / 2
        x0, x1, y0 = middle - width / 2, middle + width / 2, y1 - length
        if dims["kind"] == "patch":
            y0, y1 = ((min(gy) + y1) / 2 + s * length / 2 for s in (-1, 1))
    ground = [[[x0, y0], [x1, y0], [x1, y1], [x0, y1]]]
    points = [p for shape in copper + ground for p in shape]
    lo = [min(p[a] for p in points) - _BOARD_MARGIN_MM for a in (0, 1)]
    hi = [max(p[a] for p in points) + _BOARD_MARGIN_MM for a in (0, 1)]

    case = Case(f0, BAND * f0, ["PML_8"] * 6, end_db=end_db)
    loss = 2 * math.pi * f0 * EPS0 * er * float(dims.get("loss_tangent", 0.02))
    board = case.dielectric("laminate", er, loss)
    case.box(board, (*lo, 0.0), (*hi, h), 1)
    for name, shapes, z in (("top", copper, h), ("ground", ground, 0.0)):
        metal = case.sheet(name, float(dims["copper_t_mm"]))
        for shape in shapes:
            case.polygon(metal, shape, z, 10)

    shortest = wave / (1 + BAND)
    coarse_air = shortest / 15 / refine
    coarse_board = min(coarse_air, shortest / math.sqrt(er) / 20 / refine)
    fine, finest = coarse_board / 2, 0.06 * h / refine
    layers = max(3, round(4 * refine))
    air = air_wavelengths * wave
    pads = [p for p in geometry["pads"]]
    lines = []
    for axis in (0, 1):
        at, size = _anchors(_edges((copper, ground), axis), fine, finest)
        extra = [p["pos"][1] for p in pads] if axis else [v["at"][0] for v in geometry["vias"]]
        for value in sorted(set(extra)):
            # A line through the port or via; an edge line right beside it would only cost time.
            keep = [i for i, other in enumerate(at) if abs(other - value) > 0.5 * finest]
            at, size = [at[i] for i in keep] + [value], [size[i] for i in keep] + [fine]
        at += [lo[axis], hi[axis]]
        size += [coarse_board, coarse_board]
        inner = openems.graded_lines(at, size, coarse_board)
        lines.append(_with_air(inner, air, coarse_air))
    lines.append(_with_air(np.linspace(0.0, h, layers + 1), air, coarse_air))
    case.lines = lines

    for via in geometry["vias"]:
        x, y = via["at"]
        # The barrel is thinner than a cell: a post on the mesh line nearest its axis that has ground.
        rows = lines[1][lines[1] <= y1]
        row = float(rows[np.argmin(abs(rows - y))])
        column = float(lines[0][np.argmin(abs(lines[0] - x))])
        case.box(case.metal(f"via_{via['id']}"), (column, row, 0.0), (column, row, h), 20)

    names = []
    weights = [1.0] * len(pads) if drive is None else list(drive)
    for number, (pad, weight) in enumerate(zip(pads, weights), 1):
        (x, y), wide = pad["pos"], pad["size"][0]
        inside = lines[0][(lines[0] > x - wide / 2 + 1e-9) & (lines[0] < x + wide / 2 - 1e-9)]
        row = float(lines[1][np.argmin(abs(lines[1] - y))])
        name = f"port{number}"
        names.append(name)
        ohm = float(dims["feed"]["target_z0"])
        case.lumped_port(name, (float(inside[0]), row, 0.0), (float(inside[-1]), row, h), ohm, abs(weight),
                         delay_s=(-np.angle(weight) % (2 * math.pi)) / (2 * math.pi * f0))
    case.ground_mm = (x1 - x0, y1 - y0)
    if record:
        inset = PML_CELLS + 2
        case.record_surface([float(a[inset]) for a in lines], [float(a[-1 - inset]) for a in lines], [f0])
    return case, names


def _with_air(inner: np.ndarray, air: float, coarsest: float) -> np.ndarray:
    """Add growing air cells and then the absorbing layers on both sides."""
    out = [inner]
    for side in (-1, 1):
        edge = inner[0] if side < 0 else inner[-1]
        step = abs(inner[1] - inner[0]) if side < 0 else abs(inner[-1] - inner[-2])
        grown = openems.graded_lines([0.0, air], [step, coarsest], coarsest)[1:]
        last = grown[-1] - (grown[-2] if len(grown) > 1 else 0.0)
        grown = np.concatenate([grown, grown[-1] + last * np.arange(1, PML_CELLS + 1)])
        out = [edge - grown[::-1], *out] if side < 0 else [*out, edge + grown]
    return np.concatenate(out)


def band(hz: np.ndarray, db: np.ndarray, f0: float, limit: float = -10.0) -> dict:
    """The best match within 30 % of ``f0`` and the band round it where S11 is below ``limit``."""
    near = np.flatnonzero(abs(hz / f0 - 1) <= 0.3)
    best = int(near[np.argmin(db[near])])
    lo = hi = best
    while lo > 0 and db[lo - 1] <= limit:
        lo -= 1
    while hi < len(hz) - 1 and db[hi + 1] <= limit:
        hi += 1
    if db[best] > limit:
        return {"f_res_hz": float(hz[best]), "s11_min_db": float(db[best]), "band_hz": None}

    def cross(inside: int, outside: int) -> float:
        if not 0 <= outside < len(hz):
            return float(hz[inside])
        return float(np.interp(limit, [db[inside], db[outside]], [hz[inside], hz[outside]]))

    return {"f_res_hz": float(hz[best]), "s11_min_db": float(db[best]),
            "band_hz": [cross(lo, lo - 1), cross(hi, hi + 1)]}


def simulate(design: dict, geometry: dict, *, n_freq: int = 401, timeout_s: float = 1800.0,
             drive: Optional[Sequence[complex]] = None, **options) -> dict:
    """Run a design. S11 is at the feed pad, against the feed's design impedance."""
    dims = design["dimensions"]
    f0 = float(dims["freq_hz"])
    case, names = build(design, geometry, drive=drive, **options)
    run = case.run(timeout_s)
    z0 = float(dims["feed"]["target_z0"])
    hz = np.linspace((1 - BAND + 0.05) * f0, (1 + BAND - 0.05) * f0, n_freq)
    waves = {}
    for name in names:
        u, i = run.port(name, hz)
        waves[name] = ((u + z0 * i) / 2, (u - z0 * i) / 2, u, i)
    out = {"freq_hz": hz, "ports": waves, "cells": case.cells, "steps": run.steps, "settled": run.settled,
           "seconds": round(run.seconds, 1), "mesh": [len(a) for a in case.lines],
           "ground_mm": case.ground_mm, "warnings": run.warnings()}
    if run.faces:
        field = openems.far_field(run.faces[0], f0)
        accepted = incident = 0.0
        for name in names:
            u, i = (v[0] for v in run.port(name, [f0]))
            accepted += 0.5 * float((u * i.conjugate()).real)
            incident += abs(u + z0 * i) ** 2 / (8 * z0)
        out.update(field=field, accepted_w=accepted, incident_w=incident,
                   efficiency=field["radiated_w"] / accepted,
                   gain_dbi=field["directivity_dbi"] + 10 * math.log10(field["radiated_w"] / accepted),
                   realized_gain_dbi=field["directivity_dbi"] + 10 * math.log10(field["radiated_w"] / incident))
    return out
