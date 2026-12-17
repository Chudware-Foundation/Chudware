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
