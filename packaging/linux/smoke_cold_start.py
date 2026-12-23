"""Start the packaged MCP server on a machine with no engine running and build a part.

    python3 smoke_cold_start.py <AppRun>

Runs inside a clean distribution container (smoke_distros.sh), so it uses only the standard
library. The server starts chudware-hostd, which loads the engine: a library the package
forgot, or one it needs newer than the distribution's, fails here.
"""
import json
import math
import os
import select
import subprocess
import sys
import tempfile
import threading
import time

ERRORS = tempfile.TemporaryFile("w+")
SERVER = subprocess.Popen([sys.argv[1], "--mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=ERRORS, text=True, bufsize=1)


def fail(why):
    SERVER.kill()
    ERRORS.seek(0)
    sys.exit(f"{why}\n{ERRORS.read()[-3000:]}")


def send(message):
    SERVER.stdin.write(json.dumps({"jsonrpc": "2.0", **message}) + "\n")


def call(number, method, params):
    send({"id": number, "method": method, "params": params})
    deadline = time.monotonic() + 300
    while time.monotonic() < deadline:
        if select.select([SERVER.stdout], [], [], 1)[0]:
            line = SERVER.stdout.readline()
            if not line:
                fail("the server exited")
            reply = json.loads(line)
            if reply.get("id") == number:
                return reply
    fail(f"no reply to {method}")


def tool(number, name, arguments):
    reply = call(number, "tools/call", {"name": name, "arguments": arguments})
    if "result" not in reply:
        fail(f"{name}: {reply}")
    result = json.loads(reply["result"]["content"][0]["text"])
    if result.get("ok") is not True:
        fail(f"{name}: {result}")
    return result


READERS = {"step": "4", "iges": "5", "brep": "3"}  # contracts/shape_build_worker.md, v7
SEEN = set()  # the formats that a geometry helper was started for


def watch_helpers():
    # A helper lives about 30 ms: look all the time.
    while True:
        for pid in filter(str.isdigit, os.listdir("/proc")):
            try:
                with open(f"/proc/{pid}/cmdline", "rb") as file:
                    command = file.read().decode(errors="replace").split("\0")
            except OSError:
                continue
            if command[0].endswith("/usr/lib/chudware-shape-build-worker") and "--decode-v1" in command:
                SEEN.add(command[command.index("--decode-v1") + 1])


call(1, "initialize", {"protocolVersion": "2025-03-26", "capabilities": {},
                       "clientInfo": {"name": "distro-smoke", "version": "1"}})
send({"method": "notifications/initialized"})
part = tool(2, "new_part", {"name": "Smoke"})["doc_id"]
box = {"type": "box", "name": "Plate", "params": {"length": 80, "width": 60, "height": 10}}
tool(3, "add_features", {"doc_id": part, "ops": [{"op": "add_feature", "feature": box}]})
measured = json.dumps(tool(4, "measure_part", {"doc_id": part}))
if "48000" not in measured:
    fail(f"an 80 x 60 x 10 plate is not 48000 mm3: {measured}")
# A release rounds edges only in the geometry helper, once its signed manifest vouches for it.
corners = {"type": "fillet", "name": "Corners", "params": {"radius": 5},
           "refs": {"edges": {"of": "edge", "parallel": "z"}}}
tool(5, "add_features", {"doc_id": part, "ops": [{"op": "add_feature", "feature": corners}]})
volume = tool(6, "measure_part", {"doc_id": part})["volume_mm3"]
if abs(volume - (48000 - (4 - math.pi) * 250)) > 0.01:
    fail(f"the plate with rounded corners has the wrong volume: {volume}")
# It is also the only reader of STEP, IGES and BREP files.
threading.Thread(target=watch_helpers, daemon=True).start()
folder = tempfile.mkdtemp()
for file_format, code in READERS.items():
    path = f"{folder}/plate.{file_format}"
    tool(7, "export_part", {"path": path, "doc_id": part})
    for _ in range(10):  # a busy machine can hide a helper from the watch
        opened = tool(8, "import_part", {"path": path})["doc_id"]
        if code in SEEN:
            break
    else:
        fail(f"{file_format} was imported, but no geometry helper was seen reading it")
    reread = tool(9, "measure_part", {"doc_id": opened})["volume_mm3"]
    if abs(reread - volume) > 0.01:
        fail(f"the plate read back from {file_format} has the wrong volume: {reread}")
# The bundled libraries look for certificates where the build machine keeps them.
tool(10, "research_fetch_page", {"url": "https://chudware.com/"})
SERVER.kill()
print("cold start OK: engine loaded, part built, rounded, measured and read back from STEP, IGES and BREP by the "
      "geometry helper, web page read over HTTPS")
