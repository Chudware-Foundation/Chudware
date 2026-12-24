from __future__ import annotations

import json
import os
import signal
import shutil
import sqlite3
import subprocess
import sys
import time
from pathlib import Path

import pytest

from services.mcp import core_bridge as cb
from services.sim import job_worker
from services.sim import jobs as J


@pytest.fixture
def isolated_registry(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_SIM_JOBS_DIR", str(tmp_path))
    J._LOCAL_PROCS.clear()
    return tmp_path


def _insert_job(job_id: str, *, state: str = J.RUNNING,
                cancel_requested: int = 0, pid: int = 999999):
    directory = J.job_dir(job_id)
    directory.mkdir(parents=True, exist_ok=True)
    now = time.time()
    with J._db() as connection:
        connection.execute(
            "INSERT INTO jobs(job_id,kind,stage,state,pid,pgid,proc_key,created_at,"
            "started_at,cancel_requested,meta) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
            (job_id, "test", "selftest_sleep", state, pid, pid, "key", now, now,
             cancel_requested, "{}"))


def test_a_job_folder_windows_keeps_elsewhere_is_found_but_a_link_is_not(
        isolated_registry, tmp_path, monkeypatch):
    """Windows redirects new AppData folders of a Store app, so a job's real path is not under
    the sim_jobs folder an installed copy had made. Every simulation answered "not_found"."""
    private = tmp_path / "private"
    private.mkdir()
    resolve = Path.resolve
    monkeypatch.setattr(Path, "resolve", lambda self, *a, **k: private / self.name
                        if self.name == "sim-redirected" else resolve(self, *a, **k))
    assert J.job_dir("sim-redirected") == J.jobs_dir() / "sim-redirected"

    link = J.jobs_dir() / "sim-link"
    if os.name == "nt":
        subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(private)], check=True,
                       capture_output=True)
    else:
        link.symlink_to(private)
    with pytest.raises(KeyError, match="not_found"):
        J.job_dir("sim-link")


def test_registry_closes_handles_after_commit_rollback_and_census(isolated_registry, monkeypatch):
    # Retain the handles so garbage collection cannot disguise an open database.
    handles = []
    connect = sqlite3.connect

    def track(*args, **kwargs):
        conn = connect(*args, **kwargs)
        handles.append(conn)
        return conn

    monkeypatch.setattr(sqlite3, "connect", track)
    _insert_job("closed", state=J.DONE)
    with pytest.raises(RuntimeError, match="abort"):
        with J._db() as conn:
            conn.execute("DELETE FROM jobs")
            raise RuntimeError("abort")
    assert J._row("closed")["state"] == J.DONE
    assert J.worker_activity()["by_kind"]["simulation_jobs"] == 0
    assert len(handles) >= 4
    for handle in handles:
        with pytest.raises(sqlite3.ProgrammingError, match="closed"):
            handle.execute("SELECT 1")


def test_malformed_job_is_rejected_before_registry_insert(isolated_registry):
    with pytest.raises(ValueError, match="finite"):
        J.start("test", "selftest_sleep", {"seconds": float("nan"), "steps": 1})
    with pytest.raises(ValueError, match="study"):
        J.start("fea_static", "core_rpc",
                {"method": "sim_run_static", "params": {}})
    geometry = isolated_registry / "part.step"
    geometry.write_text("ISO-10303-21;", encoding="utf-8")
    with pytest.raises(ValueError, match="material"):
        J.start("fea_static", "core_rpc", {
            "method": "sim_run_static",
            "params": {"study": {
                "step_path": str(geometry), "fixtures": [{}], "loads": [{}],
            }},
        })
    with J._db() as connection:
        assert connection.execute("SELECT count(*) FROM jobs").fetchone()[0] == 0


def test_unavailable_core_backend_fails_before_queue(
        isolated_registry, monkeypatch):
    geometry = isolated_registry / "part.step"
    geometry.write_text("ISO-10303-21;", encoding="utf-8")
    payload = {
        "method": "sim_run_static",
        "params": {"study": {
            "step_path": str(geometry),
            "material": {"E_mpa": 200000.0, "nu": 0.3, "yield_mpa": 250.0},
            "fixtures": [{"nodes": [0, 1, 2]}],
            "loads": [{"type": "force", "vector": [0.0, 0.0, -1.0],
                       "faces": [{"nodes": [3, 4, 5]}]}],
        }},
    }
    monkeypatch.setattr(cb, "available", lambda: False)
    with pytest.raises(ValueError, match="backend is unavailable"):
        J.start("fea_static", "core_rpc", payload)
    with J._db() as connection:
        assert connection.execute("SELECT count(*) FROM jobs").fetchone()[0] == 0


def test_stage_ok_false_is_a_failed_job_not_done(isolated_registry):
    job_id = "sim-false-result"
    _insert_job(job_id)
    (J.job_dir(job_id) / "result.json").write_text(json.dumps({
        "result": {"ok": False, "error": "backend unavailable"},
        "done_at": time.time(),
    }), encoding="utf-8")

    status = J.status(job_id)
    assert status["state"] == J.FAILED
    assert status["ok"] is False
    assert "backend unavailable" in status["error"]
    assert J.raw_result(job_id) is None


def test_stale_done_row_without_result_artifact_becomes_failed(isolated_registry):
    job_id = "sim-stale-done"
    _insert_job(job_id, state=J.DONE)
    status = J.status(job_id)
    assert status["state"] == J.FAILED
    assert status["ok"] is False
    assert "result artifact" in status["error"]


def test_worker_completion_between_result_read_and_liveness_check(
        isolated_registry, monkeypatch):
    """Exit can race the first result read, but cannot erase a published verdict."""
    job_id = "sim-exit-publication-race"
    _insert_job(job_id)
    directory = J.job_dir(job_id)

    def finish_before_liveness_check(_pid, _proc_key):
        progress = job_worker._Progress(directory, job_id)
        progress.emit({"phase": "solve.complete", "elements": 1, "state": "done"})
        job_worker._atomic_write(directory / "result.json", {
            "result": {"ok": True, "value": 42}, "done_at": time.time(),
        })
        return False

    monkeypatch.setattr(J, "pid_alive", finish_before_liveness_check)
    status = J.status(job_id)
    assert status["state"] == J.DONE, status
    assert status["progress"]["phase"] == "solve.complete"
    assert status["progress"]["state"] == "done"
    assert J.raw_result(job_id) == {"ok": True, "value": 42}



@pytest.mark.parametrize("stored_state", [J.RUNNING, J.DONE])
def test_cancel_requested_job_cannot_adopt_late_success(
        isolated_registry, stored_state):
    job_id = f"sim-cancel-race-{stored_state}"
    _insert_job(job_id, state=stored_state, cancel_requested=1)
    (J.job_dir(job_id) / "result.json").write_text(json.dumps({
        "result": {"ok": True, "value": 42},
        "done_at": time.time(),
    }), encoding="utf-8")

    status = J.status(job_id)
    assert status["state"] == J.CANCELLED
    assert status["ok"] is False
    assert J.raw_result(job_id) is None


def test_job_worker_promotes_stage_ok_false_to_failure(isolated_registry, monkeypatch):
    job_id = "sim-worker-failure"
    directory = J.job_dir(job_id)
    directory.mkdir(parents=True)
    (directory / "payload.json").write_text(json.dumps({
        "stage": "unit_failure",
        "kind": "test",
        "payload": {},
    }), encoding="utf-8")
    monkeypatch.setitem(J.STAGES, "unit_failure",
                        lambda _payload, _emit: {"ok": False, "error": "solver rejected"})

    old_term = signal.getsignal(signal.SIGTERM)
    old_int = signal.getsignal(signal.SIGINT)
    try:
        assert job_worker.main(["job_worker", job_id]) == 1
    finally:
        signal.signal(signal.SIGTERM, old_term)
        signal.signal(signal.SIGINT, old_int)
    finished = json.loads((directory / "result.json").read_text(encoding="utf-8"))
    assert finished["result"]["ok"] is False
    assert finished["error"] == "solver rejected"


@pytest.mark.skipif(os.name == "nt", reason="POSIX process groups")
def test_cancel_kills_surviving_process_group_after_leader_exits(
        isolated_registry, monkeypatch):
    job_id = "sim-group-survivor"
    _insert_job(job_id, pid=424242)
    first_liveness_probe = True
    group_alive = True
    signals = []

    def fake_pid_alive(_pid, _key=None):
        nonlocal first_liveness_probe
        if first_liveness_probe:
            first_liveness_probe = False
            return True
        return False

    def fake_group_alive(_pgid):
        return group_alive

    def fake_killpg(_pgid, sent_signal):
        nonlocal group_alive
        signals.append(sent_signal)
        group_alive = False

    monkeypatch.setattr(J, "pid_alive", fake_pid_alive)
    monkeypatch.setattr(J, "_group_alive", fake_group_alive)
    monkeypatch.setattr(J.os, "killpg", fake_killpg)

    result = J.cancel(job_id, timeout_s=0.01)
    assert signals == [signal.SIGTERM]
    assert result["state"] == J.CANCELLED
    assert result["terminated"] is True
    assert result["pid_alive_after"] is False
    assert result["group_alive_after"] is False


def test_cancel_terminates_a_running_job_process(isolated_registry):
    job = J.start("test", "selftest_sleep", {"seconds": 60, "steps": 600})
    row = J._row(job["job_id"])
    assert J.pid_alive(row["pid"], row["proc_key"])
    result = J.cancel(job["job_id"], timeout_s=10.0)
    assert result["terminated"] is True, result
    assert result["state"] == J.CANCELLED
    assert not J.pid_alive(row["pid"], row["proc_key"])


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="OOM killer is Linux-only")
def test_solver_killed_for_memory_is_the_disposable_child_and_says_so(isolated_registry):
    """A solve outgrowing the memory limit must cost the solver, not the turn: the job
    runs with the highest OOM score and its SIGKILL is reported as memory, not as an
    unexplained exit."""
    job = J.start("test", "selftest_sleep", {"seconds": 60, "steps": 600})
    row = J._row(job["job_id"])
    deadline = time.monotonic() + 10.0
    score = None
    while time.monotonic() < deadline:  # the worker raises its own score at startup
        score = Path(f"/proc/{row['pid']}/oom_score_adj").read_text().strip()
        if score == "1000":
            break
        time.sleep(0.05)
    assert score == "1000"
    os.kill(row["pid"], signal.SIGKILL)
    deadline = time.monotonic() + 10.0
    status = J.status(job["job_id"])
    while status["state"] == J.RUNNING and time.monotonic() < deadline:
        time.sleep(0.05)
        status = J.status(job["job_id"])
    assert status["state"] == J.FAILED
    assert "ran out of memory" in status["error"]


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="OOM killer is Linux-only")
def test_a_reader_without_the_exit_status_still_names_memory(isolated_registry, monkeypatch):
    """Only the process that started a job reads its exit status. Any other reader
    (a restarted worker) must not call a solve that died holding most of the memory
    limit an unexplained exit."""
    job = J.start("test", "selftest_sleep", {"seconds": 60, "steps": 600})
    row = J._row(job["job_id"])
    proc = J._LOCAL_PROCS.pop(J._rc.scoped_key(job["job_id"]))
    os.kill(row["pid"], signal.SIGKILL)
    proc.wait(timeout=10.0)
    monkeypatch.setattr(J._child_memory, "memory_limit_bytes", lambda: 4 << 30)
    partial = J.job_dir(job["job_id"]) / "partial.json"
    partial.write_text(json.dumps({"phase": "solve", "memory": {"rss_peak_bytes": 3 << 30}}),
                       encoding="utf-8")
    status = J.status(job["job_id"])
    assert status["state"] == J.FAILED
    assert "most likely for running out of memory" in status["error"], status["error"]
    assert "4.0 GB" in status["error"] and "3.0 GB" in status["error"]


def test_the_worker_publishes_its_resident_peak_as_it_grows(tmp_path):
    progress = job_worker._Progress(tmp_path, "sim-test")
    progress.memory_tick()
    peak = json.loads((tmp_path / "partial.json").read_text(encoding="utf-8"))["memory"]
    assert peak["rss_peak_bytes"] > 0
    written = (tmp_path / "partial.json").stat().st_mtime_ns
    progress.memory_tick()  # no growth: no write
    assert (tmp_path / "partial.json").stat().st_mtime_ns == written


@pytest.mark.skipif(os.name != "nt", reason="Windows refuses to replace an open file")
def test_progress_publication_waits_out_a_reader_holding_the_file(tmp_path):
    import threading
    target = tmp_path / "partial.json"
    target.write_text("{}", encoding="utf-8")
    reader = open(target, encoding="utf-8")  # a get_job poll mid-read
    release = threading.Timer(0.1, reader.close)
    release.start()
    try:
        job_worker._atomic_write(target, {"phase": "solve"})
    finally:
        release.join()
        reader.close()
    assert json.loads(target.read_text(encoding="utf-8")) == {"phase": "solve"}


@pytest.mark.skipif(os.name != "nt", reason="Windows lets a program lock others out of a file")
def test_a_finished_study_is_read_once_another_program_lets_go_of_its_result(isolated_registry):
    import threading
    import _winapi
    _insert_job("sim-held")
    result = J.job_dir("sim-held") / "result.json"
    result.write_text(json.dumps({"result": {"ok": True}, "error": None}), encoding="utf-8")
    held = _winapi.CreateFile(str(result), _winapi.GENERIC_READ, 0, 0, _winapi.OPEN_EXISTING, 0, 0)
    with pytest.raises(PermissionError):
        result.read_text(encoding="utf-8")
    release = threading.Timer(0.1, _winapi.CloseHandle, (held,))
    release.start()
    try:
        assert J.raw_result("sim-held") == {"ok": True}
    finally:
        release.join()


def test_progress_that_cannot_be_shown_does_not_end_the_solve(tmp_path, monkeypatch):
    progress = job_worker._Progress(tmp_path, "sim-hidden")

    def refuse(path, body):
        raise PermissionError(13, "held by another program", str(path))

    with monkeypatch.context() as held:
        held.setattr(job_worker, "_atomic_write", refuse)
        progress.emit({"phase": "solve"})
    progress.emit({"phase": "solve.complete"})
    assert json.loads((tmp_path / "partial.json").read_text(encoding="utf-8"))["phase"] == "solve.complete"



# --------------------------------------------------------------- stage allowlist / payloads

def _static_study(geometry) -> dict:
    return {"step_path": str(geometry),
            "material": {"E_mpa": 200000.0, "nu": 0.3, "yield_mpa": 250.0},
            "fixtures": [{"nodes": [0, 1, 2]}],
            "loads": [{"type": "force", "vector": [0.0, 0.0, -1.0],
                       "faces": [{"nodes": [3, 4, 5]}]}]}


@pytest.fixture
def geometry(isolated_registry):
    path = isolated_registry / "part.step"
    path.write_text("ISO-10303-21;", encoding="utf-8")
    return path


@pytest.fixture
def live_backend(monkeypatch):
    """A backend that EXISTS and rejects the empty dispatch probe, like the real one."""
    monkeypatch.setattr(cb, "available", lambda: True)
    monkeypatch.setattr(cb, "call", lambda method, params: {
        "ok": False, "error": "study is required"})


def test_only_bolts_make_a_study_without_a_load_worth_solving(geometry):
    """The engine solves the tightening alone; without bolts the answer would be all zeros."""
    study = {**_static_study(geometry), "loads": []}
    J._validate_driving_loads("sim_run_static", {**study, "bolts": [{"size": "M8"}]})
    for method, bolts in (("sim_run_static", []), ("sim_run_fatigue", [{"size": "M8"}])):
        with pytest.raises(ValueError, match="at least one non-zero load"):
            J._validate_driving_loads(method, {**study, "bolts": bolts})


def test_payload_cannot_name_a_function_outside_the_stage_allowlist(isolated_registry):
    """A payload names a STAGE and a METHOD from closed lists — never an import path."""
    with pytest.raises(ValueError, match="unknown stage"):
        J.start("test", "os.system", {})
    with pytest.raises(ValueError, match="core_rpc method must be one of"):
        J.start("test", "core_rpc", {"method": "subprocess.run", "params": {}})
    with J._db() as connection:
        assert connection.execute("SELECT count(*) FROM jobs").fetchone()[0] == 0


def test_doc_shaped_method_must_carry_its_exported_geometry(
        isolated_registry, geometry, live_backend):
    """sim_run_flow tessellates a DOCUMENT, and a child shares none — so the payload has to
    bring the solid as a file or it can only ever fail in the worker."""
    params = {"velocity": 10.0, "aoa": 0.0, "fluid": "air",
              "cells": 48, "n_steps": 500}
    with pytest.raises(ValueError, match="open_step"):
        J.start("cfd_flow", "core_rpc", {"method": "sim_run_flow", "params": params})
    with pytest.raises(ValueError, match="unavailable"):
        J.start("cfd_flow", "core_rpc", {"method": "sim_run_flow", "params": params,
                                         "open_step": str(isolated_registry / "gone.step")})
    with J._db() as connection:
        assert connection.execute("SELECT count(*) FROM jobs").fetchone()[0] == 0


def test_flow_and_openfoam_payloads_reject_unphysical_setups(
        isolated_registry, geometry, live_backend):
    base = {"method": "sim_run_flow", "open_step": str(geometry),
            "params": {"velocity": 10.0, "cells": 48, "n_steps": 500, "fluid": "air"}}
    for bad, match in ((("velocity", 0.0), "velocity must be > 0"),
                       (("cells", 8), r"cells must be an integer >= 16"),
                       (("fluid", "mercury"), "air.*water")):
        payload = {**base, "params": {**base["params"], bad[0]: bad[1]}}
        with pytest.raises(ValueError, match=match):
            J.start("cfd_flow", "core_rpc", payload)
    foam = {"stl_path": str(geometry), "speed_mps": 10.0, "preset": "coarse",
            "fluid": {"nu": 1.5e-5, "rho": 1.225}}
    with pytest.raises(ValueError, match="preset must be one of"):
        J.start("cfd_openfoam", "openfoam_tunnel", {**foam, "preset": "ludicrous"})
    with pytest.raises(ValueError, match="speed_mps must be > 0"):
        J.start("cfd_openfoam", "openfoam_tunnel", {**foam, "speed_mps": 0.0})
    with pytest.raises(ValueError, match="fluid.rho"):
        J.start("cfd_openfoam", "openfoam_tunnel", {**foam, "fluid": {"nu": 1e-5, "rho": 0.0}})


def test_openfoam_job_drops_the_overlay_it_does_not_report(tmp_path, geometry, monkeypatch):
    from types import SimpleNamespace

    from services.sim import openfoam

    overlay = tmp_path / "overlay.aicm"
    overlay.write_bytes(b"mesh")
    monkeypatch.setattr(openfoam, "run_openfoam_tunnel", lambda *_a, **_k: SimpleNamespace(
        diverged=False, steps_run=3, solver_notes=[], overlay_path=str(overlay),
        cells=10, steady=True, settled=True, turbulence="kOmegaSST",
        **dict.fromkeys(J._FOAM_SCALARS, 1.0)))
    out = J._stage_openfoam_tunnel({"stl_path": str(geometry), "speed_mps": 10.0},
                                   lambda _event: None)
    assert out["ok"] and out["cd"] == 1.0
    assert not overlay.exists()


def test_openfoam_job_keeps_the_overlay_and_direction_for_the_panel(tmp_path, geometry, monkeypatch):
    from types import SimpleNamespace

    from services.sim import openfoam

    overlay = tmp_path / "overlay.aicm"
    overlay.write_bytes(b"mesh")
    seen = {}

    def run(_stl, **kwargs):
        seen.update(kwargs)
        return SimpleNamespace(**{
            **dict.fromkeys((*J._FOAM_SCALARS, "cp_min", "cp_max"), 1.0),
            "diverged": False, "steps_run": 3, "cells": 9, "steady": True, "turbulence": "sst", "solver_notes": [], "converged": False,
            "settled": False, "reynolds_note": "Not settled", "overlay_path": str(overlay), "scalar_fields": ["pressure_cp"]})

    monkeypatch.setattr(openfoam, "run_openfoam_tunnel", run)
    out = J._stage_openfoam_tunnel(
        {"stl_path": str(geometry), "speed_mps": 10.0, "direction": [0, 1, 0], "sideslip_deg": 3.0,
         "overlay": True}, lambda _event: None)
    assert seen["direction"] == (0.0, 1.0, 0.0) and seen["sideslip_deg"] == 3.0
    assert out["overlay_aicm"] == str(overlay) and overlay.exists()
    assert out["settled"] is False and out["converged"] is False
    assert out["reynolds_note"] == "Not settled" and out["frontal_area_mm2"] == 1.0


def test_openfoam_job_runs_the_requested_fluid(geometry, monkeypatch):
    """Water used to run as air: the job's fluid keys were not the ones the case reads."""
    from services.sim import foam_case, openfoam

    seen = {}

    def tunnel(_stl, **kwargs):
        seen.update(kwargs)
        raise RuntimeError("stop here")

    monkeypatch.setattr(openfoam, "run_openfoam_tunnel", tunnel)
    with pytest.raises(RuntimeError, match="stop here"):
        J._stage_openfoam_tunnel({"stl_path": str(geometry), "speed_mps": 1.0,
                                  "ref_area_mm2": 250.0,
                                  "fluid": {"nu": 1.0e-6, "rho": 1000.0}}, lambda _event: None)
    fluid = foam_case.fluid_properties(seen["fluid"])
    assert (fluid["density_kgm3"], fluid["kinematic_visc_m2s"]) == (1000.0, 1.0e-6)
    assert seen["ref_area_mm2"] == 250.0


def test_a_present_solver_that_rejects_the_probe_still_queues(
        isolated_registry, geometry, monkeypatch):
    """The dispatch probe sends EMPTY params on purpose. A solver that is present answers
    by rejecting them — that must not be read as "this build has no solver", which would
    refuse every job the solver could actually have run."""
    monkeypatch.setattr(cb, "available", lambda: True)

    def rejecting_call(method, params):
        raise RuntimeError("sim_run_static: study is required")

    monkeypatch.setattr(cb, "call", rejecting_call)
    monkeypatch.setattr(J.subprocess, "Popen", _FakePopen)
    job = J.start("fea_static", "core_rpc",
                  {"method": "sim_run_static", "params": {"study": _static_study(geometry)}})
    assert job["state"] == J.RUNNING

    monkeypatch.setattr(cb, "call", lambda method, params: {
        "ok": False, "error": "unknown method sim_run_static"})
    with pytest.raises(ValueError, match="cannot dispatch"):
        J.start("fea_static", "core_rpc",
                {"method": "sim_run_static", "params": {"study": _static_study(geometry)}})


class _FakePopen:
    """A launcher stand-in: start() must still record a pid and spool the payload."""

    def __init__(self, *_args, **_kwargs):
        self.pid = os.getpid()

    def poll(self):
        return None

    def wait(self, timeout=None):  # noqa: ANN001
        return 0


def test_progress_token_resolves_into_the_jobs_own_spool(
        isolated_registry, geometry, live_backend, monkeypatch):
    """A solver that streams progress to a file of its own cannot be handed that path by
    the caller — the job id does not exist yet, and a caller-minted temp path is
    unreachable to a LATER process reconnecting to the job."""
    monkeypatch.setattr(J.subprocess, "Popen", _FakePopen)
    job = J.start("cfd_flow", "core_rpc", {
        "method": "sim_run_flow", "open_step": str(geometry),
        "progress_file": J.PROGRESS_TOKEN,
        "params": {"velocity": 10.0, "cells": 48, "n_steps": 500, "fluid": "air",
                   "progress_path": J.PROGRESS_TOKEN}})
    spooled = json.loads(
        (J.job_dir(job["job_id"]) / "payload.json").read_text(encoding="utf-8"))["payload"]
    expected = str(J.job_dir(job["job_id"]) / "progress.json")
    assert spooled["progress_file"] == expected
    assert spooled["params"]["progress_path"] == expected
    # Only an EXACT token is substituted, so a payload cannot forge a path by prefixing it.
    assert J._resolve_tokens({"a": J.PROGRESS_TOKEN + "/etc"}, "/spool") == {
        "a": J.PROGRESS_TOKEN + "/etc"}


# --------------------------------------------------------------- collect exactly once

def test_collect_is_claimed_once_and_replayed_thereafter(isolated_registry):
    """Collect writes the solved study into the document, so it must run once however many
    times (and from however many processes) the finished job is polled."""
    job_id = "sim-collect-once"
    _insert_job(job_id, state=J.DONE)
    assert J.collected(job_id) is None
    assert J.claim_collect(job_id) is True
    assert J.claim_collect(job_id) is False      # a second poller must not collect
    J.save_collected(job_id, {"ok": True, "min_fos": 2.5})
    assert J.collected(job_id) == {"ok": True, "min_fos": 2.5}


def test_released_claim_lets_a_later_poll_retry_the_collect(isolated_registry):
    """A collect that FAILED must not leave the job stranded behind a lock file forever."""
    job_id = "sim-collect-retry"
    _insert_job(job_id, state=J.DONE)
    assert J.claim_collect(job_id) is True
    J.release_collect(job_id)
    assert J.claim_collect(job_id) is True
    assert J.collected(job_id) is None


def test_unserializable_collect_result_is_returned_not_lost(isolated_registry):
    """A reply that cannot be spooled is still handed to the caller who computed it —
    losing the answer is worse than losing the ability to replay it."""
    job_id = "sim-collect-nan"
    _insert_job(job_id, state=J.DONE)
    value = {"ok": True, "peak": float("inf")}
    assert J.save_collected(job_id, value) is value
    assert J.collected(job_id) is None


def test_fill_heartbeat_retains_measured_progress(isolated_registry, capsys, monkeypatch):
    """Heartbeats publish live counters without claiming that work advanced."""
    job_id = "sim-progress-fill"
    _insert_job(job_id, state=J.FAILED)
    now = [0.0]
    monkeypatch.setattr(J, "_clock", lambda: now[0])
    progress = job_worker._Progress(J.job_dir(job_id), job_id, clock=lambda: now[0])
    progress.emit({"phase": "mesh_background_probe", "elements": 0})
    assert J.status(job_id)["progress"]["elements"] == 0
    now[0] = 2.0
    probe = {"h_mm": 4.0, "cells_done": 8, "cells_total": 64,
             "elements_so_far": 128, "sub_phase": "fill"}
    progress.emit({"phase": "mesh_background_probe", "elements": 128, "probe": probe})
    now[0] = 3.0
    progress.emit({"phase": "mesh_interface_band_fill", "elements": None})
    for instant in (32.9, 33.0, 63.0, 93.0):
        now[0] = instant
        progress.heartbeat()
    observed = J.status(job_id)["progress"]
    assert observed["phase"] == "mesh_interface_band_fill"
    assert observed["elements"] == 128
    assert observed["probe"] == probe
    assert observed["last_advance_s"] == 90.0
    assert observed["stalled"] is False  # terminal jobs never stall
    assert observed["elapsed_s"] == 93.0
    assert observed["converged"] is False
    lines = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    assert [row["elapsed_s"] for row in lines] == [0.0, 2.0, 3.0, 33.0, 63.0, 93.0]
    assert max(b["elapsed_s"] - a["elapsed_s"] for a, b in zip(lines, lines[1:])) <= 60
    assert all(row["phase"] == "mesh_interface_band_fill" and row["elements"] == 128
               for row in lines[2:])
    assert {k: v for k, v in lines[-1].items()
            if k not in ("partial", "_last_advance_monotonic",
                         "_last_cpu_active_monotonic")} == {
                k: v for k, v in observed.items() if k != "stalled"}


@pytest.mark.parametrize("state", [J.RUNNING, J.FAILED])
def test_get_job_keeps_last_phase_and_snapshot_time(isolated_registry, state, monkeypatch):
    from mcp.server.fastmcp import FastMCP
    from services.mcp import cad_doc_tools

    job_id = "sim-progress-refusal"
    _insert_job(job_id, state=state, pid=os.getpid())
    J._set(job_id, proc_key=J._proc_key(os.getpid()))
    progress = job_worker._Progress(J.job_dir(job_id), job_id, clock=lambda: 0.0)
    monkeypatch.setattr(J, "_clock", lambda: 15.0)
    progress.emit({"phase": "contact_preflight", "elements": 48})
    mcp = FastMCP("test-last-sim-phase")
    cad_doc_tools.register_cad_doc_tools(mcp)
    result = json.loads(mcp._tool_manager._tools["get_job"].fn(job_id=job_id))
    assert result["ok"] is (state == J.RUNNING)
    assert result["progress"]["phase"] == "contact_preflight"
    assert result["progress"]["elements"] == 48
    assert result["progress"]["elapsed_s"] == 0.0
    assert result["progress"]["last_advance_s"] == 15.0
    assert result["progress"]["stalled"] is False


def test_native_small_study_streams_progress_across_worker_process(
        isolated_registry, monkeypatch):
    """Real C ABI callbacks survive the child boundary and reach the durable reader."""
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "0")
    try:
        J._probe_backend("sim_run_static")
    except ValueError as exc:
        pytest.skip(str(exc))
    job_id = "sim-progress-native"
    _insert_job(job_id)
    directory = J.job_dir(job_id)
    monkeypatch.setenv("CHUDWARE_SIM_CACHE_DIR", str(directory / "cache"))
    from services.mcp import cad_sim_tools

    # An inline tetrahedron bypasses graded fill entirely. Export real CAD and
    # use the production study builder so absence of upstream probes fails here.
    doc = cb.call("doc_new", {"kind": "part", "name": "progress_small_box"})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": doc, "ops": [{
            "op": "add_feature", "feature": {
                "type": "box", "name": "Block",
                "params": {"length": 10, "width": 10, "height": 10},
            },
        }]})
        ctx = cad_sim_tools._build_static_study(
            fixtures=["bottom"], loads=[{"face": "top", "force": [0, 0, -1]}],
            material="steel", mesh_fineness=0.5, learned_advisor=False,
            advisor_max_dof=0, doc_id=doc, notes=[], target_size_mm=4.0,
            vtu_path=str(directory / "small.vtu"))
        study = ctx["study"]
        step = directory / "small.step"
        shutil.move(study["step_path"], step)
        study["step_path"] = str(step)
    finally:
        cb.call("doc_close", {"doc_id": doc})
    (directory / "payload.json").write_text(json.dumps({
        "stage": "core_rpc", "kind": "fea_static",
        "payload": {"method": "sim_run_static", "params": {"study": study}},
    }), encoding="utf-8")
    # Inspect the durable partial synchronously at each actual native emission.
    # Polling from the parent can miss every fill event on a fast small study.
    # This observer never synthesizes native events or delays native completion.
    child_script = """
import sys
from services.sim import job_worker as worker, jobs

publish = worker._Progress.emit
observed = []
solve_complete = False

def emit(self, snapshot):
    global solve_complete
    publish(self, snapshot)
    if snapshot.get("phase") == "solve.complete":
        solve_complete = True
    probe = snapshot.get("probe")
    if (not solve_complete and snapshot.get("phase") == "mesh_background_probe"
            and probe and probe.get("elements_so_far", 0) > 0):
        durable = jobs.partial(self.job_id)
        if durable.get("probe") != probe or durable.get("elements") != probe["elements_so_far"]:
            raise RuntimeError("native live probe did not reach durable partial")
        observed.append(durable)

worker._Progress.emit = emit
code = worker.main(["job_worker", sys.argv[1]])
worker._atomic_write(jobs.job_dir(sys.argv[1]) / "observed_probes.json",
                     {"before_solve_complete": observed, "solve_complete": solve_complete})
sys.exit(code)
"""
    with (directory / "worker.log").open("w", encoding="utf-8") as log:
        child = subprocess.run(
            [sys.executable, "-c", child_script, job_id],
            cwd=str(Path(J.__file__).resolve().parents[2]),
            stdout=log, stderr=subprocess.STDOUT, timeout=90, check=False)
    log_text = (directory / "worker.log").read_text(encoding="utf-8")
    assert child.returncode == 0, (
        log_text, J._read_json(directory / "result.json"))
    records = [json.loads(line) for line in log_text.splitlines()
               if line.startswith("{") and '"partial": true' in line]
    phases = [record["phase"] for record in records]
    expected = ["starting", "sim_run_static", "mesh.begin", "mesh_background_probe",
                "setup", "solve", "solve.complete"]
    positions = [phases.index(phase) for phase in expected]
    assert positions == sorted(positions), records
    evidence = J._read_json(directory / "observed_probes.json")
    assert evidence["solve_complete"] is True, evidence
    probes = evidence["before_solve_complete"]
    assert probes, "no positive native fill probe reached partial.json before solve.complete"
    assert any(record["probe"]["sub_phase"].startswith("conforming_")
               and record["probe"]["cells_done"] > 0 for record in probes), (
        "progress must originate inside the fill, not only after volume_mesh returns")
    for record in probes:
        probe = record["probe"]
        assert record["elements"] == probe["elements_so_far"] > 0
        assert 0 <= probe["cells_done"] <= probe["cells_total"]
        assert probe["h_mm"] > 0
    completed = records[positions[-1]]
    assert completed["elements"] > 0, completed
    state = J.status(job_id)
    assert state["state"] == J.DONE, state
    assert state["progress"]["elements"] == completed["elements"]
    assert state["progress"]["state"] == "done"
    assert J.partial(job_id) == records[-1]


def test_job_results_keep_summaries_and_omit_bulk_field_arrays():
    from services.sim import job_worker
    n = 1000
    result = {"ok": True, "n_nodes": n, "summary": {"max_von_mises_mpa": 12.5},
              "displacement": [[0.0, 0.0, 0.0]] * n, "von_mises": [1.0] * n,
              "hot_spots": [{"von_mises_mpa": 12.5}], "freqs_hz": [1.0, 2.0],
              "legs": [{"ok": True, "stress_xx": [0.0] * n, "summary": {"min_fos": 3.0}}]}
    job_worker._omit_field_arrays(result)
    assert "displacement" not in result and "von_mises" not in result
    assert result["field_arrays_omitted"] == ["displacement", "von_mises"]
    assert result["summary"] == {"max_von_mises_mpa": 12.5}
    assert result["hot_spots"] == [{"von_mises_mpa": 12.5}] and result["freqs_hz"] == [1.0, 2.0]
    assert "stress_xx" not in result["legs"][0] and result["legs"][0]["summary"]["min_fos"] == 3.0


def _finished(job_id: str, *, done_at: float, state: str = J.DONE, collected: bool = True):
    _insert_job(job_id, state=state)
    J._set(job_id, done_at=done_at, error=None if state == J.DONE else "solver diverged")
    d = J.job_dir(job_id)
    (d / "payload.json").write_text("x" * 200_000, encoding="utf-8")
    (d / "worker.log").write_text("y" * 100_000, encoding="utf-8")
    (d / "result.json").write_text(
        json.dumps({"result": {"ok": state == J.DONE, "field": "z" * 300_000}}), encoding="utf-8")
    if collected:
        J.save_collected(job_id, {"ok": True, "job_id": job_id, "summary": "max 12 MPa"})
    return d


def test_spool_keeps_the_newest_jobs_whole_and_older_ones_as_summaries(isolated_registry, monkeypatch):
    monkeypatch.setattr(J, "_KEEP_FULL", 2)
    now = time.time()
    newest = [_finished(f"new{i}", done_at=now - i) for i in range(2)]
    beyond = _finished("beyond", done_at=now - 10)
    old_failed = _finished("failed", done_at=now - J._FULL_TTL_S - 5, state=J.FAILED,
                           collected=False)
    uncollected = _finished("pending", done_at=now - J._FULL_TTL_S - 5, collected=False)
    expired = _finished("expired", done_at=now - J._TTL_S - 5)
    with J._db() as conn:
        J._prune(conn)
    for d in newest:
        assert (d / "result.json").exists() and (d / "payload.json").exists()
    for d in (beyond, old_failed):
        names = {p.name for p in d.iterdir()}
        assert J.SUMMARY in names and not {"payload.json", "worker.log", "result.json"} & names
    summary = json.loads((old_failed / J.SUMMARY).read_text(encoding="utf-8"))
    assert summary["state"] == J.FAILED and summary["error"] == "solver diverged"
    # A collected job keeps answering every later poll with its collected reply, still DONE.
    assert J.collected("beyond")["summary"] == "max 12 MPa"
    assert J.status("beyond")["state"] == J.DONE
    assert J.status("failed")["state"] == J.FAILED
    # A finished job nobody collected keeps its result: it is the only copy of the answer.
    assert (uncollected / "result.json").exists() and J.raw_result("pending") is not None
    assert J._row("expired") is None and not expired.exists()
    # Compaction is idempotent and also runs when jobs are listed.
    assert {j["job_id"] for j in J.list_jobs()} == {"new0", "new1", "beyond", "failed", "pending"}


def _ended(job_id: str) -> dict:
    deadline = time.monotonic() + 30.0
    status = J.status(job_id)
    while status["state"] == J.RUNNING and time.monotonic() < deadline:
        time.sleep(0.05)
        status = J.status(job_id)
    return status


def test_a_solver_that_dies_silently_reports_how_it_ended(isolated_registry):
    job = J.start("test", "selftest_sleep", {"seconds": 60, "steps": 600})
    proc = J._LOCAL_PROCS[J._rc.scoped_key(job["job_id"])]
    proc.terminate() if os.name == "nt" else os.kill(proc.pid, signal.SIGQUIT)
    status = _ended(job["job_id"])
    assert status["state"] == J.FAILED
    assert ("exit code 1" if os.name == "nt" else "signal SIGQUIT") in status["error"], status
    assert '"phase"' not in status["error"]


def test_exit_statuses_are_named():
    assert J._exit_text(3) == "exit code 3"
    assert "stopped from outside" in J._exit_text(143)
    assert J._exit_text(0xC0000005) == "exit code 0xC0000005, access violation"
    assert J._exit_text(0xC00000FD) == "exit code 0xC00000FD, stack overflow"


def test_a_crash_report_is_quoted_from_its_first_line(isolated_registry):
    _insert_job("crashed")
    (J.job_dir("crashed") / "worker.log").write_text(
        '{"phase": "mesh"}\nWindows fatal exception: access violation\n\n'
        + "Thread 0x1 (most recent call first):\n" * 40 + '{"phase": "mesh"}\n', encoding="utf-8")
    assert J._log_tail("crashed").startswith("Windows fatal exception: access violation")
