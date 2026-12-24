"""Perspective close-up camera math (cad_viewpoint) and the verify-battery attachment check.

Pure-Python: the camera tests need numpy only; the battery test fakes the engine RPC.
Run: .venv-mcp/bin/python -m pytest services/mcp/test_closeup_camera.py -q
"""
from __future__ import annotations

import json
import math
from unittest import mock

import pytest

np = pytest.importorskip("numpy")

from services.mcp import cad_viewpoint as vp  # noqa: E402

_BOX = {"min": [-10.0, -5.0, 0.0], "max": [10.0, 5.0, 8.0]}


def _corners(bb):
    return [(x, y, z) for x in (bb["min"][0], bb["max"][0])
            for y in (bb["min"][1], bb["max"][1]) for z in (bb["min"][2], bb["max"][2])]


def _perspective_frame(camera):
    pos = np.asarray(camera["position"], dtype=float)
    target = np.asarray(camera["target"], dtype=float)
    forward = (target - pos) / np.linalg.norm(target - pos)
    right = np.cross(forward, camera["up"])
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    width, height = camera["width"], camera["height"]
    focal = height * 0.5 / math.tan(math.radians(camera["vertical_fov_deg"]) / 2)
    depth = np.dot(target - pos, forward)
    return {"projection": "perspective", "position": pos, "r": right, "u": up,
            "f": forward, "focal": focal, "cx": width / 2, "cy": height / 2,
            "near": camera["near"], "far": camera["far"], "W": width, "H": height,
            "target_depth": depth, "scale": focal / depth}


@pytest.mark.parametrize("view_dir", [(1, 1, 0.8), (0, -1, 0), (0, 0, 1), (-0.3, 0.2, -1)])
def test_fit_distance_frames_every_corner_inside_the_margin(view_dir):
    W, H, margin = 512, 384, 0.35
    cam = vp.perspective_camera(_BOX, view_dir, W, H, margin=margin)
    S = vp.perspective_project(_corners(_BOX), _perspective_frame(cam))
    fill = 1.0 / (1.0 + 2.0 * margin)
    # Every corner lands inside the padded frame, and the binding corner touches it.
    dx = np.abs(S[:, 0] - W / 2) / (W / 2)
    dy = np.abs(S[:, 1] - H / 2) / (H / 2)
    assert np.all(np.maximum(dx, dy) <= fill + 1e-9)
    assert np.max(np.maximum(dx, dy)) == pytest.approx(fill, rel=1e-6)
    # The camera looks at the box centre along -view_dir.
    c = np.mean(np.asarray(_corners(_BOX)), axis=0)
    d = np.asarray(view_dir, dtype=float) / np.linalg.norm(view_dir)
    assert np.allclose(np.asarray(cam["position"]) - c, d * cam["distance"])


@pytest.mark.parametrize("direction", [(1, 1, .8), (0, -1, 0), (0, 0, 1), (1e-9, 0, -1)])
@pytest.mark.parametrize("scale", [.001, 1., 1000.])
@pytest.mark.parametrize("scene", [_BOX, {"min": [-3e5] * 3, "max": [3e5] * 3}])
def test_mesh_fit_matches_scalar_camera_with_all_vertices(direction, scale, scene, monkeypatch):
    # A thin, off-centre arc with one outlier exercises both recentering passes.
    pts = [(scale * (100 + 4 * math.cos(t)), scale * math.sin(t), scale * .01 * t)
           for t in np.linspace(0, 1.9, 513)]
    pts.append((109 * scale, 1.5 * scale, 0))
    args = dict(points=pts, scene_bbox=scene, margin=.16)
    accelerated = vp.perspective_camera(_BOX, direction, 512, 400, **args)
    with monkeypatch.context() as m:
        m.setattr(vp, "np", None)
        scalar = vp.perspective_camera(_BOX, direction, 512, 400, **args)
    for key in ("position", "target", "up", "near", "far", "distance", "fit_distance"):
        assert accelerated[key] == pytest.approx(scalar[key], rel=1e-12, abs=1e-12)
    pixels = vp.perspective_project(pts, _perspective_frame(accelerated))
    assert np.all(np.isfinite(pixels))
    assert np.all((pixels[:, :2] >= 0) & (pixels[:, :2] <= [512, 400]))


def test_nearer_is_bigger_and_depth_is_reciprocal():
    cam = vp.perspective_camera(_BOX, (0, -1, 0), 400, 400, fov_deg=40)
    fr = _perspective_frame(cam)
    near_pt, far_pt = [(5.0, -5.0, 4.0)], [(5.0, 5.0, 4.0)]
    s_near, s_far = vp.perspective_project(near_pt, fr)[0], vp.perspective_project(far_pt, fr)[0]
    assert abs(s_near[0] - 200) > abs(s_far[0] - 200)          # same x offset, nearer = wider
    assert s_near[2] > s_far[2]                                  # larger depth value = nearer
    z = cam["distance"] - 5.0
    assert s_near[2] == pytest.approx(1.0 / z)


def test_explicit_distance_is_honoured_but_never_inside_the_target():
    far = vp.perspective_camera(_BOX, (1, 0, 0), 512, 384, distance=500.0)
    assert far["distance"] == pytest.approx(500.0)
    inside = vp.perspective_camera(_BOX, (1, 0, 0), 512, 384, distance=1.0)
    assert inside["distance"] > 10.0                             # clamped past the box front face


def _inside(p, bb):
    return all(lo <= v <= hi for v, lo, hi in zip(p, bb["min"], bb["max"]))


@pytest.mark.parametrize("view_dir", [(1, 0, 0), (0, 0, -1), (-.51, .56, .66), (1, 1, .8)])
@pytest.mark.parametrize("points", [None, _corners(_BOX)])
def test_a_small_target_in_a_big_part_is_seen_from_outside_it(view_dir, points):
    """Fitted to a small feature the camera stood a few mm from it, inside a hollow part."""
    part = {"min": [-300.0, -80.0, -90.0], "max": [300.0, 80.0, 90.0]}
    alone = vp.perspective_camera(_BOX, view_dir, 512, 384, points=points)
    assert _inside(alone["position"], part)
    cam = vp.perspective_camera(_BOX, view_dir, 512, 384, points=points, scene_bbox=part)
    assert not _inside(cam["position"], part)
    d = np.asarray(cam["position"]) - cam["target"]
    assert np.allclose(d / np.linalg.norm(d), np.asarray(view_dir) / np.linalg.norm(view_dir))
    # The narrower lens still frames the target the way the close camera did.
    fill = 1 / (1 + 2 * .35)
    px = vp.perspective_project(_corners(_BOX), _perspective_frame(cam))
    spans = np.ptp(px[:, 0]) / 512, np.ptp(px[:, 1]) / 384
    assert max(spans) == pytest.approx(fill, rel=.02)
    assert px[:, 0].min() >= 0 and px[:, 0].max() <= 512


def test_an_explicit_distance_inside_the_part_keeps_its_framing_from_outside():
    part = {"min": [-300.0] * 3, "max": [300.0] * 3}
    cam = vp.perspective_camera(_BOX, (1, 0, 0), 512, 384, distance=60.0, scene_bbox=part)
    assert not _inside(cam["position"], part)
    width = cam["distance"] * math.tan(math.radians(cam["vertical_fov_deg"]) / 2)
    assert width == pytest.approx(60.0 * math.tan(math.radians(vp.PERSPECTIVE_FOV_DEG) / 2))


def test_echo_frame_matches_the_locally_built_frame():
    cam = vp.perspective_camera(_BOX, (1, 1, 0.8), 512, 384)
    local = _perspective_frame(cam)
    echo = {"projection": "perspective", "position": cam["position"],
            "right": local["r"], "up": local["u"], "forward": local["f"],
            "focal_length_px": local["focal"], "principal_x_px": 256.0,
            "principal_y_px": 192.0, "near": cam["near"], "far": cam["far"],
            "width": 512, "height": 384}
    got = vp.frame_from_echo(echo, {"target": cam["target"]})
    pts = _corners(_BOX)
    assert np.allclose(vp.perspective_project(pts, got), vp.perspective_project(pts, local))
    assert got["scale"] == pytest.approx(local["focal"] / cam["distance"])


def test_near_plane_clip_keeps_only_the_visible_part_of_a_triangle():
    poly = vp.clip_polygon_depth([(0, 0, -1.0), (1, 0, 3.0), (0, 1, 3.0)], 1.0, 100.0)
    assert len(poly) == 4 and all(p[2] >= 1.0 - 1e-12 for p in poly)


def test_battery_flags_each_detached_feature_with_its_closeup_call():
    from services.verify import battery

    engine = {"ok": False, "summary": "2 feature(s) not properly attached",
              "solid_count": 2, "flagged": ["f5", "f7"], "independent": [],
              "features": [
                  {"feature_id": "f5", "verdict": "overhang", "location": [-23.0, 19.0, 2.0],
                   "detail": 'f5 "Rib" OVERHANGS its support'},
                  {"feature_id": "f7", "verdict": "floating", "location": [0.0, -30.0, 6.0],
                   "detail": 'f7 "Tab" is NOT attached'}]}

    def call(method, params):
        if method == "eval_feature_attachment":
            return engine
        if method == "doc_bbox":
            return {"center": [0.0, 0.0, 0.0]}
        raise AssertionError(method)

    with mock.patch("services.mcp.core_bridge.call", side_effect=call), \
            mock.patch.object(battery, "_is_drawing_doc", return_value=False):
        out = battery.verify("d1", ["attachment"])
    assert out["scores"]["feature_attachment"] == 0.0
    details = [f["detail"] for f in out["findings"]]
    assert any(d.startswith('f5 "Rib"') and 'target="f5"' in d for d in details)
    # The floating tab sits toward -Y (front): the suggested camera looks from the front.
    tab = next(d for d in details if d.startswith("f7"))
    assert '"azimuth": 0' in tab and '"elevation": 5' in tab
    assert out["interpreted"] == [{"from": "attachment", "to": "feature_attachment"}]

    engine.update(ok=True, features=[], flagged=[])
    with mock.patch("services.mcp.core_bridge.call", side_effect=call), \
            mock.patch.object(battery, "_is_drawing_doc", return_value=False):
        clean = battery.verify("d1", ["feature_attachment"])
    assert clean["scores"]["feature_attachment"] == 1.0 and clean["findings"] == []
    assert json.dumps(clean)


def test_defect_camera_looks_at_the_evidence():
    """An overhang is viewed from outside and BELOW (the bare underside); a floating rib
    from near-level, perpendicular to its gap (plate top and rib bottom separate)."""
    from services.mcp import cad_render_tools as rt

    part = {"center": [0.0, 0.0, 0.0]}
    over = rt._defect_view_dir({"verdict": "overhang", "location": [-20.0, 20.0, 2.0]}, part)
    assert over[2] < -0.3                                        # from below
    assert over[0] < 0 and over[1] > 0                           # from the overhang's side
    flo = rt._defect_view_dir({"verdict": "floating", "location": [10.0, 0.0, 10.0],
                               "nearest_point": [10.0, 0.0, 6.0],
                               "nearest_point_on_part": [10.0, 0.0, 2.0]}, part)
    assert abs(flo[2]) < 0.2                                     # near-level
    assert abs(flo[0]) > 0.9                                     # clear bearing faces outward (+X side)
