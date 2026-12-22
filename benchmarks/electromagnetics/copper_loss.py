"""Check trace copper loss against the current that flows inside the copper.

    python benchmarks/electromagnetics/copper_loss.py          # under a minute

``field2d.loss_db_per_mm`` assumes current in a thin skin and gets its share per face from the field
outside. Here nothing is assumed about where current flows: the diffusion equation for the magnetic
vector potential, ``laplacian(A) = mu sigma (dA/dt - E)``, is solved through the metal on a grid that
resolves the skin depth, and the resistance is the real part of voltage over current. Two grids are
extrapolated to zero step. ``services/ecad/test_board_em.py`` holds these numbers.
"""
from __future__ import annotations

import math
import sys
from pathlib import Path

import numpy as np
from scipy.sparse import coo_matrix, diags
from scipy.sparse.linalg import splu

sys.path.insert(0, str(Path(__file__).resolve().parent.parent.parent))

from services.ecad.field2d import loss_db_per_mm, solve  # noqa: E402

MU0 = 4e-7 * math.pi
SIGMA = 5.8e7
PLANE_MM = 0.035


def _away(a: float, b: float, fine: float) -> np.ndarray:
    """Grid lines from ``a`` to ``b``, finest at ``a``."""
    q = [0.0]
    while q[-1] + fine < b - a:
        q.append(q[-1] + fine)
        fine *= 1.35
    return a + np.array(q) * (b - a) / q[-1]


def _between(points: list[float], fine: float) -> np.ndarray:
    """Grid lines through ``points``, finest at each."""
    out = [np.array(points)]
    for a, b in zip(points, points[1:]):
        half = _away(0.0, (b - a) / 2, min(fine, (b - a) / 5))
        out += [a + half, b - half]
    return np.unique(np.round(np.concatenate(out), 11))


def resistance(w: float, t: float, h: float, h2: float, f: float, cells: float, gap: float = 0.0) -> float:
    """Ohm per metre of a trace and its plane or planes (``h2`` = 0: open above). With ``gap``, one leg
    of a pair carrying opposite currents. Sizes in mm; only the right half is solved."""
    fine = 1e3 / math.sqrt(math.pi * f * MU0 * SIGMA) / cells
    left, right = gap / 2, gap / 2 + (w if gap else w / 2)
    side = right + 12 * max(h, w)
    inner = _between([0.0, left, right], fine) if gap else right - _away(0.0, right, fine)[::-1]
    x = np.unique(np.round(np.r_[inner, _away(right, side, fine)], 11))
    y = _between([-PLANE_MM, 0.0, h, h + t] + ([h + t + h2, h + t + h2 + PLANE_MM] if h2 else []), fine)
    if not h2:
        y = np.r_[-_away(PLANE_MM, side, fine)[::-1][:-1], y, _away(h + t, h + t + side, fine)[1:]]
    nx, ny, dx, dy = len(x), len(y), np.diff(x), np.diff(y)
    xm, ym = np.meshgrid((x[:-1] + x[1:]) / 2, (y[:-1] + y[1:]) / 2)
    trace = (xm > left) & (xm < right) & (ym > h) & (ym < h + t)
    plane = (ym > -PLANE_MM) & (ym < 0) | (ym > h + t + h2) & bool(h2)

    def area(metal):
        quarter = dx[None] * dy[:, None] * metal / 4
        out = np.zeros((ny, nx))
        for a in (slice(None, -1), slice(1, None)):
            for b in (slice(None, -1), slice(1, None)):
                out[a, b] += quarter
        return out.ravel()

    gx, gy = np.zeros((ny, nx - 1)), np.zeros((ny - 1, nx))
    for s in (slice(None, -1), slice(1, None)):
        gx[s] += dy[:, None] / 2
        gy[:, s] += dx[None] / 2
    node = np.arange(nx * ny).reshape(ny, nx)
    a = np.r_[node[:, :-1].ravel(), node[:-1].ravel()]
    b = np.r_[node[:, 1:].ravel(), node[1:].ravel()]
    g = np.r_[(gx / dx[None]).ravel(), (gy / dy[:, None]).ravel()]
    stiffness = coo_matrix((np.r_[-g, -g, g, g], (np.r_[a, b, a, b], np.r_[b, a, a, b])),
                           shape=(nx * ny, nx * ny))
    metals = [area(trace), area(plane)]
    skin = 2j * math.pi * f * MU0 * SIGMA * 1e-6
    fixed = np.zeros((ny, nx), bool)
    fixed[0] = fixed[-1] = fixed[:, -1] = True
    fixed[:, 0] = gap > 0  # opposite currents: no field crosses the middle
    free = ~fixed.ravel()
    factor = splu((stiffness + diags(skin * sum(metals))).tocsr()[free][:, free].tocsc())
    current = np.zeros((2, 2), complex)
    for j, driven in enumerate(metals):
        potential = np.zeros(nx * ny, complex)
        potential[free] = factor.solve(driven[free].astype(complex))
        for i, metal in enumerate(metals):
            current[i, j] = SIGMA * 1e-6 * ((metal.sum() if i == j else 0) - skin * (metal @ potential))
    if gap:
        return (1 / current[0, 0]).real
    volts = np.linalg.solve(current, [1, -1])
    return (volts[0] - volts[1]).real / 2  # half the section carries half the current


CASES = [  # GHz, width, thickness, height below, height above, pair gap
    (1.0, 0.12, 0.035, 0.10, 0.0, 0), (1.0, 0.30, 0.035, 0.16, 0.0, 0), (1.0, 3.00, 0.035, 1.60, 0.0, 0),
    (1.0, 0.60, 0.070, 0.16, 0.0, 0), (1.0, 0.12, 0.017, 0.20, 0.2, 0), (1.0, 0.30, 0.035, 0.30, 0.3, 0),
    (1.0, 1.00, 0.035, 0.30, 0.3, 0), (1.0, 0.10, 0.035, 0.10, 0.1, 0), (10.0, 0.30, 0.035, 0.16, 0.0, 0),
    (10.0, 0.12, 0.017, 0.20, 0.2, 0), (0.1, 0.12, 0.017, 0.20, 0.2, 0), (0.02, 0.30, 0.035, 0.16, 0.0, 0),
    (0.005, 0.12, 0.035, 0.10, 0.0, 0), (1.0, 0.20, 0.035, 0.20, 0.0, 0.20),
    (1.0, 0.20, 0.035, 0.20, 0.0, 0.10), (1.0, 0.15, 0.017, 0.20, 0.2, 0.15)]


def main() -> int:
    worst = 0.0
    for ghz, w, t, h, h2, gap in CASES:
        coarse, fine = (resistance(w, t, h, h2, ghz * 1e9, n, gap) for n in (8, 14))
        exact = fine + (fine - coarse) * 8 / 6
        section = ((w, w) if gap else (w,), gap, t, ((h, 4.2, 0.0),), ((h2, 4.2, 0.0),) if h2 else ())
        r = solve(*section)
        nepers = loss_db_per_mm(*section, freq_ghz=ghz)["conductor_db_per_mm"] * math.log(10) / 20
        ohm = 2e3 * nepers * (r["z0_odd"] if gap else r["z0"])
        error = 100 * (ohm / exact - 1)
        worst = max(worst, abs(error))
        print(f"{ghz:6} GHz  w {w:4} t {t:5} h {h:4}/{h2:3} gap {gap:4}: inside the copper {exact:7.3f} "
              f"ohm/m, field2d {ohm:7.3f} ({error:+.1f} %)", flush=True)
    return 0 if worst < 12 else 1


if __name__ == "__main__":
    sys.exit(main())
