"""The modeling memory audit must fail when the workload did not run cleanly."""
from __future__ import annotations

import json
import sys
from types import SimpleNamespace

import pytest

from tools.memprof import agent_loop


@pytest.fixture
def audit(tmp_path, monkeypatch):
    # Exercise the actual driver without loading the engine or changing the test home.
    monkeypatch.setattr(sys, "path", sys.path.copy())
    monkeypatch.setattr(agent_loop, "_isolate_environment", lambda *_: None)
    session = agent_loop.Session.__new__(agent_loop.Session)
    session.failures, session.steps = [], 0
    monkeypatch.setattr(agent_loop, "Session", lambda _: session)
    monkeypatch.setattr(agent_loop, "_trimmed_rss_bytes", lambda: None)
    monkeypatch.setattr(agent_loop, "_rss_bytes", lambda: 100 * 1024**2)
    report = tmp_path / "samples.json"

    def run(iteration, *args):
        monkeypatch.setattr(agent_loop, "_iteration", iteration)
        code = agent_loop.main(["--workdir", str(tmp_path), "--json", str(report),
                                "--iterations", "4", *args])
        return code, json.loads(report.read_text(encoding="utf-8"))

    return run


@pytest.mark.parametrize("fail", [False, True])
def test_audit_reports_every_round_and_fails_a_broken_workload(audit, fail):
    def iteration(session, args, index):
        session.steps += 1
        if fail and index == 1:
            session._fail("asm_mate", "could not resolve operand")

    code, report = audit(iteration, "--max-growth-mib", "1")
    assert [s["failures"] for s in report["samples"]] == [0, int(fail), 0, 0]
    assert report["growth_bytes_per_iteration"] == 0
    assert code == int(fail)


def test_audit_fails_if_engine_does_not_drain(audit):
    def iteration(session, args, index):
        session.steps += 1
        if index == 0:
            dll = SimpleNamespace(chudware_activity=lambda _: 1)
            session.cb = SimpleNamespace(_dll=dll)
            session.drain(timeout_s=0)

    code, report = audit(iteration)
    assert code == 1
    assert [item["step"] for item in report["failures"]] == ["drain"]


def test_audit_enforces_growth_limit_on_a_clean_workload(audit, monkeypatch):
    # Baseline, two warm-up samples and two samples in the fitted interval.
    rss = iter([0, 20, 21, 22, 25])
    monkeypatch.setattr(agent_loop, "_rss_bytes", lambda: next(rss) * 1024**2)

    def iteration(session, args, index):
        session.steps += 1

    code, report = audit(iteration, "--max-growth-mib", "2")
    assert code == 1
    assert report["failures"] == []
    assert report["growth_bytes_per_iteration"] == 3 * 1024**2


@pytest.mark.parametrize("condition", ["steady", "missing", "restarted"])
def test_audit_samples_only_the_private_daemon(audit, monkeypatch, condition):
    import subprocess

    from services.mcp import daemon_bridge

    connections, measured, stopped = [], [], []

    class Client:
        def connect(self, *, spawn):
            assert not spawn
            connections.append(self)
            if condition == "missing" and len(connections) == 2:
                raise OSError("daemon unavailable")
            # Even reusing a process id cannot join samples across engine restarts.
            changed = condition == "restarted" and len(connections) > 2
            self.server_info = {"daemon_pid": 42, "daemon_start_id": "new" if changed else "old"}

        def close(self):
            self.closed = True

    def process(pid):
        measured.append(pid)
        return SimpleNamespace(memory_info=lambda: SimpleNamespace(rss=1024**2))

    def iteration(session, args, index):
        session.steps += 1

    monkeypatch.setattr(daemon_bridge, "DaemonClient", Client)
    psutil = SimpleNamespace(Process=process, process_iter=lambda *_: ())
    monkeypatch.setitem(sys.modules, "psutil", psutil)
    monkeypatch.setattr(agent_loop, "time", SimpleNamespace(monotonic=lambda: 0, sleep=lambda _: None))
    monkeypatch.setattr(subprocess, "run", lambda cmd, **kwargs: stopped.append(cmd))
    code, report = audit(iteration, "--hostd", "private-hostd", "--max-growth-mib", "1")
    assert stopped == [["private-hostd", "--stop"]]
    if condition == "steady":
        assert code == 0
        assert report["growth_bytes_per_iteration"] == 0
        assert all(s["rss"] == 1024**2 for s in report["samples"])
    else:
        assert code == 1
        assert report["growth_bytes_per_iteration"] is None
        assert any(s["rss"] is None for s in report["samples"])
        assert report["failures"][0]["step"] == "hostd_sample"
    assert len(connections) == 4 and all(c.closed for c in connections)
    assert measured and set(measured) == {42}
