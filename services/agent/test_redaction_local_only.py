"""Redaction mode: nothing the Copilot runtime does may reach a cloud model."""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

from services.agent import config, role_models
from services.agent.omp_bridge import ExtensionBridge
from services.agent.omp_host import OmpSessionHost
from services.agent.online_turn import resolve_model_and_effort
from services.agent.test_omp_extension import _IMAGE_RUNNER
from services.agent.test_omp_host import FakeBridge, FakeFactory, run
from services.net import egress

REDACT = {"compliance_mode": "redact"}


@pytest.fixture
def settings(monkeypatch):
    """The user's config.json, which the test may change while a chat is open."""
    current: dict = {}
    monkeypatch.setattr(config, "load_config", lambda *_a, **_k: dict(current))
    monkeypatch.setattr(egress, "machine_locked", lambda: False)
    for name in ("OLLAMA_BASE_URL", "OLLAMA_HOST"):
        monkeypatch.delenv(name, raising=False)
    return current


@pytest.fixture
def host(monkeypatch):
    monkeypatch.setattr("services.agent.omp_bridge.ExtensionBridge", FakeBridge)
    factory = FakeFactory()
    instance = OmpSessionHost(client_factory=factory)
    instance.test_factory = factory
    yield instance
    instance.shutdown()


def _proxied(client) -> bool:
    return client.kwargs["env"].get("HTTPS_PROXY") == egress.LOCAL_ONLY_ENV["HTTPS_PROXY"]


@pytest.mark.parametrize("cfg, by_policy, words", [
    (REDACT, False, ("Sensitive data: local AI model only", "nothing was sent", "Accounts",
                     "turn the setting off")),
    ({}, True, ("Your organization", "nothing was sent", "Accounts")),
])
def test_a_user_without_a_local_model_is_refused_and_told_what_to_do(
        settings, monkeypatch, cfg, by_policy, words):
    monkeypatch.setattr(egress, "machine_locked", lambda: by_policy)
    settings.update(cfg, provider="anthropic", model="claude-opus-5-5")
    with pytest.raises(ValueError) as refused:
        resolve_model_and_effort("make a bracket", {}, dict(settings), None)
    assert all(word in str(refused.value) for word in words)


@pytest.mark.parametrize("mode", [REDACT, {"compliance_mode": "local_only"}])
@pytest.mark.parametrize("provider", ["ollama", "lm-studio", "llama.cpp"])
def test_a_local_model_is_accepted_under_the_runtimes_own_name(settings, monkeypatch, mode, provider):
    for name in ("LM_STUDIO_BASE_URL", "LLAMA_CPP_BASE_URL"):
        monkeypatch.delenv(name, raising=False)
    settings.update(mode)
    chosen = {"provider": provider, "model": "m"}
    assert resolve_model_and_effort("x", chosen, dict(settings), None)[1] == provider
    assert role_models.cloud_refusal(provider) is None
    monkeypatch.setenv("LM_STUDIO_BASE_URL", "http://192.0.2.1:1234/v1")
    assert role_models.cloud_refusal("lm-studio") is not None


def test_the_runtime_cannot_reach_the_network_in_redaction_mode(settings, host):
    settings.update(REDACT)
    result, _ = run(host, "a", "a1", settings=dict(provider="ollama", model="qwen3"))
    assert result["ok"], result
    assert _proxied(host.test_factory.clients[0])


def test_turning_redaction_on_or_off_replaces_an_open_chats_runtime(settings, host, tmp_path):
    persisted = tmp_path / "chat.jsonl"
    persisted.write_text("{}\n", encoding="utf-8")
    local = {"omp_session_file": str(persisted), "settings": dict(provider="ollama", model="qwen3")}
    clients = host.test_factory.clients

    assert run(host, "a", "a1", **local)[0]["ok"]
    assert run(host, "a", "a2", **local)[0]["ok"]
    assert len(clients) == 1 and not _proxied(clients[0])

    settings.update(REDACT)
    assert run(host, "a", "a3", **local)[0]["ok"]
    assert clients[0].stop_count == 1
    assert len(clients) == 2 and _proxied(clients[1])
    assert ("switch_session", {"sessionPath": str(persisted)}) in clients[1].calls

    settings.clear()
    assert run(host, "a", "a4", **local)[0]["ok"]
    assert clients[1].stop_count == 1
    assert len(clients) == 3 and not _proxied(clients[2])


def test_a_cloud_model_is_never_prompted_in_redaction_mode(settings, host):
    settings.update(REDACT)
    result, _ = run(host, "a", "a1")  # the fake runtime reports a provider that is not local
    assert not result["ok"] and "nothing was sent" in json.dumps(result)
    assert host.test_factory.clients[0].model_prompt_count == 0


def test_every_model_call_and_web_tool_asks_the_current_setting(settings, tmp_path):
    bridge = ExtensionBridge(tmp_path, lambda *_: None)
    bridge.publish_keyless_providers(["anthropic", "ollama"])
    assert bridge._handle("model_policy", {"provider": "anthropic"}) == {"allowed": True}
    assert bridge._handle("builtin_policy", {})["network"] is True

    settings.update(REDACT)
    refused = bridge._handle("model_policy", {"provider": "anthropic"})
    assert refused == {"allowed": False, "refused": role_models.local_only_message()}
    assert bridge._handle("model_policy", {"provider": "ollama"}) == {"allowed": True}
    assert bridge._handle("builtin_policy", {})["network"] is False


def test_ask_and_plan_say_how_to_make_changes(settings, tmp_path):
    bridge = ExtensionBridge(tmp_path, lambda *_: None)
    bridge.set_read_only(True)
    policy = bridge._handle("builtin_policy", {})
    assert policy["restricted"] is True
    assert "switch to Agent in the mode menu" in policy["reason"]


_FIXTURE = r'''
import { AssistantMessageEventStream } from "@oh-my-pi/pi-ai/utils/event-stream";
import { getBundledModels } from "@oh-my-pi/pi-catalog/models";

const report = process.env.OMP_IMAGE_TEST_REPORT;
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
export default function (pi) {
  pi.on("session_start", (_event, ctx) => {
    if (ctx.agent.kind !== "main") return;
    setTimeout(async () => {
      let sent = 0;
      try {
        const session = pi.pi.AgentRegistry.global().get(ctx.agent.id)?.session;
        const model = getBundledModels("anthropic").find(item => item.id === "claude-opus-5-5");
        session.agent.setModel(model);
        session.agent.getApiKey = async () => "fixture-only-never-sent";
        for (let waited = 0; !session.getToolByName("omp_image_top"); waited += 100) {
          if (waited > 60000) throw new Error("CAD tools were not mounted");
          await sleep(100);
        }
        session.agent.streamFn = selected => {
          sent++;
          const output = { role: "assistant", api: selected.api, provider: selected.provider,
            model: selected.id, timestamp: Date.now(), content: [{ type: "text", text: "done" }],
            usage: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, totalTokens: 0,
              cost: { input: 0, output: 0, cacheRead: 0, cacheWrite: 0, total: 0 } },
            stopReason: "stop" };
          const stream = new AssistantMessageEventStream();
          stream.push({ type: "start", partial: output });
          stream.push({ type: "done", reason: "stop", message: output });
          return stream;
        };
        let error = "";
        try { await session.prompt("fixture"); } catch (failure) { error = String(failure); }
        const said = JSON.stringify(session.agent.state.messages.slice(-2)) + error +
          String(session.agent.state.error ?? "");
        await Bun.write(report, JSON.stringify({ sent, said }));
      } catch (error) {
        await Bun.write(report, JSON.stringify({ sent, failed: String(error?.stack ?? error) }));
      }
    }, 2000);
  });
}
'''


def _run_official(tmp_path, mode, runner, extra):
    """Run *runner* in its own process against the real runtime, with a throwaway profile."""
    configured = os.environ.get("CHUDWARE_OMP_TEST_BIN")
    if not configured:
        pytest.skip("set CHUDWARE_OMP_TEST_BIN to an official OMP binary")
    pytest.importorskip("omp_rpc")
    binary = Path(configured).expanduser().resolve(strict=True)
    repo = Path(__file__).resolve().parents[2]
    environment = {key: os.environ[key] for key in (
        "PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "LANG", "LC_ALL",
    ) if key in os.environ}
    environment.update({
        "HOME": str(tmp_path), "USERPROFILE": str(tmp_path),
        "APPDATA": str(tmp_path / "appdata"), "LOCALAPPDATA": str(tmp_path / "local"),
        "XDG_CONFIG_HOME": str(tmp_path / "config"), "XDG_DATA_HOME": str(tmp_path / "data"),
        "XDG_CACHE_HOME": str(tmp_path / "cache"), "PYTHONPATH": str(repo),
        "CHUDWARE_OMP_BIN": str(binary), "OMP_IMAGE_TEST_BIN": str(binary),
        "CHUDWARE_PROJECT_DIR": str(tmp_path), "CHUDWARE_PROJECT_SAVE_DIR": str(tmp_path),
        "CHUDWARE_RENDER_DIR": str(tmp_path / "renders"), **extra,
    })
    for base in ("appdata", "data"):
        folder = tmp_path / base / "Chudware"
        folder.mkdir(parents=True)
        (folder / "config.json").write_text(json.dumps({"compliance_mode": mode}), encoding="utf-8")
    completed = subprocess.run([sys.executable, "-c", runner], cwd=tmp_path, env=environment,
                               capture_output=True, encoding="utf-8", errors="replace",
                               check=False, timeout=540)
    assert completed.returncode == 0, completed.stderr + completed.stdout
    return completed


@pytest.mark.parametrize("mode", ["off", "redact"])
def test_official_omp_sends_nothing_to_a_cloud_model_in_redaction_mode(tmp_path, mode):
    (tmp_path / "fixture.ts").write_text(_FIXTURE, encoding="utf-8")
    (tmp_path / "sessions").mkdir()
    completed = _run_official(tmp_path, mode, _IMAGE_RUNNER, {
        "OMP_IMAGE_TEST_ROOT": str(tmp_path), "OMP_IMAGE_TEST_REPORT": str(tmp_path / "report.json"),
        "ANTHROPIC_API_KEY": "placeholder",
        "OMP_IMAGE_CAD_EXTENSION": str(Path(__file__).resolve().with_name("omp_extension.ts")),
    })
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert "failed" not in report, report
    if mode == "off":
        assert report["sent"] == 1, report
    else:
        assert report["sent"] == 0 and "nothing was sent" in report["said"], report


_NETWORK_RUNNER = r'''
import json, os, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from PIL import Image

root, path = Path(os.environ["LEAK_TEST_ROOT"]), os.environ["LEAK_TEST_PATH"]
hits = {"local": 0, "cloud": 0}


def server(name, address, failing):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def handle(self):
            # Stopping omp resets the connections it kept open. Reporting that from these daemon
            # threads would write to stderr while Python exits, which ends it with a fatal error.
            try:
                super().handle()
            except ConnectionError:
                pass

        def log_message(self, *_args):
            pass

        def reply(self, status, body, kind="application/json"):
            self.send_response(status)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            self.reply(200, b'{"object": "list", "data": [], "models": []}')

        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
            hits[name] += 1
            if failing:
                return self.reply(500, b'{"error": {"message": "stand-in failure"}}')
            base = {"id": "x", "created": 1, "model": request.get("model")}
            if not request.get("stream"):
                return self.reply(200, json.dumps({**base, "object": "chat.completion", "choices": [
                    {"index": 0, "finish_reason": "stop",
                     "message": {"role": "assistant", "content": "done"}}]}).encode())
            chunks = [{**base, "object": "chat.completion.chunk", "choices": [
                {"index": 0, "delta": {"role": "assistant", "content": "done"}, "finish_reason": None}]},
                {**base, "object": "chat.completion.chunk", "choices": [
                    {"index": 0, "delta": {}, "finish_reason": "stop"}]}]
            body = "".join(f"data: {json.dumps(c)}\n\n" for c in chunks) + "data: [DONE]\n\n"
            self.reply(200, body.encode(), "text/event-stream")

    instance = ThreadingHTTPServer((address, 0), Handler)
    threading.Thread(target=instance.serve_forever, daemon=True).start()
    return f"http://{address}:{instance.server_address[1]}/v1"


# 127.0.0.2 is this computer, but not an address the redaction proxy settings exempt: a call
# that skips the proxy arrives here, and one that uses it does not.
local = server("local", "127.0.0.1", failing=path == "fallback")
cloud = server("cloud", "127.0.0.2", failing=False)
agent = Path(os.environ["PI_CODING_AGENT_DIR"])
agent.mkdir(parents=True)
model = {"contextWindow": 200000, "maxTokens": 4000, "reasoning": False,
         "cost": {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0}}
(agent / "models.yml").write_text(json.dumps({"providers": {
    "ollama": {"baseUrl": local, "api": "openai-completions", "apiKey": "stand-in",
               "models": [{"id": "local-model", "name": "local", "input": ["text"], **model}]},
    "standin-cloud": {"baseUrl": cloud, "api": "openai-completions", "apiKey": "stand-in",
                      "models": [{"id": "cloud-model", "name": "cloud", "input": ["text", "image"], **model}]},
}}), encoding="utf-8")
chosen = "standin-cloud/cloud-model"
(agent / "config.yml").write_text(json.dumps({
    "modelRoles": {role: chosen for role in ("smol", "tiny", "slow", "vision", "commit")},
    "retry": {"baseDelayMs": 1, "maxRetries": 2, "fallbackChains": {
        "default": [chosen], "ollama/local-model": [chosen]}},
    "mnemopi": {"noEmbeddings": True, "retainEveryNTurns": 1},
}), encoding="utf-8")

from services.agent.omp_host import OmpSessionHost

workspace = root / "project"
workspace.mkdir()
params = {"request": "Remember that the bracket is 12.5 mm thick.", "session_id": "s", "run_id": "r",
          "workspace_dir": str(workspace), "omp_session_dir": str(root / "sessions"),
          "memory_backend": path if path in ("sharpshooter", "mnemopi") else "off",
          "settings": {"provider": "ollama", "model": "local-model"}}
if path == "image":
    Image.new("RGB", (64, 48), (200, 30, 30)).save(workspace / "part.png")
    params["attachments"] = [{"kind": "image", "mime": "image/png", "path": str(workspace / "part.png")}]
host = OmpSessionHost()
try:
    result = host.run_turn(params, lambda _event: None)
    # Memory is written after the answer, while the runtime is idle or stopping.
    deadline = time.monotonic() + (45 if params["memory_backend"] != "off" else 5)
    while time.monotonic() < deadline and not hits["cloud"]:
        time.sleep(0.25)
finally:
    host.shutdown()
print(json.dumps({"hits": hits, "ok": result.get("ok"), "result": str(result)[:1500]}))
'''


# In place of the real runtime: the connections it keeps open, all reset when it is stopped.
_STAND_IN_HOST = r'''
import http.client, json, os, socket, struct, sys, time, types
from pathlib import Path


class OmpSessionHost:
    def run_turn(self, _params, _emit):
        models = json.loads((Path(os.environ["PI_CODING_AGENT_DIR"]) / "models.yml").read_text("utf-8"))
        self.kept = []
        for provider in models["providers"].values():
            for _ in range(4):
                connection = http.client.HTTPConnection(provider["baseUrl"].split("/")[2])
                connection.request("POST", "/v1/chat/completions", b"{}")
                connection.getresponse().read()
                connection.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack(
                    "hh" if os.name == "nt" else "ii", 1, 0))  # close() sends a reset
                self.kept.append(connection)
        return {"ok": True}

    def shutdown(self):
        for connection in self.kept:
            connection.close()
        time.sleep(1)  # long enough for every server thread to say what it has to say


sys.modules["services.agent.omp_host"] = types.SimpleNamespace(OmpSessionHost=OmpSessionHost)
'''


def test_the_stand_in_servers_say_nothing_when_the_runtime_is_stopped(tmp_path, monkeypatch):
    """A server thread writing to stderr while the process exits ends it with 0xC0000409."""
    pytest.importorskip("omp_rpc")
    monkeypatch.setenv("CHUDWARE_OMP_TEST_BIN", sys.executable)  # never started
    completed = _run_official(tmp_path, "off", _STAND_IN_HOST + _NETWORK_RUNNER, {
        "LEAK_TEST_ROOT": str(tmp_path), "LEAK_TEST_PATH": "sharpshooter",
        "PI_CODING_AGENT_DIR": str(tmp_path / "agent")})
    assert json.loads(completed.stdout)["hits"] == {"local": 4, "cloud": 4}
    assert completed.stderr == ""


@pytest.mark.parametrize("path", ["fallback", "sharpshooter", "mnemopi", "image"])
@pytest.mark.parametrize("mode", ["off", "redact"])
def test_official_omp_reaches_only_the_local_model_in_redaction_mode(tmp_path, mode, path):
    completed = _run_official(tmp_path, mode, _NETWORK_RUNNER, {
        "LEAK_TEST_ROOT": str(tmp_path), "LEAK_TEST_PATH": path,
        "PI_CODING_AGENT_DIR": str(tmp_path / "agent")})
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert report["hits"]["local"] > 0, report
    if mode == "off":
        # The path really does call another model, so the redaction case below proves something.
        assert report["hits"]["cloud"] > 0, report
    else:
        assert report["hits"]["cloud"] == 0, report
