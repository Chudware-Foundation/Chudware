"""Which part of the original set-up made the cube's drag wrong, and by how much.

The free-air drag of a face-on cube at Re 1e4 was reported 60 % high. This runs the original
"coarse" set-up, the original with one part replaced by today's, today's, and today's with one
part put back, and prints the drag of each. Reference: 1.05 for a face-on cube (Hoerner,
Fluid-Dynamic Drag, 1965, section 3) and 0.417 for a smooth sphere (Clift and Gauvin's fit).

    python -m benchmarks.openfoam.ablation cube
    python -m benchmarks.openfoam.ablation sphere box layers turbulence
"""

from __future__ import annotations

import dataclasses
import math
import shutil
import sys
import tempfile
import time
from pathlib import Path

import numpy as np
import trimesh

from services.sim import foam_case as fc
from services.sim import openfoam as of
from services.sim.foam_runner import FoamError, get_runner

SIZE, SPEED, NU = 0.1, 1.5, 1.5e-5
REFERENCE = {"cube": 1.05, "sphere": 0.417}
PARTS = {
    "box": "box of 1 body length to the sides and 3 behind (cube: 11 % blockage)",
    "sides": "slip side walls, fixed inlet and outlet",
    "surface": "4x7 to 7x14 cells per face, no refinement around the body or its wake",
    "layers": "one prism layer, high-Re wall function",
    "turbulence": "5 % turbulence with a length scale of 0.07 body lengths",
    "schemes": "first-order upwind for k and omega",
    "stopping": "stop at residual 1e-4 and report the last iteration",
}


def _sub(path: Path, *pairs) -> None:
    text = path.read_text()
    for old, new in pairs:
        if old not in text:
            raise RuntimeError(f"{path.name}: {old!r} is gone; update this script")
        text = text.replace(old, new)
    path.write_text(text)


class _History(of.History):
    """Keeps the last run's series, and never ends a run early when ``endless``."""
    endless = False
    latest: "_History"

    def __init__(self, thermal: bool = False) -> None:
        super().__init__(thermal)
        _History.latest = self

    def settled(self) -> bool:
        return not self.endless and super().settled()


def _plan(body, frontal, old) -> fc.MeshPlan:
    pads = (fc._LATERAL_PAD, fc._UPSTREAM_PAD, fc._DOWNSTREAM_PAD)
    try:
        if "box" in old:                     # planner minimum: one length to the sides and front
            fc._LATERAL_PAD = fc._UPSTREAM_PAD = 0.0
            fc._DOWNSTREAM_PAD = 3.0 * SIZE / math.sqrt(frontal * 1e-6)
        plan = fc.plan_mesh(body, frontal, SPEED, NU, "coarse")
    finally:
        fc._LATERAL_PAD, fc._UPSTREAM_PAD, fc._DOWNSTREAM_PAD = pads
    if "surface" in old:
        h0 = 5 * SIZE / 18
        size = plan.box_max - plan.box_min
        plan = dataclasses.replace(
            plan, cells=tuple(int(c) for c in np.maximum(4, np.round(size / h0))),
            level=1, level_max=2, h_surf=h0 / 2, distances=(), wake=(*plan.wake[:2], 0))
        first = 2 * NU / fc.friction_velocity(SPEED, SIZE, NU)
        plan.layers = int(np.clip(1 + round(math.log(fc._LAYER_FINAL * plan.h_surf / first)
                                            / math.log(fc._LAYER_GROWTH)),
                                  fc._MIN_LAYERS, fc._MAX_LAYERS))
    if "layers" in old:
        plan.layers = 1
    return plan


def drag(shape: str, old) -> tuple:
    """(drag coefficient, cells, mean y+, iterations) with the parts in ``old`` put back."""
    body = (trimesh.creation.box(extents=[1e3 * SIZE] * 3) if shape == "cube"
            else trimesh.creation.icosphere(subdivisions=5, radius=500 * SIZE))
    root = Path(tempfile.mkdtemp(prefix="chudware_ablation_"))
    try:
        stl = root / "body.stl"
        body.export(stl)
        case = root / "case"
        info = fc.build_case(str(case), str(stl), speed_mps=SPEED)
        plan = _plan(body, info.frontal_area_mm2, old)
        fc._write_blockmesh(case, plan.box_min, plan.box_max, *plan.cells)
        fc._write_snappy(case, plan)
        k = 1.5 * (fc._TURB_INTENSITY * SPEED) ** 2
        omega = k / (fc._NUT_RATIO * NU)
        if "turbulence" in old:
            k = 1.5 * (0.05 * SPEED) ** 2
            omega = math.sqrt(k) / (0.09 ** 0.25 * 0.07 * SIZE)
        fc._write_fields(case, SPEED, k, omega)
        if "surface" in old:
            _sub(case / "system/meshQualityDict", ("minVol 1e-30", "minVol 1e-13"),
                 ("minTetQuality -1e30", "minTetQuality 1e-15"),
                 ("minDeterminant 1e-8", "minDeterminant 0.001"))
        if "layers" in old:
            _sub(case / "system/snappyHexMeshDict",
                 (f"expansionRatio {fc._LAYER_GROWTH}", "expansionRatio 1.2"),
                 (f"finalLayerThickness {fc._LAYER_FINAL}", "finalLayerThickness 0.5"),
                 ("featureAngle 100;", "featureAngle 130;"))
            _sub(case / "0/nut", ("nutUSpaldingWallFunction", "nutkWallFunction"))
        if "sides" in old:
            sides = "    sides {{ type {}; }}\n    part "
            _sub(case / "0/U", ('"(inlet|outlet|sides)" { type freestreamVelocity; freestreamValue',
                                'inlet { type fixedValue; value'),
                 ("    part ", "    outlet { type inletOutlet; inletValue uniform (0 0 0); "
                  "value uniform (0 0 0); }\n" + sides.format("slip")))
            _sub(case / "0/p", ('"(inlet|outlet|sides)" { type freestreamPressure; '
                                'freestreamValue uniform 0;', "outlet { type fixedValue;"),
                 ("    part ", "    inlet { type zeroGradient; }\n" + sides.format("zeroGradient")))
            for name in ("k", "omega"):
                _sub(case / "0" / name, ("(inlet|outlet|sides)", "(inlet|outlet)"),
                     ("    part ", sides.format("zeroGradient")))
        if "schemes" in old:
            _sub(case / "system/fvSchemes",
                 ("div(phi,k)      bounded Gauss limitedLinear 1", "div(phi,k) bounded Gauss upwind"),
                 ("div(phi,omega)  bounded Gauss limitedLinear 1",
                  "div(phi,omega) bounded Gauss upwind"))
        if "stopping" in old:
            _sub(case / "system/fvSolution", ("p 1e-6", "p 1e-4"), ("U 1e-6", "U 1e-4"),
                 ("omega)\" 1e-6", "omega)\" 1e-4"))
            _sub(case / "system/controlDict", (f"endTime         {info.iters}", "endTime 600"),
                 (f"writeInterval   {info.iters}", "writeInterval 600"))
        _History.endless = "stopping" in old
        out = of._mesh_and_solve(get_runner(), info, lambda *a, **k: None, 0, 100, shape)
        series = _History.latest.series["cd"]
        y_plus = out["y_plus"][2] if out["y_plus"] else math.nan
        return series[-1] if "stopping" in old else out["cd"], out["cells"], y_plus, len(series)
    finally:
        shutil.rmtree(root, ignore_errors=True)


def main() -> None:
    shape = sys.argv[1] if len(sys.argv) > 1 else "cube"
    parts = sys.argv[2:] or list(PARTS)
    everything = frozenset(PARTS)
    of.History, of.MAX_DRIFT = _History, math.inf
    runs = ([("original", everything)] + [(f"original, new {p}", everything - {p}) for p in parts]
            + [("today", frozenset())] + [(f"today, old {p}", frozenset({p})) for p in parts])
    print(f"{shape}, Re 1e4, measured {REFERENCE[shape]}")
    print(f"{'set-up':28}     Cd   error   cells     y+  iterations  seconds")
    for label, old in runs:
        start = time.time()
        try:
            cd, cells, y_plus, n = drag(shape, old)
        except FoamError as exc:
            print(f"{label:28} failed: {str(exc).splitlines()[0][:120]}", flush=True)
            continue
        print(f"{label:28} {cd:6.3f} {100 * (cd / REFERENCE[shape] - 1):+6.0f} %"
              f" {cells:7d} {y_plus:6.1f} {n:11d} {time.time() - start:8.0f}", flush=True)


if __name__ == "__main__":
    main()
