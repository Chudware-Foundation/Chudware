"""dfm_check on real parts: a good part passes, and a planted fault is found by the right check."""
import asyncio
import json

import pytest

from services.mcp import core_bridge as cb

pytestmark = pytest.mark.skipif(not cb.available(), reason="native engine unavailable")

VERTICAL = {"of": "edge", "parallel": "z"}
ABS = {"op": "set_material", "key": "abs"}
ALUMINIUM = {"op": "set_material", "key": "alu_6061"}


def box(length, width, height, at=(0, 0, 0), **more):
    return cb.feat("box", f"box {at}", {"length": length, "width": width, "height": height, "at": list(at), **more})


def cylinder(radius, height, at=(0, 0, 0), **more):
    return cb.feat("cylinder", f"cylinder {at}", {"radius": radius, "height": height, "at": list(at), **more})


def cone(r1, r2, height, at=(0, 0, 0), **more):
    return cb.feat("cone", f"cone {at}", {"r1": r1, "r2": r2, "height": height, "at": list(at), **more})


def hole(diameter, positions=((0, 0),), **more):
    return cb.feat("hole", f"hole {diameter}", {"style": "simple", "diameter": diameter, "end": "through_all",
                                               "positions": [list(p) for p in positions], **more},
                   {"face": {"of": "face", "side": "top"}})


def fillet(radius, edges):
    return cb.feat("fillet", f"fillet {radius}", {"radius": radius}, {"edges": edges})


def chamfer(distance, edges):
    return cb.feat("chamfer", f"chamfer {distance}", {"distance": distance}, {"edges": edges})


SHEET = [cb.feat("sketch", "outline", {"entities": [{"type": "rectangle", "center": [0, 0], "width": 60, "height": 40}]},
                 {"plane": "plane.top"}),
         cb.feat("sm_base_flange", "base", {"thickness": 1.5, "default_bend_radius": 2}, {"profile": "$0"})]
CUT = {"mode": "cut"}
UP = {"pull_dir": [0, 0, 1]}
CUP = [cylinder(20, 30), cylinder(18, 28.5, (0, 0, -0.75), **CUT), ABS]


def check(ops, process, **options):
    from mcp.server.fastmcp import FastMCP
    from services.mcp.intake_tools import register_intake_tools

    mcp = FastMCP("dfm-known-faults")
    register_intake_tools(mcp)
    doc = cb.call("doc_new", {"kind": "part", "name": "dfm_fault", "internal": True})["doc_id"]
    try:
        for op in ops:
            built = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [_after(op, doc)]})
            assert all(s.get("ok") for s in built["rebuild"]["feature_status"]), built
        _content, answer = asyncio.run(mcp.call_tool(
            "dfm_check", {"doc_id": doc, "process": process, "verify_fixes": False, **options}))
        result = json.loads(answer["result"])
        assert result["ok"], result
        return result, {row["check"]: row for row in result["checks"]}
    finally:
        cb.call("doc_close", {"doc_id": doc})


def _after(op, doc):
    """``$0`` names the feature before this one."""
    if "$0" not in json.dumps(op):
        return op
    last = cb.call("doc_tree", {"doc_id": doc})["tree"]["features"][-1]["id"]
    return json.loads(json.dumps(op).replace("$0", last))


@pytest.mark.parametrize("process, options, ops", [
    ("cnc_mill", {}, [box(60, 40, 15)]),
    ("cnc_mill", {}, [box(60, 40, 15), fillet(0.3, {"of": "edge", "side": "top"})]),
    ("cnc_mill", {}, [box(80, 60, 12), hole(6, [(20, 12), (-20, -12)]), chamfer(0.5, {"of": "edge", "side": "top"})]),
    ("cnc_mill", {}, [cylinder(30, 10), hole(6, [(20, 0), (-20, 0)]), cylinder(8, 10, **CUT)]),
    ("cnc_mill", {"tool_diameter_mm": 6}, [box(60, 40, 5), cylinder(5, 15, (0, 0, 10))]),
    ("cnc_mill", {}, [box(40, 40, 20), hole(5, style="tap", thread="M6x1.0"), ALUMINIUM]),
    ("lathe", {}, [cylinder(10, 40), cylinder(15, 10, (0, 0, 25))]),
    ("fdm", {}, [box(40, 30, 30), fillet(1, VERTICAL)]),
    ("sla", {}, [box(30, 20, 10)]),
    ("sls", {}, [box(30, 20, 10)]),
    ("sheet_metal", {}, [*SHEET, hole(5)]),
], ids=["block", "edge break", "chamfered holes", "round flange", "post", "tapped", "shaft",
        "rounded print", "resin", "powder", "flat sheet"])
def test_a_good_part_passes_without_warnings(process, options, ops):
    result, rows = check(ops, process, **options)
    assert result["dfm_pass"] is True, result
    assert not result.get("warnings"), result


@pytest.mark.parametrize("process, options, name, status, ops", [
    ("cnc_mill", {}, "hole_depth_diameter", "warn", [box(60, 40, 40), hole(2)]),
    ("cnc_mill", {}, "hole_depth_diameter", "warn",
     [box(60, 40, 40), hole(3, end="blind", depth=30), hole(10, [(20, 0)])]),
    ("cnc_mill", {}, "hole_depth_diameter", "warn", [box(60, 40, 40), cylinder(1.5, 30, (0, 0, 5), **CUT)]),
    ("cnc_mill", {}, "sharp_internal_corners", "fail", [box(60, 40, 20), box(30, 20, 10, (0, 0, 5), **CUT)]),
    ("cnc_mill", {}, "min_wall", "fail", [box(60, 40, 20), box(30, 39.4, 10, (0, 0, 5), **CUT)]),
    ("cnc_mill", {}, "pocket_depth_width", "warn", [box(60, 40, 40), box(30, 4, 30, (0, 0, 5), **CUT)]),
    ("cnc_mill", {"tool_diameter_mm": 6}, "pocket_depth_width", "fail",
     [box(60, 40, 40), box(30, 4, 30, (0, 0, 5), **CUT)]),
    ("cnc_mill", {"tool_diameter_mm": 6}, "pocket_depth_reach", "warn",
     [box(60, 40, 40), box(30, 20, 30, (0, 0, 5), **CUT)]),
    ("cnc_mill", {}, "sealed_cavities", "fail", [box(60, 40, 30), box(20, 15, 8, **CUT)]),
    ("cnc_mill", {}, "hole_edge_distance", "warn", [box(60, 40, 12), hole(6, [(26, 0)])]),
    ("cnc_mill", {}, "tap_drill_size", "warn", [box(40, 40, 20), hole(4, style="tap", thread="M6x1.0")]),
    ("cnc_mill", {}, "tap_engagement", "warn",
     [box(40, 40, 5), hole(5, style="tap", thread="M6x1.0"), ALUMINIUM]),
    ("lathe", {}, "min_wall", "fail", [cylinder(10, 40), cylinder(9.8, 40, **CUT)]),
    ("fdm", {}, "min_pin", "fail", [box(40, 30, 5), cylinder(1, 15, (0, 0, 10))]),
    ("fdm", {}, "layer_anisotropy", "warn", [box(40, 30, 5), cylinder(1, 15, (0, 0, 10))]),
    ("fdm", {}, "thread_strategy", "fail",
     [box(40, 30, 12), hole(3.3, end="blind", depth=10, style="tap", thread="M4x0.7")]),
    ("injection", UP, "draft", "fail", CUP),
    ("injection", UP, "draft", "warn", [cone(20, 18, 100), cone(18, 16, 98.5, (0, 0, -0.75), **CUT), ABS]),
    ("injection", {**UP, "material": "abs"}, "molding_wall", "warn", [box(40, 30, 20)]),
    ("sheet_metal", {}, "hole_to_edge", "warn", [*SHEET, hole(5, [(27, 0)])]),
])
def test_a_planted_fault_is_found_placed_and_explained(process, options, name, status, ops):
    result, rows = check(ops, process, **options)
    row = rows[name]
    assert row["status"] == status, row
    assert row["note"] and row["fix"], row
    if name != "molding_wall":  # the thickest section has no single place
        assert row["regions"][0]["faces"] and row["regions"][0]["centroid"], row
    # What needs action comes first.
    order = ["fail", "warn", "not_evaluated", "pass", "not_applicable"]
    listed = [order.index(r["status"]) for r in result["checks"]]
    assert listed == sorted(listed)


def test_a_drafted_cup_releases_from_both_mold_halves():
    # Its inside tapers the other way round than its outside.
    result, rows = check([cone(20, 19, 30), cone(18, 16.9, 28.5, (0, 0, -0.75), **CUT), ABS], "injection", **UP)
    assert rows["draft"]["status"] == rows["undercuts"]["status"] == "pass", result
    assert result["dfm_pass"] is True, result
    assert rows["boss_wall_ratio"]["status"] == "not_applicable", rows["boss_wall_ratio"]


def test_what_could_not_be_judged_is_named_with_what_to_pass():
    result, rows = check([box(60, 40, 20), box(30, 20, 10, (0, 0, 5), **CUT), fillet(4, [
        {"of": "edge", "parallel": "z", "near": [x, y, 5], "count": 1} for x in (15, -15) for y in (10, -10)])],
        "cnc_mill")
    assert result["dfm_pass"] is None
    assert set(result["not_evaluated"]) == {"internal_corner_radius", "pocket_depth_reach"}, result
    assert "at most 8 mm" in rows["internal_corner_radius"]["note"]
    assert "10 mm" in rows["pocket_depth_reach"]["note"]
