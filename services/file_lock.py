"""One exclusive interprocess file lock, and one atomic replace, for POSIX and Windows.

Windows takes byte 0, the range the C++ side locks with ``LockFileEx`` (core/agent/auth.cpp,
host/src/core/app_state.cpp), so Python and native writers of one file exclude each other.
"""
from __future__ import annotations

import errno
import os
import time
from contextlib import contextmanager
from typing import Any, Iterator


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
