"""Exact peak stress in the fillet of a stepped bar or the root of a groove.

For judging Chudware and the handbook charts.

    python benchmarks/simsuite/shoulder_reference.py                     # table, all load cases
    python benchmarks/simsuite/shoulder_reference.py --case shaft_shoulder_tension --ratio 1.5 --root 0.1
    python benchmarks/simsuite/shoulder_reference.py --fit               # coefficients for the calculator, about half an hour

A small solver of its own: 8-node quadrilaterals on a mapped mesh of half the section, which
uses nothing from Chudware's engine. Round bars are solved as bodies of revolution (tension and torsion have
no term around the axis, bending has one cosine wave), flat bars in plane stress. The answer
is the peak on the arc divided by the nominal stress of the thin part, extrapolated from
two meshes. `spread` is the change between those two meshes in percent.
"""
from __future__ import annotations

import argparse
import math
import sys
from pathlib import Path

import numpy as np
import scipy.sparse as sp
import scipy.sparse.linalg as sl

NU = 0.3
CASES = ("shaft_shoulder_tension", "shaft_shoulder_bending", "shaft_shoulder_torsion",
         "flat_shoulder_tension", "flat_shoulder_bending",
         "shaft_u_groove_tension", "shaft_u_groove_bending", "shaft_u_groove_torsion")
_GAUSS = tuple(zip((-math.sqrt(0.6), 0.0, math.sqrt(0.6)), (5 / 9, 8 / 9, 5 / 9)))
_AT = ((-1, -1), (1, -1), (1, 1), (-1, 1), (0, -1), (1, 0), (0, 1), (-1, 0))


def _mesh(a: float, b: float, r: float, n: int, groove: bool):
    """Nodes (x, z) and 8-node quads: thin part half width a, thick part b, root radius r.

    The arc starts at (a, r) and turns towards the thick part below: a quarter circle when
    r <= b - a, otherwise as far as the thick part's side. Rings around it carry the stress
    peak, plain blocks fill the rest. A groove is half of it, cut where the arc starts.
    """
    centre, big = np.array([a + r, r]), r + 0.45 * a
    end = math.pi + math.acos(max(0.0, (a + r - b) / r))
    half = (math.pi + end) / 2
    top, foot = r + 4 * a, -4 * b
    na = 2 * n
    nr = max(2 * n, math.ceil(1.25 * n * math.log(big / r)))  # rings no thicker than about twice their width
    nc = n
    nz = max(3 * n, math.ceil(1.25 * n * math.log(1 + 4 * b / r)))

    def polar(radius, angle):
        return centre + radius * np.array([math.cos(angle), math.sin(angle)])

    def ring(s):
        return r * (big / r) ** s

    def away(length, s):  # from elements as small as the arc's to ones as large as the bar
        return r * ((1 + length / r) ** s - 1)

    def line(p, q, grade=1.0):
        p, q = np.array(p, float), np.array(q, float)
        return lambda s: p + (q - p) * s ** grade

    def patch(b0, b1, l0, l1):  # a block between four curves
        c00, c10, c01, c11 = b0(0), b0(1), b1(0), b1(1)
        return lambda u, v: ((1 - v) * b0(u) + v * b1(u) + (1 - u) * l0(v) + u * l1(v)
                             - (1 - u) * (1 - v) * c00 - u * (1 - v) * c10 - (1 - u) * v * c01 - u * v * c11)

    rest = max(0.0, b - a - r)
    mid, last = polar(big, half), polar(r, end)
    side = min(b, a + r)
    low = last - [0, big - r]
    outer = (lambda s: polar(big, half + (end - half) * s)) if end > 1.499 * math.pi else line(mid, low)

    def drop(s):
        return last - [0, ring(s) - r]

    blocks = [(lambda u, v: polar(ring(v), math.pi + (half - math.pi) * u), na, nr),
              (patch(lambda s: polar(r, half + (end - half) * s), outer, lambda s: polar(ring(s), half), drop), na, nr),
              (patch(line((0, r), (0, mid[1])), lambda s: polar(big, math.pi + (half - math.pi) * s),
                     line((0, r), (a + r - big, r)), line((0, mid[1]), mid)), na, nc),
              (patch(line((0, mid[1]), mid), line((0, foot), (mid[0], foot)),
                     line((0, mid[1]), (0, foot), 1.7), line(mid, (mid[0], foot), 1.7)), nc, nz),
              (patch(outer, line((mid[0], foot), (side, foot)),
                     line(mid, (mid[0], foot), 1.7), line(low, (side, foot), 1.7)), na, nz)]
    if groove:
        top = r
    else:
        blocks += [(lambda u, v: np.array([a + r - ring(v), r + away(top - r, u)]), nz, nr),
                   (lambda u, v: np.array([(a + r - big) * (1 - v), r + away(top - r, u)]), nz, nc)]
    if rest > 1e-9 * b:
        nx = max(2, math.ceil(1.25 * n * math.log(1 + rest / r)))
        blocks += [(lambda u, v: np.array([side + away(rest, u), r - ring(v)]), nx, nr),
                   (lambda u, v: np.array([side + away(rest, u), low[1] + (foot - low[1]) * v ** 1.7]), nx, nz)]
    points, quads = [], []
    for f, nx, ny in blocks:
        for i in range(nx):
            for j in range(ny):
                quads.append(range(len(points), len(points) + 8))
                points += [f((i + (x + 1) / 2) / nx, (j + (y + 1) / 2) / ny) for x, y in _AT]
    points = np.array(points, float)
    keys = np.round(points / (1e-7 * b)).astype(np.int64)
    # Two neighbours can round a shared node to either side; join by nearness, not by key.
    from scipy.spatial import cKDTree
    pairs = cKDTree(points).query_pairs(1e-6 * b, output_type="ndarray")
    graph = sp.coo_matrix((np.ones(len(pairs)), (pairs[:, 0], pairs[:, 1])), (len(keys), len(keys)))
    count, label = sp.csgraph.connected_components(graph, directed=False)
    nodes = np.zeros((count, 2))
    nodes[label] = points
    return nodes, label[np.array([list(q) for q in quads])], centre, foot, top


def _shape(x: float, y: float):
    h, d = np.zeros(8), np.zeros((2, 8))
    for i, (p, q) in enumerate(_AT[:4]):
        h[i] = (1 + p * x) * (1 + q * y) * (p * x + q * y - 1) / 4
        d[:, i] = p * (1 + q * y) * (2 * p * x + q * y) / 4, q * (1 + p * x) * (p * x + 2 * q * y) / 4
    for i, q in ((4, -1), (6, 1)):
        h[i], d[:, i] = (1 - x * x) * (1 + q * y) / 2, (-x * (1 + q * y), q * (1 - x * x) / 2)
    for i, p in ((5, 1), (7, -1)):
        h[i], d[:, i] = (1 + p * x) * (1 - y * y) / 2, (p * (1 - y * y) / 2, -y * (1 + p * x))
    return h, d


def _peak(case: str, a: float, b: float, r: float, n: int) -> float:
    groove = "groove" in case
    X, Q, centre, foot, top = _mesh(a, b, r, n, groove)
    load = case.split("_")[-1]
    flat, bend, twist = case.startswith("flat"), load == "bending", load == "torsion"
    nu = NU
    # Strains: xx, zz, around, xz, x-around, z-around; displacements x, z, around.
    C = np.zeros((6, 6))
    if flat:
        C[:2, :2] = np.array([[1, nu], [nu, 1]]) / (1 - nu * nu)
    else:
        C[:3, :3] = (np.full((3, 3), nu) + (1 - 2 * nu) * np.eye(3)) / ((1 + nu) * (1 - 2 * nu))
    C[3, 3] = C[4, 4] = C[5, 5] = 1 / (2 * (1 + nu))
    corners = X[Q]

    def strain(x, y):
        h, d = _shape(x, y)
        J = np.einsum("ai,nib->nab", d, corners)
        g = np.einsum("nab,bi->nai", np.linalg.inv(J), d)
        rad = corners[:, :, 0] @ h
        w = h[None] / np.maximum(rad, 1e-12 * b)[:, None]
        B = np.zeros((len(Q), 6, 24))
        B[:, 0, 0::3], B[:, 1, 1::3] = g[:, 0], g[:, 1]
        B[:, 3, 0::3], B[:, 3, 1::3] = g[:, 1], g[:, 0]
        if not flat:
            B[:, 2, 0::3] = w
            B[:, 4, 2::3], B[:, 5, 2::3] = g[:, 0] - w, g[:, 1]
            if bend:  # x and z go with cos, the way around with sin
                B[:, 2, 2::3], B[:, 4, 0::3], B[:, 5, 1::3] = w, -w, -w
        return B, np.abs(np.linalg.det(J)), rad

    K = np.zeros((len(Q), 24, 24))
    for x, wx in _GAUSS:
        for y, wy in _GAUSS:
            B, det, rad = strain(x, y)
            K += np.einsum("nki,kl,nlj,n->nij", B, C, B, det * wx * wy * (1.0 if flat else rad), optimize=True)
    dof = (3 * Q[:, :, None] + np.arange(3)).reshape(len(Q), 24)
    size = 3 * len(X)
    A = sp.coo_matrix((K.ravel(), (np.repeat(dof, 24, 1).ravel(), np.tile(dof, (1, 24)).ravel())), (size, size)).tocsc()
    f = np.zeros(size)
    # A bar is held at its thick end and pulled at the thin one, a groove the other way round.
    pulled, held = (foot, top) if groove else (top, foot)
    net = 1.0
    if groove:
        net = -((a / b) ** ((1 if flat else 2) + (0 if load == "tension" else 2)))
    for side in ((0, 4, 1), (1, 5, 2), (2, 6, 3), (3, 7, 0)):
        for ids in Q[:, side]:
            p = X[ids]
            if np.all(np.abs(p[:, 1] - pulled) < 1e-6 * b):
                for x, w in _GAUSS:
                    h, dh = np.array([x * (x - 1) / 2, 1 - x * x, x * (x + 1) / 2]), np.array([x - 0.5, -2 * x, x + 0.5])
                    at = h @ p[:, 0]
                    # Nominal stress 1 at the surface of the thin part.
                    pull = net if load == "tension" else net * at / a
                    f[3 * ids + (2 if twist else 1)] += h * pull * abs(dh @ p[:, 0]) * w * (1.0 if flat else at)
    axis, end = np.abs(X[:, 0]) < 1e-9 * b, np.abs(X[:, 1] - held) < 1e-6 * b
    fixed = np.zeros(size, bool)
    if twist:
        fixed[0::3] = fixed[1::3] = True
        fixed[2::3] = axis | end
    else:
        fixed[1::3] = end | (axis if bend else False)
        # The mirror plane of a groove only stops movement through it; one node stops the sideways slide.
        slide = np.zeros(len(X), bool)
        slide[np.argmin(np.hypot(X[:, 0], X[:, 1] - held))] = True
        fixed[0::3] = (slide if groove else end) if bend else axis | (end & (not groove))
        fixed[2::3] = (slide if groove else end) if bend and not flat else True
    free = np.flatnonzero(~fixed)
    u = np.zeros(size)
    u[free] = sl.spsolve(A[free][:, free], f[free])
    total, seen = np.zeros((len(X), 6)), np.zeros(len(X))
    for i, (x, y) in enumerate(_AT):
        B, _, _ = strain(x, y)
        np.add.at(total, Q[:, i], np.einsum("kl,nlj,nj->nk", C, B, u[dof]))
        np.add.at(seen, Q[:, i], 1)
    s = total / seen[:, None]
    on = np.abs(np.hypot(*(X - centre).T) - r) < 1e-6 * b
    if twist:
        return float(np.hypot(s[on, 4], s[on, 5]).max())
    return float(((s[on, 0] + s[on, 1]) / 2 + np.hypot((s[on, 0] - s[on, 1]) / 2, s[on, 3])).max())


def reference(case: str, ratio: float, root: float, n: int = 3) -> tuple[float, float]:
    """(stress factor, spread %) for D/d = ratio and r/d = root."""
    if case not in CASES:
        raise ValueError(f"case must be one of {CASES}")
    if not (ratio > 1 and root > 0):
        raise ValueError("needs D > d and r > 0")
    coarse, fine = (_peak(case, 0.5, ratio / 2, root, k) for k in (n, 2 * n))
    return fine + (fine - coarse) / 3, 100 * abs(fine / coarse - 1)


def calculator(case: str, ratio: float, root: float) -> tuple[float, float]:
    """What Chudware's calculator gives: (its factor, the handbook's), nan outside the handbook's range."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from services.research.calcs.stress_concentration import stress_concentration
    geometry, load = case.rsplit("_", 1)
    got = stress_concentration(geometry, load, ratio, 1.0, root,
                               **({"L_mm": 10 * ratio} if geometry == "flat_shoulder" else {}))
    return (got["answer"]["kt"], got["answer"]["kt_handbook"]) if got.get("ok") else (math.nan, math.nan)


# The range of the handbook fits, in h/r and 2h/D with h = (D - d)/2.
DEPTHS = (0.02, 0.06, 0.12, 0.2, 0.3, 0.45, 0.6, 0.75, 0.9)
STEEPNESS = (0.1, 0.25, 0.5, 1, 1.5, 2, 3, 5, 8, 12, 20, 50)


def sample(case: str, depths=DEPTHS) -> list[tuple[float, float, float]]:
    """(2h/D, h/r, exact factor) over the range of the handbook fit."""
    rows = []
    for x in depths:
        for q in STEEPNESS if "groove" in case else STEEPNESS[:-1]:
            ratio = 1 / (1 - x)
            rows.append((x, q, reference(case, ratio, (ratio - 1) / 2 / q)[0]))
    return rows


def fit(rows) -> list[tuple[np.ndarray, float]]:
    """The handbook's own form, below and above h/r = 2: rows (constant, sqrt(h/r), h/r) of the four
    coefficients of 1, x, x^2, x^3 with x = 2h/D, and the largest error in percent."""
    out = []
    x, q, k = np.array(rows, float).T
    for part in (q <= 2, q >= 2):
        terms = np.stack([x[part] ** i * q[part] ** e for i in range(4) for e in (0, 0.5, 1)], 1)
        weighted = terms / k[part, None]
        c = np.linalg.lstsq(weighted, np.ones(part.sum()), rcond=None)[0]
        out.append((c.reshape(4, 3), 100 * float(np.abs(weighted @ c - 1).max())))
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--case", choices=CASES, action="append")
    ap.add_argument("--ratio", type=float, action="append", help="D/d")
    ap.add_argument("--root", type=float, action="append", help="r/d")
    ap.add_argument("--fit", action="store_true", help="fit the exact values over the whole range")
    a = ap.parse_args()
    if a.fit:
        for case in a.case or CASES:
            for c, worst in fit(sample(case)):
                print(case, np.array2string(c, precision=3, separator=", ").replace("\n", ""), f"worst {worst:.2f} %", flush=True)
        return
    print(f"{'case':24}{'D/d':>6}{'r/d':>7}{'h/r':>7}{'exact':>8}{'spread':>8}{'calc':>8}{'off':>8}{'handbook':>10}{'off':>8}")
    for case in a.case or CASES:
        for ratio in a.ratio or (1.2, 1.5, 2.0, 3.0):
            for root in a.root or (0.025, 0.05, 0.1, 0.2):
                exact, spread = reference(case, ratio, root)
                own, chart = calculator(case, ratio, root)
                print(f"{case:24}{ratio:6g}{root:7g}{(ratio - 1) / 2 / root:7.2f}{exact:8.3f}{spread:7.1f}%"
                      f"{own:8.3f}{100 * (own / exact - 1):+7.1f}%{chart:10.3f}{100 * (chart / exact - 1):+7.1f}%", flush=True)


if __name__ == "__main__":
    main()
