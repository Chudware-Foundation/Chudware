from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import release_gates  # noqa: E402  (packaging/ is this test's import root)

SUCCESS = {"status": "completed", "conclusion": "success"}
FAILURE = {"status": "completed", "conclusion": "failure"}
CANCELLED = {"status": "completed", "conclusion": "cancelled"}
RUNNING = {"status": "in_progress", "conclusion": None}
QUEUED = {"status": "queued", "conclusion": None}


@pytest.mark.parametrize(("runs", "expected"), [
    ([], "none"),
    ([SUCCESS], "pass"),
    ([FAILURE, SUCCESS], "pass"),      # a re-run that passed outweighs an earlier failure
    ([RUNNING, FAILURE], "wait"),      # a newer run may still pass
    ([QUEUED], "wait"),
    ([FAILURE], "fail"),
    ([CANCELLED], "fail"),
])
def test_verdict(runs: list[dict], expected: str) -> None:
    assert release_gates.verdict(runs) == expected


def _serve(monkeypatch: pytest.MonkeyPatch, sequence: dict[str, list[list[dict]]]) -> None:
    def fake_runs(api: str, repo: str, workflow: str, sha: str, token: str) -> list[dict]:
        answers = sequence[workflow]
        return answers.pop(0) if len(answers) > 1 else answers[0]
    monkeypatch.setattr(release_gates, "_runs", fake_runs)
    monkeypatch.setattr(release_gates.time, "sleep", lambda _: None)


def test_waits_for_a_running_gate_then_passes(monkeypatch: pytest.MonkeyPatch) -> None:
    _serve(monkeypatch, {"linux-gate.yml": [[SUCCESS]], "windows-gate.yml": [[RUNNING], [RUNNING], [SUCCESS]]})
    assert release_gates.main(["--repo", "o/r", "--sha", "abc"]) == 0


def test_fails_when_a_gate_failed(monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]) -> None:
    _serve(monkeypatch, {"linux-gate.yml": [[FAILURE]], "windows-gate.yml": [[SUCCESS]]})
    assert release_gates.main(["--repo", "o/r", "--sha", "abc"]) == 1
    assert "::error::linux-gate.yml did not pass" in capsys.readouterr().out


def test_passes_with_a_warning_when_no_gate_ran(monkeypatch: pytest.MonkeyPatch,
                                                capsys: pytest.CaptureFixture[str]) -> None:
    _serve(monkeypatch, {"linux-gate.yml": [[]], "windows-gate.yml": [[]]})
    assert release_gates.main(["--repo", "o/r", "--sha", "abc"]) == 0
    assert capsys.readouterr().out.count("::warning::") == 2


def test_gives_up_on_a_gate_that_never_finishes(monkeypatch: pytest.MonkeyPatch) -> None:
    _serve(monkeypatch, {"linux-gate.yml": [[SUCCESS]], "windows-gate.yml": [[RUNNING]]})
    assert release_gates.main(["--repo", "o/r", "--sha", "abc", "--timeout-minutes", "0"]) == 1
