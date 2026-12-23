"""NX journal export: the plan -> NXOpen journal writer, checked without NX.

Golden journals pin the generated code for representative parts; every journal must compile;
and a recording stub of the NXOpen API (nxopen_stub) runs them end to end, checking the calls,
their arguments and their order, the per-feature fallback to the exact STEP and the final
self-check report. None of this runs real NX.
"""

import json
import math
import os
from pathlib import Path

import pytest

from services.nx_export import nxopen_stub
from services.nx_export.journal import (LIB_BEGIN, LIB_END, journal_text, to_nx, unwritten,
                                        write_journal)
from services.sw_export.plan import build_plan, to_sw

GOLDEN = Path(__file__).with_name("golden")


def _dim(v):
    return {"value": v, "expr": None}


def _sketch(fid, plane, ents, name=None):
    return {"id": fid, "type": "sketch", "name": name or f"Sketch{fid}",
            "params": {"entities": ents, "constraints": []}, "refs": {"plane": plane}}


def _rect(x0, y0, x1, y1):
    pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    return [{"type": "line", "p1": list(pts[i]), "p2": list(pts[(i + 1) % 4])}
            for i in range(4)]


def _profile(sid):
    return {"profile": [{"kind": "region", "sketch": sid, "centroid": [0, 0]}]}


# A bracket: sketch + extrude + through cut + fillet + linear pattern + chamfer + hole + mirror.
BRACKET = [
    _sketch("f1", "plane.top", _rect(0, 0, 60, 40), "Base sketch"),
    {"id": "f2", "type": "extrude", "name": "Base", "refs": _profile("f1"),
     "params": {"mode": "boss", "end": "blind", "depth": _dim(10)}},
    _sketch("f3", "plane.top", [{"type": "circle", "center": [10, 10], "radius": 3}],
            "Slot sketch"),
    {"id": "f4", "type": "extrude", "name": "Bolt hole", "refs": _profile("f3"),
     "params": {"mode": "cut", "end": "through_all"}},
    {"id": "f5", "type": "linear_pattern", "name": "Hole row",
     "refs": {"features": ["f4"], "dir1": "axis.x"},
     "params": {"count1": 3, "spacing1": _dim(20)}},
    {"id": "f6", "type": "fillet", "name": "Round", "params": {"radius": _dim(2)},
     "refs": {"edges": []}},
    {"id": "f7", "type": "chamfer", "name": "Bevel", "params": {"length": _dim(1)},
     "refs": {"edges": []}},
    {"id": "f8", "type": "hole", "name": "Counterbore",
     "params": {"style": "cbore", "standard": "custom", "diameter": 5, "end": "blind",
                "depth": 6, "positions": [[0, 0]]},
     "refs": {"face": {"of": "face", "side": "top"}}},
    {"id": "f9", "type": "mirror", "name": "Mirror row",
     "refs": {"features": ["f8"], "plane": "plane.right"}, "params": {}},
]
BRACKET_EDGES = {"f6": [[0, 0, 5], [60, 0, 5]], "f7": [[30, 0, 10]]}
# The counterbore: a dia 5 bore 6 deep and a dia 9 pocket 5 deep, mouth at (40, 25, 10).
BRACKET_BORES = {"f8": [
    {"centroid": [40, 25, 7], "dir": [0, 0, -1], "radius": 2.5, "area": 2 * math.pi * 2.5 * 6},
    {"centroid": [40, 25, 7.5], "dir": [0, 0, -1], "radius": 4.5,
     "area": 2 * math.pi * 4.5 * 5}]}
BRACKET_MASS = {"volume_mm3": 23000.0, "com": [30.0, 20.0, 5.0], "body_count": 1}

# A knob: arc + spline profile revolved, a grip cut down from its top patterned round the
# axis, shelled from the bottom.
KNOB = [
    _sketch("f1", "plane.front", [
        {"type": "line", "p1": [0, 0], "p2": [20, 0]},
        {"type": "arc", "center": [20, 5], "radius": 5, "start": -90, "end": 90, "ccw": True},
        {"type": "spline", "points": [[20, 10], [12, 14], [6, 15], [0, 15]]},
        {"type": "line", "p1": [0, 15], "p2": [0, 0]},
        {"type": "line", "construction": True, "p1": [0, 0], "p2": [0, 10]}], "Profile"),
    {"id": "f2", "type": "revolve", "name": "Body", "refs": _profile("f1"),
     "params": {"angle": 360}},
    dict(_sketch("f3", "plane.top", _rect(22, -1, 30, 1), "Grip sketch"),
         params={"entities": _rect(22, -1, 30, 1), "offset": _dim(15)}),
    {"id": "f4", "type": "extrude", "name": "Grip", "refs": _profile("f3"),
     "params": {"mode": "cut", "end": "blind", "depth": _dim(4), "flip": True}},
    {"id": "f5", "type": "circular_pattern", "name": "Grips",
     "refs": {"features": ["f4"], "axis": "axis.z"}, "params": {"count": 8}},
    {"id": "f6", "type": "shell", "name": "Hollow", "params": {"thickness": _dim(1.5)},
     "refs": {"remove": [{"of": "face", "side": "bottom"}]}},
]
KNOB_MASS = {"volume_mm3": 9000.0, "com": [0.0, 0.0, 6.0], "body_count": 1}


def _plan(features, edges=None, bores=None, mass=None, name="part"):
    return build_plan(features, name=name, edge_points=lambda fid: (edges or {}).get(fid, []),
                      expected=mass, hole_bores=lambda fid: (bores or {}).get(fid, [])).as_dict()


def _generated(text: str) -> str:
    """A journal without its (verbatim) library: what the golden files pin."""
    i, j = text.index(LIB_BEGIN), text.index(LIB_END)
    j = text.index("\n", j) + 1
    return text[:i] + "# <journal_lib.py>\n" + text[j:]


@pytest.mark.parametrize("name,features,edges,bores,mass", [
    ("bracket", BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS),
    ("knob", KNOB, None, None, KNOB_MASS),
])
def test_generated_journal_matches_the_golden_file(name, features, edges, bores, mass):
    plan = _plan(features, edges, bores, mass, name)
    assert plan["unsupported"] == [] and unwritten(plan) == []
    text = _generated(journal_text(plan, name, f"{name}.step"))
    golden = GOLDEN / f"{name}.nx.py"
    if os.environ.get("CHUDWARE_UPDATE_GOLDEN"):
        golden.write_text(text, encoding="utf-8", newline="\n")
    assert text == golden.read_text(encoding="utf-8")


@pytest.mark.parametrize("features,edges,bores,mass", [
    (BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS), (KNOB, None, None, KNOB_MASS)])
def test_every_journal_is_valid_python(features, edges, bores, mass):
    text = journal_text(_plan(features, edges, bores, mass), "p", "p.step")
    compile(text, "p.nx.py", "exec")
    compile(journal_text(_plan(features, edges, bores, mass), "p", "p.step",
                         body_only="loft L: no NX export"), "p.nx.py", "exec")


def test_nx_axes_are_the_engines():
    engine = [1.5, -2.5, 3.5]
    assert to_nx(to_sw(engine)) == engine


# -- the journal under the recording NXOpen stub -------------------------------------------
@pytest.fixture()
def nx():
    w = nxopen_stub.install()
    yield w
    nxopen_stub.uninstall()


def _run(tmp_path, plan, stem="part", step=True):
    if step:
        (tmp_path / f"{stem}.step").write_text("ISO-10303-21;")
    path = write_journal(plan, str(tmp_path / f"{stem}.nx.py"), fallback_step=f"{stem}.step")
    nxopen_stub.run_journal(path)
    return json.loads((tmp_path / f"{stem}.report.json").read_text(encoding="utf-8"))


def _names(log):
    return [e[0] for e in log]


def _bracket_world(nx):
    nx.edges = [[0, 0, 5], [60, 0, 5], [30, 0, 10], [5, 5, 5]]
    nx.faces = [([0, 0, 10], [0, 0, 1], [0, 0, 10, 60, 40, 10])]
    nx.mass = lambda bodies: (23000.0, (30.0, 20.0, 5.0))


def test_bracket_journal_builds_every_feature_in_order(nx, tmp_path):
    _bracket_world(nx)
    rep = _run(tmp_path, _plan(BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS))
    assert rep["fidelity"] == "feature_tree" and rep["verified"] is True, rep
    assert rep["built_features"] == rep["expected_features"] == 7
    assert rep["nx_feature_count"] == 7 and rep["body_count"] == 1
    assert rep["checks"] == {"volume": True, "centre_of_mass": True, "body_count": True}
    commits = [n for n in _names(nx.log) if n.endswith(".CommitFeature")]
    assert commits == ["ExtrudeBuilder.CommitFeature", "ExtrudeBuilder.CommitFeature",
                       "PatternFeatureBuilder.CommitFeature", "EdgeBlendBuilder.CommitFeature",
                       "ChamferBuilder.CommitFeature", "HolePackageBuilder.CommitFeature",
                       "MirrorBuilder.CommitFeature"]
    log = nx.log
    # Each sketch is drawn and closed before the feature that uses it.
    first_extrude = _names(log).index("CreateExtrudeBuilder")
    assert _names(log)[:first_extrude].count("Sketch.AddGeometry") == 4
    assert ("Sketch.Deactivate", 4) in log[:first_extrude]
    # The base is a new body, the cut subtracts from it, through all both ways.
    types = [e[1].name for e in log if e[0] == "BooleanOperation.Type"]
    assert types == ["Create", "Subtract", "Subtract"]
    trims = [e[1].name for e in log if e[0] == "Extend.TrimType"]
    assert trims == ["Value", "Value", "ThroughAll", "ThroughAll"]
    # The pattern repeats the cut 3 times 20 mm along +X.
    assert ("CreateDirection", [1.0, 0.0, 0.0]) in log
    assert ("EdgeBlendBuilder.AddChainset", "2.0") in log
    assert ("HolePosition.AddSmartPoint", [40.0, 25.0, 10.0]) in log
    assert _names(log)[-1] == "Part.Save"


def test_a_feature_nx_refuses_falls_back_to_the_exact_solid(nx, tmp_path):
    _bracket_world(nx)
    nx.refuse = {"EdgeBlendBuilder"}
    rep = _run(tmp_path, _plan(BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS))
    assert rep["fidelity"] == "imported_body" and rep["failed_step"] == "blend Round"
    assert "NX refused Round" in rep["feature_error"]
    assert rep["built_features"] == 3 and rep["verified"] is True
    names = _names(nx.log)
    assert names.index("Part.Close") < names.index("Step242Importer.Commit") < \
        names.index("Part.Save")
    assert ("Step242Importer.Commit", str(tmp_path / "part.step")) in nx.log
    assert "ChamferBuilder.CommitFeature" not in names   # nothing after the failure


def test_a_rebuild_that_does_not_match_is_replaced_by_the_exact_solid(nx, tmp_path):
    _bracket_world(nx)
    calls = []

    def mass(bodies):   # the feature rebuild is 5 % light; the imported solid is exact
        calls.append(1)
        return (21850.0 if len(calls) == 1 else 23000.0), (30.0, 20.0, 5.0)
    nx.mass = mass
    rep = _run(tmp_path, _plan(BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS))
    assert rep["fidelity"] == "imported_body" and rep["failed_step"] == "verify"
    assert "volume" in rep["feature_error"] and rep["verified"] is True


def test_a_missing_step_is_reported_not_hidden(nx, tmp_path):
    _bracket_world(nx)
    nx.refuse = {"ExtrudeBuilder"}
    rep = _run(tmp_path, _plan(BRACKET, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS), step=False)
    assert rep["ok"] is False and rep["fidelity"] == "failed"
    assert "part.step is not beside the journal" in rep["error"]


def test_a_cut_that_removes_nothing_is_rebuilt_the_other_way(nx, tmp_path):
    nx.faces = [([0, 0, 10], [0, 0, 1], [0, 0, 10, 60, 40, 10])]
    vols = iter([24000.0, 24000.0, 23000.0, 23000.0])
    nx.mass = lambda bodies: (next(vols, 23000.0), (30.0, 20.0, 5.0))
    feats = BRACKET[:3] + [{"id": "f4", "type": "extrude", "name": "Pocket",
                            "refs": _profile("f3"),
                            "params": {"mode": "cut", "end": "blind", "depth": _dim(3)}}]
    rep = _run(tmp_path, _plan(feats, mass=BRACKET_MASS))
    assert rep["fidelity"] == "feature_tree", rep
    dirs = [e[1] for e in nx.log if e[0] == "CreateDirection"]
    assert dirs[-2:] == [[0.0, 0.0, 1.0], [0.0, 0.0, -1.0]]
    assert ("UndoToMark", "Pocket") in nx.log


def test_knob_journal_revolves_patterns_and_shells(nx, tmp_path):
    nx.faces = [([0, 0, 0], [0, 0, -1], [-25, -25, 0, 25, 25, 0])]
    nx.mass = lambda bodies: (9000.0, (0.0, 0.0, 6.0))
    rep = _run(tmp_path, _plan(KNOB, mass=KNOB_MASS))
    assert rep["fidelity"] == "feature_tree" and rep["verified"] is True, rep
    log = nx.log
    # plane.front's sketch: the centerline (engine Z) becomes the revolve axis.
    assert ("CreateAxis", [0.0, 0.0, 0.0], [0.0, 0.0, 10.0]) in log
    assert ("StudioSplineBuilderEx.Commit", 4) in log
    # The grip cut is flipped (down into the knob) and the pattern steps 45 degrees.
    assert ("CreateDirection", [0.0, 0.0, -1.0]) in log
    assert ("CreateAxis", [0.0, 0.0, 0.0], [0.0, 0.0, 1.0]) in log
    assert ("ShellBuilder.ReverseDirection", False) in log


def test_body_only_journal_imports_the_exact_solid(nx, tmp_path):
    nx.mass = lambda bodies: (23000.0, (30.0, 20.0, 5.0))
    (tmp_path / "part.step").write_text("ISO-10303-21;")
    path = write_journal(_plan(BRACKET[:2], mass=BRACKET_MASS), str(tmp_path / "part.nx.py"),
                         fallback_step="part.step", body_only="loft L: no NX export yet")
    nxopen_stub.run_journal(path)
    rep = json.loads((tmp_path / "part.report.json").read_text(encoding="utf-8"))
    assert rep["fidelity"] == "imported_body" and rep["verified"] is True
    assert rep["feature_error"] == "loft L: no NX export yet"
    assert "CreateExtrudeBuilder" not in _names(nx.log)


# -- the planner's hole steps --------------------------------------------------------------
def _hole(style, **params):
    return {"id": "f2", "type": "hole", "name": "H",
            "params": {"style": style, "diameter": 4, "end": "through_all", **params},
            "refs": {"face": {"of": "face", "side": "top"}}}


def _box():
    return [_sketch("f0", "plane.top", _rect(0, 0, 20, 20)),
            {"id": "f1", "type": "extrude", "name": "B", "refs": _profile("f0"),
             "params": {"depth": _dim(10)}}]


def _bore(c, r, length, d=(0, 0, -1)):
    return {"centroid": list(c), "dir": list(d), "radius": r,
            "area": 2 * math.pi * r * length}


def test_hole_mouths_come_from_the_bores_on_the_model():
    bores = [_bore([5, 5, 5], 2, 10), _bore([15, 5, 5], 2, 10, d=(0, 0, 1))]
    plan = _plan(_box() + [_hole("simple", positions=[[-5, -5], [5, -5]])],
                 bores={"f2": bores})
    step = plan["steps"][-1]
    assert step["op"] == "hole" and step["diameter"] == pytest.approx(4)
    assert [to_nx(p["point"]) for p in step["positions"]] == [
        pytest.approx([5, 5, 10]), pytest.approx([15, 5, 10])]
    assert to_nx(step["positions"][1]["dir"]) == pytest.approx([0, 0, -1])
    assert step["body"] == {"mode": "cut", "target": None}


def test_countersink_mouth_and_cone_match_the_engine_tool():
    # Engine csink tool: cone of base radius 4 (csink_d 8) at 0.05 above the face, height
    # 4/tan(45) + 0.05; the dia 4 bore starts where the cone narrows to radius 2.
    cone_h = 4.0 + 0.05
    bore_top = 10 + 0.05 - cone_h * (1 - 2 / 4)
    bore = _bore([5, 5, (bore_top + 0) / 2], 2, bore_top)
    step = _plan(_box() + [_hole("csink")], bores={"f2": [bore]})["steps"][-1]
    assert to_nx(step["positions"][0]["point"]) == pytest.approx([5, 5, 10])
    assert step["csink_d"] == pytest.approx(8 * (1 - 0.05 / cone_h))
    assert step["csink_angle"] == pytest.approx(math.degrees(2 * math.atan(4 / cone_h)))


def test_a_picked_face_sets_the_mouth_plane_and_the_drill_side():
    face = {"kind": "face", "surf": "plane", "centroid": [10, 0, 5], "axis": [0, 1, 0]}
    bore = _bore([10, 4, 5], 1.5, 8, d=(0, -1, 0))
    feat = _hole("simple", end="blind", depth=8)
    feat["refs"] = {"face": face}
    step = _plan(_box() + [feat], bores={"f2": [bore]})["steps"][-1]
    assert to_nx(step["positions"][0]["point"]) == pytest.approx([10, 0, 5])
    assert to_nx(step["positions"][0]["dir"]) == pytest.approx([0, 1, 0])
    assert step["depth"] == 8 and step["tip_angle"] == 0


def test_a_hole_whose_bores_cannot_be_read_is_unsupported():
    plan = _plan(_box() + [_hole("simple", positions=[[0, 0], [1, 1]])],
                 bores={"f2": [_bore([5, 5, 5], 2, 10)]})
    assert [u["id"] for u in plan["unsupported"]] == ["f2"]
    plan = _plan(_box() + [_hole("simple")])
    assert "could not read" in plan["unsupported"][0]["reason"]


def test_the_solidworks_plan_still_refuses_holes():
    plan = build_plan(_box() + [_hole("simple")], name="p").as_dict()
    assert plan["unsupported"][0]["reason"] == "feature type 'hole' has no SolidWorks export yet"


def test_steps_without_an_nx_writer_are_unsupported():
    loft = {"op": "loft", "id": "f9", "name": "L", "sections": [], "body": {}}
    rows = unwritten({"steps": [{"op": "sketch3"}, loft]})
    assert rows == [{"id": "f9", "name": "L", "type": "loft",
                     "reason": "loft has no NX journal export yet"}]
    with pytest.raises(ValueError):
        journal_text({"steps": [loft]}, "p")


def test_text_from_the_file_stays_inside_comments_and_strings():
    import ast
    evil = 'x"""\nINJECTED = 1\r\nINJECTED = 1\u2028\x85INJECTED = 1\\'
    features = [dict(f, name=evil + f["name"]) for f in BRACKET]
    text = journal_text(_plan(features, BRACKET_EDGES, BRACKET_BORES, BRACKET_MASS, evil), evil, evil, evil)
    names = {n.id for n in ast.walk(ast.parse(text)) if isinstance(n, ast.Name)}
    assert "INJECTED" not in names
