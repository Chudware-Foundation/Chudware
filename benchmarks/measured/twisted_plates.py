"""Natural frequencies of 20 machined aluminium plates, measured in two laboratories, against `sim_run_modal`.

    python -m benchmarks.measured.twisted_plates            # all plates
    python -m benchmarks.measured.twisted_plates --quick    # the flat ones and the most twisted ones, coarser

The numbers and their source are in twisted_plates.json.
"""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path

import numpy as np

from benchmarks.measured.solids import tetrahedra
from services.mcp import core_bridge

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
# The frequency parameter takes E and density out. Poisson's ratio stays in a little: 0.33 changes it by less than 1 %.
MATERIAL = {"E_mpa": 71700.0, "nu": 0.3, "density_g_cm3": 2.81, "yield_mpa": 503.0}


def twisted_plate(length, width, thickness, twist_deg, cells):
    """Quadratic tetrahedra whose cross-sections stay rectangles and turn evenly along x.

    Also returns, for each node, the node that half a turn about x puts in its place.
    """
    n = [2 * c for c in cells]
    i, j, k = np.meshgrid(*(np.arange(c + 1) for c in n), indexing="ij")
    x, y, z = length * i / n[0], width * (j / n[1] - 0.5), thickness * (k / n[2] - 0.5)
    turn = math.radians(twist_deg) * x / length
    points = np.stack([x, y * np.cos(turn) - z * np.sin(turn), y * np.sin(turn) + z * np.cos(turn)], axis=-1).reshape(-1, 3)
    tets, grid = tetrahedra(cells)
    return points, tets, grid[:, ::-1, ::-1].ravel()


def solve(plate, twist_deg, cells, n_modes):
    """[(frequency parameter, "even" or "odd")] of a plate clamped at x = 0."""
    a, b, h = plate["length_mm"], plate["width_mm"], plate["thickness_mm"]
    points, tets, turned = twisted_plate(a, b, h, twist_deg, cells)
    clamp = {"points": points[points[:, 0] < 1e-9].tolist(), "tol_mm": 1e-6}
    result = core_bridge.call("sim_run_modal", {"n_modes": n_modes, "study": {
        "points": points.ravel().tolist(), "tets": tets.ravel().tolist(), "nodes_per_elem": 10,
        "material": MATERIAL, "fixtures": [clamp]}})
    if not result.get("ok"):
        raise RuntimeError(result.get("error"))
    shapes = np.asarray(result["mode_shapes"]).reshape(n_modes, -1, 3)
    # rho in t/mm3, so that E in MPa and mm give rad/s.
    rho = MATERIAL["density_g_cm3"] * 1e-9
    bending = MATERIAL["E_mpa"] * h**3 / (12 * (1 - MATERIAL["nu"] ** 2))
    scale = 2 * math.pi * a**2 * math.sqrt(rho * h / bending)
    even = np.einsum("mni,mni->m", shapes, shapes[:, turned] * [1, -1, -1]) / np.einsum("mni,mni->m", shapes, shapes)
    return [(f * scale, "even" if s > 0 else "odd") for f, s in zip(result["freqs_hz"], even)]


def compare(plate, twist, cells=None):
    """One row for each mode of the report: its name, our value, the report's solid elements, both measurements."""
    column = DATA["twist_deg"].index(twist)
    long = plate["length_mm"] > plate["width_mm"]
    thick = plate["thickness_mm"] > 5
    cells = cells or ((36 if long else 14), 12 if long else 14, 3 if thick else 1)
    found = solve(plate, twist, cells, 14)
    rows = []
    for symmetry in ("odd", "even"):
        modes = [m for m in plate["modes"] if m["symmetry"] == symmetry]
        modes.sort(key=lambda m: m["solid_elements"][column] or m["solid_elements"][0] or math.inf)
        for mode, value in zip(modes, [f for f, s in found if s == symmetry]):
            rows.append({"mode": mode["mode"], "chudware": value, **{k: mode[k][column] for k in ("solid_elements", "measured_t", "measured_u")}})
    return sorted(rows, key=lambda r: r["chudware"])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--quick", action="store_true")
    quick = parser.parse_args().quick
    print(DATA["source"], DATA["url"], "", sep="\n")
    for plate in DATA["plates"]:
        for twist in (0, 60) if quick else DATA["twist_deg"]:
            print(f"{plate['length_mm']} x {plate['width_mm']} x {plate['thickness_mm']} mm, twisted by {twist} degrees")
            print(f"  {'mode':26}{'Chudware':>9}{'measured':>16}{'difference':>12}{'solid elements 1985':>22}")
            for r in compare(plate, twist, (18, 6, 1) if quick else None):
                measured = [v for v in (r["measured_t"], r["measured_u"]) if v]
                if measured:
                    off = f"{100 * (r['chudware'] / (sum(measured) / len(measured)) - 1):+.1f} %"
                    print(f"  {r['mode']:26}{r['chudware']:9.3f}{' / '.join(map(str, measured)):>16}{off:>12}{r['solid_elements'] or '-':>22}", flush=True)


if __name__ == "__main__":
    main()
