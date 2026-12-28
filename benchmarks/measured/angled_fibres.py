"""Strips cut at an angle to their fibres and pulled until they broke, against the safety factor of `sim_run_static`.

    python -m benchmarks.measured.angled_fibres

The numbers and their source are in angled_fibres.json. The ends are free to shear, so the stress is even. The tabs of the real
strips held them straight, which the script leaves out.
"""
from __future__ import annotations

import json
import math
from pathlib import Path

import numpy as np

from benchmarks.measured.solids import tetrahedra
from services.mcp import core_bridge

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
INCH, KSI = 25.4, 6.894757
PULL_MPA = 10.0


def breaks_at(degrees):
    """The pull in ksi at which a strip breaks: judged by all directions together, and by each alone."""
    size = np.array([4.0, DATA["width_in"], DATA["thickness_in"]]) * INCH
    cells = (12, 3, 1)
    tets, _ = tetrahedra(cells)
    points = np.stack(np.meshgrid(*(np.linspace(0, s, 2 * c + 1) for s, c in zip(size, cells)), indexing="ij"), -1).reshape(-1, 3)

    def on(axis, value):
        return {"points": points[abs(points[:, axis] - value) < 1e-6].tolist(), "tol_mm": 1e-6}

    ply, turn = DATA["ply"], math.radians(degrees)
    e2 = ply["E2_ksi"] * KSI
    material = {"E1_mpa": ply["E1_ksi"] * KSI, "E2_mpa": e2, "E3_mpa": e2, "G12_mpa": ply["G12_ksi"] * KSI,
                "G13_mpa": ply["G12_ksi"] * KSI, "G23_mpa": e2 / 2.8, "nu12": ply["nu12"], "nu13": ply["nu12"], "nu23": 0.4,
                "axis1": [math.cos(turn), math.sin(turn), 0], "axis3": [0, 0, 1], "density_g_cm3": 1.5,
                "strength_mpa": {k: v * KSI for k, v in DATA["strength_ksi"].items()}}
    result = core_bridge.call("sim_run_static", {"study": {
        "points": points.ravel().tolist(), "tets": tets.ravel().tolist(), "nodes_per_elem": 10, "material": material,
        # Held along the pull, and by next to nothing across it.
        "fixtures": [dict(on(0, 0), dofs=[0]), dict(on(2, 0), dofs=[2]), dict(on(0, 0), dofs=[1], stiffness_n_mm=1e-3)],
        "loads": [{"type": "pressure", "faces": dict(on(0, size[0]), cad_area_mm2=size[1] * size[2]), "magnitude": -PULL_MPA}]}})
    if not result.get("ok"):
        raise RuntimeError(result.get("error"))
    used = {row["direction"]: row["used"] for row in result["directional"]["stresses"] if "used" in row}
    together = used.pop("all")
    return PULL_MPA / KSI / together, PULL_MPA / KSI / max(used.values())


def main():
    print(DATA["source"], DATA["url"], "", sep="\n")
    print("angle   broke at    all directions together     each direction alone")
    for strip in DATA["strips"]:
        measured = strip["broke_at_ksi"]
        together, alone = breaks_at(strip["degrees"])
        print(f"{strip['degrees']:4}  {measured * KSI:7.1f} MPa   {together * KSI:7.1f} MPa, {100 * (together / measured - 1):+3.0f} %"
              f"       {alone * KSI:7.1f} MPa, {100 * (alone / measured - 1):+3.0f} %", flush=True)


if __name__ == "__main__":
    main()
