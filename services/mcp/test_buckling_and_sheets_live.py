"""Parts that buckle and thin sheets that stretch, against theory and through the tools a user calls, like ``test_end_to_end_theory_live.py``.

A file of their own, because the gate gives each file to one worker and these take as long as all the others there.
"""
from __future__ import annotations

import math
import re
import sys
from pathlib import Path

import numpy as np
import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import core_bridge as cb  # noqa: E402
from services.mcp.test_end_to_end_theory_live import E, STEEL, _box, _part, _rod, _run, tools  # noqa: E402, F401
from services.mcp.test_fea_contact_live import _contact_result  # noqa: E402

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)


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
    if joint.startswith("bolted"):  # pushed sideways it bends more, almost as if it were clamped below
        pushed = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material=steel, load=[{"face": {"near": top}, "force": [0, 30, -load]}], **setup))["summary"]
        x = math.pi / 2 / math.sqrt(factor)
        assert pushed["max_disp_large_movement_mm"] / pushed["max_disp_mm"] == pytest.approx(3 * (math.tan(x) - x) / x**3, rel=0.02)
    if joint.startswith("standing"):
        assert 0.93 * math.pi**2 * 2e5 * 20**4 / 12 / 4 / 300**2 < factor * load < math.pi**2 * 2e5 * 20**4 / 12 / 4 / 300**2
    then = study(1.01 * factor)
    assert then["summary"]["buckling_load_factor"] == pytest.approx(1 / 1.01, abs=0.005)
    assert then["summary"]["min_fos"] is None
    assert any(text.startswith("buckles_under_this_load") for text in then["warnings"])


def test_a_post_that_is_pressed_pulls_harder_at_its_bolts(tools):
    """A post on a flange with a bolt on each side, pushed sideways with 60 N and pressed with 7000 N. Its bending at the flange is tan x / x times as high as
    without the press, with x from its buckling load, and so is the difference between its bolts."""
    holes = [{"op": "add_feature", "feature": {"type": "cylinder", "name": f"Hole {i}", "mode": "cut", "at": [x, 0, z], "params": {"radius": 2.75, "height": 30}}}
             for i, (x, z) in enumerate([(-13, 4), (13, 4), (-13, 11), (13, 11)])]
    doc = _part(tools, "pressed post on bolts", _box("Base", (40, 14, 8), (-20, -7, 0)), *holes[:2], _box("Flange", (40, 14, 6), (-20, -7, 8)), *holes[2:],
                _box("Post", (8, 8, 120), (-4, -4, 14), "add"))

    def study(force):
        out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 5000}, mesh_size_mm=6, interface_size_mm=3,
                                          fixtures=[{"near": [0, 0, 0]}], load=[{"face": {"near": [0, 0, 134]}, "force": force}], max_gap_mm=0.2,
                                          bolts=[{"head": [x, 0, 14], "nut": [x, 0, 0], "size": "M5", "grade": "8.8"} for x in (-13, 13)]))
        left, right = (row["added_by_load_n"] for row in out["bolts"]["bolts"])
        return left - right, out["summary"].get("buckling_load_factor")

    alone, both = study([60, 0, 0])[0], study([60, 0, -7000])
    x = math.pi / 2 / math.sqrt(both[1])
    assert math.tan(x) / x > 2
    assert both[0] / alone == pytest.approx(math.tan(x) / x, rel=0.05)


@pytest.mark.parametrize("press, push", [(3e4, 300), (5e4, 150)])
def test_a_post_that_friction_holds_bends_more_as_it_is_pressed(tools, press, push):
    """A loose post on a plate. Its top moves sideways 3 (tan x - x) / x^3 times as far as without the press, x^2 = P L^2 / E I, here with its own buckling load."""
    doc = _part(tools, f"post held by friction {press}", _box("Base", (60, 60, 20), (-30, -30, -10)), _box("Post", (20, 20, 300), (-10, -10, 10)))
    out = _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 5000}, fixtures=["-z"], max_gap_mm=0.1,
                                      load=[{"face": {"near": [0, 0, 310]}, "force": [0, push, -press]}], friction=0.3))["summary"]
    x = math.pi / 2 / math.sqrt(out["buckling_load_factor"])

    def sideways(moved):  # the corner of the top that moves most also sinks: by what the post gets shorter, and by 10 mm times how far the top tilts
        sinks, tilt = press * 300 / (400 * 2e5), 10 * 1.5 / 300
        return (math.sqrt(moved**2 * (1 + tilt**2) - sinks**2) - sinks * tilt) / (1 + tilt**2)

    assert sideways(out["max_disp_large_movement_mm"]) / sideways(out["max_disp_mm"]) == pytest.approx(3 * (math.tan(x) - x) / x**3, rel=0.03)
    assert out["max_von_mises_large_movement_mpa"] > 1.05 * out["max_von_mises_mpa"]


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


STRONG = {"E_mpa": 2e5, "yield_mpa": 15000, "ultimate_mpa": 20000, "endurance_mpa": 5000}


def _goodman(amplitude, mean):
    return amplitude / (1 - max(mean, 0) / STRONG["ultimate_mpa"])


@pytest.mark.parametrize("cycle, exact", [("zero_based", _goodman(185.0, 185.0)), ("reversed", _goodman(331.6, 43.2))])
def test_a_life_counts_how_a_sheet_stretches(tools, cycle, exact):
    """A strip 1 mm thick and 100 long between walls under 0.1 MPa, by von Karman's equations: 416 and -330 MPa at its two faces. A share of one linear solve gives 228 and 447."""
    out = _run(tools, "run_fea_fatigue", doc_id=_part(tools, f"worn strip {cycle}", _box("Strip", (100, 20, 1), (0, 0, 0))), material={**STRONG, "nu": 0.3}, load_type=cycle, kf=1.0,
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}], loads=[{"face": "+z", "pressure": 0.1}], load_case="axial", stress_basis="resolved")
    assert exact * 0.99 < out["theories"]["goodman"]["sa_eq_mpa"] < exact * 1.05
    assert any("life comes from its real stress" in text for text in out["warnings"])


@pytest.mark.parametrize("pull, cycle, high", [(-1, "zero_based", 1.02), (-1, "reversed", 1.08), (1, "reversed", 1.08)])
def test_a_life_counts_how_a_pressed_bar_bends(tools, pull, cycle, high):
    """Half of its buckling load along it and 5 N from the side: M = F L tan(x) / x pressed and F L tanh(x) / x pulled, x^2 = P L^2 / EI. Linear: 17.6 and 35.2 MPa."""
    force = 0.5 * math.pi**2 * 2e5 * 180 / 4 / 200**2
    x = math.pi / 2 * math.sqrt(0.5)
    pressed, pulled = force / 60 + 5 * 200 * 3 / 180 * math.tan(x) / x, force / 60 + 5 * 200 * 3 / 180 * math.tanh(x) / x
    exact = pressed / 2 if cycle == "zero_based" else (pressed + pulled) / 2
    out = _run(tools, "run_fea_fatigue", doc_id=_part(tools, f"worn bar {pull} {cycle}", _box("Bar", (200, 10, 6), (0, 0, 0))), material={**STRONG, "nu": 0.0}, load_type=cycle, kf=1.0,
               fixtures=["-x"], loads=[{"face": "+x", "force": [pull * force, 0, -5]}], load_case="axial", stress_basis="resolved")
    assert exact * 0.99 < out["theories"]["goodman"]["sa_eq_mpa"] < exact * high
    assert out["cycle_loads"] == ([0.0, 1.0] if cycle == "zero_based" else [-1.0, 0.0, 1.0])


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
# digits. Linear theory gives 0.5332, 1.600, 1.422, 7.109 and 25.00 mm. The stress is the von Mises stress at the held edge.
@pytest.mark.parametrize("part, load, exact_mm, within, pull_n, exact_mpa", [
    ("plate", 0.1, 0.4745, 0.005, None, 164.4), ("plate", 0.3, 1.0142, 0.005, None, 432.1), ("strip", 0.05, 0.5734, 0.005, 352.5, 208.8),
    ("strip", 0.1, 0.8969, 0.005, 863.4, 370.0), ("strip", 0.5, 1.9271, 0.005, 4041.8, 1207.3), ("glued strip", 0.5, 1.9271, 0.005, 4041.8, 1207.3),
    ("arm", 5, 23.56, 0.02, None, None), ("arm", 1, None, None, None, None)])
def test_a_thin_part_says_how_far_it_really_moves(tools, part, load, exact_mm, within, pull_n, exact_mpa):
    steel = {"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}
    more = {}
    if part == "plate":  # radius 50, 1 mm thick, held all around
        doc = _part(tools, "round plate", _rod("Plate", 50, 1))
        fixtures, loads = [{"near": [0, 50, 0.5]}, {"near": [0, -50, 0.5]}], [{"face": "+z", "pressure": load}]
    elif part != "arm":  # 100 mm between two walls, 20 mm wide, 1 mm thick
        doc = _part(tools, part, *([_box("Strip", (100, 20, 1), (0, 0, 0))] if part == "strip" else
                                   [_box("Half", (50, 20, 1), (0, 0, 0)), _box("Other half", (50, 20, 1), (50, 0, 0))]))
        fixtures, loads = ["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}], [{"face": "+z", "pressure": load}]
        more = {} if part == "strip" else {"interfaces": {"default": "bonded"}}
    else:
        doc = _part(tools, "arm", _box("Arm", (100, 4, 1), (0, 0, 0)))
        fixtures, loads = ["-x"], [{"face": "+x", "force": [0, 0, -load]}]
    out = _run(tools, "run_fea_static", doc_id=doc, material=steel, fixtures=fixtures, loads=loads, **more)
    warned = any(text.startswith("large_movement") for text in out.get("warnings") or [])
    assert warned == (exact_mm is not None)
    assert ("max_von_mises_large_movement_mpa" in out["summary"]) == (exact_mpa is not None)
    if exact_mm is None:
        assert "max_disp_large_movement_mm" not in out["summary"]
        return
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=within)
    if exact_mpa:
        assert out["summary"]["max_von_mises_large_movement_mpa"] == pytest.approx(exact_mpa, rel=0.015)
    if pull_n:
        ends = [support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]]
        assert ends == pytest.approx([-pull_n, pull_n], rel=0.01)


@pytest.mark.parametrize("share, side", [(0.04, 20), (0.09, 20), (0.5, 5), (0.9, 1)])
def test_a_bar_that_is_pressed_while_it_bends_has_more_stress(tools, share, side):
    """A bar of 200 x 10 x 6 mm, clamped at one end, pushed sideways at the other and pressed with a share of its buckling load. Exact: the sag grows by
    3 (tan x - x) / x^3 and the bending at the clamp by tan x / x, with x^2 = P L^2 / EI. The safety factor counts that. Near buckling x comes from the
    buckling load of the same mesh, which is 0.2 % higher."""
    force = share * math.pi**2 * 2e5 * 180 / 4 / 200**2
    summary = _run(tools, "run_fea_static", doc_id=_part(tools, f"pressed bar {share}", _box("Bar", (200, 10, 6), (0, 0, 0))), fixtures=["-x"],
                   material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 355}, loads=[{"face": "+x", "force": [-force, 0, -side]}])["summary"]
    assert summary["buckling_load_factor"] == pytest.approx(1 / share, rel=0.005)
    x = math.pi / 2 / math.sqrt(summary["buckling_load_factor"])
    bends, presses = side * 200 * 3 / 180, force / 60
    sag, shorter = side * 200**3 / 3 / 2e5 / 180, force * 200 / 2e5 / 60
    further = math.hypot(sag * 3 * (math.tan(x) - x) / x**3, shorter) / math.hypot(sag, shorter)
    assert summary["max_disp_large_movement_mm"] / summary["max_disp_mm"] == pytest.approx(further, rel=0.02 if share == 0.9 else 0.003)
    more = summary["max_von_mises_large_movement_mpa"] / summary["max_von_mises_mpa"]
    assert more == pytest.approx((bends * math.tan(x) / x + presses) / (bends + presses), rel=0.005)
    assert summary["min_fos"] == summary["min_fos_large_movement"] == pytest.approx(355 / summary["max_von_mises_large_movement_mpa"], rel=1e-3)


# The same strip after a change of temperature, from von Karman's equations. The heat pushes with P = E' h (1.3 alpha dT - stretch of the sag), E' = E / 0.91,
# and a strip under a push P and a pressure q has a closed form. Linear theory gives 14.22 mm per MPa and the pull of the heat alone. 15 degrees are 1.4 times
# from buckling. The stress is allowed to read high, by that of the corner where the clamp meets the side. The arm is free to grow, so heat changes nothing.
@pytest.mark.parametrize("pressure, warmer, exact_mm, pull_n, exact_mpa", [
    (0.1, 5, 0.9745, 676.1, 381.8), (0.1, -20, 0.6401, 1812.9, 344.9), (0.1, -50, 0.4168, 3617.2, 367.2), (0.05, 15, 0.8546, -245.8, 257.0), (0.02, 15, 0.5501, -703.6, 169.3),
    (0, 50, 23.56, None, None)])
def test_heat_changes_how_far_a_thin_part_moves(tools, pressure, warmer, exact_mm, pull_n, exact_mpa):
    strip = pull_n is not None
    doc = _part(tools, f"heated part {pressure} {warmer}", _box("Part", (100, 20 if strip else 4, 1), (0, 0, 0)))
    out = _run(tools, "run_fea_static", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000},
               temperature={"uniform_c": 20 + warmer, "reference_c": 20, "alpha_per_k": 1.2e-5},
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}] if strip else ["-x"],
               loads=[{"face": "+z", "pressure": pressure} if strip else {"face": "+x", "force": [0, 0, -5]}])
    assert any(text.startswith("large_movement") for text in out["warnings"])
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=0.005 if strip else 0.02)
    if strip:
        pull = [support["force_n"][0] + support["stretch_force_n"][0] for support in out["reactions"]["supports"][:2]]
        assert pull == pytest.approx([-pull_n, pull_n], rel=0.015)
        assert 0.98 < out["summary"]["max_von_mises_large_movement_mpa"] / exact_mpa < 1.15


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
    assert (out.get("frequencies_hz") or out.get("freqs_hz"))[:3] == pytest.approx(exact_hz, rel=0.003)
    assert any(text.startswith("large_movement") for text in out["warnings"])


SHAKEN = {"E_mpa": 2e5, "nu": 0.3, "density_g_cm3": 7.8, "yield_mpa": 15000, "ultimate_mpa": 20000, "endurance_mpa": 5000}


# The same strip shaken with 100 g far below its first frequency, so as if a pressure of 0.00765 MPa came and went. Exact: how the stress at the walls and the
# pull on them change with the pressure by von Karman's equations. Without the stretch of the sag: 142, 447 and 1341 MPa, 34.0 MPa for all, and no pull.
@pytest.mark.parametrize("pressure, steady_mpa, swing_mpa, steady_n, swing_n", [(0.02, 89.3, 33.27, 78.1, 54.3), (0.1, 370.0, 22.24, 863.4, 76.3), (0.3, 839.7, 15.37, 2606.6, 59.3)])
def test_shaking_counts_how_a_load_stretches_a_sheet(tools, pressure, steady_mpa, swing_mpa, steady_n, swing_n):
    out = _run(tools, "run_fea_frequency_response", doc_id=_part(tools, f"shaken strip {pressure}", _box("Strip", (100, 20, 1), (0, 0, 0))), material=SHAKEN, n_modes=12,
               base_accel_g=100, sweep_hz=[20, 60], excitation_dir=[0, 0, 1], loads=[{"face": "+z", "pressure": pressure}],
               fixtures=["-x", "+x", {"face": "-y", "dofs": [1]}, {"face": "+y", "dofs": [1]}])["shaking"]["sine"]
    assert out["peak_parts_mpa"]["steady"] == pytest.approx(steady_mpa, rel=0.015)
    assert out["peak_parts_mpa"]["shaking"] == pytest.approx(swing_mpa, rel=0.025)
    wall = out["supports"][1]
    assert wall["steady_force_n"][0] == pytest.approx(steady_n, rel=0.01)
    assert wall["force_n"][0] - wall["steady_force_n"][0] == pytest.approx(swing_n, rel=0.015)


def test_shaking_counts_how_a_pressed_bar_bends(tools):
    """Half of its buckling load and 5 N from the side: the bending at the clamp is tan x / x = 1.82 times as high, x^2 = P L^2 / EI. The linear stress is 35.2 MPa."""
    force = 0.5 * math.pi**2 * 2e5 * 180 / 4 / 200**2
    x = math.pi / 2 * math.sqrt(0.5)
    out = _run(tools, "run_fea_frequency_response", doc_id=_part(tools, "shaken bar", _box("Bar", (200, 10, 6), (0, 0, 0))), material=SHAKEN, n_modes=6, base_accel_g=1e-3,
               sweep_hz=[1, 5], excitation_dir=[0, 0, 1], loads=[{"face": "+x", "force": [-force, 0, -5]}], fixtures=["-x"])["shaking"]["sine"]
    assert out["peak_parts_mpa"]["steady"] == pytest.approx(5 * 200 * 3 / 180 * math.tan(x) / x + force / 60, rel=0.03)


def _strip_on_a_stop(tools, name, pressure, **more):
    doc = _part(tools, name, _box("Strip", (100, 20, 1), (-50, -10, -0.5)), _box("Stop", (10, 20, 10), (-5, -10, -11.1)))
    sides = [{"face": {"near": [20, y, 0]}, "dofs": [1]} for y in (-10, 10)]  # a wide strip
    return _contact_result(tools, _run(tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, max_gap_mm=0.8, mesh_size_mm=3,
                                       interface_size_mm=1, load=[{"face": {"near": [0, 0, 0.5]}, "pressure": pressure}],
                                       fixtures=[{"near": [-50, 0, 0]}, {"near": [50, 0, 0]}, *sides, {"near": [0, 0, -11.1]}], **more))


@pytest.mark.parametrize("warmer, exact_pull_n, exact_mpa, high", [(-10, 1083.7, 304.7, 1.1), (15, -599.7, 232.0, 1.3)])
def test_a_heated_strip_that_comes_to_rest_on_a_stop_pulls(tools, warmer, exact_pull_n, exact_mpa, high):
    """The next test's strip at 0.1 MPa. Exact: the tension is that of its stretch less (1 + nu) alpha dT. The wall also keeps it from getting thicker, which adds stress."""
    out = _strip_on_a_stop(tools, f"heated strip over a stop {warmer}", 0.1, temperature={"uniform_c": 20 + warmer, "reference_c": 20, "alpha_per_k": 1.2e-5})
    wall = out["reactions"]["supports"][1]
    assert wall["force_n"][0] + wall["stretch_force_n"][0] == pytest.approx(exact_pull_n, rel=0.03)
    assert exact_mpa < out["summary"]["max_von_mises_large_movement_mpa"] < exact_mpa * high


@pytest.mark.parametrize("pressure, exact_mm, exact_pull_n, exact_mpa", [(0.05, 0.5734, 352, 208.8), (0.1, 0.6, 413, 276.0), (1.0, 0.9087, 1883, 1122.9)])
def test_a_strip_that_comes_to_rest_on_a_stop_pulls(tools, pressure, exact_mm, exact_pull_n, exact_mpa):
    """The strip with a stop of 10 mm 0.6 mm below it. At 0.05 MPa only the linear strip reaches the stop, at 1 MPa it bends on beside it. Exact: a clamped
    beam with the tension of its own stretch, in finite differences, with the stop as a limit. Elements of 1.5 mm have half the error of the stress."""
    out = _strip_on_a_stop(tools, f"strip over a stop {pressure}", pressure)
    assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(exact_mm, rel=0.01)
    assert abs(out["reactions"]["supports"][0]["stretch_force_n"][0]) == pytest.approx(exact_pull_n, rel=0.02)
    assert out["summary"]["max_von_mises_large_movement_mpa"] == pytest.approx(exact_mpa, rel=0.07 if pressure == 1.0 else 0.025)
    assert any(text.startswith("large_movement") for text in out["warnings"])


def test_a_bolted_lid_that_comes_to_rest_on_a_stop_pulls_at_its_bolts(tools):
    """The lid below with a stop 0.6 mm under its middle. CalculiX with large movement: 313.6 N. The linear result asks for 12 N."""
    def hole(name, x, z):
        return {"op": "add_feature", "feature": {"type": "cylinder", "name": name, "mode": "cut", "at": [x, 0, z], "params": {"radius": 2.75, "height": 40}}}

    doc = _part(tools, "lid on a stop", _box("Left", (20, 20, 15), (-70, -10, -15)), hole("A", -60, -7), _box("Right", (20, 20, 15), (50, -10, -15)), hole("B", 60, -7),
                _box("Lid", (140, 20, 1), (-70, -10, 0)), hole("C", -60, 0), hole("D", 60, 0), _box("Stop", (10, 20, 10), (-5, -10, -10.6)))
    out = _contact_result(tools, _run(
        tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, load=[{"face": {"near": [0, 0, 1]}, "pressure": 0.1}], max_gap_mm=0.8,
        bolts=[{"head": [x, 0, 1], "nut": [x, 0, -15], "size": "M5", "grade": "8.8"} for x in (-60, 60)], mesh_size_mm=4, interface_size_mm=2.5, friction=0.1,
        fixtures=[{"near": [-60, 0, -15]}, {"near": [60, 0, -15]}, {"near": [0, 0, -10.6]},
                  {"face": {"near": [25, -10, 0.5]}, "dofs": [1]}, {"face": {"near": [25, 10, 0.5]}, "dofs": [1]}]))
    assert [face["friction_needed_n"] for face in out["bolts"]["clamped_faces"][:2]] == pytest.approx([313.6] * 2, rel=0.03)
    support = out["reactions"]["supports"][0]
    assert abs(support["force_n"][0] + support["stretch_force_n"][0]) == pytest.approx(313.6, rel=0.02)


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


@pytest.mark.parametrize("friction, gap", [(None, 0), (0.1, 0), (0.1, 0.1)])
def test_the_bolts_of_a_thin_lid_have_to_hold_its_pull(tools, friction, gap):
    """The lid above on one bolt at each end: the friction needed is its pull. The linear result asks for a sixth of it, and for a fortieth where friction is solved
    for. Takes more than 25 contact steps. A gap below the lid that the bolts close changes little. CalculiX in 3D, with the lid joined to the block where the bolt
    presses it, has 1.020 mm and 785.2 N where the block's edge holds the lid too, and 825.7 N where the lid slides on it."""
    def hole(name, x, z):
        return {"op": "add_feature", "feature": {"type": "cylinder", "name": name, "mode": "cut", "at": [x, 0, z], "params": {"radius": 2.75, "height": 40}}}

    doc = _part(tools, f"bolted lid {friction} {gap}", _box("Left", (20, 20, 15), (-70, -10, -15)), hole("A", -60, -7), _box("Right", (20, 20, 15), (50, -10, -15)), hole("B", 60, -7),
                _box("Lid", (140, 20, 1), (-70, -10, gap)), hole("C", -60, 0), hole("D", 60, 0))
    out = _contact_result(tools, _run(
        tools, "run_fea_contact", doc_id=doc, material={"E_mpa": 2e5, "nu": 0.3, "yield_mpa": 15000}, max_gap_mm=0.2, load=[{"face": {"near": [0, 0, 1 + gap]}, "pressure": 0.1}],
        bolts=[{"head": [x, 0, 1 + gap], "nut": [x, 0, -15], "size": "M5", "grade": "8.8"} for x in (-60, 60)], mesh_size_mm=4, interface_size_mm=2.5,
        fixtures=[{"near": [-60, 0, -15]}, {"near": [60, 0, -15]}, {"face": {"near": [0, -10, 0.5 + gap]}, "dofs": [1]}, {"face": {"near": [0, 10, 0.5 + gap]}, "dofs": [1]}],
        **({"friction": friction} if friction else {})))
    assert [face["friction_needed_n"] for face in out["bolts"]["clamped_faces"]] == pytest.approx([785.2] * 2, rel=0.04)
    support = out["reactions"]["supports"][0]
    assert abs(support["force_n"][0] + support["stretch_force_n"][0]) == pytest.approx(785.2, rel=0.04)
    if not gap:
        assert out["summary"]["max_disp_large_movement_mm"] == pytest.approx(1.020, rel=0.005)
    assert 0.75 < out["summary"]["max_von_mises_large_movement_mpa"] / out["summary"]["max_von_mises_mpa"] < 0.9
    if friction:
        assert out["bolts"]["verdict"] == "fail" and max(face["slip_safety_factor"] for face in out["bolts"]["clamped_faces"]) < 0.85
    assert abs(out["reactions"]["supports"][0]["force_n"][0]) < 200
    assert any(text.startswith("large_movement") for text in out["warnings"])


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
