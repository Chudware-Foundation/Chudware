"""services/browser/cef_client.py — Python client for the CEF host daemon.

The CEF headless fetch/download backend: instead of launching Playwright Chromium,
we drive our OWN CEF Chromium (``chudware --cef-daemon``) over a local socket. CEF is
driven through its native C++ API, without a CDP ``Runtime.enable`` handshake.
The daemon and headless implementation live in ``host/src/ui/widgets/cef/cef_daemon.cpp``
and ``host/src/ui/widgets/cef/cef_headless.cpp``. Residual Python embed/login paths
still use the Playwright-compatible driver selected by :mod:`services.browser.driver`.

Lifecycle: the daemon is lazily spawned on the first request and idle-exits when
unused. The empty profile sent by normal vendor calls selects CEF's shared
global request context; GUI cookies are imported into that same context.

Transport mirrors services/mcp/daemon_bridge.py: connect-or-spawn against a
per-binary socket key, newline-delimited JSON-RPC, one request per connection.
POSIX (AF_UNIX) only; this client does not implement Windows named pipes.
"""
from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Optional

if sys.platform != "win32":  # POSIX-only client (see module docstring)
    import fcntl

#: How long (seconds) the daemon stays up with no request before idle-exiting.
DEFAULT_IDLE_S = 120
#: Budget for a cold daemon spawn (CEF/Chromium bootstrap).
SPAWN_BUDGET_S = 30.0


_CLOSING_DAEMON_S = 5.0  # how long a daemon that is shutting down may keep hanging up


class CefDaemonError(RuntimeError):
    """Transport-level failure talking to the CEF daemon (spawn/connect/protocol).

    ``reason`` names the failure: ``browser_helper_missing``, ``browser_helper_exited``,
    ``spawn_timeout``, ``not_running``, ``offline`` or ``transport``. The message starts with it."""

    def __init__(self, message: str, reason: str = "transport") -> None:
        super().__init__(message)
        self.reason = reason


def _repo_root() -> Path:
    # services/browser/cef_client.py → repo root is three parents up.
    return Path(__file__).resolve().parents[2]


def _fnv1a64_hex(s: str) -> str:
    h = 0xCBF29CE484222325
    for b in s.encode("utf-8"):
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"


def _cef_bin_candidates() -> list[Path]:
    """Every path resolve_cef_bin() tries, in order."""
    if p := os.environ.get("CHUDWARE_BIN"):
        return [Path(p)]
    exe = "chudware.exe" if sys.platform == "win32" else "chudware"
    root = _repo_root()
    dist = os.environ.get("CHUDWARE_DIST")
    return [
        *([Path(dist) / exe] if dist else []),
        root / "host" / "build-cef" / "bin" / exe,
        root / "host" / "build-linux" / "bin" / exe,
    ]


def resolve_cef_bin() -> Optional[Path]:
    """Locate the lowercase Chudware host binary that hosts CEF. env → dist → build dirs.

    An explicit CHUDWARE_BIN is returned even when it does not exist, so the spawn
    names that path instead of a different binary."""
    if p := os.environ.get("CHUDWARE_BIN"):
        return Path(p)
    for cand in _cef_bin_candidates():
        if cand.exists():
            return cand
    return None


def _helper_missing(path: Optional[Path]) -> CefDaemonError:
    tried = [str(path)] if path else [str(p) for p in _cef_bin_candidates()]
    return CefDaemonError(
        "browser_helper_missing: The browser helper is not installed. "
        f"Tried: {', '.join(tried)}. Build the host with CEF, or set CHUDWARE_BIN to the "
        "chudware binary.", "browser_helper_missing")


def _spawn_log_path(sock: str) -> Path:
    return Path(sock).with_suffix(".spawn.log")


def _spawn_log_tail(sock: str, limit: int = 400) -> str:
    """The last ``limit`` bytes the spawned daemon wrote to stderr, or ""."""
    try:
        with open(_spawn_log_path(sock), "rb") as f:
            f.seek(0, os.SEEK_END)
            f.seek(max(0, f.tell() - limit))
            data = f.read()
    except OSError:
        return ""
    return " ".join(data.decode("utf-8", "replace").split())


def socket_path(cef_bin: Optional[Path]) -> Optional[str]:
    """The daemon endpoint (AF_UNIX path on POSIX). Keyed by the binary realpath so
    two checkouts don't collide, matching daemon_bridge's discovery scheme."""
    if p := os.environ.get("CHUDWARE_CEF_SOCKET"):
        return p
    if not cef_bin:
        return None
    key = os.environ.get("CHUDWARE_CEF_KEY") or _fnv1a64_hex(str(Path(cef_bin).resolve()))
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    if not runtime:
        from services.paths import owned_tmp_dir
        runtime = owned_tmp_dir()
        if not runtime:
            return None
    return str(Path(runtime) / "chudware" / f"cefd-{key}.sock")


def _daemon_alive(pid: int, sock: str) -> bool:
    """True if `pid` is a live `--cef-daemon` for THIS socket. Reads /proc rather than
    trusting the number, so a recycled pid can never block a legitimate spawn."""
    if pid <= 1:
        return False
    # Empty for a moment after a process starts; for good once it has ended and nobody waited for it.
    deadline = time.monotonic() + 0.2
    while True:
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmdline = f.read()
        except OSError:
            return False
        if cmdline or time.monotonic() > deadline:
            break
        time.sleep(0.002)
    argv = cmdline.split(b"\0")
    return b"--cef-daemon" in argv and sock.encode() in argv


def _spawn_daemon_detached(cef_bin: Path, sock: str, idle_s: int) -> Optional[subprocess.Popen]:
    """Launch the daemon so it outlives this client and self-manages via idle-exit.
    POSIX: start_new_session detaches; an orphaned child reparents to init.

    AT MOST ONE LIVE DAEMON PER SOCKET KEY. The agent worker is a fresh process per turn, so
    every turn that found nothing listening used to spawn its own daemon — and if the
    previous one came up wedged (Chromium's ProcessSingleton stalling CEF init is the
    measured cause) it never listened, so every later turn spawned another on top. 193 were
    found alive at once, 34 h old.

    An flock alone does not fix that: the spawns are SEQUENTIAL, minutes apart, and each one
    re-probes a socket that will never exist. So the lock file also records the pid we
    spawned, and a spawn is refused while that process is still alive — coming up slowly
    (callers wait, correct) or wedged (its own watchdog force-exits it after idle_s, then
    the next caller gets a fresh one). Self-healing and bounded either way.

    Returns the process THIS call spawned (the caller watches it for an early exit), or
    None when another spawner owns the daemon. A missing binary raises
    ``browser_helper_missing`` at once: it can never open the socket, so waiting for it
    only turned "not installed" into a 30 s "spawn timed out"."""
    if not Path(cef_bin).is_file():
        raise _helper_missing(Path(cef_bin))
    lock_path = Path(sock).with_suffix(".spawn.lock")
    # Private, because chudware-hostd shares this folder and refuses one that others can read.
    lock_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with open(lock_path, "a+") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            return None  # another process is mid-spawn; the connect retry loop will reach it
        try:
            probe = socket.socket(socket.AF_UNIX)
            try:
                probe.connect(sock)
                return None  # somebody already brought one up while we waited
            except OSError:
                pass
            finally:
                probe.close()
            lock.seek(0)
            try:
                prior = int((lock.read() or "0").strip() or 0)
            except ValueError:
                prior = 0
            if _daemon_alive(prior, sock):
                return None  # one is already up (starting, or wedged and about to self-exit)
            # stderr goes to a per-socket log (truncated per spawn): a helper that exits at
            # once (a CEF-OFF build refuses --cef-daemon) says why there, and the client
            # quotes it. A pipe would block the detached daemon once this client is gone.
            try:
                with open(_spawn_log_path(sock), "wb") as log:
                    proc = subprocess.Popen(
                        [str(cef_bin), "--cef-daemon", sock, str(idle_s)],
                        start_new_session=True,
                        stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL,
                        stderr=log,
                    )
            except FileNotFoundError as e:
                raise _helper_missing(Path(cef_bin)) from e
            except OSError as e:
                raise CefDaemonError(
                    f"browser_helper_exited: The browser helper {cef_bin} did not start "
                    f"({e}). Make sure that the file is an executable chudware binary.",
                    "browser_helper_exited") from e
            lock.seek(0)
            lock.truncate()
            lock.write(str(proc.pid))
            lock.flush()
        finally:
            fcntl.flock(lock, fcntl.LOCK_UN)
    return proc


class CefDaemon:
    """Connect-or-spawn client for the CEF host daemon. Thread-safe."""

    def __init__(self, idle_s: int = DEFAULT_IDLE_S) -> None:
        self._lock = threading.Lock()
        self._idle_s = idle_s
        self._next_id = 1

    def _connect(self, spawn: bool = True, budget_s: float = SPAWN_BUDGET_S) -> socket.socket:
        cef_bin = resolve_cef_bin()
        if sys.platform == "win32" and cef_bin:  # POSIX-only for now (see module docstring)
            raise CefDaemonError("CEF daemon client is POSIX-only pending named-pipe parity")
        sock_path = socket_path(cef_bin)
        if not sock_path:
            raise _helper_missing(None)
        deadline = time.monotonic() + budget_s
        backoff = 0.05
        spawned = False
        proc: Optional[subprocess.Popen] = None
        while True:
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(sock_path)
                return s
            except OSError as e:
                s.close()
                if not spawn:
                    raise CefDaemonError(f"not_running: CEF daemon not running ({e})",
                                         "not_running") from e
                if not spawned:
                    if not cef_bin:
                        raise _helper_missing(None) from e
                    proc = _spawn_daemon_detached(cef_bin, sock_path, self._idle_s)
                    # None: another daemon is starting, or closing. Ask again in case it was closing.
                    spawned = proc is not None
                code = proc.poll() if proc is not None else None
                if code is not None:
                    tail = _spawn_log_tail(sock_path)
                    raise CefDaemonError(
                        f"browser_helper_exited: The browser helper {cef_bin} stopped with "
                        f"exit code {code} before it opened {sock_path}."
                        + (f" Helper output: {tail}" if tail else "")
                        + " If the build has no CEF backend, rebuild the host with "
                          "-DCHUDWARE_ENABLE_CEF=ON.",
                        "browser_helper_exited") from e
                if time.monotonic() > deadline:
                    raise CefDaemonError(
                        f"spawn_timeout: The browser helper {cef_bin} did not open "
                        f"{sock_path} in {budget_s:.0f} s ({e}).", "spawn_timeout") from e
                time.sleep(backoff)
                backoff = min(backoff * 2, 0.5)

    def _round_trip(self, request: bytes, timeout_s: float) -> bytes:
        """The daemon's answer line, or b"" when it hung up without one."""
        s = self._connect()
        buf = b""
        try:
            s.settimeout(timeout_s)
            s.sendall(request)
            while b"\n" not in buf:
                chunk = s.recv(65536)
                if not chunk:
                    break
                buf += chunk
        except (BrokenPipeError, ConnectionResetError):
            return b""
        finally:
            s.close()
        return buf.split(b"\n", 1)[0]

    def _call(self, method: str, params: dict, *, timeout_s: float = 90.0) -> dict:
        """One JSON-RPC round-trip on a fresh connection (daemon = one req/conn)."""
        with self._lock:
            rid = self._next_id
            self._next_id += 1
        request = (json.dumps({"id": rid, "method": method, "params": params}) + "\n").encode()
        # A daemon that is closing (idle, or the app is) still accepts for a moment and hangs up
        # without an answer. Nothing was done then, so the request goes to the next daemon.
        give_up = time.monotonic() + _CLOSING_DAEMON_S
        while True:
            line = self._round_trip(request, timeout_s)
            if line:
                break
            if method == "login_probe" or time.monotonic() > give_up:
                raise CefDaemonError(f"empty response from CEF daemon for {method}")
            time.sleep(0.2)
        msg = json.loads(line)
        if "error" in msg:
            raise CefDaemonError(f"CEF daemon error for {method}: {msg['error']}")
        return msg.get("result", {})

    # --------------------------------------------------------------- public API

    def ping(self) -> bool:
        try:
            return bool(self._call("ping", {}, timeout_s=5.0).get("ok"))
        except CefDaemonError:
            return False

    def fetch(self, url: str, *, settle_ms: int = 1200, profile: str = "") -> dict:
        """Return {ok, status, retry_after, final_url, html}; empty profile is global."""
        return self._call("fetch", {"url": url, "settle_ms": settle_ms, "profile": profile})

    def download(self, url: str, dest: str, *, profile: str = "") -> dict:
        """Fetch bytes and report status, Retry-After and final URL when available."""
        return self._call("download", {"url": url, "dest": dest, "profile": profile})

    def interact(self, url: str, script: str, *, sentinel: str = "__aicad_capture",
                 settle_ms: int = 4000, timeout_ms: int = 12000, profile: str = "",
                 timeout_s: float = 90.0) -> dict:
        """Load ``url`` under the selected context, run ``script``, and wait
        for a sentinel DOM element (id ``sentinel``) to publish a result. Returns
        {ok, status, final_url, html} — the caller extracts the sentinel's contents.

        The reusable primitive behind SPA configurators that mint a download URL
        client-side (McMaster CAD FilePath, Misumi series→SKU): ``script`` drives the
        page's own controls or fetches a same-origin config endpoint with the page's
        cookies+headers, then writes the result into ``<... id="sentinel">…</...>``."""
        return self._call("interact",
                          {"url": url, "script": script, "sentinel": sentinel,
                           "settle_ms": settle_ms, "timeout_ms": timeout_ms,
                           "profile": profile},
                          timeout_s=timeout_s)

    def import_session(self, cookies: list[dict], *, profile: str = "",
                       timeout_s: float = 60.0) -> dict:
        """Import panel cookies into the global context when ``profile`` is empty.

        The panel and daemon own separate stores; cookies cross by re-injection,
        not by sharing a directory. Returns {ok, count}.
        """
        return self._call("import_session", {"cookies": cookies, "profile": profile},
                          timeout_s=timeout_s)

    def login_probe(self, url: str, fill_js: str, *, settle_ms: int = 3000,
                    post_wait_ms: int = 12000, profile: str = "", timeout_s: float = 90.0) -> dict:
        """DIAGNOSTIC: load ``url``, run ``fill_js`` (fills + submits a login form in
        the page), and return {ok, status, final_url, html} of the response — so a
        bot-wall verdict (e.g. reCAPTCHA reject vs invalid-login) can be observed
        headlessly. Requires the daemon to run with CHUDWARE_CEF_PROBE=1."""
        return self._call("login_probe",
                          {"url": url, "fill_js": fill_js, "settle_ms": settle_ms,
                           "post_wait_ms": post_wait_ms, "profile": profile},
                          timeout_s=timeout_s)


#: Process-wide client (the daemon itself serialises requests; one client is fine).
_CLIENT: Optional[CefDaemon] = None
_CLIENT_LOCK = threading.Lock()


def client() -> CefDaemon:
    global _CLIENT
    with _CLIENT_LOCK:
        if _CLIENT is None:
            _CLIENT = CefDaemon()
        return _CLIENT
