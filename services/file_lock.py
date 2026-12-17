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


def replace(source: Any, target: Any) -> None:
    """``os.replace`` that outlasts a reader: Windows refuses to replace an open file."""
    deadline = time.monotonic() + 3.0
    while True:
        try:
            os.replace(source, target)
            return
        except PermissionError:
            if os.name != "nt" or time.monotonic() >= deadline:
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
