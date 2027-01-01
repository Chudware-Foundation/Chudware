"""linux-gate.yml runs gate.sh in parts: together they must run every stage, once."""
from __future__ import annotations

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "scripts"))

import test_lite
import test_suites

GATE = (REPO / "scripts/gate.sh").read_text(encoding="utf-8")
WORKFLOW = (REPO / ".github/workflows/linux-gate.yml").read_text(encoding="utf-8")


def test_every_stage_runs_in_a_part():
    defined = re.findall(r"^(stage_\w+)\(\)", GATE, re.M)
    run = re.findall(r"^run_stage\s+\w+\s+(stage_\w+)$", GATE, re.M)
    assert len(run) > 10
    assert sorted(run) == sorted(defined)


def test_the_workflow_runs_every_part():
    parts = set(re.findall(r"^run_stage\s+(\w+)\s", GATE, re.M)) - {"every"}
    matrix = re.search(r"^\s+part: \[([^\]]+)\]$", WORKFLOW, re.M)
    assert matrix, "linux-gate.yml has no part matrix"
    assert {part.strip() for part in matrix.group(1).split(",")} == parts
    assert "CHUDWARE_GATE_PART: ${{ matrix.part }}" in WORKFLOW


def test_the_python_parts_build_every_program_their_tests_run():
    targets = re.search(r"python\|mcp\) targets=\(--target ([^)]+)\)", GATE)
    assert targets and set(targets.group(1).split()) == {
        *test_lite.RUNTIME_TARGETS, "test_config_secrets", "test_mfg_lane"}


def test_every_root_of_python_tests_is_swept_once():
    swept = re.search(r'^    \[ "\$half" -eq 1 \] \|\| dirs=\(([^)]+)\)$', GATE, re.M)
    assert swept, "gate.sh has no list of the units outside services/"
    roots = [unit.strip('"') for unit in swept.group(1).split()]
    # services/ is globbed, packaging is stage_linux_packages and web has a step in the workflow.
    assert sorted(roots) == sorted({*test_suites.PYTEST_ROOTS, "services/mcp"} - {"services", "packaging", "web"})
    assert re.search(r'"\$GATE_PY" -m pytest .*\bpackaging\b', GATE)
