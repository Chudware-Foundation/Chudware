"""Natural frequencies of free sandwich panels with honeycomb and foam cores, against `run_fea_modal`.

    python -m benchmarks.measured.sandwich_panels              # 20 mm elements
    python -m benchmarks.measured.sandwich_panels --size 30    # quicker, up to 2 % higher

Facings and core are drawn as three bodies and meshed by Chudware. The core of a honeycomb gets its own stiffness in every
direction. The numbers and their source are in sandwich_panels.json.
"""
from __future__ import annotations

import argparse
import json
import os
import tempfile
from pathlib import Path

from benchmarks.measured.bolted_beams import BUILDS, ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
INCH = 25.4


def core_material(panel):
    density = panel["core_kg_m3"] / 1000
    if not panel["cell_in"]:
        foam = DATA["foam"]
        return {"name": "foam", "E_mpa": 2 * (1 + foam["nu"]) * foam["G_mpa"], "nu": foam["nu"], "density_g_cm3": density}
    metal = DATA["honeycomb"]
    thin = metal["wall_in"] / panel["cell_in"]
    shear = thin * metal["E_mpa"] / (2 * (1 + metal["nu"]))
    return {"name": "honeycomb", "E1_mpa": 1, "E2_mpa": 1, "E3_mpa": 8 / 3 * thin * metal["E_mpa"], "G12_mpa": 1, "G23_mpa": shear,
            "G13_mpa": 1.58 * shear, "nu12": 0.3, "nu13": 0, "nu23": 0, "density_g_cm3": density, "axis1": [1, 0, 0], "axis3": [0, 0, 1]}


def solve(tools, panel, size):
    side, facing, core = DATA["side_in"] * INCH, DATA["facing"]["thickness_in"] * INCH, panel["core_in"] * INCH
    doc = ask(tools, "new_part", name=f"panel {next(BUILDS)}")["doc_id"]
    heights = {"Lower facing": (-(core + facing) / 2, facing), "Core": (0.0, core), "Upper facing": ((core + facing) / 2, facing)}
    ask(tools, "add_features", doc_id=doc, ops=[{"op": "add_feature", "feature": {
        "type": "box", "name": name, "at": [0, 0, z], "centered": True, "merge": False,
        "params": {"length": side, "width": side, "height": thickness}}} for name, (z, thickness) in heights.items()])
    # What facings and core do not weigh is glue, and lies on the facings.
    glued = (panel["mass_kg"] * 1000 / side**2 - panel["core_kg_m3"] * 1e-6 * core) / (2 * facing) * 1000
    skin = {"name": "facing", "E_mpa": DATA["facing"]["E_mpa"], "nu": DATA["facing"]["nu"], "density_g_cm3": glued}
    return ask(tools, "run_fea_modal", fixtures=[], doc_id=doc, n_modes=3, mesh_size_mm=size,
               material={"per_body": {"1": skin, "2": core_material(panel), "3": skin}})


def compare(size):
    tools = register()
    rows = []
    for panel in DATA["panels"]:
        out = solve(tools, panel, size)
        for mode, hz, real, plate in zip(DATA["modes"], out["elastic_freqs_hz"], panel["measured"], panel["report_plate_theory"], strict=True):
            rows.append({"panel": panel["name"], "mode": mode, "chudware": hz, "measured": real, "plate_theory": plate, "mass_g": out["effective_mass"]["mass_g"]})
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", type=float, default=20.0, help="size of the elements in mm")
    size = parser.parse_args().size
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as scratch:  # apart from the parts you have open
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        for name in ("CHUDWARE_AUTOSAVE_DIR", "CHUDWARE_SIM_JOBS_DIR"):
            os.environ[name] = scratch
        rows = compare(size)
    print(DATA["source"], DATA["url"], sep="\n")
    print(f"\n  {'panel':8}{'mode':32}{'measured':>9}{'Chudware':>20}{'plate theory':>20}")
    for r in rows:
        print(f"  {r['panel']:8}{r['mode']:32}{r['measured']:9.1f}" + "".join(
            f"{r[key]:11.1f} ({100 * (r[key] / r['measured'] - 1):+.1f} %)" for key in ("chudware", "plate_theory")))


if __name__ == "__main__":
    main()
