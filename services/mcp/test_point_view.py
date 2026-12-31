"""Cameras for a point target: a clear line of sight, or a cut when there is none."""
import numpy as np
import pytest

from services.mcp import cad_common as cc
from services.mcp.point_view import nearest_surface, plan_point_view, unblocked

_AXES = [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)]
_PREFER = (0.57735, -0.57735, 0.57735)


def _mesh(*boxes, skip=()):
    """Boxes as (lo, hi, body); skip = global face numbers left out, which opens a box."""
    pos, idx, tri_face, faces = [], [], [], []
    for lo, hi, body in boxes:
        base = len(pos)
        pos += [[(lo, hi)[(i >> k) & 1][k] for k in range(3)] for i in range(8)]
        for quad in ((1, 3, 7, 5), (0, 4, 6, 2), (2, 6, 7, 3), (0, 1, 5, 4), (4, 5, 7, 6),
                     (0, 2, 3, 1)):
            if len(faces) not in skip:
                a, b, c, d = (base + q for q in quad)
                idx += [[a, b, c], [a, c, d]]
                tri_face += [len(faces)] * 2
            faces.append({"body": body})
    return {"pos": np.asarray(pos, float), "idx": np.asarray(idx),
            "tri_face": np.asarray(tri_face), "faces": faces}


def test_nearest_surface_measures_to_the_inside_of_a_face_not_its_corners():
    dist, face, at = nearest_surface(_mesh(((0, 0, 0), (40, 40, 10), 1)), (20, 21, 13))
    assert abs(dist - 3) < 1e-9 and face == 4
    np.testing.assert_allclose(at, (20, 21, 10))
    assert nearest_surface(None, (0, 0, 0)) is None


def test_point_in_an_open_box_is_seen_through_the_opening():
    mesh = _mesh(((-10, -10, -10), (10, 10, 10), 1), skip=(4,))
    assert plan_point_view(mesh, (0, 0, 0), 5, _PREFER, _AXES) == {
        "dir": (0.0, 0.0, 1.0), "section": None}


def test_enclosed_point_is_cut_on_a_plane_through_it():
    mesh = _mesh(((-10, -10, -10), (10, 10, 10), 1), ((2, -3, -3), (6, 3, 3), 2))
    plan = plan_point_view(mesh, (1, 2, 3), 12, _PREFER, _AXES)
    assert plan["dir"] is None and plan["section"]["point"] == [1.0, 2.0, 3.0]
    # The viewer's side goes: every component of the normal agrees with the preferred camera.
    assert np.dot(plan["section"]["normal"], _PREFER) > 0


def test_unblocked_finds_the_side_a_neighbour_covers():
    mesh = _mesh(((0, 0, 0), (10, 10, 10), 1), ((20, -5, -5), (30, 15, 15), 2))
    blocked, clear = unblocked(mesh, mesh["tri_face"] < 6, [(1, 0, 0), (0, 0, 1)])
    assert blocked == 0 and clear == 1


def test_cut_edges_stop_at_the_plane_in_perspective():
    # A long edge crossing the plane: only its kept half is drawn, up to the plane itself.
    frame = {"r": [1, 0, 0], "u": [0, 1, 0], "f": [0, 0, -1], "d": [0, 0, 1], "W": 200, "H": 200,
             "projection": "perspective", "position": [0, 0, 50], "near": 1, "focal": 100, "cx": 100,
             "cy": 100, "scale": 2, "section": {"point": [0, 0, 0], "normal": [0, 0, 1]}}
    line = np.asarray([[10.0, 0, -50], [10.0, 0, 40]])
    runs = cc._visible_runs(line, frame, np.full((200, 200), -1e30), 1e-6)
    xs = [p[0] for run in runs for p in run]
    assert xs and abs(max(xs) - 120) < 1.5 and min(xs) >= 109
    assert cc._visible_runs(line + [0, 0, 60], frame, np.full((200, 200), -1e30), 1e-6) == []


def test_edges_traced_together_are_those_traced_one_by_one():
    frame = {"center": [0, 0, 0], "r": [1, 0, 0], "u": [0, 1, 0], "d": [0, 0, 1], "cu": 0, "cv": 0,
             "scale": 4.0, "W": 120, "H": 80}
    depth = np.full((80, 120), -1e30)
    depth[:, 50:70] = 5.0  # a wall in front of the middle
    # The second edge starts where the first ends; the third is a single point.
    edges = [[[-10, 0, 0], [0, 0, 0], [10, 0, 0]], [[10, 0, 0], [10, 8, 0]], [[1, 1, 9]],
             [[-10, 5, 9], [10, 5, 9]]]
    for section in (None, {"point": [8, 0, 0], "normal": [1, 0, 0]}):
        view = {**frame, "section": section}
        for hidden in (False, True):
            together = cc._visible_runs_of(edges, view, depth, 1e-6, hidden=hidden)
            assert together == [run for pts in edges
                                for run in cc._visible_runs(pts, view, depth, 1e-6, hidden=hidden)]
    assert len(cc._visible_runs_of(edges, frame, depth, 1e-6)) == 4
    assert cc._visible_runs_of([], frame, depth, 1e-6) == []


def test_thin_edges_draw_the_same_pixels_in_any_batch_size(monkeypatch):
    from PIL import Image, ImageDraw
    frame = {"center": [0, 0, 0], "r": [1, 0, 0], "u": [0, 1, 0], "d": [0, 0, 1], "cu": 0, "cv": 0,
             "scale": 4.0, "W": 120, "H": 80}
    depth = np.full((80, 120), -1e30)
    depth[:, 50:70] = 5.0
    turn = np.linspace(0, 2 * np.pi, 200)
    # Finely divided circles, one smaller than a pixel, and a straight edge behind the wall.
    edges = [np.stack((x + r * np.cos(turn), r * np.sin(turn), 0 * turn), axis=1)
             for x, r in ((-9, 4), (0, 6), (9.1, 0.02))] + [np.array([[-14.0, 3, 0], [14, 3, 0]])]

    def drawn(runs):
        image = Image.new("L", (120, 80))
        for run in runs:
            ImageDraw.Draw(image).line(run, fill=255, width=1)
        return image.tobytes()

    runs = cc._visible_runs_of(edges, frame, depth, 1e-6)
    thin = cc._visible_runs_of(edges, frame, depth, 1e-6, thin=True)
    assert drawn(thin) == drawn(runs) and any(drawn(thin))
    assert sum(map(len, thin)) < sum(map(len, runs))
    monkeypatch.setattr(cc, "_EDGE_BATCH", 150)
    assert cc._visible_runs_of(edges, frame, depth, 1e-6) == runs
    assert cc._visible_runs_of(edges, frame, depth, 1e-6, thin=True) == thin


def test_thin_edges_draw_the_same_pixels_from_any_side():
    from PIL import Image, ImageDraw
    frame = {"center": [0, 0, 0], "r": [1, 0, 0], "u": [0, 1, 0], "d": [0, 0, 1], "cu": 0, "cv": 0,
             "scale": 4.0, "W": 120, "H": 80}
    rng = np.random.default_rng(3)
    depth = np.where(rng.random((80, 120)) < 0.3, 1.0, -1e30)  # hides single points of an edge
    # Coarse and fine zigzags, partly outside the picture, and a point on its own.
    edges = [np.cumsum(rng.normal(size=(n, 3)) * step, axis=0)
             for n, step in ((40, 4.0), (300, 0.2), (300, 0.02), (2, 9.0), (1, 1.0))]

    def drawn(runs):
        image = Image.new("L", (120, 80))
        for run in runs:
            ImageDraw.Draw(image).line(run, fill=255, width=1)
        return image.tobytes()

    for hidden in (False, True):
        runs = cc._visible_runs_of(edges, frame, depth, 1e-6, hidden=hidden)
        thin = cc._visible_runs_of(edges, frame, depth, 1e-6, hidden=hidden, thin=True)
        assert len(thin) == len(runs) > 20 and drawn(thin) == drawn(runs)


def test_an_edge_millions_of_pixels_long_draws_its_part_in_the_picture():
    """In a close-up an edge passes the camera and ends far outside. A sample every two pixels
    of all of it took minutes and gigabytes."""
    frame = {"center": [0, 0, 0], "r": [1, 0, 0], "u": [0, 1, 0], "d": [0, 0, 1], "cu": 0, "cv": 0,
             "scale": 4.0, "W": 120, "H": 80}
    depth = np.full((80, 120), -1e30)
    depth[:, 50:70] = 5.0  # a wall in front of the middle
    far = 1e9
    # Across the picture, beside it, and out and back in again: never joined outside.
    edges = [[[-far, 3, 0], [far, 3, 0]], [[-far, 30, 0], [far, 30, 0]],
             [[-13, -5, 0], [-far, -5, 0], [-far, 5, 0], [-13, 5, 0]]]
    for thin in (False, True):
        runs = [np.reshape(run, (-1, 2)) for run in
                cc._visible_runs_of(edges, frame, depth, 1e-6, thin=thin)]
        assert len(runs) == 4
        ends = [(run[:, 0].min(), run[:, 0].max()) for run in runs]
        assert ends == [pytest.approx(e, abs=2.5) for e in ((-1, 49), (70, 121), (-1, 8), (-1, 8))]
        assert all(np.ptp(run[:, 1]) <= 1 for run in runs)


def test_view_and_cut_are_named_in_words():
    assert cc._view_words((0, -1, 0)) == "from the front (looking +Y)"
    assert cc._view_words((1, -1, 1)) == "from the front-right, above"
    assert cc._cut_words({"point": [80, 1e-12, 0], "normal": [1, 0, 0]}) == (
        "cut at X = 80 mm, +X side removed")
    assert cc._section_vector([1.8e-16, -3e-6, 2]) == "[0, -3e-06, 2]"
