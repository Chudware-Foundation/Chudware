"""Compare the OpenFOAM wind tunnel with published measurements and exact results.

Every reference below comes from outside this code base. A case passes when the computed value
lies within the reference's own scatter plus the numerical error the tool states for itself, so a
failure means either that the physics is wrong or that the stated error is too small. No setting
was tuned per case. The domain size was chosen on the cube; all other cases are blind tests.

Run (needs a provisioned OpenFOAM, see tools/provision_openfoam.py):

    python -m tools.foam_validation                     # every case, coarse preset
    python -m tools.foam_validation --case sphere cube --preset medium
    python -m benchmarks.openfoam.flat_plate            # skin friction against Blasius/Schlichting

References:
  sphere     Clift & Gauvin (1970): 24/Re (1 + 0.15 Re^0.687) + 0.42/(1 + 42500 Re^-1.16),
             within 6 % of measurements below Re 3e5 (as quoted in arXiv:2012.04813).
  cube, disk, hemispheres
             Hoerner, Fluid-Dynamic Drag, ch. 3, as tabulated by MIT 16.01 ("f10 drag").
  cylinder   White, Fluid Mechanics, table 7.3: short cylinder across the stream, 0.64 at L/d 1,
             0.82 at L/d 10.
  spheroid   Schlichting's friction line with Hoerner's form factor
             1 + 1.5 (d/l)^1.5 + 7 (d/l)^3 on the wetted area.
  wing       Lift slope 2 pi A / (2 + sqrt(4 + A^2)) (Helmbold); drag = NACA 0012 section drag
             (Ladson, NASA TM-4074, tripped: 0.0082) + CL^2 / (pi A 0.95).
  ahmed25    Ahmed et al. (1984), 25 degree slant: 0.285 to 0.299 with stilts, near the ground.
  heated sphere
             Whitaker (1972): Nu = 2 + (0.4 Re^0.5 + 0.06 Re^(2/3)) Pr^0.4.
"""

from __future__ import annotations

import argparse
import math
import os
import sys
import tempfile
import time
from typing import Callable, NamedTuple

import numpy as np
import trimesh

NU = 1.5e-5          # air, m2/s
RHO = 1.225


# --------------------------------------------------------------------------- shapes (mm)

def _revolve(x, r) -> trimesh.Trimesh:
    """Body of revolution about the stream axis from a (station, radius) outline."""
    mesh = trimesh.creation.revolve(np.c_[r, x], sections=96)
    mesh.apply_transform(np.array([[0, 0, 1, 0], [1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 0, 1.0]]))
    if mesh.volume < 0:
        mesh.invert()
    return mesh


def sphere():
    return trimesh.creation.icosphere(subdivisions=5, radius=50)


def cube():
    return trimesh.creation.box(extents=(100, 100, 100))


def disk():
    return _revolve([0, 0, 4, 4], [0, 50, 50, 0])


def hemisphere(round_first: bool):
    t = np.linspace(0, math.pi / 2, 33)
    x, r = -50 * np.cos(t), 50 * np.sin(t)
    r[0] = 0
    if round_first:
        return _revolve(np.r_[x, 0], np.r_[r, 0])
    return _revolve(np.r_[0, -x[::-1]], np.r_[0, r[::-1]])


def cylinder(aspect: float):
    mesh = trimesh.creation.cylinder(radius=50, height=100 * aspect, sections=128)
    mesh.apply_transform(trimesh.transformations.rotation_matrix(math.pi / 2, [1, 0, 0]))
    return mesh


def spheroid():
    mesh = trimesh.creation.icosphere(subdivisions=6, radius=0.5)
    mesh.apply_scale([600, 100, 100])
    return mesh


def wing(chord=100.0, span=600.0, thickness=0.12, n=120):
    """Rectangular wing with flat tips and a closed NACA four-digit symmetric section."""
    x = 0.5 * (1 - np.cos(np.linspace(0, math.pi, n + 1)))
    y = 5 * thickness * (0.2969 * np.sqrt(x) - 0.1260 * x - 0.3516 * x ** 2
                         + 0.2843 * x ** 3 - 0.1036 * x ** 4)
    y[-1] = 0.0
    outline = np.r_[np.c_[x, y], np.c_[x, -y][1:-1][::-1]] * chord
    k = len(outline)
    verts = np.r_[tuple(np.c_[outline[:, 0], np.full(k, s * span / 2), outline[:, 1]]
                        for s in (-1, 1))]
    faces = []
    for i in range(k):
        j = (i + 1) % k
        faces += [(i, j, k + j), (i, k + j, k + i)]
    cap = [(0, 1, k - 1)]
    for i in range(1, n - 1):
        cap += [(i, i + 1, k - i), (i + 1, k - i - 1, k - i)]
    cap.append((n - 1, n, n + 1))
    faces += cap + [(k + a, k + c, k + b) for a, b, c in cap]
    mesh = trimesh.Trimesh(verts, faces)
    mesh.fix_normals()
    return mesh


def ahmed(slant_deg: float):
    """Ahmed body without stilts: 1044 x 389 x 288 mm, nose radius 100, slant length 222."""
    length, width, height, radius = 1044, 389, 288, 100
    a = math.radians(slant_deg)
    points = []
    for t in np.linspace(0, math.pi / 2, 25):
        c = radius * (1 - math.sin(t))
        points += [(radius - radius * math.cos(t), y, z)
                   for y in (c - width / 2, width / 2 - c) for z in (c, height - c)]
    for y in (-width / 2, width / 2):
        points += [(length, y, 0), (length, y, height - 222 * math.sin(a)),
                   (length - 222 * math.cos(a), y, height)]
    return trimesh.convex.convex_hull(np.array(points, dtype=float))


# --------------------------------------------------------------------------- references

def sphere_drag(re: float) -> float:
    return 24 / re * (1 + 0.15 * re ** 0.687) + 0.42 / (1 + 42500 * re ** -1.16)


def sphere_nusselt(re: float, pr: float) -> float:
    return 2 + (0.4 * re ** 0.5 + 0.06 * re ** (2 / 3)) * pr ** 0.4


def spheroid_drag(re: float, d=100.0, length=600.0) -> float:
    b, a = d / 2, length / 2
    ecc = math.sqrt(1 - (b / a) ** 2)
    wetted = 2 * math.pi * b * b * (1 + a / (b * ecc) * math.asin(ecc))
    form = 1 + 1.5 * (d / length) ** 1.5 + 7 * (d / length) ** 3
    return 0.455 / math.log10(re) ** 2.58 * form * wetted / (math.pi * b * b)


WING_CL = 2 * math.pi * 6 / (2 + math.sqrt(4 + 36)) * math.radians(4)


class Case(NamedTuple):
    mesh: Callable
    speed: float
    quantity: str               # attribute of the result compared with the reference
    reference: float
    scatter: float              # relative uncertainty of the reference itself
    kwargs: dict = {}


_CASES = {
    "sphere-re100": Case(sphere, 0.015, "cd", sphere_drag(100), 0.06),
    "sphere": Case(sphere, 1.5, "cd", sphere_drag(1e4), 0.06),
    "cube": Case(cube, 1.5, "cd", 1.05, 0.05),
    "disk": Case(disk, 15.0, "cd", 1.17, 0.05),
    "hemisphere-round": Case(lambda: hemisphere(True), 15.0, "cd", 0.42, 0.05),
    "hemisphere-flat": Case(lambda: hemisphere(False), 15.0, "cd", 1.17, 0.05),
    "cylinder-l1": Case(lambda: cylinder(1), 1.5, "cd", 0.64, 0.05),
    "cylinder-l10": Case(lambda: cylinder(10), 1.5, "cd", 0.82, 0.05),
    "spheroid": Case(spheroid, 25.0, "cd", spheroid_drag(1e6), 0.05),
    "wing-lift": Case(wing, 150.0, "cl", WING_CL, 0.05,
                      {"aoa_deg": 4.0, "ref_area_mm2": 60000.0}),
    "wing-drag": Case(wing, 150.0, "cd", 0.0082 + WING_CL ** 2 / (math.pi * 6 * 0.95), 0.05,
                      {"aoa_deg": 4.0, "ref_area_mm2": 60000.0}),
    "ahmed25": Case(lambda: ahmed(25), 60.0, "cd", 0.29, 0.05),
    "heated-sphere": Case(sphere, 1.5, "heat_w", 0.0, 0.10, {"thermal": {
        "enabled": True, "inlet_temp_c": 20.0, "wall_mode": "temp", "wall_temp_c": 60.0}}),
}


def _heated_sphere_watts() -> float:
    """Whitaker's Nusselt number, with the conductivity the case itself uses for air."""
    k = NU * RHO * 1006.0 / 0.71
    return sphere_nusselt(1e4, 0.71) * k / 0.1 * (math.pi * 0.01) * 40.0


def run_case(name: str, preset: str) -> dict:
    from services.sim.openfoam import run_openfoam_tunnel

    case = _CASES[name]
    path = os.path.join(tempfile.mkdtemp(), f"{name}.stl")
    case.mesh().export(path)
    reference = case.reference or _heated_sphere_watts()
    t0 = time.time()
    r = run_openfoam_tunnel(path, speed_mps=case.speed, preset=preset, **case.kwargs)
    value = getattr(r, case.quantity)
    stated = {"cd": r.cd_mesh_error, "cl": r.cl_error, "heat_w": r.heat_error}[case.quantity]
    band = case.scatter * abs(reference) + max(stated, 0.0)
    return {"name": name, "quantity": case.quantity, "value": value, "stated_error": stated,
            "cd": r.cd, "cd_ref": reference, "band": (reference - band, reference + band),
            "re": r.reynolds, "steady": r.steady, "cells": r.cells, "secs": time.time() - t0,
            "pass": abs(value - reference) <= band}


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Validate the OpenFOAM wind tunnel.")
    ap.add_argument("--preset", default="coarse", choices=["coarse", "medium", "fine", "xfine"])
    ap.add_argument("--case", nargs="+", default=list(_CASES), choices=list(_CASES))
    args = ap.parse_args(argv)

    from services.sim.foam_runner import get_runner
    if get_runner() is None:
        print("No OpenFOAM available. Provision it with "
              "`python -m tools.provision_openfoam --install`.")
        return 2

    print(f"{'case':17} {'Re':>9} {'':>6} {'result':>8} {'+/-':>7} {'ref':>7} {'error':>7} "
          f"{'cells':>9} {'s':>5}")
    failed = 0
    for name in args.case:
        try:
            r = run_case(name, args.preset)
        except Exception as e:  # noqa: BLE001
            failed += 1
            print(f"{name:17} ERROR {e}", flush=True)
            continue
        failed += not r["pass"]
        print(f"{name:17} {r['re']:9.0f} {r['quantity']:>6} {r['value']:8.4f} "
              f"{r['stated_error']:7.4f} {r['cd_ref']:7.4f} "
              f"{100 * (r['value'] / r['cd_ref'] - 1):+6.1f}% {r['cells']:9,} {r['secs']:5.0f}  "
              f"{'pass' if r['pass'] else 'FAIL'}{'' if r['steady'] else ' (unsteady)'}",
              flush=True)
    print(f"{len(args.case) - failed}/{len(args.case)} within reference scatter plus stated error")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
