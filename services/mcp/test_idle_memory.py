"""The server gives memory back between calls, and never during one."""
from __future__ import annotations

import threading
import time

import pytest

from services.mcp import cad_common as cc
from services.mcp import idle_memory


def _until(condition, timeout_s=10.0):
    deadline = time.monotonic() + timeout_s
    while not condition():
        assert time.monotonic() < deadline
        time.sleep(0.005)


def test_steps_run_once_after_each_quiet_spell_and_not_during_a_call():
    ran = []
    timer = idle_memory.QuietTimer(((0.05, lambda: ran.append("trim")),
                                    (0.3, lambda: ran.append("drop"))))
    timer.start()
    time.sleep(0.1)
    assert ran == []  # nothing was called yet, so there is nothing to give back

    with timer.call():
        with timer.call():
            pass
        time.sleep(0.4)
        assert ran == []  # one call still runs
    _until(lambda: ran == ["trim", "drop"])
    time.sleep(0.4)
    assert ran == ["trim", "drop"]

    with timer.call():
        pass
    _until(lambda: len(ran) == 3)
    with timer.call():  # the second step waits for its own two quiet minutes
        time.sleep(0.4)
    assert ran == ["trim", "drop", "trim"]
    _until(lambda: ran == ["trim", "drop", "trim", "trim", "drop"])


def test_a_failing_step_or_call_does_not_end_the_timer():
    ran = []

    def fail():
        ran.append("fail")
        raise OSError("no such function")

    timer = idle_memory.QuietTimer(((0.01, fail), (0.02, lambda: ran.append("next"))))
    timer.start()
    for n in (1, 2):
        with pytest.raises(ValueError), timer.call():
            raise ValueError("the tool failed")
        _until(lambda: ran == ["fail", "next"] * n)


def test_dropping_geometry_empties_the_caches(monkeypatch):
    names = ("_MESH_CACHE", "_TOPO_CACHE", "_FACE_CLOUD_CACHE")
    for name in names:
        monkeypatch.setattr(cc, name, {"doc": ("token", {})})
    idle_memory.drop_geometry()
    assert [getattr(cc, name) for name in names] == [{}, {}, {}]


def test_tools_of_the_server_count_as_calls(monkeypatch):
    """A tool that runs on a worker thread holds the timer until it is done."""
    import anyio
    from mcp.server.fastmcp import FastMCP

    from services.mcp import server as srv

    inside, seen = threading.Event(), []
    monkeypatch.setattr(idle_memory, "TRIM_AFTER_S", 0.05)
    monkeypatch.setattr(idle_memory, "return_free_pages", lambda: seen.append(inside.is_set()))
    mcp = FastMCP("t")

    @mcp.tool()
    def slow() -> str:
        inside.set()
        time.sleep(0.3)
        inside.clear()
        return "done"

    srv._install_threaded_dispatch(mcp)
    anyio.run(mcp.call_tool, "slow", {})
    _until(lambda: seen)
    assert seen == [False]
