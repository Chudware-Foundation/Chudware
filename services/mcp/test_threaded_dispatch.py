"""stdio server dispatch: sync tools run off the event loop, one at a time.

HERC rover audit (2026-11-13): FastMCP ran every sync tool inline on the event loop, so a
long call stalled the session, the client's cancel for a timed-out call could not be
processed and Claude Code dropped the server ("Connection closed").
"""
from __future__ import annotations

import sys
import threading
import time

import anyio
import pytest
from mcp.server.fastmcp import FastMCP

from services.mcp import server as srv


def _server():
    mcp = FastMCP("dispatch-test")
    ran: list[str] = []
    release = threading.Event()

    @mcp.tool()
    def slow() -> str:
        release.wait(10)
        ran.append("slow")
        return "slow"

    @mcp.tool()
    def mutate() -> str:
        ran.append("mutate")
        return "mutate"

    @mcp.tool()
    def get_job() -> str:  # ungated: polling must not wait behind a running body
        ran.append("get_job")
        return "job"

    srv._install_threaded_dispatch(mcp)
    return mcp, ran, release


def test_sync_tools_leave_the_event_loop_free():
    mcp, ran, release = _server()
    ticks = []

    async def main():
        async with anyio.create_task_group() as tg:
            tg.start_soon(mcp.call_tool, "slow", {})

            async def heartbeat():
                for _ in range(5):
                    ticks.append(time.monotonic())
                    await anyio.sleep(0.02)
            await heartbeat()
            assert await mcp.call_tool("get_job", {}) is not None
            release.set()

    anyio.run(main)
    assert len(ticks) == 5, "the loop must keep running while a sync tool works"
    assert ran.index("get_job") < ran.index("slow"), "get_job is not gated behind slow"


def test_read_tools_run_beside_a_running_mutation():
    mcp, ran, release = _server()

    @mcp.tool()
    def list_parts() -> str:  # read-class: must not queue behind a long rebuild
        ran.append("list_parts")
        return "parts"

    @mcp.tool()
    def cad_guide() -> str:
        ran.append("cad_guide")
        return "guide"

    mcp._tool_manager._chudware_threaded = False
    srv._install_threaded_dispatch(mcp)

    async def main():
        async with anyio.create_task_group() as tg:
            tg.start_soon(mcp.call_tool, "slow", {})
            await anyio.sleep(0.05)
            with anyio.fail_after(2):
                await mcp.call_tool("list_parts", {})
                await mcp.call_tool("cad_guide", {})
            release.set()

    anyio.run(main)
    assert ran == ["list_parts", "cad_guide", "slow"]
    assert srv._tool_is_gated("add_features") and srv._tool_is_gated("save_part")
    assert not srv._tool_is_gated("check_interference")


def test_mutations_serialize_per_document_not_globally():
    mcp = FastMCP("doc-gate-test")
    ran: list[str] = []
    release = threading.Event()

    @mcp.tool()
    def add_features(doc_id: str, tag: str) -> str:
        if tag == "first":
            release.wait(10)
        ran.append(tag)
        return tag

    srv._install_threaded_dispatch(mcp)

    async def main():
        async with anyio.create_task_group() as tg:
            tg.start_soon(mcp.call_tool, "add_features", {"doc_id": "doc-a", "tag": "first"})
            await anyio.sleep(0.05)
            tg.start_soon(mcp.call_tool, "add_features", {"doc_id": "doc-a", "tag": "same-doc"})
            with anyio.fail_after(2):  # another document is not held up by doc-a
                await mcp.call_tool("add_features", {"doc_id": "doc-b", "tag": "other-doc"})
            release.set()

    anyio.run(main)
    assert ran == ["other-doc", "first", "same-doc"]


def test_a_call_cancelled_while_queued_never_runs():
    mcp, ran, release = _server()

    async def main():
        async with anyio.create_task_group() as tg:
            tg.start_soon(mcp.call_tool, "slow", {})
            await anyio.sleep(0.05)
            with anyio.move_on_after(0.1):
                await mcp.call_tool("mutate", {})  # queued behind slow, then cancelled
            release.set()
        await anyio.sleep(0.2)

    anyio.run(main)
    assert ran == ["slow"], "a timed-out queued mutation must not land later"


def test_client_call_budget_follows_mcp_tool_timeout(monkeypatch):
    monkeypatch.delenv("MCP_TOOL_TIMEOUT", raising=False)
    assert srv._client_call_budget_s() == 50.0
    monkeypatch.setenv("MCP_TOOL_TIMEOUT", "300000")
    assert srv._client_call_budget_s() == 290.0


def test_wait_job_budget_reader(monkeypatch):
    from services.mcp.cad_doc_tools import _mcp_call_budget_s

    monkeypatch.delenv("CHUDWARE_MCP_CALL_BUDGET_S", raising=False)
    assert _mcp_call_budget_s() is None
    monkeypatch.setenv("CHUDWARE_MCP_CALL_BUDGET_S", "50")
    assert _mcp_call_budget_s() == 50.0


@pytest.mark.skipif(__import__("sys").platform != "win32", reason="Windows candidate order")
def test_windows_spawns_the_staged_hostd_the_gui_uses():
    from services.mcp import daemon_bridge

    names = [str(p).replace("\\", "/") for p in daemon_bridge._hostd_candidates()]
    staged = next(i for i, p in enumerate(names) if p.endswith("dist/Chudware/chudware-hostd.exe"))
    legacy = next(i for i, p in enumerate(names) if "/host/build-win/" in p)
    assert staged < legacy


def test_project_dir_defaults_to_a_project_cwd(monkeypatch, tmp_path):
    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")  # record the prior value so teardown restores it
        monkeypatch.delenv(k)
    project = tmp_path / "HERC-Rover"
    project.mkdir()
    monkeypatch.chdir(project)
    srv._default_project_dir_from_cwd()
    import os
    assert os.environ["CHUDWARE_PROJECT_DIR"] == str(project.resolve())
    assert os.environ["CHUDWARE_PROJECT_SAVE_DIR"] == str(project.resolve())


def test_project_dir_never_adopts_the_checkout_or_an_explicit_setting(monkeypatch, tmp_path):
    import os
    from services.mcp import core_bridge as cb

    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")  # record the prior value so teardown restores it
        monkeypatch.delenv(k)
    monkeypatch.chdir(cb._repo_root())
    srv._default_project_dir_from_cwd()
    assert not any(os.environ.get(k) for k in srv._PROJECT_ROOT_VARS)

    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(tmp_path))
    monkeypatch.chdir(tmp_path)
    srv._default_project_dir_from_cwd()
    assert "CHUDWARE_PROJECT_DIR" not in os.environ


def test_project_dir_from_roots_skips_the_checkout(monkeypatch, tmp_path):
    """A client that lists the Chudware checkout as a root does not get it as its project:
    new parts were autosaved into the checkout's git tree (#388, #389)."""
    import asyncio
    import os
    from types import SimpleNamespace

    from services.mcp import core_bridge as cb

    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")  # record the prior value so teardown restores it
        monkeypatch.delenv(k)
    project = tmp_path / "anthrohand"
    project.mkdir()
    roots = [SimpleNamespace(uri=cb._repo_root().resolve().as_uri()),
             SimpleNamespace(uri=(cb._repo_root().resolve() / "services").as_uri()),
             SimpleNamespace(uri=project.as_uri())]

    async def list_roots():
        return SimpleNamespace(roots=roots)

    session = SimpleNamespace(
        client_params=SimpleNamespace(capabilities=SimpleNamespace(roots=object())),
        list_roots=list_roots)
    server = SimpleNamespace(get_context=lambda: SimpleNamespace(session=session))
    monkeypatch.setattr(srv, "_roots_checked", False)
    asyncio.run(srv._default_project_dir_from_roots(server))
    assert os.environ["CHUDWARE_PROJECT_DIR"] == str(project)
    assert os.environ["CHUDWARE_PROJECT_SAVE_DIR"] == str(project)


@pytest.mark.skipif(sys.platform != "win32", reason="Windows drive and share paths")
@pytest.mark.parametrize("uri, expected", [
    ("file:///C:/Work/arm%20v2", r"C:\Work\arm v2"), ("file:///c%3A/Work", r"c:\Work"),
    ("file://localhost/D:/Work", r"D:\Work"), ("file://nas/cad/arm", r"\\nas\cad\arm")])
def test_project_dir_from_a_windows_root(monkeypatch, uri, expected):
    """The slash before the drive stayed on, so no client's folder was ever adopted on Windows."""
    import asyncio
    from types import SimpleNamespace

    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")
        monkeypatch.delenv(k)

    async def list_roots():
        return SimpleNamespace(roots=[SimpleNamespace(uri=uri)])

    session = SimpleNamespace(
        client_params=SimpleNamespace(capabilities=SimpleNamespace(roots=object())),
        list_roots=list_roots)
    adopted = []
    monkeypatch.setattr(srv, "_roots_checked", False)
    monkeypatch.setattr(srv, "_project_candidate", lambda path: True)
    monkeypatch.setattr(srv, "_adopt_project_dir", adopted.append)
    asyncio.run(srv._default_project_dir_from_roots(
        SimpleNamespace(get_context=lambda: SimpleNamespace(session=session))))
    assert adopted == [expected]


def test_project_dir_from_roots_skips_another_chudware_checkout(monkeypatch, tmp_path):
    """A second Chudware checkout listed first (~/Desktop/Chudware) is not the project."""
    import asyncio
    import os
    from types import SimpleNamespace

    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")
        monkeypatch.delenv(k)
    other = tmp_path / "Chudware"
    (other / "services" / "mcp").mkdir(parents=True)
    (other / "services" / "mcp" / "server.py").write_text("", encoding="utf-8")
    (other / "core").mkdir()
    (other / "core" / "CMakeLists.txt").write_text("", encoding="utf-8")
    project = tmp_path / "anthrohand-r1"
    project.mkdir()
    roots = [SimpleNamespace(uri=other.as_uri()), SimpleNamespace(uri=(other / "core").as_uri()),
             SimpleNamespace(uri=project.as_uri())]

    async def list_roots():
        return SimpleNamespace(roots=roots)

    session = SimpleNamespace(
        client_params=SimpleNamespace(capabilities=SimpleNamespace(roots=object())),
        list_roots=list_roots)
    server = SimpleNamespace(get_context=lambda: SimpleNamespace(session=session))
    monkeypatch.setattr(srv, "_roots_checked", False)
    asyncio.run(srv._default_project_dir_from_roots(server))
    assert os.environ["CHUDWARE_PROJECT_DIR"] == str(project)


def _get_job(job_id: str) -> dict:
    import asyncio
    import json

    result = asyncio.run(srv.mcp.call_tool("get_job", {"job_id": job_id}))
    content, structured = result if isinstance(result, tuple) else (list(result), None)
    text = structured.get("result") if isinstance(structured, dict) else content[0].text
    return json.loads(text)


@pytest.mark.parametrize("kind,age_s,overdue", [
    ("add_features", 900.0, True),     # a rebuild 15 min in: the TBOT kernel hang
    ("add_features", 30.0, False),     # an ordinary slow rebuild
    ("fea_convergence", 900.0, False),  # long solves are expected to take long
])
def test_get_job_reports_elapsed_and_flags_an_overdue_rebuild(kind, age_s, overdue):
    from services.mcp import cad_common as cc

    jid = "job-overduetest"
    with cc._JOB_LOCK:
        cc._JOBS[jid] = {"status": "running", "kind": kind, "result": None, "error": None,
                         "progress": {}, "started_at": time.time() - age_s, "done_at": None,
                         "queued_behind": None}
    try:
        out = _get_job(jid)
    finally:
        with cc._JOB_LOCK:
            cc._JOBS.pop(jid, None)
    assert out["status"] == "running"
    assert out["elapsed_s"] == pytest.approx(age_s, abs=5)
    assert out.get("overdue", False) is overdue
    assert ("sim_cancel('job-overduetest')" in out.get("note", "")) is overdue


def test_sim_cancel_ends_a_stuck_edit_and_drops_a_queued_one(monkeypatch):
    from services.mcp import cad_common as cc
    from services.mcp import cad_sim_tools as sim

    calls = []
    stuck = threading.Event()

    def engine(method, params):
        calls.append((method, params))
        if method == "doc_stop_edit":
            stuck.set()
            return {"ok": True, "stopped": [{"feature_id": "f2"}]}
        raise AssertionError(method)
    monkeypatch.setattr(sim.cb, "call", engine)
    applied = []
    first = cc._start_job("add_features", lambda: stuck.wait(20) and {"ok": False}, doc_id="d1")
    second = cc._start_job("add_features", lambda: applied.append(1), doc_id="d1")

    assert sim._thread_job_cancel(sim._thread_job(second))["ok"] is True
    assert calls == []  # it never reached the engine, so there is nothing to stop there
    assert sim._thread_job_cancel(sim._thread_job(first))["ok"] is True
    assert calls == [("doc_stop_edit", {"doc_id": "d1"})]
    deadline = time.monotonic() + 20
    while cc.job_finished(second) is None and time.monotonic() < deadline:
        time.sleep(0.02)
    assert cc._JOBS[second]["code"] == "job_cancelled" and applied == []


def test_a_document_gate_is_shared_while_in_use_then_released():
    key = {"doc_id": "gate-lifetime"}
    gate = srv._gate_for(key)
    inside, order = threading.Event(), []

    def waiter():
        mine = srv._gate_for(key)
        inside.set()
        with mine:
            order.append("waiter")

    with gate:
        thread = threading.Thread(target=waiter)
        thread.start()
        assert inside.wait(5)
        assert srv._gate_for(key) is gate
        order.append("holder")
    thread.join(5)
    assert order == ["holder", "waiter"]
    del gate, thread
    import gc
    gc.collect()
    assert "gate-lifetime" not in srv._DOC_GATES


def test_mutations_of_one_document_never_overlap():
    mcp = FastMCP("gate-test")
    running, peak = [], []

    @mcp.tool()
    def mutate(doc_id: str) -> str:
        running.append(1)
        peak.append(len(running))
        time.sleep(0.01)
        running.pop()
        return "ok"

    srv._install_threaded_dispatch(mcp)

    async def main():
        async with anyio.create_task_group() as tg:
            for _ in range(12):
                tg.start_soon(mcp.call_tool, "mutate", {"doc_id": "same"})

    anyio.run(main)
    assert len(peak) == 12 and max(peak) == 1
