"""Return heap a worker no longer uses to the OS.

glibc keeps freed memory in per-thread arenas: after an agent turn (event streaming, tool
results, renders on many threads) a worker held 130-200 MB of free arena space it never
gave back. ``release_freed_memory`` collects garbage, then asks glibc to trim every arena.
"""
from __future__ import annotations

import ctypes
import gc
import sys

_TRIM = None
_LOOKED_UP = False


def _malloc_trim():
    global _TRIM, _LOOKED_UP
    if not _LOOKED_UP:
        _LOOKED_UP = True
        if sys.platform.startswith("linux"):
            try:
                _TRIM = ctypes.CDLL(None).malloc_trim  # glibc only; musl has none
                _TRIM.argtypes = [ctypes.c_size_t]
                _TRIM.restype = ctypes.c_int
            except (OSError, AttributeError):
                _TRIM = None
    return _TRIM


def release_freed_memory() -> None:
    """Collect garbage and trim the C heap (Linux/glibc; elsewhere only collects)."""
    gc.collect()
    trim = _malloc_trim()
    if trim is not None:
        trim(0)
