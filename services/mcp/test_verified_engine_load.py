"""The engine loaded the way a packaged Linux hostd loads it: through a closed /proc/self/fd."""
from __future__ import annotations

import subprocess
import sys

import pytest

from services.mcp import core_bridge

CHILD = r"""
import ctypes, json, os, sys
lib, out = sys.argv[1:]
fd = os.open(lib, os.O_RDONLY)
dll = ctypes.CDLL(f"/proc/self/fd/{fd}")
os.close(fd)
dll.chudware_call.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_char_p)]

def call(method, **params):
    reply = ctypes.c_char_p()
    dll.chudware_call(method.encode(), json.dumps(params).encode(), ctypes.byref(reply))
    return json.loads(reply.value)

# Neither file is readable, but the reader has to load to say so.
for name in ("bad.3dm", "bad.3mf"):
    path = os.path.join(out, name)
    open(path, "w").write("not a model")
    print(json.dumps(call("doc_open", path=path)))
"""


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="Linux loader behaviour")
def test_plugins_beside_the_engine_are_found_after_a_descriptor_load(tmp_path):
    try:
        lib = core_bridge._resolve_lib()
    except Exception as exc:  # noqa: BLE001
        pytest.skip(str(exc))
    if not (lib.parent / "libchudware_3dm.so").is_file():
        pytest.skip("this engine build has no .3dm plugin")
    env = {"PATH": "/usr/bin:/bin", "HOME": str(tmp_path), "LD_LIBRARY_PATH": str(lib.parent)}
    run = subprocess.run([sys.executable, "-c", CHILD, str(lib), str(tmp_path)],
                         capture_output=True, text=True, env=env, timeout=120)
    replies = [line for line in run.stdout.splitlines() if line.startswith("{")]
    assert len(replies) == 2, run.stdout + run.stderr[-2000:]
    for reply in replies:
        assert "import failed" in reply, reply
        assert "needs the openNURBS plugin" not in reply and "load lib3mf" not in reply, reply
