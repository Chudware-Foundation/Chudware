"""Memory soak for the Python services worker's CAD tool layer.

Runs a long agent-like tool workload (new_part, add_features, render_part,
measure/describe, get_part, assemblies, close_part) through the live MCP registry
in-process, N loops, and records process RSS plus the Python heap (tracemalloc)
after each loop. Prints the top allocation sites that grew between the first
measured loop and the last, so a leak shows up as a line that keeps growing.

Use a private engine, never the user's daemon:

    CHUDWARE_ENGINE_DAEMON=0 CHUDWARE_LIBCHUDWARE=<built libchudware> \
    CHUDWARE_ASM_CACHE_DIR=<scratch> PYTHONUTF8=1 \
    python tools/memprof/pyworker_soak.py --loops 40 --json out.json

or, to measure the worker's own share as deployed (engine in a separate hostd), a
private daemon: ``CHUDWARE_INSTANCE_KEY=<scratch key> CHUDWARE_HOSTD_BIN=<built hostd>``.

Exit status is 1 when ``--max-growth-mb`` is given and the Python heap grew by more
than that between the warm-up loop and the end (a plateau check for CI or bisects).
"""
from __future__ import annotations

import argparse
import asyncio
import gc
import json
import os
import sys
import time
import tracemalloc
from typing import Any


def rss_mb() -> float:
    """Process memory in MiB: Windows private bytes, Linux anonymous resident memory."""
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        class Counters(ctypes.Structure):
            _fields_ = [
                ("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
            ]

        counters = Counters()
        counters.cb = ctypes.sizeof(Counters)
        kernel = ctypes.WinDLL("kernel32")
        psapi = ctypes.WinDLL("psapi")
        kernel.GetCurrentProcess.restype = wintypes.HANDLE
        psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
        psapi.GetProcessMemoryInfo(kernel.GetCurrentProcess(), ctypes.byref(counters),
                                   counters.cb)
        # Private bytes is the closest analogue of Linux anon-rss.
        return counters.PagefileUsage / 2**20
    with open("/proc/self/status", encoding="ascii") as fh:
        for line in fh:
            if line.startswith("RssAnon:"):  # what the OOM killer reports as anon-rss
                return int(line.split()[1]) / 1024
    return 0.0


def _unwrap(res: Any) -> list:
    if isinstance(res, tuple):
        res = res[0]
    if not isinstance(res, (list, tuple)):
        res = [res]
    return list(res)


def _text(res: Any) -> str:
    for c in _unwrap(res):
        if getattr(c, "type", None) == "text":
            return c.text
    return ""


def _json(res: Any) -> dict:
    try:
        value = json.loads(_text(res))
    except ValueError:
        return {}
    return value if isinstance(value, dict) else {}


PER_TOOL: dict[str, list] = {}  # tool -> [calls, private-bytes delta MiB, seconds]


async def one_loop(mcp: Any, cb: Any, index: int, errors: list[str]) -> None:
    """One agent-like modelling round: a part, edits, renders, inspection, close."""

    async def call(name: str, args: dict) -> Any:
        before, started = rss_mb(), time.perf_counter()
        try:
            return await mcp.call_tool(name, args)
        except Exception as exc:  # noqa: BLE001 - a soak keeps going and counts failures
            errors.append(f"{name}: {type(exc).__name__}: {exc}"[:300])
            return None
        finally:
            row = PER_TOOL.setdefault(name, [0, 0.0, 0.0])
            row[0] += 1
            row[1] += rss_mb() - before
            row[2] += time.perf_counter() - started

    created = _json(await call("new_part", {"name": f"soak{index}", "fresh": True}))
    doc = created.get("doc_id")
    if not doc:
        errors.append(f"new_part gave no doc_id: {created}"[:300])
        return
    ops = [
        cb.feat("box", "Plate", {"length": cb.dim(60 + index % 5), "width": cb.dim(40),
                                 "height": cb.dim(10)}),
        cb.feat("hole", "Bore", {"style": "simple", "end": "through_all",
                                 "diameter": cb.dim(8)},
                {"face": {"of": "face", "side": "top"}}),
        cb.feat("fillet", "Round", {"radius": cb.dim(2)},
                {"edges": {"of": "edge", "parallel": "z"}}),
    ]
    await call("add_features", {"ops": ops, "doc_id": doc})
    for _ in range(2):
        await call("render_part", {"doc_id": doc})
    await call("render_views", {"doc_id": doc})
    await call("measure_part", {"doc_id": doc})
    await call("get_part", {"doc_id": doc})
    await call("describe_part", {"doc_id": doc})
    await call("list_parts", {})
    await call("close_part", {"doc_id": doc, "discard": True})


def top_growth(first: tracemalloc.Snapshot, last: tracemalloc.Snapshot, n: int) -> list[str]:
    stats = last.compare_to(first, "traceback")
    out = []
    for stat in stats[:n]:
        if stat.size_diff <= 0:
            continue
        frames = [f"{f.filename}:{f.lineno}" for f in stat.traceback[-4:]]
        out.append(f"{stat.size_diff / 1024:+.0f} KiB ({stat.count_diff:+d} blocks)  "
                   + " <- ".join(reversed(frames)))
    return out


async def main_async(args: argparse.Namespace) -> int:
    in_process = os.environ.get("CHUDWARE_ENGINE_DAEMON") == "0"
    if not in_process and not os.environ.get("CHUDWARE_INSTANCE_KEY"):
        print("refusing: set CHUDWARE_ENGINE_DAEMON=0 (private in-process engine) or a "
              "private CHUDWARE_INSTANCE_KEY (private hostd) so the soak never touches the "
              "shared daemon", file=sys.stderr)
        return 2
    from services.mcp import core_bridge as cb
    from services.mcp.server import mcp

    # Trace after the imports: the registry's one-off import cost is not growth, and
    # tracing it multiplies start-up time by ten.
    tracemalloc.start(args.frames)
    import_mb = rss_mb()
    print(json.dumps({"after_import_rss_mb": round(import_mb, 1)}), flush=True)

    rows: list[dict] = []
    errors: list[str] = []
    baseline: tracemalloc.Snapshot | None = None
    for index in range(args.loops):
        started = time.perf_counter()
        await one_loop(mcp, cb, index, errors)
        gc.collect()
        heap, _peak = tracemalloc.get_traced_memory()
        row = {"loop": index, "rss_mb": round(rss_mb(), 1)}
        if args.trim and sys.platform.startswith("linux"):
            # Memory glibc holds in free lists vs memory really in use.
            import ctypes
            ctypes.CDLL("libc.so.6").malloc_trim(0)
            row["rss_after_trim_mb"] = round(rss_mb(), 1)
        row |= {"py_heap_mb": round(heap / 2**20, 2),
               "seconds": round(time.perf_counter() - started, 2), "errors": len(errors)}
        rows.append(row)
        print(json.dumps(row), flush=True)
        if index == args.warmup:
            baseline = tracemalloc.take_snapshot()
    final = tracemalloc.take_snapshot()
    growth = top_growth(baseline, final, args.top) if baseline is not None else []
    print("\nTop Python heap growth since warm-up loop:")
    for line in growth:
        print("  " + line)
    print("\nPer tool (calls, summed private-bytes delta MiB, seconds):")
    for name, (calls, delta, seconds) in sorted(PER_TOOL.items(), key=lambda kv: -kv[1][1]):
        print(f"  {name:16s} {calls:4d} {delta:+9.1f} {seconds:8.1f}")
    if errors:
        print(f"\n{len(errors)} tool errors; first: {errors[:3]}")
    warm = rows[min(args.warmup, len(rows) - 1)]
    end = rows[-1]
    summary = {
        "loops": args.loops,
        "py_heap_growth_mb": round(end["py_heap_mb"] - warm["py_heap_mb"], 2),
        "rss_growth_mb": round(end["rss_mb"] - warm["rss_mb"], 1),
        "rows": rows, "growth": growth, "errors": errors[:20],
    }
    print(f"\nheap growth after warm-up: {summary['py_heap_growth_mb']} MiB; "
          f"private bytes growth: {summary['rss_growth_mb']} MiB")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(summary, fh, indent=1)
    if args.max_growth_mb is not None and summary["py_heap_growth_mb"] > args.max_growth_mb:
        return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--loops", type=int, default=30)
    parser.add_argument("--warmup", type=int, default=3, help="loop index used as baseline")
    parser.add_argument("--frames", type=int, default=12, help="tracemalloc traceback depth")
    parser.add_argument("--top", type=int, default=25)
    parser.add_argument("--json", help="write rows and growth sites here")
    parser.add_argument("--max-growth-mb", type=float, default=None)
    parser.add_argument("--trim", action="store_true",
                        help="Linux: also report memory after malloc_trim(0) each loop")
    return asyncio.run(main_async(parser.parse_args()))


if __name__ == "__main__":
    raise SystemExit(main())
