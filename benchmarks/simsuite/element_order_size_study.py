"""Time and memory of a study with linear and with quadratic elements, by mesh size.

    python benchmarks/simsuite/element_order_size_study.py --json out.json
    ... element_order_size_study.py --sizes 8,5,3 --studies static --stop-gb 12

Every row is one solve in a process of its own, so its peak memory is its own. A process that
passes --stop-gb or --timeout-s is stopped and reported as such. The last row gives the solver
1.5 GB of memory for a fine quadratic mesh: it must refuse, name memory, and stay below that.

  estimate   memory the solver expected before it started, for the direct solve
  peak       memory it really used, mesh and part included
  swap       largest amount swapped out; anything above 0 means the memory limit did not hold
"""
from __future__ import annotations

import argparse
import json
import os
import resource
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

GB = 1024 ** 3
STEEL = {"name": "steel", "E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85, "yield_mpa": 250.0}
# A solid block fills the factor more than any thin part: the worst case for memory.
BLOCK = (100.0, 60.0, 40.0)
TIGHT_BYTES = 3 * GB // 2


def _box(name: str, height: float, z: float, mode: str) -> dict:
    return {"op": "add_feature", "feature": {
        "type": "box", "name": name, "mode": mode, "at": [0, 0, z],
        "params": {"length": BLOCK[0], "width": BLOCK[1], "height": height}}}


def solve(study_type: str, order: int, size_mm: float) -> dict:
    """One solve in this process."""
    from benchmarks.simsuite.fea_static_cases import build_part
    from services.mcp import cad_sim_tools as sim
    from services.mcp import core_bridge as cb

    contact = study_type == "contact"
    half = BLOCK[2] / 2
    ops = ([_box("Lower", half, -half / 2, "new"), _box("Upper", half, half / 2, "new")]
           if contact else [_box("Block", BLOCK[2], 0.0, "new")])
    doc = build_part("element order size study", ops)
    load = [{"face": "top", "force": [0.0, 0.0, -1000.0]}]
    if contact:
        ctx = sim._build_contact_study(["bottom"], load, STEEL, 0.05, 25, size_mm, order, doc, [])
    else:
        ctx = sim._build_static_study(["bottom"], load, STEEL, 0.5, False, 0, doc, [],
                                      target_size_mm=size_mm)
        ctx["study"]["mesh_order"] = order
    start = time.perf_counter()
    if study_type == "modal":
        out = cb.call("sim_run_modal", {"study": ctx["study"], "n_modes": 6})
    else:
        out = cb.call("sim_run_static", {"study": ctx["study"]})
    governor = (out.get("mesh_quality") or {}).get("governor") or (
        out.get("provenance") or {}).get("governor") or {}
    return {
        "ok": out.get("ok") is True, "error": out.get("error"),
        "seconds": round(time.perf_counter() - start, 2),
        "elements": out.get("n_elems") or governor.get("estimated_elems"),
        "nodes": out.get("n_nodes"),
        "estimate_gb": governor.get("estimate_gb"),
        "solver": governor.get("solver_fallback", "direct"),
        "peak_gb": round(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * 1024 / GB, 3),
    }


def _status(pid: int, field: str) -> int:
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith(field + ":"):
                return int(line.split()[1]) * 1024
    except OSError:
        pass
    return 0


def measure(study_type: str, order: int, size_mm: float, stop_gb: float, timeout_s: float,
            scratch: Path, extra_env: dict | None = None) -> dict:
    """The same solve in a new process, watched from here."""
    answer = scratch / "row.json"
    answer.unlink(missing_ok=True)
    env = {**os.environ, "CHUDWARE_ENGINE_DAEMON": "0", **(extra_env or {})}
    with open(scratch / "solve.log", "ab") as log:
        child = subprocess.Popen(
            [sys.executable, __file__, "--one", study_type, str(order), str(size_mm), str(answer)],
            env=env, stdout=log, stderr=log, cwd=ROOT)
        start, swap, stopped = time.monotonic(), 0, None
        while child.poll() is None:
            swap = max(swap, _status(child.pid, "VmSwap"))
            if _status(child.pid, "VmRSS") > stop_gb * GB:
                stopped = f"stopped: more than {stop_gb:g} GB"
            elif time.monotonic() - start > timeout_s:
                stopped = f"stopped: more than {timeout_s:g} s"
            if stopped:
                child.terminate()
                try:
                    child.wait(10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                break
            time.sleep(0.05)
    row = {"study": study_type, "elements_type": "quadratic" if order == 2 else "linear",
           "size_mm": size_mm}
    if stopped or not answer.exists():
        row.update(ok=False, error=stopped or f"exit code {child.returncode}, see solve.log")
    else:
        row.update(json.loads(answer.read_text()))
    row["swap_gb"] = round(swap / GB, 3)
    return row


def _show(row: dict) -> None:
    def number(key, form):
        return format(row[key], form) if isinstance(row.get(key), (int, float)) else "-"

    print(f"{row['study']:8} {row['elements_type']:9} {row['size_mm']:5g} mm "
          f"{number('elements', 'd'):>9} elements {number('seconds', '.1f'):>8} s  "
          f"estimate {number('estimate_gb', '.2f'):>6} GB  peak {number('peak_gb', '.2f'):>6} GB  "
          f"swap {row['swap_gb']:.2f} GB  "
          f"{row.get('solver', '') if row['ok'] else 'NOT SOLVED: ' + str(row['error'])}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--studies", default="static,contact,modal")
    parser.add_argument("--sizes", default="8,5,3,2,1.5", help="element sizes in mm")
    parser.add_argument("--stop-gb", type=float, default=16.0)
    parser.add_argument("--timeout-s", type=float, default=1800.0)
    parser.add_argument("--scratch", type=Path, required=False,
                        default=Path.home() / ".cache" / "chudware-size-study")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--one", nargs=4, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.one:
        study_type, order, size, answer = args.one
        Path(answer).write_text(json.dumps(solve(study_type, int(order), float(size))))
        return 0

    args.scratch.mkdir(parents=True, exist_ok=True)
    rows = []
    for study_type in args.studies.split(","):
        for size in (float(s) for s in args.sizes.split(",")):
            for order in (1, 2):
                rows.append(measure(study_type, order, size, args.stop_gb, args.timeout_s,
                                    args.scratch))
                _show(rows[-1])
    print("With 1.5 GB of memory, a fine quadratic mesh must be refused:")
    tight = measure("static", 2, 2.0, args.stop_gb, args.timeout_s, args.scratch,
                    {"CHUDWARE_MEMORY_LIMIT_BYTES": str(TIGHT_BYTES)})
    _show(tight)
    held = (not tight["ok"] and "GB" in str(tight["error"])
            and isinstance(tight.get("peak_gb"), float) and tight["peak_gb"] * GB < TIGHT_BYTES)
    swapped = [r for r in [*rows, tight] if r["swap_gb"] > 0]
    broken = [r for r in rows if not r["ok"] and "GB" not in str(r["error"])]
    if args.json:
        args.json.write_text(json.dumps({"block_mm": BLOCK, "rows": rows, "tight": tight}, indent=1))
    print(f"refused clearly: {held}; swapped: {len(swapped)}; failed for another reason: {len(broken)}")
    return 0 if held and not swapped and not broken else 1


if __name__ == "__main__":
    raise SystemExit(main())
