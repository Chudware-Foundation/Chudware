"""Deliverable project-save tests (CHUDWARE_PROJECT_SAVE_DIR).

When the agent worker jails a run to a user's project folder it sets
CHUDWARE_PROJECT_SAVE_DIR; new_part and the successful add_features path then refresh the
doc's chosen native destination (or assign <dir>/<safe_stem>.step+ to a fresh document).
Unset configuration requires an established native path; persistence failures are reported
separately from applied edits. These run WITHOUT an engine: core_bridge.call is faked.

Run:  python3 -m pytest services/mcp/test_project_save.py -q -p no:randomly
"""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import json
import os
import sys
from pathlib import Path
from threading import Barrier

import pytest

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from services.mcp import cad_common as C  # noqa: E402
from services.agent.request_context import bind_roots  # noqa: E402
from services.mcp import cad_asm_tools as A  # noqa: E402
from services.mcp import cad_doc_tools as M  # noqa: E402

_DOC = "doc-cpp00000001"


class _FakeEngine:
    """Minimal core-RPC stand-in: docs are real .step+ files written to disk."""

    def __init__(self):
        self.names: dict = {}
        self.paths: dict = {}
        self.native_sources: dict = {}
        self.source_edited: dict = {}
        self.origins: dict = {}  # doc_id -> hostd origin_kind ("gui" = the user opened it)
        self.human_dirty: dict = {}
        self.saves: list = []
        self.exports: list = []
        self.components: dict = {}
        self.features: dict = {}  # doc_id -> feature_count, as the engine's doc_list says

    def call(self, method, params=None):
        p = params or {}
        if method == "doc_new":
            self.names[_DOC] = p.get("name") or "part"
            self.features[_DOC] = 0
            return {"doc_id": _DOC, "revision": 0}
        if method == "doc_list":
            return {"docs": [{"doc_id": d, "name": n, "revision": 1,
                              "path": self.paths.get(d),
                              "native_source_path": self.native_sources.get(d),
                              "native_source_edited": self.source_edited.get(d, False),
                              "origin_kind": self.origins.get(d, "mcp"),
                              "human_dirty": self.human_dirty.get(d, False),
                              "feature_count": self.features.get(d, 1),
                              "component_count": len(self.components.get(d, []))}
                             for d, n in self.names.items()]}
        if method == "doc_tree":
            path = self.paths.get(p["doc_id"])
            return {"tree": {"components": self.components.get(p["doc_id"], [])},
                    "component_source_base": str(Path(path).parent) if path else None}
        if method == "asm_world_bodies":
            return {"bodies": [{"name": "Block"}]}
        if method == "doc_save":
            path = p.get("path")
            self.saves.append(path)
            Path(path).write_text("STEP+ fake payload")
            if not p.get("preserve_path"):
                self.paths[p["doc_id"]] = path
            return {"path": path}
        if method == "export_file":
            path = p.get("path")
            self.exports.append(path)
            Path(path).write_text("flat export fake payload")
            return {"path": path, "bytes": Path(path).stat().st_size,
                    "solid_count": 1, "valid_solids": 1, "validated": True}
        if method == "doc_checkpoint":
            return {"checkpoint": "ck1"}
        if method == "doc_apply_ops":
            self.features[p["doc_id"]] = self.features.get(p["doc_id"], 0) + 1
            for op in p.get("ops", []):
                if op.get("op") == "asm_insert_component":
                    components = self.components.setdefault(p["doc_id"], [])
                    component = dict(op, id=f"k{len(components) + 1}")
                    components.append(component)
                    return {"id_map": {"$0": component["id"]}}
            return {"rebuild": {"feature_status": [{"id": "f1", "ok": True}]},
                    "tess": {"bodies": [{}]}, "revision": 1, "volume": 100.0,
                    "id_map": {}}
        if method == "doc_query":
            return {"matches": []}
        return {}


@pytest.fixture()
def engine(monkeypatch, tmp_path):
    fake = _FakeEngine()
    monkeypatch.setattr(C.cb, "call", fake.call)
    # Keep the crash-recovery autosave hermetic too (add_features still calls _autosave).
    monkeypatch.setenv("CHUDWARE_AUTOSAVE_DIR", str(tmp_path / "autosave"))
    monkeypatch.setenv("CHUDWARE_HANDOFF_DIR", str(tmp_path / "handoff"))
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "1")
    yield fake


def _new_part(name):
    return json.loads(_tool("new_part")(name=name))


def _add_box(name="Block"):
    return json.loads(_tool("add_features")(doc_id=_DOC, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": name,
                                          "params": {"length": 4, "width": 3,
                                                     "height": 2}}}]))


def _new_built_part(name):
    """new_part plus its first feature, the change that writes an empty part's file."""
    assert _new_part(name)["ok"] is True
    return _add_box()


_TOOL_CACHE: dict = {}


def _tool(name):
    """Grab the raw tool function registered on the FastMCP server (bypasses transport)."""
    if name not in _TOOL_CACHE:
        from services.agent.agent_turn import _bind_tool
        _TOOL_CACHE[name] = _bind_tool(name)
    return _TOOL_CACHE[name]


def test_unset_env_writes_nothing_and_payload_is_unchanged(engine, monkeypatch, tmp_path):
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    r = _new_part("widget")
    assert r["ok"] is True and r["doc_id"] == _DOC and r["name"] == "widget"
    assert "revision" in r
    assert "saved_path" not in r
    # No project folder is expected, not a failure: one short warning, no persist_error.
    assert r["persisted"] is False and "persist_error" not in r
    assert "save_part(path=" in r["warning"]
    assert engine.saves == []
    assert not list(tmp_path.glob("*.step+"))


def test_new_part_lands_in_project_dir_with_its_first_feature(engine, monkeypatch,
                                                              tmp_path):
    """new_part(fresh=True) with no ops after it left 0-feature r3_little_mc.step+ and
    r3_ring_mc.step+ in the project root: an empty part gets no file, its first feature
    writes it, and the replies say which happened."""
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    r = _new_part("widget")
    assert r["ok"] is True
    assert r["persisted"] is False and "saved_path" not in r and "persist_error" not in r
    assert "first feature" in r["persistence_note"]
    assert engine.saves == [] and not list(tmp_path.glob("*.step+"))
    assert C.save_touched_docs()["saved"] == []
    assert not list(tmp_path.glob("*.step+"))

    written = tmp_path / "widget.step+"
    added = _add_box()
    assert added["persisted"] is True and added["saved_path"] == str(written)
    assert written.is_file()



def test_bare_save_and_export_land_in_project_dir(engine, monkeypatch, tmp_path):
    """Replay defect: a pathless delivery must not disappear into chudware_mcp_ scratch."""
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    _new_part("project widget")
    engine.saves.clear()  # discard new_part's eager project-save call from this assertion

    saved = json.loads(_tool("save_part")(doc_id=_DOC))
    exported = json.loads(_tool("export_part")(fmt="step", doc_id=_DOC))

    assert saved["path"] == str(tmp_path / "project_widget.step+")
    assert exported["path"] == str(tmp_path / "project_widget.step")
    assert Path(saved["path"]).is_file() and Path(exported["path"]).is_file()
    assert engine.saves == [saved["path"]]
    assert engine.exports == [exported["path"]]
    assert not Path(saved["path"]).name.startswith("chudware_mcp_")
    assert not Path(exported["path"]).name.startswith("chudware_mcp_")


def test_bare_save_and_export_keep_temp_fallback_without_project(engine, monkeypatch):
    """External MCP clients have no project folder, so their historical temp default stays."""
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    _new_part("headless_widget")

    saved = json.loads(_tool("save_part")(doc_id=_DOC))
    exported = json.loads(_tool("export_part")(fmt="step", doc_id=_DOC))

    assert Path(saved["path"]).name.startswith("chudware_mcp_")
    assert Path(exported["path"]).name.startswith("chudware_mcp_")
    Path(saved["path"]).unlink()
    Path(exported["path"]).unlink()

def test_stem_sanitization_matches_host_rule(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    r = _new_built_part("my bracket v2 (final)!")
    assert r["ok"] is True
    assert (tmp_path / "my_bracket_v2_final.step+").is_file()
    assert r["saved_path"].endswith("my_bracket_v2_final.step+")


def test_add_features_refreshes_the_saved_file(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    _new_part("fixture_part")  # establishes the current doc for doc_id=None
    r = json.loads(_tool("add_features")(doc_id=None, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                          "params": {"length": 40, "width": 30,
                                                     "height": 20}}}]))
    assert r["ok"] is True, r
    assert r["saved_path"].endswith(".step+")
    assert Path(r["saved_path"]).is_file()
    assert Path(r["saved_path"]).parent == tmp_path
    # Payload contract otherwise intact.
    assert r["doc_id"] and "revision" in r and "features" in r


def test_add_features_saves_the_file_of_a_clean_user_opened_doc(engine, monkeypatch,
                                                                  tmp_path):
    """Agent edits to a user-opened document are persisted to its bound native file."""
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    _new_part("base")
    user_file = tmp_path / "parts" / "base.step+"
    user_file.parent.mkdir()
    user_file.write_text("user's saved design")
    engine.paths[_DOC] = str(user_file)
    engine.origins[_DOC] = "gui"
    engine.saves.clear()
    r = json.loads(_tool("add_features")(doc_id=_DOC, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                          "params": {"length": 40, "width": 30,
                                                     "height": 20}}}]))
    assert r["ok"] is True, r
    assert r["saved_path"] == str(user_file)
    assert engine.saves == [str(user_file)]
    assert user_file.read_text() == "STEP+ fake payload"


def test_add_features_does_not_save_human_dirty_work(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    _new_part("base")
    user_file = tmp_path / "base.step+"
    user_file.write_text("saved human design")
    engine.origins[_DOC] = "gui"
    engine.human_dirty[_DOC] = True
    engine.saves.clear()
    result = json.loads(_tool("add_features")(doc_id=_DOC, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                          "params": {"length": 40}}}]))
    assert result["ok"] is True
    assert result["persist_error"]["code"] == "human_dirty"
    assert engine.saves == []
    assert user_file.read_text() == "saved human design"


def test_add_features_unset_env_has_no_saved_path(engine, monkeypatch):
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    monkeypatch.setattr(C, "_NO_PROJECT_NOTED", set())
    _new_part("fixture_part")
    r = json.loads(_tool("add_features")(doc_id=None, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                          "params": {"length": 40}}}]))
    assert r["ok"] is True, r
    assert "saved_path" not in r
    # Issue #5: an expected outcome, explained once per document, not a per-reply error.
    assert r["persisted"] is False and "persist_error" not in r, r
    assert "crash recovery" in r["persistence_note"] and "save_part" in r["persistence_note"]
    again = json.loads(_tool("add_features")(doc_id=None, ops=[
        {"op": "add_feature", "feature": {"type": "box", "name": "Block2",
                                          "params": {"length": 40}}}]))
    assert again["persisted"] is False, again
    assert "persist_error" not in again and "persistence_note" not in again, again
    project_saves = [p for p in engine.saves if "autosave" not in p]
    assert project_saves == []


def test_unwritable_dir_reports_persist_error_without_undoing_creation(engine, monkeypatch, tmp_path):
    blocked = tmp_path / "not_a_dir"
    blocked.write_text("I am a file")  # mkdir(exist_ok=True) on a file -> failure path
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(blocked))
    r = _new_part("widget")
    assert r["ok"] is True and "persist_error" not in r  # empty: nothing to write yet
    r = _add_box()
    assert r["ok"] is True
    assert "saved_path" not in r
    assert r["persist_error"]["code"] == "save_failed"


def test_project_save_propagates_engine_failure_and_tool_reports_it(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))

    def boom(method, params=None):
        if method == "doc_save":
            raise RuntimeError("disk on fire")
        return engine.call(method, params)

    monkeypatch.setattr(C.cb, "call", boom)
    engine.names[_DOC] = "widget"
    with pytest.raises(RuntimeError, match="disk on fire"):
        C._project_save(_DOC, "widget")
    engine.names.clear()
    r = _new_built_part("widget")
    assert r["ok"] is True and "saved_path" not in r
    assert r["persist_error"]["message"] == "disk on fire"


def test_concurrent_first_saves_keep_one_path_and_do_not_block_other_docs(
        engine, monkeypatch, tmp_path):
    import threading

    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    other = "doc-cpp00000002"
    engine.names.update({_DOC: "widget", other: "other"})
    first_wrote = threading.Event()
    release_first = threading.Event()
    original = engine.call

    def blocked_save(method, params=None):
        p = params or {}
        if method == "doc_save" and p.get("doc_id") == _DOC and not first_wrote.is_set():
            Path(p["path"]).write_text("first save")
            first_wrote.set()
            assert release_first.wait(5)
        return original(method, params)

    monkeypatch.setattr(C.cb, "call", blocked_save)
    with ThreadPoolExecutor(max_workers=3) as pool:
        first = pool.submit(C._project_save, _DOC)
        assert first_wrote.wait(5)
        second = pool.submit(C._project_save, _DOC)
        independent = pool.submit(C._project_save, other)
        try:
            assert independent.result(timeout=5) == str(tmp_path / "other.step+")
        finally:
            release_first.set()
        assert first.result(timeout=5) == str(tmp_path / "widget.step+")
        assert second.result(timeout=5) == str(tmp_path / "widget.step+")
    assert not (tmp_path / "widget_2.step+").exists()


def test_stem_falls_back_to_doc_id(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    engine.names[_DOC] = "!!!..."
    assert C._project_save(_DOC) == str(tmp_path / f"{_DOC}.step+")
    assert (tmp_path / f"{_DOC}.step+").is_file()
    assert C._project_save_stem("a b-c_d", _DOC) == "a_b-c_d"


def test_project_save_preserves_chosen_destination_even_with_supplied_name(
        engine, monkeypatch, tmp_path):
    project = tmp_path / "project"
    destination = tmp_path / "teammate bundle" / "chosen.step+"
    destination.parent.mkdir()
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(project))
    engine.names[_DOC] = "assembly"
    engine.call("doc_save", {"doc_id": _DOC, "path": str(destination)})

    written = C._project_save(_DOC, "renamed assembly")

    assert written == str(destination)
    assert engine.paths[_DOC] == str(destination)
    assert not project.exists()


@pytest.mark.parametrize("origin", ["detached", "mcp", "hostd", "orphan", "handoff"])
def test_recovery_or_detached_doc_gets_project_deliverable(
        engine, monkeypatch, tmp_path, origin):
    from services import paths

    project = tmp_path / "project"
    data = tmp_path / "data"
    monkeypatch.setattr(paths, "data_roots", lambda: [data])
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(project))
    engine.names[_DOC] = "recovered"
    candidates = {
        "detached": None,
        "mcp": tmp_path / "autosave" / "session-doc.step+",
        "hostd": data / "hostd_autosave" / "instance" / "session" / "doc.step+",
        "orphan": data / "hostd_autosave" / "instance" / "orphaned" / "doc.step+",
        "handoff": tmp_path / "handoff" / "live-session-doc.step+",
    }
    prior = candidates[origin]
    if prior is not None:
        prior.parent.mkdir(parents=True, exist_ok=True)
        prior.write_text("recovery evidence")
        engine.paths[_DOC] = str(prior)

    written = C._project_save(_DOC, "recovered")

    assert written == str(project / "recovered.step+")
    assert engine.paths[_DOC] == written
    if prior is not None:
        assert prior.read_text() == "recovery evidence"


def test_recovery_directory_prefix_is_still_a_real_destination(
        engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path / "project"))
    destination = tmp_path / "autosave_deliverables" / "chosen.step+"
    destination.parent.mkdir()
    engine.names[_DOC] = "chosen"
    engine.call("doc_save", {"doc_id": _DOC, "path": str(destination)})

    assert C._project_save(_DOC) == str(destination)


@pytest.mark.parametrize("code", ["engine_connection_lost", "io_error"])
def test_metadata_failure_never_guesses_a_new_destination(
        engine, monkeypatch, tmp_path, code):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path / "project"))

    class MetadataFailure(RuntimeError):
        pass

    failure = MetadataFailure("document metadata unavailable")
    failure.code = code

    def unavailable(method, params=None):
        if method == "doc_list":
            raise failure
        return engine.call(method, params)

    monkeypatch.setattr(C.cb, "call", unavailable)
    with pytest.raises(MetadataFailure):
        C._project_save(_DOC, "supplied name")
    assert engine.saves == []


def test_bare_save_of_an_opened_file_saves_in_place(engine, monkeypatch, tmp_path):
    """Live 2026-09-24: a bare save_part of `CAD/Wheels/Wheel Hub ….step+` wrote a
    duplicate `Wheel_Hub_….step+` into the project root."""
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    home = tmp_path / "CAD" / "Wheels"
    home.mkdir(parents=True)
    opened = home / "Wheel Hub 2026-09-24.step+"
    opened.write_text("original")
    engine.names[_DOC] = "Wheel Hub 2026-09-24"
    engine.paths[_DOC] = str(opened)

    saved = json.loads(_tool("save_part")(doc_id=_DOC))

    assert saved["path"] == str(opened)
    assert sorted(p.name for p in tmp_path.glob("*.step+")) == []


@pytest.mark.parametrize("save_mode", ["automatic", "bare", "explicit"])
def test_study_only_native_import_needs_a_separate_or_explicit_destination(
        engine, monkeypatch, tmp_path, save_mode):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    source = tmp_path / "arm.step+"
    source.write_bytes(b"original source assembly")
    engine.names[_DOC] = "arm"
    engine.native_sources[_DOC] = str(source)

    if save_mode == "automatic":
        written = C._project_save(_DOC)
    else:
        result = json.loads(_tool("save_part")(
            doc_id=_DOC, **({"path": str(source)} if save_mode == "explicit" else {})))
        assert result["ok"] is True, result
        written = result["path"]

    if save_mode == "explicit":
        assert written == str(source)
        assert source.read_text() == "STEP+ fake payload"
    else:
        assert written == str(tmp_path / "arm_2.step+")
        assert source.read_bytes() == b"original source assembly"
        assert Path(written).read_text() == "STEP+ fake payload"


@pytest.mark.parametrize("save_mode", ["automatic", "bare"])
def test_authored_native_import_gets_new_deliverable(
        engine, monkeypatch, tmp_path, save_mode):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path / "project"))
    source = tmp_path / "arm.step+"
    source.write_text("original source assembly")
    engine.names[_DOC] = "arm"
    engine.native_sources[_DOC] = str(source)
    engine.source_edited[_DOC] = True

    if save_mode == "automatic":
        written = C._project_save(_DOC)
    else:
        saved = json.loads(_tool("save_part")(doc_id=_DOC))
        assert saved["ok"] is True, saved
        written = saved["path"]

    assert written == str(tmp_path / "project" / "arm.step+")
    assert source.read_text() == "original source assembly"
    assert Path(written).read_text() == "STEP+ fake payload"


def test_persist_study_keeps_the_native_reassigned_identity(monkeypatch):
    studies = [
        {"id": "study-1", "type": "fea_static", "name": "Static"},
        {"id": "study-1", "type": "motion", "name": "Motion: m75"},
    ]
    edits = []

    def call(method, params):
        if method == "sim_study_list":
            return {"studies": studies}
        assert method == "sim_study_edit"
        edits.append((params["study_id"], dict(params["study"])))
        studies[1] = {**params["study"], "id": "study-2"}
        return {"studies": studies, "study_id": "study-2"}

    monkeypatch.setattr(C.cb, "call", call)
    for stop in (80, 40):
        record = {"type": "motion", "name": "Motion: m75",
                  "motion": {"drivers": [{"mate_id": "m75", "start": 0, "stop": stop}]}}
        assert C._persist_study("doc-arm", record) == "study-2"
        assert record["id"] == "study-2"
    assert [edit[0] for edit in edits] == ["study-1", "study-2"]
    assert studies[0] == {"id": "study-1", "type": "fea_static", "name": "Static"}
    assert studies[1]["motion"]["drivers"][0]["stop"] == 40


def test_explicit_save_retires_only_the_copy_the_harness_placed(engine, monkeypatch,
                                                                  tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    r = _new_built_part("Brake Rotor Hat")
    harness_copy = Path(r["saved_path"])
    assert harness_copy.parent == tmp_path and harness_copy.is_file()
    destination = tmp_path / "CAD" / "Wheels" / "Brake Rotor Hat.step+"
    destination.parent.mkdir(parents=True)

    saved = json.loads(_tool("save_part")(doc_id=_DOC, path=str(destination)))

    assert saved["path"] == str(destination) and destination.is_file()
    assert not harness_copy.exists()
    assert saved["removed_stale_copy"] == str(harness_copy)

    # A later explicit save somewhere else must not touch a file the USER chose.
    elsewhere = tmp_path / "Brake Rotor Hat backup.step+"
    again = json.loads(_tool("save_part")(doc_id=_DOC, path=str(elsewhere)))
    assert destination.is_file() and elsewhere.is_file()
    assert "removed_stale_copy" not in again


def test_save_over_the_file_open_in_the_users_tab_is_refused(engine, tmp_path):
    """Live 2026-09-27: the agent rebuilt the arm in a NEW assembly and saved it over
    sixaxis_arm.step+, the file the user had open. The user's tab kept rev C (none of its
    revisions changed, so nothing reached the viewport) and saving that tab would have put
    rev C back over the agent's file. The agent must edit the open document instead."""
    opened = tmp_path / "sixaxis_arm.step+"
    opened.write_text("rev C")
    engine.names.update({"doc-user": "sixaxis_arm", "doc-agent": "sixaxis_arm_revD",
                         "doc-agent-copy": "sixaxis_arm"})
    engine.paths["doc-user"] = str(opened)
    engine.origins["doc-user"] = "gui"

    refused = json.loads(_tool("save_part")(doc_id="doc-agent", path=str(opened)))
    assert refused["ok"] is False
    assert refused["reason"] == "path_open_in_user_tab"
    assert refused["open_doc_id"] == "doc-user"
    assert "doc-user" in refused["content"]
    assert engine.saves == [] and opened.read_text() == "rev C"

    # The user's own document saves in place; another name is still the agent's to take.
    in_place = json.loads(_tool("save_part")(doc_id="doc-user", path=str(opened)))
    assert in_place["ok"] is True and in_place["path"] == str(opened)
    other = json.loads(_tool("save_part")(doc_id="doc-agent",
                                          path=str(tmp_path / "sixaxis_arm_revD.step+")))
    assert other["ok"] is True

    # An AGENT-opened doc at the path does not hold it (agent-owned lifecycle unchanged).
    engine.origins["doc-user"] = "mcp"
    engine.paths["doc-agent-copy"] = str(opened)
    replaced = json.loads(_tool("save_part")(doc_id="doc-agent", path=str(opened)))
    assert replaced["ok"] is True and replaced["path"] == str(opened)


@pytest.mark.parametrize("root_key", ["CHUDWARE_PROJECT_DIR", "CHUDWARE_FS_ROOT"])
def test_explicit_relative_save_uses_selected_nested_workspace_across_cwds(
        engine, monkeypatch, tmp_path, root_key):
    repository = tmp_path / "repository"
    repository.mkdir()
    (repository / ".git").mkdir()
    (repository / ".plm").mkdir()
    project = repository / "selected workspace"
    destination = project / "parts" / "redesign" / "base.step+"
    destination.parent.mkdir(parents=True)
    other_project = tmp_path / "other-project"
    other_project.mkdir()
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR", raising=False)
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(other_project))
    monkeypatch.setenv(root_key, str(project))
    engine.names[_DOC] = "base"

    for turn in ("initial-worker", "continuation-worker"):
        worker = tmp_path / turn
        worker.mkdir()
        monkeypatch.chdir(worker)
        saved = json.loads(_tool("save_part")(
            doc_id=_DOC, path="parts/redesign/base.step+"))
        assert saved["ok"] is True, saved
        assert saved["path"] == str(destination)
        assert destination.is_file()
        assert list(worker.iterdir()) == []
    assert engine.saves == [str(destination), str(destination)]
    assert not (repository / "parts").exists()
    assert list(other_project.iterdir()) == []


@pytest.mark.parametrize("path_kind", ["absolute", "tilde"])
def test_explicit_save_outside_workspace_needs_no_root(
        engine, monkeypatch, tmp_path, path_kind):
    home = tmp_path / "home"
    home.mkdir()
    worker = tmp_path / "worker"
    worker.mkdir()
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setenv("USERPROFILE", str(home))  # what ~ means on Windows
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR", raising=False)
    monkeypatch.delenv("CHUDWARE_FS_ROOT", raising=False)
    monkeypatch.chdir(worker)
    engine.names[_DOC] = "base"
    destination = home / "base.step+"
    path = str(destination) if path_kind == "absolute" else "~/base.step+"

    saved = json.loads(_tool("save_part")(doc_id=_DOC, path=path))

    assert saved["ok"] is True, saved
    assert saved["path"] == str(destination)
    assert destination.is_file()
    assert engine.saves == [str(destination)]
    assert list(worker.iterdir()) == []


@pytest.mark.parametrize("root_state", ["unset", "missing", "file"])
def test_relative_save_refuses_unavailable_authoritative_root(
        engine, monkeypatch, tmp_path, root_state):
    worker = tmp_path / "worker"
    worker.mkdir()
    monkeypatch.chdir(worker)
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR", raising=False)
    monkeypatch.delenv("CHUDWARE_FS_ROOT", raising=False)
    if root_state != "unset":
        configured = tmp_path / "unavailable-project"
        if root_state == "file":
            configured.write_text("not a directory")
        monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(configured))
        # An invalid authoritative root must not fall back to this valid root.
        monkeypatch.setenv("CHUDWARE_FS_ROOT", str(worker))
    engine.names[_DOC] = "base"

    refused = json.loads(_tool("save_part")(doc_id=_DOC, path="base.step+"))

    assert refused["ok"] is False, refused
    assert "ABSOLUTE" in refused["error"]
    assert engine.saves == []
    assert list(worker.iterdir()) == []
    assert not (tmp_path / "base.step+").exists()


@pytest.mark.parametrize("path_kind", ["relative_alias", "absolute_alias", "credential_file"])
def test_save_refuses_credential_destinations_after_symlink_resolution(
        engine, monkeypatch, tmp_path, path_kind, make_test_link):
    project = tmp_path / "project"
    project.mkdir()
    secrets = tmp_path / ".ssh"
    secrets.mkdir()
    alias = project / "ordinary-output"
    make_test_link(alias, secrets)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(project))
    engine.names[_DOC] = "base"
    paths = {
        "relative_alias": "ordinary-output/base.step+",
        "absolute_alias": str(alias / "base.step+"),
        "credential_file": str(project / ".netrc"),
    }

    refused = json.loads(_tool("save_part")(doc_id=_DOC, path=paths[path_kind]))

    assert refused["ok"] is False, refused
    assert "credential/key location" in refused["error"]
    assert engine.saves == []
    assert list(secrets.iterdir()) == []
    assert not (project / ".netrc").exists()


def test_sanitizer_canonicalizes_workspace_and_ordinary_output_symlinks(
        monkeypatch, tmp_path, make_test_link):
    project = tmp_path / "project"
    project.mkdir()
    root_alias = tmp_path / "workspace-link"
    make_test_link(root_alias, project)
    destination = tmp_path / "deliverables"
    destination.mkdir()
    make_test_link(project / "output", destination)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(root_alias))

    assert C.resolve_agent_path("base.step+", "path") == str(project / "base.step+")
    assert C._sanitize_output_path("output/base.step+") == str(destination / "base.step+")


def test_concurrent_workspace_component_inputs_and_outputs_are_isolated(
        engine, monkeypatch, tmp_path):
    repository = tmp_path / "repository"
    (repository / ".git").mkdir(parents=True)
    (repository / ".plm").mkdir()
    (repository / "parts").mkdir()
    decoy = repository / "parts" / "bracket.step+"
    decoy.write_text("cwd and marked ancestor decoy")
    projects = [repository / "selected workspace", tmp_path / "other workspace"]
    docs = ["doc-workspace-a", "doc-workspace-b"]
    for project, doc in zip(projects, docs):
        (project / "parts").mkdir(parents=True)
        (project / "parts" / "bracket.step+").write_text(doc)
        (project / "output").mkdir()
        (project / "assemblies" / "parts").mkdir(parents=True)
        (project / "assemblies" / "parts" / "bracket.step+").write_text("assembly decoy")
        engine.names[doc] = doc
        engine.paths[doc] = str(project / "assemblies" / "fixture.step+")
    monkeypatch.chdir(repository)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(repository))
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(repository))
    add_component = _tool("asm_add_component")
    save = _tool("save_part")
    barrier = Barrier(2)

    def turn(index):
        project, doc = projects[index], docs[index]
        with bind_roots(str(project)):
            barrier.wait(timeout=10)
            assert C.resolve_agent_path("parts/bracket.step+", "path") == str(
                project / "parts" / "bracket.step+")
            inserted = json.loads(add_component(doc_id=doc, path="parts/bracket.step+"))
            assert inserted["ok"] is True, inserted
            saved = json.loads(save(doc_id=doc, path="output/result.step+"))
            assert saved["ok"] is True, saved
            return saved["path"]

    with ThreadPoolExecutor(max_workers=2) as pool:
        destinations = list(pool.map(turn, range(2)))

    assert destinations == [str(project / "output" / "result.step+") for project in projects]
    for project, doc in zip(projects, docs):
        assert [component["source"]["path"] for component in engine.components[doc]] == [
            str(project / "parts" / "bracket.step+")]
        assert (project / "output" / "result.step+").is_file()
    assert not (repository / "output").exists()
    assert decoy.read_text() == "cwd and marked ancestor decoy"
    assert C.resolve_agent_path("parts/bracket.step+", "path") == str(decoy)


def test_component_input_miss_does_not_use_ancestor_cwd_or_assembly_decoys(
        engine, monkeypatch, tmp_path):
    repository = tmp_path / "repository"
    (repository / ".git").mkdir(parents=True)
    (repository / ".plm").mkdir()
    project = repository / "selected workspace"
    assembly_dir = project / "assemblies"
    ambient = tmp_path / "ambient"
    for base in (repository, assembly_dir, ambient):
        (base / "parts").mkdir(parents=True)
        (base / "parts" / "bracket.step+").write_text("wrong component")
    engine.names[_DOC] = "fixture"
    engine.paths[_DOC] = str(assembly_dir / "fixture.step+")
    monkeypatch.chdir(repository)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(ambient))
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(ambient))

    with bind_roots(str(project)):
        result = json.loads(_tool("asm_add_component")(
            doc_id=_DOC, path="parts/bracket.step+"))

    assert result["ok"] is False, result
    assert result["tried"] == [str(project / "parts" / "bracket.step+")]
    assert engine.components == {}


@pytest.mark.parametrize("root_state", ["unset", "missing", "file"])
def test_component_input_requires_valid_workspace_but_accepts_absolute_paths(
        engine, monkeypatch, tmp_path, root_state):
    from contextlib import nullcontext

    worker = tmp_path / "repository"
    worker.mkdir()
    source = worker / "bracket.step+"
    source.write_text("cwd and assembly decoy")
    engine.names[_DOC] = "fixture"
    engine.paths[_DOC] = str(worker / "fixture.step+")
    monkeypatch.chdir(worker)
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR", raising=False)
    monkeypatch.delenv("CHUDWARE_FS_ROOT", raising=False)
    context = nullcontext()
    if root_state != "unset":
        configured = tmp_path / "unavailable-project"
        if root_state == "file":
            configured.write_text("not a directory")
        # An invalid scoped root may not fall back to an existing ambient root.
        monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(worker))
        monkeypatch.setenv("CHUDWARE_FS_ROOT", str(worker))
        context = bind_roots(str(configured))

    with context:
        refused = json.loads(_tool("asm_add_component")(doc_id=_DOC, path=source.name))
        assert refused["ok"] is False, refused
        assert "ABSOLUTE" in refused["error"]
        if root_state == "unset":
            assert "set_project" in refused["error"] and "/home/you/" not in refused["error"]
        assert engine.components == {}
        inserted = json.loads(_tool("asm_add_component")(doc_id=_DOC, path=str(source)))

    assert inserted["ok"] is True, inserted
    assert engine.components[_DOC][0]["source"]["path"] == str(source)


def test_stored_component_sources_keep_assembly_relative_semantics(
        engine, tmp_path):
    assembly_dir = tmp_path / "saved project" / "assemblies"
    assembly_dir.mkdir(parents=True)
    engine.names[_DOC] = "fixture"
    engine.paths[_DOC] = str(assembly_dir / "fixture.step+")
    selected = tmp_path / "different selected workspace"
    selected.mkdir()

    with bind_roots(str(selected)):
        assert A._component_source_path("parts/bracket.step+", _DOC) == str(
            assembly_dir / "parts" / "bracket.step+")
        assert A._component_source_path("../parts/bracket.step+", _DOC) == str(
            assembly_dir.parent / "parts" / "bracket.step+")
        absolute = str(tmp_path / "external.step+")
        assert A._component_source_path(absolute, _DOC) == absolute


def test_bound_native_file_wins_without_project_dir(engine, monkeypatch, tmp_path):
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    destination = tmp_path / "user.step+"
    destination.write_text("original")
    engine.names[_DOC] = "user"
    engine.paths[_DOC] = str(destination)
    result = json.loads(_tool("save_part")(doc_id=_DOC))
    assert result["ok"]
    assert result["path"] == str(destination)
    assert engine.saves == [str(destination)]


def test_bound_path_refusal_is_reported_even_if_file_exists(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    destination = tmp_path / "bound.step+"
    destination.write_text("other document")
    engine.names[_DOC] = "part"
    engine.paths[_DOC] = str(destination)
    original_call = engine.call

    def refuse(method, params=None):
        if method == "doc_save":
            return {"ok": False, "code": "path_bound_to_other_doc",
                    "other_doc_id": "other"}
        return original_call(method, params)

    monkeypatch.setattr(C.cb, "call", refuse)
    out = {"ok": True}
    C.persist_result(_DOC, out)
    assert out["persist_error"]["code"] == "path_bound_to_other_doc"
    assert out["persist_error"]["detail"]["other_doc_id"] == "other"
    assert "saved_path" not in out
    assert destination.read_text() == "other document"


def test_save_part_names_the_document_holding_its_path(engine, monkeypatch, tmp_path):
    """Issue #2: the refusal named only a code; it now names the holder and how to free it."""
    engine.names[_DOC] = "part"
    engine.names["doc-other"] = "ring_mc"
    original_call = engine.call

    def refuse(method, params=None):
        if method == "doc_save":
            raise C.cb.CoreError("bound", code="path_bound_to_other_doc",
                                 detail={"other_doc_id": "doc-other"})
        return original_call(method, params)

    monkeypatch.setattr(C.cb, "call", refuse)
    out = json.loads(_tool("save_part")(doc_id=_DOC, path=str(tmp_path / "ring.step+")))
    assert out["ok"] is False and out["code"] == "path_bound_to_other_doc", out
    assert out["other_doc_id"] == "doc-other" and out["other_doc_name"] == "ring_mc"
    assert "doc-other" in out["error"] and "close_part(doc_id='doc-other'" in out["hint"]


@pytest.mark.parametrize("discard", [False, True])
def test_close_that_leaves_the_document_open_is_not_ok(engine, monkeypatch, discard):
    """Issue #2: a detach that left the document open replied ok:true. It now says
    document_still_open and who holds it, so an agent does not reuse its name or path."""
    engine.names[_DOC] = "part"
    original_call = engine.call

    def held(method, params=None):
        if method in ("doc_close", "doc_discard"):
            return {"detached": True, "discarded": False,
                    "note": "document remains open for another client"}
        result = original_call(method, params)
        if method == "doc_list":
            result["docs"][0].update(revision=1, saved_revision=1, dirty=False,
                                     other_writer=True)
        return result

    monkeypatch.setattr(C.cb, "call", held)
    monkeypatch.setattr(C.cb, "active_daemon_mode", lambda: True)
    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=discard))
    assert closed["ok"] is False and closed["code"] == "document_still_open", closed
    assert closed["closed"] is False and closed["detached"] is True
    assert closed["held_by"] == ["other_writer"]
    assert "fresh=True" in closed["hint"]
    listed = json.loads(_tool("list_parts")())
    assert listed["docs"][0]["held_by"] == ["other_writer"]


def test_close_accepts_hostd_confirmed_automatic_save(engine, monkeypatch, tmp_path):
    destination = tmp_path / "part.step+"
    destination.write_text("saved")
    engine.names[_DOC] = "part"
    engine.paths[_DOC] = str(destination)
    original_call = engine.call

    def saved_engine(method, params=None):
        result = original_call(method, params)
        if method == "doc_list":
            result["docs"][0].update(revision=4, saved_revision=4, dirty=False,
                                     human_dirty=False)
        return result

    monkeypatch.setattr(C.cb, "call", saved_engine)
    closed = json.loads(_tool("close_part")(doc_id=_DOC))
    assert closed["ok"] is True
    assert engine.saves == []


def test_flat_export_does_not_mark_editable_document_saved(engine, monkeypatch, tmp_path):
    engine.names[_DOC] = "part"
    original_call = engine.call

    def dirty_engine(method, params=None):
        result = original_call(method, params)
        if method == "doc_list":
            result["docs"][0].update(revision=4, saved_revision=0, dirty=True,
                                     human_dirty=False)
        return result

    monkeypatch.setattr(C.cb, "call", dirty_engine)
    monkeypatch.setattr(C, "_project_save",
                        lambda *args: (_ for _ in ()).throw(OSError("disk full")))
    exported = json.loads(_tool("export_part")(fmt="step", doc_id=_DOC,
                                                path=str(tmp_path / "flat.step")))
    assert exported["ok"]
    closed = json.loads(_tool("close_part")(doc_id=_DOC))
    assert closed["ok"] is False
    assert closed["code"] == "unsaved_changes"
    assert closed["persist_error"]["message"] == "disk full"


def test_scratch_copy_never_lands_in_the_workspace(engine, monkeypatch, tmp_path):
    """Live 2026-12-17 (web demo): detached copies made to try FEA variants each left a
    stray .step+ in /work, and close_part would not let them go."""
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    _new_part("variant")  # stands in for import_part(copy=True): open, no file behind it
    C.mark_scratch_doc(_DOC)
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    try:
        engine.saves.clear()
        r = json.loads(_tool("add_features")(doc_id=_DOC, ops=[
            {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                              "params": {"length": 40, "width": 30,
                                                         "height": 20}}}]))
        assert r["ok"] is True, r
        assert r["persisted"] is False and r["scratch"] is True and "persist_error" not in r
        assert engine.saves == [] and not list(tmp_path.glob("*.step+"))
        flushed = C.save_touched_docs()
        assert engine.saves == []
        assert not flushed["errors"] and not flushed["saved"], flushed
        # Kept on purpose: an explicit save binds a path, and later edits refresh it.
        kept = tmp_path / "keep" / "variant.step+"
        kept.parent.mkdir()
        engine.paths[_DOC] = str(kept)
        r = json.loads(_tool("add_features")(doc_id=_DOC, ops=[
            {"op": "add_feature", "feature": {"type": "box", "name": "Block2",
                                              "params": {"length": 4, "width": 3,
                                                         "height": 2}}}]))
        assert r["persisted"] is True and r["saved_path"] == str(kept)
    finally:
        C.forget_scratch_doc(_DOC)


@pytest.fixture()
def scratch_dir(monkeypatch, tmp_path):
    from services import paths
    directory = tmp_path / "appdata" / "scratch"
    monkeypatch.setattr(paths, "scratch_workspace", lambda: directory)
    yield directory
    C.forget_scratch_doc(_DOC)


@pytest.mark.parametrize("batch", [False, True])
def test_trial_part_stays_out_of_the_project(engine, monkeypatch, tmp_path, scratch_dir, batch):
    """Live 2026-12-23: new_part(name="SCRATCH_s1", fresh=True) was the only way to make a
    trial part, and ten of them were left in the root of the user's repository."""
    project = tmp_path / "project"
    project.mkdir()
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(project))
    if batch:
        made = json.loads(_tool("add_features")(ops=[
            {"op": "new_part", "name": "s1", "scratch": True},
            {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                              "params": {"length": 4, "width": 3,
                                                         "height": 2}}}]))
    else:
        r = json.loads(_tool("new_part")(name="s1", scratch=True))
        assert r["scratch"] is True and r["scratch_dir"] == str(scratch_dir), r
        assert r["persisted"] is False and not list(scratch_dir.iterdir())
        made = _add_box()
    minted = scratch_dir / "s1.step+"
    assert made["persisted"] is True and made["scratch"] is True, made
    assert made["saved_path"] == str(minted) and minted.is_file()

    exported = json.loads(_tool("export_part")(fmt="step", doc_id=_DOC))
    assert Path(exported["path"]).parent == scratch_dir
    monkeypatch.setattr(C, "_needs_project_save", lambda entry: True)
    C.note_touched_doc(_DOC)
    flushed = C.save_touched_docs()
    assert not flushed["saved"] and not flushed["errors"], flushed
    assert not list(project.iterdir())

    closed = json.loads(_tool("close_part")(doc_id=_DOC))
    assert closed["discarded"] is True and closed["removed_files"] == [str(minted)], closed
    assert not C.is_scratch_doc(_DOC)


def test_trial_part_never_resumes_an_open_part(engine, monkeypatch, tmp_path, scratch_dir):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    asked = []
    original_call = engine.call

    def record(method, params=None):
        if method == "doc_new":
            asked.append(params)
        return original_call(method, params)

    monkeypatch.setattr(C.cb, "call", record)
    _tool("new_part")(name="bracket", scratch=True)
    _tool("new_assembly")(name="fit", scratch=True)
    assert C.is_scratch_doc(_DOC)
    _tool("add_features")(ops=[{"op": "new_part", "name": "bracket", "scratch": True}])
    assert [p["resume_if_open"] for p in asked] == [False, False, False]


def test_saving_a_trial_part_into_the_project_keeps_it(engine, monkeypatch, tmp_path,
                                                       scratch_dir):
    project = tmp_path / "project"
    project.mkdir()
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(project))
    _tool("new_part")(name="s1", scratch=True)
    minted = Path(_add_box()["saved_path"])
    # A save without a path keeps it a trial, with a file an assembly can place.
    assert json.loads(_tool("save_part")(doc_id=_DOC))["path"] == str(minted)
    assert C.is_scratch_doc(_DOC)

    kept = project / "bracket.step+"
    saved = json.loads(_tool("save_part")(doc_id=_DOC, path=str(kept)))
    assert saved["ok"] is True and not C.is_scratch_doc(_DOC)
    assert _add_box("Block2")["saved_path"] == str(kept)
    closed = json.loads(_tool("close_part")(doc_id=_DOC))
    assert closed["ok"] is True and "discarded" not in closed and kept.is_file()


def test_trial_part_saved_by_the_app_is_an_ordinary_part(engine, monkeypatch, tmp_path,
                                                         scratch_dir):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    _tool("new_part")(name="s1", scratch=True)
    _add_box()
    engine.paths[_DOC] = str(tmp_path / "from_app.step+")
    r = _add_box("Block2")
    assert r["saved_path"] == str(tmp_path / "from_app.step+") and "scratch" not in r
    assert not C.is_scratch_doc(_DOC)


@pytest.mark.parametrize("maker", ["new_part", "new_assembly", "add_features"])
def test_a_reissued_id_is_not_a_trial_any_more(engine, monkeypatch, tmp_path, scratch_dir,
                                               maker):
    C.mark_scratch_doc(_DOC, autosave=True)
    if maker == "add_features":
        _tool(maker)(ops=[{"op": "new_part", "name": "bracket"}])
    else:
        _tool(maker)(name="bracket")
    assert not C.is_scratch_doc(_DOC)


def test_scratch_workspace_drops_only_old_files(scratch_dir):
    scratch_dir.mkdir(parents=True)
    old, new, folder = (scratch_dir / n for n in ("old.step+", "new.step+", "folder"))
    old.write_text("x")
    new.write_text("x")
    folder.mkdir()
    for path in (old, folder):
        os.utime(path, (1, 1))
    C.mark_scratch_doc(_DOC, autosave=True)
    assert sorted(p.name for p in scratch_dir.iterdir()) == ["folder", "new.step+"]


@pytest.mark.parametrize("name,hinted", [("SCRATCH_eye_fea", True), ("tmp_probe", True),
                                         ("scratcher_handle", False), ("bracket", False)])
def test_a_part_named_like_a_trial_is_pointed_to_scratch(engine, monkeypatch, tmp_path,
                                                         name, hinted):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    assert ("scratch=True" in _new_part(name).get("note", "")) is hinted


def test_discard_removes_the_file_new_part_auto_saved(engine, monkeypatch, tmp_path):
    """r3_index_pp.step+ / repro_x.step+: a scratch part closed with discard=True left the
    file new_part minted for it in the user's project folder."""
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    keep = tmp_path / "repro_x.step+"
    keep.write_text("the user's own file")
    minted = Path(_new_built_part("repro_x")["saved_path"])
    assert minted == tmp_path / "repro_x_2.step+" and minted.is_file()
    assert _add_box("Block2")["saved_path"] == str(minted)

    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert closed["ok"] is True and closed["closed"] is True, closed
    assert closed["removed_files"] == [str(minted)]
    assert not minted.exists()
    assert keep.read_text() == "the user's own file"
    assert [p.name for p in tmp_path.glob("*.step+")] == ["repro_x.step+"]


@pytest.mark.parametrize("saver", ["save_part_path", "save_part_bare", "export_native",
                                   "app_save"])
def test_discard_keeps_a_file_that_was_saved_on_purpose(engine, monkeypatch, tmp_path,
                                                        saver):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    minted = Path(_new_built_part("kept")["saved_path"])
    if saver == "save_part_path":
        assert json.loads(_tool("save_part")(path=str(minted), doc_id=_DOC))["ok"]
    elif saver == "save_part_bare":
        assert json.loads(_tool("save_part")(doc_id=_DOC))["path"] == str(minted)
    elif saver == "export_native":
        assert json.loads(_tool("export_part")(fmt="step+", doc_id=_DOC,
                                               path=str(minted)))["ok"]
    else:
        minted.write_text("saved from the app, outside this process")
    _add_box("Block2")  # a later automatic save must not win the file back

    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert closed["ok"] is True and "removed_files" not in closed, closed
    assert minted.is_file()


def test_discard_keeps_a_file_that_existed_before_the_first_save(engine, monkeypatch,
                                                                 tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    existing = tmp_path / "raced.step+"
    existing.write_text("appeared before new_part saved")
    monkeypatch.setattr(C, "_new_project_deliverable_path", lambda *a, **k: str(existing))
    assert _new_built_part("raced")["saved_path"] == str(existing)

    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert closed["ok"] is True and "removed_files" not in closed, closed
    assert existing.is_file()


def test_detached_discard_and_plain_close_keep_the_file(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    minted = Path(_new_built_part("held")["saved_path"])
    original_call = engine.call

    def held(method, params=None):
        if method in ("doc_close", "doc_discard"):
            return {"detached": True, "discarded": False, "note": "still open"}
        return original_call(method, params)

    monkeypatch.setattr(C.cb, "call", held)
    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert closed["code"] == "document_still_open" and "removed_files" not in closed
    assert minted.is_file()

    monkeypatch.setattr(C.cb, "call", original_call)
    minted = Path(_new_built_part("plain")["saved_path"])
    closed = json.loads(_tool("close_part")(doc_id=_DOC))
    assert closed["ok"] is True and "removed_files" not in closed, closed
    assert minted.is_file()
    # A later discard of a re-used doc id never reaches the old file.
    _new_built_part("other")
    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert minted.is_file()


def test_discard_removes_the_file_of_a_batch_minted_part(engine, monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_PROJECT_SAVE_DIR", str(tmp_path))
    r = json.loads(_tool("add_features")(ops=[
        {"op": "new_part", "name": "r3_ring_mc", "fresh": True},
        {"op": "add_feature", "feature": {"type": "box", "name": "Block",
                                          "params": {"length": 4, "width": 3,
                                                     "height": 2}}}]))
    minted = Path(r["saved_path"])
    assert minted == tmp_path / "r3_ring_mc.step+" and minted.is_file(), r

    closed = json.loads(_tool("close_part")(doc_id=_DOC, discard=True))
    assert closed["removed_files"] == [str(minted)] and not minted.exists()
