"""The whole chain against theory: CAD model, meshing, face picking, units, solve, reported number.

``test_fea_verification.cpp`` checks the solver on meshes the test makes itself. It cannot see a
fault in front of the solver or behind it. Here every case starts from a CAD part, goes through the
same tool a user or the Copilot calls, on the default mesh, and compares the number that is shown.

Symmetry planes hold the parts instead of clamps wherever possible: the exact stress at a clamp is
infinite, so a peak there compares with nothing. References are closed forms, cited at each case.
"""
from __future__ import annotations

import json
import math
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import numpy as np
import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import cad_common, core_bridge as cb  # noqa: E402
from services.mcp.cad_tools import register_cad_tools  # noqa: E402
from services.mcp.test_fea_contact_live import _CaptureMCP, _contact_result  # noqa: E402

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)

E, NU, RHO, YIELD = 200000.0, 0.3, 7.85, 250.0
STEEL = {"name": "steel", "E_mpa": E, "nu": NU, "density_g_cm3": RHO, "yield_mpa": YIELD}


@pytest.fixture(scope="module")
def tools():
    mcp = _CaptureMCP()
    register_cad_tools(mcp)
    with pytest.MonkeyPatch.context() as patch:  # on a busy machine a slow study would go on in the background
        patch.setattr(cad_common, "_SYNC_SOLVE_BUDGET_S", 900.0)
        yield mcp.tools


def _box(name, size, corner, mode="new"):
    """A box from its lowest corner."""
    return {"op": "add_feature", "feature": {
        "type": "box", "name": name, "mode": mode,
        "at": [c + s / 2 for c, s in zip(corner, size)],
        "params": dict(zip(("length", "width", "height"), size))}}


def _rod(name, radius, height, z=0.0, mode="new"):
    return {"op": "add_feature", "feature": {
        "type": "cylinder", "name": name, "mode": mode, "at": [0, 0, z + height / 2],
        "params": {"radius": radius, "height": height}}}


def _part(tools, name, *ops) -> str:
    doc = json.loads(tools["new_part"](name=name))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=list(ops)))
    assert built.get("ok"), built
    return doc


def _quarter_tube(tools, name, inner, outer, height) -> str:
    big = 4 * outer
    return _part(tools, name, _rod("Tube", outer, height),
                 _rod("Bore", inner, height + 2, z=-1, mode="cut"),
                 _box("CutX", (big, 2 * big, big), (-big, -big, -big / 2), "cut"),
                 _box("CutY", (2 * big, big, big), (-big, -big, -big / 2), "cut"))


def _round_face(doc, radius) -> str:
    """The stable id of the only cylindrical face with this radius."""
    faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face"}})["matches"]
    found = [f for f in faces if f.get("surf") == "cylinder"
             and abs(f.get("radius", 0.0) - radius) < 1e-6]
    assert len(found) == 1, faces
    return found[0]


def _run(tools, tool, **args) -> dict:
    out = json.loads(tools[tool](**args))
    assert out.get("ok"), out
    return out


def _states_its_error(out, exact) -> None:
    """The stated mesh error covers the real one (below 1 it reads as 1) and asks for nothing."""
    stated = out["summary"]["peak_stress_mesh_error_percent"]
    assert 100 * abs(out["summary"]["max_von_mises_mpa"] / exact - 1) <= max(stated, 1.0)
    assert stated < 10 and not [w for w in out.get("warnings") or [] if w.startswith("peak_stress_coarse")]


def _field(path, name) -> tuple[np.ndarray, np.ndarray]:
    root = ET.parse(path).getroot()
    points = np.array(root.find(".//Points/DataArray").text.split(), float).reshape(-1, 3)
    values = np.array(root.find(f".//PointData/DataArray[@Name='{name}']").text.split(), float)
    return points, values


def test_a_mesh_too_coarse_for_the_peak_says_so(tools):
    doc = _part(tools, "e2e coarse", _box("Beam", (100, 20, 10), (0, 0, 0)))
    held = {"doc_id": doc, "material": STEEL, "fixtures": ["-x"], "loads": [{"face": "+x", "force": [0, 0, -400]}]}
    coarse = _run(tools, "run_fea_static", **held, mesh_size_mm=20)
    assert coarse["summary"]["peak_stress_mesh_error_percent"] is None
    assert [w for w in coarse["warnings"] if w.startswith("peak_stress_coarse")]
    _states_its_error(_run(tools, "run_fea_static", **held, mesh_size_mm=3), 6 * 400 * 100 / (20 * 10**2))


def _roller(face, axis):
    return {"face": face, "dofs": [axis]}


# Three planes that hold a part at the origin corner without straining it.
CORNER = [_roller("-x", 0), _roller("-y", 1), _roller("-z", 2)]


def test_pulled_bar_gives_force_over_area_and_the_right_safety_factor(tools):
    """Uniform tension is exact on any mesh: sigma = F/A, u = F L / (E A), FoS = yield / sigma."""
    doc = _part(tools, "e2e bar", _box("Bar", (100, 10, 20), (0, 0, 0)))
    by_force = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER,
                    loads=[{"face": "+x", "force": [10000, 0, 0]}])
    by_pressure = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER,
                       loads=[{"face": "+x", "pressure": -50}])
    for out in (by_force, by_pressure):
        summary = out["summary"]
        assert summary["max_von_mises_mpa"] == pytest.approx(50.0, rel=1e-3)
        assert summary["min_fos"] == pytest.approx(5.0, rel=2e-3)
        stretch, thinning = 50 / E * 100, NU * 50 / E * math.hypot(10, 20)
        assert summary["max_disp_mm"] == pytest.approx(math.hypot(stretch, thinning), rel=1e-3)


def test_hole_in_a_pulled_plate(tools):
    """Peak at the hole of a finite plate, d/W = 0.2: Heywood, Ktn = 2 + (1 - d/W)^3 on the net
    section (Peterson's Stress Concentration Factors, chart 4.1)."""
    width, length, hole, thick = 100.0, 200.0, 20.0, 5.0
    doc = _part(tools, "e2e hole", _box("Plate", (length / 2, width / 2, thick), (0, 0, 0)),
                _rod("Hole", hole / 2, thick + 2, z=-1, mode="cut"))
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER,
               loads=[{"face": "+x", "pressure": -40}])
    ratio = hole / width
    peak = 40 / (1 - ratio) * (2 + (1 - ratio) ** 3)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(peak, rel=0.05)
    assert out["summary"]["min_fos"] == pytest.approx(YIELD / peak, rel=0.05)
    _states_its_error(out, peak)


def test_pressurised_tube(tools, tmp_path):
    """Lame, open ends. The highest stress is at the bore, where a safety factor is decided."""
    a, b, p = 20.0, 40.0, 50.0
    doc = _quarter_tube(tools, "e2e tube", a, b, 30)
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER,
               loads=[{"face": _round_face(doc, a), "pressure": p}], vtu_path=str(tmp_path / "t.vtu"))
    ring = (b * b + a * a) / (b * b - a * a)
    hoop = p * ring
    exact = math.sqrt(hoop**2 + hoop * p + p**2)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(exact, rel=0.05)
    assert out["summary"]["min_fos"] == pytest.approx(YIELD / exact, rel=0.05)
    _states_its_error(out, exact)
    points, stress = _field(tmp_path / "t.vtu", "von_mises")
    radius = np.hypot(points[:, 0], points[:, 1])
    rate = p * a * a / (b * b - a * a)
    radial, around = rate * (1 - (b / radius) ** 2), rate * (1 + (b / radius) ** 2)
    theory = np.sqrt(radial**2 - radial * around + around**2)
    # Everywhere through the wall, as a share of the peak.
    assert np.abs(stress - theory).max() < 0.10 * exact
    assert math.sqrt(np.mean((stress - theory) ** 2)) < 0.02 * exact


def test_a_tube_that_shakes_slowly_reads_as_under_its_weight(tools):
    """The bending at its clamped end dies out within two wall thicknesses, so only the forces of the clamp show it."""
    doc = _part(tools, "e2e slow tube", {"op": "add_feature", "feature": {"type": "cylinder", "name": "Tube", "at": [0, 0, 0], "params": {"radius": 15, "height": 60}}},
                {"op": "add_feature", "feature": {"type": "cylinder", "name": "Bore", "at": [0, 0, 0], "mode": "cut", "params": {"radius": 13, "height": 100}}})
    weight = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-z"], body_loads={"gravity_g": [100, 0, 0]}, mesh_size_mm=3)["summary"]
    sine = _run(tools, "run_fea_frequency_response", doc_id=doc, material=STEEL, fixtures=["-z"], base_accel_g=100, excitation_dir=[1, 0, 0],
                sweep_hz=[0.5, 1.0], mesh_size_mm=3)["shaking"]["sine"]
    assert sine["max_von_mises_mpa"] == pytest.approx(weight["max_von_mises_mpa"], rel=0.005)
    assert weight["max_von_mises_mpa"] > 1.5 * weight["max_von_mises_masked_mpa"]


def test_a_shelf_bends_under_its_own_weight(tools):
    """Euler-Bernoulli: stress 3 rho g L^2 / h at the wall, end down by 3 rho g L^4 / (2 E h^2) and a little shear."""
    length, high, g = 300.0, 10.0, 20.0
    doc = _part(tools, "e2e shelf", _box("Bar", (length, 20, high), (0, 0, 0)))
    pull = RHO * 1e-9 * 9806.65  # N/mm3 at 1 g
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-x"], body_loads={"gravity_g": [0, 0, -g]})
    summary = out["summary"]
    assert out["body_load"]["mass_g"] == pytest.approx(length * 20 * high * RHO * 1e-3, rel=1e-6)
    assert out["body_load"]["force_n"] == pytest.approx([0, 0, -g * pull * length * 20 * high], rel=1e-6, abs=1e-6)
    assert summary["max_von_mises_mpa"] == pytest.approx(3 * g * pull * length**2 / high, rel=0.05)
    assert summary["max_disp_mm"] == pytest.approx(1.5 * g * pull * length**4 / (E * high**2), rel=0.01)

    # The supports of a vibration study that shake slowly do the same to it. The two average the elements at a point in
    # another order (von Mises values here, stresses there), so on the default mesh, whose elements are larger than the
    # bar is thick, the peaks are 3 % apart. Both say that it is too coarse.
    fine = {"mesh_fineness": 0.7}
    steady = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-x"],
                  body_loads={"gravity_g": [0, 0, -g]}, **fine)["summary"]
    shaken = _run(tools, "run_fea_frequency_response", doc_id=doc, material=STEEL, fixtures=["-x"], base_accel_g=g,
                  sweep_hz=[0.5, 1.0], **fine)["shaking"]["sine"]
    assert shaken["max_disp_mm"] == pytest.approx(steady["max_disp_mm"], rel=1e-3)
    assert shaken["max_von_mises_mpa"] == pytest.approx(steady["max_von_mises_mpa"], rel=0.01)

    # A motor on its end pulls with its own lever arm, as the same force there does.
    motor = {"face": "+x", "mass_g": 800, "at": [length + 40, 10, 30]}
    with_motor = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-x"],
                      body_loads={"gravity_g": [0, 0, -g], "masses": [motor]})
    as_force = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-x"],
                    loads=[{"face": "+x", "force": [0, 0, -800e-6 * g * 9806.65], "at": motor["at"]}])
    assert with_motor["summary"]["max_disp_mm"] == pytest.approx(
        summary["max_disp_mm"] + as_force["summary"]["max_disp_mm"], rel=0.002)


def test_spinning_ring(tools):
    """Timoshenko, a thin ring that turns about its axis: rho w^2 (3 + nu) / 4 (b^2 + (1 - nu) / (3 + nu) a^2) at the bore."""
    a, b, rpm = 20.0, 40.0, 30000.0
    doc = _quarter_tube(tools, "e2e ring", a, b, 4)
    spin = {"rotation": {"axis": [0, 0, 1], "at": [0, 0, 0], "rpm": rpm}}
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER, body_loads=spin)
    nu = STEEL["nu"]
    exact = RHO * 1e-9 * (rpm * math.pi / 30) ** 2 * (3 + nu) / 4 * (b * b + (1 - nu) / (3 + nu) * a * a)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(exact, rel=0.03)
    assert out["summary"]["min_fos"] == pytest.approx(YIELD / exact, rel=0.03)
    _states_its_error(out, exact)


def test_a_bar_between_two_walls_is_pressed_by_heat(tools, tmp_path):
    """It cannot get longer, so it is pressed with E alpha dT, and free to grow sideways nothing else happens."""
    doc = _part(tools, "e2e hot bar", _box("Bar", (100, 20, 10), (0, 0, 0)))
    walls = [{"face": "-x", "dofs": [0]}, {"face": "+x", "dofs": [0]}, {"face": "-y", "dofs": [1]}, {"face": "-z", "dofs": [2]}]
    steel = {**STEEL, "alpha_per_k": 1.2e-5}
    out = _run(tools, "run_fea_static", doc_id=doc, material=steel, fixtures=walls,
               temperature={"uniform_c": 100, "reference_c": 20})
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(E * 1.2e-5 * 80, rel=1e-3)
    assert out["temperature_load"]["max_c"] == pytest.approx(100)

    # Both ends heated (Carslaw and Jaeger): the walls press with the mean temperature of the bar. Where the temperature
    # curves along the bar, the outside also wants to grow by another amount than the core, from the symmetry planes out.
    heat = {"hot_faces": [{"face": "-x", "temperature": 100}, {"face": "+x", "temperature": 100}],
            "conductivity_w_mk": 50, "specific_heat_j_kgk": 490}
    for end in (40, 2000):
        out = _run(tools, "run_fea_static", doc_id=doc, material=steel, fixtures=walls, vtu_path=str(tmp_path / "heat.vtu"),
                   temperature={**heat, "transient": {"t_end_s": end, "dt_s": end / 200}})
        assert out["temperature_load"]["at_s"] == end
        fade = {n: math.exp(-n * n * math.pi**2 * 50 / (7850 * 490) * end / 0.1**2) for n in (1, 3, 5, 7)}
        mean = 80 * (1 - 8 / math.pi**2 * sum(f / n**2 for n, f in fade.items()))
        curve = 80 * 4 * math.pi / 100**2 * sum(f * n * math.sin(n * math.pi / 2) for n, f in fade.items())
        points, stress = _field(tmp_path / "heat.vtu", "von_mises")
        points -= points.min(axis=0)
        middle = abs(points[:, 0] - 50) < 3
        off_axis = (points[middle, 1]**2 + points[middle, 2]**2) / 2 - (20**2 + 10**2) / 6
        exact = E * 1.2e-5 * (mean + curve * off_axis)
        assert middle.any() and stress[middle] == pytest.approx(exact, abs=0.03 * exact.max())

    # A material known by its name brings a typical expansion, and the reply says that it was assumed.
    named = _run(tools, "run_fea_static", doc_id=doc, material="aluminium 6061-T6", fixtures=walls, temperature={"uniform_c": 30})
    assert "2.35e-05 per K assumed" in json.dumps(named)

    # Without the second wall it only grows, and has no stress.
    free = _run(tools, "run_fea_static", doc_id=doc, material=steel, fixtures=[walls[0], *walls[2:]],
                temperature={"uniform_c": 100})
    assert free["summary"]["max_von_mises_mpa"] < 0.01
    assert free["summary"]["max_disp_mm"] == pytest.approx(1.2e-5 * 80 * math.hypot(100, 20, 10), rel=1e-3)


def test_a_tube_that_is_hot_inside(tools):
    """Timoshenko and Goodier, long tube held in length: T falls with the logarithm of the radius."""
    a, b, rise, alpha = 20.0, 40.0, 60.0, 1.2e-5
    doc = _quarter_tube(tools, "e2e hot tube", a, b, 10)
    heat = {"hot_faces": [{"face": {"of": "face", "surf": "cylinder", "pick": "smallest"}, "temperature": 20 + rise}],
            "cold_faces": [{"face": {"of": "face", "surf": "cylinder", "pick": "largest"}, "temperature": 20}]}
    out = _run(tools, "run_fea_static", doc_id=doc, material={**STEEL, "alpha_per_k": alpha},
               fixtures=[*CORNER, {"face": "top", "dofs": [2]}], temperature=heat)
    load = out["temperature_load"]
    assert (load["min_c"], load["max_c"]) == pytest.approx((20, 20 + rise), abs=0.01)
    log = math.log(b / a)
    around = E * alpha * rise / (2 * (1 - NU) * log) * (1 - 2 * b * b / (b * b - a * a) * log)
    along = NU * around - E * alpha * rise
    exact = math.sqrt(around**2 + along**2 - around * along)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(exact, rel=0.03)
    _states_its_error(out, exact)


def test_heat_that_means_nothing_is_refused(tools):
    doc = _part(tools, "e2e cold", _box("Bar", (100, 20, 10), (0, 0, 0)))
    for heat, material, says in (
            ({"uniform_c": 20}, "steel", "nothing expands"), ({"celsius": 50}, "steel", "celsius"),
            ({"uniform_c": 50, "loads": [{"face": "+x", "flux_w_m2": 5}]}, "steel", "either"),
            ({"uniform_c": 50}, {**STEEL, "name": "unobtainium"}, "alpha_per_k"),
            ({"uniform_c": 50}, {**STEEL, "alpha_per_k": 12}, "per degree")):
        out = json.loads(tools["run_fea_static"](doc_id=doc, material=material, fixtures=["-x"], temperature=heat))
        assert not out["ok"] and says in out["error"], out


def test_body_loads_that_do_nothing_are_refused(tools):
    doc = _part(tools, "e2e no pull", _box("Bar", (100, 20, 10), (0, 0, 0)))
    for loads, says in (({"gravity_g": [0, 0, 0]}, "not zero"), ({"masses": [{"face": "+x", "mass_g": 5}]}, "not zero"),
                        ({"gravity": [0, 0, -1]}, "gravity"), ({"rotation": {"axis": [0, 0, 1], "rpm": 0}}, "rpm must be > 0")):
        out = json.loads(tools["run_fea_static"](doc_id=doc, material=STEEL, fixtures=["-x"], body_loads=loads))
        assert out["ok"] is False and says in json.dumps(out), out
    light = {k: v for k, v in STEEL.items() if k != "density_g_cm3"}
    out = json.loads(tools["run_fea_static"](doc_id=doc, material=light, fixtures=["-x"], body_loads={"gravity_g": [0, 0, -1]}))
    assert out["ok"] is False and "density" in out["error"], out


def test_twisted_round_shaft(tools, tmp_path):
    """tau = 16 T / (pi d^3); von Mises is sqrt(3) times that. Read away from the clamp."""
    d, length, torque = 20.0, 120.0, 100000.0
    doc = _part(tools, "e2e shaft", _rod("Shaft", d / 2, length))
    _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["bottom"],
         loads=[{"face": "top", "moment": [0, 0, torque]}], vtu_path=str(tmp_path / "s.vtu"))
    points, stress = _field(tmp_path / "s.vtu", "von_mises")
    middle = np.abs(points[:, 2] - length / 2) < length / 5
    exact = math.sqrt(3) * 16 * torque / (math.pi * d**3)
    assert stress[middle].max() == pytest.approx(exact, rel=0.05)


def test_first_frequencies_of_a_clamped_bar(tools):
    """Bending about both axes, Euler-Bernoulli: f = 1.8751^2 / (2 pi L^2) sqrt(E I / (rho A)).
    Shear, which it leaves out, lowers these two by well under 2 %."""
    length, wide, high = 200.0, 20.0, 10.0
    doc = _part(tools, "e2e modal", _box("Bar", (length, wide, high), (0, 0, 0)))
    out = _run(tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=2)
    speed = math.sqrt(E / (RHO * 1e-9))  # mm/s
    for got, depth in zip(_frequencies(out), (high, wide)):
        turn = depth / math.sqrt(12)
        thin = 1.8751**2 / (2 * math.pi * length**2) * speed * turn
        assert got == pytest.approx(thin, rel=0.02)


def test_stress_of_a_bar_whose_support_shakes(tools):
    """Euler-Bernoulli: for one g the clamp carries 3 rho g L^2 / h, of which the first mode has 2.672.
    At its resonance that share is 1 / (2 zeta) times as high, a quarter of a cycle late."""
    length, high, zeta, level = 200.0, 10.0, 0.02, 2.0
    doc = _part(tools, "e2e shaken", _box("Bar", (length, 20, high), (0, 0, 0)))
    unit = RHO * 1e-9 * 9806.65 * length**2 / high  # MPa
    first = _frequencies(_run(tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=1))[0]
    density = 0.01
    out = _run(tools, "run_fea_frequency_response", doc_id=doc, fixtures=["-x"], zeta=zeta, base_accel_g=level,
               material=STEEL | {"ultimate_mpa": 400.0, "endurance_mpa": 200.0}, sweep_hz=[20, 2000],
               psd_breakpoints=[[20, density], [2000, density]], vibration_spec={"min_safety_factor": 1.5})
    sine, random = out["shaking"]["sine"], out["shaking"]["random"]
    exact = level * unit * math.hypot(3 - 2.672, 2.672 / (2 * zeta))
    assert sine["peak_stress_hz"] == pytest.approx(first, rel=0.01)
    assert sine["peak_at_fixed_face"] is True
    assert sine["max_von_mises_mpa"] == pytest.approx(exact, rel=0.05)
    assert sine["min_fos"] == pytest.approx(YIELD / exact, rel=0.05)
    machined = 200 * 0.85 * 4.51 * 400**-0.265
    assert sine["endurance_fos"] == pytest.approx(machined / exact, rel=0.05)
    # Miles: the mean square of a mode in a flat spectrum. The other modes add little.
    miles = 3 * unit * 2.672 * math.sqrt(math.pi / 2 * first * density / (2 * zeta))
    assert random["max_von_mises_mpa"] == pytest.approx(miles, rel=0.05)
    assert "von_mises" not in sine and "movement" not in sine
    assert out["verdict"]["passed"] is True, out["verdict"]


def _rainflow(stress):
    """Half the range of every cycle in a history (ASTM E1049, its rests as whole cycles)."""
    turns = stress[1:-1][np.diff(np.sign(np.diff(stress))) != 0].tolist()
    stack, out = [], []
    for value in turns:
        stack.append(value)
        while len(stack) >= 4 and abs(stack[-1] - stack[-2]) >= abs(stack[-2] - stack[-3]) <= abs(stack[-3] - stack[-4]):
            out.append(abs(stack[-2] - stack[-3]) / 2)
            del stack[-3:-1]
    return np.array(out + [abs(a - b) / 2 for a, b in zip(stack, stack[1:])])


def test_how_long_a_bar_lasts_under_random_vibration(tools):
    """The stress at the clamp of an Euler-Bernoulli beam, moment by moment for ten minutes, its cycles counted one by one
    and their damage added (Miner)."""
    length, high, zeta, density, ultimate, endurance = 200.0, 10.0, 0.02, 0.04, 400.0, 130.0
    doc = _part(tools, "e2e tired", _box("Bar", (length, 20, high), (0, 0, 0)))
    study = dict(doc_id=doc, fixtures=["-x"], zeta=zeta, psd_breakpoints=[[20, density], [2000, density]],
                 material=STEEL | {"ultimate_mpa": ultimate, "endurance_mpa": endurance})
    out = _run(tools, "run_fea_frequency_response", **study, duration_s=60, vibration_spec={"min_life_factor": 4})
    random = out["shaking"]["random"]

    rate, seconds = 16384, 600
    hz = np.fft.rfftfreq(rate * seconds, 1 / rate)
    unit = RHO * 1e-9 * 9806.65 * length**2 / high  # MPa for one g
    first = 1.8751**2 / (2 * math.pi * length**2) * math.sqrt(E * high**2 / 12 / (RHO * 1e-9))
    # What each mode carries of the 3 units under a steady pull, 24 gamma / kL^2: the rest follows the supports.
    answer = np.full(hz.shape, 3.0, complex)
    for root, share in ((1.8751, 2.672), (4.6941, 0.236)):
        r = hz / (first * (root / 1.8751) ** 2)
        answer += share * (1 / (1 - r * r + 2j * zeta * r) - 1)
    rng = np.random.default_rng(5)
    noise = (rng.normal(size=hz.size) + 1j * rng.normal(size=hz.size)) * np.sqrt(density * rate * rate * seconds / 4)
    noise[(hz < 20) | (hz > 2000)] = 0
    stress = np.fft.irfft(noise * answer * unit, rate * seconds)
    assert random["rms_von_mises_mpa"] == pytest.approx(stress.std(), rel=0.05)

    machined = endurance * 0.85 * 4.51 * ultimate**-0.265
    k = 3 / math.log10(0.9 * ultimate / machined)
    exact = seconds / np.sum((_rainflow(stress) / machined) ** k / 1e6)
    # A stress 5 % off changes the life by a third.
    assert 0.6 * exact < random["life_s"] < 1.25 * exact
    assert random["life_factor"] == pytest.approx(random["life_s"] / 60, rel=1e-3)
    assert out["verdict"]["passed"] is (random["life_factor"] >= 4)
    refused = json.loads(tools["run_fea_frequency_response"](**{**study, "psd_breakpoints": None}, duration_s=60))
    assert not refused["ok"] and "duration_s" in refused["error"]

    # The same bar in three sweeps of a sine: at every frequency the cycles made there take their share.
    study["psd_breakpoints"] = None
    level = 6.0
    out = _run(tools, "run_fea_frequency_response", **study, sweep_hz=[20, 2000], base_accel_g=level, sweep_oct_min=2, sweeps=3,
               vibration_spec={"min_life_factor": 4})
    sine = out["shaking"]["sine"]
    band = (hz >= 20) & (hz <= 2000)
    taken = np.sum((level * unit * np.abs(answer[band]) / machined) ** k / 1e6) * hz[1] * 60 / (2 * math.log(2))
    assert 0.7 / taken < sine["life_sweeps"] < 1.4 / taken
    assert sine["life_factor"] == pytest.approx(sine["life_sweeps"] / 3, rel=1e-3)
    assert out["verdict"]["passed"] is (sine["life_factor"] >= 4)

    # And both in one study: they tire the clamp together, with what another test took of it.
    out = _run(tools, "run_fea_frequency_response", **study | {"psd_breakpoints": [[20, density], [2000, density]]}, sweep_hz=[20, 2000],
               base_accel_g=level, sweep_oct_min=2, sweeps=3, duration_s=60, life_used=0.05, vibration_spec={"min_life_factor": 4})
    all_of_it = 3 / sine["life_sweeps"] + 60 / random["life_s"]
    assert out["shaking"]["life"]["used"] == pytest.approx(all_of_it, rel=0.02)
    assert out["verdict"]["checks"][0]["actual"] == pytest.approx(1 / (all_of_it + 0.05), rel=0.02)
    for wrong, says in (({"sweeps": 2}, "sweep_oct_min"), ({"sweep_oct_min": 2, "sweep_hz": [40]}, "band")):
        refused = json.loads(tools["run_fea_frequency_response"](**study, **wrong))
        assert not refused["ok"] and says in refused["error"], refused


def test_a_bar_tested_along_three_axes_in_one_run(tools):
    """As three studies, one per axis: the same numbers, the wear of all three added up, every axis judged."""
    doc = _part(tools, "e2e three axes", _box("Bar", (200.0, 20.0, 10.0), (0, 0, 0)))
    study = {"doc_id": doc, "fixtures": ["-x"], "sweep_hz": [20, 2000], "base_accel_g": 6.0, "sweep_oct_min": 2, "n_modes": 8,
             "psd_breakpoints": [[20, 0.05], [2000, 0.05]], "duration_s": 60,
             "material": STEEL | {"ultimate_mpa": 400.0, "endurance_mpa": 200.0},
             "vibration_spec": {"min_safety_factor": 1.0, "min_life_factor": 4}}
    alone = [_run(tools, "run_fea_frequency_response", **study, excitation_dir=d) for d in ("x", "y", "z")]
    out = _run(tools, "run_fea_frequency_response", **study, excitation_dir="xyz")
    assert [a["name"] for a in out["shaking"]["axes"]] == ["X", "Y", "Z"]
    for i, one in enumerate(alone):
        for kind in ("sine", "random"):
            assert out["shaking"]["axes"][i][kind]["max_von_mises_mpa"] == pytest.approx(one["shaking"][kind]["max_von_mises_mpa"], rel=1e-5)
        assert out["harmonic"]["axes"][i]["peak_accel_g"] == pytest.approx(one["harmonic"]["peak_accel_g"], rel=1e-5)
        assert out["random"]["axes"][i]["total_grms"] == pytest.approx(one["random"]["total_grms"], rel=1e-5)
    assert out["shaking"]["sine"]["direction"] == [0, 0, 1]  # the soft way
    life, used = out["shaking"]["life"], [one["shaking"]["life"]["used"] for one in alone]
    assert max(used) * 0.9999 < life["used"] < sum(used) * 1.0001
    checks = [(c["check"], c.get("axis")) for c in out["verdict"]["checks"]]
    assert sorted(checks, key=str) == sorted([("min_safety_factor", a) for a in "XYZ"] + [("min_life_factor", None)], key=str)
    assert next(c["actual"] for c in out["verdict"]["checks"] if c["check"] == "min_life_factor") == life["life_factor"]


def test_a_bar_that_shakes_under_a_steady_load(tools):
    """The clamp carries both: 6 F L / (b h^2) of the load, and what the shaking adds. Goodman takes the first,
    as a share of the ultimate strength, off the endurance limit."""
    length, wide, high, force = 200.0, 20.0, 10.0, 150.0
    doc = _part(tools, "e2e shaken loaded", _box("Bar", (length, wide, high), (0, 0, 0)))
    study = {"doc_id": doc, "fixtures": ["-x"], "sweep_hz": [20, 2000], "base_accel_g": 2.0,
             "psd_breakpoints": [[20, 0.01], [2000, 0.01]], "material": STEEL | {"ultimate_mpa": 400.0, "endurance_mpa": 200.0}}
    light = _run(tools, "run_fea_frequency_response", **study)["shaking"]
    out = _run(tools, "run_fea_frequency_response", **study, loads=[{"face": "+x", "force": [0, 0, -force]}])
    steady = 6 * force * length / (wide * high**2)
    assert out["steady_load"]["force_n"] == pytest.approx([0, 0, -force], rel=1e-6, abs=1e-6)
    for kind in ("sine", "random"):
        alone, both = light[kind], out["shaking"][kind]
        assert "peak_parts_mpa" not in alone
        assert both["peak_parts_mpa"]["steady"] == pytest.approx(steady, rel=0.05)
        assert both["peak_parts_mpa"]["shaking"] == pytest.approx(alone["max_von_mises_mpa"], rel=0.02)
        assert both["max_von_mises_mpa"] == pytest.approx(steady + alone["max_von_mises_mpa"], rel=0.05)
        assert both["min_fos"] == pytest.approx(YIELD / (steady + alone["max_von_mises_mpa"]), rel=0.05)
        assert both["endurance_fos"] == pytest.approx(alone["endurance_fos"] * (1 - steady / 400.0), rel=0.05)
        assert both["max_disp_mm"] == pytest.approx(alone["max_disp_mm"], rel=0.02)

    # Its own weight loads it too, and a motor on its end pulls and swings.
    motor = {"face": "+x", "mass_g": 300}
    heavy = _run(tools, "run_fea_frequency_response", **study, body_loads={"gravity_g": [0, 0, -1]}, masses=[motor])
    weight = RHO * 1e-6 * length * wide * high * 9.80665
    assert heavy["steady_load"]["force_n"][2] == pytest.approx(-(weight + 0.3 * 9.80665), rel=1e-4)
    assert heavy["freqs_hz"][0] < 0.8 * _frequencies(_run(
        tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=1))[0]


def test_shaking_that_breaks_a_bar_says_so(tools):
    doc = _part(tools, "e2e shaken hard", _box("Bar", (200, 20, 10), (0, 0, 0)))
    study = {"doc_id": doc, "fixtures": ["-x"], "sweep_hz": [20, 2000],
             "material": STEEL | {"ultimate_mpa": 400.0, "endurance_mpa": 200.0}}
    cracks = _run(tools, "run_fea_frequency_response", **study, base_accel_g=10)
    assert cracks["shaking"]["sine"]["endurance_fos"] < 1 < cracks["shaking"]["sine"]["min_fos"]
    assert any(w.startswith("cracks_while_shaking:") for w in cracks["warnings"]), cracks["warnings"]
    yields = _run(tools, "run_fea_frequency_response", **study, base_accel_g=30)
    assert yields["shaking"]["sine"]["min_fos"] < 1
    assert any(w.startswith("yields_while_shaking:") for w in yields["warnings"]), yields["warnings"]


def _frequencies(out) -> list[float]:
    found = out.get("freqs_hz") or out.get("frequencies_hz") or out.get("summary", {}).get("freqs_hz")
    assert found, out
    return found


def test_buckling_load_of_a_clamped_column(tools):
    """Euler, one end free: P = pi^2 E I / (4 L^2)."""
    length, wide, high = 200.0, 20.0, 10.0
    doc = _part(tools, "e2e column", _box("Column", (length, wide, high), (0, 0, 0)))
    out = _run(tools, "run_fea_buckling", doc_id=doc, material=STEEL, fixtures=["-x"],
               load=[{"face": "+x", "force": [-1000, 0, 0]}], n_modes=1)
    exact = math.pi**2 * E * wide * high**3 / 12 / (4 * length**2)
    assert out["critical_load_n"] == pytest.approx(exact, rel=0.02)
    assert out["critical_load_factor"] == pytest.approx(exact / 1000, rel=0.02)


@pytest.mark.parametrize(("height", "factor"), [(200.0, 0.740174), (100.0, 1.159658), (-100.0, 6.045275)])
def test_a_load_above_a_column_buckles_it_sooner(tools, height, factor):
    """Timoshenko and Gere: a load on a rigid arm of height h above the free end buckles the column at
    P = factor E I / L^2, with factor = x^2 and cos(x) = x h / L sin(x). At the end itself it is 2.467."""
    length, side = 200.0, 10.0
    x = math.sqrt(factor)
    assert math.cos(x) == pytest.approx(x * height / length * math.sin(x), abs=1e-5)
    doc = _part(tools, "e2e arm", _box("Column", (side, side, length), (-side / 2, -side / 2, 0)))
    out = _run(tools, "run_fea_buckling", doc_id=doc, material=STEEL, fixtures=["bottom"], n_modes=1,
               load=[{"face": "top", "force": [0, 0, -1000], "at": [0, 0, length + height]}])
    assert out["critical_load_n"] == pytest.approx(factor * E * side**4 / 12 / length**2, rel=0.015)


def test_outside_pressure_that_crushes_a_tube(tools):
    """R. von Mises (1914), for a tube of middle radius r whose ends stay round, the lowest over the
    number of waves n round it. It lets the ends tilt; clamping them stiffens the lengthwise half-wave,
    the first term, by at most (4.73 / pi)^4. The pressure is that of a fluid: it turns with the wall."""
    r, wall, length = 25.0, 3.0, 300.0
    doc = _part(tools, "e2e crushed", _rod("Tube", r + wall / 2, length),
                _rod("Bore", r - wall / 2, length + 2, z=-1, mode="cut"))

    def crushes(n, ends):
        a = (n * length / (math.pi * r)) ** 2
        return (ends * E * wall / r / ((n * n - 1) * (1 + a) ** 2)
                + E * (wall / r) ** 3 / (12 * (1 - NU**2)) * (n * n - 1 + (2 * n * n - 1 - NU) / (1 + a)))

    study = dict(doc_id=doc, material=STEEL, fixtures=["bottom", "top"], n_modes=1,
                 load=[{"face": _round_face(doc, r + wall / 2), "pressure": 10.0}])
    out = _run(tools, "run_fea_buckling", **study)
    low, high = (min(crushes(n, ends) for n in range(2, 12)) for ends in (1.0, (4.73 / math.pi) ** 4))
    assert low < out["critical_pressure_mpa"] < high
    assert out["critical_pressure_mpa"] == pytest.approx(10.0 * out["critical_load_factor"])
    assert out["pressure_direction"] == "turns_with_surface"
    assert out["critical_load_n"] is None  # the pressure pushes from all sides, so no force describes it
    assert out["mesh_error_percent"] < 3.0
    assert not any("mesh_too_coarse" in w for w in out.get("warnings") or [])

    coarse = _run(tools, "run_fea_buckling", **study, size_mm=20.0)
    assert coarse["critical_pressure_mpa"] > 1.02 * out["critical_pressure_mpa"]
    assert any(w.startswith("mesh_too_coarse:") for w in coarse["warnings"])


def _free_end_share(radius, wall, height, nu=0.3) -> float:
    """Load at which a pressed tube buckles that is clamped at one end and free at the other, over 2 sqrt(D E t) / R.

    Donnell's equations: w = sum c_i e^(p_i x) cos(n y / R), with (p^2 - k^2)^4 + 2 L p^2 (p^2 - k^2)^2 + p^4 = 0 for the eight p
    and lengths in (D R^2 / (E t))^(1/4). Nothing holds the free end: no moment, no shear beside the load's own, which keeps its
    direction, and no forces along the wall. The other end neither moves nor turns."""
    poly = np.polynomial.Polynomial
    unit = math.sqrt(radius * wall) / (12 * (1 - nu**2)) ** 0.25
    tall = height / unit

    def misfit(share, k):
        q = poly([-k * k, 1.0])
        root = np.sqrt((q**4 + poly([0.0, 2.0 * share]) * q**2 + poly([0.0, 0.0, 1.0])).roots().astype(complex))
        p, near = np.concatenate([-root, root]), np.arange(8) < 4  # four fade away from the free end, four from the clamp
        force = p**2 / (p**2 - k * k) ** 2
        free = np.array([p**2 - nu * k * k, p**3 - (2 - nu) * k * k * p + 2 * share * p, force, force * p])
        held = np.array([p**0, p, force * (p**2 + nu * k * k), force * (p**3 - (2 + nu) * k * k * p)])
        rows = np.vstack([free * np.exp(np.where(near, 0, -p * tall)), held * np.exp(np.where(near, p * tall, 0))])
        return np.linalg.svd(rows / np.abs(rows).max(axis=0), compute_uv=False)[-1]

    found, likely = [], 0.31 * radius / unit
    for waves in range(int(0.7 * likely), int(1.5 * likely) + 1):
        k, shares = waves * unit / radius, np.linspace(0.34, 0.5, 161)
        for _ in range(5):  # the misfit is zero where the eight conditions have a common solution
            best = int(np.argmin([misfit(share, k) for share in shares]))
            shares = np.linspace(shares[max(best - 1, 0)], shares[min(best + 1, len(shares) - 1)], 21)
        if misfit(shares[10], k) < 1e-5:
            found.append(shares[10])
    return min(found)


@pytest.mark.parametrize("flange, little_memory", [(False, False), (True, False), (True, True)])
def test_a_very_thin_tube_buckles_first_at_its_free_end(tools, monkeypatch, flange, little_memory):
    # Nachbar and Hoff, Quarterly of Applied Mathematics 20 (1962): 0.38 where the other end is far away.
    assert _free_end_share(1.0, 1 / 2000, 1.0) == pytest.approx(0.380, abs=0.002)
    # Wall 1/300 of the radius, at the element size that Chudware picks. Tubes this thin once took minutes to mesh, or had no mesh at all.
    # That size gets larger where the computer has little free memory, and the stated error grows with it.
    if little_memory:
        monkeypatch.setenv("CHUDWARE_MEM_CAP_GB", "3")
    radius, wall, height, area = 150.0, 0.5, 45.0, 2 * math.pi * 150.0 * 0.5
    foot = [_rod("Flange", radius + 10.0, 8.0, -8.0, "add")] if flange else []
    doc = _part(tools, f"thin tube {flange} {little_memory}", _rod("Body", radius + wall / 2, height), *foot,
                _rod("Bore", radius - wall / 2, height + 20.0, -10.0, "cut"))
    out = _run(tools, "run_fea_buckling", doc_id=doc, fixtures=["-z"], n_modes=1, load=[{"face": "+z", "force": [0, 0, -area]}],
               material={"E_mpa": 7e4, "nu": 0.3, "yield_mpa": 250.0})
    theory = _free_end_share(radius, wall, height) * 7e4 * wall / (radius * math.sqrt(3 * (1 - 0.3**2)))
    off = out["critical_load_factor"] / theory - 1
    assert -0.005 < off < out["mesh_error_percent"] / 100
    coarser = flange and out["n_dof"] < 300_000  # 337,590 with enough memory. The plain tube keeps its size down to 3 GB
    assert off < (0.03 if coarser else 0.02), out["mesh_error_percent"]
    assert coarser or not little_memory


def _cone(name, low, high, height, mode="new"):
    return {"op": "add_feature", "feature": {"type": "cone", "name": name, "mode": mode, "at": [0, 0, height / 2],
                                             "params": {"radius1": low, "radius2": high, "height": height}}}


def _ball(name, radius, mode="new"):
    return {"op": "add_feature", "feature": {"type": "sphere", "name": name, "mode": mode, "at": [0, 0, 0], "params": {"radius": radius}}}


def _thin_cone(tools, name, low, high, height, wall) -> str:
    half = wall / 2 * math.hypot(1, (low - high) / height)  # across the axis
    return _part(tools, name, _cone("Body", low + half, high + half, height), _cone("Bore", low - half, high - half, height, "cut"))


def _thin_dome(tools, name, radius, wall) -> str:
    return _part(tools, name, _ball("Body", radius + wall / 2), _ball("Bore", radius - wall / 2, "cut"),
                 _box("Below", (4 * radius, 4 * radius, 2 * radius), (-2 * radius, -2 * radius, -2 * radius), "cut"))


ALUMINIUM = {"E_mpa": 7e4, "nu": 0.3, "yield_mpa": 5000.0}


def test_pressure_in_a_thin_can_stays_on_its_inside(tools):
    """Elements 12 times as wide as the floor is thick once took the pressure on both of its sides, and it all but cancelled: 0.04 mm instead of 1.37."""
    doc = _part(tools, "thin can", _rod("Body", 50.25, 60), _rod("Bore", 49.75, 60, 0.5, "cut"))
    moved = {}
    for size in (3, 6):
        out = _run(tools, "run_fea_static", doc_id=doc, material=ALUMINIUM, fixtures=["+z"], mesh_size_mm=size,
                   loads=[{"face": {"near": [0, 0, 0.5]}, "pressure": 0.01}])
        loaded, = out["mesh_quality"]["pressure_area"]
        assert loaded["coverage"] == pytest.approx(1, abs=0.01)
        assert loaded["applied_force_n"][2] == pytest.approx(-0.01 * math.pi * 49.75**2, rel=0.01)
        moved[size] = out["summary"]["max_disp_mm"]
    assert moved[6] == pytest.approx(moved[3], rel=0.2)


@pytest.mark.parametrize("joint", ["standing", "standing with friction", "bolted", "bolted with friction", "stopped"])
def test_parts_that_touch_or_are_bolted_say_when_they_buckle(tools, joint):
    """Stress from tight bolts and from before a gap closes does not grow with the load. At the stated number of times the load the factor must be 1."""
    steel, setup = {"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 5000}, {"max_gap_mm": 0.2, "mesh_size_mm": 3}
    if joint.startswith("standing"):  # a loose post on a plate, against one that is rigid below
        doc, top, load = _part(tools, f"{joint} post", _box("Base", (60, 60, 20), (-30, -30, -10)), _box("Post", (20, 20, 300), (-10, -10, 10))), [0, 0, 310], 2e4
        setup = {"fixtures": ["-z"], "max_gap_mm": 0.1}
    elif joint.startswith("bolted"):
        holes = [{"op": "add_feature", "feature": {"type": "cylinder", "name": f"Hole {i}", "mode": "cut", "at": [x, 0, z], "params": {"radius": 2.75, "height": 30}}}
                 for i, (x, z) in enumerate([(-13, 4), (13, 4), (-13, 11), (13, 11)])]
        doc = _part(tools, f"{joint} post", _box("Base", (40, 14, 8), (-20, -7, 0)), *holes[:2], _box("Flange", (40, 14, 6), (-20, -7, 8)), *holes[2:],
                    _box("Post", (8, 8, 120), (-4, -4, 14), "add"))
        setup = {"fixtures": [{"near": [0, 0, 0]}], "mesh_size_mm": 8, "interface_size_mm": 5,
                 "bolts": [{"head": [x, 0, 14], "nut": [x, 0, 0], "size": "M5", "grade": "8.8"} for x in (-13, 13)]}
        top, load = [0, 0, 134], 3000
    else:  # the post leans until its cap meets a stop
        doc = _part(tools, "post and stop", _box("Foot A", (20, 20, 10), (-30, -10, -5)), _box("Post", (6, 6, 150), (-23, -3, 5), "add"), _box("Cap", (60, 12, 8), (-35, -6, 155), "add"),
                    _box("Foot B", (20, 20, 10), (5, -10, -5)), _box("Stop", (8, 8, 149.95), (11, -4, 5), "add"))
        setup["fixtures"], top, load = [{"near": [-20, 0, -5]}, {"near": [15, 0, -5]}], [-5, 0, 163], 1500

    if "friction" in joint:  # so little that all points under the post slide
        setup["friction"] = 0.05 if joint.startswith("standing") else 0.2

    def study(times):
        return _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material=steel, load=[{"face": {"near": top}, "force": [0, 0, -times * load]}], **setup))

    first = study(1)
    factor = first["summary"]["buckling_load_factor"]
    assert any(text.startswith("near_buckling") for text in first["warnings"])
    if joint.startswith("standing"):
        assert 0.93 * math.pi**2 * 2e5 * 20**4 / 12 / 4 / 300**2 < factor * load < math.pi**2 * 2e5 * 20**4 / 12 / 4 / 300**2
    then = study(1.01 * factor)
    assert then["summary"]["buckling_load_factor"] == pytest.approx(1 / 1.01, abs=0.005)
    assert then["summary"]["min_fos"] is None
    assert any(text.startswith("buckles_under_this_load") for text in then["warnings"])


def test_friction_decides_how_a_loose_post_buckles(tools):
    """A post between a base and a block that can only move down: 4 pi^2 E I / L^2 where its ends stick, a quarter of that where they slide. The joints give, so both are lower."""
    load, side, length = 3e4, 10, 200
    parts = lambda mode: [_box("Base", (40, 40, 10), (-20, -20, -10)), _box("Post", (side, side, length), (-side / 2, -side / 2, 0), mode), _box("Block", (40, 40, 10), (-20, -20, length), mode)]
    setup = {"fixtures": [{"near": [0, 0, -10]}, {"face": {"near": [20, 0, length + 5]}, "dofs": [0]}, {"face": {"near": [0, 20, length + 5]}, "dofs": [1]}],
             "load": [{"face": "+z", "force": [0, 0, -load]}], "material": {"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 5000}}
    slides = math.pi**2 * 2e5 * side**4 / 12 / length**2 / load
    solid = _run(tools, "run_fea_buckling", doc_id=_part(tools, "post in one piece", *parts("add")), **setup)["load_factors"][0]
    doc = _part(tools, "post between blocks", *parts("new"))
    study = lambda **more: _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, max_gap_mm=0.1, mesh_size_mm=4, **setup, **more))
    free = study()["summary"]["buckling_load_factor"]
    assert 0.85 * slides < free < slides
    for friction in (0.05, 0.3):  # with the lower one all points under the post slide
        out = study(friction=friction)
        assert out["summary"]["buckling_load_factor"] == pytest.approx(solid, rel=0.03)
        assert out["summary"]["buckling_load_factor_without_friction"] == pytest.approx(free, rel=0.01)
        assert any(text.startswith("held_by_friction") for text in out["warnings"])


@pytest.mark.parametrize("load", [1000, 12000])
def test_a_loose_block_that_can_slide_off_is_not_taken_for_buckling(tools, load):
    """A block lies loose on a post and carries the load. It can slide, which the study says apart. The post buckles as one with the block on it, at 0.25 pi^2 E I / L^2."""
    side, length = 10, 200
    doc = _part(tools, f"loose block on a post {load}", _box("Post", (side, side, length), (0, 0, 0)), _box("Block", (side, side, side), (0, 0, length)))
    out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, max_gap_mm=0.1, mesh_size_mm=4, fixtures=["-z"], load=[{"face": "+z", "force": [0, 0, -load]}],
                                      material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 2000}))
    exact = math.pi**2 * 2e5 * side**4 / 12 / (4 * (length + side)**2) / load
    assert out["summary"]["buckling_load_factor"] == pytest.approx(exact, rel=0.02)
    assert (out["summary"]["min_fos"] is None) == (exact < 1)


@pytest.mark.parametrize("gap, helped", [(0.1, False), (0.03, True)])
def test_a_post_buckles_before_its_sleeve_takes_the_load(tools, gap, helped):
    """The cap of a post comes to rest on a sleeve. Under a load a mm above its end a post of length L buckles where k a tan(k L) = 1, P = k^2 E I."""
    load, side, length, cap = 1e4, 8, 200, 10
    sleeve = [_box("Sleeve", (30, 30, length - gap), (-15, -15, 0)),
              {"op": "add_feature", "feature": {"type": "box", "name": "Bore", "mode": "cut", "centered": True, "at": [0, 0, 100], "params": {"length": 16, "width": 16, "height": 300}}}]
    doc = _part(tools, f"post in a sleeve {gap}", *sleeve, _box("Post", (side, side, length), (-side / 2, -side / 2, 0)), _box("Cap", (30, 30, cap), (-15, -15, length), "add"))
    out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 2000}, max_gap_mm=0.2, mesh_size_mm=4,
                                      fixtures=[{"near": [0, 0, 0]}, {"near": [12, 0, 0]}], load=[{"face": "+z", "force": [0, 0, -load]}]))
    low, high = 0.0, math.pi / 2 / length
    for _ in range(60):
        k = (low + high) / 2
        low, high = (k, high) if k * cap * math.tan(k * length) < 1 else (low, k)
    alone = low**2 * 2e5 * side**4 / 12 / load
    assert (alone < gap * 2e5 * side**2 / length / load) == (not helped)  # the load that closes the gap
    if helped:
        assert out["summary"]["buckling_load_factor"] > 10 and out["summary"]["min_fos"] > 1
        return
    assert out["summary"]["buckling_load_factor"] == pytest.approx(alone, rel=0.02)
    assert out["summary"]["min_fos"] is None
    assert any(text.startswith("buckles_under_this_load") and "before it gets help" in text for text in out["warnings"])


@pytest.mark.parametrize("pull, cycle, times", [(-1, "reversed", 1), (1, "reversed", 1), (1, "zero_based", None), (1, {"load_type": "ratio", "load_ratio": -0.4}, 0.4)])
def test_a_load_cycle_says_when_either_end_buckles_the_part(tools, pull, cycle, times):
    """Euler for a post that is pulled and pushed. A load that only pulls never buckles it."""
    side, length, load = 10, 300, 7000
    euler = math.pi**2 * 2e5 * side**4 / 12 / (4 * length**2)
    cycle = cycle if isinstance(cycle, dict) else {"load_type": cycle}
    out = _run(tools, "run_fea_fatigue", doc_id=_part(tools, f"pulled and pushed {pull} {cycle}", _box("Post", (side, side, length), (0, 0, 0))), fixtures=["-z"],
               material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 250, "ultimate_mpa": 400, "endurance_mpa": 200},
               loads=[{"face": "+z", "force": [0, 0, pull * load]}], kf=1.0, **cycle)
    said = [text for text in out.get("warnings", []) if "buckl" in text.split(":")[0]]
    if times is None:
        assert not said and out["regime"] != "not_valid"
        return
    factor = euler / (times * load)
    warning, = said
    assert float(re.search(r"at ([\d.]+) times", warning).group(1)) == pytest.approx(factor, rel=0.01)
    assert warning.startswith("buckles_under_this_load" if factor <= 1 else "near_buckling")
    assert (out["regime"] == "not_valid") == (factor <= 1)


@pytest.mark.parametrize("length", [200, 300, 500])
def test_a_post_that_yields_says_when_it_buckles(tools, length):
    """Rankine's rule for yielding and buckling together against column curve c of EN 1993-1-1."""
    load, side, metal = 5e4, 20, {"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 250}
    out = _run(tools, "run_fea_static", doc_id=_part(tools, f"yielding post {length}", _box("Post", (side, side, length), (0, 0, 0))), material=metal,
               fixtures=["-z"], loads=[{"face": "+z", "force": [0, 0, -load]}], plasticity=True)
    buckles, yields = math.pi**2 * 2e5 * side**4 / 12 / (4 * length**2) / load, side**2 * 250 / load
    assert out["summary"]["buckling_load_factor"] == pytest.approx(buckles, rel=0.01)
    slender = math.sqrt(yields / buckles)
    by = 0.5 * (1 + 0.49 * (slender - 0.2) + slender**2)
    allowed = yields / (by + math.sqrt(by**2 - slender**2))
    warning, = [text for text in out["warnings"] if "Rankine" in text]
    together = float(warning.split("at about ")[1].split()[0])
    assert 0.9 * allowed < together < 1.03 * allowed
    assert (out["summary"]["min_fos"] is None) == (allowed < 1) == warning.startswith("buckles_under_this_load")


# Exact answers for large movements: von Karman's equations for the round plate and the strip, the elastica for the arm, each solved to five
# digits. Linear theory gives 0.5332, 1.600, 1.422, 7.109 and 25.00 mm.
@pytest.mark.parametrize("part, load, exact_mm, within, pull_n", [
    ("plate", 0.1, 0.4745, 0.02, None), ("plate", 0.3, 1.0142, 0.05, None), ("strip", 0.1, 0.8969, 0.02, 863.4), ("strip", 0.5, 1.9271, 0.02, 4041.8),
    ("arm", 5, 23.56, 0.02, None), ("arm", 1, None, None, None)])
def test_a_thin_part_says_how_far_it_really_moves(tools, part, load, exact_mm, within, pull_n):
    steel = {"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}
    if part == "plate":  # radius 50, 1 mm thick, held all around
        doc = _part(tools, "round plate", _rod("Plate", 50, 1))
        fixtures, loads = [{"near": [0, 50, 0.5]}, {"near": [0, -50, 0.5]}], [{"face": "+z", "pressure": load}]
    elif part == "strip":  # 100 mm between two walls, 20 mm wide, 1 mm thick
        doc = _part(tools, "strip", _box("Strip", (100, 20, 1), (0, 0, 0)))
        fixtures, loads = ["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}], [{"face": "+z", "pressure": load}]
    else:
        doc = _part(tools, "arm", _box("Arm", (100, 4, 1), (0, 0, 0)))
        fixtures, loads = ["-x"], [{"face": "+x", "force": [0, 0, -load]}]
    out = _run(tools, "run_fea_static", doc_id=doc, material=steel, fixtures=fixtures, loads=loads)
    warned = any(text.startswith("large_movement") for text in out.get("warnings") or [])
    assert warned == (exact_mm is not None)
    if exact_mm is None:
        assert "max_disp_large_movement_mm" not in out["summary"]
        return
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=within)
    if pull_n:
        ends = [support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]]
        assert ends == pytest.approx([-pull_n, pull_n], rel=0.03)


# The same strip after a change of temperature, from von Karman's equations. The heat pushes with P = E' h (1.3 alpha dT - stretch of the sag), E' = E / 0.91,
# and a strip under a push P and a pressure q has a closed form. Linear theory gives 1.422 mm for all of them and the pull of the heat alone. The arm is free
# to grow, so heat changes nothing.
@pytest.mark.parametrize("warmer, exact_mm, pull_n", [(5, 0.9745, 676.1), (-20, 0.6401, 1812.9), (-50, 0.4168, 3617.2), (50, 23.56, None)])
def test_heat_changes_how_far_a_thin_part_moves(tools, warmer, exact_mm, pull_n):
    strip = pull_n is not None
    doc = _part(tools, f"heated part {warmer}", _box("Part", (100, 20 if strip else 4, 1), (0, 0, 0)))
    out = _run(tools, "run_fea_static", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000},
               temperature={"uniform_c": 20 + warmer, "reference_c": 20, "alpha_per_k": 1.2e-5},
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}] if strip else ["-x"],
               loads=[{"face": "+z", "pressure": 0.1} if strip else {"face": "+x", "force": [0, 0, -5]}])
    assert any(text.startswith("large_movement") for text in out["warnings"])
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=0.02)
    if strip:
        pull = [support["force_n"][0] + support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]]
        assert pull == pytest.approx([-pull_n, pull_n], rel=0.03)


@pytest.mark.parametrize("load, friction, gap, exact_mm, exact_pull_n", [
    (100, None, 0, 0.8849, 824.3), (400, None, 0, 1.7565, 3184.8), (400, 0.2, 0, 1.7565, 3184.8), (400, None, 0.05, 1.7565, 3184.8)])
def test_a_strip_that_a_block_presses_on_stretches_too(tools, load, friction, gap, exact_mm, exact_pull_n):
    """The strip between two walls again, from von Karman's equations with half the load at each edge of a loose block. Linear theory gives 1.38 and 5.53 mm and no pull."""
    doc = _part(tools, f"pressed strip {load} {friction} {gap}", _box("Strip", (100, 20, 1), (-50, -10, -0.5)), _box("Block", (10, 20, 10), (-5, -10, 0.5 + gap)))
    side = [{"face": {"near": at}, "dofs": [axis]} for at, axis in (([20, -10, 0], 1), ([20, 10, 0], 1), ([-5, 0, 6], 0), ([0, 10, 6], 1))]
    out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, max_gap_mm=0.1, mesh_size_mm=3,
                                      interface_size_mm=1, load=[{"face": {"near": [0, 0, 10.5 + gap]}, "force": [0, 0, -load]}],
                                      fixtures=[{"near": [-50, 0, 0]}, {"near": [50, 0, 0]}, *side], **({"friction": friction} if friction else {})))
    assert any(text.startswith("large_movement") for text in out["warnings"])
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=0.02)
    pull = [support["force_n"][0] + support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]]
    assert pull == pytest.approx([-exact_pull_n, exact_pull_n], rel=0.02)


# A strip of 100 x 20 x 1 mm between walls that sags under a pressure, after a change of temperature: small vibrations about the sagged state by von Karman's
# equations, solved with 100 beam elements. Without the stretch of the sag all of them read 546 Hz, and less where it is warm.
@pytest.mark.parametrize("pressure, warmer, exact_hz", [(0.02, 0, (586.8, 1523.4, 2972.2)), (0.1, 0, (893.6, 1704.3, 3192.6)), (0.3, 0, (1325.8, 2045.9, 3611.9)),
                                                        (0.05, 15, (745.7, 1441.6, 2910.1)), (0.1, -20, (904.6, 1898.7, 3411.4))])
def test_a_sheet_that_a_load_stretches_vibrates_faster(tools, pressure, warmer, exact_hz):
    out = _run(tools, "run_fea_modal", doc_id=_part(tools, f"vibrating strip {pressure} {warmer}", _box("Strip", (100, 20, 1), (0, 0, 0))), n_modes=3,
               material={"E_mpa": 2e5, "nu": 0.3, "density_g_cm3": 7.8, "yield_mpa": 15000}, loads=[{"face": "+z", "pressure": pressure}],
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}],
               **({"temperature": {"uniform_c": 20 + warmer, "reference_c": 20, "alpha_per_k": 1.2e-5}} if warmer else {}))
    assert (out.get("frequencies_hz") or out.get("freqs_hz"))[:3] == pytest.approx(exact_hz, rel=0.02)
    assert any(text.startswith("large_movement") for text in out["warnings"])


def test_a_strip_that_comes_to_rest_on_a_stop_gets_no_figures(tools):
    """It sags 1.4 mm without the stop 0.3 mm below it. What the stop takes depends on how far the strip moved before, so nothing is known about its stretch."""
    doc = _part(tools, "strip over a stop", _box("Strip", (100, 20, 1), (-50, -10, -0.5)), _box("Stop", (10, 20, 10), (-5, -10, -10.8)))
    out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, max_gap_mm=0.5, mesh_size_mm=3,
                                      interface_size_mm=1, load=[{"face": {"near": [0, 0, 0.5]}, "pressure": 0.1}],
                                      fixtures=[{"near": [-50, 0, 0]}, {"near": [50, 0, 0]}, {"near": [0, 0, -10.8]}]))
    assert out["contact"]["contact_force_n"] > 20
    assert "max_disp_large_movement_mm" not in out["summary"]


@pytest.mark.parametrize("yield_mpa", [15000, 250])
def test_a_strip_that_may_yield_says_that_it_stretches(tools, yield_mpa):
    """The strip above, told to follow yielding. While it does not yield the answer is the same. Once it does nobody knows the pull, but it says so."""
    out = _run(tools, "run_fea_static", doc_id=_part(tools, f"strip that may yield {yield_mpa}", _box("Strip", (100, 20, 1), (0, 0, 0))), plasticity=True,
               material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": yield_mpa}, loads=[{"face": "+z", "pressure": 0.1}],
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}])
    warning, = [text for text in out["warnings"] if text.startswith("large_movement")]
    assert ("yield besides" in warning) == (yield_mpa == 250)
    if yield_mpa == 250:
        assert "max_disp_large_movement_mm" not in out["summary"]
        return
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(0.8969, rel=0.02)
    assert [support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]] == pytest.approx([-863.4, 863.4], rel=0.03)


# A lid 100 mm wide and 1 mm thick on two blocks, in plane strain with large movement, by CalculiX 2.23 (CPE8, NLGEOM). Its feet lie below the
# middle of the lid, so the linear result pushes the blocks apart and seems near buckling, where the real lid pulls them together.
@pytest.mark.parametrize("load, exact_mm, exact_pull_n", [(0.05, 0.6146, 315.9), (0.1, 0.9656, 799.4), (0.5, 2.0828, 3819.3)])
def test_a_thin_lid_pulls_its_feet_together(tools, load, exact_mm, exact_pull_n):
    doc = _part(tools, f"lid in one piece {load}", _box("Left", (20, 20, 15), (-70, -10, -15)), _box("Right", (20, 20, 15), (50, -10, -15)),
                _box("Lid", (140, 20, 1), (-70, -10, 0), "add"))
    out = _run(tools, "run_fea_static", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, loads=[{"face": "+z", "pressure": load}],
               fixtures=["-z", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}])
    support = out["reactions"]["supports"][0]
    assert support["force_n"][0] < 0
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=0.01)
    assert support["force_n"][0] + support["stretch_force_n"][0] == pytest.approx(exact_pull_n, rel=0.05 if load > 0.3 else 0.01)


@pytest.mark.parametrize("friction", [None, 0.1])
def test_the_bolts_of_a_thin_lid_have_to_hold_its_pull(tools, friction):
    """The lid above on one bolt at each end: the friction needed is its pull. The linear result asks for a sixth of it, and for a fortieth where friction is solved
    for. Takes more than 25 contact steps."""
    def hole(name, x, z):
        return {"op": "add_feature", "feature": {"type": "cylinder", "name": name, "mode": "cut", "at": [x, 0, z], "params": {"radius": 2.75, "height": 40}}}

    doc = _part(tools, f"bolted lid {friction}", _box("Left", (20, 20, 15), (-70, -10, -15)), hole("A", -60, -7), _box("Right", (20, 20, 15), (50, -10, -15)), hole("B", 60, -7),
                _box("Lid", (140, 20, 1), (-70, -10, 0)), hole("C", -60, 0), hole("D", 60, 0))
    out = _contact_result(tools, _run(
        tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, load=[{"face": {"near": [0, 0, 1]}, "pressure": 0.1}],
        bolts=[{"head": [x, 0, 1], "nut": [x, 0, -15], "size": "M5", "grade": "8.8"} for x in (-60, 60)], mesh_size_mm=4, interface_size_mm=2.5,
        fixtures=[{"near": [-60, 0, -15]}, {"near": [60, 0, -15]}, {"face": {"near": [0, -10, 0.5]}, "dofs": [1]}, {"face": {"near": [0, 10, 0.5]}, "dofs": [1]}],
        **({"friction": friction} if friction else {})))
    assert [face["friction_needed_n"] for face in out["bolts"]["clamped_faces"]] == pytest.approx([799.4] * 2, rel=0.03)
    if friction:
        assert out["bolts"]["verdict"] == "fail" and max(face["slip_safety_factor"] for face in out["bolts"]["clamped_faces"]) < 0.85
    assert abs(out["reactions"]["supports"][0]["force_n"][0]) < 200
    assert any(text.startswith("large_movement") for text in out["warnings"])


def test_pressure_finds_all_of_every_kind_of_curved_face(tools):
    """A bore, a cone, a dimple, a groove and two bosses, and their mirror image, where the CAD surfaces turn the other way round."""
    shapes = [("box", "Block", [80, 0, 0], "new", {"length": 100, "width": 60, "height": 60}), ("cylinder", "Bore", [50, 0, 0], "cut", {"radius": 10, "height": 90}),
              ("cone", "Cone", [80, 0, 20], "cut", {"radius1": 5, "radius2": 12, "height": 21}), ("sphere", "Dimple", [110, 0, 30], "cut", {"radius": 12}),
              ("torus", "Groove", [50, 0, 30], "cut", {"major_radius": 17, "minor_radius": 3}),
              ("cylinder", "Boss", [80, 30, 0], "add", {"radius": 12, "height": 30, "axis": "y"}), ("sphere", "Knob", [130, 0, 0], "add", {"radius": 15})]
    ops = [{"op": "add_feature", "feature": dict(zip(("type", "name", "at", "mode", "params"), shape))} for shape in shapes]
    mirror = {"op": "add_feature", "feature": {"type": "mirror", "name": "Image", "params": {"merge": True},
                                               "refs": {"plane": {"kind": "datum", "feature": "plane.right"}}}}
    faces = [[60, 0, 0], [80, 8.5, 20], [110, 0, 18], [67, 0, 27], [92, 38, 0]]
    pushed = {}
    for side, more in ((1, []), (-1, [mirror, _box("Other half", (160, 200, 200), (0, -100, -100), "cut")])):
        out = _run(tools, "run_fea_static", doc_id=_part(tools, f"curved faces {side}", *ops, *more), material=STEEL, mesh_size_mm=5,
                   fixtures=[{"near": [side * 80, 0, -30]}], loads=[{"face": {"near": [side * x, y, z]}, "pressure": 1} for x, y, z in faces])
        loaded = out["mesh_quality"]["pressure_area"]
        assert [face["coverage"] for face in loaded] == pytest.approx([1] * len(faces), abs=0.01)
        pushed[side] = np.array([face["applied_force_n"] for face in loaded]) * [side, 1, 1]
    assert pushed[1][2] == pytest.approx([0, 0, -math.pi * 12**2], abs=5)
    assert pushed[1] == pytest.approx(pushed[-1], abs=3)


def test_pressure_covers_all_of_a_large_curved_face_with_a_hole(tools):
    """What the pressure pushes sideways is what the hole lets through: p pi a^2, less a little for the bend of the wall."""
    bore, hole, wall = 99.5, 5.0, 1.0
    doc = _part(tools, "large holed tube", _rod("Body", bore + wall, 100), _rod("Bore", bore, 120, -10, "cut"),
                {"op": "add_feature", "feature": {"type": "cylinder", "name": "Hole", "mode": "cut", "at": [100, 0, 50],
                                                  "params": {"radius": hole, "height": 20, "axis": "x"}}})
    for inside in (True, False):
        out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=[{"face": "-z", "dofs": [0, 1, 2]}],
                   loads=[{"face": {"near": [-bore if inside else -bore - wall, 0, 50]}, "pressure": 1}])
        loaded, = out["mesh_quality"]["pressure_area"]
        assert loaded["coverage"] == pytest.approx(1, abs=0.001)
        assert abs(loaded["applied_force_n"][0]) == pytest.approx(math.pi * hole**2, rel=0.02)
        # A free tube grows by p r^2 / (E t); the hole's rim, and the bend above the foot, by less than half as much again.
        free = bore**2 / (STEEL["E_mpa"] * wall)
        assert free < out["summary"]["max_disp_mm"] < 1.6 * free


def test_a_thin_cone_buckles_where_seide_says(tools):
    """P. Seide, Journal of Applied Mechanics 23 (1956): 2 pi E t^2 cos^2(a) / sqrt(3 (1 - nu^2)) along the axis, whatever its radii."""
    low, high, height, wall = 80.0, 60.0, 35.0, 0.6
    slope = math.atan((low - high) / height)
    force = 2 * math.pi * 7e4 * wall**2 * math.cos(slope)**2 / math.sqrt(3 * (1 - 0.3**2))
    out = _run(tools, "run_fea_buckling", doc_id=_thin_cone(tools, "thin cone", low, high, height, wall), n_modes=1, material=ALUMINIUM,
               fixtures=["-z", {"face": "+z", "dofs": [0, 1]}], load=[{"face": "+z", "force": [0, 0, -force]}])
    assert out["critical_load_factor"] == pytest.approx(1.0, abs=0.03)
    assert out["mesh_error_percent"] < 3
    assert out["curved_wall"]["thickness_mm"] == pytest.approx(wall, rel=0.03)


def test_a_thin_dome_under_outside_pressure_buckles_where_zoelly_says(tools):
    """Zoelly (1915): 2 E (t / R)^2 / sqrt(3 (1 - nu^2)). Hundreds of shapes lie within a few percent of it, which once took the search more than ten minutes."""
    radius, wall = 50.0, 0.6
    pressure = 2 * 7e4 * (wall / radius)**2 / math.sqrt(3 * (1 - 0.3**2))
    out = _run(tools, "run_fea_buckling", doc_id=_thin_dome(tools, "thin dome", radius, wall), n_modes=1, material=ALUMINIUM, fixtures=["-z"],
               load=[{"face": {"near": [0, 0, radius + wall / 2]}, "pressure": pressure}])
    assert 0.96 < out["critical_load_factor"] < 1.01  # its clamped rim bends the wall, which lowers the load a little
    assert out["mesh_error_percent"] < 3
    # NASA SP-8032 for a full half sphere. Every higher shape carries at least the design load.
    edge = (12 * (1 - 0.3**2))**0.25 * math.sqrt(radius / wall) * 2 * math.sin(math.pi / 4)
    assert out["design_load_factor"] == pytest.approx(out["critical_load_factor"] * (0.14 + 3.2 / edge**2), rel=0.03)


def test_pressure_in_thin_cones_and_domes_stretches_their_walls(tools, tmp_path):
    """Membrane theory, away from the ends: in a cone p r / (t cos a) round it and p (r^2 - r0^2) / (2 r t cos a) along it, with r0 at the free end;
    in a dome p R / 2 t both ways."""
    low, high, height, wall, p = 106.0, 60.0, 80.0, 0.5, 0.1
    doc = _thin_cone(tools, "blown cone", low, high, height, wall)
    slope = math.atan((low - high) / height)
    half = wall / 2 / math.cos(slope)
    _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-z"], vtu_path=str(tmp_path / "c.vtu"),
         loads=[{"face": {"near": [(low + high) / 2 - half, 0, height / 2]}, "pressure": p}])
    points, stress = _field(tmp_path / "c.vtu", "von_mises")
    middle = np.abs(points[:, 2] - height / 2) < 8
    r = low + (high - low) * points[middle, 2] / height
    around, along = p * r / (wall * math.cos(slope)), p * (r**2 - high**2) / (2 * r * wall * math.cos(slope))
    assert np.abs(stress[middle] / np.sqrt(around**2 + along**2 - around * along) - 1).max() < 0.05

    radius = 60.0
    doc = _thin_dome(tools, "blown dome", radius, wall)
    _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-z"], vtu_path=str(tmp_path / "d.vtu"),
         loads=[{"face": {"near": [0, 0, radius - wall / 2]}, "pressure": p}])
    points, stress = _field(tmp_path / "d.vtu", "von_mises")
    top = points[:, 2] > 0.6 * radius
    assert np.abs(stress[top] / (p * radius / (2 * wall)) - 1).max() < 0.03


def test_a_small_hole_in_a_thin_tube_triples_the_stress(tools):
    """Kirsch: 3 times beside a hole that is small next to the root of radius times wall. The bend of the wall adds a few percent here."""
    radius, wall, hole, height, pulled = 100.0, 1.0, 1.5, 60.0, 10.0
    drill = {"op": "add_feature", "feature": {"type": "cylinder", "name": "Hole", "mode": "cut", "at": [radius, 0, height / 2],
                                              "params": {"radius": hole, "height": 20.0, "axis": "x"}}}
    doc = _part(tools, "drilled tube", _rod("Body", radius + wall / 2, height), _rod("Bore", radius - wall / 2, height + 20, -10.0, "cut"), drill)
    for size in ({}, {"mesh_size_mm": 15}):  # a size that no such wall could bend with is made smaller
        out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=[{"face": "-z", "dofs": [2]}, {"face": "+z", "dofs": [0, 1]}],
                   loads=[{"face": "+z", "pressure": -pulled}], **size)
        stated = out["summary"]["peak_stress_mesh_error_percent"]
        assert stated < 5
        assert 3 * (1 - stated / 100) < out["summary"]["max_von_mises_mpa"] / pulled < 3.3
        assert "resolution_caveat" not in out["summary"]


@pytest.mark.parametrize("thick, size", [(2, 15), (1, 8)])
def test_one_element_through_a_thin_plate_bends_as_it_should(tools, thick, size):
    """A cantilever with elements 8 times as large as it is thick, against beam theory. Its result said that it cannot bend."""
    length, width, bent = 120, 30, 50
    force = width * thick**2 / 6 * bent / length
    out = _run(tools, "run_fea_static", doc_id=_part(tools, f"thin cantilever {thick}", _box("Plate", (length, width, thick), (0, 0, 0))),
               material={"E_mpa": 2e5, "nu": 0.0, "yield_mpa": 400}, fixtures=["-x"], loads=[{"face": "+x", "force": [0, 0, -force]}], mesh_size_mm=size)
    assert out["mesh_quality"]["thin_wall_ratio"] < 0.6
    assert out["summary"]["max_disp_mm"] == pytest.approx(4 * force * length**3 / (2e5 * width * thick**3), rel=0.01)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(bent, rel=0.03)
    assert "resolution_caveat" not in out["summary"]
    assert "cannot bend" not in json.dumps(out)


def test_a_hole_in_a_very_thin_tube_hardly_changes_where_its_rim_buckles(tools):
    """A wall of 1/400 of the radius with a hole through it had no mesh within ten minutes. The free rim above buckles first, far from the hole."""
    radius, wall, height = 100.0, 0.25, 36.0
    drill = {"op": "add_feature", "feature": {"type": "cylinder", "name": "Hole", "mode": "cut", "at": [radius, 0, height / 3],
                                              "params": {"radius": 1.0, "height": 20.0, "axis": "x"}}}
    doc = _part(tools, "very thin drilled tube", _rod("Body", radius + wall / 2, height), _rod("Bore", radius - wall / 2, height + 20.0, -10.0, "cut"), drill)
    out = _run(tools, "run_fea_buckling", doc_id=doc, fixtures=["-z"], n_modes=1, load=[{"face": "+z", "force": [0, 0, -2 * math.pi * radius * wall]}],
               material=ALUMINIUM)
    theory = _free_end_share(radius, wall, height) * 7e4 * wall / (radius * math.sqrt(3 * (1 - 0.3**2)))
    off = out["critical_load_factor"] / theory - 1
    assert -0.02 < off < 0.03, (off, out["mesh_error_percent"])


def _collapse(young, yields, width, height, offset, curve) -> float:
    """Highest mean stress of a square post that is clamped below and pressed `offset` beside its axis above, from fibres along it: the post is followed
    from its free end down, and holds a load when some tilt of that end leaves the clamp upright. `curve` gives stress over yield stress, for the strain that
    would give an elastic fibre that many times the yield stress."""
    across = (np.arange(201) + 0.5) / 201 - 0.5
    bends = np.concatenate([[0.0], np.geomspace(1e-3, 60, 260)])[:, None]  # difference of strain over the width

    def holds(mean):
        low, high = -2 - bends, 40 + bends
        for _ in range(60):
            middle = (low + high) / 2
            less = curve(middle + bends * across).mean(1, keepdims=True) < mean
            low, high = np.where(less, middle, low), np.where(less, high, middle)
        moment = (curve(low + bends * across) * across).mean(1)
        tilt, step = np.linspace(0, 0.2, 2001), height / width / 150
        aside, whole = np.full_like(tilt, offset / width), np.ones_like(tilt, bool)
        for _ in range(150):
            whole &= mean * aside < moment[-1]
            tilt = tilt - np.interp(mean * aside, moment, bends[:, 0]) * yields / young * step
            aside = aside + tilt * step
        return bool((whole & (tilt >= 0)).any())

    low, high = 0.0, 1.0
    for _ in range(14):
        middle = (low + high) / 2
        low, high = (middle, high) if holds(middle) else (low, middle)
    return low * yields


@pytest.mark.parametrize("height, offset", [(300.0, 10.0), (150.0, 10.0 / 3)])
def test_a_load_beside_the_axis_of_a_post_bends_it_more_than_in_proportion(tools, height, offset):
    """The secant formula gives the load at which the post begins to yield. What it carries in the end comes from fibres along it, with metal that
    softens by the rule behind Johnson's parabola, and for the real collapse with metal that is elastic until it yields."""
    young, yields, width = 2e5, 250.0, 20.0
    doc = _part(tools, f"post of {height:.0f} mm", _box("Post", (width, width, height), (-width / 2, -width / 2, 0)))
    out = _run(tools, "run_fea_buckling", doc_id=doc, fixtures=["-z"], n_modes=1, material={"E_mpa": young, "nu": 0.3, "yield_mpa": yields},
               load=[{"face": "+z", "force": [0, 0, -width**2], "at": [offset, 0, height]}])
    euler = math.pi**2 * young * width**2 / (48 * height**2)
    first = out["yield_load_factor"]
    assert first * (1 + 6 * offset / width / math.cos(math.pi / 2 * math.sqrt(first / euler))) == pytest.approx(yields, rel=0.015)
    softens = _collapse(young, yields, width, height, offset, lambda e: np.sign(e) * np.where(abs(e) < 0.5, abs(e), 1 / (1 + np.exp(2 - 4 * abs(e)))))
    real = _collapse(young, yields, width, height, offset, lambda e: np.clip(e, -1, 1))
    assert out["design_load_factor"] == pytest.approx(softens, rel=0.015)
    assert 0.9 * real < out["design_load_factor"] < real


def test_a_stocky_post_that_yields_is_found_beside_a_slender_one(tools):
    """Two posts of soft metal on one base. Johnson: the slender one gives way at 9.1 times its load, the stocky one at 2.1 times. The slender one buckles first
    while both are elastic, at 10 times, and only that shape was asked for."""
    young, yields, tall = 7e4, 50.0, 200.0

    def johnson(width, force):
        euler = math.pi**2 * young * width**2 / (48 * tall**2)
        return (euler if euler < yields / 2 else yields * (1 - yields / (4 * euler))) * width**2 / force

    doc = _part(tools, "two posts", _box("Base", (160, 60, 20), (-40, -30, -20)), _box("Slender", (10, 10, tall), (-5, -5, 0), "add"),
                _box("Stocky", (30, 30, tall), (65, -15, 0), "add"))
    out = _run(tools, "run_fea_buckling", doc_id=doc, fixtures=["-z"], n_modes=1, material={"E_mpa": young, "nu": 0.3, "yield_mpa": yields},
               load=[{"face": {"near": [0, 0, tall]}, "force": [0, 0, -360.0]}, {"face": {"near": [80, 0, tall]}, "force": [0, 0, -20800.0]}])
    assert out["critical_load_factor"] > 4 * johnson(30, 20800.0)
    assert johnson(30, 20800.0) < johnson(10, 360.0)
    assert out["design_load_factor"] == pytest.approx(johnson(30, 20800.0), rel=0.02)


def test_a_tube_that_bends_first_is_still_judged_by_its_wall(tools):
    """Euler for the bend, pi^2 E R^2 / (8 L^2) as a stress, with Engesser's shear (half of a thin tube carries it). The free rim dents a little above it, and of that load tests of real tubes
    leave 0.76 (NASA SP-8007, equation 9). Only the bend was asked for."""
    r, wall, length, plastic = 20.0, 0.8, 272.0, 2000.0
    doc = _part(tools, "e2e long thin tube", _rod("Tube", r + wall / 2, length), _rod("Bore", r - wall / 2, length + 2, z=-1, mode="cut"))
    area = 2 * math.pi * r * wall
    out = _run(tools, "run_fea_buckling", doc_id=doc, fixtures=["bottom"], n_modes=1, load=[{"face": "top", "force": [0, 0, -10.0 * area]}],
               material={"name": "plastic", "E_mpa": plastic, "nu": 0.35, "density_g_cm3": 1.2})
    share = 1 - 0.901 * (1 - math.exp(-math.sqrt(r / wall) / 16))
    euler, shear = math.pi**2 * plastic * r**2 / (8 * length**2), 0.5 * plastic / 2.7
    assert 10.0 * out["critical_load_factor"] == pytest.approx(euler / (1 + euler / shear), rel=0.015)
    dent = out["curved_wall"]
    assert dent["mode"] > 1
    assert dent["factor"] == pytest.approx(share, abs=0.01)
    assert len(out["load_factors"]) == len(out["modes"]) == out["n_modes"] == dent["mode"]
    assert out["design_load_factor"] == pytest.approx(dent["factor"] * out["load_factors"][-1], rel=0.002)
    assert out["design_load_factor"] < 0.97 * out["critical_load_factor"]
    assert not any(w.startswith("wall_dents_not_all_judged") for w in out.get("warnings") or [])


def test_a_load_along_a_beam_changes_its_frequency(tools):
    """Clamped beam with a force N along it at its free end: (f / f0)^2 from the beam equation
    EI w(4) - N w(2) = rho A omega^2 w, with the derivatives in brackets, solved in core/tests/test_modal.cpp (loaded_beam)."""
    length, wide, thick = 200.0, 10.0, 6.0
    doc = _part(tools, "e2e loaded beam", _box("Beam", (length, wide, thick), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=1)
    unit = E * wide * thick**3 / 12 / length**2
    free = _run(tools, "run_fea_modal", **study)
    assert "steady_load" not in free
    for pull, square in ((-1.2, 0.533239), (10.0, 4.15556)):
        out = _run(tools, "run_fea_modal", **study, loads=[{"face": "+x", "force": [pull * unit, 0, 0]}])
        assert (_frequencies(out)[0] / _frequencies(free)[0])**2 == pytest.approx(square, rel=0.01)
        assert out["steady_load"]["force_n"][0] == pytest.approx(pull * unit, rel=1e-6)
    gone = json.loads(tools["run_fea_modal"](**study, loads=[{"face": "+x", "force": [-2.6 * unit, 0, 0]}]))
    assert not gone["ok"] and "buckles under this load" in json.dumps(gone)


@pytest.mark.parametrize("share, load_case", [(0.05, "far"), (0.5, "near"), (1.1, "over"), (-0.5, "pull")])
def test_a_static_study_says_when_a_column_is_about_to_buckle(tools, share, load_case):
    """Euler: a post held at its foot buckles at pi^2 E I / (4 L^2). The stress of a static study does not show it."""
    length, side = 300.0, 20.0
    doc = _part(tools, f"e2e static post {load_case}", _box("Post", (side, side, length), (0, 0, length / 2)))
    euler = math.pi**2 * E * side**4 / 12 / (4 * length**2)
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=["-z"], loads=[{"face": "+z", "force": [0, 0, -share * euler]}])
    summary, warnings = out["summary"], " ".join(out.get("warnings") or [])
    if load_case == "pull":
        assert summary["buckling_load_factor"] is None
    else:
        assert summary["buckling_load_factor"] == pytest.approx(1 / share, rel=0.01)
    assert ("near_buckling" in warnings) == (load_case == "near")
    assert ("buckles_under_this_load" in warnings) == (load_case == "over")
    assert (summary["min_fos"] is None) == (load_case == "over")


def test_a_beam_whose_far_end_slides_in_its_support(tools):
    """Clamped and pinned (Euler-Bernoulli): f = 3.9266^2 / (2 pi L^2) sqrt(E I / (rho A)), and as a column 4.4934^2 E I / L^2."""
    length, side = 300.0, 10.0
    doc = _part(tools, "e2e sliding end", _box("Beam", (length, side, side), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["-x", {"face": "+x", "dofs": [1, 2]}], n_modes=1)
    unit = math.sqrt(E * side**2 / 12 / (RHO * 1e-9)) / length**2 / (2 * math.pi)
    out = _run(tools, "run_fea_modal", **study)
    assert _frequencies(out)[0] == pytest.approx(3.9266**2 * unit, rel=0.01)
    shaken = _run(tools, "run_fea_frequency_response", doc_id=doc, material=STEEL, fixtures=study["fixtures"], sweep_hz=[100, 1500])
    assert shaken["shaking"]["sine"]["peak_stress_hz"] == pytest.approx(_frequencies(out)[0], rel=0.01)
    column = _run(tools, "run_fea_buckling", **study, load=[{"face": "+x", "force": [-1000, 0, 0]}])
    assert column["critical_load_n"] == pytest.approx(4.4934**2 * E * side**4 / 12 / length**2, rel=0.015)
    assert "symmetry_plane" not in json.dumps([out, shaken, column])
    # Without the clamp it slides and swings about its pin, and bends as fast as before (free and pinned has the same root).
    loose = _run(tools, "run_fea_modal", **study | {"fixtures": [{"face": "+x", "dofs": [1, 2]}], "n_modes": 2})
    assert loose["n_rigid_modes"] == 3 and loose["freqs_hz"] == [0.0, 0.0]
    assert loose["elastic_freqs_hz"] == pytest.approx([3.9266**2 * unit] * 2, rel=0.01)
    assert "free_to_move" in json.dumps(loose["warnings"])
    shaken = json.loads(tools["run_fea_frequency_response"](doc_id=doc, material=STEEL, fixtures=[{"face": "+x", "dofs": [1, 2]}]))
    assert not shaken["ok"] and "rigid-body modes free" in json.dumps(shaken)


def test_every_mode_up_to_a_frequency_and_every_mode_a_vibration_needs(tools):
    """Bending f_i = b_i^2 / (2 pi L^2) sqrt(E I / (rho A)) both ways, b = 1.8751, 4.6941, 7.8548: 204, 1278 and 3577 Hz."""
    length, side = 200.0, 10.0
    doc = _part(tools, "e2e band", _box("Beam", (length, side, side), (0, 0, 0)))
    unit = math.sqrt(E * side**2 / 12 / (RHO * 1e-9)) / length**2 / (2 * math.pi)
    out = _run(tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=1, up_to_hz=3000)
    bends = [b**2 * unit for b in (1.8751, 1.8751, 4.6941, 4.6941)]
    assert out["modes_below"] == 4 and out["all_modes_counted"] and len(out["freqs_hz"]) == 5
    assert out["freqs_hz"][:4] == pytest.approx(bends, rel=0.015) and out["freqs_hz"][4] > 3000
    shaken = _run(tools, "run_fea_frequency_response", doc_id=doc, material=STEEL, fixtures=["-x"], psd_breakpoints="gevs_qualification")
    assert [f < 3000 for f in shaken["freqs_hz"]] == [True] * 4 + [False] * 2 and "band_warning" not in shaken


def test_as_many_modes_as_move_90_percent_of_a_part(tools):
    """Bending modes of a clamped beam move 61.3, 18.8, 6.5, 3.3 and 2.1 % of it, so 90 % across takes the fifth pair. The
    lengthwise ones move 8 / ((2 i - 1) pi)^2: 81.06 % and 9.01 %, the second at 3 c / (4 L)."""
    length = 200.0
    doc = _part(tools, "e2e share", _box("Beam", (length, 12, 10), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, n_modes=2, mesh_size_mm=6)
    out = _run(tools, "run_fea_modal", **study, fixtures=["-x"], mass_percent=90)
    mass = out["effective_mass"]
    assert out["mass_percent"] == 90 and out["all_modes_counted"] and len(out["freqs_hz"]) == len(mass["percent"])
    assert min(mass["sum_percent"][:3]) >= 90
    before = np.array(mass["percent"])[:-1].sum(axis=0)[:3]
    assert before.min() < 90  # none too many
    assert out["freqs_hz"][-1] == pytest.approx(3 * math.sqrt(E / (RHO * 1e-9)) / (4 * length), rel=0.02)
    for refused in (dict(fixtures=[], mass_percent=90), dict(fixtures=["-x"], mass_percent=100),
                    dict(fixtures=["-x"], mass_percent=90, body_loads={"rotation": {"axis": [0, 0, 1], "at": [0, 0, 0], "rpm": 60}})):
        assert "mass_percent" in json.loads(tools["run_fea_modal"](**study, **refused))["error"]


def test_a_heated_beam_between_two_walls_slows_down_and_buckles(tools):
    """Clamped at both ends it buckles when E A alpha dT = 4 pi^2 E I / L^2, which is 305 degrees here, less 1 % for shear."""
    length, side = 300.0, 10.0
    doc = _part(tools, "e2e heated beam", _box("Beam", (length, side, side), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL | {"alpha_per_k": 1.2e-5}, fixtures=["-x", "+x"], n_modes=1)
    rise = 4 * math.pi**2 * side**2 / 12 / length**2 / 1.2e-5
    column = _run(tools, "run_fea_buckling", **study, temperature={"uniform_c": 120})
    assert column["critical_temperature"]["max_c"] - 20 == pytest.approx(rise, rel=0.025)
    assert column["critical_load_n"] is None
    cold = _frequencies(_run(tools, "run_fea_modal", **study))[0]
    warm = _run(tools, "run_fea_modal", **study, temperature={"uniform_c": 20 + rise / 2})
    assert _frequencies(warm)[0] / cold == pytest.approx(math.sqrt(0.5), rel=0.02)
    assert warm["temperature_load"]["max_c"] == pytest.approx(20 + rise / 2)
    shaken = _run(tools, "run_fea_frequency_response", doc_id=doc, material=study["material"], fixtures=study["fixtures"],
                  sweep_hz=[100, 1500], base_accel_g=0.001, temperature={"uniform_c": 40})
    assert shaken["shaking"]["sine"]["peak_parts_mpa"]["steady"] > 0.9 * E * 1.2e-5 * 20
    hot = json.loads(tools["run_fea_modal"](**study, temperature={"uniform_c": 20 + 1.2 * rise}))
    assert not hot["ok"] and "buckles under this load" in json.dumps(hot)


def test_a_turning_blade_vibrates_faster(tools):
    """Clamped blade that turns about its root: omega L^2 sqrt(rho A / E I) of the first swing out of the plane of rotation is
    3.5160 at rest and 5.5850 at the speed 4 in the same unit (Wright, Smith, Thresher and Wang, 1982)."""
    length, wide, thick = 200.0, 8.0, 4.0
    doc = _part(tools, "e2e blade", _box("Blade", (length, wide, thick), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=2)
    unit = math.sqrt(E * thick**2 / 12 / (RHO * 1e-9)) / length**2
    spin = {"axis": [0, 0, 1], "at": [0, wide / 2, 0], "rpm": 4 * unit * 30 / math.pi}
    out = _run(tools, "run_fea_modal", **study, body_loads={"rotation": spin})
    free = _run(tools, "run_fea_modal", **study)
    assert _frequencies(out)[0] / _frequencies(free)[0] == pytest.approx(5.5850 / 3.5160, rel=0.01)
    assert out["steady_load"]["rpm"] == pytest.approx(spin["rpm"])
    across = json.loads(tools["run_fea_modal"](**study, body_loads={"rotation": spin, "gravity_g": [1, 0, 0]}))
    assert not across["ok"] and "weight across the axis" in json.dumps(across)


def test_a_frequency_says_how_much_the_mesh_adds(tools):
    """A plate held at one edge: a mesh too coarse reads high, and says so about that mode."""
    doc = _part(tools, "e2e plate", _box("Plate", (100, 60, 2), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["-x"], n_modes=4)
    fine, coarse = _run(tools, "run_fea_modal", **study), _run(tools, "run_fea_modal", **study, mesh_size_mm=20)
    assert max(fine["mesh_error_percent"]) < 3.0
    assert not any(w.startswith("mesh_too_coarse:") for w in fine.get("warnings") or [])
    assert any(w.startswith("mesh_too_coarse:") for w in coarse["warnings"])
    for real, right, stated in zip(coarse["freqs_hz"], fine["freqs_hz"], coarse["mesh_error_percent"]):
        assert stated > 0.4 * 100 * (real / right - 1), coarse

    free = _run(tools, "run_fea_modal", **{**study, "fixtures": []}, mesh_size_mm=10)
    assert free["n_rigid_modes"] == 6
    assert free["mesh_error_percent"] == [None] * 4
    assert len(free["elastic_mesh_error_percent"]) == 4 and all(free["elastic_mesh_error_percent"])


def test_modes_of_a_square_post_and_the_mass_they_move(tools):
    """A clamped square post bends the same way along x and y, so its frequencies come in pairs. The first two pairs carry
    61.3 % and 18.8 % of the mass across it, and its first stretching mode 8 / pi^2 of the mass along it."""
    length, side = 150.0, 8.0
    doc = _part(tools, "e2e post", _box("Post", (side, side, length), (0, 0, 0)))
    out = _run(tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=["bottom"], n_modes=12)
    assert out["all_modes_counted"] is True and out["n_rigid_modes"] == 0
    f, mass = out["freqs_hz"], out["effective_mass"]
    assert f[0] == pytest.approx(f[1], rel=1e-3) and f[2] == pytest.approx(f[3], rel=1e-3)
    assert mass["mass_g"] == pytest.approx(RHO * 1e-3 * side**2 * length, rel=1e-6)
    assert mass["center_mm"] == pytest.approx([side / 2, side / 2, length / 2], abs=1e-6)
    share = np.array(mass["percent"])
    assert share.shape == (12, 6)
    for axis in (0, 1):
        assert share[:2, axis].sum() == pytest.approx(61.3, abs=1.5)
        assert share[2:4, axis].sum() == pytest.approx(18.8, abs=1.0)
    along = int(share[:, 2].argmax())
    assert share[along, 2] == pytest.approx(800 / math.pi**2, abs=1.5)
    assert f[along] == pytest.approx(math.sqrt(E / (RHO * 1e-9)) / (4 * length), rel=0.01)
    assert mass["sum_percent"] == pytest.approx(share.sum(axis=0), abs=0.02)
    assert all(0 < held < 5 for held in mass["at_supports_percent"][:3])


def test_a_stiff_bracket_under_launch_levels(tools):
    """A post at 5 kHz answers to NASA's launch levels like its supports, 14.1 g RMS, and bends as under a steady pull of
    that size. Miles' equation, taken past the end of the spectrum, gave eight times as much."""
    length, side = 40.0, 12.0
    doc = _part(tools, "e2e stiff", _box("Post", (side, side, length), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["bottom"])
    out = _run(tools, "run_fea_frequency_response", **study, excitation_dir=[1, 0, 0], psd_breakpoints="gevs_qualification",
               sine_levels=[[5, 2], [20, 20], [100, 20]])
    assert out["freqs_hz"][0] > 4000
    random = out["random"]
    assert random["input_grms"] == pytest.approx(14.14, rel=5e-3) and "GSFC-STD-7000" in random["input"]
    assert random["total_grms"] == pytest.approx(random["input_grms"], rel=0.12)
    # The mean square of a beam pulled sideways by its own weight, amplified by up to 1 / (1 - r^2) below the resonance.
    still = 6 * RHO * 1e-9 * 9806.65 * length**2 / side * 0.5
    bent = out["shaking"]["random"]["rms_von_mises_mpa"] / (still * random["input_grms"])
    assert 0.95 < bent < 1.2
    assert out["shaking"]["sine"]["levels"] == [[5, 2], [20, 20], [100, 20]]
    assert out["harmonic"]["peak_accel_g"] == pytest.approx(20, rel=0.01)
    assert max(out["harmonic"]["sweep_hz"]) == 100
    # A shock with 100 g at every frequency. Every mode bends the foot the same way, so it is a steady pull of 100 g.
    strong = {**study, "material": {**STEEL, "yield_mpa": 300, "ultimate_mpa": 500, "endurance_mpa": 200}}
    out = _run(tools, "run_fea_frequency_response", **strong, excitation_dir=[1, 0, 0], zeta=0.05, shock_levels=[[100, 100], [1e4, 100]],
               vibration_spec={"min_safety_factor": 1.0, "min_endurance_factor": 1.0})
    shock = out["shaking"]["shock"]
    assert shock["max_von_mises_mpa"] == pytest.approx(100 * still, rel=0.03)
    assert 0.96 * 100 * still < shock["likely_von_mises_mpa"] <= shock["max_von_mises_mpa"]
    # The end of a beam moves 1.566 and -0.868 times as much as its supports in its two lowest modes, and the rest follows them.
    assert shock["max_accel_g"] == pytest.approx(100 * (1.566 + 0.868 + 1 - 1.566 + 0.868), rel=0.03)
    assert shock["q"] == 10 and "endurance_fos" not in shock
    assert all(c["actual"] is not None for c in out["verdict"]["checks"])
    lighter = _run(tools, "run_fea_frequency_response", **study, psd_breakpoints={"profile": "gevs_qualification", "mass_kg": 45.4})
    assert lighter["random"]["input_grms"] == pytest.approx(14.14 / math.sqrt(2), rel=5e-3)
    other = json.loads(tools["run_fea_frequency_response"](**study, psd_breakpoints="ariane"))
    assert not other["ok"] and "gevs_workmanship" in json.dumps(other)


def test_each_mode_swings_with_the_damping_measured_at_its_frequency(tools):
    """A post shaken through its first two bending modes, 1 % damped at the first and 4 % at the second: at each it
    answers as if the whole part had that damping."""
    doc = _part(tools, "e2e damping", _box("Post", (10, 16, 160), (0, 0, 0)))
    study = dict(doc_id=doc, material=STEEL, fixtures=["bottom"], excitation_dir=[1, 0, 0], mesh_fineness=0.0)
    first, second = 325.7, 2041.0  # Hz, Euler-Bernoulli
    levels = [[1.2 * first, 0.01], [0.8 * second, 0.04]]  # both modes lie beyond the ends, where the nearest ratio holds
    for hz, zeta in ((first, 0.01), (second, 0.04)):
        band = [0.9 * hz, 1.1 * hz]
        own = _run(tools, "run_fea_frequency_response", **study, sweep_hz=band, damping_levels=levels)
        same = _run(tools, "run_fea_frequency_response", **study, sweep_hz=band, zeta=zeta)
        assert own["shaking"]["damping_levels"] == [pytest.approx(p) for p in levels] and "damping" not in own["shaking"]
        assert own["shaking"]["sine"]["max_von_mises_mpa"] == pytest.approx(same["shaking"]["sine"]["max_von_mises_mpa"], rel=0.02)
        assert own["harmonic"]["peak_accel_g"] == pytest.approx(same["harmonic"]["peak_accel_g"], rel=0.02)
        assert "as given" in own["damping_assumption"] and "assumed" in same["damping_assumption"]
    wrong = json.loads(tools["run_fea_frequency_response"](**study, damping_levels=[[100, 1], [400, 2]]))
    assert not wrong["ok"] and "between 0 and 1" in json.dumps(wrong)


def test_every_bolt_hole_of_one_fixture_says_what_it_carries(tools):
    """A box on a plate with four holes, all held by one fixture. Pulled at its top the holes share the force evenly along it
    and the tilt in pairs; together they balance force and moment exactly."""
    holes = [(x, y) for x in (-40, 40) for y in (-25, 25)]
    doc = _part(tools, "e2e holes", _box("Plate", (100, 70, 8), (-50, -35, 0)), _box("Box", (40, 30, 50), (-20, -15, 8), "join"),
                *[{"op": "add_feature", "feature": {"type": "cylinder", "name": f"Hole {i}", "mode": "cut", "at": [x, y, 4],
                                                    "params": {"radius": 3.3, "height": 20}}} for i, (x, y) in enumerate(holes)])
    study = dict(doc_id=doc, material=STEEL, fixtures=[{"of": "face", "surf": "cylinder"}])
    pull = 1000.0
    out = _run(tools, "run_fea_static", **study, loads=[{"face": "+z", "force": [pull, 0, 0]}])

    def balances(places, force, height):
        assert sorted((round(p["at_mm"][0]), round(p["at_mm"][1])) for p in places) == sorted(holes), places
        assert all(p["at_mm"][2] == pytest.approx(4, abs=0.05) for p in places)
        assert sum(p["force_n"][0] for p in places) == pytest.approx(-force, rel=1e-3)
        assert sum(p["force_n"][2] for p in places) == pytest.approx(0, abs=1e-3 * force)
        turns = sum(p["moment_nmm"][1] + p["at_mm"][2] * p["force_n"][0] - p["at_mm"][0] * p["force_n"][2] for p in places)
        assert turns == pytest.approx(-force * height, rel=2e-3)

    places = out["reactions"]["supports"]
    balances(places, pull, 58)
    for p in places:
        assert p["force_n"][0] == pytest.approx(-pull / 4, rel=0.02)
        assert p["force_n"][2] * p["at_mm"][0] > 0  # the holes behind the pull hold down, those before it push up
    # Shaken slowly, the part only follows: each hole carries its share of the mass times the acceleration.
    shaken = _run(tools, "run_fea_frequency_response", **study, excitation_dir=[1, 0, 0], base_accel_g=20, sweep_hz=[20, 21])
    grams = (100 * 70 * 8 + 40 * 30 * 50 - 4 * math.pi * 3.3**2 * 8) * RHO * 1e-3
    each = shaken["shaking"]["sine"]["supports"]
    assert len(each) == 4
    for p in each:
        assert p["force_n"][0] == pytest.approx(grams * 1e-6 * 9806.65 * 20 / 4, rel=0.02)


def test_a_force_swings_a_block_on_springs_as_newton_says_and_one_that_slides_too(tools):
    """m x'' + k x = F cos wt moves by F / k / |1 - r^2|, r = w / sqrt(k / m), and its springs carry k times that. On rollers
    or with nothing below it the block moves by F / m alone."""
    side, stiff, push = 20.0, 100.0, 10.0
    doc = _part(tools, "e2e shaken block", _box("Block", (side, side, side), (-side / 2, -side / 2, 0)))
    kg = side**3 * RHO * 1e-6
    own_hz = math.sqrt(stiff * 1e3 / kg) / (2 * math.pi)
    study = dict(doc_id=doc, material=STEEL, mesh_size_mm=5, zeta=1e-4)
    springs = [{"face": "bottom", "stiffness_n_mm": stiff}]
    for r in (0.5, 1.5):
        out = _run(tools, "run_fea_frequency_response", **study, fixtures=springs, sweep_hz=[r * own_hz], force=[{"face": "top", "force": [0, 0, push]}])
        sine, grown = out["shaking"]["sine"], 1 / abs(1 - r * r)
        assert sine["max_disp_mm"] == pytest.approx(push / stiff * grown, rel=1e-3)
        assert sine["supports"][0]["max_force_n"] == pytest.approx(push * grown, rel=1e-3)
        assert out["harmonic"]["peak_accel_g"] == pytest.approx(push / kg / 9.80665 * r * r * grown, rel=1e-3)
    sideways = [{"face": "top", "force": [push / 2, 0, 0]}, {"face": "bottom", "force": [push / 2, 0, 0]}]
    for below in ([{"face": "bottom", "dofs": [2]}], []):
        out = _run(tools, "run_fea_frequency_response", **study, fixtures=below, sweep_hz=[50.0], force=sideways,
                   psd_breakpoints=[[20, 0.01], [100, 0.01]])
        assert out["harmonic"]["peak_accel_g"] == pytest.approx(push / kg / 9.80665, rel=1e-3)
        assert out["random"]["total_grms"] == pytest.approx(push / kg / 9.80665 * math.sqrt(0.8), rel=1e-3)
    few = json.loads(tools["run_fea_frequency_response"](**study, fixtures=[], sweep_hz=[50.0], force=sideways, n_modes=3))
    assert not few["ok"] and "at least 7 modes" in few["error"]


def test_a_panel_in_orbit_swings_slower_than_once_a_second(tools):
    """A free beam's first frequency is 22.3733 / (2 pi L^2) sqrt(E I / rho A). At 0.4 Hz it is no rigid motion."""
    length, thick = 7000.0, 4.0
    doc = _part(tools, "e2e panel", _box("Panel", (length, 100, thick), (0, 0, 0)))
    out = _run(tools, "run_fea_modal", doc_id=doc, material=STEEL, fixtures=[], n_modes=2, mesh_size_mm=100)
    first = 22.3733 / (2 * math.pi * length**2) * math.sqrt(E * thick**2 / 12 / (RHO * 1e-9))
    assert first < 0.5
    assert out["n_rigid_modes"] == 6 and out["freqs_hz"] == [0.0, 0.0]
    assert out["elastic_freqs_hz"][0] == pytest.approx(first, rel=0.02)


def test_hollow_sphere_that_yields(tools, tmp_path):
    """R. Hill, The Mathematical Theory of Plasticity (1950), chapter V: a hollow sphere under inner
    pressure that yields from the bore out to a radius c. One octant between three symmetry planes."""
    a, b, c, big = 20.0, 40.0, 27.0, 200.0

    def ball(name, radius, mode="new"):
        return {"op": "add_feature", "feature": {"type": "sphere", "name": name, "mode": mode,
                                                 "at": [0, 0, 0], "params": {"radius": radius}}}

    doc = _part(tools, "e2e yields", ball("Ball", b), ball("Bore", a, "cut"),
                *(_box(f"Cut{axis}", [big if axis == other else 2 * big for other in range(3)],
                       (-big, -big, -big), "cut") for axis in range(3)))
    faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face"}})["matches"]
    bore = [f for f in faces if f.get("surf") == "sphere" and abs(f["radius"] - a) < 1e-6]
    assert len(bore) == 1, faces
    pressure = 2 * YIELD * (math.log(c / a) + (1 - (c / b) ** 3) / 3)
    vtu = tmp_path / "sphere.vtu"
    out = _run(tools, "run_fea_static", doc_id=doc, material=STEEL, fixtures=CORNER,
               loads=[{"face": bore[0], "pressure": pressure}], plasticity={"tol": 1e-4},
               vtu_path=str(vtu))
    # The bore moves by what the yielded shell and the elastic one around it let it move. Had the
    # sphere stayed elastic it would have moved as Lame says; the difference is what stays.
    outside = (1 - NU) * YIELD * c**3 / (E * b**2)
    stays_outside = outside - 1.5 * (1 - NU) * pressure * a**3 * b / (E * (b**3 - a**3))
    points, moved = _field(vtu, "displacement")
    _, left = _field(vtu, "permanent_displacement")
    radius = np.linalg.norm(points, axis=1)
    rim = np.abs(radius - b) < 1e-3
    assert rim.sum() > 20
    for field, exact, within in ((moved, outside, 0.01), (left, stays_outside, 0.05)):
        radial = np.sum(field.reshape(-1, 3) * points, axis=1) / radius
        assert radial[rim] == pytest.approx(exact, rel=within)
    law = out["plasticity"]
    assert law["plastic_volume_mm3"] == pytest.approx(math.pi / 6 * (c**3 - a**3), rel=0.1)
    assert law["unloads_elastically"] is True
    assert law["permanent_disp_mm"] > stays_outside
    assert law["collapse_factor"] * pressure == pytest.approx(2 * YIELD * math.log(b / a), rel=0.01)
    assert out["summary"]["max_von_mises_mpa"] <= YIELD * 1.0001
    assert any(w.startswith("yielded:") for w in out["warnings"])


def test_a_tube_bursts_at_the_same_pressure_whatever_the_study_asks(tools):
    """Between two planes that hold its length: 2 Y / sqrt(3) ln(b/a)."""
    a, b = 20.0, 40.0
    doc = _quarter_tube(tools, "e2e burst", a, b, 30)
    bursts = 2 * YIELD / math.sqrt(3) * math.log(b / a)
    for share in (0.4, 1.4):
        out = json.loads(tools["run_fea_static"](
            doc_id=doc, material=STEEL, fixtures=[*CORNER, _roller("+z", 2)],
            loads=[{"face": _round_face(doc, a), "pressure": share * bursts}], plasticity={"tol": 1e-3}))
        assert out["ok"] is (share < 1), out
        assert share * out["plasticity"]["collapse_factor"] == pytest.approx(1.0, rel=0.005)


def test_a_thin_part_that_bends_is_not_said_to_carry_too_much(tools):
    """Clamped at one end, pushed at the other. The clamp also holds the width, so it takes 1.122 times M_p / L (measured
    on 1 mm elements, 0.75 mm in the metal that flows). The default mesh alone puts that at 1.156 times."""
    length, width, height = 80.0, 10.0, 4.0
    doc = _part(tools, "e2e thin", _box("Strip", (length, width, height), (0, 0, 0)))
    hand = YIELD * width * height**2 / 4 / length
    for share in (0.5, 1.14):  # the default mesh alone would carry the second one
        out = json.loads(tools["run_fea_static"](
            doc_id=doc, material=STEEL, fixtures=["-x"], loads=[{"face": "+x", "force": [0, 0, -share * hand]}],
            plasticity={"tol": 1e-3}))
        assert out["ok"] is (share < 1), out
        law = out["plasticity"]
        collapse = share * law["collapse_factor"]
        assert 1.115 < collapse < 1.14, law
        assert collapse / (1 + law["collapse_mesh_error_percent"] / 100) <= 1.122, law
        assert law["collapse_mesh_error_percent"] < 5, law
    assert "elastic-plastic collapse" in out["error"], out


def test_heat_through_a_tube_wall(tools, tmp_path):
    """T falls with the logarithm of the radius; the flux is highest at the bore, k dT / (a ln(b/a))."""
    a, b, k = 20.0, 40.0, 50.0
    doc = _quarter_tube(tools, "e2e heat", a, b, 30)
    out = _run(tools, "run_fea_thermal", doc_id=doc, material={"name": "s", "conductivity_w_mk": k},
               hot_faces=[{"face": _round_face(doc, a), "temperature": 100}],
               cold_faces=[{"face": _round_face(doc, b), "temperature": 20}],
               vtu_path=str(tmp_path / "h.vtu"))
    assert out["flux_max_w_m2"] == pytest.approx(k * 80 / (a / 1000 * math.log(b / a)), rel=0.05)
    points, heat = _field(tmp_path / "h.vtu", "temperature")
    radius = np.hypot(points[:, 0], points[:, 1])
    assert np.abs(heat - (100 - 80 * np.log(radius / a) / math.log(b / a))).max() < 0.8


@pytest.mark.parametrize("seconds, within, thin", [(0.1, 0.08, True), (1, 0.04, True), (10, 0.002, False)])
def test_sudden_heat_and_cold_on_a_block(tools, seconds, within, thin):
    """Before the far side feels it, a heated face warms by 2 q sqrt(t / (pi k rho c)), and a part that
    is cooled never gets hotter than it started."""
    q, k, rho_c = 2e5, 16.0, 7900 * 500
    doc = _part(tools, f"e2e sudden {seconds}", _box("Block", (40, 40, 40), (0, 0, 0)))
    study = {"doc_id": doc, "material": {"name": "s", "conductivity_w_mk": k, "density_g_cm3": 7.9},
             "specific_heat_j_kgk": 500}
    heated = _run(tools, "run_fea_thermal", **study, loads=[{"face": "+z", "flux_w_m2": q}],
                  transient={"t_end_s": seconds, "t_init_c": 20})
    rise = 2 * q * math.sqrt(seconds / (math.pi * k * rho_c))
    assert heated["summary"]["max_temp_c"] - 20 == pytest.approx(rise, rel=within)
    assert heated["summary"]["min_temp_c"] == 20
    assert any("heat_layer_thin" in w for w in heated.get("warnings", [])) is thin, heated.get("warnings")
    cooled = _run(tools, "run_fea_thermal", **study, cold_faces=[{"face": "+z", "temperature": 20}],
                  transient={"t_end_s": seconds, "t_init_c": 200})
    assert cooled["summary"]["max_temp_c"] == 200
    assert cooled["summary"]["min_temp_c"] == 20


def test_a_short_heat_pulse_is_not_averaged_away(tools):
    """1 s of heat somewhere in a run of 100 s: 2 q sqrt(t / (pi k rho c)) at the face."""
    q, k, rho_c = 2e5, 16.0, 7900 * 500
    doc = _part(tools, "e2e pulse", _box("Block", (40, 40, 40), (0, 0, 0)))
    study = {"doc_id": doc, "material": {"name": "s", "conductivity_w_mk": k, "density_g_cm3": 7.9},
             "specific_heat_j_kgk": 500, "mesh_size_mm": 3,
             "loads": [{"face": "+z", "flux_w_m2": q, "schedule": {"points": [[0, 0], [10, 1], [11, 0]]}}]}
    rise = 2 * q * math.sqrt(1 / (math.pi * k * rho_c))
    found = _run(tools, "run_fea_thermal", **study, transient={"t_end_s": 100, "t_init_c": 20})
    assert found["n_steps"] == 1000
    assert found["summary"]["max_temp_c"] - 20 == pytest.approx(rise, rel=0.03)
    coarse = _run(tools, "run_fea_thermal", **study, transient={"t_end_s": 100, "t_init_c": 20, "dt_s": 5})
    warning = next(w for w in coarse["warnings"] if "pulse_between_steps" in w)
    missing = float(warning.split("can be about ")[1].split(" ")[0])
    assert coarse["summary"]["max_temp_c"] - 20 + missing == pytest.approx(rise, rel=0.1)


@pytest.mark.parametrize("joint", [{}, {"interfaces": {"contact": [[1, 2]]}}], ids=["welded", "resting"])
def test_a_roller_carries_its_share_with_a_block_resting_on_the_beam(tools, joint):
    """Clamped at one end, on a roller at the other, loaded in the middle: 7 P L^3 / (768 E I)."""
    doc = _part(tools, f"e2e propped {len(joint)}", _box("Beam", (100, 10, 5), (0, 0, 0)),
                _box("Block", (4, 10, 4), (48, 0, 5)))
    out = _contact_result(tools, _run(
        tools, "run_fea_static", doc_id=doc, material=STEEL, **joint,
        fixtures=["-x", {"face": "+x", "dofs": [2]}], loads=[{"face": "+z", "force": [0, 0, -100]}]))
    assert out["summary"]["max_disp_mm"] == pytest.approx(
        7 * 100 * 100**3 / (768 * E * 10 * 5**3 / 12), rel=0.06)


def test_a_quarter_of_a_ball_on_a_block_matches_hertz(tools):
    """Two symmetry planes through both parts. Ball radius 100 mm, contact radius 2 mm."""
    force = 4 * E / (2 * (1 - NU**2)) * 2**3 / (3 * 100)
    cuts = [_box("CutX", (40, 80, 60), (-40, -40, -10), "cut"), _box("CutY", (80, 40, 60), (-40, -40, -10), "cut")]
    ball = {"op": "add_feature", "feature": {
        "type": "sphere", "name": "Ball", "at": [0, 0, 110], "params": {"radius": 100}}}
    dome = {"op": "add_feature", "feature": {
        "type": "boolean", "name": "Dome", "params": {"op": "common", "a": "$0", "b": "$1"}}}
    doc = _part(tools, "e2e quarter ball", ball, _rod("Trim", 10, 11, z=9), dome, *cuts, _rod("Block", 10, 10), *cuts)
    faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face"}})["matches"]
    planes = [_roller(f, axis) for f in faces for axis in (0, 1)
              if f.get("surf") == "plane" and f["normal"][axis] < -0.999]
    assert len(planes) == 4, faces
    out = _contact_result(tools, _run(
        tools, "run_fea_contact", doc_id=doc, material={**STEEL, "yield_mpa": 5000.0}, max_gap_mm=0.1,
        interface_size_mm=0.5, fixtures=["bottom", *planes], load=[{"face": "top", "force": [0, 0, -force / 4]}]))
    assert out.get("ok"), out
    pair = out["contact"]["pairs"][0]
    assert pair["contact_force_n"] == pytest.approx(force / 4, rel=1e-3)
    assert pair["contact_area_mm2"] == pytest.approx(math.pi, rel=0.06)
    assert pair["max_contact_pressure_mpa"] == pytest.approx(3 * force / (2 * math.pi * 2**2), rel=0.08)


def test_fatigue_equivalent_stress(tools):
    """Zero to full load: mean and amplitude are half the static stress each, and Goodman makes that
    a / (1 - a / Su). Three supports that slide leave the bar free to contract, so its stress is the same everywhere."""
    doc = _part(tools, "e2e fatigue", _box("Bar", (100, 10, 20), (0, 0, 0)))
    study = dict(doc_id=doc, material={**STEEL, "ultimate_mpa": 500.0, "endurance_mpa": 250.0},
                 fixtures=CORNER, loads=[{"face": "+x", "pressure": -100}])
    out = _run(tools, "run_fea_fatigue", **study, load_type="zero_based",
               load_case="axial", kf=1.0, stress_basis="resolved")
    assert out["theories"]["goodman"]["sa_eq_mpa"] == pytest.approx(50 / (1 - 50 / 500), rel=5e-3)


@pytest.mark.parametrize("units", ["aluminum", "scaled"])
def test_stretch_follows_the_material_and_not_the_stress(tools, units):
    """Same load on a softer metal: the same stress, more stretch. Ten times the size under the
    same pressure: the same stress, ten times the stretch."""
    scale = 10.0 if units == "scaled" else 1.0
    material = STEEL if units == "scaled" else {**STEEL, "E_mpa": 70000.0}
    doc = _part(tools, f"e2e {units}", _box("Bar", (100 * scale, 10 * scale, 20 * scale), (0, 0, 0)))
    out = _run(tools, "run_fea_static", doc_id=doc, material=material, fixtures=CORNER,
               loads=[{"face": "+x", "pressure": -50}])
    strain = 50 / material["E_mpa"]
    size = math.hypot(strain * 100, NU * strain * math.hypot(10, 20)) * scale
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(50, rel=1e-3)
    assert out["summary"]["max_disp_mm"] == pytest.approx(size, rel=1e-3)


def test_large_thin_parts_solve_without_a_mesh_size(tools):
    """Elements as small as the sheet is thick made millions of them, and both studies were refused."""
    pulled = _part(tools, "e2e large sheet", _box("Sheet", (400, 300, 1), (-200, -150, 0)), _rod("Hole", 5, 3, z=-1, mode="cut"))
    out = _run(tools, "run_fea_static", doc_id=pulled, material=STEEL, fixtures=[{"face": "-x"}], loads=[{"face": "+x", "force": [3000, 0, 0]}])
    ratio = 10 / 300  # Heywood: a hole in the middle of a strip, stress on the section that is left
    peak = 10.0 / (1 - ratio) * (2 + (1 - ratio) ** 3)
    assert out["summary"]["max_von_mises_mpa"] == pytest.approx(peak, rel=0.05)

    tray = _part(tools, "e2e tray", _box("Block", (300, 200, 120), (0, 0, 0)), _box("Inside", (297, 197, 120), (1.5, 1.5, 1.5), "cut"))
    study = dict(doc_id=tray, material=STEEL, fixtures=[{"face": "-z"}], loads=[{"face": "+z", "force": [100, 0, 0]}])
    alone, finer = (_run(tools, "run_fea_static", **study, **size)["summary"]["max_disp_mm"] for size in ({}, {"mesh_size_mm": 5.0}))
    assert alone == pytest.approx(finer, rel=0.01)
