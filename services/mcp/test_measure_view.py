"""Coverage and legibility of the measured isometric render."""
from itertools import combinations
from pathlib import Path

import numpy as np
import pytest
from mcp.server.fastmcp import FastMCP
from PIL import Image

from services.mcp import cad_common as cc, cad_render_tools, core_bridge as cb
from services.mcp import measure_view as mv


@pytest.fixture
def render():
    mcp = FastMCP("measure-test")
    cad_render_tools.register_cad_render_tools(mcp)
    return mcp._tool_manager._tools["render_part"].fn


@pytest.mark.parametrize("options", [
    {"view": "measure", "depth": "gray"},
    {"view": "measure", "annotate": False},
    {"view": "measure", "measure_page": 0},
    {"view": "iso", "measure_page": 2},
])
def test_invalid_combinations_fail_before_render(render, options):
    with pytest.raises(ValueError, match="measure"):
        render(**options)


def test_sparse_bodies_and_split_curve_use_full_kernel_length(monkeypatch):
    mesh = {"faces": [{"body": 3}, {"body": 8}],
            "edges": [{"body": 3, "edge_id": 1, "pts": [0, 0]},
                      {"body": 8, "edge_id": 1, "pts": [1, 1]}]}
    topo = [{"body": 1, "topo": 1, "area_or_len": 12},
            {"body": 1, "topo": 2, "area_or_len": 90},  # undisplayed seam
            {"body": 2, "topo": 1, "area_or_len": 31.415926}]
    runs = [[[(x, 5) for x in range(8)]],
            [[(x, 10) for x in range(4)], [(x, 30) for x in range(10)]]]
    monkeypatch.setattr(cc, "_mesh_depth_buffer", lambda *args: (np.zeros((40, 40)),))
    monkeypatch.setattr(cc, "_screen_xyz", lambda pts, frame: np.asarray(runs[pts[0]][-1]))
    monkeypatch.setattr(cc, "_visible_runs", lambda pts, *args: runs[pts[0]])
    edges = mv._wire_edges(mesh, topo, {})
    assert [mv._number(e.length) for e in edges] == ["31.416", "12"]
    assert edges[0].front == runs[1]
    topo[-1]["area_or_len"] = None
    with pytest.raises(ValueError, match="3D length"):
        mv._wire_edges(mesh, topo, {})


@pytest.mark.parametrize(("end", "angle"), [
    ((300, 200), -45), ((300, 0), 45), ((200, 200), 90), ((100, 100), 0)
])
def test_text_rotates_on_the_edge_and_stays_upright(end, angle):
    for run in ([(200, 100), end], [end, (200, 100)]):
        edge = mv._Edge(run, 10, [run], 100)
        labels, _ = mv._layout([edge], (400, 300), cc._annot_font(48), 1)
        label = labels[0]
        assert label.leader is None
        assert label.angle == pytest.approx(angle)
        l, t, r, b = label.rect
        assert (l+r, t+b) == (200+end[0], 100+end[1])


@pytest.mark.parametrize(("gap", "clean"), [(.2, True), (1.35, True), (1.351, False),
                                           (.2004, False), (0, False)])
def test_clean_tangent_gap_before_rounding(gap, clean):
    assert mv._clean_gap(gap) == clean


def test_spacing_is_coplanar_and_uses_true_distances(monkeypatch):
    def rim(x, z):
        return mv._Edge([], 2*np.pi, [], 10, row=dict(
            body=1, surf="circle", centroid=[x, 0, z], radius=1, axis=[0, 0, 1],
            area_or_len=2*np.pi))

    def line(y):
        return mv._Edge([], 20, [], 100, row=dict(body=1, surf="line"),
                        ends=(np.array([-10, y, 0]), np.array([10, y, 0])))

    monkeypatch.setattr(cc, "_screen_xyz", lambda pts, frame: np.array(pts)*5)
    dims = mv._spacing([rim(0, 0), rim(6, 0), rim(3, -1), line(1.2), line(-2.413)],
                       {"d": [0, 0, 1]})
    assert {e.spacing: e.length for e in dims} == pytest.approx(
        {"C-C": 6, "GAP": .2, "C-E": 2.413})


def test_closed_rim_uses_the_same_tangent_across_seams():
    rim = [(20, 0), (0, 10), (-20, 0), (0, -10)]
    for offset in range(4):
        run = rim[offset:] + rim[:offset+1]
        assert next(mv._placements(run)) == (0, 10, 0)


def test_text_gap_preserves_the_background():
    image = Image.new("RGB", (1440, 300), "#789abc")
    edge = mv._Edge([(100, 150), (500, 150)], 42, [], 400)
    font = cc._annot_font(52)
    labels, left = mv._layout([edge], image.size, font, 1)
    sheet = mv._draw(image, [edge], labels, font, 1, left)
    # The line is interrupted, but no filled chip covers the background.
    assert sheet.getpixel((150, 224)) != (120, 154, 188)
    half_width = labels[0].size[0] // 4
    # Sample inside both line breaks, beyond antialiasing and before the glyphs.
    for sign in (-1, 1):
        assert sheet.getpixel((300 + sign*(half_width-4), 224)) == (120, 154, 188)


def test_crowded_sheets_cover_every_edge_once_without_overlap():
    edges = [mv._Edge([(x, y), (x+10, y), (x+20, y)], i + .125, [], 20)
             for i, (x, y) in enumerate((x, y) for x in range(80, 740, 100)
                                        for y in range(60, 540, 100))]
    edges.append(mv._Edge(edges[0].wire, 42, [], 20))
    size = (840, 600)
    font = cc._annot_font(52)
    seen = []
    for page in range(1, len(edges) + 1):
        labels, left = mv._layout(edges, size, font, page)
        for label in labels:
            assert label.leader is not None
            seen.append(label.edge.length)
            l, t, r, b = label.rect
            assert 0 <= l < r < 840 and 0 <= t < b < 600
        for a, b in combinations(labels, 2):
            l, t, r, bottom = a.rect
            x, y, u, v = b.rect
            assert r < x or u < l or bottom < y or v < t
        assert left == len(edges) - len(seen)
        if not left:
            break
    assert page > 1
    assert sorted(seen) == sorted(e.length for e in edges)
    with pytest.raises(ValueError, match="ends at sheet"):
        mv._layout(edges, size, font, page + 1)


@pytest.mark.skipif(not cb.available(), reason="libchudware unavailable")
def test_measure_box_live(render, tmp_path, monkeypatch):
    doc = cb.call("doc_new", {"name": "measure-box"})["doc_id"]
    path = tmp_path / "measure.png"
    lengths = []
    draw = mv._draw

    def capture(image, edges, labels, *args):
        lengths.extend(label.text for label in labels)
        return draw(image, edges, labels, *args)

    monkeypatch.setattr(mv, "_draw", capture)
    try:
        cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("box", "Stock", {"length": cb.dim(80), "width": cb.dim(50),
                                     "height": cb.dim(30)})]})
        image, caption = render(doc_id=doc, view="measure", save_path=str(path))
        assert sorted(lengths) == ["4× 30", "4× 50", "4× 80"]
        assert "12 of 12 edges" in caption and "mm" in caption
        assert path.read_bytes() == Path(image.path).read_bytes()
        with Image.open(path) as result:
            assert result.width >= 1400 and result.height >= 1080
    finally:
        cb.call("doc_close", {"doc_id": doc})
