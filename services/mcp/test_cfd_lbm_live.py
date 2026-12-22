"""CFD fast-path (LBM) physics regression tests — live in-process engine.

Drives core/sim/lbm.cpp + core/sim/flow_run.cpp through the raw core bridge
(``sim_lbm`` = pure kernel on a caller-supplied solid mask, ``sim_run_flow`` =
doc geometry -> wind tunnel), the same RPCs MCP run_cfd_flow uses.

Physics anchors (each cites its formula — no constants from memory):

* Plane-Poiseuille profile: for fully developed laminar flow between parallel
  plates the exact Navier-Stokes solution is u(z) = u_max*(1 - (z/h)^2), so
  u_max / u_mean = 3/2 (White, Viscous Fluid Flow, ch. 3 exact solutions).
* Low-Re sphere drag: Oseen's correction to Stokes drag gives
  Cd = 24/Re * (1 + 3*Re/16) (White, Viscous Fluid Flow, low-Re solutions).
  The measured Cd sits ABOVE that (finite ~10% blockage raises drag at low Re,
  and the staircase voxel sphere is not smooth) but must stay within a small
  multiple — this pins the momentum-exchange force scaling.
* Bluff body: nonzero drag, near-zero lift (symmetric), and mass conservation
  (rho*ux flux in == flux out within a few %, steady incompressible continuity).

* Cube drag at Re 50 through a document: Saha's published solution (Phys. Fluids 16,
  2004, 1630), and a refusal with no force above the proven Reynolds number.

Run: CHUDWARE_ENGINE_DAEMON=0 .venv-mcp/bin/python -X utf8 -m pytest \
         services/mcp/test_cfd_lbm_live.py -v
"""
from __future__ import annotations

import math
import os
import sys

import pytest

os.environ.setdefault("CHUDWARE_ENGINE_DAEMON", "0")
_ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import core_bridge as cb  # noqa: E402
from services.mcp.core_bridge import CoreError  # noqa: E402


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------

def _idx(ny: int, nz: int):
    def f(x: int, y: int, z: int) -> int:
        return (x * ny + y) * nz + z
    return f


def _sim_lbm(solid, nx, ny, nz, tau0, n_steps, u_lat=0.05):
    """Raw kernel call. dx/dt chosen so the physical speed is 10 m/s."""
    dx_m = 1e-3
    dt_s = u_lat * dx_m / 10.0
    return cb.call("sim_lbm", {
        "mask": {"nx": nx, "ny": ny, "nz": nz, "solid": solid},
        "params": {"u_lat": u_lat, "tau0": tau0, "voxel_mm": 1.0,
                   "dx_m": dx_m, "dt_s": dt_s, "rho_air": 1.225},
        "n_steps": n_steps})


def _skip_unless(res: dict):
    if not res.get("ok"):
        pytest.fail(f"sim_lbm failed: {res.get('error')}")


def _mass_flux(res: dict, x: int) -> float:
    """Integral of rho*ux over the (y,z) plane at station x (lattice units)."""
    ny, nz = res["ny"], res["nz"]
    ux, rho = res["ux"], res["rho"]
    idx = _idx(ny, nz)
    return sum(rho[idx(x, y, z)] * ux[idx(x, y, z)]
               for y in range(ny) for z in range(nz))


def _assert_parabola(prof: list[float]):
    """Exact Navier-Stokes profile between plates, u = umax (1 - (z/h)^2), at the cell
    centres, with the walls half a cell outside the first and last fluid cells."""
    n = len(prof)
    exact = [1.0 - ((i + 0.5 - n / 2.0) / (n / 2.0)) ** 2 for i in range(n)]
    scale = sum(prof) / sum(exact)
    for u, e in zip(prof, exact):
        assert u == pytest.approx(scale * e, abs=0.01 * scale)


# ---------------------------------------------------------------------------
# 1. Plane-Poiseuille profile in a finite open-domain duct
# ---------------------------------------------------------------------------

def test_poiseuille_duct_profile():
    nx, ny, nz = 120, 5, 36
    x0, x1 = 20, 100                # duct plates span x=[20,100)
    zw_lo, zw_hi = (10, 11), (24, 25)   # plate cells; fluid gap z=12..23
    solid = [0] * (nx * ny * nz)
    idx = _idx(ny, nz)
    for x in range(x0, x1):
        for y in range(ny):
            for z in list(zw_lo) + list(zw_hi):
                solid[idx(x, y, z)] = 1

    # tau=1.0 -> nu = cs^2*(tau-1/2) = 1/6 (Chapman-Enskog), gap H=12,
    # Re = u*H/nu ~ 3.6: deep-laminar, entry length << duct length.
    res = _sim_lbm(solid, nx, ny, nz, tau0=1.0, n_steps=1500)
    _skip_unless(res)
    assert not res["diverged"]

    ymid = ny // 2
    xs = x1 - 10                    # sample near the duct exit (fully developed)
    gap = range(zw_lo[1] + 1, zw_hi[0])
    prof = [res["ux"][idx(xs, ymid, z)] for z in gap]
    assert all(math.isfinite(v) for v in prof)
    assert min(prof) > 0.0, "duct flow should be everywhere downstream"

    _assert_parabola(prof)


# ---------------------------------------------------------------------------
# 2. Bluff cube: drag sign, lift symmetry, mass conservation
# ---------------------------------------------------------------------------

def test_bluff_cube_drag_lift_mass():
    nx, ny, nz = 60, 28, 28
    solid = [0] * (nx * ny * nz)
    idx = _idx(ny, nz)
    for x in range(16, 23):
        for y in range(11, 18):
            for z in range(11, 18):
                solid[idx(x, y, z)] = 1

    res = _sim_lbm(solid, nx, ny, nz, tau0=0.8, n_steps=1500)
    _skip_unless(res)
    assert not res["diverged"]
    assert res["drag_n"] > 0.0, "bluff body must produce positive drag"
    # Symmetric body/domain -> lift ~ 0 relative to drag.
    assert abs(res["lift_n"]) < 0.05 * res["drag_n"]
    # Frontal area = 7x7 voxels * (1 mm)^2.
    assert res["frontal_area_mm2"] == pytest.approx(49.0)

    # Steady incompressible continuity: mass flux in == out within a few %.
    f_in = _mass_flux(res, 3)
    f_out = _mass_flux(res, nx - 4)
    assert f_in > 0.0
    assert abs(f_in - f_out) / f_in < 0.05, \
        f"mass conservation violated: in {f_in:.4f} out {f_out:.4f}"


# ---------------------------------------------------------------------------
# 3. Low-Re sphere vs Oseen drag (force-scaling anchor)
# ---------------------------------------------------------------------------

def test_sphere_low_re_oseen_anchor():
    nx, ny, nz = 64, 32, 32
    cx, cy, cz, R = 19.5, 15.5, 15.5, 4.5
    solid = [0] * (nx * ny * nz)
    idx = _idx(ny, nz)
    for x in range(nx):
        for y in range(ny):
            for z in range(nz):
                if (x - cx) ** 2 + (y - cy) ** 2 + (z - cz) ** 2 <= R * R:
                    solid[idx(x, y, z)] = 1

    tau0 = 1.2
    nu = (tau0 - 0.5) / 3.0         # Chapman-Enskog: nu = cs^2*(tau-1/2), cs^2=1/3
    re = 0.05 * (2 * R) / nu
    res = _sim_lbm(solid, nx, ny, nz, tau0=tau0, n_steps=1800)
    _skip_unless(res)
    assert not res["diverged"]

    # Oseen: Cd = 24/Re * (1 + 3*Re/16) (White, Viscous Fluid Flow).
    cd_oseen = 24.0 / re * (1.0 + 3.0 / 16.0 * re)
    ratio = res["cd"] / cd_oseen
    # Unbounded-flow analytic; ~10% frontal blockage and the voxel staircase
    # raise the measured drag, so the ratio sits above 1 but must stay small.
    assert 0.8 < ratio < 3.0, \
        f"Cd {res['cd']:.2f} vs Oseen {cd_oseen:.2f} (Re {re:.2f}): ratio {ratio:.2f}"


# ---------------------------------------------------------------------------
# 4. Determinism + input validation
# ---------------------------------------------------------------------------

def test_lbm_determinism_bit_exact():
    nx, ny, nz = 24, 10, 10
    solid = [0] * (nx * ny * nz)
    idx = _idx(ny, nz)
    for x in range(8, 12):
        for y in range(3, 7):
            for z in range(3, 7):
                solid[idx(x, y, z)] = 1
    a = _sim_lbm(solid, nx, ny, nz, tau0=0.9, n_steps=120)
    b = _sim_lbm(solid, nx, ny, nz, tau0=0.9, n_steps=120)
    _skip_unless(a)
    _skip_unless(b)
    assert a["drag_n"] == b["drag_n"]       # bit-exact (float32 kernel, fixed order)
    assert a["ux"] == b["ux"]


def test_lbm_bad_mask_clean_error():
    try:
        res = cb.call("sim_lbm", {"mask": {"nx": 8, "ny": 8, "nz": 8, "solid": [0, 0, 0]},
                                  "params": {}, "n_steps": 5})
    except CoreError as exc:
        assert "mismatch" in str(exc) or "solid" in str(exc)
        return
    assert res.get("ok") is False
    assert "mismatch" in (res.get("error") or "")


# ---------------------------------------------------------------------------
# 5. End-to-end doc -> wind tunnel (sim_run_flow, the MCP path)
# ---------------------------------------------------------------------------

def test_flow_doc_cube_end_to_end():
    doc = cb.call("doc_new", {"kind": "part", "name": "cfd_suite_box"})["doc_id"]
    try:
        r = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            {"op": "add_feature", "feature": {"type": "box", "name": "B", "params": {
                "length": {"value": 40.0, "expr": None},
                "width": {"value": 40.0, "expr": None},
                "height": {"value": 40.0, "expr": None}}}}]})
        fs = (r.get("rebuild") or {}).get("feature_status", [])
        assert fs and all(f.get("ok") for f in fs), "box rebuild failed"

        speed = 50.0 * 1.5e-5 / 0.040          # Reynolds number 50 in air
        res = cb.call("sim_run_flow", {"doc_id": doc, "velocity": speed, "cells": 40})
        assert res.get("ok"), res.get("error")
        assert res["converged"] and not res["diverged"]
        # Cd = 24/Re (1 + 0.232 Re^0.628), Re and area on the sphere of equal volume.
        d = (6.0 / math.pi) ** (1.0 / 3.0)
        cd = 24.0 / (50.0 * d) * (1.0 + 0.232 * (50.0 * d) ** 0.628) * math.pi / 4.0 * d * d
        assert res["cd"] == pytest.approx(cd, rel=0.08)
        assert res["drag_error_pct"] >= 10.0
        assert abs(res["lift_n"]) < 0.01 * res["drag_n"]
        assert abs(res["side_n"]) < 0.01 * res["drag_n"]
        assert res["frontal_area_mm2"] == pytest.approx(1600.0, rel=1e-3)
        assert res["reynolds"] == pytest.approx(50.0, rel=1e-6)
        assert res["ref_length_mm"] == pytest.approx(40.0, rel=1e-6)

        refused = cb.call("sim_run_flow", {"doc_id": doc, "velocity": 10.0})
        assert refused["ok"] is False and refused["code"] == "outside_proven_range"
        assert "drag_n" not in refused and "No force is reported" in refused["error"]
    finally:
        try:
            cb.call("doc_close", {"doc_id": doc})
        except Exception:
            pass


# ---------------------------------------------------------------------------
# 6. A channel that fills the tunnel
# ---------------------------------------------------------------------------

def test_channel_filling_the_tunnel_flows_with_the_exact_profile():
    """Walls that seal the sides used to choke the flow between the fixed inlet and the
    copying outlet; now the inlet pressure adjusts and the channel fills with the parabola."""
    nx, ny, nz, wall = 60, 5, 20, 2
    solid = [0] * (nx * ny * nz)
    idx = _idx(ny, nz)
    for x in range(nx):
        for y in range(ny):
            for z in list(range(wall)) + list(range(nz - wall, nz)):
                solid[idx(x, y, z)] = 1
    res = _sim_lbm(solid, nx, ny, nz, tau0=1.0, n_steps=2000)
    _skip_unless(res)
    assert not res["diverged"]
    _assert_parabola([res["ux"][idx(45, ny // 2, z)] for z in range(wall, nz - wall)])


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-v"]))
