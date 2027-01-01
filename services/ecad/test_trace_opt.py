"""Post-route trace optimization gates (corner rounding, teardrops, impedance, fab).

Run::

    python -X utf8 -m pytest services/ecad/test_trace_opt.py -q
"""
from __future__ import annotations

import itertools
import json
import math
from pathlib import Path
import random
import tempfile
import time


import pytest

from services.ecad import drc, schema, trace_opt
from services.ecad.drc import run_drc
from services.ecad.impedance import track_impedance
from services.ecad.trace_opt import optimize_traces


# --------------------------------------------------------------------------- fixtures


def _outline(x0: float, y0: float, x1: float, y1: float) -> dict:
    return {
        "shapes": [
            {"type": "line", "p1": [x0, y0], "p2": [x1, y0]},
            {"type": "line", "p1": [x1, y0], "p2": [x1, y1]},
            {"type": "line", "p1": [x1, y1], "p2": [x0, y1]},
            {"type": "line", "p1": [x0, y1], "p2": [x0, y0]},
        ],
        "closed": True,
    }


def _smd_pad(pid: str, pos, net: str, size=(1.0, 1.0), layers=None) -> dict:
    return {
        "id": pid,
        "number": pid.replace("p", "") or "1",
        "pos": list(pos),
        "angle": 0.0,
        "shape": "rect",
        "size": list(size),
        "type": "smd",
        "layers": layers or ["F.Cu", "F.Mask", "F.Paste"],
        "drill": None,
        "net": net,
        "pin": "1",
    }


def _fp(fid: str, pos, pads: list) -> dict:
    return {
        "id": fid,
        "fpid": "generic:pad",
        "ref": fid.upper(),
        "value": "",
        "pos": list(pos),
        "angle": 0.0,
        "side": "top",
        "attr": "smd",
        "pads": pads,
        "graphics": [],
        "model_3d": None,
        "linked_symbol": None,
    }


def _seg(tid: str, p1, p2, net: str, width: float = 0.25, layer: str = "F.Cu") -> dict:
    return {
        "id": tid,
        "net": net,
        "layer": layer,
        "width": float(width),
        "kind": "segment",
        "p1": list(p1),
        "p2": list(p2),
    }


def _thin_stackup() -> dict:
    """1.6 mm board with a thin outer dielectric so 50 Ω is reachable at ~0.33 mm width."""
    return {
        "copper_layers": 2,
        "thickness": 1.6,
        "layers": [
            {"id": "F.Cu", "type": "copper", "thickness": 0.035},
            {"id": "diel1", "type": "core", "thickness": 0.2, "er": 4.3},
            {"id": "B.Cu", "type": "copper", "thickness": 0.035},
        ],
    }


def _board_with_corner_and_z0() -> dict:
    """Hand-built board: 90° L-corner on SIG, pad junctions, target Z0=50 on SIG.

    Geometry (mm)::

        pad A (5,15) -- horizontal -- (20,15) corner
                                         |
                                         vertical
                                         |
                                      pad B (20,5)

        pad C (5,5) -- SIG2 short -- pad D (8,5)   (untargeted, for DRC neighbour)
    """
    b = schema.new_board("TraceOptBoard")
    b["stackup"] = _thin_stackup()
    b["outline"] = _outline(0.0, 0.0, 40.0, 30.0)
    b["rules"] = {
        "clearance": 0.15,
        "track_width_min": 0.1,
        "via_diameter_min": 0.45,
        "via_drill_min": 0.2,
        "annular_ring_min": 0.13,
        "hole_to_hole_min": 0.25,
        "edge_clearance": 0.3,
        "silk_to_mask_min": 0.15,
    }
    b["nets"] = [
        {"name": "GND", "class": "default"},
        {"name": "SIG", "class": "rf50"},
        {"name": "SIG2", "class": "default"},
    ]
    b["net_classes"] = {
        "default": {
            "clearance": 0.15,
            "track_width": 0.25,
            "via_diameter": 0.8,
            "via_drill": 0.4,
        },
        "rf50": {
            "clearance": 0.15,
            "track_width": 0.15,  # deliberately off 50 Ω so impedance pass retunes
            "via_diameter": 0.8,
            "via_drill": 0.4,
            "target_z0": 50.0,
        },
    }
    # Pads at the L endpoints + a quiet neighbour net.
    b["footprints"] = [
        _fp("fp1", [5.0, 15.0], [_smd_pad("p1", (0.0, 0.0), "SIG", size=(1.2, 1.2))]),
        _fp("fp2", [20.0, 5.0], [_smd_pad("p2", (0.0, 0.0), "SIG", size=(1.2, 1.2))]),
        _fp("fp3", [5.0, 5.0], [_smd_pad("p3", (0.0, 0.0), "SIG2", size=(1.0, 1.0))]),
        _fp("fp4", [8.0, 5.0], [_smd_pad("p4", (0.0, 0.0), "SIG2", size=(1.0, 1.0))]),
    ]
    # L-route on SIG: horizontal then vertical, meeting at (20,15). Width 0.15 -> Z0 ~74 Ω.
    b["tracks"] = [
        _seg("t1", [5.0, 15.0], [20.0, 15.0], "SIG", width=0.15),
        _seg("t2", [20.0, 15.0], [20.0, 5.0], "SIG", width=0.15),
        _seg("t3", [5.0, 5.0], [8.0, 5.0], "SIG2", width=0.25),
    ]
    return b


def _error_drc(board: dict) -> list[dict]:
    return [v for v in run_drc(board) if v.get("severity") == "error"]


# --------------------------------------------------------------------------- tests


def test_corner_rounding_and_drc():
    t0 = time.perf_counter()
    board = _board_with_corner_and_z0()
    assert not any(t.get("kind") == "arc" for t in board["tracks"])

    res = optimize_traces(board, opts={
        "targets": {"SIG": 50.0},
        "corner_radius_mult": 3.0,
    })
    doc = res["doc"]
    rep = res["report"]
    ms = (time.perf_counter() - t0) * 1000.0
    print(f"  corner_rounding wall-time: {ms:.2f} ms")
    print(f"  report: corners_rounded={rep['corners_rounded']} teardrops={rep['teardrops']} "
          f"nets_tuned={rep['nets_tuned']} drc_ok={rep['drc_ok']}")

    arcs = [t for t in doc["tracks"] if t.get("kind") == "arc"]
    assert rep["corners_rounded"] >= 1, f"expected at least one rounded corner, got {rep}"
    assert len(arcs) >= 1, "board should contain arc track(s) after corner rounding"
    for a in arcs:
        assert "center" in a and "a0" in a and "a1" in a and "p1" in a and "p2" in a
        assert a.get("layer") == "F.Cu"
        assert a.get("net") == "SIG"
        # ~90° sweep
        sweep = abs(float(a["a1"]) - float(a["a0"]))
        assert 60.0 <= sweep <= 120.0, f"fillet sweep should be ~90°, got {sweep}"

    errs = _error_drc(doc)
    assert rep["drc_ok"] is True, f"report.drc_ok False; errors={errs}"
    assert not errs, f"board must stay DRC-clean after corner rounding: {errs}"
    # Input untouched.
    assert not any(t.get("kind") == "arc" for t in board["tracks"])
    print("  [gate a corner rounding + DRC] PASS")


def test_teardrops_at_pad_junctions():
    t0 = time.perf_counter()
    board = _board_with_corner_and_z0()
    res = optimize_traces(board, opts={
        "targets": {"SIG": 50.0},
        "teardrop_length_mult": 1.5,
        "teardrop_width_mult": 1.6,
    })
    doc = res["doc"]
    rep = res["report"]
    ms = (time.perf_counter() - t0) * 1000.0
    print(f"  teardrops wall-time: {ms:.2f} ms")
    print(f"  teardrops added: {rep['teardrops']}")

    tears = [t for t in doc["tracks"]
             if t.get("role") == "teardrop" or (t.get("meta") or {}).get("teardrop")]
    assert rep["teardrops"] >= 1, f"expected teardrops at pad junctions, got {rep}"
    assert len(tears) >= 1
    for t in tears:
        assert t.get("kind", "segment") == "segment"
        assert float(t["width"]) > 0.15  # wider than original SIG width

    errs = _error_drc(doc)
    assert not errs, f"teardrops must not introduce clearance violations: {errs}"
    assert rep["drc_ok"] is True
    print("  [gate b teardrops] PASS")


def test_an_edge_contact_is_only_on_the_side_it_names():
    pad = _smd_pad("p1", (0, 0), "SIG", layers=["B.Cu", "B.Mask"]) | {"type": "connector"}
    assert drc._pad_layers(pad, 2) == {"B.Cu"}
    assert drc._pad_layers(pad | {"layers": ["B.Mask"]}, 2) == {"F.Cu", "B.Cu"}
    board = {"stackup": {"copper_layers": 2}, "footprints": [{"id": "f1", "pos": [0, 0], "pads": [pad]}]}
    assert trace_opt._pad_terminals(board)[0]["layers"] == {"B.Cu"}


def test_impedance_width_tune():
    t0 = time.perf_counter()
    board = _board_with_corner_and_z0()
    z_before = track_impedance(board, "SIG")["z0"]
    print(f"  SIG Z0 before: {z_before:.3f} ohm (width={board['tracks'][0]['width']})")
    assert abs(z_before - 50.0) / 50.0 > 0.10, "fixture must start outside ±10% of 50 Ω"

    res = optimize_traces(board, opts={"targets": {"SIG": 50.0}, "z0_tolerance": 0.10})
    doc = res["doc"]
    rep = res["report"]
    ms = (time.perf_counter() - t0) * 1000.0
    print(f"  impedance wall-time: {ms:.2f} ms")

    assert rep["nets_tuned"] >= 1, f"SIG should be width-tuned: {rep}"
    z_after = track_impedance(doc, "SIG")["z0"]
    print(f"  SIG Z0 after:  {z_after:.3f} ohm  (target 50 ±10%)")
    print(f"  report.z0: {rep.get('z0')}")
    assert abs(z_after - 50.0) / 50.0 <= 0.10 + 1e-9, (
        f"Z0 {z_after:.3f} not within ±10% of 50"
    )
    # Width actually changed on SIG tracks.
    sig_w = [float(t["width"]) for t in doc["tracks"] if t.get("net") == "SIG"
             and t.get("kind", "segment") in ("segment", "arc")]
    assert all(w > 0.2 for w in sig_w), f"expected wider SIG tracks, got {sig_w}"
    print("  [gate c impedance width] PASS")


def test_idempotent_second_pass():
    t0 = time.perf_counter()
    board = _board_with_corner_and_z0()
    r1 = optimize_traces(board, opts={"targets": {"SIG": 50.0}})
    r2 = optimize_traces(r1["doc"], opts={"targets": {"SIG": 50.0}})
    ms = (time.perf_counter() - t0) * 1000.0
    print(f"  idempotent wall-time (2 passes): {ms:.2f} ms")
    print(f"  pass1: {r1['report']}")
    print(f"  pass2: {r2['report']}")

    rep2 = r2["report"]
    assert rep2["corners_rounded"] == 0, rep2
    assert rep2["teardrops"] == 0, rep2
    assert rep2["nets_tuned"] == 0, rep2
    assert rep2["reverted"] == 0, rep2
    # Track multiset of (kind, net, rounded geometry) stable.
    def _sig(doc):
        out = []
        for t in doc["tracks"]:
            out.append((
                t.get("kind", "segment"),
                t.get("net"),
                t.get("layer"),
                round(float(t.get("width", 0)), 5),
                t.get("role"),
            ))
        return sorted(out)
    assert _sig(r1["doc"]) == _sig(r2["doc"])
    print("  [gate d idempotent] PASS")


def test_arc_survives_gerber_export():
    from services.mcp.ecad_common import _rpc

    if not _rpc("ecad_kicad_status")["found"]:
        import pytest
        pytest.skip("kicad-cli is required for Gerber export")
    board = _board_with_corner_and_z0()
    doc = optimize_traces(board, opts={"targets": {"SIG": 50.0}})["doc"]
    assert any(t.get("kind") == "arc" for t in doc["tracks"])

    with tempfile.TemporaryDirectory() as td:
        source = Path(td) / "optimized.json"
        source.write_text(json.dumps(doc), encoding="utf-8")
        opened = _rpc("ecad_open", {"path": str(source)})
        doc_id = opened["doc_id"]
        try:
            exported = _rpc("ecad_export", {
                "doc_id": doc_id, "kind": "gerber", "path": str(Path(td) / "fab"),
            })
            paths = [Path(path) for path in exported["paths"]]
            front = next(path for path in paths if "F_Cu" in path.name or path.suffix.lower() == ".gtl")
            body = front.read_text(encoding="utf-8")
            assert "G02" in body or "G03" in body, "optimized arc missing from front copper Gerber"
        finally:
            _rpc("ecad_close", {"doc_id": doc_id})

def test_pure_no_mutate_and_signature():
    board = _board_with_corner_and_z0()
    snap = [dict(t) for t in board["tracks"]]
    out = optimize_traces(board, opts={"targets": {"SIG": 50.0}})
    assert set(out.keys()) >= {"doc", "report"}
    assert board["tracks"] == snap
    assert out["doc"] is not board
    # Public optimization report keys.
    for k in ("corners_rounded", "teardrops", "nets_tuned", "drc_ok"):
        assert k in out["report"], out["report"]
    print("  [gate purity + signature] PASS")


def test_every_corner_is_rounded_in_one_pass():
    """A long staircase: more corners than a pass used to stop at, and none left for a second."""
    b = _board_with_corner_and_z0()
    b["nets"], b["footprints"], b["vias"] = [{"name": "GND", "class": "default"}], [], []
    at, pts = (2.0, 2.0), [(2.0, 2.0)]
    for i in range(80):
        at = (at[0] + 2.0, at[1]) if i % 2 == 0 else (at[0], at[1] + 2.0)
        pts.append(at)
    b["outline"] = _outline(0.0, 0.0, 90.0, 90.0)
    b["tracks"] = [_seg(f"t{i + 1}", p, q, "GND") for i, (p, q) in enumerate(zip(pts, pts[1:]))]
    first = optimize_traces(b)
    assert first["report"]["corners_rounded"] == 79
    assert optimize_traces(first["doc"])["report"]["corners_rounded"] == 0


def test_teardrop_length_follows_its_own_track():
    """Track ids sort as text, so adding a teardrop moves the others in the list."""
    b = _board_with_corner_and_z0()
    b["nets"], b["net_classes"] = [{"name": n, "class": "default"} for n in ("A", "B", "C")], {}
    b["footprints"] = [_fp(f"f{i}", [5.0, 5.0 + 5 * i], [_smd_pad(f"p{i}", [0.0, 0.0], net)])
                       for i, net in enumerate("ABC")]
    b["vias"] = []
    b["tracks"] = [_seg("t9", (5, 5), (15, 5), "A"), _seg("t10", (5, 10), (5.4, 10), "B"),
                   _seg("t11", (5, 15), (15, 15), "C")]
    out = optimize_traces(b)["doc"]
    length = {t["net"]: math.dist(t["p1"], t["p2"]) for t in out["tracks"]
              if t.get("role") == "teardrop"}
    assert length["A"] == pytest.approx(length["C"])
    assert length["B"] == pytest.approx(0.45 * 0.4)


def test_impedance_when_the_net_starts_without_a_reference_plane():
    b = _board_with_corner_and_z0()
    b["footprints"], b["vias"] = [], []
    b["zones"] = [{"id": "z1", "net": "GND", "layer": "B.Cu", "clearance": 0.2,
                   "polygon": [[10, 1], [39, 1], [39, 29], [10, 29]]}]
    b["tracks"] = [_seg("t1", (2, 15), (5, 15), "SIG", 0.15), _seg("t2", (5, 15), (35, 15), "SIG", 0.15)]
    z0 = optimize_traces(b)["report"]["z0"]["SIG"]
    assert z0["tuned"] and abs(z0["after"] - 50.0) < abs(z0["before"] - 50.0)


def test_drc_measures_every_pair_that_is_too_close():
    """run_drc skips pairs whose bounds are far apart; it must still find all the others."""
    rng = random.Random(4)
    for _ in range(20):
        b = _board_with_corner_and_z0()
        b["net_classes"] = {"default": {}, "wide": {"clearance": 0.9}}
        b["nets"] = [{"name": n, "class": rng.choice(["default", "wide"])} for n in "ABCD"]
        pick = lambda: (rng.uniform(2, 18), rng.uniform(2, 18))  # noqa: E731
        b["footprints"] = [_fp(f"f{i}", pick(), [_smd_pad(f"p{i}", [0, 0], rng.choice("ABCD"))])
                           for i in range(12)]
        b["vias"] = [{"id": f"v{i}", "net": rng.choice("ABCD"), "at": list(pick()), "diameter": 0.8,
                      "drill": 0.4, "layers": ["F.Cu", "B.Cu"]} for i in range(8)]
        b["tracks"] = [_seg(f"t{i}", pick(), pick(), rng.choice("ABCD"), 0.25,
                            rng.choice(["F.Cu", "B.Cu"])) for i in range(12)]
        shapes = drc._copper_shapes(b)
        close = {tuple(sorted((p.item_id, q.item_id))) for p, q in itertools.combinations(shapes, 2)
                 if p.net != q.net and p.layers & q.layers
                 and drc.edge_distance(p, q) < drc._clearance_for(b, p, q) - drc.EPS}
        found = [tuple(v["items"]) for v in run_drc(b) if v["rule"] == "clearance"]
        assert len(found) == len(close) and set(found) == close


def test_the_guard_finds_what_a_check_of_the_whole_board_finds():
    """It compares a change with arrays of bounds, which must follow the changes that stay."""
    rng = random.Random(7)
    verdicts = set()
    for _ in range(12):
        pick = lambda: [rng.uniform(1, 19), rng.uniform(1, 19)]  # noqa: E731
        b = _board_with_corner_and_z0()
        b["rules"]["clearance"] = 0.3
        b["tracks"] = [_seg(f"t{i}", pick(), pick(), rng.choice("ABCD"), 0.1) for i in range(6)]
        guard = trace_opt._Guard(b)
        for n in range(6, 40):
            old = rng.sample(b["tracks"], rng.choice([0, 1, 2]))
            at = pick()
            new = [{**t, rng.choice(["p1", "p2"]): pick()} for t in old]
            new.append(_seg(f"t{n}", at, [at[0] + rng.uniform(-2, 2), at[1]], rng.choice("ABCD"), 0.1))
            kept = [t for t in b["tracks"] if all(t is not o for o in old)]
            keys = [{trace_opt._viol_key(v) for v in _error_drc({**b, "tracks": tracks})}
                    for tracks in (b["tracks"], kept + new)]
            worse = bool(keys[1] - keys[0])
            assert guard.new_errors(old, new) == worse
            verdicts.add(worse)
            if not worse or rng.random() < 0.3:
                guard.keep(old, new)
                b["tracks"] = kept + new
    assert verdicts == {True, False}


def test_teardrops_on_a_large_board_do_not_go_through_every_track_each_time(monkeypatch):
    """Each teardrop measured, numbered and sorted all tracks again: 9 s for 500 parts."""
    def board(n: int) -> dict:
        b = schema.new_board("many")
        b["footprints"] = [_fp(f"f{i}", [4.0 * i, 0], [_smd_pad(f"p{i}", [0, 0], f"N{i}")])
                           for i in range(n)]
        b["tracks"] = [_seg(f"t{i + 1}", [4.0 * i, 0], [4.0 * i, 9], f"N{i}") for i in range(n)]
        return b

    calls = 0
    measure = trace_opt._Guard._measure

    def counted(t):
        nonlocal calls
        calls += 1
        return measure(t)

    monkeypatch.setattr(trace_opt._Guard, "_measure", staticmethod(counted))
    ids = []
    monkeypatch.setattr(schema, "next_id", lambda doc, prefix, real=schema.next_id:
                        ids.append(prefix) or real(doc, prefix))
    result = optimize_traces(board(150))
    assert result["report"]["teardrops"] == 150
    assert [t["id"] for t in result["doc"]["tracks"]] == sorted(f"t{i + 1}" for i in range(300))
    assert calls <= 4 * 150 and len(ids) <= 2


if __name__ == "__main__":
    # Allow `python -m services.ecad.test_trace_opt` without pytest.
    test_corner_rounding_and_drc()
    test_teardrops_at_pad_junctions()
    test_impedance_width_tune()
    test_idempotent_second_pass()
    test_arc_survives_gerber_export()
    test_pure_no_mutate_and_signature()
    print("ALL PASS")

@pytest.mark.parametrize("angle", [45, -45, 60, -95, 120])
def test_organic_tangency_and_preserved_endpoints(angle):
    board = schema.new_board("bend")
    theta = math.radians(angle)
    end = [10 + 8 * math.cos(theta), 10 + 8 * math.sin(theta)]
    board["tracks"] = [_seg("t1", [10, 10], [2, 10], "RF"),
                       _seg("t2", end, [10, 10], "RF")]
    result = optimize_traces(board, {"organic": True})
    assert result["report"]["corners_rounded"] == 1
    assert result["report"]["shortened_mm"]["RF"] > 0
    assert result["report"]["teardrops"] == 0
    a, b, arc = result["doc"]["tracks"]
    assert a["p2"] == [2, 10] and b["p1"] == end
    assert arc["p1"] == a["p1"] and arc["p2"] == b["p2"]
    assert arc["a1"] - arc["a0"] == pytest.approx(angle)
    for key, line in (("p1", a), ("p2", b)):
        point = arc[key]
        assert math.dist(point, arc["center"]) == pytest.approx(arc["radius"])
        assert sum((point[i] - arc["center"][i]) * (line["p1"][i] - line["p2"][i])
                   for i in range(2)) == pytest.approx(0, abs=1e-9)
    assert optimize_traces(result["doc"], {"organic": True})["doc"] == result["doc"]
    if abs(angle) == 45:
        assert not optimize_traces(board)["report"]["corners_rounded"]


def test_organic_shared_leg_and_limits():
    board = schema.new_board("dogleg")
    board["tracks"] = [_seg("t1", [1, 5], [5, 5], "RF"),
                       _seg("t2", [5, 5], [5.4, 5.4], "RF"),
                       _seg("t3", [5.4, 5.4], [10, 5.4], "RF")]
    result = optimize_traces(board, {"organic": True})
    assert result["report"]["corners_rounded"] == 2
    mid = result["doc"]["tracks"][1]
    assert mid["p1"][0] < mid["p2"][0]
    for bad in ({}, {"RF": -1}, {"RF": float("nan")}, {"absent": 50}):
        with pytest.raises(ValueError):
            optimize_traces(board, {"organic": True, "targets": bad})


def test_organic_preserves_constrained_and_blocked_bends():
    board = _board_with_corner_and_z0()
    opts = {"organic": True, "skip_impedance": True}
    original = board["tracks"]
    board["net_classes"]["rf50"]["match_tolerance_mm"] = 0.05
    assert optimize_traces(board, opts)["doc"]["tracks"] == original
    del board["net_classes"]["rf50"]["match_tolerance_mm"]
    board["tracks"][0]["locked"] = True
    assert optimize_traces(board, opts)["doc"]["tracks"] == original
    del board["tracks"][0]["locked"]
    for net, pos in (("SIG", [20, 15]), ("SIG2", [19.56, 14.56])):
        board["vias"] = [{"id": "v1", "net": net, "at": pos, "diameter": 0.45, "drill": 0.2,
                          "layers": ["F.Cu", "B.Cu"]}]
        result = optimize_traces(board, {**opts, "corner_radius": 1.5})
        assert result["report"]["reverted"] == 1
        assert result["doc"]["tracks"] == original
        json.dumps(result)
    board["vias"] = []
    board["tracks"].append(_seg("t4", [19.9, 15], [19.9, 19], "SIG"))
    assert not optimize_traces(board, opts)["report"]["corners_rounded"]


def test_organic_does_not_change_differential_pair_or_unselected_nets():
    board = _board_with_corner_and_z0()
    board["tracks"].extend([_seg("t4", [10, 20], [15, 20], "USB_P"),
                            _seg("t5", [15, 20], [20, 25], "USB_P"),
                            _seg("t6", [10, 22], [15, 22], "USB_N")])
    out = optimize_traces(board, {"organic": True, "skip_impedance": True})
    assert out["report"]["corners_rounded"] == 1
    assert out["doc"]["tracks"][3:6] == board["tracks"][3:]
    out = optimize_traces(board, {"organic": True, "targets": {"SIG2": 50}})
    assert out["doc"]["tracks"][:2] == board["tracks"][:2]
