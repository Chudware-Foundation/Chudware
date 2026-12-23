"""Skin friction of a flat plate at zero incidence with the shipping OpenFOAM set-up.

A 2-D grid replaces snappyHexMesh, so what is tested is the rest of the wind tunnel: free-stream
turbulence, k-omega SST, the all-y+ wall treatment, the schemes and the far-field conditions.
The references are the Blasius solution (laminar) and Schlichting's friction line for a fully
turbulent plate, 0.455 / log10(Re)^2.58.

    python -m benchmarks.openfoam.flat_plate              # the whole table, a few minutes
    python -m benchmarks.openfoam.flat_plate 1e4 1        # one Reynolds number and wall y+
"""

from __future__ import annotations

import math
import re
import shutil
import sys
import tempfile
from pathlib import Path

from services.sim import foam_case as fc
from services.sim.foam_runner import get_runner


def blasius(re_l: float) -> float:
    return 1.328 / math.sqrt(re_l)


def schlichting(re_l: float) -> float:
    return 0.455 / math.log10(re_l) ** 2.58


def write_plate(case: Path, re_l: float, y_plus: float, iters: int = 3000) -> None:
    """Plate of unit length in a unit stream; symmetry ahead of it, open faces elsewhere."""
    nu = 1.0 / re_l
    y1 = 2.0 * y_plus * nu / fc.friction_velocity(1.0, 1.0, nu)
    ny = max(8, math.ceil(math.log(1.0 + (0.2 / y1)) / math.log(1.2)))
    grade = 1.2 ** (ny - 1)
    points = "".join(f"({x} {y} {z}) " for z in (0, 0.1) for y in (0, 1) for x in (-1, 0, 1))
    fc._w(case / "system" / "blockMeshDict", fc._header("dictionary", "blockMeshDict", "system") + (
        f"scale 1;\nvertices ({points});\nblocks\n(\n"
        f"hex (0 1 4 3 6 7 10 9) (40 {ny} 1) simpleGrading (0.004 {grade:.8g} 1)\n"
        f"hex (1 2 5 4 7 8 11 10) (100 {ny} 1) simpleGrading (40 {grade:.8g} 1)\n);\n"
        "edges ();\nboundary\n(\n"
        "inlet { type patch; faces ((0 6 9 3)); }\n"
        "outlet { type patch; faces ((2 5 11 8)); }\n"
        "sides { type patch; faces ((3 9 10 4) (4 10 11 5)); }\n"
        "sym { type symmetryPlane; faces ((0 1 7 6)); }\n"
        "part { type wall; faces ((1 2 8 7)); }\n"
        "fb { type empty; faces ((0 3 4 1) (1 4 5 2) (6 7 10 9) (7 8 11 10)); }\n);\n"))
    k0 = 1.5 * fc._TURB_INTENSITY ** 2
    fc._write_fields(case, 1.0, k0, k0 / (fc._NUT_RATIO * nu))
    extra = "    sym { type symmetryPlane; }\n    fb { type empty; }\n"
    for field in (case / "0").iterdir():
        field.write_text(field.read_text().replace(fc._PROC, extra + fc._PROC))
    fc._write_transport(case, nu)
    fc._write_turbulence(case)
    fc._write_fv_schemes(case)
    fc._write_fv_solution(case)
    fc._write_control_dict(case, "simpleFoam", iters, fc._force_functions(
        "part", "        rho rhoInf; rhoInf 1;\n", 0.0, 1.0, 0.1, 1.0))


def friction(re_l: float, y_plus: float) -> float:
    """Mean friction coefficient of one side of the plate."""
    case = Path(tempfile.mkdtemp(prefix="chudware_plate_"))
    history: list = []

    def on_line(line: str) -> None:
        if m := re.match(r"\s*Cd:\s+(\S+)", line):
            history.append(float(m.group(1)))

    try:
        write_plate(case, re_l, y_plus)
        runner = get_runner()
        runner.run(str(case), "blockMesh")
        runner.run(str(case), "simpleFoam", on_line=on_line)
    finally:
        shutil.rmtree(case, ignore_errors=True)
    if abs(history[-1] / history[-20] - 1.0) > 1e-3:
        raise RuntimeError(f"plate friction still moving: {history[-20]} -> {history[-1]}")
    return history[-1]


def main() -> None:
    cases = ([tuple(map(float, sys.argv[1:3]))] if len(sys.argv) > 2 else
             [(1e4, 1), (1e5, 1), (1e5, 5), (1e6, 1), (1e6, 5), (1e6, 40),
              (1e7, 5), (1e7, 40), (1e7, 100)])
    print(f"{'Re':>8} {'y+':>5} {'Cf':>9} {'laminar':>9} {'turbulent':>9}  Cf/lam  Cf/turb")
    for re_l, y_plus in cases:
        cf = friction(re_l, y_plus)
        lam, turb = blasius(re_l), schlichting(re_l)
        print(f"{re_l:8.0e} {y_plus:5.0f} {cf:9.6f} {lam:9.6f} {turb:9.6f} "
              f"{cf / lam:7.3f} {cf / turb:8.3f}", flush=True)


if __name__ == "__main__":
    main()
