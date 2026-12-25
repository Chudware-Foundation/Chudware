#!/usr/bin/env python3
"""Release-only entrypoint for the worker and MCP sidecars (services/packaged.py)."""
from __future__ import annotations

import argparse
import os
import shutil
import sys
from pathlib import Path

from services.packaged import packaged


def _prune_stale_extractions() -> None:
    """Remove the unpacked copies older builds of the sidecars left in the cache.

    Releases built with Nuitka's onefile mode unpacked each sidecar into
    <cache>/Chudware/sidecars/<name>/<build>, about 1.2 GB each, and every update left the
    previous build's copy behind. A release on the bundled runtime unpacks nothing, so all of
    them go; the macOS bundle, still a Nuitka onefile, keeps its own running copy. A copy still
    in use by a running older process is skipped: on Windows the rename fails while any of its
    files is open.
    """
    if not packaged():
        return
    own = Path(__file__).resolve().parent if "__compiled__" in globals() else None
    if own is not None and sys.platform == "darwin":
        if own.parent.parent.name != "sidecars" or own.parent.parent.parent.name != "Chudware":
            return
        folders = [own.parent]
    else:
        if os.name == "nt":
            base = Path(os.environ.get("LOCALAPPDATA", ""))
        else:
            base = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
        cache = base / "Chudware" / "sidecars"
        if not cache.is_absolute():
            return
        try:
            folders = [p for p in cache.iterdir() if p.is_dir()]
        except OSError:
            return
    try:
        siblings = [p for folder in folders for p in folder.iterdir() if p.is_dir() and p != own]
    except OSError:
        return
    for stale in siblings:
        doomed = stale.with_name(f"{stale.name}.removing-{os.getpid()}")
        try:
            stale.rename(doomed)
        except OSError:
            continue
        shutil.rmtree(doomed, ignore_errors=True)


def _locate_engine() -> None:
    """Point this process and its children at the installed engine library, daemon and app.

    Simulation jobs load the library in their own process; every CAD tool call connects to
    the daemon (services/mcp/daemon_bridge.py), whose address is derived from its path. Only
    the Linux AppRun and the MCP client configuration name them, and the unpacked copy cannot
    tell where the installation is: without this the in-app agent on Windows had no engine.
    Children inherit the answer.
    """
    from services.reentry import install_dir

    payload = install_dir()
    if payload is None:
        return
    for library in (payload / "libchudware.dll", payload.parent / "lib" / "libchudware.so"):
        if library.is_file():
            os.environ.setdefault("CHUDWARE_LIBCHUDWARE", str(library))
    for hostd in (payload / "chudware-hostd.exe", payload / "chudware-hostd"):
        if hostd.is_file():
            os.environ.setdefault("CHUDWARE_HOSTD_BIN", str(hostd))
    # The app itself hosts the browser that page fetches and supplier searches use
    # (services/browser/cef_client.py), which would otherwise look in this unpacked copy.
    for app in (payload / "chudware.exe", payload / "chudware"):
        if app.is_file():
            os.environ.setdefault("CHUDWARE_BIN", str(app))


#: The installer waits on prewarm, which installs every helper program. It starts no new
#: program after the first limit and stops outright at the second; the app's next start
#: carries on from there, so a slow connection never traps anyone in the installer.
_TOOLS_DEADLINE_SECONDS = 45 * 60
_PREWARM_DEADLINE_SECONDS = 75 * 60
#: The limit for a silent install, which leaves the helper programs to the app.
_SILENT_DEADLINE_SECONDS = 15 * 60


def _prewarm(*, skip_tools: bool = False) -> int:
    """Do the first-use setup the installer runs, so the first launch has nothing left.

    Starting this sidecar already unpacked it into its per-build cache. Importing the
    worker's service tables loads (and lets antivirus scan) every module and library the
    app's workers load at start. The copilot runtime (omp) and the helper programs
    (services/installer/tool_setup.py) are installed now, so the user never has to find
    one. Anything left undone is finished by the app when it starts, so the exit status
    only reports what happened. Lines starting with ``setup:`` are for the installer's
    progress text.

    *skip_tools* leaves the helper programs to the app's background setup. The silent
    installer uses it, because the in-app updater waits for it before the app comes back.
    """
    import json
    import threading
    import time

    def give_up() -> None:
        print(json.dumps({"ok": False, "error": "prewarm timed out"}), flush=True)
        os._exit(2)

    watchdog = threading.Timer(_SILENT_DEADLINE_SECONDS if skip_tools else _PREWARM_DEADLINE_SECONDS, give_up)
    watchdog.daemon = True
    watchdog.start()
    result: dict = {}
    try:
        import services.worker_main  # noqa: F401 - imported for its load, not its names

        result["worker"] = "ready"
    except Exception as exc:  # noqa: BLE001 - reported; the app retries on first use
        result["worker"] = f"failed: {type(exc).__name__}: {exc}"
    from services.agent import omp_runtime
    from services.installer import tool_setup

    if not tool_setup.switched_off():
        started = time.monotonic()
        print("setup:Setting up the AI copilot", flush=True)
        result["omp"] = omp_runtime.prepare()
        if not skip_tools:
            result["tools"] = tool_setup.run(
                deadline=started + _TOOLS_DEADLINE_SECONDS,
                announce=lambda text: print(f"setup:{text}", flush=True))
    watchdog.cancel()
    ok = result["worker"] == "ready" and all(
        result[part].get("state") == "ready" for part in ("omp", "tools") if part in result)
    print(json.dumps({"ok": ok, **result}, default=str), flush=True)
    return 0 if ok else 1


def main() -> None:
    # The macOS bundle's Nuitka onefile wrapper leaves its pid here. A child that inherits it
    # is interrupted when that wrapper exits, and simulation jobs outlive the sidecar's turn.
    os.environ.pop("NUITKA_ONEFILE_PARENT", None)
    _locate_engine()
    # The agent's shell runs this program as its Python, and a script there starts
    # sys.executable the way any interpreter is started: with -c, -m or a file name.
    arguments = sys.argv[1:]
    if arguments[:2] == ["--module", "python"]:
        arguments = arguments[2:]
    elif not arguments or arguments[0] in ("--module", "--skip-tools", "-h", "--help"):
        arguments = None
    if arguments is not None:
        from services.agent.agent_python import run

        raise SystemExit(run(arguments))
    _prune_stale_extractions()
    from services.installer import tool_setup
    from services.net import tls

    tls.install()
    if packaged():
        # An MCP client starts this process itself, so PATH may not name the tools yet.
        tool_setup.expose()
    parser = argparse.ArgumentParser(description="Start a compiled Chudware service sidecar.")
    parser.add_argument("--module", required=True, choices=(
        "worker", "mcp", "prewarm", "software-gl", "services.reveng.gaussian_jobs", "services.vision.gaussian_pipeline",
        "services.sim.job_worker", "services.mcp.fs_grep_worker", "services.vision.splat_depth",
    ))
    parser.add_argument("--skip-tools", action="store_true", help="prewarm: leave the helper programs to the app")
    args, remaining = parser.parse_known_args()
    if args.module == "services.reveng.gaussian_jobs":
        from services.reveng.gaussian_jobs import main as supervise

        supervise(remaining)
        return
    if args.module == "services.vision.gaussian_pipeline":
        from services.vision.gaussian_pipeline import main as reconstruct

        raise SystemExit(reconstruct(remaining))
    if args.module == "services.sim.job_worker":
        from services.sim.job_worker import main as run_job

        # job_worker.main takes a full argv (program name, then the job id), exactly as
        # ``python -m services.sim.job_worker <job_id>`` hands it sys.argv.
        raise SystemExit(run_job(["services.sim.job_worker", *remaining]))
    if args.module == "services.vision.splat_depth":
        from services.vision.splat_depth import _render_worker

        _render_worker(*remaining)
        return
    if remaining:
        parser.error("unrecognized arguments: " + " ".join(remaining))

    if args.module == "services.mcp.fs_grep_worker":
        from services.mcp.fs_grep_worker import main as grep

        raise SystemExit(grep())
    if args.module == "prewarm":
        raise SystemExit(_prewarm(skip_tools=args.skip_tools))
    if args.module == "software-gl":
        # The window had no OpenGL 3.3 before the helper programs were set up
        # (host/src/platform/software_gl.h): set up Mesa alone, now.
        done = tool_setup.run(only={"sevenzip-bootstrap", "sevenzip", "mesa"})
        raise SystemExit(0 if done["state"] == "ready" else 1)
    if args.module == "worker":
        from services.worker_main import serve

        if packaged():
            # Start OpenSSL before any thread does. Its first use resolves delay-loaded Windows
            # functions under the loader lock, and the Store version's first-start setup hung
            # for good when that met a thread running OpenBLAS's start-up code in the same lock.
            import ssl

            ssl.create_default_context()
            tool_setup.start_background()
        serve()
        return

    from services.mcp.server import main as serve_mcp

    serve_mcp()


if __name__ == "__main__":
    main()
