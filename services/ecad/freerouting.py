"""Run the Freerouting autorouter on a Specctra DSN and collect its session (SES).

Freerouting is GPL-3.0; it only ever runs as a separate process (contracts/licenses.md).
Setup installs its self-contained command-line build, ``freerouting-cli``, pinned in
services/installer/tools.lock.json, so no Java is needed. For development, a release jar
named by ``CHUDWARE_FREEROUTING_JAR`` runs on a Java 21+ found on PATH instead.
"""
from __future__ import annotations

import math
import os
import re
import shutil
import subprocess
import threading
import time
from collections import deque
from typing import Any, Callable

from services.outside_env import outside_env

JAR_ENV = "CHUDWARE_FREEROUTING_JAR"
_JAVA_MIN = 21

_ROUTE_PASS = re.compile(r"Auto-routing pass #(\d+) .*?\((\d+) unrouted and (\d+) violations\)")
_OPTIMIZE_PASS = re.compile(r"Optimizer pass #(\d+) .*?\((\d+) unrouted and (\d+) violations\)")
_STARTED = re.compile(r"Auto-routing stage started .*? for (\d+) unrouted items")
_FINISHED = re.compile(r"finished with state: (\w+)")


class RouterUnavailable(RuntimeError):
    """No Freerouting this process can run."""


def command() -> list[str]:
    """The command line that starts Freerouting, before its arguments."""
    exe = shutil.which("freerouting-cli")
    if exe:
        return [exe]
    jar = os.environ.get(JAR_ENV, "")
    if jar:
        if not os.path.isfile(jar):
            raise RouterUnavailable(f'{JAR_ENV} is set to "{jar}", which is not a file')
        java = shutil.which("java")
        if not java:
            raise RouterUnavailable(f"{JAR_ENV} names a Freerouting jar, but no java is on PATH")
        major = java_major(java)
        if major < _JAVA_MIN:
            raise RouterUnavailable(f"Freerouting needs Java {_JAVA_MIN} or newer; {java} is "
                                    f"Java {major or 'of an unknown version'}")
        return [java, "-jar", jar, "--gui.enabled=false"]
    raise RouterUnavailable("Freerouting is not installed")


def java_major(java: str) -> int:
    try:
        done = subprocess.run([java, "-version"], capture_output=True, timeout=60,
                              stdin=subprocess.DEVNULL, env=outside_env(), **_quiet())
    except (OSError, subprocess.SubprocessError):
        return 0
    found = re.search(r'version "(\d+)(?:\.(\d+))?', (done.stderr + done.stdout).decode("utf-8", "replace"))
    if not found:
        return 0
    major = int(found[1])
    return int(found[2] or 0) if major == 1 else major  # "1.8" is Java 8


def _quiet() -> dict:
    return {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}


def route(dsn: str, ses: str, *, passes: int = 100, threads: int = 0, timeout_s: float = 600.0,
          neck_width_mm: float = 0.0,
          on_progress: Callable[[dict], None] = lambda _p: None) -> dict[str, Any]:
    """Route *dsn* into *ses* and say how it went.

    Freerouting stops itself at *timeout_s* and still writes the session; the process is killed
    only if it overruns that by a minute. Where a net does not fit at its class width it narrows
    the track near pins, to *neck_width_mm* (the board's minimum track width; Freerouting's own
    0.15 mm otherwise). *on_progress* gets the pass count and the unrouted count as the log
    reports them.
    """
    argv = command() + [
        "-de", dsn, "-do", ses,
        f"--router.autorouter.max_passes={max(1, int(passes))}",
        f"--router.job_timeout={_hms(timeout_s)}",
        f"--user_data_path={os.path.join(os.path.dirname(os.path.abspath(ses)), 'freerouting')}",
        "--usage_and_diagnostic_data.disable_analytics=true",
    ]
    if neck_width_mm > 0:
        # Up to a whole micrometre: the session rounds to its resolution, and 0.19812 mm
        # came back as 0.198 mm, under the board's minimum.
        argv.append(f"--router.neck_width_um={math.ceil(neck_width_mm * 1000 - 1e-6)}")
    if threads and int(threads) > 0:
        argv.append(f"--router.max_threads={int(threads)}")
    state: dict[str, Any] = {"stage": "starting", "pass": 0, "optimizer_pass": 0,
                             "unrouted": None, "unrouted_start": None, "violations": None}
    tail: deque[str] = deque(maxlen=40)
    started = time.monotonic()
    try:
        process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, cwd=os.path.dirname(os.path.abspath(ses)),
                                   env=outside_env(), **_quiet())
    except OSError as exc:
        raise RouterUnavailable(f"Freerouting did not start ({exc})") from exc
    killed = threading.Event()

    def watchdog() -> None:
        if process.poll() is None:
            killed.set()
            process.kill()

    timer = threading.Timer(float(timeout_s) + 60.0, watchdog)
    timer.daemon = True
    timer.start()
    try:
        for raw in process.stdout:
            line = raw.decode("utf-8", "replace").rstrip()
            tail.append(line)
            if _read_line(line, state):
                state["elapsed_s"] = round(time.monotonic() - started, 1)
                on_progress(dict(state))
        process.wait()
    finally:
        timer.cancel()
        if process.poll() is None:
            process.kill()
            process.wait()
    return {**state, "exit_code": process.returncode, "killed": killed.is_set(),
            "elapsed_s": round(time.monotonic() - started, 1),
            "session_written": os.path.isfile(ses) and os.path.getsize(ses) > 0,
            "log_tail": [line for line in tail if " WARN " in line or " ERROR " in line][-8:]
            or list(tail)[-4:]}


def _read_line(line: str, state: dict) -> bool:
    """Fold one log line into *state*; whether it changed anything worth reporting."""
    if found := _ROUTE_PASS.search(line):
        state.update(stage="routing", **{"pass": int(found[1])}, unrouted=int(found[2]),
                     violations=int(found[3]))
    elif found := _OPTIMIZE_PASS.search(line):
        state.update(stage="optimizing", optimizer_pass=int(found[1]), unrouted=int(found[2]),
                     violations=int(found[3]))
    elif found := _STARTED.search(line):
        state.update(stage="routing", unrouted_start=int(found[1]), unrouted=int(found[1]))
    elif "Fanout stage started" in line:
        state["stage"] = "fanout"
    elif "Optimization stage started" in line:
        state["stage"] = "optimizing"
    elif found := _FINISHED.search(line):
        state.update(stage="finished", state=found[1])
    else:
        return False
    return True


def _hms(seconds: float) -> str:
    seconds = max(1, int(seconds))
    return f"{seconds // 3600:02d}:{seconds % 3600 // 60:02d}:{seconds % 60:02d}"
