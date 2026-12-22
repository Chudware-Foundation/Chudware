"""linux-gate.yml runs gate.sh in parts: together they must run every stage, once."""
from __future__ import annotations

import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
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
