"""Conjugate heat transfer (CHT) case generation — solid part(s) + surrounding fluid.

True CHT couples heat *conduction inside the solid part* to *convection in the fluid* — the
right model for electronics cooling, heat sinks, and any "how hot does this part get?" question
where the part's own conductivity matters.

Workflow:

  1. blockMesh           background box (metres), sized like the aero case.
  2. surfaceFeatureExtract / snappyHexMesh   mesh the box, tag the cells *inside* each solid as
     its own cellZone, and grow boundary layers on both sides of every solid surface.
  3. splitMeshRegions -cellZones   split into a ``fluid`` region and one region per solid,
     with auto-generated coupled interface patches ``fluid_to_<name>`` / ``<name>_to_fluid``.
  4. chtMultiRegionSimpleFoam   iterate flow and heat to the steady state, with a volumetric
     heat source in each powered solid.

MULTI-SOLID SEAM (board/enclosure handoff): ``build_cht_case`` accepts a ``solids``
list — one entry per solid region::

    solids=[{"name": "board", "stl_path": ".../board.stl", "kappa_w_mk": 8.0,  "power_w": 0.0},
            {"name": "u1",    "stl_path": ".../u1.stl",    "kappa_w_mk": 60.0, "power_w": 3.5}]

Each entry is a watertight solid STL in world millimetres (same frame for all entries),
``kappa_w_mk`` its thermal conductivity, ``power_w`` an absolute volumetric heat source in
watts (0 = passive conductor).  Names are sanitized to the OpenFOAM word charset and must be
unique.  When ``solids`` is omitted the legacy single-solid form is synthesized from
``stl_path`` / ``solid_kappa`` / ``power_w`` (region name ``part``), so existing callers are
unchanged.

``build_cht_case`` writes the whole case and returns a :class:`CHTInfo`; ``services.sim.openfoam``
drives the utilities and ``services.sim.foam_post`` reads the solid temperature back.
"""

from __future__ import annotations

import dataclasses
import math
import re
from pathlib import Path
from typing import List, Optional, Tuple

import numpy as np
import trimesh

from services.sim.foam_case import (
    _LAYER_FINAL, _LAYER_GROWTH, _NUT_RATIO, _PRESETS, _PROC, _TURB_INTENSITY, _align_to_x,
    _compose_flow_dir, _header, _projected_area_mm2, _w, _write_blockmesh, _write_decompose,
    _write_fields_thermal, _write_fv_schemes_thermal, _write_fv_solution_thermal, _write_g,
    _write_mesh_quality, _write_thermo, _write_turbulence, MeshPlan, fluid_properties, plan_mesh)

#: Cells wanted through the thickness of every solid, within its refinement limit.
_SOLID_CELLS = 3.0
_SOLID_MAX_EXTRA = 5

_WORD_RE = re.compile(r"[^A-Za-z0-9_]")


def _sanitize_region(name: str) -> str:
    w = re.sub(r"_+", "_", _WORD_RE.sub("_", str(name))).strip("_") or "solid"
    if w[0].isdigit():
        w = "s_" + w
    if w == "fluid":
        w = "solid_fluid"          # 'fluid' is reserved for the fluid region
    return w


@dataclasses.dataclass
class CHTInfo:
    case_dir: str
    R: np.ndarray
    scale_m: float
    speed_mps: float
    reynolds: float
    char_len_m: float
    frontal_area_mm2: float
    power_w: float                      # TOTAL dissipated power across all solids
    solid_kappa: float                  # first solid's kappa (legacy display)
    inlet_temp_k: float
    iters: int
    mesh: MeshPlan
    fluid_region: str = "fluid"
    solid_region: str = "part"          # first/primary solid region (legacy)
    interface_fluid: str = "fluid_to_part"
    interface_solid: str = "part_to_fluid"
    app: str = "chtMultiRegionSimpleFoam"
    thermal: bool = True
    conjugate: bool = True
    n_proc: int = 1
    turbulence: str = "kOmegaSST"
    # Multi-solid seam: every solid region, in build order.
    solid_regions: Tuple[str, ...] = ("part",)
    solids: Tuple[dict, ...] = ()       # normalized {name, kappa_w_mk, power_w} per region

    def world_mm_to_case_m(self, pts_mm: np.ndarray) -> np.ndarray:
        p = np.asarray(pts_mm, dtype=np.float64).reshape(-1, 3)
        return (self.R @ p.T).T * self.scale_m

    def case_m_to_world_mm(self, pts_m: np.ndarray) -> np.ndarray:
        p = np.asarray(pts_m, dtype=np.float64).reshape(-1, 3)
        return (self.R.T @ (p / self.scale_m).T).T


def _normalize_solids(stl_path: Optional[str], solids: Optional[List[dict]],
                      solid_kappa: float, power_w: float) -> List[dict]:
    if not solids:
        if not stl_path:
            raise ValueError("build_cht_case needs stl_path or a non-empty solids list")
        solids = [{"name": "part", "stl_path": stl_path,
                   "kappa_w_mk": solid_kappa, "power_w": power_w}]
    if not isinstance(solids, list) or not solids:
        raise ValueError("solids must be a non-empty list")
    out: List[dict] = []
    seen: set = set()
    for i, s in enumerate(solids):
        if not isinstance(s, dict):
            raise ValueError("each CHT solid must be a mapping")
        name = _sanitize_region(s.get("name") or f"solid{i}")
        if name in seen:
            raise ValueError(f"duplicate CHT solid region name {name!r}")
        seen.add(name)
        sp = s.get("stl_path")
        if not sp:
            raise ValueError(f"CHT solid {name!r} has no stl_path")
        kappa = float(s.get("kappa_w_mk", s.get("kappa", solid_kappa)))
        heat = float(s.get("power_w", power_w if len(solids) == 1 else 0.0))
        density = float(s.get("density_kgm3", 2700.0))
        cp = float(s.get("specific_heat_j_kgk", s.get("cp_j_kgk", 900.0)))
        if (not all(math.isfinite(v) for v in (kappa, heat, density, cp)) or
                kappa <= 0.0 or density <= 0.0 or cp <= 0.0 or heat < 0.0):
            raise ValueError(
                f"CHT solid {name!r} needs positive finite conductivity, density and heat "
                "capacity, and non-negative power")
        out.append({"name": name, "stl_path": str(sp), "kappa_w_mk": kappa,
                    "power_w": heat, "density_kgm3": density,
                    "specific_heat_j_kgk": cp})
    return out


def build_cht_case(case_dir: str, stl_path: Optional[str] = None,
                   direction=(1.0, 0.0, 0.0), speed_mps: float = 5.0,
                   preset: str = "coarse", aoa_deg: float = 0.0, sideslip_deg: float = 0.0,
                   fluid: Optional[dict] = None, inlet_temp_c: float = 20.0,
                   solid_kappa: float = 200.0, power_w: float = 20.0,
                   solids: Optional[List[dict]] = None, n_proc: int = 1,
                   max_iters: Optional[int] = None) -> CHTInfo:
    """Write a complete chtMultiRegionSimpleFoam case; return its :class:`CHTInfo`.

    Single solid: pass ``stl_path`` (+ ``solid_kappa`` / ``power_w``) as before.
    Multi solid: pass ``solids=[{name, stl_path, kappa_w_mk, power_w}, ...]``.
    """
    if preset not in _PRESETS:
        raise ValueError(f"unknown OpenFOAM preset {preset!r}")
    pre = _PRESETS[preset]
    case = Path(case_dir)
    vals = [speed_mps, aoa_deg, sideslip_deg, inlet_temp_c]
    if not all(math.isfinite(float(v)) for v in vals) or float(speed_mps) <= 0.0:
        raise ValueError("CHT speed must be positive; angles and inlet temperature must be finite")
    speed_mps = float(speed_mps)
    aoa_deg = float(aoa_deg)
    sideslip_deg = float(sideslip_deg)
    inlet_temp_c = float(inlet_temp_c)
    d = np.asarray(direction, dtype=np.float64)
    if d.shape != (3,) or not np.isfinite(d).all() or np.linalg.norm(d) <= 1e-12:
        raise ValueError("direction must be a finite non-zero 3-vector")
    f = fluid_properties(fluid)
    nu = f["kinematic_visc_m2s"]
    Tin = float(inlet_temp_c) + 273.15
    if not math.isfinite(Tin) or Tin <= 0.0:
        raise ValueError("CHT inlet temperature must be above absolute zero")
    sol = _normalize_solids(stl_path, solids, solid_kappa, power_w)
    names = [s["name"] for s in sol]
    total_w = sum(s["power_w"] for s in sol)
    if not math.isfinite(total_w) or total_w <= 0.0:
        raise ValueError("CHT case needs a finite positive total heat source")

    flow_dir = _compose_flow_dir(d, float(aoa_deg), float(sideslip_deg))

    # Load every solid, force watertight, rotate ALL with the same alignment R (from the
    # combined geometry) so the shared frame transform in CHTInfo holds for all regions.
    meshes: List[trimesh.Trimesh] = []
    for s in sol:
        m = trimesh.load(s["stl_path"], force="mesh")
        if not isinstance(m, trimesh.Trimesh):
            raise ValueError(f"STL {s['stl_path']} did not load as a single mesh")
        if m.vertices.size == 0 or m.faces.size == 0 or not np.isfinite(m.vertices).all():
            raise ValueError(f"STL {s['stl_path']} is empty or contains non-finite vertices")
        if not m.is_watertight:
            raise ValueError(f"STL {s['stl_path']} must be watertight for a CHT solid region")
        meshes.append(m)
    combined = trimesh.util.concatenate(meshes) if len(meshes) > 1 else meshes[0]
    _, R = _align_to_x(combined, flow_dir)
    T4 = np.eye(4)
    T4[:3, :3] = R
    aligned_all = combined.copy()
    aligned_all.apply_transform(T4)
    aligned: List[trimesh.Trimesh] = []
    for m in meshes:
        a = m.copy()
        a.apply_transform(T4)
        aligned.append(a)

    bb_min, bb_max = aligned_all.bounds
    size = bb_max - bb_min
    longest = float(np.max(size))
    if not math.isfinite(longest) or longest <= 1e-9:
        raise ValueError("CHT geometry has a degenerate bounding box")
    char_len_m = longest * 1e-3
    reynolds = speed_mps * char_len_m / nu

    frontal_mm2 = _projected_area_mm2(aligned_all)
    plan = plan_mesh(aligned_all, frontal_mm2, speed_mps, nu, preset)

    # Per-solid inside seed = its centroid (in metres); fluid seed = upstream of everything.
    seeds_m: List[Tuple[str, Tuple[float, float, float]]] = []
    tri = case / "constant" / "triSurface"
    tri.mkdir(parents=True, exist_ok=True)
    for s, a in zip(sol, aligned):
        c = a.center_mass if a.is_watertight else a.bounds.mean(axis=0)
        seeds_m.append((s["name"], tuple(float(x) for x in np.asarray(c, float) * 1e-3)))
        am = a.copy()
        am.apply_scale(1e-3)
        am.export(str(tri / f"{s['name']}.stl"))
    U = float(speed_mps)
    k0 = 1.5 * (_TURB_INTENSITY * U) ** 2
    om0 = k0 / (_NUT_RATIO * nu)
    iters = pre["iters"] if max_iters is None else min(pre["iters"], int(max_iters))

    _write_blockmesh(case, plan.box_min, plan.box_max, *plan.cells)
    _write_cht_snappy(case, plan, [_solid_level(plan, a) for a in aligned], names, seeds_m)
    _write_overlap_fix(case, plan, names)
    _write_cht_surface_features(case, names)
    _write_mesh_quality(case)
    _write_top_mesh_dicts(case)
    _write_region_properties(case, names)
    _write_decompose(case, n_proc)
    pressure = _write_thermo(case, f, Tin, "fluid")
    _write_turbulence(case, "constant/fluid")
    _write_no_radiation(case, names)
    # World is Z-up; the parts were rotated world->case by R, so gravity is too.
    g = tuple((R @ np.array([0.0, 0.0, -9.81])).tolist())
    for loc in ("constant", "constant/fluid"):
        _write_g(case, g, loc)
    _write_control_dict(case, iters)
    _write_fv_schemes_thermal(case, "system/fluid")
    # Damping the energy equation slows the solids' approach to their final temperature most.
    _write_fv_solution_thermal(case, "system/fluid", h_relax=0.98)
    _write_fields_thermal(
        case / "0" / "fluid", "0/fluid", U, k0, om0, Tin, pressure, '"fluid_to_.*"',
        _coupled(Tin, "fluidThermo"))
    for s in sol:
        _write_solid_constant(case, s["name"], s["kappa_w_mk"],
                              s["density_kgm3"], s["specific_heat_j_kgk"])
        _write_solid_system(case, s["name"], s["power_w"])
        _write_solid_fields(case, s["name"], Tin, pressure)

    first = names[0]
    return CHTInfo(
        case_dir=str(case), R=R, scale_m=1e-3, speed_mps=U, reynolds=reynolds,
        char_len_m=char_len_m, frontal_area_mm2=frontal_mm2, power_w=total_w,
        solid_kappa=sol[0]["kappa_w_mk"], inlet_temp_k=Tin, iters=iters, mesh=plan, n_proc=n_proc,
        solid_region=first, interface_fluid=f"fluid_to_{first}",
        interface_solid=f"{first}_to_fluid",
        solid_regions=tuple(names),
        solids=tuple({"name": s["name"], "kappa_w_mk": s["kappa_w_mk"],
                      "power_w": s["power_w"], "density_kgm3": s["density_kgm3"],
                      "specific_heat_j_kgk": s["specific_heat_j_kgk"]} for s in sol),
    )


# --------------------------------------------------------------------------- mesh dicts

def _solid_level(plan: MeshPlan, mesh_mm: trimesh.Trimesh) -> int:
    """Refinement level that puts a few cells through this solid's thickness (2V/A)."""
    thickness = 2e-3 * abs(float(mesh_mm.volume)) / float(mesh_mm.area)
    extra = math.ceil(math.log2(max(_SOLID_CELLS * plan.h_surf / thickness, 1.0)))
    return plan.level + min(extra, _SOLID_MAX_EXTRA)


def _write_overlap_fix(case: Path, plan: MeshPlan, names: List[str]) -> None:
    """Give the volume shared by overlapping solids to one of them.

    Electronics models sink each component slightly into the board so that the two touch. Once
    the grid resolves that overlap, snappyHexMesh leaves it in the fluid zone as a sealed
    pocket, and the case cannot be split into regions.
    """
    seed = "({:.10g} {:.10g} {:.10g})".format(*plan.seed)
    steps = [
        ("outer", "cellSet", "new", "source zoneToCell; zone fluid;"),
        ("pocket", "cellSet", "new", "source cellToCell; set outer;"),
        ("outer", "cellSet", "subset", f"source regionToCell; set outer; insidePoints ({seed});"),
        ("pocket", "cellSet", "subtract", "source cellToCell; set outer;"),
    ]
    for n in names:
        steps += [
            (f"in_{n}", "cellSet", "new", "source cellToCell; set pocket;"),
            (f"in_{n}", "cellSet", "subset",
             f'source surfaceToCell; file "constant/triSurface/{n}.stl"; outsidePoints ({seed}); '
             "includeCut true; includeInside true; includeOutside false; nearDistance -1; "
             "curvature -100;"),
            (n, "cellZoneSet", "add", f"source setToCellZone; set in_{n};"),
            ("pocket", "cellSet", "subtract", f"source cellToCell; set in_{n};"),
        ]
    steps.append(("fluid", "cellZoneSet", "new", "source setToCellZone; set outer;"))
    _w(case / "system" / "topoSetDict", _header("dictionary", "topoSetDict", "system") +
       "actions\n(\n" + "".join(f"    {{ name {n}; type {t}; action {a}; {src} }}\n"
                                for n, t, a, src in steps) + ");\n")


def _write_cht_surface_features(case: Path, names: List[str]) -> None:
    body = _header("dictionary", "surfaceFeatureExtractDict", "system")
    for n in names:
        body += (f"{n}.stl\n{{\n"
                 "    extractionMethod    extractFromSurface;\n"
                 "    extractFromSurfaceCoeffs { includedAngle 150; }\n"
                 "    writeObj            no;\n}\n")
    _w(case / "system" / "surfaceFeatureExtractDict", body)


def _layer_controls(patches: str, quality: str = "meshQualityDict") -> str:
    """Prism-layer and quality sections of a snappyHexMeshDict."""
    return (
        "addLayersControls\n{\n    relativeSizes true;\n    layers\n    {\n" + f"        {patches}\n" + "    }\n"
        f"    expansionRatio {_LAYER_GROWTH};\n    finalLayerThickness {_LAYER_FINAL};\n"
        "\n    minThickness 0.05;\n    nGrow 0;\n    featureAngle 100;\n"
        "    nRelaxIter 5;\n    nSmoothSurfaceNormals 1;\n    nSmoothNormals 3;\n    nSmoothThickness 10;\n"
        "    maxFaceThicknessRatio 0.5;\n    maxThicknessToMedialRatio 0.3;\n    minMedialAxisAngle 90;\n"
        "    nBufferCellsNoExtrude 0;\n    nLayerIter 50;\n}\n\n"
        f"meshQualityControls\n{{\n    #include \"{quality}\"\n}}\n\n"
        "writeFlags ( scalarLevels );\nmergeTolerance 1e-6;\n"
    )


def _write_cht_snappy(case: Path, plan: MeshPlan, solid_levels: List[int], names: List[str],
                      seeds_m: List[Tuple[str, Tuple[float, float, float]]]) -> None:
    fx, fy, fz = plan.seed
    geom = "".join(f'    {n} {{ type triSurfaceMesh; file "{n}.stl"; }}\n' for n in names)
    feats = " ".join(f'{{ file "{n}.eMesh"; level {lv}; }}' for n, lv in zip(names, solid_levels))
    levels = " ".join(f"({d:.6g} {lv})" for d, lv in plan.distances)
    regions = "".join(f"        {n} {{ mode distance; levels ({levels}); }}\n" for n in names)
    surfs = ""
    for (n, (sx, sy, sz)), lv in zip(seeds_m, solid_levels):
        surfs += (f"        {n}\n        {{\n"
                  f"            level ({lv} {lv});\n"
                  f"            faceZone {n};\n            cellZone {n};\n"
                  "            cellZoneInside insidePoint;\n"
                  f"            insidePoint ({sx:.6g} {sy:.6g} {sz:.6g});\n        }}\n")
    multi = "true" if len(names) > 1 else "false"
    body = _header("dictionary", "snappyHexMeshDict", "system") + (
        "castellatedMesh true;\nsnap true;\naddLayers false;\n\n"
        "geometry\n{\n" + geom + "}\n\n"
        "castellatedMeshControls\n{\n    maxLocalCells 3000000;\n    maxGlobalCells 8000000;\n"
        "    minRefinementCells 10;\n    maxLoadUnbalance 0.10;\n    nCellsBetweenLevels 3;\n"
        f"    features ( {feats} );\n"
        "    refinementSurfaces\n    {\n" + surfs + "    }\n"
        "    resolveFeatureAngle 30;\n    refinementRegions\n    {\n" + regions + "    }\n"
        f"    locationsInMesh ( (( {fx:.10g} {fy:.10g} {fz:.10g} ) fluid) );\n"
        "    allowFreeStandingZoneFaces false;\n}\n\n"
        "snapControls\n{\n    nSmoothPatch 3;\n    tolerance 2.0;\n    nSolveIter 50;\n"
        "    nRelaxIter 5;\n    nFeatureSnapIter 10;\n    implicitFeatureSnap false;\n"
        f"    explicitFeatureSnap true;\n    multiRegionFeatureSnap {multi};\n}}\n\n"
        + _layer_controls("")
    )
    _w(case / "system" / "snappyHexMeshDict", body)

    # Boundary layers go into the fluid region once it has been split off: solids then keep
    # their own even cells, which the solid-to-solid contacts need to conduct properly.
    _w(case / "system" / "fluid" / "snappyHexMeshDict",
       _header("dictionary", "snappyHexMeshDict", "system/fluid") +
       "castellatedMesh false;\nsnap false;\naddLayers true;\n\ngeometry { }\n"
       "castellatedMeshControls\n{\n    maxLocalCells 3000000;\n    maxGlobalCells 8000000;\n"
       "    minRefinementCells 10;\n    nCellsBetweenLevels 3;\n    features ( );\n"
       "    refinementSurfaces { }\n    resolveFeatureAngle 30;\n    refinementRegions { }\n"
       f"    locationInMesh ( {fx:.10g} {fy:.10g} {fz:.10g} );\n"
       "    allowFreeStandingZoneFaces false;\n}\n\n"
       "snapControls { nSmoothPatch 3; tolerance 2.0; nSolveIter 50; nRelaxIter 5; }\n\n" +
       _layer_controls(f'"fluid_to_.*" {{ nSurfaceLayers {plan.layers}; }}',
                       "../meshQualityDict"))


# --------------------------------------------------------------------------- constant/

def _write_region_properties(case: Path, names: List[str]) -> None:
    _w(case / "constant" / "regionProperties", _header("dictionary", "regionProperties", "constant") +
       "regions\n(\n    fluid (fluid)\n    solid (" + " ".join(names) + ")\n);\n")


def _write_no_radiation(case: Path, names: List[str]) -> None:
    for reg in ("fluid", *names):
        _w(case / "constant" / reg / "radiationProperties",
           _header("dictionary", "radiationProperties", "constant/" + reg) +
           "radiation off;\nradiationModel none;\n")


def _write_solid_constant(case: Path, name: str, kappa: float,
                          density: float, cp: float) -> None:
    _w(case / "constant" / name / "thermophysicalProperties",
       _header("dictionary", "thermophysicalProperties", f"constant/{name}") +
       "thermoType\n{\n    type heSolidThermo;\n    mixture pureMixture;\n"
       "    transport constIso;\n    thermo hConst;\n    equationOfState rhoConst;\n"
       "    specie specie;\n    energy sensibleEnthalpy;\n}\n"
       "mixture\n{\n"
       f"    transport {{ kappa {kappa:.8g}; }}\n"
       "    specie { molWeight 1; }\n"
       f"    thermodynamics {{ Hf 0; Cp {cp:.8g}; }}\n"
       f"    equationOfState {{ rho {density:.8g}; }}\n"
       "}\n")


# --------------------------------------------------------------------------- system/

def _write_control_dict(case: Path, iters: int) -> None:
    _w(case / "system" / "controlDict", _header("dictionary", "controlDict", "system") +
       "application chtMultiRegionSimpleFoam;\nstartFrom startTime; startTime 0; "
       f"stopAt endTime;\nendTime {iters}; deltaT 1; writeControl timeStep; "
       f"writeInterval {iters}; purgeWrite 2;\n"
       "writeFormat binary; writePrecision 10; runTimeModifiable true;\n"
       "functions\n{\n    wallHeatFlux\n    {\n        type wallHeatFlux;\n"
       "        libs (\"libfieldFunctionObjects.so\");\n        region fluid;\n"
       "        writeControl writeTime;\n        patches (\"fluid_to_.*\");\n    }\n}\n")


def _write_top_fvsolution(case: Path) -> None:
    _w(case / "system" / "fvSolution", _header("dictionary", "fvSolution", "system") +
       "solvers { }\nSIMPLE { }\n")


def _write_top_mesh_dicts(case: Path) -> None:
    """Minimal top-level system/fvSchemes (+fvSolution) so blockMesh/snappy run on the
    combined mesh before splitMeshRegions creates the per-region dirs."""
    _w(case / "system" / "fvSchemes", _header("dictionary", "fvSchemes", "system") +
       "ddtSchemes { default steadyState; }\ngradSchemes { default Gauss linear; }\n"
       "divSchemes { default none; }\nlaplacianSchemes { default Gauss linear corrected; }\n"
       "interpolationSchemes { default linear; }\nsnGradSchemes { default corrected; }\n")
    _write_top_fvsolution(case)


def _write_solid_system(case: Path, name: str, power_w: float) -> None:
    # The full non-orthogonal correction is explicit and runs away through the coupled wall on a
    # snapped mesh once the film coefficient is high, so it is limited.
    _w(case / "system" / name / "fvSchemes", _header("dictionary", "fvSchemes", "system/" + name) +
       "ddtSchemes { default steadyState; }\ngradSchemes { default Gauss linear; }\n"
       "divSchemes { default none; }\nlaplacianSchemes { default Gauss linear limited 0.33; }\n"
       "interpolationSchemes { default linear; }\nsnGradSchemes { default limited 0.33; }\n")
    _w(case / "system" / name / "fvSolution", _header("dictionary", "fvSolution", "system/" + name) +
       'solvers\n{\n    h { solver PCG; preconditioner DIC; tolerance 1e-7; relTol 0.01; }\n}\n'
       'SIMPLE { nNonOrthogonalCorrectors 0; }\nrelaxationFactors { equations { h 1; } }\n')
    # Volumetric heat source dissipating `power_w` watts (absolute) across this solid.
    if power_w > 0.0:
        _w(case / "system" / name / "fvOptions", _header("dictionary", "fvOptions", "system/" + name) +
           "heatSource\n{\n    type scalarSemiImplicitSource;\n    selectionMode all;\n"
           f"    volumeMode absolute;\n    injectionRateSuSp {{ h ({power_w:.6g} 0); }}\n}}\n")
    else:
        _w(case / "system" / name / "fvOptions",
           _header("dictionary", "fvOptions", "system/" + name) + "// passive solid - no heat source\n")


# --------------------------------------------------------------------------- 0/

def _coupled(t0: float, kappa: str) -> str:
    return (f"type compressible::turbulentTemperatureRadCoupledMixed; Tnbr T; kappaMethod {kappa}; "
            f"qrNbr none; qr none; value uniform {t0:.8g};")


def _write_solid_fields(case: Path, name: str, t0: float, pressure: float) -> None:
    z = case / "0" / name
    # A solid can touch the fluid AND other solids (board/component stacks): the regex
    # catch-all covers the fluid interface and every auto-generated inter-solid patch
    # (`<name>_to_<other>`) with the same coupled BC.
    _w(z / "T", _header("volScalarField", "T", "0/" + name) +
       f"dimensions [0 0 0 1 0 0 0];\ninternalField uniform {t0:.8g};\nboundaryField\n{{\n"
       f'    "{name}_to_.*" {{ {_coupled(t0, "solidThermo")} }}\n' + _PROC + "}\n")
    _w(z / "p", _header("volScalarField", "p", "0/" + name) +
       f"dimensions [1 -1 -2 0 0 0 0];\ninternalField uniform {pressure:.10g};\nboundaryField\n{{\n"
       f'    "{name}_to_.*" {{ type calculated; value uniform {pressure:.10g}; }}\n' + _PROC + "}\n")
