"""Check the PCB antenna calculators with an independent three-dimensional wave simulation.

    python benchmarks/electromagnetics/antennas.py                 # everything, up to an hour
    python benchmarks/electromagnetics/antennas.py dipole          # the solver itself, under a minute
    python benchmarks/electromagnetics/antennas.py monopole patch  # one kind or more

The copper that ``design_antenna`` would place on a board is laid on a grid and Maxwell's equations
are stepped through a pulse (``fdtd.cpp``, built with c++ on the first run). A 50 ohm port at the
feed pad gives S11. Nothing from the calculators' formulas is used, only the copper they return.

``dipole`` checks the simulation: a thin half-wave dipole must resonate at 0.46 to 0.48 wavelengths
with 70 to 73 ohm (Balanis, Antenna Theory, 4.6 and 8.2).

Monopoles and inverted Fs need a board's ground beside them, so theirs is joined to a square of
``ground`` wavelengths. Copper is a perfect conductor without thickness, and curved or slanted edges
follow the grid.
"""
from __future__ import annotations

import math
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent.parent))

from services.ecad.antenna import design_antenna  # noqa: E402

EPS0 = 8.8541878128e-12
C0 = 299_792_458.0
LOSS_TANGENT = 0.02


def kernel(folder: Path) -> Path:
    exe = folder / "fdtd"
    if not exe.exists():
        subprocess.run([os.environ.get("CXX", "c++"), "-O3", "-march=native", "-ffast-math", "-fopenmp",
                        "-o", str(exe), str(HERE / "fdtd.cpp")], check=True)
    return exe


class Grid:
    """Uniform grid of cell ``d`` from ``lo`` to ``hi``, all in mm."""

    def __init__(self, lo, hi, d: float):
        self.d, self.lo = d, np.array(lo, float)
        self.n = [int(round((b - a) / d)) + 1 for a, b in zip(lo, hi)]
        self.er = [np.ones(self.n, np.float32) for _ in range(3)]
        self.sigma = [np.zeros(self.n, np.float32) for _ in range(3)]
        self.metal = [np.zeros(self.n, bool) for _ in range(3)]

    def at(self, axis: int, half: bool) -> np.ndarray:
        return self.lo[axis] + (np.arange(self.n[axis]) + (0.5 if half else 0.0)) * self.d

    def index(self, axis: int, x: float) -> int:
        return int(round((x - self.lo[axis]) / self.d))

    def slab(self, lo, hi, er: float, sigma: float) -> None:
        """Dielectric box; an edge on its surface gets the average of the two sides."""
        for c in range(3):
            share = np.ones(self.n, np.float32)
            for a in range(3):
                x, half = self.at(a, a == c), self.d / 2.0
                part = ((x > lo[a]) & (x < hi[a]) if a == c else
                        np.clip((np.minimum(x + half, hi[a]) - np.maximum(x - half, lo[a])) / self.d, 0, 1))
                share = share * part.astype(np.float32).reshape([-1 if q == a else 1 for q in range(3)])
            self.er[c] += share * (er - 1.0)
            self.sigma[c] += share * sigma

    def sheet(self, z: float, copper) -> None:
        k = self.index(2, z)
        for c in (0, 1):
            x, y = np.meshgrid(self.at(0, c == 0), self.at(1, c == 1), indexing="ij")
            self.metal[c][:, :, k] |= copper(x, y)

    def post(self, x: float, y: float, z0: float, z1: float) -> None:
        z = self.at(2, True)
        self.metal[2][self.index(0, x), self.index(1, y), (z > z0) & (z < z1)] = True

    def s11(self, exe: Path, columns, r0: float, f0: float, width: float, tns: float, freqs):
        """(S11, impedance) at a port of ``r0`` ohm: parallel columns of vertical edges in series."""
        d = self.d * 1e-3
        dt = 0.98 * d / C0 / math.sqrt(3.0)
        steps = int(tns * 1e-9 / dt)
        keep, push = [], []
        for c in range(3):
            e, g = self.er[c] * EPS0, self.sigma[c] * dt / 2.0
            a, b = (e - g) / (e + g), dt / (e + g) / d
            a[self.metal[c]] = b[self.metal[c]] = 0.0
            keep.append(a)
            push.append(b)
        edges, factor = [], []
        for column in columns:
            r = r0 * len(columns) / len(column)
            for i, j, k in column:
                e = self.er[2][i, j, k] * EPS0
                g = self.sigma[2][i, j, k] + 1.0 / (r * d)
                b = dt / (e + g * dt / 2.0)
                keep[2][i, j, k], push[2][i, j, k] = (e - g * dt / 2.0) / (e + g * dt / 2.0), b / d
                edges.append((2, i, j, k))
                factor.append(b / (r * d * d) / len(column))
        t = (np.arange(steps) + 0.5) * dt
        tau = 1.2 / (math.pi * width)
        pulse = np.exp(-((t - 4.5 * tau) / tau) ** 2) * np.cos(2 * math.pi * f0 * (t - 4.5 * tau))
        with tempfile.NamedTemporaryFile(dir=exe.parent, delete=False) as f:
            np.array(self.n + [steps, len(edges), 8], np.int32).tofile(f)
            np.array([d, dt]).tofile(f)
            for a in keep + push:
                a.astype(np.float32).tofile(f)
            np.array(edges, np.int32).tofile(f)
            np.array(factor, np.float32).tofile(f)
            pulse.astype(np.float32).tofile(f)
        try:
            out = subprocess.run([str(exe), f.name], capture_output=True, check=True).stdout
        finally:
            os.unlink(f.name)
        v = -np.frombuffer(out) * d / len(columns)
        w = 2 * math.pi * np.asarray(freqs)[:, None]
        s = 2 * (v * np.exp(-1j * w * (t + dt / 2))).sum(1) / (pulse * np.exp(-1j * w * t)).sum(1) - 1
        return s, r0 * (1 + s) / (1 - s)


def dipole(exe: Path, d: float) -> bool:
    grid = Grid((-30, -30, -60), (30, 30, 60), d)
    i, j, k = (grid.index(a, 0.0) for a in range(3))
    arm = int(round(30.0 / d))
    grid.metal[2][i, j, k - arm:k + arm + 1] = True
    grid.metal[2][i, j, k] = False
    f = np.linspace(1.8e9, 3e9, 241)
    _, z = grid.s11(exe, [[(i, j, k)]], 73.0, 2.4e9, 1.5e9, 14, f)
    q = np.flatnonzero(np.diff(np.sign(z.imag)) > 0)[0]
    at = np.interp(0.0, z.imag[q:q + 2], f[q:q + 2])
    length, r = (2 * arm + 1) * d * 1e-3 * at / C0, np.interp(at, f, z.real)
    print(f"dipole, {d} mm cells: resonant at {length:.3f} wavelengths, {r:.1f} ohm", flush=True)
    return 0.455 < length < 0.485 and 68 < r < 75


def _copper(geometry: dict, layer: str):
    """Points covered by the zones and tracks of one layer."""
    def inside(x, y):
        hit = np.zeros(x.shape, bool)
        for zone in (z["polygon"] for z in geometry["zones"] if z["layer"] == layer):
            px, py, odd = x + 1e-6, y + 1e-6, np.zeros(x.shape, bool)
            for (x1, y1), (x2, y2) in zip(zone, zone[1:] + zone[:1]):
                if y1 != y2:
                    odd ^= ((y1 > py) != (y2 > py)) & (px < (x2 - x1) * (py - y1) / (y2 - y1) + x1)
            hit |= odd
        for t in (t for t in geometry["tracks"] if t["layer"] == layer):
            (a, b), (c, e), w = t["p1"], t["p2"], t["width"] / 2.0
            size = math.hypot(c - a, e - b)
            u = ((x - a) * (c - a) + (y - b) * (e - b)) / size
            v = ((x - a) * (e - b) - (y - b) * (c - a)) / size
            hit |= (u >= -w) & (u <= size + w) & (np.abs(v) <= w)
        return hit
    return inside


def antenna(exe: Path, kind: str, ghz: float, er: float, h: float, cells: int, ground: float = 0.0,
            **options) -> dict:
    """Simulate one design. ``cells`` through the dielectric set the grid."""
    f0, lam, d = ghz * 1e9, C0 / ghz / 1e6, h / cells
    design = design_antenna(kind, f0, substrate_er=er, substrate_h_mm=h, **options)
    geometry = design["geometry"]((0.0, 0.0))
    x0, y0, x1, y1 = geometry["bbox_mm"]
    if ground:
        zone = next(z for z in geometry["zones"] if z["layer"] == "B.Cu")
        xs, side = [p[0] for p in zone["polygon"]], ground * lam
        left = (min(xs) + max(xs) - side) / 2.0
        zone["polygon"] = [[left, -side], [left + side, -side], [left + side, 0.0], [left, 0.0]]
        x0, y0, x1 = min(x0, left), -side, max(x1, left + side)
    board = (x0 - 3, y0 - 3, x1 + 3, y1 + 3)
    air = max(12.0, 0.1 * lam)
    px, py = geometry["pads"][0]["pos"]
    down = [p - math.ceil((p - b + air) / d) * d for p, b in ((px, board[0]), (py, board[1]))]
    layers = math.ceil(air / d) * d
    grid = Grid((*down, -layers), (board[2] + air, board[3] + air, h + layers), d)
    grid.slab((board[0], board[1], 0.0), (board[2], board[3], h), er,
              2 * math.pi * f0 * EPS0 * er * LOSS_TANGENT)
    grid.sheet(h, _copper(geometry, "F.Cu"))
    grid.sheet(0.0, _copper(geometry, "B.Cu"))
    for via in geometry["vias"]:
        grid.post(*via["at"], 0.0, h)
    i, j, k = grid.index(0, px), grid.index(1, py), grid.index(2, 0.0)
    reach = int(geometry["pads"][0]["size"][0] / 2.0 / d)
    port = [[(i + q, j, k + c) for c in range(cells)] for q in range(-reach, reach + 1)]
    f = np.linspace(0.6 * f0, 1.8 * f0, 481)
    begun = time.time()
    s, _ = grid.s11(exe, port, 50.0, 1.15 * f0, 0.9 * f0, 22 * max(1.0, 2.45 / ghz), f)
    db = 20 * np.log10(np.abs(s))
    near = np.abs(f / f0 - 1) < 0.3  # the wanted resonance, not a higher mode
    best = int(np.flatnonzero(near)[np.argmin(db[near])])
    lo = hi = best
    while db[best] < -10 and lo > 0 and db[lo] < -10:
        lo -= 1
    while db[best] < -10 and hi < f.size - 1 and db[hi] < -10:
        hi += 1
    row = {"off_pct": 100 * (f[best] / f0 - 1), "best_db": db[best], "at_target_db": float(np.interp(f0, f, db)),
           "band_pct": 100 * (f[hi] - f[lo]) / f0}
    text = ", ".join(f"{n}={v}" for n, v in options.items())
    print(f"{kind:8} {ghz:5} GHz er {er:4} h {h:4} ground {ground:.2f} {text:24} tuned {row['off_pct']:+6.1f} %"
          f"  S11 {row['best_db']:6.1f} dB, at target {row['at_target_db']:6.1f} dB"
          f"  -10 dB band {row['band_pct']:4.1f} %  ({time.time() - begun:.0f} s)", flush=True)
    return row


THIRD = 1.0 / 3.0
CASES = {  # GHz, permittivity, thickness mm, cells through it, ground in wavelengths, options
    "patch": ((2.45, 4.4, 1.6, 2), (2.45, 2.2, 1.6, 2), (5.8, 4.4, 0.8, 4), (5.8, 4.4, 1.6, 7)),
    "monopole": ((2.45, 4.4, 1.6, 3, THIRD), (2.45, 4.4, 1.6, 3, 0.2), (2.45, 4.4, 1.6, 3, 0.5),
                 (2.45, 2.2, 1.6, 3, THIRD), (2.45, 10.2, 1.27, 3, THIRD), (5.8, 4.4, 0.8, 2, THIRD),
                 (1.575, 4.4, 1.6, 2, THIRD), (0.915, 4.4, 1.6, 1, THIRD)),
    # The first four straight arms and the first three folded ones set the rule; the rest test it.
    "ifa": ((2.45, 4.4, 1.6, 4, THIRD, 0), (2.45, 4.4, 0.8, 2, THIRD, 0), (2.45, 2.2, 1.6, 4, THIRD, 0),
            (5.8, 4.4, 0.8, 4, THIRD, 0), (2.45, 4.4, 1.6, 4, THIRD, 1), (2.45, 4.4, 1.6, 4, THIRD, 2),
            (2.45, 4.4, 1.6, 4, THIRD, 3),
            (0.915, 4.4, 1.6, 2, THIRD, 0), (1.575, 4.4, 1.6, 2, THIRD, 0), (2.45, 3.5, 1.0, 2, THIRD, 0),
            (2.45, 4.4, 0.8, 2, THIRD, 2), (2.45, 4.4, 1.6, 4, 0.2, 0), (2.45, 4.4, 1.6, 4, 0.5, 0)),
}


def main(kinds: list[str]) -> int:
    folder = Path(tempfile.gettempdir()) / "chudware-antenna-fdtd"
    folder.mkdir(exist_ok=True)
    exe = kernel(folder)
    good = True
    if not kinds or "dipole" in kinds:
        good = all([dipole(exe, d) for d in (1.5, 1.0)])
    for kind, cases in CASES.items():
        if not kinds or kind in kinds:
            for case in cases:
                options = {"meander_turns": case[5]} if kind == "ifa" else {}
                good &= antenna(exe, kind, *case[:5], **options)["at_target_db"] < -5.0
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
