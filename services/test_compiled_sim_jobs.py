"""The compiled-sidecar dispatcher reaches the real simulation job worker.

A release sidecar is not a Python interpreter, so background simulation jobs re-enter it as
``<sidecar> --module services.sim.job_worker <job_id>``. These tests run that exact argv
through ``services.compiled_entry`` (and the source ``-m`` dialect beside it) against an
isolated job spool, executing a genuine ``selftest_sleep`` stage end to end.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from pathlib import Path

import pytest

from services import reentry
from services.reentry import module_argv
from services.sim import jobs as J

REPO = Path(__file__).resolve().parents[1]

SOURCE_DIALECT = ("-m", "services.sim.job_worker")
COMPILED_DIALECT = ("-m", "services.compiled_entry", "--module", "services.sim.job_worker")


def _isolated_env(spool: Path, *extra_path: Path) -> dict:
    env = dict(os.environ)
    env["CHUDWARE_SIM_JOBS_DIR"] = str(spool)
    env["CHUDWARE_ENGINE_DAEMON"] = "0"
    env["PYTHONUNBUFFERED"] = "1"
    env["PYTHONPATH"] = os.pathsep.join(
        [str(REPO), *(str(p) for p in extra_path), env.get("PYTHONPATH", "")]).rstrip(os.pathsep)
    return env


def _run(argv: tuple, env: dict) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, *argv], cwd=str(REPO), env=env,
                          stdin=subprocess.DEVNULL, capture_output=True, text=True,
                          timeout=60, check=False)


@pytest.mark.parametrize("dialect", [SOURCE_DIALECT, COMPILED_DIALECT],
                         ids=["source", "compiled"])
def test_dialect_runs_real_selftest_job(tmp_path, monkeypatch, dialect):
    spool = tmp_path / "sim_jobs"
    monkeypatch.setenv("CHUDWARE_SIM_JOBS_DIR", str(spool))
    job_id = "sim-dispatch" + ("c" if "--module" in dialect else "s")
    payload_json, _meta = J._validate_start(
        "test", "selftest_sleep", {"seconds": 0.1, "steps": 2}, None)
    directory = J.job_dir(job_id)
    directory.mkdir(parents=True)
    (directory / "payload.json").write_text(payload_json, encoding="utf-8")

    child = _run((*dialect, job_id), _isolated_env(spool))

    assert child.returncode == 0, (child.stdout, child.stderr)
    result = json.loads((directory / "result.json").read_text(encoding="utf-8"))
    assert "error" not in result, result
    assert result["result"]["ok"] is True
    assert result["result"]["steps"] == 2
    partial = json.loads((directory / "partial.json").read_text(encoding="utf-8"))
    assert partial["partial"] is True and partial["converged"] is False
    assert partial["state"] == "done"
    assert partial["steps_done"] == 2 and partial["pct"] == 100.0
    # The worker's own JSON-line progress stream, not a forwarding echo.
    lines = [json.loads(line) for line in child.stdout.splitlines() if line.startswith("{")]
    assert [line["steps_done"] for line in lines if "steps_done" in line][-1] == 2


def test_compiled_dialect_refuses_missing_job_id(tmp_path):
    child = _run(COMPILED_DIALECT, _isolated_env(tmp_path / "sim_jobs"))
    assert child.returncode == 2


@pytest.mark.parametrize("module", ["injected_probe", "services.sim.jobs", "os"])
def test_unknown_module_is_refused_without_import(tmp_path, module):
    probe_dir = tmp_path / "probe"
    probe_dir.mkdir()
    marker = tmp_path / "imported.marker"
    (probe_dir / "injected_probe.py").write_text(
        f"from pathlib import Path\nPath({str(marker)!r}).write_text('imported')\n",
        encoding="utf-8")

    child = _run(("-m", "services.compiled_entry", "--module", module, "sim-anything"),
                 _isolated_env(tmp_path / "sim_jobs", probe_dir))

    assert child.returncode == 2
    assert not marker.exists()
    assert not (tmp_path / "sim_jobs" / "sim-anything").exists()


def test_module_argv_runs_a_module_from_source():
    assert module_argv("services.sim.job_worker") == [sys.executable, "-m", "services.sim.job_worker"]


def test_module_argv_re_enters_the_running_sidecar(monkeypatch):
    monkeypatch.setitem(sys._xoptions, "chudware_payload", "/opt/chudware/bin")
    monkeypatch.setattr(sys, "executable", "/elsewhere/python")  # the launcher is what re-enters
    program, *rest = module_argv("services.sim.job_worker")
    assert Path(program).samefile(sys._base_executable)
    assert rest == ["--module", "services.sim.job_worker"]


def test_every_re_entered_module_is_one_the_sidecar_accepts():
    entry = (REPO / "services/compiled_entry.py").read_text(encoding="utf-8")
    called = {name for path in (REPO / "services").rglob("*.py") if not path.name.startswith("test_")
              for name in re.findall(r'(?:module_argv|_module_command)\("([\w.]+)"\)',
                                     path.read_text(encoding="utf-8"))}
    assert len(called) >= 5
    assert [name for name in sorted(called) if f'"{name}"' not in entry] == []


def test_compiled_dialect_searches_files(tmp_path):
    frames = [{"pattern": "needle", "ignore_case": False, "cap": 5, "output_cap": 32768,
               "file_cap": 1024, "line_columns": 200},
              {"file": "a.txt", "bytes": 7}]
    data = b"".join(json.dumps(f).encode() + b"\n" for f in frames) + b"needle\n"
    data += json.dumps({"end": True}).encode() + b"\n"
    child = subprocess.run([sys.executable, "-m", "services.compiled_entry", "--module",
                            "services.mcp.fs_grep_worker"], cwd=REPO, input=data,
                           env=_isolated_env(tmp_path), capture_output=True, timeout=60, check=False)
    assert json.loads(child.stdout)["matches"] == [{"file": "a.txt", "line": 1, "text": "needle"}]


def test_compiled_mcp_server_does_not_re_exec_itself(monkeypatch):
    from services.mcp import server

    for name in ("CHUDWARE_NO_FAST_MALLOC", "_CHUDWARE_MALLOC_REEXEC", "LD_PRELOAD"):
        monkeypatch.delenv(name, raising=False)
    monkeypatch.setattr(server, "_MALLOC_CHECKED", False)
    monkeypatch.setitem(sys._xoptions, "chudware_payload", "/opt/chudware/bin")
    calls = []
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "0")
    monkeypatch.setattr(server.os, "execv", lambda *args: calls.append(args))
    server._reexec_with_fast_malloc()
    assert calls == []


@pytest.mark.skipif(os.name == "nt", reason="LD_PRELOAD")
@pytest.mark.parametrize("daemon, execs", [(None, 0), ("1", 0), ("0", 1)])
def test_mcp_server_re_execs_only_for_an_engine_in_its_own_process(monkeypatch, daemon, execs):
    from services.mcp import server

    for name in ("CHUDWARE_NO_FAST_MALLOC", "_CHUDWARE_MALLOC_REEXEC", "CHUDWARE_ENGINE_DAEMON"):
        monkeypatch.delenv(name, raising=False)
    monkeypatch.setenv("LD_PRELOAD", "")
    monkeypatch.setenv("_CHUDWARE_MALLOC_REEXEC", "")
    if daemon is not None:
        monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", daemon)
    monkeypatch.setattr(server, "_MALLOC_CHECKED", False)
    monkeypatch.setattr("ctypes.util.find_library", lambda _name: "libtcmalloc_minimal.so.4")
    calls = []
    monkeypatch.setattr(server.os, "execv", lambda *args: calls.append(args))
    server._reexec_with_fast_malloc()
    assert len(calls) == execs
    assert "libtcmalloc_minimal" in os.environ["LD_PRELOAD"]  # a simulation job's engine


def _compiled_in(monkeypatch, install):
    """Run reentry.install_dir() as a release sidecar of the installation *install*."""
    monkeypatch.setitem(sys._xoptions, "chudware_payload", str(install))


@pytest.mark.parametrize("name", ["chudware-hostd.exe", "chudware-hostd"])
def test_sidecar_names_the_installed_engine_daemon(tmp_path, monkeypatch, name):
    """Without it the in-app agent's CAD calls failed: "cannot resolve hostd socket"."""
    from services import compiled_entry

    (tmp_path / name).touch()
    _compiled_in(monkeypatch, tmp_path)
    # setenv first, so monkeypatch also restores what _locate_engine() writes.
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", "configured")
    compiled_entry._locate_engine()
    assert os.environ["CHUDWARE_HOSTD_BIN"] == "configured"
    monkeypatch.delenv("CHUDWARE_HOSTD_BIN")
    compiled_entry._locate_engine()
    assert os.environ["CHUDWARE_HOSTD_BIN"] == str(tmp_path / name)


@pytest.mark.parametrize("name", ["chudware.exe", "chudware"])
def test_sidecar_names_the_installed_app_as_browser_helper(tmp_path, monkeypatch, name):
    """Without it every in-app page fetch failed with browser_helper_missing."""
    from services import compiled_entry

    (tmp_path / name).touch()
    _compiled_in(monkeypatch, tmp_path)
    monkeypatch.setenv("CHUDWARE_BIN", "configured")
    compiled_entry._locate_engine()
    assert os.environ["CHUDWARE_BIN"] == "configured"
    monkeypatch.delenv("CHUDWARE_BIN")
    compiled_entry._locate_engine()
    assert os.environ["CHUDWARE_BIN"] == str(tmp_path / name)


def test_prewarm_loads_the_worker_and_sets_up_omp_and_every_tool(monkeypatch, capsys):
    from services import compiled_entry
    from services.agent import omp_runtime
    from services.installer import tool_setup

    tools = {"state": "ready", "installed": 1, "failed": {}}
    monkeypatch.setattr(tool_setup, "run", lambda *, deadline, announce: (announce("Setting up KiCad"), tools)[1])
    monkeypatch.setattr(omp_runtime, "prepare", lambda: {"state": "ready", "path": "omp"})
    assert compiled_entry._prewarm() == 0
    *progress, result = capsys.readouterr().out.splitlines()
    # chudware.iss shows the setup: lines while it waits.
    assert progress == ["setup:Setting up the AI copilot", "setup:Setting up KiCad"]
    assert json.loads(result) == {
        "ok": True, "worker": "ready", "omp": {"state": "ready", "path": "omp"}, "tools": tools}
    # Offline: reported for the installer log, never raised.
    monkeypatch.setattr(omp_runtime, "prepare", lambda: {"state": "failed", "error": "offline"})
    assert compiled_entry._prewarm() == 1
    assert json.loads(capsys.readouterr().out.splitlines()[-1])["omp"]["error"] == "offline"


def test_prewarm_leaves_the_helper_programs_to_the_app_when_silent(monkeypatch, capsys):
    from services import compiled_entry
    from services.agent import omp_runtime
    from services.installer import tool_setup

    monkeypatch.setattr(tool_setup, "run", lambda **_options: pytest.fail("the updater waits for this"))
    monkeypatch.setattr(omp_runtime, "prepare", lambda: {"state": "ready"})
    monkeypatch.setattr(sys, "argv", ["chudware-worker", "--module", "prewarm", "--skip-tools"])
    with pytest.raises(SystemExit) as stopped:
        compiled_entry.main()
    assert stopped.value.code == 0
    assert json.loads(capsys.readouterr().out.splitlines()[-1]) == {
        "ok": True, "worker": "ready", "omp": {"state": "ready"}}


def test_prewarm_downloads_nothing_when_setup_is_switched_off(monkeypatch, capsys):
    from services import compiled_entry
    from services.agent import omp_runtime

    monkeypatch.setenv("CHUDWARE_NO_AUTO_SETUP", "1")
    monkeypatch.setattr(omp_runtime, "prepare", lambda: pytest.fail("setup is off"))
    assert compiled_entry._prewarm() == 0
    assert json.loads(capsys.readouterr().out) == {"ok": True, "worker": "ready"}
