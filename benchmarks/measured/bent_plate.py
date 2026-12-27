"""Stress around a hole in a thick aluminium plate that is bent, measured on both faces, against `sim_run_static`.

    python -m benchmarks.measured.bent_plate

Rollers across the plate bend it. Real ones neither press evenly nor stay quite straight, so it is solved twice: the
supports straight and the load even, and the other way round. The numbers and their source are in bent_plate.json.
"""
from __future__ import annotations

import json
from pathlib import Path

import numpy as np

from benchmarks.measured.solids import tetrahedra
from services.mcp import core_bridge

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
PLATE, ROLLERS = DATA["plate_in"], DATA["rollers_in"]
INCH, PSI, POUND = 25.4, 0.006894757, 4.4482216


def mesh(n=16, layers=2):
    """Quadratic tetrahedra of the half plate x >= 0, in inches. x runs along the span, y across, and the hole is at 0, 0."""
    load, support, end = ROLLERS["load"], ROLLERS["support"], PLATE["size"] / 2
    path = np.array([(0, -PLATE["hole_to_far_side"]), (load, -PLATE["hole_to_far_side"]), (load, 0), (load, PLATE["hole_to_near_side"]),
                     (0, PLATE["hole_to_near_side"])], dtype=float)
    cells = (n // 2, 2 * n, 2 * n, n // 2)
    starts = np.concatenate([[0], np.cumsum(cells)]) * 2
    # From the hole outwards to the line of the load, the elements growing from 1 to 8.
    outer = np.stack([np.interp(np.arange(starts[-1] + 1), starts, path[:, k]) for k in (0, 1)], -1)
    angle = (np.arctan2(outer[:, 1], outer[:, 0]) + np.interp(np.arange(starts[-1] + 1), starts[[0, 2, 4]], [-np.pi / 2, 0, np.pi / 2])) / 2
    angle[1::2] = (angle[:-1:2] + angle[2::2]) / 2
    hole = PLATE["hole_diameter"] / 2 * np.stack([np.cos(angle), np.sin(angle)], -1)
    t = np.concatenate([[0], np.cumsum(np.repeat(np.geomspace(1, 8, 3 * n // 2), 2))])
    t = (t / t[-1])[None, :, None]
    around = hole[:, None] * (1 - t) + outer[:, None] * t
    # And from there to the end of the plate.
    along = np.concatenate([np.linspace(load, support, n // 2 + 1), np.linspace(support, end, n // 2 + 1)[1:]])
    side = outer[starts[1]:starts[3] + 1, 1]
    beyond = np.stack(np.meshgrid(side, along, indexing="ij")[::-1], -1)
    z = np.linspace(0, PLATE["thickness"], 2 * layers + 1)
    points, tets = [], []
    for flat in (around[::-1], beyond[::-1]):
        block = np.concatenate([np.repeat(flat[:, :, None], len(z), axis=2), np.broadcast_to(z[None, None, :, None], (*flat.shape[:2], len(z), 1))], -1)
        connected, _ = tetrahedra([(size - 1) // 2 for size in block.shape[:3]])
        tets.append(connected + sum(map(len, points)))
        points.append(block.reshape(-1, 3))
    points = np.concatenate(points)
    _, first, same = np.unique(points.round(6), axis=0, return_index=True, return_inverse=True)
    return points[first], same.reshape(-1)[np.concatenate(tets)]


def bend(points, tets, straight):
    """Movement in inches and stress (along the span, across) in psi at the nodes, with the "supports" or the "loads" held straight."""
    lines = {"supports": (ROLLERS["support"], 0.0), "loads": (ROLLERS["load"], PLATE["thickness"])}

    def on(line):
        return np.flatnonzero((abs(points[:, 0] - line[0]) < 1e-6) & (abs(points[:, 2] - line[1]) < 1e-6))

    def pick(nodes):
        return {"points": (points[nodes] * INCH).tolist(), "tol_mm": 1e-6}

    held, pushed = on(lines[straight]), on(lines["loads" if straight == "supports" else "supports"])
    pushed = pushed[np.argsort(points[pushed, 1])]
    y, share = points[pushed, 1], np.zeros(len(pushed))
    for i in range(0, len(pushed) - 2, 2):
        share[i:i + 3] += (y[i + 2] - y[i]) / PLATE["size"] * np.array([1, 4, 1]) / 6
    force = DATA["moment_in_lb"] / (ROLLERS["support"] - ROLLERS["load"]) * POUND * (-1 if straight == "supports" else 1)
    middle = np.flatnonzero(points[:, 0] < 1e-6)
    result = core_bridge.call("sim_run_static", {"study": {
        "points": (points * INCH).ravel().tolist(), "tets": tets.ravel().tolist(), "nodes_per_elem": 10,
        "material": {"E_mpa": DATA["material"]["E_psi"] * PSI, "nu": DATA["material"]["nu"], "density_g_cm3": 2.79, "yield_mpa": 240.0},
        "fixtures": [dict(pick(middle), dofs=[0]), dict(pick(held), dofs=[2]), dict(pick(middle[:1]), dofs=[1])],
        "loads": [{"type": "force", "faces": pick([node]), "vector": [0, 0, force * part]} for node, part in zip(pushed, share)]}})
    if not result.get("ok"):
        raise RuntimeError(result.get("error"))
    move = np.asarray(result["displacement"]).reshape(-1, 3)[:, 2] / INCH
    return move, {"span": np.asarray(result["stress_xx"]) / PSI, "width": np.asarray(result["stress_yy"]) / PSI}


def read(points, field, along, at):
    """`field` on the bottom and on the top, `at` inches from the hole's centre along the "span" or the "width"."""
    axis = 0 if along == "span" else 1
    out = []
    for z in (0.0, PLATE["thickness"]):
        line = np.flatnonzero((abs(points[:, 1 - axis]) < 1e-6) & (abs(points[:, 2] - z) < 1e-6) & (points[:, axis] * at > 0))
        line = line[np.argsort(points[line, axis])]
        out.append(np.interp(at, points[line, axis], field[line]))
    return np.array(out)


def compare(n=16):
    """[(station, measured, with straight supports, with straight loads)], psi, and the same for the movement of the hole's edge."""
    points, tets = mesh(n)
    solved = [bend(points, tets, straight) for straight in ("supports", "loads")]
    rows = [(s, float(np.mean(s["psi"])), *(float(np.dot(read(points, stress[s["stress"]], s["along"], s["at_in"]), [0.5, -0.5])) for _, stress in solved))
            for s in DATA["stations"]]
    reach = []
    for move, _ in solved:
        support = np.flatnonzero((abs(points[:, 0] - ROLLERS["support"]) < 1e-6) & (points[:, 2] < 1e-6))
        support = support[np.argmin(abs(points[support, 1]))]
        reach.append(float(move[support] - read(points, move, "width", PLATE["hole_diameter"] / 2)[0]))
    return rows, reach


def main():
    print(DATA["source"], DATA["url"], "", sep="\n")
    rows, reach = compare()
    print("stress in psi, half the difference between bottom and top")
    print(f"{'inches from the centre':>30}{'stress along':>14}{'measured':>10}{'supports straight':>20}{'loads straight':>20}")
    for station, measured, *ours in rows:
        name = f"{station['at_in']:g} along the {station['along']}"
        print(f"{name:>30}{station['stress']:>14}{measured:10.0f}" + "".join(f"{v:11.0f} ({100 * (v / measured - 1):+5.1f} %)" for v in ours))
    print(f"the edge of the hole sinks {reach[0]:.4f} and {reach[1]:.4f} in, measured {DATA['deflection_in']['value']}")


if __name__ == "__main__":
    main()
