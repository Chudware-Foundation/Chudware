"""Run the copper the antenna calculators return through openEMS, a second solver beside ``antennas.py``.

    python benchmarks/electromagnetics/openems_designs.py                 # everything, over an hour
    python benchmarks/electromagnetics/openems_designs.py patch monopole  # one kind or more
    python benchmarks/electromagnetics/openems_designs.py --refine 1.5 patch

The designs are those of ``antennas.py``, on the same bare square boards, so the two solvers can be
compared line by line, and then those in ``REVIEW``. Here the copper has its resistance too.
``array`` drives two to four elements together to measure what the ideal array factor leaves out.
"""
from __future__ import annotations

import argparse
import math
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from benchmarks.electromagnetics.antennas import CASES  # noqa: E402
from services.ecad.antenna import design_antenna, design_geometry, linear_array  # noqa: E402
from services.sim.em import antenna_model  # noqa: E402

C0 = 299_792_458.0
THIRD = 1 / 3
# Chosen in review after the size rules were set: other laminates, grounds and thicknesses.
REVIEW = {
    "patch": ((3.6, 3.5, 0.8), (5.8, 2.2, 1.6), (8.0, 3.5, 1.5), (1.575, 4.4, 3.2)),
    "monopole": ((0.868, 2.2, 0.8, 0, THIRD), (2.45, 2.2, 0.5, 0, THIRD), (3.5, 2.2, 1.6, 0, THIRD),
                 (5.8, 2.2, 0.8, 0, THIRD), (5.8, 2.2, 1.6, 0, THIRD), (5.8, 2.2, 1.6, 0, 0.5),
                 (5.8, 4.4, 1.6, 0, THIRD), (5.8, 4.4, 1.6, 0, 0.25), (2.45, 4.4, 1.6, 0, 0.42),
                 (3.5, 4.4, 0.8, 0, 0.2), (2.45, 4.4, 0.4, 0, 0.5)),
    "ifa": ((5.8, 4.4, 1.6, 0, THIRD, 0), (5.8, 2.2, 1.6, 0, THIRD, 0), (5.8, 2.2, 0.8, 0, THIRD, 0)),
}
ARRAYS = (("patch", 2.45, 4.4, 1.6, 2, 0.0, 0.0), ("patch", 2.45, 4.4, 1.6, 4, 0.0, 0.0),  # .., count, mm, degrees
          ("patch", 2.45, 4.4, 1.6, 4, 0.0, 30.0), ("patch", 2.45, 2.2, 1.6, 4, 74.0, 0.0),
          ("monopole", 2.45, 4.4, 1.6, 2, 0.0, 0.0), ("monopole", 2.45, 4.4, 1.6, 4, 0.0, 30.0))


def array(kind: str, ghz: float, er: float, h: float, count: int, spacing: float, steer: float) -> None:
    """All feeds driven together, against one element alone times the ideal array factor."""
    design = design_antenna(kind, ghz * 1e9, substrate_er=er, substrate_h_mm=h)
    plan = linear_array(design, count, spacing, steer)
    drive = [np.exp(1j * math.radians(p)) for p in plan["phases_deg"]]
    alone = antenna_model.simulate(design, design_geometry(design, None, (0.0, 0.0)))
    whole = antenna_model.simulate(design, design_geometry(design, plan, (0.0, 0.0)), drive=drive)
    one, field = alone["field"], whole["field"]
    theta, phi = np.radians(one["theta_deg"])[:, None], np.radians(one["phi_deg"])[None, :]
    along = 2 * math.pi * plan["spacing_mm"] / plan["wavelength_mm"] * np.sin(theta) * np.cos(phi)
    factor = abs(sum(w * np.exp(1j * i * along) for i, w in enumerate(drive))) ** 2
    ideal = one["intensity"] * factor
    peak = np.unravel_index(int(ideal.argmax()), ideal.shape)
    sphere = ((ideal.mean(1) * np.sin(theta[:, 0])).sum()) * 2 * math.pi * (theta[1, 0] - theta[0, 0])
    f0 = ghz * 1e9

    def reflected(run) -> list:
        return [float(np.interp(f0, run["freq_hz"], 20 * np.log10(abs(b / a)))) for a, b, _, _ in run["ports"].values()]

    def signed(t, p) -> float:
        return t * (1 if math.cos(math.radians(p)) >= 0 else -1)
    print(f"{kind} x{count} er {er} at {plan['spacing_mm']:.0f} mm, steered {steer:.0f} deg: directivity {field['directivity_dbi']:.2f} dBi "
          f"against {10 * math.log10(4 * math.pi * ideal.max() / sphere):.2f} from element times array factor; beam at theta "
          f"{signed(field['peak_theta_deg'], field['peak_phi_deg']):.0f} phi {field['peak_phi_deg']:.0f} against "
          f"{signed(math.degrees(theta[peak[0], 0]), one['phi_deg'][peak[1]]):.0f} phi {one['phi_deg'][peak[1]]:.0f}; S11 at the target alone "
          f"{reflected(alone)[0]:.1f} dB, active " + " ".join(f"{v:.1f}" for v in reflected(whole))
          + f" dB; {whole['cells'] / 1e6:.2f}M cells, {whole['seconds']:.0f} s", flush=True)


def single(kind: str, case: tuple, refine: float) -> None:
    ghz, er, h = case[:3]
    ground = case[4] if len(case) > 4 else 0.0
    options = {"meander_turns": case[5]} if kind == "ifa" else {}
    design = design_antenna(kind, ghz * 1e9, substrate_er=er, substrate_h_mm=h, **options)
    side = ground * C0 / ghz / 1e6
    out = antenna_model.simulate(design, design_geometry(design, None, (0.0, 0.0)), refine=refine,
                                 ground_mm=(side, side) if ground else None)
    a, b, _, _ = out["ports"]["port1"]
    db = 20 * np.log10(abs(b / a))
    f0 = ghz * 1e9
    found = antenna_model.band(out["freq_hz"], db, f0)
    width = 100 * (found["band_hz"][1] - found["band_hz"][0]) / f0 if found["band_hz"] else 0.0
    print(f"{kind:8} {ghz:5} GHz er {er:4} h {h:4} ground {ground:.2f} {str(options or ''):20} tuned "
          f"{100 * (found['f_res_hz'] / f0 - 1):+6.1f} %  S11 {found['s11_min_db']:6.1f} dB, at target "
          f"{np.interp(f0, out['freq_hz'], db):6.1f} dB, -10 dB band {width:4.1f} %, {out['field']['directivity_dbi']:5.2f} dBi, "
          f"efficiency {out['efficiency']:.3f}, box/sphere {out['field']['radiated_w'] / out['field']['sphere_w']:.3f}, "
          f"{out['cells'] / 1e6:.2f}M cells, {out['seconds']:.0f} s{'' if out['settled'] else ' NOT SETTLED'}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("kinds", nargs="*", default=[*CASES, "array"])
    parser.add_argument("--refine", type=float, default=1.0)
    args = parser.parse_args()
    for kind in args.kinds:
        if kind == "array":
            for case in ARRAYS:
                array(*case)
            continue
        for case in (*CASES[kind], *REVIEW[kind]):
            single(kind, case, args.refine)


if __name__ == "__main__":
    main()
