"""Bending frequencies of a square bar with a bolted lap joint in its middle, and of one in one piece, against `run_fea_modal`.

    python -m benchmarks.measured.lap_joint_beam              # 5 mm elements
    python -m benchmarks.measured.lap_joint_beam --size 3.5   # finer

The joint sits where the bar bends most, so it decides the first frequency. Nothing is fitted here.
The numbers and their source are in lap_joint_beam.json.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path

from benchmarks.measured.bolted_beams import BUILDS, ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
BAR, BOLT = DATA["bar"], DATA["bolt"]
LENGTH, SIDE = BAR["length_mm"], BAR["side_mm"]
HOLES = [k * BAR["hole_spacing_mm"] for k in (-1, 0, 1)]  # along the bar, from its middle
STEEL = {key: DATA["material"][key] for key in ("E_mpa", "nu", "density_g_cm3", "yield_mpa")}


def pad():
    """A plate of 0.3 g where the shaker is glued on, so that the force has a face of its own."""
    return [DATA["driven"]["force_from_left_mm"] - LENGTH / 2, 0, SIDE / 2 + 0.5]


def build(tools, bolted, driven=False):
    """The bar along x around the origin. The faces of the lap joint lie in the plane z = 0."""
    doc = ask(tools, "new_part", name=f"lap joint {next(BUILDS)}")["doc_id"]
    ops = []

    def feature(kind, name, at, params, **more):
        ops.append({"op": "add_feature", "feature": {"type": kind, "name": name, "at": at, "centered": True, "params": params, **more}})

    if not bolted:
        feature("box", "Bar", [0, 0, 0], {"length": LENGTH, "width": SIDE, "height": SIDE})
        if driven:
            feature("cylinder", "Pad", [*pad()[:2], SIDE / 2], {"radius": 5, "height": 1}, mode="add")
    lap = LENGTH - 2 * BAR["shoulder_mm"]
    half = BAR["shoulder_mm"] + lap - BAR["end_gap_mm"]
    for side, name in ((-1, "Left"), (1, "Right")) if bolted else ():  # the left tongue lies below, the right one above
        feature("box", name, [side * (LENGTH - half) / 2, 0, 0], {"length": half, "width": SIDE, "height": SIDE}, merge=False)
        cut = lap + 5
        feature("box", name + " step", [side * (lap / 2 - cut / 2), 0, -side * SIDE / 2], {"length": cut, "width": SIDE + 2, "height": SIDE}, mode="cut")
        for number, x in enumerate(HOLES):
            feature("cylinder", f"{name} hole {number}", [x, 0, side * SIDE / 4], {"radius": BAR["hole_diameter_mm"] / 2, "height": SIDE / 2}, mode="cut")
        if driven and side < 0:
            feature("cylinder", "Pad", [*pad()[:2], SIDE / 2], {"radius": 5, "height": 1}, mode="add")
    ask(tools, "add_features", doc_id=doc, ops=ops)
    return doc


def wall(x, side):
    return {"of": "face", "surf": "cylinder", "near": [x, 0, side * SIDE / 4], "count": 1}


def one_piece(tools, size=5.0):
    """The six measured frequencies. The bar bends alike both ways, so each bending comes twice."""
    found = ask(tools, "run_fea_modal", doc_id=build(tools, False), fixtures=[], material=STEEL, n_modes=11, mesh_size_mm=size)["elastic_freqs_hz"]
    return [found[i] for i in (0, 2, 4, 6, 7, 9)]


def hardware():
    """The bolts and what they weigh."""
    return {"bolts": [{"face": wall(x, 1), "size": "5/16-18", "preload_n": BOLT["preload_n"], "grade": "8.8"} for x in HOLES],
            "masses": [{"face": wall(x, side), "mass_g": BOLT["hardware_g"] / 2, "at": [x, 0, side * (SIDE / 2 + 3)]} for x in HOLES for side in (-1, 1)]}


def driven(tools, bolted, sweep, damping, size=5.0):
    """The bar hung free, with 1 N that swings at the pad, and what an accelerometer reads at the far end and at the near one."""
    face = {"of": "face", "surf": "plane", "near": pad(), "count": 1}
    return ask(tools, "run_fea_frequency_response", doc_id=build(tools, bolted, True), fixtures=[], material=STEEL, mesh_size_mm=size,
               force=[{"face": face, "force": [0, 0, 1]}], sweep_hz=sweep, damping_levels=damping,
               response_at=[[LENGTH / 2, 0, SIDE / 2], [-LENGTH / 2, 0, SIDE / 2]], **(hardware() if bolted else {}))


def levels(tools, first_hz, size=5.0):
    """The far end in g for each newton: at the three resonances, and beside the first one of `first_hz`."""
    given = DATA["driven"]
    beside = [first_hz * place["share_of_first"] for place in given["beside_first"]]
    out = driven(tools, True, [*beside, 1300.0], given["damping"], size)["harmonic"]
    read = dict(zip(out["sweep_hz"], out["at"][0]["accel_g"], strict=True))
    peaks = [max(g for hz, g in read.items() if abs(hz / row["measured"] - 1) < 0.04) for row in DATA["bolted_modes"]]
    return peaks, [read[hz] for hz in beside]


def bolted(tools, size=5.0):
    """The three bendings that open the joint: with the bolts, and with the faces joined all over. Every other mode bends sideways."""
    out = ask(tools, "run_fea_modal", doc_id=build(tools, True), fixtures=[], material=STEEL, n_modes=8, mesh_size_mm=size, **hardware())
    joined = [hz for hz in out["joint"]["joined_hz"] if hz]
    return out["elastic_freqs_hz"][:6:2], joined[:6:2]


def show(title, rows, columns):
    print(f"\n{title}\n  {'mode':20}{'measured':>9}" + "".join(f"{label:>28}" for label, _ in columns))
    for i, row in enumerate(rows):
        print(f"  {row['mode']:20}{row['measured']:9.1f}" + "".join(f"{hz[i]:17.1f} ({100 * (hz[i] / row['measured'] - 1):+.1f} %)" for _, hz in columns))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", type=float, default=5.0, help="size of the elements in mm")
    size = parser.parse_args().size
    tools = register()
    print(DATA["source"], DATA["url"], DATA["one_piece_source"], DATA["one_piece_url"], sep="\n")
    show("In one piece", DATA["one_piece_modes"], [("Chudware", one_piece(tools, size))])
    pressed, joined = bolted(tools, size)
    show("With the bolted lap joint", DATA["bolted_modes"], [
        ("bolts", pressed), ("faces joined all over", joined), ("authors: joined all over", [row["authors_joined"] for row in DATA["bolted_modes"]])])
    peaks, beside = levels(tools, pressed[0], size)
    given = DATA["driven"]
    print(f"\nAcceleration of the far end, in g for each newton\n  {'place':40}{'measured':>9}{'Chudware':>10}")
    for row, measured, ours in zip(DATA["bolted_modes"], given["resonance_g_per_n"], peaks, strict=True):
        print(f"  {row['mode'] + ', resonance':40}{measured:9.2f}{ours:10.2f}")
    for place, ours in zip(given["beside_first"], beside, strict=True):
        print(f"  {'at ' + format(place['share_of_first'], '.3f') + ' times the first resonance':40}{place['g_per_n']:9.2f}{ours:10.2f}")


if __name__ == "__main__":
    main()
