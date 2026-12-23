"""Install the helper programs Chudware's features use, without asking the user for anything.

The rule (AGENTS.md, "Releases: one-click install, everything included"): nobody who installs
Chudware ever has to find, download or configure a dependency. ``tools.lock.json`` beside this
module pins every helper program to its official download and SHA-256. This module fetches
them from there, checks them, and unpacks them into ``<appdata>/Chudware/tools/<name>``.

Two callers, one code path:

* the installers run ``chudware-worker --module prewarm`` as their last step, so setup is
  finished when the installer is;
* the app's worker runs :func:`start_background` at start. Windows does not let a Microsoft
  Store package run anything while it installs, so there this is the whole setup; everywhere
  else it finishes what an interrupted, offline or silent install left.

The programs are never linked or imported; Chudware starts them as separate processes
(contracts/licenses.md). :func:`expose` and ``core/util/managed_tools.cpp`` put their folders
at the end of PATH, after those of the copies the user already has.

Progress goes to ``tools/setup-status.json``, which the GUI's status bar shows. The file
``tools/setup-off`` pauses setup; the GUI creates and removes it. ``CHUDWARE_NO_AUTO_SETUP=1``
turns all of it off, and with it the Copilot runtime's background updates.
"""
from __future__ import annotations

import contextlib
import faulthandler
import glob
import hashlib
import io
import json
import logging
import os
import re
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

from services.net import egress

_LOG = logging.getLogger(__name__)
COPILOT_TITLE = "AI copilot (Oh My Pi)"

LOCK_FILE = Path(__file__).with_name("tools.lock.json")
STATUS_NAME = "setup-status.json"
STACKS_NAME = "setup-stacks.txt"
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


def installed_copy(tool: dict[str, Any]) -> str | None:
    """The program in a usual install folder outside PATH, the newest version when there are
    several. ``installedCopyDir`` in ``core/util/managed_tools.cpp`` is the same in C++."""
    for pattern in tool.get("installed_at", ()):
        found = [path for path in glob.glob(os.path.expandvars(pattern)) if os.path.isfile(path)]
        if found:
            return max(found, key=lambda path: [int(number) for number in re.findall("[0-9]+", path)])
    return None


def user_copy(tool: dict[str, Any]) -> bool:
    """Whether the user already has this program, on PATH or where :func:`expose` adds it.

    Never for an ``always`` tool: the app tests which build is right and may refuse theirs."""
    if tool.get("always"):
        return False
    if any(shutil.which(name, path=_outside_path()) for name in tool.get("commands", ())):
        return True
    return installed_copy(tool) is not None


def bin_dirs() -> list[str]:
    """For each tool the folder of the user's own copy, when there is one, and then ours."""
    root = tools_root()
    folders = []
    for tool in catalogue():
        own = installed_copy(tool)
        if own:
            folders.append(os.path.dirname(os.path.normpath(own)))
        folders += [os.path.normpath(root / tool["name"] / folder) for folder in tool["bin"]]
    return folders


def expose() -> None:
    """Append :func:`bin_dirs` to PATH; a folder that does not exist yet is harmless."""
    present = os.environ.get("PATH", "").split(os.pathsep)
    os.environ["PATH"] = os.pathsep.join(
        [entry for entry in present if entry] + [entry for entry in bin_dirs() if entry not in present])


def managed(name: str, relative: str) -> Path | None:
    """The file *relative* of the managed tool *name*, or None when it is not installed."""
    path = tools_root() / name / relative
    return path if path.is_file() else None


def not_ready(title: str, elsewhere: str, override: str | None = None) -> str:
    """What to tell the user when the tool *title* is missing: setup is bringing it, or, on a
    platform whose setup does not install it yet, *elsewhere*. *override* is the environment
    variable that can name another copy; when it is set, it is what is wrong."""
    value = os.environ.get(override) if override else None
    if value:
        return (f'{title} cannot start: {override} is set to "{value}", which is not a working copy of it. '
                "Correct or remove that setting.")
    if any(tool["title"] == title for tool in catalogue()):
        return f"{title} is not ready yet. Chudware sets it up by itself; the status bar shows the progress."
    return elsewhere


# --------------------------------------------------------------------------- status

def _write_status(**fields: Any) -> None:
    root = tools_root()
    temporary = root / f".{STATUS_NAME}.{os.getpid()}"
    with contextlib.suppress(OSError):  # a full disk, or the GUI reading it this instant
        root.mkdir(parents=True, exist_ok=True)
        temporary.write_text(json.dumps({**fields, "updated": time.time()}), encoding="utf-8")
        os.replace(temporary, root / STATUS_NAME)


def status() -> dict[str, Any]:
    try:
        return json.loads((tools_root() / STATUS_NAME).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"state": "idle"}


def switched_off() -> bool:
    """Whether an administrator turned the unattended setup off."""
    return bool(os.environ.get("CHUDWARE_NO_AUTO_SETUP"))


def paused() -> bool:
    """Whether the user paused setup from the status bar."""
    return (tools_root() / PAUSE_NAME).exists()


@contextlib.contextmanager
def _exclusive() -> Iterator[bool]:
    """One setup at a time across processes; the OS drops the lock when a holder dies."""
    root = tools_root()
    try:
        root.mkdir(parents=True, exist_ok=True)
        handle = open(root / ".setup.lock", "a+b")
    except OSError:
        yield False
        return
    with handle:
        yield _lock(handle)


def _lock(handle: Any) -> bool:
    """Take an exclusive, non-blocking OS lock on an open file; the OS drops it with the process."""
    try:
        if os.name == "nt":
            import msvcrt

            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl

            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        return False
    return True


_owner: Any = None
_stacks: Any = None  # the open setup-stacks.txt; faulthandler writes to it later


def _claim_setup() -> bool:
    """Whether this process does first-start setup. hostd starts several workers; the first
    to ask keeps a lock for its whole life and the rest leave setup to it."""
    global _owner
    if _owner is not None:
        return True
    try:
        root = tools_root()
        root.mkdir(parents=True, exist_ok=True)
        handle = open(root / ".setup-owner.lock", "a+b")
    except OSError:
        return False
    if not _lock(handle):
        handle.close()
        return False
    _owner = handle
    return True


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
            if have > total:
                part.unlink()
            continue
        if _digest(part) == tool["sha256"]:
            return part
        part.unlink()
    if part.exists():
        raise ToolSetupError("the download stopped early; the next start goes on from there")
    raise ToolSetupError("the download did not match its pinned checksum and was discarded")


# --------------------------------------------------------------------------- unpack

def _target(base: Path, member: str, strip: int) -> Path | None:
    """Where archive entry *member* goes, or None for the stripped leading folders."""
    parts = PurePosixPath(member.replace("\\", "/")).parts
    if not parts or ".." in parts or parts[0].startswith("/") or any(":" in part for part in parts):
        raise ToolSetupError(f"unsafe path in the archive: {member}")
    return base.joinpath(*parts[strip:]) if len(parts) > strip else None


def _parts(tool: dict[str, Any]) -> list[dict[str, Any]]:
    """The tool's own download and, for a Linux package, those of the libraries it needs."""
    return [tool, *tool.get("also", ())]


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
                if os.name != "nt" and entry.external_attr >> 16 & 0o111:  # zipfile drops the mode
                    target.chmod(0o755)
    elif tool["archive"].startswith("tar"):
        with tarfile.open(archive) as bundle:
            _unpack_tar(bundle, destination, strip)
    elif tool["archive"] == "deb":
        _unpack_deb(archive, destination)
    elif tool["archive"] == "msi":
        _unpack_msi(archive, destination)
    elif tool["archive"] == "file":
        shutil.copyfile(archive, destination / tool["check"][0])
    elif tool["archive"] == "appimage":
        image = destination / ".image"
        shutil.copyfile(archive, image)
        _unpack_appimage(image, destination)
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


def _unpack_tar(bundle: tarfile.TarFile, destination: Path, strip: int, prefix: str = "") -> None:
    for entry in bundle:
        if entry.isdir() or not entry.name.removeprefix("./").startswith(prefix):
            continue  # folders are made as needed; a Debian package starts with one named "."
        target = _target(destination, entry.name.removeprefix("./"), strip)
        if target is None:
            continue
        entry.name = target.relative_to(destination).as_posix()
        if entry.islnk():
            entry.linkname = _target(destination, entry.linkname.removeprefix("./"),
                                     strip).relative_to(destination).as_posix()
        bundle.extract(entry, destination, filter="data")


def _unpack_appimage(image: Path, destination: Path) -> None:
    """Unpack an AppImage with its own option for that, which needs no FUSE."""
    image.chmod(0o755)
    _run([str(image), "--appimage-extract"], cwd=destination)
    image.unlink()
    unpacked = destination / "squashfs-root"
    if unpacked.is_symlink():  # some runtimes unpack to AppDir and leave a link
        folder = unpacked.resolve()
        unpacked.unlink()
        unpacked = folder
    for entry in unpacked.iterdir():
        os.replace(entry, destination / entry.name)
    unpacked.rmdir()


def _unpack_deb(package: Path, destination: Path, folder: str = "") -> None:
    """Unpack what a Debian package installs in ``folder`` (or all of it, in place), without dpkg
    or root: the package is an ``ar`` archive with a tar in it. Menu entries and links elsewhere
    are left out."""
    prefix = folder + "/" if folder else ""
    with open(package, "rb") as handle:
        if handle.read(8) != b"!<arch>\n":
            raise ToolSetupError(f"{package.name} is not a Debian package")
        while len(header := handle.read(60)) == 60:
            size = int(header[48:58])
            if header[:16].startswith(b"data.tar"):
                data = io.BytesIO(handle.read(size))
                if b".zst" in header[:16] and "zst" not in tarfile.TarFile.OPEN_METH:
                    try:  # tarfile reads zst from Python 3.14, which releases ship
                        import zstandard
                    except ImportError:
                        raise ToolSetupError("this package needs Python 3.14 or newer to unpack; "
                                             f"this is {sys.version.split()[0]}") from None
                    data = zstandard.ZstdDecompressor().stream_reader(data, read_across_frames=True)
                with tarfile.open(fileobj=data, mode="r|*") as bundle:
                    _unpack_tar(bundle, destination, prefix.count("/"), prefix)
                return
            handle.seek(size + size % 2, os.SEEK_CUR)
    raise ToolSetupError(f"{package.name} has no files in it")


def _unpack_msi(archive: Path, destination: Path) -> None:
    """Lay an MSI's files out as an administrative install does, without msiexec.

    Windows runs one installation at a time, and Chudware's own MSI sets the tools up while
    it still holds that lock, so `msiexec /a` stopped there with code 1618. Reading the
    package's tables and unpacking its cabinets takes no lock, and it also reads the
    Microsoft Store version's redirected AppData, which the Windows Installer service cannot.
    """
    directories, files, cabinets = _read_msi(archive, destination)
    places = msi_layout(directories, files)
    unpacked = destination / ".msi-files"
    for cabinet in cabinets:
        _seven_zip("x", str(cabinet), f"-o{unpacked}")
        cabinet.unlink()
    for key, place in places.items():
        source = unpacked / key
        if not source.is_file():
            raise ToolSetupError(f"the package has no file {key} in its cabinets")
        target = destination / place
        os.makedirs(_long(target.parent), exist_ok=True)
        os.replace(_long(source), _long(target))
    _remove(unpacked)


def _long_name(name: str) -> str:
    """The long half of an MSI "short|long" name."""
    return name.split("|", 1)[-1]


def msi_layout(directories: dict[str, tuple[str, str]], files: dict[str, tuple[str, str, int]]) -> dict[str, str]:
    """Where an administrative install puts each file: its File key -> a relative path.

    *directories* maps a Directory key to (parent key, DefaultDir), *files* a File key to
    (Directory key of its component, FileName, Sequence). An administrative install names
    each folder by the source half of "target:source" and leaves out ".", so TARGETDIR is
    the root. Of files that go to one place (a runtime's x64 and Arm builds), the first in
    sequence stays: Windows Installer does not replace a file with one of the same version.
    """
    resolved: dict[str, PurePosixPath] = {}

    def folder(key: str, seen: tuple[str, ...] = ()) -> PurePosixPath:
        if key in resolved:
            return resolved[key]
        if key in seen or key not in directories:
            raise ToolSetupError(f"the package's folder {key} does not lead to its root")
        parent, default = directories[key]
        name = _long_name(default.split(":", 1)[-1])
        if parent in ("", key):  # TARGETDIR, the root, is named "SourceDir"
            path = PurePosixPath()
        else:
            path = folder(parent, seen + (key,))
            if name != ".":
                path = path / name
        resolved[key] = path
        return path

    layout = {}
    for key, (directory, name, _sequence) in files.items():
        relative = (folder(directory) / _long_name(name)).as_posix()
        if _target(Path("."), relative, 0) is None:
            raise ToolSetupError(f"unsafe path in the package: {relative}")
        layout[key] = relative
    first: dict[str, str] = {}
    for key in sorted(layout, key=lambda key: files[key][2]):
        first.setdefault(layout[key].lower(), key)
    kept = set(first.values())
    return {key: relative for key, relative in layout.items() if key in kept}


def _read_msi(archive: Path, destination: Path):
    """The Directory and File tables of *archive*, and its cabinets saved under *destination*."""
    import ctypes
    from ctypes import wintypes

    msi = ctypes.WinDLL("msi")
    handle = wintypes.ULONG
    msi.MsiOpenDatabaseW.argtypes = (wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.POINTER(handle))
    msi.MsiDatabaseOpenViewW.argtypes = (handle, wintypes.LPCWSTR, ctypes.POINTER(handle))
    msi.MsiViewExecute.argtypes = (handle, handle)
    msi.MsiViewFetch.argtypes = (handle, ctypes.POINTER(handle))
    msi.MsiRecordGetStringW.argtypes = (handle, ctypes.c_uint, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD))
    msi.MsiRecordReadStream.argtypes = (handle, ctypes.c_uint, ctypes.c_char_p, ctypes.POINTER(wintypes.DWORD))
    msi.MsiCloseHandle.argtypes = (handle,)

    def check(code: int, what: str) -> None:
        if code:
            raise ToolSetupError(f"Windows could not read the package ({what}: error {code})")

    def rows(database, query: str):
        view = handle()
        check(msi.MsiDatabaseOpenViewW(database, query, ctypes.byref(view)), query)
        try:
            check(msi.MsiViewExecute(view, 0), query)
            while True:
                record = handle()
                if msi.MsiViewFetch(view, ctypes.byref(record)):  # ERROR_NO_MORE_ITEMS
                    return
                try:
                    yield record
                finally:
                    msi.MsiCloseHandle(record)
        finally:
            msi.MsiCloseHandle(view)

    def text(record, field: int) -> str:
        size = wintypes.DWORD(0)
        msi.MsiRecordGetStringW(record, field, ctypes.create_unicode_buffer(1), ctypes.byref(size))
        size.value += 1
        buffer = ctypes.create_unicode_buffer(size.value)
        check(msi.MsiRecordGetStringW(record, field, buffer, ctypes.byref(size)), "a table field")
        return buffer.value

    database = handle()
    check(msi.MsiOpenDatabaseW(str(archive), None, ctypes.byref(database)), "open")  # read-only
    try:
        directories = {text(r, 1): (text(r, 2), text(r, 3)) for r in
                       rows(database, "SELECT `Directory`, `Directory_Parent`, `DefaultDir` FROM `Directory`")}
        files = {text(r, 1): (text(r, 2), text(r, 3), int(text(r, 4))) for r in
                 rows(database, "SELECT `File`.`File`, `Component`.`Directory_`, `File`.`FileName`, `File`.`Sequence` "
                                "FROM `File`, `Component` WHERE `File`.`Component_` = `Component`.`Component`")}
        cabinets = []
        destination.mkdir(parents=True, exist_ok=True)
        for name in [text(r, 1) for r in rows(database, "SELECT `Cabinet` FROM `Media`")]:
            if not name:
                continue
            if not name.startswith("#"):
                raise ToolSetupError(f"the package keeps its files in {name}, beside it")
            saved = destination / f".{len(cabinets)}.cab"
            with open(_long(saved), "wb") as out:
                for record in rows(database, f"SELECT `Data` FROM `_Streams` WHERE `Name` = '{name[1:]}'"):
                    chunk = ctypes.create_string_buffer(1 << 20)
                    while True:
                        size = wintypes.DWORD(len(chunk))
                        check(msi.MsiRecordReadStream(record, 1, chunk, ctypes.byref(size)), name)
                        if not size.value:
                            break
                        out.write(chunk.raw[:size.value])
            if not saved.stat().st_size:
                raise ToolSetupError(f"the package has no cabinet {name}")
            cabinets.append(saved)
    finally:
        msi.MsiCloseHandle(database)
    return directories, files, cabinets


def _seven_zip(*arguments: str, bootstrap: bool = False) -> None:
    program = managed("sevenzip-bootstrap", "7zr.exe") if bootstrap else managed("sevenzip", "7z.exe")
    if program is None:
        raise ToolSetupError("7-Zip, which unpacks it, is not set up yet")
    _run([str(program), *arguments, "-y", "-bso0", "-bsp0"])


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
        elif verb == "link":
            target, link = arguments  # a relative target, as in ln -s
            Path(link).parent.mkdir(parents=True, exist_ok=True)
            os.symlink(target, link)
        elif verb == "appimage":
            _unpack_appimage(Path(arguments[0]), destination)
        elif verb == "debs":  # a folder of packages, and the installed folder to keep of them
            folder = Path(arguments[0])
            for package in sorted(folder.glob("*.deb")):
                _unpack_deb(package, destination, arguments[1])
            _remove(folder)
        elif verb == "delete":
            path = Path(arguments[0])
            path.unlink() if path.is_file() else _remove(path)
        else:
            raise ToolSetupError(f"unknown setup step {verb!r}")
    if tool.get("vc_runtime"):
        # A clean Windows has no Visual C++ runtime. Chudware installs it beside its own
        # programs; lend it to a tool whose download does not include it.
        from services.reentry import install_dir

        for library in (install_dir() or Path(sys.argv[0]).resolve().parent).glob("*140*.dll"):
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


def _run(command: list[str] | str, timeout: float = 1800, expected: int = 0, cwd: Path | None = None,
         env: dict[str, str] | None = None) -> str:
    # Below normal priority, so unpacking in the background never slows the app down.
    flags = ({"creationflags": subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS}
             if os.name == "nt" else {})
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


def _put_back(destination: Path, old: Path) -> None:
    """Return the old copy to its place when no new one took it."""
    if old.exists() and not destination.exists():
        os.replace(old, destination)


def _swap(staging: Path, destination: Path, old: Path) -> None:
    """Put the new copy in place of the old one, which comes back when that fails. An antivirus
    scan or a running copy can hold a folder for a moment, so it tries a few times."""
    for attempt in range(_ATTEMPTS):
        try:
            if destination.exists():
                os.replace(destination, old)
            os.replace(staging, destination)
            return
        except OSError:
            with contextlib.suppress(OSError):
                _put_back(destination, old)
            if attempt == _ATTEMPTS - 1:
                raise
            time.sleep(2 ** attempt)


def install(tool: dict[str, Any], on_progress: Callable[[int, int], None] = lambda *_: None) -> Path:
    """Download, check, unpack and test one tool, then put it in place in one step."""
    root = tools_root()
    root.mkdir(parents=True, exist_ok=True)
    needed = sum(int(part["size"]) for part in _parts(tool)) + int(tool["unpacked"]) + _SPARE_BYTES
    if shutil.disk_usage(root).free < needed:
        raise ToolSetupError(f"it needs {needed / 1e9:.1f} GB of free disk space")
    archives = [download(part, on_progress) for part in _parts(tool)]
    destination, staging, old = (root / name for name in (
        tool["name"], f".new-{tool['name']}", f".old-{tool['name']}"))
    try:
        _put_back(destination, old)  # an earlier run was stopped in the middle of the swap
        _remove(staging)
        _remove(old)
        staging.mkdir()
        for library in archives[1:]:  # the same kind of archive, with no steps of its own
            unpack(library, {"archive": tool["archive"]}, staging)
        unpack(archives[0], tool, staging)
        program, *arguments = tool["check"]
        if tool.get("data"):
            # A source tree or data set, with nothing to run: the self-test reads the file.
            output = (staging / program).read_text(encoding="utf-8", errors="replace")
        else:
            output = _run([str(staging / program), *arguments], timeout=300, cwd=staging,
                          expected=tool.get("check_exit", 0),
                          env={key: value.replace("{dir}", str(staging))
                               for key, value in tool.get("check_env", {}).items()})
        for log in staging.glob(tool["check_log"]) if tool.get("check_log") else ():
            output += log.read_text(encoding="utf-8", errors="replace")
            log.unlink()
        if tool["check_ok"] not in output:
            raise ToolSetupError("its self-test gave an unexpected answer")
        _swap(staging, destination, old)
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
        if destination.exists():  # else the old copy is the only one left
            _remove(old)
    for archive in archives:
        archive.unlink(missing_ok=True)
    return destination


def _drop_stale_downloads() -> None:
    """Delete partial downloads of versions that are no longer pinned."""
    wanted = {f"{part['sha256']}.part" for tool in catalogue() for part in _parts(tool)}
    for part in (tools_root() / ".downloads").glob("*.part"):
        if part.name not in wanted:
            with contextlib.suppress(OSError):
                part.unlink()


def _missing() -> list[dict[str, Any]]:
    """The tools still to install, in install order."""
    return [tool for tool in catalogue() if not installed(tool) and not user_copy(tool)]


def _copilot_missing() -> bool:
    """Whether setup will download the copilot runtime."""
    from services.agent import omp_runtime

    try:
        return omp_runtime.locate() is None
    except omp_runtime.OmpRuntimeError:  # CHUDWARE_OMP_BIN names no program: nothing to download
        return False


def run(*, deadline: float | None = None,
        announce: Callable[[str], None] = lambda _text: None,
        copilot: Callable[[], dict[str, Any]] | None = None,
        only: set[str] | None = None) -> dict[str, Any]:
    """Install every missing tool; returns what is ready and what failed, and never raises.

    ``deadline`` (``time.monotonic``) stops *starting* tools, so an installer stays bounded;
    the app's next start carries on, resuming a partial download. ``copilot`` sets up the
    copilot runtime once the tools are done; until it reports ready, setup is not ready.
    ``only`` names the tools to set up now, and leaves the rest for later.
    """
    if switched_off():
        return {"state": "off", "installed": 0, "failed": {}}
    with _exclusive() as mine:
        if not mine:
            return {**status(), "busy": True}
        _drop_stale_downloads()
        pending = [tool for tool in _missing() if only is None or tool["name"] in only]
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
        if copilot is not None and state != "paused":
            announce(f"Setting up {COPILOT_TITLE}")
            _write_status(state="installing", title=COPILOT_TITLE, number=len(pending) + 1,
                          count=len(pending) + 1, received=0, total=0, failed=failed)
            outcome = copilot()
            if outcome.get("state") != "ready":
                failed[COPILOT_TITLE] = str(outcome.get("error") or f"it is {outcome.get('state')}")
            else:
                finished += 1
        if state == "ready" and failed:
            state = "incomplete"
        result = {"state": state, "installed": finished, "failed": failed}
        if only is not None:
            return result  # the rest is still to do: the next full run writes the state
        if pending or failed:
            _write_status(**result)
        elif status().get("state") != "idle":
            _write_status(state="idle")
        return result


# Whether start_background() may import the tool registry on its caller's thread (see there).
PRELOAD_REGISTRY = os.name == "nt"


def start_background() -> threading.Thread | None:
    """Do or finish setup on a daemon thread, the copilot runtime first. Does nothing in a web
    cell, when switched off, or in a worker other than the one that claimed setup. Call it
    before the process starts other threads: on Windows it loads the tool registry on the calling
    thread when there is something to set up."""
    global _stacks
    from services.agent import request_context

    if request_context.in_cell() or switched_off() or egress.locked() or not _claim_setup():
        return None

    def work() -> None:
        from services.agent import omp_runtime

        try:
            while paused():
                time.sleep(2)
            # The copilot goes first so it is usable soonest. If that fails (on a first start
            # every tool is unpacking at once), run() tries again after the tools and does
            # not report setup ready until it is installed.
            first = omp_runtime.prepare()
            retry = None
            if first.get("state") != "ready":
                _LOG.warning("Copilot runtime setup failed; trying again after the tools: %s",
                             first.get("error") or first)
                retry = omp_runtime.prepare
            while run(copilot=retry)["state"] == "paused":
                while paused():
                    time.sleep(2)
        except Exception:  # noqa: BLE001 - the next start tries again
            _LOG.exception("Background tool setup stopped")
        finally:
            faulthandler.cancel_dump_traceback_later()
            if _stacks is not None:
                _stacks.close()

    _write_status(state="starting")
    # If setup has not finished in ten minutes, write every thread's stack next to the status
    # file, so a hang on a customer's PC (or in the Store check) shows where it stopped.
    with contextlib.suppress(OSError):
        _stacks = open(tools_root() / STACKS_NAME, "w", encoding="utf-8")
        faulthandler.dump_traceback_later(600, file=_stacks)
    # Load the tool registry's native libraries here, on the caller's thread, before any other
    # thread starts. The worker's prompt warm-up imports them too, and the Store version's
    # first-start setup hung for good when two threads loaded them at once: Windows runs a
    # DLL's start-up code under its loader lock. Elsewhere this cost the worker's first
    # reply about 0.9 s at every app start, so the warm-up's thread loads it there. So it does
    # on Windows once everything is installed: the setup thread then loads no library, and the
    # import held back the first reply of every start (20 s in the Store version).
    if PRELOAD_REGISTRY and (_copilot_missing() or _missing()):
        import services.mcp.server  # noqa: F401

    thread = threading.Thread(target=work, name="chudware-tool-setup", daemon=True)
    thread.start()
    return thread
