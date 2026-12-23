"""UNFINISHED study: why the drag of a wing reads high on the automatic mesh.

    python -m benchmarks.openfoam.wing_drag wing coarse|medium|fine 4.2
    python -m benchmarks.openfoam.wing_drag section none|nose|tail
    ... --dry       write the case and stop, without OpenFOAM

``wing`` is a square-ended NACA 0012 of aspect ratio 6 at chord Reynolds number 3.23e6; the test
was NACA Report 460 (drag about 0.0135 to 0.014 and lift 0.305 at 4.2 degrees, read off the graph).
``section`` is the middle of that wing at 0 degrees on the medium preset, between slip walls that
cut through it: the same mesh lines, cell sizes, layers and blockage, but no tips. ``nose`` and
``tail`` refine the mesh round that end alone by one more level.

NOT YET RUN: ``section`` with slip walls. A first try kept the free-stream condition of the outer
walls on the two that cut the wing; it drained the suction next to them and its drag is worthless.
Check that the pressure is even across the width before using a result.

References for drag that is turbulent from the nose at this Reynolds number, at 0 degrees:
  * NASA's CFL3D with the same turbulence model, 0.00809 at 6e6 (naca0012.py), times the ratio of
    flat-plate friction (Prandtl-Schlichting) at the two Reynolds numbers: 0.0090.
  * Flat-plate friction times Hoerner's 1 + 2 t + 60 t^4: 0.0091. A formula, not a measurement.
"""

from __future__ import annotations

import json
import math
import re
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
import trimesh

from services.sim import foam_case as fc
from services.sim import openfoam as of
from services.sim.foam_runner import get_runner

CHORD, SPAN, THICK = 0.1, 0.6, 0.12
SPEED, NU, RHO = 150.0, 4.644e-6, 1.225         # chord Reynolds number 3.23e6
ENDS = {"nose": (-0.05, 0.10), "tail": (0.90, 1.05)}    # chord stations of the refined boxes


def wing() -> trimesh.Trimesh:
    """The wing in mm, chord along x and span along y."""
    x = 0.5 * (1 - np.cos(np.linspace(0, math.pi, 121)))
    y = 5 * THICK * (.2969 * np.sqrt(x) - .1260 * x - .3516 * x ** 2 + .2843 * x ** 3
                     - .1036 * x ** 4)
    ring = np.r_[np.c_[x, y], np.c_[x, -y][1:-1][::-1]] * CHORD * 1e3
    ends = [np.c_[ring[:, 0], np.full(len(ring), s * SPAN * 500), ring[:, 1]] for s in (-1, 1)]
    return trimesh.convex.convex_hull(np.vstack(ends))


def _replace(path: Path, pattern: str, new: str) -> None:
    text, count = re.subn(pattern, new, path.read_text(encoding="ascii"))
    if count != 1:
        raise RuntimeError(f"{path.name}: {count} matches for {pattern!r}")
    path.write_text(text, encoding="ascii")


def build(case: Path, preset: str, aoa: float):
    stl = case.parent / "wing.stl"
    wing().export(str(stl))
    return fc.build_case(str(case), str(stl), speed_mps=SPEED, preset=preset, aoa_deg=aoa,
                         ref_area_mm2=CHORD * SPAN * 1e6, n_proc=of.default_ranks(),
                         fluid={"density_kgm3": RHO, "kinematic_visc_m2s": NU})


def cut_to_section(case: Path, info, refine: str) -> dict:
    """Narrow the box to two background cells of the wing's middle, and make it taller by whole
    cells until the blockage is that of the wing. Returns what was built."""
    plan = info.mesh
    lo, hi = np.array(plan.box_min), np.array(plan.box_max)
    cells = np.array(plan.cells)
    h = (hi - lo) / cells
    lo[1] += (round(-lo[1] / h[1]) - 1) * h[1]
    hi[1] = lo[1] + 2 * h[1]
    if max(-lo[1], hi[1]) > 0.48 * SPAN:
        raise RuntimeError("the section reaches the tips")
    thick = CHORD * THICK
    more = round((thick / plan.blockage / h[2] - cells[2]) / 2)
    lo[2], hi[2] = lo[2] - more * h[2], hi[2] + more * h[2]
    cells = (int(cells[0]), 2, int(cells[2] + 2 * more))
    fc._write_blockmesh(case, lo, hi, *cells)
    # The outer walls hold the free stream; the two through the wing must be slip walls.
    _replace(case / "system/blockMeshDict", r" +\(0 1 5 4\)\n +\(3 7 6 2\)\n", "")
    _replace(case / "system/blockMeshDict", r"    sides\n",
             "    ends\n    {\n        type patch;\n"
             "        faces ( (0 1 5 4) (3 7 6 2) );\n    }\n    sides\n")
    for field in (case / "0").iterdir():
        _replace(field, r"boundaryField\s*\{", "boundaryField\n{\n    ends { type slip; }")
    snappy = case / "system/snappyHexMeshDict"
    seed = lo + np.array([0.0137, 0.4871, 0.5217]) * (hi - lo)
    _replace(snappy, r"locationInMesh \([^)]*\)",
             "locationInMesh (" + " ".join(f"{v:.10g}" for v in seed) + ")")
    if refine != "none":
        a, b = (CHORD * s for s in ENDS[refine])
        _replace(snappy, r"    wake\n    \{",
                 f"    extra {{ type searchableBox; min ({a:.6g} -1 {-thick:.6g}); "
                 f"max ({b:.6g} 1 {thick:.6g}); }}\n    wake\n    {{")
        _replace(snappy, r"        wake \{ mode", "        extra { mode inside; levels "
                 f"((1 {plan.level_max + 1})); }}\n        wake {{ mode")
    return {"width_m": hi[1] - lo[1], "height_m": hi[2] - lo[2],
            "blockage": thick / (hi[2] - lo[2]), "wing_blockage": plan.blockage}


def main(kind: str, what: str, aoa: float, dry: bool) -> None:
    start = time.time()
    case = Path(tempfile.mkdtemp(prefix="wing_drag_")) / "case"
    preset, refine = (what, "none") if kind == "wing" else ("medium", what)
    info = build(case, preset, aoa)
    out = {"kind": kind, "what": what, "aoa": aoa, "case": str(case),
           "edge_mm": 1e3 * info.mesh.h_surf / 2 ** (info.mesh.level_max - info.mesh.level)}
    width = SPAN
    if kind == "section":
        out.update(cut_to_section(case, info, refine))
        width = out["width_m"]
        info.ref_area_mm2 = CHORD * width * 1e6     # what the run judges "settled" on
    if not dry:
        run = of._mesh_and_solve(get_runner(), info, lambda *a, **k: None, 0, 100, kind)
        rows = [[float(v) for v in re.sub(r"[()]", " ", line).split()]
                for line in next(case.glob("postProcessing/forces/*/force.dat")).open()
                if not line.startswith("#")]
        force = np.mean(rows[-100:], axis=0) / (0.5 * RHO * SPEED ** 2 * CHORD * width)
        out.update(cd=force[1], cd_pressure=force[4], cd_friction=force[7], cl=force[3],
                   seconds=time.time() - start,
                   **{k: run[k] for k in ("cells", "layer_coverage", "residual", "steady")})
    print(json.dumps(out, default=float), flush=True)


if __name__ == "__main__":
    words = [w for w in sys.argv[1:] if w != "--dry"]
    if len(words) < 2 or words[0] not in ("wing", "section") or \
            words[1] not in (fc._PRESETS if words[0] == "wing" else ("none", *ENDS)):
        sys.exit(__doc__)
    main(words[0], words[1], float(words[2]) if words[0] == "wing" and len(words) > 2 else 0.0,
         "--dry" in sys.argv)
