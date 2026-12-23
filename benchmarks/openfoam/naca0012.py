"""NACA 0012 section at Re 6e6 with the shipping turbulence set-up on a structured C-grid.

The grid is built here, so the result tests the free stream, k-omega SST, wall treatment and
schemes of services/sim/foam_case.py without its snappyHexMesh stage.

References (https://tmbwg.github.io/turbmodels/naca0012_val.html and naca0012_val_sst.html):
  * NASA's CFL3D with the same turbulence model: CL 0 / 1.0778 / 1.5068 and
    CD 0.00809 / 0.01236 / 0.02219 at 0 / 10 / 15 degrees.
  * Ladson's measurements, tripped (NASA TM-4074): 10.12 deg CL 1.0707 CD 0.01201,
    15.26 deg CL 1.5129 CD 0.0190, stall at 17 to 18 degrees.

    python -m benchmarks.openfoam.naca0012 0 10 15 18
    python -m benchmarks.openfoam.naca0012 fine 10       # twice the cells in each direction
"""

from __future__ import annotations

import math
import re
import shutil
import sys
import tempfile
from pathlib import Path

import numpy as np

from services.sim import foam_case as fc
from services.sim.foam_runner import get_runner

RE = 6e6
NASA = {0: (0.0, 0.00809), 10: (1.0778, 0.01236), 15: (1.5068, 0.02219)}
FAR = 100.0                         # far field, chords


def _surface(n: int) -> np.ndarray:
    """Points from the trailing edge along the lower side, round the nose and back on top."""
    s = np.linspace(0, math.pi, n + 1)
    x = 0.5 * (1 + np.cos(s))
    # The NASA case rescales the section so that it closes at x = 1.
    y = 0.594689181 * (0.298222773 * np.sqrt(x) - 0.127125232 * x - 0.357907906 * x ** 2
                       + 0.291984971 * x ** 3 - 0.105174606 * x ** 4)
    y[0] = 0.0
    return np.r_[np.c_[x, -y], np.c_[x, y][:-1][::-1]]


def c_grid(n_side=100, n_wake=48, first=8e-6, growth=1.18) -> tuple:
    """Grid lines of a C-grid: array (ni + 1, nj + 1, 2), and the number of wake cells."""
    body = _surface(n_side)
    step = np.linalg.norm(body[1] - body[0])
    ratio = 1.0
    for _ in range(200):             # geometric wake spacing that starts at the edge spacing
        ratio = (1 + FAR * (ratio - 1) / step) ** (1 / n_wake) if ratio > 1 else 1.2
    wake = 1 + step * (ratio ** np.arange(1, n_wake + 1) - 1) / (ratio - 1)
    inner = np.r_[np.c_[wake[::-1], 0 * wake], body, np.c_[wake, 0 * wake]]
    ni = len(inner) - 1

    tangent = np.gradient(inner, axis=0)
    normal = np.c_[-tangent[:, 1], tangent[:, 0]]       # outward for this direction of travel
    # The lines must not cross behind the trailing edge, so they turn upright towards it.
    normal[:, 0] *= np.clip((1 - inner[:, 0]) / 0.4, 0, 1)
    normal /= np.linalg.norm(normal, axis=1)[:, None]
    normal[:n_wake] = (0, -1)
    normal[-n_wake:] = (0, 1)

    angle = np.linspace(0, math.pi, len(body))
    # The outer points are spread out: the fine spacing at the trailing edge must not reach the
    # far field, where it would make slivers.
    away = 1 + FAR * (np.arange(1, n_wake + 1) / n_wake) ** 1.3
    outer = np.r_[np.c_[away[::-1], 0 * wake - FAR],
                  np.c_[1 - FAR * np.sin(angle), -FAR * np.cos(angle)],
                  np.c_[away, 0 * wake + FAR]]
    ray = outer - inner
    reach = np.linalg.norm(ray, axis=1)[:, None]
    nj = math.ceil(math.log(1 + FAR * (growth - 1) / first) / math.log(growth))
    s = (growth ** np.arange(nj + 1) - 1) / (growth ** nj - 1)
    # Behind the edge the lines fan out. Wall-sized cells a hundred chords downstream would be
    # millions of times longer than high, and the pressure solve then fails.
    fan = 0.2 * np.maximum(inner[:, :1] - 1, 0)
    grid = np.empty((ni + 1, nj + 1, 2))
    for j, sj in enumerate(s):
        d = sj * reach + fan * j / nj * (1 - sj)
        turn = (d / (d + 0.3)) * (reach + 0.3) / reach
        grid[:, j] = inner + d * ((1 - turn) * normal + turn * ray / reach)
    return grid, n_wake


def write_mesh(case: Path, grid: np.ndarray, n_wake: int) -> None:
    """Write the one-cell-thick polyMesh; the two sides of the wake cut share their points."""
    ni, nj = grid.shape[0] - 1, grid.shape[1] - 1
    ids = np.arange((ni + 1) * (nj + 1)).reshape(ni + 1, nj + 1)
    ids[ni - n_wake:, 0] = ids[:n_wake + 1, 0][::-1]
    used, flat = np.unique(ids, return_inverse=True)
    ids = flat.reshape(ids.shape)
    n2 = len(used)
    xy = grid.reshape(-1, 2)[used]
    points = np.r_[np.c_[xy, np.zeros(n2)], np.c_[xy, np.full(n2, 0.1)]]

    def cell(i, j):
        return i * nj + j

    faces: dict = {}
    for i in range(ni):
        for j in range(nj):
            ring = (ids[i, j], ids[i + 1, j], ids[i + 1, j + 1], ids[i, j + 1])
            for a, b in zip(ring, ring[1:] + ring[:1]):
                faces.setdefault((min(a, b), max(a, b)), []).append((cell(i, j), a, b))
    # Every cell is numbered the same way round; one large cell tells which way.
    ring = grid[[0, 1, 1, 0], [nj - 1, nj - 1, nj, nj]]
    anticlockwise = np.sum(ring[:, 0] * np.roll(ring[:, 1], -1)
                           - np.roll(ring[:, 0], -1) * ring[:, 1]) > 0

    def quad(sides):
        """Side face of the lowest-numbered cell on it, with the normal pointing out."""
        _owner, a, b = min(sides)
        if not anticlockwise:
            a, b = b, a
        return (a, b, b + n2, a + n2)

    internal, patches = [], {"part": [], "far": []}
    wall = {int(v) for v in ids[n_wake:ni - n_wake + 1, 0]}
    for (a, b), sides in faces.items():
        owner = min(side[0] for side in sides)
        if len(sides) == 2:
            internal.append((owner, max(side[0] for side in sides), quad(sides)))
        else:
            patches["part" if a in wall and b in wall else "far"].append((owner, -1, quad(sides)))
    internal.sort()
    patches["fb"] = []
    for i in range(ni):
        for j in range(nj):
            r = [ids[i, j], ids[i + 1, j], ids[i + 1, j + 1], ids[i, j + 1]]
            r = r if anticlockwise else r[::-1]
            patches["fb"] += [(cell(i, j), -1, tuple(r[::-1])),
                              (cell(i, j), -1, tuple(v + n2 for v in r))]
    order = internal + patches["part"] + patches["far"] + patches["fb"]
    mesh = case / "constant" / "polyMesh"

    def save(name, cls, rows):
        fc._w(mesh / name, fc._header(cls, name, "constant/polyMesh") +
              f"{len(rows)}\n(\n" + "\n".join(rows) + "\n)\n")

    save("points", "vectorField", [f"({x:.12g} {y:.12g} {z:.12g})" for x, y, z in points])
    save("faces", "faceList", [f"4({' '.join(str(int(v)) for v in f)})" for _o, _n, f in order])
    save("owner", "labelList", [str(o) for o, _n, _f in order])
    save("neighbour", "labelList", [str(n) for _o, n, _f in internal])
    start, rows = len(internal), []
    for name, kind in (("part", "wall"), ("far", "patch"), ("fb", "empty")):
        rows.append(f"{name} {{ type {kind}; nFaces {len(patches[name])}; startFace {start}; }}")
        start += len(patches[name])
    save("boundary", "polyBoundaryMesh", rows)


def polar(alpha: float, iters: int = 4000, fine: bool = False) -> tuple:
    """(CL, CD, swing of CL) at ``alpha`` degrees, averaged over the last fifth of the run."""
    case = Path(tempfile.mkdtemp(prefix="chudware_naca_"))
    nu = 1.0 / RE
    history: list = []

    def on_line(line: str) -> None:
        if m := re.match(r"\s*(Cd|Cl):\s+(\S+)", line):
            history.append((m.group(1), float(m.group(2))))

    try:
        grid = dict(n_side=200, n_wake=96, first=4e-6, growth=1.18 ** 0.5) if fine else {}
        write_mesh(case, *c_grid(**grid))
        k0 = 1.5 * fc._TURB_INTENSITY ** 2
        fc._write_fields(case, 1.0, k0, k0 / (fc._NUT_RATIO * nu))
        c, s = math.cos(math.radians(alpha)), math.sin(math.radians(alpha))
        for field in (case / "0").iterdir():
            text = field.read_text().replace("(inlet|outlet|sides)", "far")
            text = text.replace("(1 0 0)", f"({c:.9g} {s:.9g} 0)")
            field.write_text(text.replace(fc._PROC, "    fb { type empty; }\n"))
        fc._write_transport(case, nu)
        fc._write_turbulence(case)
        fc._write_fv_schemes(case)
        fc._write_fv_solution(case)
        forces = fc._force_functions("part", "        rho rhoInf; rhoInf 1;\n", 0.0, 1.0, 0.1, 1.0)
        forces = (forces.replace("dragDir         (1 0 0)", f"dragDir ({c:.9g} {s:.9g} 0)")
                  .replace("liftDir         (0 0 1)", f"liftDir ({-s:.9g} {c:.9g} 0)")
                  .replace("pitchAxis       (0 1 0)", "pitchAxis (0 0 1)"))
        fc._write_control_dict(case, "simpleFoam", iters, forces)
        get_runner().run(str(case), "potentialFoam")
        get_runner().run(str(case), "simpleFoam", on_line=on_line)
    finally:
        shutil.rmtree(case, ignore_errors=True)
    cl = np.array([v for k, v in history if k == "Cl"])
    cd = np.array([v for k, v in history if k == "Cd"])
    n = max(1, len(cl) // 5)
    return cl[-n:].mean(), cd[-n:].mean(), np.ptp(cl[-n:])


def main() -> None:
    fine = "fine" in sys.argv
    angles = [float(a) for a in sys.argv[1:] if a != "fine"] or [0.0, 10.0, 15.0]
    print("alpha      CL      CD   CL swing   NASA CFL3D, same model")
    for a in angles:
        cl, cd, swing = polar(a, 8000 if fine else 4000, fine)
        ref = NASA.get(int(a)) if a == int(a) else None
        print(f"{a:5.1f} {cl:7.4f} {cd:7.5f} {swing:9.2g}   " +
              (f"{ref[0]:.4f} {ref[1]:.5f}" if ref else ""), flush=True)


if __name__ == "__main__":
    main()
