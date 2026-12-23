"""Pure and mocked fitting calibration contracts; no engine or CFD is required."""
from __future__ import annotations

import copy
import math
import threading

import pytest

from services.piping import fitting_cfd as fc
from services.piping import worker_rpc as worker


def test_two_k_recovers_synthetic_coefficients():
    diameter = 52.5
    points = [{"re": re, "K": 800 / re + 0.12 * (1 + 25.4 / diameter)}
              for re in (1e3, 1e4, 1e5)]
    fit = fc.fit_two_k(points, diameter)
    assert fit["K1"] == pytest.approx(800)
    assert fit["Kinf"] == pytest.approx(0.12)


def test_two_k_constrains_negative_coefficient():
    fit = fc.fit_two_k([{"re": 1e4, "K": 0.2}, {"re": 1e5, "K": 0.4}], 50)
    assert fit["K1"] == 0
    assert fit["Kinf"] == pytest.approx(0.3 / (1 + 25.4 / 50))


@pytest.mark.parametrize("kind", ["tee", "valve", "orifice", "custom", "reducer"])
def test_unsupported_fitting_refuses_before_native_call(kind):
    def forbidden(*args):
        raise AssertionError("Unsupported geometry must not call the engine")
    result = fc.compute({"type": kind}, rpc=forbidden)
    assert not result["ok"]
    assert result["reason"] == "unsupported_fitting_geometry"
    assert kind in result["hint"] and "geometry" in result["hint"]


def test_k_model_table_shape_and_sorted_points():
    provenance = {"engine": "openfoam-internal", "steps": [20, 30],
                  "converged": True, "quality": "quick", "started_at": "start", "completed_at": "end"}
    model = fc.make_k_model([{"re": 1e5, "K": 0.2}, {"re": 1e4, "K": 0.3}], 50, provenance)
    assert model["kind"] == "table" and model["source"] == "cfd"
    assert model["points"] == [{"re": 1e4, "K": 0.3}, {"re": 1e5, "K": 0.2}]
    assert set(model["fit"]) == {"K1", "Kinf"}
    assert model["provenance"] == provenance


def test_apply_issues_native_update_fitting():
    calls = []
    model = {"kind": "constant", "K": 0.2}
    doc = {"schema": "aicad.piping/1", "fittings": [{"id": "f1"}]}
    def rpc(method, params):
        calls.append((method, params))
        return {"ok": True, "piping": doc}
    assert fc.apply_model(doc, "f1", model, rpc)["ok"]
    assert calls == [("piping_edit", {"piping": doc, "ops": [
        {"op": "update_fitting", "id": "f1", "params": {"k_model": model}}]})]


def test_custom_pipeline_subtracts_darcy_and_uses_durable_jobs(monkeypatch, tmp_path):
    stl = tmp_path / "fluid.stl"
    stl.write_text("solid fluid\nendsolid fluid\n")
    geometry = {"stl_path": str(stl), "inner_dia_mm": 50,
                "inlet": {"point": [0, 0, 0], "normal": [1, 0, 0]},
                "outlet": {"point": [500, 0, 0], "normal": [-1, 0, 0]}}
    payloads = []
    rating = "verified"
    def start(kind, stage, payload):
        payloads.append(copy.deepcopy(payload))
        return {"job_id": str(len(payloads))}
    def raw(job):
        velocity = payloads[int(job) - 1]["params"]["mean_velocity_ms"]
        dynamic = 0.5 * 1000 * velocity ** 2
        return {"ok": True, "converged": True, "steps": 500, "total_loss_pa": 10 + 0.3 * dynamic,
                # A static drop that also holds the speed change of an area change.
                "dp_pa": 10 + 0.9 * dynamic, "accuracy": {"rating": rating, "dp_error_pct": 15},
                "darcy_estimate_pa": 10, "provenance": {"engine": "openfoam-internal"}}
    monkeypatch.setattr(fc.jobs, "start", start)
    monkeypatch.setattr(fc.jobs, "status", lambda job: {"state": "done"})
    monkeypatch.setattr(fc.jobs, "raw_result", raw)
    monkeypatch.setattr(fc.jobs, "refusal_result", lambda job: None)
    def rpc(method, params):
        assert method == "piping_fitting_k"
        assert "k_model" not in params["fitting"]["params"]
        return {"ok": True, "K": 0.25, "method": "test correlation"}
    result = fc.compute({"type": "custom", "params": {"k_model": {"kind": "constant", "K": 7}}},
                        geometry=geometry, fluid={"rho": 1000, "mu": 0.001}, rpc=rpc)
    assert result["ok"]
    assert [p["K"] for p in result["points"]] == pytest.approx([0.3])
    assert result["deviation_pct"] == pytest.approx(20)
    assert [p["error_pct"] for p in result["points"]] == [15]
    assert result["k_model"]["provenance"]["engine"] == "openfoam-internal"
    assert len(payloads) == 1 and "friction" in result["K_definition"]
    assert all(p["method"] == "sim_run_pipe_flow" and p["solver"] == "auto" for p in payloads)
    assert result["k_model"]["provenance"]["converged"] is True
    assert result["accuracy"]["rating"] == "verified"
    # An approximate loss gives a K with its range, and says so everywhere it is stored.
    rating = "approximate"
    result = fc.compute({"type": "custom"}, geometry=geometry, fluid={"rho": 1000, "mu": 0.001},
                        rpc=rpc)
    assert result["ok"] and result["accuracy"]["rating"] == "approximate"
    assert result["k_model"]["provenance"]["accuracy"]["rating"] == "approximate"
    assert any(isinstance(w, dict) and w["code"] == "k_approximate" for w in result["warnings"])
    low, high = result["points"][0]["K_range"]
    assert low < 0.3 < high
    # A loss no steady model predicts never becomes a K model.
    rating = "transitional"
    result = fc.compute({"type": "custom"}, geometry=geometry, fluid={"rho": 1000, "mu": 0.001},
                        rpc=rpc)
    assert not result["ok"] and result["reason"] == "cfd_not_verified"


def test_the_k_range_follows_the_measured_bias():
    # A loss known to read 12 % low to exact, meshes 3 % apart.
    raw = {"total_loss_pa": 999.0, "accuracy": {"fitting_loss_error_pct": [-12.0, 0.0],
                                               "mesh_difference_pct": 3.0, "dp_error_pct": 15.0}}
    assert fc.k_range(raw, 0.2, 1000.0, 0.0) == pytest.approx([0.2 / 1.03, 0.2 / 0.85])
    # The bend's own friction, left out of K, was part of the loss the error was measured on.
    assert fc.k_range(raw, 0.2, 1000.0, 0.05) == pytest.approx([0.25 / 1.03 - 0.05,
                                                               0.25 / 0.85 - 0.05])
    # Doubt about the added pipe's friction: 2 % of the 999 Pa solved, on either side.
    raw["accuracy"]["leg_friction_error_pct"] = 2.0
    assert fc.k_range(raw, 0.2, 1000.0, 0.0) == pytest.approx([0.2 / 1.03 - 0.01998,
                                                               0.2 / 0.85 + 0.01998])


BAND = [-27.0, 16.0]                    # what the solver is measured to be off by, in %


@pytest.mark.parametrize("error_pct", BAND)
@pytest.mark.parametrize("bore", ["elbow", "given"])
def test_k_and_its_range_share_one_definition(monkeypatch, tmp_path, bore, error_pct):
    """A solve off by exactly the measured band still gives a range that holds the true K.

    The band was measured on the loss with the bend's own friction in it; K leaves that out.
    """
    rho, mu, whole, f = 1000.0, 1e-3, 0.25, 0.018
    monkeypatch.setattr(fc.cfd_handoff, "internal_volume", lambda *a, **k: {"ok": True})
    sent = []
    monkeypatch.setattr(fc.jobs, "start", lambda kind, stage, p: sent.append(p) or {"job_id": "1"})
    monkeypatch.setattr(fc.jobs, "status", lambda job: {"state": "done"})
    monkeypatch.setattr(fc.jobs, "refusal_result", lambda job: None)
    fitting = {"type": "elbow", "nps": 2}
    _, inlet, _, diameter = fc.elbow_test_section(fitting, "40")
    corner = -inlet["point"][0] / diameter                    # inlet to the corner, in diameters
    centreline = 2.0 * corner if bore == "elbow" else 2.0 + 0.75 * math.pi
    solved = whole * (1.0 + error_pct / 100.0)

    def raw(job):
        q = 0.5 * rho * sent[-1]["params"]["mean_velocity_ms"] ** 2
        return {"ok": True, "converged": True, "total_loss_pa": (solved + 2.0 * f) * q, "dp_pa": 1.0,
                "darcy_estimate_pa": f * centreline * q,
                "one_d_breakdown": {"friction_pa": f * centreline * q, "dynamic_pressure_pa": q},
                "accuracy": {"rating": "approximate", "dp_error_pct": 37.0,
                             "fitting_loss_error_pct": BAND, "mesh_difference_pct": 0.0}}
    monkeypatch.setattr(fc.jobs, "raw_result", raw)
    stl = tmp_path / "bore.stl"
    stl.write_text("solid b\nendsolid b\n")
    geometry = None if bore == "elbow" else {
        "stl_path": str(stl), "inner_dia_mm": diameter, "inlet": inlet, "outlet": inlet}
    out = fc.compute(fitting, geometry=geometry, fluid={"rho": rho, "mu": mu},
                     rpc=lambda *a: {"ok": True, "K": 0.2, "method": "test"})
    assert out["ok"], out
    point = out["points"][0]
    true_k = whole + 2.0 * f - f * centreline
    assert point["K"] == pytest.approx(solved + 2.0 * f - f * centreline)
    assert point["K_range"][0] <= true_k + 1e-9 and point["K_range"][1] >= true_k - 1e-9


def test_worker_status_cancel_never_wait_for_solver(monkeypatch):
    entered, released = threading.Event(), threading.Event()
    def compute(**kwargs):
        entered.set()
        kwargs["cancel_event"].wait(2)
        released.set()
        return {"ok": False, "reason": "cancelled", "hint": "cancelled"}
    monkeypatch.setattr(fc, "compute", compute)
    started = worker.start({"fitting": {"type": "elbow", "nps": 2}})
    assert entered.wait(1)
    job = started["job_id"]
    assert worker.status({"job_id": job})["state"] == "running"
    assert worker.cancel({"job_id": job})["ok"]
    assert released.wait(1)


def test_worker_apply_persists_latest_network(monkeypatch):
    from services.mcp import piping_tools as pt
    model = {"kind": "table", "source": "cfd", "points": [{"re": 1e4, "K": 0.2}]}
    latest = {"schema": "aicad.piping/1", "fittings": [{"id": "f1"}], "newer": True}
    calls = []
    monkeypatch.setattr(fc, "compute", lambda **kwargs: {"ok": True, "k_model": model})
    monkeypatch.setattr(pt, "_find_study", lambda *args: {"params": {"piping": latest}})
    monkeypatch.setattr(pt, "_rpc", lambda method, params: calls.append((method, params)) or {
        "ok": True, "piping": latest, "changed": ["f1"]})
    monkeypatch.setattr(pt, "_persist_network", lambda *args: {"saved_to_study": True})
    event = threading.Event()
    with worker._LOCK:
        worker._JOBS["test-apply"] = {"ok": True, "state": "running", "cancel_event": event}
    worker._run("test-apply", {"fitting": {"type": "elbow"}, "apply_context": {
        "piping": {"old": True}, "fitting_id": "f1", "network": "plant", "doc_id": "d1"}}, event)
    result = worker.status({"job_id": "test-apply"})["result"]
    assert result["applied"] and result["saved_to_study"]
    assert calls[0][0] == "piping_edit" and calls[0][1]["piping"] == latest
    assert calls[0][1]["ops"] == [{"op": "update_fitting", "id": "f1", "params": {"k_model": model}}]


def test_finished_jobs_are_pruned_past_the_cap_but_not_while_recent_or_running(monkeypatch):
    now = worker.time.time()
    old = now - worker._KEEP_FINISHED_S - 1
    monkeypatch.setattr(worker, "_KEEP_FINISHED", 1)
    monkeypatch.setattr(worker, "_JOBS", {
        "running": {"state": "running", "started_at": old},
        "old": {"state": "done", "completed_at": old},
        "recent": {"state": "done", "completed_at": now},
        "newest": {"state": "failed", "completed_at": old}})

    def boom(**_kwargs):
        raise RuntimeError("solver broke")

    monkeypatch.setattr(fc, "compute", boom)
    job_id = worker.start({"fitting": {"type": "elbow", "nps": 2}})["job_id"]
    thread = worker._THREADS.get(job_id)
    if thread is not None:
        thread.join(5)
    assert list(worker._JOBS) == ["running", "recent", "newest", job_id]
    failed = worker.status({"job_id": job_id})
    assert failed["state"] == "failed" and failed["completed_at"] >= now


@pytest.mark.parametrize("radius,mm", [("LR", 76.2), ("SR", 50.8)])
def test_elbow_section_uses_the_b16_9_bend_radius(radius, mm):
    pytest.importorskip("fluids")
    doc, _, _, bore = fc.elbow_test_section(
        {"type": "elbow", "nps": 2, "params": {"angle": 90, "radius": radius}}, "40")
    run = doc["runs"][0]
    assert run["bend_radius"] == pytest.approx(mm)  # 1.5 / 1.0 x 2 in, not x the 60.3 mm OD
    assert run["path"][0][0] == pytest.approx(-(mm + bore))


@pytest.mark.parametrize("nps,schedule,wall", [
    (10, "STD", 9.27), (12, "STD", 9.53), (24, "std", 9.53), (8, "XS", 12.70), (24, "XS", 12.70)])
def test_std_and_xs_walls(nps, schedule, wall):
    pytest.importorskip("fluids")
    assert fc.catalog.nearest_pipe(nps, schedule).wall == pytest.approx(wall)


def test_progress_names_each_stage_and_never_goes_back(monkeypatch):
    # The first solver reading (0 %) is below the 2 % already shown, and the job's own
    # percentage drops between readings.
    readings = iter([0, 60, 20, 100, 0, 100])
    states = iter(["running", "running", "running", "done", "running", "done"])
    monkeypatch.setattr(fc.jobs, "start", lambda *a: {"job_id": "1"})
    monkeypatch.setattr(fc.jobs, "status", lambda job: {"state": next(states),
                                                        "progress": {"pct": next(readings)}})
    monkeypatch.setattr(fc.jobs, "raw_result", lambda job: {
        "ok": True, "converged": True, "dp_pa": 1000.0, "total_loss_pa": 1000.0,
        "darcy_estimate_pa": 10.0, "accuracy": {"rating": "verified", "dp_error_pct": 5.0}})
    monkeypatch.setattr(fc.jobs, "refusal_result", lambda job: None)
    seen = []
    out = fc.compute({"type": "custom", "params": {}},
                     geometry={"doc_id": "d1", "inner_dia_mm": 50,
                               "inlet": {"point": [0, 0, 0], "normal": [1, 0, 0]},
                               "outlet": {"point": [500, 0, 0], "normal": [-1, 0, 0]}},
                     fluid={"rho": 1000, "mu": 0.001}, rpc=lambda m, p: {"ok": True, "K": 0.2},
                     progress=lambda pct, stage: seen.append((pct, stage)))
    assert out["ok"], out
    assert seen[1:3] == [(1, "Building the fluid volume"), (2, "Starting the solver")]
    assert [p for p, _ in seen] == sorted(p for p, _ in seen)
