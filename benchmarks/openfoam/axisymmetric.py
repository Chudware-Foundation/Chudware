"""Laminar drag of spheres, spheroids and discs facing the stream, on body-fitted meshes.

The independent reference for the built-in wind tunnel (docs/reference/WIND_TUNNEL.md, and the
discs of ``tunnel_study holdout``). Steady simpleFoam, second order, no turbulence model, on a
two-degree wedge that reaches 40 diameters out. Only good while the real wake is steady and
axisymmetric, so the table stops at Re 100 for the discs and Re 300 for the spheroid.

    python -m benchmarks.openfoam.axisymmetric                       # the whole table
    python -m benchmarks.openfoam.axisymmetric disc 0.1 100          # thickness / diameter, Re
    python -m benchmarks.openfoam.axisymmetric spheroid 2.5 100 1.5  # length / width, Re, finer mesh

Reynolds number and drag coefficient are on the diameter of the disc, or of the sphere with the
spheroid's volume. A spheroid of ratio 1 is the sphere.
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

FAR = 40.0
HALF_ANGLE = math.radians(1.0)
WEDGE = "back { type wedge; } front { type wedge; } axis { type empty; }"


def _at(x: float, r: float, side: int) -> str:
    return f"({x:.9g} {r * math.cos(HALF_ANGLE):.9g} {side * r * math.sin(HALF_ANGLE):.9g})"


def _mesh(points: list, blocks: list, edges: list, body: list, far: list, sides: list,
          axis: list) -> str:
    """blockMeshDict from (x, r) points. Each block is its four corners, cells and grading."""
    names = [(n, side) for n, (_x, r) in enumerate(points) for side in ((-1, 1) if r else (0,))]
    number = {name: i for i, name in enumerate(names)}

    def vertex(n: int, side: int) -> int:
        return number[(n, side if points[n][1] else 0)]

    def ring(a: int, b: int) -> str:
        return f"({vertex(a, -1)} {vertex(b, -1)} {vertex(b, 1)} {vertex(a, 1)})"

    def face(corners: tuple, side: int) -> str:
        return "(" + " ".join(str(vertex(n, side)) for n in corners) + ")"

    hexes = "\n".join(
        f"hex ({face(c, -1)[1:-1]} {face(c, 1)[1:-1]}) ({nx} {nr} 1) simpleGrading ({grade} 1)"
        for c, nx, nr, grade in blocks)
    lines = "\n".join(
        f"polyLine {vertex(a, side)} {vertex(b, side)} ({' '.join(_at(x, r, side) for x, r in path)})"
        for a, b, path in edges for side in (-1, 1))
    patches = [("body", "wall", [ring(*e) for e in body]), ("far", "patch", [ring(*e) for e in far]),
               ("back", "wedge", [face(c, -1) for c in sides]),
               ("front", "wedge", [face(c, 1) for c in sides]),
               ("axis", "empty", [ring(*e) for e in axis])]
    return ("scale 1;\nvertices (\n" + "\n".join(_at(*points[n], side) for n, side in names)
            + f"\n);\nblocks (\n{hexes}\n);\nedges (\n{lines}\n);\nboundary (\n"
            + "\n".join(f"{n} {{ type {t}; faces ({''.join(f)}); }}" for n, t, f in patches)
            + "\n);\n")


def spheroid_mesh(ratio: float, finer: float) -> str:
    """Two blocks from the surface to a far circle, nose to widest point to tail."""
    width = (0.125 / ratio) ** (1 / 3)
    length = ratio * width
    along, out = round(80 * finer), round(120 * finer)

    def quarter(a: float, b: float, start: float) -> list:
        turn = [start + (math.pi / 2 - start) * i / 200 for i in range(1, 200)]
        return [(a * math.cos(t), b * math.sin(t)) for t in turn]

    points = [(-length, 0), (length, 0), (-FAR, 0), (FAR, 0), (0, width), (0, FAR)]
    sides = [(0, 4, 5, 2), (4, 1, 3, 5)]
    return _mesh(
        points, [(c, along, out, "1 2000") for c in sides],
        [(0, 4, quarter(length, width, math.pi)), (1, 4, quarter(length, width, 0.0)),
         (2, 5, quarter(FAR, FAR, math.pi)), (3, 5, quarter(FAR, FAR, 0.0))],
        [(0, 4), (4, 1)], [(2, 5), (5, 3)], sides, [(0, 2), (1, 3)])


def disc_mesh(thickness: float, finer: float) -> str:
    """Five blocks around the rectangle a sharp-edged disc makes in the (x, r) plane."""
    points = [(x, r) for x in (-FAR, -thickness / 2, thickness / 2, FAR) for r in (0, 0.5, FAR)]
    along, inner, outer = round(70 * finer), round(24 * finer), round(70 * finer)
    edge = max(4, round(80 * thickness * finer))
    to_rim = "((0.5 0.5 5) (0.5 0.5 0.1))"

    def block(i: int, k: int) -> tuple:
        return (3 * i + k, 3 * i + 3 + k, 3 * i + 4 + k, 3 * i + 1 + k)

    cells = [(block(0, 0), along, inner, f"{1 / 1500:g} {to_rim}"),
             (block(0, 1), along, outer, f"{1 / 1500:g} 1500"),
             (block(1, 1), edge, outer, "1 1500"),
             (block(2, 0), along, inner, f"1500 {to_rim}"),
             (block(2, 1), along, outer, "1500 1500")]
    return _mesh(points, cells, [], [(3, 4), (4, 7), (6, 7)],
                 [(0, 1), (1, 2), (2, 5), (5, 8), (8, 11), (9, 10), (10, 11)],
                 [c[0] for c in cells], [(0, 3), (6, 9)])


def write_case(case: Path, mesh: str, re_d: float) -> None:
    def dictionary(folder: str, name: str, text: str, cls: str = "dictionary") -> None:
        fc._w(case / folder / name, fc._header(cls, name, folder) + text)

    dictionary("system", "blockMeshDict", mesh)
    dictionary("0", "U", "dimensions [0 1 -1 0 0 0 0];\ninternalField uniform (1 0 0);\n"
               "boundaryField { body { type noSlip; } far { type freestreamVelocity; "
               f"freestreamValue uniform (1 0 0); value uniform (1 0 0); }} {WEDGE} }}\n",
               "volVectorField")
    dictionary("0", "p", "dimensions [0 2 -2 0 0 0 0];\ninternalField uniform 0;\n"
               "boundaryField { body { type zeroGradient; } far { type freestreamPressure; "
               f"freestreamValue uniform 0; value uniform 0; }} {WEDGE} }}\n", "volScalarField")
    dictionary("constant", "transportProperties",
               f"transportModel Newtonian;\nnu {1 / re_d:.9g};\n")
    dictionary("constant", "turbulenceProperties", "simulationType laminar;\n")
    dictionary("system", "controlDict",
               "application simpleFoam;\nstartFrom startTime;\nstartTime 0;\nstopAt endTime;\n"
               "endTime 5000;\ndeltaT 1;\nwriteControl timeStep;\nwriteInterval 5000;\n"
               "functions { drag { type forceCoeffs; libs (forces); patches (body); rho rhoInf; "
               f"rhoInf 1; magUInf 1; lRef 1; Aref {HALF_ANGLE / 4:.9g}; CofR (0 0 0); "
               "liftDir (0 1 0); dragDir (1 0 0); pitchAxis (0 0 1); writeControl timeStep; "
               "writeInterval 50; log true; } }\n")
    dictionary("system", "fvSchemes",
               "ddtSchemes { default steadyState; }\ngradSchemes { default Gauss linear; }\n"
               "divSchemes { default none; div(phi,U) bounded Gauss linear; "
               "div((nuEff*dev2(T(grad(U))))) Gauss linear; }\n"
               "laplacianSchemes { default Gauss linear corrected; }\n"
               "interpolationSchemes { default linear; }\nsnGradSchemes { default corrected; }\n")
    dictionary("system", "fvSolution",
               "solvers { p { solver GAMG; smoother GaussSeidel; tolerance 1e-10; relTol 0.01; } "
               "U { solver smoothSolver; smoother symGaussSeidel; tolerance 1e-12; relTol 0.05; } }\n"
               "SIMPLE { consistent yes; nNonOrthogonalCorrectors 1; }\n"
               "relaxationFactors { fields { p 0.7; } equations { U 0.8; } }\n")


def drag(shape: str, proportion: float, re_d: float, finer: float = 1.0) -> float:
    case = Path(tempfile.mkdtemp(prefix="chudware_axisymmetric_"))
    history: list = []

    def on_line(line: str) -> None:
        if m := re.match(r"\s*Cd:\s+(\S+)", line):
            history.append(float(m.group(1)))

    try:
        mesh = (disc_mesh if shape == "disc" else spheroid_mesh)(proportion, finer)
        write_case(case, mesh, re_d)
        runner = get_runner()
        runner.run(str(case), "blockMesh")
        runner.run(str(case), "simpleFoam", on_line=on_line)
    finally:
        shutil.rmtree(case, ignore_errors=True)
    if abs(history[-1] / history[-5] - 1.0) > 2e-5:
        raise RuntimeError(f"drag still moving: {history[-5]} -> {history[-1]}")
    return history[-1]


def main() -> None:
    cases = ([(sys.argv[1], *map(float, sys.argv[2:]))] if len(sys.argv) > 1 else
             [("spheroid", 1.0, 100.0), ("spheroid", 2.5, 10.0), ("spheroid", 2.5, 100.0),
              ("spheroid", 2.5, 300.0), ("spheroid", 2.5, 300.0, 1.5),
              ("disc", 0.1, 10.0), ("disc", 0.1, 40.0), ("disc", 0.1, 100.0),
              ("disc", 0.1, 100.0, 1.5), ("disc", 0.05, 100.0)])
    print(f"{'shape':10} {'ratio':>6} {'Re':>6} {'finer':>6} {'Cd':>8}")
    for shape, proportion, re_d, *finer in cases:
        print(f"{shape:10} {proportion:6g} {re_d:6g} {(finer or [1.0])[0]:6g} "
              f"{drag(shape, proportion, re_d, *finer):8.4f}", flush=True)


if __name__ == "__main__":
    main()
