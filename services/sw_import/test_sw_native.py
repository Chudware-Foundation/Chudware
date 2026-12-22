"""The native SolidWorks feature-tree reader against what SolidWorks itself reports.

``testdata/corpora/sw_fixtures/com_oracle.json`` is SolidWorks 2026's own COM reading of the fixture
parts (``tools/sw_oracle/com_dump.py``); ``provenance/`` holds each part's body provenance as
the native import writes it. No SolidWorks is needed to run these.
"""
from __future__ import annotations

import json
import math
import os
import struct
import tracemalloc
import zlib
from pathlib import Path

import pytest

from services.sw_import import sw_container, sw_native
from services.sw_import.sw_translate import translate
from tools.sw_oracle.compare import compare_part

FIXTURES = Path(os.environ.get("CHUDWARE_SW_FIXTURES")
                or Path(__file__).resolve().parents[2] / "testdata" / "corpora" / "sw_fixtures")
ORACLE = json.loads((FIXTURES / "com_oracle.json").read_text(encoding="utf-8"))["parts"]


def _read(name: str):
    return sw_native.extract_part_native(str(FIXTURES / name),
                                         FIXTURES / "provenance" / f"{Path(name).stem}.json")


@pytest.mark.parametrize("name", sorted(ORACLE))
def test_native_tree_matches_solidworks(name):
    part = _read(name)
    misses = {field: [d for ok, d in rows if not ok]
              for field, rows in compare_part(ORACLE[name], part).items()}
    assert not {k: v for k, v in misses.items() if v}, misses
    assert not part.unsupported, part.unsupported


@pytest.mark.parametrize("name", sorted(ORACLE))
def test_native_tree_translates_without_gaps(name):
    t = translate(_read(name))
    assert t["ops"] and not t["unsupported"], t["unsupported"]


def test_without_provenance_body_derived_features_are_reported():
    part = sw_native.extract_part_native(str(FIXTURES / "fillet_box.SLDPRT"))
    fillet = part.by_name["Fillet1"]
    assert fillet.params["radius"] == 3.0
    assert [u.sw_name for u in part.unsupported] == ["Fillet1"]


def test_sketch_relations_reference_sketch_entities():
    sk = _read("asym_front.SLDPRT").by_name["Sketch1"]
    ids = {e.id for e in sk.entities}
    assert sk.constraints
    for c in sk.constraints:
        assert {r.split(".")[0] for r in c.refs} <= ids, c


def test_parameters_read_counts_and_lengths():
    part = _read("linpat_holes.SLDPRT")
    lp = part.by_name["LPattern1"].params
    assert (lp["count1"], lp["spacing1"], lp["dir1_model"]) == (4, 20.0, [1.0, 0.0, 0.0])
    assert part.by_name["LPattern1"].params["seed_names"] == ["Cut-Extrude1"]


def test_hole_groups_split_by_spec_and_entry_plane():
    from services.sw_import.sw_translate import _hole_groups
    h = {"direction": [0.0, 0.0, 1.0], "style": "simple", "diameter": 3.0, "end": "through_all"}
    holes = [{**h, "entry": [0, 0, -8]}, {**h, "entry": [10, 0, -8]},
             {**h, "entry": [0, 10, -2]}, {**h, "diameter": 4.0, "entry": [5, 5, -8]}]
    groups = _hole_groups(holes)
    assert [len(e) for _, e in groups] == [2, 1, 1]
    assert groups[0][1] == [[0, 0, -8], [10, 0, -8]]


def test_tilted_sketch_turns_into_the_engine_plane_axes():
    import math
    from services.sw_import.sw_feature_import import SWFeature
    from services.sw_import.sw_translate import _tilted_plane, _turn_entity
    # A sketch plane tilted 30 deg about model X, through model (0, 5, 0): its x axis is model X.
    c, s = math.cos(math.radians(30)), math.sin(math.radians(30))
    sx, sy, n = [1, 0, 0], [0, c, s], [0, -s, c]
    rot = [sx[0], sy[0], n[0], sx[1], sy[1], n[1], sx[2], sy[2], n[2]]
    o = [0, 5, 0]
    trans = [-sum(o[i] * rot[3 * i + j] for i in range(3)) for j in range(3)]
    f = SWFeature("Sketch9", "ProfileFeature", "sketch")
    f.plane = {"principal": None, "rot": rot, "trans_mm": trans}
    origin, normal, turn = _tilted_plane(f)
    assert origin == [0.0, 0.0, 5.0]
    assert normal == pytest.approx([0.0, -c, -s])
    assert turn == pytest.approx(0.0, abs=1e-9)
    # A sketch whose x axis is model Y-ish is turned by 90 deg: (1, 0) lands on (0, 1).
    rot2 = [sy[0], -sx[0], n[0], sy[1], -sx[1], n[1], sy[2], -sx[2], n[2]]
    f.plane = {"principal": None, "rot": rot2, "trans_mm": trans}
    _, _, turn2 = _tilted_plane(f)
    assert turn2 == pytest.approx(90.0)
    assert _turn_entity({"type": "line", "p1": [1, 0], "p2": [0, 0]}, turn2)["p1"] == \
        pytest.approx([0.0, 1.0])


def test_relations_the_coordinates_violate_are_dropped_and_point_on_curve_is_point_on():
    from services.sw_import.sw_feature_import import SWConstraint, SWEntity, SWFeature
    from services.sw_import.sw_translate import _sketch_ops
    f = SWFeature("Sketch1", "ProfileFeature", "sketch")
    # The top plane, its sketch axes as SolidWorks stores them (model axes).
    f.plane = {"principal": "top", "rot": [1, 0, 0, 0, 0, 1, 0, -1, 0], "trans_mm": [0, 0, 0]}
    f.entities = [SWEntity("e0", "line", False, {"p1": [0.0, 0.0], "p2": [10.0, 0.0]}),
                  SWEntity("e1", "line", False, {"p1": [20.0, 0.0], "p2": [20.0, 5.0]})]
    f.constraints = [SWConstraint("horizontal", ["e0"]),
                     SWConstraint("horizontal", ["e1"]),        # e1 is vertical: misread
                     SWConstraint("coincident", ["e0", "e1.p1"]),
                     SWConstraint("midpoint", ["e0", "e1.p2"])]  # not e0's midpoint: misread
    unsupported: list = []
    ops, k = _sketch_ops(f, 0, unsupported)
    cons = ops[k]["feature"]["params"]["constraints"]
    assert [(c["type"], c["refs"]) for c in cons] == [
        ("horizontal", ["e0"]), ("point_on", ["e1.p1", "e0"])]
    assert any("2 relation(s) dropped" in u.reason and u.severity == "degraded"
               for u in unsupported)


def test_imported_bodies_become_an_import_turned_z_up():
    from services.sw_import.sw_feature_import import SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)
    part.features = [SWFeature("Imported1", "Imported", "imported",
                               params={"local_body": 0, "in_part": False})]
    ops = translate(part)["ops"]
    assert ops[0]["sw_local_body"] == 0 and ops[0]["sw_in_part"] is False
    assert ops[0]["feature"]["type"] == "import"
    assert ops[1]["feature"]["type"] == "transform"
    assert ops[1]["feature"]["params"] == {"body": "$0", "angle": 90.0, "axis": [1.0, 0.0, 0.0]}


def test_a_whole_imported_body_beside_other_features_is_blocking():
    from services.sw_import.sw_feature_import import SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)
    part.features = [SWFeature("Imported1", "Imported", "imported",
                               params={"local_body": 0, "in_part": True}),
                     SWFeature("Cut-Extrude1", "ICE", "cut")]
    sw_native._check_imported(part)
    assert [(u.sw_name, u.severity) for u in part.unsupported] == [("Imported1", "blocking")]
    part.features.pop()
    part.unsupported.clear()
    sw_native._check_imported(part)
    assert not part.unsupported


def test_an_open_profile_cut_is_closed_around_the_side_its_walls_face():
    from types import SimpleNamespace
    from services.sw_import.sw_feature_import import SWEntity, SWFeature
    sk = SWFeature("Sketch2", "ProfileFeature", "sketch")
    sk.plane = {"rot": [1, 0, 0, 0, 1, 0, 0, 0, 1], "trans_mm": [0, 0, 0]}   # the XY plane
    sk.entities = [SWEntity("e0", "line", False, {"p1": [-10.0, 0.0], "p2": [0.0, 0.0]}),
                   SWEntity("e1", "line", False, {"p1": [0.0, 0.0], "p2": [10.0, 2.0]})]
    assert sw_native._open_chain(sk) == [(-10.0, 0.0), (0.0, 0.0), (10.0, 2.0)]
    # The cut's wall faces -Y: the material below the chain is what it removes.
    wall = {"surface": {"type": "plane"}, "records": [{"feature": 9}], "normal": [0, -1, 0],
            "sample_mm": [0, 0, 0]}
    geo = SimpleNamespace(faces={1: wall, 2: {**wall, "records": [], "sample_mm": [5, 5, 5]}})
    assert sw_native._close_open_cut(sk, geo, 9)
    assert sw_native._open_chain(sk) is None       # closed now
    far_line = sk.entities[-2].data
    assert far_line["p1"][1] < -100 and far_line["p2"][1] < -100


def test_a_draft_becomes_one_engine_draft_per_sense():
    from services.sw_import.sw_feature_import import SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)
    part.features = [SWFeature("Draft1", "Draft", "draft", params={
        "angle_deg": 15.0, "pull": [0.0, 0.0, 1.0], "neutral_point": [1.0, 2.0, 3.0],
        "walls": [{"point": [0.0, 5.0, 3.0], "toward_pull": True},
                  {"point": [0.0, -5.0, 3.0], "toward_pull": False}]})]
    ops = translate(part)["ops"]
    assert [o["feature"]["params"]["angle"]["value"] for o in ops] == [15.0, -15.0]
    assert ops[0]["feature"]["params"]["pull_dir"] == [0.0, -1.0, 0.0]      # Y-up -> Z-up
    assert ops[0]["feature"]["refs"]["neutral"]["near"] == [1.0, -3.0, 2.0]
    assert [len(o["feature"]["refs"]["faces"]) for o in ops] == [1, 1]


def test_a_sweep_reads_its_profile_then_path_from_the_record():
    import struct
    from services.sw_import.sw_feature_import import SWEntity, SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)
    for kid, name in ((13, "Sketch1"), (17, "Sketch2")):
        sk = SWFeature(name, "ProfileFeature", "sketch")
        sk.plane = {"principal": "top", "rot": [1, 0, 0, 0, 0, 1, 0, -1, 0], "trans_mm": [0, 0, 0]}
        sk.entities = [SWEntity("e0", "circle", False, {"center": [0.0, 0.0], "radius": 1.0})]
        sk.kw_id = kid
        part.features.append(sk)
    ref = lambda i: b"\0" * 8 + b"\xa0\x41\0\0" + struct.pack("<I", i) + b"\x3a\xee\xa3\x40"  # noqa: E731
    f = SWFeature("Sweep1", "SweepCut", "sweep")
    assert sw_native._sweep(f, b"junk" + ref(17) + ref(13), part) is None
    assert f.params == {"mode": "cut", "profile": "Sketch2", "path": "Sketch1"}
    part.features.append(f)
    part.by_name = {x.sw_name: x for x in part.features}
    ops = translate(part)["ops"]
    assert ops[-1]["feature"]["type"] == "sweep"
    assert ops[-1]["feature"]["refs"]["path"] == "$0"


def _shaft_geometry():
    """A bore of radius 3.556 up Y, its bottom edge chamfered 1.778 across the bottom face and
    2.54 up the bore (a cone), as the body provenance gives it."""
    rec = lambda feat, tag=1: [{"feature": feat, "tag": tag, "index": [0]}]  # noqa: E731
    faces = [
        {"id": 1, "records": rec(5), "neighbours": [3],
         "surface": {"type": "plane", "origin": [3.556, 0, 0], "normal": [0, -1, 0]}},
        {"id": 2, "records": rec(5), "neighbours": [3],
         "surface": {"type": "cylinder", "origin": [0, 0, 0], "axis": [0, -1, 0],
                     "radius": 3.556}},
        {"id": 3, "records": rec(9, 72), "neighbours": [1, 2],
         "surface": {"type": "cone", "origin": [0, 2.54, 0], "axis": [0, -1, 0],
                     "radius": 3.556, "half_angle": 0.610725964389}},
        {"id": 4, "records": rec(7), "neighbours": [],
         "surface": {"type": "plane", "origin": [0, 0, 0], "normal": [0, 0, 1]}},
    ]
    edges = [{"faces": [3, 1], "midpoint_chord_mm": [5.334, 0.0, 0.0]},
             {"faces": [3, 2], "midpoint_chord_mm": [3.556, 2.54, 0.0]},
             {"faces": [4], "midpoint_chord_mm": [1.0, 2.0, -4.0]},
             {"faces": [4], "midpoint_chord_mm": [1.0, 2.0, 4.0]}]
    return sw_native.Geometry({"faces": faces, "edges": edges}, {})


def test_an_unequal_chamfer_measures_its_distance_on_the_face_it_cuts_back_by_it():
    geo = _shaft_geometry()
    d, angle, ref = geo.chamfer_setbacks(9, 1.778, 2.54)
    assert d == 1.778 and abs(angle - 55.008) < 1e-3
    assert abs(ref[1]) < 1e-9 and 3.556 < ref[0] < 5.334           # on the bottom face
    assert geo.chamfer_setbacks(9, 2.54, 1.778)[2][1] > 0           # swapped: up the bore
    assert geo.chamfer_setbacks(9, 1.778, 3.0) is None              # no face fits


def test_a_through_all_cut_whose_faces_cross_its_sketch_plane_goes_both_ways():
    geo = _shaft_geometry()
    assert geo.both_sides(7, [0, 0, 0], [0, 0, 1])
    assert not geo.both_sides(7, [0, 0, -5], [0, 0, 1])


def test_a_revolve_turns_about_the_centerline_on_its_faces_axis():
    from services.sw_import.sw_feature_import import SWEntity, SWFeature
    geo = _shaft_geometry()
    sk = SWFeature("Sketch1", "ProfileFeature", "sketch")
    sk.plane = {"rot": [1, 0, 0, 0, 1, 0, 0, 0, 1], "trans_mm": [0, 0, 0]}
    sk.entities = [SWEntity("e0", "line", True, {"p1": [-3.556, 0.0], "p2": [-3.556, 9.0]}),
                   SWEntity("e1", "line", True, {"p1": [0.0, 0.0], "p2": [0.0, 9.0]})]
    assert geo.revolve_axis(5, sk, sk.entities) == "e1"


def test_an_extrude_of_sketch_text_is_refused_by_name():
    from services.sw_import.sw_feature_import import SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)
    sk = SWFeature("Sketch22", "ProfileFeature", "sketch", params={"text": True})
    sk.plane = {"principal": "top", "rot": [1, 0, 0, 0, 0, 1, 0, -1, 0], "trans_mm": [0, 0, 0]}
    cut = SWFeature("Cut-Extrude4", "ICE", "cut", params={"end": "blind", "depth": 1.0})
    part.features = [sk, cut]
    part.by_name = {x.sw_name: x for x in part.features}
    out = translate(part)
    assert [u.sw_name for u in out["unsupported"] if u.severity == "blocking"] == ["Cut-Extrude4"]
    assert "sketch text" in out["unsupported"][-1].reason


def test_a_boss_without_a_depth_ends_at_the_parallel_face_its_walls_meet():
    # Walls of feature 3, extruded down from z = 25.4, meet a floor at z = 12.7 (feature 2)
    # and the face they started on (feature 1); a slanted face does not count.
    plane = lambda fid, feat, z, n: {"id": fid, "records": [{"feature": feat, "tag": 1,  # noqa
                                                             "index": [0]}],
                                     "neighbours": [], "surface": {
                                         "type": "plane", "origin": [0, 0, z], "normal": n}}
    faces = [plane(1, 1, 25.4, [0, 0, 1]), plane(2, 2, 12.7, [0, 0, 1]),
             plane(4, 2, 5.0, [0, 0.6, 0.8]),
             {"id": 3, "records": [{"feature": 3, "tag": 74, "index": [1]}],
              "neighbours": [1, 2, 4],
              "surface": {"type": "plane", "origin": [0, 6.35, 20], "normal": [0, 1, 0]}}]
    geo = sw_native.Geometry({"faces": faces, "edges": []}, {})
    assert geo.end_plane_offset(3, [0, 0, 25.4], [0, 0, -1]) == pytest.approx(12.7)
    assert geo.end_plane_offset(3, [0, 0, 25.4], [0, 0, 1]) is None


def test_a_point_turns_right_handed_about_an_axis():
    q = sw_native._rotate_about([2, 1, 5], [1, 1, 0], [0, 0, 1], math.pi / 2)
    assert q == pytest.approx([1, 2, 5])


def _helix_part(profile_at, tangent):
    """A helix about a radius-10 circle in the model XY plane, pitch 2, 3 turns, and a sweep
    whose radius-0.5 profile sits at `profile_at`, normal to `tangent`."""
    from services.sw_import.sw_feature_import import SWEntity, SWFeature, SWPart
    part = SWPart(name="p", path="p.sldprt", is_assembly=False)

    def sketch(name, origin, x, n, entity):
        y = [n[1] * x[2] - n[2] * x[1], n[2] * x[0] - n[0] * x[2], n[0] * x[1] - n[1] * x[0]]
        rot = [x[0], y[0], n[0], x[1], y[1], n[1], x[2], y[2], n[2]]
        trans = [-sum(rot[3 * i + j] * origin[i] for i in range(3)) for j in range(3)]
        sk = SWFeature(name, "ProfileFeature", "sketch", plane={"rot": rot, "trans_mm": trans})
        sk.entities = [entity]
        return sk

    n = [t / math.sqrt(sum(c * c for c in tangent)) for t in tangent]
    x = [0.0, 0.0, 1.0] if abs(n[2]) < 0.9 else [1.0, 0.0, 0.0]
    k = sum(a * b for a, b in zip(x, n))
    x = [a - k * b for a, b in zip(x, n)]
    x = [a / math.sqrt(sum(c * c for c in x)) for a in x]
    circle = lambda r: SWEntity("e0", "circle", False, {"center": [0.0, 0.0], "radius": r})  # noqa
    helix = SWFeature("Helix1", "Helix", "helix")
    assert sw_native._helix(helix, None, {"D4": 0.002, "D5": 3.0}, None,
                            sketch("Sketch1", [0, 0, 0], [1, 0, 0], [0, 0, 1], circle(10.0))) is None
    sweep = SWFeature("Sweep1", "Sweep", "sweep",
                      params={"mode": "boss", "profile": "Sketch2", "path": "Helix1"})
    part.features = [sketch("Sketch1", [0, 0, 0], [1, 0, 0], [0, 0, 1], circle(10.0)), helix,
                     sketch("Sketch2", profile_at, x, n, circle(0.5)), sweep]
    part.by_name = {f.sw_name: f for f in part.features}
    sw_native._orient_helices(part, None)
    return part


@pytest.mark.parametrize("ccw", [True, False])
def test_a_helix_turns_the_way_the_profile_on_its_start_faces(ccw):
    lead = math.atan2(2.0, 2 * math.pi * 10.0)
    for sense in (1, -1):    # a profile's normal may face either way along the helix
        t = [0.0, sense * (1 if ccw else -1) * math.cos(lead), sense * math.sin(lead)]
        part = _helix_part([10.0, 0.0, 0.0], t)
        h = part.by_name["Helix1"].params
        assert not part.unsupported
        assert h["ccw"] is ccw
        assert h["axis_model"] == pytest.approx([0, 0, 1])
        assert h["start_model"] == pytest.approx([10, 0, 0])
    ops = translate(part)["ops"]
    i = next(k for k, o in enumerate(ops) if o["feature"]["type"] == "helix")
    helix = ops[i]["feature"]["params"]
    assert helix["pitch"] == pytest.approx(2.0)
    assert helix["turns"] == 3.0 and helix["ccw"] is ccw
    assert helix["start_angle"] == pytest.approx(0.0)
    assert ops[-1]["feature"]["refs"]["path"] == f"${i}"


def test_a_profile_at_the_far_end_runs_the_helix_back_to_its_sketch():
    # The profile sits a helix height (6) above the sketch, a quarter turn round: the engine's
    # helix starts there and climbs back down.
    lead = math.atan2(2.0, 2 * math.pi * 10.0)
    part = _helix_part([0.0, 10.0, 6.0], [-math.cos(lead), 0.0, math.sin(lead)])
    h = part.by_name["Helix1"].params
    assert h["axis_model"] == pytest.approx([0, 0, -1])
    assert h["center_model"] == pytest.approx([0, 0, 6])
    assert h["start_model"] == pytest.approx([0, 10, 6])


def _modern(name: bytes, body: bytes, claimed: int, wbits: int = -15) -> bytes:
    """A 2015+ document with one stream that says it inflates to ``claimed`` bytes."""
    packer = zlib.compressobj(9, zlib.DEFLATED, wbits)
    packed = packer.compress(body) + packer.flush()
    head = bytearray(30)
    head[4:10] = sw_container._SIG
    struct.pack_into("<IIII", head, 14, zlib.crc32(body), len(packed), claimed, len(name))
    return bytes(16) + bytes(head) + name + packed


def test_a_stream_is_not_inflated_past_the_size_it_claims(monkeypatch):
    for wbits in (-15, 15):
        assert sw_container.read_modern(_modern(b"a", b"hello", 5, wbits)) == {"a": b"hello"}
    bomb = _modern(b"a", bytes(64 << 20), 5)
    tracemalloc.start()
    try:
        assert sw_container.read_modern(bomb) == {}
        assert tracemalloc.get_traced_memory()[1] < 4 << 20
    finally:
        tracemalloc.stop()
    monkeypatch.setattr(sw_container, "_MAX_INFLATED", 8)
    two = _modern(b"a", b"hello", 5) + _modern(b"b", b"world", 5)
    assert sw_container.read_modern(two) == {"a": b"hello"}


def test_a_looping_ole2_sector_table_is_refused():
    head = bytearray(512)
    head[:4] = b"\xD0\xCF\x11\xE0"
    struct.pack_into("<HH", head, 30, 9, 6)
    struct.pack_into("<IIIIIIII", head, 44, 1, 0, 0, 4096, 0, 0, 0, 0xFFFFFFFF)
    loop = struct.pack("<128I", *([0] * 128))  # its last entry names itself as the next one
    with pytest.raises(ValueError, match="loops"):
        sw_container.read_ole2(bytes(head) + loop)
