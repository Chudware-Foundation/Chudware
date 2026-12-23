"""Install openEMS the way Chudware's setup does, then use it through the Copilot's tools. A few minutes:

    python benchmarks/electromagnetics/openems_install_check.py                  # into a throwaway profile
    python benchmarks/electromagnetics/openems_install_check.py --use-installed  # the copy already there

It simulates a patch, a monopole and a metal iris in a waveguide, compares them with the figures a Linux
computer gave with openEMS 0.37.0, cancels a longer run and checks that its process is gone. Exit code 0
means everything agreed. ``--record`` prints the figures instead of comparing them.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

# What Linux gave, and the difference allowed; the two builds use different compilers.
LINUX = {
    "patch": {"f_res_ghz": (2.45, 0.005), "s11_at_target_db": (-32.35, 1.0), "gain_dbi": (3.31, 0.1)},
    "monopole": {"f_res_ghz": (2.7048, 0.01), "s11_at_target_db": (-12.54, 0.5), "gain_dbi": (3.45, 0.1)},
    "iris": {"s21": (0.6476, 0.012)},  # exact, by mode matching (openems_checks.py)
}


def tools() -> dict:
    from services.mcp import antenna_tools, em_tools

    found: dict = {}

    class Collect:
        def tool(self, *_args, **_options):
            def keep(fn):
                found[fn.__name__] = fn
                return fn
            return keep

    antenna_tools.register_antenna_tools(Collect())
    em_tools.register_em_tools(Collect())
    return found


def iris(path: Path, opening: float = 12.0, thick: float = 2.0, z: float = 20.0) -> str:
    """Two posts of metal that leave ``opening`` mm of a WR-90 guide free, as an STL body."""
    side, out = (22.86 - opening) / 2, []
    for x0, x1 in ((-1, side), (22.86 - side, 23.86)):
        p = [(x, y, zz) for zz in (z, z + thick) for y in (-1, 11.16) for x in (x0, x1)]
        for a, b, c, d in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
            out += [(p[a], p[b], p[c]), (p[a], p[c], p[d])]
    path.write_bytes(b"\0" * 80 + struct.pack("<I", len(out))
                     + b"".join(struct.pack("<12fH", 0, 0, 0, *(v for corner in t for v in corner), 0) for t in out))
    return str(path)


def alive(pid: int) -> bool:
    if os.name == "nt":
        listed = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
        return str(pid) in listed
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


def cancelled(found: dict) -> bool:
    """Start a long run, stop it with what sim_cancel calls, and look for the process."""
    from services.mcp import cad_common, cad_sim_tools

    budget, cad_common._SYNC_SOLVE_BUDGET_S = cad_common._SYNC_SOLVE_BUDGET_S, 2.0
    try:
        job_id = json.loads(found["ecad_antenna_analyze"](kind="monopole", refine=3))["fullwave"]["job_id"]
    finally:
        cad_common._SYNC_SOLVE_BUDGET_S = budget
    deadline = time.monotonic() + 60
    while not (job := cad_sim_tools._thread_job(job_id))["progress"].get("solver_pid"):
        if time.monotonic() > deadline:
            print("cancel: the solver never started:", job)
            return False
        time.sleep(0.1)
    time.sleep(2)
    begun = time.monotonic()
    reply = cad_sim_tools._thread_job_cancel(cad_sim_tools._thread_job(job_id))
    while cad_sim_tools._thread_job(job_id)["state"] == "running" and time.monotonic() - begun < 30:
        time.sleep(0.05)
    job, gone = cad_sim_tools._thread_job(job_id), not alive(reply["pid"])
    print(f"cancel: job {job['state']} after {time.monotonic() - begun:.1f} s, process gone: {gone}, "
          f"answer: {(job['result'] or {}).get('reason') or job['error']}")
    return gone and job["state"] != "running" and not (job["result"] or {}).get("ok")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--use-installed", action="store_true")
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--profile", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not args.profile:  # Windows keeps files in use until the process that used them has ended
        with tempfile.TemporaryDirectory(prefix="chudware_openems_", ignore_cleanup_errors=True) as folder:
            return subprocess.call([sys.executable, __file__, *sys.argv[1:], "--profile", folder])
    folder = args.profile
    if not args.use_installed:
        os.environ["APPDATA"] = folder
        os.environ.pop("CHUDWARE_OPENEMS", None)
        from services.installer import tool_setup
        pinned = [tool for tool in tool_setup.catalogue() if tool["name"] == "openems"]
        if not pinned:
            print("Chudware's setup has no openEMS for this system; try --use-installed")
            return 2
        print("installed into", tool_setup.install(pinned[0]))
        tool_setup.expose()
    from services.mcp import cad_common
    from services.sim.em import openems

    print("program", openems.find(), openems.status()["version"])
    cad_common._SYNC_SOLVE_BUDGET_S = 1800.0
    found, seen = tools(), {}
    for kind in ("patch", "monopole"):
        begun = time.monotonic()
        seen[kind] = json.loads(found["ecad_antenna_analyze"](kind=kind))["fullwave"]
        print(f"{kind}: {time.monotonic() - begun:.0f} s")
    reply = json.loads(found["em_driven"](
        standard="WR-90", length_mm=42.0, f_start_ghz=8.0, f_stop_ghz=12.0, n_freq=41, detail=True,
        geometry=json.dumps({"stl_path": iris(Path(folder) / "iris.stl")})))
    seen["iris"] = {"s21": abs(complex(*reply["s21"][20]))} if reply.get("s21") else reply
    good = True
    for case, wanted in LINUX.items():
        for key, (linux, allowed) in wanted.items():
            value = seen[case].get(key)
            fits = value is not None and abs(value - linux) <= allowed
            good &= fits
            print(f"{case:9}{key:18}here {value}  expected {linux} +/- {allowed}  "
                  f"{'recorded' if args.record else 'ok' if fits else 'DIFFERENT: ' + str(seen[case])[:300]}")
    return 0 if (cancelled(found) and good) or args.record else 1


if __name__ == "__main__":
    sys.exit(main())
