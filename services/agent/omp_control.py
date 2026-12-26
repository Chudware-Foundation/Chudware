"""Private authenticated control channel for the long-lived services worker."""

from __future__ import annotations

import hmac
import json
import logging
import os
import secrets
import socket
import stat
import tempfile
import threading
import time
from collections import deque
from collections.abc import Callable
from contextlib import nullcontext
from pathlib import Path
from typing import Self
from services.agent.request_context import bind_context, control_delegate

log = logging.getLogger("chudware.worker.control")

MAX_REQUEST_BYTES = 64 * 1024
MAX_RESPONSE_BYTES = 256 * 1024
CLIENT_TIMEOUT_SECONDS = 2.0
MAX_CONNECTIONS = 4
_SHORT_TEMP_DIR = "/tmp"  # TMPDIR can be too long for a socket path
MAX_AUTH_FAILURES = 8
AUTH_FAILURE_WINDOW_SECONDS = 60.0

ControlHandler = Callable[[str, dict], dict]


class ControlServer:
    """One-request-per-connection control over private local OS transports."""

    def __init__(
        self,
        handler: ControlHandler,
        runtime_dir: Path | str,
        *,
        platform: str | None = None,
        request_limit: int = MAX_REQUEST_BYTES,
        response_limit: int = MAX_RESPONSE_BYTES,
        client_timeout: float = CLIENT_TIMEOUT_SECONDS,
        max_connections: int = MAX_CONNECTIONS,
        accepted_actions: set[str] | None = None,
        handler_timeout: float | None = None,
    ) -> None:
        self._handler = handler
        self._accepted_actions = frozenset(accepted_actions) if accepted_actions is not None else frozenset(
            {"cancel", "steer", "withdraw_steer", "answer", "status", "release",
             "apply_compaction_policy"}
        )
        self._delegated_controls = accepted_actions is None
        self._platform = platform or ("nt" if os.name == "nt" else "posix")
        self._runtime_dir = None if self._platform == "nt" else Path(runtime_dir)
        self._request_limit = max(256, int(request_limit))
        self._response_limit = max(256, int(response_limit))
        self._client_timeout = max(0.05, float(client_timeout))
        # A handler that waits on purpose (the extension bridge's long poll) gets its own
        # budget; reading the request stays bound by the client timeout.
        self._handler_timeout = None if handler_timeout is None else max(0.05, float(handler_timeout))
        self._max_connections = max(1, int(max_connections))
        self._slots = threading.BoundedSemaphore(self._max_connections)
        self._handler_slots = threading.BoundedSemaphore(self._max_connections)
        self._priority_handler_slots = threading.BoundedSemaphore(2)
        self._token = secrets.token_hex(32)
        self._socket: socket.socket | None = None
        self._socket_path: Path | None = None
        self._temporary_socket_dir: Path | None = None
        self._pipes: list = []
        self._socket_inode: int | None = None
        self._endpoint = ""
        self._transport = ""
        self._stop = threading.Event()
        self._accept_thread: threading.Thread | None = None
        self._clients: set = set()
        self._active_clients: set = set()
        self._client_threads: set[threading.Thread] = set()
        self._state_lock = threading.Lock()
        self._auth_failures: deque[float] = deque()

    def start(self) -> Self:
        if self._socket is not None or self._pipes:
            return self
        self._stop.clear()
        if self._platform == "nt":
            from services.ipc.windows_pipe import create_private_pipes

            self._endpoint, self._pipes = create_private_pipes(min(self._max_connections, 254))
            self._transport = "named_pipe"
            started = set()
            thread = None
            try:
                for pipe in self._pipes:
                    thread = threading.Thread(target=self._serve_pipe, args=(pipe,),
                                              name="omp-control-pipe", daemon=True)
                    with self._state_lock:
                        self._client_threads.add(thread)
                    thread.start()
                    started.add(pipe)
            except Exception:
                with self._state_lock:
                    self._client_threads.discard(thread)
                for pipe in self._pipes:
                    if pipe not in started:
                        pipe.close()
                self.stop()
                raise
            return self
        else:
            assert self._runtime_dir is not None
            self._runtime_dir.mkdir(parents=True, exist_ok=True)
            ppid = os.getppid()
            path = self._runtime_dir / f"omp-worker-{ppid}-{os.getpid()}-{secrets.token_hex(6)}.sock"
            listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                # Match the native client's portable sockaddr_un limit, in bytes.
                # TMPDIR itself may be too long; use a private short directory.
                if len(os.fsencode(path)) > 103:
                    self._remove_stale_temporary_dirs()
                    self._temporary_socket_dir = Path(
                        tempfile.mkdtemp(prefix="cwctl-", dir=_SHORT_TEMP_DIR)
                    )
                    path = self._temporary_socket_dir / path.name
                self._remove_stale_siblings(ppid, path)
                self._remove_stale_socket(path)
                listener.bind(str(path))
                self._socket_path = path
                self._socket_inode = path.stat().st_ino
                os.chmod(path, 0o600)
                listener.listen(self._max_connections)
                mode = stat.S_IMODE(path.stat().st_mode)
                if mode != 0o600:
                    raise PermissionError("control socket permissions are not private")
            except Exception:
                listener.close()
                self._unlink_owned_socket()
                raise
            self._transport = "unix"
            self._endpoint = str(path)
        listener.settimeout(0.2)
        self._socket = listener
        self._accept_thread = threading.Thread(
            target=self._accept_loop,
            name="omp-control-accept",
            daemon=True,
        )
        self._accept_thread.start()
        return self

    def info(self) -> dict:
        if self._socket is None and not self._pipes:
            raise RuntimeError("control server is not running")
        return {
            "transport": self._transport,
            "endpoint": self._endpoint,
            "token": self._token,
        }

    def stop(self) -> None:
        cleanup_deadline = time.monotonic() + 1.0
        drain_deadline = cleanup_deadline - 0.5
        with self._state_lock:
            self._stop.set()
            protected = self._active_clients.copy()
            listener = self._socket
            self._socket = None
        if listener is not None:
            try:
                # Wakes the accept thread now. It would wait out its poll otherwise, in the time that
                # replies have to finish.
                listener.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                listener.close()
            except OSError:
                pass
        # Stop admission and incomplete requests immediately, but let admitted
        # handlers finish their bounded reply before interrupting their transport.
        self._interrupt_clients(protected)
        thread = self._accept_thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=max(0, drain_deadline - time.monotonic()))
        with self._state_lock:
            client_threads = tuple(self._client_threads)
        for client_thread in client_threads:
            if client_thread is not threading.current_thread():
                client_thread.join(timeout=max(0, drain_deadline - time.monotonic()))
        self._interrupt_clients(set())
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=max(0, cleanup_deadline - time.monotonic()))
        for client_thread in client_threads:
            if client_thread is not threading.current_thread():
                client_thread.join(timeout=max(0, cleanup_deadline - time.monotonic()))
        for pipe in self._pipes:
            pipe.close()
        self._pipes = []
        self._unlink_owned_socket()

    def _interrupt_clients(self, protected: set) -> None:
        for pipe in self._pipes:
            if pipe not in protected:
                pipe.shutdown()
        with self._state_lock:
            clients = tuple(self._clients)
        for conn in clients:
            if conn in protected:
                continue
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                conn.close()
            except OSError:
                pass

    def _remove_stale_siblings(self, ppid: int, own_path: Path) -> None:
        prefix = f"omp-worker-{ppid}-"
        for path in own_path.parent.glob(f"{prefix}*.sock"):
            if path == own_path:
                continue
            try:
                pid = int(path.name[len(prefix):-len(".sock")].split("-", 1)[0])
                if pid <= 0 or not stat.S_ISSOCK(path.lstat().st_mode):
                    continue
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    path.unlink(missing_ok=True)
            except (ValueError, OSError):
                continue

    def _remove_stale_temporary_dirs(self) -> None:
        """Remove the short directories of workers that were killed before stop()."""
        for directory in Path(_SHORT_TEMP_DIR).glob("cwctl-*"):
            try:
                info = directory.lstat()
                # An empty one may belong to a worker that is about to bind.
                if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid()
                        or time.time() - info.st_mtime < 60):
                    continue
                for path in directory.glob("omp-worker-*.sock"):
                    # Ask the socket, not the pid: another container can share /tmp.
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
                        probe.settimeout(0.2)
                        try:
                            probe.connect(str(path))
                        except ConnectionRefusedError:
                            path.unlink()
                directory.rmdir()  # fails while anything is left in it
            except OSError:
                continue

    def _remove_stale_socket(self, path: Path) -> None:
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            return
        if not stat.S_ISSOCK(mode):
            raise FileExistsError("refusing to replace non-socket control endpoint")
        path.unlink()

    def _unlink_owned_socket(self) -> None:
        path = self._socket_path
        inode = self._socket_inode
        self._socket_path = None
        self._socket_inode = None
        if path is not None and inode is not None:
            try:
                if path.lstat().st_ino == inode:
                    path.unlink()
            except FileNotFoundError:
                pass
            except OSError as exc:
                log.warning(
                    "failed to remove worker control socket: %s", type(exc).__name__
                )
        directory = self._temporary_socket_dir
        self._temporary_socket_dir = None
        if directory is not None:
            try:
                directory.rmdir()
            except FileNotFoundError:
                pass
            except OSError as exc:
                log.warning(
                    "failed to remove worker control directory: %s", type(exc).__name__
                )

    def _accept_loop(self) -> None:
        while not self._stop.is_set():
            listener = self._socket
            if listener is None:
                break
            try:
                conn, _address = listener.accept()
            except TimeoutError:
                continue
            except OSError:
                if not self._stop.is_set():
                    log.warning("worker control accept failed")
                break
            # A client holds its reply a moment before its connection is torn down, so a
            # follow-up request can arrive while the old slot is still being released.
            if not self._slots.acquire(timeout=0.2):
                conn.close()
                continue
            thread = threading.Thread(
                target=self._serve_client,
                args=(conn,),
                name="omp-control-client",
                daemon=True,
            )
            with self._state_lock:
                if self._stop.is_set():
                    conn.close()
                    self._slots.release()
                    break
                self._clients.add(conn)
                self._client_threads.add(thread)
                thread.start()

    def _serve_pipe(self, pipe) -> None:
        try:
            while not self._stop.is_set():
                try:
                    pipe.accept()
                except TimeoutError:
                    continue
                except OSError:
                    break
                try:
                    if self._handle_client(pipe):
                        # DisconnectNamedPipe discards unread response bytes.
                        # Wait for client close, not merely one incoming byte:
                        # oversized requests can leave an unread trailer behind.
                        # A failed writer needs no extra grace.
                        deadline = time.monotonic() + self._client_timeout
                        try:
                            while True:
                                remaining = deadline - time.monotonic()
                                if remaining <= 0:
                                    break
                                pipe.settimeout(remaining)
                                if not pipe.recv(4096):
                                    break
                        except (OSError, TimeoutError):
                            pass
                finally:
                    pipe.disconnect()
                    with self._state_lock:
                        self._active_clients.discard(pipe)
        finally:
            pipe.close()
            with self._state_lock:
                self._client_threads.discard(threading.current_thread())

    def _serve_client(self, conn: socket.socket) -> None:
        current = threading.current_thread()
        try:
            self._handle_client(conn)
        finally:
            try:
                conn.close()
            except OSError:
                pass
            self._slots.release()
            with self._state_lock:
                self._active_clients.discard(conn)
                self._clients.discard(conn)
                self._client_threads.discard(current)

    def _handle_client(self, conn) -> bool:
        deadline = time.monotonic() + self._client_timeout
        try:
            request = self._read_request(conn, deadline)
            if self._handler_timeout is not None:
                deadline = time.monotonic() + self._handler_timeout
            try:
                response = self._dispatch_bounded(request, conn, deadline)
            except (TimeoutError, RequestError):
                raise
            except Exception:  # noqa: BLE001 - redact handler errors, including OSError
                log.error("worker control request failed")
                response = self._error("internal", "control request failed")
        except TimeoutError:
            response = self._error("timeout", "control request timed out")
        except RequestError as exc:
            response = self._error(exc.code, exc.public_message)
        except OSError:
            return False  # disconnected/cancelled transport, not a handler failure
        except Exception:  # noqa: BLE001 - redact handler failures before wire/log
            log.error("worker control request failed")
            response = self._error("internal", "control request failed")
        return self._send_response(conn, response, deadline=deadline)

    def _dispatch_bounded(self, request: dict, conn, deadline: float) -> dict:
        # A timed-out handler keeps its own admission slot until it really exits.
        # Reserve separate slots for Stop/status so a stuck steer or release cannot
        # indefinitely prevent a user from observing or stopping another run.
        priority = self._delegated_controls and request.get("action") in {"cancel", "status"}
        slots = self._priority_handler_slots if priority else self._handler_slots
        if not slots.acquire(blocking=False):
            raise RequestError("busy", "control handler capacity is exhausted")
        done = threading.Event()
        result: dict = {}
        def invoke() -> None:
            try:
                result["value"] = self._dispatch(request, conn)
            except BaseException as exc:
                result["error"] = exc
            finally:
                slots.release()
                done.set()
        try:
            threading.Thread(target=invoke, name="omp-control-handler", daemon=True).start()
        except BaseException:
            slots.release()
            raise
        if not done.wait(max(0.0, deadline - time.monotonic())):
            raise TimeoutError("control handler timed out")
        if "error" in result:
            raise result["error"]
        return result["value"]

    def _read_request(self, conn: socket.socket, deadline: float | None = None) -> dict:
        deadline = deadline if deadline is not None else time.monotonic() + self._client_timeout
        data = bytearray()
        while len(data) <= self._request_limit:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("control request timed out")
            conn.settimeout(remaining)
            chunk = conn.recv(min(4096, self._request_limit + 1 - len(data)))
            if not chunk:
                raise RequestError(
                    "malformed", "request must be one newline-terminated JSON object"
                )
            newline = chunk.find(b"\n")
            if newline >= 0:
                data.extend(chunk[:newline])
                if len(data) > self._request_limit:
                    raise RequestError(
                        "request_too_large", "control request exceeded limit"
                    )
                break
            data.extend(chunk)
        else:
            raise RequestError("request_too_large", "control request exceeded limit")
        if len(data) > self._request_limit:
            raise RequestError("request_too_large", "control request exceeded limit")
        try:
            decoded = data.decode("utf-8")
            request = json.loads(decoded)
        except (UnicodeDecodeError, json.JSONDecodeError):
            raise RequestError("malformed", "invalid control request") from None
        if not isinstance(request, dict):
            raise RequestError("malformed", "control request must be an object")
        return request

    def _dispatch(self, request: dict, conn) -> dict:
        supplied = request.get("token")
        authenticated = isinstance(supplied, str) and supplied.isascii() and hmac.compare_digest(
            supplied, self._token
        )
        if not authenticated:
            limited = self._record_auth_failure()
            if limited:
                raise RequestError("rate_limited", "too many unauthorized attempts")
            raise RequestError("unauthorized", "unauthorized")
        action = request.get("action")
        if action not in self._accepted_actions:
            raise RequestError("invalid_action", "unsupported control action")
        params = request.get("params", {})
        if not isinstance(params, dict):
            raise RequestError("malformed", "control params must be an object")
        try:
            # Worker controls carry hostd's authenticated request identity. The extension
            # bridge (the only server with an explicit action list) is authenticated by its
            # per-runtime token on an actor-private socket and never has one: its CAD tool
            # bindings restore the owner they captured, and a cell refuses an unbound
            # identity, so binding `ctx=None` here would refuse every bridge call.
            scope = bind_context(request.get("ctx")) if self._delegated_controls else nullcontext()
            with scope:
                if self._delegated_controls:
                    control_delegate(action)
                with self._state_lock:
                    if self._stop.is_set():
                        raise RequestError("stopping", "control server is stopping")
                    self._active_clients.add(conn)
                result = self._handler(action, params)
        except (KeyError, ValueError) as exc:
            code = str(exc).strip("'")
            if code not in {"not_found", "cell_refused", "forbidden_right", "credential_isolation_unsupported"}:
                raise
            result = {"ok": False, "reason": code, "code": code}
        if not isinstance(result, dict):
            raise TypeError("control handler returned a non-object")
        return {"ok": True, "result": result}

    def _record_auth_failure(self) -> bool:
        now = time.monotonic()
        cutoff = now - AUTH_FAILURE_WINDOW_SECONDS
        with self._state_lock:
            while self._auth_failures and self._auth_failures[0] < cutoff:
                self._auth_failures.popleft()
            limited = len(self._auth_failures) >= MAX_AUTH_FAILURES
            if not limited:
                self._auth_failures.append(now)
            return limited

    @staticmethod
    def _error(code: str, message: str) -> dict:
        return {"ok": False, "error": {"code": code, "message": message}}

    def _send_response(self, conn: socket.socket, response: dict, *, deadline: float | None = None) -> bool:
        try:
            payload = json.dumps(
                response, separators=(",", ":"), ensure_ascii=False
            ).encode("utf-8")
        except (TypeError, ValueError):
            payload = json.dumps(
                self._error("internal", "control response was not serializable"),
                separators=(",", ":"),
            ).encode("utf-8")
        if len(payload) + 1 > self._response_limit:
            payload = json.dumps(
                self._error("response_too_large", "control response exceeded limit"),
                separators=(",", ":"),
            ).encode("utf-8")
        try:
            conn.settimeout(self._client_timeout if deadline is None else
                            max(0.01, min(self._client_timeout, deadline - time.monotonic())))
            conn.sendall(payload + b"\n")
        except (OSError, TimeoutError):
            return False
        return True


class RequestError(Exception):
    def __init__(self, code: str, public_message: str) -> None:
        super().__init__(code)
        self.code = code
        self.public_message = public_message
