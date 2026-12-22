"""2D quasi-static field solver for PCB trace cross-sections.

Solves Laplace's equation on a graded grid for one trace or a coupled pair over one or two
reference planes, with layered dielectrics, solder mask and etch taper. The capacitance
matrix with and without the dielectric gives impedance, delay, coupling and dielectric loss.

The closed forms in :mod:`services.ecad.impedance` cover bare microstrip, stripline and coplanar
lines; this also takes solder mask, etch taper and mixed layers. It is still a cross-section model: it assumes
solid reference planes (see :mod:`services.ecad.board_em` for the check) and knows nothing of
bends, vias or dispersion. All lengths are millimetres.
"""
from __future__ import annotations

import math
from functools import lru_cache

import numpy as np

C_MM_PER_PS = 0.299792458
EPS0 = 8.8541878128e-12          # F/m
MU0 = 4e-7 * math.pi
COPPER_S_PER_M = 5.8e7


def _graded(points: list[float], fine: float) -> np.ndarray:
    """Grid lines through every point, `fine` apart beside them and growing in between."""
    points = sorted({round(p, 9) for p in points})
    lines: list[float] = []
    for a, b in zip(points[:-1], points[1:]):
        half = (b - a) / 2.0
        steps, step = [0.0], fine
        while steps[-1] + step < half:
            steps.append(steps[-1] + step)
            step *= 1.25
        s = np.asarray(steps)
        s = s * (half / s[-1]) if len(s) > 2 else np.linspace(0.0, half, 3)
        lines += list(a + s) + list(b - s[::-1])
    return np.unique(np.round(lines, 10))


def _capacitance(x, y, er, tand, conductor):
    """(C matrix in F/m per unit eps0, energy-weighted loss tangent per mode matrix).

    ``conductor`` holds 0 for dielectric nodes, -1 for ground and n for trace n."""
    from scipy.sparse import coo_matrix
    from scipy.sparse.linalg import splu

    nx, ny = len(x), len(y)
    dx, dy = np.diff(x), np.diff(y)
    index = np.arange(nx * ny).reshape(ny, nx)

    def assemble(weight):
        gx = np.zeros((ny, nx - 1))
        gx[:-1] += weight * dy[:, None] / 2
        gx[1:] += weight * dy[:, None] / 2
        gx /= dx[None, :]
        gy = np.zeros((ny - 1, nx))
        gy[:, :-1] += weight * dx[None, :] / 2
        gy[:, 1:] += weight * dx[None, :] / 2
        gy /= dy[:, None]
        a = np.r_[index[:, :-1].ravel(), index[:-1].ravel()]
        b = np.r_[index[:, 1:].ravel(), index[1:].ravel()]
        g = np.r_[gx.ravel(), gy.ravel()]
        return coo_matrix((np.r_[-g, -g, g, g], (np.r_[a, b, a, b], np.r_[b, a, a, b])),
                          shape=(nx * ny, nx * ny)).tocsr()

    matrix = assemble(er)
    flat = conductor.ravel()
    fixed = flat != 0
    free = ~fixed
    count = int(flat.max())
    factor = splu(matrix[free][:, free].tocsc())
    potentials = []
    for n in range(1, count + 1):
        v = np.where(flat == n, 1.0, 0.0)
        v[free] = factor.solve(-(matrix[free][:, fixed] @ v[fixed]))
        potentials.append(v)
    c = np.array([[p @ (matrix @ q) for q in potentials] for p in potentials])
    if tand is None:
        return c, None
    lossy = assemble(er * tand)
    return c, np.array([[p @ (lossy @ q) for q in potentials] for p in potentials])


def _matrices(shape, fine: float):
    """Capacitance, loss and air-filled capacitance matrices on one grid."""
    traces, h, t, below, above, mask, etch, coplanar, top, side = shape
    xs = [-side, side] + [v for a, b in traces for v in (a, b, a + etch / 2, b - etch / 2)]
    grounds = [(-side, traces[0][0] - coplanar[0])] if coplanar[0] > 0 else []
    if coplanar[1] > 0:
        grounds.append((traces[-1][1] + coplanar[1], side))
    xs += [v for a, b in grounds for v in (a, b)]
    ys = [0.0, h, h + t, top]
    layers = []                                  # (y0, y1, er, tand)
    edge = h
    for thickness, er, loss in below:
        layers.append((edge - thickness, edge, er, loss))
        edge -= thickness
        ys.append(max(edge, 0.0))
    if above:
        layers.append((h, h + t, above[0][1], above[0][2]))
        edge = h + t
        for thickness, er, loss in above:
            layers.append((edge, edge + thickness, er, loss))
            edge += thickness
            ys.append(edge)
    if mask:
        ys += [h + mask[0], h + t + mask[1]]
        xs += [v for a, b in traces for v in (a - mask[0], b + mask[0])]
    x, y = _graded(xs, fine), _graded(ys, fine)

    xm, ym = np.meshgrid((x[:-1] + x[1:]) / 2, (y[:-1] + y[1:]) / 2)
    er, tand = np.ones_like(xm), np.zeros_like(xm)
    for y0, y1, e, loss in layers:
        inside = (ym > y0) & (ym < y1)
        er[inside], tand[inside] = e, loss
    if mask and not above:
        over_laminate, over_copper, e, loss = mask
        inside = (ym > h) & (ym < h + over_laminate)
        for a, b in traces:
            inside |= (ym > h) & (ym < h + t + over_copper) & (xm > a - over_laminate) & \
                      (xm < b + over_laminate)
        er[inside], tand[inside] = e, loss

    gx, gy = np.meshgrid(x, y)
    conductor = np.zeros(gx.shape, int)
    conductor[0] = conductor[-1] = -1
    conductor[:, 0] = conductor[:, -1] = -1
    tol = 1e-9
    for a, b in grounds:
        conductor[(gy >= h - tol) & (gy <= h + t + tol) & (gx >= a - tol) & (gx <= b + tol)] = -1
    for n, (a, b) in enumerate(traces, 1):
        inset = (gy - h) / t * etch / 2 if t else 0.0
        conductor[(gy >= h - tol) & (gy <= h + t + tol) &
                  (gx >= a + inset - tol) & (gx <= b - inset + tol)] = n

    c, lossy = _capacitance(x, y, er, tand, conductor)
    c0, _ = _capacitance(x, y, np.ones_like(er), None, conductor)
    return c, lossy, c0


@lru_cache(maxsize=4096)
def solve(widths: tuple[float, ...], gap: float, t: float,
          below: tuple[tuple[float, float, float], ...],
          above: tuple[tuple[float, float, float], ...] = (),
          mask: tuple[float, float, float, float] | None = None,
          etch: float = 0.0, coplanar: tuple[float, float] = (0.0, 0.0),
          fine: float = 0.0) -> dict:
    """Solve one trace (``widths=(w,)``) or an edge-coupled pair (``(w1, w2)`` and ``gap``).

    ``below`` / ``above`` are dielectric layers ``(thickness, er, loss_tangent)`` listed outward
    from the trace to its reference plane; an empty ``above`` is open air. The dielectric beside
    an inner trace takes the ``above`` layer's values (prepreg flows around the copper).
    ``mask`` is ``(over laminate, over copper, er, loss_tangent)``. ``widths`` and ``gap`` are at
    the trace's wide base; its other face is ``etch`` narrower. ``coplanar`` is the gap to ground
    copper on the same layer, left and right of the trace or pair (0 = none). ``fine`` overrides
    the grid step.
    """
    if not widths or len(widths) > 2 or min(widths) <= 0 or t < 0 or not below:
        raise ValueError("need one or two traces of positive width over a dielectric")
    if len(widths) == 2 and gap <= 0:
        raise ValueError("a pair needs a positive edge gap")
    if min(coplanar) < 0:
        raise ValueError("coplanar gaps must be >= 0 (0 = no ground copper)")
    if any(h <= 0 or er < 1 for h, er, _ in below + above):
        raise ValueError("dielectric layers need thickness > 0 and er >= 1")
    if not 0 <= etch < min(widths):
        raise ValueError("etch must be smaller than the trace width")
    h = sum(layer[0] for layer in below)
    span = sum(widths) + (gap if len(widths) == 2 else 0.0)
    left = -span / 2
    traces = [(left, left + widths[0])]
    if len(widths) == 2:
        traces.append((left + widths[0] + gap, left + span))

    if above:
        # Between two planes the field dies within a few plane spacings.
        top = h + t + sum(layer[0] for layer in above)
        side = span / 2 + 6 * top
    else:
        reach = 25 * max(h, min(span, 4 * h))
        top, side = h + t + reach, span / 2 + reach
    smallest = min([min(widths), h] + [g for g in coplanar if g > 0] + ([gap] if len(widths) == 2 else []) +
                   ([sum(a[0] for a in above)] if above else []))
    fine = fine or max(min(smallest / 24, (t / 4 if t else 1e9)), 0.0008)
    shape = (traces, h, t, below, above, mask, etch, coplanar, top, side)
    # The field singularity at the copper corners leaves an error proportional to the grid step,
    # so two grids extrapolate to zero step.
    c, lossy, c0 = (2 * a - b for a, b in zip(_matrices(shape, fine), _matrices(shape, 2 * fine)))

    def mode(v) -> dict:
        v = np.asarray(v, float)
        total, air = v @ c @ v, v @ c0 @ v
        eeff = total / air
        z0 = 1.0 / (EPS0 * C_MM_PER_PS * 1e9 * math.sqrt(total * air))
        return {"z0": z0, "eeff": eeff, "delay_ps_per_mm": math.sqrt(eeff) / C_MM_PER_PS,
                "loss_tangent": float(v @ lossy @ v / total)}

    if len(widths) == 1:
        return {**mode([1.0]), "model": "field-2d"}
    inductance = np.linalg.inv(c0)               # in units of mu0
    odd = mode([0.5, -0.5])
    even = mode([1.0, 1.0])
    return {
        "z0_diff": odd["z0"], "z0_odd": odd["z0"] / 2, "z0_even": even["z0"] * 2,
        "z0_se": 1.0 / (EPS0 * C_MM_PER_PS * 1e9 * math.sqrt(c[0, 0] / inductance[0, 0])),
        "eeff": odd["eeff"], "delay_ps_per_mm": odd["delay_ps_per_mm"],
        "loss_tangent": odd["loss_tangent"],
        # Weakly coupled backward (near-end) and forward coefficients, aggressor = trace 1.
        "kb": float(-c[0, 1] / c[0, 0] + inductance[0, 1] / inductance[0, 0]) / 4,
        "kf": float(-c[0, 1] / c[0, 0] - inductance[0, 1] / inductance[0, 0]) / 2,
        "model": "field-2d",
    }


@lru_cache(maxsize=4096)
def _skin_factor(widths, gap, t, below, above, etch, coplanar) -> float:
    """Skin-effect resistance per mm of a trace and its return path, over the surface resistance.

    Wheeler's incremental inductance rule: the rate at which the impedance in air rises as every
    copper surface recedes, over the impedance of free space. A pair gives one leg's odd mode."""
    step = min([t, *widths] + [layer[0] for layer in below[:1] + above[:1]] +
               [g for g in coplanar if g > 0] + ([gap] if len(widths) == 2 else [])) / 5

    def air(d: float) -> float:
        side = [((sum(layer[0] for layer in layers) + 2 * d, 1.0, 0.0),) if layers else ()
                for layers in (below, above)]
        r = solve(tuple(w - 2 * d for w in widths), gap + 2 * d if len(widths) == 2 else 0.0,
                  t - 2 * d, *side, etch=min(etch, 0.5 * min(widths)),
                  coplanar=tuple(g + 2 * d if g > 0 else 0.0 for g in coplanar))
        return r["z0_odd"] if len(widths) == 2 else r["z0"]
    return (air(step) - air(-step)) / (2 * step) / (MU0 * C_MM_PER_PS * 1e9)


def loss_db_per_mm(widths: tuple[float, ...], gap: float, t: float,
                   below: tuple[tuple[float, float, float], ...],
                   above: tuple[tuple[float, float, float], ...] = (),
                   mask: tuple[float, float, float, float] | None = None, etch: float = 0.0,
                   coplanar: tuple[float, float] = (0.0, 0.0), *, freq_ghz: float,
                   roughness_um: float = 0.0) -> dict:
    """Insertion loss at ``freq_ghz`` of a section described as for :func:`solve`.

    Dielectric: pi f tau tan(d), with the solver's field-weighted loss tangent. Conductor: the skin
    effect on every face of the copper (:func:`_skin_factor`) times Hammerstad's roughness factor,
    joined to the trace's DC resistance. Copper is at 20 C. A pair gives its differential loss."""
    if not (freq_ghz > 0 and t > 0):
        raise ValueError("loss needs a positive frequency and copper thickness")
    r = solve(widths, gap, t, below, above, mask, etch, coplanar)
    to_db = 20 / math.log(10)
    dielectric = to_db * math.pi * freq_ghz * 1e-3 * r["delay_ps_per_mm"] * r["loss_tangent"]
    f = freq_ghz * 1e9
    surface_ohm = math.sqrt(math.pi * f * MU0 / COPPER_S_PER_M)
    skin_um = 1e6 / math.sqrt(math.pi * f * MU0 * COPPER_S_PER_M)
    rough = 1 + 2 / math.pi * math.atan(1.4 * (roughness_um / skin_um) ** 2)
    skin = surface_ohm * rough * _skin_factor(widths, gap, t, below, above, etch, coplanar)
    direct = 1e3 / (COPPER_S_PER_M * (widths[0] - etch / 2) * t)
    z0 = r["z0_odd"] if len(widths) == 2 else r["z0"]
    conductor = to_db * math.hypot(skin, direct) / (2 * z0)
    return {"dielectric_db_per_mm": dielectric, "conductor_db_per_mm": conductor,
            "total_db_per_mm": dielectric + conductor}
