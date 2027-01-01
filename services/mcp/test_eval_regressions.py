"""Behavioral regressions for geometry evaluation and its error envelopes."""
import math
import json

import pytest

from services.agent import agent_turn as at
from services.mcp import core_bridge as cb


needs_engine = pytest.mark.skipif(not cb.available(), reason="CAD engine unavailable")


def call(tool_name, **kwargs):
    fn = at._bind_tool(tool_name)
    assert fn is not None, tool_name
    bound, _, err = at._reconcile_kwargs(tool_name, fn, kwargs)
    assert err is None, err
    return json.loads(fn(**bound))


@pytest.fixture
def two_bodies():
    doc = call("new_part", name="eval_regression_bodies")["doc_id"]
    try:
        ops = [cb.feat("box", "First", {"length": 10, "width": 10, "height": 10,
                                             "at": [0, 0, 0], "mode": "new"}),
               cb.feat("box", "Second", {"length": 20, "width": 10, "height": 10,
                                              "at": [40, 0, 0], "mode": "new"})]
        result = call("add_features", doc_id=doc, ops=ops)
        assert result["ok"], result
        yield doc
    finally:
        cb.call("doc_close", {"doc_id": doc})


@needs_engine
def test_symmetry_custom_planes_and_body_selection(two_bodies):
    first = call("check_symmetry", doc_id=two_bodies, body=1, plane="right")
    second_wrong = call("check_symmetry", doc_id=two_bodies, body=2, plane="right")
    second = call("check_symmetry", doc_id=two_bodies, body_id=2,
                  origin=[40, 0, 0], normal=[1, 0, 0])
    offset = call("check_symmetry", doc_id=two_bodies, body=2, plane="right", offset=40)
    assert first["ok"] and first["symmetric"] and first["body_id"] == 1, first
    assert second_wrong["ok"] and not second_wrong["symmetric"], second_wrong
    for result in (second, offset):
        assert result["ok"] and result["symmetric"] and result["body_id"] == 2, result
        assert result["plane"]["origin"] == pytest.approx([40, 0, 0])
        assert result["deviation_mm3"] == pytest.approx(0, abs=1e-5)


@needs_engine
def test_symmetry_of_a_body_with_many_faces():
    """Too many faces for a quick Boolean with its own image: measured along lines instead."""
    doc = call("new_part", name="sieve")["doc_id"]
    try:
        holes = [cb.feat("cylinder", f"H{i}_{j}", {"radius": cb.dim(1), "height": cb.dim(20),
                                                  "at": [5 * i, 5 * j, 0], "mode": "cut"})
                 for i in range(-6, 7) for j in range(-6, 7)]
        made = call("add_features", doc_id=doc, ops=[cb.feat("box", "B", {
            "length": cb.dim(70), "width": cb.dim(70), "height": cb.dim(4)}), *holes])
        assert made["ok"], made
        even = call("check_symmetry", doc_id=doc, plane="right")
        assert even["ok"] and even["symmetric"] and even["deviation_method"] == "lines", even
        # Off by 1 mm: the ends stick out by 2 mm on each side, and the holes meet their
        # images 2 mm further, so they only touch.
        off = call("check_symmetry", doc_id=doc, plane="right", offset=1)
        hole = math.pi * 4
        assert off["ok"] and not off["symmetric"] and off["deviation_method"] == "lines", off
        assert off["deviation_mm3"] == pytest.approx(2 * 2 * 70 * 4 + 2 * 169 * hole, rel=0.01)
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_symmetry_boolean_failure_is_not_an_asymmetry(monkeypatch):
    from services.mcp import cad_eval_tools as ev
    monkeypatch.setattr(ev, "_doc", lambda doc_id: doc_id)
    def fail(method, params):
        assert method == "eval_symmetry"
        raise cb.CoreError("Boolean operation failed", "symmetry_failed")
    monkeypatch.setattr(cb, "call", fail)
    result = call("check_symmetry", doc_id="test", plane="right")
    assert result["ok"] is False and result["code"] == "symmetry_failed"
    assert "symmetric" not in result


@needs_engine
def test_mass_density_units_and_body_selection(two_bodies):
    bad = call("measure_part", doc_id=two_bodies, density_g_cm3=7850)
    assert bad["ok"] is False and "7.85" in bad["error"], bad
    whole = call("measure_part", doc_id=two_bodies, density_g_cm3=7.85)
    first = call("measure_part", doc_id=two_bodies, density_g_cm3=7.85, body_id=1)
    second = call("measure_part", doc_id=two_bodies, density_g_cm3=7.85, body_id=2)
    assert first["ok"] and second["ok"] and whole["ok"]
    assert first["volume_mm3"] == pytest.approx(1000)
    assert second["volume_mm3"] == pytest.approx(2000)
    assert whole["volume_mm3"] == pytest.approx(3000)
    assert first["mass"]["mass_g"] == pytest.approx(7.85)
    assert second["mass"]["mass_g"] == pytest.approx(15.7)


def test_mass_default_warning_and_failed_check_are_surfaced(monkeypatch):
    from services.mcp import cad_eval_tools as ev
    monkeypatch.setattr(ev, "_doc", lambda doc_id: doc_id)
    box = {"min": [0, 0, 0], "max": [10, 10, 10], "size": [10, 10, 10]}
    def rpc(method, params):
        if method == "eval_mass":
            return {"volume_mm3": 1000, "mass_g": 7.85,
                    "material": {"source": "default", "density_g_cm3": 7.85}}
        if method == "doc_bbox":  # measure_part reports the whole part's exact box
            return {"ok": True, **box}
        assert method == "eval_check"
        raise cb.CoreError("check transport failed", "transport_error")
    monkeypatch.setattr(cb, "call", rpc)
    result = call("measure_part", doc_id="test")
    assert result["ok"] and result["check"]["ran"] is False
    assert result["bbox"] == box and result["bbox_basis"] == "brep_exact"
    assert "check transport failed" in result["check"]["error"]
    warnings = " ".join(result["warnings"]).lower()
    assert "7.85" in warnings and "assumed" in warnings
    assert "check" in warnings and "unchecked" in warnings


@needs_engine
def test_measure_rejects_multiple_matches_and_reports_cylinder_axes():
    doc = call("new_part", name="eval_regression_bores")["doc_id"]
    try:
        ops = [cb.feat("box", "Plate", {"length": 80, "width": 50, "height": 10}),
               cb.feat("hole", "Bores", {"style": "simple", "end": "through_all",
                                           "diameter": cb.dim(6)},
                       {"face": {"of": "face", "side": "top"},
                        "points": [[-20, 0], [20, 0]]})]
        built = call("add_features", doc_id=doc, ops=ops)
        assert built["ok"], built
        query = {"of": "face", "surf": "cylinder"}
        matches = call("query_geometry", doc_id=doc, query=query)["matches"]
        assert len(matches) == 2, matches
        ambiguous = call("measure_between", doc_id=doc, a_query={**query, "count": 2})
        assert ambiguous["ok"] is False, ambiguous
        assert "exactly one" in ambiguous["error"].lower(), ambiguous
        a, b = [row["sid"] for row in sorted(matches, key=lambda row: row["centroid"][0])]
        face = call("measure_between", doc_id=doc, a_query=a)
        assert face["ok"] and face["radius"] == pytest.approx(3)
        assert face["diameter"] == pytest.approx(6)
        assert abs(face["axis"][2]) == pytest.approx(1)
        pair = call("measure_between", doc_id=doc, a_query=a, b_query=b)
        assert pair["ok"] and pair["axes_parallel"] is True, pair
        assert pair["axis_distance"] == pytest.approx(40, abs=1e-5)
        assert pair["distance"] == pytest.approx(34, abs=1e-5)
    finally:
        cb.call("doc_close", {"doc_id": doc})


@needs_engine
def test_measure_reports_parallel_plane_distance_and_axis_components():
    doc = call("new_part", name="eval_regression_step")["doc_id"]
    try:
        ops = [cb.feat("box", "Low", {"length": 10, "width": 10, "height": 10,
                                        "at": [0, 0, 0], "mode": "new"}),
               cb.feat("box", "High", {"length": 10, "width": 10, "height": 30,
                                         "at": [40, 0, 0], "mode": "new"})]
        built = call("add_features", doc_id=doc, ops=ops)
        assert built["ok"], built
        planes = call("query_geometry", doc_id=doc,
                      query={"of": "face", "surf": "plane"})["matches"]

        def top(x_min, x_max):
            rows = [r for r in planes if x_min <= r["centroid"][0] <= x_max]
            return max(rows, key=lambda r: r["centroid"][2])

        low, high = top(-20, 20), top(20, 80)
        step = high["centroid"][2] - low["centroid"][2]
        gap = high["centroid"][0] - low["centroid"][0] - 10  # 10 mm wide boxes
        pair = call("measure_between", doc_id=doc, a_query=low["sid"], b_query=high["sid"])
        assert pair["ok"], pair
        # The faces do not overlap in plan: the closest-point gap is the diagonal, the
        # parallel distance is the step height, and delta splits the diagonal into X/Y/Z.
        assert pair["parallel_distance"] == pytest.approx(step, abs=1e-6)
        assert pair["distance"] == pytest.approx((gap ** 2 + step ** 2) ** 0.5, abs=1e-6)
        dx, dy, dz = pair["delta"]
        assert abs(dx) == pytest.approx(gap, abs=1e-6)
        assert dy == pytest.approx(0, abs=1e-6)
        assert dz == pytest.approx(step, abs=1e-6)
        assert len(pair["parallel_points"]) == 2
        assert "plane-to-plane" in pair["summary"]

        # A vertical side of the tall box: neither its top nor its bottom face.
        tall = [r for r in planes if r["centroid"][0] > 20]
        z_lo = min(r["centroid"][2] for r in tall)
        side = next(r for r in tall if z_lo < r["centroid"][2] < high["centroid"][2])
        skew = call("measure_between", doc_id=doc, a_query=low["sid"], b_query=side["sid"])
        assert skew["ok"] and "parallel_distance" not in skew, skew
        assert skew["angle"] == pytest.approx(90, abs=1e-6)
    finally:
        cb.call("doc_close", {"doc_id": doc})


@needs_engine
def test_measuring_a_part_leaves_its_geometry_as_it_was(tmp_path):
    """Section and symmetry ran Booleans that wrote their curves into the open part."""
    doc = call("new_part", name="eval_leaves_part")["doc_id"]
    try:
        result = call("add_features", doc_id=doc, ops=[
            cb.feat("box", "Block", {"length": 30, "width": 20, "height": 10}),
            cb.feat("cylinder", "Hole", {"radius": 3, "height": 40, "at": [4, 2, 0], "mode": "cut"})])
        assert result["ok"], result

        def written():
            path = tmp_path / "part.brep"
            cb.call("export_file", {"doc_id": doc, "path": str(path), "format": "brep"})
            return path.read_text()

        before = written()
        for plane in ("plane.front", "plane.right", "plane.top",
                      {"origin": [4, 2, 0], "normal": [1, 2, 3]}):
            cb.call("eval_section_props", {"doc_id": doc, "plane": plane})
            cb.call("eval_symmetry", {"doc_id": doc, "plane": plane})
        assert written() == before
    finally:
        cb.call("doc_close", {"doc_id": doc})
