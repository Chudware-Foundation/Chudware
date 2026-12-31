"""Stress at which the walls of short H, Z and channel columns buckle, tests against `run_fea_buckling`.

    python -m benchmarks.measured.local_buckling             # all 43 sizes, about half an hour
    python -m benchmarks.measured.local_buckling --quick     # one of each shape, about two minutes
    python -m benchmarks.measured.local_buckling --shape H   # or Z or channel: three runs side by side take less time

The parts are built and meshed by Chudware. The numbers and their source are in local_buckling.json.
"""
from __future__ import annotations

import argparse
import json
import os
import tempfile
from pathlib import Path

from benchmarks.measured.bolted_beams import BUILDS, ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
INCH, KSI = 25.4, 6.894757
QUICK = (("H", 19), ("Z", 13), ("channel", 11))


def build(tools, column):
    """The column along z, its web in the plane x = 0."""
    web_t, flange_t, web, flange, length = (column[k] * INCH for k in ("web_t", "flange_t", "web", "flange", "length"))
    doc = ask(tools, "new_part", name=f"column {next(BUILDS)}")["doc_id"]

    def box(name, x, y):
        return {"type": "box", "name": name, "at": [sum(x) / 2, sum(y) / 2, 0], "centered": True,
                "params": {"length": x[1] - x[0], "width": y[1] - y[0], "height": length}}

    features, corners = [box("Web", (-web_t / 2, web_t / 2), (-web / 2 - flange_t / 2, web / 2 + flange_t / 2))], []
    for side in (-1, 1):
        reach = {"H": (-1, 1), "Z": (side,), "channel": (1,)}[column["shape"]]  # to which sides this flange goes
        x = [s * web_t / 2 + (s * flange if s in reach else 0) for s in (-1, 1)]
        features.append(box(f"Flange {side}", x, sorted((side * web / 2, side * (web / 2 + flange_t)))))
        corners += [[s * web_t / 2, side * web / 2, 0] for s in reach]
    features.append({"type": "fillet", "name": "Fillets", "params": {"radius": DATA["fillet"] * INCH}, "refs": {"edges": [
        {"of": "edge", "surf": "line", "parallel": "z", "near": at, "count": 1} for at in corners]}})
    ask(tools, "add_features", doc_id=doc, ops=[{"op": "add_feature", "feature": f} for f in features])
    return doc


def buckle(tools, column, size=None):
    """Average stress in ksi at which the perfect column buckles and which a real one carries (`design_load_factor`), and the engine's answer.

    Heads that stay flat press every fibre equally short. Held at both ends and warmed, the column is in the same state.
    """
    metal, per_k = DATA["material"], 1e-5
    out = ask(tools, "run_fea_buckling", doc_id=build(tools, column), fixtures=["-z", "+z"], n_modes=2, size_mm=size,
              temperature={"uniform_c": 120, "reference_c": 20},
              material={"E_mpa": metal["E_ksi"] * KSI, "nu": metal["nu"], "alpha_per_k": per_k,
                        "yield_mpa": metal["yield_ksi"] * KSI, "density_g_cm3": metal["density_g_cm3"]})
    ksi = metal["E_ksi"] * per_k * (out["critical_temperature"]["max_c"] - 20)
    return ksi, ksi * out["design_load_factor"] / out["critical_load_factor"], out


def mean(values):
    return sum(values) / len(values)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--shape", choices=("H", "Z", "channel"))
    parser.add_argument("--size", type=float, help="element size in mm")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as scratch:  # apart from the parts you have open
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        for name in ("CHUDWARE_AUTOSAVE_DIR", "CHUDWARE_SIM_JOBS_DIR"):
            os.environ[name] = scratch
        compare(options)


def compare(options):
    tools = register()
    print(f"{'ksi':<12}{'buckled':>9}{'failed':>9}{'elastic':>9}{'':>8}{'design':>9}{'':>8}{'of failure':>12}   stated mesh error")
    for column in DATA["columns"]:
        if options.quick and (column["shape"], column["number"]) not in QUICK:
            continue
        if options.shape and column["shape"] != options.shape:
            continue
        elastic, design, out = buckle(tools, column, options.size)
        buckled, failed = mean(column["buckled_ksi"]), mean(column["failed_ksi"])
        print(f"{column['shape'] + ' ' + str(column['number']):<12}{buckled:>9.1f}{failed:>9.1f}{elastic:>9.1f}{100 * (elastic / buckled - 1):>+7.1f}%"
              f"{design:>9.1f}{100 * (design / buckled - 1):>+7.1f}%{100 * design / failed:>11.0f}%   {out['mesh_error_percent']} %", flush=True)


if __name__ == "__main__":
    main()
