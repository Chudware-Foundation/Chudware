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
(an assembly of <count> filleted, drilled parts, rendered twice), bracket:<sizes> (the
static/convergence/film chain an agent ran on a small L-bracket; sizes are the ladder,
e.g. bracket:2,1,0.5, and each step's peak is printed to stderr as it finishes).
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
    # Solves run in a job-worker child: count the largest finished child too.
    return max(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,
               resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss) / 1024.0


class _StepPeaks:
    """Peak resident memory of this process and its children while each step runs."""

    def __init__(self) -> None:
        import threading  # noqa: PLC0415

        import psutil  # noqa: PLC0415

        self._psutil = psutil
        self._me = psutil.Process()
        self._lock = threading.Lock()
        self._own = self._children = 0
        self.steps: list[dict] = []
        self._stop = threading.Event()
        threading.Thread(target=self._sample, daemon=True).start()

    def _sample(self) -> None:
        while not self._stop.wait(0.05):
            try:
                own = self._me.memory_info().rss
                kids = sum(c.memory_info().rss for c in self._me.children(recursive=True))
            except self._psutil.Error:
                continue
            with self._lock:
                self._own = max(self._own, own)
                self._children = max(self._children, kids)

    def step(self, name: str, call):
        with self._lock:
            self._own = self._me.memory_info().rss
            self._children = 0
        started = time.monotonic()
        reply = call()
        with self._lock:
            row = {"step": name, "seconds": round(time.monotonic() - started, 1),
                   "peak_own_mib": round(self._own / 1048576.0, 1),
                   "peak_children_mib": round(self._children / 1048576.0, 1),
                   "ok": not (isinstance(reply, dict) and reply.get("ok") is False)}
        if isinstance(reply, dict) and reply.get("ok") is False:
            row["error"] = str(reply.get("error"))[:240]
        self.steps.append(row)
        print(json.dumps(row), file=sys.stderr, flush=True)
        return reply


def _ring_study(session, size: str):
    """A thin-walled drone prop guard: 100 mm ring, 1.6 mm wall, 12 mm tall. The wall
    forces several elements across 1.6 mm, so the element count is large for its size."""
    import agent_loop  # noqa: PLC0415

    peaks = _StepPeaks()
    created = session.tool("new_part", name="prop_guard", fresh=True)
    doc_id = created["doc_id"]
    session.tool("add_features", doc_id=doc_id, ops=[
        agent_loop._feat("cylinder", "Disc", {"radius": agent_loop._dim(50), "height": agent_loop._dim(12)}),
        agent_loop._sketch("Bore", "plane.top", [{"id": "e1", "type": "circle", "center": [0, 0],
                                                  "radius": 48.4}], offset=12),
        agent_loop._feat("extrude", "Cut", {"mode": "cut", "end": "through_all"},
                         {"profile": [agent_loop._region("$1", (0, 0))]})])
    tool = "run_fea_static"
    args = {"doc_id": doc_id, "material": "petg", "fixtures": ["-z"],
            "loads": [{"face": "+z", "force": [0, 0, -50]}]}
    if size == "modal":  # default-fineness modal, as an agent would first call it
        tool = "run_fea_modal"
        args = {"doc_id": doc_id, "material": "petg", "fixtures": ["-z"]}
    elif size and size != "auto":
        args["mesh_size_mm"] = float(size)
    reply = peaks.step(tool, lambda: session.solve(tool, timeout_s=1800.0, **args))
    out = {"ok": bool(isinstance(reply, dict) and reply.get("ok")), "steps": peaks.steps}
    if isinstance(reply, dict):
        out["error"] = reply.get("error")
        out["summary"] = reply.get("summary")
        provenance = reply.get("provenance") or {}
        out["solver"] = provenance.get("solver")
        out["governor"] = {k: (provenance.get("governor") or {}).get(k) for k in
                           ("estimate_gb", "iterative_estimate_gb", "solver_fallback",
                            "estimated_elems", "reason")}
        mesh = reply.get("mesh") if isinstance(reply.get("mesh"), dict) else {}
        quality = reply.get("mesh_quality") if isinstance(reply.get("mesh_quality"), dict) else {}
        out["n_elems"] = reply.get("n_elems") or mesh.get("n_elems") or quality.get("n_elems")
        out["mesh_quality"] = {k: quality.get(k) for k in ("char_len_mm", "n_elems", "n_nodes")}
    return out


def _bracket_chain(session, workdir: Path, sizes: str):
    """What the in-app agent ran on a 2 mm-thick 6061 L-bracket (40x30x30 mm) before the
    hosted container ran out of memory: two static studies, three convergence ladders,
    the study-setup render and an FEA film of the result."""
    import agent_loop  # noqa: PLC0415

    peaks = _StepPeaks()
    created = session.tool("new_part", name="bracket", fresh=True)
    doc_id = created["doc_id"]
    session.tool("add_features", doc_id=doc_id, ops=[
        agent_loop._feat("box", "Base", {"length": agent_loop._dim(40), "width": agent_loop._dim(30),
                                         "height": agent_loop._dim(2)}),
        agent_loop._feat("box", "Wall", {"length": agent_loop._dim(40), "width": agent_loop._dim(2),
                                         "height": agent_loop._dim(30),
                                         "center": [0, 14, 15]})])
    session.tool("set_material", doc_id=doc_id, material="aluminum_6061")
    out = workdir / "project" / "bracket"
    out.mkdir(parents=True, exist_ok=True)
    setup = {"fixtures": ["-z"], "loads": [{"face": "+z", "force": [0, -200, 0]}],
             "material": "aluminum_6061"}
    ladder = [float(v) for v in sizes.split(",")]
    vtu = str(out / "static.vtu")
    for k in range(2):
        peaks.step(f"run_fea_static#{k}", lambda: session.solve(
            "run_fea_static", doc_id=doc_id, vtu_path=vtu, **setup))
    for k in range(3):
        peaks.step(f"run_fea_convergence#{k}", lambda: session.solve(
            "run_fea_convergence", timeout_s=1800.0, doc_id=doc_id, sizes_mm=ladder,
            vtu_dir=str(out / f"ladder{k}"), **setup))
    peaks.step("render_study_setup", lambda: session.tool(
        "render_study_setup", doc_id=doc_id, fixtures=setup["fixtures"], loads=setup["loads"],
        save_path=str(out / "setup.png")))
    reply = peaks.step("render_animation", lambda: session.tool(
        "render_animation", kind="fea", vtu_path=vtu, save_path=str(out / "film.gif")))
    return {"ok": all(row["ok"] for row in peaks.steps), "steps": peaks.steps,
            "last": reply if isinstance(reply, dict) else None}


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
    elif kind == "ring":
        reply = _ring_study(session, value)
    elif kind == "bracket":
        reply = _bracket_chain(session, workdir, value or "2,1,0.5")
    else:
        raise SystemExit(f"unknown case {case!r}")
    summary = None
    if isinstance(reply, dict):
        summary = {key: reply[key] for key in ("ok", "error", "code", "summary", "mesh", "refused",
                                               "steps", "solver", "governor", "n_elems",
                                               "mesh_quality")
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
