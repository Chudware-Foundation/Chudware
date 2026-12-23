"""Turbulent internal flow through a bore: a body-fitted OpenFOAM case for pipes and fittings.

The geometry is a closed fluid volume (STL, mm) with a flat cap at each end, as for
``run_pipe_flow``.  Both ends are lengthened by straight legs so the inflow is fully developed
(the inlet profile is recycled from inside the inlet leg) and the wake settles before the outlet.
snappyHexMesh fits the wall and grows wall layers; simpleFoam solves steady RANS (k-omega SST).

The case is solved in pipe units (hydraulic diameter 1, mean inlet speed 1, density 1), so a
micro-channel and a penstock at the same Reynolds number give the same mesh and the same digits.

Wall treatment.  A first cell at y+ 5 to 15 (the buffer layer) reads friction 4 to 16 % high on a
straight pipe, and wall layers down to y+ 1 do not grow without giving up the mesh quality limits.
Every wall is on wall functions: one first cell at y+ 40 to 60, sized for each side of an area change
by its own flow (one size for both filled the narrow pipe, and its layers fell away).  The y+ of every wall face is read back and a solve off that range is refused.

Outlet leg.  The disturbance behind a tight bend lasts 50 to 70 diameters (Crawford, Cunningham &
Spence, Proc. IMechE E 221, 2007), and its extra friction belongs to the fitting's loss.  The leg is
60 diameters: a few meshed with the fitting, the rest an extrusion of the outlet with growing cells.
"""

from __future__ import annotations

import math
import os
import re
import shutil
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence, Tuple

import numpy as np
import trimesh

from services.sim.foam_case import _header, _w
from services.sim.foam_runner import FoamError

RE_TURBULENT = 4000.0          # below this the flow is laminar or transitional: not this solver
RE_TESTED = (3.0e4, 1.0e6)     # checked range; below it no log layer is left for a wall function
CELLS = {"coarse": 14, "fine": 20}   # background cells across the narrower end
INLET_LEG = 6.0                # diameters added upstream; the profile is recycled over 4 of them
RECYCLE = 4.0
OUTLET_LEG = 60.0
OUTLET_MESHED = 6.0            # of them meshed with the fitting; the rest is extruded
LEG_GROWTH = 1.025
#: Friction in the extruded outlet leg over that in the inlet leg, solved in a straight pipe at
#: Re 1e5: 0.996 on 14 cells across, 0.995 on 20 (rough, ks/D 0.001, on 14: 0.995).
OUTLET_FRICTION = 0.996
#: Least relative error of the leg friction taken off a fitting's loss.  60 diameters of it are
#: about four times the loss of a bend, so 0.5 % is 2 % of that loss.
LEG_FRICTION_ERROR = 0.005
#: A fitting whose own loss is less than ten times that error gets no error figure.
MAX_LEG_SHARE = 0.1
MAX_CELLS = 3_000_000


def colebrook(re_: float, rel_rough: float = 0.0) -> float:
    """Darcy friction factor (Colebrook-White)."""
    f = 0.02
    for _ in range(100):
        f = (-2.0 * math.log10(rel_rough / 3.7 + 2.51 / (re_ * math.sqrt(f)))) ** -2
    return f


def sand_grain(ks_plus: float) -> float:
    """OpenFOAM roughness height (wall units, Cs 0.5) with the log-law shift of Colebrook-White.

    Colebrook's commercial pipe shifts the log law by ln(1 + 0.3 ks+)/kappa.  OpenFOAM's rough
    wall function uses Nikuradse's sand grains, which stay smooth up to ks+ 2.25.
    """
    target = 1.0 + 0.3 * ks_plus

    def shift(k: float) -> float:
        if k <= 2.25:
            return 1.0
        if k >= 90.0:
            return 1.0 + 0.5 * k
        return ((k - 2.25) / 87.75 + 0.5 * k) ** math.sin(0.4258 * (math.log(k) - 0.811))

    lo, hi = 2.25, 2.0 * target + 100.0
    for _ in range(80):
        mid = 0.5 * (lo + hi)
        lo, hi = (mid, hi) if shift(mid) < target else (lo, mid)
    return lo


# --------------------------------------------------------------------------- geometry


@dataclass
class End:
    """One open end of the bore: its flat cap in the mesh."""
    point: np.ndarray          # centroid of the cap
    outward: np.ndarray        # unit normal leaving the fluid
    area: float
    perimeter: float
    faces: np.ndarray          # facet indices
    rim: np.ndarray            # (n, 2) boundary edges in the caps' winding

    @property
    def diameter(self) -> float:
        return 4.0 * self.area / self.perimeter


def load_bore(stl_path: str) -> trimesh.Trimesh:
    mesh = trimesh.load(stl_path, force="mesh")
    mesh.merge_vertices(merge_tex=True, merge_norm=True)
    mesh.update_faces(mesh.nondegenerate_faces())        # zero-area slivers are not holes
    if not mesh.is_watertight:
        raise ValueError("the fluid volume is not closed: cap both open ends of the bore")
    mesh.fix_normals()
    return mesh


def find_end(mesh: trimesh.Trimesh, point: Sequence[float], normal: Sequence[float],
             name: str) -> End:
    p = np.asarray(point, float)
    n = np.asarray(normal, float)
    n = n / np.linalg.norm(n)
    size = float(np.linalg.norm(mesh.extents))
    along = np.abs(mesh.face_normals @ n)
    off = np.abs((mesh.triangles - p) @ n).max(axis=1)
    flat = np.nonzero((along > 0.9995) & (off < 2e-3 * size))[0]
    if not len(flat):
        raise ValueError(f"no flat end cap lies on the {name} plane; put the point on the "
                         f"{name} end face and the normal along the pipe")
    pairs = mesh.face_adjacency[np.isin(mesh.face_adjacency, flat).all(axis=1)]
    patches = trimesh.graph.connected_components(pairs, nodes=flat, min_len=1)
    patch = min(patches, key=lambda f: float(np.linalg.norm(
        mesh.triangles_center[f] - p, axis=1).min()))
    patch = np.asarray(patch)
    areas = mesh.area_faces[patch]
    edges = mesh.faces[patch][:, [0, 1, 1, 2, 2, 0]].reshape(-1, 2)
    _, index, count = np.unique(np.sort(edges, axis=1), axis=0, return_index=True,
                                return_counts=True)
    rim = edges[index[count == 1]]
    outward = (mesh.face_normals[patch] * areas[:, None]).sum(axis=0)
    return End(point=(mesh.triangles_center[patch] * areas[:, None]).sum(axis=0) / areas.sum(),
               outward=outward / np.linalg.norm(outward), area=float(areas.sum()),
               perimeter=float(np.linalg.norm(mesh.vertices[rim[:, 0]] - mesh.vertices[rim[:, 1]],
                                              axis=1).sum()),
               faces=patch, rim=rim)


def _frame(ends: Tuple[End, End]) -> np.ndarray:
    """Rows are the case axes: x along the inflow, the outlet axis in the x-y plane."""
    e1 = -ends[0].outward
    out = ends[1].outward
    e2 = out - e1 * (out @ e1)
    if np.linalg.norm(e2) < 1e-3:
        e2 = np.eye(3)[int(np.argmin(np.abs(e1)))]
        e2 = e2 - e1 * (e2 @ e1)
    e2 = e2 / np.linalg.norm(e2)
    return np.array([e1, e2, np.cross(e1, e2)])


def bore_width(mesh: trimesh.Trimesh, wall: np.ndarray) -> np.ndarray:
    """Distance from each facet straight across the fluid to a ``wall`` facet (inf: none)."""
    corner = mesh.triangles[wall, 0]
    e1, e2 = mesh.triangles[wall, 1] - corner, mesh.triangles[wall, 2] - corner
    width = np.full(len(mesh.faces), np.inf)
    for i in range(0, len(width), 64):
        ray = -mesh.face_normals[i:i + 64, None]
        t0 = mesh.triangles_center[i:i + 64, None] - corner
        side, turn = np.cross(ray, e2), np.cross(t0, e1)
        with np.errstate(divide="ignore", invalid="ignore"):
            inv = 1.0 / (side * e1).sum(axis=2)
            u = (t0 * side).sum(axis=2) * inv
            v = (turn * ray).sum(axis=2) * inv
            t = (turn * e2).sum(axis=2) * inv
            hit = (u >= -1e-9) & (v >= -1e-9) & (u + v <= 1.0 + 1e-9) & (t > 1e-6 * mesh.scale)
        width[i:i + 64] = np.where(hit, t, np.inf).min(axis=1)
    return width


def extended_surfaces(mesh: trimesh.Trimesh, ends: Tuple[End, End], legs: Tuple[float, float]
                      ) -> Dict[str, np.ndarray]:
    """Triangles of the wall and the two moved caps, each end lengthened by its leg (mm).

    Where the bore changes size, ``wall`` is the part about as wide as the inlet and
    ``wallOut`` the part about as wide as the outlet: each needs its own layer thickness.
    """
    keep = np.ones(len(mesh.faces), bool)
    walls: Dict[str, List[np.ndarray]] = {"inlet": [], "outlet": []}
    out = {}
    for name, end, leg in zip(("inlet", "outlet"), ends, legs):
        keep[end.faces] = False
        shift = end.outward * leg
        out[name] = mesh.triangles[end.faces] + shift
        a, b = mesh.vertices[end.rim[:, 0]], mesh.vertices[end.rim[:, 1]]
        # The wall beside a cap runs its rim edges the other way round; quads about one
        # rim edge long keep the facets well shaped.
        steps = max(1, int(math.ceil(leg / max(end.diameter, 1e-9))))
        for k in range(steps):
            s0, s1 = shift * k / steps, shift * (k + 1) / steps
            walls[name].append(np.stack([a + s0, b + s0, b + s1], axis=1))
            walls[name].append(np.stack([a + s0, b + s1, a + s1], axis=1))
    d_in, d_out = ends[0].diameter, ends[1].diameter
    if same_size(ends):
        out["wall"] = np.concatenate([mesh.triangles[keep], *walls["inlet"], *walls["outlet"]])
        return out
    wide = bore_width(mesh, keep) > math.sqrt(d_in * d_out)
    like_outlet = wide if d_out > d_in else ~wide
    out["wall"] = np.concatenate([mesh.triangles[keep & ~like_outlet], *walls["inlet"]])
    out["wallOut"] = np.concatenate([mesh.triangles[keep & like_outlet], *walls["outlet"]])
    return out


def same_size(ends: Tuple[End, End]) -> bool:
    return abs(ends[1].area / ends[0].area - 1.0) < 0.02


# --------------------------------------------------------------------------- case


#: Pressure stations on the outlet leg, as shares of it from its end.
OUT_STATIONS = (0.04, 0.12, 0.2, 0.3, 0.4, 0.5, 0.7, 0.88)


@dataclass
class PipeCase:
    reynolds: float
    scale_mm: float                       # one case length unit
    cells_across: int
    y_plus: float
    legs: Tuple[float, float]             # added at each end, case units
    area_ratio: float                     # outlet / inlet area
    outlet_diameter: float                # case units
    stations: Dict[str, float] = field(default_factory=dict)   # name -> distance from its end
    straight: float = 0.0          # length of a straight bore of one section, else 0


def wall_layers(re_: float, h: float, rel_rough: float) -> Tuple[float, float, int]:
    """(target y+, first layer thickness, number of layers) in one pipe of diameter 1, cells h."""
    u_tau = math.sqrt(colebrook(re_, rel_rough) / 8.0)
    # The rough wall function needs its first cell centre above the roughness.
    y_plus = max(min(60.0, 40.0 * max(1.0, re_ / RE_TESTED[0]) ** 0.3),
                 1.2 * rel_rough * re_ * u_tau)
    first = 2.0 * y_plus / (re_ * u_tau)
    if first > 0.12:
        raise ValueError("no log layer fits between this wall and the bore's axis: the wall is "
                         "too rough or Re too low for wall functions")
    # Three, or up to the core's cell size, but no deeper than two cells: snappyHexMesh drops a
    # thicker stack.  That is why the core is not refined past 20 cells.
    n = 1
    while ((n < 3 or first * 1.25 ** n < 0.7 * h) and n < 45
           and 4.0 * first * (1.25 ** (n + 1) - 1.0) <= 2.0 * h):
        n += 1
    return y_plus, first, n


def _write_stl(path: Path, surfaces: Dict[str, np.ndarray]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="ascii", newline="\n") as fh:
        for name, tris in surfaces.items():
            fh.write(f"solid {name}\n")
            for t in tris:
                n = np.cross(t[1] - t[0], t[2] - t[0])
                length = np.linalg.norm(n)
                if not length > 0.0:
                    continue
                n = n / length
                fh.write(f"facet normal {n[0]:.6g} {n[1]:.6g} {n[2]:.6g}\nouter loop\n")
                fh.writelines(f"vertex {v[0]:.9g} {v[1]:.9g} {v[2]:.9g}\n" for v in t)
                fh.write("endloop\nendfacet\n")
            fh.write(f"endsolid {name}\n")


def build_case(case_dir: str, mesh: trimesh.Trimesh, ends: Tuple[End, End], reynolds: float,
               cells_across: int, rel_rough: float = 0.0, iterations: int = 1500,
               inlet_leg: float = INLET_LEG, outlet_leg: float = OUTLET_LEG,
               outlet_meshed: float = OUTLET_MESHED) -> PipeCase:
    """Write the case.  ``reynolds`` and ``rel_rough`` are on the inlet's hydraulic diameter."""
    case = Path(case_dir)
    if reynolds < RE_TURBULENT:
        raise ValueError(f"Re {reynolds:.0f} is not fully turbulent; this case needs "
                         f"{RE_TURBULENT:.0f} or more")
    d_in, d_out = ends[0].diameter, ends[1].diameter
    legs_mm = (inlet_leg * d_in, outlet_meshed * d_out)
    frame = _frame(ends)
    origin = ends[0].point + ends[0].outward * legs_mm[0]
    surfaces = {k: (t - origin) @ frame.T / d_in
                for k, t in extended_surfaces(mesh, ends, legs_mm).items()}
    _write_stl(case / "constant" / "triSurface" / "bore.stl", surfaces)

    ratio = d_out / d_in
    h = min(1.0, ratio) / cells_across
    # The leg of a much wider end is meshed on the coarser grid its own size asks for.
    levels = int(math.floor(math.log2(max(ratio, 1.0 / ratio)) + 0.1))
    fine_h, h = h, h * 2 ** levels
    y_plus, first, count = wall_layers(reynolds, h if ratio < 1.0 else fine_h, rel_rough)
    layers = {"wall": (first, count)}
    if "wallOut" in surfaces:
        _, first, count = wall_layers(reynolds * ends[0].area / ends[1].area * ratio,
                                      (h if ratio > 1.0 else fine_h) / ratio, rel_rough / ratio)
        layers["wallOut"] = (first * ratio, count)
    points = np.concatenate([t.reshape(-1, 3) for t in surfaces.values()])
    # Grid planes stay clear of the end faces: a face lying on one can drop out of the mesh.  The
    # plane nearest the inlet lies 0.37 of a refined cell outside it; one just inside costs the
    # rim its wall layers, and a recycled inlet without them disturbs the flow for diameters.
    lo = points.min(axis=0) - h - np.array([0.37, 0.41, 0.43]) * fine_h
    count = np.ceil((points.max(axis=0) + 1.5 * h - lo) / h).astype(int)
    hi = lo + count * h
    if float(np.prod(count.astype(float))) > 3.0e7:
        raise ValueError("the box around this bore is too large to mesh; simulate a shorter "
                         "section")
    x0, y0, z0 = lo
    x1, y1, z1 = hi
    corners = [(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
               (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)]
    _w(case / "system" / "blockMeshDict", _header("dictionary", "blockMeshDict", "system") +
       "convertToMeters 1;\nvertices (" + " ".join("(%.10g %.10g %.10g)" % c for c in corners) +
       f");\nblocks (hex (0 1 2 3 4 5 6 7) ({count[0]} {count[1]} {count[2]}) simpleGrading "
       "(1 1 1));\nedges ();\nboundary (box { type patch; faces ((0 4 7 3) (1 2 6 5) (0 1 5 4) "
       "(3 7 6 2) (0 3 2 1) (4 5 6 7)); });\n")
    _w(case / "system" / "surfaceFeatureExtractDict",
       _header("dictionary", "surfaceFeatureExtractDict", "system") +
       "bore.stl { extractionMethod extractFromSurface; includedAngle 150; "
       "subsetFeatures { nonManifoldEdges no; openEdges yes; } writeObj no; }\n")

    # A point inside the fluid: on the axis for a solid bore, on the ring for an annular one.
    seed = _seed_point(surfaces["inlet"], 0.5 + 0.4137 * h)
    out_normal = frame @ ends[1].outward
    cap = (ends[1].point + ends[1].outward * legs_mm[1] - origin) @ frame.T / d_in
    out_point = cap + out_normal * (outlet_leg - outlet_meshed) * ratio
    wide = None
    if levels:
        if ratio > 1.0:
            tip, back, d = cap, -out_normal, ratio
        else:
            tip, back, d = np.zeros(3), np.array([1.0, 0.0, 0.0]), 1.0
        reach = float(np.ptp(surfaces["outlet" if ratio > 1.0 else "inlet"].reshape(-1, 3),
                             axis=0).max())
        length = (outlet_meshed - 3.0 if ratio > 1.0 else inlet_leg - 1.0) * d
        wide = (tip - back * d, tip + back * length, reach)
    _write_snappy(case, h, layers, seed, levels, wide)
    out_cells = _write_extrusion(case, (outlet_leg - outlet_meshed) * ratio,
                                 h if ratio > 1.0 else fine_h, out_normal)
    size = h if ratio < 1.0 else fine_h
    in_cells = np.arange(0.13 * size if ratio >= 1.0 else 0.5 * size - 0.37 * fine_h, inlet_leg, size)
    _write_solver(case, reynolds, iterations, rel_rough)
    info = PipeCase(reynolds=reynolds, scale_mm=d_in, cells_across=cells_across,
                    y_plus=y_plus,
                    legs=(inlet_leg, outlet_leg * ratio), area_ratio=ends[1].area / ends[0].area,
                    outlet_diameter=ratio, straight=(
                        float(np.linalg.norm(ends[1].point - ends[0].point)) / d_in
                        if is_straight(mesh, ends) else 0.0))
    _write_control(case, info, iterations, surfaces, out_point, out_normal, in_cells, out_cells)
    return info


def _seed_point(cap: np.ndarray, depth: float) -> np.ndarray:
    """A point `depth` inside the inlet, under the cap's largest facet's centre."""
    areas = np.linalg.norm(np.cross(cap[:, 1] - cap[:, 0], cap[:, 2] - cap[:, 0]), axis=1)
    centre = cap[int(np.argmax(areas))].mean(axis=0)
    middle = (cap.mean(axis=1) * areas[:, None]).sum(axis=0) / areas.sum()
    mean_point = 0.7 * centre + 0.3 * middle
    # Keep the blend only where it is still on the cap (it is not for a ring).
    d = cap[:, :, 1:] - mean_point[1:]
    cross = [d[:, i, 0] * d[:, (i + 1) % 3, 1] - d[:, i, 1] * d[:, (i + 1) % 3, 0]
             for i in range(3)]
    inside = (np.all(np.array(cross) >= 0, axis=0) | np.all(np.array(cross) <= 0, axis=0)).any()
    p = mean_point if inside else centre
    return np.array([cap[:, :, 0].mean() + depth, p[1], p[2]])


def _write_snappy(case: Path, h: float, layers: Dict[str, Tuple[float, int]],
                  seed: np.ndarray, levels: int, wide: Optional[Tuple[np.ndarray, np.ndarray, float]]) -> None:
    """``wide`` (point, point, radius) is the cylinder left at the background size ``h``; the
    rest is refined ``levels`` times."""
    leg, region = "", ""
    smallest = min(first for first, _ in layers.values())
    if wide is not None:
        a, b, radius = wide
        leg = ("wide { type searchableCylinder; "
               f"point1 ({a[0]:.9g} {a[1]:.9g} {a[2]:.9g}); "
               f"point2 ({b[0]:.9g} {b[1]:.9g} {b[2]:.9g}); radius {radius:.9g}; }} ")
        region = f"wide {{ mode outside; levels ((1E15 {levels})); }} "
    _w(case / "system" / "meshQualityDict", _header("dictionary", "meshQualityDict", "system") +
       "maxNonOrtho 65;\nmaxBoundarySkewness 20;\nmaxInternalSkewness 4;\nmaxConcave 80;\n"
       "minVol 1e-16;\nminTetQuality 1e-15;\nminArea -1;\nminTwist 0.02;\n"
       "minDeterminant 0.001;\nminFaceWeight 0.05;\nminVolRatio 0.01;\nminTriangleTwist -1;\n"
       "nSmoothScale 4;\nerrorReduction 0.75;\nrelaxed { maxNonOrtho 75; }\n")
    _w(case / "system" / "snappyHexMeshDict",
       _header("dictionary", "snappyHexMeshDict", "system") +
       "castellatedMesh true;\nsnap true;\naddLayers true;\n"
       "geometry { bore.stl { type triSurfaceMesh; name bore; regions { "
       + " ".join(f"{r} {{ name {r}; }}" for r in (*layers, "inlet", "outlet")) + " } } " + leg + "}\n"
       "castellatedMeshControls\n{\n    maxLocalCells 4000000;\n    maxGlobalCells 6000000;\n"
       "    minRefinementCells 0;\n    nCellsBetweenLevels 2;\n"
       "    features ( { file \"bore.eMesh\"; level 0; } );\n"
       "    refinementSurfaces { bore { level (0 0); } }\n    resolveFeatureAngle 30;\n"
       f"    refinementRegions {{ {region}}}\n"
       f"    locationInMesh ({seed[0]:.10g} {seed[1]:.10g} {seed[2]:.10g});\n"
       "    allowFreeStandingZoneFaces false;\n}\n"
       "snapControls { nSmoothPatch 3; tolerance 2.0; nSolveIter 60; nRelaxIter 5; "
       "nFeatureSnapIter 15; implicitFeatureSnap false; explicitFeatureSnap true; "
       "multiRegionFeatureSnap true; }\n"
       "addLayersControls\n{\n    relativeSizes false;\n"
       "    layers { " + " ".join(
           f"{name} {{ nSurfaceLayers {n}; firstLayerThickness {first:.8g}; expansionRatio 1.25; "
           f"minThickness {0.2 * first:.8g}; }}" for name, (first, n) in layers.items()) + " }\n"
       f"    firstLayerThickness {smallest:.8g};\n    expansionRatio 1.25;\n"
       f"    minThickness {0.2 * smallest:.8g};\n    nGrow 0;\n    featureAngle 170;\n"
       "    slipFeatureAngle 30;\n    nRelaxIter 5;\n    nSmoothSurfaceNormals 3;\n"
       "    nSmoothNormals 3;\n    nSmoothThickness 10;\n    maxFaceThicknessRatio 2;\n"
       "    maxThicknessToMedialRatio 0.6;\n    minMedialAxisAngle 90;\n"
       "    nBufferCellsNoExtrude 0;\n    nLayerIter 50;\n}\n"
       "meshQualityControls { #include \"meshQualityDict\" }\nmergeTolerance 1e-7;\n")


def _write_extrusion(case: Path, length: float, first: float, along: np.ndarray) -> np.ndarray:
    """The far outlet leg: the outlet's own faces swept along the axis, the cells growing.

    One direction for all points: with each point's own normal the leg opens like a diffuser.
    Returns the layers' centres as distances from the outlet.
    """
    layers = math.ceil(math.log(1.0 + length * (LEG_GROWTH - 1.0) / first) / math.log(LEG_GROWTH))
    thick = LEG_GROWTH ** np.arange(layers)
    thick *= length / thick.sum()
    centres = length - np.cumsum(thick) + 0.5 * thick
    _w(case / "system" / "extrudeMeshDict", _header("dictionary", "extrudeMeshDict", "system") +
       "constructFrom mesh;\nsourceCase \"<case>\";\nsourcePatches (outlet);\n"
       "exposedPatchName outlet;\nflipNormals false;\nextrudeModel linearDirection;\n"
       f"nLayers {layers};\nexpansionRatio {LEG_GROWTH:g};\n"
       "linearDirectionCoeffs { direction (" + " ".join(f"{v:.12g}" for v in along) +
       f"); thickness {length:.10g}; }}\nmergeFaces false;\nmergeTol 0;\n")
    return centres


def _write_solver(case: Path, reynolds: float, iterations: int, rel_rough: float) -> None:
    nu = 1.0 / reynolds
    u_tau = math.sqrt(colebrook(reynolds, rel_rough) / 8.0)
    k0 = 3.0 * u_tau ** 2
    omega0 = u_tau / (0.3 * 0.41 * 0.1)
    ks = sand_grain(rel_rough * u_tau / nu) * nu / u_tau if rel_rough * u_tau / nu > 0.1 else 0.0

    def fld(cls: str, name: str, dims: str, value: str, inlet: str, outlet: str,
            wall: str) -> None:
        _w(case / "0" / name, _header(cls, name, "0") + f"dimensions {dims};\n"
           f"internalField uniform {value};\nboundaryField\n{{\n    inlet {{ {inlet} }}\n"
           f"    outlet {{ {outlet} }}\n    \"wall.*\" {{ {wall} }}\n}}\n")

    def mapped(value: str, average: bool) -> str:
        return (f"type mapped; interpolationScheme cell; setAverage {str(average).lower()}; "
                f"average {value}; value uniform {value};")

    def leave(value: str, back: str) -> str:
        return f"type inletOutlet; inletValue uniform {back}; value uniform {value};"

    fld("volVectorField", "U", "[0 1 -1 0 0 0 0]", "(0 0 0)", mapped("(1 0 0)", True),
        leave("(0 0 0)", "(0 0 0)"), "type noSlip;")
    fld("volScalarField", "p", "[0 2 -2 0 0 0 0]", "0", "type zeroGradient;",
        "type fixedValue; value uniform 0;", "type zeroGradient;")
    fld("volScalarField", "k", "[0 2 -2 0 0 0 0]", f"{k0:.8g}", mapped(f"{k0:.8g}", False),
        leave(f"{k0:.8g}", f"{k0:.8g}"),
        f"type kqRWallFunction; value uniform {k0:.8g};")
    fld("volScalarField", "omega", "[0 0 -1 0 0 0 0]", f"{omega0:.8g}",
        mapped(f"{omega0:.8g}", False), leave(f"{omega0:.8g}", f"{omega0:.8g}"),
        f"type omegaWallFunction; blending binomial; value uniform {omega0:.8g};")
    if ks > 0.0:
        wall_nut = (f"type nutkRoughWallFunction; Ks uniform {ks:.8g}; Cs uniform 0.5; "
                    "value uniform 0;")
    else:
        wall_nut = "type nutUSpaldingWallFunction; value uniform 0;"
    calc = "type calculated; value uniform 0;"
    fld("volScalarField", "nut", "[0 2 -1 0 0 0 0]", "0", calc, calc, wall_nut)
    _w(case / "constant" / "transportProperties",
       _header("dictionary", "transportProperties", "constant") +
       f"transportModel Newtonian;\nnu {nu:.10g};\n")
    _w(case / "constant" / "turbulenceProperties",
       _header("dictionary", "turbulenceProperties", "constant") +
       "simulationType RAS;\nRAS { RASModel kOmegaSST; turbulence on; printCoeffs off; }\n")
    _w(case / "system" / "fvSchemes", _header("dictionary", "fvSchemes", "system") +
       "ddtSchemes { default steadyState; }\n"
       "gradSchemes { default Gauss linear; limited cellLimited Gauss linear 1; "
       "grad(k) $limited; grad(omega) $limited; }\n"
       "divSchemes { default none; div(phi,U) bounded Gauss linearUpwind grad(U); "
       "div(phi,k) bounded Gauss limitedLinear 1; div(phi,omega) bounded Gauss limitedLinear 1; "
       "div((nuEff*dev2(T(grad(U))))) Gauss linear; }\n"
       "laplacianSchemes { default Gauss linear limited 0.5; }\n"
       "interpolationSchemes { default linear; }\nsnGradSchemes { default limited 0.5; }\n"
       "wallDist { method meshWave; }\n")
    _w(case / "system" / "fvSolution", _header("dictionary", "fvSolution", "system") +
       "solvers\n{\n    \"(p|Phi)\" { solver GAMG; smoother GaussSeidel; tolerance 1e-9; "
       "relTol 0.05; }\n    \"(U|k|omega)\" { solver smoothSolver; smoother symGaussSeidel; "
       "tolerance 1e-11; relTol 0.1; }\n}\n"
       "potentialFlow { nNonOrthogonalCorrectors 5; }\n"
       "SIMPLE { consistent yes; nNonOrthogonalCorrectors 0; }\n"
       "relaxationFactors { fields { p 0.8; } equations { U 0.8; k 0.7; omega 0.7; } }\n")


def _write_control(case: Path, info: PipeCase, iterations: int, surfaces: Dict[str, np.ndarray],
                   out_point: np.ndarray, out_normal: np.ndarray,
                   in_cells: np.ndarray, out_cells: np.ndarray) -> None:
    in_leg, out_leg = info.legs

    def centre_of(cells: np.ndarray, s: float) -> float:
        # surfaceFieldValue reports the value of the cell a plane cuts, never one interpolated to
        # the plane, so a station belongs at a cell centre: a long cell is up to 1.4 D here.
        return float(cells[np.argmin(np.abs(cells - s))])

    funcs = []

    def station(name: str, p: np.ndarray, n: np.ndarray, radius: float, s: float) -> None:
        info.stations[name] = s
        lo, hi = p - radius, p + radius
        funcs.append(
            f"    {name} {{ type surfaceFieldValue; libs (fieldFunctionObjects); "
            "writeFields false; log false; writeControl timeStep; writeInterval 10; "
            "regionType sampledSurface; name plane; operation areaAverage; fields (p); "
            "sampledSurfaceDict { type cuttingPlane; planeType pointAndNormal; "
            f"pointAndNormalDict {{ point ({p[0]:.9g} {p[1]:.9g} {p[2]:.9g}); "
            f"normal ({n[0]:.9g} {n[1]:.9g} {n[2]:.9g}); }} "
            f"bounds ({lo[0]:.6g} {lo[1]:.6g} {lo[2]:.6g}) ({hi[0]:.6g} {hi[1]:.6g} {hi[2]:.6g}); "
            "interpolate true; } }")

    reach = 0.6 * float(np.ptp(surfaces["inlet"].reshape(-1, 3), axis=0).max())
    centre = np.zeros(3)
    for i in range(1, 6):
        s = centre_of(in_cells, in_leg * i / 6.0)
        station(f"in{i}", centre + np.array([s, 0.0, 0.0]), np.array([1.0, 0.0, 0.0]), reach, s)
    reach = 0.6 * float(np.ptp(surfaces["outlet"].reshape(-1, 3), axis=0).max())
    for i, share in enumerate(OUT_STATIONS, 1):
        s = centre_of(out_cells, out_leg * share)
        station(f"out{i}", out_point - out_normal * s, out_normal, reach, s)
    funcs.append("    yPlus { type yPlus; libs (fieldFunctionObjects); writeControl writeTime; "
                 "executeControl writeTime; }")
    _w(case / "system" / "controlDict", _header("dictionary", "controlDict", "system") +
       "application simpleFoam;\nstartFrom latestTime;\nstartTime 0;\nstopAt endTime;\n"
       f"endTime {iterations};\ndeltaT 1;\nwriteControl timeStep;\nwriteInterval {iterations};\n"
       "purgeWrite 1;\nwriteFormat ascii;\nwritePrecision 10;\nrunTimeModifiable true;\n"
       "functions\n{\n" + "\n".join(funcs) + "\n}\n")
    _w(case / "system" / "decomposeParDict", _header("dictionary", "decomposeParDict", "system") +
       "numberOfSubdomains 1;\nmethod scotch;\n")


def recycle_inlet(case_dir: str) -> int:
    """Turn the meshed inlet into a mapped patch sampling the inlet leg; returns the cell count."""
    case = Path(case_dir)
    path = case / "constant" / "polyMesh" / "boundary"
    text = path.read_text(encoding="ascii")
    names = set(re.findall(r"^\s{4}(\w+)\s*$", text, re.M))
    missing = {"inlet", "outlet", "wall"} - names
    if missing:
        raise FoamError("snappyHexMesh", -1,
                        "the mesh lost the " + " and ".join(sorted(missing)) + " of the bore")
    text, n = re.subn(
        r"(\n\s{4}inlet\s*\{\s*)type\s+\w+;",
        r"\1type mappedPatch; sampleMode nearestCell; sampleRegion region0; samplePatch none; "
        rf"offsetMode uniform; offset ({RECYCLE:g} 0 0);", text, count=1)
    if n != 1:
        raise FoamError("snappyHexMesh", -1, "could not read the mesh boundary file")
    path.write_text(text, encoding="ascii", newline="\n")
    note = re.search(r"nCells:\s*(\d+)",
                     (case / "constant" / "polyMesh" / "owner").read_text(encoding="ascii")[:2000])
    return int(note.group(1)) if note else 0


def read_station(case_dir: str, name: str) -> np.ndarray:
    """(iteration, mean pressure) rows of one station."""
    rows: List[List[float]] = []
    # One folder per round, named by its first iteration: 600 comes before 1200.
    for f in sorted((Path(case_dir) / "postProcessing" / name).glob("*/surfaceFieldValue*.dat"),
                    key=lambda f: float(f.parent.name)):
        for line in f.read_text(encoding="ascii").splitlines():
            if line and not line.startswith("#"):
                v = line.split()
                rows.append([float(v[0]), float(v[-1])])
    if not rows:
        raise FoamError("simpleFoam", -1, f"no pressure was recorded at station {name}")
    return np.array(rows)


# --------------------------------------------------------------------------- solve


#: Measured error of the reported loss (benchmarks/pipe_flow/verify_pipe_flow.py openfoam), in % of it.
STRAIGHT_ERROR_PCT = 5.0       # smooth pipe, 2.4 % under Colebrook at Re 1e5
ROUGH_ERROR_PCT = 8.0          # ks/D 0.001, 6.5 % under it
# 90 degree bends: 26 % under Coffield on 14 cells; 11 % over Ito on 20 and 13 % on 28, where the
# run did not settle and its average was taken.  The rest is margin for the mesh: K changes from
# mesh to mesh faster than second order explains, so no extrapolated value is claimed.
BEND_ERROR_PCT = (-27.0, 16.0)
AREA_ERROR_PCT = (0.0, 12.5)     # expansion 8 to 11 % over Borda-Carnot, contraction 3 to 6 % over Idelchik
#: Inlet Re compared with measurements, per shape (see checked_shape).
CHECKED_RE = {shape: (1e5, 1e5) for shape in ("straight", "bend 1.5", "expansion", "contraction")}
SETTLED = 0.005                # the mean loss may move this much over a round of iterations
MAX_SWING = 0.02               # and wobble this much, peak to peak, about its mean
ITERATIONS = 600
MAX_ROUNDS = 5
MAX_OFF_REGIME_PCT = 10.0


def loss_from_stations(info: PipeCase, value: Callable[[str], float]) -> dict:
    """Pressure drop between the bore's own ends, in units of rho U^2.

    The added legs' friction is removed with the gradient measured in each leg, so a fitting's
    downstream recovery stays in the loss, as it does in published coefficients.
    """
    def fit(names: Sequence[str]) -> Tuple[float, float]:
        s = np.array([info.stations[n] for n in names])
        slope, at_end = np.polyfit(s, [value(n) for n in names], 1)
        return float(slope), float(at_end)

    g_in, p_in = fit(["in1", "in2", "in3", "in4"])
    g_out, p_out = fit(["out1", "out2", "out3"])
    g_before, _ = fit(["out4", "out5", "out6"])
    in_leg, out_leg = info.legs
    if abs(info.area_ratio - 1.0) < 0.02:
        # Same pipe on both sides: the leg's developed gradient follows from the inlet leg's.
        developed = -g_in * OUTLET_FRICTION
        left = abs(g_out - developed) * 10.0          # the wake decays over about 10 diameters
        # The leg never quite returns to the straight pipe's gradient; which one is right is unknown.
        unsure = max(LEG_FRICTION_ERROR, abs(g_out / developed - 1.0))
    else:
        # The outlet pipe's own recovered gradient; its change along the leg bounds what is left.
        developed = g_out
        left = 0.4 * abs(g_before - g_out) * out_leg
        unsure = LEG_FRICTION_ERROR
    dp = (p_in + g_in * in_leg) - (p_out + developed * out_leg)
    if info.straight:                      # its loss is its friction; no leg to take off
        dp, unsure = -g_in * info.straight, 0.0
    return {"dp": dp,
            "inlet_gradient": -g_in, "outlet_gradient": g_out, "outlet_recovery_left": left,
            "leg_friction_error": unsure * abs(developed) * out_leg}


def read_y_plus(case_dir: str) -> np.ndarray:
    """y+ of every wall face at the last written iteration (all processes)."""
    case = Path(case_dir)
    found: List[np.ndarray] = []
    for part in sorted(case.glob("processor*")) or [case]:
        times = [d for d in part.iterdir() if d.name.isdigit() and (d / "yPlus").exists()]
        if not times:
            continue
        text = (max(times, key=lambda d: int(d.name)) / "yPlus").read_text(encoding="ascii")
        for row in re.finditer(
                r"\n\s*wall\w*\s*\{[^}]*?value\s+nonuniform List<scalar>\s*\d+\s*\(([^)]*)\)", text):
            found.append(np.array(row.group(1).split(), float))
    return np.concatenate(found) if found else np.zeros(0)


def off_regime_pct(y_plus: np.ndarray) -> float:
    """How much of the wall has its first cell outside the log layer.

    Faces below y+ 30 count by their share of the friction (y+^2 is proportional to the wall
    shear): behind a step the flow all but stops against the wall, and y+ is low on any mesh.
    Faces above 300 count one by one.
    """
    if not len(y_plus):
        return 100.0
    shear = y_plus ** 2
    return 100.0 * float(shear[y_plus < 30.0].sum() / shear.sum() + (y_plus > 300.0).mean())


def refuse_broken_mesh(runner, case_dir: str) -> None:
    """simpleFoam dies in a floating-point error, or worse does not, on inverted cells."""
    faults: List[str] = []
    runner.run(case_dir, "checkMesh", on_line=lambda ln: faults.append(ln.strip(" *")) if re.search(
        r"negative cell volume|incorrectly oriented|Number of regions: (?!1 )", ln) else None)
    if faults:
        raise FoamError("checkMesh", -1, "the mesh of this bore is broken: " + faults[0])


def solver_ranks() -> int:
    """Processes for one solve: half the logical cores, at most 4, within CHUDWARE_SIM_THREADS."""
    ranks = max(1, min(4, (os.cpu_count() or 2) // 2))
    try:
        return max(1, min(ranks, int(os.environ["CHUDWARE_SIM_THREADS"])))
    except (KeyError, ValueError):
        return ranks


def _split(runner, case_dir: str, ranks: int) -> int:
    """Split the case over ``ranks`` processes; 1 when MPI is unusable here."""
    if ranks < 2:
        return 1
    decompose = Path(case_dir) / "system" / "decomposeParDict"
    decompose.write_text(re.sub(r"numberOfSubdomains \d+;", f"numberOfSubdomains {ranks};",
                                decompose.read_text(encoding="ascii")),
                         encoding="ascii", newline="\n")
    try:
        runner.run(case_dir, "decomposePar")
        runner.run(case_dir, "checkMesh", np=ranks)
        return ranks
    except FoamError:
        for part in Path(case_dir).glob("processor*"):
            shutil.rmtree(part, ignore_errors=True)
        return 1


def settling(loss: np.ndarray, window: int) -> Tuple[float, float]:
    """(change of the mean over the last round, peak-to-peak swing at its end), relative.

    The iteration ends in a small steady wobble, so the last quarter of the round is compared with
    its first quarter by their means: single values say little about a trend.
    """
    if len(loss) < 4 * window:
        return math.inf, math.inf
    last, before = loss[-window:], loss[-4 * window:-3 * window]
    mean = max(abs(float(last.mean())), 1e-12)
    return abs(float(last.mean() - before.mean())) / mean, float(np.ptp(last)) / mean


def solve_case(runner, case_dir: str, mesh: trimesh.Trimesh, ends: Tuple[End, End],
               reynolds: float, cells_across: int, rel_rough: float,
               progress: Callable[[float, str], None]) -> dict:
    """Mesh and solve one case; the result is in case units (rho U^2)."""
    info = build_case(case_dir, mesh, ends, reynolds, cells_across, rel_rough, ITERATIONS)
    progress(0.02, "Meshing the bore")
    runner.run(case_dir, "blockMesh")
    runner.run(case_dir, "surfaceFeatureExtract")
    coverage: Dict[str, float] = {}

    def on_mesh_line(line: str) -> None:
        # The layer table's row: patch, faces, layers wanted, layers grown, thickness, percent.
        row = re.match(r"(wall\w*)\s+\d+\s+\d+\s+\S+\s+\S+\s+([0-9.]+)\s*$", line)
        if row:
            coverage[row.group(1)] = float(row.group(2))

    runner.run(case_dir, "snappyHexMesh", ["-overwrite"], on_line=on_mesh_line)
    runner.run(case_dir, "extrudeMesh")
    cells = recycle_inlet(case_dir)
    if cells > MAX_CELLS:
        raise ValueError(f"this bore needs {cells} cells, over the {MAX_CELLS} limit; simulate "
                         "a shorter section")
    refuse_broken_mesh(runner, case_dir)
    runner.run(case_dir, "potentialFoam")
    ranks = _split(runner, case_dir, solver_ranks())
    control = Path(case_dir) / "system" / "controlDict"
    count = 0

    def on_line(line: str) -> None:
        nonlocal count
        if line.startswith("Time = "):
            count += 1
            progress(min(0.99, 0.15 + 0.85 * count / (ITERATIONS * 3)),
                     f"Solving, iteration {count}")

    window = ITERATIONS // 40      # a quarter of a round: stations are written every 10
    drift = swing = math.inf
    for k in range(1, MAX_ROUNDS + 1):
        if k > 1:
            text = control.read_text(encoding="ascii")
            control.write_text(re.sub(r"\nendTime \d+;", f"\nendTime {ITERATIONS * k};", text),
                               encoding="ascii", newline="\n")
        runner.run(case_dir, "simpleFoam", on_line=on_line, np=ranks)
        rows = {n: read_station(case_dir, n) for n in info.stations}
        length = min(len(v) for v in rows.values())
        if length < 4 * window * k:
            raise FoamError("simpleFoam", -1, f"the run stopped early, at iteration {10 * length}")
        now = loss_from_stations(info, lambda n: rows[n][length - window:length, 1].mean())
        drift, swing = settling(np.array(
            [loss_from_stations(info, lambda n, i=i: rows[n][i, 1])["dp"]
             for i in range(length - 4 * window, length)]), window)
        if drift <= SETTLED and swing <= MAX_SWING:
            break
    y_plus = read_y_plus(case_dir)
    now.update(cells=cells, iterations=count, drift=drift, swing=swing, info=info,
               developed_friction_ratio=(2.0 * now["inlet_gradient"]
                                         / colebrook(reynolds, rel_rough)),
               y_plus=float(y_plus.mean()) if len(y_plus) else None,
               y_plus_off_pct=off_regime_pct(y_plus),
               layer_pct=min(coverage.values(), default=0.0))
    return now


def is_straight(mesh: trimesh.Trimesh, ends: Tuple[End, End]) -> bool:
    """One constant section from inlet to outlet."""
    axis = -ends[0].outward
    off = ends[1].point - ends[0].point
    length = float(off @ axis)
    if ends[1].outward @ axis < 0.9999 or length <= 0.0:
        return False
    area, rim = ends[0].area, ends[0].perimeter
    return (abs(float(mesh.volume) / (area * length) - 1.0) < 0.005
            and abs(float(mesh.area) / (2.0 * area + rim * length) - 1.0) < 0.005)


def checked_shape(mesh: trimesh.Trimesh, ends: Tuple[End, End]) -> Optional[str]:
    """Which of the measured shapes this bore is (a CHECKED_RE key), or None.

    Read from the end planes, the volume and the wall area alone: round 90 degree bends of radius
    1.5 to 3 diameters, and sudden 1:2 expansions and 2:1 contractions.
    """
    if any(4.0 * math.pi * e.area / e.perimeter ** 2 < 0.97 for e in ends):
        return None
    if is_straight(mesh, ends):
        return "straight"
    a, b = ends
    d, ratio = a.diameter, b.diameter / a.diameter
    along, leave, gap = -a.outward, b.outward, b.point - a.point
    if same_size(ends):
        turn = math.acos(max(-1.0, min(1.0, float(along @ leave))))
        if abs(math.degrees(turn) - 90.0) > 3.0:
            return None
        # The end axes meet at the corner; the arc is shorter than going through it by an amount
        # that depends on its radius only.
        legs, miss, *_ = np.linalg.lstsq(np.array([along, leave]).T, gap, rcond=None)
        if legs.min() <= 0.0 or (len(miss) and math.sqrt(float(miss[0])) > 0.02 * d):
            return None
        saved = float(legs.sum()) - float(mesh.volume) / a.area
        radius = saved / (2.0 * math.tan(turn / 2.0) - turn) / d
        return ("bend 1.5" if 1.4 <= radius <= 1.6 else "bend 3" if 1.6 < radius <= 3.15 else None)
    length = float(gap @ along)
    if along @ leave < 0.9998 or np.linalg.norm(gap - length * along) > 0.02 * d:
        return None
    first = (float(mesh.volume) - b.area * length) / (a.area - b.area)    # up to the step
    wall = a.perimeter * first + b.perimeter * (length - first) + abs(b.area - a.area)
    if not 0.0 < first < length or abs((float(mesh.area) - a.area - b.area) / wall - 1.0) > 0.01:
        return None                                                       # tapered, not sudden
    return ("expansion" if 1.95 <= ratio <= 2.05 else
            "contraction" if 1.95 <= 1.0 / ratio <= 2.05 else None)


def run_openfoam_pipe(stl_path: str, inlet: dict, outlet: dict, density_kgm3: float,
                      viscosity_pas: float, mean_velocity_ms: Optional[float] = None,
                      flow_m3s: Optional[float] = None, roughness_mm: float = 0.0,
                      on_progress: Optional[Callable[[dict], None]] = None) -> dict:
    """Turbulent pressure loss of a bore on two meshes, with an error estimate.

    ``inlet`` / ``outlet`` are ``{"point": [mm], "normal": [..]}`` on the flat end caps.
    """
    if (mean_velocity_ms is None) == (flow_m3s is None):
        raise ValueError("give exactly one of mean_velocity_ms or flow_m3s")
    mesh = load_bore(stl_path)
    ends = (find_end(mesh, inlet["point"], inlet["normal"], "inlet"),
            find_end(mesh, outlet["point"], outlet["normal"], "outlet"))
    speed = float(mean_velocity_ms if mean_velocity_ms is not None
                  else flow_m3s / (ends[0].area * 1e-6))
    d_mm = ends[0].diameter
    reynolds = density_kgm3 * speed * d_mm * 1e-3 / viscosity_pas
    ratio = ends[1].area / ends[0].area
    outlet_re = reynolds / ratio * ends[1].diameter / d_mm
    if min(reynolds, outlet_re) < RE_TURBULENT:
        raise ValueError(f"Re is {min(reynolds, outlet_re):.0f} at one end: not fully turbulent. "
                         "Use the built-in solver for laminar flow; no steady model predicts "
                         "Re 2300 to 4000")
    if min(reynolds, outlet_re) < RE_TESTED[0]:
        raise ValueError(f"Re {min(reynolds, outlet_re):.0f} is outside the tested range: no log "
                         f"layer fits a wall function below Re {RE_TESTED[0]:.0f}")
    from services.sim.openfoam import _require_runner

    runner = _require_runner()
    if hasattr(runner, "require_sound"):
        runner.require_sound()
    else:
        from services.sim.foam_check import check_build

        check_build(runner.run)

    solved = []
    for i, (name, across) in enumerate(CELLS.items()):
        share = (0.0, 0.3) if i == 0 else (0.3, 1.0)

        def progress(done: float, text: str) -> None:
            if on_progress is not None:
                pct = 100.0 * (share[0] + (share[1] - share[0]) * done)
                on_progress({"pct": round(pct, 1), "text": f"{name.capitalize()} mesh: {text}"})

        case_dir = tempfile.mkdtemp(prefix="chudware_pipe_")
        try:
            solved.append(solve_case(runner, case_dir, mesh, ends, reynolds, across,
                                     roughness_mm / d_mm, progress))
        finally:
            shutil.rmtree(case_dir, ignore_errors=True)

    scale = density_kgm3 * speed ** 2
    check, best = solved
    kinetic = 0.5 * scale * (1.0 - 1.0 / ratio ** 2)
    dp, dp_check = best["dp"] * scale, check["dp"] * scale
    total, total_check = dp + kinetic, dp_check + kinetic
    straight = is_straight(mesh, ends)
    off_pct = max(best["y_plus_off_pct"], check["y_plus_off_pct"])
    if off_pct > MAX_OFF_REGIME_PCT:
        raise ValueError(f"{off_pct:.0f} % of the wall has its first cell outside y+ 30 to 300, "
                         "where the wall treatment is not valid; the result was discarded")
    mesh_pct = 100.0 * abs(total - total_check) / max(abs(total), 1e-12)
    converged = all(s["drift"] <= SETTLED and s["swing"] <= MAX_SWING for s in solved)
    warnings, caveats = [], []
    shape = checked_shape(mesh, ends)
    low_re, high_re = CHECKED_RE.get(shape, (math.inf, 0.0))
    tested = (0.99 * low_re <= reynolds <= 1.1 * high_re
              and roughness_mm / d_mm <= (0.0011 if straight else 0.0))
    band = BEND_ERROR_PCT if same_size(ends) else AREA_ERROR_PCT
    # What the added outlet leg's friction leaves uncertain, against the fitting's own loss.
    leg_pa = best["leg_friction_error"] * scale
    own = total - (best["inlet_gradient"] * scale * float(mesh.volume) / (ends[0].area * d_mm)
                   if same_size(ends) else 0.0)
    drowned = not straight and leg_pa > MAX_LEG_SHARE * max(own, 0.0)
    leg_pct = 100.0 * leg_pa / max(abs(total), 1e-12)
    # The band is relative to the reference; the error figure is relative to the reported loss.
    model_pct = (max(100.0 * abs(1.0 / (1.0 + e / 100.0) - 1.0) for e in band) if not straight else
                 ROUGH_ERROR_PCT if roughness_mm > 0.0 else STRAIGHT_ERROR_PCT)
    if not tested:
        warnings.append("outside_checked_range")
        caveats.append(
            "No error figure: the solver was compared with references at Re 100000 in smooth round "
            "bores only, on 90 degree bends of radius 1.5 diameters, sudden 1:2 expansions and "
            "2:1 contractions. This case is outside that.")
    elif drowned:
        warnings.append("loss_too_small_to_resolve")
        caveats.append(
            f"No error figure: friction in the {OUTLET_LEG:.0f} diameters of pipe added after the "
            f"fitting is uncertain by {leg_pa:.3g} Pa, too much against the fitting's own loss of "
            f"{own:.3g} Pa.")
    elif straight and roughness_mm > 0.0:
        caveats.append(
            "Friction of a rough wall reads low here: 6.5 % under Colebrook at a sand grain of "
            "0.001 diameters. For a long rough pipe use the friction of piping_solve.")
    elif not straight:
        warnings.append("fitting_loss_approximate")
        if shape.startswith("bend"):
            caveats.append(
                "The fitting's own loss here includes friction along the bend's arc and the extra "
                f"loss in the pipe after it. It was found between {-band[0]:g} % low and "
                f"{band[1]:g} % high against published values. The two bend measurements themselves "
                "disagree: for a radius of 1.5 diameters Coffield (1995) reads 42 % above Ito "
                "(1960, as printed in Crawford et al. 2007) at Re 1e5. The finest mesh tried, 28 "
                "cells across, did not settle; its value in this range is an average. A finer mesh "
                "does not test the wall functions; friction in the straight pipe before the bend "
                "does, and reads 2.4 % under Colebrook.")
        else:
            caveats.append(
                "The fitting's own loss here includes the extra loss in the pipe after it. It was "
                f"found up to {band[1]:g} % high against published values, never low.")
        caveats.append(
            f"Friction in the {OUTLET_LEG:.0f} diameters of pipe added after the fitting is taken "
            f"off; that adds {leg_pct:.1f} % to the error. How well it is known was measured only "
            "in a smooth straight pipe at Re 100000. Size a pump from the high end of the range.")
    tested = tested and not drowned
    if not converged:
        warnings.append("not_converged")
        caveats.append(
            f"The loss did not settle: its mean still moved by "
            f"{100 * max(s['drift'] for s in solved):.1f} % and it swung by "
            f"{100 * max(s['swing'] for s in solved):.1f} %; do not use this value.")
    if mesh_pct > 10.0:
        warnings.append("mesh_dependent")
        caveats.append(f"The two meshes differ by {mesh_pct:.0f} %; the loss is not resolved.")
    if abs(best["developed_friction_ratio"] - 1.0) > 0.12:
        warnings.append("inlet_friction_off")
        caveats.append("Friction in the straight inlet leg is "
                       f"{best['developed_friction_ratio']:.2f} times Colebrook's.")
    if best["layer_pct"] < 90.0:
        warnings.append("wall_layers_incomplete")
        caveats.append(f"Only {best['layer_pct']:.0f} % of the wall layer thickness could be "
                       "meshed; friction is less certain.")
    if best["outlet_recovery_left"] > 0.03 * abs(total / scale):
        warnings.append("wake_not_settled")
        caveats.append("The wake was still recovering at the end of the outlet leg.")
    return {
        "ok": True, "dp_pa": dp, "total_loss_pa": total, "mean_velocity_ms": speed,
        "flow_m3s": speed * ends[0].area * 1e-6, "reynolds": reynolds, "regime": "turbulent",
        "model": "kOmegaSST", "hydraulic_diameter_mm": d_mm, "inlet_area_mm2": ends[0].area,
        "outlet_area_mm2": ends[1].area, "converged": converged,
        "darcy_friction_factor": colebrook(reynolds, roughness_mm / d_mm),
        "accuracy": {
            "rating": ("not_converged" if not converged else
                       "unchecked" if not tested else "verified" if straight else "approximate"),
            "dp_error_pct": round(math.hypot(model_pct, mesh_pct) + leg_pct, 1) if tested else None,
            "mesh_difference_pct": round(mesh_pct, 1),
            **({} if straight or not tested else {
                "fitting_loss_error_pct": list(band), "leg_friction_error_pct": round(leg_pct, 2)}),
            "basis": ("straight-pipe friction against Colebrook" if straight else
                      "bends against Ito (1960, as printed in Crawford et al.) and Coffield (1995); area changes against "
                      "Borda-Carnot and Idelchik")},
        "warnings": warnings, "caveats": caveats,
        "provenance": {
            "engine": "openfoam-internal", "openfoam_version": runner.version(),
            "cells": [s["cells"] for s in solved], "iterations": [s["iterations"] for s in solved],
            "cells_across": list(CELLS.values()), "dp_pa_by_mesh": [dp_check, dp],
            "y_plus_mean": best["y_plus"], "y_plus_off_regime_pct": round(off_pct, 1),
            "wall_layer_pct": best["layer_pct"], "roughness_mm": roughness_mm,
            "inlet_friction_over_colebrook": best["developed_friction_ratio"],
            "added_legs_mm": [leg * d_mm for leg in best["info"].legs],
            "inlet_profile": "recycled developed"},
    }


def solve_bore(native: Callable[[dict], dict], params: dict, emit: Callable[[dict], None],
               required: bool) -> dict:
    """``sim_run_pipe_flow`` with turbulent bends and area changes solved by OpenFOAM.

    The built-in solver measures the bore and evaluates the 1-D estimates; it also solves every
    case it is accurate for.  ``required`` refuses instead of falling back to it.
    """
    from services.sim.foam_runner import get_runner

    with tempfile.TemporaryDirectory(prefix="chudware_bore_") as folder:
        stl = str(Path(folder) / "bore.stl")
        emit({"stage": "measure_bore"})
        survey = native({**params, "survey": True, "shells_stl_path": stl})
        if not survey.get("ok"):
            return survey
        turbulent = survey["reynolds"] >= RE_TURBULENT
        if required and not turbulent:
            return {"ok": False, "reason": "not_turbulent", "hint": (
                f"Re {survey['reynolds']:.0f} is below {RE_TURBULENT:.0f}: use solver=builtin")}

        def refusal(out: dict) -> dict:
            if not out.get("ok") and survey.get("one_d_estimate_pa"):
                out["one_d_estimate_pa"] = survey["one_d_estimate_pa"]    # handbook losses
            return out

        wanted = required or (turbulent and survey["bends_detected"])
        runner = get_runner() if wanted else None
        if not wanted or (runner is None and not required):
            return refusal(native(params))
        section = survey["section_area_mm2"]
        ends = (survey["inlet_area_mm2"], survey["outlet_area_mm2"])
        problem: Optional[str] = None
        if params.get("inlet_profile") == "uniform":
            problem = "OpenFOAM pipe runs use a developed inflow only"
        elif section["min"] < 0.8 * min(ends) or section["max"] > 1.25 * max(ends):
            problem = ("the bore narrows or widens between its ends (an orifice, valve, tee or "
                       "chamber); no such loss has been checked against measurements")
        else:
            try:
                foam = run_openfoam_pipe(
                    stl, params["inlet"], params["outlet"], survey["fluid"]["density_kgm3"],
                    survey["fluid"]["viscosity_pas"], mean_velocity_ms=survey["mean_velocity_ms"],
                    roughness_mm=float(params.get("roughness_mm") or 0.0),
                    on_progress=lambda ev: emit({"stage": "openfoam", **ev}))
            except (ValueError, RuntimeError) as exc:     # FoamError is a RuntimeError
                problem = str(exc)
        if problem is not None:
            if required:
                return {"ok": False, "reason": "openfoam_failed", "hint": problem}
            out = native(params)
            if not out.get("ok"):
                out["hint"] = f"OpenFOAM did not solve this bore: {problem}. " + out["hint"]
            return refusal(out)
    out = {**survey, **foam}
    for key in ("pressure_profile", "probes", "mass_imbalance", "steps", "voxels", "dp_domain_pa",
                "extended_legs"):
        out.pop(key, None)            # they describe the unsolved survey
    out["hint"] = ("dp_pa is the static pressure drop between the inlet and outlet planes, "
                   "total_loss_pa the total-pressure loss; accuracy.dp_error_pct is the estimated "
                   "error")
    if survey.get("one_d_estimate_pa"):
        out["cfd_over_one_d"] = out["total_loss_pa"] / survey["one_d_estimate_pa"]
    out["next_actions"] = ["compare against the 1-D network with piping_verify_cfd"]
    return out
