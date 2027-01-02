"""Regressions for assembly motion input, source leases and study persistence."""
import json

import pytest

from services.mcp import cad_asm_tools as asm
from services.mcp import core_bridge as cb


@pytest.mark.parametrize("at,axis,angle", [
    (None, None, 20), (None, [0, 0, 1], 0), (None, [0, 0, 0], 45),
])
def test_component_pose_rejects_ineffective_or_invalid_rotation(at, axis, angle):
    with pytest.raises(ValueError):
        asm._component_pose(at, axis, angle)


def test_mate_types_and_required_parameters():
    for kind, value, count in [("gear", {"ratio": 2}, 2),
                                ("screw", {"pitch": 1.5}, 2),
                                ("width", None, 3), ("symmetric", None, 3),
                                ("angle_limit", {"min": 0, "max": 90}, 2)]:
        assert asm._check_mate_request(kind, value, count) == kind
    for kind, value, count in [("not_a_mate", None, 2), ("gear", None, 2),
                                ("width", None, 2), ("screw", {}, 2)]:
        with pytest.raises(ValueError):
            asm._check_mate_request(kind, value, count)


def test_missing_solve_verdict_is_not_converged():
    report = asm._solve_report({})
    assert report["converged"] is False
    assert report["reason"] == "solve_verdict_missing"


def test_component_rebuild_failure_is_not_reported_as_non_convergence():
    # Quadcopter demo: one prop failed to rebuild; the solve met its tolerance but the
    # reply said "did not converge".
    report = asm._solve_report({
        "converged": True, "complete": False, "max_residual": 6.9e-13, "tolerance": 1e-9,
        "worst_mate": "m1",
        "components": [{"id": "k1", "ok": True},
                       {"id": "k22", "ok": False, "error": "feature 'f13' failed to rebuild"}],
        "mates": [{"id": "m1", "type": "concentric", "status": "ok", "residual": 6.9e-13},
                  {"id": "m7", "type": "coincident", "status": "unresolved",
                   "on_failed_component": True, "residual": 0.0,
                   "reason": "refs[1] component 'k22' is not in the solve"}]})
    assert report["converged"] is True and report["complete"] is False
    assert report["reason"] == "component_rebuild_failed"
    assert "did not converge" not in report["message"]
    assert "k22" in report["message"] and "converged" in report["message"]
    assert report["source_problems"] == [
        {"component": "k22", "error": "feature 'f13' failed to rebuild"}]


def test_mate_unresolved_on_intact_geometry_still_blocks_convergence():
    report = asm._solve_report({
        "converged": False, "complete": False, "max_residual": 0.0, "tolerance": 1e-9,
        "components": [{"id": "k1", "ok": True}],
        "mates": [{"id": "m1", "type": "coincident", "status": "unresolved",
                   "residual": 0.0, "reason": "refs[0] face 'F1' did not resolve"}]})
    assert report["converged"] is False and report["reason"] == "mate_unresolved"
    assert report["message"].startswith("mate 'm1' is unresolved")


def test_internal_source_open_is_closed_even_on_failure(monkeypatch, tmp_path):
    path = str(tmp_path / "part.step+")
    events = []

    def call(method, args):
        events.append((method, dict(args)))
        if method == "doc_list":
            return {"docs": []}
        if method == "doc_open":
            return {"doc_id": "private"}
        if method == "doc_close":
            return {"ok": True}
        raise AssertionError(method)

    monkeypatch.setattr(asm.cb, "call", call)
    with pytest.raises(RuntimeError):
        with asm.open_component_part(path) as doc:
            assert doc == "private"
            raise RuntimeError("failure during source use")
    assert events[1] == ("doc_open", {"path": path, "internal": True, "detach_path": True})
    assert events[2] == ("doc_close", {"doc_id": "private"})


@pytest.mark.parametrize("close", ["doc_close", "doc_discard"])
def test_mate_readers_reused_until_their_assembly_closes(tmp_path, monkeypatch, close):
    paths = [tmp_path / f"part{i}.step+" for i in range(2)]
    for path in paths:
        path.touch()
    opened, closed = [], []

    def dispatch(method, args):
        if method == "doc_list":
            return {"docs": []}
        if method == "doc_tree":
            return {"tree": {"schema": "aicad.part/1"}}
        if method == "doc_open":
            assert args["internal"] and args["detach_path"]
            reader = f"reader-{len(opened)}"
            opened.append(reader)
            return {"doc_id": reader}
        if method in ("doc_close", "doc_discard"):
            closed.append(args["doc_id"])
            return {"ok": True}
        raise AssertionError(method)

    monkeypatch.setattr(cb, "_dispatch_call", dispatch)
    monkeypatch.setattr(cb, "active_daemon_mode", lambda: False)
    with asm._asm_component_doc(str(paths[0]), "assembly-a") as first:
        assert first == "reader-0"
    with asm._asm_component_doc(str(paths[0]), "assembly-a") as again:
        assert again == first
    with asm._asm_component_doc(str(paths[1]), "assembly-b") as other:
        assert other != first
    assert len(opened) == 2 and not closed
    # The same assembly id in a different engine must never close this engine's reader.
    with monkeypatch.context() as other_engine:
        other_engine.setattr(cb, "_engine_start_id", lambda: "other-engine")
        cb.call(close, {"doc_id": "assembly-a"})
        assert closed == ["assembly-a"]
    closed.clear()
    cb.call(close, {"doc_id": "assembly-a"})
    assert closed == ["assembly-a", first]
    with asm._asm_component_doc(str(paths[1]), "assembly-b") as still_open:
        assert still_open == other
    cb.call("doc_close", {"doc_id": "assembly-b"})
    assert closed == ["assembly-a", first, "assembly-b", other]


def test_mate_readers_close_after_quiet_minutes_and_open_again(tmp_path, monkeypatch):
    from services.mcp import idle_memory

    path = tmp_path / "part.step+"
    path.touch()
    opened, closed = [], []

    def dispatch(method, args):
        if method == "doc_open":
            opened.append(f"reader-{len(opened)}")
            return {"doc_id": opened[-1]}
        if method == "doc_close":
            closed.append(args["doc_id"])
        return {"docs": [], "tree": {"schema": "aicad.part/1"}}

    monkeypatch.setattr(cb, "_dispatch_call", dispatch)
    monkeypatch.setattr(cb, "active_daemon_mode", lambda: False)
    # An engine of its own: an earlier test may have left readers open in the real one.
    monkeypatch.setattr(cb, "_engine_start_id", lambda: "this test")
    for reader in ("reader-0", "reader-1"):
        for _ in range(2):
            with asm._asm_component_doc(str(path), "assembly") as doc:
                assert doc == reader
        idle_memory.drop_geometry()
    assert closed == ["reader-0", "reader-1"]


@pytest.mark.parametrize("assembly", [None, "assembly"])
def test_mate_source_prefers_open_unsaved_document(monkeypatch, tmp_path, assembly):
    monkeypatch.setattr(asm, "component_source_base", lambda doc: None)
    path = str(tmp_path / "part.step+")
    monkeypatch.setattr(asm, "_open_docs_by_path", lambda: {
        path: {"doc_id": "live", "path": path, "dirty": True}})
    monkeypatch.setattr(asm.cb, "call", lambda *args: pytest.fail("unexpected source open"))
    with asm._asm_component_doc(path, assembly) as doc:
        assert doc == "live"


def test_motion_conflicting_drivers_and_duration_are_refused(monkeypatch):
    monkeypatch.setattr(asm, "_doc", lambda doc: doc)
    monkeypatch.setattr(asm, "_asm_mates", lambda doc: [
        {"id": "m1", "type": "distance", "value": {"value": 0}}])
    with pytest.raises(ValueError):
        asm.run_motion_sweep("d", mate_id="m1", stop=1,
                             drivers=[{"mate_id": "m1", "start": 0, "stop": 1}])
    with pytest.raises(ValueError):
        asm.run_motion_sweep("d", mate_id="m1", start=0, stop=1, steps=3,
                             dynamics={"duration_s": 0})


def test_motion_output_limit_reports_completed_sweep_and_persisted_study():
    result = asm._shape_motion_output({
        "ok": True, "doc_id": "d", "trajectory": [],
        "motion_study": {"study_id": "s1"},
        "oversized": "x" * (asm._MOTION_MAX_REPLY_CHARS + 1),
    }, "full")
    assert result["ok"] is False and result["reason"] == "motion_output_limit"
    assert result["sweep_completed"] is True
    assert result["motion_study"]["study_id"] == "s1"


def test_a_full_reply_that_is_too_long_becomes_a_digest():
    pose = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    frames = [{"i": i, "converged": True, "note": "x" * (asm._MOTION_MAX_REPLY_CHARS // 4),
               "bodies": [{"component": "k1", "name": "arm", "transform": pose}]} for i in range(5)]
    result = asm._shape_motion_output({"ok": True, "doc_id": "d", "trajectory": frames}, "full")
    assert result["ok"] is True and result["trajectory_mode"] == "digest"
    assert "over" in result["trajectory_digest"]["reason"]
    assert len(result["trajectory_digest"]["frame_rows"]) == 5


def test_motion_study_loop_and_persistence_failure_are_reported(monkeypatch):
    monkeypatch.setattr(asm, "_doc", lambda doc: doc)
    monkeypatch.setattr(asm, "_asm_mates", lambda doc: [
        {"id": "m1", "type": "distance", "value": {"value": 0}}])
    monkeypatch.setattr(asm.cb, "call", lambda method, args: {
        "ok": True, "trajectory": [{"i": 0, "bodies": []}, {"i": 1, "bodies": []}]})
    records = []
    monkeypatch.setattr(asm, "_persist_study", lambda doc, record, **kw: records.append(record) or "s1")
    out = asm.run_motion_sweep("d", mate_id="m1", start=0, stop=1, steps=2,
                               persist_study=True, loop=False)
    assert out["motion_study"]["study_id"] == "s1"
    assert records[0]["motion"]["loop"] is False
    asm.run_motion_sweep("d", mate_id="m1", start=0, stop=1, steps=2,
                         persist_study=False)
    assert len(records) == 1
    direct = json.loads(asm.simulate_motion(doc_id="d", mate_id="m1", start=0, stop=1,
                                            steps=2))
    assert direct["ok"] is True and "motion_study" not in direct
    assert len(records) == 1
    def failed(*args, **kwargs):
        raise RuntimeError("storage unavailable")
    monkeypatch.setattr(asm, "_persist_study", failed)
    out = asm.run_motion_sweep("d", mate_id="m1", start=0, stop=1, steps=2,
                               persist_study=True)
    assert out["ok"] is True
    assert "storage unavailable" in out["motion_study_error"]


@pytest.mark.skipif(not cb.available(), reason="CAD engine unavailable")
def test_motion_dynamics_uses_live_component_material(tmp_path):
    from services.mcp.test_cad_tools import _build_sliding_block_assembly, _call

    assembly, mate_id, moving = _build_sliding_block_assembly(tmp_path)
    tree = cb.call("doc_tree", {"doc_id": assembly})["tree"]
    source = next(c["source"]["path"] for c in tree["components"] if c["id"] == moving)
    part = cb.call("doc_open", {"path": source, "internal": True})["doc_id"]
    try:
        changed, _ = _call("set_material", {"doc_id": part, "material": "6061-T6"})
        assert changed["ok"], changed
        result, _ = _call("simulate_motion", {
            "doc_id": assembly, "mate_id": mate_id, "start": 10, "stop": 20,
            "steps": 3, "check_interference": False, "persist_study": False,
            "dynamics": {"default_density_g_cm3": 7.85}})
        body = next(b for b in result["dynamics"]["bodies"] if b["component"] == moving)
        assert body["density_source"] == "component_material"
        assert body["density_g_cm3"] == pytest.approx(2.7, rel=0.02)
        assert body["mass_kg"] == pytest.approx(0.0027, rel=0.02)
    finally:
        cb.call("doc_close", {"doc_id": assembly})
        cb.call("doc_close", {"doc_id": part})


@pytest.mark.skipif(not cb.available(), reason="CAD engine unavailable")
def test_assembly_mass_names_each_bodys_component_and_material(tmp_path):
    from services.mcp.test_cad_tools import _build_sliding_block_assembly, _call

    assembly, _, moving = _build_sliding_block_assembly(tmp_path)
    tree = cb.call("doc_tree", {"doc_id": assembly})["tree"]
    ids = {c["id"] for c in tree["components"]}
    source = next(c["source"]["path"] for c in tree["components"] if c["id"] == moving)
    part = cb.call("doc_open", {"path": source, "internal": True})["doc_id"]
    try:
        changed, _ = _call("set_material", {"doc_id": part, "material": "6061-T6"})
        assert changed["ok"], changed
        mass = cb.call("eval_mass", {"doc_id": assembly})
        bodies = mass.get("bodies") or [mass]
        # Every assembly body says which component placed it, so the BOM and the Mass
        # Properties panel can roll mass up per component instead of per body ordinal.
        assert {b["component"]["id"] for b in bodies} == ids
        moved = [b for b in bodies if b["component"]["id"] == moving]
        assert moved and all(b["material"]["source"] == "component_material" for b in moved)
        assert all(b["material"]["density_g_cm3"] == pytest.approx(2.7, rel=0.02) for b in moved)
        assert mass["mass_g"] == pytest.approx(sum(b["mass_g"] for b in bodies))
    finally:
        cb.call("doc_close", {"doc_id": assembly})
        cb.call("doc_close", {"doc_id": part})
