"""Exercise the shared simulation formatter through the actual worker registry."""

import pytest

from services.deliverables.worker_rpc import WORKER_METHODS


def report(kind, result, **params):
    setup = params.pop("study", {})
    payload = {"study": {"type": kind, "name": "Bench <A>", **setup}, "result": result, **params}
    return WORKER_METHODS["deliverables_simulation_report"](payload, lambda _: None)


def test_contact_proxy_and_geometry_based_contact_report_their_own_setup():
    setup = {"fixtures": ["Face123"], "material": "Alloy ABC"}
    proxy = report("contact", {"applied_load_n": 20, "base_reaction_n": 20}, study=setup)["html"]
    assert "two-block proxy" in proxy and "Face123" not in proxy and "Alloy ABC" not in proxy
    actual = report("fea_contact", {"contact": {"active_pairs": 24}}, study=setup)["html"]
    assert "two-block proxy" not in actual and "Face123" in actual and "Alloy ABC" in actual


def test_bolted_and_welded_contact_reports_each_joint():
    study = {"bolts": [{"head": [0, 0, 20], "nut": [0, 0, 0], "size": "M8", "grade": "8.8"}],
             "welds": [{"path": [[0, 0, 5], [40, 0, 5]], "type": "fillet", "leg_mm": 4}], "criterion": 0}
    result = {
        "summary": {"max_von_mises_mpa": 90},
        "bolts": {"headline": "The joint <holds>.", "warnings": ["Check the torque."],
                  "bolts": [{"name": "Bolt 1", "size": "M8", "bolt_force_n": 16543, "proof_used": 0.78}],
                  "clamped_faces": [{"group": 1, "clamp_kept": 0.91, "slip_safety_factor": 2.4}]},
        "welds": {"headline": "The weld holds.", "assumptions": ["Beads are not modelled."],
                  "not_checked": ["repeated loads", "cracks <any>"],
                  "welds": [{"name": "Weld 1", "leg_mm": 4, "used": 0.37, "haz_yield_mpa": 115,
                             "haz_basis": "published value"}]}}
    out = report("fea_contact", result, study=study)
    assert out["ok"]
    for expected in ("The joint &lt;holds&gt;.", "Check the torque.", "16543", "0.78", "0.91", "2.4",
                     "The weld holds.", "Not checked: repeated loads, cracks &lt;any&gt;.", "Beads are not modelled.", "0.37", "115", "published value",
                     "M8", "8.8", "40, 0, 5", "von Mises"):
        assert expected in out["html"], expected


def test_static_report_records_scope_units_probes_and_setup():
    summary = {"max_von_mises_mpa": 32, "max_von_mises_raw_mpa": 71, "min_fos": 15,
               "summary_nodes_excluded": 3, "max_disp_mm": 0.000428}
    result = {"summary": summary, "n_elems": 804, "hot_spots": [
        {"node": 100, "location_mm": [0, 1, 2], "von_mises_mpa": 71, "included_in_summary": False}],
        "solver_notes": ["Mesh <warning>"], "vtu_path": "/private/model.vtu"}
    study = {"material": "7075", "fixtures": [{"face": "Face4"}],
             "loads": [{"type": "pressure", "magnitude": 12.3, "faces": ["F1"]},
                       {"type": "force", "vec": [0, 0, -850], "thermal_kind": 0}],
             "flow": {"speed": 25}, "adv": {"therm_k": 52}, "criterion": 0}
    out = report("fea_static", result, study=study, probes=[{"Probe": "P-1", "Stress (MPa)": 20.5}],
                 plots=[{"title": "Surface samples", "x_label": "Probe", "y_label": "Stress (MPa)",
                         "x": [1, 2], "y": [20.5, 3]}])
    assert out["ok"]
    html = out["html"]
    for expected in ("Bench &lt;A&gt;", "Mesh &lt;warning&gt;", "Peak von Mises stress (MPa)",
                     "two element rings", "71", "15 or more", "0.000428", "804", "7075", "Face4",
                     "Pressure (MPa)", "F1", "Force [X, Y, Z] (N)", "0, 0, -850", "P-1", "20.5",
                     "Surface samples", "Nodal peaks", "<svg", "@media print"):
        assert expected in html
    for unexpected in ("speed", "thermal_kind", "Conductivity", "/private", "<script"):
        assert unexpected not in html


@pytest.mark.parametrize(("kind", "result", "expected"), [
    ("fea_thermal_transient", {"frames": [{"t_s": 0, "temperature": [20, 15]},
                                          {"t_s": 1, "temperature": [25, 34]}]}, "Temperature history"),
    ("thermal_fea", {"frames": [{"t_s": 0, "max_temp_c": 20}]}, "Temperature history"),
    ("modal", {"freqs_hz": [22, 89, 91]}, "Natural frequencies"),
    ("buckling", {"modes": [{"load_factor": 5}, {"load_factor": 7}]}, "Buckling modes"),
    ("static", {"adapt": {"passes": [{"pass": 1, "max_von_mises_mpa": 21}]}}, "Stress by mesh pass"),
    ("freq_response", {"harmonic": {"sweep_hz": [4, 5], "accel_g": [7, 8]}}, "Harmonic response"),
    ("flow", {"drag_trace": [2, 4, 3], "drag_stride": 2}, "Drag (N)"),
    ("motion", {"driver_samples": [1, 2], "driver_unit": "mm"}, "Position (mm)"),
    ("topology", {"history": {"iteration": [1, 2], "volume_fraction": [.6, .4]}}, "Optimization history"),
    ("electromagnetics", {"freq_ghz": [1, 2], "s21_db": [-3, -1]}, "Waveguide response"),
    ("hydraulic_circuit", {"time_s": [0, .1], "nodes": {"A": {"pressure_bar": [1, 2]}}}, "Node A"),
])
def test_solver_charts(kind, result, expected):
    html = report(kind, result)["html"]
    assert expected in html and "<svg" in html and "<polyline" in html


def test_a_shaken_part_reports_its_stress_and_both_factors():
    sine = {"accel_g": 2.5, "max_von_mises_mpa": 41.2, "min_fos": 6.07, "endurance_fos": 3.8, "peak_stress_hz": 204.5,
            "inner_corner": {"affected": ["max_von_mises_mpa"], "elsewhere": {"max_von_mises_mpa": 30.5}}}
    html = report("fea_frequency_response", {"shaking": {"damping": 0.02, "sine": sine}, "harmonic": {
        "sweep_hz": [4, 5], "accel_g": [7, 8]}})["html"]
    for text in ("Steady vibration", "Base acceleration (g)", "2.5", "41.2", "30.5", "sharp inner corner", "Endless-life factor", "204.5", "own weight"):
        assert text in html, text
    assert "Random vibration" not in html

    html = report("fea_frequency_response", {"shaking": {"sine": sine, "life": {"used": 0.2, "used_by_axis": [0.05, 0.15]}, "axes": [
        {"name": "X", "sine": {**sine, "max_von_mises_mpa": 17.3}}, {"name": "Z", "sine": sine}]}})["html"]
    for text in ("Steady vibration, along X", "17.3", "Steady vibration, along Z", "41.2", "Share along Z", "0.15"):
        assert text in html
    sine["peak_parts_mpa"] = {"steady": 12.5, "shaking": 30.0}
    html = report("fea_frequency_response", {"shaking": {"sine": sine}})["html"]
    assert "together with that of the steady load" in html and "own weight" not in html and "12.5" in html
    html = report("fea_frequency_response", {"shaking": {"sine": sine}, "bolts": {"bolts": [], "verdict": "pass"}})["html"]
    assert "together with that of the tightened bolts" in html


def test_the_stress_along_each_direction_of_a_core_is_reported_with_its_strength():
    core = {"fos": 4.72, "governed_by": "body 2, shear 1-3", "headline": "It holds, with a safety factor of 4.72 in body 2, shear 1-3.",
            "verdict": "pass", "all_judged": True, "not_checked": ["repeated loads"], "stresses": [
                {"name": "body 2, shear 1-3", "body": "body 2", "direction": "13", "stress_mpa": 0.106, "raw_stress_mpa": 0.107,
                 "strength_mpa": 0.5, "used": 0.212, "fos": 4.72, "at_mm": [13, 17, 11]},
                {"name": "body 2, all directions together", "body": "body 2", "direction": "all", "used": 0.213, "raw_used": 0.22,
                 "fos": 4.69, "at_mm": [13, 18, 11]}]}
    shaking = {"sine": {"max_von_mises_mpa": 41.2, "min_fos": 6.7, "directional": core}}
    html = report("fea_frequency_response", {"shaking": shaking})["html"]
    for text in ("Cores, plies and facings", "It holds, with a safety factor of 4.72", "body 2, shear 1-3", "0.106", "0.5", "Not checked: repeated loads.",
                 "body 2, all directions together", "4.69"):
        assert text in html, text
    assert "all_judged" not in html and "governed_by" not in html
    shaking["sine"]["directional"] = {"stresses": [{"name": "body 2, shear 1-3", "stress_mpa": 0.106}]}
    assert "No strength was given" in report("fea_frequency_response", {"shaking": shaking})["html"]
    html = report("fea_static", {"summary": {"min_fos": 5.1, "directional_fos": 4.72}, "directional": core})["html"]
    for text in ("Cores, plies and facings", "in body 2, shear 1-3.", "Factor of safety of cores, plies and thin facings", "Not checked: repeated loads."):
        assert html.count(text) == 1, text


def test_the_range_of_each_result_is_reported_with_what_was_varied():
    ranges = {"results": [{"result": "min_fos", "label": "Safety factor", "unit": "", "value": 2.5, "range": [2.125, 2.875],
                           "percent_at_low_and_high": {"loads": [11.1, -9.09]}, "mesh_error_percent": 3, "most_from": "loads",
                           "percent_together": {"added": -10.5, "solved": -10.75}},
                          {"result": "max_disp_mm", "label": "Movement", "unit": "mm", "value": 0.5, "range": [0.45, 0.55],
                           "percent_at_low_and_high": {"loads": [-10, 10]}}],
              "scatter_percent": {"loads": 10, "strength": 5}, "dimensions": [{"name": "Plate.depth", "tolerance": 0.1}],
              "together": {"worst_for": "min_fos", "inputs_percent": {"loads": 8.75}}, "how": "Squares.", "not_varied": "Supports."}
    html = report("fea_static", {"summary": {"min_fos": 2.5}, "ranges": ranges}, study={"scatter": {"loads": 10}})["html"]
    assert "how far real supports and joints give way" in html
    soft = {**ranges, "scatter_percent": {"supports": 50}}
    assert "not how far real joints give way" in report("fea_static", {"summary": {"min_fos": 2.5}, "ranges": soft},
                                                        study={"scatter": {"supports": 50}})["html"]
    for text in ("loads 10 %, strength 5 %, Plate.depth 0.1 mm", "2.125", "2.875", "loads +11.1 / -9.09", "Movement (mm)", "loads +8.75 %",
                 "moves by -10.75 %", "gives -10.5 %", "Not varied: Supports.", "counts only the inputs listed there"):
        assert text in html, text
    life = {"result": "cycles", "label": "Cracks after", "unit": "cycles", "value": None, "range": [312000, None], "follows": "endurance_fos",
            "endless_above": 1e6}
    html = report("fea_fatigue", {"ranges": {**ranges, "results": [*ranges["results"], life]}})["html"]
    assert "Cracks after (cycles)" in html and html.count("Over 1,000,000") == 2 and "312" in html
    assert "No other uncertainty" not in html
    assert "How far the results can move" not in report("fea_static", {"summary": {"min_fos": 2.5}})["html"]


def test_accelerometers_are_reported_along_each_axis():
    places = {"response_at": [{"node": 4, "at_mm": [1.5, 0, 60]}]}
    curve = {"sweep_hz": [4, 5], "accel_g": [7, 8], "at": [{"peak_accel_g": 6.25, "peak_freq_hz": 5, "accel_g": [3, 6.25]}]}
    html = report("fea_frequency_response", {"shaking": places, "harmonic": curve, "random": {"at": [{"grms": 11.5}]}})["html"]
    for text in ("<h3>Accelerometers</h3>", "1.5, 0, 60", "6.25", "11.5", "<figcaption>Accelerometer 1</figcaption>"):
        assert text in html, text
    each = {"axes": [{"name": "X", **curve}, {"name": "Z", "at": [{"peak_accel_g": 2.75, "peak_freq_hz": 4}]}]}
    html = report("fea_frequency_response", {"shaking": places, "harmonic": {**curve, **each}},
                  study={"adv": {"fr_dir": 3}, "response_at": [[1.5, 0, 60], [2, 3, 4]], "psd_breakpoints": [[20, 0.01], [2000, 0.02]]})["html"]
    for text in ("1, along X", "1, along Z", "2.75", "X, then Y, then Z", "1.5, 0, 60; 2, 3, 4", "20, 0.01; 2000, 0.02"):
        assert text in html, text
    html = report("fea_frequency_response", {"harmonic": curve}, study={"adv": {"fr_dir": 2}, "excitation_dir": [0, 0.6, 0.8]})["html"]
    assert "0, 0.6, 0.8" in html and "Excitation axis" not in html
    assert "Accelerometers" not in report("fea_frequency_response", {"harmonic": {"sweep_hz": [4, 5], "accel_g": [7, 8]}})["html"]


def test_weight_rotation_and_attached_masses_are_in_the_setup():
    study = {"fixtures": ["bottom"], "loads": [], "gravity_g": [0, 0, -5],
             "rotation": {"axis": [0, 0, 1], "at": [0, 0, 0], "rpm": 3000, "alpha_rad_s2": [0, 0, 41]},
             "masses": [{"faces": {"points": [[0, 0, 0]] * 50}, "mass_g": 250, "at": [1, 2, 3]}]}
    html = report("fea_static", {"summary": {"min_fos": 2.0},
                                 "body_load": {"mass_g": 120.5, "force_n": [0, 0, -5.9], "attached_g": 250.0}},
                  study=study)["html"]
    for text in ("Weight and acceleration, pull [X, Y, Z] (g)", "0, 0, -5", "Speed (rpm)", "3000", "Change of speed", "0, 0, 41", "Attached masses",
                 "1, 2, 3", "120.5", "Attached mass (g)"):
        assert text in html, text
    assert "points" not in html


def test_no_fixture_mask_claim_when_no_nodes_excluded():
    env = report("static", {"summary": {"max_von_mises_raw_mpa": 77, "summary_nodes_excluded": 0}})
    assert "excludes two element rings" not in env["html"]


def test_report_escapes_untrusted_labels():
    out = report("static", {"summary": {"<script>": "a&b"}},
                 probes=[{"<script>": "x"}],
                 plots=[dict(title='"><script>', x_label="x", y_label="y", x=[0], y=[1])])
    assert "<script>" not in out["html"]
    assert "&lt;script&gt;" in out["html"]


def test_thermal_load_is_not_a_mechanical_load():
    html = report("fea_thermal", {"summary": {"max_temp_c": 70}},
                  study={"loads": [{"type": "force", "thermal_kind": 1, "h_w_m2k": 12,
                                    "vec": [0, 0, 400], "t_amb_c": 23}]})["html"]
    assert "Convection (W/m²·K)" in html and "400" not in html


@pytest.mark.parametrize("result", [{}, {"ok": False}, {"diverged": True}, {"converged": False}])
def test_invalid_or_failed_result_is_refused(result):
    assert not report("flow", result)["ok"]


@pytest.mark.parametrize("values", [[], [1, 2], [float("nan")], [None]])
def test_invalid_sample_arrays(values):
    assert not report("modal", {"n_nodes": 100}, plots=[
        dict(title="Probe", x_label="x", y_label="y", x=[1], y=values)])["ok"]


def test_a_structural_report_says_what_is_not_known():
    html = report("fea_static", {"summary": {"max_von_mises_mpa": 32, "peak_stress_mesh_error_percent": 6.4}})["html"]
    assert "What is not known" in html and "peak stress wrong by about 6.4 %" in html
    assert "No other uncertainty is in these numbers" in html and "Review record" not in html
    html = report("fea_modal", {"freqs_hz": [120, 300], "mesh_error_percent": [0.4, 1.7]})["html"]
    assert "frequencies wrong by an estimated 1.7 % at most" in html and "Too high by about (%)" in html
    html = report("fea_buckling", {"critical_load_factor": 3.1, "mesh_error_percent": 2.5})["html"]
    assert "buckling load too high by about 2.5 %" in html and "that of a perfect elastic part. Yielding and dents lower it.<" in html
    html = report("fea_buckling", {"critical_load_factor": 3.1, "design_load_factor": 1.842})["html"]
    assert "judge the part by a load factor of 1.84, an estimate" in html
    html = report("fea_frequency_response", {"shaking": {"sine": {"peak_stress_mesh_error_percent": 7.5}}})["html"]
    assert "peak stress wrong by about 7.5 %" in html
    assert "peak stress wrong by about 4 %" in report("fea_fatigue", {"mesh_error": {"stress_percent": 4.0}})["html"]
    assert "error of the mesh was not estimated" in report("fea_static", {"summary": {"max_von_mises_mpa": 32}})["html"]
    assert "the damping" in report("fea_frequency_response", {"summary": {"max_accel_g": 3}})["html"]
    assert "What is not known" not in report("cfd_flow", {"drag_n": 3})["html"]


def test_the_review_record_shows_its_gaps():
    result = {"summary": {"max_von_mises_mpa": 32}, "provenance": {"engine_build_id": "v9-abc"}}
    empty = report("fea_static", result, review={})["html"]
    assert empty.count("<td>Not given</td>") == 13 and "v9-abc" in empty
    html = report("fea_static", result, review={
        "intended_use": "Size the <rib>", "inputs": [{"input": "Load", "value": "900 N", "scatter": "10 %"}],
        "levels": {"validation": {"achieved": 1, "needed": 3, "reason": "No test yet"},
                   "verification": {"achieved": 2, "needed": 2}, "robustness": {"achieved": 0}}})["html"]
    for expected in ("Size the &lt;rib&gt;", "900 N", "10 %", "2 short", "<td>Met</td>", "Not set", "No test yet"):
        assert expected in html, expected
    assert html.count("Not given") == 12 + 1 + 2


@pytest.mark.parametrize("review", [
    [], {"purpose": "x"}, {"decision": 3}, {"inputs": [{"source": "handbook"}]}, {"levels": {"trust": {"achieved": 1}}},
    {"levels": {"validation": {"achieved": 5}}}, {"levels": {"validation": {"achieved": True}}},
    {"levels": {"validation": {"achieved": 1, "needed": -1}}}])
def test_a_wrong_review_record_is_refused(review):
    out = report("fea_static", {"summary": {"max_von_mises_mpa": 32}}, review=review)
    assert not out["ok"] and "review" in out["error"]


def test_a_bolted_joint_gives_a_range_of_frequencies():
    html = report("modal", {"freqs_hz": [278.1, 351.3], "joint": {"pressed_area_mm2": 1268.0, "joined_hz": [294.8, None]}})["html"]
    assert "With the bolted faces joined all over (Hz)" in html and "294.8" in html
    assert "between the two" in html and "Joined hz" not in html and "1268" in html


def test_a_load_that_swings_leaves_no_shaking_of_the_supports_in_the_setup():
    study = {"loads": [{"type": "force", "vec": [20, 0, 0], "swings": True}], "base_accel_g": 3.25, "adv": {"fr_dir": 0, "fr_base_g": 3.25, "fr_zeta": 0.017}}
    out = report("freq_response", {"harmonic": {"peak_accel_g": 1.5}}, study=study)["html"]
    assert "Swings" in out and "20, 0, 0" in out and "0.017" in out
    assert "3.25" not in out and "Excitation axis" not in out
    study["loads"][0]["swings"] = False
    assert "Excitation axis" in report("freq_response", {"harmonic": {"peak_accel_g": 1.5}}, study=study)["html"]
