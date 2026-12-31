"""Multi-physics worker endpoints — the GUI-facing mirror of the advanced
simulation + cross-sim-handoff MCP tools.

Registered into the JSON-RPC worker (``engine_oracle/worker.py``) so the desktop
Simulate workspace drives the SAME implementations as the MCP tools (the fw_* /
firmware worker_rpc pattern): thin ``(params, emit)`` adapters over framework-free
module functions.

Endpoints:
  sim_caps            capability doctor for the Simulate tab's honest gating: CalculiX
                      presence (contact proxy), vibration post-processing (numpy),
                      and which cross-sim handoff endpoints are actually servable —
                      including a forward probe for the heatsink picker so the
                      GUI button lights up the moment that tool lands.
  sim_openfoam_start/status/cancel  airflow study of the Simulate panel on OpenFOAM, as a
                      sim.jobs background job (the job run_cfd_accurate starts).
  sim_run_contact     CalculiX nonlinear contact two-block proxy (run_fea_contact).
  sim_freq_response   modal-superposition sine and random post-processing over
                      a C++ core sim_run_modal result (run_fea_frequency_response's
                      math, engine_oracle/sim/vibration.py).
  ecad_thermal_handoff  board JSON -> solved thermal FEA study + aicad.simhandoff/1
                      envelope (services/mcp/ecad_thermal.thermal_handoff_impl — the
                      same impl the MCP tool wraps).
  piping_verify_cfd   1D-vs-3D pressure-drop verification envelope
                      (services.piping.cfd_handoff.verify_pressure_drop).

Graceful posture (firmware contract): expected failures come back as result payloads
(``{ok:false, error|skipped, hint}``), never raised exceptions.
"""

from __future__ import annotations

import json
import math
import os
from typing import Callable, Optional


def _wrap(fn: Callable[[dict], dict]) -> Callable[[dict, Callable], dict]:
    def handler(params: dict, emit) -> dict:  # noqa: ANN001
        del emit
        try:
            result = fn(params or {})
            if not isinstance(result, dict):
                return {"ok": False,
                        "error": f"{fn.__name__} returned a non-object result"}
            json.dumps(result, allow_nan=False)
            return result
        except Exception as exc:  # noqa: BLE001 — worker contract: payloads, not raises
            return {"ok": False, "error": f"{type(exc).__name__}: {exc}"}

    return handler


def _finite_param(params: dict, key: str, default: float, *,
                  positive: bool = False) -> float:
    raw = default if params.get(key) is None else params[key]
    value = float(raw)
    if not math.isfinite(value):
        raise ValueError(f"{key} must be finite")
    if positive and value <= 0.0:
        raise ValueError(f"{key} must be > 0")
    return value


def _positive_int_param(params: dict, key: str, default: int) -> int:
    raw = default if params.get(key) is None else params[key]
    if isinstance(raw, bool):
        raise ValueError(f"{key} must be a positive integer")
    value = int(raw)
    if value != float(raw) or value <= 0:
        raise ValueError(f"{key} must be a positive integer")
    return value


# --------------------------------------------------------------------------- capability doctor

def _heatsink_endpoint() -> Optional[Callable]:
    """Forward probe for the heatsink selection loop. Returns the callable
    when the tool has landed as an importable impl, else None — the GUI's 'Pick
    heatsink' button is wired behind this check and lights up when the tool is present.

    Prefers services.mcp.heatsink (where the tool actually lives) over a historical
    probe on ecad_thermal. Worker adapters accept a params-dict and return a dict.
    """
    try:
        from services.mcp import heatsink as hs
        fn = getattr(hs, "heatsink_select_from_params", None)
        if callable(fn):
            return fn
        # Fallback: kwargs-style impl wrapped as params-dict
        impl = getattr(hs, "heatsink_select_impl", None)
        if callable(impl):
            def _wrap_impl(params: dict) -> dict:
                p = params or {}
                return impl(
                    component_ref=str(p.get("component_ref") or ""),
                    tj_target_c=p.get("tj_target_c"),
                    t_case_target_c=p.get("t_case_target_c"),
                    tim_t_mm=float(p.get("tim_t_mm") if p.get("tim_t_mm") is not None
                                   else hs.TIM_T_MM_DEFAULT),
                    tim_k_w_mk=float(p.get("tim_k_w_mk") if p.get("tim_k_w_mk") is not None
                                     else hs.TIM_K_W_MK_DEFAULT),
                    include_library=bool(p.get("include_library", True)),
                    include_parametric=bool(p.get("include_parametric", True)),
                    max_candidates=int(p.get("max_candidates")
                                       if p.get("max_candidates") is not None else 8),
                )
            return _wrap_impl
    except Exception:  # noqa: BLE001
        pass
    try:
        from services.mcp import ecad_thermal as et
    except Exception:  # noqa: BLE001
        return None
    for name in ("heatsink_select_impl", "heatsink_select", "select_heatsink"):
        fn = getattr(et, name, None)
        if callable(fn):
            return fn
    return None


def _sim_caps(params: dict) -> dict:
    del params
    caps: dict = {"ok": True}
    try:
        from services.installer.tool_setup import not_ready
        from services.mcp import fea_advanced as fa
        ccx = fa.ccx_path()
        caps["ccx"] = {"found": bool(ccx), "path": ccx or "",
                       "hint": "" if ccx else
                       "The legacy contact proxy needs CalculiX (ccx). "
                       + not_ready("CalculiX", "Install ccx or set CHUDWARE_CCX.")}
    except Exception as e:  # noqa: BLE001
        caps["ccx"] = {"found": False, "path": "", "hint": f"fea_advanced unavailable: {e}"}
    try:
        import numpy  # noqa: F401
        from ..sim import vibration  # noqa: F401
        caps["freq_response"] = {"available": True, "hint": ""}
    except Exception as e:  # noqa: BLE001
        caps["freq_response"] = {"available": False,
                                 "hint": f"vibration post-processing unavailable: {e}"}
    from services.sim.foam_runner import capabilities
    foam = capabilities()
    caps["openfoam"] = {"available": bool(foam["openfoam"]),
                        "version": foam["openfoam_version"] or "",
                        "hint": "" if foam["openfoam"] else _openfoam_missing()}
    # Handoff seam availability (aicad.simhandoff/1 producers/consumers).
    ecad_hint = ""
    try:
        from services.mcp.ecad_thermal import thermal_handoff_impl  # noqa: F401
        ecad_ok = True
    except Exception as e:  # noqa: BLE001
        ecad_ok, ecad_hint = False, str(e)
    piping_hint = ""
    try:
        from services.piping.cfd_handoff import verify_pressure_drop  # noqa: F401
        piping_ok = True
    except Exception as e:  # noqa: BLE001
        piping_ok, piping_hint = False, str(e)
    caps["handoffs"] = {
        "ecad_thermal": {"available": ecad_ok, "hint": ecad_hint},
        "heatsink_select": {"available": _heatsink_endpoint() is not None,
                            "hint": "" if _heatsink_endpoint() is not None else
                            "heatsink selection loop not installed yet"},
        # motion_fea_handoff needs the MCP session's motion+static chaining; no worker
        # mirror yet — the GUI shows honest guidance instead of a dead button.
        "motion_fea": {"available": False,
                       "hint": "run via the MCP tool motion_fea_handoff (agent copilot) — "
                               "worker mirror pending"},
        "piping_verify_cfd": {"available": piping_ok, "hint": piping_hint},
    }
    return caps


# ------------------------------------------------------------- airflow on OpenFOAM (panel)

def _openfoam_missing() -> str:
    from services.installer.tool_setup import not_ready
    return not_ready("OpenFOAM", "OpenFOAM is not available on this machine. Install the "
                                 "official v2412 package from openfoam.com.")


def _sim_openfoam_start(params: dict) -> dict:
    """Start the panel's airflow study: the setup sim_run_flow takes, solved by OpenFOAM."""
    from services.sim import jobs
    from services.sim.foam_runner import capabilities

    if not capabilities()["openfoam"]:
        return {"ok": False, "code": "openfoam_not_installed", "error": _openfoam_missing()}
    if params.get("thermal"):
        return {"ok": False, "code": "unsupported",
                "error": "This panel runs OpenFOAM for airflow only. Turn heat transfer off."}
    fluid = params["fluid"]
    job = jobs.start("cfd_openfoam_panel", "openfoam_tunnel", {
        "stl_path": params["stl_path"],
        "direction": params["direction"],
        "speed_mps": params["speed_mps"],
        "aoa_deg": params.get("aoa_deg", 0.0),
        "sideslip_deg": params.get("sideslip_deg", 0.0),
        "ref_area_mm2": params.get("ref_area_mm2", 0.0),
        "preset": params["preset"],
        "fluid": {"nu": fluid["kinematic_visc_m2s"], "rho": fluid["density_kgm3"]},
        "overlay": True,
    })
    return {"ok": True, "job_id": job["job_id"]}


def _sim_openfoam_status(params: dict) -> dict:
    """{ok, state, stage, pct, text}, plus result when done or error when failed."""
    from services.sim import jobs

    job_id = str(params.get("job_id", ""))
    st = jobs.status(job_id)
    progress = st.get("progress") or {}
    out = {"ok": True, "job_id": job_id, "state": st.get("state", jobs.FAILED),
           **{key: progress.get(key, default)
              for key, default in (("stage", ""), ("pct", 0), ("text", ""))}}
    if out["state"] == jobs.DONE:
        out["result"] = jobs.raw_result(job_id)
    if out["state"] == jobs.FAILED or (out["state"] == jobs.DONE and out["result"] is None):
        out.update(state=jobs.FAILED,
                   error=str(st.get("error") or "the OpenFOAM run left no result"))
    return out


def _sim_openfoam_cancel(params: dict) -> dict:
    from services.sim import jobs
    return jobs.cancel(str(params.get("job_id", "")))


# --------------------------------------------------------------------------- ccx proxies

def _sim_run_contact(params: dict) -> dict:
    """Run the CalculiX two-block contact proxy and require force balance."""
    try:
        length = _finite_param(params, "L_mm", 50.0, positive=True)
        width = _finite_param(params, "b_mm", 50.0, positive=True)
        height = _finite_param(params, "h_mm", 20.0, positive=True)
        modulus = _finite_param(params, "E_mpa", 200000.0, positive=True)
        poisson = _finite_param(params, "nu", 0.3)
        pressure = _finite_param(params, "pressure_mpa", 1.0, positive=True)
    except (TypeError, ValueError, OverflowError) as exc:
        return {"ok": False, "error": f"invalid contact setup: {exc}"}
    if not -1.0 < poisson < 0.5:
        return {"ok": False, "error": "invalid contact setup: nu must be between -1 and 0.5"}

    from services.mcp import fea_advanced as fa
    if fa.ccx_path() is None:
        return fa._ccx_absent_result("nonlinear contact")  # noqa: SLF001
    generated = fa.build_contact_block_inp(
        length, width, height, modulus, poisson, pressure)
    run = fa.run_ccx(generated["inp"], job="contact")
    if run.get("skipped"):
        return run
    if not run.get("ok") or not run.get("dat_path"):
        return {"ok": False, "error": run.get("stderr", "")[-400:]
                or run.get("error", "ccx contact run failed"),
                "backend": run.get("backend")}
    reaction_per_node = fa.parse_dat_nodal(
        run["dat_path"], "RF", generated["base_nodes"], component=3)
    if reaction_per_node is None or not math.isfinite(float(reaction_per_node)):
        return {"ok": False, "error": "CalculiX contact result has no finite base reaction",
                "backend": run.get("backend")}
    reaction = abs(float(reaction_per_node) * len(generated["base_nodes"]))
    applied = float(generated["applied_load_n"])
    if not math.isfinite(applied) or applied <= 0.0:
        return {"ok": False, "error": "contact applied load is non-finite",
                "backend": run.get("backend")}
    balance_pct = 100.0 * abs(reaction - applied) / applied
    if balance_pct > 5.0:
        return {"ok": False, "error": "contact solve failed force balance",
                "backend": run.get("backend"),
                "applied_load_n": round(applied, 3),
                "base_reaction_n": round(reaction, 3),
                "reaction_balance_error_pct": round(balance_pct, 3)}
    return {"ok": True, "backend": run["backend"],
            "solver": "CalculiX *STATIC,NLGEOM + *CONTACT PAIR (two-block proxy)",
            "applied_load_n": round(applied, 3),
            "base_reaction_n": round(reaction, 3),
            "reaction_balance_error_pct": round(balance_pct, 3),
            "note": "box-proxy contact conservation check sized to the part bounding "
                    "box; base reaction should equal the applied load. ccx GPL-2.0 subprocess."}


# --------------------------------------------------------------------------- frequency response

def _shapes_of_file(path: str, n_modes: int, n_nodes: int) -> list:
    """The mode shapes in one row, then each steady shape, from the file that ``sim_run_modal`` wrote. It is read once and removed."""
    import numpy as np

    if not str(path).endswith(".shapes"):
        raise ValueError("shapes_path must name a .shapes file of a modal solve")
    try:
        values = np.fromfile(path, dtype="<f8")
        os.remove(path)
    except OSError as exc:
        raise ValueError(f"the mode shapes could not be read ({exc.strerror}); run the study again") from exc
    modes, one = 3 * n_modes * n_nodes, 3 * n_nodes
    if values.size < modes or (values.size - modes) % one:
        raise ValueError("the file of the mode shapes does not fit the study; run it again")
    return [values[:modes], *(values[at:at + one] for at in range(modes, values.size, one))]


def _sim_freq_response(params: dict) -> dict:
    """Validate and post-process a core modal result into harmonic and random response."""
    try:
        from ..sim.vibration import (
            band_warning, checked_points, damping_note, respond_along,
            with_resonances)
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "error": f"vibration post-processing unavailable: {exc}",
                "hint": "numpy is required for the frequency-response leg"}

    try:
        raw_freqs = params.get("freqs_hz")
        raw_shapes = params.get("mode_shapes")
        steady = [params.get("steady_shape"), *(params.get("more_steady_shapes") or [])]
        if not isinstance(raw_freqs, (list, tuple)) or not raw_freqs:
            raise ValueError("need freqs_hz from a modal solve")
        if params.get("shapes_path"):
            raw_shapes, *steady = _shapes_of_file(params["shapes_path"], len(raw_freqs), _positive_int_param(params, "n_nodes", 0))
        elif not isinstance(raw_shapes, (list, tuple)) or not raw_shapes:
            raise ValueError("need mode_shapes from a modal solve")
        freqs = [float(f) for f in raw_freqs]
        if any(not math.isfinite(f) or f < 0.0 for f in freqs):
            raise ValueError("freqs_hz must contain finite non-negative frequencies")
        if not any(f > 0.0 for f in freqs):
            raise ValueError("modal result has no elastic mode")
        n_nodes = _positive_int_param(params, "n_nodes", 0)
        by_force = params.get("force_participation")  # a load on the part swings and its supports rest
        participation = [x for own in by_force for x in (own, 0.0, 0.0)] if by_force else params.get("participation")
        if not isinstance(participation, (list, tuple)) or not participation:
            raise ValueError("need participation from a modal solve; re-run the modal study")
        direction_raw = [1.0, 0.0, 0.0] if by_force else params.get("excitation_dir")
        direction_raw = [0.0, 0.0, 1.0] if direction_raw is None else direction_raw
        several = isinstance(direction_raw, (list, tuple)) and direction_raw and isinstance(direction_raw[0], (list, tuple))
        axes = []
        for raw in direction_raw if several else [direction_raw]:
            if not isinstance(raw, (list, tuple)) or len(raw) != 3:
                raise ValueError("excitation_dir must contain three components")
            axes.append([float(value) for value in raw])
            if any(not math.isfinite(value) for value in axes[-1]) or not any(value != 0.0 for value in axes[-1]):
                raise ValueError("excitation_dir must be finite and non-zero")
        zeta = _finite_param(params, "zeta", 0.02, positive=True)
        if zeta >= 1.0:
            raise ValueError("zeta must be less than 1 for modal resonance response")
        damping_levels = params.get("damping_levels") or None
        base_accel = 1.0 if by_force else _finite_param(params, "base_accel_g", 1.0, positive=True)

        raw_sweep = params.get("sweep_hz")
        if raw_sweep:
            sweep = [float(f) for f in raw_sweep]
        else:
            low, high = 10.0, 2000.0
            if params.get("sine_levels"):
                points = checked_points(params["sine_levels"], "sine_levels", "g")
                low, high = points[0][0], points[-1][0]
            sweep = [low * (high / low) ** (i / 199.0) for i in range(199)] + [high]
        if not sweep or any(not math.isfinite(f) or f <= 0.0 for f in sweep):
            raise ValueError("sweep_hz must contain finite positive frequencies")
        sweep = with_resonances(sweep, freqs)

        spec = params.get("vibration_spec")
        if spec is not None and not isinstance(spec, dict):
            raise ValueError("vibration_spec must be an object")
        psd_input = params.get("psd_breakpoints") or None
        harmonic, found, verdict = respond_along(
            axes, steady or [None],
            spec=spec, shaking=params.get("shaking"), sweep_hz=sweep, base_accel_g=base_accel,
            sine_levels=params.get("sine_levels") or None, psd=psd_input,
            freqs_hz=freqs, mode_shapes_flat=raw_shapes, n_nodes=n_nodes,
            participation=participation, by_force=bool(by_force), zeta=zeta, damping_levels=damping_levels,
            at_nodes=params.get("at_nodes") or [])
        if psd_input:
            random: dict = {**(found or {}), "ok": bool(found)}
        else:
            random = {"ok": False, "reason": "no_psd_provided",
                      "hint": "Provide psd_breakpoints=[[f_hz, g2_per_hz], ...] for "
                              "the response to random vibration."}
    except (TypeError, ValueError, OverflowError) as exc:
        return {"ok": False, "error": f"invalid frequency-response setup: {exc}"}

    caution = band_warning(harmonic, random)
    return {"ok": True, "freqs_hz": freqs, "harmonic": harmonic, "random": random,
            "verdict": verdict,
            **({"band_warning": caution} if caution else {}),
            "damping_assumption": damping_note(zeta, damping_levels)}


# --------------------------------------------------------------------------- handoffs

def _ecad_thermal_handoff(params: dict) -> dict:
    """Validate worker-only scalars before dispatching the shared ECAD thermal handoff."""
    mesh_fineness = _finite_param(params, "mesh_fineness", 0.35, positive=True)
    if mesh_fineness > 1.0:
        return {"ok": False, "error": "mesh_fineness must be in (0, 1]"}
    h_value = params.get("h_w_m2k")
    if h_value is not None:
        h_value = _finite_param(params, "h_w_m2k", 0.0, positive=True)
    ambient = params.get("t_amb_c")
    if ambient is not None:
        ambient = _finite_param(params, "t_amb_c", 0.0)
    from services.mcp.ecad_thermal import thermal_handoff_impl
    return thermal_handoff_impl(
        params.get("board") or {},
        doc_id=str(params.get("doc_id") or ""),
        environment=str(params.get("environment") or "still_air"),
        h_w_m2k=h_value,
        t_amb_c=ambient,
        include_trace_heating=bool(params.get("include_trace_heating", False)),
        transient=params.get("transient"),
        mesh_fineness=mesh_fineness,
        dry_run=bool(params.get("dry_run", False)),
        overlay=True)


def _heatsink_select(params: dict) -> dict:
    """Delegate only when the capability exists and require an object result."""
    fn = _heatsink_endpoint()
    if fn is None:
        return {"ok": False, "skipped": True,
                "error": "heatsink selection loop not installed yet",
                "hint": "the 'Pick heatsink' action lights up when the heatsink tool is installed"}
    out = fn(params or {})
    if isinstance(out, str):
        try:
            out = json.loads(out)
        except Exception:  # noqa: BLE001
            return {"ok": False, "error": "heatsink_select returned non-JSON output"}
    if not isinstance(out, dict):
        return {"ok": False, "error": "heatsink_select returned a non-object result"}
    return out


def _piping_verify_cfd(params: dict) -> dict:
    """{solve_result: <piping_solve dict>, cfd_result: <run_cfd dict>,
    tolerance_pct?, run_id?} -> verify envelope (services.piping.cfd_handoff)."""
    from services.piping.cfd_handoff import verify_pressure_drop
    solve = params.get("solve_result")
    cfd = params.get("cfd_result")
    if not isinstance(solve, dict) or not isinstance(cfd, dict):
        return {"ok": False, "error": "need solve_result (piping_solve output) and "
                                      "cfd_result (run_cfd_* output) dicts"}
    tolerance = _finite_param(params, "tolerance_pct", 20.0)
    if tolerance < 0.0:
        return {"ok": False, "error": "tolerance_pct must be finite and >= 0"}
    return verify_pressure_drop(solve, cfd, tolerance_pct=tolerance,
                                run_id=params.get("run_id"))


WORKER_METHODS: dict[str, Callable] = {
    "sim_caps": _wrap(_sim_caps),
    "sim_openfoam_start": _wrap(_sim_openfoam_start),
    "sim_openfoam_status": _wrap(_sim_openfoam_status),
    "sim_openfoam_cancel": _wrap(_sim_openfoam_cancel),
    "sim_run_contact": _wrap(_sim_run_contact),
    "sim_freq_response": _wrap(_sim_freq_response),
    "ecad_thermal_handoff": _wrap(_ecad_thermal_handoff),
    "heatsink_select": _wrap(_heatsink_select),
    "piping_verify_cfd": _wrap(_piping_verify_cfd),
}
