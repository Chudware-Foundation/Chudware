"""finalize_release.py accepts only native test results that really passed, with their exact bytes."""
from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path

import pytest

_SPEC = importlib.util.spec_from_file_location("finalize_release", Path(__file__).with_name("finalize_release.py"))
assert _SPEC and _SPEC.loader
finalize = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(finalize)


def _retained_results(root: Path) -> Path:
    root.mkdir()
    records = []
    for suite in ("core", "host"):
        junit = root / f"{suite}-junit.xml"
        junit.write_bytes(
            f'<testsuite name="{suite}" tests="1" failures="0" errors="0" skipped="0" disabled="0">'
            f'<testcase name="{suite}-fixture" status="run"/></testsuite>'.encode("ascii")
        )
        log = root / f"{suite}-ctest.log"
        log.write_bytes(b"disposable unit fixture log\n")
        records.append({
            "command": f"ctest {suite}",
            "argv": ["ctest", "--test-dir", f"build/{suite}", "--timeout", "900",
                     "--no-tests=error", "--output-on-failure", "--output-junit", str(junit)],
            "exit_code": 0, "tests": 1, "failures": 0, "errors": 0, "skipped": 0, "passed": True,
            "junit": junit.name, "log": log.name,
            "junit_sha256": hashlib.sha256(junit.read_bytes()).hexdigest(),
            "log_sha256": hashlib.sha256(log.read_bytes()).hexdigest(),
        })
    path = root / "test-results.json"
    path.write_bytes(finalize.canonical_json_bytes({
        "schema": "chudware-ctest-results-v1", "passed": True, "commands": records,
    }))
    return path


def test_passed_results_are_returned_with_their_files(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    commands, retained = finalize.validated_test_results(results)
    assert commands == ["ctest core", "ctest host"]
    assert retained == {path.name: path.read_bytes() for path in results.parent.iterdir()}


def test_missing_retained_test_results_rejected(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    results.unlink()
    with pytest.raises(OSError):
        finalize.validated_test_results(results)


def test_failed_document_rejected(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    document["passed"] = False
    results.write_bytes(finalize.canonical_json_bytes(document))
    with pytest.raises(ValueError, match="passed native suites"):
        finalize.validated_test_results(results)


@pytest.mark.parametrize(("field", "value"), [
    ("exit_code", 9), ("passed", False), ("tests", 0), ("tests", True),
    ("failures", 1), ("errors", 1), ("skipped", 1), ("tests", None),
    ("junit", "../core-junit.xml"), ("log", "/tmp/core-ctest.log"),
    ("junit_sha256", "0" * 64), ("log_sha256", "0" * 64),
    ("command", "pytest focused"),
])
def test_invalid_retained_suite_rejected(tmp_path, field, value):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    document["commands"][0][field] = value
    results.write_bytes(finalize.canonical_json_bytes(document))
    with pytest.raises(ValueError):
        finalize.validated_test_results(results)


@pytest.mark.parametrize("replacement", [
    [], ["ctest", "--show-only"],
    ["ctest", "--test-dir", "core", "--timeout", "900", "--no-tests=error",
     "--output-on-failure", "--output-junit", "host-junit.xml"],
    ["echo", "--test-dir", "core", "--timeout", "900", "--no-tests=error",
     "--output-on-failure", "--output-junit", "core-junit.xml"],
    ["ctest", "--test-dir", "core", "--timeout", "0", "--no-tests=error",
     "--output-on-failure", "--output-junit", "core-junit.xml"],
])
def test_nonexecuting_or_wrong_suite_argv_rejected(tmp_path, replacement):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    document["commands"][0]["argv"] = replacement
    results.write_bytes(finalize.canonical_json_bytes(document))
    with pytest.raises(ValueError, match="native"):
        finalize.validated_test_results(results)


@pytest.mark.parametrize("mode", ["missing-host", "duplicate-core", "extra-suite", "counts"])
def test_required_suites_and_xml_counts_are_recomputed(tmp_path, mode):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    if mode == "missing-host":
        document["commands"].pop()
    elif mode == "duplicate-core":
        document["commands"][1] = dict(document["commands"][0])
    elif mode == "extra-suite":
        document["commands"].append(dict(document["commands"][0]))
    else:
        document["commands"][0]["tests"] = 8
    results.write_bytes(finalize.canonical_json_bytes(document))
    with pytest.raises(ValueError):
        finalize.validated_test_results(results)


@pytest.mark.parametrize("raw", [
    b"not XML",
    b'<testsuite tests="1" failures="0" errors="0" skipped="0" disabled="0"><testcase name="failure"><failure/></testcase></testsuite>',
    b'<testsuite tests="0" failures="0" errors="0" skipped="0" disabled="0"/>',
])
def test_malformed_failed_or_empty_xml_rejected(tmp_path, raw):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    junit = results.parent / "core-junit.xml"
    junit.write_bytes(raw)
    document["commands"][0]["junit_sha256"] = hashlib.sha256(raw).hexdigest()
    results.write_bytes(finalize.canonical_json_bytes(document))
    with pytest.raises(ValueError):
        finalize.validated_test_results(results)


def test_noncanonical_results_rejected(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    document = json.loads(results.read_bytes())
    results.write_text(json.dumps(document, indent=2))
    with pytest.raises(ValueError, match="canonical"):
        finalize.validated_test_results(results)


def test_replaced_junit_and_log_bytes_rejected(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    for filename in ("core-junit.xml", "core-ctest.log"):
        source = results.parent / filename
        original = source.read_bytes()
        source.write_bytes(b"replaced")
        with pytest.raises(ValueError, match="bytes were replaced"):
            finalize.validated_test_results(results)
        source.write_bytes(original)


def test_retained_files_cannot_escape_through_symlinks(tmp_path):
    results = _retained_results(tmp_path / "test-results")
    source = results.parent / "core-junit.xml"
    outside = tmp_path / "outside.xml"
    outside.write_bytes(source.read_bytes())
    source.unlink()
    try:
        source.symlink_to(outside)
    except OSError:
        pytest.skip("fixture symlinks unavailable on this host")
    with pytest.raises(ValueError, match="unsafe junit path"):
        finalize.validated_test_results(results)
