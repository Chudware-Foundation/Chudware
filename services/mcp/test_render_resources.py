"""Camera fitting and depth results must be independent of preview batch sizes."""
from __future__ import annotations

import numpy as np

from services.mcp import cad_common as cc
from services.mcp import shot_planner


def test_hull_extrema_match_dense_projections_across_blocks():
    rng = np.random.default_rng(171)
    points = rng.normal(size=(9341, 3))
    # A block strictly inside the first one can be skipped. The last contains
    # both a tie with the first block and a genuinely new extreme.
    points[4096:8192] *= 0.01
    points[0] = points[-1] = (18, 6, 3)
    points[-2] = (-4, 6, -12)
    dirs = np.asarray(shot_planner.icosphere_dirs(42), dtype=np.float32)
    projected = (points - points.mean(axis=0)).astype(np.float32) @ dirs.T
    expected = points[np.unique(projected.argmax(axis=0))]
    np.testing.assert_array_equal(shot_planner.hull_points(points, 42), expected)


def test_raster_bands_match_dense_reference(monkeypatch):
    # Narrow diagonal strips, both windings, an oversized offscreen triangle,
    # a degenerate edge, identical depths and a sample exactly on a corner.
    triangles = np.array([
        [[1, 2, 3], [51, 34, 3], [52, 34, 3]],
        [[1, 31, 2], [60, 2, 3], [60, 3, 3]],
        [[-20, -3, 1], [104, 12, 1], [8, 60, 1]],
        [[1, 2, 6], [1, 2, 6], [1, 2, 6]],
        [[12.5, 13.5, 4], [15, 20, 4], [19, 9, 4]],
        [[12.5, 13.5, 4], [15, 20, 4], [19, 9, 4]],
    ], dtype=float)
    H, W = 37, 63
    y, x = np.mgrid[:H, :W] + 0.5
    depth = np.full((H, W), -1e30)
    face = np.full((H, W), -1, dtype=np.int32)
    for j, (a, b, c) in enumerate(triangles):
        area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1])
        if not area:
            continue
        u = ((b[0] - x) * (c[1] - y) - (c[0] - x) * (b[1] - y)) / area
        v = ((c[0] - x) * (a[1] - y) - (a[0] - x) * (c[1] - y)) / area
        w = 1 - u - v
        z = u * a[2] + v * b[2] + w * c[2]
        win = (u >= 0) & (v >= 0) & (w >= 0) & (z > depth)
        depth[win], face[win] = z[win], j
    monkeypatch.setattr(cc, "_RASTER_BATCH_PX", 131)
    Z, FI = np.full_like(depth, -1e30), np.full_like(face, -1)
    first = np.full((H, W), np.iinfo(np.int64).max, dtype=np.int64)
    # Reverse submission order across two passes as happens with depth-clipped fans.
    for keys in (np.array([2, 3, 5]), np.array([0, 1, 4])):
        a, b, c = triangles[keys].transpose(1, 0, 2)
        cc._raster_tris(a, b, c, keys, keys, Z, FI, first, None)
    np.testing.assert_array_equal(Z, depth)
    np.testing.assert_array_equal(FI, face)
    assert FI[13, 12] == 4


def test_closed_document_releases_only_its_preview_data(monkeypatch):
    for name in ("_MESH_CACHE", "_TOPO_CACHE", "_FACE_CLOUD_CACHE"):
        monkeypatch.setattr(cc, name, {"gone": ("old", {}), "other": ("current", {})})
    cc.forget_touched_doc("gone")
    for cache in (cc._MESH_CACHE, cc._TOPO_CACHE, cc._FACE_CLOUD_CACHE):
        assert set(cache) == {"other"}


def _packet():
    """Two bodies with a face and an edge each, the second with an odd name length."""
    import struct

    def chunk(kind, payload):
        return kind + struct.pack("<Q", len(payload)) + payload

    out = [b"AICM", struct.pack("<II", 1, 6)]
    for body, name in ((3, b"ab"), (7, b"odd")):
        pos = np.arange(9, dtype="<f4") + body
        out += [chunk(b"BODY", struct.pack("<IH", body, len(name)) + name
                      + struct.pack("<3fII", 1, 1, 1, 3, 1) + pos.tobytes() + pos.tobytes()
                      + np.array([0, 1, 2], dtype="<u4").tobytes()),
                chunk(b"FACE", struct.pack("<IIIIB", 1, 1, 0, 1, 0)),
                chunk(b"EDGE", struct.pack("<IIIIBI", 1, 1, 0, 2, 0, 2) + pos[:6].tobytes())]
    return b"".join(out)


def test_mesh_joins_bodies_from_views_of_the_packet(monkeypatch):
    from services import aicm_handoff

    monkeypatch.setattr(cc, "_MESH_CACHE", {"other": ("old", {})})
    monkeypatch.setattr(cc.cb, "call", lambda *_: {"tess": {"aicm_path": "h"}, "revision": 1})

    def read(_handle):
        assert not cc._MESH_CACHE  # the previous mesh is gone before the next is read
        return _packet()

    monkeypatch.setattr(aicm_handoff, "read_handoff", read)
    mesh = cc._doc_mesh("doc")
    first, second = np.arange(9.).reshape(3, 3) + 3, np.arange(9.).reshape(3, 3) + 7
    np.testing.assert_array_equal(mesh["pos"], np.concatenate([first, second]))
    np.testing.assert_array_equal(mesh["idx"], [[0, 1, 2], [3, 4, 5]])
    assert mesh["pos"].dtype == np.float64 and mesh["idx"].dtype == np.int32
    assert mesh["tri_face"].tolist() == [0, 1] and mesh["last_body"] == 7
    assert [(f["body"], f["first_tri"]) for f in mesh["faces"]] == [(3, 0), (7, 1)]
    for edge, points in zip(mesh["edges"], (first, second)):
        np.testing.assert_array_equal(edge["pts"], points[:2])


def test_faces_are_read_again_when_only_their_owner_changed(monkeypatch):
    """Revisions with the same mesh share its handle. Suppressing a hole and showing its twin
    left the faces credited to the suppressed one."""
    for name in ("_MESH_CACHE", "_TOPO_CACHE", "_FACE_CLOUD_CACHE"):
        monkeypatch.setattr(cc, name, {})
    state = {"revision": 1, "owner": "f4"}

    def call(method, params):
        if method == "doc_activate":
            return {"tess": {"aicm_path": "same"}, "revision": state["revision"]}
        return {"matches": [{"sid": "F1", "owner_feature": state["owner"]}]}

    monkeypatch.setattr(cc.cb, "call", call)
    before, cloud = cc._doc_topo_maps("doc"), cc._face_cloud_memo("doc")
    assert cc._doc_topo_maps("doc") is before and cc._face_cloud_memo("doc") is cloud
    state.update(revision=2, owner="f6")
    assert cc._doc_topo_maps("doc")["face"][0]["owner_feature"] == "f6"
    assert cc._face_cloud_memo("doc") is not cloud


def test_coincident_faces_with_more_than_one_batch_of_edge_samples():
    # Each point is incident on 256 faces. The long edge exceeds the pair
    # budget on its own. The last point of the short edge has no owner.
    xyz = np.eye(3)
    faces = [{"body": 1, "face_id": i + 1} for i in range(256)]
    edges = [{"body": 1, "edge_id": 1, "pts": np.tile(xyz[:2], (513, 1))},
             {"body": 1, "edge_id": 2, "pts": [xyz[0], [4, 4, 4]]}]
    mesh = {"pos": xyz, "idx": np.tile([0, 1, 2], (256, 1)), "tri_face": np.arange(256),
            "faces": faces, "edges": edges}
    assert shot_planner._edge_faces("doc", mesh, mesh=mesh) == [list(range(256)), []]


def test_face_attribution_agrees_for_packed_and_rpc_points():
    wall = [(0., 0., 0.), (5., 0., 0.), (5., 5., 0.), (0., 5., 0.)]
    outside = [(0., 0., 0.), (1., 1., 0.), (5.11, 5., 0.)]
    matches = [{"surf": "cylinder"}, {"surf": "plane"}, {"surf": "plane", "area_or_len": 7.}]
    for points in ([wall, wall, outside], list(map(np.asarray, [wall, wall, outside]))):
        assert cc._cut_axis_survivors(matches, points, (0., 0., 1.)) == ({0, 1}, 7.)


def test_depth_pair_uses_linear_camera_depth_excluding_background():
    from PIL import Image

    # Same 0, 2, 4 mm relief in world coordinates and reciprocal eye depth.
    for mode in ("gray", "color"):
        palette = cc._depth_palette(mode)
        assert np.all(np.diff(palette[::8] @ [0.2126, 0.7152, 0.0722]) < 0)
        for projection, z in (("ortho", [3, 1, -1]), ("perspective", [1/4, 1/6, 1/8])):
            shaded = Image.new("RGB", (512, 1))
            faces = np.full((1, 512), -1, dtype=int)
            faces[0, :3] = [0, 1, 2]
            buffer = np.full(faces.shape, -1e30)
            buffer[0, :3] = z
            pair, caption = cc._depth_pair(shaded, buffer, faces, {"projection": projection}, mode)
            assert "span 4 mm" in caption
            np.testing.assert_array_equal(np.asarray(pair)[0, 512:515], palette[[0, 128, 255]])
            assert pair.getpixel((515, 0)) == (0, 0, 0)


def test_component_palette_preserves_body_ownership_occlusion_and_light():
    mesh = {"body_components": {4: "k7", 3: "k7", 9: "k8", 10: "k12"},
            "faces": [{"body": b} for b in (4, 3, 9, 10)]}
    img = np.full((1, 5, 3), 152.0)
    img[0, 3] /= 2
    legend = cc._color_components(img, np.array([[0, 1, 2, 1, -1]]), mesh)
    assert "k7" in legend and "k8" in legend and "k12" not in legend
    np.testing.assert_array_equal(img[0, 0], img[0, 1])
    np.testing.assert_array_equal(img[0, 1], 2 * img[0, 3])
    assert np.all(img[0, 2] != img[0, 1])
    assert np.all(img[0, 4] == 152)


def test_solid_palette_keeps_hidden_ids_in_order_and_rejects_partial_assembly():
    import pytest

    mesh = {"solid_body_ids": {3, 1, 2}, "faces": [{"body": b} for b in (3, 2, 1)]}
    img = np.full((1, 2, 3), 152.0)
    hits = np.array([[1, 0]])
    legend = cc._color_components(img, hits, mesh)
    assert "body_id=1" not in legend and "amber = body_id=2" in legend
    np.testing.assert_array_equal(img[0, 0], cc._COMPONENT_PALETTE[1][1])
    mesh["body_components"] = {3: "k1"}
    with pytest.raises(ValueError, match="ownership"):
        cc._color_components(img, hits, mesh)


def test_component_key_lifts_dark_finishes_and_prioritizes_reused_hues():
    # Two faces of k1 are visible. The small face represents the inside of a bore.
    mesh = {"body_components": {i: f"k{i}" for i in range(1, 14)},
            "faces": [{"body": b} for b in (*range(1, 14), 1)]}
    faces = np.repeat(np.arange(13)[None, :], 14, axis=1).repeat(16, axis=0)
    faces[3:10, 3:10] = 13
    img = np.full((*faces.shape, 3), 152.0)
    img[faces == 12] = 8
    img[0, 0] = 76
    masks = []
    legend = cc._color_components(img, faces, mesh, masks)
    assert "slate = k1," in legend and "slate = k13" in legend and "repeat" in legend
    np.testing.assert_array_equal(img[0, -1], img[1, 0])
    np.testing.assert_array_equal(img[0, 0] * 2, img[1, 0])
    assert {key for key, _ in masks[:2]} == {"k1", "k13"}
    np.testing.assert_array_equal(dict(masks)["k1"], faces == 0)


def test_component_pointer_avoids_hole_corners_and_retries_near_an_exit():
    from PIL import Image, ImageDraw

    mask = np.zeros((80, 140), dtype=bool)
    mask[30:55, 20:110] = True
    mask[42, 67] = False  # corner of the original dot, clear along its row and column
    faces = np.where(mask, 0, -1)
    occupied = cc._occupied_pixels(140, 80)
    anchors = list(cc._component_anchors(mask, occupied, faces, []))
    assert anchors
    for x, y in anchors:
        assert mask[y - 3:y + 4, x - 3:x + 4].all()
    # Only the far right has open space. A failed attempt must leave no ink.
    forbidden = np.ones_like(mask)
    forbidden[:, 112:] = False
    draw = ImageDraw.Draw(Image.new("RGB", (140, 80)))
    taken = []
    for i, anchor in enumerate(anchors):
        rect = cc._place_label(draw, cc._annot_font(13), anchor, "k1", cc._CALLOUT_RGB,
                               140, 80, taken, forbidden=forbidden, faces=faces,
                               occupied=occupied, max_leader_px=32)
        if rect:
            assert i > 0 and rect[0] >= 112
            break
        assert not taken and occupied.getbbox() is None
    assert len(taken) == 1


def test_component_tags_cover_reused_hues_and_count_only_visible_instances(tmp_path, monkeypatch):
    from PIL import Image

    # The thirteenth instance reuses the first hue. A four-pixel strip has
    # enough area for consideration but cannot hold a dot. The last is hidden.
    faces = np.full((300, 480), -1, dtype=np.int32)
    for i in range(13):
        x, y = 30 + i % 5 * 92, 35 + i // 5 * 96
        faces[y:y + 24, x:x + 32] = i
    faces[225:265, 320:324] = 13
    mesh = {"body_components": {i: f"k{i}" for i in range(1, 16)},
            "faces": [{"body": i} for i in range(1, 16)]}
    monkeypatch.setattr(cc, "_doc_mesh", lambda doc: mesh)
    monkeypatch.setattr(cc, "_drawn_buffers", lambda *a: (None, faces))
    monkeypatch.setattr(cc, "_handoff_doc_name", lambda doc: "Instances")
    source = str(tmp_path / "source.png")
    Image.new("RGB", (480, 300), "white").save(source)
    _, info = cc._annotate_render(
        source, "doc", (0, 0, 1), frame={"W": 480, "H": 300}, edges=False, scale=False,
        component_colors=True, part_bbox={"size": [1, 2, 3]}, out_png=str(tmp_path / "tags.png"))
    assert info["available"], info
    tags = info["component_tags"]
    assert {t["id"] for t in tags} == {f"k{i}" for i in range(1, 14)}
    for tag in tags:
        x, y = tag["anchor"]
        assert np.all(faces[y - 3:y + 4, x - 3:x + 4] == int(tag["id"][1:]) - 1)
    caption = cc._render_annotation_caption("top", info)
    assert "13 of 14 visible instances" in caption and "k15" not in caption
    assert "No tag for k14." in caption
    assert info["untagged"] == ["k14"]
