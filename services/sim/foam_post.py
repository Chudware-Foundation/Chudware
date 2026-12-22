"""Post-process a finished OpenFOAM run into a FlowResult + viewport overlay.

Reads the converged case with pyvista's native OpenFOAM reader (no foamToVTK hop) and:

* takes the settled Cd / Cl and wall heat flow from the run and ``forces`` for the resolved
  side force, never replacing missing solver output with a fabricated zero;
* maps the part-patch kinematic pressure to a per-vertex Cp on the world-space surface and
  packs it as the ``pressure_cp`` SCLR chunk;
* integrates a few forward streamlines through the volume and packs them as a ``streamlines``
  LINS chunk coloured by speed.

The overlay uses ``services/sim/overlay.py`` and ``services/sim/tessellate.py``,
so the viewport consumes the same AICM format as the LBM path.
"""

from __future__ import annotations

import dataclasses
import math
import re
import tempfile
from pathlib import Path
from typing import List, Optional, Tuple

import numpy as np

from services.sim.foam_case import CaseInfo
from services.sim.lbm import FlowResult


# --------------------------------------------------------------------------- forces

_NUMBER = r"[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?"
_FORCE_ROW = re.compile(
    rf"^\s*({_NUMBER})\s+\(\(\s*({_NUMBER})\s+({_NUMBER})\s+({_NUMBER})\s*\)"
    rf"\s*\(\s*({_NUMBER})\s+({_NUMBER})\s+({_NUMBER})\s*\)"
    rf"(?:\s*\(\s*({_NUMBER})\s+({_NUMBER})\s+({_NUMBER})\s*\))?\s*\)"
)


def parse_forces(case_dir: str, expected_time: Optional[float] = None) -> Tuple[float, float, float]:
    """Return the newest finite total (drag, side, lift) force vector in case axes."""
    pp = Path(case_dir) / "postProcessing"
    dats = sorted(pp.glob("forces*/**/force*.dat"))
    if not dats:
        dats = sorted(pp.glob("**/force*.dat"))
    rows: List[Tuple[float, float, float, float]] = []
    seen_times: List[float] = []
    for dat in dats:
        total_cols: Optional[Tuple[int, int, int]] = None
        for line in dat.read_text(encoding="utf-8", errors="ignore").splitlines():
            stripped = line.strip()
            if not stripped:
                continue
            if stripped.startswith("#"):
                header = stripped.lstrip("#").split()
                if header and header[0].lower() == "time":
                    try:
                        total_cols = (
                            header.index("total_x"),
                            header.index("total_y"),
                            header.index("total_z"),
                        )
                    except ValueError:
                        total_cols = None
                continue
            try:
                seen_time = float(stripped.split(maxsplit=1)[0])
                if math.isfinite(seen_time):
                    seen_times.append(seen_time)
            except (IndexError, ValueError):
                pass
            if total_cols is not None:
                cols = stripped.split()
                try:
                    values = (
                        float(cols[0]),
                        float(cols[total_cols[0]]),
                        float(cols[total_cols[1]]),
                        float(cols[total_cols[2]]),
                    )
                except (IndexError, ValueError):
                    continue
                if all(math.isfinite(value) for value in values):
                    rows.append(values)
                continue
            match = _FORCE_ROW.match(line)
            if match is None:
                continue
            values = [float(value) if value is not None else 0.0
                      for value in match.groups()]
            time_value = values[0]
            force = (
                values[1] + values[4] + values[7],
                values[2] + values[5] + values[8],
                values[3] + values[6] + values[9],
            )
            if math.isfinite(time_value) and all(math.isfinite(value) for value in force):
                rows.append((time_value, *force))
    if not rows:
        raise ValueError("forces produced no finite force rows")
    time_value, drag_n, side_n, lift_n = max(rows, key=lambda row: row[0])
    if seen_times and time_value + 1e-9 < max(seen_times):
        raise ValueError("latest forces row is malformed or non-finite")
    if expected_time is not None:
        expected = float(expected_time)
        if not math.isfinite(expected) or time_value + 1e-9 < expected:
            raise ValueError(
                f"forces output is stale (latest {time_value}, solver reached {expected})")
    return drag_n, side_n, lift_n


# --------------------------------------------------------------------------- pyvista read

def _read_case(case_dir: str, expected_time: Optional[float] = None, parallel: bool = False):
    """Open the case at its current final time; return (internalMesh, {patch: poly})."""
    import pyvista as pv

    foam = Path(case_dir) / "case.foam"
    if not foam.exists():
        foam.write_text("", encoding="utf-8")
    # A parallel run leaves its mesh and fields split over processor folders.
    if parallel:
        reader = pv.POpenFOAMReader(str(foam))
        reader.case_type = "decomposed"
    else:
        reader = pv.OpenFOAMReader(str(foam))
    times = [float(t) for t in reader.time_values if math.isfinite(float(t))]
    if not times:
        raise ValueError("OpenFOAM case contains no finite result time")
    latest = max(times)
    if expected_time is not None and latest + 1e-9 < float(expected_time):
        raise ValueError(
            f"OpenFOAM fields are stale (latest {latest}, solver reached {expected_time})")
    # The readers switch on by default only what the undivided mesh had at time 0. In a run on
    # several processes that is the bare box: the part exists only in the processor folders.
    # Groups stay off, they repeat faces of the patches.
    for name in reader.patch_array_names:
        if name.startswith("group/"):
            reader.disable_patch_array(name)
        else:
            reader.enable_patch_array(name)
    reader.set_active_time_value(latest)
    reader.cell_to_point_creation = True
    ds = reader.read()
    if "internalMesh" not in ds.keys():
        raise ValueError("OpenFOAM result has no internalMesh")
    internal = ds["internalMesh"]
    patches = {}
    if "boundary" in ds.keys():
        b = ds["boundary"]
        for name in b.keys():
            patches[name] = b[name]
    return internal, patches


def _sample_on_surface(world_verts_mm: np.ndarray, info: CaseInfo, part_poly,
                       values: np.ndarray) -> np.ndarray:
    """Map a part-patch point field onto world-space surface vertices (nearest neighbour)."""
    from scipy.spatial import cKDTree

    pts_m = np.asarray(part_poly.points, dtype=np.float64)
    tree = cKDTree(pts_m)
    q = info.world_mm_to_case_m(world_verts_mm)
    _, idx = tree.query(q, k=1)
    return np.asarray(values, dtype=np.float64)[idx]


def _cp_on_surface(world_verts_mm: np.ndarray, info: CaseInfo, part_poly, q_kin: float) -> np.ndarray:
    """Per-world-vertex Cp by nearest-neighbour from the part-patch pressure (case-m space)."""
    p_kin = np.asarray(part_poly.point_data["p"], dtype=np.float64)   # kinematic p (m^2/s^2)
    return (_sample_on_surface(world_verts_mm, info, part_poly, p_kin) / max(q_kin, 1e-9)).astype(np.float32)


def _streamlines(internal, info: CaseInfo, n_seeds: int = 60
                 ) -> Tuple[List[np.ndarray], List[np.ndarray], float]:
    """Integrate forward streamlines through the volume; return (polys_mm, speeds_mps, vmax)."""
    import pyvista as pv

    U = np.asarray(internal.point_data["U"], dtype=np.float64)
    vmax = float(np.linalg.norm(U, axis=1).max()) if U.size else info.speed_mps

    # Seed a grid in the YZ plane just downstream of the inlet, spanning the domain cross-section.
    b = internal.bounds  # (xmin,xmax,ymin,ymax,zmin,zmax) in metres
    x_seed = b[0] + 0.15 * (b[1] - b[0])
    ys = np.linspace(b[2] + 0.1 * (b[3] - b[2]), b[3] - 0.1 * (b[3] - b[2]), int(math.sqrt(n_seeds)))
    zs = np.linspace(b[4] + 0.1 * (b[5] - b[4]), b[5] - 0.1 * (b[5] - b[4]), int(math.sqrt(n_seeds)))
    seeds = np.array([[x_seed, y, z] for y in ys for z in zs], dtype=np.float64)
    seed_poly = pv.PolyData(seeds)

    try:
        strm = internal.streamlines_from_source(
            seed_poly, vectors="U", integration_direction="forward",
            max_length=2.0 * (b[1] - b[0]),
        )
    except Exception:
        return [], [], vmax
    if strm is None or strm.n_points == 0:
        return [], [], vmax

    polys_mm: List[np.ndarray] = []
    speeds: List[np.ndarray] = []
    lines = strm.lines
    spd_pt = np.linalg.norm(np.asarray(strm.point_data["U"], dtype=np.float64), axis=1)
    pts = np.asarray(strm.points, dtype=np.float64)
    i = 0
    while i < len(lines):
        n = lines[i]
        ids = lines[i + 1:i + 1 + n]
        i += n + 1
        if n < 2:
            continue
        seg_m = pts[ids]
        polys_mm.append(info.case_m_to_world_mm(seg_m).astype(np.float32))
        speeds.append(spd_pt[ids].astype(np.float32))
    return polys_mm, speeds, vmax


# --------------------------------------------------------------------------- overlay

def build_overlay(stl_path: str, info: CaseInfo, internal, patches,
                  cp_min: float, cp_max: float, temp_range=None
                  ) -> Tuple[str, List[str], List[np.ndarray], List[np.ndarray]]:
    """Write the flow overlay AICM; return (path, scalar_fields, streamline_pts, streamline_speeds).

    Aero case: a ``pressure_cp`` SCLR. Thermal case: a ``temperature`` SCLR (degC). Both add a
    ``velocity`` LINS of streamlines.
    """
    from services.sim import overlay as ov
    from services.sim import tessellate as tess

    bt = ov._tessellate_stl_world(stl_path)
    surf = ov._surface_verts(bt)
    chunks: list = []
    scalar_fields: List[str] = []
    part = patches.get(info.part_patch)

    if part is None:
        raise ValueError(f"OpenFOAM result is missing boundary patch {info.part_patch!r}")
    if info.thermal:
        if "T" not in part.point_data:
            raise ValueError("OpenFOAM thermal result is missing wall temperature")
        t_c = _sample_on_surface(
            surf, info, part, np.asarray(part.point_data["T"], dtype=np.float64) - 273.15)
        if not np.isfinite(t_c).all():
            raise ValueError("OpenFOAM wall temperature contains non-finite values")
        lo, hi = (temp_range or (float(t_c.min()), float(t_c.max())))
        chunks.append(tess.scalar_chunk(1, "temperature", t_c.astype(np.float32),
                                        vmin=lo, vmax=hi))
        scalar_fields.append("temperature")
    else:
        if "p" not in part.point_data:
            raise ValueError("OpenFOAM aero result is missing wall pressure")
        q_kin = 0.5 * info.speed_mps * info.speed_mps
        cp = _cp_on_surface(surf, info, part, q_kin)
        if not np.isfinite(cp).all():
            raise ValueError("OpenFOAM wall pressure contains non-finite values")
        cp = np.clip(cp, cp_min, cp_max)
        chunks.append(tess.scalar_chunk(1, "pressure_cp", cp, vmin=cp_min, vmax=cp_max))
        scalar_fields.append("pressure_cp")
    sl_pts, sl_spd, _ = _streamlines(internal, info)
    if sl_pts:
        ch = ov.streamlines_chunk(sl_pts, sl_spd)
        if ch is not None:
            chunks.append(ch)
            scalar_fields.append("velocity")

    with tempfile.NamedTemporaryFile(suffix=".aicm", delete=False) as tf:
        path = tf.name
    tess.write_aicm_file(path, [bt], extra_chunks=chunks)
    return path, scalar_fields, sl_pts, sl_spd


# --------------------------------------------------------------------------- top level

@dataclasses.dataclass
class FoamResult(FlowResult):
    """FlowResult plus what an engineer needs to judge an OpenFOAM number."""
    cd_error: float = -1.0          # estimated numerical (mesh) error of cd; -1 = unknown
    cl_error: float = -1.0
    cd_swing: float = 0.0           # peak-to-peak movement of cd over the averaging window
    steady: bool = True             # False: the forces kept moving; values are averages
    cells: int = 0
    y_plus: float = -1.0            # average over the wall
    layer_coverage: float = 0.0     # % of the intended boundary-layer thickness achieved
    blockage: float = 0.0
    turbulence: str = ""
    side_area_mm2: float = 0.0      # plan-view (top) silhouette, the usual wing area
    heat_w: float = 0.0             # wall heat flow into the fluid (thermal runs)
    heat_error: float = -1.0
    wall_t_mean_c: float = 0.0
    wall_t_max_c: float = 0.0


def mesh_error(fine: float, coarse: float, ratio: float) -> float:
    """Numerical error of ``fine`` from the same flow on a mesh ``ratio`` times coarser.

    Richardson's estimate for a first-order scheme, |fine - coarse| / (ratio - 1): the least
    favourable order the discretisation can show, so the estimate errs on the large side.
    """
    return abs(fine - coarse) / (ratio - 1.0)


def induced_drag_error(cl: float, cl_error: float, area_mm2: float, span_mm: float) -> float:
    """Drag error that comes with an error in lift: the change of CL^2 S / (pi b^2).

    Without it a wing whose lift was still changing with the mesh could state no drag error at
    all, because the drag due to lift rose by what the drag of its section fell.
    """
    return 2.0 * abs(cl) * cl_error * area_mm2 / (math.pi * span_mm ** 2) if span_mm else 0.0


def postprocess(case_dir: str, stl_path: str, info: CaseInfo, run: dict,
                rough: Optional[dict] = None) -> FoamResult:
    """Assemble the result of a finished run; ``rough`` is the same flow on the check mesh."""
    from services.sim.openfoam import CHECK_RATIO

    expected = run["last_time"]
    internal, patches = _read_case(case_dir, expected_time=expected, parallel=run["ranks"] > 1)
    if info.part_patch not in patches:
        raise ValueError(f"OpenFOAM result is missing boundary patch {info.part_patch!r}")
    part = patches[info.part_patch]
    if "U" not in internal.point_data:
        raise ValueError("OpenFOAM result is missing velocity field U")
    U = np.asarray(internal.point_data["U"], dtype=np.float64)
    if U.ndim != 2 or U.shape[1] != 3 or not U.size or not np.isfinite(U).all():
        raise ValueError("OpenFOAM velocity field is empty or non-finite")
    if "p" not in part.point_data:
        raise ValueError("OpenFOAM result is missing wall pressure")

    q = 0.5 * info.rho_kgm3 * info.speed_mps ** 2
    aref_m2 = info.ref_area_mm2 * 1e-6
    cd, cl = run["cd"], run["cl"]
    if not all(math.isfinite(v) for v in (cd, cl)):
        raise ValueError("force coefficients are not finite")
    side_n = parse_forces(case_dir, expected_time=expected)[1] - info.buoyancy_n[1]
    steps = int(round(expected))
    errors = {k: mesh_error(run[k], rough[k], CHECK_RATIO) if rough else -1.0
              for k in ("cd", "cl", "heat") if k in run}
    if rough:
        errors["cd"] += induced_drag_error(cl, errors["cl"], info.ref_area_mm2, info.span_mm)

    notes = list(run["notes"])
    notes.append(
        f"{info.app}, {info.turbulence}, {run['cells']:,} cells, {steps} iterations; "
        + ("forces settled." if run["steady"] else
           f"forces did not settle (peak to peak, Cd swings {run['cd_swing']:.2g} and Cl "
           f"{run['cl_swing']:.2g}), so the values are averages of the last {run['window']} iterations. "
           "The real flow is probably unsteady."))
    notes += accuracy_notes(info, run, rough, errors)

    common = dict(
        drag_n=cd * q * aref_m2, lift_n=cl * q * aref_m2, side_n=side_n, cd=cd, cl=cl,
        ld=cl / cd if abs(cd) > 1e-9 else 0.0,
        frontal_area_mm2=info.frontal_area_mm2, ref_area_mm2=info.ref_area_mm2,
        side_area_mm2=info.plan_area_mm2, reynolds=info.reynolds, trace=[], slices=[],
        slice_transforms=[], diverged=False, converged=True, steps_run=steps, residual=-1.0,
        mass_imbalance=-1.0, vmax_mps=float(np.linalg.norm(U, axis=1).max()),
        cd_error=errors["cd"], cl_error=errors["cl"], cd_swing=run["cd_swing"],
        steady=run["steady"], cells=run["cells"],
        y_plus=run["y_plus"][2] if run["y_plus"] else -1.0,
        layer_coverage=run["layer_coverage"], blockage=info.mesh.blockage,
        turbulence=info.turbulence)

    if info.thermal:
        if "T" not in part.point_data:
            raise ValueError("OpenFOAM thermal result is missing wall temperature")
        sized = part.compute_cell_sizes(length=False, volume=False).point_data_to_cell_data()
        t_c = np.asarray(part.point_data["T"], dtype=np.float64) - 273.15
        if not t_c.size or not np.isfinite(t_c).all() or np.any(t_c <= -273.15):
            raise ValueError("OpenFOAM wall temperature is empty, non-finite, or below 0 K")
        area = np.asarray(sized.cell_data["Area"], dtype=np.float64)
        t_mean = float(np.average(np.asarray(sized.cell_data["T"]) - 273.15, weights=area))
        heat_w = run["heat"]
        t_in = info.inlet_temp_k - 273.15
        htc = heat_w / (area.sum() * (t_mean - t_in)) if abs(t_mean - t_in) > 1e-9 else 0.0
        t_lo, t_hi = float(t_c.min()), float(t_c.max())
        overlay_path, fields, sl_pts, sl_spd = build_overlay(
            stl_path, info, internal, patches, -1.0, 1.0, temp_range=(t_lo, max(t_hi, t_lo + 0.1)))
        notes.append(f"Wall heat flow {heat_w:.4g} W over {area.sum() * 1e6:.0f} mm2, mean heat "
                     f"transfer coefficient {htc:.4g} W/m2K. Radiation is not included.")
        if info.wall_power_w:
            notes.append(f"Energy check: {heat_w:.4g} W left the wall against "
                         f"{info.wall_power_w:.4g} W applied.")
        return FoamResult(
            **common, streamline_points=sl_pts, streamline_speeds=sl_spd, cp_min=t_lo, cp_max=t_hi,
            reynolds_note=(f"OpenFOAM heat transfer - Re {info.reynolds:,.0f}; inlet {t_in:.0f} C; "
                           f"surface {t_lo:.1f} to {t_hi:.1f} C, mean {t_mean:.1f} C; wall heat "
                           f"flow {heat_w:.4g} W."),
            solver_notes=notes, overlay_path=overlay_path, scalar_fields=fields,
            heat_w=heat_w, heat_error=errors["heat"], wall_t_mean_c=t_mean, wall_t_max_c=t_hi)

    cp_all = np.asarray(part.point_data["p"], dtype=np.float64) / (0.5 * info.speed_mps ** 2)
    if not cp_all.size or not np.isfinite(cp_all).all():
        raise ValueError("OpenFOAM wall pressure is empty or non-finite")
    cp_min = float(min(-0.5, np.percentile(cp_all, 1)))
    cp_max = float(max(1.0, np.percentile(cp_all, 99)))
    overlay_path, fields, sl_pts, sl_spd = build_overlay(
        stl_path, info, internal, patches, cp_min, cp_max)
    return FoamResult(
        **common, streamline_points=sl_pts, streamline_speeds=sl_spd, cp_min=cp_min, cp_max=cp_max,
        reynolds_note=(f"OpenFOAM - Re {info.reynolds:,.0f}; Cd {cd:.4g}, Cl {cl:.4g} on "
                       f"Aref {info.ref_area_mm2:.0f} mm2."),
        solver_notes=notes, overlay_path=overlay_path, scalar_fields=fields)


def accuracy_notes(info: CaseInfo, run: dict, rough: Optional[dict], errors: dict) -> List[str]:
    """Plain statements about how far this result can be trusted."""
    notes: List[str] = []
    if rough:
        notes.append(
            f"Numerical error estimate: Cd {run['cd']:.4g} +/- {errors['cd']:.2g}, Cl "
            f"{run['cl']:.4g} +/- {errors['cl']:.2g} (check mesh gave {rough['cd']:.4g} and "
            f"{rough['cl']:.4g}). Turbulence-model error comes on top.")
    if run["layer_coverage"] < 70.0:
        notes.append(
            f"The boundary-layer mesh reached only {run['layer_coverage']:.0f} % of its intended "
            "thickness (sharp corners or small gaps), so skin friction and separation are less "
            "reliable.")
    if 5e4 < info.reynolds < 3e6:
        notes.append(
            "At this Reynolds number a clean, smooth surface keeps part of its boundary layer "
            "laminar. That transition is not predicted: friction is computed as (nearly) fully "
            "turbulent, and the sudden drag drop of smooth round shapes above Re 2e5 is missed.")
    if abs(run["cl"]) > 3.0 * abs(run["cd"]):
        # benchmarks/openfoam/naca0012.py (against NASA's CFL3D), and a 100 x 600 mm wing against
        # the drag of its section with the same model plus lifting-line induced drag.
        notes.append(
            "Drag of a lifting body reads high on practical meshes. Measured with this set-up: a "
            "NACA 0012 section 5 to 15 % high at 10 degrees and 25 % high at 15 degrees; a wing of "
            "aspect ratio 6 at 4 degrees 20 to 35 % high on the coarse and medium presets, with "
            "lift 9 % low to 8 % high. Stall was not checked for wings.")
    if info.mesh.capped:
        notes.append("The part is long or intricate for this preset: surface cells were enlarged "
                     "to stay within its size budget. A finer preset resolves it better.")
    return notes


def postprocess_cht(case_dir: str, stl_path: str, info, state) -> FoamResult:
    """Assemble the result of a steady conjugate run from every solid's temperature field."""
    import pyvista as pv
    from scipy.spatial import cKDTree
    from services.sim import overlay as ov
    from services.sim import tessellate as tess

    foam = Path(case_dir) / "case.foam"
    foam.write_text("", encoding="utf-8")
    reader = pv.OpenFOAMReader(str(foam))
    reader.set_active_time_value(max(reader.time_values))
    data = reader.read()

    t_in = info.inlet_temp_k - 273.15
    per_region: List[str] = []
    points: List[np.ndarray] = []
    temps: List[np.ndarray] = []
    volume = heat_content = 0.0
    t_min, t_max = math.inf, -math.inf
    for region in info.solid_regions:
        if region not in data.keys() or "T" not in data[region]["internalMesh"].cell_data:
            raise ValueError(f"CHT output for region {region!r} has no temperature field")
        mesh = data[region]["internalMesh"]
        t_c = np.asarray(mesh.cell_data["T"], dtype=np.float64) - 273.15
        vol = np.abs(np.asarray(mesh.compute_cell_sizes(length=False, area=False)
                                .cell_data["Volume"], dtype=np.float64))
        if not t_c.size or not np.isfinite(t_c).all() or np.any(t_c <= -273.15):
            raise ValueError(f"CHT output for region {region!r} contains unphysical temperatures")
        # Volume-weighted: cells are much smaller near edges, so a plain average is biased.
        mean = float(np.average(t_c, weights=vol))
        volume += vol.sum()
        heat_content += mean * vol.sum()
        per_region.append(f"{region}: {mean:.1f} C mean, {t_c.max():.1f} C peak")
        t_min, t_max = min(t_min, float(t_c.min())), max(t_max, float(t_c.max()))
        nodal = mesh.cell_data_to_point_data()
        points.append(np.asarray(nodal.points, dtype=np.float64))
        temps.append(np.asarray(nodal.point_data["T"], dtype=np.float64) - 273.15)
    all_t = np.concatenate(temps)
    t_mean = heat_content / volume

    bt = ov._tessellate_stl_world(stl_path)
    _, idx = cKDTree(np.concatenate(points)).query(
        info.world_mm_to_case_m(ov._surface_verts(bt)), k=1)
    t_surf = all_t[idx].astype(np.float32)
    chunks = [tess.scalar_chunk(1, "temperature", t_surf, vmin=float(min(t_in, t_surf.min())),
                                vmax=float(max(t_surf.max(), t_in + 1.0)))]
    with tempfile.NamedTemporaryFile(suffix=".aicm", delete=False) as tf:
        overlay_path = tf.name
    tess.write_aicm_file(overlay_path, [bt], extra_chunks=chunks)

    n = len(info.solid_regions)
    heat_w = state.heat[-1]
    notes = [
        f"{info.app}, {info.turbulence}: steady after {state.iteration} iterations.",
        f"Energy check: {heat_w:.4g} W leaves the solids against {info.power_w:.4g} W put in "
        f"({100 * state.balance_error:.2g} % apart). Radiation is not included.",
        "per-region: " + "; ".join(per_region) + ".",
        f"solid temperature {t_min:.1f}-{t_max:.1f} C.",
    ]
    return FoamResult(
        drag_n=0.0, lift_n=0.0, cd=0.0, frontal_area_mm2=info.frontal_area_mm2,
        reynolds_note=(
            f"OpenFOAM CHT (conjugate) - Re {info.reynolds:,.0f}; {info.power_w:.1f} W in "
            f"{'solid' if n == 1 else f'{n} solids'} (k={info.solid_kappa:.0f} W/mK), inlet "
            f"{t_in:.0f} C -> part {t_mean:.1f} C (peak {t_max:.1f} C)."),
        trace=[], slices=[], slice_transforms=[], streamline_points=[], streamline_speeds=[],
        diverged=False, steps_run=state.iteration, reynolds=info.reynolds,
        ref_area_mm2=info.frontal_area_mm2, cp_min=t_min, cp_max=t_max, vmax_mps=info.speed_mps,
        solver_notes=notes, overlay_path=overlay_path, scalar_fields=["temperature"],
        converged=True, residual=state.balance_error, turbulence=info.turbulence,
        blockage=info.mesh.blockage, heat_w=heat_w, wall_t_mean_c=t_mean, wall_t_max_c=t_max)
