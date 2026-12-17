"""Peak memory of single heavy operations the agent triggers, each in its own process.

Every case runs in a fresh private engine (CHUDWARE_ENGINE_DAEMON=0) in a child process,
so its peak resident memory (ru_maxrss) belongs to that operation alone. A case passes
when the engine either completes it or refuses it with a clear message; a child killed
by the kernel (OOM) or crashing fails the run.

Usage:
  CHUDWARE_LIBCHUDWARE=/abs/libchudware.so python tools/memprof/heavy_ops.py
  python tools/memprof/heavy_ops.py --case fea:1.0 --case assembly:120
  # Emulate a small machine (Linux, systemd): the engine must refuse, not get killed.
  systemd-run --user --scope -p MemoryMax=3G -p MemorySwapMax=0 \
      python tools/memprof/heavy_ops.py --case fea:0.6

Cases: fea:<mesh_size_mm> (static study of a drilled 200x80x10 plate), assembly:<count>
(an assembly of <count> filleted, drilled parts, rendered twice).
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_DEFAULT_CASES = ["fea:4", "fea:2", "fea:1", "assembly:40", "assembly:120"]


def _peak_rss_mib() -> float:
    try:
        import resource  # noqa: PLC0415
    except ImportError:  # Windows
        import psutil  # noqa: PLC0415

        return psutil.Process().memory_info().peak_wset / 1048576.0
    return resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0


def _child(case: str, workdir: Path) -> dict:
    sys.path.insert(0, str(_HERE))
    import agent_loop  # noqa: PLC0415

    agent_loop._isolate_environment(workdir)
    sys.path.insert(0, str(_HERE.parents[1]))
    session = agent_loop.Session(workdir)
    kind, _, value = case.partition(":")
    started = time.monotonic()
    reply = None
    if kind == "fea":
        created = session.tool("new_part", name="heavy_fea", fresh=True)
        doc_id = created["doc_id"]
        session.tool("add_features", doc_id=doc_id, ops=[
            agent_loop._feat("box", "Plate", {"length": agent_loop._dim(200), "width": agent_loop._dim(80),
                                              "height": agent_loop._dim(10)}),
            agent_loop._feat("bolt_circle", "Holes", {"diameter": 8, "count": 6, "pcd": 50},
                             {"face": {"of": "face", "side": "top"}})])
        reply = session.solve("run_fea_static", doc_id=doc_id, material="steel", fixtures=["-x"],
                              loads=[{"face": "+x", "force": [0, 0, -2000]}],
                              mesh_size_mm=float(value))
    elif kind == "assembly":
        outdir = workdir / "project" / "heavy"
        outdir.mkdir(parents=True, exist_ok=True)
        parts = agent_loop._build_parts(session, 9, 0, outdir)
        created = session.tool("new_assembly", name="heavy_asm", fresh=True)
        asm = created["doc_id"]
        for index in range(int(value)):
            _name, path = parts[index % len(parts)]
            session.tool("asm_add_component", doc_id=asm, path=str(path), fixed=index == 0,
                         at=[(index % 12) * 140.0, (index // 12) * 140.0, 0.0])
        reply = session.tool("render_part", doc_id=asm, view="iso")
        session.tool("render_part", doc_id=asm, view="top")
        reply = session.tool("check_interference", doc_id=asm)
    else:
        raise SystemExit(f"unknown case {case!r}")
    summary = None
    if isinstance(reply, dict):
        summary = {key: reply[key] for key in ("ok", "error", "code", "summary", "mesh", "refused")
                   if key in reply}
    return {"case": case, "seconds": round(time.monotonic() - started, 1),
            "peak_rss_mib": round(_peak_rss_mib(), 1),
            "failures": session.failures[:5], "reply": summary}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--case", action="append", help="case to run (repeatable)")
    parser.add_argument("--child", help=argparse.SUPPRESS)
    parser.add_argument("--workdir", help=argparse.SUPPRESS)
    parser.add_argument("--json", help="write results to this file")
    args = parser.parse_args(argv)

    if args.child:
        print(json.dumps(_child(args.child, Path(args.workdir))), flush=True)
        return 0

    import tempfile  # noqa: PLC0415

    results, failed = [], False
    for case in args.case or _DEFAULT_CASES:
        with tempfile.TemporaryDirectory(prefix="cw-heavy-") as workdir:
            proc = subprocess.run([sys.executable, "-W", "ignore", __file__, "--child", case,
                                   "--workdir", workdir], capture_output=True, text=True)
        line = next((l for l in reversed(proc.stdout.splitlines()) if l.startswith("{")), None)
        if proc.returncode != 0 or line is None:
            failed = True
            result = {"case": case, "returncode": proc.returncode,
                      "stderr": proc.stderr[-800:]}
        else:
            result = json.loads(line)
        results.append(result)
        print(json.dumps(result), flush=True)
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2), encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
