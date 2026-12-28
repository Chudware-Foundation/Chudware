"""How an aluminium plate answers random shaking of its frame, measured at its middle, against `run_fea_frequency_response`.

    python -m benchmarks.measured.shaken_plate

A real frame holds the edges less than perfectly, so the plate is solved twice: with rigid edges, and with its modulus
lowered until its middle stands still at the lower of the two frequencies where the real one does. An accelerometer there
does not shift those, because it does not move then. Everything else is compared without further fitting.
The numbers and their source are in shaken_plate.json.
"""
from __future__ import annotations

import itertools
import json
from pathlib import Path

import numpy as np

from benchmarks.measured.bolted_beams import ask, register

DATA = json.loads(Path(__file__).with_suffix(".json").read_text(encoding="utf-8"))
PLATE, MODES = DATA["plate_in"], DATA["modes"]
SIZE = [25.4 * PLATE[side] for side in ("length", "width", "thickness")]
MIDDLE = [SIZE[0] / 2, SIZE[1] / 2, SIZE[2]]
TOP_HZ = DATA["input"]["band_hz"][1]
BUILDS = itertools.count(1)  # a name used before would open that part again


def build(tools):
    doc = ask(tools, "new_part", name=f"shaken plate {next(BUILDS)}")["doc_id"]
    ask(tools, "add_features", doc_id=doc, ops=[{"op": "add_feature", "feature": {
        "type": "box", "name": "Plate", "at": [s / 2 for s in SIZE], "centered": True, "params": dict(zip(("length", "width", "height"), SIZE))}}])
    return doc


def shake(tools, doc, softer=1.0, accelerometer_g=0.0, size=4.0):
    """The answer of the middle to the shaking that was measured, spread evenly over its band."""
    flat = DATA["input"]["g2"] / TOP_HZ
    found = DATA["material"]
    weight = {"masses": [{"face": "+z", "mass_g": accelerometer_g, "at": MIDDLE}]} if accelerometer_g else {}
    return ask(tools, "run_fea_frequency_response", doc_id=doc, fixtures=["-x", "+x", "-y", "+y"], excitation_dir="z",
               sweep_hz=np.arange(100.0, 1600.0, 2.0).tolist(), psd_breakpoints=[[5, flat], [TOP_HZ, flat]],
               damping_levels=[[near * m["hz"], m["damping"]] for m in MODES for near in (0.97, 1.15)], response_at=[MIDDLE], mesh_size_mm=size,
               material={"E_mpa": found["E_mpa"] * softer, "nu": found["nu"], "density_g_cm3": found["density_g_cm3"], "yield_mpa": 240.0},
               **weight)


def still(out):
    """The frequencies where the middle moves least, between resonances that move it."""
    hz, g = np.array(out["harmonic"]["sweep_hz"]), np.array(out["harmonic"]["at"][0]["accel_g"])
    low = np.flatnonzero((g[1:-1] < g[:-2]) & (g[1:-1] < g[2:])) + 1
    return [float(hz[i]) for i in low if g[i] < 0.5]


def heard(out):
    """The modes that move the middle when the frame shakes: their frequencies, and the mean square of each alone, in g^2."""
    hz, g = np.array(out["harmonic"]["sweep_hz"]), np.array(out["harmonic"]["at"][0]["accel_g"])
    high = np.flatnonzero((g[1:-1] > g[:-2]) & (g[1:-1] > g[2:]) & (g[1:-1] > 20)) + 1
    flat = DATA["input"]["g2"] / TOP_HZ
    # A narrow peak of height g over a flat input: pi / 2 times its frequency times twice the damping, times the height squared.
    return [(float(hz[i]), float(np.pi * hz[i] * mode["damping"] * g[i] ** 2 * flat)) for i, mode in zip(high, MODES)]


def compare(tools, size=4.0):
    """The plate with rigid edges, and as soft as its first still frequency says: {"softer", "hz", "still", "power", "overall"}."""
    doc, rows, softer = build(tools), [], 1.0
    for _ in range(2):
        out = shake(tools, doc, softer, size=size)
        quiet = still(out)
        near = [min(quiet, key=lambda f: abs(f / softer**0.5 - at)) for at in (879, 1441)]
        modes = heard(out)
        rows.append({"softer": softer, "hz": [f for f, _ in modes], "power": [p for _, p in modes], "still": near,
                     "overall": out["random"]["at"][0]["grms"] ** 2, "raw": out})
        softer = (DATA["still_hz"]["values"][0] / near[0]) ** 2
    return rows


def main():
    print(DATA["source"], DATA["url"], "", sep="\n")
    rigid, fitted = compare(register())
    soft = f"modulus x {fitted['softer']:.3f}"
    print(f"{'':30}{'measured':>10}{'rigid edges':>20}{soft:>20}")

    def line(name, measured, *ours):
        print(f"{name:30}{measured:10.1f}" + "".join(f"{v:11.1f} ({100 * (v / measured - 1):+5.1f} %)" for v in ours))

    for i, at in enumerate(DATA["still_hz"]["values"]):
        line(f"middle stands still {i + 1}, Hz", at, rigid["still"][i], fitted["still"][i])
    for i, mode in enumerate(MODES):
        line(f"resonance {i + 1}, Hz", mode["hz"], rigid["hz"][i], fitted["hz"][i])
    for i, mode in enumerate(MODES):
        line(f"mean square of mode {i + 1}, g2", mode["power_g2"], rigid["power"][i], fitted["power"][i])
    line("root mean square of all, g", DATA["overall_g2"]["measured"] ** 0.5, rigid["overall"] ** 0.5, fitted["overall"] ** 0.5)


if __name__ == "__main__":
    main()
