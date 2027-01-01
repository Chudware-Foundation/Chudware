"""Shot planner: engine-measured candidate cameras, set-ranked views, the lettered grid.

The engine is faked at the cb.call seam (like test_inspect_tools): `fake_view_metrics`
answers doc_view_metrics for a convex part — a face is visible from every camera it faces,
at |cos| = n . d — so these tests pin the planner's decisions, not the rasterizer's.
Run: python3 -m pytest services/mcp/test_shot_planner.py -q
"""
from __future__ import annotations

import json
import math

import numpy as np
import pytest

from services.mcp import cad_render_tools as ct_render
from services.mcp import cad_tools as ct
from services.mcp import shot_planner as sp
from services.viewpoint.utility import FEATURE_SCHEMA, context_from, hand_utility, seen_faces
from services.viewpoint.utility.model import _SHAPES

_SURF_TYPE = {"plane": 0, "cylinder": 1, "cone": 2, "sphere": 3, "torus": 4, "bspline": 5}


def _unit(v):
    v = np.asarray(v, dtype=np.float64)
    return v / np.linalg.norm(v)


def faces_from_matches(matches):
    """doc_view_metrics face rows for doc_query face matches, in doc_query order (one body,
    so face_id i+1 is doc_query topo i+1). A match carrying `_hidden` is occluded from every
    camera: projected but never visible."""
    return [{"body": 1, "face_id": i + 1,
             "surf_type": _SURF_TYPE.get(str(m.get("surf")), 6),
             "area_mm2": float(m.get("area_or_len") or 1.0),
             "centroid": list(m.get("centroid") or [0.0, 0.0, 0.0]),
             "normal": list(m.get("normal") or m.get("axis") or [0.0, 0.0, 1.0]),
             "tri_count": 2, "hidden": bool(m.get("_hidden"))}
            for i, m in enumerate(matches)]


def fake_view_metrics(params, faces):
    """A doc_view_metrics answer for a convex part (see module docstring)."""
    W, H = int(params.get("width") or 192), int(params.get("height") or 144)
    views = []
    for cam in params["cameras"]:
        d = _unit(np.subtract(cam["position"], cam["target"]))
        rows, by_normal = [], {}
        for i, f in enumerate(faces):
            n = _unit(f["normal"])
            c = float(np.dot(n, d))
            if c <= 0.05:
                continue
            px = f["area_mm2"] * c
            vis = 0.0 if f["hidden"] else px
            rows.append([i, vis, 0.0 if f["hidden"] else f["area_mm2"], c, px])
            if vis:
                key = tuple(np.round(n, 3).tolist())
                by_normal[key] = by_normal.get(key, 0.0) + vis
        tot = sum(by_normal.values())
        ent = -sum(v / tot * math.log2(v / tot) for v in by_normal.values()) if tot else 0.0
        views.append({"face_vis": rows, "edge_vis": [], "bg_px": 0, "cap_px": 0,
                      "depth_edge_px": 0, "normal_entropy": ent,
                      "principal_align": float(np.abs(d).max()), "fg_px": int(tot)})
    return {"ok": True, "revision": 1, "width": W, "height": H,
            "faces": [{k: f[k] for k in ("body", "face_id", "surf_type", "area_mm2",
                                         "centroid", "normal", "tri_count")} for f in faces],
            "edges": [], "views": views, "timing_ms": 1.0}


def _face(sid, side, centroid, normal, area, **extra):
    return dict({"kind": "face", "surf": "plane", "side": side, "sid": sid,
                 "centroid": list(centroid), "normal": list(normal), "axis": list(normal),
                 "area_or_len": float(area), "radius": None}, **extra)


def _box(*extra):
    """A 40 x 30 x 20 box centred on the origin, plus any extra faces."""
    return [
        _face("Ftop", "top", (0, 0, 10), (0, 0, 1), 1200),
        _face("Fbot", "bottom", (0, 0, -10), (0, 0, -1), 1200),
        _face("Ffront", "front", (0, -15, 0), (0, -1, 0), 800),
        _face("Fback", "back", (0, 15, 0), (0, 1, 0), 800),
        _face("Fright", "right", (20, 0, 0), (1, 0, 0), 600),
        _face("Fleft", "left", (-20, 0, 0), (-1, 0, 0), 600),
    ] + list(extra)


_BOX_BB = {"min": [-20, -15, -10], "max": [20, 15, 10], "size": [40, 30, 20],
           "center": [0, 0, 0]}


def _plate(pocket: bool):
    """A 100 x 100 x 5 plate; with `pocket`, a pocket floor opens on the UNDERSIDE."""
    faces = [
        _face("Ftop", "top", (0, 0, 2.5), (0, 0, 1), 10000),
        _face("Fbot", "bottom", (0, 0, -2.5), (0, 0, -1), 9600),
        _face("Ffront", "front", (0, -50, 0), (0, -1, 0), 500),
        _face("Fback", "back", (0, 50, 0), (0, 1, 0), 500),
        _face("Fright", "right", (50, 0, 0), (1, 0, 0), 500),
        _face("Fleft", "left", (-50, 0, 0), (-1, 0, 0), 500),
    ]
    if pocket:
        faces.append(_face("Fpocket", "bottom", (0, 0, 1.0), (0, 0, -1), 400))
    return faces


_PLATE_BB = {"min": [-50, -50, -2.5], "max": [50, 50, 2.5], "size": [100, 100, 5],
             "center": [0, 0, 0]}


def _install(monkeypatch, matches, bbox):
    """Fake the engine for one document; returns the (method, params) call log."""
    from PIL import Image as PILImage

    faces = faces_from_matches(matches)
    calls: list = []

    def call(method, params):
        calls.append((method, params))
        if method == "doc_bbox":
            return bbox
        if method == "doc_query":
            q = params.get("query") or {}
            if q.get("of") == "edge":
                return {"matches": []}
            side = q.get("side")
            return {"matches": [m for m in matches if side is None or m.get("side") == side]}
        if method == "doc_face_points":
            c = (params.get("selector") or {}).get("centroid") or [0, 0, 0]
            return {"points": [[c[0] + dx, c[1] + dy, c[2]] for dx in (-5, 5) for dy in (-5, 5)]}
        if method == "doc_view_metrics":
            return fake_view_metrics(params, faces)
        if method == "doc_render_view":
            PILImage.new("RGB", (512, 400), (180, 190, 200)).save(params["out_path"], "PNG")
            return {"ok": True, "path": params["out_path"]}
        if method == "doc_tree":
            return {"owner_map": {}, "tree": {"features": [
                {"id": "f1", "name": "Box", "type": "box"}]}}
        raise AssertionError(f"unexpected method {method}")

    monkeypatch.setattr(ct.cb, "call", call)
    monkeypatch.setattr(ct_render, "_doc", lambda doc_id=None: doc_id or "doc-test")
    return calls


def _tool(name):
    from mcp.server.fastmcp import FastMCP
    mcp = FastMCP("test-shot-planner")
    ct.register_cad_tools(mcp)
    return mcp._tool_manager._tools[name].fn


def _weights(path, schema):
    rng = np.random.default_rng(3)
    arrays = {k: rng.normal(0.0, 0.1, size=s) for k, s in _SHAPES.items()}
    arrays["norm_face_std"] = np.ones(_SHAPES["norm_face_std"])
    arrays["norm_ctx_std"] = np.ones(_SHAPES["norm_ctx_std"])
    np.savez(path, feature_schema=np.array(schema), trained_on=np.array("test"),
             report_sha=np.array("0"), kind_bias=np.zeros(6), **arrays)
    return path


# ---------------------------------------------------------------------------------- sets
def test_a_complementary_set_beats_four_near_duplicate_views():
    dups = [(-1, -1, 1), (-1, -3, 1), (-3, -1, 1), (-1, -1, 3)]     # all see -X, -Y, +Z
    others = [(1, 1, -1), (1, -1, -1), (-1, 1, -1)]
    dirs = dups + others
    m = fake_view_metrics({"cameras": [{"position": (100 * _unit(d)).tolist(),
                                        "target": [0, 0, 0]} for d in dirs]},
                          faces_from_matches(_box(_face(
                              "AsymmetricDetail", "", (7, 3, 11), (-1, -.7, .6), 90))))
    for i, f in enumerate(m["faces"]):
        f["ordinal"] = i
    for v, d in zip(m["views"], dirs):
        v["dir"], v["section"] = _unit(d).tolist(), None

    picks = sp.greedy_select(m, sp.set_scorer(m, None, context_from(m)), k=4)
    chosen = [p["index"] for p in picks]
    assert len(chosen) == 4
    assert sum(1 for i in chosen if i < len(dups)) <= 1, chosen
    assert dirs.index((1, 1, -1)) in chosen          # the exact opposite of the first pick
    assert seen_faces(m, chosen).all()
    assert hand_utility(m, chosen, None) > hand_utility(m, list(range(len(dups))), None) + 1.0


def test_the_underside_view_is_chosen_when_the_back_carries_the_feature(monkeypatch):
    _install(monkeypatch, _plate(pocket=False), _PLATE_BB)
    plain = sp.plan_shots("doc-plate", k=1, mode="hand")
    assert plain["views"][0]["dir"][2] > 0.0        # nothing underneath: look from above
    # A finished plan leaves none of its view x face matrices behind.
    assert all(m is not plain["metrics"] for m, _d in sp._uf._CACHE)

    _install(monkeypatch, _plate(pocket=True), _PLATE_BB)
    one = sp.plan_shots("doc-plate", k=1, mode="hand")
    assert one["views"][0]["dir"][2] < 0.0          # the pocket pulls the camera underneath
    assert "Fpocket" in [b["sid"] for b in one["views"][0]["summary"]["best_faces"]]

    two = sp.plan_shots("doc-plate", k=2, mode="hand")
    zs = sorted(v["dir"][2] for v in two["views"])
    assert zs[0] < 0.0 < zs[1]
    assert "Fpocket" not in two["unseen"] and "Ftop" not in two["unseen"]


def _rib_box():
    """The box with a thin rib standing on its top face; the rib's informative faces are its
    two SIDES, which face opposite ways (+X and -X)."""
    return _box(_face("FribL", "left", (-1, 0, 15), (-1, 0, 0), 300),
                _face("FribR", "right", (1, 0, 15), (1, 0, 0), 300),
                _face("FribTop", "top", (0, 0, 20), (0, 0, 1), 60))


def test_a_feature_read_from_two_opposite_sides_gets_both_sides_and_no_flat_view(monkeypatch):
    faces = _rib_box()
    _install(monkeypatch, faces, {"min": [-20, -15, -10], "max": [20, 15, 20],
                                  "size": [40, 30, 30], "center": [0, 0, 5]})
    rib = {"matches": faces[6:8], "label": "rib", "kind": "feature",
           "bbox": {"min": [-1, -15, 10], "max": [1, 15, 20], "size": [2, 30, 10],
                    "center": [0, 0, 15]}}
    plan = sp.plan_shots("doc-rib", target=rib, k=4, mode="hand")
    xs = [v["dir"][0] for v in plan["views"]]
    # Each side of the rib is only legible from its own half-space: the set must hold both.
    assert max(xs) > 0.3 and min(xs) < -0.3, xs
    for v in plan["views"]:
        # No plan view that collapses a dimension, and no tile spent on the rest of the part.
        assert v["summary"]["principal_align"] <= 0.95, v["label"]
        assert v["summary"]["target_visible"] > 0.0, v["label"]
    dirs = np.asarray([v["dir"] for v in plan["views"]])
    cos = dirs @ dirs.T
    assert (cos[np.triu_indices(len(dirs), 1)] < math.cos(math.radians(30))).all(), cos


@pytest.mark.skipif(not ct.cb.available(), reason="engine library not staged")
def test_every_planner_tile_carries_edges_tags_tint_and_the_painted_target():
    cb = ct.cb
    d = cb.call("doc_new", {"name": "OverlayBlock", "resume_if_open": False})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": d, "ops": [
            cb.feat("box", "Block", {"length": cb.dim(60), "width": cb.dim(40),
                                     "height": cb.dim(30)}),
            cb.feat("hole", "Bore", {"style": "simple", "end": "through_all",
                                     "diameter": cb.dim(10)},
                    {"face": {"of": "face", "side": "top"}})]})
        top = next(m for m in cb.call("doc_query", {"doc_id": d, "query": {"of": "face"}})
                   ["matches"] if m.get("side") == "top")
        plan = sp.plan_shots(d, target=top["sid"], k=4, mode="hand")
        _png, info = sp.render_shot_grid(d, plan)
        assert info["overlay_problems"] == {} and "OVERLAY FAILED" not in info["caption"]
        for r in info["tiles"]:
            ann = r["annotation"]
            assert ann["hlr"] and ann["tags"], r["letter"]
            if not r["section"]:
                assert ann["edges"] and ann["tinted_px"] > 0, r["letter"]
            emp = ann["emphasis"]
            assert emp["target_px"] > 0 and top["sid"] in emp["visible_sids"], r["letter"]
    finally:
        cb.call("doc_close", {"doc_id": d})


def test_section_candidates_look_at_the_kept_halfs_cut_face():
    inner = {"min": [-3, -3, -3], "max": [3, 3, 3], "size": [6, 6, 6], "center": [0, 0, 0]}
    cands = sp.candidate_cameras(_BOX_BB, target_bbox=inner, target_normals=[(0, 0, 1)],
                                 internal=True)
    sections = [c for c in cands if c["section"]]
    assert sections and len(sections) < len(cands)
    normals = {tuple(np.round(c["section"]["normal"], 6)) for c in sections}
    for axis in ((1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)):
        assert tuple(float(x) for x in axis) in normals
    for c in sections:
        n = np.asarray(c["section"]["normal"])
        # Kept half is dot(p - point, n) <= 0: the camera sits in the removed half, 45 deg
        # off the plane normal, so the cut face is in view.
        assert float(np.dot(c["dir"], n)) == pytest.approx(math.cos(math.radians(45)), abs=1e-6)
        pos = np.asarray(c["camera"]["position"]) - np.asarray(c["section"]["point"])
        assert float(np.dot(pos, n)) > 0.0


def test_mirrored_sections_do_not_repeat_a_cut_but_xray_can_add_context():
    origin = {"point": [0, 0, 0], "normal": [0, 1, 0]}
    mirrored = {"point": [0, 0, 0], "normal": [0, -1, 0]}
    views = [{"dir": [0, 1, 0], "section": origin, "reveal_key": "bore"},
             {"dir": [0, -1, 0], "section": mirrored, "reveal_key": "bore"},
             {"dir": [0, 0, 1], "section": None, "xray": True, "reveal_key": "bore"},
             {"dir": [0, 0, -1], "section": None}]
    picks = sp.greedy_select({"views": views}, lambda selected: len(selected), k=3,
                             pinned=[0])
    assert [p["index"] for p in picks] == [0, 2, 3]


def test_nearby_cameras_and_same_target_footprint_cannot_share_a_grid():
    directions = [(1, 0, 0), (.96, .28, 0), (.7, .7, 0), (0, 1, 0), (-1, 0, 0)]
    metrics = fake_view_metrics(
        {"cameras": [{"position": (100 * _unit(d)).tolist(), "target": [0, 0, 0]}
                     for d in directions]},
        faces_from_matches([_face("target", "right", (1, 0, 0), (1, 0, 0), 50)]))
    for v, direction in zip(metrics["views"], directions):
        v["dir"] = _unit(direction).tolist()
    metrics["views"][2]["face_vis"] = list(metrics["views"][0]["face_vis"])
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=2, target_faces=[0])
    chosen = {p["index"] for p in picks}
    assert 0 in chosen and 1 not in chosen  # 16-degree duplicate
    assert 2 not in chosen                   # 45-degree view, same target footprint


@pytest.mark.skipif(not ct.cb.available(), reason="engine library not staged")
def test_whole_part_grid_reveals_a_blind_bore_and_never_repeats_a_section_plane():
    cb = ct.cb
    d = cb.call("doc_new", {"name": "WholeBlindBore", "resume_if_open": False})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": d, "ops": [
            cb.feat("box", "Block", {"length": cb.dim(60), "width": cb.dim(40),
                                     "height": cb.dim(30)}),
            cb.feat("hole", "BlindBore", {"style": "simple", "end": "blind",
                                         "diameter": cb.dim(10), "depth": cb.dim(20)},
                    {"face": {"of": "face", "side": "top"}})]})
        plan = sp.plan_shots(d, k=4, mode="hand")
        bore_sids = {f["sid"] for f in plan["metrics"]["faces"]
                     if f.get("surf_type") == 1}
        assert bore_sids
        revealing = [v for v in plan["views"] if (v["section"] or v.get("xray"))
                     and bore_sids.intersection(
                         b["sid"] for b in v["summary"]["best_faces"])]
        assert revealing, [v["label"] for v in plan["views"]]
        planes = [sp._section_key(v["section"]) for v in plan["views"] if v["section"]]
        assert len(planes) == len(set(planes))
        assert len(plan["views"]) == 4
        # Only one tile may be a featureless reverse side when the bore is
        # otherwise available in an exterior or sectional view.
        cyl = {i for i, f in enumerate(plan["metrics"]["faces"])
               if f.get("surf_type") == 1}
        blank = 0
        for view in plan["views"]:
            if view["section"]:
                continue
            row = plan["metrics"]["views"][view["metrics_index"]]["face_vis"]
            if not any(int(r[0]) in cyl and float(r[1]) > 4 for r in row):
                blank += 1
        assert blank <= 1
        # Four pinned cuts fill the grid even when the bore is hidden from
        # exterior views. A fifth camera would change the sheet to three columns.
        plane = {"point": [0, 0, 0], "normal": [0, 1, 0]}
        pins = ct_render._section_pins(plane)
        for target in (None, "BlindBore"):
            fixed = sp.plan_shots(d, target=target, k=4, mode="hand", pinned=pins)
            assert fixed["candidates_scored"] == 4 and fixed["sectioned"]
            assert [v["section"] for v in fixed["views"]] == [plane] * 4
            assert [v["dir"] for v in fixed["views"]] == pytest.approx(
                np.array([p["dir"] for p in pins]))
        _, info = sp.render_shot_grid(d, fixed)
        assert "4 fixed perspective views" in info["caption"]
        assert "Views ranked" not in info["caption"]
        assert info["caption"].count("SECTION through [0, 0, 0] normal [0, 1, 0]") == 1
        assert sp.cc._section_vector([0, -0.0, 0.0025]) == "[0, 0, 0.0025]"
        assert all(r["section"]["normal"] == plane["normal"] for r in info["tiles"])
        target_plan = sp.plan_shots(d, target="BlindBore", k=4, mode="hand")
        target_views = target_plan["views"]
        assert len(target_views) == 4
        dirs = np.asarray([v["dir"] for v in target_views])
        assert (dirs @ dirs.T)[np.triu_indices(4, 1)].max() <= (
            math.cos(math.radians(25)) + 1e-6)
        bore_axis = _unit(next(f["axis"] for f in target_plan["metrics"]["faces"]
                               if f.get("surf_type") == 1))
        assert sum(abs(float(np.dot(d, bore_axis))) >
                   math.cos(math.radians(35)) for d in dirs) <= 1
        assert any(v["section"] for v in target_views)
        xrays = [v for v in target_views if v.get("xray")]
        assert xrays and all(.32 <= abs(float(np.dot(v["dir"], bore_axis))) <= .78
                              and min(abs(v["dir"][0]), abs(v["dir"][1])) >= .25
                              for v in xrays)
    finally:
        cb.call("doc_close", {"doc_id": d})


@pytest.mark.skipif(not ct.cb.available(), reason="engine library not staged")
def test_cross_drilled_whole_part_reveals_its_intersecting_passages():
    cb = ct.cb
    d = cb.call("doc_new", {"name": "PlannerCrossDrill", "resume_if_open": False})["doc_id"]
    try:
        built = cb.call("doc_apply_ops", {"doc_id": d, "ops": [
            cb.feat("box", "Block", {"length": cb.dim(70), "width": cb.dim(50),
                                     "height": cb.dim(40)}),
            cb.feat("hole", "CrossX", {"style": "simple", "end": "through_all",
                                       "diameter": cb.dim(12), "positions": [[0, 0]]},
                    {"face": {"of": "face", "side": "right"}}),
            cb.feat("hole", "CrossY", {"style": "simple", "end": "through_all",
                                       "diameter": cb.dim(10), "positions": [[0, 0]]},
                    {"face": {"of": "face", "side": "front"}})]})
        assert all(s["ok"] for s in built["rebuild"]["feature_status"]), built
        plan = sp.plan_shots(d, k=4, mode="hand")
        passages = {i for i, f in enumerate(plan["metrics"]["faces"])
                    if f.get("surf_type") == 1}
        assert len(passages) >= 2
        axes = [_unit(plan["metrics"]["faces"][i]["axis"]) for i in passages]
        assert any(abs(float(np.dot(a, b))) < 1e-6
                   for i, a in enumerate(axes) for b in axes[i + 1:])
        assert any(v["section"] and sum(
            int(row[0]) in passages and float(row[1]) > 4
            for row in plan["metrics"]["views"][v["metrics_index"]]["face_vis"]) >= 2
                   for v in plan["views"])
    finally:
        cb.call("doc_close", {"doc_id": d})


def test_strict_eligibility_relaxes_without_dropping_the_fourth_tile():
    dirs = [(1, 1, 1), (-1, -1, 1), (1, -1, -1), (-1, 1, -1)]
    metrics = {"views": [{"dir": _unit(d).tolist()} for d in dirs]}
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=4,
                             eligible=[True, False, False, False])
    assert [p["index"] for p in picks] == [0, 1, 2, 3]
    # Even a single readable symmetry class is preferable to a missing tile.
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=4,
                             eligibility_tiers=[0, 2, 3, 4])
    assert len({p["index"] for p in picks}) == 4


def test_readable_relaxed_views_precede_same_camera_in_another_reveal_mode():
    metrics = {"views": [
        {"dir": [1, 0, 0]},
        {"dir": [1, 0, 0], "xray": True},
        {"dir": [0, 1, 0]},
        {"dir": [0, 0, 1]},
    ]}
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=3,
                             pinned=[0], eligibility_tiers=[0, 0, 2, 3])
    assert [p["index"] for p in picks] == [0, 2, 3]


def test_complementary_xrays_precede_an_unreadable_ordinary_view():
    metrics = {"views": [
        {"dir": [1, 0, 0], "xray": True, "reveal_key": "target"},
        {"dir": [0, 1, 0], "xray": True, "reveal_key": "target"},
        {"dir": [-1, 0, 0]},
    ]}
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=2,
                             pinned=[0], eligibility_tiers=[0, 0, 3])
    assert [p["index"] for p in picks] == [0, 1]


def test_rotated_revolved_targets_do_not_spend_two_tiles_on_the_same_profile():
    directions = [(1, 0, .5), (0, 1, .5), (1, 0, -.5), (1, 0, 0), (1, 0, 1.8)]
    metrics = {"faces": [{"surf_type": 1, "area_mm2": 100, "axis": [0, 0, 1],
                          "centroid": [0, 0, 0], "normal": [1, 0, 0]}],
               "views": [{"dir": _unit(d).tolist(),
                          "face_vis": [[0, 100, 40, .7, 100]]} for d in directions]}
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=4, target_faces=[0])
    chosen = [p["index"] for p in picks]
    assert len(chosen) == 4
    assert 0 in chosen and 1 not in chosen
    assert set(chosen) == {0, 2, 3, 4}


def test_detected_mirror_planes_reject_a_reflected_camera_when_other_detail_exists():
    metrics = {"faces": faces_from_matches(_box()),
               "views": [{"dir": _unit(d).tolist()} for d in
                         [(1, 1, .4), (-1, 1, .4), (1, .3, 1), (1, .7, -.8)]]}
    picks = sp.greedy_select(metrics, lambda selected: len(selected), k=2)
    assert [p["index"] for p in picks] == [0, 2]


def test_symmetry_search_only_runs_when_another_camera_needs_comparison(monkeypatch):
    metrics = {"faces": faces_from_matches(_box()),
               "views": [{"dir": _unit(d).tolist()} for d in
                         [(1, 1, .4), (-1, 1, .4), (1, .3, 1), (1, .7, -.8)]]}
    calls = []
    symmetry = sp._symmetry

    def record(metrics, target_faces=None, *, check_mirrors=True):
        calls.append((target_faces, check_mirrors))
        return symmetry(metrics, target_faces, check_mirrors=check_mirrors)

    monkeypatch.setattr(sp, "_symmetry", record)
    target = [5, 4]  # The two opposed X faces, in reverse document order.
    single = sp.greedy_select(metrics, len, k=1, eligibility_tiers=[1, 0, 0, 0],
                              target_faces=target)
    assert [p["index"] for p in single] == [1]
    pinned = sp.greedy_select(metrics, len, k=2, pinned=[2, 0, 2], target_faces=target)
    assert [p["index"] for p in pinned] == [2, 0]
    assert not calls
    grid = sp.greedy_select(metrics, len, k=2, pinned=[0], target_faces=target)
    assert [p["index"] for p in grid] == [0, 2]
    assert calls == [(target, True), (None, False)]


def test_mirror_area_tolerance_is_inclusive_and_relative_to_each_source_face():
    faces = faces_from_matches(_box())
    faces[4]["area_mm2"] = 100
    for area, expected in ((102, True), (102.001, False), (98, False)):
        # 98 falls within 2% of 100, but 100 is outside 2% of 98.
        faces[5]["area_mm2"] = area
        _, mirrors = sp._symmetry({"faces": faces}, [5, 4])
        assert ((1, 0, 0) in mirrors) == expected


def test_single_end_cap_still_gets_the_revolved_body_profile_candidate(monkeypatch):
    faces = _box()[:2] + [_face("Fwall", "right", (0, 0, 0), (1, 0, 0), 2000,
                              surf="cylinder", axis=[0, 0, 1])]
    _install(monkeypatch, faces, _BOX_BB)
    cap = {"kind": "face", "matches": faces[:1],
           "bbox": {"min": [-15, -15, 10], "max": [15, 15, 10], "size": [30, 30, 0],
                    "center": [0, 0, 10]}}
    plan = sp.plan_shots("doc-endcap", target=cap, k=1, mode="hand")
    assert any(v["label"].startswith("section cap profile") for v in plan["metrics"]["views"])


def test_sections_and_xrays_must_show_screen_pixels_and_legible_true_target_area():
    direction = _unit((1, 1, 1)).tolist()
    subject = [(-20, -15, 0), (20, -15, 0), (20, 15, 0), (-20, 15, 0)]
    camera = sp._fit_camera(subject, direction, 512, 384, .62, _BOX_BB)
    section = {"point": [0, 0, 0], "normal": [1, 0, 0]}
    candidates = [
        {"dir": direction, "camera": camera},
        {"dir": direction, "camera": camera, "section": section},
        {"dir": direction, "camera": camera, "xray": True},
        {"dir": direction, "camera": camera, "section": section},
        {"dir": direction, "camera": camera, "section": section},
    ]
    metrics = {"faces": [{"ordinal": 0, "surf_type": 0, "area_mm2": 100,
                          "centroid": [0, 0, 0], "normal": [0, 0, 1]}],
               "views": [dict(c, face_vis=[[0, px, area, .6, px]], fg_px=px)
                         for c, px, area in zip(candidates, (5, 5, 5, 5000, 5000),
                                                (50, 50, 50, 50, 0))]}
    tiers, _ = sp._readability_tiers(metrics, candidates, {"target": [0]},
                                    subject, targeted=True)
    assert tiers[:3] == [4, 4, 4]  # Reveal modes cannot excuse a tiny target footprint.
    assert tiers[3] == 0
    assert tiers[4] == 4            # A large footprint is not legible true surface area.


# ---------------------------------------------------------------------------------- model
def test_a_model_with_a_mismatched_feature_schema_is_refused_for_hand(monkeypatch, tmp_path):
    _install(monkeypatch, _box(), _BOX_BB)
    monkeypatch.setattr(sp._um, "DEFAULT_WEIGHTS",
                        _weights(tmp_path / "old.npz", "viewutil.features/0"))
    plan = sp.plan_shots("doc-box", k=2)
    assert plan["model"] == "hand"
    assert "viewutil.features/0" in plan["model_note"] and FEATURE_SCHEMA in plan["model_note"]
    with pytest.raises(ValueError, match="refused"):
        sp.plan_shots("doc-box", k=2, mode="model")
    _png, info = sp.render_shot_grid("doc-box", plan)
    assert "Views ranked by the built-in scoring rules (utility model refused" in info["caption"]

    monkeypatch.setattr(sp._um, "DEFAULT_WEIGHTS", _weights(tmp_path / "ok.npz", FEATURE_SCHEMA))
    assert sp.plan_shots("doc-box", k=2)["model"].startswith("utility_v1@")


def test_absent_weights_fall_back_to_hand_ranking_quietly(monkeypatch, tmp_path):
    _install(monkeypatch, _box(), _BOX_BB)
    monkeypatch.setattr(sp._um, "DEFAULT_WEIGHTS", tmp_path / "absent.npz")
    plan = sp.plan_shots("doc-box", k=2)
    assert plan["model"] == "hand" and plan["model_note"] == ""
    _png, info = sp.render_shot_grid("doc-box", plan)
    assert "Views ranked by the built-in scoring rules over" in info["caption"]
    assert "weights" not in info["caption"]


# ---------------------------------------------------------------------------------- delivery
def test_annotate_false_grid_has_no_letters_triads_or_planner_sections(monkeypatch):
    calls = _install(monkeypatch, _box(), _BOX_BB)
    planned = []
    real_plan = sp.plan_shots
    monkeypatch.setattr(sp, "plan_shots",
                        lambda *a, **k: planned.append(k.get("sections")) or real_plan(*a, **k))
    img, caption = _tool("render_part")(doc_id="doc-box", view="grid", annotate=False)
    assert planned == [False]
    assert not any(p.get("section") for m, p in calls if m == "doc_render_view")
    from PIL import Image as PILImage
    with PILImage.open(getattr(img, "path", img)) as im:
        # The letter box is a dark (18, 19, 22) square at the tile's top-left corner.
        assert im.convert("RGB").getpixel((10, 10)) == (180, 190, 200)
    assert "unlabelled (annotate=False)" in caption and "triad" not in caption


def test_default_is_one_plain_iso_without_planner_or_overlays(monkeypatch):
    calls = _install(monkeypatch, _box(), _BOX_BB)
    monkeypatch.setattr(ct_render, "_annotate_render", lambda *a, **k: pytest.fail("overlay"))
    _tool("render_part")(doc_id="doc-box")
    renders = [p for m, p in calls if m == "doc_render_view"]
    assert len(renders) == 1
    assert renders[0]["view"]["name"] == "" and renders[0]["annotate"] is False
    assert renders[0]["view"]["dir"] == pytest.approx(
        [v / math.sqrt(2.64) for v in (1.0, 1.0, 0.8)])
    assert renders[0]["view"]["show_dimensions"] is False
    assert not any(m == "doc_view_metrics" for m, _ in calls)


def test_explicit_grid_lists_the_faces_no_tile_sees(monkeypatch):
    hidden = _face("Fhidden", "top", (0, 0, 5), (0, 0, 1), 50, _hidden=True)
    calls = _install(monkeypatch, _box(hidden), _BOX_BB)
    img, caption = _tool("render_part")(doc_id="doc-box", view="grid")
    renders = [p for m, p in calls if m == "doc_render_view"]
    assert len(renders) == 4
    # Every tile is an exact planner camera at the tile size.
    for p in renders:
        cam = p["view"]["camera"]
        assert cam["projection"] == "perspective" and (cam["width"], cam["height"]) == (512, 384)
    from PIL import Image as PILImage
    with PILImage.open(getattr(img, "path", img)) as im:
        assert im.size == (2 * 512 + 4, 2 * 400 + 4)
    for letter in "ABCD":
        assert f" {letter}: from " in caption
    unseen = caption.split("Faces NO tile sees", 1)[1].split("—", 1)[0]
    assert "Fhidden" in unseen
    assert "Ftop" not in unseen and "Fbot" not in unseen
    assert "Union legible coverage" in caption
    # The fake engine has no tessellation: every overlay is missing, and the caption says so.
    assert "OVERLAY FAILED" in caption and "tessellation unavailable" in caption


def test_grid_caption_reports_rendered_xray_and_ambiguous_face_ids(monkeypatch):
    from services.mcp import cad_common as cc

    _install(monkeypatch, _box(), _BOX_BB)
    plan = sp.plan_shots("doc-box", k=1)
    plan["model_note"] = "no trained utility weights at /local/weights.npz"
    monkeypatch.setattr(cc, "_handoff_doc_name", lambda doc: "Frame")
    monkeypatch.setattr(cc, "_doc_topo_maps", lambda doc: {
        "face": [{"sid": "Fsame"}, {"sid": "Fsame"}], "face_sid": {"Fsame": 2}})
    monkeypatch.setattr(cc, "_annotate_render", lambda png, *a, **kw: (png, {
        "available": True, "emphasis": {"xray": True}, "seen_topos": [], "tags": []}))
    _, info = sp.render_shot_grid("doc-box", plan)
    caption = info["caption"]
    assert "Frame" in caption and "X-RAY" in caption and "exterior view" not in caption
    assert "Fsame (2 faces)" in caption and "unique match" in caption
    assert "/local/" not in caption and info["model_note"] == plan["model_note"]


@pytest.mark.parametrize("width", [512, 160])
def test_section_grid_keys_use_rendered_flags_and_preserve_cropped_tiles(monkeypatch, width):
    from PIL import Image

    _install(monkeypatch, _box(), _BOX_BB)
    plan = sp.plan_shots("doc-box", k=4)
    plane = {"point": [0, 0, 0], "normal": [1, 0, 0]}
    for i, view in enumerate(plan["views"]):
        view["section"] = plane if i < 2 else None
    # A crop fills even the letter corner. The last row exposes any resampling
    # when the key wraps to extra lines on a narrow tile.
    src = Image.new("RGB", (width, 120), (80, 120, 140))
    src.putpixel((width - 1, 119), (255, 0, 0))
    keys = []
    band = sp.cc._caption_band

    def render(doc, direction, png, *, name, section, **kwargs):
        src.save(png)
        echo = {"section": dict(plane, ghost=name.startswith("A"), hatch=True)} if section else {}
        return png, {"section": section, "r": [1, 0, 0], "u": [0, 0, 1], "scale": 4}, echo

    def capture(image, lines, *args):
        keys.append([text for text, _ in lines])
        return band(image, lines, *args)

    monkeypatch.setattr(sp.cc, "_render_view_png", render)
    monkeypatch.setattr(sp.cc, "_caption_band", capture)
    path, info = sp.render_shot_grid("doc-box", plan, tile=src.size)
    assert [k[0].split(" from ")[0] for k in keys] == [
        "A | Section", "B | Section", "C | Exterior", "D | Exterior"]
    assert [k[1:] for k in keys] == [["Cut at X = 0 mm, +X side removed (pale outline)"],
                                     ["Cut at X = 0 mm, +X side removed"], [], []]
    assert info["caption"].count("removed half ghosted") == 1
    with Image.open(path) as grid:
        assert grid.width == 2 * width + 4
        height = (grid.height - 4) // 2
        assert height > src.height
        for x in (0, width + 4):
            for y in (0, height + 4):
                assert grid.crop((x, y, x + width, y + src.height)).tobytes() == src.tobytes()
    keys.clear()
    path, _ = sp.render_shot_grid("doc-box", plan, tile=src.size, annotate=False)
    with Image.open(path) as grid:
        assert not keys and grid.size == (width * 2 + 4, src.height * 2 + 4)


@pytest.mark.parametrize("distance", [0, None])
def test_zero_or_null_camera_distance_autofits(distance):
    direction, options = ct_render._split_view({"azimuth": 270, "elevation": 5,
                                                 "distance": distance})
    assert direction == {"azimuth": 270, "elevation": 5}
    assert options["distance"] is None
    with pytest.raises(ValueError):
        ct_render._split_view({"distance": -1})


def test_assembly_component_target_uses_world_bounds_and_faces(monkeypatch):
    box = {"min": [20, 0, 0], "max": [30, 5, 6]}
    face = _face("Fcomponent", "top", (25, 2, 6), (0, 0, 1), 50)
    # k9 is the SECOND placed body but its solids are STEP ordinals 1050-1051: doc_query's
    # body_id is the position (2), never an ordinal (that was "body_id 1051 out of range").
    bodies = [{"component": "k1", "body_id": 1, "source_ordinals": list(range(1, 1050)),
               "bbox": {"min": [0, 0, 0], "max": [1, 1, 1]}},
              {"component": "k9", "body_id": 7, "source_ordinals": [1050, 1051], "bbox": box}]
    def call(method, params):
        if method == "asm_world_bodies":
            return {"bodies": bodies}
        assert method == "doc_query" and params["query"]["body_id"] == 2
        return {"matches": [face]}
    monkeypatch.setattr(ct_render.cb, "call", call)
    resolved, bounds, point = ct_render._render_target("doc-assembly", "k9", _BOX_BB)
    assert resolved["kind"] == "component" and resolved["matches"] == [face]
    assert bounds["min"] == (20, 0, 0) and bounds["max"] == (30, 5, 6)
    assert point is None


@pytest.mark.parametrize("suppressed, fragment", [(True, "is suppressed"), (None, "not a component")])
def test_assembly_component_key_without_a_body_is_refused_by_name(monkeypatch, suppressed, fragment):
    comps = [{"id": "k1", "name": "base"}]
    if suppressed:
        comps.append({"id": "k35", "name": "xl4015", "suppressed": True})
    def call(method, params):
        if method == "asm_world_bodies":
            return {"bodies": [{"component": "k1", "body_id": 1, "source_ordinals": [1],
                                "bbox": {"min": [0, 0, 0], "max": [1, 1, 1]}}]}
        assert method == "doc_tree"
        return {"tree": {"components": comps}}
    monkeypatch.setattr(ct_render.cb, "call", call)
    with pytest.raises(ValueError, match=fragment) as err:
        ct_render._render_target("doc-assembly", "k35" if suppressed else "k99", _BOX_BB)
    assert "render_part" in str(err.value)


def test_an_explicit_view_is_still_one_single_shot(monkeypatch):
    calls = _install(monkeypatch, _box(), _BOX_BB)
    render_part = _tool("render_part")
    render_part(doc_id="doc-box", view="front")
    render_part(doc_id="doc-box", view="front", target={"of": "face", "side": "top"})
    assert sum(1 for m, _p in calls if m == "doc_render_view") == 2
    # Only the named camera is measured (with the cuts it could open), not the planner's set.
    measured = [p for m, p in calls if m == "doc_view_metrics"]
    assert len(measured) == 1 and len(measured[0]["cameras"]) < 12


def test_a_concave_target_in_plain_sight_is_not_cut_open(monkeypatch):
    groove = _face("Fgroove", "front", (0, -15, 0), (0, -1, 0), 60, concavity="concave")
    calls = _install(monkeypatch, _box(groove), _BOX_BB)
    _img, caption = _tool("render_part")(
        doc_id="doc-box", view="front", target={"of": "face", "side": "front"})
    view = next(p for m, p in calls if m == "doc_render_view")["view"]
    assert not view.get("section") and not (view.get("focus") or {}).get("clip_near")
    assert "SECTION" not in caption and "opened" not in caption


@pytest.mark.parametrize("direction", [(1, 0, 0), (0, 0, 1), (-.51, .56, .66)])
def test_planner_cameras_stand_outside_the_part(direction):
    part = {"min": [-300, -40, -30], "max": [300, 40, 30]}
    points = [(x, y, z) for x in (-2, 2) for y in (18, 20) for z in (0, 6)]
    cam = sp._fit_camera(points, direction, sp.TILE_W, sp.TILE_H, .62, part)
    assert any(not lo <= p <= hi
               for p, lo, hi in zip(cam["position"], part["min"], part["max"]))
    assert cam["vertical_fov_deg"] < 30


@pytest.mark.skipif(not ct.cb.available(), reason="libchudware not staged")
class TestNamedViewsOnTheEngine:
    """A hollow 100 x 40 x 40 box: a groove outside at the back, a bore through the front wall."""
    BACK = {"dir": [-.51, .56, .66]}

    @pytest.fixture(scope="class")
    def doc(self):
        d = ct.cb.call("doc_new", {"units": "mm", "name": "hollow"})["doc_id"]
        made = _tool("add_features")(doc_id=d, ops=[
            {"type": "box", "name": "Body", "params": {"length": 100, "width": 40, "height": 40}},
            {"type": "box", "name": "Cavity", "params": {
                "length": 90, "width": 30, "height": 30, "mode": "cut"}},
            {"type": "cylinder", "name": "Groove", "params": {
                "radius": 1.6, "height": 14, "at": [-42, 20, 15], "mode": "cut"}},
            {"type": "cylinder", "name": "Bore", "params": {
                "radius": 2, "height": 8, "axis": "y", "at": [20, -18, 0], "mode": "cut"}}])
        assert json.loads(made)["ok"], made
        yield d
        ct.cb.call("doc_close", {"doc_id": d})

    def test_an_outside_groove_is_drawn_whole(self, doc):
        _img, caption = _tool("render_part")(doc_id=doc, target="Groove", view=self.BACK)
        assert "SECTION" not in caption and "2 of 2 target subshapes visible" in caption

    @pytest.mark.parametrize("target", ["Bore", "Cavity"])
    def test_a_buried_target_is_opened_by_a_named_section(self, doc, target):
        _img, caption = _tool("render_part")(doc_id=doc, target=target, view=self.BACK)
        assert "hidden from this camera so the part is opened, SECTION" in caption
        assert "Section numbers" in caption and "visible from this camera" in caption

    def test_a_groove_on_the_far_side_is_reported_hidden(self, doc):
        _img, caption = _tool("inspect_part")(
            doc_id=doc, target="Groove", view={"dir": [.5, -.6, .6]})
        assert "SECTION" not in caption
        assert "NOT visible from this camera" in caption and 'view="auto"' in caption

    def test_cutaway_true_opens_a_visible_target_and_false_never_does(self, doc):
        inspect = _tool("inspect_part")
        assert "SECTION" in inspect(doc_id=doc, target="Bore", view="front", cutaway=True)[1]
        assert "SECTION" not in inspect(doc_id=doc, target="Bore", view=self.BACK,
                                        cutaway=False)[1]


@pytest.mark.parametrize("xray", [False, True])
def test_sid_chips_clear_the_emphasized_surface_and_anchor_winning_faces(
        monkeypatch, tmp_path, xray):
    """An opaque cover must not steal the SID of the target painted in x-ray."""
    from PIL import Image
    from services.mcp import cad_common as cc

    W, H = 512, 384
    positions, triangles, triangle_faces = [], [], []
    # The cover hides both targets only in the x-ray case. The nearer target wins
    # the central patch; the larger, farther target still owns the surrounding ring.
    for fi, (extent, depth) in enumerate(((10, 2 if xray else -2), (7, 0), (3, 1))):
        offset = len(positions)
        positions.extend([[-extent, -extent, depth], [extent, -extent, depth],
                          [extent, extent, depth], [-extent, extent, depth]])
        triangles.extend([[offset, offset + 1, offset + 2],
                          [offset, offset + 2, offset + 3]])
        triangle_faces.extend([fi, fi])
    mesh = {"pos": np.asarray(positions, dtype=float),
            "idx": np.asarray(triangles, dtype=np.int32),
            "tri_face": np.asarray(triangle_faces, dtype=np.int32),
            "faces": [{}, {}, {}], "edges": []}
    matches = [{"sid": sid} for sid in ("Fcover", "Fouter", "Finner")]
    topo = {"face": matches, "face_sid": {m["sid"]: i + 1 for i, m in enumerate(matches)},
            "edge_sid": {}}
    monkeypatch.setattr(cc, "_doc_mesh", lambda _doc: mesh)
    monkeypatch.setattr(cc, "_doc_topo_maps", lambda _doc: topo)
    monkeypatch.setattr(cc, "_mesh_topo_index", lambda _mesh: ({1: 0, 2: 1, 3: 2}, {}))
    monkeypatch.setattr(cc, "_resolve_highlight_specs", lambda *_args: [])
    monkeypatch.setattr(cc, "_handoff_doc_name", lambda _doc: "Tag coverage")
    frame = cc._mesh_render_frame(mesh, (0, 0, 1), W, H)
    target_mesh = dict(mesh, idx=mesh["idx"][2:], tri_face=mesh["tri_face"][2:])
    _, winning_faces, _ = cc._mesh_depth_buffer(target_mesh, frame)
    target_mask = winning_faces >= 0
    rectangles = {}
    place = cc._place_label

    def record_chip(draw, font, anchor, text, *args, **kwargs):
        rect = place(draw, font, anchor, text, *args, **kwargs)
        if rect is not None and text in topo["face_sid"]:
            rectangles[text] = rect
        return rect

    monkeypatch.setattr(cc, "_place_label", record_chip)
    source = tmp_path / "source.png"
    Image.new("RGB", (W, H), (180, 190, 200)).save(source)
    rendered, info = cc._annotate_render(
        str(source), "tag-doc", (0, 0, 1), frame=frame, out_png=str(tmp_path / "tags.png"),
        callouts=False, edges=False, scale=False,
        emphasis={"matches": matches[1:], "xray": xray, "draw_label": False},
        face_tags={"max": 3, "priority": {2: 0, 3: 0}, "min_px": 8})
    assert info["available"], info["note"]
    by_sid = {tag["sid"]: tag for tag in info["tags"]}
    assert {"Fouter", "Finner"} <= by_sid.keys()
    for sid, rect in rectangles.items():
        x0, y0, x1, y1 = rect
        assert 0 <= x0 <= x1 < W and 0 <= y0 <= y1 < H
        # PIL draws rectangle endpoints inclusively, including its outline.
        assert not target_mask[y0:y1 + 1, x0:x1 + 1].any(), (sid, rect)
    with Image.open(rendered) as image:
        for sid, fi in (("Fouter", 1), ("Finner", 2)):
            tag = by_sid[sid]
            ax, ay = tag["anchor"]
            assert winning_faces[ay, ax] == fi
            assert tag["role"] == "target"
            x0, y0, _x1, _y1 = rectangles[sid]
            assert image.getpixel((x0, y0)) == cc._EMPHASIS_GLOW


def test_face_labels_preserve_holes_and_repeat_on_a_crowded_plate(monkeypatch):
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    W, H = 420, 280
    winners = np.full((H, W), -1, dtype=np.int32)
    winners[48:232, 50:370] = 0
    y, x = np.ogrid[:H, :W]
    for i, cx in enumerate(range(90, 340, 40), 1):
        winners[(x - cx)**2 + (y - 140)**2 < 12**2] = i
    faces = [{"sid": f"F{i:06d}"} for i in range(8)]
    rects = []
    place = cc._place_label

    def capture(*args, **kwargs):
        rect = place(*args, **kwargs)
        if rect:
            rects.append(rect)
        return rect

    monkeypatch.setattr(cc, "_place_label", capture)

    def render():
        image = Image.new("RGB", (W, H))
        tags = cc._draw_face_tags(
            ImageDraw.Draw(image), cc._annot_font(13), winners, {"faces": faces},
            {i+1: i for i in range(8)}, {"face": faces},
            {"max": 8, "priority": {2: 0}}, W, H, [])
        return image.tobytes(), tags

    first = render()
    assert len(first[1]) >= 6
    assert first[1][0]["sid"] == "F000001"
    for x0, y0, x1, y1 in rects:
        patch = winners[y0:y1+1, x0:x1+1]
        assert np.all(patch == patch[0, 0]) and patch[0, 0] <= 0
    assert render() == first


def test_sid_chip_keepout_includes_its_bottom_and_right_outline_pixels():
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    W, H = 400, 300
    font = cc._annot_font(12)
    draw = ImageDraw.Draw(Image.new("RGB", (W, H)))
    first = cc._place_label(draw, font, (180, 150), "Fedge", cc._EMPHASIS_GLOW,
                            W, H, [])
    x0, y0, x1, y1 = first
    forbidden = np.zeros((H, W), dtype=bool)
    forbidden[y1, x0:x1 + 1] = True
    forbidden[y0:y1 + 1, x1] = True
    placed = cc._place_label(draw, font, (180, 150), "Fedge", cc._EMPHASIS_GLOW,
                             W, H, [], forbidden=forbidden)
    assert placed is not None
    x0, y0, x1, y1 = placed
    assert not forbidden[y0:y1 + 1, x0:x1 + 1].any()


def test_labels_sit_off_the_model_on_a_leader_or_are_omitted():
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    W, H = 512, 400
    # A part filling the frame but for a 40 px margin on the right, as in a tight iso shot.
    src = np.full((H, W, 3), 245, dtype=np.uint8)
    src[30:370, 20:470] = (60, 80, 120)
    keepout = cc._label_keepout(src)
    assert keepout[200, 250] and keepout[30 - cc._LABEL_CLEARANCE_PX, 250]
    assert not keepout[5, 5]
    image = Image.fromarray(src)
    taken = []
    for name in ("f22 RibPattern", "f2 CenterBody", "f9 ArmPattern"):
        rect = cc._place_label(ImageDraw.Draw(image), cc._annot_font(13), (250, 200), name,
                               cc._CALLOUT_RGB, W, H, taken, forbidden=keepout)
        assert rect is not None, name
        x0, y0, x1, y1 = rect
        assert not keepout[y0:y1 + 1, x0:x1 + 1].any(), (name, rect)
    # No clear background left: the label is dropped, never painted over the part.
    full = np.ones((H, W), dtype=bool)
    before = image.tobytes()
    assert cc._place_label(ImageDraw.Draw(image), cc._annot_font(13), (250, 200), "f3 Bore",
                           cc._CALLOUT_RGB, W, H, taken, forbidden=full) is None
    assert image.tobytes() == before


def test_sid_chips_that_cannot_fit_inside_the_tile_are_omitted():
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    image = Image.new("RGB", (32, 24), (255, 255, 255))
    before = image.tobytes()
    taken = []
    placed = cc._place_label(ImageDraw.Draw(image), cc._annot_font(12), (16, 12),
                             "F123456789", cc._EMPHASIS_GLOW, 32, 24, taken)
    assert placed is None and taken == []
    assert image.tobytes() == before


def test_assembly_tags_reach_each_component_and_name_the_instance():
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    W, H = 480, 320
    winners = np.full((H, W), -1, dtype=np.int32)
    # One big plate (k1) with six large faces, plus two small copies (k2, k3) sharing a SID.
    for i in range(6):
        winners[60:260, 60 + i * 50:110 + i * 50] = i
    winners[120:150, 380:410] = 6
    winners[180:210, 380:410] = 7
    faces = [{"body": 1}] * 6 + [{"body": 2}, {"body": 3}]
    mesh = {"faces": faces, "body_components": {1: "k1", 2: "k2", 3: "k3"}}
    topo = {"face": [{"sid": f"P{i}"} for i in range(6)] + [{"sid": "Fcopy"}] * 2}
    tags = cc._draw_face_tags(
        ImageDraw.Draw(Image.new("RGB", (W, H))), cc._annot_font(13), winners, mesh,
        {i + 1: i for i in range(8)}, topo, {"max": 4, "min_px": 50}, W, H, [])
    by_comp = {t["component"] for t in tags}
    assert {"k2", "k3"} <= by_comp, tags
    copies = [t for t in tags if t["sid"] == "Fcopy"]
    assert sorted(t["component"] for t in copies) == ["k2", "k3"]
    for t in tags:
        assert mesh["body_components"][faces[t["topo"] - 1]["body"]] == t["component"]


def test_sid_tag_on_tile_boundary_keeps_its_face_winning_anchor():
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    W, H = 160, 120
    winners = np.full((H, W), -1, dtype=np.int32)
    winners[0, :20] = 0
    tags = cc._draw_face_tags(
        ImageDraw.Draw(Image.new("RGB", (W, H))), cc._annot_font(12), winners,
        {"faces": [{}]}, {1: 0}, {"face": [{"sid": "Frim"}]},
        {"max": 1, "min_px": 1}, W, H, [])
    assert [tag["sid"] for tag in tags] == ["Frim"]
    ax, ay = tags[0]["anchor"]
    assert winners[ay, ax] == 0


@pytest.mark.skipif(not ct.cb.available(), reason="engine library not staged")
def test_native_and_feature_pointers_share_clearance_on_a_drilled_plate(monkeypatch, tmp_path):
    from PIL import Image, ImageDraw
    from services.mcp import cad_common as cc

    cb = ct.cb
    d = cb.call("doc_new", {"name": "DrilledPlate", "resume_if_open": False})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": d, "ops": [
            cb.feat("box", "Plate", {"length": cb.dim(60), "width": cb.dim(40),
                                     "height": cb.dim(10)}),
            cb.feat("hole", "Bore", {"style": "simple", "end": "through_all",
                                     "diameter": cb.dim(12)},
                    {"face": {"of": "face", "side": "top"}})]})
        direction = (1, 1, .8)
        # The copilot reserves the axes only: no view name or direction words on the picture.
        _, clean, _ = cc._render_view_png(d, direction, str(tmp_path / "clean.png"))
        assert clean["annotation_leaders"] == []
        assert len(clean["annotation_rects"]) == 1
        # Standalone clients still get direction pointers by default. Overlay
        # placement must respect those bounds when a caller supplies them.
        png = str(tmp_path / "plate.png")
        native = cb.call("doc_render_view", {"doc_id": d, "out_path": png,
                                              "view": {"dir": list(direction)}})
        frame = cc._frame_from_rpc(native)
        for key in ("annotation_rects", "annotation_leaders"):
            frame[key] = native["frame"][key]
        _, faces, _ = cc._mesh_depth_buffer(cc._doc_mesh(d), frame)
        rects = list(frame["annotation_rects"])
        leaders = list(frame["annotation_leaders"])
        assert len(leaders) == 3
        # The centroid of the top face lies inside the hole.
        top = cc._doc_topo_maps(d)["face"]
        x, y = leaders[0][:2]
        assert faces[y, x] >= 0 and top[faces[y, x]]["side"] == "top"

        route = cc._label_route

        def record(anchor, *args):
            result = route(anchor, *args)
            if result:
                rect, end = result
                rects.append(rect)
                leaders.append((*anchor, *end))
            return result

        monkeypatch.setattr(cc, "_label_route", record)
        _, info = cc._annotate_render(png, d, direction, frame=frame,
                                      out_png=str(tmp_path / "annotated.png"))
        assert info["available"] and "f1 Plate" in info["callouts"], info
        ink = Image.new("L", (frame["W"], frame["H"]))
        for line in leaders:
            stroke = Image.new("L", ink.size)
            ImageDraw.Draw(stroke).line(line, fill=255, width=3)
            assert not (np.asarray(ink) & np.asarray(stroke)).any()
            ink.paste(stroke, mask=stroke)
        for x0, y0, x1, y1 in rects:
            assert (faces[y0:y1+1, x0:x1+1] < 0).all()
            assert not np.asarray(ink)[y0:y1+1, x0:x1+1].any()
            ImageDraw.Draw(ink).rectangle((x0, y0, x1, y1), fill=255)
    finally:
        cb.call("doc_close", {"doc_id": d})


def test_distant_labels_cannot_route_through_text_or_an_earlier_line():
    from services.mcp import cad_common as cc

    # The only space for text is beyond an existing annotation. The former
    # whole-frame fallback checked just the destination rectangle.
    forbidden = np.ones((240, 512), dtype=bool)
    forbidden[90:150, 410:490] = False
    for lines, rects in (([], [(200, 70, 260, 170)]), ([(230, 30, 230, 210)], [])):
        blocked = cc._blocked_pixels(cc._occupied_pixels(512, 240, lines), rects)
        assert cc._label_route((100, 120), 60, 18, forbidden, blocked, None) is None
    forbidden[10:50, 400:500] = False
    route = cc._label_route((100, 120), 60, 18, forbidden,
                            cc._blocked_pixels(cc._occupied_pixels(512, 240),
                                               [(200, 100, 260, 140)]), None)
    assert route and route[0][1] < 50


def test_short_detour_spares_a_small_neighbouring_face():
    from services.mcp import cad_common as cc

    faces = np.zeros((240, 320), dtype=np.int32)
    faces[:40] = -1
    faces[68:86, 150:170] = 1
    mask = cc._label_keepout(FI=faces)
    _, (x, y) = cc._label_route((160, 120), 52, 18, mask, np.zeros_like(mask), faces)
    assert y < 40
    for row in range(68, 86):
        assert faces[row, round(160 + (x - 160) * (row - 120) / (y - 120))] == 0


def test_strip_keeps_text_axes_and_scale_off_the_picture():
    from PIL import Image
    from services.mcp import cad_common as cc

    im = Image.new("RGB", (320, 200), (80, 120, 140))
    frame = {"r": [1, 0, 0], "u": [0, 1, 0], "scale": 5, "W": 320}
    rows = [("Bore of a part with a long name " * 3, (255, 255, 255)), ("8 x 8 x 10 mm", (200,) * 3)]
    out = cc._caption_band(im, rows, frame)
    assert out.width == im.width and out.height > im.height
    assert out.crop((0, 0, *im.size)).tobytes() == im.tobytes()


def test_rows_come_from_the_file_or_from_an_older_engines_lists(tmp_path):
    face, edge = [[0, 9, 4.5, .5, 9], [2, 1, .5, .25, 3]], [[1, 1, 12.5, .5, 0]]
    path = tmp_path / "rows"
    np.asarray(face + edge + edge, dtype="<f8").tofile(path)
    views = [{"rows": [2, 1]}, {"rows": [0, 1]}]
    sp._take_rows(views, str(path))
    path.write_bytes(b"")
    listed = [{"face_vis": face, "edge_vis": edge}, {"face_vis": [], "edge_vis": edge}]
    sp._take_rows(listed, str(path))
    for a, b in zip(views, listed):
        assert set(a) == set(b) == {"face_vis", "edge_vis"}
        for key in a:
            assert a[key].shape[1] == 5 and np.array_equal(a[key], b[key])
    assert views[0]["face_vis"].tolist() == face and len(views[1]["face_vis"]) == 0
