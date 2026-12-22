#!/usr/bin/env python3
"""Accuracy of run_pipe_flow against exact solutions and published measurements.

    CHUDWARE_LIBCHUDWARE=<libchudware> CHUDWARE_ENGINE_DAEMON=0 \
        python benchmarks/pipe_flow/verify_pipe_flow.py [laminar|turbulent|openfoam ...]

``laminar`` and ``turbulent`` (built-in solver) take a few minutes together; ``openfoam`` takes
hours and needs OpenFOAM.  Each line prints the computed value, the reference and their ratio.

References.  Round duct 64/Re, square 56.91/Re, 2:1 rectangle 62.19/Re, annulus (ri/ro 0.5)
95.25/Re: exact series solutions (White, Viscous Fluid Flow).  Curved pipe, laminar: White 1929
as quoted there.  Developing laminar flow: Shah 1978.  Straight turbulent pipe: Colebrook 1939.
Turbulent 90-degree bend: Spedding, Benard & McNally, Proc. IMechE E 217 (2003), eqs 2, 4 and 5,
stated there as within +3/-2 % of measurements to Re 3e5.  Sudden expansion: Borda-Carnot.
Sudden contraction: 0.5 (1 - A2/A1)^0.75 (Idelchik).
"""
import math
import os
import struct
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
RHO, MU, D = 1000.0, 1e-3, 10.0


def circle(r, n=96):
    """Polygon with the circle's area."""
    t = 2 * np.pi * np.arange(n) / n
    r = r * math.sqrt(math.pi / (n * math.sin(math.pi / n) * math.cos(math.pi / n)))
    return np.c_[r * np.cos(t), r * np.sin(t)]


def rect(a, b, roll=0.0):
    c, s = math.cos(math.radians(roll)), math.sin(math.radians(roll))
    return np.array([[-a, -b], [a, -b], [a, b], [-a, b]]) / 2 @ np.array([[c, s], [-s, c]])


def bend_path(leg_in, radius, leg_out, angle, n=48):
    path = [(0, 0, 1, 0)]
    for a in np.radians(angle) * np.arange(n + 1) / n:
        path.append((leg_in + radius * math.sin(a), radius * (1 - math.cos(a)),
                     math.cos(a), math.sin(a)))
    x, y, c, s = path[-1]
    return path + [(x + leg_out * c, y + leg_out * s, c, s)]


def ring(p, section):
    x, y, tx, ty = p
    return np.c_[x - section[:, 0] * ty, y + section[:, 0] * tx, section[:, 1]]


def shell(rings, close=True):
    n, tris = len(rings[0]), []
    for a, b in zip(rings, rings[1:]):
        for i in range(n):
            j = (i + 1) % n
            tris += [(a[i], a[j], b[j]), (a[i], b[j], b[i])]
    if close:
        for r, flip in ((rings[0], True), (rings[-1], False)):
            c = r.mean(axis=0)
            for i in range(n):
                j = (i + 1) % n
                tris.append((c, r[j], r[i]) if flip else (c, r[i], r[j]))
    return tris


def tube(path, section):
    return shell([ring(p, section) for p in path])


def stepped(d1, l1, d2, l2):
    x = [(0, 0, 1, 0), (l1, 0, 1, 0), (l1, 0, 1, 0), (l1 + l2, 0, 1, 0)]
    return shell([ring(p, circle(d / 2)) for p, d in zip(x, (d1, d1, d2, d2))])


def annulus(length, ro, ri):
    ends = [(0, 0, 1, 0), (length, 0, 1, 0)]
    o, i = [ring(p, circle(ro)) for p in ends], [ring(p, circle(ri)) for p in ends]
    tris = shell(o, close=False) + [(a, c, b) for a, b, c in shell(i, close=False)]
    n = len(o[0])
    for k in range(n):
        j = (k + 1) % n
        tris += [(i[0][k], o[0][j], o[0][k]), (i[0][k], i[0][j], o[0][j]),
                 (i[1][k], o[1][k], o[1][j]), (i[1][k], o[1][j], i[1][j])]
    return tris


def solve(tris, outlet, re, d_mm=D, **params):
    from services.mcp import core_bridge as cb

    u = re * MU / (RHO * d_mm * 1e-3)
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "bore.stl")
        save(path, tris)
        out = cb.call("sim_run_pipe_flow", {
            "stl_path": path, "inlet": {"point": [0, 0, 0], "normal": [1, 0, 0]},
            "outlet": {"point": outlet[:3], "normal": outlet[3:]}, "density_kgm3": RHO,
            "viscosity_pas": MU, "mean_velocity_ms": u, **params})
    if not out.get("ok"):
        raise SystemExit(f"solve refused: {out}")
    return out, 0.5 * RHO * u * u


def save(path, tris):
    with open(path, "wb") as fh:
        fh.write(b" " * 80 + struct.pack("<I", len(tris)))
        for t in np.array(tris, np.float32):
            fh.write(struct.pack("<12fH", 0, 0, 0, *t.reshape(-1), 0))


def colebrook(re, rough=0.0):
    f = 0.02
    for _ in range(60):
        f = (-2 * math.log10(rough / 3.7 + 2.51 / (re * math.sqrt(f)))) ** -2
    return f


def show(name, value, reference, note=""):
    print(f"{name:58s} {value:10.4f} {reference:10.4f} {value / reference:7.3f}  {note}", flush=True)


def note(out):
    p = out["accuracy"]
    return f"{out.get('voxels', '')} cells, {out['steps']} it, {p['rating']}" + (
        "" if out["converged"] else ", NOT CONVERGED")


def laminar():
    length = 60.0
    end = [length, 0, 0, -1, 0, 0]
    straight = bend_path(length / 2, 0, length / 2, 0, 1)
    for re in (1, 100, 1000, 2000):
        for c in (8, 12, 16, 20):
            if c != 20 and re != 100:
                continue
            out, q = solve(tube(straight, circle(D / 2)), end, re, cells_across=c)
            show(f"round duct Re {re}, {c} cells across: f Re", out["dp_pa"] / q * D / length * re,
                 64, note(out))
    r = np.array([0, 2, 4])
    out, q = solve(tube(straight, circle(D / 2)), end, 100, probe_points=[[40, x, 0] for x in r])
    for x, probe in zip(r, out["probes"]):
        show(f"round duct velocity at r/R {x / 5:.1f}, u/U",
             probe["velocity_ms"][0] / out["mean_velocity_ms"], 2 * (1 - (x / 5) ** 2))
    for roll in (0, 30):
        out, q = solve(tube(straight, rect(D, D, roll)), end, 100)
        show(f"square duct rolled {roll} degrees: f Re", out["dp_pa"] / q * D / length * 100,
             56.91, note(out))
    out, q = solve(tube(straight, rect(15, 7.5)), end, 100)
    show("2:1 rectangle: f Re", out["dp_pa"] / q * D / length * 100, 62.19, note(out))
    out, q = solve(annulus(length, 10, 5), end, 100)
    show("annulus ri/ro 0.5: f Re", out["dp_pa"] / q * D / length * 100, 95.25, note(out))
    out, q = solve(tube(straight, circle(D / 2)), end, 100, inlet_profile="uniform")
    x = length / D / 100
    fanning = 3.44 / math.sqrt(x) + (16 + 0.3125 / x - 3.44 / math.sqrt(x)) / (1 + 0.00021 / x ** 2)
    show("uniform inflow, 6 D at Re 100: dp/q", out["dp_pa"] / q, 4 * fanning * x, note(out))
    for re, c in ((200, 10), (200, 16), (1000, 10), (1000, 16)):
        path = bend_path(15, 50, 15, 180)
        x, y, tx, ty = path[-1]
        out, q = solve(tube(path, circle(D / 2)), [x, y, 0, -tx, -ty, 0], re, cells_across=c)
        s = np.array([(p["s_mm"], p["p_pa"]) for p in out["pressure_profile"]])
        s = s[(s[:, 0] > 15 + 25 * np.pi) & (s[:, 0] < 15 + 45 * np.pi)]
        dean = re / math.sqrt(10)
        show(f"curved pipe R/r 10, Re {re}, {c} cells: f/f straight",
             -np.polyfit(*s.T, 1)[0] * D / q / (64 / re),
             1 / (1 - (1 - (11.6 / dean) ** 0.45) ** 2.2), note(out))


def turbulent():
    path = bend_path(40, 0, 40, 0, 1)
    for rough in (0.0, 1e-3, 1e-2):
        for re in ((4e3, 1e4, 5e4, 1e5, 1e6) if rough == 0 else (1e5, 1e6)):
            out, q = solve(tube(path, circle(D / 2)), [80, 0, 0, -1, 0, 0], re,
                           roughness_mm=rough * D)
            show(f"straight pipe Re {re:g}, ks/D {rough:g}: dp/q", out["dp_pa"] / q,
                 8 * colebrook(re, rough), note(out))
    for name, tris, outlet, d, k, legs in fittings():
        for re in (1e5,):
            out, q = solve(tris, outlet, re, d_mm=d, cells_across=12)
            show(f"{name}, Re {re:g}: K", fitting_k(out, q, re, legs), k(re), note(out))


def fittings():
    """name, triangles, outlet plane, inlet diameter, K(Re) on the inlet head, straight legs."""
    def bend90(ratio):
        def k(re):
            curved = 2 * ratio
            x = re / curved ** 2
            phi = (0.003625 + 0.038 * x ** -0.25) / math.sqrt(curved)
            return 0.3164 * re ** -0.25 * (19.8333 * phi * re ** 0.25 * curved
                                           + 22.2126 * x ** 0.7888 * re ** -0.71438)
        return k

    for ratio in (1.5, 3.0):
        path = bend_path(D, ratio * D, D, 90)
        x, y, tx, ty = path[-1]
        yield (f"90 degree bend r/D {ratio}", tube(path, circle(D / 2)), [x, y, 0, -tx, -ty, 0], D,
               bend90(ratio), [(D, 1), (D, 1)])
    for d1, d2 in ((10, 20), (10, 15), (20, 10)):
        area = (d1 / d2) ** 2
        yield (f"sudden {'expansion' if d2 > d1 else 'contraction'} {d1} to {d2} mm",
               stepped(d1, 2 * d1, d2, 2 * d2), [2 * d1 + 2 * d2, 0, 0, -1, 0, 0], d1,
               (lambda re, a=area: (1 - a) ** 2 if a < 1 else 0.5 * (1 - 1 / a) ** 0.75 * a * a),
               [(2 * d1, 1), (2 * d2, area)])


def fitting_k(out, q, re, legs):
    """Total-pressure loss less the straight legs' friction, on the inlet head."""
    d = out["hydraulic_diameter_mm"]
    k = out["total_loss_pa"] / q
    for length, speed in legs:
        d_leg = d / math.sqrt(speed)
        k -= colebrook(re * speed * d_leg / d) * length / d_leg * speed ** 2
    return k


def openfoam():
    from services.sim.foam_pipe import run_openfoam_pipe

    cases = [("straight pipe", tube(bend_path(10, 0, 10, 0, 1), circle(D / 2)),
              [20, 0, 0, -1, 0, 0], D, lambda re: 2 * colebrook(re), [])]
    for name, tris, outlet, d, k, legs in cases + list(fittings()):
        for re in ((1e4, 1e5) if name == "straight pipe" else (1e5,)):
            with tempfile.TemporaryDirectory() as folder:
                path = os.path.join(folder, "bore.stl")
                save(path, tris)
                u = re * MU / (RHO * d * 1e-3)
                out = run_openfoam_pipe(
                    path, {"point": [0, 0, 0], "normal": [1, 0, 0]},
                    {"point": outlet[:3], "normal": outlet[3:]}, RHO, MU, mean_velocity_ms=u)
            q, p = 0.5 * RHO * u * u, out["provenance"]
            kinetic = out["total_loss_pa"] - out["dp_pa"]
            for dp, cells in zip(p["dp_pa_by_mesh"], p["cells"]):
                show(f"{name}, Re {re:g}: K",
                     fitting_k({**out, "total_loss_pa": dp + kinetic}, q, re, legs), k(re),
                     f"{cells} cells")


if __name__ == "__main__":
    print(f"{'case':58s} {'computed':>10s} {'reference':>10s} {'ratio':>7s}")
    for part in sys.argv[1:] or ["laminar", "turbulent"]:
        {"laminar": laminar, "turbulent": turbulent, "openfoam": openfoam}[part]()
