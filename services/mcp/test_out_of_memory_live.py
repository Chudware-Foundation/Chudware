"""A study that the machine has no memory for says so, and the engine works on.

It used to end the process with every open document, or to blame the part: "did not converge", or "buckles". Each case solves in
a process of its own that Windows lets commit only so much, so the lack of memory is real and strikes at another stage each time.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import core_bridge as cb  # noqa: E402

pytestmark = [
    pytest.mark.skipif(not cb.available(), reason="libchudware not staged; engine-backed MCP tools unavailable"),
    pytest.mark.skipif(sys.platform != "win32", reason="limits the process with a Windows job"),
]


def _limit(gb: float) -> None:
    """Let this process commit `gb` more GB and no more."""
    import ctypes
    from ctypes import wintypes

    import psutil

    class Basic(ctypes.Structure):
        _fields_ = [("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64), ("flags", wintypes.DWORD),
                    ("min_set", ctypes.c_size_t), ("max_set", ctypes.c_size_t), ("processes", wintypes.DWORD),
                    ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD), ("scheduling", wintypes.DWORD)]

    class Extended(ctypes.Structure):
        _fields_ = [("basic", Basic), ("io", ctypes.c_uint64 * 6), ("process_memory", ctypes.c_size_t),
                    ("job_memory", ctypes.c_size_t), ("peak_process", ctypes.c_size_t), ("peak_job", ctypes.c_size_t)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.restype = kernel.GetCurrentProcess.restype = wintypes.HANDLE
    kernel.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    kernel.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    limits = Extended()
    limits.basic.flags = 0x100  # JOB_OBJECT_LIMIT_PROCESS_MEMORY
    limits.process_memory = psutil.Process().memory_info().pagefile + int(gb * 2**30)
    job = kernel.CreateJobObjectW(None, None)
    assert kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)), ctypes.get_last_error()
    assert kernel.AssignProcessToJobObject(job, kernel.GetCurrentProcess()), ctypes.get_last_error()


def _solve(method: str, gb: float, step: str) -> None:
    """In the limited process: a coarse study, the limit, a fine one, and a coarse one again."""
    doc = cb.call("doc_new", {"name": f"memory-{os.getpid()}"})["doc_id"]
    cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cb.feat("box", "block", {"length": cb.dim(60), "width": cb.dim(60), "height": cb.dim(60)}, at=[0, 0, 0], centered=True)]})
    cb.call("doc_export_step", {"doc_id": doc, "path": step})
    grid = range(-30, 31, 2)
    study = {"step_path": step, "mesh_order": 2, "material": {"E_mpa": 2e5, "nu": 0.29, "density_g_cm3": 7.85, "yield_mpa": 900.0},
             "fixtures": [{"points": [[-30, y, z] for y in grid for z in grid], "tol_mm": 1.6}],
             "loads": [{"type": "force", "vector": [-1000, 0, 0], "faces": {"points": [[30, 0, 0]], "tol_mm": 10}}]}

    def run(size: float) -> dict:
        out = cb.call(method, {"study": {**study, "target_size_mm": size}, "n_modes": 6})
        return {"ok": out.get("ok"), "error": out.get("error")}

    before = run(20.0)
    _limit(gb)
    print("CASES", json.dumps([before, run(3.0), run(15.0)]), flush=True)
    os._exit(0)


@pytest.mark.parametrize("method,solver,gb", [
    ("sim_run_static", "iccg", 0.3), ("sim_run_static", "supernodal", 0.7), ("sim_run_static", "supernodal", 1.1),
    ("sim_run_modal", "block", 0.4), ("sim_run_modal", "block", 0.8), ("sim_run_modal", "", 1.4),
])
def test_a_lack_of_memory_is_said_and_the_engine_works_on(method, solver, gb, tmp_path):
    env = {**os.environ, "CHUDWARE_SIM_CACHE_DIR": str(tmp_path / "cache"), "CHUDWARE_ENGINE_DAEMON": "0",
           "CHUDWARE_MODAL_SOLVER" if method == "sim_run_modal" else "CHUDWARE_FEA_SOLVER": solver}
    done = subprocess.run([sys.executable, __file__, method, str(gb), str(tmp_path / "block.step")], env=env, cwd=_ROOT,
                          capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=600)
    said = [line for line in done.stdout.splitlines() if line.startswith("CASES ")]
    assert said, (done.returncode, done.stdout[-500:], done.stderr[-500:])
    before, short, after = json.loads(said[0][6:])
    assert before["ok"] and after["ok"], (before, after)
    assert not short["ok"] and "ran out of memory" in short["error"], short


if __name__ == "__main__":
    _solve(sys.argv[1], float(sys.argv[2]), sys.argv[3])
