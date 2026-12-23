"""Check the composite solid solver and the laminate calculator against exact and published answers.

    CHUDWARE_LIBCHUDWARE=<libchudware> python benchmarks/composites/verify_composites.py

Takes under a minute. References:
  plate   Exact elasticity of a simply supported cross-ply plate, solved here through the thickness
          with a matrix exponential (method: Pagano, J. Composite Materials 4, 1970, 20). The program is
          first held to the four-layer values printed in arXiv:1312.4032, Table 2.
  strip   NAFEMS R0031 test 1. Targets 684 MPa, -4.1 MPa and -1.06 mm as printed in the Abaqus benchmark
          guide, 4.9.1. Size, layup and first support as printed in Ansys VMR031-T1, elastic constants as
          printed by Ansys and Altair. The original report was not read. Ansys lists the second support at
          45 mm; 40 mm, the mirror of the first at 10 mm on a 50 mm strip, is our reading.
  cure    Laminate theory with rotated tensors, separate from core/mechanical/composite.cpp.
  moved   The same part at five places in space. Only rounding changes, so the change in deflection and
          peak ply stress must stay below the reported solution_error.
Exits 1 when a result leaves its band.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
from scipy.linalg import expm

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from services.mcp import core_bridge as cb  # noqa: E402

failed = False


def check(name: str, value: float, reference: float, band_pct: float) -> None:
    global failed
    off = 100 * (value / reference - 1)
    ok = abs(off) <= band_pct
    failed |= not ok
    print(f"{'ok  ' if ok else 'FAIL'} {name:<52} {value:>11.5g} {reference:>11.5g} {off:>+7.2f} % (band {band_pct:g})")


# ------------------------------------------------------------------ exact plate

def stiffness(m: dict, angle: int) -> np.ndarray:
    s = np.diag([1 / m[k] for k in ("E1_mpa", "E2_mpa", "E3_mpa", "G23_mpa", "G13_mpa", "G12_mpa")])
    s[0, 1] = s[1, 0] = -m["nu12"] / m["E1_mpa"]
    s[0, 2] = s[2, 0] = -m["nu13"] / m["E1_mpa"]
    s[1, 2] = s[2, 1] = -m["nu23"] / m["E2_mpa"]
    c = np.linalg.inv(s)
    order = [1, 0, 2, 4, 3, 5] if angle == 90 else range(6)
    return c[np.ix_(order, order)]


def exact_plate(plies: list, a: float, q0: float) -> np.ndarray:
    """Amplitudes (z, u, v, w, txz, tyz, szz, sxx, syy) under q0 sin(pi x/a) sin(pi y/a) on top."""
    p = np.pi / a
    layers = []
    for angle, t, m in plies:
        c = stiffness(m, angle)
        r13, r23 = c[0, 2] / c[2, 2], c[1, 2] / c[2, 2]
        q11, q12, q22 = c[0, 0] - c[0, 2] * r13, c[0, 1] - c[0, 2] * r23, c[1, 1] - c[1, 2] * r23
        g = c[5, 5]
        A = np.zeros((6, 6))
        A[0, 2] = A[1, 2] = -p
        A[0, 3], A[1, 4] = 1 / c[4, 4], 1 / c[3, 3]
        A[2, 0], A[2, 1], A[2, 5] = r13 * p, r23 * p, 1 / c[2, 2]
        A[3, 0], A[3, 1], A[3, 5] = p * p * (q11 + g), p * p * (q12 + g), -p * r13
        A[4, 0], A[4, 1], A[4, 5] = p * p * (q12 + g), p * p * (q22 + g), -p * r23
        A[5, 3] = A[5, 4] = p
        layers.append((A, t, (q11, q12, q22, r13, r23)))
    whole = np.eye(6)
    for A, t, _ in layers:
        whole = expm(A * t) @ whole
    state, z, rows = np.r_[np.linalg.solve(whole[3:, :3], [0, 0, q0]), 0, 0, 0], 0., []
    for A, t, (q11, q12, q22, r13, r23) in layers:
        for f in (0, .5, 1):
            y = expm(A * t * f) @ state
            rows.append((z + t * f, *y, -p * (q11 * y[0] + q12 * y[1]) + r13 * y[5],
                         -p * (q12 * y[0] + q22 * y[1]) + r23 * y[5]))
        state, z = expm(A * t) @ state, z + t
    return np.array(rows)


def grid(xs, ys) -> tuple[list, list]:
    points = [[float(x), float(y), 0.] for y in ys for x in xs]
    n, triangles = len(xs), []
    for j in range(len(ys) - 1):
        for i in range(n - 1):
            a, b = j * n + i, j * n + i + n
            triangles += [[a, a + 1, b + 1], [a, b + 1, b]] if (i + j) % 2 else [[a, a + 1, b], [a + 1, b + 1, b]]
    return points, triangles


def stiff_joints(plies: int, k: float) -> list:
    return [{"plies": [i, i + 1], "source": "never cracks", "K_n_mm3": k, "normal_mpa": 1e4, "shear_mpa": 1e4,
             "GI_n_mm": 1e4, "GII_n_mm": 1e4, "eta": 1} for i in range(1, plies)]


def solve(study: dict) -> dict:
    result = cb.call("sim_run_composite", {"study": study})
    if not result.get("ok"):
        raise SystemExit(f"FAIL {result.get('error')}")
    return result


def plate_study(material: str, a: float, h: float, n: int, q0: float) -> dict:
    """A quarter of the plate, supported so that the exact solution fits the mesh boundary."""
    half, e, free = a / 2, 1e-6 * a, None
    xs = np.linspace(0, half, n + 1)
    points, triangles = grid(xs, xs)

    def hold(lo, hi, d):
        return {"box_mm": [[*lo, -e], [*hi, h + e]], "displacement_mm": d}

    # x = 0 and y = 0 are simply supported edges; x = a/2 and y = a/2 are symmetry planes.
    edges = [hold((-e, e), (e, half + e), [free, 0, 0]),
             hold((e, -e), (half + e, e), [0, free, 0]),
             hold((-e, -e), (e, e), [0, 0, 0]), hold((half - e, e), (half + e, half + e), [0, free, free]),
             hold((e, half - e), (half + e, half + e), [free, 0, free])]
    d, loads = half / n, []
    mean = [(np.cos(np.pi * i * d / a) - np.cos(np.pi * (i + 1) * d / a)) * a / np.pi / d for i in range(n)]
    for i in range(n):
        for j in range(n):
            loads.append({"box_mm": [[i * d - e, j * d - e, h - e], [(i + 1) * d + e, (j + 1) * d + e, h + e]],
                          "pressure_mpa": q0 * mean[i] * mean[j]})
    return {"mesh": {"points_mm": points, "triangles": triangles}, "reference": [1, 0, 0],
            "plies": [{"material": material, "angle_deg": g, "thickness_mm": h / 3} for g in (0, 90, 0)],
            "interfaces": stiff_joints(3, 200 * 10000 / (h / 3)), "constraints": edges, "loads": loads}


def plates(card: dict) -> None:
    unit = dict(E1_mpa=25., E2_mpa=1., E3_mpa=1., G12_mpa=.5, G13_mpa=.5, G23_mpa=.2, nu12=.25, nu13=.25, nu23=.25)
    rows = exact_plate([(g, .25, unit) for g in (0, 90, 90, 0)], 100., 1.)
    check("exact program: a/h 100, w (printed 0.4347)", np.interp(.5, rows[:, 0], rows[:, 3]) / 1e6, .4347, .1)
    check("exact program: a/h 100, sxx (printed 0.5390)", rows[-1, 7] / 1e4, .5390, .1)
    a = 100.
    for ratio, q0 in ((4, 1.), (10, 1.), (50, .01), (100, .01), (200, .01)):
        h = a / ratio
        exact = exact_plate([(g, h / 3, card) for g in (0, 90, 0)], a, -q0)
        r = solve(plate_study("ud_carbon_epoxy_55", a, h, 12, q0))
        check(f"plate a/h {ratio}: deflection, estimate {r['mesh_error_pct']:.1f} %",
              r["summary"]["max_displacement_mm"], np.abs(exact[:, 3]).max(), 2)


# ------------------------------------------------------------------ published strip

def strip() -> None:
    # One quarter: midspan at x = 0, support 15 mm away, mid width at y = 0.
    xs = [0, .25, .5, 1, 1.5, 2, *range(3, 14), 14, 14.5, 15, 15.5, 16, 17, *range(18, 26)]
    points, triangles = grid(xs, np.linspace(0, 5, 5))
    strengths = dict.fromkeys((f"{k}_mpa" for k in ("Xt", "Xc", "Yt", "Yc", "Zt", "Zc", "S12", "S13", "S23")), 2000)
    card = {"source": "NAFEMS R0031", "condition": "benchmark", "reinforcement": "benchmark",
            "mechanical": dict(density_g_cm3=1.6, E1_mpa=1e5, E2_mpa=5e3, E3_mpa=5e3, G12_mpa=3e3, G13_mpa=2e3,
                               G23_mpa=2e3, nu12=.4, nu13=.3, nu23=.3, **strengths)}
    e, free = 1e-6, None
    plies = [{"material": "nafems", "angle_deg": 90 * (i % 2), "thickness_mm": .4 if i == 3 else .1}
             for i in range(7)]
    r = solve({
        "mesh": {"points_mm": points, "triangles": triangles}, "reference": [1, 0, 0], "plies": plies,
        "custom_cards": {"nafems": card}, "interfaces": stiff_joints(7, 1e8), "detail": True,
        "constraints": [{"box_mm": [[-e, e, -e], [e, 9, 2]], "displacement_mm": [0, free, free]},
                        {"box_mm": [[e, -e, -e], [26, e, 2]], "displacement_mm": [free, 0, free]},
                        {"box_mm": [[-e, -e, -e], [e, e, 2]], "displacement_mm": [0, 0, free]},
                        {"box_mm": [[15 - e, -e, -e], [15 + e, 9, e]], "displacement_mm": [free, free, 0]}],
        "loads": [{"box_mm": [[-e, -e, 1 - e], [.25 + e, 9, 1 + e]], "force_n": [0, 0, -25]}]})
    at_e = next(n for n in r["nodes"] if np.allclose(n["point_mm"], 0, atol=1e-6))
    check("NAFEMS R0031/1: deflection at E", at_e["displacement_mm"][2], -1.06, 1)
    # The target is laminate theory. A solid also sees the line load itself, which adds 2.2 % within
    # 1.5 mm of midspan, and the free edge, which adds 0.9 %. Both hold on a mesh twice as fine.
    check("NAFEMS R0031/1: highest bending stress", r["ply_peaks"][0]["stress_mpa"][0], 684, 4)
    print("       of which about +2.2 % is the line load, within 1.5 mm of it, and +0.9 % the free edge; not the mesh.\n"
          "       Original report not read; second support taken at 40 mm, where Ansys prints 45.")
    shear = [p["traction_mpa"][0] for p in r["interface_points"]
             if p["plies"][0] == 1 and abs(p["at_mm"][0] - 7.5) < 1.01]
    check("NAFEMS R0031/1: interlaminar shear", float(np.mean(shear)), 4.1, 3)


# ------------------------------------------------------------------ cure stress

def transverse_stress(angles, t: float, m: dict, load: list, change: float) -> float:
    """Highest transverse ply stress by laminate theory, for symmetric stacks loaded in their plane."""
    d = 1 - m["nu12"] ** 2 * m["E2_mpa"] / m["E1_mpa"]
    q = np.zeros((2, 2, 2, 2))
    q[0, 0, 0, 0], q[1, 1, 1, 1] = m["E1_mpa"] / d, m["E2_mpa"] / d
    q[0, 0, 1, 1] = q[1, 1, 0, 0] = m["nu12"] * m["E2_mpa"] / d
    q[0, 1, 0, 1] = q[0, 1, 1, 0] = q[1, 0, 0, 1] = q[1, 0, 1, 0] = m["G12_mpa"]
    pairs, turned, total, heat = ((0, 0), (1, 1), (0, 1)), [], np.zeros((3, 3)), np.zeros(3)
    for angle in angles:
        c, s = np.cos(np.radians(angle)), np.sin(np.radians(angle))
        r = np.array([[c, -s], [s, c]])
        g = np.einsum("ai,bj,ck,dl,ijkl->abcd", r, r, r, r, q)
        ql = np.array([[g[i + j] for j in pairs] for i in pairs])
        al = r @ np.diag([m["alpha1_ppm_k"], m["alpha2_ppm_k"]]) @ r.T * 1e-6 * change
        strain = np.array([al[0, 0], al[1, 1], 2 * al[0, 1]])
        total += t * ql
        heat += t * ql @ strain
        turned.append((r, ql, strain))
    mid = np.linalg.solve(total, np.asarray(load, float) + heat)
    out = []
    for r, ql, strain in turned:
        s = ql @ (mid - strain)
        out.append((r.T @ np.array([[s[0], s[2]], [s[2], s[1]]]) @ r)[1, 1])
    return max(out)


def cure(card: dict) -> None:
    angles, t = (0, 45, -45, 90, 90, -45, 45, 0), .125
    r = cb.call("composite_layup", {
        "plies": [{"material": "ud_carbon_epoxy_55", "angle_deg": a, "thickness_mm": t} for a in angles],
        "membrane_n_per_mm": [20, 0, 0], "stress_free_c": 120, "service_c": 20})
    found = max(p[side]["stress_12_mpa"][1] for p in r["plies"] for side in ("bottom", "top"))
    check("cure 100 C and 20 N/mm: transverse ply stress", found,
          transverse_stress(angles, t, card, [20, 0, 0], -100), .01)


# ------------------------------------------------------------------ rounding in the solve

def clamped(points: list, triangles: list, angles: tuple, t: float, k: float, refinements: int) -> dict:
    """Held at x = 0, tip load at the far end, plies of thickness t."""
    e, end, h = 1e-6, max(p[0] for p in points), t * len(angles)
    return {"mesh": {"points_mm": points, "triangles": triangles, "refinements": refinements},
            "reference": [1, 0, 0], "interfaces": stiff_joints(len(angles), k),
            "plies": [{"material": "ud_carbon_epoxy_55", "angle_deg": a, "thickness_mm": t} for a in angles],
            "constraints": [{"box_mm": [[-e, -e, -e], [e, 21, h + e]], "displacement_mm": [0, 0, 0]}],
            "loads": [{"box_mm": [[end - e, -e, -e], [end + e, 21, h + e]], "force_n": [0, 0, 1e-4]}]}


def holed() -> tuple[list, list]:
    """60 x 20 mm with an 8 mm hole in the middle."""
    points, triangles, index = [], [], {}

    def point(x: float, y: float) -> int:
        key = round(x, 7), round(y, 7)
        if key not in index:
            index[key] = len(points)
            points.append([x, y, 0.])
        return index[key]

    def quad(a: int, b: int, c: int, d: int) -> None:
        triangles.extend([[a, b, c], [a, c, d]])

    def ring(i: int, j: int) -> int:
        c, s = np.cos(np.pi * (j % 32) / 16), np.sin(np.pi * (j % 32) / 16)
        r = 4 + (10 / max(abs(c), abs(s)) - 4) * (i / 4) ** 1.3
        return point(30 + r * c, 10 + r * s)

    for i in range(4):
        for j in range(32):
            quad(ring(i, j), ring(i + 1, j), ring(i + 1, j + 1), ring(i, j + 1))
    ys = sorted({y for x, y in index if abs(x - 40) < 1e-6})
    for start in (0, 40):
        for x in np.linspace(start, start + 20, 6)[:-1]:
            for low, high in zip(ys, ys[1:]):
                quad(point(x, low), point(x + 4, low), point(x + 4, high), point(x, high))
    return points, triangles


def moved() -> None:
    global failed
    rows = grid(np.linspace(0, 100, 11), np.linspace(0, 20, 3))
    for name, study in (
            ("thick plate a/h 5", plate_study("ud_carbon_epoxy_55", 100., 20., 4, .001)),
            ("strip 0/0, L/h 200, K 1e9", clamped(*rows, (0, 0), .25, 1e9, 0)),
            ("strip 45/45, L/h 200, K 1e8", clamped(*rows, (45, 45), .25, 1e8, 2)),
            ("strip 45/-45, L/h 200, K 1e8", clamped(*rows, (45, -45), .25, 1e8, 2)),
            ("hole, 0/90, L/h 300, K 1e8", clamped(*holed(), (0, 90), .1, 1e8, 0))):
        found = []
        for d in ((0, 0, 0), (37.31, -11.7, 3.3), (-61.13, 5.9, -7.7), (3.1, 71.7, .37), (211.7, -3.3, 19.9)):
            r = solve({**study, "mesh": {**study["mesh"], "points_mm": (np.array(study["mesh"]["points_mm"]) + d).tolist()},
                       **{k: [{**c, "box_mm": (np.array(c["box_mm"]) + d).tolist()} for c in study[k]]
                          for k in ("constraints", "loads")}})
            found.append((r["summary"]["max_displacement_mm"],
                          max(np.abs(p["stress_mpa"]).max() for p in r["ply_peaks"]), r["solution_error"]))
        w, stress, estimate = np.array(found).T
        real = max(np.ptp(w) / w[0], np.ptp(stress) / stress[0])
        failed |= not real < estimate.min()
        print(f"{'ok  ' if real < estimate.min() else 'FAIL'} {'moved: ' + name:<52} {real:>11.2g} {estimate.min():>11.2g}"
              "  (largest change, and the estimate it must stay below)")


def main() -> int:
    registry = json.loads((ROOT / "core/data/materials/registry.json").read_text(encoding="utf-8"))
    card = registry["materials"]["ud_carbon_epoxy_55"]["mechanical"]
    print(f"     {'case':<52} {'result':>11} {'reference':>11}")
    plates(card)
    strip()
    cure(card)
    moved()
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
