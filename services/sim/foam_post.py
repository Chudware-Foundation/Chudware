"""Post-process a finished OpenFOAM run into a FlowResult + viewport overlay.

Reads the converged case with pyvista's native OpenFOAM reader (no foamToVTK hop) and:

* takes the settled Cd / Cl and wall heat flow from the run and ``forces`` for the resolved
  side force, never replacing missing solver output with a fabricated zero;
* draws the solver's own wall with the solver's own value on every wall face: Cp as the
  ``pressure_cp`` SCLR chunk, or the wall ``temperature``;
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


def _wall_overlay(info, walls: list, name: str, to_shown, inward: bool) -> Tuple[object, bytes]:
    """The solver's wall faces as a world-space body, and the field ``name`` on them.

    Each face keeps its own value on its own corners. The part's STL cannot carry the result: a
    block has 8 vertices, all at the corners, so the pressure at the middle of its front face
    was never stored. ``inward`` marks faces of the air mesh, whose normals point into the part.
    """
    from services.formats.mesh_body import MeshBody
    from services.sim import tessellate as tess

    verts, tris, values, start = [], [], [], 0
    for wall in walls:
        poly = wall.triangulate()
        verts.append(info.case_m_to_world_mm(poly.points))
        tris.append(poly.faces.reshape(-1, 4)[:, 1:] + start)
        values.append(to_shown(np.asarray(poly.cell_data[name], dtype=np.float64)))
        start += poly.n_points
    corner = np.concatenate(tris)
    if inward:
        corner = corner[:, ::-1]
    value = np.concatenate(values)
    body = tess.tessellate_mesh_body(MeshBody(verts=np.concatenate(verts), tris=corner),
                                     body_id=1, name="FlowModel", color=(0.78, 0.80, 0.82))
    shared = body.idx.reshape(-1)
    body.pos, body.nrm = body.pos[shared], body.nrm[shared]
    body.idx = np.arange(len(shared), dtype=np.uint32).reshape(-1, 3)
    return body, np.repeat(value, 3).astype(np.float32)


def _seeds(domain, part) -> np.ndarray:
    """Start points of the lines, from (xmin,xmax,ymin,ymax,zmin,zmax) of the domain and the part.

    Two sheets through the middle of the part, one upright and one across, as in the built-in
    solver (core/sim/flow_run.cpp): the flow around the part shows and the part stays in sight.
    """
    lines = 24
    along = -0.25 + 1.5 * (np.arange(lines) + 0.5) / lines
    width, height = part[3] - part[2], part[5] - part[4]
    x = max(part[0] - max(width, height), domain[0] + 0.02 * (domain[1] - domain[0]))
    middle = np.full(lines, 0.5)
    across, up = np.concatenate([middle, along]), np.concatenate([along, middle])
    return np.column_stack([np.full(2 * lines, x), part[2] + width * across, part[4] + height * up])


def _streamlines(internal, info: CaseInfo, part
                 ) -> Tuple[List[np.ndarray], List[np.ndarray], float]:
    """Integrate forward streamlines through the volume; return (polys_mm, speeds_mps, vmax)."""
    import pyvista as pv

    U = np.asarray(internal.point_data["U"], dtype=np.float64)
    vmax = float(np.linalg.norm(U, axis=1).max()) if U.size else info.speed_mps

    b = internal.bounds  # metres
    seed_poly = pv.PolyData(_seeds(b, part.bounds))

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

def build_overlay(info: CaseInfo, internal, part
                  ) -> Tuple[str, List[str], List[np.ndarray], List[np.ndarray]]:
    """Write the flow overlay AICM; return (path, scalar_fields, streamline_pts, streamline_speeds).

    Aero case: a ``pressure_cp`` SCLR. Thermal case: a ``temperature`` SCLR (degC). Both add a
    ``velocity`` LINS of streamlines. Every stored value is the solver's own, and the range is
    that of the whole wall: legend, probe and marked peak all read from them.
    """
    from services.sim import overlay as ov
    from services.sim import tessellate as tess

    if info.thermal:
        field = "temperature"
        bt, shown = _wall_overlay(info, [part], "T", lambda t: t - 273.15, inward=True)
    else:
        field = "pressure_cp"
        q_kin = 0.5 * info.speed_mps ** 2
        bt, shown = _wall_overlay(info, [part], "p", lambda p: p / q_kin, inward=True)
    chunks: list = [tess.scalar_chunk(1, field, shown)]
    scalar_fields: List[str] = [field]
    sl_pts, sl_spd, _ = _streamlines(internal, info, part)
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
    cd_error: float = -1.0          # total error of cd: mesh plus model; -1 = unchecked
    cl_error: float = -1.0          # numerical (mesh) error of cl; -1 = could not be estimated
    lift_error_n: float = -1.0      # the run's own error of lift: mesh plus half the swing; -1 = unknown
    side_error_n: float = -1.0      # side force is not kept from the check mesh, so unknown
    cd_mesh_error: float = -1.0     # numerical (mesh) error of cd; -1 = could not be estimated
    cd_model_error: float = -1.0    # error measured against references; -1 = unchecked
    shape_class: str = ""
    cd_swing: float = 0.0           # peak-to-peak movement of cd over the averaging window
    steady: bool = True             # False: the forces kept moving; values are averages
    settled: bool = True            # False: no converged answer, not a result to rely on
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


#: What was compared with references on these exact settings: kind of shape -> (error of the drag
#: that covers the worst case, as a share of the drag; {preset: Reynolds numbers of the cases}).
#: Anything else is unchecked and gets no error. Worst cases: 25 degree Ahmed body 16 % (sphere
#: 3 %, cube 2 %); 6:1 wing at 4 degrees 35 %, against a calculated drag (section plus lifting
#: line). Against a measurement (NACA Report 460, chord Re 3.23e6, coarse preset) a 6:1 NACA 0012
#: wing read 30 to 35 % above the measured drag at 4.2 degrees and 27 to 34 % at 8.3 degrees, with
#: 4 to 6 % too little lift; its Reynolds number on the span lies just outside the range below.
CHECKED = {
    "blunt": (0.20, {"coarse": (1.0e4, 4.2e6), "medium": (4.2e6,)}),
    "streamlined and lifting": (0.50, {"coarse": (6.0e6,)}),
}
_RE_SPAN = 3.0                  # a case speaks for Reynolds numbers up to this factor away
_LONG = 3.0                     # width across the flow over height: longer than this is "long"
_BLUNT_CD = 0.2                 # on frontal area: attached flow stays below it, unless it lifts a lot
_LIFTING, _BLUNT_CROSS = 3.0, 2.0   # force across the flow over drag; the car body has 1.6


def shape_class(info: CaseInfo, cd: float, cl: float, cs: float = 0.0) -> str:
    """Which measured error applies: judged by the force across the flow (lift ``cl`` and side
    force ``cs``), by the drag on the frontal area, which says whether the flow separated, and by
    the proportions across the flow."""
    cross = math.hypot(cl, cs)
    if cd * info.ref_area_mm2 / info.frontal_area_mm2 < _BLUNT_CD:
        return "streamlined and lifting" if cross > _LIFTING * abs(cd) else "streamlined"
    if cross > _BLUNT_CROSS * abs(cd):
        return "strongly lifting"       # a wing or a plate at a larger angle: unchecked
    across = sorted(info.size_mm[1:])
    return "long and blunt" if across[1] >= _LONG * across[0] else "blunt"


#: A steady iteration that keeps swinging, or whose velocity equations stay unsolved, has no
#: converged answer: a different relaxation factor gives a different drag.
MAX_SWING = 0.10        # peak to peak of drag or lift, as a share of the larger coefficient
MAX_RESIDUAL = 0.01     # worst velocity component, mean initial residual of the last iterations


SMALL_SWING = 0.02      # below this the swing says nothing about the real flow


def _swing(run: dict) -> float:
    # A plain float: the averages carry numpy numbers, whose comparisons JSON cannot store.
    return float(max(run["cd_swing"], run["cl_swing"])
                 / max(abs(run["cd"]), abs(run["cl"]), 1e-12))


def settled(run: dict) -> bool:
    return _swing(run) <= MAX_SWING and float(run["residual"]) <= MAX_RESIDUAL


def forces_note(run: dict) -> str:
    """How still the forces stood when the run ended."""
    if run["steady"]:
        return "forces settled."
    swing = (f"over the last {run['window']} iterations, which the values average, Cd moved by "
             f"{run['cd_swing']:.2g} ({100 * run['cd_swing'] / max(abs(run['cd']), 1e-12):.1f} %) "
             f"and Cl by {run['cl_swing']:.2g} peak to peak.")
    if _swing(run) <= SMALL_SWING:
        return "forces settled: " + swing
    return "forces did not settle: " + swing + " The real flow is probably unsteady."


def unsettled_note(run: dict) -> str:
    return (f"Not settled: this drag is not a result to rely on. The forces still swing (peak to "
            f"peak, Cd by {run['cd_swing']:.2g} and Cl by {run['cl_swing']:.2g}) and the velocity "
            f"residual stands at {run['residual']:.2g}, so other solver settings would give "
            "another drag. No error can be stated.")


def model_error(info: CaseInfo, kind: str) -> Optional[float]:
    """Error of the drag measured on comparable cases, as a share of it; None = unchecked."""
    share, cases = CHECKED.get(kind, (0.0, {}))
    if not info.thermal and any(tested / _RE_SPAN <= info.reynolds <= tested * _RE_SPAN
                                for tested in cases.get(info.preset, ())):
        return share
    return None


def induced_drag_error(cl: float, cl_error: float, area_mm2: float, span_mm: float) -> float:
    """Drag error that comes with an error in lift: the change of CL^2 S / (pi b^2).

    Without it a wing whose lift was still changing with the mesh could state no drag error at
    all, because the drag due to lift rose by what the drag of its section fell.
    """
    return 2.0 * abs(cl) * cl_error * area_mm2 / (math.pi * span_mm ** 2) if span_mm else 0.0


def postprocess(case_dir: str, info: CaseInfo, run: dict,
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
    if "p" not in part.cell_data:
        raise ValueError("OpenFOAM result is missing wall pressure")

    q = 0.5 * info.rho_kgm3 * info.speed_mps ** 2
    aref_m2 = info.ref_area_mm2 * 1e-6
    cd, cl = run["cd"], run["cl"]
    if not all(math.isfinite(v) for v in (cd, cl)):
        raise ValueError("force coefficients are not finite")
    side_n = parse_forces(case_dir, expected_time=expected)[1] - info.buoyancy_n[1]
    steps = int(round(expected))
    # Two meshes say nothing unless one is clearly coarser: 1.5 times larger cells give 2 to 3
    # times fewer of them.
    converged = settled(run)
    comparable = (bool(rough) and converged and settled(rough)
                  and run["cells"] >= 1.5 * rough["cells"])
    errors = {k: mesh_error(run[k], rough[k], CHECK_RATIO) if comparable else -1.0
              for k in ("cd", "cl", "heat") if k in run}
    if comparable:
        errors["cd"] += induced_drag_error(cl, errors["cl"], info.ref_area_mm2, info.size_mm[1])

    notes = list(run["notes"])
    notes.append(
        f"{info.app}, {info.turbulence}, {run['cells']:,} cells, {steps} iterations; "
        + forces_note(run))
    kind = shape_class(info, cd, cl, side_n / (q * aref_m2))
    share = model_error(info, kind) if converged else None
    model = -1.0 if share is None else share * abs(cd)
    if converged:
        notes += accuracy_notes(info, run, rough, errors, kind, share)
    else:
        notes.insert(0, unsettled_note(run))

    # The averaged lift lies within half its peak-to-peak movement.
    lift_error = errors["cl"] + 0.5 * run["cl_swing"] if errors["cl"] >= 0.0 else -1.0
    if lift_error >= 0.0 and not info.thermal:
        notes.append(
            f"Lift's \u00b1 is this run's own error: Cl {errors['cl']:.2g} from the mesh, which is twice the "
            f"difference between the two meshes, plus {0.5 * run['cl_swing']:.2g}, half its movement "
            "while it was averaged. Two meshes do not show how much a finer one would still change.")

    common = dict(
        drag_n=cd * q * aref_m2, lift_n=cl * q * aref_m2, side_n=side_n, cd=cd, cl=cl,
        ld=cl / cd if abs(cd) > 1e-9 else 0.0,
        frontal_area_mm2=info.frontal_area_mm2, ref_area_mm2=info.ref_area_mm2,
        side_area_mm2=info.plan_area_mm2, reynolds=info.reynolds, trace=[], slices=[],
        slice_transforms=[], diverged=False, converged=converged, steps_run=steps, residual=run["residual"],
        mass_imbalance=-1.0, vmax_mps=float(np.linalg.norm(U, axis=1).max()),
        cd_error=-1.0 if share is None else max(errors["cd"], 0.0) + model, cl_error=errors["cl"],
        lift_error_n=lift_error * q * aref_m2 if lift_error >= 0.0 else -1.0,
        cd_mesh_error=errors["cd"], cd_model_error=model, shape_class=kind, cd_swing=run["cd_swing"],
        steady=run["steady"] or _swing(run) <= SMALL_SWING, settled=converged, cells=run["cells"],
        y_plus=run["y_plus"][2] if run["y_plus"] else -1.0,
        layer_coverage=run["layer_coverage"], blockage=info.mesh.blockage,
        turbulence=info.turbulence)

    if info.thermal:
        if "T" not in part.cell_data:
            raise ValueError("OpenFOAM thermal result is missing wall temperature")
        t_c = np.asarray(part.cell_data["T"], dtype=np.float64) - 273.15
        if not t_c.size or not np.isfinite(t_c).all() or np.any(t_c <= -273.15):
            raise ValueError("OpenFOAM wall temperature is empty, non-finite, or below 0 K")
        area = np.asarray(part.compute_cell_sizes(length=False, volume=False)
                          .cell_data["Area"], dtype=np.float64)
        t_mean = float(np.average(t_c, weights=area))
        heat_w = run["heat"]
        t_in = info.inlet_temp_k - 273.15
        htc = heat_w / (area.sum() * (t_mean - t_in)) if abs(t_mean - t_in) > 1e-9 else 0.0
        t_lo, t_hi = float(t_c.min()), float(t_c.max())
        overlay_path, fields, sl_pts, sl_spd = build_overlay(info, internal, part)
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

    cp_all = np.asarray(part.cell_data["p"], dtype=np.float64) / (0.5 * info.speed_mps ** 2)
    if not cp_all.size or not np.isfinite(cp_all).all():
        raise ValueError("OpenFOAM wall pressure is empty or non-finite")
    cp_min, cp_max = float(cp_all.min()), float(cp_all.max())
    overlay_path, fields, sl_pts, sl_spd = build_overlay(info, internal, part)
    return FoamResult(
        **common, streamline_points=sl_pts, streamline_speeds=sl_spd, cp_min=cp_min, cp_max=cp_max,
        reynolds_note=(("" if converged else "Not settled, do not rely on this drag. ")
                       + f"OpenFOAM - Re {info.reynolds:,.0f}; Cd {cd:.4g}, Cl {cl:.4g} on "
                       f"Aref {info.ref_area_mm2:.0f} mm2."),
        solver_notes=notes, overlay_path=overlay_path, scalar_fields=fields)


def accuracy_notes(info: CaseInfo, run: dict, rough: Optional[dict], errors: dict,
                   kind: str, share: Optional[float]) -> List[str]:
    """Plain statements about how far this result can be trusted."""
    notes: List[str] = []
    if errors["cd"] >= 0.0:
        notes.append(
            f"Mesh error: Cd {run['cd']:.4g} +/- {errors['cd']:.2g}, Cl {run['cl']:.4g} +/- "
            f"{errors['cl']:.2g} (check mesh gave {rough['cd']:.4g} and {rough['cl']:.4g}).")
    elif rough and not settled(rough):
        notes.append("No mesh error could be estimated: the run on the check mesh did not settle.")
    elif rough:
        notes.append("No mesh error could be estimated: the check mesh is not clearly coarser "
                     f"({rough['cells']:,} cells against {run['cells']:,}).")
    if share is None:
        notes.append(
            "Unchecked: this drag has no stated accuracy. No comparable case (a "
            f"{kind} shape, {info.preset} preset, Reynolds number near {info.reynolds:.2g}"
            f"{', with heat transfer' if info.thermal else ''}) was compared with a reference.")
        if kind == "long and blunt":
            notes.append("Drag of a long blunt shape across the flow is likely too high: on a 5:1 "
                         "plate this method read 25 to 45 % above experiment and did not settle.")
    else:
        model = share * abs(run["cd"])
        basis = ("this rests on two 6:1 wings, one compared with a calculation and one with a measurement"
                 if kind == "streamlined and lifting" else
                 f"no {kind} shape compared with an experiment was further off")
        total = (f"Total: Cd +/- {errors['cd'] + model:.2g}." if errors["cd"] >= 0.0 else
                 "That is the model error alone; the mesh error is unknown and comes on top.")
        notes.append(f"Model error: Cd +/- {model:.2g}, {100 * share:.0f} %; {basis}. {total}")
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
    if kind in ("streamlined and lifting", "strongly lifting"):
        # benchmarks/openfoam/naca0012.py (against NASA's CFL3D), and a 100 x 600 mm wing against
        # the drag of its section with the same model plus lifting-line induced drag.
        notes.append(
            "Drag of a lifting body reads high on practical meshes. Measured with this set-up: a "
            "NACA 0012 section 5 to 15 % high at 10 degrees and 25 % high at 15 degrees; a wing of "
            "aspect ratio 6 up to 55 % above calculated drag at 4 degrees, and 27 to 35 % above "
            "measured drag at 4 and 8 degrees; its lift 9 % low to 8 % high. Stall was not checked "
            "for wings. This was measured on a wing section with a rounded nose; a flat plate at an "
            "angle was not compared.")
    if info.mesh.capped:
        notes.append("The part is long or intricate for this preset: surface cells were enlarged "
                     "to stay within its size budget. A finer preset resolves it better.")
    return notes


def _meshed_share(case_dir: str, regions, solids: list) -> dict:
    """{region: share of its drawn volume that the mesh fills with solid}.

    Parts may overlap (a component is sunk slightly into its board) and the overlap belongs to
    one of them, so cells of every solid inside the drawn shape count.
    """
    import pyvista as pv

    centres = pv.PolyData(np.concatenate([mesh.cell_centers().points for mesh, _ in solids]))
    volumes = np.concatenate([vol for _, vol in solids])
    share = {}
    for region in regions:
        drawn = pv.read(Path(case_dir) / "constant" / "triSurface" / f"{region}.stl").clean()
        inside = centres.select_interior_points(drawn, check_surface=False)["selected_points"]
        share[region] = float(volumes[np.asarray(inside, dtype=bool)].sum() / drawn.volume)
    return share


def postprocess_cht(case_dir: str, info, state) -> FoamResult:
    """Assemble the result of a steady conjugate run from every solid's temperature field."""
    import pyvista as pv
    from services.sim import tessellate as tess

    foam = Path(case_dir) / "case.foam"
    foam.write_text("", encoding="utf-8")
    reader = pv.OpenFOAMReader(str(foam))
    reader.set_active_time_value(max(reader.time_values))
    data = reader.read()

    t_in = info.inlet_temp_k - 273.15
    per_region: List[str] = []
    walls: list = []
    solids: list = []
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
        solids.append((mesh, vol))
        heat_content += mean * vol.sum()
        per_region.append(f"{region}: {mean:.1f} C mean, {t_c.max():.1f} C peak")
        t_min, t_max = min(t_min, float(t_c.min())), max(t_max, float(t_c.max()))
        boundary = data[region]["boundary"]
        walls += [boundary[name] for name in boundary.keys()]
    t_mean = heat_content / volume

    bt, t_surf = _wall_overlay(info, walls, "T", lambda t: t - 273.15, inward=False)
    chunks = [tess.scalar_chunk(1, "temperature", t_surf)]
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
    misshapen = [f"{region} {100 * share:.0f} %" for region, share
                 in _meshed_share(case_dir, info.solid_regions, solids).items()
                 if abs(share - 1.0) > 0.05]
    if misshapen:
        notes.append("The mesh is too coarse for the shape of some parts. Volume kept: "
                     + ", ".join(misshapen) + ". Their temperatures are less certain; use a finer "
                     "preset.")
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
