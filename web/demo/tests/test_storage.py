"""Workspace storage: accounting split, internal-state pruning, enforcement without a deadlock."""

from __future__ import annotations

import asyncio
import json
import os
import time
from pathlib import Path

import httpx
import pytest

from demo import storage
from demo.broker import ProviderBroker, Usage, add_note_to_messages, storage_note
from demo.manager import ACTIVE, AGENT_BUSY_SECONDS, DemoManager
from demo.podman import PodmanRuntime

from .support import (FakeBroker, FakeClock, FakeInner, FakeRuntime, PLENTY, front_door, ip_for,
                      make_cfg, sid_for)

KIB = 1024
ACTOR, OWNER = "a" * 32, "b" * 32


def run(coro):
    return asyncio.run(coro)


def put(path, size, *, age=0.0):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"x" * size)
    if age:
        stamp = time.time() - age
        os.utime(path, (stamp, stamp))
    return path


def actor(workspace):
    return workspace / "actors" / ACTOR


def fill_internal(workspace, *, scratch=0, cache=0, agent=0, spool=0, turn=0):
    base = actor(workspace)
    if scratch:
        put(base / "tmp" / "chudware-sim-cache-5" / "static_1.json", scratch)
    if cache:
        put(base / "cache" / "renders" / "r.png", cache)
    if agent:
        put(base / "home" / ".omp" / "cache" / "fastembed" / "model.onnx", agent)
    if spool:
        put(base / "data" / OWNER / "sim_jobs" / "spool-1" / "result.json", spool)
    if turn:
        put(base / "data" / OWNER / "chudware-demo-x1" / "agent" / "models.yml", turn)


# -- accounting ----------------------------------------------------------------------------

def test_internal_state_is_measured_apart_from_the_visitors_files(tmp_path):
    ws = tmp_path / "ws"
    put(ws / "work" / "part.step", 3 * KIB)
    put(ws / "data" / "prefs.json", 1 * KIB)
    # The agent's transcripts are the visitor's (a resumed chat continues them).
    put(actor(ws) / "data" / OWNER / "Sessions" / "demo-x" / "t.jsonl", 2 * KIB)
    fill_internal(ws, scratch=5 * KIB, cache=7 * KIB, agent=11 * KIB, spool=13 * KIB, turn=17 * KIB)
    got = storage.measure(str(ws))
    assert got["user"] == 6 * KIB
    assert got["internal"] == 53 * KIB and got["total"] == 59 * KIB
    assert got["by_kind"] == {"scratch": 5 * KIB, "cache": 7 * KIB, "agent": 11 * KIB,
                              "spool": 13 * KIB, "turn": 17 * KIB}


def test_a_fresh_start_wipes_scratch_and_stale_turn_dirs_but_nothing_of_the_visitor(tmp_path):
    ws = tmp_path / "ws"
    keep = [put(ws / "work" / "part.step", KIB),
            put(actor(ws) / "data" / OWNER / "Sessions" / "demo-x" / "t.jsonl", KIB),
            put(actor(ws) / "home" / "bug-reports" / "r.json", KIB)]
    fill_internal(ws, scratch=KIB, spool=KIB, turn=KIB)
    put(actor(ws) / "run" / "hostd.pid", 10)
    got = storage.prune(str(ws), budget=10 ** 9, fresh=True)
    assert all(p.exists() for p in keep)
    assert (actor(ws) / "tmp").is_dir() and not any((actor(ws) / "tmp").iterdir())
    assert not any((actor(ws) / "run").iterdir())
    assert not (actor(ws) / "data" / OWNER / "chudware-demo-x1").exists()
    assert (actor(ws) / "data" / OWNER / "sim_jobs" / "spool-1" / "result.json").exists()
    assert got["by_kind"]["scratch"] == 0 and got["by_kind"]["spool"] == KIB


def test_planted_symlinks_never_redirect_a_measure_or_a_delete(tmp_path):
    """The visitor's container can write below actors/<actor>; the pruner runs on the host."""
    root = tmp_path / "workspaces"
    victim = put(root / "victim" / "work" / "part.step", 8 * KIB)
    outside = put(tmp_path / "state" / "spend.json", 8 * KIB)
    ws = root / "attacker"
    base = actor(ws)
    (base / "home").mkdir(parents=True)
    (base / "data").mkdir()
    (base / "tmp").symlink_to(root, target_is_directory=True)            # scratch -> all workspaces
    (base / "run").symlink_to(tmp_path / "state", target_is_directory=True)
    (base / "cache").symlink_to(root / "victim", target_is_directory=True)
    (base / "home" / ".omp").symlink_to(tmp_path / "state", target_is_directory=True)
    (base / "data" / OWNER).symlink_to(root, target_is_directory=True)   # owner -> all workspaces
    (ws / "actors" / ("c" * 32)).symlink_to(root / "victim", target_is_directory=True)

    assert storage.measure(str(ws))["internal"] == 0
    storage.prune(str(ws), budget=0, fresh=True)
    storage.prune(str(ws), budget=0, fresh=False, now=time.time() + 10 * storage.TMP_MIN_AGE)

    assert victim.exists() and outside.exists()
    assert (root / "victim" / "work").is_dir()


def test_a_symlink_inside_scratch_is_removed_not_followed(tmp_path):
    ws = tmp_path / "ws"
    kept = put(tmp_path / "elsewhere" / "keep.bin", KIB)
    scratch = actor(ws) / "tmp"
    scratch.mkdir(parents=True)
    (scratch / "link").symlink_to(tmp_path / "elsewhere", target_is_directory=True)
    put(scratch / "sub" / "junk.bin", KIB)

    storage.prune(str(ws), budget=10 ** 9, fresh=True)

    assert kept.exists() and scratch.is_dir() and not any(scratch.iterdir())


def test_live_pruning_drops_least_recently_used_caches_and_never_young_scratch(tmp_path):
    ws = tmp_path / "ws"
    base = actor(ws)
    old = put(base / "cache" / "old.png", 40 * KIB, age=7200)
    new = put(base / "cache" / "new.png", 40 * KIB, age=10)
    log = put(base / "home" / ".omp" / "logs" / "omp.log", 40 * KIB, age=3600)
    db = put(base / "home" / ".omp" / "stats.db", 40 * KIB, age=9000)       # never pruned live
    young = put(base / "tmp" / "export.step", 40 * KIB, age=60)             # a solve may use it
    stale = put(base / "tmp" / "old.step", 40 * KIB, age=2 * storage.TMP_MIN_AGE)
    # 240 KiB internal, budget 160 KiB: prune to 3/4 of it (120 KiB) => drop 120 KiB, oldest first.
    got = storage.prune(str(ws), budget=160 * KIB, fresh=False)
    assert not stale.exists() and not old.exists() and not log.exists()
    assert new.exists() and db.exists() and young.exists()
    assert got["internal"] == 120 * KIB


def test_internal_state_does_not_count_against_the_quota_until_past_its_budget(tmp_path):
    async def main():
        cfg = make_cfg(tmp_path, workspace_quota_bytes=100 * KIB,
                       workspace_internal_bytes=200 * KIB)
        mgr = DemoManager(cfg, FakeRuntime(), FakeBroker(), clock=FakeClock(),
                          capacity_probe=lambda: PLENTY, port_free=lambda p: True)
        sid = sid_for(1)
        ws = mgr.ensure_workspace(sid)
        put(ws / "work" / "part.step", 10 * KIB)
        # The live demo's case: mostly sim spool, agent runtime and solver cache.
        fill_internal(ws, spool=150 * KIB, agent=40 * KIB)
        charged, internal = await mgr._measure_workspace(sid)
        assert (charged, internal) == (10 * KIB, 190 * KIB)
        assert mgr.storage_state(charged) == "ok"
        # Internal state that pruning cannot remove (the spool belongs to jobs.py) is
        # charged once it is past its own budget: nothing in a workspace is unbounded.
        # Pruning first drops what it may (the agent runtime's 40 KiB cache).
        fill_internal(ws, spool=300 * KIB)
        charged, internal = await mgr._measure_workspace(sid, "prune")
        assert internal == 300 * KIB and charged == 10 * KIB + 100 * KIB
    run(main())


def test_podman_runtime_runs_the_storage_script_under_unshare(tmp_path):
    calls = []

    async def fake_exec(argv, timeout):
        calls.append(argv)
        return 0, json.dumps({"total": 9, "user": 4, "internal": 5, "by_kind": {}}) + "\n", ""

    async def main():
        runtime = PodmanRuntime(make_cfg(tmp_path), exec_fn=fake_exec)
        (tmp_path / "ws").mkdir()
        assert (await runtime.workspace_storage(tmp_path / "ws", "fresh", 123))["user"] == 4
        argv = calls[0]
        assert argv[:2] == ["podman", "unshare"] and argv[3:6] == ["-I", "-S", str(Path(storage.__file__).resolve())]
        assert argv[-3:] == ["fresh", str(tmp_path / "ws"), "123"]
        assert await runtime.workspace_storage(tmp_path / "missing", "measure", 1) is None
    run(main())


# -- enforcement -----------------------------------------------------------------------------

def build(tmp_path, **overrides):
    clock = FakeClock()
    values = dict(workspace_quota_bytes=100 * KIB, workspace_overdraft_bytes=50 * KIB,
                  workspace_ceiling_bytes=400 * KIB, workspace_internal_bytes=1000 * KIB,
                  quota_check_seconds=1)
    values.update(overrides)
    cfg = make_cfg(tmp_path, **values)
    runtime, broker = FakeRuntime(), FakeBroker()
    mgr = DemoManager(cfg, runtime, broker, clock=clock, capacity_probe=lambda: PLENTY,
                      port_free=lambda p: True)
    cfg.session_root.mkdir(parents=True, exist_ok=True)
    return mgr, runtime, clock


async def activate(mgr, sid):
    mgr.join(sid, ip_for(1))
    await mgr.tick()
    await mgr.wait_idle()
    assert mgr.entries[sid].state == ACTIVE


async def remeasure(mgr, clock):
    clock.advance(2)
    await mgr.tick()


def test_storage_states_warn_full_over_without_ever_sleeping_the_session(tmp_path):
    async def main():
        mgr, runtime, clock = build(tmp_path)
        sid = sid_for(1)
        await activate(mgr, sid)
        big = mgr.workspace_dir(sid) / "work" / "big.bin"
        for size, state in ((50, "ok"), (85, "warn"), (120, "full"), (300, "over")):
            put(big, size * KIB)
            await remeasure(mgr, clock)
            status = mgr.status(sid)
            assert status["state"] == "active", size          # never slept by the quota
            assert status["storage"]["state"] == state and status["storage"]["used_bytes"] == size * KIB
        assert mgr.session_storage(sid)["state"] == "over"
        assert runtime.removed == []
        # Deleting files brings it back under the cap.
        big.unlink()
        await remeasure(mgr, clock)
        assert mgr.status(sid)["storage"]["state"] == "ok"
    run(main())


def test_the_ceiling_sleeps_a_runaway_workspace_only_once_no_agent_turn_runs(tmp_path):
    async def main():
        mgr, runtime, clock = build(tmp_path)
        sid = sid_for(1)
        await activate(mgr, sid)
        put(mgr.workspace_dir(sid) / "work" / "huge.bin", 500 * KIB)
        mgr.agent_touch(sid)
        await remeasure(mgr, clock)
        assert mgr.entries[sid].state == ACTIVE                 # a turn is running: kept
        clock.advance(AGENT_BUSY_SECONDS)
        mgr.touch(sid)
        await remeasure(mgr, clock)
        await mgr.wait_idle()
        status = mgr.status(sid)
        assert status["state"] == "sleeping" and status["note"] == "quota_exceeded"
        assert status["storage"]["state"] == "over"
        assert (mgr.workspace_dir(sid) / "work" / "huge.bin").exists()   # kept, never deleted
    run(main())


def test_resuming_a_workspace_over_its_cap_stays_awake_for_read_and_delete(tmp_path):
    """The live deadlock: resume, slept again within a minute, no way to delete anything."""
    async def main():
        mgr, runtime, clock = build(tmp_path)
        sid = sid_for(1)
        ws = mgr.ensure_workspace(sid)
        put(ws / "work" / "huge.bin", 500 * KIB)           # past the quota AND the ceiling
        put(actor(ws) / "tmp" / "chudware-sim-cache-5" / "x.json", 300 * KIB)
        mgr.scan_dormant()
        assert mgr.status(sid)["state"] == "sleeping"
        await activate(mgr, sid)
        # Scratch from the last session is gone before the container starts.
        assert not (actor(ws) / "tmp" / "chudware-sim-cache-5").exists()
        for _ in range(10):                                  # ten minutes of quota checks
            clock.advance(60)
            mgr.touch(sid)
            await mgr.tick()
            await mgr.wait_idle()
            assert mgr.entries[sid].state == ACTIVE
        assert mgr.status(sid)["storage"]["state"] == "over"
        # Growing well past where it resumed still trips the backstop (no unbounded disk).
        put(ws / "work" / "more.bin", 100 * KIB)
        await remeasure(mgr, clock)
        await mgr.wait_idle()
        assert mgr.status(sid)["state"] == "sleeping"
        # ...and that sleep, too, resumes.
        await activate(mgr, sid)
        clock.advance(60)
        mgr.touch(sid)
        await mgr.tick()
        assert mgr.entries[sid].state == ACTIVE
    run(main())


@pytest.fixture
def inner():
    fake = FakeInner().start()
    yield fake
    fake.stop()


def test_at_the_cap_growing_writes_get_507_while_reads_and_deletes_go_through(tmp_path, inner):
    with front_door(tmp_path, inner=inner, workspace_quota_bytes=100 * KIB,
                    workspace_overdraft_bytes=50 * KIB, workspace_ceiling_bytes=10 ** 9,
                    quota_check_seconds=1) as fd:
        visitor = fd.visitor()
        visitor.join()
        visitor.wait_for("active")
        sid = next(iter(fd.manager.entries))
        assert visitor.post("/workspace/upload", content=b"a").status_code == 200
        put(fd.manager.workspace_dir(sid) / "work" / "big.bin", 120 * KIB)
        fd.manager.storage_changed(sid)
        deadline = time.time() + 10
        while fd.manager.session_storage(sid)["state"] != "full" and time.time() < deadline:
            time.sleep(0.05)
        assert visitor.get("/demo/status").json()["storage"]["state"] == "full"
        seen = len(inner.seen)
        for path in ("/workspace/upload", "/workspace/mkdir", "/workspace/copy", "/workspace/scad-export"):
            refused = visitor.post(path, content=b"{}")
            assert refused.status_code == 507, path
            assert refused.json()["error"]["code"] == "storage_full"
            assert "storage cap" in refused.json()["error"]["message"]
        assert visitor.post("/workspace/%75pload", content=b"{}").status_code == 507
        assert len(inner.seen) == seen                     # nothing reached the container
        assert visitor.get("/workspace/list").status_code == 200
        assert visitor.get("/workspace/download?path=big.bin").status_code == 200
        assert visitor.post("/workspace/delete", content=b'{"path":"big.bin"}').status_code == 200
        assert visitor.post("/workspace/rename", content=b"{}").status_code == 200
        # The delete re-measures promptly; once under the cap, writes work again.
        (fd.manager.workspace_dir(sid) / "work" / "big.bin").unlink()
        fd.manager.storage_changed(sid)
        deadline = time.time() + 10
        while fd.manager.session_storage(sid)["state"] != "ok" and time.time() < deadline:
            time.sleep(0.05)
        assert visitor.post("/workspace/upload", content=b"a").status_code == 200


# -- the agent's view -------------------------------------------------------------------------

def test_the_ai_lane_notes_a_full_workspace_and_pauses_only_past_the_overdraft(tmp_path):
    sent = []

    def upstream(request):
        sent.append(json.loads(request.content))
        return httpx.Response(200, json={"choices": [{"message": {"content": "ok"}}],
                                         "usage": {"total_tokens": 3}})

    async def main():
        client = httpx.AsyncClient(transport=httpx.MockTransport(upstream))
        broker = ProviderBroker(make_cfg(tmp_path), client=client, clock=FakeClock())
        state = {"value": None}
        broker.storage_hook = lambda sid: state["value"]
        lane = broker.make_lane("a" * 24, Usage())
        model = next(iter(broker.catalog.routes))

        async def ask(messages):
            async with httpx.AsyncClient(transport=httpx.ASGITransport(app=lane.app),
                                         base_url="http://lane") as c:
                return await c.post("/v1/chat/completions",
                                    json={"model": model, "messages": messages})

        assert (await ask([{"role": "user", "content": "hi"}])).status_code == 200
        assert sent[-1]["messages"] == [{"role": "user", "content": "hi"}]   # untouched when ok
        state["value"] = {"state": "full", "used_bytes": 1100 * 1024 ** 2, "quota_bytes": 1024 ** 3}
        assert (await ask([{"role": "user", "content": "hi"}])).status_code == 200
        text = sent[-1]["messages"][-1]["content"]
        assert text.startswith("hi\n\n[Chudware demo storage]") and "FULL" in text
        assert (await ask([{"role": "user", "content": "go"}, {"role": "assistant", "content": "x"},
                           {"role": "tool", "content": "done"}])).status_code == 200
        assert sent[-1]["messages"][-1]["role"] == "user"
        state["value"] = {"state": "over", "used_bytes": 1300 * 1024 ** 2, "quota_bytes": 1024 ** 3}
        count = len(sent)
        refused = await ask([{"role": "user", "content": "hi"}])
        assert refused.status_code == 507 and refused.json()["error"]["code"] == "workspace_storage_full"
        assert refused.headers["x-should-retry"] == "false" and len(sent) == count
        await client.aclose()
    run(main())


def test_claude_requests_get_the_note_as_a_trailing_text_block():
    payload = {"system": "sys", "messages": [{"role": "user", "content": [
        {"type": "tool_result", "tool_use_id": "t", "content": "ok",
         "cache_control": {"type": "ephemeral"}}]}]}
    note = storage_note({"state": "warn", "used_bytes": 900 * 1024 ** 2, "quota_bytes": 1024 ** 3})
    add_note_to_messages(payload, note)
    blocks = payload["messages"][-1]["content"]
    assert payload["system"] == "sys"                      # the cached prefix is untouched
    assert blocks[0]["type"] == "tool_result" and blocks[-1] == {"type": "text", "text": note}
    assert "900 MiB" in note and "1.00 GiB" in note
    assert storage_note({"state": "ok"}) is None and storage_note(None) is None
    prefill = {"messages": [{"role": "user", "content": "a"}, {"role": "assistant", "content": "b"}]}
    add_note_to_messages(prefill, note)
    assert prefill["messages"][-1] == {"role": "assistant", "content": "b"}
