"""Install the helper programs Chudware's features use, without asking the user for anything.

The rule (AGENTS.md, "Releases: one-click install, everything included"): nobody who installs
Chudware ever has to find, download or configure a dependency. ``tools.lock.json`` beside this
module pins every helper program to its official download and SHA-256. This module fetches
them from there, checks them, and unpacks them into ``<appdata>/Chudware/tools/<name>``.

Two callers, one code path:

* the installers run ``chudware-worker --module prewarm`` as their last step, so setup is
  finished when the installer is;
* the app's worker runs :func:`start_background` at start. Windows does not let a Microsoft
  Store package run anything while it installs, so there this is the setup; everywhere else
  it finishes what an interrupted or offline install could not.

The programs are never linked or imported; Chudware starts them as separate processes
(contracts/licenses.md). :func:`expose` and ``core/util/managed_tools.cpp`` put their folders
at the end of PATH, so a copy the user already has keeps winning.

Progress goes to ``tools/setup-status.json``, which the GUI's status bar shows. The file
``tools/setup-off`` pauses setup; the GUI creates and removes it.
"""
from __future__ import annotations

import contextlib
import glob
import hashlib
import json
import logging
import os
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath
from typing import Any, Callable, Iterator

_LOG = logging.getLogger(__name__)

LOCK_FILE = Path(__file__).with_name("tools.lock.json")
STATUS_NAME = "setup-status.json"
PAUSE_NAME = "setup-off"
MARKER_NAME = ".chudware-tool.json"
#: Left free on the disk after a tool is unpacked.
_SPARE_BYTES = 2 << 30
_ATTEMPTS = 4


class ToolSetupError(RuntimeError):
    """One tool could not be installed; the others go on."""


class Paused(Exception):
    """The user paused setup."""


def tools_root() -> Path:
    from services.paths import appdata_root

    return appdata_root() / "tools"


def platform_key() -> str:
    return "windows-x86_64" if os.name == "nt" else "macos" if sys.platform == "darwin" else "linux-x86_64"


def catalogue() -> list[dict[str, Any]]:
    """The pinned tools for this platform, in install order."""
    data = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
    return [tool for tool in data["tools"] if tool["platform"] == platform_key()]


def installed(tool: dict[str, Any], root: Path | None = None) -> bool:
    """Whether the managed copy of *tool* is the pinned one."""
    try:
        marker = json.loads(((root or tools_root()) / tool["name"] / MARKER_NAME).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    return marker.get("sha256") == tool["sha256"]


def _outside_path() -> str:
    """PATH without the managed folders."""
    managed = os.path.normcase(str(tools_root())) + os.sep
    return os.pathsep.join(entry for entry in os.environ.get("PATH", "").split(os.pathsep)
                           if not os.path.normcase(entry).startswith(managed))


def user_copy(tool: dict[str, Any]) -> bool:
    """Whether the user already has this program, where Chudware finds it."""
    if any(shutil.which(name, path=_outside_path()) for name in tool.get("commands", ())):
        return True
    return any(glob.glob(os.path.expandvars(pattern)) for pattern in tool.get("installed_at", ()))


def bin_dirs() -> list[str]:
    root = tools_root()
    return [os.path.normpath(root / tool["name"] / folder) for tool in catalogue() for folder in tool["bin"]]


def expose() -> None:
    """Append the managed tools to PATH; a folder that does not exist yet is harmless."""
    present = os.environ.get("PATH", "").split(os.pathsep)
    os.environ["PATH"] = os.pathsep.join(
        [entry for entry in present if entry] + [entry for entry in bin_dirs() if entry not in present])


def managed(name: str, relative: str) -> Path | None:
    """The file *relative* of the managed tool *name*, or None when it is not installed."""
    path = tools_root() / name / relative
    return path if path.is_file() else None


def not_ready(title: str, elsewhere: str) -> str:
    """What to tell the user when the tool *title* is missing: setup is bringing it, or, on a
    platform whose setup does not install it yet, *elsewhere*."""
    if any(tool["title"] == title for tool in catalogue()):
        return f"{title} is not ready yet. Chudware sets it up by itself; the status bar shows the progress."
    return elsewhere


# --------------------------------------------------------------------------- status

def _write_status(**fields: Any) -> None:
    root = tools_root()
    root.mkdir(parents=True, exist_ok=True)
    temporary = root / f".{STATUS_NAME}.{os.getpid()}"
    temporary.write_text(json.dumps({**fields, "updated": time.time()}), encoding="utf-8")
    with contextlib.suppress(OSError):  # the GUI may be reading it this instant
        os.replace(temporary, root / STATUS_NAME)


def status() -> dict[str, Any]:
    try:
        return json.loads((tools_root() / STATUS_NAME).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"state": "idle"}


def paused() -> bool:
    return (tools_root() / PAUSE_NAME).exists()


@contextlib.contextmanager
def _exclusive() -> Iterator[bool]:
    """One setup at a time across processes; the OS drops the lock when a holder dies."""
    root = tools_root()
    root.mkdir(parents=True, exist_ok=True)
    with open(root / ".setup.lock", "a+b") as handle:
        try:
            if os.name == "nt":
                import msvcrt

                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            yield False
            return
        yield True


# --------------------------------------------------------------------------- download

def _digest(path: Path) -> str:
    with open(path, "rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def download(tool: dict[str, Any], on_progress: Callable[[int, int], None]) -> Path:
    """Fetch the pinned archive, resuming what an earlier run left, and check its SHA-256."""
    folder = tools_root() / ".downloads"
    folder.mkdir(parents=True, exist_ok=True)
    part = folder / f"{tool['sha256']}.part"
    total = int(tool["size"])
    for attempt in range(_ATTEMPTS):
        have = part.stat().st_size if part.exists() else 0
        if have > total:
            part.unlink()
            have = 0
        if have < total:
            # SourceForge and others refuse urllib's default User-Agent.
            headers = {"User-Agent": "Chudware"}
            if have:
                headers["Range"] = f"bytes={have}-"
            try:
                with urllib.request.urlopen(urllib.request.Request(tool["url"], headers=headers),
                                            timeout=60) as response:
                    resumed = have and response.status == 206
                    have = have if resumed else 0
                    with open(part, "ab" if resumed else "wb") as out:
                        while chunk := response.read(1 << 20):
                            out.write(chunk)
                            have += len(chunk)
                            on_progress(have, total)
                            if paused():
                                raise Paused
                            if have > total:
                                break
            except (OSError, urllib.error.URLError) as exc:
                if attempt == _ATTEMPTS - 1:
                    raise ToolSetupError(f"could not download it ({exc})") from exc
                time.sleep(2 ** attempt)
                continue
        if have != total:
            continue
        if _digest(part) == tool["sha256"]:
            return part
        part.unlink()
    raise ToolSetupError("the download did not match its pinned checksum and was discarded")


# --------------------------------------------------------------------------- unpack

def _target(base: Path, member: str, strip: int) -> Path | None:
    """Where archive entry *member* goes, or None for the stripped leading folders."""
    parts = PurePosixPath(member.replace("\\", "/")).parts
    if not parts or ".." in parts or parts[0].startswith("/") or ":" in parts[0]:
        raise ToolSetupError(f"unsafe path in the archive: {member}")
    return base.joinpath(*parts[strip:]) if len(parts) > strip else None


def unpack(archive: Path, tool: dict[str, Any], destination: Path) -> None:
    strip = int(tool.get("strip", 0))
    if tool["archive"] == "zip":
        with zipfile.ZipFile(archive) as bundle:
            for entry in bundle.infolist():
                target = _target(destination, entry.filename, strip)
                if target is None or entry.is_dir():
                    continue
                target.parent.mkdir(parents=True, exist_ok=True)
                with bundle.open(entry) as source, open(_long(target), "wb") as out:
                    shutil.copyfileobj(source, out, 1 << 20)
    elif tool["archive"].startswith("tar."):
        with tarfile.open(archive) as bundle:
            for entry in bundle:
                target = _target(destination, entry.name, strip)
                if target is None or entry.isdir():
                    continue
                entry.name = target.relative_to(destination).as_posix()
                if entry.islnk():
                    entry.linkname = _target(destination, entry.linkname, strip).relative_to(destination).as_posix()
                bundle.extract(entry, destination, filter="data")
    elif tool["archive"] == "msi":
        # An administrative install only unpacks: no elevation, registry or shortcuts.
        _run(["msiexec", "/a", str(archive), "/qn", f"TARGETDIR={destination}"])
    elif tool["archive"] == "file":
        shutil.copyfile(archive, destination / tool["check"][0])
    elif tool["archive"] in ("7z", "nsis", "7z-bootstrap"):
        # 7-Zip reads installers as archives, so none of them ever runs here. It is the first
        # tool of the list, itself unpacked by upstream's single-file edition.
        _seven_zip("x", str(archive), f"-o{destination}", *tool.get("include", ()),
                   *(f"-x!{pattern}" for pattern in tool.get("exclude", ())),
                   bootstrap=tool["archive"] == "7z-bootstrap")
        for _ in range(strip):
            _drop_top_folder(destination)
    else:
        raise ToolSetupError(f"unknown archive type {tool['archive']!r}")
    _finish_unpack(tool, destination)


def _seven_zip(*arguments: str, bootstrap: bool = False) -> None:
    program = managed("sevenzip-bootstrap", "7zr.exe") if bootstrap else managed("sevenzip", "7z.exe")
    # Only this one tool is needed for setup itself, so a copy the user has does as well.
    found = str(program) if program else None
    if found is None and not bootstrap:
        installed_one = os.path.expandvars(r"%ProgramFiles%\7-Zip\7z.exe")
        found = installed_one if os.path.isfile(installed_one) else shutil.which("7z")
    if found is None:
        raise ToolSetupError("7-Zip, which unpacks it, is not set up yet")
    _run([found, *arguments, "-y", "-bso0", "-bsp0"])


def _finish_unpack(tool: dict[str, Any], destination: Path) -> None:
    """The steps after unpacking: archives inside the archive, renames and leftovers."""
    for verb, *arguments in tool.get("steps", ()):
        arguments = [argument.replace("{dir}", str(destination)) for argument in arguments]
        if verb == "7z":
            _seven_zip(*arguments)
        elif verb == "move":
            source, target = map(Path, arguments)
            target.parent.mkdir(parents=True, exist_ok=True)
            os.replace(source, target)
        elif verb == "copy":
            shutil.copyfile(*arguments)
        elif verb == "delete":
            path = Path(arguments[0])
            path.unlink() if path.is_file() else _remove(path)
        else:
            raise ToolSetupError(f"unknown setup step {verb!r}")
    if tool.get("vc_runtime"):
        # A clean Windows has no Visual C++ runtime. Chudware installs it beside its own
        # programs; lend it to a tool whose download does not include it.
        for library in Path(sys.argv[0]).resolve().parent.glob("*140*.dll"):
            if library.name.lower().startswith(("msvcp", "vcruntime", "vcomp", "concrt")):
                shutil.copyfile(library, destination / library.name)


def _drop_top_folder(destination: Path) -> None:
    folders = list(destination.iterdir())
    if len(folders) != 1 or not folders[0].is_dir():
        raise ToolSetupError("the archive does not have the expected single top folder")
    moved = folders[0].rename(destination.with_name(destination.name + "-top"))
    destination.rmdir()
    moved.rename(destination)


def _long(path: Path) -> str:
    text = os.path.abspath(path)
    return text if os.name != "nt" or text.startswith("\\\\") else "\\\\?\\" + text


def _run(command: list[str], timeout: float = 1800, expected: int = 0, cwd: Path | None = None,
         env: dict[str, str] | None = None) -> str:
    flags = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}
    try:
        done = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=timeout, cwd=cwd,
                              env={**os.environ, **(env or {})}, **flags)
    except (OSError, subprocess.SubprocessError) as exc:
        raise ToolSetupError(f"it does not start on this computer ({exc})") from exc
    output = done.stdout.decode("utf-8", "replace")
    if done.returncode != expected:
        raise ToolSetupError(f"it stopped with code {done.returncode}: {output.strip()[-300:]}")
    return output


def _remove(path: Path) -> None:
    if path.exists():
        shutil.rmtree(_long(path), ignore_errors=True)


def install(tool: dict[str, Any], on_progress: Callable[[int, int], None] = lambda *_: None) -> Path:
    """Download, check, unpack and test one tool, then put it in place in one step."""
    root = tools_root()
    root.mkdir(parents=True, exist_ok=True)
    needed = int(tool["size"]) + int(tool["unpacked"]) + _SPARE_BYTES
    if shutil.disk_usage(root).free < needed:
        raise ToolSetupError(f"it needs {needed / 1e9:.1f} GB of free disk space")
    archive = download(tool, on_progress)
    destination, staging, old = (root / name for name in (
        tool["name"], f".new-{tool['name']}", f".old-{tool['name']}"))
    _remove(staging)
    _remove(old)
    staging.mkdir()
    try:
        unpack(archive, tool, staging)
        program, *arguments = tool["check"]
        output = _run([str(staging / program), *arguments], timeout=300, cwd=staging,
                      expected=tool.get("check_exit", 0),
                      env={key: value.replace("{dir}", str(staging))
                           for key, value in tool.get("check_env", {}).items()})
        for log in staging.glob(tool["check_log"]) if tool.get("check_log") else ():
            output += log.read_text(encoding="utf-8", errors="replace")
            log.unlink()
        if tool["check_ok"] not in output:
            raise ToolSetupError("its self-test gave an unexpected answer")
        if destination.exists():
            os.replace(destination, old)
        os.replace(staging, destination)
        for command in tool.get("after", ()):
            step = [part.replace("{dir}", str(destination)) for part in command]
            _run([str(destination / step[0]), *step[1:]])
        # Last, because it is what marks the tool as installed.
        (destination / MARKER_NAME).write_text(json.dumps(
            {key: tool[key] for key in ("name", "version", "license", "url", "source", "sha256")}, indent=2),
            encoding="utf-8")
    except (OSError, ValueError, tarfile.TarError, zipfile.BadZipFile) as exc:
        raise ToolSetupError(str(exc)) from exc
    finally:
        _remove(staging)
        _remove(old)
    archive.unlink(missing_ok=True)
    return destination


def run(*, deadline: float | None = None,
        announce: Callable[[str], None] = lambda _text: None) -> dict[str, Any]:
    """Install every missing tool; returns what is ready and what failed, and never raises.

    ``deadline`` (``time.monotonic``) stops *starting* tools, so an installer stays bounded;
    the app's next start carries on, resuming a partial download.
    """
    with _exclusive() as mine:
        if not mine:
            return {**status(), "busy": True}
        pending = [tool for tool in catalogue() if not installed(tool) and not user_copy(tool)]
        failed: dict[str, str] = {}
        finished = 0
        state = "ready"
        for number, tool in enumerate(pending, 1):
            if paused():
                state = "paused"
                break
            if deadline is not None and time.monotonic() >= deadline:
                state = "incomplete"
                break
            announce(f"Setting up {tool['title']} ({number} of {len(pending)})")
            shown = 0.0

            def report(received: int, total: int) -> None:
                nonlocal shown
                if time.monotonic() - shown >= 0.5 or received >= total:
                    shown = time.monotonic()
                    _write_status(state="installing", title=tool["title"], number=number, count=len(pending),
                                  received=received, total=total, failed=failed)

            report(0, int(tool["size"]))
            try:
                install(tool, report)
                finished += 1
            except Paused:
                state = "paused"
                break
            except Exception as exc:  # noqa: BLE001 - one bad tool must not stop the rest
                _LOG.warning("Could not set up %s: %s", tool["title"], exc)
                failed[tool["title"]] = str(exc)
        if state == "ready" and failed:
            state = "incomplete"
        result = {"state": state, "installed": finished, "failed": failed}
        if pending:
            _write_status(**result)
        elif status().get("state") != "idle":
            _write_status(state="idle")
        return result


def start_background() -> threading.Thread | None:
    """Finish setup on a daemon thread. Does nothing in a web cell or when switched off."""
    from services.agent import request_context

    if request_context.in_cell() or os.environ.get("CHUDWARE_NO_AUTO_SETUP"):
        return None

    def work() -> None:
        from services.agent import omp_runtime

        try:
            if not paused():
                omp_runtime.prepare()
            while run()["state"] == "paused":
                while paused():
                    time.sleep(2)
        except Exception:  # noqa: BLE001 - the next start tries again
            _LOG.exception("Background tool setup stopped")

    thread = threading.Thread(target=work, name="chudware-tool-setup", daemon=True)
    thread.start()
    return thread
