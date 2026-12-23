"""Generate an OpenFOAM case directory for an external-aero RANS run.

Given a part STL (mm, world space), a flow direction, and a speed, this writes a complete
OpenFOAM case that meshes the part inside a wind-tunnel domain (blockMesh background +
snappyHexMesh body-fitted refinement *with prism boundary layers*) and solves steady
incompressible RANS (``simpleFoam``, k-ω SST).

Coordinate and domain conventions match ``services/sim/lbm.py``:

* Flow direction is composed from base-axis + AoA + sideslip via ``lbm._compose_flow_dir``.
* The part is rotated so the flow runs along +X (``lbm._align_to_x``); the background box is
  then axis-aligned with inlet on -X, outlet on +X, slip on the four lateral faces.
* Domain padding mirrors the LBM wind tunnel: ≈1× longest-axis upstream, 3× downstream,
  1× lateral each side.

Units: the OpenFOAM case works entirely in **metres** (STL pre-scaled mm→m), so ``speed_mps``
and ``nu`` (m²/s) give the correct Reynolds number directly.

``build_case`` returns a :class:`CaseInfo` carrying the forward transform (world-mm → case-m)
and reference quantities the post-processor needs to turn coefficients into forces and to map
OpenFOAM surface pressure back onto the world-space overlay.
"""

from __future__ import annotations

import dataclasses
import math
from pathlib import Path
from typing import Dict, Optional, Tuple

import numpy as np
import trimesh

from services.sim.lbm import _align_to_x, _compose_flow_dir

# Per-preset mesh + solver budget.
#   n         surface cells across the part's middle bounding-box dimension (chord of a wing,
#             diameter of a tube, side of a cube); each preset is 1.5x finer than the last.
#   max_surf  cap on surface cells, so a long thin part stays affordable.
#   iters     SIMPLE iteration cap (a run stops as soon as its forces have settled).
_PRESETS = {
    "coarse": {"n": 24, "max_surf": 14_000, "iters": 1200},
    "medium": {"n": 36, "max_surf": 32_000, "iters": 1800},
    "fine":   {"n": 54, "max_surf": 72_000, "iters": 2500},
    "xfine":  {"n": 81, "max_surf": 160_000, "iters": 3500},
}

_CMU = 0.09                 # k-omega/k-epsilon model constant
# Clean-air free stream: 0.5 % turbulence with an eddy viscosity equal to the molecular one.
_TURB_INTENSITY = 0.005
_NUT_RATIO = 1.0

# Domain. The walls of the computational box act like wind-tunnel walls: a face-on cube in a
# box three sides wide (11 % blockage) reads 1.59 against 1.05 measured in free air.
_LATERAL_PAD = 6.0          # box side clearance in sqrt(frontal area)
_UPSTREAM_PAD = 6.0
_DOWNSTREAM_PAD = 12.0

_LAYER_GROWTH = 1.3
_MIN_LAYERS, _MAX_LAYERS = 3, 10
_MAX_EXTRA = 2              # extra refinement levels allowed at edges and tight curvature
_LAYER_FINAL = 0.4          # last prism layer height / local surface cell


@dataclasses.dataclass
class CaseInfo:
    """Everything the runner + post-processor need that isn't on disk."""
    case_dir: str
    R: np.ndarray               # (3,3) world-mm -> aligned rotation (flow -> +X)
    scale_m: float              # mm -> m (always 1e-3); case-m = (R @ world_mm) * scale_m
    speed_mps: float
    rho_kgm3: float
    nu_m2s: float
    reynolds: float
    char_len_m: float
    frontal_area_mm2: float
    ref_area_mm2: float
    drag_dir: Tuple[float, float, float]   # +X in case space
    lift_dir: Tuple[float, float, float]   # +Z in case space (world up-ish after align)
    side_dir: Tuple[float, float, float]   # +Y in case space
    iters: int
    n_proc: int
    preset: str = "coarse"
    part_patch: str = "part"
    # Thermal (buoyantSimpleFoam) extras — defaults describe a pure-aero (simpleFoam) case.
    app: str = "simpleFoam"
    thermal: bool = False
    mesh: Optional["MeshPlan"] = None
    turbulence: str = "kOmegaSST"
    inlet_temp_k: float = 293.15
    wall_power_w: float = 0.0          # total imposed wall heat (flux and power walls)
    plan_area_mm2: float = 0.0         # silhouette seen from above (case +Z)
    size_mm: Tuple[float, float, float] = (0.0, 0.0, 0.0)   # along the flow, across, up
    wall_temp_k: float = 0.0           # >0 when the part wall is a fixed-temperature BC
    g_case: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    # Weight of the displaced fluid (N, case axes). The solver's pressure includes the
    # hydrostatic part, which is not an aerodynamic force, so it is taken off drag and lift.
    buoyancy_n: Tuple[float, float, float] = (0.0, 0.0, 0.0)

    def world_mm_to_case_m(self, pts_mm: np.ndarray) -> np.ndarray:
        """Map world-space mm points into the OpenFOAM case (aligned, metres)."""
        p = np.asarray(pts_mm, dtype=np.float64).reshape(-1, 3)
        return (self.R @ p.T).T * self.scale_m

    def case_m_to_world_mm(self, pts_m: np.ndarray) -> np.ndarray:
        """Inverse: OpenFOAM case (aligned, metres) -> world mm (for streamline overlays)."""
        p = np.asarray(pts_m, dtype=np.float64).reshape(-1, 3)
        return (self.R.T @ (p / self.scale_m).T).T


# --------------------------------------------------------------------------- mesh plan

@dataclasses.dataclass
class MeshPlan:
    """Domain box, background grid, surface refinement and prism layers for one case (metres)."""
    box_min: np.ndarray
    box_max: np.ndarray
    cells: Tuple[int, int, int]
    level: int                  # surface refinement level
    level_max: int              # level at edges and strong curvature
    h_surf: float               # surface cell size
    distances: Tuple[Tuple[float, int], ...]   # (distance from the part, level)
    wake: Tuple[Tuple[float, float, float], Tuple[float, float, float], int]
    layers: int
    first_cell: float           # intended height of the wall cell
    blockage: float             # frontal area / box cross-section
    capped: bool                # surface cells were enlarged to stay in budget

    @property
    def seed(self) -> Tuple[float, float, float]:
        """A point in the fluid, near the inlet and off every cell face."""
        f = np.array([0.0137, 0.4871, 0.5217])
        return tuple(self.box_min + f * (self.box_max - self.box_min))


def friction_velocity(speed: float, length: float, nu: float) -> float:
    """Flat-plate friction velocity at the end of ``length`` (larger of laminar/turbulent)."""
    re = max(speed * length / nu, 1.0)
    return speed * math.sqrt(0.5 * max(0.664 / math.sqrt(re), 0.0576 * re ** -0.2))


def plan_mesh(mesh_mm: trimesh.Trimesh, frontal_mm2: float, speed: float, nu: float,
              preset: str, coarsen: float = 1.0) -> MeshPlan:
    """Size the domain and grid from the flow-aligned part (mm)."""
    pre = _PRESETS[preset]
    lo, hi = np.asarray(mesh_mm.bounds) * 1e-3
    size = hi - lo
    mid = float(np.sort(size)[1])
    longest = float(size.max())
    root_a = math.sqrt(frontal_mm2) * 1e-3
    area = float(mesh_mm.area) * 1e-6

    h = coarsen * mid / pre["n"]
    h_budget = coarsen * math.sqrt(area / pre["max_surf"])
    capped = h_budget > h
    h = max(h, h_budget)

    lateral = max(_LATERAL_PAD * root_a, longest)
    pads_lo = np.array([max(_UPSTREAM_PAD * root_a, longest), lateral, lateral])
    pads_hi = np.array([max(_DOWNSTREAM_PAD * root_a, 2.0 * longest), lateral, lateral])
    box = size + pads_lo + pads_hi

    # Background cells: the surface size times a power of two, at least 12 across the box.
    level = max(1, int(math.floor(math.log2(min(max(mid, root_a), box.min() / 12.0) / h))))
    h0 = h * 2 ** level
    cells = np.maximum(4, np.ceil(box / h0)).astype(int)
    grow = 0.5 * (cells * h0 - box)
    # Never let flat faces of the part lie on grid planes: snappyHexMesh then finds no cell
    # that the surface cuts, and the part silently disappears from the mesh.
    shift = h * np.array([0.31, 0.37, 0.43])
    box_min, box_max = lo - pads_lo - grow + shift, hi + pads_hi + grow + shift

    # Edges and tight curvature: resolve the thickness (2V/A) of thin parts such as wings.
    thickness = 2.0 * abs(float(mesh_mm.volume)) * 1e-9 / area
    # Counted on the coarse preset's surface cells for every preset and for the check mesh: a
    # count of its own would drop a level on "fine" and make its edges coarser than "medium"'s.
    rough = _PRESETS["coarse"]
    h_rough = max(mid / rough["n"], math.sqrt(area / rough["max_surf"]))
    extra = int(np.clip(math.ceil(math.log2(max(6.0 * h_rough / thickness, 1.0))), 1, _MAX_EXTRA))

    # Prism layers, aimed at y+ = 1 on the wall cell. Where that would take more than
    # _MAX_LAYERS the wall cell is thicker and the all-y+ wall treatment carries the rest:
    # flat-plate friction stays within 9 % of the turbulent correlation from y+ 5 to 120.
    first = 2.0 * nu / friction_velocity(speed, float(size[0]), nu)
    final = _LAYER_FINAL * h
    layers = 1 + round(math.log(max(final / first, 1.0)) / math.log(_LAYER_GROWTH))
    layers = int(np.clip(layers, _MIN_LAYERS, _MAX_LAYERS))
    first = final / _LAYER_GROWTH ** (layers - 1)

    distances = tuple((d * mid, lv) for d, lv in
                      ((0.12, level), (0.4, level - 1), (1.2, level - 2)) if lv > 0)
    rear = float(hi[0])
    m = 0.25 * root_a
    wake = ((float(lo[0]) - m, float(lo[1]) - m, float(lo[2]) - m),
            (rear + 4.0 * root_a, float(hi[1]) + m, float(hi[2]) + m), max(level - 2, 0))
    section = float((box_max - box_min)[1] * (box_max - box_min)[2])
    return MeshPlan(box_min, box_max, tuple(int(c) for c in cells), level, level + extra, h,
                    distances, wake, layers, first,
                    frontal_mm2 * 1e-6 / section, capped)


# --------------------------------------------------------------------------- dict header

def _header(cls: str, obj: str, loc: str = "") -> str:
    locline = f'    location    "{loc}";\n' if loc else ""
    return (
        "/*--------------------------------*- C++ -*----------------------------------*\\\n"
        "| Chudware OpenFOAM bridge - generated case                                     |\n"
        "\\*---------------------------------------------------------------------------*/\n"
        "FoamFile\n{\n    version     2.0;\n    format      ascii;\n"
        f"    class       {cls};\n{locline}    object      {obj};\n}}\n"
        "// * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * //\n\n"
    )


def _w(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="ascii", newline="\n")


_FLUID_KEYS = ("density_kgm3", "kinematic_visc_m2s", "specific_heat_j_kgk", "prandtl",
               "thermal_expansion_1k")


def fluid_properties(fluid: Optional[dict]) -> Dict[str, float]:
    """Air at 15 C unless ``fluid`` says otherwise. Unknown or bad entries are an error: they
    used to be dropped, which ran "water" as air."""
    out = {"density_kgm3": 1.225, "kinematic_visc_m2s": 1.5e-5}
    if fluid is None:
        return out
    if not isinstance(fluid, dict):
        raise ValueError("fluid must be a mapping")
    unknown = sorted(set(fluid) - set(_FLUID_KEYS))
    if unknown:
        raise ValueError(f"unknown fluid properties {unknown}; use {list(_FLUID_KEYS)}")
    out.update({k: float(v) for k, v in fluid.items() if v is not None})
    if any(not math.isfinite(v) or v <= 0.0 for v in out.values()):
        raise ValueError("fluid properties must be positive and finite")
    return out


# --------------------------------------------------------------------------- builder

def build_case(case_dir: str, stl_path: str,
               direction=(1.0, 0.0, 0.0), speed_mps: float = 10.0,
               preset: str = "coarse", aoa_deg: float = 0.0, sideslip_deg: float = 0.0,
               fluid: Optional[dict] = None, ref_area_mm2: float = 0.0,
               n_proc: int = 1, thermal: Optional[dict] = None,
               max_iters: Optional[int] = None, coarsen: float = 1.0) -> CaseInfo:
    """Write a full OpenFOAM case under ``case_dir``; return its :class:`CaseInfo`.

    ``thermal`` (optional) switches the case to steady buoyant heat transfer (buoyantSimpleFoam):
        {enabled: bool, inlet_temp_c: float, wall_mode: "temp"|"flux"|"power",
         wall_temp_c: float, wall_flux_w_m2: float, wall_power_w: float}
    The part wall carries the chosen thermal BC; everything else (mesh, domain, turbulence)
    matches the aero case so results are comparable.
    """
    if preset not in _PRESETS:
        raise ValueError(f"unknown OpenFOAM preset {preset!r}")
    pre = _PRESETS[preset]
    case = Path(case_dir)

    vals = np.asarray([speed_mps, aoa_deg, sideslip_deg, ref_area_mm2], dtype=np.float64)
    if not np.isfinite(vals).all() or float(speed_mps) <= 0.0 or float(ref_area_mm2) < 0.0:
        raise ValueError("speed must be positive; angles and reference area must be finite")
    speed_mps = float(speed_mps)
    aoa_deg = float(aoa_deg)
    sideslip_deg = float(sideslip_deg)
    ref_area_mm2 = float(ref_area_mm2)
    d = np.asarray(direction, dtype=np.float64)
    if d.shape != (3,) or not np.isfinite(d).all() or np.linalg.norm(d) <= 1e-12:
        raise ValueError("direction must be a finite non-zero 3-vector")
    if isinstance(n_proc, bool) or int(n_proc) != n_proc or int(n_proc) < 1:
        raise ValueError("n_proc must be a positive integer")
    n_proc = int(n_proc)
    if max_iters is not None:
        if isinstance(max_iters, bool) or int(max_iters) != max_iters or int(max_iters) <= 0:
            raise ValueError("max_iters must be a positive integer")
        max_iters = int(max_iters)

    f = fluid_properties(fluid)
    rho, nu = f["density_kgm3"], f["kinematic_visc_m2s"]
    if thermal is not None and not isinstance(thermal, dict):
        raise ValueError("thermal must be a mapping")

    # Flow direction (base + AoA + sideslip), then align part so flow -> +X.
    flow_dir = _compose_flow_dir(d, float(aoa_deg), float(sideslip_deg))
    world_mesh = trimesh.load(stl_path, force="mesh")
    if not isinstance(world_mesh, trimesh.Trimesh):
        raise ValueError("STL did not load as a single mesh")
    if world_mesh.vertices.size == 0 or world_mesh.faces.size == 0:
        raise ValueError("STL contains no triangles")
    if not np.isfinite(world_mesh.vertices).all():
        raise ValueError("STL contains non-finite vertices")
    if not world_mesh.is_watertight:
        raise ValueError("STL must be watertight for snappyHexMesh")
    aligned, R = _align_to_x(world_mesh, flow_dir)     # rotation about origin (mm)

    bb_min, bb_max = aligned.bounds                    # mm
    size = bb_max - bb_min                             # mm
    longest = float(np.max(size))
    if not math.isfinite(longest) or longest <= 1e-9:
        raise ValueError("STL has a degenerate bounding box")
    char_len_m = longest * 1e-3
    reynolds = float(speed_mps) * char_len_m / nu

    # Frontal (projected) area for coefficients — projection onto the YZ plane of the
    # aligned mesh (flow is +X), in mm².  Robust union area via trimesh's 2D projection.
    frontal_mm2 = _projected_area_mm2(aligned)
    ref_mm2 = ref_area_mm2 if ref_area_mm2 > 0 else frontal_mm2
    if not math.isfinite(frontal_mm2) or frontal_mm2 <= 0.0:
        raise ValueError("flow-aligned geometry has zero/non-finite projected area")
    aref_m2 = max(ref_mm2 * 1e-6, 1e-9)

    # --- constant/triSurface/part.stl : aligned + scaled to metres ---
    part_m = aligned.copy()
    part_m.apply_scale(1e-3)
    tri_dir = case / "constant" / "triSurface"
    tri_dir.mkdir(parents=True, exist_ok=True)
    part_m.export(str(tri_dir / "part.stl"))

    u = float(speed_mps)
    plan = plan_mesh(aligned, frontal_mm2, u, nu, preset, coarsen)
    k0 = 1.5 * (_TURB_INTENSITY * u) ** 2
    omega0 = k0 / (_NUT_RATIO * nu)

    iters = pre["iters"]
    if max_iters is not None:
        iters = min(iters, max_iters)
    th = thermal if (thermal and thermal.get("enabled")) else None
    if th is not None:
        mode = str(th.get("wall_mode", "temp"))
        inlet_c = float(th.get("inlet_temp_c", 20.0))
        if (mode not in {"temp", "flux", "power"} or not math.isfinite(inlet_c) or
                inlet_c <= -273.15):
            raise ValueError("thermal wall_mode must be valid and inlet temperature above 0 K")
        if mode == "temp":
            wall_c = float(th.get("wall_temp_c", 80.0))
            if not math.isfinite(wall_c) or wall_c <= -273.15 or wall_c == inlet_c:
                raise ValueError(
                    "fixed-temperature thermal case needs temperatures above 0 K and a delta")
        elif mode == "flux":
            qwall = float(th.get("wall_flux_w_m2", 0.0))
            if not math.isfinite(qwall) or qwall == 0.0:
                raise ValueError("wall heat-flux thermal case needs a finite non-zero flux")
        else:
            power = float(th.get("wall_power_w", 0.0))
            if not math.isfinite(power) or power == 0.0:
                raise ValueError("wall-power thermal case needs finite non-zero power")

    common = dict(
        case_dir=str(case), R=R, scale_m=1e-3, speed_mps=u, rho_kgm3=rho, nu_m2s=nu,
        reynolds=reynolds, char_len_m=char_len_m, frontal_area_mm2=frontal_mm2,
        plan_area_mm2=_projected_area_mm2(world_mesh, axes=(0, 1)), ref_area_mm2=ref_mm2,
        size_mm=tuple(float(v) for v in np.ptp(aligned.bounds, axis=0)),
        drag_dir=(1.0, 0.0, 0.0), lift_dir=(0.0, 0.0, 1.0), side_dir=(0.0, 1.0, 0.0),
        iters=iters, n_proc=n_proc, preset=preset, mesh=plan)

    # ---- mesh dicts (identical for aero and thermal) ----
    _write_blockmesh(case, plan.box_min, plan.box_max, *plan.cells)
    _write_snappy(case, plan)
    _write_surface_features(case)
    _write_mesh_quality(case)
    _write_turbulence(case)
    _write_decompose(case, n_proc)

    if th is None:
        # ---- aero (incompressible simpleFoam) ----
        _write_transport(case, nu)
        _write_control_dict(case, "simpleFoam", iters, _force_functions(
            "part", f"        rho             rhoInf;\n        rhoInf          {rho:.8g};\n",
            0.0, u, aref_m2, char_len_m))
        _write_fv_schemes(case)
        _write_fv_solution(case)
        _write_fields(case, u, k0, omega0)
        return CaseInfo(**common)

    # ---- thermal (compressible buoyant buoyantSimpleFoam) ----
    inlet_t = float(th.get("inlet_temp_c", 20.0)) + 273.15
    wall_mode = str(th.get("wall_mode", "temp"))
    wall_t = float(th.get("wall_temp_c", 80.0)) + 273.15
    # Gravity in case space: world is Z-up, the part was rotated world->case by R.
    g_case = tuple((R @ np.array([0.0, 0.0, -9.81])).tolist())

    displaced = abs(float(aligned.volume)) * 1e-9 * rho
    buoyancy = tuple(-displaced * g for g in g_case)

    pressure = _write_thermo(case, f, inlet_t)
    _write_g(case, g_case)
    # Forces need the pressure relative to the surroundings and the local density.
    _write_control_dict(case, "buoyantSimpleFoam", iters, _force_functions(
        "part", f"        rho             rho;\n        rhoInf          {rho:.8g};\n",
        pressure, u, aref_m2, char_len_m) +
        "    wallHeatFlux\n    {\n        type            wallHeatFlux;\n"
        "        libs            (\"libfieldFunctionObjects.so\");\n"
        "        writeControl    writeTime;\n        patches         (part);\n    }\n")
    _write_fv_schemes_thermal(case)
    _write_fv_solution_thermal(case)
    wall_area = float(aligned.area) * 1e-6
    wall_power = 0.0
    if wall_mode == "temp":
        wall_bc = f"type fixedValue; value uniform {wall_t:.8g};"
    else:
        wall_power = (float(th["wall_power_w"]) if wall_mode == "power"
                      else float(th["wall_flux_w_m2"]) * wall_area)
        wall_bc = (f"type externalWallHeatFluxTemperature; mode power; Q {wall_power:.8g}; "
                   f"kappaMethod fluidThermo; value uniform {inlet_t:.8g};")
    _write_fields_thermal(case / "0", "0", u, k0, omega0, inlet_t, pressure, "part", wall_bc)
    return CaseInfo(**common, app="buoyantSimpleFoam", thermal=True, inlet_temp_k=inlet_t,
                    wall_temp_k=(wall_t if wall_mode == "temp" else 0.0),
                    wall_power_w=wall_power, g_case=g_case, buoyancy_n=buoyancy)


def _projected_area_mm2(aligned_mesh: trimesh.Trimesh, n: int = 1024,
                        axes: Tuple[int, int] = (1, 2)) -> float:
    """Silhouette area in mm² of the aligned mesh; by default its frontal area (YZ plane).

    Rasterises the triangles into an n×n coverage mask (z-buffer style) and multiplies the
    covered-pixel fraction by the YZ bbox area.  Dependency-free (pure numpy) and correct for
    concave/holed silhouettes, mirroring the LBM's voxel-projection frontal area.
    """
    lo, hi = aligned_mesh.bounds
    i0, i1 = axes
    y0, z0 = lo[i0], lo[i1]
    dy, dz = (hi[i0] - y0), (hi[i1] - z0)
    if dy <= 0 or dz <= 0:
        return 0.0
    tris = aligned_mesh.triangles[:, :, [i0, i1]]      # (m,3,2)
    # Pixel centres sit at integer coordinates, half a pixel inside the bounding box.
    px = (tris[:, :, 0] - y0) / dy * n - 0.5
    py = (tris[:, :, 1] - z0) / dz * n - 0.5
    mask = np.zeros((n, n), dtype=bool)
    for i in range(px.shape[0]):
        ax, ay = px[i, 0], py[i, 0]
        bx, by = px[i, 1], py[i, 1]
        cx, cy = px[i, 2], py[i, 2]
        xmin = max(0, int(np.floor(min(ax, bx, cx))))
        xmax = min(n - 1, int(np.ceil(max(ax, bx, cx))))
        ymin = max(0, int(np.floor(min(ay, by, cy))))
        ymax = min(n - 1, int(np.ceil(max(ay, by, cy))))
        if xmax < xmin or ymax < ymin:
            continue
        gx, gy = np.meshgrid(np.arange(xmin, xmax + 1), np.arange(ymin, ymax + 1))
        # barycentric sign test
        d = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
        if abs(d) < 1e-12:
            continue
        a = ((by - cy) * (gx - cx) + (cx - bx) * (gy - cy)) / d
        b = ((cy - ay) * (gx - cx) + (ax - cx) * (gy - cy)) / d
        c = 1.0 - a - b
        inside = (a >= 0) & (b >= 0) & (c >= 0)
        mask[gy[inside], gx[inside]] = True
    frac = float(np.count_nonzero(mask)) / (n * n)
    return frac * dy * dz


# --------------------------------------------------------------------------- system/ files

def _write_blockmesh(case: Path, lo, hi, nx, ny, nz) -> None:
    x0, y0, z0 = lo
    x1, y1, z1 = hi
    verts = [
        (x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
        (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1),
    ]
    vtxt = "\n".join(f"    ({v[0]:.10g} {v[1]:.10g} {v[2]:.10g})" for v in verts)
    body = _header("dictionary", "blockMeshDict", "system")
    body += "convertToMeters 1;\n\n"
    body += f"vertices\n(\n{vtxt}\n);\n\n"
    body += (f"blocks\n(\n    hex (0 1 2 3 4 5 6 7) ({nx} {ny} {nz}) "
             "simpleGrading (1 1 1)\n);\n\n")
    body += "edges\n(\n);\n\n"
    # inlet=-X, outlet=+X, sides = the 4 lateral faces grouped.
    body += (
        "boundary\n(\n"
        "    inlet\n    {\n        type patch;\n        faces ( (0 4 7 3) );\n    }\n"
        "    outlet\n    {\n        type patch;\n        faces ( (1 2 6 5) );\n    }\n"
        "    sides\n    {\n        type patch;\n        faces\n        (\n"
        "            (0 1 5 4)\n            (3 7 6 2)\n"
        "            (0 3 2 1)\n            (4 5 6 7)\n        );\n    }\n"
        ");\n\n"
        "mergePatchPairs\n(\n);\n"
    )
    _w(case / "system" / "blockMeshDict", body)


def _write_snappy(case: Path, plan: MeshPlan) -> None:
    lx, ly, lz = plan.seed
    (ax, ay, az), (bx, by, bz), wake_level = plan.wake
    levels = " ".join(f"({d:.6g} {lv})" for d, lv in plan.distances)
    regions = f"        part {{ mode distance; levels ({levels}); }}\n" if levels else ""
    if wake_level > 0:
        regions += f"        wake {{ mode inside; levels ((1 {wake_level})); }}\n"
    body = _header("dictionary", "snappyHexMeshDict", "system")
    body += (
        "castellatedMesh true;\nsnap            true;\naddLayers       true;\n\n"
        "geometry\n{\n    part\n    {\n        type triSurfaceMesh;\n"
        "        file \"part.stl\";\n    }\n"
        "    wake\n    {\n        type searchableBox;\n"
        f"        min ({ax:.8g} {ay:.8g} {az:.8g});\n"
        f"        max ({bx:.8g} {by:.8g} {bz:.8g});\n    }}\n}}\n\n"
        "castellatedMeshControls\n{\n"
        "    maxLocalCells 3000000;\n    maxGlobalCells 8000000;\n"
        "    minRefinementCells 10;\n    maxLoadUnbalance 0.10;\n    nCellsBetweenLevels 3;\n\n"
        f"    features\n    (\n        {{ file \"part.eMesh\"; level {plan.level_max}; }}\n    );\n\n"
        "    refinementSurfaces\n    {\n        part\n        {\n"
        f"            level ({plan.level} {plan.level_max});\n"
        "            patchInfo { type wall; }\n        }\n    }\n\n"
        "    resolveFeatureAngle 30;\n\n"
        "    refinementRegions\n    {\n" + regions + "    }\n\n"
        f"    locationInMesh ({lx:.10g} {ly:.10g} {lz:.10g});\n"
        "    allowFreeStandingZoneFaces true;\n}\n\n"
        "snapControls\n{\n    nSmoothPatch 3;\n    tolerance 2.0;\n    nSolveIter 50;\n"
        "    nRelaxIter 5;\n    nFeatureSnapIter 10;\n    implicitFeatureSnap false;\n"
        "    explicitFeatureSnap true;\n    multiRegionFeatureSnap false;\n}\n\n"
        "addLayersControls\n{\n    relativeSizes true;\n    layers\n    {\n        part\n"
        f"        {{ nSurfaceLayers {plan.layers}; }}\n    }}\n"
        f"    expansionRatio {_LAYER_GROWTH};\n    finalLayerThickness {_LAYER_FINAL};\n"
        "    minThickness 0.05;\n"
        "    nGrow 0;\n    featureAngle 100;\n    slipFeatureAngle 30;\n    nRelaxIter 5;\n"
        "    nSmoothSurfaceNormals 1;\n    nSmoothNormals 3;\n    nSmoothThickness 10;\n"
        "    maxFaceThicknessRatio 0.5;\n    maxThicknessToMedialRatio 0.3;\n"
        "    minMedialAxisAngle 90;\n    nBufferCellsNoExtrude 0;\n    nLayerIter 50;\n}\n\n"
        "meshQualityControls\n{\n    #include \"meshQualityDict\"\n}\n\n"
        "writeFlags ( scalarLevels layerSets layerFields );\nmergeTolerance 1e-6;\n"
    )
    _w(case / "system" / "snappyHexMeshDict", body)


def _write_surface_features(case: Path) -> None:
    # v2412 ships `surfaceFeatureExtract` (reads surfaceFeatureExtractDict); it writes
    # constant/triSurface/part.eMesh which snappy's `features` block references.
    body = _header("dictionary", "surfaceFeatureExtractDict", "system")
    body += (
        "part.stl\n{\n"
        "    extractionMethod    extractFromSurface;\n"
        "    extractFromSurfaceCoeffs { includedAngle 150; }\n"
        "    writeObj            no;\n}\n"
    )
    _w(case / "system" / "surfaceFeatureExtractDict", body)


def _write_mesh_quality(case: Path) -> None:
    body = _header("dictionary", "meshQualityDict", "system")
    body += (
        "maxNonOrtho 65;\nmaxBoundarySkewness 20;\nmaxInternalSkewness 4;\n"
        "maxConcave 80;\nminVol 1e-30;\nminTetQuality -1e30;\nminArea -1;\n"
        "minTwist 0.02;\nminDeterminant 1e-8;\nminFaceWeight 0.05;\nminVolRatio 0.01;\n"
        "minTriangleTwist -1;\nnSmoothScale 4;\nerrorReduction 0.75;\n"
        "relaxed { maxNonOrtho 75; }\n"
    )
    _w(case / "system" / "meshQualityDict", body)


def _force_functions(patches: str, rho: str, p_ref: float, u, aref_m2, lref_m) -> str:
    common = (f"        libs            (\"libforces.so\");\n        writeControl    timeStep;\n"
              f"        writeInterval   1;\n        patches         ({patches});\n{rho}"
              f"        pRef            {p_ref:.10g};\n        CofR            (0 0 0);\n")
    return (
        "    forceCoeffs\n    {\n        type            forceCoeffs;\n" + common +
        "        liftDir         (0 0 1);\n        dragDir         (1 0 0);\n"
        "        pitchAxis       (0 1 0);\n"
        f"        magUInf         {u:.8g};\n        lRef            {lref_m:.8g};\n"
        f"        Aref            {aref_m2:.8g};\n    }}\n"
        "    forces\n    {\n        type            forces;\n" + common + "    }\n"
        "    yPlus\n    {\n        type            yPlus;\n"
        "        libs            (\"libfieldFunctionObjects.so\");\n"
        "        writeControl    writeTime;\n        log             yes;\n    }\n")


def _write_control_dict(case: Path, app: str, iters: int, functions: str) -> None:
    body = _header("dictionary", "controlDict", "system")
    body += (
        f"application     {app};\nstartFrom       startTime;\nstartTime       0;\n"
        f"stopAt          endTime;\nendTime         {iters};\ndeltaT          1;\n"
        f"writeControl    timeStep;\nwriteInterval   {iters};\npurgeWrite      2;\n"
        "writeFormat     binary;\nwritePrecision  10;\nwriteCompression off;\n"
        "timeFormat      general;\ntimePrecision   6;\nrunTimeModifiable true;\n"
        # Re-read by modification time, polling every step: this is how a settled run is ended.
        "OptimisationSwitches { fileModificationSkew 0; }\n\n"
        "functions\n{\n" + functions + "}\n")
    _w(case / "system" / "controlDict", body)


def _write_fv_schemes(case: Path) -> None:
    body = _header("dictionary", "fvSchemes", "system")
    body += (
        "ddtSchemes      { default steadyState; }\n"
        "gradSchemes     { default Gauss linear; grad(U) cellLimited Gauss linear 1; }\n"
        "divSchemes\n{\n    default none;\n"
        "    div(phi,U)      bounded Gauss linearUpwindV grad(U);\n"
        "    div(phi,k)      bounded Gauss limitedLinear 1;\n"
        "    div(phi,omega)  bounded Gauss limitedLinear 1;\n"
        "    div((nuEff*dev2(T(grad(U))))) Gauss linear;\n}\n"
        "laplacianSchemes { default Gauss linear corrected; }\n"
        "interpolationSchemes { default linear; }\n"
        "snGradSchemes   { default corrected; }\n"
        "wallDist        { method meshWave; }\n"
    )
    _w(case / "system" / "fvSchemes", body)


def _write_fv_solution(case: Path) -> None:
    body = _header("dictionary", "fvSolution", "system")
    body += (
        "solvers\n{\n"
        "    \"(p|Phi)\"\n    {\n        solver GAMG;\n        smoother GaussSeidel;\n"
        "        tolerance 1e-9;\n        relTol 0.05;\n    }\n"
        "    \"(U|k|omega)\"\n    {\n        solver smoothSolver;\n"
        "        smoother symGaussSeidel;\n        tolerance 1e-10;\n        relTol 0.1;\n    }\n}\n\n"
        "potentialFlow { nNonOrthogonalCorrectors 5; PhiRefCell 0; PhiRefValue 0; }\n\n"
        # The second pressure solve is for stability: without it a refined body with sharp edges
        # (25 degree Ahmed body, medium) blew up within 13 iterations. It does not move the
        # settled answer.
        "SIMPLE\n{\n    nNonOrthogonalCorrectors 1;\n    consistent yes;\n"
        "    residualControl\n    {\n        p 1e-6;\n        U 1e-6;\n"
        "        \"(k|omega)\" 1e-6;\n    }\n}\n\n"
        "relaxationFactors\n{\n    equations\n    {\n        U 0.9;\n"
        "        \"(k|omega)\" 0.7;\n    }\n}\n"
    )
    _w(case / "system" / "fvSolution", body)


def _write_decompose(case: Path, n_proc: int) -> None:
    n = max(1, int(n_proc))
    body = _header("dictionary", "decomposeParDict", "system")
    body += f"numberOfSubdomains {n};\nmethod scotch;\n"
    _w(case / "system" / "decomposeParDict", body)


# --------------------------------------------------------------------------- 0/ fields

# Entry every field needs so a case can be spread over MPI ranks before snappyHexMesh runs.
_PROC = '    "proc.*" { type processor; value $internalField; }\n'


def _write_fields(case: Path, u, k0, omega0) -> None:
    z = case / "0"
    free_u = f"type freestreamVelocity; freestreamValue uniform ({u:.6g} 0 0); value uniform ({u:.6g} 0 0);"
    _w(z / "U", _header("volVectorField", "U", "0") +
       "dimensions      [0 1 -1 0 0 0 0];\n"
       f"internalField   uniform ({u:.6g} 0 0);\n\n"
       "boundaryField\n{\n"
       f"    \"(inlet|outlet|sides)\" {{ {free_u} }}\n"
       "    part    { type noSlip; }\n" + _PROC + "}\n")
    # kinematic pressure
    _w(z / "p", _header("volScalarField", "p", "0") +
       "dimensions      [0 2 -2 0 0 0 0];\ninternalField   uniform 0;\n\n"
       "boundaryField\n{\n"
       "    \"(inlet|outlet|sides)\" { type freestreamPressure; freestreamValue uniform 0; value uniform 0; }\n"
       "    part    { type zeroGradient; }\n" + _PROC + "}\n")
    # Potential of the initial flow. Left to itself potentialFoam copies the pressure's fixed
    # value to every open face, which lets the stream leak straight out again: the field then
    # starts near rest instead of at the stream speed.
    _w(z / "Phi", _header("volScalarField", "Phi", "0") +
       "dimensions      [0 2 -1 0 0 0 0];\ninternalField   uniform 0;\n\n"
       "boundaryField\n{\n"
       "    \"(inlet|outlet|sides)\" { type zeroGradient; }\n"
       "    part    { type zeroGradient; }\n" + _PROC + "}\n")
    _write_turbulence_fields(z, k0, omega0, "0")


def _write_turbulence_fields(z: Path, k0: float, omega0: float, loc: str,
                             walls: str = "part") -> None:
    """k, omega and nut: free stream on every open face, all-y+ wall treatment on ``walls``."""
    def open_faces(v: float) -> str:
        return (f"    \"(inlet|outlet|sides)\" {{ type inletOutlet; inletValue uniform {v:.6g}; "
                f"value uniform {v:.6g}; }}\n")

    _w(z / "k", _header("volScalarField", "k", loc) +
       f"dimensions      [0 2 -2 0 0 0 0];\ninternalField   uniform {k0:.6g};\n\n"
       "boundaryField\n{\n" + open_faces(k0) +
       f"    {walls} {{ type kqRWallFunction; value uniform {k0:.6g}; }}\n" + _PROC + "}\n")
    _w(z / "omega", _header("volScalarField", "omega", loc) +
       f"dimensions      [0 0 -1 0 0 0 0];\ninternalField   uniform {omega0:.6g};\n\n"
       "boundaryField\n{\n" + open_faces(omega0) +
       f"    {walls} {{ type omegaWallFunction; value uniform {omega0:.6g}; }}\n" + _PROC + "}\n")
    _w(z / "nut", _header("volScalarField", "nut", loc) +
       "dimensions      [0 2 -1 0 0 0 0];\ninternalField   uniform 0;\n\n"
       "boundaryField\n{\n"
       "    \"(inlet|outlet|sides)\" { type calculated; value uniform 0; }\n"
       f"    {walls} {{ type nutUSpaldingWallFunction; value uniform 0; }}\n" + _PROC + "}\n")


def _write_transport(case: Path, nu: float) -> None:
    body = _header("dictionary", "transportProperties", "constant")
    body += f"transportModel  Newtonian;\nnu              [0 2 -1 0 0 0 0] {nu:.6g};\n"
    _w(case / "constant" / "transportProperties", body)


def _write_turbulence(case: Path, loc: str = "constant") -> None:
    body = _header("dictionary", "turbulenceProperties", loc)
    body += (
        "simulationType  RAS;\n\nRAS\n{\n    RASModel        kOmegaSST;\n"
        "    turbulence      on;\n    printCoeffs     on;\n}\n"
    )
    _w(case / loc / "turbulenceProperties", body)


# --------------------------------------------------------------------------- thermal (buoyantSimpleFoam)

_R_AIR = 8314.46 / 28.96
_AIR = {"specific_heat_j_kgk": 1006.0, "prandtl": 0.71}
_WATER = {"specific_heat_j_kgk": 4182.0, "prandtl": 7.0, "thermal_expansion_1k": 2.07e-4}


def _write_thermo(case: Path, f: dict, t_ref: float, region: str = "") -> float:
    """Write the fluid's thermophysics so that density and viscosity match ``f`` at ``t_ref``.

    A gas follows the ideal-gas law and Sutherland's viscosity; a liquid is constant-property
    with a linear density change. Returns the absolute pressure the case must run at.
    """
    rho, nu = float(f["density_kgm3"]), float(f["kinematic_visc_m2s"])
    liquid = rho > 100.0
    d = {**(_WATER if liquid else _AIR), **f}
    cp, pr = float(d["specific_heat_j_kgk"]), float(d["prandtl"])
    if liquid:
        pressure = 1.0e5
        state = "Boussinesq"
        transport = "const;"
        mix = (f"    equationOfState {{ rho0 {rho:.8g}; T0 {t_ref:.8g}; "
               f"beta {float(d['thermal_expansion_1k']):.6g}; }}\n"
               f"    transport      {{ mu {nu * rho:.8g}; Pr {pr:.6g}; }}\n")
    else:
        pressure = rho * _R_AIR * t_ref
        state = "perfectGas"
        transport = "sutherland;"
        ts = 110.4
        mix = (f"    transport      {{ As {nu * rho * (1.0 + ts / t_ref) / math.sqrt(t_ref):.8g}; "
               f"Ts {ts}; }}\n")
    loc = "constant" + (f"/{region}" if region else "")
    _w(case / loc / "thermophysicalProperties",
       _header("dictionary", "thermophysicalProperties", loc) +
       "thermoType\n{\n    type            heRhoThermo;\n    mixture         pureMixture;\n"
       f"    transport       {transport}\n    thermo          hConst;\n"
       f"    equationOfState {state};\n    specie          specie;\n"
       "    energy          sensibleEnthalpy;\n}\n\n"
       "mixture\n{\n    specie         { molWeight 28.96; }\n"
       f"    thermodynamics {{ Cp {cp:.8g}; Hf 0; }}\n" + mix + "}\n")
    return pressure


def _write_g(case: Path, g, loc: str = "constant") -> None:
    body = _header("uniformDimensionedVectorField", "g", loc)
    body += f"dimensions      [0 1 -2 0 0 0 0];\nvalue           ({g[0]:.6g} {g[1]:.6g} {g[2]:.6g});\n"
    _w(case / loc / "g", body)


def _write_fv_schemes_thermal(case: Path, loc: str = "system") -> None:
    _w(case / loc / "fvSchemes", _header("dictionary", "fvSchemes", loc) + (
        "ddtSchemes      { default steadyState; }\n"
        "gradSchemes     { default Gauss linear; grad(U) cellLimited Gauss linear 1; }\n"
        "divSchemes\n{\n    default none;\n"
        "    div(phi,U)      bounded Gauss linearUpwindV grad(U);\n"
        "    div(phi,h)      bounded Gauss limitedLinear 1;\n"
        "    \"div\\(phi,(K|Ekp)\\)\" bounded Gauss linear;\n"
        "    \"div\\(phi,(k|omega)\\)\" bounded Gauss limitedLinear 1;\n"
        "    div(((rho*nuEff)*dev2(T(grad(U))))) Gauss linear;\n}\n"
        "laplacianSchemes { default Gauss linear corrected; }\n"
        "interpolationSchemes { default linear; }\n"
        "snGradSchemes   { default corrected; }\n"
        "wallDist        { method meshWave; }\n"))


def _write_fv_solution_thermal(case: Path, loc: str = "system", h_relax: float = 0.9) -> None:
    _w(case / loc / "fvSolution", _header("dictionary", "fvSolution", loc) + (
        "solvers\n{\n"
        "    p_rgh\n    {\n        solver GAMG;\n        smoother GaussSeidel;\n"
        "        tolerance 1e-8;\n        relTol 0.05;\n    }\n"
        "    \"(U|h|k|omega)\"\n    {\n        solver PBiCGStab;\n"
        "        preconditioner DILU;\n        tolerance 1e-10;\n        relTol 0.1;\n    }\n}\n\n"
        "SIMPLE\n{\n    momentumPredictor yes;\n    nNonOrthogonalCorrectors 0;\n"
        "    pRefCell 0;\n    pRefValue 0;\n}\n\n"
        "relaxationFactors\n{\n    fields\n    {\n        rho 1.0;\n        p_rgh 0.5;\n    }\n"
        f"    equations\n    {{\n        U 0.5;\n        h {h_relax};\n"
        "        \"(k|omega)\" 0.7;\n    }\n}\n"))


def _write_fields_thermal(z: Path, loc: str, u: float, k0: float, omega0: float, t_in: float,
                          pressure: float, walls: str, wall_t: str) -> None:
    """Free stream on every open face; ``wall_t`` is the temperature condition on ``walls``.

    p_rgh is uniform on the open faces, which is a hydrostatic pressure. (A uniform *absolute*
    pressure there would drive a vertical flow of its own, stronger than a slow free stream.)
    """
    vec = f"uniform ({u:.6g} 0 0)"
    p0 = f"uniform {pressure:.10g}"
    t0 = f"uniform {t_in:.8g}"

    def field(name: str, cls: str, dims: str, internal: str, free: str, wall: str) -> None:
        _w(z / name, _header(cls, name, loc) +
           f"dimensions      [{dims}];\ninternalField   {internal};\n\nboundaryField\n{{\n"
           f"    \"(inlet|outlet|sides)\" {{ {free} }}\n"
           f"    {walls} {{ {wall} }}\n" + _PROC + "}\n")

    field("U", "volVectorField", "0 1 -1 0 0 0 0", vec,
          f"type freestreamVelocity; freestreamValue {vec}; value {vec};", "type noSlip;")
    field("p_rgh", "volScalarField", "1 -1 -2 0 0 0 0", p0,
          f"type freestreamPressure; freestreamValue {p0}; value {p0};",
          f"type fixedFluxPressure; value {p0};")
    field("p", "volScalarField", "1 -1 -2 0 0 0 0", p0,
          f"type calculated; value {p0};", f"type calculated; value {p0};")
    field("T", "volScalarField", "0 0 0 1 0 0 0", t0,
          f"type inletOutlet; inletValue {t0}; value {t0};", wall_t)
    field("alphat", "volScalarField", "1 -1 -1 0 0 0 0", "uniform 0",
          "type calculated; value uniform 0;",
          "type compressible::alphatWallFunction; Prt 0.85; value uniform 0;")
    _write_turbulence_fields(z, k0, omega0, loc, walls)
