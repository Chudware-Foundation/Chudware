"""Memory guards for heavy child tools (meshers, solvers, slicers).

A hosted session runs the daemon, the services worker and the agent runtime in one
memory-limited container. When a child tool outgrows that limit the kernel's OOM killer
picks a victim, and with equal ``oom_score_adj`` it picked the worker: the agent turn died
with "daemon connection closed" while the tool that caused it was never named.

* :func:`disposable_argv` starts a child with the highest ``oom_score_adj``, so the
  kernel kills the tool, not the session.
* :func:`memory_budget_bytes` is the share of this machine's (or container's) memory a
  single child tool may plan on, from the cgroup limit when there is one.
* :func:`killed_for_memory` reads a child's exit status for a SIGKILL.
"""
from __future__ import annotations

import os
import signal
import sys
from typing import Optional, Sequence

#: The share of the memory limit one child tool may use: the daemon, worker, agent
#: runtime and page cache share the rest.
BUDGET_FRACTION = 0.6
#: Set by the cell's actor launcher, which can read the cgroup; the sandbox cannot.
LIMIT_ENV = "CHUDWARE_MEMORY_LIMIT_BYTES"

_CGROUP_FILES = ("/sys/fs/cgroup/memory.max",                     # cgroup v2
                 "/sys/fs/cgroup/memory/memory.limit_in_bytes")   # cgroup v1
_UNLIMITED = 1 << 60


def _parse_limit(text: str) -> Optional[int]:
    text = text.strip()
    if not text.isdigit():
        return None  # "max" (v2) or garbage
    value = int(text)
    return value if 0 < value < _UNLIMITED else None


def _physical_bytes() -> Optional[int]:
    try:
        return int(os.sysconf("SC_PAGE_SIZE")) * int(os.sysconf("SC_PHYS_PAGES"))
    except (AttributeError, OSError, ValueError):
        pass
    if sys.platform == "win32":
        try:
            import ctypes

            class _Status(ctypes.Structure):
                _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                            ("ullTotalPhys", ctypes.c_ulonglong),
                            ("ullAvailPhys", ctypes.c_ulonglong),
                            ("ullTotalPageFile", ctypes.c_ulonglong),
                            ("ullAvailPageFile", ctypes.c_ulonglong),
                            ("ullTotalVirtual", ctypes.c_ulonglong),
                            ("ullAvailVirtual", ctypes.c_ulonglong),
                            ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]

            status = _Status()
            status.dwLength = ctypes.sizeof(_Status)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
                return int(status.ullTotalPhys)
        except (AttributeError, OSError):
            return None
    return None


def memory_limit_bytes() -> Optional[int]:
    """The memory this process tree may use: the cgroup limit, else physical RAM."""
    inherited = _parse_limit(os.environ.get(LIMIT_ENV, ""))
    limits = [inherited] if inherited else []
    for path in _CGROUP_FILES:
        try:
            with open(path, encoding="ascii") as handle:
                value = _parse_limit(handle.read())
        except OSError:
            continue
        if value:
            limits.append(value)
        break
    physical = _physical_bytes()
    if physical:
        limits.append(physical)
    return min(limits) if limits else None


def memory_budget_bytes() -> Optional[int]:
    """What one heavy child tool may plan on (None when the machine's size is unknown)."""
    limit = memory_limit_bytes()
    return int(limit * BUDGET_FRACTION) if limit else None


def gib(value: float) -> str:
    return f"{value / (1 << 30):.1f} GB"


def disposable_argv(argv: Sequence[str]) -> list[str]:
    """``argv`` started so the OOM killer takes it before the session (Linux only).

    A shell sets the child's own ``oom_score_adj`` to 1000 and execs the tool: no
    ``preexec_fn`` in a threaded worker. Raising one's own score needs no privilege;
    if /proc refuses, the tool still runs.
    """
    argv = [str(arg) for arg in argv]
    if not sys.platform.startswith("linux") or not os.path.exists("/bin/sh"):
        return argv
    return ["/bin/sh", "-c",
            'echo 1000 > /proc/self/oom_score_adj 2>/dev/null; exec "$0" "$@"', *argv]


def killed_for_memory(returncode: Optional[int]) -> bool:
    """True when a child ended by SIGKILL (as the OOM killer ends it), directly or via sh."""
    if returncode is None or os.name == "nt":
        return False
    return returncode in (-signal.SIGKILL, 128 + signal.SIGKILL)
