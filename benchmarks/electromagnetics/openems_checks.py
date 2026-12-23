"""Check Chudware's use of openEMS against exact theory, separate solutions and measured antennas.

    python benchmarks/electromagnetics/openems_checks.py                # every group, about an hour
    python benchmarks/electromagnetics/openems_checks.py guide dipole   # one group or more

Groups: guide, iris, dipole, monopole, microstrip, patches, bandwidth, ifa. Each prints one line per
case with the reference beside the result. ``openems_designs.py`` checks the antenna calculators.
Needs openEMS (docs/reference/EM_SIMULATION.md); CHUDWARE_OPENEMS_THREADS limits its threads.
"""
from __future__ import annotations

import math
import struct
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from services.sim.em import openems  # noqa: E402
from services.sim.em.openems import C0, EPS0, ETA0, PML_CELLS, Case, graded_lines  # noqa: E402
from services.sim.em.openems_adapter import OpenEmsAdapter  # noqa: E402


def say(text: str) -> None:
    print(text, flush=True)


# ------------------------------------------------------------------ waveguide


def guide() -> None:
    """An empty and a filled guide against exp(-jbL) (Pozar, Microwave Engineering, 3.3)."""
    for a, b, er, mode, band in ((22.86, 10.16, 1.0, "TE10", (7.5, 12.5)), (22.86, 10.16, 2.2, "TE10", (5.2, 8.4)),
                                 (22.86, 10.16, 1.0, "TM11", (17.5, 20.0))):
        for cells in (20, 40):
            out = OpenEmsAdapter().driven({
                "waveguide": {"shape": "rectangular", "a_mm": a, "b_mm": b, "eps_r": er}, "mode": mode,
                "length_mm": 50.0, "f_start_ghz": band[0], "f_stop_ghz": band[1], "n_freq": 101,
                "cells_per_wavelength": cells})
            f = np.array(out["freq_ghz"]) * 1e9
            s11, s21 = (np.array(out[k]) @ [1, 1j] for k in ("s11", "s21"))
            k = 2 * np.pi * f * math.sqrt(er) / C0
            kc = 2 * np.pi * out["fc_ghz"] * 1e9 * math.sqrt(er) / C0
            exact = np.exp(-1j * np.sqrt(k ** 2 - kc ** 2) * 0.05)
            beta = -np.unwrap(np.angle(s21)) / 0.05
            beta += round((np.sqrt(k[50] ** 2 - kc ** 2) - beta[50]) * 0.05 / (2 * np.pi)) * 2 * np.pi / 0.05
            slope, offset = np.polyfit(k ** 2, beta ** 2, 1)
            cutoff = math.sqrt(-offset / slope) * C0 / (2 * np.pi * math.sqrt(er))
            say(f"guide {mode} er {er} {cells} cells: |S11| at most {20 * np.log10(abs(s11).max()):6.1f} dB (exact: none), "
                f"|S21| off by {20 * np.log10(abs(s21)).max():+.4f}..{20 * np.log10(abs(s21)).min():+.4f} dB, "
                f"phase off by at most {np.degrees(abs(np.angle(s21 / exact))).max():.2f} of "
                f"{np.degrees(np.sqrt(k ** 2 - kc ** 2) * 0.05).max():.0f} deg, "
                f"cutoff {cutoff / 1e9:.4f} against {out['fc_ghz']:.4f} GHz")


def iris_exact(f: float, a: float, opening: float, thick: float, modes: int = 60) -> tuple[complex, complex]:
    """S11 and S21 at the faces of a centred full-height iris, by matching modes (lengths in m)."""
    k, n = 2 * np.pi * f / C0, max(3, round(modes * opening / a))
    m = np.arange(1, modes + 1)[:, None]
    q = np.arange(1, n + 1)[None, :]
    x0 = (a - opening) / 2
    p, r = m * np.pi / a, q * np.pi / opening
    # integral of sin(p x) sin(r (x - x0)) over the opening
    with np.errstate(divide="ignore", invalid="ignore"):
        c = r * (np.sin(p * x0) - np.cos(q * np.pi) * np.sin(p * (x0 + opening))) / (r ** 2 - p ** 2)
    x = np.linspace(x0, x0 + opening, 20001)
    for i, j in np.argwhere(~np.isfinite(c) | (abs(r ** 2 - p ** 2) < 1e-6 * p ** 2)):
        y = np.sin(p[i, 0] * x) * np.sin(r[0, j] * (x - x0))
        c[i, j] = ((y[1:] + y[:-1]) / 2).sum() * (x[1] - x[0])
    c *= 2 / math.sqrt(a * opening)
    beta = lambda kc: -1j * np.sqrt(kc ** 2 - k ** 2 + 0j)  # noqa: E731
    outside, inside = beta(p[:, 0]), beta(r[0])
    reflections = []
    for wall in (1j * np.tan(inside * thick / 2), -1j / np.tan(inside * thick / 2)):
        left = c.T @ (outside[:, None] * c) + np.diag(inside * wall)
        v = np.linalg.solve(left, 2 * c[0] * outside[0])
        reflections.append(c[0] @ v - 1)
    even, odd = reflections
    return (even + odd) / 2, (even - odd) / 2


def write_boxes(path: Path, boxes) -> None:
    triangles = []
    for lo, hi in boxes:
        corner = [[(lo, hi)[i >> axis & 1][axis] for axis in range(3)] for i in range(8)]
        for quad in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
            for t in ((0, 1, 2), (0, 2, 3)):
                triangles.append([corner[quad[i]] for i in t])
    with open(path, "wb") as f:
        f.write(b"\0" * 80 + struct.pack("<I", len(triangles)))
        for t in np.array(triangles):
            normal = np.cross(t[1] - t[0], t[2] - t[0])
            f.write(struct.pack("<12fH", *(normal / np.linalg.norm(normal)), *t.ravel(), 0))


def iris() -> None:
    """Metal in the guide, read from an STL file, against mode matching."""
    a, b = 22.86, 10.16
    for opening, thick in ((12.0, 2.0), (9.0, 1.0)):
        for cells in (20, 40):
            with tempfile.TemporaryDirectory() as folder:
                path, side = Path(folder) / "iris.stl", (a - opening) / 2
                z = 20.0
                write_boxes(path, [((-1, -1, z), (side, b + 1, z + thick)),
                                   ((a - side, -1, z), (a + 1, b + 1, z + thick))])
                out = OpenEmsAdapter().driven({"standard": "WR-90", "length_mm": 2 * z + thick, "f_start_ghz": 8.0,
                                               "f_stop_ghz": 12.0, "n_freq": 41, "cells_per_wavelength": cells,
                                               "geometry": {"stl_path": str(path)}})
            f = np.array(out["freq_ghz"]) * 1e9
            s11, s21 = (np.array(out[k]) @ [1, 1j] for k in ("s11", "s21"))
            exact = np.array([iris_exact(v, a / 1e3, opening / 1e3, thick / 1e3) for v in f])
            beta = np.sqrt((2 * np.pi * f / C0) ** 2 - (np.pi / a * 1e3) ** 2)
            exact = exact * np.exp(-2j * beta * z * 1e-3)[:, None]
            say(f"iris {opening} x {thick} mm, {cells} cells: S11 error at most {abs(s11 - exact[:, 0]).max():.4f}, "
                f"S21 {abs(s21 - exact[:, 1]).max():.4f} (as fractions of the incident wave; at 10 GHz |S21| "
                f"{abs(s21[20]):.4f} against {abs(exact[20, 1]):.4f}); power {(abs(s11) ** 2 + abs(s21) ** 2).min():.4f}"
                f"..{(abs(s11) ** 2 + abs(s21) ** 2).max():.4f}")


# ------------------------------------------------------------------ wires


def wire_impedance(half: float, radius: float, count: int = 41) -> complex:
    """Centre-fed straight wire by the moment method, all lengths in wavelengths, exp(+jwt).

    ``count`` overlapping sinusoidal currents, tested with themselves on the wire's surface (Richmond's
    reaction method; the field of a sinusoidal current is Balanis, Antenna Theory, equation 8-51). One
    current is the induced-EMF method and gives the textbook 73.1 + j42.5 ohm."""
    k, d = 2 * np.pi, 2 * half / (count + 1)
    nodes, weight = np.polynomial.legendre.leggauss(16)
    edges = np.concatenate([[0], np.geomspace(1e-5, 1, 14)]) * d      # crowded towards the current's ends
    u = np.concatenate([(b - a) / 2 * nodes + (a + b) / 2 for a, b in zip(edges, edges[1:])])
    w = np.concatenate([(b - a) / 2 * weight for a, b in zip(edges, edges[1:])])

    def field(z):
        r = [np.sqrt((z - at) ** 2 + radius ** 2) for at in (-d, 0, d)]
        g = [np.exp(-1j * k * v) / v for v in r]
        return -30j * (g[0] + g[2] - 2 * np.cos(k * d) * g[1]) / np.sin(k * d)

    line = []
    for n in range(count):
        total = 0
        for side in (-1, 1):
            for lo in (0, 1):                                          # crowd the nodes at both ends
                s = u / 2 if lo == 0 else d - u / 2
                total += (np.sin(k * (d - s)) / np.sin(k * d) * field(n * d + side * s) * w / 2).sum()
        line.append(-total)
    index = np.arange(count)
    matrix = np.array(line)[abs(index[:, None] - index[None, :])]
    drive = np.zeros(count)
    drive[count // 2] = 1
    return 1 / np.linalg.solve(matrix, drive)[count // 2]


def wire_resonance(radius: float) -> tuple[float, float]:
    """(length in wavelengths, ohm) of the first resonance of a centre-fed wire, by the moment method."""
    half = np.linspace(0.2, 0.25, 26)
    z = np.array([wire_impedance(h, radius, 21) for h in half])
    at = np.interp(0, z.imag, half)
    return 2 * at, float(np.interp(at, half, z.real))


def wire(half_mm: float, cell: float, ghz: float, grounded: bool, air: float = 0.25, end_db: float = -50.0,
         absorber: str = "PML_8") -> tuple:
    """A thin wire along z with a one-cell gap; ``grounded`` cuts it in half with a perfect plane."""
    lam = C0 / ghz / 1e6
    case = Case(ghz * 1e9, 0.4e9 * ghz, [absorber] * 4 + ["PEC" if grounded else absorber, absorber], end_db=end_db)
    coarse = lam / 25
    pml = coarse * np.arange(1, PML_CELLS + 1)
    side = graded_lines([0.0, cell, air * lam], [cell, cell, coarse], coarse)
    side = np.concatenate([side, side[-1] + pml])
    if grounded:
        up = np.concatenate([np.arange(0, half_mm + 3.5 * cell, cell)])
    else:
        up = np.arange(cell / 2, half_mm + 3.5 * cell, cell)
    grown = graded_lines([0.0, air * lam], [cell, coarse], coarse)[1:] + up[-1]
    up = np.concatenate([up, grown, grown[-1] + pml])
    case.lines = [np.concatenate([-side[:0:-1], side])] * 2 + [up if grounded else np.concatenate([-up[::-1], up])]
    metal = case.metal("wire")
    if grounded:
        case.box(metal, (0, 0, cell), (0, 0, half_mm), 10)
        gap = (0.0, cell)
    else:
        case.box(metal, (0, 0, cell / 2), (0, 0, half_mm), 10)
        case.box(metal, (0, 0, -cell / 2), (0, 0, -half_mm), 10)
        gap = (-cell / 2, cell / 2)
    case.lumped_port("feed", (0, 0, gap[0]), (0, 0, gap[1]), 36.5 if grounded else 73.0)
    inset = PML_CELLS + 2
    case.record_surface([float(a[inset]) for a in case.lines[:2]] + [0.0 if grounded else float(case.lines[2][inset])],
                        [float(a[-1 - inset]) for a in case.lines], [ghz * 1e9])
    run = case.run()
    f = np.linspace(0.75, 1.25, 401) * ghz * 1e9
    u, i = run.port("feed", f)
    u0, i0 = (v[0] for v in run.port("feed", [ghz * 1e9]))
    faces = run.faces[0]
    if grounded:  # the plane is replaced by the mirror image of everything above it
        # On the plane openEMS averages across it and sees half the field; there it equals the row above.
        for axis, _, _, e, h in faces:
            if axis != 2:
                e[:, :, 0, 2], h[:, :, 0, :2] = e[:, :, 1, 2], h[:, :, 1, :2]
        faces = [face for face in faces if (face[0], face[1]) != (2, 0)]
        mirror = [(axis, 1 - end if axis == 2 else end, [x, y, -z[::-1]],
                   e[:, :, ::-1] * [-1, -1, 1], h[:, :, ::-1] * [1, 1, -1])
                  for axis, end, (x, y, z), e, h in faces]
        faces = faces + mirror
    field = openems.far_field(faces, ghz * 1e9)
    accepted = 0.5 * float((u0 * np.conj(i0)).real)
    share = 0.5 if grounded else 1.0
    return f, u / i, u0 / i0, field, share * field["radiated_w"] / accepted, case, run


def dipole() -> None:
    """Half-wave dipole: exact directivity 2.151 dBi (Balanis 4.6), 73 + j42.5 ohm when infinitely thin."""
    lam, ghz = C0 / 1e6, 1.0
    say(f"moment method with one current: {wire_impedance(0.25, 1e-5, 1):.2f} ohm (textbook thin limit 73.13+42.54j)")
    for cells, air, end_db, absorber in ((15, 0.25, -50, "PML_8"), (31, 0.25, -50, "PML_8"), (61, 0.25, -50, "PML_8"),
                                         (31, 0.10, -50, "PML_8"), (31, 0.50, -50, "PML_8"), (31, 0.25, -50, "MUR"),
                                         (31, 0.25, -30, "PML_8"), (31, 0.25, -70, "PML_8")):
        cell = lam / 2 / cells
        f, z, z0, field, share, case, run = wire(lam / 4, cell, ghz, False, air, end_db, absorber)
        q = np.flatnonzero(np.diff(np.sign(z.imag)) > 0)[0]
        at = float(np.interp(0, z.imag[q:q + 2], f[q:q + 2]))
        # A wire of single edges behaves like a round one of 0.23 cells (Noda and Yokoyama, IEEE Trans. Power
        # Delivery 17, 2002) that is half a cell longer at each end, where its last charge sits.
        length, ohm = wire_resonance(0.23 * cell / lam)
        say(f"dipole {cells:2} cells, air {air:.2f} wavelengths, stop {end_db} dB, {absorber}: resonant "
            f"{(at * lam / C0 / 2e3) * (1 + 1 / cells):.4f} wavelengths long with {np.interp(at, f, z.real):.1f} ohm "
            f"(moment method {length:.4f}, {ohm:.1f}), {field['directivity_dbi']:.3f} dBi (thin wire 2.151), radiated/accepted {share:.4f}, "
            f"box/sphere {field['radiated_w'] / field['sphere_w']:.4f}, {case.cells / 1e3:.0f}k cells, {run.steps} steps")


def monopole() -> None:
    """Quarter-wave wire on an infinite plane: half the dipole's impedance, 5.161 dBi."""
    lam = C0 / 1e6
    for cells in (8, 16, 32):
        cell = lam / 4 / cells
        f, z, z0, field, share, case, run = wire(lam / 4, cell, 1.0, True)
        length, ohm = wire_resonance(0.23 * cell / lam)
        q = np.flatnonzero(np.diff(np.sign(z.imag)) > 0)[0]
        at = float(np.interp(0, z.imag[q:q + 2], f[q:q + 2]))
        say(f"monopole {cells} cells: resonant {(at * lam / C0 / 4e3) * (1 + 0.5 / cells):.4f} wavelengths "
            f"high with {np.interp(at, f, z.real):.1f} ohm (moment method {length / 2:.4f}, {ohm / 2:.1f}), "
            f"{field['directivity_dbi'] + 10 * math.log10(2):.3f} dBi (5.161 on the thin half-wave wire), radiated/accepted {share:.4f}")


# ------------------------------------------------------------------ microstrip


def hammerstad_jensen(u: float, er: float) -> tuple[float, float]:
    """(ohm, effective permittivity) of a thin microstrip, u = width over height; stated accuracy 0.2 %
    (Hammerstad and Jensen, IEEE MTT-S Digest, 1980)."""
    f = 6 + (2 * math.pi - 6) * math.exp(-((30.666 / u) ** 0.7528))
    z = ETA0 / (2 * math.pi) * math.log(f / u + math.sqrt(1 + (2 / u) ** 2))
    a = 1 + math.log((u ** 4 + (u / 52) ** 2) / (u ** 4 + 0.432)) / 49 + math.log(1 + (u / 18.1) ** 3) / 18.7
    b = 0.564 * ((er - 0.9) / (er + 3)) ** 0.053
    e = (er + 1) / 2 + (er - 1) / 2 * (1 + 10 / u) ** (-a * b)
    return z / math.sqrt(e), e


def line(w: float, h: float, er: float, tan_d: float, copper: float, ghz: float, refine: float = 1.0) -> dict:
    """A microstrip into absorbing ends. The wave is separated from its reflection with voltages in three
    planes and the current in the middle one, so neither the source nor the ends enter the result."""
    case = Case(ghz * 1e9, 0.6e9 * ghz, ["PML_8"] * 2 + ["PEC"] * 2 + ["PEC", "PEC"], end_db=-60)
    fine = min(w / 6, h / 4) / refine
    lam = C0 / ghz / 1.6e6 / math.sqrt(er)
    dx = min(lam / 25, 2 * h) / refine
    span = 10 * dx * refine
    n = round(2.2 * lam / dx)
    x = np.arange(-PML_CELLS - 4, n + PML_CELLS + 1) * dx
    far = max(12 * h, 4 * w)
    ey = [s * (w / 2 + o * fine) for s in (-1, 1) for o in (-1 / 3, 2 / 3)]
    y = graded_lines([-far, *ey, far], [far / 6, *[fine] * 4, far / 6], far / 6, 0.25)
    layers = round(6 * refine)
    up = graded_lines([0.0, far], [h / layers, far / 6], far / 6, 0.25)[1:] + h
    under = [-2 * h, -h, -h / 2, -h / 4] if copper else []                   # a real ground is a sheet, not a wall
    case.lines = [x, y, np.concatenate([under, np.linspace(0, h, layers + 1), up])]
    f0 = ghz * 1e9
    case.box(case.dielectric("board", er, 2 * math.pi * f0 * EPS0 * er * tan_d), (x[0], -far, 0), (x[-1], far, h), 1)
    strip = case.sheet("strip", copper) if copper else case.metal("strip")
    case.box(strip, (x[0], -w / 2, h), (x[-1], w / 2, h), 10)
    if copper:
        case.box(strip, (x[0], -far, 0), (x[-1], far, 0), 10)
    case.excite("source", (0, -w / 2, 0), (0, w / 2, h), (0, 0, -1))
    first = n // 3
    planes = [x[PML_CELLS + 4 + first + round(i * span / dx)] for i in range(3)]
    for i, at in enumerate(planes):
        case.probe(f"u{i}", 0, (at, 0, 0), (at, 0, h), sign=-1.0)
    middle = planes[1]
    for name, off in (("ia", -dx / 2), ("ib", dx / 2)):
        case.probe(name, 1, (middle + off, -w / 2 - fine, h), (middle + off, w / 2 + fine, h), normal=0)
    run = case.run()
    f = np.array([f0])
    u = [run.spectrum(f"u{i}", f)[0] for i in range(3)]
    i = (run.spectrum("ia", f)[0] + run.spectrum("ib", f)[0]) / 2
    step = (planes[1] - planes[0]) * 1e-3
    g = np.arccosh((u[0] + u[2]) / (2 * u[1]))
    g = g if g.real > 0 or (abs(g.real) < 1e-9 and g.imag > 0) else -g
    forward = (u[0] - u[2]) / (2 * np.sinh(g))
    return {"z": forward / i, "e": (g.imag / step * C0 / (2 * np.pi * f0)) ** 2,
            "db_m": g.real / step * 20 / math.log(10), "cells": case.cells, "seconds": run.seconds}


def microstrip() -> None:
    from services.ecad.field2d import loss_db_per_mm

    for w, h, er in ((3.0, 1.6, 4.4), (2.4, 0.794, 2.2), (0.6, 0.635, 9.8)):
        for refine in (1.0, 1.5):
            z, e = hammerstad_jensen(w / h, er)
            out = line(w, h, er, 0.02, 0.0, 1.0, refine)
            k0 = 2 * np.pi * 1e9 / C0
            loss = k0 * er * (e - 1) * 0.02 / (2 * math.sqrt(e) * (er - 1)) * 20 / math.log(10)
            say(f"microstrip {w} on {h} mm er {er}, refined {refine}: {out['z'].real:.2f} ohm (Hammerstad-Jensen {z:.2f}, "
                f"{100 * (out['z'].real / z - 1):+.1f} %), effective permittivity {out['e']:.3f} ({e:.3f}, "
                f"{100 * (out['e'] / e - 1):+.1f} %), laminate loss {out['db_m']:.3f} dB/m (exact form {loss:.3f}, "
                f"{100 * (out['db_m'] / loss - 1):+.1f} %) {out['seconds']:.0f} s")
        lossy = line(w, h, er, 0.0, 0.035, 1.0, 1.0)
        ours = 1e3 * loss_db_per_mm((w,), 0.0, 0.035, ((h, er, 0.0),), freq_ghz=1.0)["conductor_db_per_mm"]
        say(f"  loss in 35 um copper {lossy['db_m']:.3f} dB/m against {ours:.3f} from Chudware's two-dimensional solver")


# ------------------------------------------------------------------ measured antennas


def probe_patch(w: float, l: float, h: float, er: float, tan_d: float, offset: float, ghz: float,
                refine: float = 1.0, air: float = 0.25, lossless: bool = False) -> dict:
    """A rectangular patch resonant along ``l`` (y), fed by a pin ``offset`` from its centre."""
    lam = C0 / ghz / 1e6
    f0 = ghz * 1e9
    case = Case(f0, 0.35 * f0, ["PML_8"] * 6, end_db=-50)
    cell = min(lam / math.sqrt(er) / 25, l / 16) / refine
    fine, coarse = min(cell / 2, h) / 1.0, lam / 22 / refine
    margin = max(0.35 * lam, 6 * h)
    lines = []
    for size, pin in ((w, 0.0), (l, offset)):
        at = [s * (size / 2 + o * fine) for s in (-1, 1) for o in (-1 / 3, 2 / 3)] + [pin]
        inner = graded_lines([*at, -size / 2 - margin, size / 2 + margin], [fine] * 5 + [coarse] * 2, coarse)
        # Inside the patch cells stay below ``cell``.
        inner = graded_lines(inner, np.where(abs(inner) < size / 2 + 2 * fine, cell, coarse), coarse)
        lines.append(np.concatenate([inner[0] - coarse * np.arange(PML_CELLS + 3, 0, -1), inner,
                                     inner[-1] + coarse * np.arange(1, PML_CELLS + 4)]))
    layers = max(4, round(4 * refine))
    up = graded_lines([0, air * lam], [h / layers, coarse], coarse)[1:]
    down = np.append(up, up[-1] + coarse * np.arange(1, PML_CELLS + 1))
    lines.append(np.concatenate([-down[::-1], np.linspace(0, h, layers + 1), h + down]))
    case.lines = lines
    board = [size / 2 + margin for size in (w, l)]
    case.box(case.dielectric("board", er, 0 if lossless else 2 * math.pi * f0 * EPS0 * er * tan_d),
             (-board[0], -board[1], 0), (*board, h), 1)
    metal = case.metal("copper") if lossless else case.sheet("copper", 0.035)
    case.box(metal, (-board[0], -board[1], 0), (*board, 0), 10)
    case.box(metal, (-w / 2, -l / 2, h), (w / 2, l / 2, h), 10)
    case.lumped_port("feed", (0, offset, 0), (0, offset, h), 50.0)
    inset = PML_CELLS + 2
    case.record_surface([float(a[inset]) for a in lines], [float(a[-1 - inset]) for a in lines], [f0])
    run = case.run()
    f = np.linspace(0.8, 1.2, 1601) * f0
    u, i = run.port("feed", f)
    r = (u / i).real
    peak = int(np.argmax(r))
    half = np.flatnonzero(r > r[peak] / 2)
    u0, i0 = (v[0] for v in run.port("feed", [f0]))
    field = openems.far_field(run.faces[0], f0)
    return {"f": f[peak], "r": r[peak], "q": f[peak] / (f[half[-1]] - f[half[0]]), "cells": case.cells,
            "seconds": run.seconds, "dbi": field["directivity_dbi"], "settled": run.settled,
            "efficiency": field["radiated_w"] / (0.5 * (u0 * np.conj(i0)).real)}


def patches() -> None:
    """Measured resonances of probe-fed patches."""
    from services.ecad.antenna import patch_resonance_hz

    # Chang, Long and Richards, IEEE Trans. AP-34, 1986, as tabulated by Biswas and Sen, Progress In
    # Electromagnetics Research B 79, 2017, table 4: er 2.33, 3.175 mm thick, feed point not stated.
    for w, l, measured in ((57.0, 38.0, 2.31), (45.5, 30.5, 2.89), (29.5, 19.5, 4.24), (19.5, 13.0, 5.84)):
        for refine in ((1.0, 1.5) if w > 50 else (1.0,)):
            out = probe_patch(w, l, 3.175, 2.33, 0.0012, 0.25 * l, measured, refine)
            rule = patch_resonance_hz(w, l, 3.175, 2.33) / 1e9
            say(f"patch {w} x {l} x 3.175 mm er 2.33, refined {refine}: {out['f'] / 1e9:.3f} GHz against {measured} measured "
                f"({100 * (out['f'] / 1e9 / measured - 1):+.1f} %), Q {out['q']:.1f}; design equations {rule:.3f} GHz "
                f"({100 * (rule / measured - 1):+.1f} %), {out['cells'] / 1e6:.2f}M cells, {out['seconds']:.0f} s")
    # Biswas and Sen, figure 12, read from the plot: peak 73 ohm at 4.72 GHz, half of it at 4.68 and 4.77.
    for refine in (1.0, 1.5):
        out = probe_patch(30.0, 20.0, 0.7875, 2.32, 0.001, 6.0, 4.72, refine)
        rule = patch_resonance_hz(30.0, 20.0, 0.7875, 2.32) / 1e9
        say(f"patch 30 x 20 x 0.7875 mm er 2.32, refined {refine}: {out['f'] / 1e9:.3f} GHz, {out['r']:.0f} ohm, Q {out['q']:.0f} "
            f"against 4.72 GHz, 73 ohm, Q about 51 measured; design equations {rule:.3f} GHz; "
            f"efficiency {out['efficiency']:.2f}, {out['cells'] / 1e6:.2f}M cells, {out['seconds']:.0f} s")


def bandwidth() -> None:
    """Measured bandwidths of matched square patches on er 2.5 (Bailey and Deshpande, NASA TP-2276, 1984,
    figure 16, read from the plot): band where the standing-wave ratio is below 3, in percent."""
    for ratio, measured in ((0.0195, 2.45), (0.033, 4.15), (0.048, 6.65), (0.059, 9.0)):
        h, ghz = 1.575, ratio * C0 / 1.575e-3 / math.sqrt(2.5) / 1e9
        side = 0.47 * C0 / ghz / 1e6 / math.sqrt(2.5) - 0.8 * h
        out = probe_patch(side, side, h, 2.5, 0.0018, 0.3 * side, ghz)
        # Standing-wave ratio s in a matched resonator of loaded Q: (s - 1) / (Q sqrt(s)).
        say(f"square patch, thickness {ratio} wavelengths in the board: {200 / math.sqrt(3) / out['q']:.2f} % against "
            f"{measured} % measured (Q {out['q']:.1f} at {out['f'] / 1e9:.2f} GHz, efficiency {out['efficiency']:.2f})")


def ifa() -> None:
    """Texas Instruments SWRU120D, 2.4 GHz inverted F: tuned to 2.42 GHz, below -10 dB from 2.26 to 2.62 GHz
    (figure 2-8, read from the plot). The note does not give the ground behind it, and the ground length alone moves
    the result by 14 %, so this shows how much the ground matters and is not a check of the solver."""
    t = {"H1": 5.70, "H2": .74, "H3": 1.29, "H4": 2.21, "H5": .66, "H6": 1.21, "H7": .80, "H8": 1.80, "W1": 1.21,
         "W2": .46, "L1": 25.58, "L2": 16.40, "L3": 2.18, "L4": 4.80, "L5": 1.00, "L6": 1.00, "L7": 3.20, "L8": .45}
    top = t["H1"] + t["W1"]
    neck = t["L1"] - t["L2"]                                    # right edge of the feed's riser
    pad = t["L3"] + t["L4"]                                     # left edge of the lower bars
    shapes = [((0, t["H2"]), (t["L3"], top)), ((0, t["H1"]), (t["L1"], top)), ((0, top - t["H4"]), (neck, top)),
              ((0, t["H2"]), (pad + t["L7"], t["H2"] + t["H3"])),
              ((pad + t["L5"], t["H1"] - t["H8"]), (neck, top)),
              ((pad, t["H1"] - t["H8"] - t["H6"]), (pad + t["L7"], t["H1"] - t["H8"])),
              ((pad, 0), (pad + t["L7"], t["H2"]))]
    feed_x = pad + t["L7"] + t["L8"]
    bend = t["H1"] - t["H8"] - t["H6"] / 2
    shapes += [((pad + t["L7"] - .1, bend - t["W2"] / 2), (feed_x + t["W2"], bend + t["W2"] / 2)),
               ((feed_x, 0.5), (feed_x + t["W2"], bend))]
    for length in (30.0, 45.0, 60.0):
        for refine in ((1.0, 1.4) if length == 45.0 else (1.0,)):
            f0, h, er, lam = 2.44e9, 1.0, 4.4, 122.9
            case = Case(f0, 0.45 * f0, ["PML_8"] * 6, end_db=-50)
            ground = ((-0.6, -length), (t["L1"] + 0.6, 0.0))
            fine, coarse = 0.3 / refine, lam / 20 / refine
            lines = []
            for axis in (0, 1):
                edges = sorted({round(p[axis], 3) for s in shapes + [ground] for p in s})
                kept = [e for i, e in enumerate(edges) if i == 0 or e - edges[i - 1] > 0.12]
                inner = graded_lines(kept, [fine] * len(kept), 1.5 / refine)
                out = graded_lines([0, lam / 4], [fine, coarse], coarse)[1:]
                out = np.append(out, out[-1] + coarse * np.arange(1, PML_CELLS + 1))
                lines.append(np.concatenate([inner[0] - out[::-1], inner, inner[-1] + out]))
            layers = round(4 * refine)
            out = graded_lines([0, lam / 4], [h / layers, coarse], coarse)[1:]
            out = np.append(out, out[-1] + coarse * np.arange(1, PML_CELLS + 1))
            lines.append(np.concatenate([-out[::-1], np.linspace(0, h, layers + 1), h + out]))
            case.lines = lines
            case.box(case.dielectric("board", er, 2 * math.pi * f0 * EPS0 * er * 0.02),
                     (-0.6, -length, 0), (t["L1"] + 0.6, top + 0.61, h), 1)
            copper = case.sheet("copper", 0.035)
            for lo, hi in shapes:
                case.box(copper, (*lo, h), (*hi, h), 10)
            case.box(copper, (*ground[0], h), (*ground[1], h), 10)
            # A vertical port cannot reach a ground on its own layer, so the ground also covers the bottom layer
            # and the strip is driven across the gap at the ground's edge.
            rows = lines[1]
            start, stop = float(rows[np.argmin(abs(rows))]), float(rows[np.argmin(abs(rows - 0.5))])
            columns = lines[0][(lines[0] > feed_x - 1e-6) & (lines[0] < feed_x + t["W2"] + 1e-6)]
            edge = (float(columns[0]), start, h), (float(columns[-1]), stop, h)
            resistor = case._property("LumpedElement", "feed_r", Direction="1", Caps="1", R=50.0)
            case.box(resistor, *edge, 5)
            case.excite("feed_e", *edge, (0, -1, 0))
            mid = (edge[0][0] + edge[1][0]) / 2
            case.probe("feed_u", 0, (mid, start, h), (mid, stop, h), sign=-1.0)
            half = (start + stop) / 2
            case.probe("feed_i", 1, (edge[0][0], half, h), (edge[1][0], half, h), normal=1)
            run = case.run()
            f = np.linspace(2.0e9, 3.0e9, 501)
            u, i = run.port("feed", f)
            db = 20 * np.log10(abs((u - 50 * i) / (u + 50 * i)))
            best = int(np.argmin(db))
            band = f[db < -10]
            say(f"TI inverted F, ground {length:.0f} mm long, refined {refine}: tuned {f[best] / 1e9:.3f} GHz {db[best]:.1f} dB, "
                + (f"-10 dB {band[0] / 1e9:.3f}..{band[-1] / 1e9:.3f}" if len(band) else "never below -10 dB")
                + f" (measured 2.42, -24, 2.26..2.62), {case.cells / 1e6:.2f}M cells, {run.seconds:.0f} s")


GROUPS = {f.__name__: f for f in (guide, iris, dipole, monopole, microstrip, patches, bandwidth, ifa)}

if __name__ == "__main__":
    for name in sys.argv[1:] or GROUPS:
        GROUPS[name]()
