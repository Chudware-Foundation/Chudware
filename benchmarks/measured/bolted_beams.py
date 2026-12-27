"""Natural frequencies of two steel beams and of the pair bolted together, hung free, against `run_fea_modal`.

    python -m benchmarks.measured.bolted_beams              # 5 mm elements
    python -m benchmarks.measured.bolted_beams --size 3.5   # finer

The parts are built and meshed by Chudware, so this judges the mesher and the bolts as well as the solver.
The numbers and their source are in bolted_beams.json.
"""
from __future__ import annotations

import argparse
import itertools
import json
import math
import os
import tempfile
from pathlib import Path

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
BEAM, BOLT = DATA["beam"], DATA["bolt"]
BUILDS = itertools.count(1)  # a name used before would open that part again
AT = BEAM["length_mm"] / 2 - BEAM["pad_length_mm"] / 2  # of a bolt, from the middle of the beam


def register():
    """The tools an agent has, as functions."""
    from services.mcp.cad_tools import register_cad_tools

    class Tools(dict):
        def tool(self, *_, **named):
            return lambda f: self.setdefault(named.get("name", f.__name__), f)

    tools = Tools()
    register_cad_tools(tools)
    return tools


def ask(tools, tool, **arguments):
    out = json.loads(tools[tool](**arguments))
    if out.get("job_id") and "provenance" not in out:  # a longer solve goes on in the background
        while json.loads(tools["wait_job"](out["job_id"], timeout_s=900)).get("still_running"):
            pass
        out = json.loads(tools["sim_results"](out["job_id"]))
    if not out.get("ok"):
        raise RuntimeError(f"{tool}: {out.get('error', out)}")
    return out


def build(tools, pair):
    """One beam under the plane z = 0 with its pads up, or the pair with the pads pressed together."""
    length, width, height = BEAM["length_mm"], BEAM["width_mm"], BEAM["height_mm"]
    doc = ask(tools, "new_part", name=f"beams {next(BUILDS)}")["doc_id"]

    def feature(kind, name, at, **more):
        return {"op": "add_feature", "feature": {"type": kind, "name": name, "at": at, "centered": True, **more}}

    ops = []
    for side, name in ((-1, "Lower"), (1, "Upper"))[: 2 if pair else 1]:
        middle = side * height / 2
        ops += [feature("box", name, [0, 0, middle], merge=False, params={"length": length, "width": width, "height": height}),
                feature("box", name + " recess", [0, 0, side * BEAM["recess_mm"] / 2], mode="cut",
                        params={"length": length - 2 * BEAM["pad_length_mm"], "width": width + 2, "height": BEAM["recess_mm"]})]
        ops += [feature("cylinder", f"{name} hole {end}", [x, 0, middle], mode="cut",
                        params={"radius": BEAM["hole_diameter_mm"] / 2, "height": height}) for end, x in (("left", -AT), ("right", AT))]
    ask(tools, "add_features", doc_id=doc, ops=ops)
    return doc


def wall(x, side):
    return {"of": "face", "surf": "cylinder", "near": [x, 0, side * BEAM["height_mm"] / 2], "count": 1}


def material(e_mpa):
    pads, recess = BEAM["length_mm"] * BEAM["height_mm"], (BEAM["length_mm"] - 2 * BEAM["pad_length_mm"]) * BEAM["recess_mm"]
    volume = (pads - recess) * BEAM["width_mm"] - 2 * math.pi / 4 * BEAM["hole_diameter_mm"] ** 2 * BEAM["height_mm"]
    return {"E_mpa": e_mpa, "nu": DATA["material"]["nu"], "density_g_cm3": 1e6 * BEAM["mass_kg"] / volume, "yield_mpa": 700.0}


def beam(tools, size, e_mpa=DATA["material"]["E_mpa"]):
    out = ask(tools, "run_fea_modal", fixtures=[], doc_id=build(tools, False), material=material(e_mpa), n_modes=5, mesh_size_mm=size)
    return out


def bolted(tools, size, e_mpa=DATA["material"]["E_mpa"]):
    """The pair with its two bolts. `joint.joined_hz` of the reply is with the pads joined all over."""
    bolts = [{"face": wall(x, 1), "size": "5/16-18", "preload_n": BOLT["preload_n"], "grade": "8.8"} for x in (-AT, AT)]
    # Half of each bolt at either end of its hole: head and nut stick out, which counts when the pair twists.
    masses = [{"face": wall(x, side), "mass_g": BOLT["hardware_g"] / 2, "at": [x, 0, side * BEAM["height_mm"]]} for x in (-AT, AT) for side in (-1, 1)]
    return ask(tools, "run_fea_modal", fixtures=[], doc_id=build(tools, True), material=material(e_mpa), n_modes=8, mesh_size_mm=size,
               masses=masses, bolts=bolts)


def measured(row):
    values = row["measured"]
    return values if isinstance(values, float) else sum(values) / len(values)


def fitted(alone):
    """The modulus with which the single beams have, on average, the frequencies that were measured."""
    ratios = [measured(row) / hz for row, hz in zip(DATA["beam_modes"], alone)]
    return DATA["material"]["E_mpa"] * (sum(ratios) / len(ratios)) ** 2


def show(title, rows, columns):
    print(f"\n{title}\n  {'mode':40}{'measured':>9}" + "".join(f"{label:>26}" for label, _ in columns))
    for i, row in enumerate(rows):
        real = measured(row)
        print(f"  {row['mode']:40}{real:9.1f}" + "".join(f"{hz[i]:15.1f} ({100 * (hz[i] / real - 1):+.1f} %)" for _, hz in columns), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", type=float, default=5.0, help="size of the elements in mm")
    size = parser.parse_args().size
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as scratch:  # apart from the parts you have open
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        for name in ("CHUDWARE_AUTOSAVE_DIR", "CHUDWARE_SIM_JOBS_DIR"):
            os.environ[name] = scratch
        compare(size)


def compare(size):
    tools = register()
    print(DATA["source"], DATA["url"], sep="\n")

    def published(rows, key):
        return [row[key] for row in DATA[rows]]

    alone = beam(tools, size)["elastic_freqs_hz"]
    e_mpa = fitted(alone)
    show(f"One beam, E = {DATA['material']['E_mpa'] / 1000:.1f} GPa from the handbook", DATA["beam_modes"],
         [("Chudware", alone), ("report's model", published("beam_modes", "report_model"))])
    pair = bolted(tools, size, e_mpa)
    joint = pair["joint"]
    show(f"The pair, E = {e_mpa / 1000:.1f} GPa so that the single beams agree: what is left comes from the joint", DATA["pair_modes"],
         [("bolts", pair["elastic_freqs_hz"]), ("pads joined all over", [hz for hz in joint["joined_hz"] if hz]),
          ("report: pressed area", published("pair_modes", "report_flat")), ("report: joined all over", published("pair_modes", "report_all_joined"))])
    print(f"\n  The bolts press together {joint['pressed_area_mm2']:.0f} of {joint['touching_area_mm2']:.0f} mm2.")


if __name__ == "__main__":
    main()
