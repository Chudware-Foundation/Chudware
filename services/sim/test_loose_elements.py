"""A headline value on a loose mesh element keeps its mark wherever the tools copy it."""

import copy

import pytest

from services.agent.advisor import sim_advisor
from services.deliverables import joins, spec
from services.deliverables.worker_rpc import WORKER_METHODS
from services.mcp import cad_sim_tools, gsl_tools, sim_evidence_tools
from services.sim import loose_elements, result_version

# The turned L with 100 N over a whole face: 31 MPa shown, 6.6 MPa in the part.
SUMMARY = {
    "max_von_mises_mpa": 30.59, "max_disp_mm": 0.00644, "min_fos": 8.17,
    "max_von_mises_mpa_note": "Lies on or beside a loose element of the mesh near "
                              "[33.95, 13.59, 23.93] mm and may be false. Elsewhere in the part: "
                              "9.572 near [20.73, 34.74, 3.553] mm.",
    "min_fos_note": "Lies on or beside a loose element of the mesh near [33.95, 13.59, 23.93] mm "
                    "and may be false. Elsewhere in the part: 15 near [14.5, 15.8, 3.1] mm.",
    "loose_elements": {
        "affected": ["max_von_mises_mpa", "min_fos"],
        "at_mm": {"max_von_mises_mpa": [33.95, 13.59, 23.93], "min_fos": [33.95, 13.59, 23.93]},
        "elsewhere": {"max_von_mises_mpa": 9.572, "min_fos": 15.0},
        "elsewhere_at_mm": {"max_von_mises_mpa": [20.73, 34.74, 3.553], "min_fos": [14.5, 15.8, 3.1]},
    },
}
CLEAN = {k: SUMMARY[k] for k in ("max_von_mises_mpa", "max_disp_mm", "min_fos")}


def study(summary, yield_mpa=250.0):
    return {"type": "fea_static", "name": "Push", "results": summary, "n_elems": 100,
            "material": {"name": "steel", "yield_mpa": yield_mpa, "E_mpa": 200000.0},
            "fixtures": [{"face": "bottom"}], "loads": [{"face": "top", "force": [0, 0, -100]}]}


def test_marks_carry_every_marked_value_and_nothing_else():
    marks = loose_elements.marks(SUMMARY)
    assert set(marks) == {"loose_elements", "max_von_mises_mpa_note", "min_fos_note"}
    assert loose_elements.marks(CLEAN) == {} == loose_elements.marks(None)
    assert loose_elements.note(SUMMARY, "max_disp_mm") == ""


def test_report_puts_the_mark_at_the_number():
    page = WORKER_METHODS["deliverables_simulation_report"](
        {"study": {"type": "static", "name": "Push"},
         "result": {"summary": SUMMARY, "adapt": {"passes": [
             {"pass": 1, "n_elems": 5, "max_von_mises_mpa": 31, "note": "May be false."}]}}},
        lambda _: None)["html"]
    row = page.split("Peak von Mises stress (MPa)</th>")[1].split("</tr>")[0]
    assert "30.59. Lies on or beside a loose element" in row and "9.572" in row
    assert "May be false." in page
    assert "may be false" in page.split("Minimum von Mises factor of safety")[1].split("</tr>")[0]
    assert "may be false" not in page.split("Maximum displacement (mm)")[1].split("</tr>")[0]


def test_document_slots_and_joins_show_both_values():
    attached = joins.fea_static(SUMMARY)
    entry = attached.get("fea1", attached)
    for key, both in (("max_von_mises_mpa", ("30.59", "elsewhere 9.57")),
                      ("min_fos", ("8.17", "elsewhere 15 or more"))):
        ref = {"from": {"tool": "run_fea_static", "key": key, "result": "fea1"}, "round": 2}
        text = spec._resolve_ref("slot", ref, {"fea1": entry})["text"]
        assert "may be false" in text and all(part in text for part in both), text
    ref["from"]["key"] = "max_disp_mm"
    assert "false" not in spec._resolve_ref("slot", ref, {"fea1": entry})["text"]


@pytest.mark.parametrize(("yield_mpa", "verdict"), [(250.0, "WARN"), (20.0, "WARN"), (9.0, "FAIL")])
def test_advisor_verdict_does_not_rest_on_the_marked_stress(yield_mpa, verdict):
    # 20 MPa yield: the marked 30.59 would fail the part, the 9.57 elsewhere does not.
    out = sim_advisor.postcheck(study(copy.deepcopy(SUMMARY), yield_mpa))
    assert out["verdict"] == verdict, out
    marked = [i for i in out["items"] if "loose element" in i["finding"]]
    assert marked and marked[0]["numbers"]["max_stress_elsewhere_mpa"] == 9.572
    clean = sim_advisor.postcheck(study(dict(CLEAN), yield_mpa))
    assert not [i for i in clean["items"] if "loose element" in i["finding"]]


def test_a_ladder_on_loose_elements_is_never_converged():
    def rows(marked):
        out, prev = [], None
        for h, value in ((4, 100.0), (2, 104.0), (1, 105.0)):
            out.append({"n_dof": 1e6 / h**3, "n_elems": 1e6 / h**3, "mesh_order": 2,
                        "monitored_value": value,
                        "delta_pct_vs_prev": None if prev is None else 100 * (value - prev) / prev,
                        **(loose_elements.marks(SUMMARY) if marked else {})})
            prev = value
        return out

    clean = cad_sim_tools._convergence_envelope("doc", "max_von_mises_mpa", 5, rows(False), [])
    assert clean["converged"] is True and "loose_elements_note" not in clean
    marked = cad_sim_tools._convergence_envelope("doc", "max_von_mises_mpa", 5, rows(True), [])
    assert marked["converged"] is False and marked["trend"] == "unresolved"
    assert "elsewhere" in marked["loose_elements_note"]
    # The movement of the same ladder is not on a loose element.
    moved = cad_sim_tools._convergence_envelope("doc", "max_disp_mm", 5, rows(True), [])
    assert moved["converged"] is True


def test_convergence_rows_carry_the_mark():
    row = cad_sim_tools._convergence_row(
        {}, {"ok": True, "summary": SUMMARY, "n_dof": 9, "n_nodes": 3, "n_elems": 1},
        "max_von_mises_mpa", None)
    assert row["loose_elements"]["elsewhere"]["max_von_mises_mpa"] == 9.572
    assert "may be false" in row["max_von_mises_mpa_note"]


def test_fatigue_life_is_given_with_and_without_the_loose_elements(monkeypatch):
    saved = []
    monkeypatch.setattr(cad_sim_tools, "_persist_study", lambda doc, rec: saved.append(rec) or "s1")
    theories = {"goodman": {"sa_eq_mpa": 300.0}}
    raw = {"ok": True, "warnings": ["loose_elements: a headline value"], "summary": {
        "theories": theories, "loose_elements": {
            "affected": ["crit_sigma_a", "theories"],
            "elsewhere": {"theories": {"goodman": {"sa_eq_mpa": 50.0}}}}}}
    meta = {"doc": "d", "material": {"name": "steel"}, "theory": "goodman", "ultimate_mpa": 400.0,
            "kf": 1.0, "marin": {"se_corrected_mpa": 100.0}}
    out = cad_sim_tools._collect_job_fatigue({"meta": meta}, raw)
    assert out["fos_endurance"] < 1 < out["loose_elements"]["elsewhere"]["fos_endurance"]
    assert "may be false" in out["loose_elements"]["note"]
    assert out["warnings"] and saved[0]["results"]["loose_elements"] == out["loose_elements"]


def test_study_description_and_evidence_checklist_name_it(monkeypatch):
    monkeypatch.setattr(gsl_tools.cb, "call", lambda *a, **k: {"studies": [study(SUMMARY)]})
    monkeypatch.setattr(gsl_tools, "_study_bc_faces", lambda *a: {"fixed": [], "loaded": []})
    text = gsl_tools._describe_results_text("d")
    assert "Warning: max_von_mises_mpa: Lies on or beside" in text
    assert "Margin away from the loose elements: 240.4 MPa" in text
    # This record has no result_version: that notice comes first, then the loose element.
    assert 0 <= text.find(result_version.OLD_RESULT) < text.find("Lies on or beside")
    items = sim_evidence_tools._checklist_state(
        case_id="c", requirement_id="r", result={"summary": SUMMARY, "ok": True}, geometry=None,
        vtu=None, material_source="", load_rationale="", notes="", image=None, rows=[],
        artifacts=[])
    assert sum("loose element" in str(item) for item in items) == 2
