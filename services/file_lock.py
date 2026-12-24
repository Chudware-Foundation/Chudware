"""One exclusive interprocess file lock, one atomic replace, and replace-tolerant reads, for
POSIX and Windows.

Windows takes byte 0, the range the C++ side locks with ``LockFileEx`` (core/agent/auth.cpp,
host/src/core/app_state.cpp), so Python and native writers of one file exclude each other.
"""
from __future__ import annotations

import errno
import os
import time
from contextlib import contextmanager
from typing import Any, BinaryIO, Iterator


def _replace_within_folder(source: Any, target: Any) -> bool:
    """Replace *target* by *source* beside it where Windows refuses ``os.replace``.

    The Python side of ``renameWithinFolder`` in core/util/platform_paths.cpp, which says why.
    """
    source, target = os.path.abspath(os.fsdecode(source)), os.path.abspath(os.fsdecode(target))
    folder, name = os.path.split(target)
    if os.path.dirname(source) != folder:
        return False
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    set_information = ctypes.WinDLL("ntdll").NtSetInformationFile
    set_information.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.LPVOID,
                                wintypes.ULONG, ctypes.c_int]
    set_information.restype = ctypes.c_long

    encoded = name.encode("utf-16-le", "surrogatepass")

    class RenameInfo(ctypes.Structure):  # FILE_RENAME_INFORMATION_EX
        _fields_ = [("flags", wintypes.DWORD), ("root", wintypes.HANDLE),
                    ("name_bytes", wintypes.DWORD), ("name", ctypes.c_byte * (len(encoded) + 2))]

    # DELETE | SYNCHRONIZE; FILE_SHARE_READ | WRITE | DELETE; OPEN_EXISTING.
    handle = create(source, 0x00110000, 0x7, None, 3, 0x80, None)
    if handle is None or handle == ctypes.c_void_p(-1).value:
        return False
    try:
        # Replace if it exists, with POSIX semantics. 65 is FileRenameInformationEx.
        info = RenameInfo(0x3, None, len(encoded))
        ctypes.memmove(info.name, encoded, len(encoded))
        status = (ctypes.c_void_p * 2)()
        return set_information(handle, status, ctypes.byref(info), ctypes.sizeof(info), 65) >= 0
    finally:
        kernel.CloseHandle(wintypes.HANDLE(handle))


def replace(source: Any, target: Any) -> None:
    """``os.replace`` that outlasts a reader: Windows refuses to replace an open file."""
    deadline = time.monotonic() + 3.0
    while True:
        try:
            os.replace(source, target)
            return
        except PermissionError:
            if os.name != "nt":
                raise
            if _replace_within_folder(source, target):
                return
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.01)


def read_text(path: Any) -> str:
    """The text of a file another process may be replacing right now."""
    deadline = time.monotonic() + 0.5
    while True:
        try:
            with open(path, encoding="utf-8") as handle:
                return handle.read()
        except PermissionError:
            if os.name != "nt" or time.monotonic() >= deadline:
                raise
            time.sleep(0.01)


def open_shared(path: Any) -> BinaryIO:
    """Open *path* for binary reading while a writer may be renaming a new file over it.

    A native save (``publish_open_file`` in core/doc/stepplus.cpp) renames its stage over
    the target and keeps that handle, with delete access, until it closes. Python's
    ``open`` on Windows shares only read and write, so it fails with a sharing violation
    in that window. Opening with delete sharing too, as the core reader does, reads
    either the old or the new file and does not block the rename. Elsewhere this is
    ``open(path, "rb")``.
    """
    if os.name != "nt":
        return open(path, "rb")
    import ctypes
    import msvcrt
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    name = os.fsdecode(path)
    # GENERIC_READ; FILE_SHARE_READ | WRITE | DELETE; OPEN_EXISTING; FILE_ATTRIBUTE_NORMAL.
    handle = create(name, 0x80000000, 0x7, None, 3, 0x80, None)
    if handle is None or handle == ctypes.c_void_p(-1).value:
        code = ctypes.get_last_error()
        raise OSError(None, ctypes.FormatError(code), name, code)
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except OSError:
        kernel.CloseHandle(wintypes.HANDLE(handle))
        raise
    return os.fdopen(fd, "rb")


@contextmanager
def exclusive(handle: Any) -> Iterator[None]:
    """Hold an exclusive lock on the open file *handle*, waiting as long as it takes."""
    fd = handle.fileno()
    if os.name != "nt":
        import fcntl

        fcntl.flock(fd, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(fd, fcntl.LOCK_UN)
        return
    import msvcrt

    def at_start(mode: int) -> None:
        position = os.lseek(fd, 0, os.SEEK_CUR)
        os.lseek(fd, 0, os.SEEK_SET)
        try:
            msvcrt.locking(fd, mode, 1)
        finally:
            os.lseek(fd, position, os.SEEK_SET)

    while True:  # LK_LOCK gives up after ten seconds; a token refresh can hold longer
        try:
            at_start(msvcrt.LK_NBLCK)
            break
        except OSError as exc:
            if exc.errno not in (errno.EACCES, errno.EDEADLK):
                raise
            time.sleep(0.02)
    try:
        yield
    finally:
        at_start(msvcrt.LK_UNLCK)
