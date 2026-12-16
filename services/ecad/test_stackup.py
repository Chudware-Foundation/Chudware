"""Tests for the stackup advisor (services.ecad.stackup).

House style: plain main() + asserts, runnable as ``python -m services.ecad.test_stackup``.

REFERENCE VALIDATION: the 4-layer 50R/100R solve is checked against the
PUBLISHED JLCPCB JLC04161H-7628 controlled-impedance stackup:

  * Stackup layers/heights: https://jlcpcb.com/impedance — JLC04161H-7628: outer Cu 0.035 mm,
    7628 prepreg 0.2104 mm (Er 4.4), inner Cu 0.0152 mm, core 1.065 mm (Er 4.6), 1.6 mm total.
  * Published routing structures (JLCPCB's impedance calculator output, as republished in the
    JITX JLC04161H_7628 fab module,
    https://docs-testing.jitx.com/en/latest/jitxlib/jitxlib.jlcpcb.JLC04161H_7628.html):
      50R single-ended  outer layers: w = 0.3244 mm
      90R differential  outer layers: w = 0.2332 mm, gap = 0.15 mm
      100R differential outer layers: w = 0.1722 mm, gap = 0.15 mm

  The solver must reproduce this stackup exactly (it selects the published dielectric menu) and
  its 2D field solver, with JLC's mask and etch figures, must land on JLC's published widths.
"""
from __future__ import annotations

from services.ecad import schema
from services.ecad import stackup as stk
from services.ecad.board_em import DEFAULT_ETCH_MM, DEFAULT_MASK, net_impedance
from services.ecad.field2d import solve
from services.ecad.stackup import StackupInfeasible


def _pct(a: float, b: float) -> float:
    return abs(a - b) / b * 100.0


def test_profiles_load():
    names = stk.list_profiles()
    assert "jlc_4layer_7628" in names, names
    assert "jlc_6layer_3313" in names, names
    assert "generic_2layer" in names, names
    for n in names:
        p = stk.get_profile(n)
        assert p["copper_layers"] >= 1 and p["stackup_layers"], n
        # copper layer ids in each profile must match the canonical schema naming
        cu = [ly["id"] for ly in p["stackup_layers"] if ly["type"] == "copper"]
        assert cu == schema.copper_layer_ids(p["copper_layers"]), (n, cu)
    try:
        stk.get_profile("nope")
        assert False, "unknown profile must raise"
    except ValueError as e:
        assert "jlc_4layer_7628" in str(e)


def test_reference_jlc_4layer_50r_100r():
    """DoD: the 4-layer 50R/100R solve reproduces the published JLC04161H-7628 reference."""
    sol = stk.solve_stackup(4, {"se_50": 50.0, "diff_100": {"type": "diff", "z0": 100.0},
                                "diff_90": {"type": "diff", "z0": 90.0}},
                            profile="jlc_4layer_7628")

    # 1) Stackup reproduces the published JLC04161H-7628 build exactly (menu selection).
    layers = sol["stackup"]["layers"]
    th = {ly["id"]: ly["thickness"] for ly in layers}
    assert th["pp1"] == 0.2104 and th["pp2"] == 0.2104, th      # 7628 prepreg
    assert th["core1"] == 1.065, th                              # published core
    assert th["F.Cu"] == 0.035 and th["In1.Cu"] == 0.0152, th    # published coppers
    assert [ly["id"] for ly in layers if ly["type"] == "copper"] == \
        ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"]
    assert sol["layer_roles"] == {"F.Cu": "signal", "In1.Cu": "plane_gnd",
                                  "In2.Cu": "plane_pwr", "B.Cu": "signal"}

    # 2) JLC's published structures (its own field solver, mask and etch included) read within
    #    5% of their targets here: ~52.1, ~91.5 and ~101.8 ohm.
    mask = tuple(DEFAULT_MASK[k] for k in ("thickness", "over_copper", "er", "loss_tangent"))
    for name, widths, gap, key in (("se_50", (0.3244,), 0.0, "z0"),
                                   ("diff_90", (0.2332, 0.2332), 0.15, "z0_diff"),
                                   ("diff_100", (0.1722, 0.1722), 0.15, "z0_diff")):
        published = solve(widths, gap, 0.035, ((0.2104, 4.4, 0.02),), mask=mask,
                          etch=DEFAULT_ETCH_MM)[key]
        geo = sol["geometries"][name]["layers"]["F.Cu"]
        assert _pct(published, sol["geometries"][name]["z0_target"]) <= 5.0, (name, published)
        assert abs(geo["z0"] - sol["geometries"][name]["z0_target"]) <= 0.1, geo
        assert geo["reference_layers"] == ["In1.Cu"], geo
    assert sol["geometries"]["diff_100"]["diff_gap"] == 0.15


def test_solution_round_trips_through_checker():
    """A solved geometry, routed on a board carrying the solved stackup, must read back at the
    target through the same net_impedance path ecad_check_impedance uses."""
    sol = stk.solve_stackup(4, {"se_50": 50.0}, profile="jlc_4layer_7628")
    board = schema.new_board("b")
    stk.apply_solution(board, sol)
    w = sol["geometries"]["se_50"]["track_width"]
    board["nets"].append({"name": "CLK", "class": "se_50"})
    board["tracks"] = [{"id": "t1", "net": "CLK", "layer": "F.Cu", "width": w,
                        "p1": [0.0, 0.0], "p2": [10.0, 0.0]}]
    r = net_impedance(board, "CLK", 50.0)
    assert r["within_tolerance"] and abs(r["z0"] - 50.0) <= 0.1, r["z0"]


def test_apply_solution_wires_net_classes():
    """Solved geometries land in board net classes with the exact keys autoroute/DRC read."""
    sol = stk.solve_stackup(4, {"se_50": 50.0, "diff_100": {"type": "diff", "z0": 100.0}},
                            profile="jlc_4layer_7628")
    board = schema.new_board("b")
    res = stk.apply_solution(board, sol, net_map={"se_50": ["CLK"],
                                                  "diff_100": ["USB_DP", "USB_DN"]})
    assert res["assigned"] == {"CLK": "se_50", "USB_DP": "diff_100", "USB_DN": "diff_100"}
    assert board["stackup"]["copper_layers"] == 4
    assert len(board["stackup"]["layers"]) == 7

    # The C++ autoroute (core/ecad/autoroute.cpp) reads width/gap/via/clearance straight
    # from these net-class keys — assert the contract keys directly (its own ctest covers
    # the reading).
    cls_se = board["net_classes"]["se_50"]
    cls_df = board["net_classes"]["diff_100"]
    assert cls_se["track_width"] == sol["geometries"]["se_50"]["track_width"]
    assert cls_df["track_width"] == sol["geometries"]["diff_100"]["track_width"]
    assert cls_df["diff_gap"] == sol["geometries"]["diff_100"]["diff_gap"]
    assert (cls_se["via_diameter"], cls_se["via_drill"]) == (0.45, 0.3)
    assert cls_se["clearance"] >= 0.09

    # DRC clearance honours the class when both shapes share it
    from services.ecad import drc as drc_mod
    a = drc_mod._Shape("seg", "CLK", ["F.Cu"], "t1", pts=([0, 0], [1, 0]))
    b = drc_mod._Shape("seg", "CLK", ["F.Cu"], "t2", pts=([0, 1], [1, 1]))
    assert drc_mod._clearance_for(board, a, b) == board["net_classes"]["se_50"]["clearance"]

    # unknown class in net_map fails loudly
    try:
        stk.apply_solution(board, sol, net_map={"nope": ["X"]})
        assert False, "unknown class must raise"
    except ValueError as e:
        assert "nope" in str(e)


def test_infeasible_names_binding_constraint():
    # 120R single-ended on the JLC 4-layer outer dielectric needs ~0.013 mm — far below the
    # 0.09 mm fab minimum: must fail naming min_trace.
    try:
        stk.solve_stackup(4, {"hot": 120.0}, profile="jlc_4layer_7628")
        assert False, "must be infeasible"
    except StackupInfeasible as e:
        assert e.binding == "min_trace", e.binding
        assert "min_trace" in str(e)
    # 20R single-ended on a thick 2-layer core: even the 5 mm-wide fab maximum only gets down
    # to ~29 ohm -> max_trace binds.
    try:
        stk.solve_stackup(2, {"bus": 20.0}, profile="generic_2layer")
        assert False, "must be infeasible"
    except StackupInfeasible as e:
        assert e.binding == "max_trace", e.binding
    # 150R differential is out of reach at min_trace on every candidate gap -> min_trace binds.
    try:
        stk.solve_stackup(4, {"lvds": {"type": "diff", "z0": 200.0}}, profile="jlc_4layer_7628")
        assert False, "must be infeasible"
    except StackupInfeasible as e:
        assert e.binding in ("min_trace", "max_trace"), e.binding


def test_other_layer_counts_solve():
    # 6-layer JLC-style menu: inner signal layers classify as stripline and solve.
    sol6 = stk.solve_stackup(6, {"se_50": 50.0}, profile="auto")
    assert sol6["profile"] == "jlc_6layer_3313"
    inner = [cu for cu in sol6["signal_layers"] if cu.startswith("In")]
    assert inner, sol6["signal_layers"]
    for cu in inner:
        assert sol6["geometries"]["se_50"]["layers"][cu]["kind"] == "stripline"
    # 2-layer generic FR-4: 50R microstrip needs a ~2.9 mm trace (honest physics).
    sol2 = stk.solve_stackup(2, {"se_50": 50.0}, profile="generic_2layer")
    w = sol2["geometries"]["se_50"]["layers"]["F.Cu"]["width"]
    assert 2.5 <= w <= 3.3, w
    # mismatched layer count vs profile fails loudly
    try:
        stk.solve_stackup(6, {"se_50": 50.0}, profile="jlc_4layer_7628")
        assert False
    except ValueError as e:
        assert "4" in str(e)


def test_target_normalization():
    try:
        stk.solve_stackup(4, {"x": {"type": "coax", "z0": 50}}, profile="jlc_4layer_7628")
        assert False
    except ValueError as e:
        assert "coax" in str(e)
    try:
        stk.solve_stackup(4, {}, profile="jlc_4layer_7628")
        assert False
    except ValueError as e:
        assert "target" in str(e)


def main():
    test_profiles_load()
    test_reference_jlc_4layer_50r_100r()
    test_solution_round_trips_through_checker()
    test_apply_solution_wires_net_classes()
    test_infeasible_names_binding_constraint()
    test_other_layer_counts_solve()
    test_target_normalization()
    print("test_stackup: all tests passed")


if __name__ == "__main__":
    main()
