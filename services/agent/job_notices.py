"""Tell a running turn when a background job it started has finished.

A solve that outlasts its tool call carries on in the background and the agent gets a
job_id. Nothing used to say when it ended, so the agent either polled or sat in wait_job
instead of doing other work.
"""
from __future__ import annotations

import contextvars
import threading
import time
from collections.abc import Callable, Mapping
from typing import Any

_POLL_S = 2.0
#: A finished job stays quiet this long, so an agent already blocked in wait_job on it (which
#: looks every few seconds) gets the result from that call and no second message.
_QUIET_S = 6.0
_READERS = frozenset({"get_job", "wait_job"})


class JobNotices:
    """``observe`` every tool reply of the turn; ``send`` gets one line per finished job."""

    def __init__(self, send: Callable[[str], Any], finished: Callable[[str], str | None],
                 *, poll_s: float = _POLL_S, quiet_s: float = _QUIET_S) -> None:
        self._send, self._finished = send, finished
        self._poll_s, self._quiet_s = poll_s, quiet_s
        self._jobs: dict[str, str] = {}
        self._lock = threading.Lock()
        self._closed = threading.Event()
        self._thread: threading.Thread | None = None

    def observe(self, tool: str, args: Mapping[str, Any], reply: Any) -> None:
        if not isinstance(reply, Mapping):
            return
        with self._lock:
            if tool in _READERS:
                if reply.get("status") != "running":
                    self._jobs.pop(str(args.get("job_id")), None)
                return
            if tool == "sim_cancel" and reply.get("ok"):  # the agent stopped it: no news
                self._jobs.pop(str(reply.get("job_id")), None)
                return
            job = reply.get("job_id")
            if not job or reply.get("status") != "running" or self._closed.is_set():
                return
            self._jobs[str(job)] = tool
            if self._thread is None:
                context = contextvars.copy_context()
                self._thread = threading.Thread(target=lambda: context.run(self._watch),
                                                name="chudware-job-notices", daemon=True)
                self._thread.start()

    def pending(self) -> bool:
        """A job of this turn is still running, or its message has not been sent yet."""
        with self._lock:
            return bool(self._jobs) and not self._closed.is_set()

    def close(self) -> None:
        self._closed.set()

    def _watch(self) -> None:
        ended: dict[str, float] = {}
        while not self._closed.wait(self._poll_s):
            with self._lock:
                jobs = dict(self._jobs)
            for job, tool in jobs.items():
                state = self._finished(job)
                if state is None or time.monotonic() - ended.setdefault(
                        job, time.monotonic()) < self._quiet_s:
                    continue
                with self._lock:
                    if job not in self._jobs or self._closed.is_set():
                        continue
                try:
                    self._send(f"Background job {job} ({tool}) finished: {state}. "
                               f"Read its result with get_job('{job}').")
                finally:  # after the send, so pending() covers it
                    with self._lock:
                        self._jobs.pop(job, None)
