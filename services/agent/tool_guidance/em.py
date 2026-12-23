"""tool_guidance.em — curated options for the EM-solver + PCB-antenna tool family."""
from __future__ import annotations

from typing import Any

ENTRIES: dict[str, dict[str, Any]] = {
    "em_status": {
        "prompt_note": (
            "Capability probe before requesting full-wave work. builtin-fdfd eigenmode and "
            "analytic-uniform driven/time-domain are expected built-ins; inspect solvers/defaults. "
            "openEMS installed=false means full-wave is unavailable, never a successful fallback."
        ),
    },
    "em_eigenmode": {
        "prompt_note": (
            "Requires standard='WR-90' or waveguide JSON {shape,a_mm,b_mm,eps_r?}; default "
            "solver is builtin-fdfd. Frequencies are GHz in the result. Refine resolution and "
            "require TE10 error_vs_analytic_pct to settle before quoting cutoff; detail=True "
            "includes field data."
        ),
        "timeout_s": 300,
    },
    "em_driven": {
        "prompt_note": (
            "A straight guide gets its exact lossless answer; metal inside it (geometry=STL) is "
            "simulated by openEMS. Frequencies are GHz, length is mm. Repeat an openEMS run with more "
            "cells_per_wavelength before quoting it. Absent openEMS returns ok:false/skipped. "
            "detail=True returns full S-parameter arrays."
        ),
        "timeout_s": 600,
    },
    "em_timedomain": {
        "prompt_note": (
            "Uniform-guide pulse delay/dispersion, not an S-parameter sweep. length is mm and "
            "f0_ghz/bw_ghz are GHz; zero values auto-derive a band. Default is analytic "
            "dispersive IFFT. Check em_status before openEMS; detail=True returns waveforms."
        ),
        "timeout_s": 600,
    },
    "ecad_antenna_design": {
        "prompt_note": (
            "Preview the copper and check board fit first. For a linear array set the count, "
            "spacing in mm and steering angle in degrees. To place, supply the board ID, "
            "current revision and place=True. Fill zones and run DRC afterward. verify=True "
            "simulates the copper; give the board's real ground size."
        ),
    },
    "ecad_antenna_analyze": {
        "prompt_note": (
            "Use the design inputs in Hz and mm, with the board's real ground size and loss tangent. "
            "Judge a design by fullwave, never by analytic, which repeats the design equations. "
            "Arrays are simulated with all feeds driven. A null S11 means nothing was simulated."
        ),
        "timeout_s": 600,
    },
}
