"""PCB antennas through openEMS: the model that is built, what is reported, and live runs where it is installed.

``CHUDWARE_OPENEMS`` names the program for a sandboxed test run. The references of the live tests are in
benchmarks/electromagnetics/openems_checks.py and openems_designs.py.
"""
from __future__ import annotations

import math

import numpy as np
import pytest

from services.ecad import antenna as ant
from services.sim.em import antenna_bridge as bridge
from services.sim.em import antenna_model as model
from services.sim.em import openems

live = pytest.mark.skipif(not openems.status()["installed"], reason="openEMS is not installed")
F0 = 2.45e9


def _absent(monkeypatch):
    monkeypatch.setattr(openems, "status", lambda: {"installed": False, "version": None, "detail": "not installed"})


def test_without_openems_there_is_no_simulated_figure(monkeypatch):
    _absent(monkeypatch)
    assert bridge.fullwave(ant.design_patch(F0)) == {"ok": False, "skipped": True, "solver": "openems", "reason": "not installed"}


@pytest.mark.parametrize("kind", ant.SUPPORTED_KINDS)
def test_design_equations_read_backwards_give_the_target(kind):
    out = bridge.analytic_resonance(ant.design_antenna(kind, F0))
    assert out["f_res_hz"] == pytest.approx(F0, rel=1e-4)
    assert "not an independent check" in out["note"]


def _boxes(case, tag, name=None):
    return [[[float(p.get(a)) for a in "XYZ"] for p in (box.find("P1"), box.find("P2"))]
            for node in case._properties.iter(tag) if name in (None, node.get("Name")) for box in node.iter("Box")]


@pytest.mark.parametrize("kind", ant.SUPPORTED_KINDS)
def test_the_model_is_the_design_on_its_board(kind):
    """Every copper shape of the design is there, the feed joins it to the ground, and so does the short."""
    design = ant.design_antenna(kind, F0)
    geometry = ant.design_geometry(design, None, (0.0, 0.0))
    case, names = model.build(design, geometry)
    h = design["dimensions"]["substrate_h_mm"]
    flat = {name: [np.array([[float(v.get("X1")), float(v.get("X2"))] for v in shape.iter("Vertex")])
                   for node in case._properties.iter("ConductingSheet") if node.get("Name") == name
                   for shape in node.iter("Polygon")] for name in ("top", "ground")}
    on_top = [z for z in geometry["zones"] if z["layer"] == "F.Cu"]
    assert len(flat["top"]) == len(geometry["tracks"]) + len(geometry["pads"]) + len(on_top)
    (ground,) = flat["ground"]
    if kind != "patch":
        assert np.ptp(ground[:, 0]) == pytest.approx(openems.C0 / F0 / 3 * 1e3)
    (laminate,) = _boxes(case, "Material")
    for shape in flat["top"] + [ground]:
        assert (shape >= laminate[0][:2]).all() and (shape <= laminate[1][:2]).all()
    (port,) = _boxes(case, "LumpedElement")
    posts = _boxes(case, "Metal")
    assert names == ["port1"] and len(posts) == len(geometry["vias"]) == (kind in ("ifa", "pifa"))
    for low, high in [port, *posts]:
        assert (low[2], high[2]) == (0.0, h)
        assert (ground.min(0) <= low[:2]).all() and (high[:2] <= ground.max(0)).all()
        assert model._covered([s.tolist() for s in flat["top"]], low[0] + 1e-6, low[1] - 1e-6)
    # The shapes, port and posts reach the mesh: each ends on a line of it.
    for low, high in [port, *posts]:
        for axis in range(3):
            assert {low[axis], high[axis]} <= set(case.lines[axis].tolist())


def test_an_array_stands_on_one_ground_and_is_driven_with_its_phases():
    design = ant.design_patch(F0)
    array = ant.linear_array(design, 3, 0.0, 30.0)
    drive = [np.exp(1j * math.radians(p)) for p in array["phases_deg"]]
    case, names = model.build(design, ant.design_geometry(design, array, (0.0, 0.0)), drive=drive)
    assert names == ["port1", "port2", "port3"]
    delays = [float(node.get("Delay")) for node in case._properties.iter("Excitation")]
    # exp(+jwt): a source that lags by 90 degrees starts a quarter period later.
    assert [d * F0 % 1 for d in delays] == pytest.approx([0.0, 0.25, 0.5], abs=1e-9)
    assert sum(1 for n in case._properties.iter("ConductingSheet") if n.get("Name") == "ground"
               for _ in n.iter("Polygon")) == 1


def test_the_band_is_the_one_round_the_match():
    hz = np.array([2.0, 2.2, 2.4, 2.45, 2.5, 2.7, 2.9]) * 1e9
    out = model.band(hz, np.array([-12.0, -5.0, -5.0, -20.0, -5.0, -5.0, -12.0]), F0)
    assert out["f_res_hz"] == F0
    assert out["band_hz"] == pytest.approx([2.41667e9, 2.48333e9], rel=1e-4)
    assert model.band(hz, np.full(7, -5.0), F0)["band_hz"] is None


@pytest.mark.parametrize("kind, options, key, value", (
    ("monopole", {"velocity_factor": 0.7}, "velocity_factor", 0.70 * 1.1), ("patch", {"velocity_factor": 0.5}, "velocity_factor", 0.55),
    ("ifa", {"meander_turns": 0, "velocity_factor": 0.8}, "velocity_factor", 0.8 * math.sqrt(1.1))))
def test_retuning_goes_the_right_way(kind, options, key, value):
    """Tuned 10 % high: the next design must be larger."""
    dims = ant.design_antenna(kind, F0, **options)["dimensions"]
    assert bridge._retune(dims, 1.1 * F0)[key] == pytest.approx(value, rel=1e-3)


@live
def test_a_patch_agrees_with_a_separate_solver():
    """benchmarks/electromagnetics/antennas.py, which shares no code with openEMS, puts this patch 0.5 % above its target."""
    out = bridge.fullwave(ant.design_patch(5.8e9))
    assert out["ok"] and out["solver_detail"]["settled"], out
    assert out["off_target_pct"] == pytest.approx(0.5, abs=2.0)
    assert out["solver_detail"]["power_balance"] == pytest.approx(1.0, abs=0.01)
    assert 0.5 < out["radiation_efficiency"] < 0.9 and "not been compared" in out["note"]
