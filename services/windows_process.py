"""Windows process identities, descendant snapshots and standard handles."""
from __future__ import annotations

import ctypes
from ctypes import wintypes as w
from functools import lru_cache
import os


class _ProcessEntry(ctypes.Structure):
    _fields_ = [("size", w.DWORD), ("usage", w.DWORD), ("pid", w.DWORD),
                ("heap", ctypes.c_size_t), ("module", w.DWORD), ("threads", w.DWORD),
                ("parent", w.DWORD), ("priority", w.LONG), ("flags", w.DWORD),
                ("executable", w.WCHAR * 260)]


@lru_cache(maxsize=1)
def _kernel():
    if os.name != "nt":
        raise OSError("native Windows process APIs required")
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    signatures = {
        "CreateToolhelp32Snapshot": (w.HANDLE, [w.DWORD, w.DWORD]),
        "Process32FirstW": (w.BOOL, [w.HANDLE, ctypes.POINTER(_ProcessEntry)]),
        "Process32NextW": (w.BOOL, [w.HANDLE, ctypes.POINTER(_ProcessEntry)]),
        "OpenProcess": (w.HANDLE, [w.DWORD, w.BOOL, w.DWORD]),
        "GetProcessTimes": (w.BOOL, [w.HANDLE] + [ctypes.POINTER(w.FILETIME)] * 4),
        "WaitForSingleObject": (w.DWORD, [w.HANDLE, w.DWORD]),
        "CloseHandle": (w.BOOL, [w.HANDLE]),
        "SetStdHandle": (w.BOOL, [w.DWORD, w.HANDLE]),
    }
    for name, (result, arguments) in signatures.items():
        function = getattr(kernel, name)
        function.restype, function.argtypes = result, arguments
    return kernel


def sync_std_handle(fd: int) -> None:
    """After ``os.dup2`` onto standard stream *fd*, point the process's standard handle at it.

    The C runtime does that itself only in a program it knows to be a console one, which
    python.exe is and the release sidecars (packaging/launcher/sidecar_launcher.c) are not.
    There the standard handle keeps the number ``dup2`` closed, and every child started
    without that stream named fails with "The handle is invalid", unless the number happens
    to have been reused. Does nothing on other systems.
    """
    if os.name != "nt":
        return
    import msvcrt

    # STD_INPUT_HANDLE, STD_OUTPUT_HANDLE and STD_ERROR_HANDLE are -10, -11 and -12.
    if not _kernel().SetStdHandle((-10 - fd) & 0xFFFFFFFF, msvcrt.get_osfhandle(fd)):
        raise ctypes.WinError(ctypes.get_last_error())


def process_start(pid: int) -> int | None:
    """Exact FILETIME creation identity, or None after process exit; access errors propagate."""
    kernel = _kernel()
    handle = kernel.OpenProcess(0x1000 | 0x100000, False, pid)  # limited query + synchronize
    if not handle:
        error = ctypes.get_last_error()
        if error == 87:  # ERROR_INVALID_PARAMETER: PID no longer exists
            return None
        raise ctypes.WinError(error)
    try:
        wait = kernel.WaitForSingleObject(handle, 0)
        if wait == 0:
            return None
        if wait != 258:  # WAIT_TIMEOUT: still running
            raise ctypes.WinError(ctypes.get_last_error())
        created, exited, kernel_time, user_time = (w.FILETIME() for _ in range(4))
        if not kernel.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                      ctypes.byref(kernel_time), ctypes.byref(user_time)):
            raise ctypes.WinError(ctypes.get_last_error())
        return (created.dwHighDateTime << 32) | created.dwLowDateTime
    finally:
        kernel.CloseHandle(handle)


def process_tree(root: int, maximum: int) -> dict[int, tuple[int, int]]:
    """Return discoverable descendants as PID -> (parent, creation FILETIME).

    Toolhelp supplies the parent graph without opening protected system processes.
    Query identity only for this tree, fail closed on inaccessible descendants, and
    keep traversing the captured graph if an intermediate parent exits during sampling.
    A process keeps the number of a parent that is gone, and Windows gives that number to
    new processes: one that started before its "parent" is not its child, and is left out.
    This does not attest escaped desktop SDK tools; the caller retains that refusal.
    """
    kernel = _kernel()
    snapshot = kernel.CreateToolhelp32Snapshot(0x00000002, 0)  # TH32CS_SNAPPROCESS
    if snapshot == w.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    parents: dict[int, int] = {}
    entry = _ProcessEntry()
    entry.size = ctypes.sizeof(entry)
    try:
        present = kernel.Process32FirstW(snapshot, ctypes.byref(entry))
        while present:
            if len(parents) >= maximum:
                raise RuntimeError("process_census_oversized")
            parents[entry.pid] = entry.parent
            present = kernel.Process32NextW(snapshot, ctypes.byref(entry))
        error = ctypes.get_last_error()
        if error != 18:  # ERROR_NO_MORE_FILES is the only successful terminal result
            raise ctypes.WinError(error)
    finally:
        kernel.CloseHandle(snapshot)
    if root not in parents:
        raise RuntimeError("process_census_incomplete")
    children: dict[int, list[int]] = {}
    for pid, parent in parents.items():
        children.setdefault(parent, []).append(pid)
    records: dict[int, tuple[int, int]] = {}
    visited: set[int] = set()
    pending = [(root, 0)]
    while pending:
        pid, parent_start = pending.pop()
        if pid in visited:
            continue
        start = process_start(pid)
        if start is not None and start < parent_start:
            continue
        visited.add(pid)
        pending.extend((child, parent_start if start is None else start) for child in children.get(pid, ()))
        if start is not None:
            records[pid] = (parents[pid], start)
    if root not in records:
        raise RuntimeError("process_census_incomplete")
    return records
