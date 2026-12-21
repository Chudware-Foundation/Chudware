"""Exercise the single-turn driver with synthetic worker events only."""
from __future__ import annotations

import json
from pathlib import Path
import sys
from unittest.mock import Mock

from scripts import run_mission


def _drive(tmp_path, monkeypatch, rows, *, resume=False):
    prompt = tmp_path / "prompt.txt"
    prompt.write_text("test", encoding="utf-8")
    result = tmp_path / "result.json"
    worker = Mock(stderr_tail=[])
    monkeypatch.setattr(run_mission, "WORKER_PY", Path(sys.executable))
    monkeypatch.setattr(run_mission.subprocess, "Popen", Mock(return_value=Mock(poll=lambda: 0)))
    monkeypatch.setattr(run_mission, "Worker", Mock(return_value=worker))

    def reply(method, params, timeout):
        if method == "worker_control_info":
            return {}
        assert method == "agent_admin_turn"
        assert bool(params.get("omp_session_file")) == resume
        emit = worker.on_event.call_args.args[0]
        for row in rows:
            emit({"run_id": params["run_id"], **row})
        return {"ok": True, "turn": {"terminal": True, "result": "done", "usage": {"calls": 0}}}

    worker.call.side_effect = reply
    args = ["--workspace", str(tmp_path), "--sessions-dir", str(tmp_path),
            "--session-id", "same", "--prompt-file", str(prompt), "--result-json", str(result)]
    if resume:
        args.extend(["--resume", str(tmp_path / "session.jsonl")])
    assert run_mission.main(args) == 0
    return json.loads(result.read_text(encoding="utf-8"))


def test_root_requests_are_deduplicated_and_scoped_to_this_turn(tmp_path, monkeypatch, capsys):
    first = {"kind": "agent.usage", "id": "usage:1", "input": 11, "output": 4,
             "cache_read": 100, "cache_write": 3}
    second = dict(first, id="usage:2", input=7, output=2, cache_read=80, cache_write=0)
    provider = {"kind": "agent.provider_usage", "prompt_tokens": 11, "completion_tokens": 4}
    run = _drive(tmp_path, monkeypatch, [first, provider, second, first])
    assert run["root_request_usage"] == {
        "requests": 2, "input": 18, "output": 6, "cache_read": 180, "cache_write": 3,
    }
    assert run["response"] == {
        "ok": True, "turn": {"terminal": True, "result": "done", "usage": {"calls": 0}},
    }
    assert "requests=2 input=18 output=6 cache_read=180 cache_write=3" in capsys.readouterr().out
    resumed = _drive(tmp_path, monkeypatch, [dict(first, run_id=run["run_id"]), second], resume=True)
    assert resumed["root_request_usage"] == {
        "requests": 1, "input": 7, "output": 2, "cache_read": 80, "cache_write": 0,
    }


def test_missing_root_usage_is_unknown(tmp_path, monkeypatch, capsys):
    run = _drive(tmp_path, monkeypatch, [
        {"kind": "agent.provider_usage", "prompt_tokens": 42},
        {"kind": "sub_run", "tokens": 9, "requests": 2},
        {"kind": "agent.usage", "id": "usage:invalid", "input": 1},
    ])
    assert run["root_request_usage"] is None
    assert "Root usage this turn   unavailable" in capsys.readouterr().out
