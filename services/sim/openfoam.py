"""OpenFOAM external-aero RANS bridge — a drop-in alternative to the LBM wind tunnel.

``run_openfoam_tunnel`` has the *same signature and return type* as
``services.sim.lbm.run_wind_tunnel`` so the sim worker can dispatch to either engine behind one
``sim_run_flow`` RPC.  It:

  1. builds an OpenFOAM case from the part STL (services.sim.foam_case),
  2. meshes it (blockMesh -> surfaceFeatureExtract -> snappyHexMesh) and solves steady
     incompressible RANS (simpleFoam, k-omega SST) via the active runner
     (services.sim.foam_runner: native Windows OpenFOAM preferred, WSL fallback),
  3. streams solver residuals/forces to ``on_progress`` for the live UI, and
  4. post-processes the result into a FlowResult with a ready-made viewport overlay
     (services.sim.foam_post).

Requires a provisioned OpenFOAM (see tools/provision_openfoam.py).  Raises RuntimeError with a
clear message if none is reachable, which the worker surfaces as a structured error.
"""

from __future__ import annotations

import math
import os
import re
import shutil
import tempfile
from pathlib import Path
from typing import Callable, Dict, List, Optional, Tuple

from services.sim.foam_case import build_case
from services.sim.foam_runner import FoamError, get_runner

_TIME_RE = re.compile(r"^Time = ([0-9.eE+-]+)")
_CD_RE = re.compile(r"^Cd:\s+(\S+)")
_CL_RE = re.compile(r"^Cl:\s+(\S+)")
_HEAT_RE = re.compile(r"^min/max/integ\(part\) = \S+ \S+ (\S+)")
_VELOCITY_RE = re.compile(r"Solving for U[xyz], Initial residual = ([^,\s]+),")
_CONVERGED_RE = re.compile(r"SIMPLE solution converged")

# A steady run ends when its forces have stopped moving, judged over this many iterations.
_SETTLE_WINDOW = 100
_SETTLE_MIN = 200
#: Largest drift of the mean drag between the halves of the averaging window that is reportable.
MAX_DRIFT = 0.02
#: Cell-size ratio between the reported mesh and the coarser check mesh.
CHECK_RATIO = 1.5


class History:
    """Per-iteration drag, lift and (thermal runs) wall heat flow, and whether they settled."""

    def __init__(self, thermal: bool = False) -> None:
        self.series: Dict[str, List[float]] = {"cd": [], "cl": []}
        if thermal:
            self.series["heat"] = []

    def add(self, name: str, value: float) -> None:
        if name in self.series:
            self.series[name].append(value)

    def _last(self, window: int) -> Dict[str, List[float]]:
        n = min(len(v) for v in self.series.values())
        return {k: v[max(0, n - window):n] for k, v in self.series.items()}

    @staticmethod
    def _spread(values: List[float]) -> Tuple[float, float, float]:
        """(mean, change of the mean between the two halves, peak-to-peak)."""
        half = len(values) // 2
        a, b = values[:half], values[half:]
        return (sum(values) / len(values), abs(sum(b) / len(b) - sum(a) / len(a)),
                max(values) - min(values))

    def settled(self) -> bool:
        """Every series: mean moved under 0.1 % and swing under 0.5 % over the last window
        (three times that with buoyancy, whose slow far-field plume keeps creeping)."""
        slack = 3.0 if "heat" in self.series else 1.0
        if min(len(v) for v in self.series.values()) < _SETTLE_MIN:
            return False
        last = {k: self._spread(v) for k, v in self._last(_SETTLE_WINDOW).items()}
        for name, (mean, drift, swing) in last.items():
            # Lift may be zero, so it is judged against drag as well.
            scale = max(abs(mean), 0.5 * abs(last["cd"][0]) if name == "cl" else 0.0, 1e-12)
            if drift > 1e-3 * slack * scale or swing > 5e-3 * slack * scale:
                return False
        return True

    def repeating(self) -> bool:
        """The forces keep swinging about means that no longer move: more iterations add nothing.

        Three blocks of 200 iterations agree on drag (and heat) within 0.5 %, and on lift within
        3 %. The run then ends early, still marked unsteady.
        """
        block = 2 * _SETTLE_WINDOW
        if min(len(v) for v in self.series.values()) < 3 * block:
            return False
        last = self._last(3 * block)
        for name, values in last.items():
            means = [sum(values[i * block:(i + 1) * block]) / block for i in range(3)]
            scale, limit = abs(means[-1]), 5e-3
            if name == "cl":
                scale, limit = max(scale, abs(sum(last["cd"][-block:]) / block)), 3e-2
            if max(means) - min(means) > limit * max(scale, 1e-12):
                return False
        return True

    def _whole_swings(self, window: int) -> int:
        """``window`` shortened to a whole number of swings of the drag, so that a cut-off swing
        does not shift the average. Unchanged when it holds less than two swings."""
        cd = self.series["cd"][-window:]
        mean = sum(cd) / len(cd)
        rises = [i for i in range(1, len(cd)) if cd[i - 1] < mean <= cd[i]]
        if len(rises) < 2:
            return window
        period = (rises[-1] - rises[0]) / (len(rises) - 1)
        return round(period * (window // period))

    def tail(self, stopped: bool = False) -> dict:
        """Averages over the last window of a settled run, or over the last half of one that
        reached its iteration cap still moving. ``stopped`` says that the solver ended because
        the run had settled: it does a few more iterations after that, and they must not
        overturn the verdict on a borderline value."""
        n = min(len(v) for v in self.series.values())
        if n < 20:
            raise ValueError(f"only {n} iterations of force history")
        steady = stopped or self.settled()
        window = min(n, _SETTLE_WINDOW if steady else max(_SETTLE_WINDOW, n // 2))
        if not steady:
            window = self._whole_swings(window)
        out = {"steady": steady, "window": window, "drift": 0.0}
        for name, values in self._last(window).items():
            mean, drift, swing = self._spread(values)
            out[name], out[name + "_swing"] = mean, swing
            if name != "cl":
                out["drift"] = max(out["drift"], drift / max(abs(mean), 1e-12))
        return out


def _require_runner():
    runner = get_runner()
    if runner is None:
        from services.installer.tool_setup import not_ready

        raise RuntimeError(
            not_ready("OpenFOAM", "OpenFOAM is not available. Provision it with "
                                  "`python -m tools.provision_openfoam --install`.")
        )
    runner.require_sound()
    return runner


def run_openfoam_tunnel(
    stl_path: str,
    direction: Tuple[float, float, float] = (1.0, 0.0, 0.0),
    speed_mps: float = 10.0,
    preset: str = "coarse",
    on_progress: Optional[Callable[[dict], None]] = None,
    max_steps: Optional[int] = None,
    aoa_deg: float = 0.0,
    sideslip_deg: float = 0.0,
    fluid: Optional[dict] = None,
    roughness_um: float = 0.0,
    ref_area_mm2: float = 0.0,
    thermal: Optional[dict] = None,
):
    """Run an OpenFOAM RANS wind tunnel.  Signature mirrors lbm.run_wind_tunnel.

    ``thermal`` (optional) switches to steady buoyant heat transfer (buoyantSimpleFoam) with a
    wall thermal BC — see services.sim.foam_case.build_case.
    """
    if thermal is not None and not isinstance(thermal, dict):
        raise ValueError("thermal must be a mapping")
    is_cht = bool(thermal and thermal.get("enabled") and thermal.get("mode") == "conjugate")
    if is_cht and max_steps is not None:
        raise ValueError(
            "max_steps is not supported by conjugate heat transfer: a run cut short has not "
            "reached its temperatures")

    # Conjugate heat transfer (solid + fluid) is a different solver/mesh path.
    if is_cht:
        return run_openfoam_cht(stl_path, direction, speed_mps, preset, on_progress,
                                aoa_deg, sideslip_deg, fluid, thermal)

    def prog(stage: str, pct: int, text: str, trace_point: Optional[dict] = None) -> None:
        if on_progress is None:
            return
        data = {"job_id": "openfoam", "stage": stage, "pct": int(pct), "text": text}
        if trace_point is not None:
            data["trace_point"] = trace_point
        on_progress(data)

    root = Path(tempfile.mkdtemp(prefix="chudware_foam_"))
    try:
        kind = "thermal" if (thermal and thermal.get("enabled")) else "aero"
        args = dict(n_proc=default_ranks(), direction=direction, speed_mps=speed_mps,
                    preset=preset, aoa_deg=aoa_deg, sideslip_deg=sideslip_deg, fluid=fluid,
                    ref_area_mm2=ref_area_mm2, thermal=thermal, max_iters=max_steps)
        prog("mesh", 1, f"Building OpenFOAM {kind} case ({preset})...")
        # Both cases are built before anything runs, so bad input fails at once.
        check = build_case(str(root / "check"), stl_path, coarsen=CHECK_RATIO, **args)
        info = build_case(str(root / "main"), stl_path, **args)
        runner = _require_runner()

        # The same flow on a mesh 1.5x coarser: the change between the two is the only
        # evidence of numerical error a single result can carry.
        try:
            rough = _mesh_and_solve(runner, check, prog, 2, 25, "check mesh")
        except FoamError as exc:
            rough = None
            check_failure = str(exc).splitlines()[0][:200]
        run = _mesh_and_solve(runner, info, prog, 25, 92, preset)
        if rough is None:
            run["notes"].append(
                f"No numerical error estimate: the coarser check mesh failed ({check_failure}).")

        prog("post", 92, "Post-processing (forces, Cp, streamlines)...")
        from services.sim.foam_post import postprocess
        result = postprocess(info.case_dir, info, run, rough)
        prog("post", 100, f"Done: {result.reynolds_note}")
        return result
    finally:
        # Keep the case on disk only if explicitly requested for debugging.
        if not os.environ.get("CHUDWARE_FOAM_KEEP"):
            shutil.rmtree(root, ignore_errors=True)


def default_ranks() -> int:
    """Processes per solve: half the logical cores, at most four."""
    asked = os.environ.get("CHUDWARE_FOAM_PROCS", "")
    if asked.isdigit() and int(asked) > 0:
        return int(asked)
    return max(1, min(4, (os.cpu_count() or 2) // 2))


_LAYER_ROW_RE = re.compile(r"^part\s+(\d+)\s+(\d+)\s+([0-9.eE+-]+)\s+([0-9.eE+-]+)\s+([0-9.eE+-]+)")
_CELLS_RE = re.compile(r"^\s*(?:Layer mesh|Snapped mesh)\s*:\s*cells:(\d+)")
_YPLUS_RE = re.compile(r"patch part y\+ : min = (\S+), max = (\S+), average = (\S+)")


def wall_faces(case: Path, patch: str = "part") -> int:
    """Faces of ``patch`` over the whole mesh, whether or not it is split over ranks."""
    files = (list(case.glob("processor*/constant/polyMesh/boundary"))
             or [case / "constant" / "polyMesh" / "boundary"])
    entry = re.compile(rf"\b{patch}\s*\{{[^}}]*?nFaces\s+(\d+);")
    return sum(int(n) for f in files if f.is_file()
               for n in entry.findall(f.read_text(encoding="latin-1")))


def _start_ranks(runner, case: Path, wanted: int) -> int:
    """Split the background mesh over ``wanted`` ranks; fall back to one if MPI is unusable."""
    if wanted < 2:
        return 1
    try:
        runner.run(str(case), "decomposePar", ["-no-fields"])
        runner.run(str(case), "checkMesh", np=wanted)
        return wanted
    except FoamError:
        for part in case.glob("processor*"):
            shutil.rmtree(part, ignore_errors=True)
        return 1


def _mesh_and_solve(runner, info, prog, lo: int, hi: int, label: str) -> Dict:
    """Mesh one case and iterate until its forces (or wall heat flow) settle."""
    case = Path(info.case_dir)
    mesh_end = lo + (hi - lo) // 4
    out: Dict = {"cells": 0, "layers": 0.0, "layer_coverage": 0.0, "y_plus": None,
                 "notes": [], "last_time": None}

    prog("mesh", lo, f"blockMesh ({label})...")
    runner.run(info.case_dir, "blockMesh")
    runner.run(info.case_dir, "surfaceFeatureExtract")
    ranks = _start_ranks(runner, case, info.n_proc)
    out["ranks"] = ranks

    def on_mesh(line: str) -> None:
        if m := _CELLS_RE.match(line):
            out["cells"] = int(m.group(1))
        elif m := _LAYER_ROW_RE.match(line):
            out["layers"], out["layer_coverage"] = float(m.group(3)), float(m.group(5))
        elif line.startswith("Shrinking and layer addition phase"):
            prog("mesh", (lo + mesh_end) // 2, f"snappyHexMesh: boundary layers ({label})...")

    prog("mesh", lo + 1, f"snappyHexMesh ({label})...")
    runner.run(info.case_dir, "snappyHexMesh", ["-overwrite"], on_line=on_mesh, np=ranks)
    if wall_faces(case) == 0:
        raise FoamError("snappyHexMesh", -1, "the part vanished from the mesh (no wall faces); "
                        "it is too thin for this preset, use a finer one")
    for part in case.glob("processor*"):
        shutil.rmtree(part / "0", ignore_errors=True)
        shutil.copytree(case / "0", part / "0")

    if not info.thermal:
        runner.run(info.case_dir, "potentialFoam", np=ranks)
    history = History(info.thermal)
    state = {"converged": False, "last_time": None, "invalid_output": None, "stopping": False,
             "settled": False, "residuals": []}
    q_area = 0.5 * info.rho_kgm3 * info.speed_mps ** 2 * info.ref_area_mm2 * 1e-6
    prog("solve", mesh_end, f"{info.app} ({label}, {out['cells']:,} cells, {ranks} cores)...")
    runner.run(info.case_dir, info.app, np=ranks,
               on_line=_solve_line(prog, info, q_area, state, history, mesh_end, hi, out))
    if state["invalid_output"]:
        raise FoamError(info.app, -1, state["invalid_output"])
    if state["last_time"] is None:
        raise FoamError(info.app, -1, "solver reported no iterations")
    out["last_time"] = state["last_time"]
    # It also ends by itself when the equations' own residuals reach their targets.
    out.update(history.tail(stopped=state["settled"] or state["converged"]))
    # Three velocity components per iteration; the worst one, averaged over the last iterations.
    tail = state["residuals"][-3 * _SETTLE_WINDOW:]
    out["residual"] = max((sum(tail[i::3]) / len(tail[i::3]) for i in range(3) if tail[i::3]),
                          default=0.0)
    out["cd"] -= info.buoyancy_n[0] / q_area
    out["cl"] -= info.buoyancy_n[2] / q_area
    if out["drift"] > MAX_DRIFT:
        raise FoamError(
            info.app, -1,
            f"forces were still drifting ({100 * out['drift']:.1f} % between the halves of the "
            f"last {out['window']} iterations) at the {info.iters}-iteration cap")
    return out


def run_openfoam_cht(stl_path, direction, speed_mps, preset, on_progress,
                     aoa_deg, sideslip_deg, fluid, thermal):
    """Conjugate heat transfer: mesh solid + fluid regions and iterate to the steady state."""
    from services.sim.foam_cht import build_cht_case

    # Multi-solid runs (thermal["solids"]) may omit stl_path; the reference length and area
    # then come from the first solid.
    if not stl_path and thermal.get("solids"):
        stl_path = thermal["solids"][0].get("stl_path")

    def prog(stage, pct, text, trace_point=None):
        if on_progress is None:
            return
        d = {"job_id": "openfoam-cht", "stage": stage, "pct": int(pct), "text": text}
        if trace_point is not None:
            d["trace_point"] = trace_point
        on_progress(d)

    case_dir = tempfile.mkdtemp(prefix="chudware_cht_")
    try:
        prog("mesh", 2, f"Building CHT case ({preset})...")
        info = build_cht_case(
            case_dir, stl_path, direction=direction, speed_mps=speed_mps, preset=preset,
            aoa_deg=aoa_deg, sideslip_deg=sideslip_deg, fluid=fluid,
            inlet_temp_c=float(thermal.get("inlet_temp_c", 20.0)),
            solid_kappa=float(thermal.get("solid_kappa", 200.0)),
            power_w=float(thermal.get("power_w", 20.0)),
            # Multi-solid seam: optional list of solid regions with per-solid heat sources
            # [{name, stl_path, kappa_w_mk, power_w}, ...]; overrides the single-solid form.
            solids=thermal.get("solids"), n_proc=default_ranks())
        runner = _require_runner()

        prog("mesh", 6, "blockMesh...")
        runner.run(case_dir, "blockMesh")
        runner.run(case_dir, "surfaceFeatureExtract")
        prog("mesh", 8, "snappyHexMesh (solids and fluid)...")
        runner.run(case_dir, "snappyHexMesh", ["-overwrite"])
        prog("mesh", 24, "splitMeshRegions (solid/fluid)...")
        if len(info.solid_regions) > 1:
            runner.run(case_dir, "topoSet")
        runner.run(case_dir, "splitMeshRegions", ["-cellZones", "-overwrite"])
        missing = [r for r in info.solid_regions
                   if not (Path(case_dir) / "constant" / r / "polyMesh" / "owner").is_file()]
        if missing:
            raise FoamError("snappyHexMesh", -1, f"solids {missing} are too thin for the "
                            f"{preset!r} mesh and vanished from it; use a finer preset")
        if not (Path(case_dir) / "constant" / "fluid" / "polyMesh" / "owner").is_file():
            raise FoamError("splitMeshRegions", -1, "the solids enclose a sealed air pocket, "
                            "which this set-up cannot solve; open it or fill it with a solid")

        prog("mesh", 24, "snappyHexMesh (boundary layers in the fluid)...")
        runner.run(case_dir, "snappyHexMesh", ["-region", "fluid", "-overwrite"])

        state = CHTState(info.solid_regions, info.power_w, info.inlet_temp_k)
        prog("solve", 25, f"{info.app} (at most {info.iters} iterations)...")
        runner.run(case_dir, info.app, on_line=_cht_line(prog, info.iters, state, case_dir))
        state.require_steady(info.iters)

        prog("post", 92, "Post-processing (solid temperatures)...")
        from services.sim.foam_post import postprocess_cht
        result = postprocess_cht(case_dir, info, state)
        prog("post", 100, f"Done: {result.reynolds_note}")
        return result
    finally:
        if not os.environ.get("CHUDWARE_FOAM_KEEP"):
            shutil.rmtree(case_dir, ignore_errors=True)


class CHTState:
    """Per-iteration heat balance and peak temperature of every solid."""

    WINDOW = 50
    MIN_ITERS = 200
    #: Heat leaving the solids must match the heat put in, and peaks must stand still.
    BALANCE = 0.01
    DRIFT = 0.002

    def __init__(self, solids, power_w: float, inlet_k: float) -> None:
        self.solids, self.power_w, self.inlet_k = tuple(solids), power_w, inlet_k
        self.iteration = 0
        self.region: Optional[str] = None
        self.peak: Dict[str, List[float]] = {r: [] for r in self.solids}
        self.heat: List[float] = []

    @property
    def balance_error(self) -> float:
        return abs(self.heat[-1] / self.power_w - 1.0) if self.heat else math.inf

    @property
    def drift(self) -> float:
        """Largest change of a solid's temperature rise over the last window, as a fraction."""
        worst = 0.0
        for values in self.peak.values():
            if len(values) <= self.WINDOW:
                return math.inf
            rise = max(abs(values[-1] - self.inlet_k), 1e-9)
            worst = max(worst, (max(values[-self.WINDOW:]) - min(values[-self.WINDOW:])) / rise)
        return worst

    def settled(self) -> bool:
        return (self.iteration >= self.MIN_ITERS and self.balance_error < self.BALANCE
                and self.drift < self.DRIFT)

    def require_steady(self, cap: int) -> None:
        """Refuse a result whose heat does not balance or that was still warming up."""
        if self.balance_error > 3.0 * self.BALANCE or self.drift > 5.0 * self.DRIFT:
            raise FoamError(
                "chtMultiRegionSimpleFoam", -1,
                f"not steady after {self.iteration} of {cap} iterations: "
                f"{self.heat[-1] if self.heat else math.nan:.4g} W leaves the solids against "
                f"{self.power_w:.4g} W put in, and the hottest solid still moves "
                f"{100 * self.drift:.2g} % per {self.WINDOW} iterations")


_REGION_RE = re.compile(r"^Solving for (?:fluid|solid) region (\S+)")
_MINMAX_T_RE = re.compile(r"^Min/max T:\s*(\S+)\s+(\S+)")
_IFACE_HEAT_RE = re.compile(r"^min/max/integ\((fluid_to_\w+)\) = \S+ \S+ (\S+)")


def _cht_line(prog, iters: int, state: CHTState, case_dir: str) -> Callable[[str], None]:
    heat: Dict[str, float] = {}
    stopping = False

    def on_line(line: str) -> None:
        nonlocal stopping
        line = line.strip()
        if m := _TIME_RE.match(line):
            if heat:
                state.heat.append(sum(heat.values()))
                heat.clear()
            state.iteration = int(float(m.group(1)))
            if not stopping and state.settled():
                stopping = True
                _stop_solver(case_dir)
            if state.iteration % 10 == 0:
                prog("solve", 25 + int(65 * min(1.0, state.iteration / iters)),
                     f"iteration {state.iteration}/{iters}")
        elif m := _REGION_RE.match(line):
            state.region = m.group(1)
        elif m := _MINMAX_T_RE.match(line):
            if state.region in state.peak:
                state.peak[state.region].append(float(m.group(2)))
        elif m := _IFACE_HEAT_RE.match(line.replace(",", "")):
            heat[m.group(1)] = float(m.group(2))
    return on_line


def _stop_solver(case_dir: str) -> None:
    """Ask a running solver to write its fields and end (it re-reads controlDict every step)."""
    path = Path(case_dir) / "system" / "controlDict"
    path.write_text(re.sub(r"stopAt\s+\w+;", "stopAt          writeNow;",
                           path.read_text(encoding="ascii")), encoding="ascii", newline="\n")


def _solve_line(prog, info, drag_factor: float, state: dict, history: History,
                lo: int, hi: int, out: dict) -> Callable[[str], None]:
    """Parse solver stdout: iteration, force coefficients, y+ and convergence."""
    def number(text: str) -> Optional[float]:
        try:
            value = float(text)
        except ValueError:
            value = math.nan
        if math.isfinite(value):
            return value
        state["invalid_output"] = "forceCoeffs emitted a non-finite coefficient"
        return None

    def on_line(line: str) -> None:
        line = line.strip()
        if m := _TIME_RE.match(line):
            try:
                t = float(m.group(1))
            except ValueError:
                return
            if not math.isfinite(t):
                state["invalid_output"] = "solver emitted a non-finite iteration"
                return
            state["last_time"] = t
            if not state["stopping"]:
                state["settled"] = history.settled()
                state["stopping"] = state["settled"] or history.repeating()
                if state["stopping"]:
                    _stop_solver(info.case_dir)
            if int(t) % 10 == 0:
                pct = lo + int((hi - lo) * min(1.0, t / max(info.iters, 1)))
                prog("solve", pct, f"{info.app} iteration {int(t)}/{info.iters}")
        elif m := _VELOCITY_RE.search(line):
            state["residuals"].append(float(m.group(1)))
        elif m := _CD_RE.match(line):
            if (cd := number(m.group(1))) is not None:
                history.add("cd", cd)
                prog("solve", -1, "", trace_point={
                    "step": int(state["last_time"] or 0),
                    "drag": cd * drag_factor - info.buoyancy_n[0]})
        elif m := _CL_RE.match(line):
            if (cl := number(m.group(1))) is not None:
                history.add("cl", cl)
        elif m := _HEAT_RE.match(line.replace(",", "")):
            if (heat := number(m.group(1))) is not None:
                history.add("heat", heat)
        elif m := _YPLUS_RE.search(line):
            out["y_plus"] = tuple(float(v) for v in m.groups())
        elif _CONVERGED_RE.search(line):
            state["converged"] = True
    return on_line
