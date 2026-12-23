from __future__ import annotations

import pytest

from services.mcp import fea_advanced as fa
from services.sim import multiphysics_rpc as mp


@pytest.mark.parametrize("endpoint, params, expected", [
    (mp._sim_run_contact, {"pressure_mpa": 0.0}, "pressure_mpa"),
    (mp._sim_run_contact, {"nu": 0.5}, "nu"),
])
def test_malformed_proxy_studies_fail_before_backend_probe(
        monkeypatch, endpoint, params, expected):
    probed = False

    def backend_probe():
        nonlocal probed
        probed = True
        return None

    monkeypatch.setattr(fa, "ccx_path", backend_probe)
    result = endpoint(params)
    assert result["ok"] is False
    assert expected in result["error"]
    assert probed is False


def _patch_contact_backend(monkeypatch, reaction_per_node):
    monkeypatch.setattr(fa, "ccx_path", lambda: "/fake/ccx")
    monkeypatch.setattr(fa, "build_contact_block_inp", lambda *_args, **_kwargs: {
        "inp": "deck", "base_nodes": [1, 2, 3, 4], "applied_load_n": 100.0,
    })
    monkeypatch.setattr(fa, "run_ccx", lambda *_args, **_kwargs: {
        "ok": True, "dat_path": "/fake/result.dat", "backend": "ccx",
    })
    monkeypatch.setattr(
        fa, "parse_dat_nodal", lambda *_args, **_kwargs: reaction_per_node)


def test_contact_rejects_missing_reaction_field(monkeypatch):
    _patch_contact_backend(monkeypatch, None)
    result = mp._sim_run_contact({})
    assert result["ok"] is False
    assert "no finite base reaction" in result["error"]


def test_contact_rejects_unbalanced_reaction(monkeypatch):
    _patch_contact_backend(monkeypatch, 10.0)
    result = mp._sim_run_contact({})
    assert result["ok"] is False
    assert result["reaction_balance_error_pct"] == pytest.approx(60.0)
    assert "force balance" in result["error"]


def test_worker_wrapper_rejects_nonfinite_or_non_object_backend_results():
    nonfinite = mp._wrap(lambda _params: {"ok": True, "value": float("nan")})
    not_an_object = mp._wrap(lambda _params: None)
    result = nonfinite({}, lambda *_args: None)
    assert result["ok"] is False
    assert "Out of range float" in result["error"]
    result = not_an_object({}, lambda *_args: None)
    assert result["ok"] is False
    assert "non-object" in result["error"]


def test_ecad_handoff_rejects_zero_mesh_before_dispatch():
    result = mp.WORKER_METHODS["ecad_thermal_handoff"](
        {"mesh_fineness": 0.0}, lambda *_args: None)
    assert result["ok"] is False
    assert "mesh_fineness" in result["error"]


def test_heatsink_dispatch_rejects_non_object_result(monkeypatch):
    monkeypatch.setattr(mp, "_heatsink_endpoint", lambda: (lambda _params: None))
    result = mp._heatsink_select({})
    assert result["ok"] is False
    assert "non-object" in result["error"]


# ------------------------------------------------------------- airflow on OpenFOAM (panel)

_PANEL_FLOW = {"direction": [0, 1, 0], "speed_mps": 10.0, "preset": "medium", "aoa_deg": 4.0,
               "sideslip_deg": 2.0, "ref_area_mm2": 50.0, "solver": "openfoam",
               "fluid": {"name": "water", "density_kgm3": 998.0, "kinematic_visc_m2s": 1e-6}}


def _patch_foam(monkeypatch, installed=True):
    from services.sim import foam_runner
    monkeypatch.setattr(foam_runner, "capabilities", lambda: {
        "lbm": True, "openfoam": installed, "openfoam_kind": "native", "openfoam_version": "v2412"})


def test_panel_flow_runs_as_a_job_with_the_whole_setup(monkeypatch, tmp_path):
    from services.sim import jobs

    _patch_foam(monkeypatch)
    started = {}

    def start(kind, stage, payload, meta=None):
        started.update(stage=stage, payload=payload)
        return {"job_id": "sim-1"}

    monkeypatch.setattr(jobs, "start", start)
    out = mp.WORKER_METHODS["sim_openfoam_start"]({**_PANEL_FLOW, "stl_path": "/p.stl"}, None)
    assert out == {"ok": True, "job_id": "sim-1"}
    sent = started["payload"]
    assert started["stage"] == "openfoam_tunnel" and sent["overlay"] is True
    assert sent["fluid"] == {"nu": 1e-6, "rho": 998.0}
    for key in ("direction", "speed_mps", "preset", "aoa_deg", "sideslip_deg", "ref_area_mm2"):
        assert sent[key] == _PANEL_FLOW[key]


@pytest.mark.parametrize("installed, extra, code", [
    (False, {}, "openfoam_not_installed"),
    (True, {"thermal": {"enabled": True}}, "unsupported"),
])
def test_panel_flow_says_why_it_cannot_run(monkeypatch, installed, extra, code):
    from services.sim import jobs

    _patch_foam(monkeypatch, installed)
    monkeypatch.setattr(jobs, "start", lambda *_a, **_k: pytest.fail("a job was started"))
    out = mp.WORKER_METHODS["sim_openfoam_start"]({**_PANEL_FLOW, "stl_path": "/p.stl", **extra}, None)
    assert out["ok"] is False and out["code"] == code and out["error"]


def test_panel_flow_status_never_reports_done_without_a_result(monkeypatch):
    from services.sim import jobs

    status = mp.WORKER_METHODS["sim_openfoam_status"]
    monkeypatch.setattr(jobs, "status", lambda _id: {
        "state": "running", "progress": {"stage": "mesh", "pct": 12, "text": "snappy"}})
    out = status({"job_id": "sim-1"}, None)
    assert (out["state"], out["stage"], out["pct"], out["text"]) == ("running", "mesh", 12, "snappy")
    monkeypatch.setattr(jobs, "status", lambda _id: {"state": "done"})
    monkeypatch.setattr(jobs, "raw_result", lambda _id: {"ok": True, "cd": 1.0})
    assert status({"job_id": "sim-1"}, None)["result"]["cd"] == 1.0
    monkeypatch.setattr(jobs, "raw_result", lambda _id: None)
    out = status({"job_id": "sim-1"}, None)
    assert out["state"] == "failed" and out["error"]
