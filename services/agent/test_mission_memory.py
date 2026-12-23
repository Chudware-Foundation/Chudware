"""What a mission writes to its ledger reaches project memory, or the result says why not."""
from __future__ import annotations

import json
import os
import subprocess
import sys
import threading

import pytest

from services.agent import project_memory as pm
from services.agent.ledger import Ledger
from services.agent.mission_dispatch import MissionDispatch
from services.agent.test_redaction_local_only import _run_official


class Host:
    def __init__(self, result=None):
        self.batches, self.result = [], result or {"stored": 1, "ids": ["m"]}
        self.started, self.go = threading.Event(), threading.Event()

    def memory_calls(self, command, notes):
        self.started.set()
        assert self.go.wait(10)
        self.batches.append([note["content"] for note in notes])
        return [self.result] * len(notes)


@pytest.fixture
def mission(tmp_path, monkeypatch):
    from services.agent import config

    settings = {"backend": "mnemopi", "learn": True}
    monkeypatch.setattr(config, "memory_backend", lambda cfg=None: settings["backend"])
    monkeypatch.setattr(config, "memory_learn_enabled", lambda cfg=None: settings["learn"])
    monkeypatch.setattr(config, "workspace_dir", lambda cfg=None: tmp_path)
    host = Host()
    monkeypatch.setattr(pm, "_default_host", lambda: host)
    monkeypatch.setattr(pm, "_failures", {})
    monkeypatch.setattr(pm, "_unsaved_dir", lambda: tmp_path / "unsaved")
    dispatch = MissionDispatch(run_id="r", ledger=Ledger("r", tmp_path / "ledger.json"))
    yield dispatch, host, settings
    host.go.set()
    _saved()


def _saved():
    saver = pm._saver
    if saver is not None:
        saver.join(10)
        assert not saver.is_alive()


def test_every_kind_is_saved_without_waiting(mission):
    dispatch, host, _ = mission
    first = dispatch.ledger_note("decision", {"id": "D1", "text": "Use 6061-T6"})
    assert first["ok"] and first["project_memory"] == "saving"
    assert host.started.wait(10)
    dispatch.ledger_note("requirement", {"id": "R1", "text": "Hold 500 N"})
    dispatch.ledger_note("dimension", {"id": "BC", "name": "bolt circle", "value": 80, "unit": "mm",
                                       "provenance": "drawing"})
    dispatch.ledger_note("note", {"text": "Deburr all edges"})
    assert host.batches == []  # none of them waited for the first save
    host.go.set()
    _saved()
    assert host.batches[0] == ["[decision] Use 6061-T6"]
    assert len(host.batches) == 2  # the rest share one process
    assert host.batches[1][0] == "[requirement] Hold 500 N"
    assert host.batches[1][1] == "[dimension] bolt circle: 80 mm"
    assert host.batches[1][2] == "Deburr all edges"


def test_a_note_keeps_its_fields(mission, tmp_path):
    _, host, _ = mission
    host.go.set()
    sent = []
    host.memory_calls = lambda command, notes: sent.append((command, notes)) or [{"stored": 1}]
    assert pm.remember(tmp_path, "  Anodize   after tapping  ", source="reviewer", importance=2.0) == "saving"
    _saved()
    assert sent == [("memory_save", [{"root": str(tmp_path.resolve()), "source": "reviewer",
                                      "content": "Anodize after tapping", "importance": 1.0}])]
    assert pm.remember(tmp_path, "  ") == "not copied: no text"


def test_notes_of_different_askers_never_mix(mission, tmp_path):
    from contextvars import copy_context

    from services.agent import request_context

    _, host, _ = mission
    host.go.set()
    seen = []
    host.memory_calls = lambda command, notes: seen.append(
        ("control_delegate" in request_context.current_context(), [n["content"] for n in notes])
    ) or [{"ok": False, "reason": "forbidden_right"} if seen[-1][0] else {"stored": 1}] * len(notes)

    def delegate():
        request_context._CONTEXT.set({"control_delegate": {"sid": "x"}})
        return pm.remember(tmp_path, "theirs")

    pm.remember(tmp_path, "mine")
    asking = copy_context()
    asking.run(delegate)
    pm.remember(tmp_path, "mine too")
    _saved()
    assert (True, ["theirs"]) in seen
    assert sorted(sum((notes for delegated, notes in seen if not delegated), [])) == ["mine", "mine too"]
    assert pm.remember(tmp_path, "again") == "saving"
    assert "forbidden_right" in asking.run(pm.remember, tmp_path, "theirs again")


def test_a_failed_save_is_reported_once_by_the_next_note(mission):
    dispatch, host, _ = mission
    host.result = {"stored": 0, "message": "store is locked"}
    host.go.set()
    dispatch.ledger_note("decision", {"id": "D1", "text": "a"})
    _saved()
    host.result = {"stored": 1}
    second = dispatch.ledger_note("decision", {"id": "D2", "text": "b"})
    assert second["ok"] and "store is locked" in second["project_memory"]
    _saved()
    assert dispatch.ledger_note("decision", {"id": "D3", "text": "c"})["project_memory"] == "saving"


def _ended_pid():
    child = subprocess.Popen([sys.executable, "-c", ""])
    child.wait(30)
    return child.pid


def _left_by(pid, folder, text, tries=0, transcript=""):
    folder.mkdir(exist_ok=True)
    note = {"root": str(folder.parent), "content": text, "source": "", "importance": 0.5}
    (folder / f"{pid}-{text}-{tries}.json").write_text(
        json.dumps({"note": note, "transcript": str(transcript), "transcript_seen": bool(transcript)}),
        encoding="utf-8")


def test_a_note_is_on_disk_until_omp_has_it(mission, tmp_path):
    dispatch, host, _ = mission
    dispatch.ledger_note("note", {"text": "Deburr all edges"})
    [copy] = (tmp_path / "unsaved").iterdir()  # what the next worker finds if this one ends now
    assert json.loads(copy.read_text(encoding="utf-8"))["note"]["content"] == "Deburr all edges"
    host.go.set()
    _saved()
    assert list((tmp_path / "unsaved").iterdir()) == []


def test_a_note_stays_on_disk_when_omp_gave_no_answer(mission, tmp_path):
    dispatch, host, _ = mission

    def ended(_command, _notes):
        raise RuntimeError("RPC process stopped")

    host.memory_calls = ended
    dispatch.ledger_note("note", {"text": "a"})
    _saved()
    assert len(list((tmp_path / "unsaved").iterdir())) == 1


def test_the_next_worker_saves_what_an_ended_one_left(mission, tmp_path):
    _, host, _ = mission
    host.go.set()
    unsaved, ended = tmp_path / "unsaved", _ended_pid()
    _left_by(ended, unsaved, "left")
    _left_by(ended, unsaved, "hopeless", tries=pm._UNSAVED_TRIES)
    _left_by(os.getppid(), unsaved, "being_saved")
    (unsaved / f"{ended}-half-0.tmp").write_text('{"note": {"con', encoding="utf-8")
    pm.save_unsaved()
    _saved()
    assert host.batches == [["left"]]
    assert [path.name for path in unsaved.iterdir()] == [f"{os.getppid()}-being_saved-0.json"]


def test_left_notes_are_dropped_with_memory_off_or_their_chat_deleted(mission, tmp_path):
    dispatch, host, settings = mission
    unsaved, chat = tmp_path / "unsaved", tmp_path / "chat.json"
    chat.write_text('{"msgs": []}', encoding="utf-8")
    dispatch.execution_options["transcript"] = str(chat)
    dispatch.ledger_note("note", {"text": "of a chat"})
    [copy] = unsaved.iterdir()
    assert json.loads(copy.read_text(encoding="utf-8"))["transcript"] == str(chat)
    host.go.set()
    _saved()
    host.batches.clear()

    _left_by(_ended_pid(), unsaved, "kept", transcript=chat)
    _left_by(_ended_pid(), unsaved, "deleted", transcript=tmp_path / "gone.json")
    pm.save_unsaved()
    _saved()
    assert host.batches == [["kept"]] and list(unsaved.iterdir()) == []

    _left_by(_ended_pid(), unsaved, "left")
    settings["backend"] = "off"
    pm.save_unsaved()
    assert "project_memory" not in dispatch.ledger_note("note", {"text": "b"})
    assert host.batches == [["kept"]] and list(unsaved.iterdir()) == []

    _left_by(_ended_pid(), unsaved, "left")
    settings.update(backend="local", learn=False)
    pm.save_unsaved()
    _saved()
    assert host.batches == [["kept"]] and list(unsaved.iterdir()) == []


@pytest.mark.parametrize("damaged", [
    b'{"note": {"root": "C:/x", "con', b"[]", b"\xff\xfe\x00", b"[" * 100_000,
    b'{"note": {"content": "a", "source": "", "importance": 0.5}, "transcript": "", "transcript_seen": false}',
    b'{"note": {"root": 5, "content": "a", "source": "", "importance": 0.5}, "transcript": "", "transcript_seen": false}',
    b'{"note": {"root": "x", "content": "a", "source": "", "importance": NaN}, "transcript": "", "transcript_seen": false}',
], ids=["cut off", "list", "not text", "deep", "no root", "wrong type", "nan"])
def test_a_damaged_file_does_not_hold_up_the_notes_behind_it(mission, tmp_path, caplog, damaged):
    dispatch, host, _ = mission
    host.go.set()
    unsaved, ended = tmp_path / "unsaved", _ended_pid()
    _left_by(ended, unsaved, "good")
    (unsaved / f"{ended}-aaa-0.json").write_bytes(damaged)  # sorts before the good one
    (unsaved / "Thumbs.db").write_bytes(b"x")
    (unsaved / "a-b-c.json").write_bytes(b"x")
    pm.save_unsaved()
    _saved()
    assert host.batches == [["good"]]
    assert sorted(path.name for path in unsaved.iterdir()) == ["Thumbs.db", "a-b-c.json"]
    assert "damaged" in caplog.text and "C:/x" not in caplog.text
    assert dispatch.ledger_note("note", {"text": "new"})["project_memory"] == "saving"
    _saved()
    assert host.batches == [["good"], ["new"]]


@pytest.mark.filterwarnings("ignore::pytest.PytestUnhandledThreadExceptionWarning")
def test_an_error_in_the_saving_thread_does_not_stop_later_notes(mission, tmp_path):
    dispatch, host, _ = mission
    host.go.set()
    pm._enqueue((None, False), {"content": "no root"}, None)
    _saved()
    assert pm._saver is None
    pm._queue.clear()
    dispatch.ledger_note("note", {"text": "later"})
    _saved()
    assert host.batches == [["later"]]


@pytest.mark.parametrize("change", ["off", "learning off", "chat deleted"])
def test_waiting_notes_are_deleted_at_once_when_unwanted(mission, tmp_path, change):
    dispatch, host, settings = mission
    unsaved, chat = tmp_path / "unsaved", tmp_path / "chat.json"
    dispatch.execution_options["transcript"] = str(chat)
    dispatch.ledger_note("note", {"text": "first"})  # being saved; its new chat has no file yet
    assert host.started.wait(10)
    pm.drop_unwanted()
    assert len(list(unsaved.iterdir())) == 1
    chat.write_text('{"msgs": []}', encoding="utf-8")
    dispatch.ledger_note("note", {"text": "waiting"})
    _left_by(os.getppid(), unsaved, "other_worker", transcript=chat)
    pm.drop_unwanted()
    assert len(list(unsaved.iterdir())) == 3
    if change == "chat deleted":
        chat.unlink()
    else:
        settings.update({"off": {"backend": "off"}, "learning off": {"learn": False}}[change])
    pm.drop_unwanted()
    left = {json.loads(path.read_text(encoding="utf-8"))["note"]["content"] for path in unsaved.iterdir()}
    assert not left & {"waiting", "other_worker"}
    host.go.set()
    _saved()
    assert host.batches == [["first"]]  # already handed to Omp; the waiting one never is


def test_an_autolearn_note_names_its_chat(mission, tmp_path):
    from services.agent import autolearn

    chat = tmp_path / "chat.json"  # not written yet
    cfg = {"agent": {"autolearn_enabled": True, "autolearn_auto_continue": True}}
    assert autolearn.maybe_capture_after_turn(
        request="build a spindle", result=None, tool_calls=99, project_root=str(tmp_path),
        cfg=cfg, transcript=str(chat))["ok"]
    [copy] = (tmp_path / "unsaved").iterdir()
    kept = json.loads(copy.read_text(encoding="utf-8"))
    assert kept["transcript"] == str(chat) and kept["transcript_seen"] is False


@pytest.mark.parametrize("backend, name", [("sharpshooter", "Decisions"), ("hindsight", "Hindsight")])
def test_a_memory_that_takes_no_notes_says_so(mission, backend, name):
    dispatch, host, settings = mission
    settings["backend"] = backend
    result = dispatch.ledger_note("decision", {"id": "D1", "text": "a"})
    assert result["ok"] and f"set to {name}" in result["project_memory"]
    assert not host.started.is_set()


def test_memory_off_adds_nothing(mission):
    dispatch, host, settings = mission
    settings["backend"] = "off"
    assert "project_memory" not in dispatch.ledger_note("decision", {"id": "D1", "text": "a"})
    assert not host.started.is_set()


_RUNNER = r'''
import json, os
from pathlib import Path

root, backend = Path(os.environ["NOTES_ROOT"]), os.environ["NOTES_BACKEND"]
for base in ("appdata", "data"):
    (root / base / "Chudware" / "config.json").write_text(json.dumps({"agent": {
        "memory_backend": backend, "autolearn_enabled": True, "autolearn_auto_continue": True}}))
agent = root / ".omp" / "agent"
agent.mkdir(parents=True)
# Nothing answers here: saving and finding a note needs a model to be chosen, not to work.
(agent / "models.yml").write_text(json.dumps({"providers": {"ollama": {
    "baseUrl": "http://127.0.0.1:9/v1", "api": "openai-completions", "apiKey": "stand-in",
    "models": [{"id": "local-model", "name": "local", "input": ["text"], "contextWindow": 200000,
                "maxTokens": 4000, "reasoning": False,
                "cost": {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0}}]}}}))
(agent / "config.yml").write_text(json.dumps({
    "modelRoles": {role: "ollama/local-model" for role in ("default", "smol", "tiny", "slow")},
    "mnemopi": {"noEmbeddings": True}}))

from services.agent import autolearn, config, project_memory as pm
from services.agent.ledger import Ledger
from services.agent.mission_dispatch import MissionDispatch
from services.agent.omp_host import get_default_omp_host

project = root / "project"
project.mkdir()
config.workspace_dir = lambda cfg=None: project
dispatch = MissionDispatch(run_id="r", ledger=Ledger("r", root / "ledger.json"))
said = [dispatch.ledger_note(kind, body) for kind, body in (
    ("decision", {"id": "D1", "text": "Use 6061-T6 for the bracket"}),
    ("requirement", {"id": "R1", "text": "The clamp holds 500 N"}),
    ("dimension", {"id": "BC", "name": "flange", "value": 80, "unit": "mm", "provenance": "drawing"}),
    ("brief", {"title": "Gearbox", "summary": "Two stage gearbox"}))]
learned = autolearn.maybe_capture_after_turn(request="build a spindle", result=None, tool_calls=99,
                                             project_root=str(project))
if pm._saver is not None:
    pm._saver.join(200)
found = {word: [hit["content"] for hit in pm.recall(project, word)]
         for word in ("bracket", "clamp", "flange", "gearbox", "spindle")} if backend == "mnemopi" else {}
files = "".join(path.read_text(encoding="utf-8") for path in agent.rglob("learned.md"))
get_default_omp_host().shutdown()
print(json.dumps({"said": said, "failure": list(pm._failures.values()), "learned": learned, "found": found,
                  "files": files}))
'''


@pytest.mark.parametrize("backend", ["mnemopi", "local", "sharpshooter"])
def test_official_omp_keeps_mission_notes(tmp_path, backend):
    completed = _run_official(tmp_path, "off", _RUNNER,
                              {"NOTES_ROOT": str(tmp_path), "NOTES_BACKEND": backend,
                               "CHUDWARE_NO_AUTO_SETUP": "1"})
    report = json.loads(completed.stdout.strip().splitlines()[-1])
    assert all(note["ok"] for note in report["said"]), report
    if backend == "sharpshooter":
        assert all("Decisions" in note["project_memory"] for note in report["said"]), report
        assert report["learned"]["ok"] is False and "Decisions" in report["learned"]["reason"], report
        return
    assert report["failure"] == [] and report["learned"]["ok"], report
    expected = {"bracket": "[decision] ", "clamp": "[requirement] ", "flange": "[dimension] ",
                "gearbox": "[brief] ", "spindle": "[auto-learn] "}
    for word, prefix in expected.items():
        notes = report["found"][word] if backend == "mnemopi" else report["files"].splitlines()
        assert any(prefix in note and word in note.lower() for note in notes), (word, report)
