"""Phase-8 edge-case hammering for chudware-hostd (the release-cut sweep).

Covers the failure modes the default flip exposes to every session:
  (a) draining daemon refuses new clients by name; respawn works after it exits
  (b) stale-binary self-drain backstop (CHUDWARE_HOSTD_STALECHECK_S): new clients
      get the named daemon_draining refusal and --status reports the drain
  (c) engine load FAILURE: clients get engine_failed, daemon still drains
  (d) multi-MB payloads cross the socket intact (both directions)
  (e) rapid connect/disconnect churn: no fd leak, clients table drains
  (f) a Windows user folder whose name is not ASCII

Each test uses a scratch CHUDWARE_INSTANCE_KEY (its own daemon) so a live dev/
installed daemon is never touched. Skips when no chudware-hostd is built
(mirrors test_daemon_bridge.py / test_hostd_registry.py).
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
import uuid
from pathlib import Path

import pytest

from services.mcp import daemon_bridge
from services.mcp.daemon_bridge import DaemonClient, DaemonDraining

HOSTD = daemon_bridge.resolve_hostd_bin()

pytestmark = pytest.mark.skipif(HOSTD is None, reason="chudware-hostd not built")

BOX_OPS = [{"op": "add_feature",
            "feature": {"type": "box", "name": "b1",
                        "params": {"length": 10, "width": 10, "height": 10},
                        "refs": {}}}]


@pytest.fixture()
def scratch_daemon(monkeypatch, scratch_hostd_state):
    """Fresh instance key + fast linger/stale-check; kills the daemon on teardown."""
    key = "pytest-edge-" + uuid.uuid4().hex[:8]
    monkeypatch.setenv("CHUDWARE_INSTANCE_KEY", key)
    monkeypatch.setenv("CHUDWARE_HOSTD_LINGER_SECS", "3")
    monkeypatch.setenv("CHUDWARE_HOSTD_STALECHECK_S", "1")
    monkeypatch.delenv("CHUDWARE_HOSTD_SOCKET", raising=False)
    pids: list = []
    yield pids
    for pid in pids:
        daemon_bridge._kill_process(pid)


def _pid(c: DaemonClient) -> int:
    return c.call("daemon_status")["pid"]


def _wait_pid_gone(pid: int, timeout: float = 15.0) -> bool:
    # _process_running treats a zombie as gone (the daemon is our unreaped child).
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not daemon_bridge._process_running(pid):
            return True
        time.sleep(0.1)
    return False


def _wait_state(c: DaemonClient, state: str, timeout: float = 60.0) -> dict:
    deadline = time.monotonic() + timeout
    st: dict = {}
    while time.monotonic() < deadline:
        st = c.call("daemon_status")
        if st.get("state") == state:
            return st
        time.sleep(0.2)
    return st


# ------------------------------------------------------- (a) draining refusal


def test_draining_refuses_new_clients_then_respawn(scratch_daemon):
    a = DaemonClient()
    a.connect()
    pid = _pid(a)
    scratch_daemon.append(pid)
    assert a.call("daemon_drain").get("ok") is True

    # A NEW client during the drain window gets a named refusal to its hello and the
    # connection closes — no hang, no half-session, no bare reset.
    b = DaemonClient()
    with pytest.raises(DaemonDraining) as refused:
        b.connect(spawn=False, budget_s=3.0)
    assert refused.value.detail["reason"] == "stop_requested"
    assert refused.value.detail["daemon_pid"] == pid

    # The existing client finishes and disconnects; the daemon exits...
    a.close()
    assert _wait_pid_gone(pid), "drained daemon must exit once its clients leave"

    # ...and respawn-after-exit works: the next connect starts a fresh daemon.
    c = DaemonClient()
    c.connect()
    pid2 = _pid(c)
    scratch_daemon.append(pid2)
    assert pid2 != pid
    assert c.call("ping").get("ok") is True
    c.close()


# ------------------------------------------------ (b) stale-binary self-drain


def test_stale_binary_self_drain(scratch_daemon, monkeypatch, tmp_path):
    # A private COPY of the hostd binary so touching it can never drain a real
    # dev daemon (which watches the build-tree binary's mtime).
    hostd_copy = tmp_path / ("chudware-hostd.exe" if sys.platform == "win32" else "chudware-hostd")
    shutil.copy2(HOSTD, hostd_copy)
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(hostd_copy))

    a = DaemonClient()
    a.connect()
    pid = _pid(a)
    scratch_daemon.append(pid)
    assert a.call("daemon_status").get("draining") is False

    # The baseline is captured before accepting clients, so an immediate
    # replacement cannot slip between startup and the first periodic check.
    old = hostd_copy.stat().st_mtime_ns
    os.utime(hostd_copy, ns=(old + 2_000_000_000, old + 2_000_000_000))

    deadline = time.monotonic() + 10.0  # CHUDWARE_HOSTD_STALECHECK_S=1 -> well within
    st: dict = {}
    while time.monotonic() < deadline:
        st = a.call("daemon_status")
        if st.get("draining"):
            break
        time.sleep(0.3)
    assert st.get("draining") is True, f"self-drain never fired: {st}"

    # Existing client keeps working during the drain.
    assert a.call("ping").get("ok") is True

    # A NEW client gets the named refusal, not a connection reset. Spawn is allowed: a
    # refusal must not fork a second daemon or fall back to another engine.
    b = DaemonClient()
    with pytest.raises(DaemonDraining) as refused:
        b.connect(budget_s=3.0)
    detail = refused.value.detail
    assert detail["code"] == "daemon_draining"
    assert detail["reason"] == "stale_binary"
    assert detail["daemon_pid"] == pid
    assert Path(detail["changed_path"]).name == hostd_copy.name
    assert detail["active_clients"] >= 1  # `a` is still working
    assert daemon_bridge._process_running(pid)

    # --status reports the running, draining daemon, not "no running instance".
    assert a.call("ping").get("ok") is True  # keep `a` inside the pin window
    out = subprocess.run([str(hostd_copy), "--status"], env=dict(os.environ),
                         capture_output=True, text=True, timeout=30)
    assert out.returncode == 0, out.stderr
    status = json.loads(out.stdout)
    assert status["pid"] == pid
    assert status["draining"] is True
    assert status["drain_reason"] == "stale_binary"
    assert status["drain"]["active_clients"] >= 1

    # Merely claiming to be an operator does not grant model access, nor can
    # a second hello turn that narrowly admitted socket into an MCP client.
    control = DaemonClient()
    control._hello = lambda: control._call_raw(
        "hello", {"client": "control", "pid": os.getpid(), "proto": 1}
    )
    control.connect(spawn=False)
    assert control.call("daemon_status")["draining"] is True
    assert control.call("doc_new", {"name": "forbidden"})["code"] == "control_only"
    assert control.call("hello", {"client": "mcp"})["code"] == "control_only"
    assert control.call("doc_new", {"name": "still-forbidden"})["code"] == "control_only"
    control.close()

    # The exit happens once the working client leaves.
    a.close()
    assert _wait_pid_gone(pid), "self-drained daemon must exit once idle"


_GUI_CLIENT = (
    "def gui_client(kind='gui'):\n"
    "    c = DaemonClient()\n"
    "    raw = c._call_raw\n"
    "    c._call_raw = lambda method, params: raw(\n"
    "        method, {**params, 'client': kind} if method == 'hello' else params)\n"
    "    return c\n"
)


def _gui_client(kind: str = "gui") -> DaemonClient:
    """A DaemonClient whose hello declares a desktop GUI kind (refusals still raise)."""
    scope = {"DaemonClient": DaemonClient}
    exec(_GUI_CLIENT, scope)
    return scope["gui_client"](kind)


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="SO_PEERPIDFD peer proof")
def test_stale_drain_admits_open_gui_side_connections(scratch_daemon, monkeypatch, tmp_path):
    """An open GUI answers agent questions, steers and stops over short-lived side
    connections. A soft stale-binary drain must admit those from the GUI process that
    already holds a connection, while an independent GUI process stays refused."""
    hostd_copy = tmp_path / "chudware-hostd"
    shutil.copy2(HOSTD, hostd_copy)
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(hostd_copy))
    monkeypatch.setenv("CHUDWARE_HOSTD_GUI_EXIT_GRACE_S", "1")

    gui = _gui_client()
    gui.connect()
    pid = _pid(gui)
    scratch_daemon.append(pid)
    old = hostd_copy.stat().st_mtime_ns
    os.utime(hostd_copy, ns=(old + 2_000_000_000, old + 2_000_000_000))
    deadline = time.monotonic() + 10.0
    while not gui.call("daemon_status").get("draining"):
        assert time.monotonic() < deadline, "self-drain never fired"
        time.sleep(0.3)

    for kind in ("gui", "gui-background"):
        side = _gui_client(kind)
        side.connect(spawn=False, budget_s=3.0)
        assert side.call("ping").get("ok") is True, kind
        side.close()

    # Same process, but not a GUI connection: no continuity without agent ownership.
    with pytest.raises(DaemonDraining):
        DaemonClient().connect(spawn=False, budget_s=3.0)

    independent = subprocess.run(
        [sys.executable, "-c",
         "import sys\n"
         "from services.mcp.daemon_bridge import DaemonClient, DaemonDraining\n"
         + _GUI_CLIENT +
         "try:\n"
         "    gui_client().connect(spawn=False, budget_s=3.0)\n"
         "except DaemonDraining as e:\n"
         "    sys.exit(0 if e.detail['reason'] == 'stale_binary' else 3)\n"
         "sys.exit(2)\n"],
        env=dict(os.environ), cwd=Path(__file__).resolve().parents[2],
        capture_output=True, text=True, timeout=30)
    assert independent.returncode == 0, independent.stdout + independent.stderr

    # The drain still completes once the GUI process leaves.
    gui.close()
    assert _wait_pid_gone(pid), "self-drained daemon must exit once the GUI leaves"


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX supervised-child liveness")
def test_soft_drain_waits_for_supervised_child_without_clients(scratch_daemon, monkeypatch, tmp_path):
    hostd_copy = tmp_path / "chudware-hostd"
    shutil.copy2(HOSTD, hostd_copy)
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(hostd_copy))
    monkeypatch.setenv("CHUDWARE_HOSTD_GUI_EXIT_GRACE_S", "1")
    client = DaemonClient()
    client.connect()
    pid = _pid(client)
    scratch_daemon.append(pid)
    release = tmp_path / "release-supervised-child"
    child = client.call("agent_spawn", {
        "argv": [sys.executable, "-c",
                 "import pathlib,sys,time; p=pathlib.Path(sys.argv[1]); "
                 "exec('while not p.exists():\\n time.sleep(0.05)')", str(release)],
        "env": {}, "mission_id": "soft-drain-child",
    })
    assert not child.get("_is_error"), child
    time.sleep(1.2)
    old = hostd_copy.stat().st_mtime_ns
    os.utime(hostd_copy, ns=(old + 2_000_000_000, old + 2_000_000_000))
    deadline = time.monotonic() + 10
    while not client.call("daemon_status")["draining"]:
        assert time.monotonic() < deadline
        time.sleep(0.05)
    client.close()
    time.sleep(2)
    assert daemon_bridge._pid_alive(pid), "soft drain killed a live supervised child"
    assert daemon_bridge._pid_alive(child["pid"])
    release.touch()
    assert _wait_pid_gone(pid), "daemon did not exit after its child finished"



# --------------------------------------------------- (c) engine load failure


def test_engine_load_failure_clients_get_engine_failed(scratch_daemon, monkeypatch, tmp_path):
    # Copy hostd away from its build dir (no exe-adjacent libchudware.so fallback)
    # and point the engine path at a non-library: the async load must fail,
    # clients must see engine_failed (not a hang), and drain must still work.
    hostd_copy = tmp_path / ("chudware-hostd.exe" if sys.platform == "win32" else "chudware-hostd")
    shutil.copy2(HOSTD, hostd_copy)
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(hostd_copy))
    monkeypatch.setenv("CHUDWARE_LIBCHUDWARE", os.devnull)
    monkeypatch.delenv("CHUDWARE_DIST", raising=False)
    # core_bridge's in-process load prepends the real lib dir to LD_LIBRARY_PATH
    # (process-global); the spawned daemon would inherit it and its last-resort
    # bare "libchudware.so" dlopen would find the build-tree lib — scrub it.
    monkeypatch.delenv("LD_LIBRARY_PATH", raising=False)
    monkeypatch.delenv("DYLD_LIBRARY_PATH", raising=False)

    a = DaemonClient()
    a.connect()
    pid = _pid(a)
    scratch_daemon.append(pid)

    st = _wait_state(a, "failed", timeout=60.0)
    assert st.get("state") == "failed", f"engine load must fail fast, got {st}"

    # Engine calls answer engine_failed immediately — no hang. (Bypass
    # DaemonClient.call's loading-absorption by checking the raw reply.)
    r = a.call("doc_new", {"name": "doomed"})
    assert r.get("_is_error") is True
    assert r.get("code") == "engine_failed"

    # Daemon-level methods still work and the daemon drains/stops cleanly.
    assert a.call("ping").get("ok") is True
    assert a.call("daemon_drain").get("ok") is True
    a.close()
    assert _wait_pid_gone(pid), "engine-failed daemon must still exit cleanly"


# ----------------------------------------- non-destructive client version check


@pytest.mark.skipif(sys.platform == "win32", reason="wrapper-script trick is POSIX-only")
def test_client_stale_version_does_not_stop_live_gui(scratch_daemon, monkeypatch, tmp_path):
    """A mismatched on-disk version must not hard-stop a GUI's unsaved work."""
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(HOSTD))
    gui = DaemonClient()
    gui._hello = lambda: gui._call_raw(
        "hello", {"client": "gui", "pid": os.getpid(), "proto": 1}
    )
    gui.connect()
    pid = _pid(gui)
    scratch_daemon.append(pid)
    doc = gui.call("doc_new", {"name": "unsaved-version-check"})["doc_id"]
    assert gui.call("doc_apply_ops", {"doc_id": doc, "ops": BOX_OPS})["revision"] == 1

    wrapper = tmp_path / "chudware-hostd"
    wrapper.write_text(
        "#!/bin/sh\n"
        'if [ "$1" = "--version" ]; then echo "chudware-hostd fake-newer-build"; exit 0; fi\n'
        f'exec "{HOSTD}" "$@"\n'
    )
    wrapper.chmod(0o755)
    monkeypatch.setenv("CHUDWARE_HOSTD_BIN", str(wrapper))
    newcomer = DaemonClient()
    try:
        newcomer.connect()
        assert _pid(newcomer) == pid
        assert gui.call("daemon_status")["draining"] is False
        tree = gui.call("doc_tree", {"doc_id": doc})
        assert not tree.get("_is_error"), tree
        assert "b1" in json.dumps(tree)
        assert daemon_bridge._pid_alive(pid)
    finally:
        newcomer.close()
        gui.close()


# ------------------------------------------------------ (d) huge payloads


def test_multi_mb_payload_roundtrip(scratch_daemon):
    a = DaemonClient()
    a.connect()
    scratch_daemon.append(_pid(a))

    # Request direction: a 3 MB params line must cross the socket intact and
    # come back as a clean unknown-method error (not a framing corruption/hang).
    blob = "x" * (3 * 1024 * 1024)
    r = a.call("definitely_not_a_method", {"blob": blob})
    assert r.get("_is_error") is True
    # The connection survives the oversized exchange.
    assert a.call("ping").get("ok") is True

    # Response direction: a doc tree with a few hundred sketch entities round-
    # trips (doc_apply_ops in, doc_tree out) without truncation.
    doc = a.call("doc_new", {"name": "bulk"})["doc_id"]
    entities = []
    for i in range(400):
        x = float(5 * i)
        entities.append({"id": f"e{i + 1}", "type": "line", "construction": False,
                         "p1": [x, 0.0], "p2": [x + 2.0, 3.0]})
    ops = [{"op": "add_feature",
            "feature": {"type": "sketch", "name": "s1",
                        "params": {"entities": entities, "constraints": []},
                        "refs": {"plane": "plane.top"}}}]
    r2 = a.call("doc_apply_ops", {"doc_id": doc, "ops": ops})
    assert r2.get("_is_error") is None, r2
    tree = a.call("doc_tree", {"doc_id": doc})
    assert tree.get("_is_error") is None
    dumped = str(tree)
    assert dumped.count("line") >= 400, "doc tree lost sketch entities in transit"
    a.close()


# ---------------------------------------------------- (e) connect churn / fds


@pytest.mark.skipif(not os.path.isdir("/proc"), reason="/proc fd accounting is Linux-only")
def test_rapid_connect_churn_no_fd_leak(scratch_daemon):
    a = DaemonClient()
    a.connect()
    pid = _pid(a)
    scratch_daemon.append(pid)
    fd_dir = Path(f"/proc/{pid}/fd")

    def fds() -> int:
        return len(list(fd_dir.iterdir()))

    # Warm-up: the first RPC lazily spins up the engine/worker (one-time fd cost —
    # worker pipes, libchudware threads); take the baseline AFTER that settles so the
    # assertion measures the churn, not the init.
    warm = DaemonClient()
    warm.connect()
    assert warm.call("ping").get("ok") is True
    warm.close()
    time.sleep(1.0)

    baseline = fds()
    for _ in range(50):
        c = DaemonClient()
        c.connect()
        assert c.call("ping").get("ok") is True
        c.close()

    # Disconnect handling is asynchronous (per-client thread teardown).
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        if a.call("daemon_status").get("clients") == 1 and fds() <= baseline + 3:
            break
        time.sleep(0.2)
    assert a.call("daemon_status").get("clients") == 1, "clients table must drain"
    assert fds() <= baseline + 3, f"fd leak: baseline={baseline} now={fds()}"
    a.close()


# ------------------------------------------------------- (f) non-ASCII Windows user folder


@pytest.mark.skipif(sys.platform != "win32", reason="ANSI code pages are Windows-only")
@pytest.mark.parametrize("user", ["J\u00fcrgen", "\u5c71\u7530", "\u0141ukasz \u0418\u0432\u0430\u043d"],
                         ids=["cp1252", "cjk", "mixed"])
def test_daemon_runs_under_a_non_ascii_profile(scratch_daemon, monkeypatch, tmp_path, user):
    appdata = tmp_path / user / "Roaming"
    monkeypatch.setenv("APPDATA", str(appdata))
    c = DaemonClient()
    c.connect()
    pid = _pid(c)
    scratch_daemon.append(pid)
    assert c.call("ping").get("ok") is True
    state = appdata / "Chudware"
    assert [p.read_text().strip() for p in state.glob("hostd-*.pid")] == [str(pid)]
    assert list((state / "logs").glob("hostd.log*")), sorted(p.name for p in state.iterdir())
    c.close()
