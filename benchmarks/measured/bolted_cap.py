"""Force in the bolt of a tightened joint while a load pulls it apart, against `run_fea_contact`.

    python -m benchmarks.measured.bolted_cap              # 4 mm elements
    python -m benchmarks.measured.bolted_cap --size 3     # finer

A cap sits on a spacer on an aluminium housing, and one bolt through the middle holds them. The load pulls on the rim
of the cap. The numbers and their source are in bolted_cap.json.
"""
from __future__ import annotations

import argparse
import json
import os
import tempfile
from pathlib import Path

from benchmarks.measured.bolted_beams import BUILDS, ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
CAP, SPACER, HOUSING = (DATA["profile_mm"][part] for part in ("cap", "spacer", "housing"))
SEAT = SPACER["height"] + CAP["seat_thickness"]  # of the bolt head, above the housing
RIM = SPACER["height"] + CAP["height"] - CAP["flange_thickness"]  # underside of the cap's flange
DRILLED_MM = 8.43  # hole for the thread of the bolt


def build(tools):
    """Three bodies on the z axis, the top of the housing at z = 0."""
    doc = ask(tools, "new_part", name=f"cap {next(BUILDS)}")["doc_id"]

    def cylinder(name, radius, bottom, height, **more):
        return {"op": "add_feature", "feature": {"type": "cylinder", "name": name, "at": [0, 0, bottom + height / 2], "centered": True,
                                                 "params": {"radius": radius, "height": height}, **more}}

    deep, top = HOUSING["height"], SPACER["height"] + CAP["height"]
    ask(tools, "add_features", doc_id=doc, ops=[
        cylinder("Housing", HOUSING["outer_radius"], -deep, deep, merge=False),
        cylinder("Housing thread", DRILLED_MM / 2, -HOUSING["threaded_length"], HOUSING["threaded_length"], mode="cut"),
        cylinder("Housing bore", HOUSING["lower_bore_radius"], -deep, deep - HOUSING["threaded_length"], mode="cut"),
        cylinder("Spacer", SPACER["outer_radius"], 0, SPACER["height"], merge=False),
        cylinder("Spacer hole", SPACER["inner_radius"], 0, SPACER["height"], mode="cut"),
        cylinder("Cap", CAP["body_radius"], SPACER["height"], CAP["height"], merge=False),
        cylinder("Cap flange", CAP["flange_radius"], RIM, CAP["flange_thickness"], mode="add"),
        cylinder("Cap counterbore", CAP["counterbore_radius"], SEAT, top - SEAT, mode="cut"),
        cylinder("Cap hole", CAP["bore_radius"], SPACER["height"], CAP["seat_thickness"], mode="cut")])
    return doc


def pull(tools, doc, test, size):
    """The reply for one line of the table; forces of the table are in pounds."""
    newton = DATA["newton_per_pound"]
    return ask(tools, "run_fea_contact", doc_id=doc, mesh_size_mm=size,
               fixtures=[{"of": "face", "surf": "cylinder", "near": [HOUSING["lower_bore_radius"], 0, -HOUSING["height"]], "count": 1}],
               load={"face": {"of": "face", "surf": "plane", "near": [(CAP["body_radius"] + CAP["flange_radius"]) / 2, 0, RIM], "count": 1},
                     "force": [0, 0, test["load_lb"] * newton]},
               material={"per_body": {str(i + 1): DATA["material"][part] for i, part in enumerate(("housing", "spacer", "cap"))}},
               bolts=[{"head": [0, 0, SEAT], "nut": [0, 0, -HOUSING["thread_starts"]], "size": DATA["bolt"]["size"], "tapped": True,
                       "engagement_mm": HOUSING["thread_length"], "grade": "SAE8", "preload_n": test["before_lb"] * newton}])


def bolt_lb(reply):
    return reply["bolts"]["bolts"][0]["bolt_force_n"] / DATA["newton_per_pound"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", type=float, default=4.0, help="size of the elements in mm")
    size = parser.parse_args().size
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as scratch:  # apart from the parts you have open
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        for name in ("CHUDWARE_AUTOSAVE_DIR", "CHUDWARE_SIM_JOBS_DIR"):
            os.environ[name] = scratch
        tools = register()
        print(DATA["source"], DATA["url"], "", sep="\n")
        print("Force in the bolt, in pounds")
        print(f"{'tightened':>10}{'load':>7}{'measured':>10}{'Chudware':>10}{'':10}{'added: measured':>17}{'Chudware':>10}")
        doc = build(tools)
        for test in DATA["tests"]:
            force = bolt_lb(pull(tools, doc, test, size))
            print(f"{test['before_lb']:10}{test['load_lb']:7}{test['after_lb']:10}{force:10.0f} ({100 * (force / test['after_lb'] - 1):+.1f} %)"
                  f"{test['after_lb'] - test['before_lb']:17}{force - test['before_lb']:10.0f}", flush=True)


if __name__ == "__main__":
    main()
