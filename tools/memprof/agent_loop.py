"""Repeat an agent-style modeling session in a private engine and report memory per iteration.

Each iteration does what the in-app agent typically does in one long chat: it builds a set
of parts (sketches, extrudes, fillets, shells, patterns, lofts, revolves), renders and
measures them, saves, closes and reopens them, undoes and redoes, assembles saved parts
with mates, checks interference, runs a static FEA study on a plate and finally closes
every document it opened. Process memory is sampled after each iteration, once background
engine tasks have drained. A leak shows as resident memory that keeps climbing instead of
reaching a plateau after the first iterations.

The engine is always private (CHUDWARE_ENGINE_DAEMON=0); the shared hostd is never used.

Usage:
  CHUDWARE_LIBCHUDWARE=/abs/libchudware.so python tools/memprof/agent_loop.py --iterations 8
  python tools/memprof/agent_loop.py --parts 6 --components 12 --iterations 4 --json out.json
  heaptrack python tools/memprof/agent_loop.py --iterations 5   # attribute the growth

--session replaces the iteration with the short cycle a long agent chat repeats: open one
part, add features, render it, run a coarse static study, close it, then open, mate and
close a small assembly. With --hostd every process of the session is sampled: this driver
(the tool host), the daemon (which holds the engine) and each of the daemon's children.

Output: one line per iteration (resident and, on glibc, resident after malloc_trim), then a
summary with the growth per iteration over the second half of the run. --json writes the
samples and per-step failures. --max-growth-mib makes the run fail when the per-iteration
growth over the second half exceeds the limit (for CI and regression checks).
"""
from __future__ import annotations

import argparse
import asyncio
import ctypes
import ctypes.util
import gc
import json
import os
import shutil
import sys
import tempfile
import time
import uuid
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[2]


def _isolate_environment(workdir: Path, hostd: str | None = None) -> None:
    token = uuid.uuid4().hex[:12]
    if hostd:
        # A private daemon under its own instance key, never the user's shared hostd.
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "1"
        os.environ["CHUDWARE_HOSTD_BIN"] = hostd
        os.environ["CHUDWARE_INSTANCE_KEY"] = f"memprof-{token}"
        os.environ.pop("CHUDWARE_HOSTD_SOCKET", None)
        os.environ.pop("CHUDWARE_HOSTD_PIPE", None)
    else:
        os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
        os.environ["CHUDWARE_HOSTD_SOCKET"] = str(Path(tempfile.gettempdir()) / f"cw-memprof-{token}.sock")
        os.environ["CHUDWARE_HOSTD_PIPE"] = rf"\\.\pipe\cw-memprof-{token}"
    os.environ.setdefault("CHUDWARE_ASM_CACHE_DIR", str(workdir / "asm-cache"))
    os.environ["CHUDWARE_PROJECT_DIR"] = str(workdir / "project")
    os.environ.setdefault("PYTHONUTF8", "1")
    (workdir / "project").mkdir(parents=True, exist_ok=True)
    # Settings, autosaves and chats go to a private home, never the user's.
    home = workdir / "home"
    for name, sub in (("HOME", ""), ("USERPROFILE", ""), ("XDG_CONFIG_HOME", ".config"),
                      ("XDG_DATA_HOME", ".local/share"), ("XDG_CACHE_HOME", ".cache"),
                      ("XDG_STATE_HOME", ".local/state"), ("APPDATA", "AppData/Roaming"),
                      ("LOCALAPPDATA", "AppData/Local")):
        path = home / sub if sub else home
        path.mkdir(parents=True, exist_ok=True)
        os.environ[name] = str(path)
    os.environ["CHUDWARE_SESSIONS_DIR"] = str(home / "sessions")


# ---------------------------------------------------------------------- memory sampling
_LIBC = None
if sys.platform.startswith("linux"):
    try:
        _LIBC = ctypes.CDLL(ctypes.util.find_library("c") or "libc.so.6")
    except OSError:
        _LIBC = None


def _rss_bytes() -> int:
    if sys.platform.startswith("linux"):
        with open("/proc/self/status", encoding="ascii") as status:
            for line in status:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) * 1024
    import psutil  # noqa: PLC0415

    return int(psutil.Process().memory_info().rss)


def _hostd_process():
    """The private hostd this run started (matched by its instance key), or None."""
    import psutil  # noqa: PLC0415

    key = os.environ.get("CHUDWARE_INSTANCE_KEY")
    for proc in psutil.process_iter(["name"]):
        try:
            if "chudware-hostd" in (proc.info["name"] or "") and \
                    proc.environ().get("CHUDWARE_INSTANCE_KEY") == key:
                return proc
        except (psutil.Error, OSError):
            continue
    return None


def _process_rss(daemon) -> dict:
    """Resident bytes of this driver, the daemon and each daemon descendant, by role."""
    import psutil  # noqa: PLC0415

    out = {"driver": _rss_bytes()}
    if daemon is None:
        return out
    try:
        out["hostd"] = daemon.memory_info().rss
        children = daemon.children(recursive=True)
    except psutil.Error:
        return out
    for child in children:
        try:
            cmd = " ".join(child.cmdline())
            rss = child.memory_info().rss
        except psutil.Error:
            continue
        if "worker_main" in cmd or "--module worker" in cmd:
            role = "worker"
        elif "job_worker" in cmd:
            role = "sim_job"
        else:
            role = child.name()
        out[role] = out.get(role, 0) + rss
    return out


def _trimmed_rss_bytes() -> int | None:
    """Resident memory after glibc returns free heap pages; None off glibc."""
    if _LIBC is None or not hasattr(_LIBC, "malloc_trim"):
        return None
    _LIBC.malloc_trim(0)
    return _rss_bytes()


def _mib(value: int | None) -> str:
    return "n/a" if value is None else f"{value / 1048576.0:8.1f}"


# ---------------------------------------------------------------------- tool plumbing
class Session:
    def __init__(self, workdir: Path) -> None:
        from services.mcp import core_bridge as cb  # noqa: PLC0415
        from services.mcp import server  # noqa: PLC0415

        self.cb = cb
        self.server = server
        self.workdir = workdir
        self.failures: list[dict] = []
        self.steps = 0

    def tool(self, name: str, /, **args):
        """Call a registered MCP tool the way the agent does; returns the parsed reply."""
        self.steps += 1
        try:
            result = asyncio.run(self.server.mcp.call_tool(name, args))
        except Exception as exc:  # noqa: BLE001 - a failing step is recorded, not fatal
            self._fail(name, repr(exc))
            return None
        if isinstance(result, tuple):
            content, structured = result
            text = structured.get("result") if isinstance(structured, dict) else None
        else:
            content = list(result)
            text = next((c.text for c in content if getattr(c, "type", None) == "text"), None)
        try:
            parsed = json.loads(text) if isinstance(text, str) else None
        except json.JSONDecodeError:
            parsed = None
        if isinstance(parsed, dict) and parsed.get("ok") is False:
            self._fail(name, str(parsed.get("error") or parsed)[:300])
        return parsed

    def rpc(self, method: str, params: dict):
        self.steps += 1
        try:
            return self.cb.call(method, params)
        except Exception as exc:  # noqa: BLE001
            self._fail(method, repr(exc)[:300])
            return None

    def undo(self, doc_id: str) -> None:
        # Over hostd an agent may not undo (it checkpoints and reverts instead).
        if os.environ.get("CHUDWARE_ENGINE_DAEMON") == "0":
            self.rpc("doc_undo", {"doc_id": doc_id})

    def redo(self, doc_id: str) -> None:
        if os.environ.get("CHUDWARE_ENGINE_DAEMON") == "0":
            self.rpc("doc_redo", {"doc_id": doc_id})

    def solve(self, name: str, /, timeout_s: float = 600.0, **args):
        reply = self.tool(name, **args)
        if not (isinstance(reply, dict) and reply.get("auto_backgrounded") and reply.get("job_id")):
            return reply
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            job = self.tool("get_job", job_id=reply["job_id"])
            status = job.get("status") if isinstance(job, dict) else None
            if status == "done":
                return job.get("result")
            if status == "error":
                self._fail(name, str(job.get("error"))[:300])
                return None
            time.sleep(0.5)
        self._fail(name, "background job timed out")
        return None

    def _fail(self, step: str, detail: str) -> None:
        self.failures.append({"step": step, "detail": detail})

    def drain(self, timeout_s: float = 120.0) -> None:
        """Wait until the engine reports no background cache verification running."""
        dll = getattr(self.cb, "_dll", None)
        activity = getattr(dll, "chudware_activity", None) if dll is not None else None
        if activity is None:
            return
        activity.argtypes = [ctypes.POINTER(ctypes.c_uint64 * 3)]
        activity.restype = ctypes.c_int
        counts = (ctypes.c_uint64 * 3)()
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if activity(ctypes.byref(counts)) == 0 and counts[0] == 0:
                return
            time.sleep(0.2)


# ---------------------------------------------------------------------- part templates
def _dim(value):
    return {"value": value, "expr": None}


def _feat(kind, name, params=None, refs=None):
    feature = {"type": kind, "name": name, "params": params or {}}
    if refs:
        feature["refs"] = refs
    return {"op": "add_feature", "feature": feature}


def _region(sketch, centroid=(0, 0)):
    return {"kind": "region", "sketch": sketch, "centroid": list(centroid), "hint_index": 0}


def _sketch(name, plane, entities, offset=None):
    params = {"entities": entities, "constraints": []}
    if offset is not None:
        params["offset"] = offset
    return _feat("sketch", name, params, {"plane": plane})


def _rect(cx, cy, w, h, prefix="e"):
    x0, x1, y0, y1 = cx - w / 2, cx + w / 2, cy - h / 2, cy + h / 2
    pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    return [{"id": f"{prefix}{i}", "type": "line", "a": list(pts[i]), "b": list(pts[(i + 1) % 4])}
            for i in range(4)]


def _all_edges_fillet(radius, name="Round"):
    return _feat("fillet", name, {"radius": _dim(radius)}, {"edges": {"of": "edge"}})


def _templates():
    """Feature lists for distinct parts; every one ends with a closed solid."""
    return [
        ("block_fillet", [_feat("box", "Block", {"length": _dim(60), "width": _dim(40), "height": _dim(20)}),
                          _all_edges_fillet(2)]),
        ("block_chamfer", [_feat("box", "Block", {"length": _dim(50), "width": _dim(50), "height": _dim(25)}),
                           _feat("chamfer", "Edge", {"distance": _dim(2)}, {"edges": {"of": "edge"}})]),
        ("bolt_plate", [_feat("box", "Plate", {"length": _dim(120), "width": _dim(120), "height": _dim(10)}),
                        _feat("bolt_circle", "Bolts", {"diameter": 6, "count": 12, "pcd": 90},
                              {"face": {"of": "face", "side": "top"}})]),
        ("open_box", [_feat("box", "Tub", {"length": _dim(80), "width": _dim(60), "height": _dim(40)}),
                      _feat("shell", "Shell", {"thickness": _dim(2), "outward": False},
                            {"remove": {"of": "face", "side": "+z"}})]),
        ("post", [_sketch("Profile", "plane.top", [{"id": "e1", "type": "circle", "center": [0, 0], "radius": 12}]),
                  _feat("extrude", "Post", {"mode": "new", "depth": _dim(40)}, {"profile": [_region("$0")]}),
                  _all_edges_fillet(1.5)]),
        ("loft", [_sketch("Base", "plane.top", _rect(0, 0, 40, 40)),
                  _sketch("Top", "plane.top", [{"id": "e1", "type": "circle", "center": [0, 0], "radius": 10}],
                          offset=50),
                  _feat("loft", "Blend", {"mode": "boss"},
                        {"sections": [_region("$0"), _region("$1")]})]),
        ("pin_grid", [_feat("box", "Base", {"length": _dim(100), "width": _dim(70), "height": _dim(8)}),
                      _sketch("Hole", "plane.top", [{"id": "e1", "type": "circle", "center": [-35, -20], "radius": 3}]),
                      _feat("extrude", "Bore", {"mode": "cut", "end": "through_all"}, {"profile": [_region("$1", (-35, -20))]}),
                      _feat("linear_pattern", "Grid",
                            {"count1": 4, "spacing1": _dim(20), "count2": 3, "spacing2": _dim(18)},
                            {"dir1": {"kind": "datum", "feature": "axis.x"},
                             "dir2": {"kind": "datum", "feature": "axis.y"}, "features": ["$2"]})]),
        ("flange", [_feat("cylinder", "Disc", {"radius": _dim(50), "height": _dim(12)}),
                    _sketch("Hole", "plane.top", [{"id": "e1", "type": "circle", "center": [35, 0], "radius": 4}],
                            offset=12),
                    _feat("extrude", "Bore", {"mode": "cut", "end": "through_all"}, {"profile": [_region("$1", (35, 0))]}),
                    _feat("circular_pattern", "Ring", {"count": 8, "angle": _dim(360), "equal_spacing": True},
                          {"axis": {"kind": "datum", "feature": "axis.z"}, "features": ["$2"]})]),
        ("bracket", [_sketch("L", "plane.front", [
                         {"id": "e0", "type": "line", "a": [0, 0], "b": [60, 0]},
                         {"id": "e1", "type": "line", "a": [60, 0], "b": [60, 8]},
                         {"id": "e2", "type": "line", "a": [60, 8], "b": [8, 8]},
                         {"id": "e3", "type": "line", "a": [8, 8], "b": [8, 50]},
                         {"id": "e4", "type": "line", "a": [8, 50], "b": [0, 50]},
                         {"id": "e5", "type": "line", "a": [0, 50], "b": [0, 0]}]),
                     _feat("extrude", "Body", {"mode": "new", "depth": _dim(30)}, {"profile": [_region("$0", (15, 10))]}),
                     _all_edges_fillet(1)]),
    ]


def _part_ops(template_ops):
    return json.loads(json.dumps(template_ops))


# ---------------------------------------------------------------------- one iteration
def _build_parts(session: Session, count: int, iteration: int, outdir: Path,
                 keep_open: bool = False) -> list[tuple[str, Path]]:
    templates = _templates()
    built = []
    for index in range(count):
        label, ops = templates[index % len(templates)]
        name = f"mp_{iteration}_{index}_{label}"
        created = session.tool("new_part", name=name, fresh=True)
        doc_id = created.get("doc_id") if isinstance(created, dict) else None
        if not doc_id:
            continue
        session.tool("add_features", doc_id=doc_id, ops=_part_ops(ops))
        session.tool("set_material", doc_id=doc_id, material="6061-T6")
        session.tool("render_part", doc_id=doc_id, view="iso")
        session.tool("render_part", doc_id=doc_id, view="top")
        session.tool("query_geometry", doc_id=doc_id, query={"of": "face"})
        session.tool("measure", doc_id=doc_id, targets=[{"of": "face", "side": "top"}], annotate=False)
        session.tool("get_part", doc_id=doc_id, summary=True)
        # Undo the last feature and redo it, as an agent does after a bad edit.
        session.undo(doc_id)
        session.redo(doc_id)
        path = outdir / f"{name}.step+"
        session.tool("save_part", doc_id=doc_id, path=str(path))
        if not keep_open:
            session.tool("close_part", doc_id=doc_id)
        if path.exists():
            built.append((name, path))
    # Reopen a few saved parts, edit, render and close them again.
    for name, path in built[: max(1, count // 3)]:
        opened = session.rpc("doc_open", {"path": str(path)})
        doc_id = opened.get("doc_id") if isinstance(opened, dict) else None
        if not doc_id:
            continue
        session.tool("add_features", doc_id=doc_id, ops=[
            _feat("cylinder", "Boss", {"radius": _dim(3), "height": _dim(4)})])
        session.tool("render_part", doc_id=doc_id, view="front")
        session.undo(doc_id)
        session.tool("close_part", doc_id=doc_id, discard=True)
    return built


def _build_assembly(session: Session, parts: list[tuple[str, Path]], components: int,
                    iteration: int, outdir: Path, keep_open: bool = False) -> None:
    if not parts:
        return
    created = session.tool("new_assembly", name=f"mp_asm_{iteration}", fresh=True)
    asm = created.get("doc_id") if isinstance(created, dict) else None
    if not asm:
        return
    placed = []
    for index in range(components):
        _name, path = parts[index % len(parts)]
        reply = session.tool("asm_add_component", doc_id=asm, path=str(path),
                             fixed=index == 0, at=[(index % 6) * 140.0, (index // 6) * 140.0, 0.0])
        comp = None
        if isinstance(reply, dict):
            comp = reply.get("component") or reply.get("component_id") or reply.get("id")
        if comp:
            placed.append(comp)
    # Stack a few components on the fixed one, as an agent seats parts.
    for comp in placed[1:6]:
        session.tool("asm_mate", doc_id=asm, mate_type="coincident", align="aligned",
                     a={"component": placed[0], "query": {"of": "face", "side": "top"}},
                     b={"component": comp, "query": {"of": "face", "side": "bottom"}})
    session.tool("check_interference", doc_id=asm)
    session.tool("render_part", doc_id=asm, view="iso")
    session.tool("render_part", doc_id=asm, view="top")
    session.tool("save_part", doc_id=asm, path=str(outdir / f"mp_asm_{iteration}.step+"))
    if not keep_open:
        session.tool("close_part", doc_id=asm)


def _run_fea(session: Session, iteration: int) -> None:
    created = session.tool("new_part", name=f"mp_fea_{iteration}", fresh=True)
    doc_id = created.get("doc_id") if isinstance(created, dict) else None
    if not doc_id:
        return
    session.tool("add_features", doc_id=doc_id, ops=[
        _feat("box", "Plate", {"length": _dim(200), "width": _dim(80), "height": _dim(10)}),
        _feat("bolt_circle", "Holes", {"diameter": 8, "count": 6, "pcd": 50},
              {"face": {"of": "face", "side": "top"}})])
    session.solve("run_fea_static", doc_id=doc_id, material="steel", fixtures=["-x"],
                  loads=[{"face": "+x", "force": [0, 0, -2000]}])
    session.tool("close_part", doc_id=doc_id, discard=True)


def _session_cycle(session: Session, iteration: int, outdir: Path) -> None:
    """One agent turn's worth of work: a part through FEA, then a small assembly."""
    label, ops = _templates()[iteration % len(_templates())]
    created = session.tool("new_part", name=f"soak_{iteration}_{label}", fresh=True)
    doc_id = created.get("doc_id") if isinstance(created, dict) else None
    if doc_id:
        session.tool("add_features", doc_id=doc_id, ops=_part_ops(ops))
        session.tool("render_part", doc_id=doc_id, view="iso")
        session.solve("run_fea_static", doc_id=doc_id, material="aluminum_6061",
                      fixtures=["-z"], loads=[{"face": "+z", "force": [0, 0, -500]}],
                      mesh_size_mm=6.0)
        session.tool("close_part", doc_id=doc_id, discard=True)
    parts = _build_parts_saved(session, iteration, outdir)
    if not parts:
        return
    created = session.tool("new_assembly", name=f"soak_asm_{iteration}", fresh=True)
    asm = created.get("doc_id") if isinstance(created, dict) else None
    if not asm:
        return
    placed = []
    for index in range(3):
        reply = session.tool("asm_add_component", doc_id=asm, path=str(parts[index % len(parts)]),
                             fixed=index == 0, at=[index * 140.0, 0.0, 0.0])
        comp = None
        if isinstance(reply, dict):
            comp = reply.get("component") or reply.get("component_id") or reply.get("id")
        if comp:
            placed.append(comp)
    for comp in placed[1:]:
        session.tool("asm_mate", doc_id=asm, mate_type="coincident", align="aligned",
                     a={"component": placed[0], "query": {"of": "face", "side": "top"}},
                     b={"component": comp, "query": {"of": "face", "side": "bottom"}})
    session.tool("solve_mates", doc_id=asm)
    session.tool("render_part", doc_id=asm, view="iso")
    session.tool("close_part", doc_id=asm, discard=True)


def _build_parts_saved(session: Session, iteration: int, outdir: Path) -> list[Path]:
    """Two small saved parts for the cycle's assembly."""
    saved = []
    for index, (label, ops) in enumerate(_templates()[:2]):
        created = session.tool("new_part", name=f"soak_{iteration}_c{index}_{label}", fresh=True)
        doc_id = created.get("doc_id") if isinstance(created, dict) else None
        if not doc_id:
            continue
        session.tool("add_features", doc_id=doc_id, ops=_part_ops(ops))
        path = outdir / f"soak_{iteration}_c{index}.step+"
        session.tool("save_part", doc_id=doc_id, path=str(path))
        session.tool("close_part", doc_id=doc_id)
        if path.exists():
            saved.append(path)
    return saved


def _iteration(session: Session, args, iteration: int) -> None:
    outdir = session.workdir / "project" / f"it{iteration}"
    outdir.mkdir(parents=True, exist_ok=True)
    if args.session:
        _session_cycle(session, iteration, outdir)
        session.drain()
        shutil.rmtree(outdir, ignore_errors=True)
        return
    parts = _build_parts(session, args.parts, iteration, outdir, args.keep_open)
    if args.components:
        _build_assembly(session, parts, args.components, iteration, outdir, args.keep_open)
    if args.fea:
        _run_fea(session, iteration)
    session.drain()
    # Saved files are not engine memory; keep the scratch disk bounded.
    if not args.keep_open:
        shutil.rmtree(outdir, ignore_errors=True)


# ---------------------------------------------------------------------- driver
def _growth_per_iteration(values: list[int]) -> float:
    """Least-squares slope (bytes/iteration) over the second half of the run."""
    tail = values[len(values) // 2:]
    if len(tail) < 2:
        return 0.0
    n = len(tail)
    mean_x = (n - 1) / 2.0
    mean_y = sum(tail) / n
    num = sum((i - mean_x) * (v - mean_y) for i, v in enumerate(tail))
    den = sum((i - mean_x) ** 2 for i in range(n))
    return num / den if den else 0.0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--iterations", type=int, default=6)
    parser.add_argument("--parts", type=int, default=15, help="parts built per iteration")
    parser.add_argument("--components", type=int, default=30, help="assembly components (0 skips)")
    parser.add_argument("--no-fea", dest="fea", action="store_false", help="skip the FEA study")
    parser.add_argument("--hostd", metavar="BIN",
                        help="drive a private chudware-hostd (this binary) instead of an "
                             "in-process engine, and sample the daemon's memory")
    parser.add_argument("--keep-open", action="store_true",
                        help="leave parts and assemblies open, as a long GUI session does; "
                             "growth per iteration is then the cost of the open documents")
    parser.add_argument("--session", action="store_true",
                        help="run the short agent-turn cycle (part, render, coarse FEA, close, "
                             "small assembly) instead of the bulk iteration")
    parser.add_argument("--json", help="write samples and failures to this file")
    parser.add_argument("--max-growth-mib", type=float, default=None,
                        help="fail when second-half growth per iteration exceeds this")
    parser.add_argument("--workdir", help="scratch directory (default: a fresh temp dir)")
    parser.add_argument("--tracemalloc", action="store_true",
                        help="also report Python allocations that grew after the first iteration")
    args = parser.parse_args(argv)

    workdir = Path(args.workdir) if args.workdir else Path(tempfile.mkdtemp(prefix="cw-memprof-"))
    workdir.mkdir(parents=True, exist_ok=True)
    _isolate_environment(workdir, args.hostd)
    sys.path.insert(0, str(_ROOT))
    session = Session(workdir)

    samples = []
    python_baseline = None
    if args.tracemalloc:
        import tracemalloc  # noqa: PLC0415

        tracemalloc.start(8)
    baseline = _rss_bytes()
    print(f"engine: {os.environ.get('CHUDWARE_LIBCHUDWARE') or '(default resolution)'}")
    print(f"start rss {_mib(baseline)} MiB; workdir {workdir}")
    print(" iter   seconds   rss_MiB  trimmed_MiB  steps  failures")
    for iteration in range(args.iterations):
        started = time.monotonic()
        before_failures = len(session.failures)
        _iteration(session, args, iteration)
        gc.collect()
        if args.hostd:
            time.sleep(2.0)  # no activity census over IPC; let deferred work settle
            daemon = _hostd_process()
            processes = _process_rss(daemon)
            rss = processes.get("hostd", 0)
            trimmed = None
        else:
            rss = _rss_bytes()
            trimmed = _trimmed_rss_bytes()
            processes = {"driver": rss}
        sample = {"iteration": iteration, "seconds": round(time.monotonic() - started, 2),
                  "rss": rss, "rss_trimmed": trimmed, "steps": session.steps,
                  "failures": len(session.failures) - before_failures, "processes": processes}
        samples.append(sample)
        if args.tracemalloc and iteration == 0:
            python_baseline = tracemalloc.take_snapshot()
        print(f" {iteration:4d}  {sample['seconds']:8.1f}  {_mib(rss)}  {_mib(trimmed):>11}  "
              f"{session.steps:5d}  {sample['failures']:8d}  "
              + " ".join(f"{role}={value / 1048576.0:.1f}" for role, value in sorted(processes.items())),
              flush=True)

    series = [s["rss_trimmed"] if s["rss_trimmed"] is not None else s["rss"] for s in samples]
    growth = _growth_per_iteration(series)
    print(f"growth per iteration (second half): {growth / 1048576.0:.2f} MiB")
    roles = sorted({role for s in samples for role in s["processes"]})
    per_process = {role: _growth_per_iteration([s["processes"].get(role, 0) for s in samples])
                   for role in roles}
    if len(roles) > 1:
        print("per process (second half): " + ", ".join(
            f"{role} {value / 1048576.0:+.2f} MiB/iter" for role, value in per_process.items()))
    distinct = {}
    for failure in session.failures:
        distinct.setdefault((failure["step"], failure["detail"][:120]), 0)
        distinct[(failure["step"], failure["detail"][:120])] += 1
    if distinct:
        print("failed steps (count, step, detail):")
        for (step, detail), count in sorted(distinct.items(), key=lambda kv: -kv[1])[:20]:
            print(f"  {count:4d}  {step}: {detail}")
    if python_baseline is not None:
        grown = tracemalloc.take_snapshot().compare_to(python_baseline, "traceback")
        print("Python allocations grown since the first iteration:")
        for stat in grown[:12]:
            print(f"  {stat.size_diff / 1048576.0:8.2f} MiB  {stat.count_diff:+8d} blocks")
            for line in stat.traceback.format()[-6:]:
                print("      " + line)
    if args.json:
        Path(args.json).write_text(json.dumps({
            "samples": samples, "growth_bytes_per_iteration": growth,
            "growth_bytes_per_iteration_by_process": per_process,
            "failures": session.failures}, indent=2), encoding="utf-8")
    if args.hostd:
        import subprocess  # noqa: PLC0415

        subprocess.run([args.hostd, "--stop"], check=False, timeout=60)
    if not args.workdir:
        shutil.rmtree(workdir, ignore_errors=True)
    if args.max_growth_mib is not None and growth > args.max_growth_mib * 1048576.0:
        print(f"FAIL: growth exceeds {args.max_growth_mib} MiB per iteration")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
