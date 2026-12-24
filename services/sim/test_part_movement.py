"""A part that moves more than its own size has no margin, verdict or life in any answer."""

import json

from services.agent.advisor import sim_advisor
from services.deliverables import joins, spec
from services.deliverables.worker_rpc import WORKER_METHODS
from services.mcp import cad_sim_tools, gsl_tools
from services.sim import part_movement

WHY = "Not valid: the part moves more than its own size"
SUMMARY = {"max_von_mises_mpa": 100.0, "max_von_mises_raw_mpa": 120.0, "max_disp_mm": 205.0,
           "min_fos": None, "min_fos_raw": None, "min_fos_tresca": None, "min_fos_rankine": None,
           "fos_note": WHY}
STUDY = {"type": "fea_static", "name": "Push", "results": SUMMARY, "n_elems": 100,
         "material": {"name": "steel", "yield_mpa": 250.0, "E_mpa": 200000.0},
         "fixtures": [{"face": "bottom"}], "loads": [{"face": "top", "force": [0, 0, -100]}],
         "mesh_convergence": {"values": [100.0, 100.0]}}


def test_only_a_missing_factor_counts():
    assert part_movement.no_safety_factor(SUMMARY) == WHY
    assert part_movement.no_safety_factor({"min_fos": 15.0, "fos_note": "15 or more"}) == ""
    assert part_movement.no_safety_factor({"min_fos": None}) == ""
    assert part_movement.no_safety_factor(None) == ""
    # Linear elements: the keys are not there at all, the reason is in draft.
    assert part_movement.no_safety_factor({"max_disp_mm": 1.0, "draft": "Draft: x"}) == "Draft: x"
    assert part_movement.not_valid({"draft": "Draft: x"}) == ""
    # Both at once: the stress says nothing, which is the stronger reason.
    assert part_movement.no_safety_factor({"draft": "Draft: x", "fos_note": WHY}) == WHY


def test_a_draft_without_the_keys_reads_the_same(monkeypatch):
    draft = {k: v for k, v in SUMMARY.items() if not k.startswith(("min_fos", "fos_note"))}
    draft["draft"] = "Draft: linear elements read too low."
    study = {**STUDY, "results": draft}
    monkeypatch.setattr(gsl_tools.cb, "call", lambda *a, **k: {"studies": [study]})
    monkeypatch.setattr(gsl_tools, "_study_bc_faces", lambda *a: {"fixed": [], "loaded": []})
    text = gsl_tools._describe_results_text("d")
    assert draft["draft"] in text and "Margin" not in text
    assert sim_advisor.postcheck(study)["verdict"] != "PASS"
    entry = joins.fea_static(draft)
    assert entry.get("fea1", entry)["payload"].get("min_fos") is None


def test_report_export_says_so_at_every_factor():
    page = WORKER_METHODS["deliverables_simulation_report"](
        {"study": {"type": "static", "name": "Push"}, "result": {"summary": SUMMARY}},
        lambda _: None)["html"]
    for name in ("Minimum von Mises", "Minimum Tresca", "Minimum Rankine", "Unfiltered minimum"):
        assert WHY in page.split(name)[1].split("</tr>")[0], name


def test_document_slots_say_so():
    entry = joins.fea_static({**SUMMARY, "margin": 1.5})
    entry = entry.get("fea1", entry)
    slot = {"from": {"tool": "run_fea_static", "key": "min_fos", "result": "fea1"}, "round": 2}
    assert spec._resolve_ref("slot", slot, {"fea1": entry})["text"] == WHY
    assert "margin" not in entry["payload"]


def test_describe_results_gives_no_margin(monkeypatch):
    monkeypatch.setattr(gsl_tools.cb, "call", lambda *a, **k: {"studies": [STUDY]})
    monkeypatch.setattr(gsl_tools, "_study_bc_faces", lambda *a: {"fixed": [], "loaded": []})
    text = gsl_tools._describe_results_text("d")
    assert f"Min factor of safety: {WHY}" in text
    assert "Margin" not in text and "yield ratio" not in text


def test_advisor_gives_no_verdict_on_strength():
    # 100 MPa against 250 MPa yield would be a pass.
    out = sim_advisor.postcheck(STUDY)
    assert out["verdict"] != "PASS" and out["margin_mpa"] is None
    margin = next(i for i in out["items"] if i["check"] == "sim_margin")
    assert margin["severity"] == "blocker" and WHY in margin["finding"]


def test_static_tool_reply_keeps_the_fields(monkeypatch):
    monkeypatch.setattr(cad_sim_tools, "_persist_study", lambda *a: "s1")
    out = cad_sim_tools._collect_static(
        {"doc": "d", "material": {"name": "steel"}},
        {"ok": True, "summary": SUMMARY, "n_dof": 9, "n_elems": 1, "n_nodes": 3,
         "plausibility": {"max_disp_over_bbox_diag": 2.0, "flag": "implausible"}}, [])
    assert out["ok"] and out["fos_note"] == WHY and out["summary"]["min_fos"] is None
    row = cad_sim_tools._convergence_row({}, out, "max_von_mises_mpa", 99.0)
    assert row["implausible"] and row["fos_note"] == WHY and row["delta_pct_vs_prev"] is None
    out["summary"] = {"max_von_mises_mpa": 1.0, "max_disp_mm": 1.0, "draft": "Draft: x"}
    assert cad_sim_tools._convergence_row({}, out, "max_von_mises_mpa", None)["fos_note"] == "Draft: x"
    json.dumps(out)


def test_a_loose_face_leaves_stresses_but_no_life(monkeypatch):
    monkeypatch.setattr(cad_sim_tools, "_persist_study", lambda *a: "s1")
    why = "Not valid: face 2 of load 1 acts only on loose elements of the mesh near [1, 2, 3] mm"
    out = cad_sim_tools._collect_job_fatigue(
        {"meta": {"doc": "d", "material": {"name": "steel"}, "ultimate_mpa": 400.0, "kf": 1.0,
                  "theory": "goodman", "marin": {"se_corrected_mpa": 100.0}}},
        {"ok": True, "summary": {"theories": {"goodman": {"sa_eq_mpa": 10.0}}, "fos_note": why}})
    assert out["ok"] and out["fos_note"] == why and out["regime"] == "not_valid"
    assert out["cycles"] is None and out["fos_endurance"] is None
    assert out["theories"]["goodman"]["sa_eq_mpa"] == 10.0
    assert out["theories"]["goodman"]["fos_endurance"] is None
