"""Persisted simulation/mate boundaries must be visible in the requested render grid."""
from __future__ import annotations

import uuid

import pytest

from services.mcp import cad_common as cc
from services.mcp import cad_render_tools as render
from services.mcp import shot_planner as sp


class _Tools:
    def __init__(self):
        self.tools = {}

    def tool(self):
        def register(fn):
            self.tools[fn.__name__] = fn
            return fn
        return register


@pytest.fixture
def block(tmp_path, monkeypatch):
    import services.paths as paths
    monkeypatch.setattr(paths, "CACHE", tmp_path / "cache")
    if not cc.cb.available():
        pytest.skip("engine library unavailable")
    doc = cc.cb.call("doc_new", {"name": f"RenderBC_{uuid.uuid4().hex}",
                                  "resume_if_open": False})["doc_id"]
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cc.cb.feat("box", "Block", {"length": cc.cb.dim(80), "width": cc.cb.dim(40),
                                      "height": cc.cb.dim(20)})]})
    faces = cc.cb.call("doc_query", {"doc_id": doc, "query": {"of": "face"}})["matches"]
    try:
        yield doc, faces
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})


@pytest.mark.parametrize("target", [
    '{"point":[30,0,10],"radius":12}',
    '[30,0,10]',
])
def test_render_views_accepts_json_encoded_point(block, target):
    doc, _faces = block
    tools = _Tools()
    render.register_cad_render_tools(tools)
    image, caption = tools.tools["render_views"](
        doc_id=doc, target=target, views=["front"], annotate=False)
    assert image.path and "point" in caption


def test_structured_target_normalization_preserves_selector_strings():
    assert render._normalize_target('{"of":"face","side":"top"}') == {"of": "face", "side": "top"}
    assert render._normalize_target('["f1","f2"]') == ["f1", "f2"]
    assert render._normalize_target('"f1"') == '"f1"'
    assert render._normalize_target("top") == "top"


def test_render_views_frames_world_point_without_drawing_on_it(block, monkeypatch):
    import numpy as np
    from PIL import Image

    doc, _faces = block
    point = [30, 0, 10]
    rendered = []
    original = render._render_view_png

    def observe(*args, **kwargs):
        result = original(*args, **kwargs)
        with Image.open(result[0]) as im:
            rendered.append((*result, np.asarray(im.convert("RGB")).copy()))
        return result

    monkeypatch.setattr(render, "_render_view_png", observe)
    tools = _Tools()
    render.register_cad_render_tools(tools)
    _image, caption = tools.tools["render_views"](
        doc_id=doc, target={"point": point, "radius": 12},
        views=["front", "top"], annotate=False)
    assert len(rendered) == 2
    assert "only sets the framing" in caption
    for tile, frame, _result, plain in rendered:
        with Image.open(tile) as im:
            pixels = np.asarray(im.convert("RGB"))
        height, width = pixels.shape[:2]
        projected = cc._screen_xyz([point], frame)[0]
        assert abs(projected[0] - width / 2) < 1
        assert abs(projected[1] - height / 2) < 1
        # The point is what the caller asked to see: no marker is drawn on the image.
        assert np.array_equal(pixels, plain)


@pytest.mark.parametrize("targeted", [False, True])
@pytest.mark.parametrize("stored_as", ["query", "sid", "gui"])
def test_persisted_fixed_and_loaded_faces_are_covered(block, monkeypatch, targeted, stored_as):
    doc, faces = block
    fixed = next(f for f in faces if f["side"] == "left")
    loaded = next(f for f in faces if f["side"] == "right")
    top = next(f for f in faces if f["side"] == "top")
    if stored_as == "query":
        fixtures, loads = ["left"], [{"face": "right", "force": [0, 0, -200]}]
    elif stored_as == "sid":
        fixtures, loads = [fixed["sid"]], [{"face": loaded["sid"], "force": [0, 0, -200]}]
    else:
        fixtures, loads = [fixed], [{"faces": [loaded], "type": "force", "vec": [0, 0, -200]}]
    cc.cb.call("sim_study_add", {"doc_id": doc, "study": {
        "type": "static", "name": "Cantilever setup", "fixtures": fixtures, "loads": loads}})
    observed = {}
    original = sp.plan_shots

    def plan(*args, **kwargs):
        observed["roles"] = kwargs["roles"]
        observed["plan"] = original(*args, **kwargs, mode="hand")
        return observed["plan"]

    monkeypatch.setattr(sp, "plan_shots", plan)
    tools = _Tools()
    render.register_cad_render_tools(tools)
    tools.tools["render_part"](doc_id=doc, view="grid", target=top["sid"] if targeted else None)
    bc = {faces.index(fixed), faces.index(loaded)}
    assert set(observed["roles"]["bc"]) == bc
    planned = observed["plan"]
    assert planned["coverage"]["bc"] > 0
    # Each BC must actually occupy legible pixels in at least one selected tile,
    # not merely appear in the roles passed to the ranking function.
    for ordinal in bc:
        fi = next(i for i, f in enumerate(planned["metrics"]["faces"])
                  if f["ordinal"] == ordinal)
        assert any(any(int(row[0]) == fi and row[1] > 4 and row[3] > .15
                       for row in planned["metrics"]["views"][view["metrics_index"]]["face_vis"])
                   for view in planned["views"])
    if targeted:
        assert observed["roles"]["target"] == [faces.index(top)]
        assert set(observed["roles"]["context"]) == {
            i for i, face in enumerate(faces) if face["side"] not in ("top", "bottom")}


def test_stale_study_selector_never_becomes_all_faces(block):
    doc, faces = block
    stale = dict(faces[0], sid="F000000")
    cc.cb.call("sim_study_add", {"doc_id": doc, "study": {
        "type": "static", "name": "Stale pick", "fixtures": [stale], "loads": []}})
    assert render._planning_roles(doc)["bc"] == []


def test_gui_selector_without_sid_joins_exact_geometry(block):
    doc, faces = block
    fixed = dict(faces[0])
    fixed.pop("sid", None)
    cc.cb.call("sim_study_add", {"doc_id": doc, "study": {
        "type": "static", "name": "Legacy GUI pick", "fixtures": [fixed], "loads": []}})
    assert render._planning_roles(doc)["bc"] == [0]


def test_mate_selector_joins_transformed_world_geometry_not_local_sid():
    local = {"kind": "face", "sid": "Flocal", "surf": "plane",
             "centroid": [2, 0, 0], "area_or_len": 20, "normal": [1, 0, 0]}
    world = dict(local, sid="Fworld", centroid=[10, 2, 0], normal=[0, 1, 0])
    other = dict(world, sid="Fother", normal=[0, -1, 0])
    component = {"transform": [0, -1, 0, 10, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}
    topo = {"face": [other, world], "edge": []}
    ref = {"component": "k1", "selector": local}
    assert render._mate_face_matches(ref, {"k1": component}, topo) == [world]
    assert render._mate_face_matches(ref, {"k1": dict(component, suppressed=True)}, topo) == []
    assert render._mate_face_matches(ref, {"k1": component},
                                     {"face": [world, dict(world)], "edge": []}) == []


def test_contact_mate_faces_join_the_rendered_assembly(block, tmp_path):
    doc, faces = block
    source = tmp_path / "Beam.step+"
    cc.cb.call("doc_save", {"doc_id": doc, "path": str(source)})
    assembly = cc.cb.call("doc_new", {"kind": "assembly",
                                       "name": f"MateBC_{uuid.uuid4().hex}",
                                       "resume_if_open": False})["doc_id"]
    try:
        cc.cb.call("doc_apply_ops", {"doc_id": assembly, "ops": [
            {"op": "asm_insert_component", "source": {"path": str(source)}, "name": "First"},
            {"op": "asm_insert_component", "source": {"path": str(source)}, "name": "Second",
             "transform": [1, 0, 0, 80, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}]})
        components = cc.cb.call("doc_tree", {"doc_id": assembly})["tree"]["components"]
        right = next(f for f in faces if f["side"] == "right")
        left = next(f for f in faces if f["side"] == "left")
        cc.cb.call("doc_apply_ops", {"doc_id": assembly, "ops": [
            {"op": "asm_add_mate", "mate": {"type": "coincident", "align": "anti",
             "refs": [{"component": components[0]["id"], "selector": right},
                      {"component": components[1]["id"], "selector": left}]}}]})
        joined = cc.cb.call("doc_query", {"doc_id": assembly,
                                          "query": {"of": "face"}})["matches"]
        expected = {i for i, f in enumerate(joined)
                    if f["surf"] == "plane"
                    and abs(f["centroid"][0] - right["centroid"][0]) < 1e-4
                    and abs(f["area_or_len"] - right["area_or_len"]) < 1e-4}
        assert len(expected) == 2
        target = next(f for f in joined if f["side"] == "top")
        roles = render._planning_roles(assembly, [target])
        assert set(roles["bc"]) == expected
        assert roles["target"] == [joined.index(target)]
    finally:
        cc.cb.call("doc_close", {"doc_id": assembly})


@pytest.mark.parametrize("xray", [False, True])
@pytest.mark.parametrize("invariant", ["hidden", "anchor", "unique"])
def test_bc_sid_tags_are_unique_and_anchor_only_their_winning_pixels(
        monkeypatch, tmp_path, xray, invariant):
    import numpy as np
    from PIL import Image

    positions, triangles, triangle_faces = [], [], []
    # The outer BC owns a ring around the nearer target, while the hidden BC
    # has no winning pixels. X-ray must use target winners, not the cover.
    for fi, (extent, depth) in enumerate(
            ((10, 2 if xray else -2), (7, 0), (3, 1), (2, -1))):
        offset = len(positions)
        positions.extend([[-extent, -extent, depth], [extent, -extent, depth],
                          [extent, extent, depth], [-extent, extent, depth]])
        triangles.extend([[offset, offset + 1, offset + 2],
                          [offset, offset + 2, offset + 3]])
        triangle_faces.extend([fi, fi])
    mesh = {"pos": np.asarray(positions, dtype=float),
            "idx": np.asarray(triangles, dtype=np.int32),
            "tri_face": np.asarray(triangle_faces, dtype=np.int32),
            "faces": [{}, {}, {}, {}], "edges": []}
    matches = [{"sid": sid, "centroid": [0, 0, 0]}
               for sid in ("Fcover", "Fouter", "Finner", "Fhidden")]
    topo = {"face": matches, "face_sid": {m["sid"]: i + 1 for i, m in enumerate(matches)},
            "edge_sid": {}}
    specs = [{"label": m["sid"], "matches": [m], "colour": (200, 60, 240),
              "colour_name": "purple", "kind": "face"}
             for m in (matches[1], matches[3])]
    monkeypatch.setattr(cc, "_doc_mesh", lambda _doc: mesh)
    monkeypatch.setattr(cc, "_doc_topo_maps", lambda _doc: topo)
    monkeypatch.setattr(cc, "_mesh_topo_index",
                        lambda _mesh: ({i + 1: i for i in range(4)}, {}))
    monkeypatch.setattr(cc, "_resolve_highlight_specs", lambda *_args: specs)
    monkeypatch.setattr(cc, "_handoff_doc_name", lambda _doc: "BC tag visibility")
    W, H = 512, 384
    frame = cc._mesh_render_frame(mesh, (0, 0, 1), W, H)
    _, winners, _ = cc._mesh_depth_buffer(mesh, frame)
    if xray:
        target_mesh = dict(mesh, idx=mesh["idx"][2:6], tri_face=mesh["tri_face"][2:6])
        _, target_winners, _ = cc._mesh_depth_buffer(target_mesh, frame)
        winners[target_winners >= 0] = target_winners[target_winners >= 0]
    placed = []
    place = cc._place_label

    def record(draw, font, anchor, text, *args, **kwargs):
        rect = place(draw, font, anchor, text, *args, **kwargs)
        sid = text.removeprefix("* ")
        if rect is not None and sid in topo["face_sid"]:
            placed.append((sid, text, anchor))
        return rect

    monkeypatch.setattr(cc, "_place_label", record)
    source = tmp_path / "bc_source.png"
    Image.new("RGB", (W, H), (180, 190, 200)).save(source)
    _, info = cc._annotate_render(
        str(source), "bc-tags", (0, 0, 1), frame=frame,
        out_png=str(tmp_path / "bc_tags.png"), highlight=["Fouter", "Fhidden"],
        callouts=False, edges=False, scale=False,
        emphasis={"matches": matches[1:3], "xray": xray, "draw_label": False},
        face_tags={"max": 4, "priority": {2: 1, 3: 0, 4: 1}, "min_px": 8})
    assert info["available"], info["note"]
    assert not (winners == 3).any()
    if invariant == "hidden":
        assert all(sid != "Fhidden" for sid, _text, _anchor in placed)
    elif invariant == "anchor":
        for sid, _text, (ax, ay) in placed:
            assert winners[ay, ax] == topo["face_sid"][sid] - 1
    else:
        assert len({sid for sid, _text, _anchor in placed}) == len(placed)
        assert ("Fouter", "* Fouter") in [(sid, text) for sid, text, _anchor in placed]
        assert {tag["sid"] for tag in info["tags"]} == {
            sid for sid, _text, _anchor in placed}


@pytest.mark.parametrize("mode", ["color", "gray"])
def test_render_depth_is_opt_in_and_uses_one_pass_per_camera(block, monkeypatch, tmp_path, mode):
    from pathlib import Path
    from PIL import Image

    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc, _ = block
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    original = cc._drawn_buffers
    frames = []

    def record(mesh, frame):
        frames.append(frame)
        return original(mesh, frame)

    monkeypatch.setattr(cc, "_drawn_buffers", record)
    image, caption = run(doc_id=doc, view="top", depth=mode, save_path="pair.png")
    assert len(frames) == 1
    assert "span 0 mm" in caption
    assert (tmp_path / "pair.png").read_bytes() == Path(image.path).read_bytes()
    with Image.open(image.path) as pair:
        assert pair.width == 2 * frames[0]["W"]
        assert pair.getpixel((pair.width * 3 // 4, frames[0]["H"] // 2)) == tuple(cc._depth_palette(mode)[0])
    plain, caption = run(doc_id=doc, view="top", annotate=False)
    assert "visible mesh depth" not in caption
    with Image.open(plain.path) as im:
        assert im.width == 2 * im.height    # the 80 x 40 mm top face shapes the picture
    _, caption = run(doc_id=doc, view={"dir": [1, 1, 1], "projection": "perspective"}, depth=mode)
    assert frames[-1]["projection"] == "perspective" and "visible mesh depth" in caption


@pytest.mark.parametrize("mode", ["color", "gray"])
def test_section_depth_uses_cut_as_zero_and_excludes_cap(block, mode):
    from PIL import Image

    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc, _ = block
    # A through cut across a closed block shows only material on this ray.
    # Its z-buffer stores the far wall. Treating that as the cut would invent relief.
    image, caption = run(doc_id=doc, view="top", section="top", depth=mode, annotate=False)
    assert "perpendicular depth" in caption and "from 0 to 0 mm" in caption
    with Image.open(image.path) as pair:
        w, h = pair.width // 2, (pair.height - 36) // 2
        assert {pair.getpixel((w + w // 2 + x, h)) for x in range(8)} == {
            (204, 204, 204), (102, 102, 102)}
        assert pair.getpixel((w + 1, 1)) == (0, 0, 0)

    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cc.cb.feat("cylinder", "Pocket", {"radius": cc.cb.dim(7), "height": cc.cb.dim(20),
                                            "mode": "cut"}, at=[0, 0, 6])]})
    image, caption = run(doc_id=doc, view="top", section={"plane": "top", "offset": 2},
                         depth=mode)
    assert "from 0 to 6 mm" in caption
    assert "occlusion not modeled" not in caption
    assert "shaded exterior" not in caption and "fully occluded" not in caption
    with Image.open(image.path) as pair:
        assert pair.getpixel((3 * pair.width // 4, (pair.height - 36) // 2)) == tuple(
            cc._depth_palette(mode)[-1])
    _, caption = run(doc_id=doc, section="top", depth=mode)
    assert "Auto view" in caption and "perpendicular depth" in caption


@pytest.mark.parametrize("perspective", [False, True])
def test_section_depth_is_perpendicular_even_for_tilted_plane(perspective):
    import numpy as np

    # A plane tilted in both screen axes, reversed relative to its usual sign.
    frame = dict(W=3, H=2, section={"point": [4, 3, 8], "normal": [-2/3, 1/3, 2/3]},
                 r=[1, 0, 0], u=[0, 1, 0], d=[0, 0, 1], center=[1, 2, 0],
                 scale=2, cu=0.5, cv=-1)
    hit = np.array([[False, True, False], [False, False, True]])
    z = np.zeros(hit.shape)
    if perspective:
        frame.update(projection="perspective", f=[0, 0, -1], position=[1, 2, 12],
                     focal=4, cx=1.5, cy=1)
        z[hit] = [1/12, 1/16]
        points = [[1, 3.5, 0], [5, 0, -4]]
    else:
        z[hit] = [0, -4]
        points = [[1.5, 1.25, 0], [2, 0.75, -4]]
    plane = frame["section"]
    expected = (np.asarray(plane["point"]) - points) @ plane["normal"]
    np.testing.assert_allclose(cc._section_depth(z, hit, frame), expected)


def test_depth_rejects_unsupported_or_unavailable_data(block, monkeypatch):
    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc, _ = block
    with pytest.raises(ValueError, match="color.*gray"):
        run(doc_id=doc, depth="rgb")
    monkeypatch.setattr(cc, "_HLR_TRI_BUDGET", 0)
    with pytest.raises(ValueError, match="depth unavailable.*budget"):
        run(doc_id=doc, depth="gray")


def test_render_default_matches_plain_iso_and_section_uses_one_camera(block):
    from PIL import Image, ImageChops

    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc, _ = block
    plain, _ = run(doc_id=doc)
    explicit, _ = run(doc_id=doc, view="iso", annotate=False)
    with Image.open(plain.path) as a, Image.open(explicit.path) as b:
        assert a.size == b.size == (512, 400)
        assert ImageChops.difference(a.convert("RGB"), b.convert("RGB")).getbbox() is None
    section, caption = run(doc_id=doc, section="front")
    assert "section" in caption.lower()
    with Image.open(section.path) as im:
        assert im.width > 1.5 * im.height    # a long part gets a long picture
    with pytest.raises(ValueError, match="assembly"):
        run(doc_id=doc, component_colors=True)
    with pytest.raises(ValueError, match="one view"):
        run(doc_id=doc, view="grid", depth="color")


def test_clean_views_do_not_query_unlabelled_faces_or_bake_a_title(block, monkeypatch):
    from PIL import Image

    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc, _ = block
    methods = []
    original = cc.cb.call

    def record(method, *args, **kwargs):
        methods.append(method)
        return original(method, *args, **kwargs)

    monkeypatch.setattr(cc.cb, "call", record)
    plain, caption = run(doc_id=doc)
    assert "iso" in caption.lower() and "mm" in caption
    assert "occlusion not modeled" not in caption and "doc_query" not in methods
    assert methods.count("doc_bbox") == 1
    with Image.open(plain.path) as image:
        corner = image.convert("RGB").crop((0, 0, 70, 24))
        assert len(corner.getcolors() or []) == 1
    _, depth = run(doc_id=doc, view="top", depth="gray", annotate=False)
    assert "visible mesh depth" in depth and "doc_query" not in methods
    assert "fully occluded" not in depth and "Annotated" not in depth
    _, annotated = run(doc_id=doc, view="top", annotate=True)
    assert "doc_query" in methods and "Annotated" in annotated


def test_clean_component_study_keeps_legend_without_face_roster(assembly_pair, monkeypatch):
    doc, ids, tools = assembly_pair

    def fail(*args):
        pytest.fail("A clean component legend does not need face or edge queries")

    monkeypatch.setattr(cc, "_doc_topo_maps", fail)
    _, caption = tools["render_part"](doc_id=doc, component_colors=True, annotate=False)
    assert all(" = " + cid in caption for cid in ids)
    assert "occluded" not in caption and "Annotated" not in caption


def test_fractional_dimensions_match_across_plain_annotated_and_section_views(block, monkeypatch):
    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    # The tessellated rim is slightly smaller than the analytic diameter.
    doc = cc.cb.call("doc_new", {"name": f"Disc_{uuid.uuid4().hex}"})["doc_id"]
    try:
        cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cc.cb.feat("cylinder", "Disc", {"radius": cc.cb.dim(90.25),
                                            "height": cc.cb.dim(.37525), "axis": "+z"})]})
        plates = []
        band = cc._caption_band

        def record(image, rows, *args, **kwargs):
            plates.append(rows[0][0])
            return band(image, rows, *args, **kwargs)

        monkeypatch.setattr(cc, "_caption_band", record)
        _, plain = run(doc_id=doc)
        assert "180.5x180.5x0.37525 mm" in plain
        _, annotated = run(doc_id=doc, view="top")
        _, section = run(doc_id=doc, view="top", section="top", depth="color")
        expected = "180.5 x 180.5 x 0.37525 mm"
        assert len(plates) == 2 and all(p.endswith(expected + " overall") for p in plates)
        for caption in (annotated, section):
            assert expected in caption and caption.count("180.5") == 2
            assert "occlusion not modeled" not in caption
        _, custom = run(doc_id=doc, view={"azimuth": 60, "elevation": 30}, annotate=False)
        assert "180.5x180.5x0.37525 mm" in custom
        assert "custom:" not in custom and "occlusion not modeled" not in custom
        _, grid = run(doc_id=doc, view="grid")
        assert "Part bbox " + expected in grid
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})


def test_closeup_identifies_the_body_and_keeps_fractional_extents(block, monkeypatch):
    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    doc = cc.cb.call("doc_new", {"name": f"Slide_{uuid.uuid4().hex}"})["doc_id"]
    try:
        cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cc.cb.feat("box", name, {"length": cc.cb.dim(width),
                       "width": cc.cb.dim(20), "height": cc.cb.dim(.375)},
                       at=[x, 0, 0], mode="new")
            for name, width, x in [("Base", 24, 0), ("Slider", 16.25, 40)]]})
        for bad in (True, 0, -1, 2.5, "2", 3, 2**40):
            with pytest.raises(cc.cb.CoreError, match="body_id"):
                cc.cb.call("doc_bbox", {"doc_id": doc, "body_id": bad})
        band = cc._caption_band
        raw = cc.cb.call
        methods = []
        lines = []

        def track(method, params):
            methods.append(method)
            return raw(method, params)

        def record(image, rows, *args, **kwargs):
            lines.extend(text for text, _ in rows)
            return band(image, rows, *args, **kwargs)

        monkeypatch.setattr(cc, "_caption_band", record)
        monkeypatch.setattr(cc.cb, "call", track)
        for projection in ("perspective", "ortho"):
            lines.clear()
            _, caption = run(doc_id=doc, view={"dir": [1, 1, .8], "projection": projection},
                             target={"of": "face", "body_id": 2})
            assert "Faces of body 2" in lines and "Faces of body 2" in caption
            assert "16.25 x 20 x 0.375 mm" in lines[1] and "16.25 x 20 x 0.375 mm" in caption
            assert "right +X red" not in caption and "face (face)" not in caption
            assert "red" in caption and "palette_json=" in caption
        assert "doc_face_points" not in methods
        lines.clear()
        _, flat = run(doc_id=doc, view="top", target={"of": "face", "body_id": 2, "side": "top"})
        assert "16.25 x 20 x 0 mm" in lines[1]
        assert "sampled extent 16.25 x 20 x 0 mm" in flat
        assert "doc_face_points" in methods
        _, side = run(doc_id=doc, view="top", annotate=True)
        assert "right +X red" in side
        _, clean = run(doc_id=doc, view="top", annotate=False, depth="color")
        assert "right +X red" not in clean
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})


def test_body_crop_rejects_document_bounds_from_an_older_engine(monkeypatch):
    def legacy(method, params):
        if method == "doc_bbox":
            return {"size": [500, 500, 500]}
        assert method == "doc_face_points"
        return {"points": [[0, 0, 0], [5, 0, 0], [5, 3, 0]]}

    monkeypatch.setattr(cc.cb, "call", legacy)
    target = {"query": {"of": "face", "body_id": 2}, "matches": [{"kind": "face"}]}
    bounds = render._resolved_bounds("doc", target, None)
    assert bounds["size"][2] > 0
    assert bounds["sampled"]["size"] == (5, 3, 0)


def test_component_view_identifies_visible_instances_without_recoloring_source(block, tmp_path, monkeypatch):
    import json
    from pathlib import Path
    from services.mcp.server import mcp

    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))

    def call(name, /, **args):
        return json.loads(mcp._tool_manager._tools[name].fn(**args))

    path = str(tmp_path / "block.step+")
    assert call("save_part", doc_id=block[0], path=path)["ok"]
    doc = call("new_assembly", name="pair", fresh=True)["doc_id"]
    try:
        for x in (-55, 55):
            assert call("asm_add_component", doc_id=doc, path=path, at=[x, 0, 0], fixed=True)["ok"]
        run = mcp._tool_manager._tools["render_part"].fn
        before = Path(run(doc_id=doc)[0].path).read_bytes()
        image, text = run(doc_id=doc, component_colors=True, save_path="components.png")
        assert "slate = k1" in text and "amber = k2" in text
        assert "flat faces are tinted" not in text
        assert before != Path(image.path).read_bytes() == (tmp_path / "components.png").read_bytes()
        assert Path(run(doc_id=doc)[0].path).read_bytes() == before
        # A colored grid: every tile exterior, tagged by component, with one shared key.
        _, tagged = run(doc_id=doc, view="grid", component_colors=True)
        assert tagged.count("slate = k1, amber = k2") == 1, tagged
        assert "tagged: k1, k2" in tagged and "SECTION" not in tagged, tagged
        assert "OVERLAY FAILED" not in tagged and "SIDs query_geometry" not in tagged, tagged
        plain, _ = run(doc_id=doc, view="grid", annotate=False)
        plain_bytes = Path(plain.path).read_bytes()
        colored, text = run(doc_id=doc, view="grid", component_colors=True, annotate=False)
        assert "slate = k1, amber = k2" in text and "tagged:" not in text, text
        assert Path(colored.path).read_bytes() != plain_bytes
        with pytest.raises(ValueError, match="cannot combine with target or depth.*drop target and depth"):
            run(doc_id=doc, view="grid", component_colors=True, target="k1", depth="color")
        monkeypatch.setattr(cc, "_HLR_TRI_BUDGET", 0)
        with pytest.raises(ValueError, match="component colors unavailable.*budget"):
            run(doc_id=doc, component_colors=True)
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})


def test_component_colors_on_multibody_step_use_current_query_ids(block, tmp_path, monkeypatch):
    import json
    from pathlib import Path
    from services.mcp.server import mcp

    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    cb = cc.cb
    cb.call("doc_apply_ops", {"doc_id": block[0], "ops": [
        cb.feat("transform", "Copy", {"translate": [100, 0, 0], "copy": True})]})
    path = str(tmp_path / "pair.step")
    cb.call("doc_export_step", {"doc_id": block[0], "path": path})
    tools = mcp._tool_manager._tools
    run = tools["render_part"].fn
    _, original = run(doc_id=block[0], view="top")
    assert "Labelled features in frame:" in original and "f2 Copy" in original
    annotations = []
    annotate = render._annotate_render

    def record(*args, **kwargs):
        path, info = annotate(*args, **kwargs)
        annotations.append(info)
        return path, info

    monkeypatch.setattr(render, "_annotate_render", record)
    _, colored = run(doc_id=block[0], component_colors=True, view="top")
    assert "Labelled features in frame:" not in colored and "f2 Copy" not in colored
    assert {tag["id"] for tag in annotations[-1]["component_tags"]} == {"body_id=1", "body_id=2"}
    part = json.loads(tools["import_part"].fn(path=path, resolve_features=False))["doc_id"]
    try:
        before = Path(run(doc_id=part)[0].path).read_bytes()
        _, top = run(doc_id=part, view="top")
        assert "Labelled features in frame:" not in top
        _, marked = run(doc_id=part, view="top", highlight="f1")
        assert "f1 pair" in marked
        image, text = run(doc_id=part, component_colors=True)
        assert "Labelled features in frame:" not in text
        assert "slate = body_id=1" in text and "amber = body_id=2" in text
        assert "instances" not in text and "describe_assembly" not in text
        assert Path(image.path).read_bytes() != before
        assert Path(run(doc_id=part)[0].path).read_bytes() == before
        second = json.loads(tools["query_geometry"].fn(
            doc_id=part, query={"of": "face", "body_id": 2}))
        assert len(second["matches"]) == 6
        assert min(m["centroid"][0] for m in second["matches"]) > 0
    finally:
        cb.call("doc_close", {"doc_id": part})


@pytest.fixture
def assembly_pair(block, tmp_path):
    part, _ = block
    child = str(tmp_path / "block.step+")
    cc.cb.call("doc_save", {"doc_id": part, "path": child})
    doc = cc.cb.call("doc_new", {"name": "pair_" + uuid.uuid4().hex, "kind": "assembly",
                                 "resume_if_open": False})["doc_id"]
    try:
        edits = [{"op": "asm_insert_component", "fixed": True, "source": {"path": child},
                  "transform": [1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}
                 for x in (0, 140)]
        ids = cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": edits})["id_map"]
        tools = _Tools()
        render.register_cad_render_tools(tools)
        yield doc, [ids["$0"], ids["$1"]], tools.tools
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})


@pytest.mark.parametrize("view,hide_first", [(None, False), ("front", True)])
def test_component_detail_reads_only_requested_faces(assembly_pair, monkeypatch, view, hide_first):
    doc, ids, tools = assembly_pair
    if hide_first:
        cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            {"op": "asm_edit_component", "id": ids[0], "hidden": True}]})
    queries = []
    call = cc.cb.call

    def spy(method, params):
        if method == "doc_query" and params["doc_id"] == doc:
            queries.append(params["query"])
        return call(method, params)

    monkeypatch.setattr(cc.cb, "call", spy)
    image, caption = tools["render_part"](doc_id=doc, target=ids[1], view=view)
    assert image.path and "6 subshapes" in caption and "80 x 40 x 20 mm" in caption
    assert "target subshapes visible" in caption
    assert queries == [{"of": "face", "body_id": 2}]
    assert cc._FOCUSED_TOPO.get() is None
    topo = cc._doc_topo_maps(doc)
    assert len(topo["face"]) == 12 and len(topo["edge"]) == 24
    assert queries[1:] == [{"of": "face"}, {"of": "edge"}]


def test_component_detail_requires_complete_mesh_and_no_other_roles(monkeypatch):
    mesh = {"body_components": {3: "k1", 101: "k1#1"},
            "faces": [{"body": 3, "face_id": 1}, {"body": 101, "face_id": 1}]}
    face = {"kind": "face", "component": "k1#1", "body": 2, "topo": 1, "sid": "F001122"}
    topo = cc._component_face_map(mesh, "k1#1", [face])
    assert topo["face_sid"] == {"F001122": 2}
    assert cc._component_face_map(mesh, "k1", [face]) is None
    assert cc._component_face_map(mesh, "k1#1", [dict(face, topo=2)]) is None
    assert cc._component_face_map(mesh, "k1#1", [face, face]) is None
    resolved = {"kind": "component", "label": "k1#1", "matches": [face]}
    for tree in ({"mates": [{}]}, {"studies": [{}]}):
        monkeypatch.setattr(cc.cb, "call", lambda *_: {"tree": tree})
        with render._closeup_topology("d", resolved, None):
            assert cc._FOCUSED_TOPO.get() is None


def test_touching_components_keep_their_own_faces_even_with_shared_sid(assembly_pair):
    import numpy as np

    doc, ids, _ = assembly_pair
    # The two horizontal faces at the contact have the same centroid and short SID.
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": ids[1],
         "transform": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 20, 0, 0, 0, 1]}]})
    topo = cc._doc_topo_maps(doc)
    mesh = cc._doc_mesh(doc)
    contacts = [m for m in topo["face"] if abs(m["normal"][2]) == 1
                and (m["normal"][2] > 0) == (m["component"] == ids[0])]
    assert len(contacts) == 2 and contacts[0]["sid"] == contacts[1]["sid"]
    for m in contacts:
        rows = cc.cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "face", "body_id": m["body"]}})["matches"]
        sel = next(row for row in rows if row["topo"] == m["topo"])
        index = topo["face"].index(m)
        assert render._planning_roles(doc, [sel])["target"] == [index]
        expected = cc._mesh_topo_index(mesh)[0][index + 1]
        tris = cc._target_mesh_tris(mesh, doc, [sel])
        assert tris.any() and np.all(mesh["tri_face"][tris] == expected)
        resolved = {"kind": "component", "key": m["component"], "label": m["component"],
                    "matches": rows}
        with render._closeup_topology(doc, resolved, "f1"):
            assert cc._FOCUSED_TOPO.get() is None
        with pytest.raises(RuntimeError, match="interrupt"):
            with render._closeup_topology(doc, resolved, None):
                assert cc._FOCUSED_TOPO.get() is not None
                assert np.array_equal(cc._target_mesh_tris(mesh, doc, [sel]), tris)
                raise RuntimeError("interrupt")
        assert cc._doc_topo_maps(doc) is topo


def test_assembly_caption_names_the_components_seen_and_the_one_behind(assembly_pair):
    doc, ids, tools = assembly_pair
    draw = tools["render_part"]
    _, front = draw(doc_id=doc, view="front", annotate=True)
    assert "Every component is visible." in front and "Components in frame" in front
    # Along +X the second block stands exactly in front of the first.
    _, side = draw(doc_id=doc, view="right", annotate=True)
    assert f"NOT VISIBLE from this camera: {ids[0]}" in side and "B-rep face(s)" not in side


def test_pictures_do_not_fetch_the_mates(block, assembly_pair, monkeypatch):
    """The stored mates can be megabytes, and every view asks for the names and the mesh handle."""
    doc, ids, tools = assembly_pair
    call = cc.cb.call
    top = next(f for f in block[1] if f["side"] == "top")
    call("doc_apply_ops", {"doc_id": doc, "ops": [{"op": "asm_add_mate", "mate": {
        "type": "parallel", "refs": [{"component": i, "selector": top} for i in ids]}}]})
    full = call("doc_activate", {"doc_id": doc})
    assert full["tree"]["mates"]
    short = call("doc_activate", {"doc_id": doc, "with_tree": False})
    assert {**short, "tree": full["tree"]} == full
    some = call("doc_tree", {"doc_id": doc, "keys": ["components", "unknown"]})
    assert some["tree"] == {"components": full["tree"]["components"]}
    assert some["revision"] == full["revision"]
    with_mates = []

    def spy(method, params=None, *args, **kwargs):
        reply = call(method, params, *args, **kwargs)
        if method in ("doc_activate", "doc_tree") and (reply.get("tree") or {}).get("mates"):
            with_mates.append((method, params))
        return reply

    monkeypatch.setattr(cc.cb, "call", spy)
    tools["render_views"](doc_id=doc, views=["iso", "top"])
    tools["render_part"](doc_id=doc, view="iso", annotate=True)
    assert with_mates == []


def test_hidden_components_are_absent_from_images_depth_and_planning(assembly_pair):
    from pathlib import Path

    doc, ids, tools = assembly_pair
    draw = tools["render_part"]
    before = Path(draw(doc_id=doc)[0].path).read_bytes()
    _, both = draw(doc_id=doc, component_colors=True)
    assert all(" = " + cid in both for cid in ids)
    volume = cc.cb.call("eval_mass", {"doc_id": doc})["volume_mm3"]
    faces = cc._doc_topo_maps(doc)["face"]
    omitted = {f["sid"] for f in faces if f["body"] == 1}
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": ids[0], "hidden": True}]})
    image, caption = draw(doc_id=doc)
    assert Path(image.path).read_bytes() != before
    assert "80 x 40 x 20 mm" in caption and "Hidden assembly components omitted" in caption
    _, legend = draw(doc_id=doc, component_colors=True)
    assert " = " + ids[0] not in legend and " = " + ids[1] in legend
    _, cut = draw(doc_id=doc, section="top", depth="color")
    assert "Section area omitted" in cut and "80 x 40 x 20 mm" in cut
    _, grid = draw(doc_id=doc, view="grid")
    assert "80 x 40 x 20 mm" in grid and not any(sid in grid for sid in omitted)
    for name in ("render_views", "contact_sheet"):
        _, tiles = tools[name](doc_id=doc, views=["top", "front"], annotate=False)
        assert "80 x 40 x 20 mm" in tiles
    assert len(cc._doc_mesh(doc)["faces"]) == len(cc._doc_topo_maps(doc)["face"]) == 12
    assert cc.cb.call("eval_mass", {"doc_id": doc})["volume_mm3"] == pytest.approx(volume)
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": ids[0], "hidden": False}]})
    assert Path(draw(doc_id=doc)[0].path).read_bytes() == before


def test_all_hidden_refuses_overview_but_allows_explicit_inspection(assembly_pair):
    doc, ids, tools = assembly_pair
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": cid, "hidden": True} for cid in ids]})
    for name in ("render_part", "render_views", "contact_sheet"):
        with pytest.raises(ValueError, match="All assembly components are hidden"):
            tools[name](doc_id=doc)
    with render._assembly_display(doc, ids[1]):
        assert cc._render_selection(doc)["ids"] == (2,)
        assert len(cc._doc_mesh(doc)["faces"]) == 6
    for target in (ids[0], ids[1], ids, {"of": "face", "body_id": 2}):
        _, caption = tools["render_part"](doc_id=doc, target=target, view="front")
        assert "CLOSE-UP" in caption
    assert all(c["hidden"] for c in cc.cb.call("doc_tree", {"doc_id": doc})["tree"]["components"])


def test_hidden_preview_rejects_ignored_mask_and_retains_sparse_ids(monkeypatch):
    def call(method, params):
        if method == "doc_tree":
            return {"tree": {"components": [{"id": "k3", "hidden": True}]}, "revision": 8}
        if method == "asm_world_bodies":
            return {"bodies": [{"component": "k3", "body_id": 1},
                               {"component": "k3#1", "body_id": 100001, "query_body_id": 2,
                                "bbox": {"min": [0, 0, 0], "max": [4, 5, 6]}}]}
        assert params["view"]["body_ids"] == [100001] and params["view"]["body_revision"] == 8
        return {"ok": True}

    monkeypatch.setattr(cc.cb, "call", call)
    monkeypatch.setattr(sp, "_doc_kind_word", lambda d: "assembly")
    with pytest.raises(ValueError, match="did not confirm"):
        with render._assembly_display("doc"):
            assert cc._render_selection("doc")["query_ids"] == {2}
            assert cc._render_selection("other") is None
            cc._render_rpc("doc_render_view", {"doc_id": "doc", "view": {}})
    assert cc._render_selection("doc") is None


def test_display_body_filter_fails_closed_and_can_select_hidden_geometry(assembly_pair, tmp_path):
    doc, ids, _ = assembly_pair
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": ids[0], "hidden": True}]})
    rev = cc.cb.call("doc_tree", {"doc_id": doc})["revision"]
    output = tmp_path / "visible.png"

    def preview(mask, revision=rev):
        return cc.cb.call("doc_render_view", {"doc_id": doc, "out_path": str(output),
                          "view": {"dir": [1, 1, 1], "body_ids": mask, "body_revision": revision}})

    for mask in ([], [1, 1], [1, 0], [1, 3]):
        assert not preview(mask)["ok"]
    assert preview([1], rev - 1)["code"] == "stale_revision"
    assert not output.exists()
    reply = preview([1])
    assert reply["ok"] and reply["body_ids"] == [1]
    assert reply["frame"]["center"][0] == pytest.approx(0, abs=1e-5)


def test_component_tags_land_on_visible_faces_and_skip_face_queries(assembly_pair, monkeypatch):
    import numpy as np

    doc, ids, tools = assembly_pair
    original = cc._color_components
    masks = {}
    annotations = []
    annotate = render._annotate_render

    def color(arr, faces, mesh, label_masks=None, *, visible_ids=None):
        result = original(arr, faces, mesh, label_masks, visible_ids=visible_ids)
        masks.update(label_masks or [])
        return result

    def record(*args, **kwargs):
        path, info = annotate(*args, **kwargs)
        annotations.append(info)
        return path, info

    def fail(*args):
        pytest.fail("Visible component IDs and assembly depth need no face catalogue")

    monkeypatch.setattr(cc, "_doc_topo_maps", fail)
    monkeypatch.setattr(cc, "_feature_roster", fail)
    monkeypatch.setattr(cc, "_color_components", color)
    monkeypatch.setattr(render, "_annotate_render", record)
    draw = tools["render_part"]
    _, text = draw(doc_id=doc, component_colors=True)
    assert "assembly" in text and "fully occluded" not in text
    tags = annotations[-1]["component_tags"]
    assert {t["id"] for t in tags} == set(ids)
    for tag in tags:
        x, y = tag["anchor"]
        assert np.all(masks[tag["id"]][y - 3:y + 4, x - 3:x + 4])
    draw(doc_id=doc, component_colors=True, annotate=False)
    assert not annotations[-1].get("component_tags")
    draw(doc_id=doc, section="front", depth="color")


def test_wide_section_depth_stacks_aligned_panels_and_preserves_explicit_view(block, monkeypatch):
    from PIL import Image
    import numpy as np

    doc, _ = block
    tools = _Tools()
    render.register_cad_render_tools(tools)
    run = tools.tools["render_part"]
    frames = []
    original = cc._drawn_buffers

    def record(mesh, frame):
        frames.append(frame)
        return original(mesh, frame)

    monkeypatch.setattr(cc, "_drawn_buffers", record)
    image, text = run(doc_id=doc, section="front", depth="color", annotate=False)
    frame = frames[-1]
    np.testing.assert_allclose(frame["d"], frame["section"]["normal"])
    assert "Bottom shows perpendicular depth" in text
    with Image.open(image.path) as pair:
        w, h = frame["W"], frame["H"]
        assert pair.size == (w, 2 * h + 36)
        assert w > 512 and pair.width * pair.height <= 1024 * 436
        pixels = np.array(pair)
        # The shaded section adds a one-pixel contour outside the filled cap.
        cap = (pixels[h:2 * h] != 0).any(axis=2)
        shaded = (pixels[:h] != 245).any(axis=2)
        assert cap.any() and shaded[cap].all()
        for axis in (0, 1):
            silhouette = np.flatnonzero(shaded.any(axis=axis))
            filled = np.flatnonzero(cap.any(axis=axis))
            assert np.max(np.abs(silhouette[[0, -1]] - filled[[0, -1]])) <= 1
    _, text = run(doc_id=doc, section="front", view="iso", depth="gray", annotate=False)
    assert not np.allclose(frames[-1]["d"], frame["section"]["normal"])
    assert "white to dark gray" in text


def test_plain_preview_alone_requests_supersampling(block, monkeypatch):
    doc, _ = block
    tools = _Tools()
    render.register_cad_render_tools(tools)
    views = []
    original = cc._render_rpc

    def record(method, params):
        if method == "doc_render_view":
            views.append(params["view"])
        return original(method, params)

    monkeypatch.setattr(cc, "_render_rpc", record)
    draw = tools.tools["render_part"]
    for options in ({}, {"annotate": True}, {"depth": "color", "annotate": False},
                    {"section": "front", "annotate": False}):
        draw(doc_id=doc, **options)
    assert [v.get("supersample", False) for v in views] == [True, False, False, False]


@pytest.mark.parametrize("mode, roster", [("color", True), ("gray", True), ("color", False)])
def test_adjacent_cut_bodies_keep_an_interface_in_both_panels(assembly_pair, mode, roster,
                                                             monkeypatch):
    import numpy as np
    from PIL import Image

    doc, ids, tools = assembly_pair
    # Adjacent 80 mm wide blocks have one shared boundary at the middle column.
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "asm_edit_component", "id": ids[1],
         "transform": [1, 0, 0, 80, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}]})
    if not roster:
        # Mixed solid/surface parts keep face ownership without a color roster.
        doc_mesh = cc._doc_mesh
        monkeypatch.setattr(cc, "_doc_mesh", lambda d: dict(
            doc_mesh(d), body_components={}, solid_body_ids=set()))
    image, caption = tools["render_part"](doc_id=doc, view="top", section="top",
                                          depth=mode, annotate=False)
    # No outline of the removed half is drawn across an assembly's cut faces.
    assert "from 0 to 0 mm" in caption and "Pale outlines" not in caption
    with Image.open(image.path) as pair:
        w, h = pair.width, (pair.height - 36) // 2
        rgb = np.asarray(pair)
        assert w >= 640
        row = rgb[h // 2, w // 2 - 6:w // 2 + 6]
        depth = rgb[h + h // 2, w // 2 - 6:w // 2 + 6]
        upper = np.flatnonzero((row == [27, 31, 39]).all(axis=1))
        lower = np.flatnonzero((depth == [40, 40, 40]).all(axis=1))
        assert len(upper) == 1 and abs(upper[0] - 6) <= 1
        np.testing.assert_array_equal(upper, lower)
        assert set(depth[:, 0]) == {40, 102, 204}
        assert "changes of hatching" in caption
        # Each depth hatch spans two pixels. Find the start of a stripe.
        def slope(x):
            tile = rgb[h + h // 2 - 12:h + h // 2 + 12, x - 1:x + 2, 0]
            start = np.flatnonzero((tile[:-1, 1] == 204) & (tile[1:, 1] == 102))[0] + 1
            return tile[start - 1, 2] == 102
        assert slope(w // 2 - 30) != slope(w // 2 + 30)


def test_three_way_section_changes_pitch_and_keeps_one_pattern_per_body(block, tmp_path):
    import numpy as np
    from PIL import Image

    doc, _ = block
    # Two half-width boxes sit on the block, touching each other and the base.
    cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        cc.cb.feat("box", name, {"length": cc.cb.dim(40), "width": cc.cb.dim(40),
                                 "height": cc.cb.dim(20), "mode": "new"}, at=[x, 0, 20])
        for name, x in (("Left", -20), ("Right", 20))]})
    png, frame, _ = cc._render_view_png(doc, (0, -1, 0), str(tmp_path / "junction.png"),
                                       section={"point": [0, 0, 0], "normal": [0, -1, 0]},
                                       annotate=False)
    patterns = dict(frame["section_hatches"])
    assert sorted(patterns.values()) == [0, 1, 2]
    owners = np.zeros((frame["H"], frame["W"]), dtype=np.uint32)
    z, faces, _ = cc._mesh_depth_buffer(cc._doc_mesh(doc), frame, cap_owner=owners)
    with Image.open(png) as image:
        pair, _ = cc._depth_pair(image, z, faces, frame, "gray", cap_owner=owners)
    panel = np.asarray(pair)[:frame["H"], frame["W"]:, 0]
    for body, style in patterns.items():
        hatch = panel[owners == body]
        assert (hatch == 102).mean() == pytest.approx(1 / 3 if style == 2 else 1 / 4, abs=0.01)


@pytest.mark.parametrize("ghost", [True, False])
def test_section_labels_avoid_the_removed_half_only_where_it_is_drawn(
        block, monkeypatch, tmp_path, ghost):
    doc, _ = block
    plane = {"point": [0, 0, 0], "normal": [0, -1, 0]}
    direction = (1, -1, 1)
    png, frame, _ = cc._render_view_png(doc, direction, str(tmp_path / "cut.png"),
                                       section=dict(plane, ghost=ghost), annotate=False)
    seen = []
    draw_tags = cc._draw_face_tags

    def record(*args, **kwargs):
        seen.append(args[10].copy())
        return draw_tags(*args, **kwargs)

    monkeypatch.setattr(cc, "_draw_face_tags", record)
    _, info = cc._annotate_render(png, doc, direction, frame=frame, callouts=False, edges=False,
                                  out_png=str(tmp_path / "tags.png"), face_tags={"max": 4})
    assert info["available"], info["note"]
    removed = cc._mesh_depth_buffer(cc._doc_mesh(doc), dict(
        frame, section={"point": plane["point"], "normal": [0, 1, 0]}))[1] >= 0
    assert seen[0][removed].all() == ghost


def test_relief_edges_only_on_clean_axis_aligned_overviews(block, monkeypatch):
    doc, _ = block
    tools = _Tools()
    render.register_cad_render_tools(tools)
    views = []
    original = cc._render_rpc

    def record(method, params):
        if method == "doc_render_view":
            views.append(params["view"])
        return original(method, params)

    monkeypatch.setattr(cc, "_render_rpc", record)
    for view, options in [(None, {}), ("iso", {}), ("top", {}),
                          ("front", {"annotate": False}), ("right", {"annotate": False}),
                          ("top", {"annotate": False, "depth": "color"}),
                          ("front", {"annotate": False, "section": "front"})]:
        tools.tools["render_part"](doc_id=doc, view=view, **options)
    assert [bool(v.get("relief_edges")) for v in views] == [
        False, False, False, True, True, False, False]


def test_the_pixels_of_a_render_are_those_of_the_depth_pass(tmp_path):
    import numpy as np

    doc = cc.cb.call("doc_new", {"name": "pixels", "kind": "part", "resume_if_open": False})["doc_id"]
    try:
        cc.cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cc.cb.feat("box", "Base", {"length": cc.cb.dim(40), "width": cc.cb.dim(30), "height": cc.cb.dim(10)}),
            cc.cb.feat("cylinder", "Boss", {"radius": cc.cb.dim(6), "height": cc.cb.dim(14), "at": [5, 0, 12]})]})
        mesh = cc._doc_mesh(doc)
        for i, section in enumerate((None, {"point": [0, 2, 0], "normal": [0, -1, 0]})):
            png = tmp_path / f"{i}.png"
            _, frame, _ = cc._render_view_png(doc, (1, -1, 1), str(png), annotate=False, section=section)
            shape = (frame["H"], frame["W"])
            cap, own = (np.zeros(shape, dtype=np.uint32) for _ in range(2))
            depth, face, _ = cc._mesh_depth_buffer(mesh, frame, cap_owner=own)
            drawn_depth, drawn_face = cc._drawn_buffers(mesh, frame, cap_owner=cap)
            assert drawn_face is frame["pixels"]["face"]
            assert np.array_equal(drawn_face, face) and np.array_equal(cap, own)
            assert np.allclose(drawn_depth, depth, rtol=0, atol=1e-6)
            assert (face == -2).any() == (section is not None)
            assert [p.name for p in tmp_path.glob("*.pixels")] == []
            # Pixels of another mesh or image size are not used.
            for other in ({"faces": 99}, {"face": face[1:]}):
                stale = dict(frame, pixels={**frame["pixels"], **other})
                assert np.array_equal(cc._drawn_buffers(mesh, stale)[1], face)
    finally:
        cc.cb.call("doc_close", {"doc_id": doc})
