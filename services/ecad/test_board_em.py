"""Field solver, routed-board impedance, return path, crosstalk and fab limits."""
from __future__ import annotations

import math

import pytest

from services.ecad import board_em, fab_check, schema, si_rules, stackup
from services.ecad.field2d import loss_db_per_mm, solve
from services.ecad.impedance import coplanar_z0

MIL = 0.0254
PREPREG = ((0.2104, 4.4, 0.02),)                 # JLC04161H-7628 outer dielectric


# ------------------------------------------------------------------ solver against references

@pytest.mark.parametrize("height,gap,z_odd,z_even", [(1, 0.5, 62.133, 68.215),
                                                     (3, 1.0, 105.409, 139.670)])
def test_coupled_stripline_matches_exact_theory(height, gap, z_odd, z_even):
    # Zero-thickness pair in air between planes, https://atlc.sourceforge.net/accuracy.html
    half = ((height / 2, 1.0, 0.0),)
    r = solve((1.0, 1.0), gap, 0.0, half, half)
    assert r["z0_odd"] == pytest.approx(z_odd, rel=0.01)
    assert r["z0_even"] == pytest.approx(z_even, rel=0.01)


@pytest.mark.parametrize("height,z_diff", [(8.5, 99.55), (7.9, 96.9), (9.1, 101.9)])
def test_differential_microstrip_matches_polar(height, z_diff):
    # https://www.polarinstruments.com/products/si/ECSM_sensitivity.pdf
    r = solve((12 * MIL, 12 * MIL), 9 * MIL, 1.2 * MIL, ((height * MIL, 4.2, 0.0),), etch=MIL)
    assert r["z0_diff"] == pytest.approx(z_diff, rel=0.01)


def test_coated_pair_matches_polar():
    r = solve((0.120, 0.120), 0.244, 0.042, ((0.078, 4.1, 0.0),), mask=(0.030, 0.015, 3.59, 0.0))
    assert r["z0_diff"] == pytest.approx(90.30, rel=0.01)
    assert r["z0_even"] == pytest.approx(51.18, rel=0.01)


def test_single_lines_match_hyperlynx():
    # https://peer.asee.org/4705.pdf
    assert solve((6 * MIL,), 0.0, 1.35 * MIL, ((3 * MIL, 3.9, 0.0),))["z0"] == \
        pytest.approx(47.3, rel=0.01)
    half = ((9 * MIL, 4.5, 0.0),)
    assert solve((6 * MIL,), 0.0, 1.35 * MIL, half, half)["z0"] == pytest.approx(51.0, rel=0.01)


def test_ground_copper_beside_the_trace_matches_the_coplanar_formula():
    r = solve((0.3,), 0.0, 0.0, ((0.5, 4.5, 0.0),), coplanar=(0.15, 0.15))
    assert r["z0"] == pytest.approx(coplanar_z0(0.3, 0.15, 0.5, 0.0, 4.5)["z0"], rel=0.015)


def test_coupling_and_loss_behave():
    close = solve((0.2, 0.2), 0.15, 0.035, PREPREG)
    far = solve((0.2, 0.2), 0.60, 0.035, PREPREG)
    assert close["kb"] > 4 * far["kb"] > 0 and close["kf"] < 0
    stripline = solve((0.2, 0.2), 0.2, 0.0, PREPREG, PREPREG)
    assert abs(stripline["kf"]) < 1e-3           # no far-end noise in one dielectric
    low, high = (loss_db_per_mm((0.3,), 0.0, 0.035, PREPREG, freq_ghz=f, roughness_um=2.0)
                 for f in (1.0, 4.0))
    assert high["dielectric_db_per_mm"] == pytest.approx(4 * low["dielectric_db_per_mm"])
    assert high["conductor_db_per_mm"] > 2 * low["conductor_db_per_mm"]


def test_crosstalk_matches_the_even_and_odd_modes():
    """Near-end noise of a long pair, each end terminated in the pair's own impedance, is exactly
    Ze/(Ze+Z) - Zo/(Zo+Z); far-end noise is half the difference of the two modes' delays, over one
    trace's delay. The solver's weak-coupling sums read up to 10 % low at the tightest gap."""
    def slowness(ohm, section, key):
        air = tuple(tuple((h, 1.0, 0.0) for h, _, _ in side) for side in section)
        return solve((0.2, 0.2), gap, 0.035, *air)[key] / ohm

    for above in ((), PREPREG):
        for gap in (0.1, 0.2, 0.4, 0.8):
            r = solve((0.2, 0.2), gap, 0.035, PREPREG, above)
            even, odd = r["z0_even"], r["z0_odd"]
            z = math.sqrt(even * odd)
            assert r["kb"] == pytest.approx(even / (even + z) - odd / (odd + z), rel=0.03, abs=2e-4)
            even_slow = slowness(even, (PREPREG, above), "z0_even")
            odd_slow = slowness(odd, (PREPREG, above), "z0_odd")
            assert r["kf"] == pytest.approx((odd_slow - even_slow) / (odd_slow + even_slow),
                                            rel=0.10, abs=2e-4)


# Resistance in ohm per metre from the diffusion of current inside the copper itself, meshed at a
# 14th of a skin depth: a separate method that needs neither the surface rule nor its limits.
@pytest.mark.parametrize("ghz, w, t, h, h2, ohm_per_m", [
    (1.0, 0.12, 0.035, 0.10, 0.0, 46.35), (1.0, 0.30, 0.035, 0.16, 0.0, 24.40),
    (1.0, 3.00, 0.035, 1.60, 0.0, 3.207), (1.0, 0.60, 0.070, 0.16, 0.0, 14.08),
    (1.0, 0.12, 0.017, 0.20, 0.2, 49.29), (1.0, 0.30, 0.035, 0.30, 0.3, 21.21),
    (1.0, 1.00, 0.035, 0.30, 0.3, 7.864), (1.0, 0.10, 0.035, 0.10, 0.1, 49.14),
    (10.0, 0.30, 0.035, 0.16, 0.0, 77.27), (10.0, 0.12, 0.017, 0.20, 0.2, 154.4),
    (0.1, 0.12, 0.017, 0.20, 0.2, 16.42), (0.02, 0.30, 0.035, 0.16, 0.0, 3.600),
    (0.005, 0.12, 0.035, 0.10, 0.0, 5.030)])
def test_copper_loss_matches_the_current_inside_the_copper(ghz, w, t, h, h2, ohm_per_m):
    section = (w,), 0.0, t, ((h, 4.2, 0.0),), ((h2, 4.2, 0.0),) if h2 else ()
    nepers = loss_db_per_mm(*section, freq_ghz=ghz)["conductor_db_per_mm"] * math.log(10) / 20
    ohm = nepers * 2 * solve(*section)["z0"] * 1e3
    assert ohm == pytest.approx(ohm_per_m, rel=0.075 if ghz >= 1 else 0.12)


# ------------------------------------------------------------------ boards

def _board(planes=("In1.Cu",), net_class=None, nets=("SIG",)):
    board = schema.new_board("em")
    board["stackup"] = stackup.solve_stackup(4, {"x": 50}, "jlc_4layer_7628")["stackup"]
    board["net_classes"]["fast"] = net_class or {}
    board["nets"] += [{"name": n, "class": "fast"} for n in nets]
    for layer in planes:
        _zone(board, layer, [[-10, -10], [110, -10], [110, 30], [-10, 30]])
    return board


def _zone(board, layer, polygon):
    board["zones"].append({"id": schema.next_id(board, "z"), "net": "GND", "layer": layer,
                           "polygon": polygon, "filled_polys": [polygon]})


def _track(board, net, p1, p2, width=0.35, layer="F.Cu"):
    board["tracks"].append({"id": schema.next_id(board, "t"), "kind": "segment", "net": net,
                            "layer": layer, "width": width, "p1": list(p1), "p2": list(p2)})


def test_a_necked_trace_fails_even_when_its_first_segment_is_right():
    board = _board()
    _track(board, "SIG", (0, 0), (1, 0))
    _track(board, "SIG", (1, 0), (45, 0), width=0.12)
    r = board_em.net_impedance(board, "SIG", 50.0)
    assert not r["within_tolerance"] and r["off_target_mm"] == pytest.approx(44, abs=0.3)
    assert r["z0_max"] > 70 and r["complete"]


def test_a_short_neck_at_a_pin_is_reported_not_failed():
    board = _board()
    _track(board, "SIG", (0, 0), (40, 0))
    _track(board, "SIG", (40, 0), (41, 0), width=0.12)
    r = board_em.net_impedance(board, "SIG", 50.0)
    assert r["within_tolerance"] and r["off_target_mm"] == pytest.approx(1.0)


def test_no_plane_copper_is_never_complete():
    board = _board(planes=())
    _track(board, "SIG", (0, 0), (40, 0))
    assert not board_em.net_impedance(board, "SIG", 50.0)["complete"]
    _zone(board, "In2.Cu", [[-10, -10], [110, -10], [110, 30], [-10, 30]])
    # The only plane is the far one: solved over it, not over the empty layer next door.
    r = board_em.net_impedance(board, "SIG", 50.0)
    assert r["segments"][0]["reference_layers"] == ["In2.Cu"] and r["z0"] > 90


def test_pour_beside_the_trace_lowers_impedance():
    board = _board()
    _track(board, "SIG", (0, 0), (40, 0))
    alone = board_em.net_impedance(board, "SIG")["z0"]
    for y in (0.275, -5.275):
        _zone(board, "F.Cu", [[-5, y], [60, y], [60, y + 5], [-5, y + 5]])
    r = board_em.net_impedance(board, "SIG")
    assert r["segments"][0]["ground_gap_mm"] == [0.1, 0.1] and r["z0"] < alone - 3


def test_pair_that_diverges_fails():
    board = _board(nets=("D_P", "D_N"))
    _track(board, "D_P", (0, 0), (10, 0), 0.2)
    _track(board, "D_N", (0, 0.35), (10, 0.35), 0.2)
    good = board_em.pair_impedance(board, "D_P", "D_N", 95.0)
    assert good["within_tolerance"] and good["uncoupled_mm"] == 0
    assert good["segments"][0]["gap_mm"] == pytest.approx(0.15)
    _track(board, "D_P", (10, 0), (50, 0), 0.2)
    _track(board, "D_N", (10, 5), (50, 5), 0.2)
    bad = board_em.pair_impedance(board, "D_P", "D_N", 95.0)
    assert not bad["within_tolerance"] and bad["uncoupled_mm"] == pytest.approx(40, abs=0.3)


def test_split_plane_and_missing_stitching_via_are_found():
    cls = {"z0_target": 50}
    solid = _board(net_class=cls)
    _track(solid, "SIG", (0, 0), (40, 0))
    assert board_em.check_return_path(solid) == ([], [])
    split = _board(planes=(), net_class=cls)
    _zone(split, "In1.Cu", [[-5, -5], [20, -5], [20, 5], [-5, 5]])
    _zone(split, "In1.Cu", [[21, -5], [60, -5], [60, 5], [21, 5]])
    _track(split, "SIG", (0, 0), (40, 0))
    found, _ = board_em.check_return_path(split)
    assert [v["rule"] for v in found] == ["si_return_path"]
    assert found[0]["locs"][0][0] == pytest.approx(20.5, abs=0.2)

    hop = _board(planes=("In1.Cu", "In2.Cu"), net_class=cls)
    _track(hop, "SIG", (0, 0), (20, 0))
    _track(hop, "SIG", (20, 0), (40, 0), layer="B.Cu")
    hop["vias"].append({"id": "v1", "net": "SIG", "at": [20, 0], "diameter": 0.45, "drill": 0.2})
    assert [v["rule"] for v in board_em.check_return_path(hop)[0]] == ["si_return_via"]
    hop["vias"].append({"id": "v2", "net": "GND", "at": [21, 0], "diameter": 0.45, "drill": 0.2})
    assert board_em.check_return_path(hop)[0] == []


def test_crosstalk_flags_close_runs_only():
    for pitch, hit in ((0.45, True), (2.0, False)):
        board = _board(net_class={"rise_time_ps": 200})
        board["nets"].append({"name": "QUIET", "class": "default"})
        _track(board, "SIG", (0, 0), (60, 0))
        _track(board, "QUIET", (0, pitch), (60, pitch))
        found, unchecked = board_em.check_crosstalk(board, [])
        assert bool(found) is hit and not unchecked


def test_sicheck_judges_declared_impedance_and_says_what_it_could_not_check():
    board = _board(net_class={"z0_target": 50})
    _track(board, "SIG", (0, 0), (40, 0), width=0.12)
    r = si_rules.run_sicheck(board)
    assert [v["rule"] for v in r["violations"]] == ["si_impedance"] and r["unchecked"] == []
    board["tracks"] = []
    r = si_rules.run_sicheck(board)
    assert r["violations"] == [] and "not routed" in r["unchecked"][0]


def test_unrouted_group_unpaired_class_and_wrong_driver_are_not_passes():
    board = _board(nets=("A1", "A2"), net_class={
        "match_tolerance_mm": 0.5, "pair_skew_mm": 0.1,
        "termination": {"scheme": "series", "driver_ref": "U99"}})
    text = " | ".join(si_rules.run_sicheck(board)["unchecked"])
    assert "not routed" in text and "no _P/_N" in text and "U99" in text


# ------------------------------------------------------------------ solver-backed stackups

def test_solved_widths_read_back_on_target_on_every_layer():
    sol = stackup.solve_stackup(6, {"se": 50, "d": {"type": "diff", "z0": 100}}, "jlc_6layer_3313")
    board = _board(planes=())
    stackup.apply_solution(board, sol, net_map={"se": ["SIG"], "d": ["D_P", "D_N"]})
    for layer in ("In1.Cu", "In4.Cu"):
        _zone(board, layer, [[-10, -10], [110, -10], [110, 30], [-10, 30]])
    for layer in sol["signal_layers"]:
        board["tracks"] = []
        se, d = (sol["geometries"][k]["layers"][layer] for k in ("se", "d"))
        _track(board, "SIG", (0, 0), (40, 0), se["width"], layer)
        pitch = d["width"] + d["gap"]
        _track(board, "D_P", (0, 10), (40, 10), d["width"], layer)
        _track(board, "D_N", (0, 10 + pitch), (40, 10 + pitch), d["width"], layer)
        assert board_em.net_impedance(board, "SIG", 50)["z0"] == pytest.approx(50, abs=0.5)
        assert board_em.pair_impedance(board, "D_P", "D_N", 100)["z0"] == pytest.approx(100, abs=1)


def test_custom_stackup_carries_its_specs_to_the_board():
    profile = {"name": "mine", "copper_layers": 2, "board_thickness": 0.8,
               "layer_roles": ["signal", "plane_gnd"], "solder_mask": False, "etch_mm": 0.0,
               "stackup_layers": [{"id": "F.Cu", "type": "copper", "thickness": 0.035},
                                  {"id": "d", "type": "core", "thickness": 0.2, "er": 3.5,
                                   "loss_tangent": 0.002},
                                  {"id": "B.Cu", "type": "copper", "thickness": 0.035}]}
    sol = stackup.solve_stackup(2, {"rf": 50}, profile)
    board = schema.new_board("rf")
    stackup.apply_solution(board, sol)
    assert board["rules"]["solder_mask"] is False
    assert board["rules"]["layer_roles"]["B.Cu"] == "plane_gnd"
    direct = solve((sol["geometries"]["rf"]["track_width"],), 0.0, 0.035, ((0.2, 3.5, 0.002),))
    assert direct["z0"] == pytest.approx(50, abs=0.5)
    with pytest.raises(ValueError, match="er"):
        stackup.solve_stackup(2, {"rf": 50}, {**profile, "stackup_layers": [
            {**l, "er": 0.5} if l["type"] == "core" else l for l in profile["stackup_layers"]]})


# ------------------------------------------------------------------ fab limits, voltage, current

def test_fab_limits_follow_layers_and_copper_weight():
    assert fab_check.fab_limits("JLCPCB", 2)["limits"]["trace"] == 0.10
    assert fab_check.fab_limits("jlcpcb", 4)["limits"]["trace"] == 0.09
    assert fab_check.fab_limits("jlcpcb", 2, 0.07)["limits"]["trace"] == 0.16
    with pytest.raises(ValueError, match="no published limits"):
        fab_check.fab_limits("oshpark", 4, 0.07)
    with pytest.raises(ValueError, match="unknown"):
        fab_check.fab_limits({"tarce": 0.1}, 2)


def test_the_same_board_passes_one_house_and_fails_another():
    for fab, rules in (("jlcpcb", []), ("oshpark", ["fab_trace_width", "fab_via_drill"])):
        board = _board()
        _track(board, "SIG", (0, 0), (10, 0), width=0.11)
        board["vias"].append({"id": "v1", "net": "SIG", "at": [0, 0], "diameter": 0.5, "drill": 0.2})
        fab_check.apply_fab(board, fab)
        assert [v["rule"] for v in fab_check.check_fab(board)["violations"]] == rules


def test_aspect_ratio_pad_ring_and_missing_limits():
    board = _board()
    board["vias"].append({"id": "v1", "net": "GND", "at": [0, 0], "diameter": 0.3, "drill": 0.15})
    board["footprints"].append({"id": "fp1", "ref": "J1", "pos": [5, 5], "pads": [
        {"id": "1", "type": "thru_hole", "pos": [0, 0], "size": [1.1, 1.1],
         "drill": {"diameter": 1.0}}]})
    assert fab_check.check_fab(board)["unchecked"]
    fab_check.apply_fab(board, "jlcpcb")
    r = fab_check.check_fab(board)
    assert [v["rule"] for v in r["violations"]] == ["fab_annular_pad", "fab_aspect_ratio"]
    assert r["unchecked"] == []
    fab_check.apply_fab(board, {"name": "shop", "trace": 0.1})
    assert "shop: no published space limit" in fab_check.check_fab(board)["unchecked"]


def test_fab_rules_only_tighten():
    board = _board()
    board["rules"]["clearance"] = 0.2
    board["rules"]["track_width_min"] = 0.05
    changed = fab_check.apply_fab(board, "jlcpcb")["rules_tightened"]
    assert board["rules"]["clearance"] == 0.2 and changed["track_width_min"] == 0.09


def test_voltage_and_current_rules():
    assert fab_check.voltage_spacing_mm(48) == 0.6
    assert fab_check.voltage_spacing_mm(600, internal=True) == pytest.approx(0.5)  # source's example
    assert fab_check.current_width_mm(1.0, 0.035) == pytest.approx(0.30, abs=0.01)
    board = _board(net_class={"voltage_v": 120, "current_a": 3})
    fab_check.apply_voltage(board, "fast")
    assert board["net_classes"]["fast"]["clearance"] == 0.6
    _track(board, "SIG", (0, 0), (10, 0), width=0.3)
    assert [v["rule"] for v in fab_check.check_fab(board)["violations"]] == ["current_width"]
    board["net_classes"]["fast"]["clearance"] = 0.25
    assert "voltage_clearance" in [v["rule"] for v in fab_check.check_fab(board)["violations"]]


def test_voltage_clearance_never_drops_below_the_board_clearance():
    """#384: a 16 V class got 0.1 mm on a board whose default clearance was 0.15 mm."""
    from services.ecad import si_rules

    board = _board(net_class={})
    board["rules"]["clearance"] = 0.12
    board["net_classes"]["default"] = {"clearance": 0.15, "track_width": 0.25}
    res = si_rules.set_net_class(board, "motor", {"voltage_v": 16, "current_a": 1}, ["M1"])
    assert board["net_classes"]["motor"]["clearance"] == 0.15
    assert res["clearance_from"] == {"clearance": 0.15, "board_clearance": 0.15, "given": None,
                                     "voltage_spacing": fab_check.voltage_spacing_mm(16)}
    assert fab_check.voltage_spacing_mm(16) < 0.15
    # A higher voltage still wins, and a larger explicit clearance is kept.
    si_rules.set_net_class(board, "hv", {"voltage_v": 120})
    assert board["net_classes"]["hv"]["clearance"] == 0.6
    si_rules.set_net_class(board, "wide", {"voltage_v": 16, "clearance": 0.3})
    assert board["net_classes"]["wide"]["clearance"] == 0.3
