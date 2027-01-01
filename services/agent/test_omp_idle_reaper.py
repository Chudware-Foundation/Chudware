"""Idle agent runtimes are stopped after a quiet period and resumed from their file."""
from __future__ import annotations

import threading
import time

import pytest

from services.agent import omp_host as omp_host_module
from services.agent.omp_host import OmpSessionHost
from services.agent.test_omp_host import FakeBridge, FakeClient, FakeFactory, run


class Clock:
    def __init__(self) -> None:
        self.now = 1000.0

    def __call__(self) -> float:
        return self.now


class AttestingClient(FakeClient):
    """A fake runtime exposing the SDK fields the activity probe reads."""

    def __init__(self, factory, **kwargs):
        super().__init__(factory, **kwargs)
        self._state_lock = threading.Lock()
        self._event_condition = threading.Condition()
        self._pending = {}
        self._pending_prompt_ids = set()
        self._pending_host_tool_calls = {}
        self._pending_host_uri_requests = {}
        self._request_id = 0
        self.runtime = {"isStreaming": False, "isCompacting": False,
                        "hasPendingAsyncWork": False, "isSettled": True,
                        "queuedMessageCount": 0}

    def _next_request_id(self):
        self._request_id += 1
        return f"req_{self._request_id}"

    def _request_with_id(self, method, request_id, payload):
        assert method == "get_state" and payload == {}
        return dict(self.runtime)


class AttestingFactory(FakeFactory):
    def __call__(self, **kwargs):
        client = AttestingClient(self, **kwargs)
        self.clients.append(client)
        return client


@pytest.fixture(autouse=True)
def fake_omp_bridge(monkeypatch):
    monkeypatch.setattr("services.agent.omp_bridge.ExtensionBridge", FakeBridge)


@pytest.fixture
def host(monkeypatch):
    monkeypatch.setenv("CHUDWARE_OMP_IDLE_SECONDS", "600")
    clock = Clock()
    factory = AttestingFactory()
    instance = OmpSessionHost(client_factory=factory, clock=clock)
    instance.test_clock, instance.test_factory = clock, factory
    yield instance
    instance.shutdown()


def test_a_runtime_idle_past_the_limit_is_stopped_and_the_next_turn_resumes(
        host, tmp_path, monkeypatch):
    from services.mcp import cad_common

    monkeypatch.setattr(cad_common, "_MESH_CACHE", {"doc": ("token", {})})
    persisted = tmp_path / "persisted.jsonl"
    persisted.write_text("{}\n", encoding="utf-8")
    assert run(host, "a", "a1", omp_session_file=str(persisted))[0]["ok"]
    first = host.test_factory.clients[0]

    host.test_clock.now += 599
    assert host.reap_idle_sessions() == 0
    assert first.stop_count == 0 and cad_common._MESH_CACHE

    host.test_clock.now += 2
    assert host.reap_idle_sessions() == 1
    assert first.stop_count == 1 and not cad_common._MESH_CACHE
    assert host.session_call("a", "get_state") == {"ok": False, "reason": "session_not_live"}

    second, _ = run(host, "a", "a2", omp_session_file=str(persisted))
    assert second["ok"]
    resumed = host.test_factory.clients[1]
    assert ("switch_session", {"sessionPath": str(persisted)}) in resumed.calls
    assert first.model_prompt_count == 1


@pytest.mark.parametrize("busy", [
    {"isStreaming": True},
    {"isCompacting": True},
    {"hasPendingAsyncWork": True},
    {"isSettled": False},
    {"queuedMessageCount": 1},
    {"isSettled": None},  # unattested state is never read as idle
])
def test_a_runtime_that_does_not_attest_idle_is_kept(host, busy):
    assert run(host, "a", "a1")[0]["ok"]
    client = host.test_factory.clients[0]
    client.runtime.update(busy)
    host.test_clock.now += 3600
    assert host.reap_idle_sessions() == 0
    assert client.stop_count == 0


def test_pending_sdk_calls_keep_a_runtime(host):
    assert run(host, "a", "a1")[0]["ok"]
    client = host.test_factory.clients[0]
    client._pending_host_tool_calls["call-1"] = object()
    host.test_clock.now += 3600
    assert host.reap_idle_sessions() == 0
    assert client.stop_count == 0


def test_a_runtime_with_a_live_turn_is_never_reaped():
    clock = Clock()
    factory = AttestingFactory(block=True)
    host = OmpSessionHost(client_factory=factory, clock=clock)
    thread = threading.Thread(target=lambda: run(host, "a", "a1"), daemon=True)
    thread.start()
    try:
        deadline = time.monotonic() + 2.0
        while not factory.clients and time.monotonic() < deadline:
            time.sleep(0.01)
        assert factory.clients[0].prompted.wait(1.0)
        clock.now += 3600
        assert host.reap_idle_sessions() == 0
        assert factory.clients[0].stop_count == 0
    finally:
        if factory.clients:
            factory.clients[0].release.set()
        thread.join(2.0)
        host.shutdown()


def test_each_claim_restarts_the_idle_clock(host):
    assert run(host, "a", "a1")[0]["ok"]
    host.test_clock.now += 500
    assert run(host, "a", "a2")[0]["ok"]
    host.test_clock.now += 500
    assert host.reap_idle_sessions() == 0
    host.test_clock.now += 101
    assert host.reap_idle_sessions() == 1


def test_only_the_idle_conversation_is_stopped(host):
    assert run(host, "old", "o1")[0]["ok"]
    host.test_clock.now += 500
    assert run(host, "new", "n1")[0]["ok"]
    host.test_clock.now += 200
    assert host.reap_idle_sessions() == 1
    old, new = host.test_factory.clients
    assert old.stop_count == 1 and new.stop_count == 0


def test_zero_disables_the_reaper(monkeypatch):
    monkeypatch.setenv("CHUDWARE_OMP_IDLE_SECONDS", "0")
    clock = Clock()
    factory = AttestingFactory()
    host = OmpSessionHost(client_factory=factory, clock=clock)
    try:
        assert run(host, "a", "a1")[0]["ok"]
        clock.now += 10 ** 6
        assert host.reap_idle_sessions() == 0
        assert host._reaper is None
    finally:
        host.shutdown()


def test_a_turn_racing_the_reaper_waits_for_the_stop_then_resumes(host, tmp_path):
    persisted = tmp_path / "persisted.jsonl"
    persisted.write_text("{}\n", encoding="utf-8")
    assert run(host, "a", "a1", omp_session_file=str(persisted))[0]["ok"]
    first = host.test_factory.clients[0]
    stopping, finish = threading.Event(), threading.Event()
    original_stop = first.stop

    def slow_stop():
        stopping.set()
        assert finish.wait(2.0)
        original_stop()

    first.stop = slow_stop
    host.test_clock.now += 601
    reaper = threading.Thread(target=host.reap_idle_sessions, daemon=True)
    reaper.start()
    assert stopping.wait(1.0)
    result = {}
    turn = threading.Thread(
        target=lambda: result.setdefault(
            "turn", run(host, "a", "a2", omp_session_file=str(persisted))),
        daemon=True)
    turn.start()
    turn.join(0.2)
    assert turn.is_alive()  # waits instead of failing "session is closing"
    finish.set()
    reaper.join(2.0)
    turn.join(2.0)
    assert result["turn"][0]["ok"]
    assert len(host.test_factory.clients) == 2
    assert first.stop_count == 1


def test_a_failed_stop_keeps_the_closing_tombstone(host, monkeypatch):
    assert run(host, "a", "a1")[0]["ok"]

    def failing_stop(client):
        raise RuntimeError("stuck")

    monkeypatch.setattr(omp_host_module, "_stop_client", failing_stop)
    host.test_clock.now += 601
    assert host.reap_idle_sessions() == 0
    with pytest.raises(RuntimeError, match="closing"):
        host._get_or_create_session("a", {}, None)
    monkeypatch.undo()


def test_idle_limit_parsing(monkeypatch):
    for raw, expected in (("", 600.0), ("bogus", 600.0), ("90", 90.0),
                          ("0", 0.0), ("-5", 0.0), ("inf", 0.0)):
        monkeypatch.setenv("CHUDWARE_OMP_IDLE_SECONDS", raw)
        assert omp_host_module._idle_limit_from_env() == expected


def test_the_idle_service_runtime_is_stopped_and_the_next_call_starts_it_again(host):
    host.transient_call("get_available_models")
    first = host.test_factory.clients[0]
    host.test_clock.now += omp_host_module._SERVICE_IDLE_SECONDS - 1
    host._stop_idle_service()
    assert first.stop_count == 0
    host.transient_call("get_available_models")
    host.test_clock.now += omp_host_module._SERVICE_IDLE_SECONDS - 1
    host._stop_idle_service()
    assert first.stop_count == 0 and len(host.test_factory.clients) == 1  # counted from the last call

    host.test_clock.now += 1
    with host._service_lock:  # a call is running on it, such as an open sign-in
        host._stop_idle_service()
    assert first.stop_count == 0
    host._stop_idle_service()
    assert first.stop_count == 1
    assert host.transient_call("get_available_models")
    assert len(host.test_factory.clients) == 2 and host.test_factory.clients[1].stop_count == 0


def test_starting_the_service_runtime_starts_the_idle_reaper(host, monkeypatch):
    monkeypatch.setattr(omp_host_module, "_SERVICE_IDLE_SECONDS", 0.04)
    host.warm_service()
    host.test_clock.now += 1
    deadline = time.monotonic() + 5
    while not host.test_factory.clients[0].stop_count and time.monotonic() < deadline:
        time.sleep(0.01)
    assert host.test_factory.clients[0].stop_count == 1


def test_zero_keeps_the_service_runtime(monkeypatch):
    monkeypatch.setenv("CHUDWARE_OMP_IDLE_SECONDS", "0")
    clock, factory = Clock(), AttestingFactory()
    host = OmpSessionHost(client_factory=factory, clock=clock)
    host.warm_service()
    assert host._reaper is None
    host.shutdown()
