"""What the MCP server process gives back while its client is not calling.

A client keeps the server for a whole session, most of it between calls. Two quiet seconds
after a call the C heap returns its free pages, and after two quiet minutes the geometry kept
for the last document goes too: the next picture reads it again. That also covers a document
that the app or another client closed, which this process is not told about. The engine closes
the parts that it opened to read the faces of mates. The app's agent worker does the same when
it stops an idle agent runtime.
"""
from __future__ import annotations

import contextlib
import ctypes
import gc
import sys
import threading
import time
from typing import Callable

TRIM_AFTER_S = 2.0
DROP_AFTER_S = 120.0


def _glibc(name: str):
    """A function of glibc, or None where the C library is another one."""
    if not sys.platform.startswith("linux"):
        return None
    try:
        function = getattr(ctypes.CDLL(None), name)
    except (OSError, AttributeError):  # musl
        return None
    function.restype = ctypes.c_int
    return function


def limit_free_heap() -> None:
    """Let each thread's heap keep 2 MB of free memory, and map blocks from 4 MB on their own.

    The daemon sets the same (core/hostd/main.cpp). By default glibc raises both limits to
    what a large picture needed, up to 64 MB for each thread that ran a tool."""
    if mallopt := _glibc("mallopt"):
        mallopt(-1, 2 << 20)  # M_TRIM_THRESHOLD
        mallopt(-3, 4 << 20)  # M_MMAP_THRESHOLD


def return_free_pages() -> None:
    if trim := _glibc("malloc_trim"):
        trim(ctypes.c_size_t(0))


def drop_geometry() -> None:
    if cad := sys.modules.get("services.mcp.cad_common"):  # else nothing is kept
        cad.drop_geometry_caches()
        with contextlib.suppress(Exception):  # the engine may be gone
            cad.release_asm_query_docs()
    gc.collect()
    return_free_pages()


class QuietTimer:
    """Runs each step once the calls have been quiet for its number of seconds."""

    def __init__(self, steps: tuple[tuple[float, Callable[[], None]], ...]):
        self._steps = steps
        self._changed = threading.Condition()
        self._running = 0
        self._calls = 0        # finished ones
        self._quiet_since = 0.0

    def start(self) -> None:
        threading.Thread(target=self._watch, name="chudware-idle-memory", daemon=True).start()

    @contextlib.contextmanager
    def call(self):
        with self._changed:
            self._running += 1
        try:
            yield
        finally:
            with self._changed:
                self._running -= 1
                self._calls += 1
                self._quiet_since = time.monotonic()
                self._changed.notify()

    def _watch(self) -> None:
        seen = 0
        while True:
            with self._changed:
                self._changed.wait_for(lambda: self._calls != seen and not self._running)
                seen = self._calls
            for after_s, step in self._steps:
                if not self._still_quiet(seen, after_s):
                    break
                with contextlib.suppress(Exception):  # an optimisation only
                    step()

    def _still_quiet(self, seen: int, after_s: float) -> bool:
        """Whether no call ran since the one counted `seen`, `after_s` seconds after it."""
        with self._changed:
            while not self._running and self._calls == seen:
                left = self._quiet_since + after_s - time.monotonic()
                if left <= 0:
                    return True
                self._changed.wait(left)
        return False
