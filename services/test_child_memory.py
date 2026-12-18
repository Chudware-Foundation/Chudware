"""services/child_memory.py: the memory budget and OOM preference of heavy child tools."""
from __future__ import annotations

import subprocess
import sys

import pytest

from services import child_memory


def test_limit_is_the_smallest_known_bound(monkeypatch):
    monkeypatch.setenv(child_memory.LIMIT_ENV, str(3500 * 1024 * 1024))
    assert child_memory.memory_limit_bytes() <= 3500 * 1024 * 1024
    assert child_memory.memory_budget_bytes() == pytest.approx(
        child_memory.memory_limit_bytes() * child_memory.BUDGET_FRACTION, abs=1)


@pytest.mark.parametrize("text", ["max", "", "garbage", "0", str(1 << 62)])
def test_unbounded_or_unreadable_limits_are_ignored(text):
    assert child_memory._parse_limit(text) is None


def test_killed_for_memory_reads_sigkill_only():
    if sys.platform == "win32":
        assert child_memory.killed_for_memory(-9) is False
        return
    assert child_memory.killed_for_memory(-9) and child_memory.killed_for_memory(137)
    assert not child_memory.killed_for_memory(1) and not child_memory.killed_for_memory(None)


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="oom_score_adj is Linux")
def test_disposable_children_are_the_oom_killers_first_choice():
    argv = child_memory.disposable_argv(["/bin/cat", "/proc/self/oom_score_adj"])
    out = subprocess.run(argv, capture_output=True, text=True, check=True).stdout
    assert out.strip() == "1000"


def test_other_platforms_run_the_tool_unchanged(monkeypatch):
    monkeypatch.setattr(child_memory.sys, "platform", "win32")
    assert child_memory.disposable_argv(["tool", 1]) == ["tool", "1"]


def test_a_cgroup_limit_below_the_root_is_honoured(tmp_path, monkeypatch):
    """A systemd scope's MemoryMax sits below /sys/fs/cgroup, not at its root."""
    monkeypatch.delenv(child_memory.LIMIT_ENV, raising=False)
    (tmp_path / "memory.max").write_text("3774873600\n", encoding="ascii")
    (tmp_path / "memory.high").write_text("max\n", encoding="ascii")
    monkeypatch.setenv(child_memory.CGROUP_ROOT_ENV, str(tmp_path))
    assert child_memory.memory_limit_bytes() <= 3774873600
    (tmp_path / "memory.high").write_text(str(2 << 30), encoding="ascii")
    assert child_memory.memory_limit_bytes() <= 2 << 30
