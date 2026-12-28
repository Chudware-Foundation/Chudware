"""Simulation setup checks: what a selection covers, what a pressure really pushes, and the
slips (a pasted face record, Pa for MPa, a two-point sweep) that used to solve in silence.

References: uniform pressure on a closed bore has no net force and on a half bore gives
p*d*L; Lame's thick cylinder (Timoshenko & Goodier, sec. 28); Euler-Bernoulli free-free and
cantilever frequencies; a base-excited mode peaks at Gamma*sqrt(1+4z^2)/(2z).
"""
from __future__ import annotations

import json
import math
import time

import pytest

from services.mcp import cad_render_tools, cad_sim_tools as sim
from services.mcp import core_bridge as cb
from services.mcp import sim_setup
from services.sim.vibration import with_resonances

STEEL = {"E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85, "yield_mpa": 250.0}


# ------------------------------------------------------------------ no engine needed

@pytest.mark.parametrize("key,value,fixed", [
    ("E_mpa", 200e9, "E_mpa=200000"), ("yield_mpa", 250e6, "yield_mpa=250"),
    ("density_g_cm3", 7850.0, "density_g_cm3=7.85")])
def test_a_property_in_the_wrong_unit_is_refused_with_the_right_value(key, value, fixed):
    with pytest.raises(ValueError, match="above any real solid") as err:
        sim._resolve_study_material({**STEEL, key: value}, "static")
    assert fixed in str(err.value)


def test_real_materials_pass_the_unit_check():
    for mat in (STEEL,
                {"E_mpa": 1.2e6, "nu": 0.07, "density_g_cm3": 3.5, "yield_mpa": 2800},
                {"E_mpa": 3.0, "nu": 0.49, "density_g_cm3": 1.1, "yield_mpa": 15}):
        sim_setup.check_material_units(mat)
        assert sim_setup.material_warning(mat) is None
    assert "GPa" in sim_setup.material_warning({**STEEL, "E_mpa": 200.0})


@pytest.mark.parametrize("record", [
    {"sid": "F58db6d"}, {"of": "face", "sid": "F58db6d"}, {"kind": "face", "sid": "F58db6d"},
    {"kind": "face", "sid": "F58db6d", "side": "top", "surf": "plane"}])
def test_a_face_record_means_its_sid(record):
    assert sim._picked_face(record) == "F58db6d"


def test_a_record_that_narrows_nothing_is_refused():
    with pytest.raises(ValueError, match="would match every face"):
        sim._picked_face({"kind": "face", "area_or_len": 400.0})
    for query in ("top", {"of": "face"}, {"of": "face", "near": [0, 0, 1], "count": 1},
                  {"kind": "face", "centroid": [0, 0, 10]}, {"side": "top", "area_or_len": 4.0}):
        assert sim._picked_face(query) == query


def test_a_peak_the_mesh_does_not_resolve_is_named():
    """Nodal peaks of the same Lame quarter cylinder (exact 23.33 MPa): at 2.5 mm one distorted
    element answers 38.7 MPa, at 1.5 mm the field is smooth."""
    def spots(*levels):
        return [{"von_mises_mpa": v, "location_mm": [2.71, 10.01, -5.0]} for v in levels]
    note = sim_setup.peak_note(spots(38.71, 38.68, 38.48, 38.46, 24.64, 24.54))
    assert "38.71 MPa is confined to 4 spot(s)" in note and "24.64 MPa" in note
    assert sim_setup.peak_note(spots(23.44, 23.44, 23.27, 23.27, 23.22)) is None
    assert sim_setup.peak_note([]) is None


def _half_wall(side: int) -> dict:
    return {"points": [[side * 10.0, 0, 0]], "cad_area_mm2": math.pi * 200,
            "surface": {"type": "cylinder", "origin": [0, 0, 7.0 * side], "axis": [0, 0, 1],
                        "radius": 10.0, "cylinder_trim": {
                            "axial_mm": [0, 20], "mid_radial": [side, 0, 0],
                            "half_angle_rad": math.pi / 2}}}


def test_a_pin_force_is_flagged_on_a_whole_hole_even_when_it_is_two_half_faces():
    both = [_half_wall(1), _half_wall(-1)]
    got = sim_setup._bearing(both, [1000.0, 0.0, 500.0])
    assert got["across_n"] == pytest.approx(1000.0)
    assert got["uniform_mpa"] == pytest.approx(1000 / (math.pi * 20 * 20))
    # p0*cos(t) over the touching half integrates back to the force: p0*r*L*pi/2.
    assert got["cosine_peak_mpa"] * 10 * 20 * math.pi / 2 == pytest.approx(1000.0)
    assert sim_setup._bearing(both, [0.0, 0.0, 1000.0]) is None      # along the axis
    assert sim_setup._bearing(both[:1], [1000.0, 0.0, 0.0]) is None  # the touching half


def test_a_load_placed_off_the_face_passes_without_pin_figures(monkeypatch):
    monkeypatch.setattr(sim_setup.cb, "call", lambda *a, **k: {"matches": []})
    hole = {"selector": "hole", "facesets": [_half_wall(1), _half_wall(-1)]}
    force = {"faces": hole, "type": "force", "vector": [1000.0, 0.0, 0.0]}
    assert sim_setup.setup_check("d", [], [force])["warnings"]
    moment = {"faces": hole, "type": "force", "vector": [0.0, 0.0, 0.0], "moment": [0, 0, 50.0]}
    check = sim_setup.setup_check("d", [], [{**force, "at": [0, 40, 60]}, moment])
    assert check["warnings"] == []
    assert check["loads"][0]["at"] == [0, 40, 60] and check["loads"][1]["moment"] == [0, 0, 50.0]


def test_the_sweep_includes_every_mode_inside_the_band():
    assert with_resonances([20.0, 2000.0], [5.0, 204.4, 1266.0, 2434.0]) == [
        20.0, 204.4, 1266.0, 2000.0]
    assert with_resonances([300.0], [204.4]) == [300.0]
    band = sim._log_sweep(20.0, 2000.0)
    assert (band[0], len(band)) == (20.0, 200) and band[-1] == pytest.approx(2000.0)


def _cantilever_modes() -> dict:
    """Exact Euler-Bernoulli bending modes of a 200x20x10 mm steel cantilever, tip = 1."""
    x = [i / 400 for i in range(401)]
    freqs, shapes, factors = [], [], []
    for k in (1.8751041, 4.6940911):
        s = (math.cosh(k) + math.cos(k)) / (math.sinh(k) + math.sin(k))
        phi = [(math.cosh(k * t) - math.cos(k * t) - s * (math.sinh(k * t) - math.sin(k * t)))
               for t in x]
        phi = [v / phi[-1] for v in phi]
        freqs.append((k / 0.2) ** 2 / (2 * math.pi) * math.sqrt(200e9 * 0.01 ** 2 / 12 / 7850))
        shapes += [c for v in phi for c in (0.0, 0.0, v)]
        factors += [0.0, 0.0, sum(phi) / sum(v * v for v in phi)]
    return {"ok": True, "freqs_hz": freqs, "mode_shapes": shapes, "n_nodes": len(x),
            "participation": factors}


def test_a_swept_band_finds_the_peak_of_an_exact_cantilever(monkeypatch):
    """Tip amplification at f1 = 203.8 Hz with 2% damping: 1.566*25.02 = 39.2."""
    monkeypatch.setattr(sim, "_persist_study", lambda *a, **k: "study-1")
    out = sim._collect_job_frequency_response(
        {"meta": {"doc": "d", "n_modes": 2, "sweep_hz": [20.0, 2000.0], "zeta": 0.02,
                  "excitation_dir": [0, 0, 1], "material": STEEL,
                  "vibration_spec": {"max_peak_accel_g": 10}}}, _cantilever_modes())
    assert out["ok"], out
    assert out["harmonic"]["peak_freq_hz"] == pytest.approx(203.84, rel=1e-3)
    assert out["harmonic"]["peak_accel_g"] == pytest.approx(39.2, rel=0.02)
    assert out["verdict"]["passed"] is False
    assert "Solve more modes" in out["band_warning"]


def test_a_free_part_reports_vibrations_beside_its_rigid_motions(monkeypatch):
    monkeypatch.setattr(sim, "_persist_study", lambda *a, **k: "study-1")
    solved = [0.0] * 6 + [0.3, 2594.0, 3575.0]  # a large panel in orbit does swing that slowly
    out = sim._collect_job_modal(
        {"meta": {"doc": "d", "n_modes": 3, "free_free": True, "material": STEEL}},
        {"ok": True, "freqs_hz": solved, "n_nodes": 10, "n_dof": 30, "n_rigid_modes": 6,
         "all_modes_counted": True, "effective_mass": {"mass_g": 5.0}})
    assert out["all_modes_counted"] is True and out["effective_mass"] == {"mass_g": 5.0}
    assert out["freqs_hz"] == solved[:3] and out["n_rigid_modes"] == 6
    assert out["elastic_freqs_hz"] == [0.3, 2594.0, 3575.0]


def test_a_part_on_rollers_reports_what_they_leave(monkeypatch):
    monkeypatch.setattr(sim, "_persist_study", lambda *a, **k: "study-1")
    rows = [[100.0 if m == c else 0.0 for c in range(6)] for m in range(3)] + [[0.0, 0.0, 10.0, 0.0, 0.0, 0.0]] * 6

    def collect(rigid):
        return sim._collect_job_modal(
            {"meta": {"doc": "d", "n_modes": 3, "free_free": True, "material": STEEL}},
            {"ok": True, "freqs_hz": [0.0] * rigid + [100.0 * (i + 1) for i in range(9 - rigid)], "n_nodes": 10, "n_dof": 30,
             "n_rigid_modes": rigid, "effective_mass": {"percent": rows, "sum_percent": [0.0] * 6}})
    slides = collect(1)
    assert slides["freqs_hz"] == [0.0, 100.0, 200.0] and slides["elastic_freqs_hz"] == [100.0, 200.0, 300.0]
    assert slides["effective_mass"]["sum_percent"] == [100.0, 100.0, 110.0, 0.0, 0.0, 0.0]
    # Rollers that hold it: nothing beside the modes that were asked for.
    held = collect(0)
    assert held["freqs_hz"] == [100.0, 200.0, 300.0] and "elastic_freqs_hz" not in held
    assert len(held["effective_mass"]["percent"]) == 3


# ------------------------------------------------------------------ real geometry

needs_engine = pytest.mark.skipif(not cb.available(), reason="libchudware not staged")


def _tools() -> dict:
    from mcp.server.fastmcp import FastMCP
    mcp = FastMCP("test-sim-setup")
    sim.register_cad_sim_tools(mcp)
    cad_render_tools.register_cad_render_tools(mcp)
    return {k: t.fn for k, t in mcp._tool_manager._tools.items()}


def _part(name: str, *features) -> str:
    doc = cb.call("doc_new", {"kind": "part", "name": name})["doc_id"]
    reply = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "add_feature", "feature": {"type": kind, "name": f"{kind}{i}", "params": params}}
        for i, (kind, params) in enumerate(features)]})
    status = (reply.get("rebuild") or {}).get("feature_status", [])
    assert status and all(f.get("ok") for f in status), status
    return doc


def _faces(doc: str, **query) -> list:
    return cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", **query}})["matches"]


BLOCK = ("box", {"length": 60, "width": 60, "height": 20})


@pytest.fixture(scope="module")
def bore():
    """60 x 60 x 20 block with a 20 mm through bore on the Z axis."""
    return _part("setup_bore", BLOCK, ("cylinder", {"radius": 10, "height": 40,
                                                   "mode": "cut"}))


@pytest.fixture(scope="module")
def half_bore():
    """The same block with the bore centred on its +Y side: a half cylinder."""
    return _part("setup_half_bore", BLOCK, ("cylinder", {
        "radius": 10, "height": 40, "mode": "cut", "at": [0, 30, 0]}))


@needs_engine
class TestPressureOnCurvedFaces:
    def test_a_full_bore_balances_and_every_arrow_ends_on_the_wall(self, bore):
        [wall] = _faces(bore, surf="cylinder")
        net = sim_setup.pressure_net(bore, [wall], 10.0)
        assert net["balanced"] and net["net_n"] == [0.0, 0.0, 0.0]
        assert net["area_mm2"] == pytest.approx(math.pi * 20 * 20, rel=1e-5)
        arrows = sim_setup.pressure_arrows(bore, wall, 10.0)
        assert len(arrows) == 8
        for a in arrows:
            x, y, z = a["at"]
            assert math.hypot(x, y) == pytest.approx(10.0, abs=1e-6)      # tip on the wall
            assert -10.0 < z < 10.0
            assert a["vec"] == pytest.approx([x / 10, y / 10, 0], abs=1e-6)  # radially out
            assert 0 < a["length"] < 10.0                      # the tail stops short of the axis

    def test_suction_starts_on_the_wall_and_points_at_the_axis(self, bore):
        [wall] = _faces(bore, surf="cylinder")
        for a in sim_setup.pressure_arrows(bore, wall, -10.0):
            tail = [p - a["length"] * v for p, v in zip(a["at"], a["vec"])]
            assert math.hypot(*tail[:2]) == pytest.approx(10.0, abs=1e-6)
            assert a["vec"][0] * tail[0] + a["vec"][1] * tail[1] < 0

    def test_a_half_bore_pushes_with_pressure_times_projected_area(self, half_bore):
        [wall] = _faces(half_bore, surf="cylinder")
        net = sim_setup.pressure_net(half_bore, [wall], 10.0)
        assert not net["balanced"]
        assert net["net_n"] == pytest.approx([0, -10 * 20 * 20, 0], abs=0.5)
        arrows = sim_setup.pressure_arrows(half_bore, wall, 10.0)
        assert len(arrows) >= 3
        for a in arrows:
            assert a["vec"] == pytest.approx([a["at"][0] / 10, (a["at"][1] - 30) / 10, 0],
                                             abs=1e-6)

    def test_an_outside_barrel_is_pushed_toward_its_axis(self):
        doc = _part("setup_shaft", ("cylinder", {"radius": 5, "height": 80}))
        [wall] = _faces(doc, surf="cylinder")
        arrows = sim_setup.pressure_arrows(doc, wall, 1.0)
        assert len({round(a["at"][2], 3) for a in arrows}) == 3  # rings along a long barrel
        for a in arrows:
            assert a["vec"][0] * a["at"][0] + a["vec"][1] * a["at"][1] < 0

    def test_the_figure_draws_and_words_each_case(self, bore, half_bore):
        draw = _tools()["render_study_setup"]
        [wall] = _faces(bore, surf="cylinder")
        _img, text = draw(fixtures=["bottom"], load=[{"face": wall["sid"], "pressure": 10}],
                          view="iso", doc_id=bore)
        assert "resultant 0 N" in text and "net force about 0 N because it balances" in text
        assert "p*A = 1.257e+04 N" in text and "drawn as 8 short white arrow(s)" in text
        [half] = _faces(half_bore, surf="cylinder")
        _img, text = draw(fixtures=["front"], load=[{"face": half["sid"], "pressure": 10}],
                          view="iso", doc_id=half_bore)
        assert "resultant 4000 N, direction [0.000, -1.000, 0.000]" in text

    def test_a_flat_face_keeps_its_one_arrow_and_total(self, bore):
        draw = _tools()["render_study_setup"]
        _img, text = draw(fixtures=[{"face": "bottom", "dofs": [2]}, "left"],
                          load=[{"face": "top", "pressure": 2}], view="iso", doc_id=bore)
        assert "= 6572 N inward along the face normal" in text
        assert "direction [0.000, 0.000, -1.000]" in text
        assert "1 of 1 load entry(ies) are drawn" in text and "short white arrow" not in text
        assert "held in z only (roller/symmetry)" in text
        _img, text = draw(fixtures=[{"face": "bottom", "stiffness_n_mm": [2e3, 3e3, 4e4]}],
                          load=[{"face": "top", "pressure": 2}], view="iso", doc_id=bore)
        assert "held in all DOF by springs of 2000/3000/4e+04 N/mm (x/y/z)" in text

    def test_weight_rotation_and_a_mass_are_drawn_without_a_load(self, bore):
        draw = _tools()["render_study_setup"]
        img, text = draw(fixtures=["left"], view="iso", doc_id=bore, body_loads={
            "gravity_g": [0, 0, -2], "rotation": {"axis": [0, 0, 1], "rpm": 3000},
            "masses": [{"face": "top", "mass_g": 500, "at": [0, 0, 40]}]})
        assert "ON THE WHOLE PART: pulled by [0, 0, -2] g" in text
        assert "turning at 3000 rpm about the axis [0, 0, 1]" in text
        assert "500 g attached at [0, 0, 40] mm" in text and "Attached masses sit on (violet)" in text
        assert "resultant" not in text
        _img, plain = draw(fixtures=["left"], view="iso", doc_id=bore, body_loads={"gravity_g": [0, 0, -1]},
                           load=[{"face": "top", "force": [0, 0, -100]}])
        assert "resultant 100 N" in plain and "pulled by [0, 0, -1] g" in plain
        with pytest.raises(ValueError, match="body_loads"):
            draw(fixtures=["left"], load=[], view="iso", doc_id=bore)


@needs_engine
class TestSelections:
    def test_every_spelling_of_one_face_selects_one_face(self, bore):
        [top] = _faces(bore, side="top")
        for query in (top["sid"], top, {"sid": top["sid"]}, {"of": "face", "sid": top["sid"]}):
            [found] = sim._sim_face_points(bore, query)
            assert found["points"] and all(abs(p[2] - 10) < 1e-9 for p in found["points"])

    def test_a_record_tells_apart_two_touching_faces_that_share_a_sid(self):
        doc = _part("setup_stack", ("box", {"length": 30, "width": 30, "height": 10}),
                    ("box", {"length": 20, "width": 20, "height": 10, "merge": False,
                             "at": [0, 0, 10]}))
        [low, high] = _faces(doc, near=[0, 0, 5], count=2)
        if low["sid"] != high["sid"]:
            pytest.skip("this engine build gives the two faces their own sids")
        for face in (low, high):
            assert len(sim._sim_face_points(doc, face)) == 1
        with pytest.raises(ValueError, match="matches 2 subshapes"):
            sim._sim_face_points(doc, low["sid"])

    def test_fixing_every_face_is_refused(self, bore):
        out = json.loads(_tools()["run_fea_static"](
            fixtures=[{"of": "face"}], loads=[{"face": "top", "force": [0, 0, -1]}],
            material=STEEL, doc_id=bore))
        assert out["ok"] is False and "error" in out

    def test_the_setup_check_reports_faces_area_and_a_mostly_held_part(self, bore):
        specs = sim._build_load_specs(bore, [{"face": "right", "force": [5, 0, 0]}], "t")
        held = [{**fs, "selector": q} for q in ("top", "bottom", "left")
                for fs in sim._sim_face_points(bore, q)]
        check = sim_setup.setup_check(bore, held, specs)
        assert [(r["face"], r["faces"], r["holds"]) for r in check["fixtures"]] == [
            ("top", 1, "xyz"), ("bottom", 1, "xyz"), ("left", 1, "xyz")]
        if check["fixtures"][0]["area_mm2"] is None:
            pytest.skip("this engine build does not report CAD face areas")
        assert check["fixtures"][2]["area_mm2"] == pytest.approx(1200)
        assert check["loads"][0]["force_n"] == [5.0, 0.0, 0.0]
        assert "hold 62% of the model's surface (3 of 7 faces)" in check["warnings"][0]


# ------------------------------------------------------------------ solved through the tools

def _solve(name: str, **kw) -> dict:
    tools = _tools()
    out = json.loads(tools[name](**kw))
    if out.get("skipped") or "unknown method" in str(out.get("error")):
        pytest.skip(f"FEA backend unavailable: {out}")
    deadline = time.monotonic() + 600
    while out.get("state") == "running" and time.monotonic() < deadline:
        time.sleep(1.0)
        job = out["job_id"]
        if json.loads(tools["sim_status"](job_id=job)).get("state") != "running":
            out = json.loads(tools["sim_results"](job_id=job))
    return out


@needs_engine
def test_bore_pressure_matches_lame_on_a_quarter_cylinder():
    """Ri 10, Ro 20, 10 MPa inside, open ends, cut on x=0 and y=0. At the bore the hoop stress
    is p(Ro2+Ri2)/(Ro2-Ri2) = 16.67 MPa, so von Mises is 23.33 MPa and the wall moves OUTWARD
    by p*Ri/E*(16.67/10 + nu) = 0.98333 um."""
    cut = {"height": 30, "mode": "cut"}
    doc = _part("setup_lame", ("cylinder", {"radius": 20, "height": 10}),
                ("cylinder", {"radius": 10, "height": 20, "mode": "cut"}),
                ("box", {**cut, "length": 60, "width": 30, "at": [0, -15, 0]}),
                ("box", {**cut, "length": 30, "width": 60, "at": [-15, 0, 0]}))
    [wall] = [m for m in _faces(doc, surf="cylinder") if m["radius"] == pytest.approx(10)]
    out = _solve("run_fea_static", doc_id=doc, material=STEEL, mesh_size_mm=1.5,
                 fixtures=[{"face": "left", "dofs": [0]}, {"face": "front", "dofs": [1]},
                           {"face": "bottom", "dofs": [2]}],
                 loads=[{"face": {"sid": wall["sid"]}, "pressure": 10}])
    assert out.get("ok"), out
    assert out["setup_check"]["loads"][0]["faces"] == 1
    [covered] = out["mesh_quality"].get("pressure_area") or [None]
    if covered is None:
        pytest.skip("this engine build ignores roller fixtures and reports no pressure area")
    # Outward push: the quarter wall carries +p*Ri*L on each cut plane, less the strip of the
    # wall the mesher leaves unloaded beside the cuts (about 6% here; the reply warns of it).
    assert covered["coverage"] > 0.9
    assert out["reactions"]["applied_force_n"][:2] == pytest.approx(
        [1000 * covered["coverage"]] * 2, rel=0.01)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(23.33, rel=0.03)
    assert out["summary"]["max_disp_mm"] == pytest.approx(9.833e-4, rel=0.05)
    assert "peak_note" not in out


@needs_engine
def test_a_band_sweep_finds_the_resonance_the_two_ends_miss():
    """200x20x10 steel cantilever: f1 = 1.8751^2/(2 pi L^2) sqrt(EI/rhoA) = 203.8 Hz, and with
    2% damping its tip peaks near 1.566*25.02 = 39.2 g. Read as two samples, [20, 2000]
    answered 1.8 g and passed a 10 g limit."""
    doc = _part("setup_beam", ("box", {"length": 200, "width": 20, "height": 10}))
    out = _solve("run_fea_frequency_response", doc_id=doc, material=STEEL, fixtures=["left"],
                 excitation_dir=[0, 0, 1], sweep_hz=[20, 2000], n_modes=2, mesh_fineness=0.25,
                 vibration_spec={"max_peak_accel_g": 10})
    if "participation" in str(out.get("error")):
        pytest.skip("this engine build returns no modal participation")
    assert out.get("ok"), out
    assert out["harmonic"]["peak_freq_hz"] == pytest.approx(203.8, rel=0.02)
    assert out["harmonic"]["peak_accel_g"] == pytest.approx(39.2, rel=0.05)
    assert out["verdict"]["passed"] is False
    assert "Solve more modes" in out["band_warning"]
