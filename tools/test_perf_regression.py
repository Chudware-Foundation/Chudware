"""Consumer-facing failure and baseline gates; live failure cases use the real engine."""
from __future__ import annotations

import copy
import json
import os
import subprocess
import sys
import zipfile
from pathlib import Path
from types import SimpleNamespace

import pytest

from tools import perf_regression as perf, profile_resources


def test_resource_environment_tracks_limits_without_unrelated_session_ids(monkeypatch):
    monkeypatch.setenv("CHUDWARE_FEA_THREADS", "4")
    monkeypatch.setenv("CHUDWARE_MEM_CAP_GB", "3")
    monkeypatch.setenv("CHAT_THREAD_ID", "unrelated")
    settings = perf._environment()["thread_env"]
    assert settings["CHUDWARE_FEA_THREADS"] == "4"
    assert settings["CHUDWARE_MEM_CAP_GB"] == "3"
    assert "CHAT_THREAD_ID" not in settings


def test_memory_sampling_finishes_on_rpc_failure(monkeypatch):
    monkeypatch.setattr(sys, "platform", "win32")
    initial = {"private_commit_bytes": 40, "rss_bytes": 20, "peak_rss_bytes": 990}
    readings = [initial]

    def counters():
        return readings.pop() if readings else {"private_commit_bytes": 65, "rss_bytes": 17}

    monkeypatch.setattr(perf, "_windows_memory", counters)
    with pytest.raises(RuntimeError, match="RPC failure"):
        with profile_resources._sample_memory() as result:
            raise RuntimeError("RPC failure")
    assert result["samples"] >= 1
    assert result["initial"] == {"private_commit_bytes": 40, "rss_bytes": 20}
    assert result["max_increase"] == {"private_commit_bytes": 25, "rss_bytes": 0}


@pytest.mark.skipif(sys.platform not in ("win32", "linux"), reason="native process counters")
def test_resource_snapshot_measures_this_process():
    counters = profile_resources.snapshot()
    assert counters["peak_rss_bytes"] >= counters["rss_bytes"] > 0
    if sys.platform == "win32":
        assert counters["private_commit_bytes"] > 0
        assert counters["peak_commit_bytes"] >= counters["private_commit_bytes"]
        assert counters["handles"] > 0
    else:
        assert counters["file_descriptors"] > 0
    peak = perf._peak_rss()
    assert peak["available"] and peak["unit"] == "bytes"
    assert peak["value"] >= counters["peak_rss_bytes"]


@pytest.mark.skipif(sys.platform not in ("win32", "linux"), reason="native mesh handoffs")
def test_resource_snapshot_only_counts_this_process_fallback_files(tmp_path, monkeypatch):
    monkeypatch.setattr(profile_resources.tempfile, "gettempdir", lambda: str(tmp_path))
    folder = tmp_path / "chudware_cpp_docs"
    folder.mkdir()
    (folder / f"p{os.getpid()}_part.aicm").write_bytes(b"mesh")
    (folder / f"p{os.getpid()}0_foreign.aicm").write_bytes(b"other")
    (folder / f"p{os.getpid()}_part.tmp").write_bytes(b"other")
    snapshot = profile_resources.snapshot()
    assert snapshot["fallback_files"] == 1
    assert snapshot["fallback_bytes"] == 4


@pytest.mark.skipif(sys.platform != "linux", reason="Linux private file fallback")
def test_resource_profile_counts_only_isolated_mesh_files(monkeypatch, tmp_path):
    monkeypatch.setenv("TMPDIR", str(tmp_path))
    monkeypatch.setenv("CHUDWARE_CELL_STATE", str(tmp_path))
    (tmp_path / "mesh").mkdir()
    (tmp_path / "mesh" / "unrelated.aicm").write_bytes(b"prior")
    with profile_resources._fixture_directory() as tmp:
        assert os.environ["TMPDIR"] == tmp
        assert os.environ["CHUDWARE_CELL_STATE"] == tmp
        folder = Path(tmp) / f"chudware_mesh_{os.geteuid()}"
        folder.mkdir()
        (folder / ("a" * 32 + ".aicm")).write_bytes(b"mesh")
        assert profile_resources.snapshot(tmp)["fallback_bytes"] == 4
        (Path(tmp) / "mesh").mkdir()
        (Path(tmp) / "mesh" / ("b" * 32 + ".aicm")).write_bytes(b"cell")
        assert profile_resources.snapshot(tmp)["fallback_bytes"] == 8
    assert os.environ["TMPDIR"] == str(tmp_path)
    assert os.environ["CHUDWARE_CELL_STATE"] == str(tmp_path)
    assert (tmp_path / "mesh" / "unrelated.aicm").read_bytes() == b"prior"
    assert not folder.exists()


@pytest.mark.parametrize("spacing", [-1, float("nan"), float("inf")])
def test_resource_profile_refuses_invalid_spacing(spacing):
    with pytest.raises(ValueError, match="spacing"):
        profile_resources.run(1, 2, spacing)
    with pytest.raises(ValueError, match="spacing"):
        profile_resources.run_fresh_walls(spacing)


def test_wall_comparison_excludes_publication_name_but_checks_sampling(monkeypatch, tmp_path):
    reports = []

    def measure(method, params):
        assert method == "eval_thickness"
        assert params["doc_id"] == "plate" and params["resolution"] == 0
        reports.append(params["min_wall_mm"])
        return {"aicm_path": f"plot-{len(reports)}",
                "measurement_basis": {"n_vertices": 4 if len(reports) < 4 else 8}}

    monkeypatch.setattr(perf, "_rpc", measure)
    monkeypatch.setattr(profile_resources, "read_handoff", lambda name: name.encode())
    pair = profile_resources._wall_pair("plate", 0, tmp_path)
    assert reports == [2, 3]
    first, second = pair["first_thickness"], pair["repeat_thickness"]
    assert first["report_sha256"] == second["report_sha256"]
    assert first["mesh_sha256"] != second["mesh_sha256"]
    with pytest.raises(perf.MeasurementError, match="changed wall sampling"):
        profile_resources._wall_pair("plate", 0, tmp_path)


def test_unavailable_windows_counter_is_not_reported_as_zero(monkeypatch):
    def unavailable():
        raise OSError("counter unavailable")

    monkeypatch.setattr(sys, "platform", "win32")
    monkeypatch.setattr(perf, "_windows_memory", unavailable)
    peak = perf._peak_rss()
    assert not peak["available"] and peak["reason"] == "counter unavailable"


@pytest.mark.parametrize("cycles,reads", [(0, 2), (2, 1)])
def test_resource_profile_requires_a_repeated_measurement(cycles, reads):
    with pytest.raises(ValueError):
        profile_resources.run(cycles, reads)


def test_import_does_not_change_engine_discovery():
    code = """
import os
keys = ('CHUDWARE_ENGINE_DAEMON', 'CHUDWARE_HOSTD_SOCKET', 'CHUDWARE_HOSTD_PIPE')
before = {key: os.environ.get(key) for key in keys}
from tools import perf_regression, profile_modeling
assert {key: os.environ.get(key) for key in keys} == before
"""
    subprocess.run([sys.executable, "-c", code], cwd=perf._HERE.parent, check=True)


def test_failed_command_restores_caller_engine_discovery(monkeypatch, tmp_path):
    values = {"CHUDWARE_ENGINE_DAEMON": "1",
              "CHUDWARE_HOSTD_SOCKET": str(tmp_path / "caller.sock"),
              "CHUDWARE_HOSTD_PIPE": r"\\.\pipe\caller"}
    for key, value in values.items():
        monkeypatch.setenv(key, value)
    assert perf.main(["perf_regression.py", "--iters", "0"]) == 3
    assert {key: os.environ.get(key) for key in values} == values


def _record(name="box", samples=(10.0, 11.0, 12.0)):
    metric = perf._stats([{"wall_ms": value, "cpu_ms": value} for value in samples])
    metric.update(perf._workload_contract(name))
    return {"schema_version": perf.SCHEMA_VERSION, "status": "ok", "failures": [],
            "environment": {"machine": "test-machine", "thread_env": {}},
            "engine": {"abi": "1", "sha256": "before"}, "metrics": {name: metric}}


def test_compatible_baseline_compares_changed_engine_and_detects_regression():
    baseline = _record()
    current = _record(samples=(20.0, 21.0, 22.0))
    current["engine"]["sha256"] = "after"
    regressions, rows = perf.compare(current, baseline, 0.25)
    assert len(regressions) == 1
    assert rows[0][-1] == "REGRESSION"
    assert perf.compare(baseline, baseline, 0.25)[0] == []


@pytest.mark.parametrize("damage", ["empty", "legacy", "missing_metric", "failed", "samples",
                                    "nonfinite", "timing", "signature", "environment", "abi"])
def test_incompatible_baselines_cannot_pass(damage):
    current = _record()
    baseline = copy.deepcopy(current)
    if damage == "empty":
        baseline["metrics"] = {}
    elif damage == "legacy":
        baseline.pop("schema_version")
    elif damage == "missing_metric":
        baseline["metrics"]["other"] = baseline["metrics"].pop("box")
    elif damage == "failed":
        baseline["metrics"]["box"]["status"] = "failed"
    elif damage == "samples":
        baseline["metrics"]["box"]["samples"] = []
    elif damage == "nonfinite":
        baseline["metrics"]["box"]["median_ms"] = float("nan")
    elif damage == "timing":
        baseline["metrics"]["box"]["timing"] = "doc_new+doc_apply_ops+doc_close"
    elif damage == "signature":
        baseline["metrics"]["box"]["signature"] = "different-workload"
    elif damage == "environment":
        baseline["environment"]["thread_env"]["OMP_NUM_THREADS"] = "8"
    elif damage == "abi":
        baseline["engine"]["abi"] = "different-ABI"
    with pytest.raises(perf.BaselineError):
        perf.compare(current, baseline, 0.25)


def test_open_cold_is_not_a_warm_open_baseline():
    current = _record("open_warm")
    baseline = copy.deepcopy(current)
    baseline["metrics"]["open_cold"] = baseline["metrics"].pop("open_warm")
    with pytest.raises(perf.BaselineError):
        perf.compare(current, baseline, 0.25)


@pytest.mark.parametrize("threshold", [float("nan"), float("inf"), -0.1])
def test_invalid_threshold_cannot_pass(threshold):
    with pytest.raises(perf.BaselineError):
        perf.compare(_record(), _record(), threshold)


def test_report_cannot_overwrite_baseline_on_argument_failure(tmp_path):
    baseline = tmp_path / "baseline.json"
    baseline.write_text("preserve this baseline", encoding="utf-8")
    code = perf.main(["perf_regression.py", "--baseline", str(baseline), "--json", str(baseline)])
    assert code == 3
    assert baseline.read_text(encoding="utf-8") == "preserve this baseline"


@pytest.mark.parametrize("arguments", [["--iters", "0"], ["--threshold", "nan"],
                                       ["--threshold", "inf"], ["--threshold", "-1"],
                                       ["--workload", "open_cold"]])
def test_invalid_measurement_request_returns_three_and_records_failure(tmp_path, arguments):
    report = tmp_path / "failed.json"
    assert perf.main(["perf_regression.py", "--json", str(report), *arguments]) == 3
    record = json.loads(report.read_text(encoding="utf-8"))
    assert record["status"] == "failed"
    assert record["failures"]


@pytest.mark.parametrize("abi", ["missing_export", None, b""])
def test_missing_native_abi_metadata_is_rejected(monkeypatch, abi):
    dll = SimpleNamespace(_name=perf.__file__)
    if abi != "missing_export":
        def abi_fn():
            return abi
        dll.chudware_abi_version = abi_fn
    monkeypatch.setattr(perf.cb, "_load", lambda: dll)
    with pytest.raises(perf.MeasurementError):
        perf._engine_metadata()


@pytest.fixture
def engine():
    with perf._private_engine():
        try:
            perf.cb._load()
        except Exception as exc:
            pytest.skip(f"in-process engine unavailable: {exc}")
        yield perf.cb


@pytest.mark.parametrize("count", [2, 1025])
def test_invalid_checkpoint_profile_size(count):
    with pytest.raises(ValueError, match="bodies"):
        profile_resources.run_history(count)


def test_checkpoint_profile_restores_and_reuses_the_history(engine):
    before = engine.call("doc_list", {})["docs"]
    result = profile_resources.run_history(8)
    assert result["checkpoints"]["checkpoints_written"] == 8
    assert result["phases"]["repeat_save"]["wall_ms"] > 0
    assert result["phases"]["tail"]["features_executed"] == 1
    assert result["phases"]["middle"]["features_executed"] == 1
    assert engine.call("doc_list", {})["docs"] == before


@pytest.mark.parametrize("count", [-1, 0, 33])
def test_resource_profiler_validates_the_live_copy_count(count):
    with pytest.raises(ValueError):
        profile_resources.run_live_copies(count)


def test_resource_profiler_keeps_revisions_readable_until_close(engine):
    before = engine.call("doc_list", {})["docs"]
    result = profile_resources.run_live_copies(2)
    assert result["datum"]["revisions"] == 8
    assert result["datum"]["distinct_meshes"] == 1
    assert result["datum"]["publications"] == 1
    assert result["appearance"]["distinct_meshes"] == 7
    for name in ("datum", "appearance"):
        closed = result[name]["closed"]
        for counter in ("fallback_files", "shm_objects"):
            if counter in result["initial_closed"]:
                assert closed[counter] == result["initial_closed"][counter]
    assert engine.call("doc_list", {})["docs"] == before


@pytest.mark.parametrize("count", [1, 33])
def test_assembly_profile_validates_count(count):
    with pytest.raises(ValueError, match="instances"):
        profile_resources.run_assembly(count)


def test_flow_profile_rejects_unfinished_solves_and_closes_the_part(engine, monkeypatch):
    before = engine.call("doc_list", {})["docs"]
    rpc = perf._rpc

    def short_solve(method, params):
        if method == "sim_run_pipe_flow":
            params = {**params, "cells_across": 8, "max_steps": params["max_steps"] or 25}
        return rpc(method, params)

    monkeypatch.setattr(perf, "_rpc", short_solve)
    with pytest.raises(perf.MeasurementError, match="incomplete laminar pipe solve"):
        profile_resources.run_pipe_flow()
    assert engine.call("doc_list", {})["docs"] == before


def test_assembly_profile_reopens_the_moved_display_and_releases_packets(engine):
    before = engine.call("doc_list", {})["docs"]
    result = profile_resources.run_assembly(2)
    phases = result["phases"]
    assert phases["build"]["mesh_sha256"] == phases["doc_solve_mates_3"]["mesh_sha256"]
    assert phases["build"]["mesh_sha256"] != phases["edit_5"]["mesh_sha256"]
    assert phases["edit_5"]["mesh_sha256"] == phases["reopen"]["mesh_sha256"]
    assert phases["restore"]["cache_hit"]
    assert phases["restore"]["mesh_sha256"] == phases["edit_5"]["mesh_sha256"]
    assert phases["move_after_open"]["mesh_sha256"] != phases["restore"]["mesh_sha256"]
    for key in ("closed", "final_closed"):
        for counter in ("fallback_files", "shm_objects"):
            if counter in result["initial_closed"]:
                assert result[key][counter] == result["initial_closed"][counter]
    assert engine.call("doc_list", {})["docs"] == before


def test_catalog_profile_checks_results_in_isolated_libraries(engine, monkeypatch, tmp_path):
    for key in ("APPDATA", "XDG_CONFIG_HOME", "HOME", "KICAD10_TEMPLATE_DIR"):
        monkeypatch.setenv(key, str(tmp_path))
    (tmp_path / "sym-lib-table").write_text(
        '(sym_lib_table (lib (name Bench) (uri "Bench.kicad_sym")))', encoding="utf-8")
    (tmp_path / "fp-lib-table").write_text(
        '(fp_lib_table (lib (name Bench) (uri "Bench.pretty")))', encoding="utf-8")
    (tmp_path / "Bench.kicad_sym").write_text(
        '(kicad_symbol_lib (symbol "Resistor" (property "Description" "resistor")))',
        encoding="utf-8")
    (tmp_path / "Bench.pretty").mkdir()
    (tmp_path / "Bench.pretty" / "R_0603_1608Metric.kicad_mod").write_text(
        '(footprint "R_0603_1608Metric" (pad "1" smd rect))', encoding="utf-8")
    result = profile_resources.run_kicad_catalog()
    assert result["libraries"] == {"symbol": 1, "footprint": 1}
    phases = result["phases"]
    for kind in ("symbols", "footprints"):
        first = phases[f"{kind}.first"]
        assert first["sha256"] == phases[f"{kind}.repeat3"]["sha256"]
        assert phases[f"{kind}.all"]["count"] > first["count"] > 0
        assert first["wall_ms"] > 0 and first["cpu_ms"] >= 0
    assert phases["resolve.first"]["sha256"] == phases["resolve.repeat"]["sha256"]
    assert str(tmp_path) not in json.dumps(result["phases"])


def test_catalog_profile_detects_inconsistent_results(monkeypatch):
    monkeypatch.setattr(perf, "_engine_metadata", lambda: {})
    calls = iter([{"symbol": ["A"], "footprint": ["A"]},
                  {"symbols": ["R"], "count": 1}, {"symbols": ["C"], "count": 1}])
    monkeypatch.setattr(perf, "_rpc", lambda *args: next(calls))
    with pytest.raises(perf.MeasurementError, match="changed between reads"):
        profile_resources.run_kicad_catalog()


def test_metadata_ping_failure_is_not_silenced(engine, monkeypatch):
    call = engine.call

    def fail_ping(method, params):
        return {"ok": False, "error": "metadata unavailable"} if method == "ping" else call(method, params)

    monkeypatch.setattr(engine, "call", fail_ping)
    with pytest.raises(perf.MeasurementError):
        perf._engine_metadata()


def _invalid_fillet_workload():
    # A real edge plus an impossible circular edge on a box: the complete
    # selection must fail, rather than silently blending the valid subset.
    fillet = perf._fillet(2)
    fillet["feature"]["refs"]["edges"] = [
        {"of": "edge", "parallel": "z"},
        {"of": "edge", "surf": "circle"},
    ]
    return [perf._box("Block", 80, 60, 40), fillet]


@pytest.mark.parametrize("warmup,phase", [(0, "sample"), (1, "warmup")])
def test_invalid_fillet_never_produces_a_timing_and_closes_its_document(engine, warmup, phase):
    before = engine.call("doc_list", {})["docs"]
    ops = _invalid_fillet_workload()
    with pytest.raises(perf.MeasurementError) as caught:
        perf._time_build(ops, iters=1, warmup=warmup)
    assert caught.value.detail["phase"] == phase
    assert caught.value.detail["completed_samples"] == []
    assert engine.call("doc_list", {})["docs"] == before


def test_failed_sample_after_successful_warmup_has_no_measurement(engine):
    before = engine.call("doc_list", {})["docs"]
    workloads = iter(([perf._box("Block", 80, 60, 40)], _invalid_fillet_workload()))
    with pytest.raises(perf.MeasurementError) as caught:
        perf._time_iterations(lambda: perf._build_once(next(workloads)), iters=1, warmup=1)
    assert caught.value.detail["phase"] == "sample"
    assert caught.value.detail["completed_samples"] == []
    assert len(caught.value.detail["completed_warmups"]) == 1
    assert engine.call("doc_list", {})["docs"] == before


def test_open_workload_is_a_real_warm_cache_measurement(engine):
    before = engine.call("doc_list", {})["docs"]
    metric = perf._time_open(iters=1, warmup=1)
    assert metric["status"] == "ok"
    assert metric["n"] == 1
    for sample in metric["warmups"] + metric["samples"]:
        assert sample["cache"]["cache_hit"] is True
        assert sample["cache"]["warm"] is True
        assert sample["cache"]["features_executed"] == 0
    assert engine.call("doc_list", {})["docs"] == before


def test_lost_persisted_cache_cannot_be_a_warm_benchmark(engine, monkeypatch):
    before = engine.call("doc_list", {})["docs"]
    original = perf._rpc
    observed = []

    def lose_cache(method, params):
        response = original(method, params)
        if method == "doc_save":
            path = Path(params["path"])
            with zipfile.ZipFile(path) as source:
                members = [(info, source.read(info)) for info in source.infolist()
                           if not info.filename.startswith("cache.")]
            replacement = path.with_suffix(".cold")
            with zipfile.ZipFile(replacement, "w") as target:
                for info, data in members:
                    target.writestr(info, data)
            os.replace(replacement, path)
        elif method == "doc_open":
            observed.append(response)
        return response

    monkeypatch.setattr(perf, "_rpc", lose_cache)
    with pytest.raises(perf.MeasurementError) as caught:
        perf._time_open(iters=1, warmup=1)
    assert observed and observed[0]["cache_hit"] is False
    assert caught.value.detail["phase"] == "warmup"
    assert caught.value.detail["completed_samples"] == []
    assert caught.value.detail["completed_warmups"] == []
    assert engine.call("doc_list", {})["docs"] == before


@pytest.mark.parametrize("existing_baseline", [False, True])
def test_failed_measurements_are_reported_and_cannot_update_baseline(
        engine, monkeypatch, tmp_path, existing_baseline):
    monkeypatch.setitem(perf.WORKLOADS, "fillet", _invalid_fillet_workload())
    baseline, report = tmp_path / "baseline.json", tmp_path / "failed.json"
    previous = b'{"sentinel":"do not overwrite"}\n'
    if existing_baseline:
        baseline.write_bytes(previous)
    before = engine.call("doc_list", {})["docs"]
    code = perf.main(["perf_regression.py", "--iters", "1", "--workload", "fillet",
                      "--update", "--baseline", str(baseline), "--json", str(report)])
    assert code == 3
    if existing_baseline:
        assert baseline.read_bytes() == previous
    else:
        assert not baseline.exists()
    record = json.loads(report.read_text(encoding="utf-8"))
    assert record["status"] == "failed"
    assert record["engine"]["abi"] == engine._load().chudware_abi_version().decode("utf-8")
    assert record["metrics"]["fillet"]["status"] == "failed"
    assert "median_ms" not in record["metrics"]["fillet"]
    assert record["metrics"]["fillet"]["detail"]["phase"] == "warmup"
    assert record["metrics"]["fillet"]["detail"]["completed_samples"] == []
    assert record["diagnostics"]["per_feature_ms_fillet"]["status"] == "failed"
    contention = record["diagnostics"]["contention_burst"]
    assert contention.get("available") is False or contention["status"] == "failed"
    assert record["failures"]
    assert record["comparison"]["status"] == "not_run"
    assert engine.call("doc_list", {})["docs"] == before
