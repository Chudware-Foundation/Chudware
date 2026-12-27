"""Stress at the root of notches and fillets in pulled aluminium sheets, strain gauges against `sim_run_static`.

    python -m benchmarks.measured.notched_sheets            # all six sheets, elastic and yielding
    python -m benchmarks.measured.notched_sheets --quick    # elastic only

The numbers and their source are in notched_sheets.json.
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
INCH, KSI = 25.4, 6.894757


def outline(sheet, cells):
    """Nodes along the side that carries the notch or fillet, and those facing them across the sheet.

    One side of the sheet's middle line. A notched sheet is cut at the notch as well: the other half mirrors it.
    """
    half, narrow, end, r = DATA["width"] / 2, DATA["narrow_width"] / 2, DATA["length"] / 2, sheet["radius"]
    notch = sheet["kind"] == "notch"

    def line(a, b, count, first):
        """Straight from a to b, the first element `first` long or shorter and each a constant times the one before."""
        length = math.dist(a, b)
        first = min(first, length / count)
        low, high = 0.2, 20.0
        for _ in range(100):
            ratio = math.sqrt(low * high)
            low, high = (ratio, high) if first * sum(ratio**k for k in range(count)) < length else (low, ratio)
        at = np.concatenate([[0], np.cumsum(ratio ** np.arange(count))])
        at = np.interp(np.arange(2 * count + 1) / 2, np.arange(count + 1), at / at[-1])  # midside nodes in the middle
        return np.array(a) + at[:, None] * (np.array(b) - a)

    curved = cells // 2
    angle = np.arange(2 * curved + 1) / (2 * curved) * math.pi / 2
    y = 0 if notch else -r
    arc = np.stack([narrow + r - r * np.cos(angle), y + r * np.sin(angle)], -1)
    size = r * math.pi / 2 / curved
    straight = cells // 4
    side = line(arc[-1], (half, y + r), cells - curved - (0 if notch else straight), size)
    near = [arc, side[1:]] if notch else [line(arc[0], (narrow, -end), straight, size)[:0:-1], arc, side[1:]]
    near = np.concatenate(near)
    bottom = 0 if notch else -end
    up = 2 * (3 * cells // 4)
    far = [np.stack([np.zeros(up + 1), np.linspace(bottom, end, up + 1)], -1),
           np.stack([np.linspace(0, half, 2 * cells - up + 1), np.full(2 * cells - up + 1, end)], -1)[1:]]
    return near, np.concatenate(far)


def mesh(sheet, along=40, across=30, layers=1):
    """Quadratic tetrahedra of half the thickness; also the nodes of the root's line."""
    n = (2 * along, 2 * across, 2 * layers)
    near, far = outline(sheet, along)
    t = np.concatenate([[0], np.cumsum(np.geomspace(1, 400, n[1]))])  # the elements get 400 times deeper from the root on
    t = (t / t[-1])[None, :, None]
    flat = near[:, None] * (1 - t) + far[:, None] * t
    z = DATA["thickness"] / 2 * np.arange(n[2] + 1) / n[2]
    points = np.concatenate([np.repeat(flat[:, :, None], n[2] + 1, axis=2),
                             np.broadcast_to(z[None, None, :, None], (*flat.shape[:2], n[2] + 1, 1))], axis=-1)
    tets, grid = tetrahedra((along, across, layers))
    return points.reshape(-1, 3) * INCH, tets, grid[:, 0].ravel()


def pull(sheet, average_ksi, yielding, **size):
    """Stress at the root / average stress of the narrow section: what the gauge covers, and the largest."""
    points, tets, root = mesh(sheet, **size)
    end = DATA["length"] / 2 * INCH
    notch = sheet["kind"] == "notch"

    def on(axis, value):
        return {"points": points[abs(points[:, axis] - value) < 1e-6].tolist(), "tol_mm": 1e-6}

    material = {"E_mpa": DATA["modulus_ksi"] * KSI, "nu": DATA["poisson"], "density_g_cm3": 2.78, "yield_mpa": sheet["yield_ksi"] * KSI}
    if yielding:
        material["plasticity"] = {"hardening_mpa": sheet["hardening_ksi"] * KSI}
    # The wide end pulls. The average stress is that of the narrow section.
    stress = average_ksi * KSI * DATA["narrow_width"] / DATA["width"]
    area = DATA["width"] / 2 * DATA["thickness"] / 2 * INCH**2
    result = core_bridge.call("sim_run_static", {"study": {
        "points": points.ravel().tolist(), "tets": tets.ravel().tolist(), "nodes_per_elem": 10, "material": material,
        "fixtures": [dict(on(0, 0), dofs=[0]), dict(on(1, 0 if notch else -end), dofs=[1]), dict(on(2, 0), dofs=[2])],
        "loads": [{"type": "pressure", "faces": dict(on(1, end), cad_area_mm2=area), "magnitude": -stress}]}})
    if not result.get("ok"):
        raise RuntimeError(result.get("error"))
    # At a free edge of a thin sheet the only stress runs along the edge, so von Mises is that stress.
    edge = np.asarray(result["von_mises"])[root].reshape(-1, 2 * size.get("layers", 1) + 1).mean(axis=1) / (average_ksi * KSI)
    line = points[root].reshape(len(edge), -1, 3)[:, 0, :2] / INCH
    # The gauges sat at the middle of a notch and, on the fillets, 10 degrees round from the straight side.
    at = 0 if notch else math.radians(10)
    middle = np.array([DATA["narrow_width"] / 2 + sheet["radius"] * (1 - math.cos(at)), sheet["radius"] * (math.sin(at) - (not notch))])
    distance = np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(line, axis=0), axis=1))])
    centre = distance[np.argmin(np.linalg.norm(line - middle, axis=1))]
    reach = np.linspace(0 if notch else -0.5, 0.5, 41) * sheet["gauge_length"]
    return float(np.interp(centre + reach, distance, edge).mean()), float(edge.max())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--quick", action="store_true")
    quick = parser.parse_args().quick
    print(DATA["source"], DATA["url"], "", sep="\n")
    print("stress at the root / average stress of the narrow section")
    for sheet in DATA["sheets"]:
        print(f"{sheet['name']}, {sheet['kind']} of radius {sheet['radius']} in")
        loads = [(None, sheet["elastic_factor"])]
        if not quick:
            loads += [p for p in sheet["curve"] if p[0] * sheet["elastic_factor"] > sheet["yield_ksi"]]
        for average, measured in loads:
            gauge, peak = pull(sheet, average or 1.0, average is not None)
            what = f"yielding at {average} ksi" if average else "elastic"
            print(f"    {what:22} at the gauge {gauge:.3f}, measured {measured}, {100 * (gauge / measured - 1):+.1f} %; largest {peak:.3f}", flush=True)


if __name__ == "__main__":
    main()
