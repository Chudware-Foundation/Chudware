"""Kinematic-evidence motion tools: the steer drive and the turning-radius geometry.

A real steering assembly positions its uprights with concentric/coincident mates about
measured kingpin axes and owns NO angle/distance mate, so ``simulate_motion`` has nothing
to drive and ``steering_turning_radius`` used to refuse the whole mission with "no drivable
(dimensional) mate found". The ``steer`` spec drives the named components about that
kingpin axis on a detached clone instead, and the radius is read back out of the POSED
wheel axle lines. These tests pin that against closed-form Ackermann on an assembly of the
same shape (four wheels, each mated concentric to a kingpin pin), and keep the original
dimensional-mate path working.

Run:  python -m pytest services/mcp/test_cad_motion_tools.py -v
"""
from __future__ import annotations

import asyncio
import json
import math
import os
import sys
from pathlib import Path
from contextlib import contextmanager
from types import SimpleNamespace

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

import pytest

from services.mcp import core_bridge as cb
from services.mcp.cad_motion_tools import (
    _axis_from_mate, _axis_rotation16, _comp_transforms, _mat_mul16, _pose_check,
    _turn_center_2d, steer_pose_sweep,
)

def test_clone_snapshots_live_document_without_rebinding(monkeypatch):
    from services.mcp.cad_motion_tools import _clone_detached
    calls = []
    def call(method, params):
        calls.append((method, dict(params)))
        if method == "doc_save":
            assert params["doc_id"] == "unsaved-live"
            assert params["preserve_path"] is True
            Path(params["path"]).write_bytes(b"live-revision")
            return {"revision": 9, "path": params["path"]}
        if method == "doc_open":
            assert Path(params["path"]).read_bytes() == b"live-revision"
            assert params["detach_path"] is True
            return {"doc_id": "clone"}
        raise AssertionError(method)
    monkeypatch.setattr(cb, "call", call)
    assert _clone_detached("unsaved-live", "motion") == "clone"
    assert [method for method, _ in calls] == ["doc_save", "doc_open"]
    assert not Path(calls[0][1]["path"]).exists()

@pytest.fixture
def motion_tools():
    from services.mcp.cad_motion_tools import register_cad_motion_tools

    class Capture:
        def __init__(self):
            self.tools = {}

        def tool(self):
            def register(fn):
                self.tools[fn.__name__] = fn
                return fn
            return register

    capture = Capture()
    register_cad_motion_tools(capture)
    return capture.tools


def test_envelope_uses_nonpersisting_motion_and_reports_sampled_bounds(monkeypatch, motion_tools):
    from services.mcp import cad_motion_tools as motion

    ident = list(motion._IDENT16)
    calls = []
    monkeypatch.setattr(motion, "_doc", lambda doc: doc)
    monkeypatch.setattr(motion, "_resolve_components", lambda doc, wanted: [{"id": "c1"}])

    def sweep(doc, **kwargs):
        calls.append(kwargs)
        return {"ok": True, "pose_check": {"ok": True}, "mate_id": "m1",
                "reference_transforms": {"c1": ident},
                "reference_bodies": [{"component": "c1",
                                      "bbox": {"min": [0, 0, 0], "max": [3, 4, 0]}}],
                "trajectory": [{"i": i, "value": i,
                                "bodies": [{"component": "c1", "transform": ident}]}
                               for i in range(2)],
                "interference": {"checked": True, "complete": True}}

    monkeypatch.setattr(motion, "run_motion_sweep", sweep)
    out = json.loads(motion_tools["sweep_envelope"](
        doc_id="asm", mate_id="m1", start=0, stop=1, steps=2, min_clearance_mm=2))
    assert out["ok"], out
    assert calls[0]["persist_study"] is False
    assert calls[0]["check_interference"] is True
    assert calls[0]["min_clearance_mm"] == 2
    assert out["envelope_method"] == "conservative_sampled_world_aabb"
    assert out["overshoot_bound_mm"]["c1"] == pytest.approx(5)
    assert out["interference"]["complete"] is True

def test_fused_envelope_exports_current_source_each_time(monkeypatch, motion_tools):
    from services.mcp import cad_motion_tools as motion

    ident = list(motion._IDENT16)
    events = []
    monkeypatch.setattr(motion, "_doc", lambda doc: doc)
    monkeypatch.setattr(motion, "_resolve_components",
                        lambda doc, wanted: [{"id": "c1", "name": "arm"}])
    monkeypatch.setattr(motion, "component_source_file", lambda comp, doc: "/part.step+")
    monkeypatch.setattr(motion, "_tmp", lambda suffix: "/tmp/motion-test.step")
    monkeypatch.setattr(motion, "_publish_current", lambda doc: None)
    monkeypatch.setattr(motion, "run_motion_sweep", lambda *args, **kwargs: {
        "ok": True, "pose_check": {"ok": True}, "reference_transforms": {"c1": ident},
        "reference_bodies": [{"component": "c1",
                              "bbox": {"min": [0, 0, 0], "max": [1, 1, 1]}}],
        "trajectory": [{"i": i, "bodies": [{"component": "c1", "transform": ident}]}
                       for i in range(2)]})

    @contextmanager
    def source(path):
        doc = f"source-revision-{sum(e[0] == 'open' for e in events)}"
        events.append(("open", path))
        try:
            yield doc
        finally:
            events.append(("close", doc))

    def call(method, args):
        if method == "doc_export_step":
            events.append(("export", args["doc_id"]))
            return {}
        if method == "doc_new":
            return {"doc_id": "swept"}
        if method == "doc_apply_ops":
            return {"rebuild": {"feature_status": []}}
        if method == "eval_mass":
            return {"volume_mm3": 1, "body_count": 1}
        if method == "doc_bbox":
            return {"min": [0, 0, 0], "max": [1, 1, 1], "size": [1, 1, 1]}
        raise AssertionError(method)

    monkeypatch.setattr(motion, "open_component_part", source)
    monkeypatch.setattr(motion.cb, "call", call)
    for _ in range(2):
        out = json.loads(motion_tools["sweep_envelope"](
            doc_id="asm", mate_id="m", start=0, stop=1, steps=2, fuse=True))
        assert out["ok"], out
    assert [e[1] for e in events if e[0] == "export"] == [
        "source-revision-0", "source-revision-1"]
    assert [e[0] for e in events] == ["open", "export", "close"] * 2


def test_fea_sweep_preserves_setup_refusal(monkeypatch, motion_tools):
    from services.mcp import cad_motion_tools as motion

    monkeypatch.setattr(motion, "_doc", lambda doc: doc)
    monkeypatch.setattr(motion, "_solve_sync_or_handoff", lambda kind, fn: fn())

    @contextmanager
    def refused(*args, **kwargs):
        raise motion._HandoffRefused({"ok": False, "error": "unbalanced",
                                      "setup_diagnostics": {"mate": "m1"}})
        yield

    monkeypatch.setattr(motion, "handoff_setup", refused)
    out = json.loads(motion_tools["motion_fea_handoff_sweep"](
        component="arm", fixtures=["bottom"], doc_id="asm", mate_id="m1",
        start=0, stop=10, steps=3))
    assert out["error"] == "unbalanced"
    assert out["setup_diagnostics"] == {"mate": "m1"}


def test_fea_sweep_shares_setup_and_rejects_zero_duration(monkeypatch, motion_tools):
    from services.mcp import cad_motion_tools as motion

    calls = []
    monkeypatch.setattr(motion, "_doc", lambda doc: doc)
    monkeypatch.setattr(motion, "_solve_sync_or_handoff", lambda kind, fn: fn())

    @contextmanager
    def setup(doc, component, fixtures, **kwargs):
        calls.append(("setup", kwargs))
        try:
            yield SimpleNamespace(frames=[{"i": i, "t_s": i} for i in range(3)],
                                  density_sources={"c1": {"source": "component_material",
                                                          "density_g_cm3": 2.7}})
        finally:
            calls.append(("closed",))

    def frame(ctx, selected, **kwargs):
        calls.append(("frame", selected["i"], kwargs))
        return {"ok": True, "frame": selected, "fea": {"ok": True, "summary": {
            "max_von_mises_mpa": 10 + selected["i"], "min_fos": 2}}}

    monkeypatch.setattr(motion, "handoff_setup", setup)
    monkeypatch.setattr(motion, "handoff_frame", frame)
    tool = motion_tools["motion_fea_handoff_sweep"]
    args = dict(component="arm", fixtures=["bottom"], doc_id="asm",
                mate_id="m1", start=0, stop=10, steps=3)
    refused = json.loads(tool(**args, dynamics={"duration_s": 0}))
    assert not refused["ok"]
    assert "duration_s" in refused["error"]
    assert calls == []
    out = json.loads(tool(**args, positions=[0.1, 9.9], dynamics={"duration_s": 2}))
    assert out["ok"], out
    assert out["density_sources"]["c1"] == {"source": "component_material",
                                            "density_g_cm3": 2.7}
    assert [r["position"] for r in out["positions"]] == [0, 10]
    assert [c[0] for c in calls] == ["setup", "frame", "frame", "closed"]
    assert [c[1] for c in calls if c[0] == "frame"] == [0, 2]
    assert all(c[2]["dry_run"] is False for c in calls if c[0] == "frame")
    assert out["worst"]["position"] == 10

# The test vehicle, in mm. Wheels are Ø600 x 200 discs whose kingpin bore runs vertically
# through the wheel centre, so the closed-form Ackermann geometry is exactly the one the
# assembly realises (zero scrub, zero caster).
WHEELBASE = 2000.0
TRACK = 1600.0
WHEEL_DIA = 600.0
WHEEL_WIDTH = 200.0
STATIONS = {"FL": (1000.0, 800.0), "FR": (1000.0, -800.0),
            "RL": (-1000.0, 800.0), "RR": (-1000.0, -800.0)}


# --------------------------------------------------------------------------- pure geometry

def test_axle_lines_of_a_parallel_steer_meet_on_the_rear_axle():
    """Two rear wheels plus two front wheels at the SAME angle: the turn centre sits on
    the rear axle at wheelbase/tan(steer) — the textbook bicycle-model radius — and the
    residual reports that a parallel steer is not a consistent Ackermann pose."""
    d = math.radians(30.0)
    lines = [((0.0, TRACK / 2), (0.0, 1.0)), ((0.0, -TRACK / 2), (0.0, 1.0))]
    for lat in (TRACK / 2, -TRACK / 2):
        lines.append(((WHEELBASE, lat), (-math.sin(d), math.cos(d))))
    tc = _turn_center_2d(lines)
    assert tc is not None
    assert tc["center"][0] == pytest.approx(0.0, abs=1e-9)
    assert tc["center"][1] == pytest.approx(WHEELBASE / math.tan(d), rel=1e-12)
    # Parallel steer cannot satisfy both front wheels; the miss is (track/2)*sin(steer).
    assert tc["residual_mm"] == pytest.approx(TRACK / 2 * math.sin(d), rel=1e-9)


def test_equal_and_opposite_rear_steer_moves_the_turn_centre_to_mid_wheelbase():
    """4WS: the axle lines meet abeam the vehicle centre, halving the radius."""
    d = math.radians(30.0)
    lines = []
    for lat in (TRACK / 2, -TRACK / 2):
        lines.append(((WHEELBASE, lat), (-math.sin(d), math.cos(d))))
        lines.append(((0.0, lat), (math.sin(d), math.cos(d))))
    tc = _turn_center_2d(lines)
    assert tc is not None
    assert tc["center"][0] == pytest.approx(WHEELBASE / 2, rel=1e-12)
    assert tc["center"][1] == pytest.approx(WHEELBASE / 2 / math.tan(d), rel=1e-12)


def test_straight_ahead_axle_lines_have_no_turn_centre():
    """Parallel axle lines put the centre at infinity; None is the only honest answer."""
    lines = [((x, lat), (0.0, 1.0))
             for x in (0.0, WHEELBASE) for lat in (TRACK / 2, -TRACK / 2)]
    assert _turn_center_2d(lines) is None


def test_pose_check_rejects_local_steering_about_a_requested_world_axis():
    point = [31.0, -558.8, 263.0]
    base = [1, 0, 0, point[0], 0, 0, -1, point[1],
            0, 1, 0, point[2], 0, 0, 0, 1]
    requested = {"point": point, "dir": [0, 0, 1]}
    world_pose = _mat_mul16(_axis_rotation16(point, requested["dir"], 35), base)
    local_pose = _mat_mul16(base, _axis_rotation16([0, 0, 0], requested["dir"], 35))
    assert _pose_check("Hub", base, world_pose, requested, 35)["ok"]
    rejected = _pose_check("Hub", base, local_pose, requested, 35)
    assert not rejected["ok"]
    assert not rejected["rotation_ok"]
    assert rejected["invariant_coordinate"] == {"axis": "z", "ok": False}


# ------------------------------------------------------------------------------- fixtures

def _call(name: str, args: dict) -> dict:
    content, structured = asyncio.run(_server().mcp.call_tool(name, args))
    text = structured.get("result") if isinstance(structured, dict) else None
    assert isinstance(text, str), (name, structured)
    return json.loads(text)


def _server():
    from services.mcp import server  # noqa: PLC0415 — importing registers ~470 tools
    return server


def _part(name: str, ops: list, out_dir: Path) -> str:
    doc = cb.call("doc_new", {"kind": "part", "name": name})["doc_id"]
    r = cb.call("doc_apply_ops", {"doc_id": doc, "ops": ops})
    failed = [s for s in (r.get("rebuild") or {}).get("feature_status", [])
              if not s.get("ok")]
    assert not failed, failed
    path = str(out_dir / f"{name}.step+")
    cb.call("doc_save", {"doc_id": doc, "path": path})
    cb.call("doc_close", {"doc_id": doc})
    return path


@pytest.fixture(scope="module")
def rover(tmp_path_factory):
    """A two-axle steering assembly with NO dimensional mate.

    Each wheel is mated `concentric` to a fixed kingpin pin — exactly the topology that
    leaves the uprights posed by the mate solver with nothing to drive. Returns the saved
    path plus the component-id map.
    """
    if not cb.available():
        pytest.skip("libchudware not staged; engine-backed MCP tools unavailable")
    out = tmp_path_factory.mktemp("rover")
    wheel = _part("tm_wheel", [
        cb.feat("cylinder", "Disc", {"radius": cb.dim(WHEEL_DIA / 2),
                                     "height": cb.dim(WHEEL_WIDTH)}),
        # Lay the disc over so its spin axis is the vehicle's lateral direction.
        cb.feat("transform", "LayOver", {"rotate": [1, 0, 0], "angle": 90}),
        cb.feat("cylinder", "KingpinBore", {"radius": cb.dim(25), "height": cb.dim(900),
                                            "mode": "cut"}),
    ], out)
    pin = _part("tm_kingpin", [
        cb.feat("cylinder", "Pin", {"radius": cb.dim(24), "height": cb.dim(500)}),
    ], out)
    # Narrow enough that a 30 deg steer clears it and a 60 deg steer does not.
    chassis = _part("tm_chassis", [
        cb.feat("box", "Frame", {"length": cb.dim(WHEELBASE), "width": cb.dim(1000),
                                 "height": cb.dim(100)}),
    ], out)

    asm = _call("new_assembly", {"name": "tm_rover"})["doc_id"]
    assert _call("asm_add_component", {"doc_id": asm, "path": chassis,
                                       "name": "chassis", "fixed": True})["ok"]
    ids, mates = {}, {}
    for tag, (x, y) in STATIONS.items():
        p = _call("asm_add_component", {"doc_id": asm, "path": pin, "fixed": True,
                                        "name": f"kingpin_{tag}", "at": [x, y, 0]})
        w = _call("asm_add_component", {"doc_id": asm, "path": wheel,
                                        "name": f"wheel_{tag}", "at": [x, y, 0]})
        assert p["ok"] and w["ok"], (p, w)
        ids[tag] = (p["component"], w["component"])
    for tag, (pid, wid) in ids.items():
        m = _call("asm_mate", {
            "doc_id": asm, "mate_type": "concentric",
            "a": {"component": pid, "query": {"of": "face", "surf": "round"}},
            "b": {"component": wid, "query": {"of": "face", "surf": "round",
                                              "pick": "smallest"}}})
        assert m["ok"] and m["converged"], m
        mates[tag] = m["mate"]
    path = str(out / "tm_rover.step+")
    assert _call("save_part", {"doc_id": asm, "path": path})["ok"]
    tree = cb.call("doc_tree", {"doc_id": asm})["tree"]
    assert not [m for m in tree.get("mates", [])
                if m.get("type") in ("angle", "distance")], \
        "the fixture must own NO drivable dimensional mate"
    return {"doc_id": asm, "path": path, "ids": ids, "mates": mates}


def _axis(*tags) -> list:
    return [{"point": [STATIONS[t][0], STATIONS[t][1], 0.0], "dir": [0, 0, 1]}
            for t in tags]


def _reopened(rover) -> str:
    doc = cb.call("doc_open", {"path": rover["path"], "detach_path": True})["doc_id"]
    assert doc
    cb.call("doc_save", {"doc_id": doc,
                        "path": str(Path(rover["path"]).with_name(f"{doc}.step+"))})
    return doc


# ---------------------------------------------------------------------- the steer drive

def test_a_mateless_steering_assembly_is_told_how_to_be_driven(rover):
    """The refusal that killed the mission must name the escape hatch, not just say no."""
    out = _call("steering_turning_radius", {"doc_id": rover["doc_id"]})
    assert out["ok"] is False
    assert "no drivable (dimensional) mate found" in out["error"]
    assert "steer=" in out["error"] and "kingpin" in out["error"]


def test_steer_spec_reproduces_the_closed_form_ackermann_radius(rover):
    """Both uprights rotated 30 deg about their kingpin axes: the radius read out of the
    posed axle lines is the bicycle-model wheelbase/tan(steer), and every wheel's radius
    is the distance from the turn centre to that wheel."""
    out = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 30}})
    assert out["ok"], out
    expected = WHEELBASE / math.tan(math.radians(30.0))
    assert out["turning_radius_mm"] == pytest.approx(expected, rel=0.01)
    assert out["turning_radius_m"] == pytest.approx(out["turning_radius_mm"] / 1000.0)
    assert out["turning_radius_ft"] == pytest.approx(out["turning_radius_mm"] / 304.8)
    assert out["wheelbase_mm"] == pytest.approx(WHEELBASE, rel=1e-6)
    assert out["track_mm"] == pytest.approx(TRACK, rel=1e-6)

    kin = out["tightest"]["kinematic"]
    assert out["tightest"]["radius_source"] == "wheel axle lines"
    # The turn centre is on the rear axle line (station 0) — a 2WS invariant.
    assert kin["turn_center_station_mm"] == pytest.approx(0.0, abs=1.0)
    # Left steer, so the LEFT wheel is inner and turns the tighter circle.
    assert kin["inner"]["name"] == "wheel_FL"
    assert kin["outer"]["name"] == "wheel_FR"
    assert kin["inner"]["radius_mm"] < kin["outer"]["radius_mm"]
    assert kin["inner"]["radius_mm"] == pytest.approx(
        math.hypot(WHEELBASE, expected - TRACK / 2), rel=1e-3)
    assert kin["outer"]["radius_mm"] == pytest.approx(
        math.hypot(WHEELBASE, expected + TRACK / 2), rel=1e-3)
    for w in kin["wheels"]:
        assert w["radius_ft"] == pytest.approx(w["radius_mm"] / 304.8)
        if w["axle"] == "front":
            assert w["steer_angle_deg"] == pytest.approx(30.0, abs=0.01)
            assert w["requested_deg"] == pytest.approx(30.0)
        else:
            assert w["steer_angle_deg"] == pytest.approx(0.0, abs=0.01)
    # Parallel steer is geometrically inconsistent, and the report says so rather than
    # averaging it away.
    assert kin["axle_line_residual_mm"] == pytest.approx(
        TRACK / 2 * math.sin(math.radians(30.0)), rel=1e-3)


def test_a_true_ackermann_pair_has_a_consistent_turn_centre(rover):
    """Per-wheel `angles_deg`: the inner/outer pair that satisfies Ackermann exactly makes
    every axle line pass through one point (residual ~0) and lands the textbook
    wheelbase/tan(inner) + track/2 radius."""
    inner = 30.0
    outer = math.degrees(math.atan2(
        WHEELBASE, WHEELBASE / math.tan(math.radians(inner)) + TRACK))
    out = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angles_deg": [inner, outer]}})
    assert out["ok"], out
    kin = out["tightest"]["kinematic"]
    assert kin["axle_line_residual_mm"] < 0.01
    expected = WHEELBASE / math.tan(math.radians(inner)) + TRACK / 2
    assert out["turning_radius_mm"] == pytest.approx(expected, rel=1e-4)
    # …and it agrees with the closed-form cross-check computed from the same angles.
    assert out["tightest"]["centerline_radius_mm"] == pytest.approx(expected, rel=1e-4)
    assert abs(out["tightest"]["ackermann_error_deg"]) < 0.01


def test_four_wheel_steer_halves_the_turning_radius(rover):
    """Equal-and-opposite rear steer: the turn centre moves to mid-wheelbase and the
    radius halves — the whole point of 4WS, and the reason the rear axle is not assumed
    to be the reference point."""
    two = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 30}})
    four = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 30},
        "rear_steer": {"components": ["wheel_RL", "wheel_RR"],
                       "axis": _axis("RL", "RR"), "angle_deg": -30}})
    assert two["ok"] and four["ok"], (two.get("error"), four.get("error"))
    assert four["turning_radius_mm"] == pytest.approx(
        WHEELBASE / 2 / math.tan(math.radians(30.0)), rel=0.01)
    assert four["turning_radius_mm"] == pytest.approx(
        two["turning_radius_mm"] / 2.0, rel=0.01)
    kin = four["tightest"]["kinematic"]
    assert kin["turn_center_station_mm"] == pytest.approx(WHEELBASE / 2, rel=0.01)
    assert {w["axle"] for w in kin["wheels"]} == {"front", "rear"}
    rear = [w for w in kin["wheels"] if w["axle"] == "rear"]
    assert all(w["steer_angle_deg"] == pytest.approx(-30.0, abs=0.01) for w in rear)


def test_the_kingpin_axis_can_come_from_the_concentric_mate(rover):
    """A measured concentric-mate axis must reproduce the explicit-axis turning radius."""
    by_axis = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 30}})
    assert by_axis["ok"], by_axis
    by_mate = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "mate_ids": [rover["mates"]["FL"], rover["mates"]["FR"]],
                  "angle_deg": 30}})
    assert by_mate["ok"], by_mate
    for tag, axis in zip(("FL", "FR"), by_mate["driver"]["axes"]):
        assert axis["point"][:2] == pytest.approx(STATIONS[tag], abs=1e-8)
        assert axis["dir"] == pytest.approx([0, 0, 1], abs=1e-10)
    assert by_mate["turning_radius_mm"] == pytest.approx(
        by_axis["turning_radius_mm"], rel=1e-6)

    wrong_mate = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3,
        "steer": {"components": ["wheel_FL"], "mate_id": rover["mates"]["RL"],
                  "angle_deg": 30}})
    assert not wrong_mate["ok"] and "does not reference" in wrong_mate["error"], wrong_mate

    # A half-cylinder has an off-axis centroid, and its offset is deliberately
    # not representable by the selector's 1e-6 mm rounding.
    x, y = 0.123456789, -0.234567891
    part = _part("tm_trimmed_pin", [
        cb.feat("cylinder", "Pin", {"radius": cb.dim(10), "height": cb.dim(30),
                                    "at": [x, y, 0]}),
        cb.feat("box", "Trim", {"length": cb.dim(12), "width": cb.dim(30),
                                "height": cb.dim(40), "centered": False,
                                "at": [x, y - 15, -20], "mode": "cut"}),
    ], Path(rover["path"]).parent)
    asm = _call("new_assembly", {"name": "tm_precise_axis"})["doc_id"]
    try:
        pose = {"at": [100, 50, -4], "rotate": [1, 0, 0], "angle": 37}
        fixed = _call("asm_add_component", {"doc_id": asm, "path": part, "fixed": True, **pose})
        moving = _call("asm_add_component", {"doc_id": asm, "path": part, "fixed": False, **pose})
        assert fixed["ok"] and moving["ok"], (fixed, moving)
        mate = _call("asm_mate", {"doc_id": asm, "mate_type": "concentric",
                                  "a": {"component": fixed["component"],
                                        "query": {"of": "face", "surf": "cylinder"}},
                                  "b": {"component": moving["component"],
                                        "query": {"of": "face", "surf": "cylinder"}}})
        assert mate["ok"] and mate["converged"], mate
        tree = cb.call("doc_tree", {"doc_id": asm})["tree"]
        selector = next(m for m in tree["mates"] if m["id"] == mate["mate"])["refs"][1]["selector"]
        assert abs(selector["centroid"][0] - x) > 1
        assert "mate_axes" not in cb.call("asm_world_bodies", {"doc_id": asm})
        measured = cb.call("asm_world_bodies", {"doc_id": asm, "include_mate_axes": True})
        local = next(r for r in measured["mate_axes"][mate["mate"]]
                     if r["component"] == moving["component"])
        assert local["point"][:2] == pytest.approx([x, y], abs=1e-10)
        axis = _axis_from_mate(asm, mate["mate"], moving["component"],
                               _comp_transforms(asm), measured["mate_axes"])
        sine, cosine = math.sin(math.radians(37)), math.cos(math.radians(37))
        assert axis["dir"] == pytest.approx([0, -sine, cosine], abs=1e-10)
        delta = [axis["point"][0] - (100 + x),
                 axis["point"][1] - (50 + y * cosine),
                 axis["point"][2] - (-4 + y * sine)]
        assert delta[0] == pytest.approx(0, abs=1e-10)
        assert delta[1] * cosine + delta[2] * sine == pytest.approx(0, abs=1e-10)
    finally:
        cb.call("doc_close", {"doc_id": asm})


def test_check_interference_names_the_first_steer_angle_that_clashes(rover):
    """A steering lock is geometry, not a number someone types: the sweep reports the
    first sampled angle at which a wheel actually overlaps the chassis."""
    clean = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3, "check_interference": True,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 30}})
    assert clean["ok"], clean
    assert clean["interference"]["checked"] is True
    assert clean["interference"]["complete"] is True
    assert clean["interference"]["frames_checked"] == 3
    for frame in clean["trajectory"]:
        assert frame["interference"] is False
        assert frame["interference_complete"] is True
        report = frame["interference_report"]
        assert report["pairs_checked"] == report["pairs_total"] == 36
        # A threshold proof is enough even for the 1 mm wheel/kingpin gap:
        # there must be no invented exact minimum in that non-overlapping pair.
        pin, wheel = rover["ids"]["FL"]
        clearance = next(c for c in report["clearances"]
                         if {c["component_a"], c["component_b"]} == {pin, wheel})
        assert "distance" not in clearance
        # The pin sits inside the wheel's box, so no positive bound exists: unmeasured.
        assert clearance["distance_status"] == "not_measured"
        assert "distance_lower_bound_mm" not in clearance
    assert clean["first_interference_deg"] is None, clean["interference"]

    locked = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 5, "check_interference": True,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 60}})
    assert locked["ok"], locked
    assert locked["interference"]["complete"] is True
    assert locked["interference"]["frames_checked"] == 5
    assert [f["interference"] for f in locked["trajectory"]] == [
        False, False, False, False, True]
    assert locked["first_interference_deg"] == pytest.approx(60.0, abs=1e-6)
    pair = locked["interference"]["detail"][0]
    assert {pair["a"], pair["b"]} == {"chassis", "wheel_FL"}, pair
    assert rover["ids"]["FL"][1] in (pair["component_a"], pair["component_b"])
    assert pair["overlap_volume_mm3"] > 0
    assert locked["trajectory"][-1]["collision_detail"][0] == pair


@pytest.mark.parametrize("status", ["below", "within_tolerance"])
def test_steer_clearance_hits_and_uncertainty_are_reported(rover, monkeypatch, status):
    original = cb.call
    seen = []

    def check(op, args=None, **kwargs):
        if op != "eval_interference":
            return original(op, args, **kwargs)
        seen.append(args["min_clearance_mm"])
        report = original(op, args, **kwargs)
        report.setdefault("clearances", []).append({
            "component_a": "near-a", "component_b": "near-b", "distance": 1.0,
            "distance_status": "exact", "clearance_status": status,
            "warning": ("below min clearance" if status == "below"
                        else "within min clearance tolerance")})
        return report

    monkeypatch.setattr(cb, "call", check)
    out = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 2, "min_clearance_mm": 2.0,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 20}})
    assert seen == [2.0, 2.0]
    assert out["interference"]["checked"] is True
    if status == "below":
        assert out["ok"], out
        hit = next(h for h in out["trajectory"][0]["collision_detail"]
                   if h.get("component_a") == "near-a")
        assert hit["distance"] == 1.0
        assert hit["warning"] == "below min clearance"
    else:
        assert not out["ok"]
        assert not out["interference"]["complete"]
        assert any(f.get("reason") == "clearance_within_tolerance"
                   for f in out["interference"]["pair_failures"])


@pytest.mark.parametrize("failure,failed_step", [
    ("pair", 1), ("pair", 2), ("geometry", 1), ("unfinished_pair", 1),
    ("missing_accounting", 1), ("missing_complete", 1),
    ("failed_reply", 1), ("exception", 1),
])
def test_incomplete_steer_check_preserves_poses_and_known_collision(
        rover, monkeypatch, failure, failed_step):
    """An incomplete check cannot certify a sweep or erase a real full-lock hit."""
    original = cb.call
    sample = 0

    def interrupted_check(op, args=None, **kwargs):
        nonlocal sample
        if op != "eval_interference":
            return original(op, args, **kwargs)
        i = sample
        sample += 1
        if i == failed_step and failure == "exception":
            raise cb.CoreError("overlap evaluation failed", code="geometry_failed",
                               detail={"operation": "common"})
        report = original(op, args, **kwargs)
        if i != failed_step:
            return report
        if failure == "pair":
            report["complete"] = False
            report["pairs_checked"] -= 1
            report["pair_failures"] = [{
                "component_a": rover["ids"]["FL"][0],
                "component_b": rover["ids"]["FL"][1], "reason": "common_failed"}]
        elif failure == "geometry":
            report["complete"] = False
            report["geometry_failures"] = [{
                "component": rover["ids"]["FL"][0], "reason": "missing_geometry"}]
        elif failure == "unfinished_pair":
            report["pairs_checked"] -= 1
        elif failure == "missing_accounting":
            del report["pairs_total"]
        elif failure == "missing_complete":
            del report["complete"]
        elif failure == "failed_reply":
            return {"ok": False, "error": "overlap evaluation failed"}
        return report

    monkeypatch.setattr(cb, "call", interrupted_check)
    out = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steps": 3, "check_interference": True,
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 60}})
    assert out["ok"] is False
    assert out["interference"]["checked"] is True
    assert out["interference"]["complete"] is False
    assert out["interference"]["frames_checked"] == 2
    assert [f["value"] for f in out["trajectory"]] == [0, 30, 60]
    assert all(f["converged"] and f["pose_check"]["ok"] for f in out["trajectory"])
    failed = out["trajectory"][failed_step]
    assert failed["interference_complete"] is False
    assert failed["interference"] is (True if failed_step == 2 else None)
    assert [f["i"] for f in out["interference"]["check_failures"]] == [failed_step]
    if failure == "pair":
        assert out["interference"]["pair_failures"][0]["i"] == failed_step
        assert failed["pair_failures"][0]["reason"] == "common_failed"
    elif failure == "geometry":
        assert out["interference"]["geometry_failures"][0]["i"] == failed_step
        assert failed["geometry_failures"][0]["component"] == rover["ids"]["FL"][0]
    elif failure == "exception":
        assert failed["interference_report"]["code"] == "geometry_failed"
        assert failed["interference_report"]["detail"]["operation"] == "common"
    assert out["interference"]["first_collision_step"] == 2
    assert out["interference"]["first_collision_value"] == 60
    assert out["trajectory"][-1]["interference"] is True
    hit = out["interference"]["detail"][0]
    assert {hit["a"], hit["b"]} == {"chassis", "wheel_FL"}
    assert hit["overlap_volume_mm3"] > 0
    assert rover["ids"]["FL"][1] in (hit["component_a"], hit["component_b"])


def test_steer_check_connection_loss_aborts_without_replaying_motion(rover, monkeypatch):
    original = cb.call
    checks = 0
    lost = False
    later_mutations = []

    def disconnected_check(op, args=None, **kwargs):
        nonlocal checks, lost
        if lost and op == "doc_apply_ops":
            later_mutations.append(op)
        if op == "eval_interference":
            checks += 1
            if checks == 2:
                lost = True
                raise cb.CoreError("engine disconnected", code="engine_connection_lost")
        return original(op, args, **kwargs)

    monkeypatch.setattr(cb, "call", disconnected_check)
    with pytest.raises(cb.CoreError) as exc:
        steer_pose_sweep(
            rover["doc_id"],
            {"components": ["wheel_FL", "wheel_FR"],
             "axis": _axis("FL", "FR"), "angle_deg": 60},
            None, 3, True, "test_steer_connection_loss")
    assert exc.value.code == "engine_connection_lost"
    assert later_mutations == []


def test_the_steer_drive_never_touches_the_callers_document(rover):
    """The drive AUTHORS poses (`asm_edit_component` + `fixed`), so it must land on a
    detached clone: the live document keeps its revision and its mate-owned poses."""
    doc = _reopened(rover)
    try:
        before = cb.call("doc_tree", {"doc_id": doc})
        rev = before["revision"]
        poses = {c["id"]: c.get("transform") for c in before["tree"]["components"]}
        out = _call("steering_turning_radius", {
            "doc_id": doc, "steps": 3,
            "steer": {"components": ["wheel_FL", "wheel_FR"],
                      "axis": _axis("FL", "FR"), "angle_deg": 30}})
        assert out["ok"], out
        after = cb.call("doc_tree", {"doc_id": doc})
        assert after["revision"] == rev
        assert {c["id"]: c.get("transform")
                for c in after["tree"]["components"]} == poses
        assert all(not c.get("fixed") for c in after["tree"]["components"]
                   if c["name"].startswith("wheel_"))
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_sweep_envelope_takes_the_same_steer_spec(rover):
    """The envelope of a steering sweep needs no dimensional mate either, and it covers
    the whole 0..lock range rather than only the extreme."""
    out = _call("sweep_envelope", {
        "doc_id": rover["doc_id"], "steps": 4, "components": ["wheel_FL"],
        "steer": {"components": ["wheel_FL", "wheel_FR"],
                  "axis": _axis("FL", "FR"), "angle_deg": 45}})
    assert out["ok"], out
    assert out["driver"]["type"] == "steer"
    assert out["driver"]["stop"] == pytest.approx(45.0)
    assert out["mate_id"] is None
    size = out["envelope"]["size"]
    # At 45 deg the disc's lateral half-extent is sin45*R + cos45*(width/2).
    lateral = 2 * (math.sin(math.radians(45)) * WHEEL_DIA / 2 +
                   math.cos(math.radians(45)) * WHEEL_WIDTH / 2)
    assert size[1] == pytest.approx(lateral, rel=2e-3), size
    assert size[1] > WHEEL_WIDTH, "a steer sweep must widen the lateral envelope"
    assert size[2] == pytest.approx(WHEEL_DIA, rel=1e-3), size
    assert len(out["per_step"]) == 4


@pytest.mark.parametrize("hub_angle", [0, 90, -90])
def test_sweep_envelope_carries_nonidentity_wheel_pose_about_kingpin(tmp_path, hub_angle):
    """A world-Z steer preserves every wheel point's height, regardless of hub frame."""
    if not cb.available():
        pytest.skip("libchudware not staged; engine-backed MCP tools unavailable")
    wheel = _part("carried_wheel", [
        cb.feat("cylinder", "Disc", {"radius": cb.dim(260), "height": cb.dim(120)}),
    ], tmp_path)
    hub = _part("carried_hub", [
        cb.feat("cylinder", "Hub", {"radius": cb.dim(30), "height": cb.dim(100)}),
        cb.feat("transform", "Axle", {"rotate": [1, 0, 0], "angle": 90 - hub_angle}),
    ], tmp_path)
    asm = cb.call("doc_new", {"kind": "assembly", "name": "CarriedSteering"})["doc_id"]
    point = [31.0, 558.8, 263.0]
    c, s = math.cos(math.radians(hub_angle)), math.sin(math.radians(hub_angle))
    hub_pose = [1, 0, 0, point[0], 0, c, -s, point[1], 0, s, c, point[2], 0, 0, 0, 1]
    # The wheel's local spin axis is Z, placed on the hub's world -Y axle.
    # A free axle spin must not turn the source bbox's square corners into a
    # fictitious larger wheel before the steering has even begun.
    spin = math.radians(37)
    cs, ss = math.cos(spin), math.sin(spin)
    wheel_pose = [cs, -ss, 0, point[0], 0, 0, -1, point[1],
                  ss, cs, 0, point[2], 0, 0, 0, 1]
    try:
        cb.call("doc_apply_ops", {"doc_id": asm, "with_tess": False, "ops": [
            {"op": "asm_insert_component", "source": {"path": hub}, "name": "Hub",
             "fixed": True, "transform": hub_pose},
            {"op": "asm_insert_component", "source": {"path": wheel}, "name": "Wheel",
             "transform": wheel_pose},
        ]})
        mate = _call("asm_mate", {
            "doc_id": asm, "mate_type": "concentric",
            "a": {"component": "k1", "query": {"of": "face", "surf": "round"}},
            "b": {"component": "k2", "query": {"of": "face", "surf": "round"}},
        })
        assert mate["ok"] and mate["converged"], mate
        cb.call("doc_save", {"doc_id": asm, "path": str(tmp_path / "carried.step+")})
        before = cb.call("doc_tree", {"doc_id": asm})
        static = next(b["bbox"] for b in _call(
            "list_world_bodies", {"doc_id": asm})["bodies"] if b["component"] == "k2")
        out = _call("sweep_envelope", {
            "doc_id": asm, "components": ["Wheel"], "steps": 5,
            "steer": {"components": ["Hub"],
                      "axis": {"point": point, "dir": [0, 0, 1]}, "angle_deg": 35},
        })
        assert out["ok"], out
        assert out["pose_check"]["ok"], out
        assert out["per_step"][0]["components"]["k2"]["min"] == pytest.approx(
            static["min"], abs=1e-5)
        assert out["per_step"][0]["components"]["k2"]["max"] == pytest.approx(
            static["max"], abs=1e-5)
        for frame in out["per_step"]:
            box = frame["components"]["k2"]
            initial = out["per_step"][0]["components"]["k2"]
            assert box["min"][2] == pytest.approx(initial["min"][2], abs=1e-6), frame
            assert box["max"][2] == pytest.approx(initial["max"][2], abs=1e-6), frame
        for frame in out["pose_check"]["frames"]:
            checks = {b["component"]: b for b in frame["bodies"]}
            for cid in ("k1", "k2"):
                assert checks[cid]["axis_point"] == point
                assert checks[cid]["axis_dir"] == [0, 0, 1]
                assert checks[cid]["translation_ok"] and checks[cid]["rotation_ok"]
                assert checks[cid]["invariant_coordinate"] == {"axis": "z", "ok": True}
        assert cb.call("doc_tree", {"doc_id": asm}) == before
    finally:
        cb.call("doc_close", {"doc_id": asm})


def test_turning_radius_is_independent_of_hub_component_frame(tmp_path):
    """Equivalent hub geometry with identity/Rx(±90) frames has the same wheel axes."""
    if not cb.available():
        pytest.skip("libchudware not staged; engine-backed MCP tools unavailable")
    wheel = _part("radius_wheel", [
        cb.feat("cylinder", "Disc", {"radius": cb.dim(260), "height": cb.dim(120)}),
    ], tmp_path)
    radii = []
    for hub_angle in (0, 90, -90):
        hub = _part(f"radius_hub_{hub_angle}", [
            cb.feat("cylinder", "Hub", {"radius": cb.dim(30), "height": cb.dim(100)}),
            cb.feat("transform", "Axle", {"rotate": [1, 0, 0], "angle": 90 - hub_angle}),
        ], tmp_path)
        asm = cb.call("doc_new", {"kind": "assembly", "name": "RadiusFrames"})["doc_id"]
        try:
            c, s = math.cos(math.radians(hub_angle)), math.sin(math.radians(hub_angle))
            ops = []
            for tag, (x, y) in STATIONS.items():
                ops.extend([
                    {"op": "asm_insert_component", "source": {"path": hub},
                     "name": f"Hub_{tag}", "fixed": True,
                     "transform": [1, 0, 0, x, 0, c, -s, y, 0, s, c, 263, 0, 0, 0, 1]},
                    {"op": "asm_insert_component", "source": {"path": wheel},
                     "name": f"Wheel_{tag}", "fixed": False,
                     "transform": [1, 0, 0, x, 0, 0, -1, y, 0, 1, 0, 263, 0, 0, 0, 1]},
                ])
            cb.call("doc_apply_ops", {"doc_id": asm, "ops": ops, "with_tess": False})
            for i, tag in enumerate(STATIONS):
                mate = _call("asm_mate", {
                    "doc_id": asm, "mate_type": "concentric",
                    "a": {"component": f"k{2 * i + 1}", "query": {"of": "face", "surf": "round"}},
                    "b": {"component": f"k{2 * i + 2}", "query": {"of": "face", "surf": "round"}},
                })
                assert mate["ok"] and mate["converged"], mate
            cb.call("doc_save", {"doc_id": asm,
                                "path": str(tmp_path / f"radius_{hub_angle}.step+")})
            out = _call("steering_turning_radius", {
                "doc_id": asm, "steps": 3,
                "steer": {"components": ["Hub_FL", "Hub_FR"],
                          "wheels": ["Wheel_FL", "Wheel_FR"], "angle_deg": 35,
                          "axis": _axis("FL", "FR")},
                "rear_steer": {"components": ["Hub_RL", "Hub_RR"],
                               "wheels": ["Wheel_RL", "Wheel_RR"], "angle_deg": 0,
                               "axis": _axis("RL", "RR")},
            })
            assert out["ok"], out
            assert out["tightest"]["radius_source"] == "wheel axle lines", out
            radii.append(out["tightest"]["kinematic"]["turning_radius_mm"])
        finally:
            cb.call("doc_close", {"doc_id": asm})
    assert radii[1:] == pytest.approx([radii[0], radii[0]], abs=1e-9, rel=0)


_AX_FL = {"point": [1000.0, 800.0, 0.0], "dir": [0, 0, 1]}


@pytest.mark.parametrize("spec,fragment", [
    ({"components": ["wheel_FL"], "angle_deg": 30}, "kingpin axis"),
    ({"components": ["wheel_FL"], "axis": {"point": [0, 0, 0]}, "angle_deg": 30},
     "3-number `point`"),
    ({"components": ["wheel_FL"], "axis": {"point": [0, 0, 0], "dir": [0, 0, 0]},
      "angle_deg": 30}, "zero-length vector"),
    ({"components": ["nope"], "axis": _AX_FL, "angle_deg": 30}, "not found"),
    ({"components": ["wheel_FL"], "axis": _AX_FL, "steer_degrees": 30}, "unknown key"),
    ({"components": ["wheel_FL", "wheel_FR"], "axis": _AX_FL, "angles_deg": [30]},
     "1 angle(s) for 2 component(s)"),
    ({"components": ["wheel_FL"], "axis": _AX_FL, "angle_deg": 120},
     "not a finite angle"),
    ({"components": ["wheel_FL"], "mate_id": "m99", "angle_deg": 30}, "is not a mate"),
    ({"components": ["wheel_FL"], "axis": _AX_FL}, "give the steer angle"),
])
def test_a_steer_spec_that_would_move_nothing_is_refused(rover, spec, fragment):
    """Every one of these silently steered nothing (or lied) in a hand-rolled attempt."""
    out = _call("steering_turning_radius",
                {"doc_id": rover["doc_id"], "steps": 2, "steer": spec})
    assert out["ok"] is False, out
    assert fragment in out["error"], out["error"]


def test_steer_and_a_mate_sweep_are_not_both_accepted(rover):
    """Two different drives in one call is an ambiguity, not a merge."""
    out = _call("steering_turning_radius", {
        "doc_id": rover["doc_id"], "steer_mate_id": "m1", "stop": 30.0,
        "steer": {"components": ["wheel_FL"], "axis": _axis("FL")[0], "angle_deg": 30}})
    assert out["ok"] is False
    assert "one or the other" in out["error"]


# ------------------------------------------------------- the original dimensional path

def test_the_dimensional_mate_path_still_works(rover):
    """Add an angle mate and the classic drive is unchanged: simulate_motion sweeps it and
    the closed-form Ackermann numbers come back off the measured inner steer angle."""
    doc = _reopened(rover)
    try:
        wheel_fl = rover["ids"]["FL"][1]
        m = _call("asm_mate", {
            "doc_id": doc, "mate_type": "angle", "value": 0.0,
            "a": {"component": "k1", "query": {"of": "face", "side": "left"}},
            "b": {"component": wheel_fl,
                  "query": {"of": "face", "surf": "round", "pick": "largest"}}})
        assert m["ok"] and m["converged"], m
        out = _call("steering_turning_radius", {
            "doc_id": doc, "steer_mate_id": m["mate"], "start": 0.0, "stop": 30.0,
            "steps": 3, "wheelbase_mm": WHEELBASE, "track_mm": TRACK})
        assert out["ok"], out
        assert out["mate_id"] == m["mate"]
        assert out["driver"]["type"] == "angle" and out["driver"]["unit"] == "deg"
        assert out["steered_components"] == ["wheel_FL"]
        row = out["tightest"]
        assert row["radius_source"] == "closed-form Ackermann"
        assert row["kinematic"] is None, "one steered wheel yields no axle-line fit"
        # The closed form, evaluated on the angle the sweep actually reached.
        di = math.radians(row["inner_steer_deg"])
        assert row["inner_steer_deg"] == pytest.approx(30.0, abs=0.05)
        assert row["centerline_radius_mm"] == pytest.approx(
            WHEELBASE / math.tan(di) + TRACK / 2, rel=1e-9)
        assert row["inner_wheel_radius_mm"] == pytest.approx(
            WHEELBASE / math.sin(di), rel=1e-9)
        assert out["turning_radius_mm"] == pytest.approx(row["centerline_radius_mm"])
        # Three identical non-steered wheels are not one axle, and the tool says so
        # instead of inventing a wheelbase from their centroid.
        assert any("do not share one longitudinal station" in w
                   for w in out["warnings"]), out["warnings"]
    finally:
        cb.call("doc_close", {"doc_id": doc})


# ------------------------------------------------------- synchronized native joint drives

@pytest.fixture
def motion_joint_chain(tmp_path):
    """An off-origin Z hinge carrying an X hinge: the second drive is not world-fixed."""
    if not cb.available():
        pytest.skip("libchudware not staged; engine-backed MCP tools unavailable")
    part = _part("motion_joint_body", [
        cb.feat("box", "Body", {"length": cb.dim(4), "width": cb.dim(6),
                                "height": cb.dim(8)}),
    ], tmp_path)
    # Native creation mints an independent document without MCP current-doc/reset
    # policy; the module-scoped rover and any other open documents must survive.
    created = cb.call("doc_new", {
        "kind": "assembly", "name": "motion_joint_chain", "resume_if_open": False})
    assert isinstance(created.get("doc_id"), str) and created["doc_id"], created
    doc = created["doc_id"]
    try:
        ids = {}
        for name, point, fixed in (
                ("base", [-20, -40, -10], True),
                ("carrier", [31, 18, 7], False),
                ("rotor", [60, 18, 7], False)):
            added = _call("asm_add_component", {
                "doc_id": doc, "path": part, "name": name, "at": point, "fixed": fixed})
            assert added["ok"], added
            ids[name] = added["component"]
        mates = {}
        for name, reference, moving, axis, point in (
                ("steer", "base", "carrier", [0, 0, 1], [31, 18, 7]),
                ("roll", "carrier", "rotor", [1, 0, 0], [60, 18, 7])):
            added = _call("asm_mate", {
                "doc_id": doc, "mate_type": "angle",
                "a": {"component": ids[reference], "query": {"of": "face", "side": "top"}},
                "b": {"component": ids[moving], "query": {"of": "face", "side": "top"}},
                "value": {"value": 0, "axis": axis, "axis_point": point},
            })
            assert added["ok"] and added["converged"], added
            mates[name] = added["mate"]
        yield {"doc_id": doc, "components": ids, "mates": mates, "directory": tmp_path}
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_multi_driver_motion_carries_joint_frame_and_reuses_checked_start(motion_joint_chain):
    """World placement must equal Rz(steer)*Rx(roll), not two independent world spins."""
    doc = motion_joint_chain["doc_id"]
    ids, mates = motion_joint_chain["components"], motion_joint_chain["mates"]
    before = cb.call("doc_tree", {"doc_id": doc})["tree"]
    # Descendant first deliberately: declaration order is not kinematic dependency order.
    out = _call("simulate_motion", {
        "doc_id": doc, "steps": 3, "loop": True, "check_interference": True, "persist_study": True,
        "drivers": [{"mate_id": mates["roll"], "start": 15, "stop": 75},
                    {"mate_id": mates["steer"], "start": 0, "stop": 30}],
    })
    assert out["ok"], out
    assert out["pose_check"] == {"ok": True, "failed_frames": []}, out["pose_check"]
    # Several drivers: no first-driver scalar poses as the sweep's value.
    assert "mate_id" not in out
    assert out["driver"] == {"steps": 3, "samples": 4, "loop": True}
    assert "first_collision_value" not in out["interference"]
    assert out["interference"]["first_collision_values"] is None
    assert {d["mate_id"]: d["unit"] for d in out["drivers"]} == {
        mates["roll"]: "deg", mates["steer"]: "deg"}
    frames = out["trajectory"]
    assert [f["i"] for f in frames] == [0, 1, 2, 3]
    for frame, steer, roll in zip(frames[:3], (0, 15, 30), (15, 45, 75)):
        assert "value" not in frame
        assert all(check["ok"] is True for check in frame["pose_check"]["bodies"])
        assert frame["driver_values"] == pytest.approx({
            mates["roll"]: roll, mates["steer"]: steer})
        a, b = math.radians(steer), math.radians(roll)
        ca, sa, cbeta, sbeta = math.cos(a), math.sin(a), math.cos(b), math.sin(b)
        poses = {body["component"]: body["transform"] for body in frame["bodies"]}
        assert poses[ids["base"]] == pytest.approx(
            [1, 0, 0, -20, 0, 1, 0, -40, 0, 0, 1, -10, 0, 0, 0, 1], abs=1e-6)
        assert poses[ids["carrier"]] == pytest.approx(
            [ca, -sa, 0, 31, sa, ca, 0, 18, 0, 0, 1, 7, 0, 0, 0, 1], abs=1e-6)
        assert poses[ids["rotor"]] == pytest.approx([
            ca, -sa * cbeta, sa * sbeta, 31 + 29 * ca,
            sa, ca * cbeta, -ca * sbeta, 18 + 29 * sa,
            0, sbeta, cbeta, 7,
            0, 0, 0, 1,
        ], abs=1e-6)
        assert frame["interference_complete"] is True
        assert frame["interference"] is False
    for body in frames[0]["bodies"]:
        assert out["reference_transforms"][body["component"]] == pytest.approx(
            body["transform"], abs=1e-6)
    # Reuse all evidence and both values, not a fabricated fourth solve at scalar start.
    assert frames[-1] == {**frames[0], "i": 3}
    assert out["interference"]["complete"] is True
    assert out["interference"]["frames_checked"] == 3
    assert out["interference"]["pair_failures"] == []
    # The mechanism is untouched; the synchronized drive set is recorded, in call order, as
    # the doc's one Motion study so the GUI can re-play exactly this sweep.
    after = cb.call("doc_tree", {"doc_id": doc})["tree"]
    studies = after.pop("studies")
    before.pop("studies", None)
    assert after == before
    assert [s["id"] for s in studies] == [out["motion_study"]["study_id"]]
    assert studies[0]["motion"]["drivers"] == [
        {"mate_id": mates["roll"], "start": 15.0, "stop": 75.0},
        {"mate_id": mates["steer"], "start": 0.0, "stop": 30.0}]


@pytest.mark.parametrize("invalid", ["duplicate", "suppressed", "nonfinite", "missing_bound"])
def test_multi_driver_motion_refuses_invalid_drive_set(motion_joint_chain, invalid):
    doc = motion_joint_chain["doc_id"]
    mid = motion_joint_chain["mates"]["steer"]
    drivers = [{"mate_id": mid, "start": 0, "stop": 30}]
    if invalid == "duplicate":
        drivers.append({"mate_id": mid, "start": 0, "stop": -30})
    elif invalid == "suppressed":
        cb.call("doc_apply_ops", {"doc_id": doc, "with_tess": False, "ops": [
            {"op": "asm_edit_mate", "id": mid, "suppressed": True}]})
    elif invalid == "nonfinite":
        drivers[0]["stop"] = float("inf")
    else:
        del drivers[0]["start"]
    before = cb.call("doc_tree", {"doc_id": doc})
    out = _call("simulate_motion", {"doc_id": doc, "drivers": drivers, "steps": 2})
    assert out["ok"] is False, out
    assert not out.get("trajectory"), out
    assert cb.call("doc_tree", {"doc_id": doc}) == before


def test_multi_driver_motion_refuses_nondimensional_mate(rover):
    before = cb.call("doc_tree", {"doc_id": rover["doc_id"]})
    out = _call("simulate_motion", {
        "doc_id": rover["doc_id"], "steps": 2,
        "drivers": [{"mate_id": rover["mates"]["FL"], "start": 0, "stop": 30}],
    })
    assert out["ok"] is False, out
    assert not out.get("trajectory"), out
    assert cb.call("doc_tree", {"doc_id": rover["doc_id"]}) == before


def test_multi_driver_motion_missing_geometry_is_not_clearance_evidence(motion_joint_chain):
    doc = motion_joint_chain["doc_id"]
    missing = cb.call("doc_apply_ops", {"doc_id": doc, "with_tess": False, "ops": [{
        "op": "asm_insert_component", "name": "unavailable_guard", "fixed": True,
        "source": {"path": str(motion_joint_chain["directory"] / "absent_guard.step+")},
    }]})
    missing_id = missing["id_map"]["$0"]
    before = cb.call("doc_tree", {"doc_id": doc})
    out = _call("simulate_motion", {
        "doc_id": doc, "steps": 3, "loop": True, "check_interference": True,
        "drivers": [{"mate_id": mid, "start": 0, "stop": 30}
                    for mid in motion_joint_chain["mates"].values()],
    })
    assert out["ok"] is False, out
    assert out["interference"]["complete"] is False
    assert out["interference"]["frames_checked"] == 0
    assert missing_id in {f["component"] for f in out["interference"]["geometry_failures"]}
    assert out["trajectory"] == []
    assert cb.call("doc_tree", {"doc_id": doc}) == before


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-v"]))


# ------------------------------------------------- multi-joint finger: batch insert + digest

@pytest.fixture
def finger(tmp_path):
    """A palm with three chained X-links on +Y hinges, inserted in one batch call."""
    if not cb.available():
        pytest.skip("libchudware not staged; engine-backed MCP tools unavailable")
    palm = _part("finger_palm", [cb.feat("box", "Palm", {
        "length": cb.dim(20), "width": cb.dim(20), "height": cb.dim(10)})], tmp_path)
    link = _part("finger_link", [cb.feat("box", "Link", {
        "length": cb.dim(20), "width": cb.dim(8), "height": cb.dim(8)})], tmp_path)
    doc = cb.call("doc_new", {"kind": "assembly", "name": "finger",
                              "resume_if_open": False})["doc_id"]
    try:
        missing = _call("asm_add_component", {"doc_id": doc, "components": [
            {"path": palm, "name": "palm", "fixed": True},
            {"path": str(tmp_path / "absent.step+"), "name": "ghost"}]})
        assert missing["ok"] is False and missing["index"] == 1, missing
        assert not cb.call("doc_tree", {"doc_id": doc})["tree"].get("components"), \
            "a refused batch inserts nothing"
        both = _call("asm_add_component", {"doc_id": doc, "path": palm,
                                           "components": [{"path": palm}]})
        assert both["ok"] is False and "EITHER" in both["error"], both
        added = _call("asm_add_component", {"doc_id": doc, "components": [
            {"path": palm, "name": "palm", "fixed": True},
            {"path": link, "name": "p1", "at": [20, 0, 0]},
            {"path": link, "name": "p2", "at": [40, 0, 0]},
            {"path": link, "name": "p3", "at": [60, 0, 0]}]})
        assert added["ok"] and added["component_count"] == 4, added
        rows = added["components"]
        assert [r["name"] for r in rows] == ["palm", "p1", "p2", "p3"]
        assert [r["fixed"] for r in rows] == [True, False, False, False]
        assert set(rows[0]) == {"component", "name", "fixed", "placement_source"}
        assert isinstance(added["placement_note"], str)  # once, not per component
        ids = {r["name"]: r["component"] for r in rows}
        mates = {}
        for name, a, b, x in (("j1", "palm", "p1", 10), ("j2", "p1", "p2", 30),
                              ("j3", "p2", "p3", 50)):
            m = _call("asm_mate", {
                "doc_id": doc, "mate_type": "angle",
                "a": {"component": ids[a], "query": {"of": "face", "side": "top"}},
                "b": {"component": ids[b], "query": {"of": "face", "side": "top"}},
                "value": {"value": 0, "axis": [0, 1, 0], "axis_point": [x, 0, 0]}})
            assert m["ok"] and m["converged"], m
            # The same dof fields from the first mate on, explained where they appear.
            assert m["dof"] == m["residual_dof"] + m["driven_dof"], m
            assert m["driven_dof"] == len(mates) + 1 and m["dof_note"], m
            mates[name] = m["mate"]
        assert m["residual_dof"] == 0
        yield {"doc_id": doc, "ids": ids, "mates": mates}
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_multi_driver_sweep_keys_values_and_digest_lists_every_colliding_frame(finger):
    doc, ids, mates = finger["doc_id"], finger["ids"], finger["mates"]
    # The held joint is listed FIRST: nothing may read its constant as the sweep value.
    drivers = [{"mate_id": mates["j3"], "start": 0, "stop": 0},
               {"mate_id": mates["j1"], "start": 0, "stop": 60},
               {"mate_id": mates["j2"], "start": 0, "stop": 45}]
    full = _call("simulate_motion", {"doc_id": doc, "drivers": drivers, "steps": 6,
                                     "detail": "full"})
    assert full["ok"] and full["trajectory_mode"] == "full", full
    assert "mate_id" not in full and set(full["driver"]) == {"steps", "samples", "loop"}
    assert set(full["pose_check"]) == {"ok", "failed_frames"}
    step = full["interference"]["first_collision_step"]
    assert step is not None and "first_collision_value" not in full["interference"]
    assert full["interference"]["first_collision_values"] == \
        full["trajectory"][step]["driver_values"]
    assert set(full["interference"]["first_collision_values"]) == set(mates.values())
    colliding = [f for f in full["trajectory"] if f["interference"] is True]
    assert len(colliding) > 2, "the sweep must collide in middle frames too"
    for frame in full["trajectory"]:
        assert "value" not in frame
        assert frame["driver_values"][mates["j3"]] == 0

    digest = _call("simulate_motion", {"doc_id": doc, "drivers": drivers, "steps": 6,
                                       "detail": "digest"})
    assert digest["ok"] and digest["trajectory_mode"] == "digest", digest
    # "summary" is the word models reach for; it means the digest.
    assert _call("simulate_motion", {"doc_id": doc, "drivers": drivers, "steps": 2,
                                     "detail": "summary"})["trajectory_mode"] == "digest"
    dig = digest["trajectory_digest"]
    assert dig["component_names"] == {v: k for k, v in ids.items()}
    by_i = {f["i"]: f for f in full["trajectory"]}
    for row in dig["frame_rows"]:
        frame = by_i[row["i"]]
        assert "value" not in row and row["driver_values"] == frame["driver_values"]
        if frame["interference"] is True:
            expected = [{"a": h["component_a"], "b": h["component_b"],
                         "overlap_mm3": h["overlap_volume_mm3"]}
                        for h in frame["collision_detail"]]
            assert row["hits"] == expected and row["collisions"] == len(expected), row
            assert all(h["overlap_mm3"] > 0 for h in row["hits"])
        else:
            assert "hits" not in row


def test_angle_mate_value_is_right_handed_rotation_of_b_about_the_axis(finger):
    """+30 deg about +Y turns b (p1) by Ry(+30): its +X end swings toward -Z."""
    doc, ids, mates = finger["doc_id"], finger["ids"], finger["mates"]
    out = _call("simulate_motion", {"doc_id": doc, "mate_id": mates["j1"], "start": 0,
                                    "stop": 30, "steps": 2, "check_interference": False})
    assert out["ok"], out
    last = out["trajectory"][-1]
    assert last["value"] == 30 and out["mate_id"] == mates["j1"]
    pose = next(b["transform"] for b in last["bodies"] if b["component"] == ids["p1"])
    c, s = math.cos(math.radians(30)), math.sin(math.radians(30))
    assert pose[:3] == pytest.approx([c, 0, s], abs=1e-9)
    assert pose[8:11] == pytest.approx([-s, 0, c], abs=1e-9)
    # The tip (x = 30 at rest, hinge at x = 10) lands at z = -20 sin 30.
    tip_z = pose[8] * 10 + pose[10] * 0 + pose[11]
    assert tip_z == pytest.approx(-10.0, abs=1e-6)


def test_query_geometry_on_an_assembly_names_each_faces_component(finger):
    doc, ids = finger["doc_id"], finger["ids"]
    out = _call("query_geometry", {"doc_id": doc, "query": {"of": "face", "surf": "flat",
                                                            "parallel": "x"}})
    assert out["ok"], out
    by_component: dict = {}
    for match in out["matches"]:
        by_component.setdefault(match["component"], []).append(match)
        assert match["component_name"] in ids
        assert ids[match["component_name"]] == match["component"]
        assert isinstance(match["body"], int) and isinstance(match["topo"], int)
        assert isinstance(match["owner_feature"], str) and match["owner_feature"], match
    # Every link's two +-X end faces are reported under its own id.
    assert set(by_component) == set(ids.values())
    assert all(len(rows) == 2 for rows in by_component.values()), by_component


def test_editing_a_joint_in_world_coordinates_preserves_its_local_pin(finger):
    doc, mid = finger["doc_id"], finger["mates"]["j2"]

    def stored():
        mates = cb.call("doc_tree", {"doc_id": doc})["tree"]["mates"]
        return next(m["value"] for m in mates if m["id"] == mid)

    # p1 is translated 20 mm. The original world point x=30 is x=10 locally.
    before = stored()
    assert before["axis_point"] == pytest.approx([10, 0, 0])
    for frame, x in [(None, 30), ("local", 10)]:
        op = {"op": "asm_edit_mate", "id": mid,
              "value": {"axis": [0, 1, 0], "axis_point": [x, 0, 0], "value": 0}}
        if frame:
            op["axis_frame"] = frame
        reply = _call("add_features", {"doc_id": doc, "ops": [op]})
        assert reply["ok"], reply
        assert stored()["axis_point"] == pytest.approx(before["axis_point"])
        assert stored()["axis"] == pytest.approx(before["axis"])
    motion = _call("simulate_motion", {"doc_id": doc, "mate_id": mid,
                                       "start": 0, "stop": -105, "steps": 25,
                                       "check_interference": False})
    assert motion["ok"] and motion["pose_check"]["ok"], motion
