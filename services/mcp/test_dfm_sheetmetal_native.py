"""Internal-document integration coverage for resolved bend records and checkpoints."""
import math

import pytest

from services.mcp import core_bridge as cb

pytestmark = pytest.mark.skipif(not cb.available(), reason="native engine unavailable")


def test_bend_records_follow_incremental_rebuild(monkeypatch):
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "0")
    doc = cb.call("doc_new", {"kind": "part", "name": "sheet_record", "internal": True})["doc_id"]
    try:
        base = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", "profile", {"entities": [{"type": "rectangle", "center": [0, 0],
                                                           "width": 60, "height": 40}]},
                    {"plane": "plane.top"}),
            cb.feat("sm_base_flange", "base", {"thickness": 1.5, "default_bend_radius": 2,
                                                  "k_factor": 0.4}, {"profile": "$0"}),
        ]})
        assert all(s.get("ok") for s in base["rebuild"]["feature_status"]), base
        assert cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"] == []
        edge = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "edge", "surf": "line", "near": [30, 0, 1.5], "count": 1}})["matches"][0]
        added = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sm_edge_flange", "flange", {"length": 12, "angle": 90}, {"edge": edge})]})
        assert all(s.get("ok") for s in added["rebuild"]["feature_status"]), added
        fid = added["id_map"]["$0"]
        first = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        assert len(first) == 1
        assert first[0]["feature_id"] == fid
        assert first[0]["radius_mm"] == pytest.approx(2)
        assert first[0]["thickness_mm"] == pytest.approx(1.5)
        assert first[0]["wall_length_mm"] == pytest.approx(12)
        assert first[0]["bend_allowance_mm"] == pytest.approx(math.pi / 2 * 2.6)
        changed = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            {"op": "edit_feature", "id": fid, "params": {"length": 15}}]})
        assert all(s.get("ok") for s in changed["rebuild"]["feature_status"]), changed
        second = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        assert len(second) == 1 and second[0]["feature_id"] == fid
        assert second[0]["wall_length_mm"] == pytest.approx(15)
        suffix = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", "reference", {"entities": [{"type": "rectangle", "center": [0, 0],
                                                            "width": 10, "height": 8}]},
                    {"plane": "plane.top"})]})
        assert all(s.get("ok") for s in suffix["rebuild"]["feature_status"]), suffix
        restored = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        assert len(restored) == 1 and restored[0]["feature_id"] == fid
        assert restored[0]["wall_length_mm"] == pytest.approx(15)
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_hole_near_resolved_bend_is_reported():
    from services.mcp.dfm_common import DfmContext
    from services.mcp.dfm_rows_sheetmetal import rows

    doc = cb.call("doc_new", {"kind": "part", "name": "sheet_hole_bend", "internal": True})["doc_id"]
    try:
        base = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", "profile", {"entities": [{"type": "rectangle", "center": [0, 0],
                                                            "width": 60, "height": 40}]},
                    {"plane": "plane.top"}),
            cb.feat("sm_base_flange", "base", {"thickness": 1.5, "default_bend_radius": 2,
                                                   "k_factor": 0.4}, {"profile": "$0"})]})
        assert all(s.get("ok") for s in base["rebuild"]["feature_status"]), base
        edge = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "edge", "surf": "line", "near": [30, 0, 1.5], "count": 1}})["matches"][0]
        flange = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sm_edge_flange", "flange", {"length": 12, "angle": 90}, {"edge": edge})]})
        assert all(s.get("ok") for s in flange["rebuild"]["feature_status"]), flange
        bend = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"][0]
        tangent = {"material_inside": -bend["radius_mm"] - bend["thickness_mm"],
                   "material_outside": -bend["radius_mm"], "bend_outside": 0}[bend["position"]]
        point = [(a + b) / 2 + d * (tangent - 3)
                 for a, b, d in zip(bend["start"], bend["end"], bend["length_dir"])]
        face = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "face", "surf": "plane", "near": point, "count": 1}})["matches"][0]
        hole = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("hole", "near bend", {"style": "simple", "end": "through_all",
                                             "diameter": 2, "world_points": [point]}, {"face": face})]})
        assert all(s.get("ok") for s in hole["rebuild"]["feature_status"]), hole
        faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face"}})["matches"]
        bend_faces = [f for f in faces if f["owner_feature"] == flange["id_map"]["$0"]
                      and f["surf"] == "cylinder" and
                      f["radius"] == pytest.approx(bend["radius_mm"])]
        hole_faces = [f for f in faces if f["owner_feature"] == hole["id_map"]["$0"]
                      and f["surf"] == "cylinder"]
        assert bend_faces and hole_faces, faces
        body = bend_faces[0]["body"]
        body_faces = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "face", "body_id": body}})["matches"]
        assert {(f["topo"], f["owner_feature"]) for f in body_faces} == {
            (f["topo"], f["owner_feature"]) for f in faces if f["body"] == body}
        edges = cb.call("doc_query", {"doc_id": doc, "query": {"of": "edge"}})["matches"]
        body_edges = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "edge", "body_id": body}})["matches"]
        assert any(e["owner_feature"] == flange["id_map"]["$0"] for e in edges)
        assert {(e["topo"], e["owner_feature"]) for e in body_edges} == {
            (e["topo"], e["owner_feature"]) for e in edges if e["body"] == body}
        profile = {"params": {"rules": {"hole_to_bend_thickness_factor": 2.5},
                              "rule_sources": {"hole_to_bend_thickness_factor": "MJM Sheet Metal DFM Guide, section 04"}}}
        ctx = DfmContext(doc, "sheet_metal", profile, [0, 0, 1], "caller",
                         options={"verify_fixes": False})
        result = rows(ctx, ["hole_to_bend"])[0]
        assert result["status"] == "warn", result
        assert result["metrics"]["nearest_mm"] == pytest.approx(2)
        assert result["limits"]["minimum_mm"] == pytest.approx(5.75)
        assert result["regions"][0]["faces"]
    finally:
        cb.call("doc_close", {"doc_id": doc})


def _base(doc, width=60, height=40, thickness=1.5, radius=1.5):
    done = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cb.feat("sketch", "profile", {"entities": [{"type": "rectangle", "center": [0, 0],
                                                       "width": width, "height": height}]},
                {"plane": "plane.top"}),
        cb.feat("sm_base_flange", "base", {"thickness": thickness, "default_bend_radius": radius},
                {"profile": "$0"})]})
    assert all(s.get("ok") for s in done["rebuild"]["feature_status"]), done


def _volume(doc):
    return cb.call("eval_mass", {"doc_id": doc})["volume_mm3"]


def _flange(doc, near, kind="sm_edge_flange", **params):
    edge = cb.call("doc_query", {"doc_id": doc, "query": {
        "of": "edge", "surf": "line", "near": near, "count": 1}})["matches"][0]
    return cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cb.feat(kind, "flange", params if kind != "sm_edge_flange" else
                {"length": 20, "angle": 90, **params}, {"edge": edge})]})


@pytest.mark.parametrize("position,setback", [
    ("material_inside", 3.0), ("material_outside", 1.5), ("bend_outside", 0.0)])
@pytest.mark.parametrize("z,flip", [(1.5, False), (0.0, False), (1.5, True), (0.0, True)])
@pytest.mark.parametrize("angle", [30, 90, 135])
def test_edge_flange_is_one_constant_thickness_sheet(position, setback, z, flip, angle):
    # Every bent sheet is thickness x (flat + bend at mid thickness + wall): nothing of the
    # square edge may stay outside the bend, and a flipped wall must start on the sheet.
    doc = cb.call("doc_new", {"kind": "part", "name": "sheet_volume", "internal": True})["doc_id"]
    try:
        _base(doc)
        added = _flange(doc, [0, 20, z], position=position, flip=flip, angle=angle)
        assert all(s.get("ok") for s in added["rebuild"]["feature_status"]), added
        bend = math.radians(angle) * (1.5 + 0.75)
        volume = _volume(doc)
        assert volume == pytest.approx(60 * 1.5 * (40 - setback + bend + 20), rel=1e-6)

        bends = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        flat = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [cb.feat("sm_flat_pattern", "flat", {}, {})]})
        assert all(s.get("ok") for s in flat["rebuild"]["feature_status"]), flat
        assert _volume(doc) == pytest.approx(
            60 * 1.5 * (40 - setback + bends[0]["bend_allowance_mm"] + 20), rel=1e-6)
    finally:
        cb.call("doc_close", {"doc_id": doc})


@pytest.mark.parametrize("position", ["material_inside", "material_outside", "bend_outside"])
@pytest.mark.parametrize("z,flip,up", [(1.5, False, 1), (0.0, True, 1), (0.0, False, -1), (1.5, True, -1)])
def test_tray_walls_fold_the_same_way_and_flatten(position, z, flip, up):
    # A wall that is already up must not reverse the next one, and a corner shared with a
    # neighbouring wall must not be mistaken for being attached to it.
    doc = cb.call("doc_new", {"kind": "part", "name": "tray", "internal": True})["doc_id"]
    try:
        _base(doc, width=80, height=60)
        for near in ([0, 30, z], [40, 0, z], [0, -30, z], [-40, 0, z]):
            added = _flange(doc, near, position=position, flip=flip, length=15)
            assert all(s.get("ok") for s in added["rebuild"]["feature_status"]), added
        bends = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        assert [b["fold_dir"] for b in bends] == [pytest.approx([0, 0, up])] * 4
        spans = [math.dist(b["start"], b["end"]) for b in bends]
        setback = {"material_inside": 3.0, "material_outside": 1.5, "bend_outside": 0.0}[position]
        flat = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [cb.feat("sm_flat_pattern", "flat", {}, {})]})
        assert all(s.get("ok") for s in flat["rebuild"]["feature_status"]), flat
        corners = 80 * 60 - sum(spans) * setback  # what is left of the base between the bends
        arms = sum(span * (b["bend_allowance_mm"] + 15) for span, b in zip(spans, bends))
        assert _volume(doc) == pytest.approx(1.5 * (corners + arms), rel=1e-6)
    finally:
        cb.call("doc_close", {"doc_id": doc})


TEARDROP = 0.9 * 1.5 * (1 - math.cos(math.radians(235))) / -math.sin(math.radians(235))


@pytest.mark.parametrize("z,flip", [(1.5, False), (0.0, False), (1.5, True), (0.0, True)])
@pytest.mark.parametrize("kind,params,straight,bends", [
    ("sm_hem", {"hem_type": "closed", "radius": 0.75}, 7.5, [(180, 0.75)]),
    ("sm_hem", {"hem_type": "open"}, 7.5, [(180, 1.5)]),
    ("sm_hem", {"hem_type": "teardrop"}, TEARDROP, [(235, 1.5)]),
    # The sheet cut back to the bend, the riser that makes up the 10 mm step, and the end wall.
    *[("sm_jog", {"position": position}, -setback + (10 - 2 * 2.25) + 20, [(90, 1.5), (90, 1.5)])
      for position, setback in (("material_inside", 3.0), ("material_outside", 1.5),
                                ("bend_outside", 0.0))],
])
def test_hems_and_jogs_keep_thickness_and_flatten(kind, params, straight, bends, z, flip):
    doc = cb.call("doc_new", {"kind": "part", "name": "hem_jog", "internal": True})["doc_id"]
    try:
        _base(doc)
        added = _flange(doc, [0, 20, z], kind=kind, flip=flip, **params)
        assert all(s.get("ok") for s in added["rebuild"]["feature_status"]), added
        folded = 40 + straight + sum(math.radians(a) * (r + 0.75) for a, r in bends)
        assert _volume(doc) == pytest.approx(60 * 1.5 * folded, rel=1e-6)
        if kind == "sm_jog":
            # material_inside puts the riser's outer face on the picked edge, at y = 20.
            # The riser's two faces are the only upright ones between the bends (y 18 to 24).
            risers = [m["centroid"][1] for toward in (1, -1)
                      for m in cb.call("doc_query", {"doc_id": doc, "query": {
                          "of": "face", "surf": "plane", "normal": [0, toward, 0]}})["matches"]
                      if 18 < m["centroid"][1] < 24]
            outer = {"material_inside": 20.0, "material_outside": 21.5,
                     "bend_outside": 23.0}[params["position"]]
            assert sorted(risers) == pytest.approx([outer - 1.5, outer]), risers
        records = cb.call("eval_sheet_metal_bends", {"doc_id": doc})["records"]
        flat = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [cb.feat("sm_flat_pattern", "flat", {}, {})]})
        assert all(s.get("ok") for s in flat["rebuild"]["feature_status"]), flat
        developed = 40 + straight + sum(r["bend_allowance_mm"] for r in records)
        assert _volume(doc) == pytest.approx(60 * 1.5 * developed, rel=1e-6)
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_edge_flange_refuses_a_sheet_shorter_than_its_bend():
    doc = cb.call("doc_new", {"kind": "part", "name": "sheet_short", "internal": True})["doc_id"]
    try:
        _base(doc, height=4, radius=3)
        added = _flange(doc, [0, 2, 1.5])
        assert "too short" in str(added["rebuild"]["feature_status"]), added
    finally:
        cb.call("doc_close", {"doc_id": doc})


def _hole_edge_row(*features, fillet=False):
    from services.mcp.dfm_common import DfmContext
    from services.mcp.dfm_rows_machining import rows

    doc = cb.call("doc_new", {"kind": "part", "name": "pocket", "internal": True})["doc_id"]
    try:
        def apply(*ops):
            done = cb.call("doc_apply_ops", {"doc_id": doc, "ops": list(ops)})
            assert all(s.get("ok") for s in done["rebuild"]["feature_status"]), done
        apply(cb.feat("box", "block", {"length": 80, "width": 50, "height": 20}, {}), *features)
        if fillet:
            edges = [e for e in cb.call("doc_query", {"doc_id": doc, "query": {
                "of": "edge", "parallel": "z"}})["matches"] if abs(e["centroid"][0]) < 30]
            assert len(edges) == 4
            apply(cb.feat("fillet", "corners", {"radius": 4}, {"edges": edges}))
        profile = {"params": {"rules": {"hole_to_edge_diameter_factor": 1.5},
                              "rule_sources": {"hole_to_edge_diameter_factor": "test rule"}}}
        ctx = DfmContext(doc, "cnc_mill", profile, [0, 0, 1], "caller",
                         options={"verify_fixes": False})
        return rows(ctx, ["hole_edge_distance"])[0]
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_rounded_pocket_corners_are_not_holes():
    pocket = cb.feat("box", "pocket", {"length": 40, "width": 30, "height": 8,
                                       "at": [0, 0, 6], "mode": "cut"}, {})
    row = _hole_edge_row(pocket, fillet=True)
    assert row["status"] == "not_applicable" and "pocket corners" in str(row), row

    drilled = cb.feat("cylinder", "drilled", {"radius": 2, "height": 20, "at": [36, 0, 0],
                                              "mode": "cut"}, {})
    row = _hole_edge_row(pocket, drilled, fillet=True)
    assert row["status"] == "warn" and row["metrics"]["holes_checked"] == 1, row
    assert row["regions"][0]["hole_edge_distance_mm"] == pytest.approx(2)


def test_every_bend_of_a_cut_tray_is_measured():
    # A real tray has several bends and is cut afterwards. Both used to stop the check.
    from services.mcp.dfm_common import DfmContext
    from services.mcp.dfm_rows_sheetmetal import rows

    doc = cb.call("doc_new", {"kind": "part", "name": "cut_tray", "internal": True})["doc_id"]
    profile = {"params": {"rules": {"min_flange_length_thickness_factor": 4,
                                    "min_bend_radius_per_thickness": {"aluminum_6061_t6": 3}},
                          "rule_sources": {}}}

    def check(name):
        ctx = DfmContext(doc, "sheet_metal", profile, [0, 0, 1], "default", options={"verify_fixes": False})
        return rows(ctx, [name])[0]

    def cut(name, entity, plane, offset, depth):
        done = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", f"{name} sketch", {"entities": [entity], "offset": offset}, {"plane": plane}),
            cb.feat("extrude", name, {"depth": depth, "mode": "cut"}, {"profile": "$0"})]})
        assert all(s.get("ok") for s in done["rebuild"]["feature_status"]), done
        return done["id_map"]["$1"]

    try:
        _base(doc, width=80, height=60)
        for near in ([0, 30, 1.5], [40, 0, 1.5], [0, -30, 1.5], [-40, 0, 1.5]):
            added = _flange(doc, near, length=15)
            assert all(s.get("ok") for s in added["rebuild"]["feature_status"]), added
        cut("window", {"type": "rectangle", "center": [0, 0], "width": 20, "height": 10},
            "plane.top", -5, 10)
        row = check("flange_length")
        assert row["status"] == "pass", row
        assert row["metrics"]["flanges_checked"] == 4
        assert row["metrics"]["flange_length_mm"] == pytest.approx(18)  # 15 + radius + thickness

        # Taking the top off every wall leaves short flanges, whatever length was recorded.
        top = cut("trim", {"type": "rectangle", "center": [0, 0], "width": 200, "height": 200},
                  "plane.top", 8, 30)
        row = check("flange_length")
        assert row["metrics"]["flange_length_mm"] == pytest.approx(8) and row["status"] == "pass", row
        cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            {"op": "set_suppressed", "id": top, "value": True}]})
        assert check("flange_length")["status"] == "pass"
    finally:
        cb.call("doc_close", {"doc_id": doc})
