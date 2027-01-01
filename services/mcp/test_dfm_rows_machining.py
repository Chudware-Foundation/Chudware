"""Behavioral tests for the machining-specific DfM screens."""
import numpy as np
import pytest

from services.dfam.mesh import FaceInfo, PrintMesh

from services.mcp.dfm_common import DfmContext
from services.mcp import dfm_rows_machining as machining


def context(*, features=(), faces=(), edges=(), blends=(), rules=None, options=None, process="cnc_mill"):
    rules = rules if rules is not None else {
        "min_tool_diameter_mm": 4,
        "internal_corner_radius_tool_ratio_min": 1,
        "internal_corner_radius_tool_ratio_recommended": 1.2,
        "hole_max_depth_to_dia_standard": 5,
        "pocket_max_depth_to_tool_dia": 4,
    }
    ctx = DfmContext("internal-test", process,
                     {"params": {"rules": rules, "rule_sources": {k: "test rule" for k in rules}}},
                     [0, 0, 1], "caller", options=options or {})
    ctx._cache["features"] = list(features)
    ctx._cache["faces"] = list(faces)
    ctx._cache["edges:0:None:concave"] = {
        "edges": list(edges), "concave_blends": list(blends), "truncated": False}
    return ctx


def one(ctx, name):
    return machining.rows(ctx, [name])[0]


def hole(fid="h1", **params):
    return {"id": fid, "type": "hole", "params": params}


def face(fid="h1", sid="face1"):
    return {"sid": sid, "surf": "cylinder", "owner_feature": fid, "centroid": [1, 2, 3]}


def test_sharp_vertical_corner_reports_location_and_fillet_operation():
    edge = {"kind": "concave", "curve": "line", "dir": [0, 0, 1], "mid": [2, 3, 4],
            "faces": ["f1", "f2"], "sid": "e1", "owner_feature": "cut"}
    horizontal = dict(edge, sid="e2", dir=[1, 0, 0])
    result = one(context(edges=[edge, horizontal]), "sharp_internal_corners")
    assert result["status"] == "fail"
    assert len(result["regions"]) == 1
    assert result["regions"][0]["centroid"] == [2, 3, 4]
    assert result["regions"][0]["faces"] == ["f1", "f2"]
    assert result["regions"][0]["built_by"] == ["cut"]
    assert result["fix_ops"] == []


def test_cutter_diameter_drives_radius_and_missing_rule_is_not_pass():
    blend = {"surf": "cylinder", "axis": [0, 0, 1], "radius_mm": 1,
             "face_sid": "blend", "adjacent_faces": ["wall"], "center": [1, 2, 3],
             "owner_feature": "round"}
    feature = {"id": "round", "type": "fillet", "params": {"radius": {"value": 1}}}
    result = one(context(features=[feature], blends=[blend], options={"tool_diameter_mm": 6}), "internal_corner_radius")
    assert result["status"] == "fail"
    assert result["limits"]["minimum_radius_mm"] == 3
    assert result["fix_ops"] == []
    assert one(context(rules={}, options={"tool_diameter_mm": 6}), "sharp_internal_corners")["status"] == "not_evaluated"
    assert one(context(blends=[blend]), "internal_corner_radius")["status"] == "fail"


def test_incomplete_or_directionless_edges_are_not_passes():
    ctx = context(edges=[{"kind": "concave", "curve": "line"}])
    assert one(ctx, "sharp_internal_corners")["status"] == "not_evaluated"
    ctx = context()
    ctx._cache["edges:0:None:concave"]["truncated"] = True
    assert one(ctx, "sharp_internal_corners")["status"] == "not_evaluated"
    assert one(context(process="lathe"), "sharp_internal_corners")["status"] == "not_applicable"


def test_hole_depth_warning_and_unknown_through_hole():
    h = hole(diameter=4, depth=24, end="blind")
    result = one(context(features=[h], faces=[face()]), "hole_depth_diameter")
    assert result["status"] == "warn"
    assert result["regions"][0]["depth_to_diameter"] == 6
    assert result["fix_ops"] == []
    proposal = machining._hole_depth(context(features=[h], faces=[face()]))["fix_ops"][0]
    assert proposal["ops"][0]["params"]["depth"]["value"] == 20
    through = hole(diameter=4, end="through_all")
    assert one(context(features=[through]), "hole_depth_diameter")["status"] == "not_evaluated"
    assert one(context(), "hole_depth_diameter")["status"] == "not_evaluated"


def test_preferred_drill_series_warns_and_keeps_missing_sizes_unknown():
    h = hole(diameter=4.04, depth=5, end="blind")
    result = one(context(features=[h], faces=[face()]), "drill_size")
    assert result["status"] == "warn"
    assert result["fix_ops"] == []
    assert one(context(features=[hole(diameter=4.0)]), "drill_size")["status"] == "pass"
    assert one(context(features=[hole(diameter=50)]), "drill_size")["status"] == "not_evaluated"


def test_pocket_reach_and_unknown_depth(monkeypatch):
    monkeypatch.setattr(machining, "_cam_tool", lambda *args: None)
    p = {"id": "p1", "type": "extrude", "params": {"mode": "cut", "depth": 20, "end": "blind"}}
    result = one(context(features=[p], faces=[face("p1")]), "pocket_depth_reach")
    assert result["status"] == "warn"
    assert result["fix_ops"] == []
    p["params"]["end"] = "through_all"
    assert one(context(features=[p]), "pocket_depth_reach")["status"] == "not_evaluated"


def test_counterbore_and_tap_drill_against_selected_fastener():
    cb = hole(style="cbore", screw="M6", diameter=6, cbore_d=10, cbore_depth=6)
    result = one(context(features=[cb], faces=[face()]), "counterbore_fastener")
    assert result["status"] == "warn"
    assert result["fix_ops"] == []
    tap = hole(style="tap", thread="M6x1.0", diameter=4.5)
    result = one(context(features=[tap], faces=[face()]), "tap_drill_size")
    assert result["status"] == "warn"
    assert result["fix_ops"] == []
    assert one(context(features=[hole(style="tap", diameter=5)]), "tap_drill_size")["status"] == "not_evaluated"


def test_countersink_compares_selected_fastener():
    h = hole(style="csink", screw="M6", csink_d=10, csink_angle=82)
    result = one(context(features=[h], faces=[face()]), "countersink_fastener")
    assert result["status"] == "warn"
    assert result["regions"][0]["minimum_head_diameter_mm"] == 12
    assert result["regions"][0]["required_angle_deg"] == 90
    h["params"].update(csink_d=12, csink_angle=90)
    assert one(context(features=[h], faces=[face()]), "countersink_fastener")["status"] == "pass"
    h["params"]["screw"] = "unknown"
    assert one(context(features=[h]), "countersink_fastener")["status"] == "not_evaluated"


def test_tapped_thread_shorter_than_material_guideline_is_located(monkeypatch):
    from services.mcp import core_bridge as cb
    thread = {"id": "t1", "type": "thread", "params": {
        "style": "internal", "size": "M6", "length": 8}}
    monkeypatch.setattr(cb, "call", lambda method, params: {
        "material": {"source": "part", "key": "aluminum_6061_t6"}})
    ctx = context(features=[thread], faces=[face("t1")])
    result = one(ctx, "tap_engagement")
    assert result["status"] == "warn"
    assert result["regions"][0]["guideline_engagement_mm"] == 12
    assert result["regions"][0]["built_by"] == ["t1"]
    thread["params"]["length"] = 14
    assert one(ctx, "tap_engagement")["status"] == "pass"
    # The placeholder material of a new part decides nothing.
    monkeypatch.setattr(cb, "call", lambda method, params: {"material": {
        "source": "document_material", "key": "alu_6061", "template_default": True}})
    assert one(ctx, "tap_engagement")["status"] == "not_evaluated"


def test_pocket_width_uses_concave_floor_and_opposed_wall_distance(monkeypatch):
    from services.mcp import core_bridge as cb
    floor = {"sid": "floor", "surf": "plane", "normal": [0, 0, 1],
             "centroid": [0, 0, 0], "owner_feature": "p"}
    left = {"sid": "left", "surf": "plane", "normal": [1, 0, 0],
            "centroid": [0, 0, 1], "owner_feature": "p"}
    right = {"sid": "right", "surf": "plane", "normal": [-1, 0, 0],
             "centroid": [3, 0, 1], "owner_feature": "p"}
    edges = [{"kind": "concave", "faces": ["floor", sid]} for sid in ("left", "right")]
    monkeypatch.setattr(cb, "call", lambda method, params: {"distance": 3}
                        if method == "eval_measure" else {})
    ctx = context(faces=[floor, left, right], edges=edges, options={"tool_diameter_mm": 4})
    ctx._cache["mesh"] = PrintMesh(
        np.array([[0, 0, 0], [0, 1, 0], [0, 0, 6], [3, 0, 0], [3, 1, 0], [3, 0, 8]], dtype=float),
        np.array([[0, 1, 2], [3, 4, 5]]), np.array([0, 1]),
        [FaceInfo("left", 1, 0, "p"), FaceInfo("right", 1, 0, "p")])
    result = one(ctx, "pocket_depth_width")
    assert result["status"] == "fail"
    assert result["regions"][0]["pocket_width_mm"] == 3
    assert result["regions"][0]["pocket_depth_mm"] == 6
    assert result["regions"][0]["faces"] == ["floor", "left", "right"]


def test_only_walls_that_can_be_the_narrowest_pair_are_measured(monkeypatch):
    """A floor with a row of pads: every left side faces every right side farther on."""
    from services.mcp import core_bridge as cb
    floor = {"sid": "floor", "surf": "plane", "normal": [0, 0, 1], "centroid": [0, 0, 0]}
    faces, vertices, info = [floor], [], []

    def wall(sid, x, y, facing, bow=0):
        corners = [[x, y, 0], [x, y + 4, 0], [x, y + 4, 5], [x, y, 5]]
        vertices.extend([corners[0], corners[1], corners[2], corners[0], corners[2], corners[3]])
        faces.append({"sid": sid, "surf": "plane", "normal": [facing, 0, 0], "body": 1,
                      "area_or_len": 20 + bow, "centroid": [x, y + 2, 2.5]})
        info.append(FaceInfo(sid, 1, 0, None))

    for k in range(20):
        wall(f"right{k}", 10 * k, 0, 1)
        wall(f"left{k}", 10 * k + 7 - 0.1 * (k == 13), 0, -1)
    wall("aside", 2, 30, -1)           # 2 mm from a plane, but 26 mm from the wall in it
    wall("bulging", 133, 30, -1, bow=1)  # the same, but its triangles do not show all of it
    measured = []

    def call(method, params):
        assert method == "eval_measure"
        a, b = params["refs"]
        assert a["body_id"] == b["body_id"] == 1
        measured.append((a["sid"], b["sid"]))
        (xa, ya, _), (xb, yb, _) = a["centroid"], b["centroid"]
        return {"distance": float(np.hypot(xa - xb, max(0, abs(ya - yb) - 4)))}

    monkeypatch.setattr(cb, "call", call)
    ctx = context(faces=faces, options={"tool_diameter_mm": 8},
                  edges=[{"kind": "concave", "faces": ["floor", f["sid"]]} for f in faces[1:]])
    triangles = np.arange(len(vertices)).reshape(-1, 3)
    ctx._cache["mesh"] = PrintMesh(np.array(vertices, dtype=float), triangles,
                                   np.repeat(np.arange(len(info)), 2), info)
    result = one(ctx, "pocket_depth_width")
    assert result["regions"][0]["faces"] == ["floor", "left13", "right13"]
    assert result["regions"][0]["pocket_width_mm"] == 6.9
    assert ("right13", "bulging") in measured and not any("aside" in pair for pair in measured)
    assert len(measured) < 30  # of 210 pairs that face each other


@pytest.mark.parametrize("check", [
    "pocket_depth_width", "hole_edge_distance", "countersink_fastener",
])
def test_unavailable_measurements_are_not_invented(check):
    assert one(context(), check)["status"] == "not_evaluated"


def test_drawing_tolerances_are_outside_the_verdict():
    assert one(context(), "tolerance_feasibility")["status"] == "not_applicable"


def test_native_pocket_corner_returns_only_verified_fix():
    from services.mcp import core_bridge as cb

    if not cb.available():
        pytest.skip("native engine unavailable")
    doc = cb.call("doc_new", {"kind": "part", "name": "cnc_corner", "internal": True})["doc_id"]
    try:
        block = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("box", "stock", {"length": 40, "width": 40, "height": 12})]})
        assert all(s.get("ok") for s in block["rebuild"]["feature_status"]), block
        pocket = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", "pocket profile", {"entities": [
                {"type": "rectangle", "center": [0, 0], "width": 20, "height": 20}]},
                {"plane": {"of": "face", "side": "top"}}),
            cb.feat("extrude", "pocket", {"depth": 5, "mode": "cut", "flip": True},
                    {"profile": "$0"})]})
        assert all(s.get("ok") for s in pocket["rebuild"]["feature_status"]), pocket
        before = cb.call("doc_tree", {"doc_id": doc})["revision"]
        profile = {"params": {"rules": {"internal_corner_radius_tool_ratio_min": 1,
                                          "internal_corner_radius_tool_ratio_recommended": 1.1},
                              "rule_sources": {"internal_corner_radius_tool_ratio_min":
                                  "machining_reference.json internal-corner-radius-cutter"}}}
        ctx = DfmContext(doc, "cnc_mill", profile, [0, 0, 1], "caller",
                         options={"tool_diameter_mm": 4})
        row = one(ctx, "sharp_internal_corners")
        assert row["status"] == "fail", row
        assert row["regions"] and row["fix_ops"], row
        assert all(f["verified"] is True and f["verification"]["builds"]
                   for f in row["fix_ops"])
        assert cb.call("doc_tree", {"doc_id": doc})["revision"] == before
    finally:
        cb.call("doc_close", {"doc_id": doc})
