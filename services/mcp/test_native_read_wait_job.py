"""Native STEP+ inspection and background job waiting without an engine document."""
from __future__ import annotations

import json
import threading
import time
import zipfile
from pathlib import Path

import pytest
from mcp.server.fastmcp import FastMCP

from services.mcp import cad_common, cad_doc_tools


@pytest.fixture()
def tools():
    mcp = FastMCP("native-read-wait-test")
    cad_doc_tools.register_cad_doc_tools(mcp)
    return {name: mcp._tool_manager._tools[name].fn
            for name in ("read_native_file", "wait_job", "get_job", "add_features")}


@pytest.fixture()
def native_file(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(tmp_path))
    document = {
        "schema": "aicad.asm/1", "id": "asm-1", "name": "fixture",
        "units": {"system": "MMGS"},
        "features": [
            {"id": "f1", "type": "import", "name": "body", "suppressed": False,
             "params": {"embedded_brep": "x" * 2001, "exact": "y" * 2000},
             "refs": {"plane": "plane.top"}, "folder": "sources"},
            {"id": "f2", "type": "box", "name": "second", "suppressed": True,
             "params": {"length": 8}},
        ],
        "components": [
            {"id": "k1", "name": "fixed", "source": {"path": "fixed.step+"},
             "transform": [1] * 16, "fixed": True, "suppressed": False, "hidden": True},
            {"id": "k2", "name": "free", "source": {"path": "free.step+"},
             "transform": [0] * 16, "fixed": False, "suppressed": False},
        ],
        "mates": [{"id": "m1", "type": "distance", "align": "aligned",
                   "suppressed": False, "refs": [{"component": "k1"}],
                   "value": {"value": 5, "expr": None}}],
        "explode": [{"component": "k2", "distance": 5}],
        "material": {"key": "steel"}, "body_materials": {"b1": {"key": "alu"}},
        "appearances": {"b1": {"color": [1, 0, 0]}},
        "face_appearances": {"b1": [{"selector": "sid", "color": [0, 1, 0]}]},
        "meta": {"notes": ["z" * 2001]}, "equations": {"globals": []},
        "configurations": [{"name": "Default", "param_overrides": {}}],
        "active_configuration": "Default", "rollback_after": "f1",
        "studies": [{"id": "s1", "name": "analysis", "type": "fea",
                     "result": "s" * 2001}],
    }
    file = tmp_path / "assembly.step+"
    with zipfile.ZipFile(file, "w") as archive:
        archive.writestr("document.json", json.dumps(document))
    return file


def _read(tools, **kwargs):
    return json.loads(tools["read_native_file"](**kwargs))


def test_native_sections_filters_and_bounded_nested_strings(tools, native_file):
    result = _read(tools, path=native_file.name, feature_ids=["f1"],
                   component_ids=["k2"])
    assert result["ok"] is True
    assert result["path"] == str(native_file)
    assert (result["schema"], result["id"], result["name"], result["units"],
            result["kind"]) == ("aicad.asm/1", "asm-1", "fixture",
                                 {"system": "MMGS"}, "assembly")
    assert result["counts"] == {"features": 2, "components": 2, "mates": 1,
                                "bodies_with_material": 1, "appearances": 1}
    assert [feature["id"] for feature in result["features"]] == ["f1"]
    assert result["features"][0]["folder"] == "sources"
    assert result["features"][0]["refs"] == {"plane": "plane.top"}
    assert result["features"][0]["params"] == {
        "embedded_brep": "<2001 chars omitted>", "exact": "y" * 2000}
    assert [component["id"] for component in result["components"]] == ["k2"]
    assert result["mates"][0]["value"]["value"] == 5
    assert result["meta"]["notes"] == ["<2001 chars omitted>"]
    assert result["studies"] == [{"id": "s1", "name": "analysis", "kind": "fea"}]
    assert result["active_configuration"] == "Default"
    assert result["rollback_after"] == "f1"


def test_native_section_selection_omits_params(tools, native_file):
    result = _read(tools, path=str(native_file), sections=["features", "configurations"],
                   feature_ids=["f2"], include_params=False)
    assert set(result) == {"ok", "path", "schema", "id", "name", "units", "kind",
                           "counts", "features", "configurations", "active_configuration"}
    assert result["features"] == [{"id": "f2", "type": "box", "name": "second",
                                   "suppressed": True}]
    assert result["configurations"][0]["name"] == "Default"
    assert _read(tools, path=str(native_file), sections=[])["counts"]["features"] == 2


def test_native_part_document_kind_and_empty_sections(tools, native_file):
    part = native_file.with_name("part.step+")
    with zipfile.ZipFile(part, "w") as archive:
        archive.writestr("document.json", json.dumps({
            "schema": "aicad.part/1", "id": "part-1", "name": "body",
            "units": {"system": "IPS"}, "features": [],
        }))
    result = _read(tools, path=part.name, sections=["features", "components", "mates"])
    assert result["kind"] == "part"
    assert result["counts"] == {"features": 0, "components": 0, "mates": 0,
                                "bodies_with_material": 0, "appearances": 0}
    assert result["features"] == result["components"] == result["mates"] == []


def test_native_components_report_the_resolved_source_file(tools, native_file, tmp_path):
    """Live 2026-10-10 (six-axis arm): the agent copied relative `source` objects from a
    saved assembly into a new one and missed the files. A relative stored source is
    relative to the native file's folder; the reply gives that absolute file next to it."""
    folder = tmp_path / "assemblies"
    folder.mkdir()
    nested = folder / "nested.step+"
    absolute = str(tmp_path / "elsewhere" / "pin.step+")
    with zipfile.ZipFile(nested, "w") as archive:
        archive.writestr("document.json", json.dumps({
            "schema": "aicad.asm/1", "id": "asm-2", "name": "nested",
            "components": [
                {"id": "k1", "source": {"path": "parts/claw_base.step+"}},
                {"id": "k2", "source": {"path": "../shared/servo.step+"}},
                {"id": "k3", "source": {"path": absolute}},
                {"id": "k4", "source": {"embedded": "brep"}},
            ]}))
    result = _read(tools, path=str(nested), sections=["components"])
    rows = {row["id"]: row for row in result["components"]}
    # The stored source is unchanged; source_resolved sits beside it.
    assert rows["k1"]["source"] == {"path": "parts/claw_base.step+"}
    assert rows["k1"]["source_resolved"] == str(folder / "parts" / "claw_base.step+")
    assert rows["k2"]["source_resolved"] == str(tmp_path / "shared" / "servo.step+")
    assert rows["k3"]["source_resolved"] == absolute
    assert "source_resolved" not in rows["k4"]


def test_native_invalid_sections_and_corrupt_files(tools, native_file, tmp_path):
    result = _read(tools, path=str(native_file), sections=["not_a_section"])
    assert result["ok"] is False and result["code"] == "unknown_section"
    assert "not_a_section" in result["error"]
    assert {"features", "meta", "studies"} <= set(result["valid_sections"])
    # Live failure shape: two valid sections plus one near-miss — only the
    # near-miss is unknown, and the reply names the section it meant.
    mixed = _read(tools, path=str(native_file), sections=["components", "mates", "metadata"])
    assert mixed["ok"] is False and mixed["unknown_sections"] == ["metadata"]
    assert mixed["did_you_mean"] == {"metadata": "meta"}
    bad = tmp_path / "plain.step+"
    bad.write_text("not zip")
    assert _read(tools, path=str(bad))["code"] == "invalid_zip"
    missing = tmp_path / "missing.step+"
    invalid = tmp_path / "invalid.step+"
    for file, member, data in ((missing, "else.json", "{}"),
                               (invalid, "document.json", "{broken")):
        with zipfile.ZipFile(file, "w") as archive:
            archive.writestr(member, data)
    assert _read(tools, path=str(missing))["code"] == "missing_document"
    assert _read(tools, path=str(invalid))["code"] == "bad_document_json"


def test_native_refuses_paths_outside_project(tools, native_file, tmp_path, make_test_link):
    outside = tmp_path.parent / (tmp_path.name + "-outside.step+")
    result = _read(tools, path=str(outside))
    assert result["ok"] is False
    assert result["code"] == "outside_workspace_root"
    relative = _read(tools, path="../" + outside.name)
    assert relative["code"] == "outside_workspace_root"
    link = tmp_path / "link.step+"
    try:
        link.symlink_to(outside)
    except OSError as exc:  # a file symlink needs Developer Mode or elevation on Windows
        if getattr(exc, "winerror", None) != 1314:
            raise
    else:
        assert _read(tools, path=str(link))["code"] == "outside_workspace_root"
    # A linked directory leaves the project the same way and needs no privilege anywhere.
    elsewhere = tmp_path.parent / (tmp_path.name + "-elsewhere")
    elsewhere.mkdir()
    make_test_link(tmp_path / "linked", elsewhere)
    linked = _read(tools, path=str(tmp_path / "linked" / "part.step+"))
    assert linked["code"] == "outside_workspace_root"


@pytest.fixture()
def running_job():
    release = threading.Event()
    started = threading.Event()

    def run():
        started.set()
        release.wait(5)
        return {"answer": 42}

    jid = cad_common._start_job("test", run)
    assert started.wait(1)
    try:
        yield jid, release
    finally:
        release.set()


def test_wait_job_done_returns_same_snapshot_immediately(tools, running_job):
    jid, release = running_job
    release.set()
    deadline = time.monotonic() + 1
    while json.loads(tools["get_job"](job_id=jid))["status"] != "done":
        assert time.monotonic() < deadline
        time.sleep(0.01)
    result = json.loads(tools["wait_job"](job_id=jid, timeout_s=2, poll_s=0.5))
    snapshot = json.loads(tools["get_job"](job_id=jid))
    assert result.pop("waited_s") < 0.5
    assert result == snapshot
    assert result["status"] == "done" and result["result"] == {"answer": 42}


def test_wait_job_times_out_with_snapshot_and_hint(tools, running_job):
    jid, _ = running_job
    start = time.monotonic()
    result = json.loads(tools["wait_job"](job_id=jid, timeout_s=0.02, poll_s=0))
    assert time.monotonic() - start < 0.5
    assert result["status"] == "running" and result["still_running"] is True
    assert "wait_job" in result["hint"] and result["waited_s"] >= 0.02
    assert result["kind"] == "test"


def test_wait_job_cancel_interrupts_only_wait(tools, running_job):
    jid, release = running_job
    count = 0

    def cancel():
        nonlocal count
        count += 1
        return count >= 3

    result = json.loads(tools["wait_job"](job_id=jid, timeout_s=5,
                                           poll_s=30, cancel=cancel))
    assert count >= 3 and result["cancelled_wait"] is True
    assert result["status"] == "running" and result["waited_s"] < 1
    release.set()
    assert json.loads(tools["wait_job"](job_id=jid, timeout_s=2,
                                         poll_s=0.5))["status"] == "done"


def test_a_user_message_wakes_the_wait_but_never_the_job(tools, running_job):
    # c252: the user's message sat 2m41s behind a 900 s wait_job before they pressed Stop.
    jid, release = running_job
    arrived = threading.Event()
    threading.Timer(0.2, arrived.set).start()
    start = time.monotonic()
    result = json.loads(tools["wait_job"](
        job_id=jid, timeout_s=900, poll_s=30,
        wake=lambda: "user_message" if arrived.is_set() else None))
    assert time.monotonic() - start < 1.5
    assert result["woken_by"] == "user_message"
    assert result["status"] == "running" and result["still_running"] is True
    assert f"wait_job('{jid}')" in result["hint"]
    release.set()
    assert json.loads(tools["wait_job"](job_id=jid, timeout_s=2,
                                         poll_s=0.5))["status"] == "done"


def test_wait_job_reports_progress_without_repeating_itself(tools, running_job):
    jid, _ = running_job
    lines = []
    result = json.loads(tools["wait_job"](job_id=jid, timeout_s=1.2, poll_s=0.5,
                                          progress=lines.append))
    assert result["still_running"] is True
    assert lines == [{"progress_text": "Test"}]


@pytest.mark.parametrize("snapshot, line", [
    ({"kind": "fea_static", "elapsed_s": 540.0,
      "progress": {"phase": "mesh_background_probe", "elements": 104730}},
     "Strength study · 9 min so far · meshing, 104,730 elements"),
    ({"kind": "fea_static", "elapsed_s": 12.0, "progress": {"phase": "starting"}},
     "Strength study"),
    ({"kind": "fea_modal", "elapsed_s": 61.0, "progress": {"phase": "solve", "elements": None}},
     "Vibration study · 1 min so far · solving"),
    ({"kind": "fea_frequency_response", "progress": {"phase": "solve.complete", "elements": 9}},
     "Frequency response study · reading results"),
    ({"kind": "fea_contact", "progress": {"phase": "solve.contact", "elements": 133433,
                                          "stalled": True, "last_advance_s": 300.0}},
     "Contact study · solving, 133,433 elements · no progress for 5 min"),
    ({"kind": "add_features", "progress": {},
      "rebuild": [{"feature_index": 3, "feature_count": 41}]},
     "Part rebuild · feature 3 of 41"),
    ({"kind": None}, "Background job"),
])
def test_job_progress_line(snapshot, line):
    from services.mcp.cad_doc_tools import _job_progress_text
    assert _job_progress_text(snapshot) == line


def test_wait_job_unknown_id_does_not_wait(tools):
    start = time.monotonic()
    unknown = json.loads(tools["wait_job"](job_id="job-unknown", timeout_s=900))
    original = json.loads(tools["get_job"](job_id="job-unknown"))
    assert time.monotonic() - start < 0.5
    assert unknown.pop("waited_s") < 0.5
    assert unknown == original


def test_rejected_background_edit_reports_failure_without_mutating_document(tools):
    from services.agent.omp_events import map_rpc_frame
    from services.agent.omp_tools import host_tool_result

    cb = cad_common.cb
    doc = cb.call("doc_new", {"kind": "part", "name": "BackgroundAudit"})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("box", "Block", {"length": cb.dim(100), "width": cb.dim(100),
                                     "height": cb.dim(100)})]})
        before = cb.call("doc_tree", {"doc_id": doc})
        started = json.loads(tools["add_features"](
            doc_id=doc, background=True,
            ops=[cb.feat("cylinder", "BuriedBoss",
                         {"radius": cb.dim(5), "height": cb.dim(10)})]))
        assert started["ok"], started
        jid = started["job_id"]
        waited = json.loads(tools["wait_job"](jid, timeout_s=5, poll_s=0.5))
        polled = json.loads(tools["get_job"](jid))

        for result in (waited, polled):
            assert result["status"] == "done"
            assert result["ok"] is False
            assert result["result"]["rolled_back"] is True
            assert result["result"]["failed_features"][0]["id"] in result["error"]
            assert result["error"] == result["result"]["error"]
            assert result["result"]["ok"] is False
        assert cb.call("doc_tree", {"doc_id": doc}) == before

        events = map_rpc_frame({
            "type": "tool_execution_end", "toolCallId": "job-audit",
            "toolName": "wait_job", "result": host_tool_result(waited),
            "isError": False,
        }, {"run_id": "audit", "session_id": "audit"})
        card = next(payload for kind, payload in events if kind == "agent.tool_call")
        assert card["ok"] is False
        assert card["error_preview"] == waited["error"]
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_background_refusal_without_error_preserves_reason_and_details(tools):
    refusal = {"ok": False, "reason": "input_unavailable", "detail": {"field": "source"},
               "partial": {"checked": ["metadata"], "pending": ["contents"]}}
    jid = cad_common._start_job("read-audit", lambda: refusal)

    result = json.loads(tools["wait_job"](jid, timeout_s=5, poll_s=0.5))

    assert result["status"] == "done"
    assert result["ok"] is False
    assert result["error"] == result["reason"] == "input_unavailable"
    assert result["detail"] == {"field": "source"}
    assert result["result"] == refusal


def test_native_relocation_reply_keeps_direct_reference_diagnostics(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(tmp_path))
    source = tmp_path / "assembly.step+"
    destination = tmp_path / "archive" / "assembly.step+"
    source.write_text("source retained")
    plan = tmp_path / "plan.json"
    plan.write_text(json.dumps({"entries": [{"path": str(source), "destination": str(destination)}],
                                "path_map": {}}))
    refs = [{"json_pointer": f"/components/{i}/source/path", "required": True,
             "exists": i != 0, "destination_exists": False,
             "destination_resolved_path": str(tmp_path / f"missing-{i}.step")}
            for i in range(7)]
    refs.append({"json_pointer": "/features/0/params/source_path", "required": False,
                 "exists": False, "destination_exists": False,
                 "destination_resolved_path": str(tmp_path / "history.step")})
    result = {"ok": True, "action": "relocate", "failures": [],
              "files": [{"ok": True, "status": "written", "path": str(source),
                         "destination": str(destination), "dependency_rewrites": refs}],
              "direct_reference_availability": {"required_count": 7, "missing_count": 7,
                                                "unknown_count": 0,
                                                "scope": "direct_references_in_written_files"},
              "direct_reference_warning": "Required direct references are missing."}
    monkeypatch.setattr(cad_doc_tools.cb, "call", lambda method, params: result)
    mcp = FastMCP("native-relocation-test")
    cad_doc_tools.register_cad_doc_tools(mcp)
    relocate = mcp._tool_manager._tools["relocate_native_files"].fn
    reply = json.loads(relocate(str(plan)))
    assert reply["ok"] is True
    assert reply["succeeded_count"] == 1
    assert reply["failure_count"] == 0
    assert reply["direct_reference_availability"]["missing_count"] == 7
    assert len(reply["missing_direct_references_preview"]) == 5
    assert reply["missing_direct_references_omitted"] == 2
    assert reply["missing_direct_references_preview"][0]["source_exists"] is False
    assert reply["missing_direct_references_preview"][1]["source_exists"] is True
    assert reply["direct_reference_warning"]
    assert json.loads(Path(reply["output_path"]).read_text()) == result
    assert source.read_text() == "source retained"

    def fail_report(_path):
        raise OSError("report unavailable")

    monkeypatch.setattr(cad_doc_tools, "_native_report_path", fail_report)
    failed_report = json.loads(cad_doc_tools._native_file_reply(result, str(tmp_path / "report.json")))
    assert failed_report["ok"] is False
    assert failed_report["native_ok"] is True
    assert failed_report["succeeded_count"] == 1
    assert failed_report["direct_reference_availability"]["missing_count"] == 7
    assert len(failed_report["missing_direct_references_preview"]) == 5
    assert "report unavailable" in failed_report["report_error"]


def test_native_relocation_inline_reply_retains_warning():
    result = {"ok": True, "action": "relocate", "files": [], "failures": [],
              "direct_reference_availability": {"required_count": 2, "missing_count": 2,
                                                "unknown_count": 0,
                                                "scope": "direct_references_in_written_files"},
              "direct_reference_warning": "Required direct references are missing."}
    assert json.loads(cad_doc_tools._native_file_reply(result)) == result


def test_native_file_paths_fall_back_to_the_project_folder(monkeypatch, tmp_path):
    # The hand session's inspect_native_files refused every path (workspace_root_unavailable)
    # in a project set with set_project and no CHUDWARE_FS_ROOT, as ops_file did in #441.
    project = tmp_path / "project"
    (project / "cad").mkdir(parents=True)
    part = project / "cad" / "part.step+"
    part.write_text("{}", encoding="utf-8")
    monkeypatch.delenv("CHUDWARE_FS_ROOT", raising=False)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(project))
    resolved = Path(cad_doc_tools._native_file_path(str(part), "paths[0]", native=True))
    assert resolved == part.resolve()
    outside = tmp_path / "elsewhere.step+"
    outside.write_text("{}", encoding="utf-8")
    with pytest.raises(cad_doc_tools.cb.CoreError) as refused:
        cad_doc_tools._native_file_path(str(outside), "paths[0]", native=True)
    assert refused.value.code == "outside_workspace_root"
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR")
    with pytest.raises(cad_doc_tools.cb.CoreError) as unset:
        cad_doc_tools._native_file_path(str(part), "paths[0]", native=True)
    assert unset.value.code == "workspace_root_unavailable"
