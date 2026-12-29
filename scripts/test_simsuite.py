"""Regression tests for benchmark selection, evidence and exit status."""
from __future__ import annotations

import hashlib
import json
import os
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

from benchmarks.simsuite import run_all


def _case(name="sample", **kwargs):
    return {"domain": "thermal", "case": name, "total_s": 0.01, "status": "ok", **kwargs}


@pytest.fixture
def run(monkeypatch, tmp_path):
    (tmp_path / "thermal_bench.py").touch()
    monkeypatch.setattr(run_all, "SUITE_DIR", tmp_path)
    monkeypatch.setattr(sys, "path", sys.path.copy())
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "1")
    budget = SimpleNamespace(mem_bytes=2**30, total_bytes=2**32, workers=1)
    guard = SimpleNamespace(install=lambda: budget, should_abort=lambda: False)
    monkeypatch.setitem(sys.modules, "resguard", guard)
    monkeypatch.setattr(run_all, "_provenance", lambda: {"core_bridge_sha256": None})

    def execute(cases, *options):
        def bench(quick):
            import os
            assert os.environ["CHUDWARE_ENGINE_DAEMON"] == "0"
            return cases

        monkeypatch.setattr(run_all, "_load", lambda path: SimpleNamespace(run=bench))
        monkeypatch.setattr(sys, "argv", ["run_all.py", "--out", str(tmp_path), *options])
        status = run_all.main()
        data = json.loads((tmp_path / "results.json").read_text(encoding="utf-8"))
        assert data["success"] is (status == 0)
        return data, (tmp_path / "REPORT.md").read_text(encoding="utf-8")

    return execute


@pytest.mark.parametrize("selection", ["thermal,typo", "typo", "", " , "])
def test_no_silent_partial_or_empty_selection(run, selection):
    with pytest.raises(SystemExit) as exc:
        run([_case()], "--only", selection)
    assert exc.value.code == 2


@pytest.mark.parametrize("bad", [
    {"metric": float("nan")}, {"ref": float("inf")}, {"total_s": None},
    {"quality": {"jacobian": float("-inf")}}, {"metric": True}, {"status": "passed"},
    {"solve_s": -1}, {"ref": 120}, {"domain": ""}, {"case": " "},
    {"metric": 2, "ref": 1, "rel_err": 0}, {"metric": 0, "ref": 0, "rel_err": 0},
])
def test_invalid_result_fails_without_losing_its_peers(run, bad):
    data, report = run([_case("first"), _case(**bad), _case("last")])
    assert not data["success"]
    assert list(data["module_errors"]) == ["thermal[1]"]
    assert [c["case"] for c in data["cases"]] == ["first", "last"]
    assert "Run failed" in report


def test_duplicate_case_and_empty_or_all_skipped_runs_fail(run):
    for cases in ([_case(), _case()], [], [_case(status="skip", detail="missing solver")]):
        data, _ = run(cases)
        assert not data["success"]
        assert data["module_errors"]


def test_only_explicitly_optional_skips_are_allowed(run):
    cases = [_case(), _case("optional", status="skip", detail="missing solver")]
    data, report = run(cases)
    assert data["success"]
    assert "missing solver" in report
    data, _ = run(cases, "--require-all")
    assert not data["success"]


def test_absolute_and_relative_errors_distinguish_missing_and_zero(run):
    data, report = run([_case("lossless", metric=0, ref=0, detail="0 µV"),
                        _case("signed", metric=0, ref=-2),
                        _case("missing", ref=3, status="fail", detail="not solved")])
    assert not data["success"]
    assert not data["module_errors"]
    assert data["cases"][0]["abs_err"] == 0
    assert data["cases"][0]["rel_err"] is None
    assert data["cases"][1]["rel_err"] == 1
    assert "| lossless | 0 | 0 | 0 | - |" in report
    assert "| missing | - | 3 | - | - |" in report
    assert "0 µV" in report and "not solved" in report


def test_provenance_hashes_loaded_engine_without_loading_one(monkeypatch, tmp_path):
    bridge = SimpleNamespace(_dll=None)
    monkeypatch.setitem(sys.modules, "services.mcp.core_bridge", bridge)
    monkeypatch.setenv("CHUDWARE_LIBCHUDWARE", str(tmp_path / "missing"))
    assert run_all._provenance()["core_bridge_sha256"] is None
    library = tmp_path / "engine"
    library.write_bytes(b"loaded build")
    bridge._dll = SimpleNamespace(_name=str(library))
    assert run_all._provenance()["core_bridge_sha256"] == hashlib.sha256(b"loaded build").hexdigest()


def test_the_engine_plans_below_the_guards_own_limit(monkeypatch):
    sys.path.insert(0, str(Path(run_all.__file__).parent))
    try:
        import resguard
    finally:
        sys.path.pop(0)
    budget = resguard.Budget(mem_bytes=8 * 2**30, soft_bytes=0, total_bytes=16 * 2**30, workers=1)
    for given, planned in ((None, 5.6), ("7", 5.6), ("2", 2.0)):  # a lower cap of the user stays
        if given is None:
            monkeypatch.delenv("CHUDWARE_MEM_CAP_GB", raising=False)
        else:
            monkeypatch.setenv("CHUDWARE_MEM_CAP_GB", given)
        resguard._apply_engine_cap(budget)
        assert float(os.environ["CHUDWARE_MEM_CAP_GB"]) == planned
