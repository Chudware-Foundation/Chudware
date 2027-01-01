"""Honeycomb panels pressed until their thin facings wrinkled, against the safety factor of `run_fea_static`.

    python -m benchmarks.measured.facing_wrinkling

Facings and core are drawn as three bodies and meshed by Chudware. The numbers and their source are in facing_wrinkling.json.
"""
from __future__ import annotations

import json
import os
import tempfile
from pathlib import Path

from benchmarks.measured.bolted_beams import BUILDS, ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
PRESSED_MPA = 200.0


def judge(tools, core_mm, size=20.0, sides_held=True):
    """The result for a panel whose facings carry PRESSED_MPA along the ribbon of its core. Its sides stand on simple supports, as in the test."""
    (length, width), skin, middle = DATA["panel_mm"], DATA["facing"], DATA["core"]
    facing = skin["thickness_mm"]
    doc = ask(tools, "new_part", name=f"pressed panel {next(BUILDS)}")["doc_id"]
    heights = {"Lower facing": (-(core_mm + facing) / 2, facing), "Core": (0.0, core_mm), "Upper facing": ((core_mm + facing) / 2, facing)}
    ask(tools, "add_features", doc_id=doc, ops=[{"op": "add_feature", "feature": {
        "type": "box", "name": name, "at": [0, 0, z], "centered": True, "merge": False,
        "params": {"length": length, "width": width, "height": thickness}}} for name, (z, thickness) in heights.items()])

    def end(x, z):
        return {"of": "face", "near": [x, 0, z]}

    sides = [{"face": {"of": "face", "near": [0, side * width / 2, 0]}, "dofs": [2]} for side in (-1, 1)] if sides_held else []
    metal = {"name": "facing", "E_mpa": skin["E_mpa"], "nu": skin["nu"], "density_g_cm3": skin["density_g_cm3"], "yield_mpa": skin["strength_mpa"]}
    honeycomb = {"name": "honeycomb", "E1_mpa": 1, "E2_mpa": 1, "G12_mpa": 1, "nu12": 0.3, "nu13": 0, "nu23": 0, "axis1": [1, 0, 0], "axis3": [0, 0, 1], **middle}
    return ask(tools, "run_fea_static", doc_id=doc, mesh_size_mm=size, interfaces={"default": "bonded"},
               # The report divides the load by the area. So the ends are held along it only, which keeps the stress even, and
               # a weak spring at the core stops the panel from drifting sideways.
               fixtures=[{"face": end(-length / 2, z), "dofs": [0]} for z, _ in heights.values() if z] + [{"face": end(-length / 2, 0), "stiffness_n_mm": 1.0}] + sides,
               loads=[{"face": end(length / 2, z), "force": [-PRESSED_MPA * width * facing, 0, 0]} for z, thickness in heights.values() if thickness == facing],
               material={"per_body": {"1": metal, "2": honeycomb, "3": metal}})


def compare(size=20.0):
    tools = register()
    rows = []
    for panel in DATA["panels"]:
        out = judge(tools, panel["core_mm"], size)
        facings = [r for r in out["directional"]["stresses"] if r["direction"] == "wrinkling"]
        measured = panel["wrinkled_at_mpa"]
        rows.append({"core_mm": panel["core_mm"], "facings": len(facings), "stress_mpa": max(r["stress_mpa"] for r in facings),
                     "safe_mpa": PRESSED_MPA * min(r["fos"] for r in facings), "lowest": min(measured), "average": sum(measured) / len(measured)})
    return rows


def main():
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as scratch:  # apart from the parts you have open
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        for name in ("CHUDWARE_AUTOSAVE_DIR", "CHUDWARE_SIM_JOBS_DIR"):
            os.environ[name] = scratch
        rows = compare()
    print(DATA["source"], DATA["url"], sep="\n")
    print("\n  core       wrinkled at, lowest and average     Chudware calls safe")
    for r in rows:
        print(f"  {r['core_mm']:5.2f} mm   {r['lowest']:9.0f} {r['average']:9.0f} MPa          {r['safe_mpa']:9.0f} MPa ({100 * (r['safe_mpa'] / r['average'] - 1):+.0f} % of the average)")


if __name__ == "__main__":
    main()
