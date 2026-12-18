"""Exercise memory audit failures without starting an interactive GUI."""
import json
from pathlib import Path
import subprocess
import sys

import pytest

from tools.memprof import gui_soak


@pytest.mark.parametrize(("status", "writes_report", "expected"), [
    (0, True, 0),
    (1, True, 1),   # the GUI crashed during shutdown after reporting success
    (0, False, 2),  # a previous report must not hide a missing one
])
def test_soak_requires_clean_exit_and_fresh_report(tmp_path, monkeypatch, status, writes_report, expected):
    root = tmp_path / "soak"
    previous = root / "out" / "report.json"
    previous.parent.mkdir(parents=True)
    previous.write_text('{"ok": true}', encoding="utf-8")

    def run(cmd, *, env, **kwargs):
        if writes_report:
            report = Path(env["CHUDWARE_MEMSOAK_OUT"]) / "report.json"
            report.write_text(json.dumps({"ok": True, "samples": []}), encoding="utf-8")
        return subprocess.CompletedProcess(cmd, status)

    monkeypatch.setattr(subprocess, "run", run)
    monkeypatch.setattr(sys, "argv", ["gui_soak", "--exe", "chudware.exe", "--root", str(root)])
    assert gui_soak.main() == expected
    assert previous.read_text(encoding="utf-8") == '{"ok": true}'


def test_missing_report_reads_only_log_tail(tmp_path, monkeypatch, capsys):
    def run(cmd, *, stdout, **kwargs):
        stdout.write(b"old output" + b"x" * 5000 + b"final error")
        return subprocess.CompletedProcess(cmd, 1)

    monkeypatch.setattr(subprocess, "run", run)
    monkeypatch.setattr(sys, "argv", ["gui_soak", "--exe", "chudware.exe", "--root", str(tmp_path)])
    assert gui_soak.main() == 2
    output = capsys.readouterr().out
    assert "old output" not in output
    assert "final error" in output
