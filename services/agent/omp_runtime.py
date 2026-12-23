"""The Oh My Pi runtime Chudware's copilot runs on: find it, install it, keep it current.

Chudware does not ship or sign omp. It uses the user's official omp install, and when
there is none it installs omp the way omp's own installer does: the build service's
latest stable binary for this platform, checked against the sha256 the service
publishes, placed at omp's standard location (``PI_INSTALL_DIR``, else
``%LOCALAPPDATA%\\omp\\omp.exe`` on Windows and ``~/.local/bin/omp`` elsewhere). omp's
own updater (``omp update``) then keeps that install current: Chudware runs it in the
background at most every :data:`UPDATE_INTERVAL_SECONDS`, the cadence omp's interactive
auto-update uses, because omp only auto-updates from its own TUI, never in ``--mode rpc``.

``CHUDWARE_OMP_BIN`` pins an exact binary (tests, CI, web cells): Chudware then never
installs or updates anything and only checks the version.

An administrator can hold every user of the machine at one approved version
(``services.net.egress.copilot_runtime_version``). Chudware then installs exactly that version,
never runs ``omp update``, and starts no other version wherever it was found.
"""
from __future__ import annotations

import hashlib
import json
import logging
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Mapping

from services.net import egress

_LOG = logging.getLogger(__name__)

#: The oldest omp release whose extension API, prompt templates and RPC protocol this
#: Chudware supports. An older install is updated with omp's own updater before use.
#:
#: When raising it, repeat the file trace, last done with 19.8.11: run
#: ``test_project_notes.py::test_official_omp_follows_the_switch`` on Linux under
#: ``strace -f -e trace=file`` and compare the project paths omp opens with the files that test
#: plants. omp-compat reports a new entry in omp's own list of sources; only the trace shows a
#: file that omp reads without listing it.
MIN_VERSION = (19, 8, 8)
BUILD_SERVICE = "https://build.stencil.so"
#: omp's own retry interval for its startup auto-update (``RETRY_AFTER_MS``).
UPDATE_INTERVAL_SECONDS = 6 * 60 * 60
_UPDATE_TIMEOUT_SECONDS = 30 * 60
_VERSION_TIMEOUT_SECONDS = 60
#: A binary that was just downloaded starts slowly the first time: antivirus scans all of it
#: before it runs, and on a first start the app is unpacking its other tools at the same time.
_FIRST_RUN_TIMEOUT_SECONDS = 5 * 60
_LOCK_STALE_SECONDS = 45 * 60
MANUAL_INSTALL = (
    "Install Oh My Pi from https://omp.sh (Windows: irm https://omp.sh/install.ps1 | iex; "
    "macOS/Linux: curl -fsSL https://omp.sh/install | sh), or set CHUDWARE_OMP_BIN"
)


class OmpRuntimeError(RuntimeError):
    """omp is missing, too old, or could not be installed or updated."""


def held_version() -> tuple[int, ...] | None:
    """The only omp version the administrator allows here, or None when any supported one is."""
    try:
        held = egress.copilot_runtime_version()
    except ValueError as exc:
        raise OmpRuntimeError(f"Your organization's Copilot runtime policy is not valid: {exc}") from exc
    version = parse_version(held) if held else None
    if version is not None and version < MIN_VERSION:
        raise OmpRuntimeError(
            f"Your organization holds the Copilot runtime (omp) at {held}, and this Chudware needs "
            f"{_format(MIN_VERSION)} or later. An administrator has to approve a newer version.")
    return version


def manual_help() -> str:
    """How the user can get omp without Chudware's help."""
    try:
        held = held_version()
    except OmpRuntimeError:
        return "Ask your administrator."
    if held:
        return f"Ask your administrator for omp {_format(held)}, the version your organization approved."
    return MANUAL_INSTALL


def _supported(version: tuple[int, ...] | None, held: tuple[int, ...] | None) -> bool:
    return version is not None and (version == held if held else version >= MIN_VERSION)


def _held_message(version: tuple[int, ...] | None, path: str, held: tuple[int, ...]) -> str:
    return (f"Your organization approved omp {_format(held)} for the Copilot; "
            f"{path} is version {_format(version)}.")


@dataclass(frozen=True)
class Located:
    path: str
    #: ``env`` (CHUDWARE_OMP_BIN, pinned), ``official`` (omp's standard location) or ``path``.
    source: str

    @property
    def pinned(self) -> bool:
        return self.source == "env"


_state_lock = threading.Lock()
_status: dict[str, Any] = {"state": "idle"}
_worker: threading.Thread | None = None
_versions: dict[tuple, tuple[int, ...] | None] = {}


# --------------------------------------------------------------------------- locating

def executable_name() -> str:
    return "omp.exe" if os.name == "nt" else "omp"


def official_path() -> Path:
    """Where omp's own installer puts the binary on this machine."""
    configured = os.environ.get("PI_INSTALL_DIR", "").strip()
    if configured:
        return Path(configured).expanduser() / executable_name()
    if os.name == "nt":
        local = os.environ.get("LOCALAPPDATA") or os.path.expanduser(r"~\AppData\Local")
        return Path(local) / "omp" / executable_name()
    return Path.home() / ".local" / "bin" / executable_name()


def host_target() -> str:
    """The build service's target name for this machine, as omp's installers derive it."""
    machine = platform.machine().lower()
    if sys.platform == "darwin":
        try:
            translated = subprocess.run(["sysctl", "-in", "hw.optional.arm64"], capture_output=True,
                                        encoding="utf-8", errors="replace", timeout=10).stdout.strip() == "1"
        except (OSError, subprocess.SubprocessError):
            translated = False
        arch = "arm64" if translated or machine in {"arm64", "aarch64"} else "x86_64"
        return f"macos-{arch}"
    arch = "arm64" if machine in {"arm64", "aarch64"} else "x86_64" if machine in {"x86_64", "amd64"} else machine
    if os.name == "nt":
        return f"windows-{arch}"
    if sys.platform.startswith("linux"):
        musl = Path("/etc/alpine-release").exists()
        if not musl:
            try:
                ldd = subprocess.run(["ldd", "--version"], capture_output=True,
                                     encoding="utf-8", errors="replace", timeout=10)
                musl = "musl" in (ldd.stdout + ldd.stderr).lower()
            except (OSError, subprocess.SubprocessError):
                musl = False
        return f"linux-musl-{arch}" if musl else f"linux-{arch}"
    raise OmpRuntimeError(f"omp has no prebuilt binary for {sys.platform}/{machine}")


def _usable(path: Path) -> bool:
    if not path.is_file() or (os.name != "nt" and not os.access(path, os.X_OK)):
        return False
    if path.suffix.lower() in {".js", ".mjs", ".cjs", ".ts", ".tsx"}:
        return False
    try:
        # Only the first line matters, and omp is a ~340 MB executable: reading all of it
        # cost 0.25 s on every status poll and client start, seconds from a cold disk.
        with path.open("rb") as handle:
            head = handle.read(256).lower()
    except OSError:
        return False
    # A Bun source launcher (bun/npm global install shim) is not a compiled binary; on
    # POSIX its target is the real install, which is what PATH resolution should find.
    return not (head.startswith(b"#!") and b"bun" in head.splitlines()[0])


def locate() -> Located | None:
    """The omp this Chudware should run, or None when there is none.

    Raises when ``CHUDWARE_OMP_BIN`` names something that is not a compiled omp, since a
    pin must never silently fall back to another binary.
    """
    configured = os.environ.get("CHUDWARE_OMP_BIN", "").strip()
    if configured:
        path = Path(configured).expanduser()
        if not _usable(path):
            raise OmpRuntimeError(f"CHUDWARE_OMP_BIN is not a compiled omp executable: {path}")
        return Located(str(path.resolve()), "env")
    official = official_path()
    if _usable(official):
        return Located(str(official.resolve()), "official")
    found = shutil.which("omp")
    if found and _usable(Path(found)):
        return Located(str(Path(found).resolve()), "path")
    return None


# --------------------------------------------------------------------------- versions

def _identity(path: str) -> tuple | None:
    try:
        stat = os.stat(path)
    except OSError:
        return None
    return (path, stat.st_size, stat.st_mtime_ns, getattr(stat, "st_ino", 0))


def parse_version(text: str) -> tuple[int, ...] | None:
    match = re.search(r"(\d+)\.(\d+)\.(\d+)", text or "")
    return tuple(int(part) for part in match.groups()) if match else None


def binary_version(path: str) -> tuple[int, ...] | None:
    """``omp --version`` as a tuple, cached per file identity (an update changes it)."""
    key = _identity(path)
    if key is not None and key in _versions:
        return _versions[key]
    version = parse_version(_run_version(path))
    if key is not None:
        _versions[key] = version
    return version


def _format(version: tuple[int, ...] | None) -> str:
    return ".".join(str(part) for part in version) if version else "unknown"


def _no_window() -> dict[str, Any]:
    return {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}


# --------------------------------------------------------------------------- status

def _set_status(**fields: Any) -> None:
    with _state_lock:
        _status.clear()
        _status.update(fields)


def _progress(received: int, total: int) -> None:
    with _state_lock:
        _status["received"] = received
        _status["total"] = total


def status() -> dict[str, Any]:
    """What the GUI shows: no network access, at most one ``omp --version``.

    A background ``omp update`` of an install that already works reports ``ready`` with
    ``updating: true``: the copilot need not wait for it.
    """
    with _state_lock:
        current = dict(_status)
    if current.get("state") == "installing":
        return current
    try:
        held = held_version()
        found = locate()
    except OmpRuntimeError as exc:
        return {"state": "failed", "error": str(exc)}
    if found is None:
        if current.get("state") == "updating":
            return current
        return {**current, "state": "failed" if current.get("state") == "failed" else "missing"}
    version = binary_version(found.path)
    ready = _supported(version, held)
    result: dict[str, Any] = {
        "state": "ready" if ready else "outdated", "path": found.path, "source": found.source,
        "version": _format(version), "required": _format(held or MIN_VERSION)}
    if held and not ready:
        result["error"] = _held_message(version, found.path, held)
    if current.get("state") == "updating":
        if ready:
            result["updating"] = True
        else:
            result["state"] = "updating"
    elif not ready and current.get("state") == "failed":
        result["error"] = current.get("error")
    return result


def wait_until_usable(on_progress: Callable[[str], None] | None = None,
                      *, poll_seconds: float = 0.5) -> dict[str, Any]:
    """Install or update omp if needed and wait for it, reporting progress as text.

    Returns the final :func:`status`; ``state`` is ``ready`` when omp can run. Used by
    the setup calls (sign-in) so the user sees a first install instead of a long pause.
    """
    current = status()
    if current["state"] == "ready":
        return current
    if current["state"] in {"missing", "outdated", "failed"}:
        current = start_setup()
    last = ""
    while True:
        with _state_lock:
            # The setup thread, or an ensure() on another thread (the agent service's
            # warm-up) that is installing or updating right now: both settle the status.
            busy = ((_worker is not None and _worker.is_alive())
                    or _status.get("state") in {"installing", "updating"})
        current = status()
        if current["state"] == "ready" or not busy:
            return current
        message = _progress_text(current)
        if on_progress is not None and message != last:
            on_progress(message)
            last = message
        time.sleep(poll_seconds)


def _progress_text(current: Mapping[str, Any]) -> str:
    if current.get("state") == "installing":
        received, total = int(current.get("received") or 0), int(current.get("total") or 0)
        amount = (f" {received * 100 // total}% of {total // (1 << 20)} MB" if total
                  else f" {received // (1 << 20)} MB" if received else "")
        return f"Installing the copilot runtime (Oh My Pi) from omp.sh…{amount}"
    if current.get("state") in {"updating", "outdated"}:
        return "Updating the copilot runtime (Oh My Pi)…"
    return "Setting up the copilot runtime (Oh My Pi)…"


# --------------------------------------------------------------------------- install

def _state_dir() -> Path:
    """Chudware's OMP state directory, the same one ``omp_settings.omp_dir`` names.

    Resolved here with the standard library only: container builds and
    ``install_cells.sh`` run this module with a bare ``python3``.
    """
    from services import paths
    from services.agent import request_context as tenancy

    return (tenancy.actor_state_root() if tenancy.in_cell() else Path(paths.ROOT)) / "omp"


def _cross_process_lock() -> Path | None:
    """An exclusive lock file so two Chudware processes never install or update at once."""
    directory = _state_dir()
    directory.mkdir(parents=True, exist_ok=True)
    lock = directory / "runtime.lock"
    for _attempt in range(2):
        try:
            os.close(os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600))
            return lock
        except FileExistsError:
            try:
                if time.time() - lock.stat().st_mtime < _LOCK_STALE_SECONDS:
                    return None
                lock.unlink()
            except OSError:
                return None
    return None


def _release(lock: Path | None) -> None:
    if lock is not None:
        try:
            lock.unlink()
        except OSError:
            pass


def _request(url: str) -> urllib.request.Request:
    # The build service refuses urllib's default User-Agent (HTTP 403).
    return urllib.request.Request(url, headers={"User-Agent": "Chudware"})


def published_build(target: str | None = None, version: str | None = None) -> dict[str, Any]:
    """The build service's omp *version* (default: the latest stable one) for *target*:
    version, file name, sha256, URL."""
    target = target or host_target()
    url = (f"{BUILD_SERVICE}/api/products/omp/versions/{version}/{target}" if version else
           f"{BUILD_SERVICE}/api/products/omp/latest/{target}?channel=stable")
    try:
        with urllib.request.urlopen(_request(url), timeout=60) as response:
            answer = json.load(response)
    except (OSError, ValueError) as exc:
        raise OmpRuntimeError(f"Could not reach omp's build service ({exc}). {manual_help()}") from exc
    build, file = answer.get("build") or {}, answer.get("file") or {}
    sha256 = str(file.get("sha256") or "").lower()
    if not (build.get("version") and answer.get("download") and re.fullmatch(r"[0-9a-f]{64}", sha256)):
        raise OmpRuntimeError(f"Unexpected answer from omp's build service for {target}")
    if version and build["version"] != version:
        raise OmpRuntimeError(f"omp's build service answered {build['version']}, not {version}")
    # The program is run once downloaded: take it over TLS only, never from an http://,
    # file:// or other address the answer might name.
    if urllib.parse.urlsplit(str(answer["download"])).scheme != "https":
        raise OmpRuntimeError(f"omp's build service named a download that is not https for {target}")
    return {"version": str(build["version"]), "name": str(file.get("name") or executable_name()),
            "sha256": sha256, "size": int(file.get("size") or 0), "download": str(answer["download"])}


def install(*, on_progress: Callable[[int, int], None] | None = None) -> str:
    """Install omp at its official location, exactly as omp's installer does: the latest
    stable version, or the one the administrator holds this machine at.

    The download lands beside the destination and only replaces it once its sha256
    matches and it starts, so a bad download never leaves a broken omp behind.
    """
    held = held_version()
    build = published_build(version=_format(held) if held else None)
    destination = official_path()
    destination.parent.mkdir(parents=True, exist_ok=True)
    # Installs run one at a time (_run_exclusive), so any download already here was left
    # by an install that was cut off.
    for stale in destination.parent.glob(".omp.download.*"):
        try:
            stale.unlink()
        except OSError:
            pass
    suffix = ".exe" if os.name == "nt" else ""
    handle, temporary = tempfile.mkstemp(prefix=".omp.download.", suffix=suffix, dir=destination.parent)
    os.close(handle)
    try:
        digest = hashlib.sha256()
        received = 0
        with urllib.request.urlopen(_request(build["download"]), timeout=60) as response, open(temporary, "wb") as out:
            total = int(response.headers.get("Content-Length") or build["size"] or 0)
            while chunk := response.read(1 << 20):
                out.write(chunk)
                digest.update(chunk)
                received += len(chunk)
                if on_progress is not None:
                    on_progress(received, total)
        if digest.hexdigest() != build["sha256"]:
            raise OmpRuntimeError(f"Checksum mismatch for {build['name']}; the download was discarded")
        if os.name != "nt":
            os.chmod(temporary, 0o755)
        started = parse_version(_run_version(temporary, _FIRST_RUN_TIMEOUT_SECONDS))
        if started is None:
            raise OmpRuntimeError(f"The downloaded omp {build['version']} does not start on this machine")
        if held and started != held:
            raise OmpRuntimeError(f"The downloaded omp says it is {_format(started)}, not {_format(held)}")
        os.replace(temporary, destination)
        # A fresh install is the latest stable build: running ``omp update`` straight
        # after it only re-downloads, so it counts as this cadence's check.
        _record_update(str(destination), True, f"installed {build['version']}")
    except (OSError, ValueError) as exc:
        raise OmpRuntimeError(f"Could not install omp ({exc}). {manual_help()}") from exc
    finally:
        try:
            os.unlink(temporary)
        except OSError:
            pass
    _LOG.info("Installed omp %s at %s", build["version"], destination)
    return str(destination.resolve())


def _run_version(path: str, timeout: float = _VERSION_TIMEOUT_SECONDS) -> str:
    """``omp --version``'s output, or "" when it fails or outlasts *timeout*."""
    return ask(path, "--version", timeout)


def ask(path: str, flag: str, timeout: float) -> str:
    """``omp <flag>``'s output, or "" when it fails or outlasts *timeout*.

    The output goes to a file, not a pipe: on Windows, ``subprocess.run`` waits forever
    after its timeout while anything the child started still holds the pipe open. A
    timeout ends the whole process tree.
    """
    with tempfile.TemporaryFile() as out:
        try:
            process = subprocess.Popen([path, flag], stdin=subprocess.DEVNULL, stdout=out,
                                       stderr=subprocess.STDOUT, **_no_window())
        except OSError as exc:
            _LOG.warning("omp %s could not start: %s", flag, exc)
            return ""
        try:
            code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            _LOG.warning("omp %s did not finish within %d s: %s", flag, timeout, path)
            if os.name == "nt":
                try:
                    subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)],
                                   capture_output=True, timeout=30, **_no_window())
                except (OSError, subprocess.SubprocessError):
                    pass
            process.kill()
            process.wait()
            return ""
        out.seek(0)
        text = out.read().decode("utf-8", errors="replace")
    if code != 0:
        _LOG.warning("omp %s failed with exit code %d: %s", flag, code, text[-500:])
        return ""
    return text


def update(path: str) -> tuple[bool, str]:
    """Run omp's own updater on *path*: ``omp update`` handles every install method.

    It replaces the ``omp`` it finds on PATH, where the one Chudware installed may not be."""
    env = {**os.environ, "PATH": os.pathsep.join([os.path.dirname(path), os.environ.get("PATH", "")])}
    try:
        completed = subprocess.run([path, "update"], capture_output=True,
                                   encoding="utf-8", errors="replace", env=env,
                                   timeout=_UPDATE_TIMEOUT_SECONDS, stdin=subprocess.DEVNULL,
                                   **_no_window())
    except (OSError, subprocess.SubprocessError) as exc:
        return False, str(exc)
    output = (completed.stdout + completed.stderr).strip()
    return completed.returncode == 0, output[-2000:]


def _record_update(path: str, ok: bool, output: str) -> None:
    state = {"checked_at": time.time(), "path": path, "ok": ok, "output": output[-500:]}
    try:
        target = _state_dir() / "runtime-update.json"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps(state), encoding="utf-8")
    except OSError as exc:
        _LOG.debug("Could not record the omp update check (%s)", exc)


def _update_due() -> bool:
    try:
        state = json.loads((_state_dir() / "runtime-update.json").read_text(encoding="utf-8"))
        return time.time() - float(state["checked_at"]) >= UPDATE_INTERVAL_SECONDS
    except (OSError, ValueError, KeyError, TypeError):
        return True


# --------------------------------------------------------------------------- ensure

def _in_cell() -> bool:
    from services.agent import request_context as tenancy

    return tenancy.in_cell()


def ensure(*, install_missing: bool = True) -> str | None:
    """The omp to run, installed and raised to :data:`MIN_VERSION`, or brought to the version
    the administrator holds it at, when needed.

    Returns None only when omp is missing and *install_missing* is false. A pinned
    (``CHUDWARE_OMP_BIN``) or cell runtime is never installed or updated.
    """
    held = held_version()
    found = locate()
    managed = not _in_cell()
    if found is None:
        if not install_missing or not managed:
            if install_missing:
                raise OmpRuntimeError(f"omp is not installed. {manual_help()}")
            return None
        _run_exclusive("installing", lambda: install(on_progress=_progress))
        found = locate()
        if found is None:
            raise OmpRuntimeError(f"omp was installed but cannot be found at {official_path()}")
    version = binary_version(found.path)
    if held and version != held:
        if found.pinned or not managed:
            raise OmpRuntimeError(_held_message(version, found.path, held))
        # `omp update` only goes to the latest version, so this installs the approved one.
        _run_exclusive("updating", lambda: _install_held(held))
        found = locate()
        version = binary_version(found.path) if found is not None else None
        if found is None or version != held:
            raise OmpRuntimeError(_held_message(version, found.path if found else "omp", held))
    elif version is None or version < MIN_VERSION:
        if found.pinned or not managed:
            fix = (" Unset CHUDWARE_OMP_BIN to use (and keep updated) the official install, "
                   "or point it at a newer omp." if found.pinned else "")
            raise OmpRuntimeError(
                f"omp {_format(version)} at {found.path} is older than {_format(MIN_VERSION)}, "
                f"the oldest version this Chudware supports.{fix}")
        _run_exclusive("updating", lambda: _update_now(found.path))
        version = binary_version(found.path)
        if version is None or version < MIN_VERSION:
            raise OmpRuntimeError(
                f"omp {_format(version)} at {found.path} could not be updated to "
                f"{_format(MIN_VERSION)} or later; run `omp update` yourself. {manual_help()}")
    elif managed and not found.pinned and not held:
        update_in_background(found.path)
    return found.path


def _install_held(held: tuple[int, ...]) -> str:
    # Another process may have finished it while this one waited for the lock.
    found = locate()
    if found is not None and binary_version(found.path) == held:
        return found.path
    return install(on_progress=_progress)


def _update_now(path: str) -> str:
    ok, output = update(path)
    _record_update(path, ok, output)
    if not ok:
        raise OmpRuntimeError(f"omp update failed: {output or 'no output'}")
    return path


def _run_exclusive(state: str, action: Callable[[], str]) -> str:
    """Run an install or update once across threads and processes; wait out a peer's."""
    global _worker
    with _state_lock:
        running = _worker if _worker is not None and _worker.is_alive() else None
    if running is not None and running is not threading.current_thread():
        running.join(timeout=_UPDATE_TIMEOUT_SECONDS)
        return ""
    deadline = time.monotonic() + _UPDATE_TIMEOUT_SECONDS
    lock = _cross_process_lock()
    while lock is None:
        # Another Chudware process is installing or updating; its result serves us too.
        if time.monotonic() >= deadline:
            raise OmpRuntimeError("Timed out waiting for another Chudware process to set up omp")
        time.sleep(1.0)
        if state == "installing" and locate() is not None:
            return ""
        lock = _cross_process_lock()
    _set_status(state=state)
    try:
        result = action()
        _set_status(state="idle")
        return result
    except OmpRuntimeError as exc:
        _set_status(state="failed", error=str(exc))
        raise
    except Exception as exc:  # noqa: BLE001 - surfaced to the user as a setup failure
        _set_status(state="failed", error=str(exc) or type(exc).__name__)
        raise OmpRuntimeError(str(exc) or type(exc).__name__) from exc
    finally:
        _release(lock)


def update_in_background(path: str) -> None:
    """Start ``omp update`` on a daemon thread when the last check is old enough."""
    if not _update_due() or os.environ.get("CHUDWARE_NO_AUTO_SETUP"):
        return
    _start_worker(lambda: _background_update(path))


def _background_update(path: str) -> None:
    lock = _cross_process_lock()
    if lock is None:
        return
    try:
        if not _update_due():
            return
        _set_status(state="updating")
        ok, output = update(path)
        _record_update(path, ok, output)
        if ok:
            _LOG.info("omp update: %s", output.splitlines()[-1] if output else "done")
        else:
            _LOG.warning("omp update failed: %s", output)
    finally:
        _set_status(state="idle")
        _release(lock)


def start_setup() -> dict[str, Any]:
    """Install or update omp on a background thread (the GUI's setup); returns status.

    The state is ``installing``/``updating`` from the moment this returns, so a caller
    that polls never sees the pre-setup ``missing``/``outdated`` and stops early.
    """
    current = status()
    needed = {"missing": "installing", "outdated": "updating", "failed": "installing"}.get(current["state"])
    if needed is None or _in_cell():
        return current
    if needed == "installing" and current.get("path"):
        needed = "updating"
    with _state_lock:
        if _worker is not None and _worker.is_alive():
            return status()
    _set_status(state=needed)
    _start_worker(_setup)
    return status()


def _setup() -> None:
    # start_setup marked the state up front; settle it here whatever ensure() did.
    settled: dict[str, Any] = {"state": "idle"}
    try:
        ensure(install_missing=True)
    except OmpRuntimeError as exc:
        _LOG.warning("omp setup failed: %s", exc)
        settled = {"state": "failed", "error": str(exc)}
    with _state_lock:
        if _status.get("state") in {"installing", "updating"}:
            _status.clear()
            _status.update(settled)


def _start_worker(target: Callable[[], None]) -> None:
    global _worker
    with _state_lock:
        if _worker is not None and _worker.is_alive():
            return
        _worker = threading.Thread(target=target, name="chudware-omp-runtime", daemon=True)
        _worker.start()


def prepare() -> dict[str, Any]:
    """Install or update omp now and wait for it: the installer's first-use setup.

    Runs in a short-lived process, so it starts no background ``omp update`` that the
    process exit would cut off; a working install is left alone. Returns the final
    :func:`status`; a failure is reported there, never raised, since the app installs
    omp itself on first use when the installer could not.
    """
    if _in_cell():
        return status()
    current = status()
    if current["state"] != "ready":
        try:
            # A fresh install records its own update check and an outdated one is
            # updated in place, so ensure() starts no background update here.
            ensure(install_missing=True)
        except OmpRuntimeError as exc:
            return {"state": "failed", "error": str(exc)}
        current = status()
    return current


# --------------------------------------------------------------------------- CLI

def main(argv: list[str] | None = None) -> int:
    """``python -m services.agent.omp_runtime {path,install,ensure}`` for CI and images."""
    import argparse

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("path", "install", "ensure"))
    args = parser.parse_args(argv)
    try:
        if args.command == "install":
            print(install())
        elif args.command == "ensure":
            print(ensure(install_missing=True))
        else:
            found = locate()
            if found is None:
                print("omp is not installed", file=sys.stderr)
                return 1
            print(found.path)
    except OmpRuntimeError as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
