"""Contact pressure between two equal round plates under one bolt, solved on their cross-section.

Written apart from the engine, to check it: axisymmetric 8-node elements. By symmetry each plate rests on a smooth plane that
it can lift off. The head presses evenly on the ring between the hole and the edge of its seat.

    python benchmarks/machine_elements/bolted_discs.py
"""
from __future__ import annotations

import math

import numpy as np
import scipy.sparse as sp
import scipy.sparse.linalg as sla

CORNERS = [(-1, -1), (1, -1), (1, 1), (-1, 1), (0, -1), (1, 0), (0, 1), (-1, 0)]
GAUSS = [(-math.sqrt(0.6), 5 / 9), (0.0, 8 / 9), (math.sqrt(0.6), 5 / 9)]


def _shape(x: float, y: float) -> tuple[np.ndarray, np.ndarray]:
    values, along_x, along_y = [], [], []
    for p, q in CORNERS:
        if p and q:
            values.append((1 + p * x) * (1 + q * y) * (p * x + q * y - 1) / 4)
            along_x.append(p * (1 + q * y) * (2 * p * x + q * y) / 4)
            along_y.append(q * (1 + p * x) * (p * x + 2 * q * y) / 4)
        elif q:
            values.append((1 - x * x) * (1 + q * y) / 2)
            along_x.append(-x * (1 + q * y))
            along_y.append(q * (1 - x * x) / 2)
        else:
            values.append((1 + p * x) * (1 - y * y) / 2)
            along_x.append(p * (1 - y * y) / 2)
            along_y.append(-y * (1 + p * x))
    return np.array(values), np.array([along_x, along_y])


def _strain(nodes: np.ndarray, x: float, y: float) -> tuple[np.ndarray, float]:
    """Strain (radial, hoop, axial, shear) per movement of the nodes, and the volume per radian."""
    value, slope = _shape(x, y)
    jacobian = slope @ nodes
    slope = np.linalg.solve(jacobian, slope)
    radius = value @ nodes[:, 0]
    out = np.zeros((4, 16))
    out[0, ::2], out[1, ::2], out[2, 1::2] = slope[0], value / radius, slope[1]
    out[3, ::2], out[3, 1::2] = slope[1], slope[0]
    return out, abs(np.linalg.det(jacobian)) * radius


def joint_pressure(hole: float, seat: float, outer: float, thickness: float, force: float,
                   poisson: float = 0.29, across: int = 12) -> tuple[np.ndarray, np.ndarray]:
    """Radii (mm) and the pressure there (MPa), `across` elements from the hole to the edge of the seat."""
    step = (seat - hole) / across
    radii = [hole + step * i for i in range(across + 1)]
    while radii[-1] < outer:
        radii.append(radii[-1] + min(1.15 * (radii[-1] - radii[-2]), 0.6))
    radii[across + 1:] = seat + (np.array(radii[across + 1:]) - seat) * (outer - seat) / (radii[-1] - seat)
    layers = max(8, round(thickness / 0.4))
    heights = thickness * (1 - np.cos(np.linspace(0, math.pi, layers + 1))) / 2  # finer at both faces
    halved = [np.sort(np.concatenate([a, (a[1:] + a[:-1]) / 2])) for a in (np.array(radii), heights)]
    number = -np.ones((len(halved[1]), len(halved[0])), int)
    nodes = []
    for j, z in enumerate(halved[1]):
        for i, r in enumerate(halved[0]):
            if not (i % 2 and j % 2):
                number[j, i] = len(nodes)
                nodes.append((r, z))
    at = np.array(nodes)
    lateral = poisson / (1 - poisson)
    elastic = np.array([[1, lateral, lateral, 0], [lateral, 1, lateral, 0], [lateral, lateral, 1, 0],
                        [0, 0, 0, (1 - 2 * poisson) / (2 - 2 * poisson)]]) * 2e5  # the pressure does not depend on it
    rows, columns, entries, bottom = [], [], [], []
    for j in range(0, number.shape[0] - 1, 2):
        for i in range(0, number.shape[1] - 1, 2):
            n = number[j:j + 3, i:i + 3]
            element = [n[0, 0], n[0, 2], n[2, 2], n[2, 0], n[0, 1], n[1, 2], n[2, 1], n[1, 0]]
            stiffness = np.zeros((16, 16))
            for x, wx in GAUSS:
                for y, wy in GAUSS:
                    strain, volume = _strain(at[element], x, y)
                    stiffness += strain.T @ elastic @ strain * volume * wx * wy
            dofs = np.array([[2 * k, 2 * k + 1] for k in element]).ravel()
            rows.append(np.repeat(dofs, 16))
            columns.append(np.tile(dofs, 16))
            entries.append(stiffness.ravel())
            if j == 0:
                bottom.append((element, dofs))
    matrix = sp.csr_matrix((np.concatenate(entries), (np.concatenate(rows), np.concatenate(columns))),
                           shape=(2 * len(at), 2 * len(at)))
    load = np.zeros(2 * len(at))
    for i in range(0, 2 * across, 2):
        r = halved[0][i:i + 3]
        for x, w in GAUSS:
            value = np.array([x * (x - 1) / 2, 1 - x * x, x * (x + 1) / 2])
            load[2 * number[-1, i:i + 3] + 1] -= force / (math.pi * (seat**2 - hole**2)) * w * value * (value @ r) * (r[2] - r[0]) / 2

    rest = 2 * number[0] + 1
    pressed = len(rest)  # the nodes that rest on the plane, from the hole outwards
    for _ in range(100):
        free = np.setdiff1d(np.arange(len(load)), rest[:pressed])
        moved = np.zeros(len(load))
        moved[free] = sla.spsolve(matrix[free][:, free].tocsc(), load[free])
        push = (matrix @ moved - load)[rest]
        pulled = [i for i in range(1, pressed, 2) if push[i] < 0]
        if pulled:
            pressed = pulled[0]
        elif pressed < len(rest) and moved[rest[pressed]] < -1e-12:
            pressed += 2
        else:
            break
    else:
        raise RuntimeError("the pressed area does not settle")

    g = 1 / math.sqrt(3)  # where the stress of these elements is best
    radius, pressure = [], []
    for element, dofs in bottom:
        for x in (-g, g):
            low, high = (-(elastic @ _strain(at[element], x, y)[0] @ moved[dofs])[2] for y in (-g, g))
            radius.append(_shape(x, -1)[0] @ at[element][:, 0])
            pressure.append(low - (high - low) * (math.sqrt(3) - 1) / 2)
    return np.array(radius), np.array(pressure)


if __name__ == "__main__":
    for across in (3, 6, 12, 24):
        radius, pressure = joint_pressure(2.75, 4.246, 18, 12, 7000, across=across)
        print(f"{across:3d} elements under the head: " + ", ".join(
            f"{np.interp(r, radius, pressure):.3f} MPa at {r} mm" for r in (2.8, 4, 6, 8, 10)))
