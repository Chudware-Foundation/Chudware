"""Closed-form line impedance against the 2-D field solver, exact theory and the engine's copy."""
from __future__ import annotations

import itertools
import math
import os

import pytest
from scipy.special import ellipk

from services.ecad import impedance as z0
from services.ecad.field2d import solve

WIDTHS = (0.1, 0.2, 0.8)
GAPS = (0.1, 0.2, 0.5)
HEIGHTS = (0.1, 0.5, 1.0)


def _off(got: dict, ref: dict, key: str = "z0") -> float:
    return abs(got[key] / ref[key] - 1.0)


@pytest.mark.parametrize("er", [1.0, 2.2, 4.4, 10.2])
@pytest.mark.parametrize("t", [0.0, 0.02, 0.18])
def test_microstrip_matches_the_field_solver(er, t):
    for w in (0.1, 0.3, 1.0, 2.0, 4.0, 10.0):
        got, ref = z0.microstrip_z0(w, 1.0, t, er), solve((w,), 0.0, t, ((1.0, er, 0.0),))
        assert _off(got, ref) < 0.02, w
        assert _off(got, ref, "eeff") < 0.035, w


@pytest.mark.parametrize("w", [0.05, 0.3, 1.0, 4.0])
def test_thin_stripline_matches_cohns_exact_result(w):
    k = math.tanh(math.pi * w / 2.0)
    exact = 376.730313668 / 4.0 / math.sqrt(4.4) * ellipk(1.0 - k * k) / ellipk(k * k)
    assert z0.stripline_z0(w, 1.0, 0.0, 4.4)["z0"] == pytest.approx(exact, rel=0.006)


@pytest.mark.parametrize("t", [0.05, 0.15, 0.25])
def test_stripline_matches_the_field_solver(t):
    half = (((1.0 - t) / 2.0, 4.4, 0.0),)
    for w in (0.1, 0.3, 1.0, 4.0):
        assert _off(z0.stripline_z0(w, 1.0, t, 4.4), solve((w,), 0.0, t, half, half)) < 0.01, w


@pytest.mark.parametrize("ratio,limit", [(1.0, 0.015), (2.0, 0.03), (3.5, 0.055), (10.0, 0.14)])
def test_stripline_off_centre_matches_the_field_solver(ratio, limit):
    for w, (e1, e2) in itertools.product((0.1, 0.3, 0.6), ((4.4, 4.4), (3.5, 4.5))):
        got = z0._offset_stripline(w, 0.1, e1, 0.1 * ratio, e2, 0.0175)
        ref = solve((w,), 0.0, 0.0175, ((0.1, e1, 0.0),), ((0.1 * ratio, e2, 0.0),))
        assert _off(got, ref) < limit, (w, e1, e2)


@pytest.mark.parametrize("t", [0.0, 0.035, 0.07])
def test_grounded_coplanar_matches_the_field_solver(t):
    for w, s, h in itertools.product((0.15, 0.8, 2.0), GAPS, (0.1, 0.5, 1.6)):
        got = z0.coplanar_z0(w, s, h, t, 4.4)
        ref = solve((w,), 0.0, t, ((h, 4.4, 0.0),), coplanar=(s, s))
        assert _off(got, ref) < 0.05, (w, s, h)


@pytest.mark.parametrize("t,limit", [(0.0, 0.01), (0.035, 0.035), (0.07, 0.075)])
def test_pairs_match_the_field_solver(t, limit):
    for w, s, h in itertools.product(WIDTHS, GAPS, HEIGHTS):
        side = ((h, 4.3, 0.0),)
        surface = z0.diff_pair_z0(w, s, h, t, 4.3)
        buried = z0.diff_pair_z0(w, s, 2.0 * h + t, t, 4.3, "stripline")
        assert _off(surface, solve((w, w), s, t, side), "z0_diff") < limit, (w, s, h)
        assert _off(buried, solve((w, w), s, t, side, side), "z0_diff") < limit, (w, s, h)


def test_a_far_neighbour_changes_nothing_and_a_near_one_only_lowers():
    for kind in ("microstrip", "stripline"):
        far = z0.diff_pair_z0(0.3, 5.0, 0.4, 0.035, 4.3, kind)
        near = z0.diff_pair_z0(0.3, 0.1, 0.4, 0.035, 4.3, kind)
        assert far["z0_diff"] == pytest.approx(2.0 * far["z0_se"], rel=0.02)
        assert near["z0_diff"] < far["z0_diff"] <= 2.0 * far["z0_se"]


@pytest.mark.parametrize("call", [
    lambda: z0.microstrip_z0(0.0, 0.2, 0.035, 4.3), lambda: z0.microstrip_z0(0.2, 0.2, 0.035, 0.9),
    lambda: z0.stripline_z0(0.2, 0.03, 0.035, 4.3), lambda: z0.coplanar_z0(0.2, 0.0, 0.2, 0.0, 4.3),
    lambda: z0.diff_pair_z0(0.2, math.nan, 0.2, 0.0, 4.3),
    lambda: z0.diff_pair_z0(0.2, 0.2, 0.2, 0.0, 4.3, "broadside")])
def test_geometry_outside_a_model_is_refused(call):
    with pytest.raises(ValueError):
        call()


@pytest.mark.skipif(not os.environ.get("CHUDWARE_LIBCHUDWARE"), reason="needs the native engine")
def test_the_engine_gives_the_same_numbers():
    from scripts.sim_audit import _load_core_bridge
    core, reason = _load_core_bridge()
    assert core is not None, reason

    def same(got, ref):
        for key in ("z0", "z0_se", "z0_diff", "eeff", "delay_ps_per_mm"):
            if key in ref:
                assert got[key] == pytest.approx(ref[key], rel=1e-9), key
        assert got["model"] == ref["model"]

    for w, s, h, t in itertools.product((0.1, 0.4, 3.0), (0.1, 0.5), (0.1, 1.6), (0.0, 0.035)):
        size = {"w": w, "s": s, "h": h, "t": t, "er": 4.3}
        for mode, ref in (("microstrip", z0.microstrip_z0(w, h, t, 4.3)),
                          ("stripline", z0.stripline_z0(w, h, t, 4.3)),
                          ("coplanar", z0.coplanar_z0(w, s, h, t, 4.3)),
                          ("diff_pair", z0.diff_pair_z0(w, s, h, t, 4.3))):
            same(core.call("ecad_impedance", {"mode": mode, **size}), ref)
        same(core.call("ecad_impedance", {"mode": "diff_pair", "kind": "stripline", **size}),
             z0.diff_pair_z0(w, s, h, t, 4.3, "stripline"))

    def copper(name):
        return {"id": name, "type": "copper", "thickness": 0.0175}

    board = {"stackup": {"layers": [
        copper("F.Cu"), {"type": "dielectric", "thickness": 0.1, "er": 3.9},
        copper("In1.Cu"), {"type": "dielectric", "thickness": 0.35, "er": 4.6}, copper("B.Cu")]},
        "tracks": [{"id": name, "net": name, "layer": name, "width": 0.15, "p1": [0, 0], "p2": [10, 0]}
                   for name in ("F.Cu", "In1.Cu")]}
    for name in ("F.Cu", "In1.Cu"):
        same(core.call("ecad_impedance", {"mode": "track", "board": board, "track_or_net": name}),
             z0.track_impedance(board, name))
