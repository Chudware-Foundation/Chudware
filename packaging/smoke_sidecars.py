"""Run the compiled release sidecars and check what only breaks once they are compiled.

    python packaging/smoke_sidecars.py --payload DIR

DIR is an installed payload: the sidecars in DIR/sidecars with the engine library in DIR
(Windows), or beside it with the engine in ../lib (Linux, where LD_LIBRARY_PATH must also
name it). A sidecar has no Python
interpreter and no source tree, so data files, modules imported by name and child processes
can all work from source and fail in a release. State goes to a temporary directory.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

START_S = 300  # a Linux sidecar's first launch unpacks about a gigabyte


def sidecar_program(payload: Path, name: str) -> Path:
    """Where the payload keeps the sidecar *name*: in the sidecars folder on Windows."""
    if os.name == "nt":
        return payload / "sidecars" / (name + ".exe")
    return payload / name


class Sidecar:
    """A running sidecar that exchanges one JSON object per line."""

    def __init__(self, program: Path, module: str, env: dict, log: Path):
        self._log = log.open("wb")
        self.proc = subprocess.Popen([str(program), "--module", module], env=env,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self._log)
        self._lines: queue.Queue = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self._id = 0

    def _read(self) -> None:
        for line in self.proc.stdout:
            self._lines.put(line)
        self._lines.put(None)

    def send(self, message: dict) -> None:
        self.proc.stdin.write(json.dumps(message).encode() + b"\n")
        self.proc.stdin.flush()

    def call(self, message: dict, timeout: float) -> dict:
        self._id += 1
        self.send({"id": self._id, **message})
        deadline = time.monotonic() + timeout
        while True:
            try:
                line = self._lines.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                raise AssertionError(f"no answer within {timeout:g} s") from None
            if line is None:
                raise AssertionError(f"exited with code {self.proc.wait()}")
            try:
                reply = json.loads(line)
            except ValueError:
                continue
            if reply.get("id") == self._id and "event" not in reply:
                return reply

    def close(self) -> None:
        try:
            self.proc.stdin.close()
        except OSError:
            pass  # it already exited
        try:
            self.proc.wait(20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self._log.close()


def rpc(worker: Sidecar, method: str, params: dict, timeout: float = 120) -> dict:
    reply = worker.call({"method": method, "params": params}, timeout)
    assert reply.get("ok") is True, reply
    return reply["result"]


def check_skills(worker: Sidecar, _tmp: Path) -> str:
    result = rpc(worker, "skills_list", {}, START_S)
    assert result.get("count"), f"no built-in skills: {result}"
    return f"{result['count']} built-in skills"


def check_copilot(worker: Sidecar, _tmp: Path) -> str:
    """A turn must get past prompt assembly; with no agent runtime it ends soon after."""
    result = rpc(worker, "agent_admin_turn", {"request": "hi", "run_id": "smoke", "session_id": "smoke",
                                              "provider": "anthropic", "model": "claude-opus-5-5"})
    reason = str(result.get("reason"))
    assert "failed: " not in reason, reason
    return f"turn assembled; stopped at: {reason[:120]}"


def write_pipe(path: Path, radius: float, length: float, sides: int = 32) -> None:
    """A closed cylinder of fluid along +z, as ASCII STL."""
    ring = [(radius * math.cos(2 * math.pi * i / sides), radius * math.sin(2 * math.pi * i / sides))
            for i in range(sides)]
    facets = []
    for a, b in zip(ring, ring[1:] + ring[:1]):
        facets += [((*a, 0), (*b, 0), (*b, length)), ((*a, 0), (*b, length), (*a, length)),
                   ((0, 0, 0), (*b, 0), (*a, 0)), ((0, 0, length), (*a, length), (*b, length))]
    text = ["solid pipe"]
    for facet in facets:
        text.append("facet normal 0 0 0\nouter loop")
        text += ["vertex {:.9g} {:.9g} {:.9g}".format(*point) for point in facet]
        text.append("endloop\nendfacet")
    path.write_text("\n".join([*text, "endsolid pipe", ""]), encoding="ascii")


def check_simulation(worker: Sidecar, tmp: Path) -> str:
    """Start a flow job, which solves in a child process, see it advance, then cancel it."""
    stl = tmp / "pipe.stl"
    write_pipe(stl, 5, 40)
    started = rpc(worker, "piping_fitting_k_cfd_start", {
        "fitting": {"type": "custom", "params": {}}, "fluid": {"rho": 1000, "mu": 0.001},
        "reynolds": [500], "quality": "quick",
        "geometry": {"stl_path": str(stl), "inner_dia_mm": 10,
                     "inlet": {"point": [0, 0, 0], "normal": [0, 0, 1]},
                     "outlet": {"point": [0, 0, 40], "normal": [0, 0, -1]}}})
    assert started.get("ok"), started
    job = {"job_id": started["job_id"]}
    deadline = time.monotonic() + 180
    while (status := rpc(worker, "piping_fitting_k_cfd_status", job))["pct"] <= 0:
        assert status["state"] == "running", status
        assert time.monotonic() < deadline, f"the solver never advanced: {status}"
        time.sleep(0.5)
    if status["state"] != "running":
        # Finished already: a flow that did not converge still ran in its child.
        assert status.get("reason") in (None, "cfd_not_converged"), status
        return f"solved ({status['state']})"
    rpc(worker, "piping_fitting_k_cfd_cancel", job)
    deadline = time.monotonic() + 60
    while (status := rpc(worker, "piping_fitting_k_cfd_status", job))["state"] == "running":
        assert time.monotonic() < deadline, f"the job ignored its cancel: {status}"
        time.sleep(0.5)
    assert status["state"] == "cancelled", status
    return "a job solved in its child process and was cancelled"


def check_parts(worker: Sidecar, _tmp: Path) -> str:
    """The Parts Library searches vendors through the browser in this package: it must be
    found and start. What the vendor answers, or whether it can be reached, does not matter."""
    started = rpc(worker, "parts_search_live_start",
                  {"query": "608", "category_id": "vendors.cad_models.traceparts", "limit": 1}, START_S)
    assert started.get("ok") and started["token"], started
    deadline = time.monotonic() + 90
    while not (state := rpc(worker, "parts_search_live_poll", {"token": started["token"], "cursor": 0}))["done"]:
        assert time.monotonic() < deadline, f"the search never ended: {state}"
        time.sleep(0.5)
    broken = [n for n in state["notices"] if n["reason"] in ("cef_unavailable", "browser_unavailable")]
    assert not broken, f"the package's browser does not work: {broken}"
    assert started["sites"] == ["traceparts"], started
    return f"vendor searched; {[n['reason'] for n in state['notices']] or 'it answered'}"


def check_search(mcp: Sidecar, tmp: Path) -> str:
    (tmp / "search").mkdir()
    (tmp / "search" / "a.txt").write_text("a needle here\n", encoding="utf-8")
    result = tool(mcp, "fs_grep", {"pattern": "needle", "path": str(tmp / "search")})
    assert '"count": 1' in result, result
    return "found the match"


def check_guide(mcp: Sidecar, _tmp: Path) -> str:
    result = tool(mcp, "cad_guide", {"topic": "drawing"})
    assert len(result) > 1000, result
    return f"{len(result)} characters on drawings"


def check_fillet(mcp: Sidecar, _tmp: Path) -> str:
    """A release rounds edges only in the geometry helper, once its signed manifest vouches for it."""
    part = json.loads(tool(mcp, "new_part", {"name": "Smoke"}))["doc_id"]
    ops = [{"op": "add_feature", "feature": {"type": "box", "name": "Plate",
                                             "params": {"length": 80, "width": 60, "height": 10}}},
           {"op": "add_feature", "feature": {"type": "fillet", "name": "Corners", "params": {"radius": 5},
                                             "refs": {"edges": {"of": "edge", "parallel": "z"}}}}]
    built = json.loads(tool(mcp, "add_features", {"doc_id": part, "ops": ops}))
    assert built.get("ok") is True, built
    measured = json.loads(tool(mcp, "measure_part", {"doc_id": part}))
    volume = measured["volume_mm3"]
    expected = 80 * 60 * 10 - (4 - math.pi) * 5 ** 2 * 10
    assert abs(volume - expected) < 0.01, f"{volume} mm3, not {expected}"
    return "a plate with four rounded corners"


# Every exchange format a user can send to another program; each must open again as the same solid.
EXCHANGE_FORMATS = ("step", "iges", "brep", "sat", "dxf", "dwg", "3dm",
                    "stl", "3mf", "obj", "ply", "glb", "gltf")


def check_exchange(mcp: Sidecar, tmp: Path) -> str:
    """Writers and readers load data files and libraries that only a release can lose."""
    part = json.loads(tool(mcp, "new_part", {"name": "Exchange"}))["doc_id"]
    ops = [{"op": "add_feature", "feature": {"type": "box", "params": {"length": 40, "width": 30, "height": 20}}},
           {"op": "add_feature", "feature": {"type": "cylinder",
                                             "params": {"radius": 4, "height": 60, "mode": "cut"}}}]
    built = json.loads(tool(mcp, "add_features", {"doc_id": part, "ops": ops}))
    assert built.get("ok") is True, built
    expected = 40 * 30 * 20 - math.pi * 16 * 20
    broken = []
    for fmt in EXCHANGE_FORMATS:
        target = tmp / "exchange" / f"part.{fmt}"
        target.parent.mkdir(exist_ok=True)
        try:
            written = json.loads(tool(mcp, "export_part", {"path": str(target), "doc_id": part}))
            assert written.get("ok") is True, f"export: {written}"
            opened = json.loads(tool(mcp, "import_part", {"path": str(target)}))
            assert opened.get("ok") is True, f"import: {opened}"
            volume = json.loads(tool(mcp, "measure_part", {"doc_id": opened["doc_id"]}))["volume_mm3"]
            assert abs(volume - expected) <= 1e-3 * expected, f"{volume:.1f} mm3, not {expected:.1f}"
        except Exception as exc:  # noqa: BLE001 — name every broken format at once
            broken.append(f"{fmt}: {str(exc)[:300]}")
    assert not broken, "; ".join(broken)
    return f"{len(EXCHANGE_FORMATS)} formats written and opened again"


def tool(mcp: Sidecar, name: str, arguments: dict) -> str:
    reply = mcp.call({"jsonrpc": "2.0", "method": "tools/call",
                      "params": {"name": name, "arguments": arguments}}, 120)
    return reply["result"]["content"][0]["text"]


def check_initialize(mcp: Sidecar, _tmp: Path) -> str:
    reply = mcp.call({"jsonrpc": "2.0", "method": "initialize", "params": {
        "protocolVersion": "2024-11-05", "capabilities": {},
        "clientInfo": {"name": "smoke", "version": "1"}}}, START_S)
    mcp.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    return reply["result"]["serverInfo"]["name"]


CHECKS = {
    ("chudware-worker", "worker"): (check_skills, check_parts, check_copilot, check_simulation),
    ("chudware-mcp", "mcp"): (check_initialize, check_search, check_guide, check_fillet, check_exchange),
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--only", help="run just this check, e.g. parts")
    args = parser.parse_args()
    payload = args.payload.resolve()
    selected = {program: [check for check in checks
                          if args.only in (None, check.__name__.removeprefix("check_"))]
                for program, checks in CHECKS.items()}
    if not any(selected.values()):
        parser.error(f"no check is called {args.only}")
    failed = 0
    with tempfile.TemporaryDirectory(prefix="chudware-smoke-", ignore_cleanup_errors=True) as scratch:
        tmp = Path(scratch).resolve()
        env = {k: v for k, v in os.environ.items() if not k.startswith("CHUDWARE_")}
        env.update(APPDATA=str(tmp / "data"), XDG_DATA_HOME=str(tmp / "data"),
                   XDG_CONFIG_HOME=str(tmp / "config"), CHUDWARE_FS_ROOT=str(tmp),
                   # No shared engine daemon, and no agent runtime to find or install.
                   CHUDWARE_ENGINE_DAEMON="0", CHUDWARE_OMP_BIN=str(tmp / "no-omp"))
        (tmp / "data").mkdir()
        for (name, module), checks in selected.items():
            if not checks:
                continue
            log = tmp / f"{name}.log"
            sidecar = Sidecar(sidecar_program(payload, name), module, env, log)
            before = failed
            for check in checks:
                label = f"{name}: {check.__name__.removeprefix('check_')}"
                started = time.monotonic()
                try:
                    print(f"PASS {label} ({check(sidecar, tmp)}) [{time.monotonic() - started:.1f} s]",
                          flush=True)
                except Exception as exc:  # noqa: BLE001 — report every check
                    failed += 1
                    print(f"FAIL {label}: {type(exc).__name__}: {exc}", flush=True)
            sidecar.close()
            if failed > before:
                text = log.read_text(encoding="utf-8", errors="replace")
                print(f"---- end of {name}'s log\n{text[-4000:]}", flush=True)
                for worker_log in tmp.glob("data/**/sim_jobs/*/worker.log"):
                    print(f"---- {worker_log}\n{worker_log.read_text(errors='replace')[-2000:]}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
