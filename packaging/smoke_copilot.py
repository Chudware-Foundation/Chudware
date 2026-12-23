"""Start the packaged copilot again and again, and require a finished chat every time.

    python packaging/smoke_copilot.py --payload DIR [--starts 20] [--jobs 3]

DIR is an installed payload, as for smoke_sidecars.py. The first worker installs the copilot
runtime as the app does, into a throwaway profile, while other workers already run. After that
every start is a new worker with one chat. A stand-in model on this computer answers, so no
account is needed and nothing leaves the computer but the runtime's download.

About half of the starts of 0.3.9 to 0.3.11 on Windows could not chat, by chance per process.
Such a fault only shows when starting is repeated.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from smoke_sidecars import START_S, Sidecar, rpc, sidecar_program

ANSWER = "The stand-in model answered."
# hostd names the lane of each worker it starts; chats run in these two.
LANES = ("agent", "agent-turn")


class Model(BaseHTTPRequestHandler):
    """An OpenAI-compatible model that always gives the same answer."""

    protocol_version = "HTTP/1.1"
    asked = 0
    _lock = threading.Lock()

    def log_message(self, *_args) -> None:
        pass

    def _send(self, body: str, kind: str = "application/json") -> None:
        data = body.encode()
        self.send_response(200)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self) -> None:  # noqa: N802 — http.server's name
        self._send(json.dumps({"object": "list", "data": [{"id": "stand-in", "object": "model"}]}))

    def do_POST(self) -> None:  # noqa: N802
        request = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
        with self._lock:
            Model.asked += 1
        reply = {"id": "smoke", "created": 1, "model": request.get("model")}
        if not request.get("stream"):
            message = {"role": "assistant", "content": ANSWER}
            self._send(json.dumps({**reply, "object": "chat.completion", "choices": [
                {"index": 0, "finish_reason": "stop", "message": message}]}))
            return
        parts = [({"role": "assistant", "content": ANSWER}, None), ({}, "stop")]
        events = [json.dumps({**reply, "object": "chat.completion.chunk", "choices": [
            {"index": 0, "delta": delta, "finish_reason": reason}]}) for delta, reason in parts]
        self._send("".join(f"data: {event}\n\n" for event in [*events, "[DONE]"]), "text/event-stream")


class ModelServer(ThreadingHTTPServer):
    def handle_error(self, _request, _address) -> None:
        """A runtime that ends drops its open connection, which is not a fault."""


def profile(root: Path, payload: Path, model_url: str) -> dict:
    """A new user's environment: empty folders, and the stand-in as the local model."""
    for folder in ("agent", "project", "data", "local", "tmp"):
        (root / folder).mkdir()
    free = {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0}
    (root / "agent" / "models.yml").write_text(json.dumps({"providers": {"ollama": {
        "baseUrl": model_url, "api": "openai-completions", "apiKey": "none", "models": [
            {"id": "stand-in", "name": "Stand-in", "input": ["text"], "reasoning": False,
             "contextWindow": 200000, "maxTokens": 4000, "cost": free}]}}}), encoding="utf-8")
    env = {k: v for k, v in os.environ.items()
           if not k.upper().startswith(("CHUDWARE_", "PI_", "OMP_", "XDG_"))}
    if os.name != "nt":  # what AppRun tells the programs it starts
        env.update({k: os.environ[k] for k in ("CHUDWARE_LIBCHUDWARE", "CHUDWARE_HOSTD_BIN") if k in os.environ})
    home = str(root)
    env.update(HOME=home, USERPROFILE=home, APPDATA=str(root / "data"), LOCALAPPDATA=str(root / "local"),
               XDG_DATA_HOME=str(root / "data"), XDG_CONFIG_HOME=str(root / "config"),
               TEMP=str(root / "tmp"), TMP=str(root / "tmp"), TMPDIR=str(root / "tmp"),
               PI_CODING_AGENT_DIR=str(root / "agent"),
               CHUDWARE_PROJECT_DIR=str(root / "project"), CHUDWARE_PROJECT_SAVE_DIR=str(root / "project"),
               # Not the 3 GB of helper programs: this checks the copilot alone.
               CHUDWARE_NO_AUTO_SETUP="1")
    # This computer's own copilot runtime must not stand in for the one the app installs.
    system = [os.path.join(os.environ["SystemRoot"], "System32")] if os.name == "nt" else ["/usr/bin", "/bin"]
    env["PATH"] = os.pathsep.join([str(payload), *system])
    return env


class Copilot:
    """The workers of one user."""

    def __init__(self, payload: Path, root: Path, env: dict):
        self._program = sidecar_program(payload, "chudware-worker")
        self._root, self._env = root, env

    def start(self, name: str, lane: str) -> Sidecar:
        return Sidecar(self._program, "worker", {**self._env, "CHUDWARE_HOSTD_WORKER_LANE": lane},
                       self._root / f"{name}.log")

    def chat(self, worker: Sidecar, name: str) -> str | None:
        """None when the answer arrived, else why it did not."""
        try:
            result = rpc(worker, "agent_admin_turn", {
                "request": "Say something.", "session_id": name, "run_id": name,
                "workspace_dir": str(self._root / "project"), "provider": "ollama",
                "model": "stand-in"}, START_S)
        except Exception as exc:  # noqa: BLE001 — every failed start is reported
            return f"{type(exc).__name__}: {str(exc)[:300]}"
        if result.get("ok") is True and ANSWER in json.dumps(result):
            return None
        return str(result.get("reason") or result)[:300]

    def install(self) -> str:
        """Install the runtime as the app's setup does; returns its version."""
        worker = self.start("service", "service")
        try:
            status = rpc(worker, "omp_runtime_status", {"setup": True}, START_S)
            deadline = time.monotonic() + 900
            while status.get("state") != "ready":
                assert status.get("state") in ("installing", "updating"), status
                assert time.monotonic() < deadline, f"the runtime did not install: {status}"
                time.sleep(2)
                status = rpc(worker, "omp_runtime_status", {})
            return str(status.get("version"))
        finally:
            worker.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--starts", type=int, default=20)
    parser.add_argument("--jobs", type=int, default=3)
    args = parser.parse_args()
    payload = args.payload.resolve()
    server = ModelServer(("127.0.0.1", 0), Model)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    failed: dict[str, str] = {}
    with tempfile.TemporaryDirectory(prefix="chudware-copilot-", ignore_cleanup_errors=True) as scratch:
        root = Path(scratch).resolve()
        copilot = Copilot(payload, root, profile(root, payload, f"http://127.0.0.1:{server.server_port}/v1"))

        def try_chat(worker: Sidecar, name: str) -> None:
            started = time.monotonic()
            why = copilot.chat(worker, name)
            if why is not None:
                failed[name] = why
            print(f"{'PASS' if why is None else 'FAIL'} {name} [{time.monotonic() - started:.1f} s]"
                  f"{'' if why is None else ' ' + why}", flush=True)

        def fresh(number: int) -> None:
            name = f"start-{number}"
            worker = copilot.start(name, LANES[number % 2])
            try:
                try_chat(worker, name)
            finally:
                worker.close()

        early = {f"running-{lane}": copilot.start(f"running-{lane}", lane) for lane in LANES}
        try:
            for worker in early.values():
                rpc(worker, "ping", {}, START_S)  # up before the runtime is there
            print(f"Copilot runtime {copilot.install()} installed", flush=True)
            for name, worker in early.items():
                try_chat(worker, name)
        finally:
            for worker in early.values():
                worker.close()
        with ThreadPoolExecutor(args.jobs) as pool:
            list(pool.map(fresh, range(1, args.starts + 1)))
        # One log for each different reason.
        for name in {why: name for name, why in failed.items()}.values():
            text = (root / f"{name}.log").read_text(encoding="utf-8", errors="replace")
            print(f"---- {failed[name]}\n---- end of {name}'s log\n{text[-3000:]}", flush=True)
    server.shutdown()
    total = len(early) + args.starts
    print(f"Copilot: {total - len(failed)} of {total} workers finished their chat; "
          f"the model was asked {Model.asked} times", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
