#!/usr/bin/env python3
"""Run the GUI host's CHUDWARE_SHOT=memsoak scenario isolated and summarize its memory curve.

The scenario (host/src/ui/memsoak_scenario.h) opens/models/closes a part and appends an agent
turn with images per iteration, sampling the GUI process's private bytes (Windows) or anonymous
RSS (Linux). This wrapper gives the run its own HOME/APPDATA/XDG/session store and instance key
so it never touches the user's app, daemon or chats, then prints the samples and the growth per
iteration over the second half of the run.

    python tools/memprof/gui_soak.py --exe host/build-win/bin/Chudware.exe --iters 60
    python tools/memprof/gui_soak.py --exe ... --phases chat --max-slope 0.5   # gate

With --engine-daemon 0 (default) the engine runs in-process, so its memory is in the curve too;
use --engine-daemon 1 --hostd <chudware-hostd> to measure the GUI alone against a private daemon.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path


def isolated_env(root: Path, args: argparse.Namespace) -> dict[str, str]:
    env = dict(os.environ)
    dirs = {name: root / name for name in ("home", "appdata", "local", "config", "cache",
                                           "sessions", "asmcache", "out")}
    for d in dirs.values():
        d.mkdir(parents=True, exist_ok=True)
    env.update({
        "HOME": str(dirs["home"]),
        "USERPROFILE": str(dirs["home"]),
        "APPDATA": str(dirs["appdata"]),
        "LOCALAPPDATA": str(dirs["local"]),
        "XDG_DATA_HOME": str(dirs["appdata"]),
        "XDG_CONFIG_HOME": str(dirs["config"]),
        "XDG_CACHE_HOME": str(dirs["cache"]),
        "CHUDWARE_SESSIONS_DIR": str(dirs["sessions"]),
        "CHUDWARE_ASM_CACHE_DIR": str(dirs["asmcache"]),
        "CHUDWARE_INSTANCE_KEY": "memsoak-" + uuid.uuid4().hex[:12],
        "CHUDWARE_ENGINE_DAEMON": str(args.engine_daemon),
        "CHUDWARE_SHOT": "memsoak",
        "CHUDWARE_HIDDEN": "1",
        "CHUDWARE_MEMSOAK_ITERS": str(args.iters),
        "CHUDWARE_MEMSOAK_PHASES": args.phases,
        "CHUDWARE_MEMSOAK_CONV_EVERY": str(args.conv_every),
        "CHUDWARE_MEMSOAK_OUT": str(dirs["out"]),
        "PYTHONUTF8": "1",
        # The services worker comes from this checkout, never another one named in the env.
        "CHUDWARE_REPO": str(Path(__file__).resolve().parents[2]),
    })
    if args.libchudware:
        env["CHUDWARE_LIBCHUDWARE"] = str(Path(args.libchudware).resolve())
    if args.hostd:
        env["CHUDWARE_HOSTD_BIN"] = str(Path(args.hostd).resolve())
    if sys.platform.startswith("linux"):
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700, exist_ok=True)
        env["XDG_RUNTIME_DIR"] = str(runtime)
    return env


def summarize(report: dict) -> str:
    lines = ["iter  phase      private_MB  working_set_MB  transcript_MB  msgs  convs  tabs"]
    for s in report.get("samples", []):
        lines.append(f"{s['iter']:>4}  {s['phase']:<9} {s['private_mb']:>11.1f} "
                     f"{s['working_set_mb']:>15.1f} {s['transcript_mb']:>14.2f} "
                     f"{s['messages']:>5} {s['conversations']:>6} {s['doc_tabs']:>5}")
    lines.append("slope (second half): %.3f MB/iter" %
                 report.get("slope_private_mb_per_iter_second_half", 0.0))
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--exe", required=True, help="Chudware GUI executable")
    ap.add_argument("--iters", type=int, default=40)
    ap.add_argument("--phases", default="docs,chat",
                    help="comma list: docs, chat, noimg (text-only turns); none = idle samples")
    ap.add_argument("--seed-sessions", help="copy this chat session store in before launch "
                                            "(measures a restored history)")
    ap.add_argument("--conv-every", type=int, default=5)
    ap.add_argument("--engine-daemon", type=int, choices=(0, 1), default=0)
    ap.add_argument("--libchudware", help="engine DLL/.so for the in-process backend")
    ap.add_argument("--hostd", help="chudware-hostd for --engine-daemon 1 (started privately "
                                    "under the run's own instance key and stopped afterwards)")
    ap.add_argument("--root", help="scratch root (uses a fresh subdirectory if a report already exists)")
    ap.add_argument("--keep", action="store_true", help="keep the scratch root")
    ap.add_argument("--timeout", type=float, default=1800)
    ap.add_argument("--max-slope", type=float,
                    help="fail when the second-half growth exceeds this many MB per iteration")
    ap.add_argument("--json", action="store_true", help="print the raw report instead of a table")
    args = ap.parse_args()

    root = Path(args.root) if args.root else Path(tempfile.mkdtemp(prefix="cw-memsoak-"))
    root.mkdir(parents=True, exist_ok=True)
    # A reused --root can still contain a successful report from a prior run.
    # Keep it intact and isolate the new session, including its screenshots.
    if (root / "out" / "report.json").exists():
        root = Path(tempfile.mkdtemp(prefix="cw-memsoak-", dir=root))
    env = isolated_env(root, args)
    if args.seed_sessions:
        shutil.copytree(args.seed_sessions, env["CHUDWARE_SESSIONS_DIR"], dirs_exist_ok=True)
    out = Path(env["CHUDWARE_MEMSOAK_OUT"])
    cmd = [str(Path(args.exe).resolve()), "--ui-screenshot", str(out / "final.png")]
    if sys.platform.startswith("linux") and not os.environ.get("DISPLAY") and shutil.which("xvfb-run"):
        cmd = ["xvfb-run", "-a", "-s", "-screen 0 1600x1000x24"] + cmd
    try:
        log_path = root / "gui.log"
        with open(log_path, "wb") as log:  # streamed, so a hung run can be inspected live
            proc = subprocess.run(cmd, env=env, cwd=str(root), timeout=args.timeout,
                                  stdout=log, stderr=subprocess.STDOUT)
        report_path = out / "report.json"
        if not report_path.exists():
            # A long session can leave a large log. Read only its tail on failure.
            with log_path.open("rb") as log:
                log.seek(max(0, log_path.stat().st_size - 4000))
                print(log.read(4000).decode("utf-8", errors="replace"))
            print(f"memsoak: no report (exit {proc.returncode}); log: {log_path}")
            return 2
        report = json.loads(report_path.read_text(encoding="utf-8"))
        print(json.dumps(report, indent=2) if args.json else summarize(report))
        if not report.get("ok"):
            print("memsoak: scenario failed: %s" % report.get("error"))
            return 1
        # The GUI writes its report before teardown, which can still crash.
        if proc.returncode != 0:
            print(f"memsoak: GUI exited with status {proc.returncode} after writing its report",
                  file=sys.stderr)
            return 1
        slope = report.get("slope_private_mb_per_iter_second_half", 0.0)
        if args.max_slope is not None and slope > args.max_slope:
            print(f"memsoak: growth {slope:.3f} MB/iter exceeds --max-slope {args.max_slope}")
            return 1
        return 0
    finally:
        if args.engine_daemon and args.hostd:
            subprocess.run([str(Path(args.hostd).resolve()), "--stop"], env=env, timeout=60,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if not args.keep and not args.root:
            shutil.rmtree(root, ignore_errors=True)
        else:
            print(f"scratch root kept: {root}")


if __name__ == "__main__":
    sys.exit(main())
