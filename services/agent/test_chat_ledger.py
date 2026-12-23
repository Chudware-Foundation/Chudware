"""A chat's design notes come back in its next message, in its helpers and in a new chat."""
from __future__ import annotations

import json
import threading
import time

import pytest

from services.agent import ledger as L
from services.agent.mission_dispatch import MissionDispatch


@pytest.fixture(autouse=True)
def cache(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_CACHE_ROOT", str(tmp_path / "cache"))
    return tmp_path


def _chat(run_id, session, project):
    return MissionDispatch(run_id=run_id, options={
        "session_id": session, "project_dir": str(project),
        "ledger_id": L.chat_ledger_id(session, str(project))})


def _note(dispatch, text, name="material"):
    out = dispatch.ledger_note("decision", {"id": name, "text": text})
    assert out["ok"], out
    return out["run_id"]


def _texts(dispatch, run_id=None):
    return [d["text"] for d in dispatch.ledger_get(section="decisions", run_id=run_id)["data"]]


def test_the_next_message_reads_the_decision(tmp_path):
    _note(_chat("gui-1", "c1", tmp_path), "6061-T6")
    assert _texts(_chat("gui-2", "c1", tmp_path)) == ["6061-T6"]


def test_a_new_chat_is_told_and_can_read_but_not_write(tmp_path):
    first = _note(_chat("gui-1", "c1", tmp_path), "6061-T6")
    new = _chat("gui-2", "c2", tmp_path)
    told = L.earlier_notes_text(L.chat_ledger_id("c2", str(tmp_path)))
    assert "6061-T6" in told and first in told
    assert _texts(new) == [] and _texts(new, first) == ["6061-T6"]
    written = new.ledger_note("decision", {"id": "material", "text": "7075"}, run_id=first)
    assert written["run_id"] != first
    assert _texts(new, first) == ["6061-T6"] and _texts(new) == ["7075"]


def test_projects_do_not_see_each_other(tmp_path):
    (tmp_path / "a").mkdir(), (tmp_path / "b").mkdir()
    first = _note(_chat("gui-1", "c1", tmp_path / "a"), "6061-T6")
    assert L.earlier_notes_text(L.chat_ledger_id("c2", str(tmp_path / "b"))) == ""
    assert _texts(_chat("gui-2", "c2", tmp_path / "b"), first) == []
    assert L.earlier_notes_text(L.chat_ledger_id("c2")) == ""  # no project open


def _save(chats, chat, started):
    (chats / f"{chat}.json").write_text(json.dumps({"id": chat, "msgs": [
        {"u": True, "t": "hello", "ts": started}]}))


def test_a_deleted_chat_is_not_carried_over(tmp_path):
    chats = tmp_path / "Sessions"
    chats.mkdir()
    _save(chats, "c1", time.time() - 60)
    own, new = (L.chat_ledger_id(chat, str(tmp_path)) for chat in ("c1", "c2"))
    _note(_chat("gui-1", "c1", tmp_path), "6061-T6")
    assert "6061-T6" in L.earlier_notes_text(new, str(chats))
    (chats / "c1.json").unlink()
    assert L.earlier_notes_text(new, str(chats)) == ""
    # The id can be issued again: the chat that gets it starts empty.
    _save(chats, "c1", time.time() + 60)
    assert L.earlier_notes_text(new, str(chats)) == ""
    L.drop_deleted_chat(own, "c1", str(chats))
    assert _texts(_chat("gui-2", "c1", tmp_path)) == []
    assert L.earlier_notes_text(new) == ""


def test_a_chat_that_lost_its_runtime_is_told_its_own_notes(tmp_path):
    chats = tmp_path / "Sessions"
    chats.mkdir()
    _save(chats, "c1", time.time() - 60)
    own = _note(_chat("gui-1", "c1", tmp_path), "6061-T6")
    L.drop_deleted_chat(own, "c1", str(chats))
    assert "6061-T6" in L.earlier_notes_text(own, str(chats))
    assert _texts(_chat("gui-2", "c1", tmp_path)) == ["6061-T6"]


def test_a_mission_step_shares_its_chats_ledger(tmp_path, monkeypatch):
    from services.agent import omp_roles

    seen = {}
    monkeypatch.setattr(omp_roles, "_assemble_role_runtime",
                        lambda card, role, run_id, parent, options, *rest: seen.update(options) or 1 / 0)
    try:
        omp_roles.run_role_turn("size the shaft", "general_agent", session_id="c1",
                                run_id="dag-node-1", options={"project_dir": str(tmp_path)})
    except ZeroDivisionError:
        pass
    assert seen["ledger_id"] == L.chat_ledger_id("c1", str(tmp_path))
    assert seen["session_id"] != "c1"


def test_callers_without_a_chat_keep_a_ledger_per_run(tmp_path):
    assert L.chat_ledger_id("", str(tmp_path)) == L.chat_ledger_id("default") == ""
    assert _note(_chat("run-1", "default", tmp_path), "6061-T6") == "run-1"


def test_parallel_helpers_share_one_ledger(tmp_path):
    helpers = [_chat(f"helper-{i}", "c1", tmp_path) for i in range(6)]
    for helper in helpers:
        helper.ledger_get()  # each holds its own copy before anyone writes
    threads = [threading.Thread(target=lambda i=i, h=h: [
        _note(h, f"{i}.{n}", f"d{i}.{n}") for n in range(5)]) for i, h in enumerate(helpers)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert len(_texts(helpers[0])) == 30
    events = L.Ledger.load(L.chat_ledger_id("c1", str(tmp_path))).events
    assert [event["seq"] for event in events] == list(range(30))
