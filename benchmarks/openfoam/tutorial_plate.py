"""OpenFOAM's own flat-plate validation case, run as its authors wrote it, then with our set-up.

tutorials/incompressible/simpleFoam/turbulentFlatPlate is the NASA Turbulence Modeling Resource
zero-pressure-gradient plate. Its mesh, fields, schemes and solver controls come from the OpenFOAM
distribution, and nothing in services/sim touches them. That separates "the solver is wrong" from
"our set-up of it is wrong". The second run keeps that mesh and flow, and swaps in the free
stream, wall treatment, schemes and solver controls of services/sim/foam_case.py.

Reference: friction at x = 0.97 from NASA's CFL3D with the same turbulence model, 0.002683
(https://tmbwg.github.io/turbmodels/flatplate_sst.html).

    python -m benchmarks.openfoam.tutorial_plate
"""

from __future__ import annotations

import re
import shutil
import tempfile
from pathlib import Path

import numpy as np

from services.sim import foam_case as fc
from services.sim.foam_runner import get_runner

NASA_CF = 0.002683
U, NU = 69.4, 1.388e-5
#: The case's own "level 3" grid: every fourth line of the finest one, first cell near y+ 1.
COARSEN, GRADING = 4, 9300


def tutorial(case: Path, root: Path) -> None:
    source = root / "tutorials/incompressible/simpleFoam/turbulentFlatPlate/setups.orig"
    for part in ("common", "kOmegaSST"):
        shutil.copytree(source / part, case, dirs_exist_ok=True)
    shutil.copytree(case / "0.orig", case / "0")
    mesh = (case / "system/blockMeshDict.template").read_text().replace("GRADING", str(GRADING))
    for cells in ("( 96 385 1)", "(449 385 1)"):
        nx, ny = (int(v) for v in cells.strip("()").split()[:2])
        mesh = mesh.replace(cells, f"({round(nx / COARSEN)} {round(ny / COARSEN)} 1)")
    (case / "system/blockMeshDict").write_text(mesh)


def ours(case: Path) -> None:
    """Same mesh and flow with this repository's settings."""
    k0 = 1.5 * (fc._TURB_INTENSITY * U) ** 2
    fc._write_fields(case, U, k0, k0 / (fc._NUT_RATIO * NU))
    walls = ("    symmetry { type symmetryPlane; }\n    frontAndBack { type empty; }\n")
    for name in ("U", "p", "k", "omega", "nut"):
        path = case / "0" / name
        path.write_text(path.read_text().replace("(inlet|outlet|sides)", "(inlet|outlet|topWall)")
                        .replace("    part ", "    bottomWall ").replace(fc._PROC, walls))
    fc._write_fv_schemes(case)
    fc._write_fv_solution(case)


def friction(case: Path) -> float:
    """Wall shear at x = 0.97 over the dynamic pressure."""
    last = max((p for p in case.iterdir() if re.fullmatch(r"\d+", p.name)), key=lambda p: int(p.name))

    def wall(name: str) -> np.ndarray:
        text = (last / name).read_text().split("bottomWall")[1]
        body = text.split("(", 1)[1].split("\n)", 1)[0]
        return np.array([[float(v) for v in re.sub(r"[()]", " ", line).split()]
                         for line in body.strip().splitlines()])

    return float(np.interp(0.97, wall("Cx")[:, 0], np.abs(wall("wallShearStress")[:, 0]))
                 / (0.5 * U ** 2))


def main() -> None:
    runner = get_runner()
    where: list = []
    runner.run(tempfile.gettempdir(), "foamEtcFile", ["-list"], on_line=where.append)
    root = next(p.parent for p in map(Path, where)
                if p.name == "etc" and (p.parent / "tutorials").is_dir())
    print(f"NASA CFL3D, same model        Cf(x=0.97) = {NASA_CF:.6f}")
    for label, change in (("OpenFOAM's own case", None), ("same mesh, our settings", ours)):
        case = Path(tempfile.mkdtemp(prefix="chudware_tmr_"))
        try:
            tutorial(case, root)
            if change:
                change(case)
            for app in ("blockMesh", "simpleFoam"):
                runner.run(str(case), app)
            cf = friction(case)
        finally:
            shutil.rmtree(case, ignore_errors=True)
        print(f"{label:29} Cf(x=0.97) = {cf:.6f}  ({100 * (cf / NASA_CF - 1):+.1f} %)", flush=True)


if __name__ == "__main__":
    main()
