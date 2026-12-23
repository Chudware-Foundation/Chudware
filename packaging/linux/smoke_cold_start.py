"""Start the packaged MCP server on a machine with no engine running and build a part.

    python3 smoke_cold_start.py <AppRun>

Runs inside a clean distribution container (smoke_distros.sh), so it uses only the standard
library. The server starts chudware-hostd, which loads the engine: a library the package
forgot, or one it needs newer than the distribution's, fails here.
"""
import json
import math
import select
import subprocess
import sys
import tempfile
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
# It is also the only reader of files from other programs.
step = f"{tempfile.mkdtemp()}/plate.step"
tool(7, "export_part", {"path": step, "doc_id": part})
opened = tool(8, "import_part", {"path": step})["doc_id"]
reread = tool(9, "measure_part", {"doc_id": opened})["volume_mm3"]
if abs(reread - volume) > 0.01:
    fail(f"the plate read back from STEP has the wrong volume: {reread}")
# The bundled libraries look for certificates where the build machine keeps them.
tool(10, "research_fetch_page", {"url": "https://chudware.com/"})
SERVER.kill()
print("cold start OK: engine loaded, part built, rounded, measured and read back from STEP, web page read over HTTPS")
