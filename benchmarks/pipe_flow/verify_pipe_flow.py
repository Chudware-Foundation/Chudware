#!/usr/bin/env python3
"""Accuracy of run_pipe_flow against exact solutions and published measurements.

    CHUDWARE_LIBCHUDWARE=<libchudware> CHUDWARE_ENGINE_DAEMON=0 \
        python benchmarks/pipe_flow/verify_pipe_flow.py [laminar|turbulent|openfoam[:case] ...]

``laminar`` and ``turbulent`` use the built-in solver; ``openfoam`` needs OpenFOAM and an hour or
two (``"openfoam:bend r/D 3"`` runs the cases with that text in their name).  Each line prints the
computed value, the reference and their ratio.

References.  Round duct 64/Re, square 56.91/Re, 2:1 rectangle 62.19/Re, annulus (ri/ro 0.5)
95.25/Re: exact series solutions (White, Viscous Fluid Flow).  Curved pipe, laminar: Ito 1959,
f = 64/Re 21.5 De / (1.56 + log10 De)^5.73, as printed in Ciofalo, Di Liberto & Di Piazza (UIT 2012),
eq 5a, for curvature ratios 0.0005 to 0.2.  Laminar 1:2.6 sudden expansion: grid-extrapolated loss
of Miranda, Pinho & Oliveira (COBEM 2003, paper 0423), table 2.  Developing laminar flow: Shah
1978.  Straight turbulent pipe: Colebrook 1939.
Turbulent 90-degree bend: Ito 1960, as printed in Crawford, Cunningham & Spence, Proc. IMechE E
221 (2007), eqs 7 and 8; bend friction included, valid for R/r 2 to 14.6.  Measured elbows: Coffield et
al., "Piping elbow irrecoverable pressure loss coefficients for moderately high Reynolds numbers"
(1995, OSTI 78568), table 1, Re 1e5 to 2.5e6.  Its K leaves out the friction of the bend's own
length: K = dp/q - f L/D over the whole distance between the taps (stated in the same laboratory's
WAPD-T-3190, OSTI 650318, page 16), so that friction is added here before comparing.  For r/D 1.5
Coffield is then 42 % above Ito at Re 1e5 and 20 % at 1e6, so both are printed.  Sudden expansion:
Borda-Carnot.  Sudden
contraction: 0.5 (1 - A2/A1)^0.75, Re over 1e4 (Idelchik, diagram 4-9, as printed in the Modelica
Standard Library's dp_suddenChange).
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


def answer(tris, outlet, re, d_mm):
    try:
        return note(solve(tris, outlet, re, d_mm)[0])
    except SystemExit as refused:
        return refused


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
    r = (0, 2, 4)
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
             21.5 * dean / (1.56 + math.log10(dean)) ** 5.73, note(out))
    for c in (12, 20):
        path = bend_path(10, 14.528, 10, 90)
        x, y, tx, ty = path[-1]
        out, q = solve(tube(path, circle(D / 2)), [x, y, 0, -tx, -ty, 0], 472.1, cells_across=c)
        # No measurement: laminar OpenFOAM, 14 and 20 cells across, 59 D of pipe after the bend.
        show(f"90 degree bend R/D 1.45, Re 472, {c} cells: K", out["dp_pa"] / q -
             64 / 472.1 * (2 + math.pi / 2 * 1.4528), 1.43, note(out))
    area = (1 / 2.6) ** 2
    for re, k in ((4, 4.305), (60, 1.311)):
        out, q = solve(stepped(10, 20, 26, 78), [98, 0, 0, -1, 0, 0], re)
        # The paper's loss is on the parabolic profiles' kinetic energy (alpha 2).
        friction = 64 / re * 2 + 64 / (re / 2.6) * 3 * area ** 2
        show(f"laminar expansion 1:2.6, Re {re}: K", out["dp_pa"] / q + 2 * (1 - area ** 2) - friction,
             k, note(out))


def turbulent():
    path = bend_path(40, 0, 40, 0, 1)
    for rough in (0.0, 1e-3, 1e-2):
        for re in ((4e3, 1e4, 5e4, 1e5, 1e6) if rough == 0 else (1e5, 1e6)):
            out, q = solve(tube(path, circle(D / 2)), [80, 0, 0, -1, 0, 0], re,
                           roughness_mm=rough * D)
            show(f"straight pipe Re {re:g}, ks/D {rough:g}: dp/q", out["dp_pa"] / q,
                 8 * colebrook(re, rough), note(out))
    for name, tris, outlet, d, *_ in fittings():
        print(f"{name}: built-in solver answers {answer(tris, outlet, 1e5, d)}")


def fittings():
    """name, triangles, outlet plane, inlet diameter, K(Re) on the inlet head, straight legs."""
    def bend90(ratio):
        def k(re):
            r = 2 * ratio
            return 0.00241 * (0.95 + 17.2 * r ** -1.96) * 90 * re ** -0.17 * r ** 0.84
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


def measured_elbow(re, factor, power, arc):
    """Coffield's fit, with the friction of the bend's own length added as in Ito's K."""
    return factor * re ** power + colebrook(re) * arc


def openfoam_cases():
    """name, triangles, outlet plane, inlet diameter, Re, ks/D, straight legs, references, meshes"""
    pipe = tube(bend_path(10, 0, 10, 0, 1), circle(D / 2))
    for re, rough, meshes in ((3e4, 0, (14, 20)), (1e5, 0, (14, 20)), (1e6, 0, (14, 20)),
                              (1e5, 1e-3, (14, 20)), (1e6, 1e-3, (14, 20))):
        wall = f"ks/D {rough:g}" if rough else "smooth"
        yield (f"straight Re {re:g} {wall}", pipe, [20, 0, 0, -1, 0, 0], D, re, rough, [],
               [("Colebrook", 2 * colebrook(re, rough))], meshes)
    for name, tris, outlet, d, k, legs in fittings():
        for re in (3e4, 1e5, 1e6) if "1.5" in name else (1e5,):
            bend = "bend" in name
            references = [("Ito" if bend else "Borda-Carnot" if "exp" in name else "Idelchik", k(re))]
            if "1.5" in name and re >= 1e5:
                references.append(("Coffield", measured_elbow(re, 5.10, -0.252, 0.75 * math.pi)))
            yield (f"{name} Re {re:g}", tris, outlet, d, re, 0.0, legs, references,
                   (14, 20))


def openfoam(only=""):
    from services.sim import foam_pipe as fp
    from services.sim.openfoam import _require_runner

    for name, tris, outlet, d, re, rough, legs, references, meshes in openfoam_cases():
        if only not in name:
            continue
        ks = []
        for across in meshes:
            with tempfile.TemporaryDirectory() as folder:
                path = os.path.join(folder, "bore.stl")
                save(path, tris)
                mesh = fp.load_bore(path)
                ends = (fp.find_end(mesh, [0, 0, 0], [1, 0, 0], "inlet"),
                        fp.find_end(mesh, outlet[:3], outlet[3:], "outlet"))
                out = fp.solve_case(_require_runner(), os.path.join(folder, "case"), mesh, ends,
                                    re, across, rough, lambda *a: None)
            kinetic = 1 - (ends[0].area / ends[1].area) ** 2
            total = 2 * out["dp"] + kinetic
            ks.append(fitting_k({"hydraulic_diameter_mm": d, "total_loss_pa": total}, 1.0, re, legs))
            for source, k in references:
                show(f"{name}, {across} across ({source})", ks[-1], k,
                     f"{out['cells']} cells, y+ {out['y_plus']:.0f}, "
                     f"{out['y_plus_off_pct']:.1f} % off, friction {out['developed_friction_ratio']:.3f}, drift "
                     f"{100 * out['drift']:.2f} %, swing {100 * out['swing']:.2f} %, left {2 * out['outlet_recovery_left']:.4f}, "
                     f"layers {out['layer_pct']:.0f} %")
            if name.startswith("straight"):
                own = ks[-1] - 2 * out["developed_friction_ratio"] * colebrook(re, rough)
                print(f"  loss beyond the pipe's own friction, K {own:+.5f}", flush=True)
        if len(ks) == 3:
            convergence(*ks, 1.4)


def convergence(coarse, medium, fine, refinement):
    change = (coarse - medium) / (medium - fine) if medium != fine else math.inf
    if change <= 1.0:
        print(f"  K {coarse:.4f} {medium:.4f} {fine:.4f}: not in monotone convergence, "
              f"spread {100 * (max(coarse, medium, fine) / min(coarse, medium, fine) - 1):.1f} %")
        return
    order = min(2.0, math.log(change) / math.log(refinement))
    limit = fine + (fine - medium) / (refinement ** order - 1)
    print(f"  observed order {order:.2f}, extrapolated K {limit:.4f}, fine mesh "
          f"{100 * (fine / limit - 1):+.1f} % from it, grid convergence index "
          f"{125 * abs(limit / fine - 1):.1f} %")


if __name__ == "__main__":
    print(f"{'case':58s} {'computed':>10s} {'reference':>10s} {'ratio':>7s}")
    for part in sys.argv[1:] or ["laminar", "turbulent"]:
        part, _, only = part.partition(":")
        openfoam(only) if part == "openfoam" else {"laminar": laminar, "turbulent": turbulent}[part]()
