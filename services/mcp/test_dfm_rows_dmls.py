"""DMLS checks on real parts: each defect fails its own row, a sound part passes them all."""
import json

import pytest

from services.mcp import core_bridge as cb
from services.mcp import intake_tools
from services.mcp.dfm_rows_dmls import as_printed_tolerance

pytestmark = pytest.mark.skipif(not cb.available(), reason="native engine unavailable")


class _Tools:
    def __init__(self):
        self.fn = {}

    def tool(self, *_, **__):
        return lambda f: self.fn.setdefault(f.__name__, f)


@pytest.fixture(scope="module")
def tools():
    mcp = _Tools()
    intake_tools.register_intake_tools(mcp)
    return mcp.fn


def box(x, y, z, at=(0, 0, 0), mode="new", name="Box"):
    return {"type": "box", "name": name, "params": {"length": x, "width": y, "height": z, "at": list(at), "mode": mode}}


def cylinder(d, h, at=(0, 0, 0), mode="new", axis=(0, 0, 1), name="Cylinder"):
    return {"type": "cylinder", "name": name,
            "params": {"radius": d / 2, "height": h, "at": list(at), "axis": list(axis), "mode": mode}}


@pytest.fixture
def part():
    opened = []

    def build(*features):
        doc = cb.call("doc_new", {"kind": "part", "name": "dmls", "internal": True})["doc_id"]
        opened.append(doc)
        out = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            {"op": "add_feature", "feature": f} for f in features]})
        assert all(s.get("ok") for s in out["rebuild"]["feature_status"]), out["rebuild"]
        return doc

    yield build
    for doc in opened:
        cb.call("doc_close", {"doc_id": doc})


def run(tools, doc, **kwargs):
    kwargs.setdefault("supplier", "xometry")
    kwargs.setdefault("material", "316L")
    out = json.loads(tools["dfm_check"](process="dmls", doc_id=doc, **kwargs))
    assert out["ok"], out
    return out, {row["check"]: row for row in out["checks"]}


def test_sound_part_passes(tools, part):
    doc = part(box(40, 30, 10), cylinder(5, 20, mode="cut"))
    out, rows = run(tools, doc, critical_dims=[{"name": "length", "nominal_mm": 40, "tol_mm": 0.3}])
    assert out["dfm_pass"] is True, {k: (r["status"], r["note"]) for k, r in rows.items()}
    assert (out["supplier"], out["alloy"]) == ("xometry", "316l")
    assert rows["bed_adhesion"]["status"] == rows["bridges"]["status"] == "not_applicable"


def test_thin_wall_depends_on_the_supplier(tools, part):
    doc = part(box(40, 30, 5), box(0.6, 30, 10, at=(0, 0, 7.5), mode="add"))
    _, rows = run(tools, doc, checks=["min_wall"])
    assert rows["min_wall"]["status"] == "fail"
    assert rows["min_wall"]["value_mm"] == pytest.approx(0.6, abs=0.06)
    _, rows = run(tools, doc, supplier="protolabs", checks=["min_wall", "thin_wall_risk"])
    assert rows["min_wall"]["status"] == "pass"
    risk = rows["thin_wall_risk"]
    assert risk["status"] == "warn"
    assert risk["regions"][0]["height_to_thickness"] == pytest.approx(10 / 0.6, rel=0.15)
    _, rows = run(tools, doc, supplier="protolabs", material="AlSi10Mg", checks=["min_wall"])
    assert rows["min_wall"]["status"] == "fail"


def test_jlc_minimum_wall_grows_with_the_part(tools, part):
    small, large = part(box(40, 30, 1.8)), part(box(120, 30, 1.8))
    assert run(tools, small, supplier="jlc3dp", checks=["min_wall"])[1]["min_wall"]["status"] == "pass"
    row = run(tools, large, supplier="jlc3dp", checks=["min_wall"])[1]["min_wall"]
    assert (row["status"], row["limit_mm"]) == ("fail", 2.5)


@pytest.mark.parametrize("width,status", [(0.3, "fail"), (0.8, "pass")])
def test_slot_that_would_fuse_shut(tools, part, width, status):
    doc = part(box(30, 20, 20), box(width, 30, 12, at=(0, 0, 6), mode="cut"))
    row = run(tools, doc, checks=["min_gap"])[1]["min_gap"]
    assert row["status"] == status
    assert row["metrics"]["min_gap_mm"] == pytest.approx(width, abs=0.08)


@pytest.mark.parametrize("opening,status", [(1.0, "fail"), (4.0, "pass")])
def test_chamber_needs_a_large_enough_escape_hole(tools, part, opening, status):
    doc = part(box(24, 24, 24), box(16, 16, 16, mode="cut"), cylinder(opening, 10, at=(0, 0, 12), mode="cut"))
    rows = run(tools, doc, checks=["powder_escape", "internal_voids"])[1]
    assert rows["powder_escape"]["status"] == status, rows["powder_escape"]
    if status == "fail":
        assert rows["powder_escape"]["regions"][0]["centroid"] == pytest.approx([0, 0, 0], abs=1)


def test_sealed_cavity_fails_once(tools, part):
    doc = part(box(24, 24, 24), box(16, 16, 16, mode="cut"))
    rows = run(tools, doc, checks=["powder_escape", "internal_voids"])[1]
    assert (rows["internal_voids"]["status"], rows["powder_escape"]["status"]) == ("fail", "pass")


def test_small_holes_fail_in_any_direction(tools, part):
    doc = part(box(20, 20, 10), cylinder(0.7, 30, mode="cut", axis=(1, 0, 0)))
    row = run(tools, doc, checks=["small_holes"])[1]["small_holes"]
    assert row["status"] == "fail"
    assert row["regions"][0]["diameter_mm"] == pytest.approx(0.7, abs=0.02)


def test_thin_pin_fails_but_a_rounded_edge_is_not_a_pin(tools, part):
    pin = part(box(20, 20, 5), cylinder(0.6, 6, at=(0, 0, 5.4), mode="add"))
    row = run(tools, pin, checks=["min_pin"])[1]["min_pin"]
    assert row["status"] == "fail"
    assert row["regions"][0]["diameter_mm"] == pytest.approx(0.6)
    rounded = part(box(20, 20, 5), {"type": "fillet", "name": "Edge", "params": {"type": "constant", "radius": 0.4},
                                    "refs": {"edges": [{"of": "edge", "near": [10, 10, 0], "count": 1}]}})
    assert run(tools, rounded, checks=["min_pin"])[1]["min_pin"]["status"] == "pass"


def test_overhang_warns_and_small_bridge_does_not(tools, part):
    shelf = part(box(10, 20, 30), box(30, 20, 5, at=(10, 0, 12.5), mode="add"))
    row = run(tools, shelf, checks=["overhang"])[1]["overhang"]
    assert row["status"] == "warn" and row["metrics"]["area_mm2"] > 100
    slot = part(box(20, 10, 20), box(1.5, 20, 4, mode="cut"))
    assert run(tools, slot, checks=["overhang"])[1]["overhang"]["status"] == "pass"


def test_build_envelope_ignores_which_way_up_the_part_is(tools, part):
    tall = part(box(300, 20, 20))
    assert run(tools, tall, supplier="protolabs", checks=["build_volume"])[1]["build_volume"]["status"] == "pass"
    assert run(tools, tall, supplier="xometry", checks=["build_volume"])[1]["build_volume"]["status"] == "fail"


def test_sharp_inside_corner_warns(tools, part):
    doc = part(box(20, 20, 5), box(5, 20, 10, at=(0, 0, 7), mode="add"))
    row = run(tools, doc, checks=["internal_corner_radius"])[1]["internal_corner_radius"]
    assert row["status"] == "warn" and row["metrics"]["sharp"] == 2


def test_tolerances_decide_what_needs_machining(tools, part):
    doc = part(box(40, 30, 10))
    dims = [{"name": "bearing bore", "nominal_mm": 22, "fit": "H7"},
            {"name": "bore after reaming", "nominal_mm": 22, "tol_mm": 0.03, "machined": True},
            {"name": "outline", "nominal_mm": 40, "tol_mm": 0.3},
            {"name": "seal face", "nominal_mm": 10, "tol_mm": 0.5, "ra_um": 1.6}]
    row = run(tools, doc, critical_dims=dims, checks=["tolerance_feasibility"])[1]["tolerance_feasibility"]
    assert {d["name"]: d["status"] for d in row["dimensions"]} == {
        "bearing bore": "fail", "bore after reaming": "pass", "outline": "pass", "seal face": "fail"}
    assert row["status"] == "fail" and any("bearing bore" in f for f in row["fix"])

    # With no supplier chosen the row says who can hold the size.
    row = run(tools, doc, supplier=None, critical_dims=[{"nominal_mm": 40, "tol_mm": 0.2}],
              checks=["tolerance_feasibility"])[1]["tolerance_feasibility"]
    assert row["status"] == "warn"
    assert sorted(row["dimensions"][0]["met_by"]) == ["protolabs", "xometry"]


def test_undeclared_or_invalid_tolerances_never_pass(tools, part):
    doc = part(box(40, 30, 10))
    out, rows = run(tools, doc, checks=["tolerance_feasibility"])
    assert out["dfm_pass"] is None and "critical_dims" in rows["tolerance_feasibility"]["note"]
    for bad in ({"nominal_mm": 5}, {"tol_mm": 0.1}, {"nominal_mm": 5, "fit": "snug"}, "5"):
        assert run(tools, doc, critical_dims=[bad], checks=["tolerance_feasibility"])[0]["dfm_pass"] is None
    assert run(tools, doc, critical_dims=[], checks=["tolerance_feasibility"])[0]["dfm_pass"] is True


def test_published_tolerance_bands():
    profile = cb.call("dfm_get_profile", {"process": "dmls"})["result"]["params"]["suppliers"]
    at = lambda sid, size, **kw: as_printed_tolerance(profile[sid]["rules"], size, **kw)  # noqa: E731
    assert at("xometry", 20) == pytest.approx(0.127)
    assert at("xometry", 125.4) == pytest.approx(0.327)
    assert at("protolabs", 100) == pytest.approx(0.252)
    assert at("protolabs", 100, in_plane=True) == pytest.approx(0.176)
    assert at("materialise", 45) == pytest.approx(0.5)
    assert at("materialise", 500) is None
    assert at("jlc3dp", 200) == pytest.approx(0.8)
    assert at("jlc3dp", 10, hole=True) == pytest.approx(0.5)


def test_alloy_must_be_offered(tools, part):
    doc = part(box(20, 20, 10))
    check = lambda **kw: run(tools, doc, checks=["material_availability"], **kw)[1]["material_availability"]  # noqa: E731
    assert check(supplier="jlc3dp", material="Inconel 718")["status"] == "fail"
    assert check(supplier=None, material="Inconel 718")["status"] == "warn"
    assert check(supplier=None, material="PLA")["status"] == "not_evaluated"


def test_set_process_keeps_supplier_and_alloy(tools, part):
    doc = part(box(20, 20, 10))
    bound = json.loads(tools["set_process"](process="slm", supplier="protolabs", material="Ti-6Al-4V",
                                            build_dir=[1, 0, 0], doc_id=doc))
    assert bound["ok"], bound
    out = json.loads(tools["dfm_check"](doc_id=doc, checks=["min_wall"]))
    assert (out["process"], out["supplier"], out["alloy"]) == ("dmls", "protolabs", "ti6al4v")
    assert out["build_dir"] == [1, 0, 0]
    assert json.loads(tools["dfm_check"](doc_id=doc, supplier="acme"))["ok"] is False
    assert json.loads(tools["dfm_check"](doc_id=doc, process="fdm", supplier="xometry"))["ok"] is False
