"""Does an OpenFOAM build compute viscous flow correctly?  Exact-solution check of the build.

A miscompiled OpenFOAM runs, converges and reports nothing unusual while its flow is wrong: both
conda-forge 2412 builds leave one component of the transposed velocity gradient unswapped, so a
laminar channel carries 44 % too little flow when its walls face z and the right amount when they
face y.  Every solver built on the turbulence library adds that stress term, so wind tunnel, pipe
and heat-transfer results are all affected.  Public reports of the build and of the source defect
behind it:

* https://github.com/conda-forge/openfoam-feedstock/issues/8
* https://gitlab.com/openfoam/core/openfoam/-/issues/3166

:func:`check_build` solves plane Poiseuille flow, whose mean speed is exact, for all six
combinations of flow direction and wall direction: each one exercises a different off-diagonal
component of the gradient.  The six channels are separate blocks of one small mesh, so each
solver runs once, in about a second.  ``simpleFoam`` covers the incompressible library and
``buoyantSimpleFoam`` the compressible one used for heat transfer.
"""

from __future__ import annotations

import re
import shutil
import tempfile
from pathlib import Path
from typing import Callable, Dict, List, Tuple

from services.sim.foam_case import _header, _w
from services.sim.foam_runner import FoamError

# Channel of height 1 m, unit density, driven by dp = 0.12 Pa over 1 m at mu = 0.01 Pa.s:
# mean speed = dp h^2 / (12 mu L) = 1 m/s.
_CELLS = 16                       # across the channel
_MU = 0.01
_DP = 0.12
# The second-order scheme on _CELLS cells itself gives 1 + 2/n^2.
EXACT_MEAN = 1.0 + 2.0 / _CELLS ** 2
TOLERANCE = 0.01
CASES: List[Tuple[int, int]] = [(f, w) for f in range(3) for w in range(3) if f != w]
_AXES = "xyz"
_ALONG, _DEPTH = 4, 2             # cells along the flow and in the idle direction


def _block_mesh() -> str:
    verts, blocks = [], []
    faces: Dict[str, List[str]] = {"inlet": [], "outlet": [], "walls": [], "sides": []}
    for n, (flow, wall) in enumerate(CASES):
        base = 8 * n
        for k in (0, 1):
            for j, i in ((0, 0), (0, 1), (1, 1), (1, 0)):
                verts.append(f"({i + 2 * n} {j} {k})")
        count = [_DEPTH] * 3
        count[flow], count[wall] = _ALONG, _CELLS
        blocks.append("hex (" + " ".join(str(base + v) for v in range(8)) + ") "
                      f"({count[0]} {count[1]} {count[2]}) simpleGrading (1 1 1)")
        ends = [((0, 4, 7, 3), (1, 2, 6, 5)), ((0, 1, 5, 4), (3, 7, 6, 2)),
                ((0, 3, 2, 1), (4, 5, 6, 7))]
        for axis in range(3):
            names = (("inlet", "outlet") if axis == flow else
                     ("walls", "walls") if axis == wall else ("sides", "sides"))
            for name, quad in zip(names, ends[axis]):
                faces[name].append("(" + " ".join(str(base + v) for v in quad) + ")")
    kinds = {"inlet": "patch", "outlet": "patch", "walls": "wall", "sides": "patch"}
    patches = "\n".join(f"{name} {{ type {kinds[name]}; faces ({' '.join(quads)}); }}"
                        for name, quads in faces.items())
    return (_header("dictionary", "blockMeshDict", "system") + "convertToMeters 1;\n"
            f"vertices ({' '.join(verts)});\nblocks ({' '.join(blocks)});\nedges ();\n"
            f"boundary\n(\n{patches}\n);\n")


def _field(cls: str, name: str, dims: str, value: str, **patches: str) -> str:
    body = "\n".join(f"    {p} {{ {bc} }}" for p, bc in patches.items())
    return (_header(cls, name, "0") + f"dimensions {dims};\ninternalField uniform {value};\n"
            f"boundaryField\n{{\n{body}\n}}\n")


def _write_case(case: Path, app: str) -> None:
    heat = app == "buoyantSimpleFoam"
    pressure = "p_rgh" if heat else "p"
    fixed = {"inlet": f"type fixedValue; value uniform {_DP};",
             "outlet": "type fixedValue; value uniform 0;",
             "walls": "type zeroGradient;", "sides": "type zeroGradient;"}
    open_, calc = "type zeroGradient;", "type calculated; value uniform 0;"
    kin, dyn = "[0 2 -2 0 0 0 0]", "[1 -1 -2 0 0 0 0]"
    _w(case / "system" / "blockMeshDict", _block_mesh())
    _w(case / "0" / "U", _field("volVectorField", "U", "[0 1 -1 0 0 0 0]", "(0 0 0)",
                                inlet=open_, outlet=open_, walls="type noSlip;",
                                sides="type slip;"))
    _w(case / "0" / pressure,
       _field("volScalarField", pressure, dyn if heat else kin, "0", **fixed))
    _w(case / "constant" / "turbulenceProperties",
       _header("dictionary", "turbulenceProperties", "constant") + "simulationType laminar;\n")
    if heat:
        _w(case / "0" / "p", _field("volScalarField", "p", dyn, "0", inlet=calc, outlet=calc,
                                    walls=calc, sides=calc))
        _w(case / "0" / "T", _field("volScalarField", "T", "[0 0 0 1 0 0 0]", "300", inlet=open_,
                                    outlet=open_, walls="type fixedValue; value uniform 300;",
                                    sides=open_))
        _w(case / "constant" / "g", _header("uniformDimensionedVectorField", "g", "constant") +
           "dimensions [0 1 -2 0 0 0 0];\nvalue (0 0 0);\n")
        _w(case / "constant" / "thermophysicalProperties",
           _header("dictionary", "thermophysicalProperties", "constant") +
           "thermoType { type heRhoThermo; mixture pureMixture; transport const; thermo hConst; "
           "equationOfState rhoConst; specie specie; energy sensibleEnthalpy; }\n"
           "mixture { specie { molWeight 28.96; } equationOfState { rho 1; } "
           f"thermodynamics {{ Cp 1000; Hf 0; }} transport {{ mu {_MU}; Pr 0.7; }} }}\n")
    else:
        _w(case / "constant" / "transportProperties",
           _header("dictionary", "transportProperties", "constant") +
           f"transportModel Newtonian;\nnu {_MU};\n")
    _w(case / "system" / "controlDict", _header("dictionary", "controlDict", "system") +
       f"application {app};\nstartFrom startTime;\nstartTime 0;\nstopAt endTime;\nendTime 3000;\n"
       "deltaT 1;\nwriteControl timeStep;\nwriteInterval 3000;\nwriteFormat ascii;\n"
       "writePrecision 8;\n")
    _w(case / "system" / "fvSchemes", _header("dictionary", "fvSchemes", "system") +
       "ddtSchemes { default steadyState; }\ngradSchemes { default Gauss linear; }\n"
       "divSchemes { default bounded Gauss linear; "
       "div((nuEff*dev2(T(grad(U))))) Gauss linear; "
       "div(((rho*nuEff)*dev2(T(grad(U))))) Gauss linear; }\n"
       "laplacianSchemes { default Gauss linear corrected; }\n"
       "interpolationSchemes { default linear; }\nsnGradSchemes { default corrected; }\n")
    _w(case / "system" / "fvSolution", _header("dictionary", "fvSolution", "system") +
       'solvers\n{\n    "(p|p_rgh)" { solver PCG; preconditioner DIC; tolerance 1e-12; '
       'relTol 0.01; }\n    "(U|h)" { solver PBiCGStab; preconditioner DILU; tolerance 1e-12; '
       'relTol 0.01; }\n}\n'
       "SIMPLE\n{\n    nNonOrthogonalCorrectors 0;\n"
       f"    residualControl {{ {pressure} 1e-6; U 1e-6; }}\n}}\n"
       'relaxationFactors { fields { "(p|p_rgh)" 0.3; } equations { "(U|h)" 0.7; } }\n')


def _mean_speeds(case: Path) -> List[float]:
    times = [d for d in case.iterdir() if d.name.isdigit() and d.name != "0"]
    if not times:
        raise ValueError("the solver wrote no result")
    text = (max(times, key=lambda d: int(d.name)) / "U").read_text(encoding="ascii")
    found = re.search(r"internalField\s+nonuniform\s+List<vector>\s*\d+\s*\((.*?)\n\)", text, re.S)
    if not found:
        raise ValueError("the solver wrote no velocity field")
    rows = [[float(v) for v in row.split()] for row in re.findall(r"\(([^()]*)\)", found.group(1))]
    size = _CELLS * _ALONG * _DEPTH
    if len(rows) != size * len(CASES):
        raise ValueError(f"expected {size * len(CASES)} cells, read {len(rows)}")
    return [sum(row[flow] for row in rows[n * size:(n + 1) * size]) / size
            for n, (flow, _wall) in enumerate(CASES)]


def measure_build(run: Callable[..., None], app: str = "simpleFoam") -> Dict[str, float]:
    """Mean speed of each channel by name, e.g. ``"flow x, walls z"``; EXACT_MEAN is right."""
    case = Path(tempfile.mkdtemp(prefix="chudware_foam_check_"))
    try:
        _write_case(case, app)
        run(str(case), "blockMesh", [])
        run(str(case), app, [])
        try:
            means = _mean_speeds(case)
        except (OSError, ValueError) as exc:
            raise FoamError(app, -1, f"build check: {exc}") from exc
        return {f"flow {_AXES[f]}, walls {_AXES[w]}": m for (f, w), m in zip(CASES, means)}
    finally:
        shutil.rmtree(case, ignore_errors=True)


def check_build(run: Callable[..., None]) -> None:
    """Raise :class:`FoamError` when this OpenFOAM gets laminar channel flow wrong.

    ``run`` is a runner's ``run(case_dir, app, args, on_line=...)``.
    """
    for app in ("simpleFoam", "buoyantSimpleFoam"):
        means = measure_build(run, app)
        # "not within" so that a NaN fails too.
        wrong = {k: v for k, v in means.items()
                 if not abs(v / EXACT_MEAN - 1.0) <= TOLERANCE}
        if wrong:
            detail = "; ".join(f"{k}: {v:.4f} m/s" for k, v in wrong.items())
            raise FoamError(
                app, -1,
                "this OpenFOAM build computes viscous flow incorrectly. Laminar channel flow has "
                f"an exact mean speed of {EXACT_MEAN:.4f} m/s on this grid; {app} gave {detail}. "
                "Its results cannot be used; install the openfoam.com v2412 build instead.")
