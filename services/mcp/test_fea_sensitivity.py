"""run_fea_sensitivity: what each uncertain input does to an answer, and all of them together."""
import json
import math

import pytest

from services.mcp import cad_sim_tools, fea_sensitivity as fs
from services.mcp.test_fea_contact_live import _contact_result, _drilled, _face_at, cb, tools  # noqa: F401

STUDY = {
    "material": {"per_body": {"1": {"E_mpa": 70000, "density_g_cm3": 2.7, "yield_mpa": 200, "ultimate_mpa": 300}},
                 "default": {"E_mpa": 200000, "density_g_cm3": 7.8}},
    "loads": [{"type": "force", "vector": [0, 0, -100], "moment": [5, 0, 0]}, {"type": "pressure", "magnitude": 2}],
    "bolts": [{"preload_n": 1000}, {"torque_nm": 9}], "contact": {"friction": 0.2, "friction_pairs": [[1, 2, 0.1]]},
    "base_motion": {"damping": 0.02, "damping_levels": [[10, 0.01], [100, 0.04]], "accel_g": 2, "psd": [[20, 0.1]],
                    "shock_levels": [[100, 50]]}}


def test_each_input_changes_only_what_it_names():
    half = {name: fs.vary(STUDY, name, 0.5) for name in ("stiffness", "strength", "loads", "preload", "friction", "damping", "shaking")}
    mats = half["stiffness"]["material"]
    assert (mats["per_body"]["1"]["E_mpa"], mats["default"]["E_mpa"], mats["per_body"]["1"]["yield_mpa"]) == (35000, 100000, 200)
    assert half["strength"]["material"]["per_body"]["1"] == {"E_mpa": 70000, "density_g_cm3": 2.7, "yield_mpa": 100, "ultimate_mpa": 150}
    assert half["loads"]["loads"] == [{"type": "force", "vector": [0, 0, -50], "moment": [2.5, 0, 0]}, {"type": "pressure", "magnitude": 1}]
    assert half["preload"]["bolts"] == [{"preload_n": 500}, {"torque_nm": 4.5}]
    assert half["friction"]["contact"] == {"friction": 0.1, "friction_pairs": [[1, 2, 0.05]]}
    assert half["damping"]["base_motion"]["damping_levels"] == [[10, 0.005], [100, 0.02]]
    shaken = half["shaking"]["base_motion"]
    assert shaken["accel_g"] == 1 and shaken["shock_levels"] == [[100, 25]] and shaken["damping"] == 0.02
    assert shaken["psd"] == [[20, pytest.approx(0.025)]]  # half the g is a quarter of the g squared
    assert STUDY["loads"][0]["vector"] == [0, 0, -100]


@pytest.mark.parametrize("name, study, said", [
    ("masses", STUDY, "nothing to vary"), ("expansion", STUDY, "nothing to vary"),
    ("preload", {"bolts": [{"size": "M8"}]}, "preload_n or torque_nm"),
    ("damping", {"base_motion": {"damping": 0.8}}, "1 or more")])
def test_an_input_that_is_not_there_is_refused(name, study, said):
    with pytest.raises(ValueError, match=said):
        fs.vary(study, name, 1.5)


@pytest.mark.parametrize("scatter", [None, {}, [3], {"speed": 3}, {"loads": 0}, {"loads": 100}, {"loads": True}, {"loads": "5"}])
def test_a_wrong_scatter_is_refused(scatter):
    with pytest.raises(ValueError):
        fs.checked_scatter(scatter)


def test_the_range_adds_independent_inputs_and_the_mesh():
    def reply(stress, hz):
        return {"summary": {"max_von_mises_mpa": stress, "min_fos": 15, "peak_stress_mesh_error_percent": 4},
                "freqs_hz": [0.0, hz], "n_rigid_modes": 0, "mesh_error_percent": [2.0]}
    out = fs.table(reply(100, 50), {"loads": (reply(97, 50), reply(103, 50)), "stiffness": (reply(100, 49), None)}, {})
    rows = {r["result"]: r for r in out["results"]}
    assert "min_fos" not in rows  # 15 stands for everything above it
    stress = rows["max_von_mises_mpa"]
    assert stress["range_percent"] == [-5, 5] and stress["range"] == pytest.approx([95, 105]) and stress["most_from"] == "loads"
    assert stress["not_known_for"] == ["stiffness"]
    assert rows["mode_1_hz"]["range_percent"] == [-2, 0]  # a coarse mesh reads a frequency too high, never too low


TREE = {"equations": {"globals": [{"name": "Thick", "expr": "6"}, {"name": "Half", "expr": "Thick/2"}]}, "features": [
    {"id": "f1", "name": "Outline", "params": {"constraints": [
        {"id": "c1", "type": "coincident"}, {"id": "c8", "type": "distance", "value": {"value": 80.0}},
        {"id": "c9", "type": "distance", "value": {"value": 8.0}, "driven": True}]}},
    {"id": "f2", "name": "Plate", "params": {"depth": {"value": 0, "expr": "Thick"}, "mode": "boss"}},
    {"id": "f3", "name": "Hole", "params": {"radius": 4.5, "at": [20, 0, 0]}}]}


@pytest.mark.parametrize("row, name, value, steps, op", [
    ({"variable": "Thick"}, "Thick", 6, [0.5, 0.1], {"op": "eq_set", "name": "Thick", "expr": "7.0"}),
    ({"feature": "Outline", "constraint": "c8"}, "Outline.c8", 80, [1.6, 0.1],
     {"op": "sketch_set_dim", "sketch": "f1", "id": "c8", "value": 7.0}),
    ({"feature": "f3", "param": "radius"}, "f3.radius", 4.5, [0.45, 0.1], {"op": "edit_feature", "id": "f3", "params": {"radius": 7.0}}),
    ({"feature": "Hole", "param": "at[1]"}, "Hole.at[1]", 0, [0.5, 0.1], {"op": "edit_feature", "id": "f3", "params": {"at": [20, 7.0, 0]}})])
def test_a_dimension_moves_farther_than_its_tolerance(row, name, value, steps, op):
    found, = fs.checked_dimensions([{**row, "tolerance": 0.1}], TREE)
    assert (found["name"], found["value"], found["op"](7.0)) == (name, value, op)
    assert found["steps"] == pytest.approx(steps)


@pytest.mark.parametrize("row, said", [
    ({"variable": "Half", "tolerance": 1}, "computed"), ({"variable": "Wide", "tolerance": 1}, "It has Thick"),
    ({"feature": "Plate", "param": "depth", "tolerance": 1}, "follows Thick"), ({"feature": "Hole", "param": "diameter", "tolerance": 1}, "radius"),
    ({"feature": "Outline", "constraint": "c9", "tolerance": 1}, "only reads"), ({"feature": "Lid", "param": "depth", "tolerance": 1}, "f2=Plate"),
    ({"variable": "Thick", "tolerance": 0}, "above 0"), ({"variable": "Thick"}, "a dimension is")])
def test_a_dimension_that_cannot_be_varied_is_refused(row, said):
    with pytest.raises(ValueError, match=said):
        fs.checked_dimensions([row], TREE)
    with pytest.raises(ValueError, match="there twice"):
        fs.checked_dimensions([{"variable": "Thick", "tolerance": 1}] * 2, TREE)


def test_a_face_keeps_its_place_when_the_part_changes():
    def face(topo, sid, body=1, surf="plane"):
        return {"body": body, "topo": topo, "owner_feature": "f1", "hint_index": topo, "surf": surf, "sid": sid}
    before, after = [face(1, "Fa"), face(2, "Fb"), face(1, "Fa", 2)], [face(1, "Fc"), face(2, "Fb"), face(1, "Fd", 2)]
    setup = {"fixtures": [{"face": "Fb"}, {"sid": "Fa", "body": 1}, {"sid": "Fa", "body": 2}, "bottom"], "mesh_fineness": 0.0}
    assert fs.with_faces_of(setup, before, after) == {
        "fixtures": [{"face": "Fb"}, {"sid": "Fc", "body": 1}, {"sid": "Fd", "body": 2}, "bottom"], "mesh_fineness": 0.0}
    with pytest.raises(ValueError, match="adds or removes faces"):
        fs.with_faces_of(setup, before, [*after[:2], face(1, "Fd", 2, "cylinder")])


def test_a_wide_step_is_brought_back_to_the_tolerance():
    """y = x**2 around 10, solved at 10 -/+ 1 and asked for at 10 -/+ 0.2."""
    def reply(y):
        return {"summary": {"max_von_mises_mpa": y}}
    row, = fs.table(reply(100), {"Thick": (reply(81), reply(121))}, {}, {"Thick": 0.2})["results"]
    assert row["percent_at_low_and_high"]["Thick"] == pytest.approx([-3.96, 4.04])


def test_the_tool_varies_a_dimension_and_leaves_the_part_alone(tools):  # noqa: F811
    """A cantilever: f goes with h / L**2, the deflection with L**3 / h**3. The face ids change with the length."""
    doc = _drilled(tools, "dimensions_live", [(100, 20, 8, 4)], [])
    before = cb.call("doc_tree", {"doc_id": doc})
    asked = {"material": "6061-T6", "mesh_fineness": 0.0, "doc_id": doc, "fixtures": [_face_at(doc, 0, -50)["sid"]]}
    sizes = [{"feature": "Box 0", "param": "length", "tolerance": 1.0}, {"feature": "Box 0", "param": "height", "tolerance": 0.1}]
    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="modal", setup={**asked, "n_modes": 2}, dimensions=sizes)))
    assert out["ok"], out
    first = next(r for r in out["results"] if r["result"] == "mode_1_hz")["percent_at_low_and_high"]
    assert first["Box 0.length"] == pytest.approx([100 * (0.99 ** -2 - 1), 100 * (1.01 ** -2 - 1)], abs=0.1)
    assert first["Box 0.height"] == pytest.approx([-1.25, 1.25], abs=0.1)
    assert out["dimensions"][1] == {"name": "Box 0.height", "value": 8.0, "tolerance": 0.1, "solved_at": [7.5, 8.5]}

    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="static", setup={**asked, "loads": [{"face": _face_at(doc, 0, 50)["sid"], "force": [0, 0, -400]}]},
        dimensions=sizes[1:], scatter={"loads": 10})))
    rows = {r["result"]: r["percent_at_low_and_high"] for r in out["results"]}
    assert rows["max_disp_mm"]["Box 0.height"] == pytest.approx([100 * (f ** -3 - 1) for f in (0.9875, 1.0125)], abs=0.2)
    assert rows["max_disp_mm"]["loads"] == pytest.approx([-10, 10], abs=0.05)
    after = cb.call("doc_tree", {"doc_id": doc})
    assert (after["revision"], after["tree"]) == (before["revision"], before["tree"])


def test_a_step_that_breaks_the_part_becomes_the_tolerance(tools):  # noqa: F811
    """A hole 0.3 mm from the edge: 0.45 mm more radius would open it."""
    doc = _drilled(tools, "thin_wall_live", [(60, 20, 8, 4)], [(0, 5.2)])
    held, asked = {"fixtures": [_face_at(doc, 2, 8)["sid"]]}, []

    def prepare(setup):
        asked.append(setup["fixtures"][0])
        return ("fea", "stage", {}), ""
    row = {"feature": "Hole 0 0", "param": "radius", "tolerance": 0.1}
    found, = cad_sim_tools._changed_parts(doc, [row], held, {}, prepare)
    assert found["step"] == 0.1 and len(found["payloads"]) == 2 and len(asked) == 3  # the low end also built at 0.45
    with pytest.raises(ValueError, match="radius at 4.5 -/\\+ 0.4: that adds or removes faces"):
        cad_sim_tools._changed_parts(doc, [{**row, "tolerance": 0.4}], held, {}, prepare)


def test_the_tool_finds_what_the_formulas_say(tools):  # noqa: F811
    doc = _drilled(tools, "sensitivity_live", [(100, 20, 8, 4)], [])
    held = [_face_at(doc, 0, -50)]
    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="modal", setup={"fixtures": held, "material": "6061-T6", "n_modes": 2, "mesh_fineness": 0.0, "doc_id": doc},
        scatter={"stiffness": 10, "density": 5})))
    assert out["ok"], out
    first = next(r for r in out["results"] if r["result"] == "mode_1_hz")
    moves = first["percent_at_low_and_high"]
    assert moves["stiffness"] == pytest.approx([100 * (math.sqrt(f) - 1) for f in (0.9, 1.1)], abs=0.02)
    assert moves["density"] == pytest.approx([100 * (1 / math.sqrt(f) - 1) for f in (0.95, 1.05)], abs=0.02)
    assert first["most_from"] == "stiffness" and first["range"][0] < first["value"] < first["range"][1]
    assert not [w for w in out.get("warnings", []) if w.startswith("meshes_differ")]

    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="static", scatter={"loads": 10, "strength": 5},
        setup={"fixtures": held, "loads": [{"face": _face_at(doc, 0, 50), "force": [0, 0, -400]}], "material": "6061-T6",
               "mesh_fineness": 0.0, "doc_id": doc})))
    rows = {r["result"]: r["percent_at_low_and_high"] for r in out["results"]}
    assert rows["max_von_mises_mpa"] == {"loads": pytest.approx([-10, 10], abs=0.05), "strength": pytest.approx([0, 0], abs=0.05)}
    assert rows["min_fos"]["loads"] == pytest.approx([100 / 9, -100 / 11], abs=0.1)
    assert rows["min_fos"]["strength"] == pytest.approx([-5, 5], abs=0.1)


@pytest.mark.parametrize("change, said", [
    ({"analysis": "buckling"}, "analysis must be"), ({"setup": {"fixture": ["bottom"]}}, "takes no 'fixture'"),
    ({"setup": {"fixtures": ["bottom"], "vtu_path": "a.vtu"}}, "writes no files"), ({"scatter": {"speed": 1}}, "unknown input"),
    ({"scatter": None}, "scatter, dimensions or both"), ({"scatter": {}}, "scatter must be")])
def test_the_tool_refuses_in_words(tools, change, said):  # noqa: F811
    asked = {"analysis": "modal", "setup": {"fixtures": ["bottom"]}, "scatter": {"density": 2}, **change}
    out = json.loads(tools["run_fea_sensitivity"](**asked))
    assert not out["ok"] and said in out["error"], out
