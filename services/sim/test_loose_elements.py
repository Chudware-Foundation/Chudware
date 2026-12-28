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


def test_a_part_that_yields_on_the_first_load_gets_no_life(monkeypatch):
    monkeypatch.setattr(cad_sim_tools, "_persist_study", lambda *a: "s1")
    meta = {"doc": "d", "material": {"name": "steel"}, "theory": "goodman", "ultimate_mpa": 400.0,
            "kf": 1.0, "marin": {"se_corrected_mpa": 200.0}}

    def life(summary):
        summary = {"theories": {"goodman": {"sa_eq_mpa": 120.0}}, **summary}
        return cad_sim_tools._collect_job_fatigue({"meta": meta}, {"ok": True, "summary": summary})

    out = life({"yield_fos": 0.9615})
    assert out["regime"] == out["theories"]["goodman"]["regime"] == "yields_first_cycle"
    assert out["cycles"] is None and out["yield_fos"] == 0.9615 and out["fos_endurance"] > 1
    assert life({"yield_fos": 1.04})["regime"] == "infinite"
    assert life({"yield_fos": None})["regime"] == "infinite"
    # A marked peak and the rest of the part are judged apart.
    corner = life({"yield_fos": 0.9, "inner_corner": {
        "affected": ["theories", "yield_fos"],
        "elsewhere": {"yield_fos": 1.5, "theories": {"goodman": {"sa_eq_mpa": 60.0}}}}})
    assert corner["regime"] == "yields_first_cycle"
    assert corner["inner_corner"]["elsewhere"]["regime"] == "infinite"
    # The worst point for life lies elsewhere: only the highest stress is at the corner.
    pressed = life({"yield_fos": 0.9, "inner_corner": {
        "affected": ["max_cycle_stress_mpa", "yield_fos"], "elsewhere": {"yield_fos": 1.5}}})
    assert pressed["regime"] == "infinite" and pressed["yield_fos"] == 1.5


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


# A sharp inner corner uses the same marks. The L bracket of core/tests/test_inner_corner.cpp.
CORNER = {
    "max_von_mises_mpa": 180.0, "max_disp_mm": 0.05, "min_fos": 1.39,
    "max_von_mises_mpa_note": "Lies at a sharp inner corner near [10, 10, 4] mm, where the exact "
                              "stress has no limit, so it follows the mesh. Elsewhere in the part: "
                              "90 near [0, 12, 10] mm.",
    "inner_corner": {
        "affected": ["max_von_mises_mpa", "min_fos"], "at_mm": {"max_von_mises_mpa": [10, 10, 4]},
        "elsewhere": {"max_von_mises_mpa": 90.0, "min_fos": 2.78},
        "elsewhere_at_mm": {"max_von_mises_mpa": [0, 12, 10]},
        "material_angle_deg": 270.0, "rise_per_halving_pct": 37.1, "left_out_mm": 1.0},
}


def test_a_sharp_corner_is_marked_beside_loose_elements():
    marks = loose_elements.marks(CORNER)
    assert set(marks) == {"inner_corner", "max_von_mises_mpa_note", "min_fos_note"}
    assert "follows the mesh" in marks["min_fos_note"]
    assert loose_elements.elsewhere(CORNER, "min_fos") == 2.78
    both = {**CORNER, "loose_elements": {"affected": ["max_disp_mm"], "elsewhere": {"max_disp_mm": 0.04}}}
    assert loose_elements.block_name(both, "max_disp_mm") == "loose_elements"
    assert loose_elements.block_name(both, "min_fos") == "inner_corner"
    assert set(loose_elements.marks(both)) >= {"inner_corner", "loose_elements", "max_disp_mm_note"}
    entry = joins.fea_static(CORNER)
    ref = {"from": {"tool": "run_fea_static", "key": "min_fos", "result": "fea1"}, "round": 2}
    text = spec._resolve_ref("slot", ref, {"fea1": entry.get("fea1", entry)})["text"]
    assert text == "1.39 (at a sharp inner corner, where it follows the mesh; elsewhere 2.78)"


def test_a_sharp_contact_edge_is_marked_the_same_way(monkeypatch):
    edge = {k: v for k, v in CORNER.items() if not k.endswith("_note") and k != "inner_corner"}
    edge["contact_edges"] = CORNER["inner_corner"]
    assert loose_elements.elsewhere(edge, "min_fos") == 2.78
    assert "a part presses on" in loose_elements.note(edge, "min_fos")
    out = sim_advisor.postcheck(study(edge, 120.0))
    item = next(i for i in out["items"] if "a part presses on" in i["finding"])
    assert out["verdict"] == "WARN" and "edge that presses" in item["candidate_fixes"][0]["params"]["hint"]
    monkeypatch.setattr(gsl_tools.cb, "call", lambda *a, **k: {"studies": [study(edge)]})
    monkeypatch.setattr(gsl_tools, "_study_bc_faces", lambda *a: {"fixed": [], "loaded": []})
    assert "Margin away from the sharp edges where parts touch:" in gsl_tools._describe_results_text("d")
    edge["contact_edges"] = {**edge["contact_edges"], "also_left_out": ["inner_corner"]}
    assert loose_elements.left_out(edge, "min_fos") == (
        "the sharp edges where parts touch and the sharp inner corners")


def test_the_squeeze_of_a_bolt_leaves_a_verdict():
    from services.dag import verify

    # 312 MPa under the head of a bolt in 250 MPa steel, 120 without that squeeze.
    bolted = {"max_von_mises_mpa": 312.0, "min_fos": 0.8, "max_disp_mm": 0.01, "bolt_squeeze": {
        "affected": ["max_von_mises_mpa", "min_fos"], "elsewhere": {"max_von_mises_mpa": 120.0, "min_fos": 2.08}}}
    assert loose_elements.judged(bolted, "min_fos") == 2.08 and loose_elements.judged(bolted, "max_disp_mm") == 0.01
    out = sim_advisor.postcheck(study(copy.deepcopy(bolted), 250.0))
    assert out["verdict"] != "FAIL" and not any("Max stress:" in i["finding"] for i in out["items"]), out
    result = {"ok": True, "summary": bolted, "contact": {"converged": True, "active_pairs": 5},
              "bolts": {"verdict": "pass"}}
    assert verify._check_contact_default(result)
    # Another marked place that holds more, or stress from the loads, still decides.
    open_corner = {**bolted, "bolt_squeeze": {**bolted["bolt_squeeze"], "also_left_out": ["inner_corner"]}}
    assert not verify._check_contact_default({**result, "summary": open_corner})
    bolted["bolt_squeeze"]["elsewhere"].update(max_von_mises_mpa=280.0, min_fos=0.89)
    assert not verify._check_contact_default(result)
    assert sim_advisor.postcheck(study(copy.deepcopy(bolted), 250.0))["verdict"] == "FAIL"


@pytest.mark.parametrize(("yield_mpa", "verdict"), [(250.0, "WARN"), (120.0, "WARN"), (80.0, "FAIL")])
def test_advisor_asks_for_the_radius_not_for_a_finer_mesh(yield_mpa, verdict):
    out = sim_advisor.postcheck(study(copy.deepcopy(CORNER), yield_mpa))
    assert out["verdict"] == verdict, out
    item = next(i for i in out["items"] if "sharp inner corner" in i["finding"])
    assert item["candidate_fixes"][0]["action"] == "add_fillet"
    assert "run_fea_convergence" not in item["helper_tools"]


def test_a_ladder_at_a_sharp_corner_gives_the_values_elsewhere():
    rows, prev = [], None
    for h, value, rest in ((4, 100.0, 80.0), (2, 137.0, 88.0), (1, 188.0, 90.0)):
        mark = {**CORNER["inner_corner"], "elsewhere": {"max_von_mises_mpa": rest}}
        rows.append({"n_dof": 1e6 / h**3, "n_elems": 1e6 / h**3, "mesh_order": 2,
                     "monitored_value": value, "inner_corner": mark,
                     "delta_pct_vs_prev": None if prev is None else 100 * (value - prev) / prev})
        prev = value
    out = cad_sim_tools._convergence_envelope("doc", "max_von_mises_mpa", 5, rows, [])
    assert out["converged"] is False and out["trend"] == "growing_at_sharp_inner_corner"
    assert "[80.0, 88.0, 90.0]" in out["inner_corner_note"]
    assert "loose_elements_note" not in out


def test_the_safety_factor_of_a_core_decides_beside_that_of_the_metal():
    metal = {"min_fos": 3.0}
    assert loose_elements.judged({**metal, "directional_fos": 0.6, "directional_fos_raw": 0.5}, "min_fos") == 0.5
    assert loose_elements.judged({**metal, "directional_fos": 1.6, "directional_fos_raw": 1.2}, "min_fos") == 1.6
    assert loose_elements.judged({**metal, "directional_fos": 1.6, "directional_fos_raw": 0.4}, "min_fos") == 0.4  # beside a held face
    assert loose_elements.judged({**metal, "directional_fos": 9.0, "directional_fos_raw": 9.0}, "min_fos") == 3.0
    assert loose_elements.judged({**metal, "directional_fos": None}, "min_fos") is None  # nobody gave its strengths
    assert loose_elements.judged({**metal, "directional_fos": None}, "max_disp_mm") is None
