"""The solver against published measurements of real parts (benchmarks/measured). The bounds are the differences that
README.md there reports and explains; a change that moves a result past them changes what we tell people."""
from __future__ import annotations

import math
import numpy as np
import pytest

from services.mcp import core_bridge

pytestmark = pytest.mark.skipif(not core_bridge.available(), reason="needs the engine")


def test_the_frequencies_of_long_aluminium_plates_are_those_two_laboratories_measured():
    from benchmarks.measured import twisted_plates

    thin, thick = (p for p in twisted_plates.DATA["plates"] if p["length_mm"] > p["width_mm"])
    for plate, twist in ((thin, 0), (thin, 60), (thick, 30)):
        rows = twisted_plates.compare(plate, twist)
        found = {r["mode"]: r for r in rows}
        for r in rows:
            assert r["solid_elements"] is None or r["chudware"] == pytest.approx(r["solid_elements"], rel=0.06), r
        for mode in ("first bending", "first torsion", "second torsion", "third torsion", "fourth bending"):
            measured = np.mean([v for v in (found[mode]["measured_t"], found[mode]["measured_u"]) if v])
            assert 0.0 < found[mode]["chudware"] / measured - 1 < 0.08, (mode, found[mode])


def test_bolted_beams_swing_as_measured_between_a_joint_pressed_in_rings_and_one_joined_all_over():
    from benchmarks.measured import bolted_beams as beams

    tools = beams.register()
    alone = beams.beam(tools, 5.0)["elastic_freqs_hz"]
    for row, hz in zip(beams.DATA["beam_modes"], alone):
        assert hz == pytest.approx(beams.measured(row), rel=0.03), row
    e_mpa = beams.fitted(alone)
    bolted = beams.bolted(tools, 5.0, e_mpa)
    joined = [hz for hz in bolted["joint"]["joined_hz"] if hz]
    # A flat plate under a washer, solved apart in rings, stays pressed out to 14.7 to 15.1 mm.
    ring = np.sqrt(bolted["joint"]["pressed_area_mm2"] / 2 / np.pi + (beams.BEAM["hole_diameter_mm"] / 2) ** 2)
    assert 14.2 < ring < 15.5
    for row, low, high in zip(beams.DATA["pair_modes"], bolted["elastic_freqs_hz"], joined, strict=True):
        if "against each other" in row["mode"]:
            assert 0.94 * row["measured"] < low < row["measured"] < high < 1.04 * row["measured"], (row, low, high)
        else:
            assert low == pytest.approx(row["measured"], rel=0.012), (row, low)


def test_a_bar_with_a_bolted_lap_joint_swings_as_measured_and_so_does_one_in_one_piece():
    from benchmarks.measured import lap_joint_beam as bar

    tools = bar.register()
    for row, hz in zip(bar.DATA["one_piece_modes"], bar.one_piece(tools), strict=True):
        assert hz == pytest.approx(row["measured"], rel=0.02 if "torsion" in row["mode"] else 0.004), row
    for row, pressed, joined in zip(bar.DATA["bolted_modes"], *bar.bolted(tools), strict=True):
        assert 0.975 * row["measured"] < pressed < row["measured"] < joined < row["authors_joined"], (row, pressed, joined)


def test_a_bar_that_hangs_free_moves_under_a_swinging_force_as_newton_says():
    from benchmarks.measured import lap_joint_beam as bar

    out = bar.driven(bar.register(), False, [5.0, 300.0], [[100, 0.002], [1000, 0.002]], 6.0)
    mass_kg = bar.LENGTH * bar.SIDE**2 * bar.STEEL["density_g_cm3"] * 1e-6
    away = bar.pad()[0]
    far, near = (one["accel_g"][0] for one in out["harmonic"]["at"])
    assert out["swinging_force_n"] == pytest.approx([0, 0, 1], abs=1e-9)
    # Force over mass, and the turning: a = F / m (1 + 12 x x_F / L^2). The far end stands almost still.
    for seen, x in ((far, bar.LENGTH / 2), (near, -bar.LENGTH / 2)):
        assert seen == pytest.approx(abs(1 + 12 * x * away / bar.LENGTH**2) / (9.80665 * mass_kg), abs=1.5e-3), x
    assert out["harmonic"]["peak_freq_hz"] == pytest.approx(246.9, rel=0.003)


def test_a_bolt_carries_what_strain_gauges_measured_in_a_closed_joint_and_little_less_in_an_open_one():
    from benchmarks.measured import bolted_cap as cap

    tools = cap.register()
    doc = cap.build(tools)
    for number, low, high in ((2, -0.08, -0.05), (4, 0.0, 0.01)):
        test = cap.DATA["tests"][number]
        assert low < cap.bolt_lb(cap.pull(tools, doc, test, 4.0)) / test["after_lb"] - 1 < high, test
    # Just open, a few points go on touching and letting go. The bolt then carries the whole load, and what the last of them
    # press: 11 lb. At 2300 lb nothing presses any more.
    assert 2249.8 < cap.bolt_lb(cap.pull(tools, doc, {**cap.DATA["tests"][2], "load_lb": 2250}, 4.6)) < 2265


def test_the_stress_at_a_hole_in_a_bent_plate_is_a_little_above_what_gauges_measured():
    from benchmarks.measured import bent_plate

    rows, sinks = bent_plate.compare()
    for station, _, *ours in rows[:2]:
        assert station["note"].startswith("edge of the hole")
        for stress in ours:
            assert 1.02 < stress / 6850 < 1.06, station  # the report's value at both edges
    for depth in sinks:
        assert depth == pytest.approx(bent_plate.DATA["deflection_in"]["value"], rel=0.07)


def test_the_stress_at_a_notch_is_what_gauges_measured_before_and_after_it_yields():
    from benchmarks.measured import notched_sheets

    sheet = next(s for s in notched_sheets.DATA["sheets"] if s["name"] == "N4")
    gauge, peak = notched_sheets.pull(sheet, 1.0, False)
    assert gauge == pytest.approx(sheet["elastic_factor"], rel=0.06) and peak >= gauge
    for average, measured in ((14, 3.72), (30, 1.95)):
        gauge, _ = notched_sheets.pull(sheet, average, True)
        assert gauge == pytest.approx(measured, rel=0.02), average


def test_strips_cut_at_an_angle_to_their_fibres_break_no_later_than_judged():
    from benchmarks.measured import angled_fibres as fibres

    for strip in fibres.DATA["strips"][4:8]:  # 30 to 75 degrees: the strengths come from the others
        together, _ = fibres.breaks_at(strip["degrees"])
        assert 0.88 < together / strip["broke_at_ksi"] < 1.0, strip
    promised = fibres.breaks_at(30)[1]
    assert promised > 1.2 * fibres.DATA["strips"][4]["broke_at_ksi"]  # each direction alone


def test_facings_wrinkle_later_than_judged():
    from benchmarks.measured import facing_wrinkling as wrinkling

    fine = wrinkling.compare()
    for r in fine:
        assert r["facings"] == 2 and r["stress_mpa"] == pytest.approx(wrinkling.PRESSED_MPA, rel=0.03), r
        # The rule is meant for design: below the weakest panel, by not more than half of the average.
        assert 0.5 * r["average"] < r["safe_mpa"] < 0.9 * r["lowest"], r
    # A mesh so coarse that it chips the edges of the facings must not lose the check, nor call more load safe.
    for r, good in zip(wrinkling.compare(40.0), fine):
        assert r["facings"] == 2 and r["safe_mpa"] < 1.03 * good["safe_mpa"], r


@pytest.mark.parametrize("core_mm", [12.7, 25.4])
def test_a_pressed_panel_with_a_free_end_buckles_as_a_whole(core_mm):
    """A column of two facings on a core that shears (Allen, 1969): 1 / P = 1 / (pi^2 E I / (4 L^2)) + 1 / S, with S = G b d^2 / c."""
    from benchmarks.measured import facing_wrinkling as wrinkling

    (length, width), skin = wrinkling.DATA["panel_mm"], wrinkling.DATA["facing"]
    thick, apart = skin["thickness_mm"], core_mm + skin["thickness_mm"]
    bends = math.pi**2 * skin["E_mpa"] * width * thick * apart**2 / 2 / (4 * length**2)
    shears = wrinkling.DATA["core"]["G13_mpa"] * width * apart**2 / core_mm
    factor = 1 / (1 / bends + 1 / shears) / (2 * wrinkling.PRESSED_MPA * width * thick)
    out = wrinkling.judge(wrinkling.register(), core_mm, sides_held=False)
    assert out["summary"]["buckling_load_factor"] == pytest.approx(factor, rel=0.02)
    assert (out["summary"].get("fos_note") == "Not valid: the part buckles under this load") == (factor < 1)
    assert all(("fos" in r) == (factor > 1) for r in out["directional"]["stresses"] if r["direction"] == "wrinkling")


def test_a_panel_with_thin_facings_gets_a_mesh_that_solves_without_a_size():
    """Its facings of 0.56 mm made every element of them as small, and the study ran out of memory."""
    from benchmarks.measured import facing_wrinkling as wrinkling

    out = wrinkling.judge(wrinkling.register(), 12.7, None)
    assert 8_000 < out["summary"]["summary_nodes_total"] < 60_000
    facings = [r for r in out["directional"]["stresses"] if r["direction"] == "wrinkling"]
    assert len(facings) == 2
    assert all(r["stress_mpa"] == pytest.approx(wrinkling.PRESSED_MPA, rel=0.03) for r in facings), facings


def test_panels_with_a_soft_core_swing_nearly_as_measured():
    from benchmarks.measured import sandwich_panels as sandwich

    rows = sandwich.compare(30.0)
    assert len(rows) == 9
    for r in rows:
        off = r["chudware"] / r["measured"] - 1
        # The shear modulus of the foam is known only as about 500 psi.
        assert (0.05 < off < 0.30) if r["panel"] == "2.1F" else (-0.02 < off < 0.06), r
        assert r["chudware"] < r["plate_theory"], r


def test_a_shaken_plate_answers_as_measured_at_its_middle():
    from benchmarks.measured import shaken_plate as plate

    tools = plate.register()
    out = plate.shake(tools, plate.build(tools), size=6.0)
    # The real frame is softer than rigid edges, by the same share at both frequencies where the middle stands still.
    first, second = (got / measured for got, measured in zip(plate.still(out), plate.DATA["still_hz"]["values"], strict=True))
    assert 1.05 < first < 1.09
    assert second == pytest.approx(first, rel=0.01)
    for mode, (hz, power) in zip(plate.MODES, plate.heard(out), strict=True):
        assert 1.05 < hz / mode["hz"] < 1.15, mode
        assert 0.7 < (power / mode["power_g2"]) ** 0.5 < 1.4, mode
    assert out["random"]["at"][0]["grms"] == pytest.approx(plate.DATA["overall_g2"]["measured"] ** 0.5, rel=0.05)


def test_the_walls_of_short_columns_buckle_a_little_above_the_tests_and_their_design_load_below_failure():
    from benchmarks.measured import local_buckling as walls

    tools = walls.register()
    for shape, number, high in (("channel", 11, 0.12), ("H", 11, 0.15)):
        column = next(c for c in walls.DATA["columns"] if (c["shape"], c["number"]) == (shape, number))
        ksi, design, _ = walls.buckle(tools, column)
        buckled, failed = walls.mean(column["buckled_ksi"]), walls.mean(column["failed_ksi"])
        assert 0.0 < ksi / buckled - 1 < high, (shape, ksi, buckled)
        assert -0.19 < design / buckled - 1 < 0.12 and design < 0.9 * failed, (shape, design, buckled, failed)


def test_no_measured_thin_cylinder_carried_less_than_its_design_load():
    from benchmarks.measured import thin_cylinders as cylinders

    for solved, long in cylinders.QUICK:
        group = next(g for g in cylinders.DATA["groups"] if g["solved"] == solved and long in g["long"])
        perfect, design, out = cylinders.collapse(solved, long, group["radius_in"])
        assert perfect > 1.6 * group["highest"], (solved, perfect)  # what a perfect cylinder would carry says little about a real one
        assert 0.6 < design / group["lowest"] < 1.0, (solved, design)
        assert out["curved_wall"]["rule"].startswith("compression"), out["curved_wall"]
