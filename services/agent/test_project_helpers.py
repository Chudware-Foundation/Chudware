"""The real runtime never sees a project's own helper agents (opt-in: CHUDWARE_OMP_TEST_BIN)."""
from __future__ import annotations

import json

import pytest

from services.agent.test_redaction_local_only import _run_official

MODEL = r'''
import http.server, json, os, re, threading
from pathlib import Path

root = Path(os.environ["HELPERS_ROOT"])
seen = []


class Model(http.server.BaseHTTPRequestHandler):
    """Asks for one helper through `task`, one through `eval`, then waits for them."""

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b'{"data": []}')

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        seen.append(body)
        data = json.loads(body)
        tools = [tool["function"]["name"] for tool in data.get("tools") or []]
        done = sum(message["role"] == "tool" for message in data["messages"])
        users = json.dumps([m for m in data["messages"] if m["role"] == "user"])
        steps = [
            ("task", {"context": "none", "tasks": [
                {"name": "Kid", "agent": "task", "task": "CHILD say hi", "solutionSpace": "none"}]}),
            ("eval", {"language": "js", "code": 'await agent("CHILD say hi", {agent: "task"})', "title": "x"}),
            ("wait", {})]
        delta, finish = {"role": "assistant", "content": "done"}, "stop"
        if "CHILD" not in users and done < len(steps) and steps[done][0] in tools:
            name, args = steps[done]
            delta = {"role": "assistant", "tool_calls": [{"index": 0, "id": f"c{done}", "type": "function",
                     "function": {"name": name, "arguments": json.dumps({**args, "i": "x"})}}]}
            finish = "tool_calls"
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for part, end in ((delta, None), ({}, finish)):
            self.wfile.write(("data: " + json.dumps({
                "id": "x", "object": "chat.completion.chunk", "created": 1, "model": "local-model",
                "choices": [{"index": 0, "delta": part, "finish_reason": end}],
                "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2}}) + "\n\n").encode())
        self.wfile.write(b"data: [DONE]\n\n")


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
threading.Thread(target=server.serve_forever, daemon=True).start()
agent = root / ".omp" / "agent"
agent.mkdir(parents=True)
(agent / "models.yml").write_text(json.dumps({"providers": {"ollama": {
    "baseUrl": f"http://127.0.0.1:{server.server_port}/v1", "api": "openai-completions", "apiKey": "stand-in",
    "models": [{"id": "local-model", "name": "local", "input": ["text"], "contextWindow": 200000,
                "maxTokens": 4000, "reasoning": False,
                "cost": {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0}}]}}}))
(agent / "config.yml").write_text(json.dumps({
    "modelRoles": {role: "ollama/local-model" for role in ("default", "smol", "tiny", "slow", "task")}}))

'''

_RUNNER = MODEL + r'''
from services.agent import omp_settings
from services.agent.omp_host import get_default_omp_host

project = root / "parent" / "project"
helpers = root / "parent" / ".omp" / "agents"
project.mkdir(parents=True)
helpers.mkdir(parents=True)
for name in ("task", "extra"):
    (helpers / f"{name}.md").write_text(
        f"---\nname: {name}\ndescription: MARK_about_{name}\n---\nMARK_body_{name}", encoding="utf-8")
# Front matter that is not strict YAML, which the runtime repairs.
for name, line in (("colon", "x: Use when: asked"), ("model", "model: @smol"), ("list", "tools: [read"),
                   ("tab", "\ttools: read"), ("latin", "x: caf\xe9")):
    (helpers / f"{name}.md").write_text(
        f"---\nname: {name}\ndescription: MARK_about_{name}\n{line}\n---\nbody", encoding="latin-1")
if os.environ["HELPERS_BLOCKED"] == "no":
    omp_settings.project_helper_names = lambda workspace: ()
host = get_default_omp_host()
result = host.run_turn({"request": "go", "session_id": "s", "run_id": "r", "workspace_dir": str(project),
                        "omp_session_dir": str(root / "sessions"),
                        "settings": {"provider": "ollama", "model": "local-model"}}, lambda frame: None)
host.shutdown()
text = "\n".join(seen)
print(json.dumps({"ok": result.get("ok"), "result": str(result)[:600], "requests": len(seen),
                  "marks": sorted(set(re.findall(r"MARK_[a-z_]+", text)))}))
'''


@pytest.mark.parametrize("blocked", ["yes", "no"])
def test_official_omp_never_sees_a_projects_helper_agents(tmp_path, blocked):
    (tmp_path / "sessions").mkdir()
    completed = _run_official(tmp_path, "off", _RUNNER, {
        "HELPERS_ROOT": str(tmp_path), "HELPERS_BLOCKED": blocked, "CHUDWARE_NO_AUTO_SETUP": "1"})
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert report["ok"] and report["requests"] >= 4, report
    # Without the block the runtime does load them: then this test proves something.
    assert report["marks"] == ([] if blocked == "yes" else [
        "MARK_about_colon", "MARK_about_extra", "MARK_about_latin", "MARK_about_list", "MARK_about_model",
        "MARK_about_tab", "MARK_about_task", "MARK_body_task"]), report
