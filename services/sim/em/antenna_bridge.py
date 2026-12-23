"""What a PCB antenna design does: the design equations always, a full-wave simulation when openEMS is there.

* :func:`analytic_resonance` reads the design equations backwards, from size to frequency. It says
  nothing the design did not: its accuracy is the design rule's, measured in
  ``docs/simulation/SOLVER_VERIFICATION.md``.
* :func:`fullwave` lays the design's own copper on a mesh (:mod:`services.sim.em.antenna_model`) and
  runs openEMS, a separate program: match, band, efficiency and gain, for one antenna or for an array
  with all its feeds driven together. Without openEMS it returns ``{skipped: true, reason}``.
"""
from __future__ import annotations

import math
from typing import Any, Optional, Sequence, Union

from ...ecad.antenna import design_geometry, resonance_tolerance_pct
from ...sim.em import openems
from ...sim.em.analytic import C0

__all__ = ["analytic_resonance", "fullwave"]


# --------------------------------------------------------------------------- analytic


def _as_dimensions(spec: Union[dict, Any]) -> dict:
    """Normalise a design / dimensions / geometry payload into a dimensions dict."""
    if not isinstance(spec, dict):
        raise TypeError("antenna spec must be a dict")
    if "dimensions" in spec and isinstance(spec["dimensions"], dict):
        return dict(spec["dimensions"])
    if "kind" in spec and ("freq_hz" in spec or "length_mm" in spec or "width_mm" in spec
                           or "total_length_mm" in spec):
        return dict(spec)
    if "geometry" in spec and callable(spec.get("geometry")):
        # design_antenna result without pulling dimensions key? already handled above
        dims = spec.get("dimensions")
        if isinstance(dims, dict):
            return dict(dims)
    raise ValueError(
        "need a design dict with 'dimensions', or a flat dimensions dict "
        "(kind, freq_hz, …)")


def analytic_resonance(spec: Union[dict, Any]) -> dict:
    """Resonance the design equations give for the stored sizes (always available).

      * patch: f = c / (2 (L+2ΔL) √εeff)
      * monopole, ifa, pifa: f = vf · c / (4 L)

    This inverts the equations that chose the sizes, so it returns close to the target by
    construction and is not an independent check. ``tolerance_pct`` is how far the resonance of
    such designs was from the target in independent wave simulations, or None when none had a laminate
    as thick.
    """
    d = _as_dimensions(spec)
    kind = str(d.get("kind") or "unknown").lower()
    f_target = float(d.get("freq_hz") or 0.0)
    er = float(d.get("substrate_er") or 4.4)
    eeff = float(d.get("eeff") or d.get("feed", {}).get("eeff") or ((er + 1.0) / 2.0))
    bw_frac = float(d.get("bandwidth_frac") or 0.05)

    f_est = f_target
    method = "design-target"
    if kind == "patch" and d.get("length_mm") is not None:
        l_m = float(d["length_mm"]) * 1e-3
        dl_m = float(d.get("delta_l_mm") or 0.0) * 1e-3
        # Balanis 14-7 inverted: f = c / (2 (L+2ΔL) √εeff)
        denom = 2.0 * (l_m + 2.0 * dl_m) / float(d.get("velocity_factor") or 1.0 / math.sqrt(max(eeff, 1.0)))
        if denom > 0:
            f_est = C0 / denom
            method = "patch-Balanis-14.2"
    elif d.get("velocity_factor"):
        l_m = float(d.get("length_mm") or d.get("total_length_mm") or 0.0) * 1e-3
        if l_m > 0:
            f_est = float(d["velocity_factor"]) * C0 / (4.0 * l_m)
            method = "fitted-quarter-wave"

    # Resonance alone does not determine the input match.
    bw_hz = bw_frac * f_est

    return {
        "ok": True,
        "kind": kind,
        "method": method,
        "f_res_hz": float(f_est),
        "f_res_ghz": round(f_est / 1e9, 6),
        "f_target_hz": f_target,
        "bandwidth_frac": bw_frac,
        "bandwidth_hz": float(bw_hz),
        "bandwidth_mhz": round(bw_hz / 1e6, 3),
        "s11_est_db": None,
        "eeff": eeff,
        "substrate_er": er,
        "tolerance_pct": resonance_tolerance_pct({**d, "kind": kind}),
        "note": ("inverts the design equations, so it is close to the target by construction; "
                 "not an independent check and not a full-wave solve"),
    }


# --------------------------------------------------------------------------- full wave


def _retune(dims: dict, f_res: float) -> dict:
    """The argument that moves the best match onto the target when the design is repeated."""
    ratio = f_res / dims["freq_hz"]
    power = 0.5 if dims["kind"] in ("ifa", "pifa") else 1.0  # an inverted F shifts twice as fast as it lengthens
    return {"velocity_factor": round(dims["velocity_factor"] * ratio ** power, 4)}


#: What the model has been compared with, for the reader of a result.
_CHECKED = {
    "patch": ("On three published patches fed by a pin, simulated resonance was within 2 % of measurement. Feed resistance "
              "was 99 ohm against 73 measured on the one that gave it; gain and efficiency have not been compared."),
    "monopole": ("Not compared with a measured board. The resistance of a thin monopole over a large ground agrees with "
                 "theory. A separate solver on coarser grids gave resonances up to 19 % lower, rising towards these as its grid was refined."),
    "ifa": ("Not compared with a measured board of known size. A separate solver gave resonances up to 10 % lower."),
}
_CHECKED["pifa"] = _CHECKED["ifa"]


def fullwave(design: dict, array: Optional[dict] = None, *, ground_mm: Optional[Sequence[float]] = None,
             refine: float = 1.0, n_freq: int = 401, timeout_s: float = 1800.0) -> dict:
    """Simulate the design's copper with openEMS. Never raises.

    ``ground_mm`` is the (width, length) of the board's ground, which sets where a monopole or an
    inverted F resonates; left out, those get a square of a third of a wavelength. ``refine`` divides
    the cell size.
    """
    import numpy as np

    from . import antenna_model as model

    available = openems.status()
    if not available["installed"]:
        return {"ok": False, "skipped": True, "solver": "openems", "reason": available["detail"]}
    dims = design["dimensions"]
    f0 = float(dims["freq_hz"])
    drive = [np.exp(1j * math.radians(p)) for p in array["phases_deg"]] if array else None
    try:
        run = model.simulate(design, design_geometry(design, array, (0.0, 0.0)), ground_mm=ground_mm,
                             refine=refine, n_freq=n_freq, timeout_s=timeout_s, drive=drive)
    except (openems.OpenEmsError, ValueError) as exc:
        return {"ok": False, "skipped": False, "solver": "openems", "reason": str(exc)}

    hz, field = run["freq_hz"], run["field"]
    out: dict[str, Any] = {
        "ok": True, "skipped": False, "solver": "openems", "f_target_ghz": f0 / 1e9,
        "directivity_dbi": round(field["directivity_dbi"], 2), "gain_dbi": round(run["gain_dbi"], 2),
        "realized_gain_dbi": round(run["realized_gain_dbi"], 2),
        "radiation_efficiency": round(run["efficiency"], 3),
        "beam_theta_deg": round(field["peak_theta_deg"], 1), "beam_phi_deg": round(field["peak_phi_deg"], 1),
        "ground_mm": [round(v, 2) for v in run["ground_mm"]],
        "solver_detail": {"version": available["version"], "cells": run["cells"], "steps": run["steps"],
                          "settled": run["settled"], "seconds": run["seconds"], "refine": refine,
                          # Power through the recording box over power in the far field; 1 when exact.
                          "power_balance": round(field["radiated_w"] / field["sphere_w"], 4)},
    }
    if not run["settled"]:
        out["warning"] = "the fields had not died away at the step limit, so these figures are not reliable"

    def match(port) -> tuple:
        forward, back, _, _ = port
        db = 20 * np.log10(np.maximum(abs(back / forward), 1e-6))
        return db, float(np.interp(f0, hz, db))

    if array:
        out["active_s11_at_target_db"] = [round(match(port)[1], 2) for port in run["ports"].values()]
        out["note"] = ("every feed is driven with its listed phase; active S11 is what one feed reflects while "
                       "the others run, coupling included. Array runs have not been checked against a reference: use "
                       "them to look for trouble, not as proof")
        return out
    db, at_target = match(run["ports"]["port1"])
    found = model.band(hz, db, f0)
    _, _, u, i = run["ports"]["port1"]
    z = np.interp(f0, hz, (u / i).real), np.interp(f0, hz, (u / i).imag)
    out["note"] = _CHECKED[dims["kind"]]
    out.update({
        "f_res_hz": found["f_res_hz"], "f_res_ghz": round(found["f_res_hz"] / 1e9, 5),
        "off_target_pct": round(100 * (found["f_res_hz"] / f0 - 1), 2),
        "s11_min_db": round(found["s11_min_db"], 2), "s11_at_target_db": round(at_target, 2),
        "impedance_at_target_ohm": [round(float(v), 1) for v in z],
        "band_ghz": [round(v / 1e9, 5) for v in found["band_hz"]] if found["band_hz"] else None,
        "bandwidth_mhz": round((found["band_hz"][1] - found["band_hz"][0]) / 1e6, 2) if found["band_hz"] else 0.0,
        "retune": _retune(dims, found["f_res_hz"]),
        "freq_ghz": [round(v / 1e9, 5) for v in hz.tolist()], "s11_db": [round(v, 3) for v in db.tolist()],
    })
    return out
