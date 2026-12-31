"""Compression that collapses thin-walled cylinders between bulkheads, tests against `design_load_factor`.

    python -m benchmarks.measured.thin_cylinders             # all 18 sizes, about 35 minutes
    python -m benchmarks.measured.thin_cylinders --quick     # three of them, about two minutes

The elements are laid out here, not by the mesher. The numbers and their source are in thin_cylinders.json.
"""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path

import numpy as np

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
INCH, KSI = 25.4, 6.894757
QUICK = ((358, 0.5), (687, 0.5), (1415, 0.5))
HELD = 2  # rows of elements inside each bulkhead
SPLIT = ((0, 1, 2, 6), (0, 2, 3, 6), (0, 3, 7, 6), (0, 7, 4, 6), (0, 4, 5, 6), (0, 5, 1, 6))  # a brick into tetrahedra


def tube(radius, wall, length, fine):
    """Points and ten-node tetrahedra, one through the wall, `fine` to a wrinkle along the tube, and how long the held rows are."""
    along = max(6, round(fine * length / (1.728 * math.sqrt(radius * wall))))
    around, row = round(5.7 * math.sqrt(radius / wall)), length / along
    na, nz = 2 * around, 2 * (along + 2 * HELD)
    i, k, out = np.meshgrid(range(na), range(nz + 1), range(3), indexing="ij")
    angle, r = 2 * math.pi * i / na, radius + wall * (out - 1) / 2
    points = np.stack([r * np.cos(angle), r * np.sin(angle), (k / 2 - HELD) * row], -1).reshape(-1, 3)
    brick = np.array([[0, 0, 0], [2, 0, 0], [2, 2, 0], [0, 2, 0], [0, 0, 2], [2, 0, 2], [2, 2, 2], [0, 2, 2]])
    first = np.stack(np.meshgrid(range(0, na, 2), range(0, nz, 2), [0], indexing="ij"), -1).reshape(-1, 1, 3)
    tets = []
    for corners in SPLIT:
        c = brick[[corners[n] for n in (0, 2, 1, 3)]]
        at = first + np.concatenate([c, (c[[0, 1, 2, 3, 3, 3]] + c[[1, 2, 0, 0, 2, 1]]) // 2])
        tets.append(((at[..., 0] % na) * (nz + 1) + at[..., 1]) * 3 + at[..., 2])
    return points, np.stack(tets, 1).reshape(-1, 10)


def collapse(slender, long, radius_in, fine=4):
    """Stress over modulus at which the perfect cylinder buckles and which a real one carries, and the engine's answer.

    The bulkheads keep the sheet round and upright at both ends, and one of them moves along the axis.
    """
    from services.mcp import core_bridge

    metal = DATA["material"]
    radius = radius_in * INCH
    wall, length, modulus = radius / slender, radius * long, metal["E_ksi"] * KSI
    points, tets = tube(radius, wall, length, fine)
    z, near = points[:, 2], 1e-6 * length

    def those(which):
        return {"points": points[which].ravel().tolist(), "tol_mm": 0.02 * wall}

    study = {"points": points.ravel().tolist(), "tets": tets.ravel().tolist(), "nodes_per_elem": 10,
             "material": {"E_mpa": modulus, "nu": metal["nu"], "yield_mpa": metal["yield_ksi"] * KSI},
             "fixtures": [{**those(z < z.min() + near), "dofs": [0, 1, 2]}, {**those((z < near) | (z > length - near)), "dofs": [0, 1]}],
             "loads": [{"type": "force", "faces": those(z > z.max() - near), "vector": [0, 0, -1000.0]}]}
    out = core_bridge.call("sim_run_buckling", {"study": study, "n_modes": 2})
    if not out.get("ok"):
        raise SystemExit(out.get("error"))
    per = 1000.0 / (2 * math.pi * radius * wall) / modulus
    return out["critical_load_factor"] * per, out["design_load_factor"] * per, out


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--quick", action="store_true")
    options = parser.parse_args()
    os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
    print(f"{'stress / modulus x 10^4':<26}{'tests':>6}{'weakest':>9}{'strongest':>10}{'perfect':>9}{'design':>8}{'of weakest':>12}   stated mesh error")
    for group in DATA["groups"]:
        for long in group["long"]:
            if options.quick and (group["solved"], long) not in QUICK:
                continue
            perfect, design, out = collapse(group["solved"], long, group["radius_in"], 4 if long <= 1 else 3)
            print(f"{'r/t %d, length %g r' % (group['solved'], long):<26}{group['count']:>6}{1e4 * group['lowest']:>9.2f}{1e4 * group['highest']:>10.2f}"
                  f"{1e4 * perfect:>9.2f}{1e4 * design:>8.2f}{100 * design / group['lowest']:>10.0f} %   {out['mesh_error_percent']} %", flush=True)


if __name__ == "__main__":
    main()
