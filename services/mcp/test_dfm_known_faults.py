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
SOFT = {"op": "set_material", "key": "aluminum_5052_h32_sheet"}


def blank(points, thickness=1.5):
    """A sheet with this outline; its bends get an inside radius of one thickness."""
    lines = [{"type": "line", "p1": list(a), "p2": list(b)} for a, b in zip(points, points[1:] + points[:1])]
    return [cb.feat("sketch", "outline", {"entities": lines}, {"plane": "plane.top"}),
            cb.feat("sm_base_flange", "base", {"thickness": thickness, "default_bend_radius": thickness},
                    {"profile": "$0"})]


def rectangle(length, width, thickness=1.5):
    x, y = length / 2, width / 2
    return blank([(-x, -y), (x, -y), (x, y), (-x, y)], thickness)


def tab(reach):
    """A 60 x 40 sheet with a 30 mm wide tab standing out by ``reach``, folded up at its end."""
    return blank([(-30, -20), (30, -20), (30, 20), (15, 20), (15, 20 + reach), (-15, 20 + reach), (-15, 20), (-30, 20)])


def fold(near, kind="sm_edge_flange", **params):
    params = {"length": 20, "angle": 90, **params} if kind == "sm_edge_flange" else params
    return cb.feat(kind, f"fold {near}", params, {"edge": {"of": "edge", "surf": "line", "near": list(near), "count": 1}})


def drill(diameter, at):
    return cb.feat("hole", f"drill {at}", {"style": "simple", "diameter": diameter, "end": "through_all",
                                           "world_points": [list(at)]},
                   {"face": {"of": "face", "surf": "plane", "near": list(at), "count": 1}})


def notches(width, depth):
    """A cut on both sides of the tab, down from its shoulder."""
    return [box(width, depth, 10, (side * (15 + width / 2), 20 - depth / 2, 0), **CUT) for side in (1, -1)]


BASE, EDGE, FAR = rectangle(60, 40), (30, 0, 1.5), (-30, 0, 1.5)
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


def test_only_the_cam_job_of_the_checked_part_supplies_the_cutter(monkeypatch, tmp_path):
    from services.mcp import cam_tools, dfm_rows_machining as machining
    from services.mcp.dfm_common import DfmContext

    docs = [cb.call("doc_new", {"kind": "part", "name": name, "internal": True})["doc_id"] for name in "ab"]
    mine, other = docs
    monkeypatch.setitem(cam_tools._CAM, "doc_id", None)

    def cutter(doc, **more):
        tool = machining._cam_tool(DfmContext(doc, "cnc_mill", {}, [0, 0, 1], "default", **more))
        return tool and tool["diameter"]

    def job(**params):
        cam_tools._CAM["doc_id"] = cb.call("cam_new", {"name": "job", **params})["doc_id"]
        docs.append(cam_tools._CAM["doc_id"])
        cam_tools.add_tool_from_dict({"number": 1, "type": "endmill_flat", "diameter": 6})

    try:
        job(part={"doc_id": mine})
        assert cutter(mine) == 6
        assert cutter(other) is None
        assert cutter("copy", part_id=mine) == 6, "a fix tried on a copy keeps the part's cutter"
        # A narrow pocket is judged by its own part's cutter, whatever job is open.
        _result, rows = check([box(60, 40, 40), box(30, 4, 30, (0, 0, 5), **CUT)], "cnc_mill")
        assert rows["pocket_depth_width"]["status"] == "warn", rows["pocket_depth_width"]
        job()
        assert cutter(mine) is None, "a job without a part says nothing about this one"

        path = str(tmp_path / "mine.step+")
        cb.call("doc_save", {"doc_id": mine, "path": path})
        for part in ({"path": path}, {"path": str(tmp_path / "gone.step+")}, None):
            assert machining._machines(part, mine) is (part == {"path": path})
        assert not machining._machines({"path": path}, other)
    finally:
        for doc in docs:
            cb.call("doc_close", {"doc_id": doc})


def test_what_could_not_be_judged_is_named_with_what_to_pass():
    result, rows = check([box(60, 40, 20), box(30, 20, 10, (0, 0, 5), **CUT), fillet(4, [
        {"of": "edge", "parallel": "z", "near": [x, y, 5], "count": 1} for x in (15, -15) for y in (10, -10)])],
        "cnc_mill")
    assert result["dfm_pass"] is None
    assert set(result["not_evaluated"]) == {"internal_corner_radius", "pocket_depth_reach"}, result
    assert "at most 8 mm" in rows["internal_corner_radius"]["note"]
    assert "10 mm" in rows["pocket_depth_reach"]["note"]


@pytest.mark.parametrize("ops", [
    [*BASE, fold(EDGE)],
    [*BASE, hole(4, [(-15, 10), (-15, -10)]), fold(EDGE)],
    [*BASE, fold(EDGE), drill(4, (30, 0, 14))],
    [*BASE, hole(4, [(0, 10)]), fold(EDGE), fold(FAR)],
    [*BASE, fold(EDGE, "sm_jog", offset=10, length=20)],
    [*BASE, fold(EDGE, "sm_hem", hem_type="open", length=8)],
    [*tab(5), fold((0, 25, 1.5))],
    [*tab(1), *notches(2, 4), fold((0, 21, 1.5))],
    [*BASE, fold(EDGE, flip=True, angle=45)],
], ids=["bracket", "holes away from the bend", "hole in the wall", "channel", "jog", "hem", "tab clear of its sheet",
        "tab with reliefs", "downward 45 degree"])
def test_a_good_bent_part_passes(ops):
    result, rows = check([*ops, SOFT], "sheet_metal")
    assert result["dfm_pass"] is True, result
    assert not [r for r in result["checks"] if r["status"] in ("fail", "warn")], result["checks"]


@pytest.mark.parametrize("name, status, ops", [
    ("bend_relief", "fail", [*tab(1), fold((0, 21, 1.5))]),
    ("bend_relief", "fail", [*tab(1), *notches(2, 0.8), fold((0, 21, 1.5))]),
    ("bend_relief", "warn", [*tab(1), *notches(0.6, 4), fold((0, 21, 1.5))]),
    ("bend_relief", "fail", [*BASE, fold(EDGE), fold((0, 20, 1.5))]),
    ("bend_radius", "fail", [*BASE, fold(EDGE, radius=0.6)]),
    ("flange_length", "fail", [*BASE, fold(EDGE, length=1.5)]),
    ("flange_length", "warn", [*BASE, fold(EDGE, length=3.5)]),
    ("hole_to_bend", "warn", [*BASE, fold(EDGE), drill(4, (22, 0, 1.5))]),
    ("hole_to_bend", "warn", [*BASE, hole(4, [(22, 0)]), fold(EDGE)]),
    ("hole_to_bend", "warn", [*BASE, fold(EDGE), drill(4, (30, 0, 6))]),
    ("hole_size", "warn", [*BASE, hole(1, [(-10, 0)]), fold(EDGE)]),
    ("hole_to_edge", "warn", [*BASE, hole(4, [(-27, 0)]), fold(EDGE)]),
    ("sheet_thickness", "warn", [*rectangle(200, 100, 8), fold((100, 0, 8), length=60)]),
    ("sheet_thickness", "fail", [*rectangle(200, 100, 12), fold((100, 0, 12), length=80)]),
    ("k_factor", "warn", [*BASE, fold(EDGE, k_factor=0.8)]),
], ids=["no relief", "shallow relief", "narrow relief", "two folds meet", "tight radius", "short flange",
        "shortish flange", "hole by the bend", "hole drilled before", "wall hole by the bend", "tiny hole",
        "hole at the edge", "thick sheet", "plate", "K-factor"])
def test_a_fault_in_a_bent_part_is_the_only_finding(name, status, ops):
    result, rows = check([*ops, SOFT if name != "bend_radius" else {"op": "set_material", "key": "steel_1018"}],
                         "sheet_metal")
    assert {r["check"]: r["status"] for r in result["checks"] if r["status"] in ("fail", "warn")} == {name: status}, result
    assert rows[name]["fix"] and rows[name]["regions"][0]["centroid"] and "None" not in rows[name]["note"]
    assert result["dfm_pass"] is (status == "warn"), result


def test_both_relief_sides_and_a_ready_fix():
    result, rows = check([*tab(1), fold((0, 21, 1.5)), SOFT], "sheet_metal", verify_fixes=True)
    row = rows["bend_relief"]
    assert sorted(r["centroid"][0] for r in row["regions"]) == pytest.approx([-15.75, 15.75], abs=1e-3)
    assert row["limits"]["depth_mm"] == pytest.approx(3)  # radius + thickness
    assert row["fix_ops"][0]["verified"] is True and len(row["fix_ops"][0]["ops"]) == 2, row


def test_the_corners_of_a_tray_get_one_notch_through_both_bends():
    tray = [*rectangle(80, 60), fold((40, 0, 1.5)), fold((-40, 0, 1.5)), fold((0, 30, 1.5)), fold((0, -30, 1.5)), SOFT]
    row = check(tray, "sheet_metal", verify_fixes=True)[1]["bend_relief"]
    assert row["status"] == "fail" and row["metrics"]["findings"] == 4 and "corner notch" in row["fix"][0], row
    assert row["fix_ops"][0]["verified"] is True, row


def test_bends_of_an_imported_part_are_found(tmp_path):
    from mcp.server.fastmcp import FastMCP
    from services.mcp.cad_exchange_tools import register_cad_exchange_tools

    path = tmp_path / "tab.step"
    doc = cb.call("doc_new", {"kind": "part", "name": "tab", "internal": True})["doc_id"]
    try:
        for op in [*tab(1), fold((0, 21, 1.5))]:
            cb.call("doc_apply_ops", {"doc_id": doc, "ops": [_after(op, doc)]})
        mcp = FastMCP("export")
        register_cad_exchange_tools(mcp)
        asyncio.run(mcp.call_tool("export_part", {"path": str(path), "doc_id": doc}))
    finally:
        cb.call("doc_close", {"doc_id": doc})
    imported = [cb.feat("import", "imported", {"source_path": str(path), "format": "step"})]
    result, rows = check(imported, "sheet_metal", material="aluminum_5052_h32_sheet")
    assert rows["bend_relief"]["status"] == "fail" and rows["bend_relief"]["metrics"]["findings"] == 2, result
    assert rows["bend_radius"]["status"] == rows["flange_length"]["status"] == "pass", result
    assert rows["k_factor"]["status"] == "not_applicable", result


def test_a_block_is_not_sheet_metal():
    result, rows = check([box(40, 40, 40), SOFT], "sheet_metal")
    assert result["dfm_pass"] is None
    assert "not one sheet" in rows["sheet_thickness"]["note"], rows


def test_an_unfolded_part_says_to_fold_it_first():
    result, rows = check([*BASE, fold(EDGE), cb.feat("sm_flat_pattern", "flat", {}), SOFT], "sheet_metal")
    assert result["dfm_pass"] is None and "suppress its flat pattern" in rows["bend_relief"]["note"], rows
