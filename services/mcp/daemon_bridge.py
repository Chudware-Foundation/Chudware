"""Client for the shared engine-host daemon (chudware-hostd).

The Python mirror of services/ipc/ipc_client.cpp: connect-or-spawn against the
instance-key socket, newline-delimited JSON-RPC, one outstanding request per
connection (Lock-serialized). Calling threads own separate lazy connections, all
sharing one process writer identity. core_bridge
routes through here BY DEFAULT since the Phase-8 flip (unset or
CHUDWARE_ENGINE_DAEMON=1; only an explicit =0 selects the legacy in-process
path), keeping its call() signature so the ~200 tool call sites never change.

Semantics preserved vs the legacy in-process ctypes path:
  * call() BLOCKS with no client timeout (solves run minutes; ctypes had none).
  * The engine loads asynchronously in the daemon; a {"code":"loading"} reply is
    absorbed here by polling daemon_status until ready (bounded), so callers
    still see the old "load blocks until done" behavior.
  * A lost reply is outcome-unknown: never replay that RPC. Only a subsequent
    explicit call reconnects; callers must recover document identity explicitly.
  * Daemon push events (doc.changed etc., Phase 3) buffer in-process; MCP tool
    layers drain them via poll_events() to surface _foreign_edits notes.
  * A draining hostd (engine rebuilt on disk, or a stop) refuses independent new
    clients with a daemon_draining hello error -> DaemonDraining. One daemon serves each binary
    path, so no successor can start beside it; core_bridge never falls back to an
    in-process engine on this refusal.

Discovery mirrors ipc_discovery.cpp / ipc_discovery_win.cpp and engine_backend.cpp's
hostdBinHint() — keep them in sync:
  binary = $CHUDWARE_HOSTD_BIN, else the first existing candidate of
           resolve_hostd_bin(): the hostd beside the GUI executable (the staged
           $CHUDWARE_DIST payload, then a dev host build dir) before the core dev
           trees the C++ client walks up to. Every client of one machine must name
           the SAME binary, or its key below differs and a second daemon starts.
  key    = $CHUDWARE_INSTANCE_KEY (unless a Linux package's launcher generated it, see
           socket_path()) or fnv1a64(realpath(hostd binary))
           (Windows: fnv1a64 of the resolved path LOWERCASED — NTFS is
           case-insensitive and the C++ side lowercases before hashing)
  POSIX  = $CHUDWARE_HOSTD_SOCKET or $XDG_RUNTIME_DIR/chudware/hostd-<key>.sock
           (without XDG_RUNTIME_DIR: /run/user/<uid>/chudware/ when it is ours, else
           /tmp/chudware-<uid>/)
  win32  = $CHUDWARE_HOSTD_PIPE/$CHUDWARE_HOSTD_SOCKET or
           \\\\.\\pipe\\chudware-hostd-<SID>-<key>

Windows transport choice (documented per the Phase 6 plan): the pipe is opened
with the plain builtin ``open(path, 'r+b', buffering=0)``. CPython never
shipped AF_UNIX on Windows, but a duplex byte-mode named pipe behaves as a
regular file handle: unbuffered ``write()`` maps to WriteFile, ``read(n)`` maps
to ReadFile and blocks until >=1 byte then returns what is available — exactly
the recv()-shaped semantics ``_read_msg`` needs. A ctypes CreateFileW path
(for overlapped/timeout control) is deliberately NOT used: call() has no client
timeout by design (solves run minutes), so blocking reads are the contract, and
the simple route has no handle-lifetime or GIL-during-Overlapped pitfalls.
The one edge open() cannot express is ERROR_PIPE_BUSY: between hostd accepting a
client and creating the next instance, open() fails with EINVAL (the CRT's mapping
of error 231). ``_PipeIO`` waits that out with WaitNamedPipeW, as the native client
does (services/ipc/ipc_transport_win.cpp), so a busy pipe is never mistaken for a
missing daemon.
"""
from __future__ import annotations

import contextlib
import functools
from contextvars import ContextVar
import json
import os
import platform
import socket
import stat
import subprocess
import sys
import threading
from services.agent.request_context import current_context, in_cell, owner_key
import time
import uuid
from pathlib import Path
from typing import Iterator, Optional


class DaemonError(RuntimeError):
    """Transport-level daemon failure (connect/spawn/protocol)."""


class DaemonCancelled(DaemonError):
    """The tool call was stopped before a connection existed.

    A Stop says nothing about whether hostd is up, so core_bridge raises it as CoreError
    ``cancelled`` and never treats it as a reason to start a private in-process engine.
    """


class DaemonSpawnBlocked(DaemonError):
    """An earlier spawn of hostd failed and its retry cooldown is still running.

    No new connect was attempted, so this is not fresh evidence about hostd; core_bridge
    reports it without demoting to a private in-process engine.
    """


class DaemonSessionLost(DaemonError):
    """The established engine connection is unusable; never switch engines."""

    code = "engine_connection_lost"

    def __init__(self, message: str, method: str, outcome: str = "unknown"):
        super().__init__(
            f"{method}: engine connection lost; outcome {outcome}. {message}"
        )
        self.detail = {"method": method, "outcome": outcome, "retryable": False}


def _restart_step(call: str) -> str:
    """*call* for a client that has restart_engine; what to tell the user for the in-app
    agent, which runs under hostd and is never given that tool."""
    if agent_turn_active():
        return "tell the user the engine needs a restart (tray: Quit, or restart Chudware)"
    return call


class DaemonDraining(DaemonError):
    """hostd refused this new client because it drains (see Server::admitWhileDraining).

    One daemon serves each hostd binary path, so no successor can start until the
    draining daemon exits. This is never a reason to start a private in-process
    engine: core_bridge raises it as CoreError ``daemon_draining``.
    """

    code = "daemon_draining"

    def __init__(self, refusal: dict):
        detail = {k: v for k, v in refusal.items() if k not in ("_is_error", "event")}
        detail["code"] = self.code
        reason = str(detail.get("reason") or "")
        pid = detail.get("daemon_pid")
        who = f"chudware-hostd (pid {pid})" if pid else "chudware-hostd"
        if reason == "stale_binary":
            changed = Path(str(detail.get("changed_path") or "")).name or "an engine binary"
            active = detail.get("active_clients")
            sessions = f"its {active} active session(s)" if active is not None else "its open sessions"
            text = (
                f"{who} is draining after an engine rebuild ({changed} changed on disk). "
                f"It refuses new clients until {sessions} end. "
                f"To load the new engine now, {_restart_step('call restart_engine()')}. "
                "Do not set CHUDWARE_ENGINE_DAEMON=0: an in-process engine does not share documents."
            )
        elif reason:
            text = " ".join(str(part) for part in (
                f"{who} is draining ({reason}) and refuses new clients.",
                detail.get("message") or "",
                detail.get("hint") or "",
            ) if part)
        else:
            # The daemon.draining event alone names no reason (a daemon that closed the
            # connection before it answered hello).
            text = (
                f"{who} is draining after an engine rebuild or a stop request, and refuses "
                "new clients. Wait until it exits, or "
                f"{_restart_step('call restart_engine() to replace it now')}."
            )
        super().__init__(text)
        self.detail = detail


def _fnv1a64_hex(s: str) -> str:
    # Offset basis MUST byte-match chudware_ipc::fnv1aHex (services/ipc/ipc_discovery.cpp),
    # which — like every other FNV site in the C++ tree — uses 1469598103934665603
    # (the textbook 14695981039346656037 with its last digit dropped). It's a
    # rendezvous protocol constant: agreement with the deployed binaries is what
    # matters, not textbook correctness. Using the standard basis here made the
    # MCP compute a different hostd socket than the GUI/daemon, splitting the
    # world into two engines and silently killing live doc mirroring.
    h = 1469598103934665603
    for b in s.encode():
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"


@functools.lru_cache(maxsize=None)
def _kernel32_pipe_calls():
    """(PeekNamedPipe, CancelIoEx), bound once: every call() peeks the pipe, and loading
    kernel32 and building the function pointers again each time cost ~20 us per peek."""
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    peek = kernel32.PeekNamedPipe
    peek.argtypes = (wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
                     wintypes.LPDWORD, wintypes.LPDWORD, wintypes.LPDWORD)
    cancel = kernel32.CancelIoEx
    cancel.argtypes = (wintypes.HANDLE, wintypes.LPVOID)
    return peek, cancel


class _PipeIO:
    """socket-shaped adapter over a Windows named-pipe file handle so
    DaemonClient's wire I/O is transport-agnostic (see module docstring for why
    plain open() is the chosen transport)."""

    BUSY_WAIT_S = 2.0

    def __init__(self, path: str) -> None:
        import ctypes
        import errno
        import msvcrt
        deadline = time.monotonic() + self.BUSY_WAIT_S
        while True:
            try:
                self._f = open(path, "r+b", buffering=0)
                break
            except OSError as e:
                # EINVAL is ERROR_PIPE_BUSY: hostd is listening but has not created the
                # next instance yet. WaitNamedPipeW returns at once when the pipe does
                # not exist, so a dead daemon still fails fast.
                remaining_ms = int((deadline - time.monotonic()) * 1000)
                if e.errno != errno.EINVAL or remaining_ms <= 0:
                    raise
                if not ctypes.windll.kernel32.WaitNamedPipeW(ctypes.c_wchar_p(path), remaining_ms):
                    raise
        self._handle = msvcrt.get_osfhandle(self._f.fileno())
        self._state = threading.Lock()
        self._busy = 0
        self._aborted = False

    @contextlib.contextmanager
    def _io(self):
        with self._state:
            if self._aborted:
                raise BrokenPipeError("pipe aborted")
            self._busy += 1
        try:
            yield
        finally:
            with self._state:
                self._busy -= 1

    def abort(self) -> None:
        """Fail the transfer another thread is blocked in, and every later one.

        close() cannot do this: on a synchronous handle it waits for that transfer to end.
        """
        cancel = _kernel32_pipe_calls()[1]
        with self._state:
            self._aborted = True
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:  # a transfer may still be on its way into the kernel
            with self._state:
                if not self._busy:
                    return
                cancel(self._handle, None)
            time.sleep(0.005)

    def sendall(self, data: bytes) -> None:
        with self._io():
            self._f.write(data)

    def recv(self, n: int) -> bytes:
        # Raw ReadFile: blocks until at least one byte, returns up to n. A
        # server-side close raises BrokenPipeError (ERROR_BROKEN_PIPE) — map to
        # the b"" EOF convention _read_msg expects from sockets.
        try:
            with self._io():
                return self._f.read(n) or b""
        except (BrokenPipeError, OSError):
            return b""

    def recv_nowait(self, n: int) -> bytes:
        """recv() that raises BlockingIOError instead of waiting. Bytes the server wrote
        before it closed are still returned first; then b""."""
        import ctypes
        from ctypes import wintypes
        peek = _kernel32_pipe_calls()[0]
        available = wintypes.DWORD()
        if not peek(self._handle, None, 0, None, ctypes.byref(available), None):
            return b""  # ERROR_BROKEN_PIPE: closed and drained
        if not available.value:
            raise BlockingIOError
        return self.recv(min(n, available.value))

    def close(self) -> None:
        try:
            self._f.close()
        except OSError:
            pass


def _repo_root() -> Path:
    # .../services/mcp/daemon_bridge.py -> repo root (also correct for the
    # installed services/mcp/ package layout, where core/ sits beside it).
    return Path(__file__).resolve().parent.parent.parent


def _hostd_candidates() -> list[Path]:
    """Ordered hostd locations, mirroring the C++ client.

    engine_backend.cpp hostdBinHint() takes the hostd BESIDE the GUI executable first
    (the installed payload; a dev host build that carries its own daemon), and only then
    walks up from the executable to the dev tree ``core/build-occt-linux`` (per-platform
    name below). ``$CHUDWARE_DIST`` is the staged payload directory. ``core/build-linux``
    is the gate/CI build target, which the C++ client never selects; it ranks last.
    """
    exe = "chudware-hostd.exe" if sys.platform == "win32" else "chudware-hostd"
    root = _repo_root()
    out: list[Path] = []
    if dist := os.environ.get("CHUDWARE_DIST"):
        out.append(Path(dist) / exe)
    if sys.platform == "win32":
        # The staged payload FIRST: it is the hostd beside the GUI executable, so MCP
        # agents and the GUI share one daemon (the instance key is the binary path) and
        # agents run the engine that was last restaged. host/build-win used to lead and
        # is an older tree: HERC rover agents ran a 4-day-old engine on a daemon of
        # their own while the GUI used dist/Chudware.
        out.append(root / "dist" / "Chudware" / exe)
        out.append(root / "build" / "windows-occt" / "bin" / exe)  # windows-occt preset
        out.append(root / "host" / "build-win" / "bin" / exe)
        out.append(root / "core" / "build" / "bin" / exe)  # build.bat / MSVC preset dir
    elif sys.platform == "darwin":
        arch = "arm64" if platform.machine() in ("arm64", "aarch64") else "x86_64"
        # engine_backend.cpp hostdBinHint(): build.sh names the mac dev tree by architecture.
        out.append(root / "core" / f"build-occt-macos-{arch}" / "bin" / exe)
    else:
        out.append(root / "host" / "build-linux" / "bin" / exe)
        out.append(root / "host" / "build-cef" / "bin" / exe)
        out.append(root / "core" / "build-occt-linux" / "bin" / exe)
        out.append(root / "core" / "build-linux" / "bin" / exe)
    return out


def resolve_hostd_bin() -> Optional[Path]:
    """Locate the chudware-hostd binary: ``$CHUDWARE_HOSTD_BIN``, else the first existing
    executable of :func:`_hostd_candidates`."""
    if p := os.environ.get("CHUDWARE_HOSTD_BIN"):
        return Path(p)
    for cand in _hostd_candidates():
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return None


# Where the Linux .deb/.rpm puts the app (packaging/linux/build_linux_packages.sh).
_INSTALLED_HOSTD = Path("/opt/chudware/usr/bin/chudware-hostd")


def _client_hostd_bin() -> Optional[Path]:
    """The hostd a live client attaches to: :func:`resolve_hostd_bin`, else another that exists.

    A client config can outlive the build tree its ``CHUDWARE_HOSTD_BIN`` names. Such a
    client then uses the first candidate that exists, and last the installed app's hostd.
    An isolated instance (its own key or socket) never leaves the binary it was given: a
    release engine ignores both overrides, so it would attach to the user's app."""
    hostd = resolve_hostd_bin()
    if hostd and (os.access(hostd, os.X_OK) or daemon_socket_alive(hostd)):
        return hostd
    key = os.environ.get("CHUDWARE_INSTANCE_KEY")
    if (os.environ.get("CHUDWARE_HOSTD_SOCKET") or os.environ.get("CHUDWARE_HOSTD_PIPE")
            or (key and key != os.environ.get("CHUDWARE_LAUNCHER_KEY"))):
        return hostd
    installed = [_INSTALLED_HOSTD] if sys.platform.startswith("linux") else []
    for cand in [*_hostd_candidates(), *installed]:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return hostd


def _no_hostd_message() -> str:
    tried = [p for p in (os.environ.get("CHUDWARE_HOSTD_BIN"),) if p]
    tried += [str(p) for p in _hostd_candidates()]
    if sys.platform.startswith("linux"):
        tried.append(str(_INSTALLED_HOSTD))
    return ("chudware-hostd binary not found. Tried: " + ", ".join(tried)
            + ". Build it (./build.sh core), install Chudware, or set CHUDWARE_HOSTD_BIN.")


def socket_path(hostd_bin: Optional[Path]) -> Optional[str]:
    """The daemon endpoint: unix-socket path on POSIX, \\\\.\\pipe\\... name on
    win32 (transport-neutral name, matching ipc_discovery's socketPath())."""
    if sys.platform == "win32":
        if p := os.environ.get("CHUDWARE_HOSTD_PIPE"):
            return p
    if p := os.environ.get("CHUDWARE_HOSTD_SOCKET"):
        return p
    key = os.environ.get("CHUDWARE_INSTANCE_KEY")
    # A Linux package's AppRun generates a key that only names the engine's saved state. Its
    # release engine takes no key from the environment: it listens at the path-derived one.
    if not key or key == os.environ.get("CHUDWARE_LAUNCHER_KEY"):
        if not hostd_bin:
            return None
        resolved = str(Path(hostd_bin).resolve())
        if sys.platform == "win32":
            resolved = resolved.lower()  # NTFS case-insensitive; C++ side lowercases too
        key = _fnv1a64_hex(resolved)
    if sys.platform == "win32":
        from services.ipc.windows_pipe import current_user_sid
        try:
            sid = current_user_sid()
        except OSError as exc:
            raise DaemonError(f"Windows user identity unavailable: {exc}") from exc
        return f"\\\\.\\pipe\\chudware-hostd-{sid}-{key}"
    if xdg := os.environ.get("XDG_RUNTIME_DIR"):
        return f"{xdg}/chudware/hostd-{key}.sock"
    # No XDG_RUNTIME_DIR (common for agent-spawned processes): fall back to the
    # canonical /run/user/<uid> BEFORE /tmp so every client resolves the SAME
    # directory as desktop-launched ones — otherwise two "singleton" daemons
    # coexist on different sockets. Mirrors ipc_discovery.cpp runtimeDir().
    run_user = f"/run/user/{os.getuid()}"
    try:
        st = os.lstat(run_user)
        if stat.S_ISDIR(st.st_mode) and st.st_uid == os.getuid():
            return f"{run_user}/chudware/hostd-{key}.sock"
    except OSError:
        pass
    from services.paths import owned_tmp_dir
    fallback = owned_tmp_dir()
    return f"{fallback}/hostd-{key}.sock" if fallback else None


def _pid_alive(pid: int) -> bool:
    """Liveness for a daemon pid, treating a ZOMBIE as dead. The daemon is
    spawned as OUR direct child (single fork + setsid), so after it exits it
    lingers as a zombie until reaped — os.kill(pid, 0) alone would report it
    alive forever. POSIX only (the Windows path polls the pipe name instead)."""
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except (ProcessLookupError, PermissionError):
        return False
    try:
        with open(f"/proc/{pid}/stat", encoding="utf-8") as f:
            if f.read().rsplit(")", 1)[-1].split()[0] == "Z":
                try:
                    os.waitpid(pid, os.WNOHANG)  # reap if it's our child
                except ChildProcessError:
                    pass
                return False
    except OSError:
        pass  # no /proc (macOS): fall through to "alive"; bounded by the deadline
    return True


_DISK_BUILD_ID_CACHE: dict = {}  # str(path) -> (mtime_ns, build_id)
_STALE_WARNING_LOCK = threading.Lock()
_LAST_STALE_WARNING: tuple[str, str] | None = None


def _disk_build_id(hostd: Optional[Path]) -> str:
    """Build id of the hostd binary ON DISK (`chudware-hostd --version` prints
    "chudware-hostd <git-describe id>"). Cached per (path, mtime) so the subprocess
    runs once per binary change per process — steady-state connects are free.
    Returns "" on any failure (treated as not-stale). Compared against
    hello.git_rev, the RUNNING daemon's id, for a non-destructive warning."""
    if not hostd:
        return ""
    try:
        key = str(hostd)
        mtime = os.stat(key).st_mtime_ns
        hit = _DISK_BUILD_ID_CACHE.get(key)
        if hit and hit[0] == mtime:
            return hit[1]
        out = subprocess.run([key, "--version"], capture_output=True,
                             encoding="utf-8", errors="replace",
                             timeout=10).stdout.strip()
        bid = out.split()[-1] if out else ""
        _DISK_BUILD_ID_CACHE[key] = (mtime, bid)
        return bid
    except Exception:
        return ""


def daemon_socket_alive(hostd_bin: Optional[Path] = None) -> bool:
    """Cheap liveness probe — used by the legacy path's mode-divergence warning."""
    sp = socket_path(hostd_bin or _client_hostd_bin())
    if not sp:
        return False
    if sys.platform == "win32":
        # A named pipe exists exactly while a server instance is listening.
        return os.path.exists(sp)
    try:
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(0.25)
        s.connect(sp)
        s.close()
        return True
    except OSError:
        return False


# Every hostd we ever spawn, so exited children (e.g. flock-singleton race
# losers) get reaped instead of lingering as zombies in this process — 12 such
# zombies were observed parented to MCP servers (2026-07-11 perf audit).
_SPAWNED: list = []
# The hostd this process last started per endpoint, so a later connect waits for one that is
# still checking its files instead of starting another on the same disk.
_SPAWNED_AT: dict = {}


def _reap_spawned() -> None:
    _SPAWNED[:] = [p for p in _SPAWNED if p.poll() is None]


def _watch_spawned(p: "subprocess.Popen") -> "subprocess.Popen":
    """Track a spawned hostd AND reap it the moment it exits. The polling
    _reap_spawned() only runs on the next connect, so a flock-race loser or a
    drained daemon used to sit <defunct> in this process for its whole life;
    a dedicated wait() thread collects it immediately."""
    _SPAWNED.append(p)
    threading.Thread(target=p.wait, name="chudware-hostd-reaper", daemon=True).start()
    return p


def _hostd_env(hostd: Path) -> dict:
    """The environment to start ``hostd`` with.

    An installed Linux package's hostd finds its libraries only through the
    ``LD_LIBRARY_PATH`` its AppRun sets. A client that was not started by AppRun must set
    the same one, or the daemon starts but can never load the engine."""
    env = dict(os.environ)
    root = Path(hostd).resolve().parent.parent
    lib = root / "lib"
    if not sys.platform.startswith("linux") or not (
            (root.parent / "AppRun").is_file() and (lib / "libchudware.so").is_file()):
        return env
    paths = [p for p in env.get("LD_LIBRARY_PATH", "").split(":") if p]
    if str(lib) in paths:
        return env
    paths.insert(0, str(lib))
    # The bundled C++ runtime, unless the system's is newer (same rule as AppRun).
    system = 0
    for d in ("/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu", "/usr/lib64", "/lib64",
              "/usr/lib"):
        if (so := Path(d) / "libstdc++.so.6").exists():
            number = so.resolve().name.rpartition(".so.6.0.")[2]
            system = int(number) if number.isdigit() else 0
            break
    for cxxrt in sorted(lib.glob("cxxrt-*")):
        number = cxxrt.name.rpartition("-")[2]
        if number.isdigit() and system <= int(number):
            paths.insert(0, str(cxxrt))
    env["LD_LIBRARY_PATH"] = ":".join(paths)
    return env


def _spawn_hostd_detached(hostd: Path) -> "subprocess.Popen":
    """Launch the daemon so it outlives this client.

    POSIX: start_new_session detaches enough for a daemon that self-manages via
    its own flock singleton; an orphaned child reparents to init.

    Windows: DETACHED_PROCESS (no console) + CREATE_NEW_PROCESS_GROUP, and try
    CREATE_BREAKAWAY_FROM_JOB first — MCP under Claude Code often runs inside a
    KILL_ON_JOB_CLOSE Job Object, and a daemon left inside it dies with the
    agent session (plan Top-risk 1). If the job denies breakaway
    (PermissionError / ERROR_ACCESS_DENIED), retry contained with a loud
    warning: autosave bounds the loss and the next client respawns."""
    if sys.platform == "win32":
        # CREATE_DEFAULT_ERROR_MODE: Claude Code (libuv) runs with SEM_NOGPFAULTERRORBOX,
        # which children inherit; with it a hostd crash leaves no WER event, no dump and
        # no log line — the daemon just vanishes. The daemon gets the default mode.
        flags = (subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
                 | subprocess.CREATE_DEFAULT_ERROR_MODE)
        CREATE_BREAKAWAY_FROM_JOB = 0x01000000
        try:
            p = subprocess.Popen([str(hostd)], creationflags=flags | CREATE_BREAKAWAY_FROM_JOB,
                                 close_fds=True, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return _watch_spawned(p)
        except OSError:
            print(
                "[daemon_bridge] WARNING: job breakaway denied — chudware-hostd will die "
                "with this process's Job Object (e.g. when the agent session ends). "
                "Start the Chudware GUI first for a durable daemon.",
                file=sys.stderr,
            )
            p = subprocess.Popen([str(hostd)], creationflags=flags, close_fds=True,
                                 stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL)
            return _watch_spawned(p)
    p = subprocess.Popen(
        [str(hostd)],
        start_new_session=True,
        env=_hostd_env(hostd),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return _watch_spawned(p)


# hostd's exit status when the installed payload fails its integrity check
# (core/security/integrity.h kIntegrityFailureExitCode). Another spawn cannot fix that.
HOSTD_INTEGRITY_FAILURE_EXIT = 78


class _SpawnGate:
    """The spawn cooldown, shared by every DaemonClient in this process.

    The bridge makes a client per calling thread and per pooled connection, so a gate on
    each client let every new one fork its own hostd: against a daemon that cannot start,
    a busy server forked dozens. Once any spawn here has failed, every client waits.
    """

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.block_until = 0.0  # monotonic deadline; 0 = spawning allowed
        self.fail_streak = 0

    def remaining(self) -> float:
        with self._lock:
            return self.block_until - time.monotonic()

    def note_failed(self, cooldown_s: float, max_s: float, *, at_least_s: float = 0.0) -> float:
        with self._lock:
            self.fail_streak += 1
            wait = max(min(cooldown_s * 2 ** (self.fail_streak - 1), max_s), at_least_s)
            self.block_until = time.monotonic() + wait
            return wait

    def clear(self) -> None:
        with self._lock:
            self.block_until = 0.0
            self.fail_streak = 0


_SPAWN_GATE = _SpawnGate()


class DaemonClient:
    """One connection to chudware-hostd. Thread-safe; never replays a lost reply."""

    ENGINE_READY_BUDGET_S = 300.0  # cold OCCT load headroom
    # Spawn gate (see connect()): once a spawn+connect cycle has failed, refuse to
    # fork another hostd until this window closes, doubling per consecutive
    # failure. 5 s is long enough that a tool-call loop can't out-run it, 60 s
    # short enough that a user who fixes the cause isn't locked out for long.
    SPAWN_COOLDOWN_S = 5.0
    SPAWN_COOLDOWN_MAX_S = 60.0
    # How long a live spawned daemon may take to bind its endpoint before the rendezvous
    # counts as broken. The startup payload integrity check hashes every executable/library
    # (~800 MB) BEFORE the endpoint binds, on Windows under Defender's on-read scan:
    # measured 5.8-6.4 s cold on the dev box (2026-11-13), so the old 5 s bound failed
    # every cold spawn ("hostd rendezvous broken", then a spawn cooldown) — the
    # "chudware-hostd failed to start" errors the HERC rover agents hit. The first start
    # after an install scans every file for the first time: 68-85 s on the dev box with
    # three engines starting at once (2026-12-21), so 25 s failed the first agent turn.
    SPAWN_BIND_GRACE_S = 150.0
    CONNECT_BUDGET_S = 160.0
    # The kind this connection's hello declares. hostd fixes a connection's kind at its
    # first hello, so a test that stands in for another client sets it before connect().
    client_kind = "mcp"

    def __init__(self, *, writer_group: str = "", agent_run_scope: str = "") -> None:
        self.writer_group = writer_group
        self.agent_run_scope = agent_run_scope
        self.owner = owner_key()
        self._lock = threading.Lock()
        self._socket_guard = threading.Lock()
        self._aborted = False
        # AF_UNIX socket on POSIX, _PipeIO on win32 (same sendall/recv/close shape).
        self._sock: Optional[object] = None
        self._buf = bytearray()
        self._buf_start = 0  # first unconsumed byte
        self._buf_scan = 0  # first byte not yet searched for a newline
        self._next_id = 1
        self._events: list[dict] = []
        self.server_info: dict = {}
        self._sock_path: Optional[str] = None
        self._session_established = False

    # ---------------------------------------------------------------- connect

    def connect(self, spawn: bool = True, budget_s: Optional[float] = None) -> None:
        try:
            self._connect(spawn, self.CONNECT_BUDGET_S if budget_s is None else budget_s)
        except DaemonDraining:
            # Nothing was dispatched and the refusal names its cause: never relabel it as
            # a lost session or a plain transport failure (core_bridge must not fall back).
            self._disconnect()
            raise
        except (DaemonError, OSError) as e:
            self._disconnect()
            if self._session_established or (
                self.writer_group == _WRITER_GROUP and _group_session_established.is_set()
            ):
                raise DaemonSessionLost(str(e), "connect", "not_dispatched") from e
            if isinstance(e, (DaemonCancelled, DaemonSpawnBlocked)):
                raise  # core_bridge must see the cause, not a generic startup failure
            raise DaemonError(str(e)) from e

    def _connect(self, spawn: bool, budget_s: float) -> None:
        if in_cell():
            owner_key()
            spawn = False  # an actor may connect only to its admitted hostd
        _reap_spawned()
        hostd = _client_hostd_bin()
        self._sock_path = socket_path(hostd)
        if not self._sock_path:
            raise DaemonError(_no_hostd_message())
        try:
            budget_s = float(os.environ.get("CHUDWARE_HOSTD_CONNECT_BUDGET_S", "") or budget_s)
        except ValueError:
            pass
        deadline = time.monotonic() + budget_s
        backoff = 0.05
        child = _SPAWNED_AT.get(self._sock_path)
        if child is not None and child.poll() is not None:
            child = None
        earlier = child is not None
        child_spawned_at = time.monotonic()
        child_gone_at = 0.0
        spawn_tried = False
        payload_refused = False
        try:
            while True:
                with self._socket_guard:
                    if self._aborted:
                        raise DaemonCancelled("CAD tool cancelled")
                try:
                    if sys.platform == "win32":
                        # FileNotFoundError = no server instance yet (spawn/retry);
                        # _PipeIO waits out ERROR_PIPE_BUSY itself, so a busy pipe
                        # neither fails an attach-only connect nor forks a second hostd.
                        s = _PipeIO(self._sock_path)
                    else:
                        s = socket.socket(socket.AF_UNIX)
                        s.connect(self._sock_path)
                    with self._socket_guard:
                        if self._aborted:
                            s.close()
                            raise DaemonCancelled("CAD tool cancelled")
                        self._sock = s
                    self._buf.clear()
                    self._buf_start = self._buf_scan = 0
                    break
                except OSError as e:
                    if not spawn:
                        raise DaemonError(f"hostd not running ({e})") from e
                    if earlier and child.poll() is not None:
                        child, earlier = None, False  # it ended: start a new one
                    if child is None:
                        # Spawn gate. call() re-enters connect(spawn=True) for EVERY
                        # RPC whose socket is None, and the budget/backoff in this
                        # loop is per-call — so an agent loop hammering MCP tools at
                        # a hostd that dies on startup used to fork a fresh daemon
                        # per tool call. Once a spawn has failed, fail the call fast
                        # until the cooldown expires instead of forking again.
                        # Attaching to a healthy daemon is never gated: this branch
                        # is only reached when the plain connect already failed.
                        left = _SPAWN_GATE.remaining()
                        if left > 0:
                            raise DaemonSpawnBlocked(
                                f"chudware-hostd failed to start "
                                f"{_SPAWN_GATE.fail_streak}x; not retrying for another "
                                f"{left:.0f}s ({e}). See "
                                "~/.local/share/Chudware/logs/hostd.log"
                            ) from e
                        if not hostd or not hostd.exists():
                            raise DaemonError(_no_hostd_message()) from e
                        spawn_tried = True
                        try:
                            child = _spawn_hostd_detached(hostd)
                        except OSError as se:
                            raise DaemonError(f"cannot spawn {hostd}: {se}") from se
                        _SPAWNED_AT[self._sock_path] = child
                        child_spawned_at = time.monotonic()
                    else:
                        # Broken-rendezvous fast-fail (observed in the wild: a daemon
                        # holds the singleton lock but serves no endpoint): our spawn
                        # EXITED (lost the lock race) and the incumbent's endpoint still
                        # refuses after a 2 s grace. A live spawn is not that: a loser
                        # exits within 5 s, so it is still checking its files.
                        now = time.monotonic()
                        exited = child.poll() is not None
                        if exited and child.returncode == HOSTD_INTEGRITY_FAILURE_EXIT:
                            payload_refused = True
                            raise DaemonError(
                                "chudware-hostd refused to start: this Chudware installation "
                                "failed its integrity check (a program file is missing or "
                                "was changed). Repair or reinstall Chudware; retrying will "
                                "not help. chudware-hostd --foreground prints which file failed."
                            ) from e
                        if exited and not child_gone_at:
                            child_gone_at = now
                        still_starting = (not exited
                                          and now - child_spawned_at > self.SPAWN_BIND_GRACE_S)
                        if still_starting:
                            raise DaemonError(
                                f"chudware-hostd is still starting after "
                                f"{now - child_spawned_at:.0f}s ({e}). The first start after an "
                                "install or update checks its program files and can take "
                                "minutes. Nothing is broken: wait a minute, then retry."
                            ) from e
                        if exited and now - child_gone_at > 2.0:
                            raise DaemonError(
                                "hostd rendezvous broken: a daemon holds the singleton "
                                f"lock but its socket is unreachable ({e}). It is wedged "
                                "or stuck shutting down; "
                                + _restart_step("call restart_engine() to stop it and start "
                                                "a fresh one")
                                + " (open documents recover from autosave), then "
                                "list_parts() for their ids."
                            ) from e
                    if time.monotonic() > deadline:
                        raise DaemonError(f"hostd spawn timed out ({e})") from e
                    time.sleep(backoff)
                    backoff = min(backoff * 2, 0.5)
        except DaemonCancelled:
            raise  # a Stop is not evidence that hostd failed to start: never arm the cooldown
        except DaemonError:
            # Only a cycle that actually forked a daemon arms the cooldown. An
            # attach-only failure (spawn=False, no binary, or the gate itself)
            # must never extend it, or the gate could never reopen.
            if spawn_tried:
                self._note_spawn_failed(payload_refused)
            raise
        # Any accepted socket — spawned or attached — proves the daemon is up, so
        # disarm the gate: a much later death should get the full 5 s window back,
        # not the remainder of a stale one. Safe by construction (the gate only
        # ever guards a path reached after a connect FAILED).
        _SPAWN_GATE.clear()
        self.server_info = self._hello()
        self._session_established = True
        if self.writer_group == _WRITER_GROUP:
            _group_session_established.set()
        self._warn_if_stale(hostd, spawn)

    def _hello(self) -> dict:
        """Send hello; a draining daemon answers with a ``daemon_draining`` refusal.

        hostd also pushes a ``daemon.draining`` event before it closes the connection,
        so a transport failure after that event is the same refusal, not a lost daemon.
        """
        try:
            params = {"client": self.client_kind, "pid": os.getpid(), "proto": 1}
            ctx = current_context()
            if ctx.get("cell"):
                params["user"] = {"id": ctx["actor_key"]}
                params["actor_key"] = ctx["actor_key"]
                params["writer_group"] = repr(owner_key())
            if self.writer_group and not ctx.get("cell"):
                params["writer_group"] = self.writer_group
            if self.agent_run_scope:
                params["agent_run_scope"] = self.agent_run_scope
            info = self._call_raw("hello", params)
        except DaemonError:
            event = self._draining_event()
            if event is not None:
                raise DaemonDraining(event) from None
            raise
        if info.get("_is_error"):
            if info.get("code") == "daemon_draining":
                raise DaemonDraining(info)
            raise DaemonError(
                f"hostd refused hello ({info.get('code') or 'error'}): "
                f"{info.get('message') or info}"
            )
        return info

    def _draining_event(self) -> Optional[dict]:
        """The ``daemon.draining`` event a refusing hostd pushed before it closed, if any.

        The send of hello can fail on the closed peer before the event was read, so
        read what is still queued on the socket first, without blocking.
        """
        sock = self._sock
        if isinstance(sock, socket.socket):
            try:
                while True:
                    chunk = sock.recv(65536, socket.MSG_DONTWAIT)
                    if not chunk:
                        break
                    self._buf.extend(chunk)
            except OSError:
                pass  # nothing queued, or the reset that follows the queued bytes
        for msg in self._events:
            if msg.get("event") == "daemon.draining":
                return msg
        return next(
            (msg for msg in self._buffered_messages()
             if msg.get("event") == "daemon.draining"),
            None,
        )

    def _note_spawn_failed(self, payload_refused: bool = False) -> None:
        """Arm/extend the process-wide spawn cooldown after a spawn+connect cycle failed.

        A payload that failed its integrity check stays broken until it is repaired, so it
        gets the longest wait at once."""
        wait = _SPAWN_GATE.note_failed(
            self.SPAWN_COOLDOWN_S, self.SPAWN_COOLDOWN_MAX_S,
            at_least_s=self.SPAWN_COOLDOWN_MAX_S if payload_refused else 0.0)
        print(
            f"[daemon_bridge] chudware-hostd spawn failed ({_SPAWN_GATE.fail_streak}x) "
            f"— refusing further spawn attempts for {wait:.0f}s",
            file=sys.stderr,
        )

    def _warn_if_stale(self, hostd: Optional[Path], spawn: bool) -> None:
        """Leave stale-engine cutover to hostd's soft watch, never stop live work."""
        if not spawn:
            return
        running = str(self.server_info.get("git_rev") or "")
        disk = _disk_build_id(hostd)
        if not running or not disk or "unknown" in (running, disk) or running == disk:
            return
        global _LAST_STALE_WARNING
        with _STALE_WARNING_LOCK:
            if _LAST_STALE_WARNING == (running, disk):
                return
            _LAST_STALE_WARNING = (running, disk)
            print(
                f"[daemon_bridge] hostd on disk is {disk}, running {running}; "
                "continuing existing work until the daemon's soft stale-binary drain.",
                file=sys.stderr,
            )

    def connected(self) -> bool:
        return self._sock is not None

    def close(self) -> None:
        with self._lock:
            self._disconnect()

    def abort(self) -> None:
        """Interrupt this lease without waiting for the RPC's held call lock."""
        with self._socket_guard:
            self._aborted = True
            sock = self._sock
            if sock is not None:
                try:
                    if isinstance(sock, socket.socket):
                        sock.shutdown(socket.SHUT_RDWR)
                    else:
                        sock.abort()
                except OSError:
                    pass

    def _disconnect(self) -> None:
        """Drop a failed connection while retaining its established-session history."""
        with self._socket_guard:
            sock, self._sock = self._sock, None
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        self._buf.clear()
        self._buf_start = self._buf_scan = 0
        self._events.clear()

    # ---------------------------------------------------------------- wire I/O

    def _buffered_messages(self) -> Iterator[dict]:
        """Inspect unread lines without consuming them, including an EOF tail."""
        start = self._buf_start
        while start < len(self._buf):
            nl = self._buf.find(b"\n", start)
            end = nl if nl >= 0 else len(self._buf)
            try:
                msg = json.loads(self._buf[start:end])
            except (json.JSONDecodeError, UnicodeDecodeError):
                pass
            else:
                if isinstance(msg, dict):
                    yield msg
            start = end + 1

    def _read_msg(self) -> dict:
        assert self._sock is not None
        while True:
            nl = self._buf.find(b"\n", self._buf_scan)
            if nl >= 0:
                if self._buf_start == 0 and nl == len(self._buf) - 1:
                    # JSON accepts the framing newline as trailing whitespace:
                    # hand off a whole reply without copying its byte array.
                    line, self._buf = self._buf, bytearray()
                    self._buf_start = self._buf_scan = 0
                else:
                    line = self._buf[self._buf_start:nl]
                    self._buf_start = self._buf_scan = nl + 1
                    if self._buf_start == len(self._buf):
                        self._buf.clear()
                        self._buf_start = self._buf_scan = 0
                    elif self._buf_start >= 65536 and self._buf_start >= len(self._buf) // 2:
                        # Compact geometrically, not once per line. Replacing the
                        # array releases the capacity of a large consumed reply.
                        self._buf = self._buf[self._buf_start:]
                        self._buf_start = self._buf_scan = 0
                try:
                    return json.loads(line)
                except json.JSONDecodeError:
                    continue  # tolerate stray lines
            self._buf_scan = len(self._buf)
            try:
                chunk = self._sock.recv(65536)
            except OSError as e:
                # e.g. ECONNRESET from a draining daemon that closed on accept.
                raise DaemonError(f"daemon connection lost ({e})") from e
            if not chunk:
                raise DaemonError("daemon connection closed")
            self._buf.extend(chunk)

    def _call_raw(self, method: str, params: dict) -> dict:
        """One round trip, lock held by caller-or-self. Raises DaemonError on
        transport failure; returns the response's result OR error payload with
        an '_is_error' marker (core_bridge maps that to CoreError)."""
        assert self._sock is not None
        rid = self._next_id
        self._next_id += 1
        req = json.dumps({"id": rid, "method": method, "params": params})
        try:
            self._sock.sendall(req.encode() + b"\n")
        except OSError as e:
            raise DaemonError(f"daemon connection lost ({e})") from e
        while True:
            msg = self._read_msg()
            if "event" in msg:
                # Bounded: nothing drains _events unless poll_events() is wired
                # up, so a chatty daemon must not grow this list forever.
                if len(self._events) >= 1000:
                    del self._events[:100]
                self._events.append(msg)
                continue
            if msg.get("id") == rid:
                if "result" in msg:
                    return msg["result"]
                err = msg.get("error") or {}
                if isinstance(err, dict):
                    err["_is_error"] = True
                    return err
                return {"_is_error": True, "message": str(err)}

    def _peer_closed_idle(self) -> bool:
        """True only when hostd announced a clean exit (idle / soft drain) and then closed this socket.

        Non-blocking: whatever the daemon pushed meanwhile (events) is appended to the
        read buffer, so _read_msg still sees it in order. An idle exit happens only when
        this client had nothing attached and nothing in flight, so reconnecting loses no
        session state. A close WITHOUT that announcement (crash, kill, hard drain) keeps
        the loud path: the next call reports the lost session and is never replayed.
        """
        sock = self._sock
        if isinstance(sock, _PipeIO):
            receive = sock.recv_nowait
        elif isinstance(sock, socket.socket) and hasattr(socket, "MSG_DONTWAIT"):
            def receive(n: int) -> bytes:
                return sock.recv(n, socket.MSG_DONTWAIT)
        else:
            return False
        closed = False
        try:
            while True:
                chunk = receive(65536)
                if not chunk:
                    closed = True
                    break
                self._buf.extend(chunk)
        except (BlockingIOError, InterruptedError):
            return False
        except OSError:
            closed = True
        if not closed:
            return False
        for msg in self._buffered_messages():
            if (msg.get("event") == "daemon.exiting"
                    and msg.get("reason") in ("idle", "drained")):
                return True
        return False

    # ---------------------------------------------------------------- public

    def refresh_server_info(self) -> dict:
        """Refresh hello metadata without changing this connection's admitted identity."""
        if self.owner != owner_key():
            raise DaemonError("not_found")
        with self._lock:
            if self._sock is not None and self._peer_closed_idle():
                self._disconnect()
            if self._sock is None:
                self.connect()
                return self.server_info
            try:
                self.server_info = self._hello()
                return self.server_info
            except DaemonDraining:
                self._disconnect()
                raise
            except (DaemonError, OSError) as e:
                self._disconnect()
                raise DaemonSessionLost(str(e), "hello", "unknown") from e

    def call(self, method: str, params: Optional[dict] = None) -> dict:
        """Blocking RPC; only an explicit loading refusal permits redispatch."""
        if self.owner != owner_key():
            raise DaemonError("not_found")
        with self._lock:
            if self._sock is not None and self._peer_closed_idle():
                # hostd idle-exited (or drained) while this connection sat between
                # calls. Nothing of this call was sent, so reconnecting is not a
                # replay; without this the next request dies on a dead socket as
                # "outcome unknown" (live: a headless turn read files for 2 min).
                self._disconnect()
            if self._sock is None:
                self.connect()
            outcome = "unknown"
            try:
                result = self._call_raw(method, params or {})
                if result.get("_is_error") and result.get("code") == "loading":
                    # hostd explicitly refused dispatch: readiness polling cannot
                    # have applied this operation, unlike a lost operation reply.
                    outcome = "not_dispatched"
                    readiness_error = self._wait_engine_ready()
                    if readiness_error is not None:
                        return readiness_error
                    outcome = "unknown"
                    result = self._call_raw(method, params or {})
                return result
            except (DaemonError, OSError) as e:
                # Even sendall failure can follow a partial/complete delivery.
                # Do not infer a restart, reissue ordinal doc_ids, or fall back
                # into an unrelated native engine. Next explicit call reconnects.
                self._disconnect()
                raise DaemonSessionLost(str(e), method, outcome) from e

    def _wait_engine_ready(self) -> Optional[dict]:
        deadline = time.monotonic() + self.ENGINE_READY_BUDGET_S
        while time.monotonic() < deadline:
            st = self._call_raw("daemon_status", {})
            state = st.get("state")
            if state == "ready":
                return None
            if state == "failed":
                return {"_is_error": True, "code": "engine_failed",
                        "message": f"engine failed to load in hostd: {st}"}
            time.sleep(0.25)
        return {"_is_error": True, "code": "engine_load_timeout",
                "message": "engine load timed out in hostd"}

    def poll_events(self) -> list[dict]:
        """Drain daemon push events buffered while reading responses."""
        with self._lock:
            out, self._events = self._events, []
            return out


# --------------------------------------------------------------- agent spawn
#
# Mission DAG execution remains in the calling MCP/GUI worker. Online model turns
# use the Chudcode session host; services.worker_main is a separate GUI child.
# spawn_agent_worker() is the explicit daemon-supervision seam: its child survives
# client exit, dies with the daemon, and pins daemon idle-exit while running.


def agent_worker_env(extra: Optional[dict] = None) -> dict:
    """Environment for a daemon-supervised agent worker: daemon mode ON plus
    instance-key/binary/socket passthrough, so the child's own engine calls
    land on the SAME daemon that supervises it (never a second instance)."""
    env = {"CHUDWARE_ENGINE_DAEMON": "1"}
    for k in ("CHUDWARE_INSTANCE_KEY", "CHUDWARE_LAUNCHER_KEY", "CHUDWARE_HOSTD_BIN",
              "CHUDWARE_HOSTD_SOCKET"):
        v = os.environ.get(k)
        if v:
            env[k] = v
    if extra:
        env.update(extra)
    return env


def spawn_agent_worker(argv: list, mission_id: str = "", doc_id: str = "",
                       env: Optional[dict] = None) -> dict:
    """Spawn an agent worker as a supervised child of chudware-hostd.

    Returns the daemon's {child_id, pid, pgid, log} (or the error payload with
    _is_error). Stop via client().call("agent_stop", {"child_id": ..}); list
    via "agent_list"; exits arrive as {"event": "mission.exited"} pushes."""
    return client().call("agent_spawn", {
        "argv": [str(a) for a in argv],
        "env": agent_worker_env(env),
        "mission_id": mission_id,
        "doc_id": doc_id,
    })


_WRITER_GROUP = f"py-{os.getpid()}-{uuid.uuid4().hex}"
_group_session_established = threading.Event()
_clients = threading.local()
_call_connections = threading.local()
_agent_run_scope: ContextVar[str] = ContextVar("chudware_agent_run_scope", default="")


class TurnConnections:
    """Lease independent sockets to concurrent tools for one agent turn.

    RPC host-call threads are short-lived. Their exit must not detach documents
    between every pair of tools; the turn, not the thread, owns these sockets.
    Idle sockets are reused, so storage is bounded by peak concurrent CAD calls.
    """

    def __init__(self, *, agent_run_scope: str = "") -> None:
        self.owner = owner_key()
        self.agent_run_scope = agent_run_scope
        self._lock = threading.Lock()
        self._idle: list[DaemonClient] = []
        self._active: set[DaemonClient] = set()
        self._closed = False

    def acquire(self) -> DaemonClient:
        if self.owner != owner_key():
            raise DaemonError("not_found")
        with self._lock:
            if self._closed:
                raise DaemonSessionLost("agent turn has ended", "connect", "not_dispatched")
            connection = self._idle.pop() if self._idle else DaemonClient(
                writer_group=_WRITER_GROUP, agent_run_scope=self.agent_run_scope)
            self._active.add(connection)
            return connection

    def release(self, connection: DaemonClient) -> None:
        with self._lock:
            self._active.discard(connection)
            if not self._closed and not getattr(connection, "_aborted", False):
                self._idle.append(connection)
                return
        connection.close()

    def abort_active(self) -> None:
        """Retire this turn and interrupt its active calls without affecting other turns."""
        with self._lock:
            self._closed = True
            idle, self._idle = self._idle, []
            active = tuple(self._active)
            for connection in active:
                connection.abort()
        for connection in idle:
            connection.close()

    def close(self) -> None:
        # Never interrupt an in-flight mutation. Active leases close when their
        # calls unwind; new calls on this finished turn refuse before dispatch.
        with self._lock:
            self._closed = True
            idle, self._idle = self._idle, []
        for connection in idle:
            connection.close()


@contextlib.contextmanager
def turn_connection_scope(pool: TurnConnections | None, cancellation=None):
    """Install a lazy, independently cancellable call lease."""
    previous = getattr(_call_connections, "lease", None)
    if pool is None or (previous is not None and previous[0] is pool):
        yield
        return
    lease = [pool, None, cancellation]
    _call_connections.lease = lease
    scope_token = _agent_run_scope.set(pool.agent_run_scope)
    try:
        yield
    finally:
        _agent_run_scope.reset(scope_token)
        _call_connections.lease = previous
        if lease[1] is not None:
            if callable(getattr(cancellation, "detach_connection", None)):
                cancellation.detach_connection(lease[1])
            pool.release(lease[1])


def current_turn_lease():
    """Capture the current thread's pool and cancellation for a child worker."""
    lease = getattr(_call_connections, "lease", None)
    return (lease[0], lease[2]) if lease is not None else None


def current_agent_run_scope() -> str:
    return _agent_run_scope.get()


def agent_turn_active() -> bool:
    """True inside an agent turn's connection lease (``turn_connection_scope``) or a hostd
    cell. Such a call must never be served by a private in-process engine."""
    return in_cell() or getattr(_call_connections, "lease", None) is not None


class _ThreadClient:
    """Thread-local owner: release its socket when the calling thread exits."""

    def __init__(self) -> None:
        self.owner = owner_key()
        self.agent_run_scope = current_agent_run_scope()
        self.value = DaemonClient(writer_group=_WRITER_GROUP,
                                  agent_run_scope=self.agent_run_scope)

    def __del__(self) -> None:
        # Interpreter finalization clears hung daemon threads' locals too; their
        # client lock can be held by a thread that will never run again, so a
        # blocking close() here deadlocked worker exit. The OS closes the fd.
        if sys.is_finalizing():
            return
        self.value.close()


def client() -> DaemonClient:
    """Current tool's leased connection, or a thread-owned standalone connection."""
    lease = getattr(_call_connections, "lease", None)
    if lease is not None:
        if lease[1] is None:
            lease[1] = lease[0].acquire()
            if callable(getattr(lease[2], "attach_connection", None)):
                lease[2].attach_connection(lease[1])
        return lease[1]
    holder = getattr(_clients, "holder", None)
    if (holder is None or holder.owner != owner_key() or
            holder.agent_run_scope != current_agent_run_scope()):
        if holder is not None:
            holder.value.close()
        holder = _clients.holder = _ThreadClient()
    return holder.value


# --------------------------------------------------------------- restart
#
# restart_engine (the agent tool) lands here. The daemon is shared with the GUI and every
# other agent, so a restart ends all their sessions; open documents come back from
# hostd's autosave and doc ids may be reissued. A daemon that does not answer is stopped
# at once: nobody can use it. One that answers is restarted only on an explicit force.

_RESTART_LOCK = threading.Lock()
# hostd's hard stop gives clients 20 s (CHUDWARE_HOSTD_DRAIN_GRACE_S) and bounds the
# rest of its shutdown by 60 s (CHUDWARE_HOSTD_SHUTDOWN_BUDGET_S); past both, kill it.
RESTART_EXIT_WAIT_S = 90.0


def _process_running(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform != "win32":
        return _pid_alive(pid)
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    k32.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    k32.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = k32.OpenProcess(0x00100000 | 0x1000, False, pid)  # SYNCHRONIZE | QUERY_LIMITED
    if not handle:
        return False
    try:
        return k32.WaitForSingleObject(handle, 0) == 0x102  # WAIT_TIMEOUT: still running
    finally:
        k32.CloseHandle(handle)


def _kill_process(pid: int) -> None:
    """Hard-kill a hostd pid that hostd itself reported (daemon_status.pid)."""
    if sys.platform != "win32":
        import signal
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
        return
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    k32.TerminateProcess.argtypes = (wintypes.HANDLE, wintypes.UINT)
    k32.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = k32.OpenProcess(0x0001, False, pid)  # PROCESS_TERMINATE
    if handle:
        try:
            k32.TerminateProcess(handle, 1)
        finally:
            k32.CloseHandle(handle)


def _hostd_cli(hostd: Path, *args: str, timeout: float) -> tuple[int, str, str]:
    flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
    try:
        p = subprocess.run([str(hostd), *args], capture_output=True,
                           encoding="utf-8", errors="replace",
                           timeout=timeout, creationflags=flags)
    except subprocess.TimeoutExpired:
        return -1, "", f"`chudware-hostd {' '.join(args)}` timed out after {timeout:.0f}s"
    except OSError as e:
        return -1, "", str(e)
    return p.returncode, p.stdout, p.stderr


def _json_tail(text: str) -> dict:
    """The JSON document a hostd control verb printed on stdout ({} if none)."""
    start = text.find("{")
    if start < 0:
        return {}
    try:
        value = json.loads(text[start:])
    except json.JSONDecodeError:
        return {}
    return value if isinstance(value, dict) else {}


def restart_daemon(*, force: bool = False) -> dict:
    """Stop the shared chudware-hostd and start a fresh one. See the section comment."""
    hostd = _client_hostd_bin()
    if not hostd or not hostd.exists():
        return {"ok": False, "code": "no_hostd", "message": _no_hostd_message()}
    if not _RESTART_LOCK.acquire(blocking=False):
        return {"ok": False, "code": "restart_in_progress",
                "message": "Another call in this server is already restarting the engine; "
                           "wait for it, then retry your call."}
    try:
        rc, out, err = _hostd_cli(hostd, "--status", timeout=20)
        status = _json_tail(out) if rc == 0 else {}
        old_pid = int(status.get("pid") or 0)
        # A draining daemon refuses new agent sessions until its old clients leave
        # (the app can keep one open for hours), so it is not a working engine either.
        if status and not force and not status.get("draining"):
            return {
                "ok": False, "code": "engine_responsive",
                "message": (
                    "The engine answers, so it was not restarted. A restart ends every "
                    "session on it (the Chudware app's and other agents') and their "
                    "in-flight edits. Retry your call. If an edit is stuck (wait_job "
                    "overdue:true), sim_cancel(job_id) ends just that edit. If the engine "
                    "keeps failing, call restart_engine(force=True)."),
                "status": {k: status.get(k) for k in ("pid", "state", "clients", "inflight",
                                                      "draining", "drain_reason")
                           if k in status},
            }
        steps = [f"status: {'responsive pid %d' % old_pid if status else 'no answer'}"]
        stop_args = ["--stop", "--force"] if force else ["--stop"]
        rc, out, err = _hostd_cli(hostd, *stop_args, timeout=30)
        stopped = _json_tail(out)
        old_pid = old_pid or int(stopped.get("pid") or 0)
        steps.append(f"stop: rc={rc} {(out.strip() or err.strip())[:300]}")
        if rc != 0 and not stopped and "no running instance" not in err:
            return {"ok": False, "code": "stop_failed", "steps": steps,
                    "message": f"chudware-hostd --stop failed: {(err or out).strip()[:400]}"}
        if old_pid:
            deadline = time.monotonic() + RESTART_EXIT_WAIT_S
            while _process_running(old_pid) and time.monotonic() < deadline:
                time.sleep(0.25)
            if _process_running(old_pid):
                _kill_process(old_pid)
                steps.append(f"pid {old_pid} still running after "
                             f"{RESTART_EXIT_WAIT_S:.0f}s: killed")
                time.sleep(1.0)
        _SPAWN_GATE.clear()  # the daemon was just replaced: spawning may work again
        connection = client()
        connection.close()
        try:
            info = connection.call("daemon_status", {})
        except DaemonError as e:
            return {"ok": False, "code": "start_failed", "steps": steps,
                    "message": f"The old engine stopped but a new one did not start: {e}"}
        new_pid = info.get("pid") if isinstance(info, dict) else None
        return {
            "ok": True, "old_pid": old_pid or None, "new_pid": new_pid,
            "state": info.get("state") if isinstance(info, dict) else None, "steps": steps,
            "note": ("Engine restarted. Doc ids may have changed: call list_parts() and use "
                     "the ids it returns. Unsaved AI work is restored from autosave; "
                     "re-check the latest edits of your part before continuing."),
        }
    finally:
        _RESTART_LOCK.release()
