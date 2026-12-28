"""run_fea_sensitivity: the changed parts, and what each uncertain input does to an answer (core/tests/test_input_scatter.cpp)."""
import json
import math

import pytest

from services.mcp import cad_sim_tools, fea_advanced, fea_sensitivity as fs
from services.mcp.test_fea_contact_live import _contact_result, _drilled, _face_at, cb, tools  # noqa: F401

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


def test_the_tool_varies_a_dimension_and_leaves_the_part_alone(tools):  # noqa: F811
    """A cantilever: f goes with h / L**2, the deflection with L**3 / h**3. The face ids change with the length."""
    doc = _drilled(tools, "dimensions_live", [(100, 20, 8, 4)], [])
    before = cb.call("doc_tree", {"doc_id": doc})
    asked = {"material": "6061-T6", "mesh_fineness": 0.0, "doc_id": doc, "fixtures": [_face_at(doc, 0, -50)["sid"]]}
    sizes = [{"feature": "Box 0", "param": "length", "tolerance": 1.0}, {"feature": "Box 0", "param": "height", "tolerance": 0.1}]
    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="modal", setup={**asked, "n_modes": 2}, dimensions=sizes)))
    assert out["ok"], out
    first = next(r for r in out["ranges"]["results"] if r["result"] == "mode_1_hz")["percent_at_low_and_high"]
    assert first["Box 0.length"] == pytest.approx([100 * (0.99 ** -2 - 1), 100 * (1.01 ** -2 - 1)], abs=0.1)
    assert first["Box 0.height"] == pytest.approx([-1.25, 1.25], abs=0.1)
    assert out["ranges"]["dimensions"][1] == {"name": "Box 0.height", "value": 8.0, "tolerance": 0.1, "solved_at": [7.5, 8.5]}

    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="static", setup={**asked, "loads": [{"face": _face_at(doc, 0, 50)["sid"], "force": [0, 0, -400]}]},
        dimensions=sizes[1:], scatter={"loads": 10})))
    rows = {r["result"]: r["percent_at_low_and_high"] for r in out["ranges"]["results"]}
    assert rows["max_disp_mm"]["Box 0.height"] == pytest.approx([100 * (f ** -3 - 1) for f in (0.9875, 1.0125)], abs=0.2)
    assert rows["max_disp_mm"]["loads"] == pytest.approx([-10, 10], abs=0.05)
    after = cb.call("doc_tree", {"doc_id": doc})
    assert after["tree"]["features"] == before["tree"]["features"]


def test_a_step_that_breaks_the_part_becomes_the_tolerance(tools):  # noqa: F811
    """A hole 0.3 mm from the edge: 0.45 mm more radius would open it."""
    doc = _drilled(tools, "thin_wall_live", [(60, 20, 8, 4)], [(0, 5.2)])
    held, asked = {"fixtures": [_face_at(doc, 2, 8)["sid"]]}, []

    def prepare(setup):
        asked.append(setup["fixtures"][0])
        return {}
    row = {"feature": "Hole 0 0", "param": "radius", "tolerance": 0.1}
    found, = cad_sim_tools._changed_parts(doc, [row], held, prepare)
    assert found["share"] == 1 and found["solved_at"] == [4.4, 4.6] and len(asked) == 3  # the low end also built at 0.45
    with pytest.raises(ValueError, match="radius at 4.5 -/\\+ 0.4: that adds or removes faces"):
        cad_sim_tools._changed_parts(doc, [{**row, "tolerance": 0.4}], held, prepare)


def test_the_tool_finds_what_the_formulas_say(tools):  # noqa: F811
    doc = _drilled(tools, "sensitivity_live", [(100, 20, 8, 4)], [])
    held = [_face_at(doc, 0, -50)]
    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="modal", setup={"fixtures": held, "material": "6061-T6", "n_modes": 2, "mesh_fineness": 0.0, "doc_id": doc},
        scatter={"stiffness": 10, "density": 5})))
    assert out["ok"], out
    first = next(r for r in out["ranges"]["results"] if r["result"] == "mode_1_hz")
    moves = first["percent_at_low_and_high"]
    assert moves["stiffness"] == pytest.approx([100 * (math.sqrt(f) - 1) for f in (0.9, 1.1)], abs=0.02)
    assert moves["density"] == pytest.approx([100 * (1 / math.sqrt(f) - 1) for f in (0.95, 1.05)], abs=0.02)
    assert first["percent_together"]["solved"] == pytest.approx(first["percent_together"]["added"], abs=0.15)
    assert out["ranges"]["together"]["inputs_percent"]["stiffness"] < -8  # the lowest frequency: soft and heavy
    assert first["most_from"] == "stiffness" and first["range"][0] < first["value"] < first["range"][1]
    assert not [w for w in out.get("warnings", []) if w.startswith("meshes_differ")]
    saved, = cb.call("sim_study_list", {"doc_id": doc})["studies"]
    assert saved["scatter"] == {"stiffness": 10, "density": 5} and saved["ranges"]["results"] and "variants" not in saved

    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="static", scatter={"loads": 10, "strength": 5},
        setup={"fixtures": held, "loads": [{"face": _face_at(doc, 0, 50), "force": [0, 0, -400]}], "material": "6061-T6",
               "mesh_fineness": 0.0, "doc_id": doc})))
    rows = {r["result"]: r["percent_at_low_and_high"] for r in out["ranges"]["results"]}
    assert rows["max_von_mises_mpa"] == {"loads": pytest.approx([-10, 10], abs=0.05), "strength": pytest.approx([0, 0], abs=0.05)}
    assert rows["min_fos"]["loads"] == pytest.approx([100 / 9, -100 / 11], abs=0.1)
    assert rows["min_fos"]["strength"] == pytest.approx([-5, 5], abs=0.1)


def test_a_fatigue_life_moves_as_its_curve_says(tools):  # noqa: F811
    doc = _drilled(tools, "fatigue_range_live", [(100, 20, 8, 4)], [])
    setup = {"fixtures": [_face_at(doc, 0, -50)], "material": "6061-T6", "mesh_fineness": 0.0, "doc_id": doc, "kf": 1.0}

    def solve(newton):
        load = [{"face": _face_at(doc, 0, 50), "force": [0, 0, -newton]}]
        out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
            analysis="fatigue", setup={**setup, "loads": load}, scatter={"loads": 10, "strength": 5})))
        assert out["ok"], out
        return out, {r["result"]: r for r in out["ranges"]["results"]}

    # As much load as leaves the part 5 % of its endless life: 10 % more load ends it.
    probe, rows = solve(100)
    out, rows = solve(100 * rows["endurance_fos"]["value"] / 1.05)
    factor, life = rows["endurance_fos"], rows["cycles"]
    assert any(w.startswith("margin_within_range") for w in out["warnings"])
    assert out["regime"] == "infinite" and factor["value"] == pytest.approx(1.05, abs=0.001) == out["fos_endurance"]
    assert factor["percent_at_low_and_high"]["loads"] == pytest.approx([100 / 9, -100 / 11], abs=0.05)
    assert factor["percent_at_low_and_high"]["strength"] == pytest.approx([-5, 5], abs=0.05)
    assert life["value"] is None and life["range"][1] is None and life["endless_above"] == 1e6
    se, sut = out["se_corrected_mpa"], out["ultimate_mpa"]
    assert life["range"][0] == pytest.approx(fea_advanced.sn_life(se / factor["range"][0], se, sut), rel=1e-3)
    assert probe["marin"]["se_corrected_mpa"] == pytest.approx(se, rel=1e-4)
    saved, = cb.call("sim_study_list", {"doc_id": doc})["studies"]
    assert saved["scatter"] == {"loads": 10, "strength": 5} and saved["ranges"]["results"]


@pytest.mark.parametrize("change, said", [
    ({"analysis": "buckling"}, "analysis must be"), ({"setup": {"fixture": ["bottom"]}}, "takes no 'fixture'"),
    ({"scatter": {"loads": 5}}, "no force, pressure"), ({"scatter": {"speed": 1}}, 'no input "speed"'),
    ({"scatter": None}, "scatter, dimensions or both"), ({"scatter": {}}, "scatter must be")])
def test_the_tool_refuses_in_words(tools, change, said):  # noqa: F811
    doc = _drilled(tools, f"refused_{abs(hash(said))}_live", [(40, 20, 8, 4)], [])
    asked = {"analysis": "modal", "setup": {"fixtures": ["bottom"], "material": "6061-T6", "doc_id": doc}, "scatter": {"density": 2}, **change}
    out = json.loads(tools["run_fea_sensitivity"](**asked))
    assert not out["ok"] and said in out["error"], out


def test_every_study_takes_supports_that_give_way(tools):  # noqa: F811
    """A bar so soft at its foot that it swings and moves as a rigid body on springs."""
    doc, k, half = _drilled(tools, "soft_supports_live", [(100, 20, 8, 4)], []), 200.0, 50.0
    foot = [{"face": _face_at(doc, 0, -half), "stiffness_n_mm": [k, 1e3 * k, 1e3 * k]}]
    asked = {"fixtures": foot, "material": "6061-T6", "mesh_fineness": 0.0, "doc_id": doc}

    def solve(tool, **more):
        out = _contact_result(tools, json.loads(tools[tool](**{**asked, **more})))
        assert out["ok"], out
        return out

    # It rocks about its thin side: a face t thick resists tilting with k t^2 / 12.
    out = _contact_result(tools, json.loads(tools["run_fea_sensitivity"](
        analysis="modal", setup={**asked, "n_modes": 1}, scatter={"supports": 50})))
    assert out["ok"], out
    first = next(r for r in out["ranges"]["results"] if r["result"] == "mode_1_hz")
    inertia = out["effective_mass"]["mass_g"] * 1e-6 * ((2 * half) ** 2 / 3 + 8**2 / 12)
    assert first["value"] == pytest.approx(math.sqrt(k * 8**2 / 12 / inertia) / (2 * math.pi), rel=0.005)
    assert first["percent_at_low_and_high"]["supports"] == pytest.approx(
        [100 * (math.sqrt(f) - 1) for f in (0.5, 1.5)], abs=0.3)
    saved, = cb.call("sim_study_list", {"doc_id": doc})["studies"]
    assert saved["fixtures"][0]["stiffness_n_mm"] == [k, 1e3 * k, 1e3 * k]

    pull = [{"face": _face_at(doc, 0, half), "force": [100, 0, 0]}]
    out = solve("run_fea_static", loads=pull)
    assert out["setup_check"]["fixtures"][0]["stiffness_n_mm"] == [k, 1e3 * k, 1e3 * k]
    assert out["summary"]["max_disp_mm"] == pytest.approx(100 / k, rel=0.01)
    assert out["reactions"]["supports"][0]["force_n"][0] == pytest.approx(-100, rel=1e-4)
    assert out["summary"]["max_von_mises_mpa"] == out["summary"]["max_von_mises_raw_mpa"]  # nothing is left out beside it
    life = solve("run_fea_fatigue", loads=pull, kf=1.0, load_type="reversed")
    assert life["theories"]["goodman"]["sa_eq_mpa"] == pytest.approx(out["summary"]["max_von_mises_mpa"], rel=0.02)
    push = [{**pull[0], "force": [-100, 0, 0]}]
    del asked["mesh_fineness"]
    soft, rigid = (solve("run_fea_buckling", load=push, fixtures=f)["critical_load_factor"]
                   for f in ([{**foot[0], "stiffness_n_mm": 1e5}], [foot[0]["face"]]))
    assert soft < 0.9 * rigid
