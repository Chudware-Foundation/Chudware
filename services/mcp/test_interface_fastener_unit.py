"""Deterministic interface and fastener checks without a live engine or daemon."""
import math

import pytest

from services.mcp.interface_check_tools import (
    _check_coaxiality, _check_fastener_passthrough, _check_hole_pattern,
    _cylinders_from_faces, _interface_cylinders,
)


def _bore(dia, x=0.0, axis=(0.0, 0.0, 1.0)):
    return {"dia": dia, "radius": dia / 2, "centroid": (x, 0.0, 0.0),
            "axis": axis, "kind": "bore"}


def _check(a, b, fastener="M8", **kwargs):
    findings = []
    result = _check_fastener_passthrough(a, b, fastener, findings,
                                         "a", "b", "A", "B", **kwargs)
    return result, findings


def test_metric_series_and_parallel_stack():
    result, findings = _check([_bore(9)], [_bore(9, .25)], position_tolerance_mm=.2)
    assert result["status"] == "pass" and not findings
    assert result["iso273"]["diameter_mm"] == 9
    assert result["stacks"][0]["radial_margin_mm"] == pytest.approx(.55)
    assert result["stacks"][0]["iso273_meets_series"] is True


def test_clear_diameters_do_not_prove_offset_stack_clearance():
    result, findings = _check([_bore(9)], [_bore(9, .8)], position_tolerance_mm=.25)
    assert result["status"] == "fail" and findings
    assert result["stacks"][0]["clearance_mm"] == 1
    assert result["stacks"][0]["radial_margin_mm"] == pytest.approx(-.05)


def test_nominal_clearance_and_series_are_distinct():
    result, _ = _check([_bore(8.5)], [_bore(8.5)], clearance_class="normal")
    assert result["status"] == "pass"
    assert result["stacks"][0]["iso273_meets_series"] is False
    result, _ = _check([_bore(8.5)], [_bore(8.5)], clearance_class="fine")
    assert result["stacks"][0]["iso273_meets_series"] is True


def test_unmatched_and_nonparallel_are_not_evaluated():
    result, _ = _check([_bore(9)], [])
    assert result["status"] == "skip" and result["stacks"][0]["passes"] is None
    result, _ = _check([], [_bore(9)])
    assert result["status"] == "skip" and result["stacks"][0]["status"] == "not_evaluated"
    result, _ = _check([_bore(9)], [_bore(9, axis=(0.0174524, 0, 0.9998477))])
    assert result["status"] == "skip" and result["stacks"][0]["status"] == "not_evaluated"


def test_inch_or_unlisted_metric_does_not_claim_iso273():
    result, _ = _check([_bore(8)], [_bore(8)], "1/4-20")
    assert result["status"] == "pass"
    assert result["iso273"]["status"] == "not_evaluated"
    result, _ = _check([_bore(16)], [_bore(16)], "M13x1.5")
    assert result["iso273"]["reason"] == "unsupported_fastener_size"


def test_invalid_tolerance_and_unknown_fastener_are_skipped():
    for tolerance in (-1, float("nan")):
        result, _ = _check([_bore(9)], [_bore(9)], position_tolerance_mm=tolerance)
        assert result["status"] == "skip"
    result, _ = _check([_bore(9)], [_bore(9)], "unknown")
    assert result["status"] == "skip"


def test_bounded_stack_output_never_claims_complete_pass():
    holes = [_bore(9, x=10 * i) for i in range(101)]
    result, _ = _check(holes, holes)
    assert len(result["stacks"]) == 100
    assert result["truncated"] is True
    assert result["status"] == "skip"


def test_auto_candidates_ignore_blends_but_reassemble_split_bores():
    # A unit-radius, unit-height quarter cylinder has centroid coordinates 2/pi.
    c = 2 / math.pi
    blend = {"surf": "cylinder", "axis": [0, 0, 1], "axis_point": [0, 0, 0],
             "radius": 1, "centroid": [c, c, 0], "area_or_len": math.pi / 2,
             "concavity": "bore", "sid": "inside"}
    boss = dict(blend, concavity="boss", sid="outside")
    assert _interface_cylinders([blend, boss]) == ([], [])
    # An explicit face reference still resolves the quarter-cylinder.
    assert _cylinders_from_faces([blend])[0][0]["sid"] == "inside"
    faces = [dict(blend, sid=f"q{i}", centroid=[x, y, 0]) for i, (x, y) in
             enumerate(((c, c), (c, -c), (-c, c), (-c, -c)))]
    bores, bosses = _interface_cylinders(faces)
    assert len(bores) == 1 and not bosses
    assert bores[0]["centroid"] == (0.0, 0.0, 0.0)


def test_crossing_shaft_does_not_steal_bore_from_a_tilted_shaft():
    bore = _bore(4)
    cross = dict(_bore(4, axis=(1, 0, 0)), kind="boss")
    angle = math.radians(2)
    tilted = dict(cross, axis=(0, math.sin(angle), math.cos(angle)))
    findings = []
    result = _check_coaxiality([cross, tilted], [bore], [], [], 0.1, 0.5, findings,
                               "a", "b", "shafts", "plate")
    assert len(result["pairs"]) == len(findings) == 1
    assert result["status"] == "fail"
    assert result["pairs"][0]["axis_angle_deg"] == pytest.approx(2)


@pytest.mark.parametrize("reverse", [False, True])
def test_unmatched_inventory_includes_remote_bores_but_only_warns_about_nearby_ones(reverse):
    plate = {"name": "plate", "id": "a", "bbox": None}
    tab = {"name": "tab", "id": "b", "bbox": {"min": [-3, -3, 3], "max": [3, 3, 4]}}
    holes = [_bore(2), _bore(2, x=20), _bore(2, axis=(1, 0, 0))]
    args = ([], holes, tab, plate) if reverse else (holes, [], plate, tab)
    findings = []
    result = _check_hole_pattern(args[0], args[1], .2, .05, findings, args[2], args[3])
    assert result["status"] == "skip"
    assert len(result["unmatched_b" if reverse else "unmatched_a"]) == 3
    assert len(findings) == 1 and findings[0]["severity"] == "warn"
    assert findings[0]["feature"] == "hole Ø2 at (0.0, 0.0, 0.0)"
