"""Manual (pad-to-pad) PCB routing tests — ecad_route_pad_to_pad.

``ecad_autoroute`` reports failed nets and tells the agent they "need manual routing". Before
this tool there was nothing to do that with: the harness narrated a next step the agent could
not take. These tests pin the four behaviours that make the new tool safe to advertise:

  1. the segment lands on the two pads' ACTUAL world coordinates and its length is the
     hand-computed distance between them (no snapping, no invented waypoints);
  2. routing two pads on DIFFERENT nets is REFUSED and the board is byte-identical afterwards
     (a silent short is catastrophic, so it must never be a warning);
  3. the trace goes into the board's own ``tracks`` list, so ``ecad_run_drc`` catches a hand
     route that violates clearance — this is what proves it is not a side structure;
  4. with no explicit ``width`` the net class's SOLVED ``track_width`` (what
     ``ecad_stackup_solve`` writes) is what actually ends up on the track.

Self-contained: tools are registered against a stub mcp (no FastMCP / stdio server needed).
Run:  .venv-mcp/bin/python -m pytest services/mcp/test_ecad_pcb_tools.py -q
"""
from __future__ import annotations

import json
import math
from pathlib import Path

import pytest

from services.mcp.ecad_common import ecad_session
from services.mcp.ecad_tools import _ECAD, register_ecad_tools
from services.ecad import schema
from services.mcp import ecad_pcb_tools
from services.mcp import ecad_common

@pytest.fixture(autouse=True)
def _isolated_project(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))


class _StubMCP:
    def __init__(self) -> None:
        self.tools: dict = {}

    def tool(self, *a, **k):
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco


def _tools() -> dict:
    mcp = _StubMCP()
    register_ecad_tools(mcp)
    return mcp.tools


def _call(_tools_: dict, _name_: str, **kw) -> dict:
    out = _tools_[_name_](**kw)
    assert isinstance(out, str), f"{_name_} must return a JSON string, got {type(out)}"
    return json.loads(out)


# --------------------------------------------------------------------------- board fixture


def _divider_board(tools: dict, r1_pos=(20.0, 10.0), r2_pos=(40.0, 10.0)) -> dict:
    """+5V — R1 — MID — R2 — GND, synced onto a board with R1/R2 at KNOWN positions.

    Returns the board session. Positions are forced with pcb_edit_footprint so the pad
    coordinates the routing test asserts against are deterministic, not placer-dependent.
    """
    _call(tools, "ecad_new_schematic", name="manual_route_sch")
    r1 = _call(tools, "ecad_place_symbol", libid="Device:R", x=20, y=5, value="10k", ref="R1")
    r2 = _call(tools, "ecad_place_symbol", libid="Device:R", x=40, y=5, value="10k", ref="R2")
    s = ecad_session.get_session(_ECAD["current_sch"])
    ecad_session.apply_ops(s, s.revision, [
        {"op": "sch_edit_symbol", "id": r1["id"], "footprint": "Resistor_SMD:R_0603_1608Metric"},
        {"op": "sch_edit_symbol", "id": r2["id"], "footprint": "Resistor_SMD:R_0603_1608Metric"},
    ])
    symbols = {sym["ref"]: sym for sym in s.doc["symbols"]}
    def pin_pos(ref, number):
        sym = symbols[ref]
        pins = s.doc["lib_cache"][sym["libid"]]["pins"]
        pin = next(p for p in pins if str(p["number"]) == str(number))
        return list(schema.pin_world(sym, pin))
    ecad_session.apply_ops(s, s.revision, [
        {"op": "sch_add_power", "net": "+5V", "pos": pin_pos("R1", 1)},
        {"op": "sch_add_label", "text": "MID", "pos": pin_pos("R1", 2), "scope": "local"},
        {"op": "sch_add_label", "text": "MID", "pos": pin_pos("R2", 1), "scope": "local"},
        {"op": "sch_add_power", "net": "GND", "pos": pin_pos("R2", 2)},
    ])

    _call(tools, "ecad_new_pcb", name="manual_route_pcb")
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    ecad_session.apply_ops(pcb, pcb.revision, [{"op": "pcb_set_outline", "shapes": [
        {"type": "line", "p1": [0, 0],   "p2": [60, 0]},
        {"type": "line", "p1": [60, 0],  "p2": [60, 30]},
        {"type": "line", "p1": [60, 30], "p2": [0, 30]},
        {"type": "line", "p1": [0, 30],  "p2": [0, 0]},
    ], "closed": True}])

    up = _call(tools, "ecad_update_from_sch")
    assert up["ok"], f"update_from_sch failed: {up.get('error')}"
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    moves = []
    for fp in pcb.doc["footprints"]:
        pos = r1_pos if fp.get("ref") == "R1" else r2_pos
        moves.append({"op": "pcb_edit_footprint", "id": fp["id"],
                      "pos": [float(pos[0]), float(pos[1])], "angle": 0.0})
    ecad_session.apply_ops(pcb, pcb.revision, moves)
    return ecad_session.get_session(_ECAD["current_pcb"])


def _pad(pcb, ref: str, *, net: str = "", not_net: str = "") -> dict:
    """The pad of ``ref`` on ``net`` (or the one NOT on ``not_net``), with its world xy."""
    fp = next(f for f in pcb.doc["footprints"] if f.get("ref") == ref)
    for p in fp["pads"]:
        if net and p.get("net") != net:
            continue
        if not_net and p.get("net") == not_net:
            continue
        return {"number": str(p["number"]), "net": p.get("net"),
                "xy": tuple(float(v) for v in schema.pad_world(fp, p))}
    raise AssertionError(f"{ref}: no pad matching net={net!r} not_net={not_net!r} "
                         f"(pads: {[(p.get('number'), p.get('net')) for p in fp['pads']]})")


# --------------------------------------------------------------------------- tests


def test_route_pad_to_pad_lands_on_the_pads() -> None:
    """AC1: endpoints ARE the pad world coordinates and length IS their distance."""
    tools = _tools()
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    expect_len = math.hypot(b["xy"][0] - a["xy"][0], b["xy"][1] - a["xy"][1])
    assert expect_len > 1.0, "fixture must separate the two MID pads"

    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"], f"manual route failed: {r.get('error')}"
    assert r["net"] == "MID", f"net must be DETECTED as MID, got {r['net']!r}"
    assert len(r["segments"]) == 1, f"one straight segment expected, got {r['segments']}"
    seg = r["segments"][0]
    for got, want, what in ((seg["p1"], a["xy"], "p1/from-pad"), (seg["p2"], b["xy"], "p2/to-pad")):
        assert abs(got[0] - want[0]) < 1e-6 and abs(got[1] - want[1]) < 1e-6, \
            f"{what}: track {got} is not on the pad at {list(want)}"
    assert abs(seg["length_mm"] - expect_len) < 1e-6, \
        f"length {seg['length_mm']} != hand-computed {expect_len}"
    assert abs(r["length_mm"] - expect_len) < 1e-6, "total length must match too"
    assert seg["layer"] == "F.Cu" and seg["width_mm"] > 0.0

    # The track is really in the board doc, with the same id the response reported.
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    ids = [t["id"] for t in pcb.doc["tracks"]]
    assert seg["id"] in ids, f"track {seg['id']} is not in board tracks {ids}"
    print(f"  [route_pad_to_pad_lands_on_the_pads] PASS  {a['xy']} -> {b['xy']} "
          f"= {seg['length_mm']} mm")


def test_route_across_two_nets_is_refused_and_board_unchanged() -> None:
    """AC2: a pad pair on different nets is a SHORT — refuse, and change nothing."""
    tools = _tools()
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="+5V")
    b = _pad(pcb, "R2", net="GND")
    before_tracks = json.dumps(pcb.doc.get("tracks", []), sort_keys=True)
    before_vias = json.dumps(pcb.doc.get("vias", []), sort_keys=True)
    before_rev = pcb.revision

    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert not r["ok"], "routing +5V to GND must be refused, not routed"
    assert "short" in json.dumps(r).lower(), f"the refusal must say why: {r}"
    assert r["from_net"] == "+5V" and r["to_net"] == "GND", \
        f"the refusal must name both nets, got {r.get('from_net')}/{r.get('to_net')}"
    assert r["next_actions"], "a refusal must name the concrete next call"

    after = ecad_session.get_session(_ECAD["current_pcb"])
    assert after.revision == before_rev, \
        f"refusal bumped the revision {before_rev} -> {after.revision}"
    assert json.dumps(after.doc.get("tracks", []), sort_keys=True) == before_tracks, \
        "refusal must not add copper"
    assert json.dumps(after.doc.get("vias", []), sort_keys=True) == before_vias, \
        "refusal must not add vias"
    print("  [route_across_two_nets_is_refused_and_board_unchanged] PASS  "
          f"+5V/GND refused, revision still {before_rev}")


def test_manual_trace_keeps_clearance_drc_confirms() -> None:
    """AC3: a hand route never crosses another net's copper, and DRC agrees.

    R2 is placed on the far side of R1, so the straight MID-to-MID line would run directly
    over R1's OTHER pad (+5V). The tool must route around it (the tracks still land in
    board['tracks'], which is what DRC reads) and DRC must find no clearance problem on them.
    """
    tools = _tools()
    pcb = _divider_board(tools, r1_pos=(20.0, 10.0), r2_pos=(10.0, 10.0))
    a = _pad(pcb, "R1", net="MID")
    other = _pad(pcb, "R1", not_net="MID")   # the +5V pad the straight line would cross
    b = _pad(pcb, "R2", net="MID")
    assert (a["xy"][0] - other["xy"][0]) * (a["xy"][0] - b["xy"][0]) > 0, \
        "fixture must put R1's other pad BETWEEN the two MID pads"

    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"], f"route failed: {r.get('error')}"
    assert r["mode"] == "routed", r
    board = ecad_session.get_session(pcb.doc_id).doc
    ours = [t for t in board["tracks"] if t["id"] in {s["id"] for s in r["segments"]}]
    assert len(ours) == len(r["segments"]) > 1, "the detour must be real board tracks"
    marks = {t["id"] for t in ours} | {t.get("uuid") for t in ours if t.get("uuid")}

    drc = _call(tools, "ecad_run_drc")
    assert drc["ok"], drc

    def items(v):
        return {i if isinstance(i, str) else (i or {}).get("uuid") for i in v.get("items") or []}

    hits = [v for v in drc["violations"]
            if v.get("severity") == "error" and marks & items(v)
            and any(k in str(v.get("rule") or v.get("type") or "").lower()
                    for k in ("clearance", "short"))]
    assert not hits, hits


def test_solved_net_class_width_is_used_when_width_omitted() -> None:
    """AC4: no explicit width -> the width ecad_stackup_solve solved for the class, exactly."""
    tools = _tools()
    pcb = _divider_board(tools)
    sol = _call(tools, "ecad_stackup_solve", copper_layers=4,
                targets={"se_50": 50}, net_map={"se_50": ["MID"]})
    assert sol["ok"], f"stackup_solve failed: {sol.get('error')}"
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    solved_w = float(pcb.doc["net_classes"]["se_50"]["track_width"])
    assert solved_w > 0.0 and abs(solved_w - 0.25) > 1e-9, \
        f"solved width {solved_w} must differ from the 0.25 board default to be a real test"

    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"], f"route failed: {r.get('error')}"
    assert r["net_class"] == "se_50", f"MID should be in se_50, got {r['net_class']!r}"
    assert abs(r["width_mm"] - solved_w) < 1e-9, \
        f"track width {r['width_mm']} != solved class width {solved_w}"
    assert r["width_source"] == "net_class:se_50", \
        f"precedence must be reported, got {r['width_source']!r}"
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    on_board = next(t for t in pcb.doc["tracks"] if t["id"] == r["segments"][0]["id"])
    assert abs(float(on_board["width"]) - solved_w) < 1e-9, \
        f"the BOARD track is {on_board['width']} mm, not the solved {solved_w} mm"

    # ...and an explicit width still wins.
    r2 = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
               to_ref="R2", to_pad=b["number"], width=0.6)
    assert r2["ok"] and abs(r2["width_mm"] - 0.6) < 1e-9 and r2["width_source"] == "explicit", \
        f"explicit width must override the class: {r2.get('width_mm')} / {r2.get('width_source')}"
    print(f"  [solved_net_class_width_is_used_when_width_omitted] PASS  "
          f"solved={solved_w} mm used, explicit 0.6 mm overrides")


def test_layer_change_inserts_a_via() -> None:
    """A to_layer route becomes track -> through via -> track, all on the detected net."""
    tools = _tools()
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
              to_ref="R2", to_pad=b["number"], layer="F.Cu", to_layer="B.Cu")
    assert not r["ok"], "an SMD pad has copper on one side only — B.Cu finish must be refused"
    assert "B.Cu" in json.dumps(r), f"the refusal must name the layer: {r}"

    # A tht pad spans both layers, so the layer change is legal there: fake one by widening
    # R2's MID pad layer list the way a through-hole footprint declares it.
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    doc = json.loads(json.dumps(pcb.doc))
    for fp in doc["footprints"]:
        if fp.get("ref") != "R2":
            continue
        for p in fp["pads"]:
            if p.get("net") == "MID":
                p["type"] = "tht"
                p["layers"] = ["F.Cu", "B.Cu"]
                p["drill"] = {"diameter": 0.6, "shape": "round", "offset": [0, 0]}
    ecad_session.swap_doc(pcb, doc)
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")

    # via_at pins the via: the path is pad -> via -> pad, checked rather than searched.
    mid = [(a["xy"][0] + b["xy"][0]) / 2.0, (a["xy"][1] + b["xy"][1]) / 2.0 + 3.0]
    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
              to_ref="R2", to_pad=b["number"], layer="F.Cu", to_layer="B.Cu", via_at=mid)
    assert r["ok"] and r["mode"] == "manual", f"pinned via route failed: {r.get('error')}"
    assert len(r["segments"]) == 2, f"expected two segments around the via: {r['segments']}"
    assert [s["layer"] for s in r["segments"]] == ["F.Cu", "B.Cu"], r["segments"]
    via = r["vias"][0]
    assert abs(via["at"][0] - mid[0]) < 1e-6 and abs(via["at"][1] - mid[1]) < 1e-6, \
        f"the via must sit at via_at {mid}, got {via['at']}"
    expect = (math.hypot(mid[0] - a["xy"][0], mid[1] - a["xy"][1])
              + math.hypot(b["xy"][0] - mid[0], b["xy"][1] - mid[1]))
    assert abs(r["length_mm"] - expect) < 1e-6, \
        f"the two halves must total pad -> via -> pad ({r['length_mm']} vs {expect})"

    # Without via_at the via goes wherever one fits.
    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
              to_ref="R2", to_pad=b["number"], layer="F.Cu", to_layer="B.Cu")
    assert r["ok"], f"layer-change route failed: {r.get('error')}"
    assert r["segments"][0]["layer"] == "F.Cu" and r["segments"][-1]["layer"] == "B.Cu", \
        r["segments"]
    assert len(r["vias"]) == 1, f"expected exactly one via: {r['vias']}"
    via = r["vias"][0]
    assert via["layers"] == ["F.Cu", "B.Cu"], via
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    assert any(v["id"] == via["id"] for v in pcb.doc["vias"]), "via must be on the board"

    print(f"  [layer_change_inserts_a_via] PASS  via {via['id']} at {via['at']}")


def test_unknown_endpoints_teach_instead_of_substituting() -> None:
    """An unknown ref/pad must NAME the real ones — never silently pick a nearby pad."""
    tools = _tools()
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="MID")
    before = json.dumps(pcb.doc.get("tracks", []), sort_keys=True)

    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
              to_ref="U99", to_pad="1")
    assert not r["ok"] and "R1" in r["board_refs"] and "R2" in r["board_refs"], r
    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad="47",
              to_ref="R2", to_pad="1")
    assert not r["ok"] and sorted(r["pads"]) == ["1", "2"], r
    r = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
              to_ref="R2", to_pad="1", layer="In7.Cu")
    assert not r["ok"] and r["copper_layers"] == ["F.Cu", "B.Cu"], r

    after = ecad_session.get_session(_ECAD["current_pcb"])
    assert json.dumps(after.doc.get("tracks", []), sort_keys=True) == before, \
        "no refusal may leave copper behind"
    print("  [unknown_endpoints_teach_instead_of_substituting] PASS")


def test_tool_declares_real_parameters_not_kwargs() -> None:
    """A **kwargs tool disables the shared arg reconciler and makes FastMCP drop unknown keys
    silently — turning a loud unknown_argument into a silent wrong call. Never allowed."""
    import inspect

    sig = inspect.signature(_tools()["ecad_route_pad_to_pad"])
    assert not any(p.kind is inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values()), \
        "ecad_route_pad_to_pad must never declare **kwargs"
    for need in ("from_ref", "from_pad", "to_ref", "to_pad", "layer", "width", "doc_id"):
        assert need in sig.parameters, f"missing declared parameter {need}"
    print("  [tool_declares_real_parameters_not_kwargs] PASS")


def test_route_diff_pair_is_registered_and_forwards_rpc(monkeypatch) -> None:
    """The surgical pair tool is callable and forwards the resolved doc plus exact pair."""
    tools = _tools()
    assert "ecad_route_diff_pair" in tools
    pcb = _divider_board(tools)
    seen = {}
    original_rpc = ecad_common._rpc

    def fake_rpc(method, params):
        if method != "ecad_route_diff_pair":
            return original_rpc(method, params)
        seen.update(method=method, params=params)
        return {
            "revision": pcb.revision + 1,
            "report": {
                "routed": True, "length_p": 12.4, "length_n": 12.35,
                "skew_mm": 0.05, "coupled_pct": 96.0,
            },
        }

    monkeypatch.setattr(ecad_common, "_rpc", fake_rpc)
    r = _call(tools, "ecad_route_diff_pair", net_p="USB_D+", net_n="USB_D-",
              opts={"diff_gap": 0.18, "length_tol": 0.1})

    assert seen == {
        "method": "ecad_route_diff_pair",
        "params": {
            "doc_id": pcb.doc_id, "net_p": "USB_D+", "net_n": "USB_D-",
            "opts": {"diff_gap": 0.18, "length_tol": 0.1},
        },
    }
    assert r["ok"] and r["routed"]
    assert r["skew_mm"] == 0.05 and r["coupled_pct"] == 96.0
    assert "skew=0.050mm" in r["hint"] and "coupled=96%" in r["hint"]


def test_route_diff_pair_coerces_json_string_opts(monkeypatch) -> None:
    """Stringified objects from tolerant model calls reach the RPC as real mappings."""
    tools = _tools()
    pcb = _divider_board(tools)
    seen = {}
    original_rpc = ecad_common._rpc

    def fake_rpc(method, params):
        if method != "ecad_route_diff_pair":
            return original_rpc(method, params)
        seen.update(method=method, params=params)
        return {"revision": pcb.revision + 1,
                "report": {"routed": True, "skew_mm": 0.08, "coupled_pct": 90.0}}

    monkeypatch.setattr(ecad_common, "_rpc", fake_rpc)
    r = _call(tools, "ecad_route_diff_pair", net_p="CLK_P", net_n="CLK_N",
              opts='{"pitch": 0.15, "diff_gap": 0.2}')

    assert r["ok"]
    assert seen["params"]["opts"] == {"pitch": 0.15, "diff_gap": 0.2}


def test_route_diff_pair_missing_or_unknown_net_teaches(monkeypatch) -> None:
    """Missing names are rejected locally; an engine unknown-net error becomes guidance."""
    tools = _tools()
    _divider_board(tools)
    called = False
    original_rpc = ecad_common._rpc

    def fake_rpc(method, params):
        nonlocal called
        if method != "ecad_route_diff_pair":
            return original_rpc(method, params)
        called = True
        raise ecad_pcb_tools.OpError(
            "not_found", "unknown net 'NO_SUCH_NET'", {"net": "NO_SUCH_NET"})

    monkeypatch.setattr(ecad_common, "_rpc", fake_rpc)
    missing = _call(tools, "ecad_route_diff_pair", net_p="", net_n="USB_D-")
    assert not missing["ok"] and "required" in missing["error"].lower()
    assert not called, "a missing required net must not reach the RPC"

    unknown = _call(tools, "ecad_route_diff_pair",
                    net_p="NO_SUCH_NET", net_n="USB_D-")
    assert called and not unknown["ok"]
    assert "unknown net" in unknown["error"].lower()
    assert "exact" in unknown["hint"].lower()
    assert unknown["next_actions"]


def test_kicad_bound_board_saves_and_refuses_locked_mutation(tmp_path) -> None:
    from services.mcp import core_bridge

    tools = _tools()
    board_path = tmp_path / "board.kicad_pcb"
    created = _call(tools, "ecad_new_pcb", name="board", path=str(board_path))
    assert created["ok"] and created["path"] == str(board_path)
    assert board_path.is_file() and board_path.with_suffix(".kicad_pro").is_file()

    before = board_path.read_bytes()
    lock = board_path.with_name("~" + board_path.name + ".lck")
    lock.write_text("KiCad lock", encoding="utf-8")
    blocked = _call(tools, "ecad_add_zone", net="GND", rect_or_polygon=[0, 0, 10, 10])
    assert not blocked["ok"] and blocked["code"] == "kicad_locked", blocked
    blocked_route = _call(tools, "ecad_autoroute", doc_id=created["doc_id"])
    assert not blocked_route["ok"] and blocked_route["code"] == "kicad_locked", blocked_route
    assert board_path.read_bytes() == before
    lock.unlink()

    zone = _call(tools, "ecad_add_zone", net="GND", rect_or_polygon=[0, 0, 10, 10])
    assert zone["ok"], zone
    assert board_path.read_bytes() != before
    reopened = core_bridge.call("ecad_open", {"path": str(board_path)})
    try:
        assert reopened["tree"]["zones"], reopened
    finally:
        core_bridge.call("ecad_close", {"doc_id": reopened["doc_id"]})


def test_overlapping_pours_of_two_nets_stay_apart(tmp_path) -> None:
    from services.mcp import core_bridge

    tools = _tools()
    board = _call(tools, "ecad_new_pcb", name="pours", path=str(tmp_path / "pours.kicad_pcb"))
    assert board["ok"], board
    doc_id = board["doc_id"]
    tree = core_bridge.call("ecad_tree", {"doc_id": doc_id})
    doc = {**tree["tree"], "nets": [*tree["tree"]["nets"], {"name": "VCC", "class": "default"}]}
    core_bridge.call("ecad_swap_doc", {
        "doc_id": doc_id, "base_revision": tree["revision"], "doc": doc})
    small = _call(tools, "ecad_add_zone", net="VCC", rect_or_polygon=[10, 10, 20, 20], doc_id=doc_id)
    plane = _call(tools, "ecad_add_zone", net="GND", rect_or_polygon=[2, 2, 40, 30], doc_id=doc_id)
    assert small["ok"] and plane["ok"] and plane["priority"] == 0, (small, plane)
    filled = _call(tools, "ecad_fill_zones", doc_id=doc_id)
    assert filled["zones_filled"] == 2 and not filled["warnings"], filled
    result = core_bridge.call("ecad_tree", {"doc_id": doc_id})
    assert [z.get("priority", 0) for z in result["tree"]["zones"]] == [1, 0]
    assert not [v for v in core_bridge.call("ecad_rebuild", {"doc_id": doc_id})["compile"]["drc"]
                if v["rule"] == "zone_clearance"]


def test_kicad_external_change_conflict_is_not_overwritten(tmp_path) -> None:
    from services.mcp import core_bridge

    tools = _tools()
    board_path = tmp_path / "conflict.kicad_pcb"
    created = _call(tools, "ecad_new_pcb", name="conflict", path=str(board_path))
    assert created["ok"], created
    tree = core_bridge.call("ecad_tree", {"doc_id": created["doc_id"]})
    core_bridge.call("ecad_apply_ops", {
        "doc_id": created["doc_id"], "base_revision": tree["revision"],
        "ops": [{"op": "pcb_add_zone", "net": "GND", "layer": "F.Cu",
                 "polygon": [[0, 0], [10, 0], [10, 10], [0, 10]]}],
    })
    external = board_path.read_bytes() + b"\n"
    board_path.write_bytes(external)
    blocked = _call(tools, "ecad_add_zone", net="GND",
                    rect_or_polygon=[20, 20, 30, 30], doc_id=created["doc_id"])
    assert not blocked["ok"] and blocked["code"] == "external_change", blocked
    assert "changed on disk" in blocked["error"], blocked
    assert board_path.read_bytes() == external

    board_path.unlink()
    blocked = _call(tools, "ecad_add_zone", net="GND",
                    rect_or_polygon=[20, 20, 30, 30], doc_id=created["doc_id"])
    assert not blocked["ok"] and blocked["code"] == "external_change", blocked
    assert "gone from disk" in blocked["error"], blocked
    assert not board_path.exists()


def test_kicad_footprints_and_project_fab_outputs(tmp_path) -> None:
    tools = _tools()
    if not _call(tools, "ecad_kicad_status")["found"]:
        pytest.skip("KiCad and its footprint libraries are required")
    found = _call(tools, "ecad_find_footprint", query="R_0603_1608Metric", limit=10)
    assert found["ok"] and any(
        fp["fpid"] == "Resistor_SMD:R_0603_1608Metric"
        for fp in found["footprints"]), found
    schematic = _call(tools, "ecad_new_schematic", name="fab_board")
    assert schematic["ok"], schematic
    symbol = _call(tools, "ecad_place_symbol", libid="Device:R", x=10, y=10,
                   ref="R1", value="10k", footprint="Resistor_SMD:R_0603_1608Metric")
    assert symbol["ok"], symbol
    created = _call(tools, "ecad_new_pcb", name="fab_board")
    assert created["ok"], created
    board_path = tmp_path / "fab_board" / "fab_board.kicad_pcb"
    assert created["path"] == str(board_path)
    pcb = ecad_session.get_session(created["doc_id"])
    points = [[0, 0], [30, 0], [30, 20], [0, 20]]
    ecad_session.apply_ops(pcb, pcb.revision, [{
        "op": "pcb_set_outline", "closed": True,
        "shapes": [{"type": "line", "p1": points[i], "p2": points[(i + 1) % 4]}
                   for i in range(4)],
    }, {"op": "pcb_add_footprint", "fpid": "Resistor_SMD:R_0603_1608Metric",
         "ref": "R1", "value": "10k", "pos": [10, 10]}])
    outputs = [_call(tools, "ecad_export", kind=kind, doc_id=pcb.doc_id)
               for kind in ("gerber", "cpl", "bom")]
    for output in outputs:
        assert output["ok"] and output["paths"], output
        assert all((tmp_path / "fab_board" / "fab") in Path(p).parents
                   and Path(p).is_file() for p in output["paths"])
    assert outputs[1]["path"] != outputs[2]["path"]
    assert "R1" in Path(outputs[2]["path"]).read_text(encoding="utf-8")
    assert not any("No sibling schematic" in w for w in outputs[2]["warnings"])


def main() -> None:
    test_route_pad_to_pad_lands_on_the_pads()
    test_route_across_two_nets_is_refused_and_board_unchanged()
    test_manual_trace_is_visible_to_drc()
    test_solved_net_class_width_is_used_when_width_omitted()
    test_layer_change_inserts_a_via()
    test_unknown_endpoints_teach_instead_of_substituting()
    test_tool_declares_real_parameters_not_kwargs()
    print("ALL PASS")


if __name__ == "__main__":
    main()


def test_ecad_open_of_a_path_survives_a_forgotten_session_and_reloads_a_changed_file(
        tmp_path) -> None:
    """#373: ecad_open(path) answered "no open ECAD document 'ecadcpp00000002'" (an id the
    caller never passed) after the engine forgot the session bound to that path."""
    import shutil

    from services.mcp.ecad_common import _rpc, ecad_session

    tools = _tools()
    path = tmp_path / "board.kicad_pcb"
    first = ecad_session.new_session("pcb", "board", path=str(path))
    _rpc("ecad_close", {"doc_id": first.doc_id})  # the engine forgets; the handle stays
    r = _call(tools, "ecad_open", path=str(path))
    assert r["ok"] and r["doc_id"] != first.doc_id, r

    # pcbnew rewrites the file while it is open here: opening it again reloads it.
    other = ecad_session.new_session("pcb", "other", path=str(tmp_path / "other.kicad_pcb"))
    pts = [(0, 0), (30, 0), (30, 20), (0, 20)]
    board = other.doc
    board["outline"] = {"closed": True, "shapes": [
        {"type": "line", "p1": list(pts[i]), "p2": list(pts[(i + 1) % 4])} for i in range(4)]}
    ecad_session.swap_doc(other, board)
    ecad_session.save(other)
    shutil.copyfile(tmp_path / "other.kicad_pcb", path)
    again = _call(tools, "ecad_open", path=str(path))
    assert again["ok"] and again["doc_id"] == r["doc_id"], again
    assert any("changed on disk" in w for w in again["warnings"]), again
    assert ecad_session.get_session(again["doc_id"]).doc["outline"]["shapes"], again


def test_set_board_specs_gives_a_four_layer_board_a_four_layer_stackup() -> None:
    """#374: a board pcbnew had raised to 4 copper layers kept a 2-layer stackup, so its
    In1.Cu/In2.Cu roles were refused."""
    tools = _tools()
    _call(tools, "ecad_new_pcb", name="four")
    session = ecad_session.get_session(_ECAD["current_pcb"])
    board = session.doc
    board["stackup"]["copper_layers"] = 4  # the count changed, the listed stackup did not
    ecad_session.swap_doc(session, board)
    r = _call(tools, "ecad_set_board_specs", fab="jlcpcb",
              layer_roles={"In1.Cu": "plane_gnd", "In2.Cu": "plane_pwr"})
    assert r["ok"], r
    copper = [l["id"] for l in r["stackup"]["layers"] if l["type"] == "copper"]
    assert copper == ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"], r["stackup"]
    assert "jlc_4layer_7628" in r["warnings"][0], r["warnings"]
    assert r["specs"]["layer_roles"] == {"In1.Cu": "plane_gnd", "In2.Cu": "plane_pwr"}
    again = _call(tools, "ecad_set_board_specs", etch_mm=0.01)
    assert again["ok"] and not again["warnings"], again


def test_ecad_new_pcb_makes_a_four_layer_board(tmp_path) -> None:
    """#369: ecad_new_pcb had no way to ask for 4 copper layers."""
    from services.mcp.ecad_common import _rpc

    tools = _tools()
    path = tmp_path / "four.kicad_pcb"
    r = _call(tools, "ecad_new_pcb", name="four", path=str(path), copper_layers=4)
    assert r["ok"] and r["copper_layers"] == 4 and r["stackup_profile"] == "jlc_4layer_7628", r
    reread = _rpc("ecad_open", {"path": str(path)})["tree"]  # what the file on disk says
    assert reread["stackup"]["copper_layers"] == 4
    copper = [l["id"] for l in reread["stackup"]["layers"] if l["type"] == "copper"]
    assert copper == ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"], reread["stackup"]
    bad = _call(tools, "ecad_new_pcb", name="odd", copper_layers=3)
    assert not bad["ok"] and "2, 4 or 6" in bad["hint"], bad


def _crossing_four_layer_board() -> dict:
    import copy

    from services.ecad import stackup

    prof = stackup.profiles_for_layers(4)[0]
    fps, nets = [], []
    pad = lambda i, x, y, net: {"id": f"p{i}", "number": "1", "pos": [0, 0], "size": [1.2, 1.2],
        "type": "tht", "drill": 0.6, "shape": "circle",
        "layers": ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"], "net": net}
    k = 0
    for i in range(8):
        for (x, y, net) in ((2, 4 + i * 2.5, f"H{i}"), (38, 4 + i * 2.5, f"H{i}"),
                            (4 + i * 4, 1.5, f"V{i}"), (4 + i * 4, 26, f"V{i}")):
            k += 1
            fps.append({"id": f"fp{k}", "ref": f"J{k}", "fpid": "x:y", "pos": [x, y], "angle": 0,
                        "side": "top", "pads": [pad(k, x, y, net)], "graphics": []})
        nets += [{"name": f"H{i}"}, {"name": f"V{i}"}]
    nets.append({"name": "GND"})
    poly = [[0.5, 0.5], [39.5, 0.5], [39.5, 27.5], [0.5, 27.5]]
    return {"schema": "aicad.pcb/1", "name": "planes",
            "stackup": {"copper_layers": 4, "layers": copy.deepcopy(prof["stackup_layers"])},
            "outline": {"closed": True, "shapes": [{"type": "line", "p1": a, "p2": b} for a, b in
                (([0, 0], [40, 0]), ([40, 0], [40, 28]), ([40, 28], [0, 28]), ([0, 28], [0, 0]))]},
            "footprints": fps, "nets": nets, "tracks": [], "vias": [],
            "zones": [{"id": "z1", "net": "GND", "layer": "In1.Cu", "polygon": poly}]}


def test_autoroute_keeps_signal_tracks_out_of_a_plane_layer() -> None:
    """#375: a GND pour on In1.Cu got 595 signal tracks; there was no layer or net control."""
    from collections import Counter

    from services.mcp.ecad_common import ecad_session

    tools = _tools()

    def route(**kw):
        s = ecad_session.open_session(_crossing_four_layer_board())
        r = _call(tools, "ecad_autoroute", doc_id=s.doc_id, **kw)
        assert r["ok"], r
        return r, Counter(t["layer"] for t in ecad_session.get_session(s.doc_id).doc["tracks"])

    r, layers = route()
    assert r["plane_layers"] == {"In1.Cu": ["GND"]} and not r["failed_nets"], r
    assert "In1.Cu" not in layers and layers, layers
    # naming the layers routes on exactly those, plane or not
    r, layers = route(layers=["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"])
    assert r["plane_layers"] == {} and r["open_pours"] == {"In1.Cu": ["GND"]}, r
    # an opened pour layer is used where the other layers are full (#439)
    r, layers = route(layers=["F.Cu", "In1.Cu"])
    assert "In1.Cu" in layers and not r["failed_nets"], (r, layers)
    r, layers = route(layers=["F.Cu", "B.Cu"])
    assert set(layers) <= {"F.Cu", "B.Cu"}, layers
    r, _ = route(skip_nets=["H0"])
    assert r["skipped_nets"] == ["H0"] and "H0" not in r["routed_nets"] + r["failed_nets"], r


def test_autoroute_refills_the_pours_around_its_tracks(monkeypatch) -> None:
    """#376: the board was saved with the pours filled around the old copper, so KiCad's DRC
    called every new track and via that crossed a pour a short."""
    from services.mcp.ecad_common import ecad_session

    tools = _tools()
    s = ecad_session.open_session(_crossing_four_layer_board())
    calls = []
    real = ecad_session.mutate_rpc

    def spy(session, method, params):
        calls.append(method)
        return real(session, method, params)

    monkeypatch.setattr(ecad_session, "mutate_rpc", spy)
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id)
    assert r["ok"] and r["routed_nets"], r
    assert calls == ["ecad_autoroute", "ecad_fill_zones"], calls
    assert r["revision"] == ecad_session.get_session(s.doc_id).revision


def test_autoroute_dry_run_leaves_the_board_and_its_file_alone(tmp_path) -> None:
    """#378: a routing run wrote straight to the .kicad_pcb, with no way to try it first."""
    from services.mcp.ecad_common import ecad_session

    tools = _tools()
    path = tmp_path / "dry.kicad_pcb"
    s = ecad_session.open_session(_crossing_four_layer_board(), path=str(path))
    on_disk, revision = path.read_bytes(), ecad_session.get_session(s.doc_id).revision
    open_before = len(ecad_session.iter_sessions())
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id, dry_run=True)
    assert r["ok"] and r["dry_run"] and r["routed_nets"] and r["doc_id"] == s.doc_id, r
    board = ecad_session.get_session(s.doc_id)
    assert board.revision == revision and not board.doc.get("tracks")
    assert path.read_bytes() == on_disk
    assert len(ecad_session.iter_sessions()) == open_before  # the trial copy was closed
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id)
    assert r["ok"] and ecad_session.get_session(s.doc_id).doc["tracks"]


def test_autoroute_dry_run_writes_nothing_into_the_project(tmp_path) -> None:
    """A dry run's trial copy was an unbound session, so routing it bound it to a fresh
    ``<project>/<board>-N/<board>-N.kicad_pcb``: every dry run left a stray folder holding a
    routed copy of the board in the user's project. The copy belongs in the cache."""
    from services import paths

    tools = _tools()
    board = tmp_path / "electronics" / "dry" / "dry.kicad_pcb"
    board.parent.mkdir(parents=True)
    s = ecad_session.open_session(_crossing_four_layer_board(), path=str(board))
    before = sorted(p.relative_to(tmp_path) for p in tmp_path.rglob("*"))
    for _ in range(2):
        r = _call(tools, "ecad_autoroute", doc_id=s.doc_id, dry_run=True)
        assert r["ok"] and r["dry_run"] and r["routed_nets"], r
    assert sorted(p.relative_to(tmp_path) for p in tmp_path.rglob("*")) == before
    scratch = Path(paths.CACHE) / "ecad-scratch"
    assert not scratch.exists() or not any(scratch.iterdir())  # the trial was cleaned up
    # A real run still saves the board where it is.
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id)
    assert r["ok"] and "(segment" in board.read_text(encoding="utf-8")


def test_jlcpcb_bom_and_cpl_columns(tmp_path) -> None:
    """#381: the BOM had a row per part and no LCSC column, so JLCPCB could not take it."""
    import csv

    from services.mcp.ecad_common import ecad_session
    from services.mcp.ecad_pcb_tools import _jlc_cpl_rewrite

    board = _crossing_four_layer_board()
    for i, fp in enumerate(board["footprints"][:5]):
        fp.update(ref=f"C{10 - i}", value="100n", fpid="Capacitor_SMD:C_0402_1005Metric",
                  fields={"LCSC": "C1525"})
    board["footprints"][5].update(ref="R1", value="10k", fpid="Resistor_SMD:R_0402_1005Metric")
    board["footprints"][6].update(ref="R2", attr_flags=["dnp"])
    board["footprints"] = board["footprints"][:7]
    s = ecad_session.open_session(board)
    out = tmp_path / "bom.csv"
    r = _call(_tools(), "ecad_export", kind="bom", path=str(out), doc_id=s.doc_id,
              opts={"format": "jlcpcb"})
    assert r["ok"] and r["format"] == "jlcpcb", r
    rows = list(csv.reader(out.open()))
    assert rows[0] == ["Comment", "Designator", "Footprint", "LCSC Part #"]
    assert ["100n", "C6,C7,C8,C9,C10", "C_0402_1005Metric", "C1525"] in rows, rows
    assert not any("R2" in row[1] for row in rows)  # do-not-populate stays off the BOM
    assert any("R1" in w for w in r["warnings"]), r["warnings"]  # no LCSC number

    pos = tmp_path / "pos.csv"
    pos.write_text('Ref,Val,Package,PosX,PosY,Rot,Side\n'
                   '"C1","100n","C_0402",10.5,-3.25,90.000000,top\n'
                   '"U1","MCU","QFN",1,2,180,bottom\n')
    _jlc_cpl_rewrite(str(pos))
    assert list(csv.reader(pos.open())) == [
        ["Designator", "Mid X", "Mid Y", "Layer", "Rotation"],
        ["C1", "10.5000mm", "-3.2500mm", "Top", "90"],
        ["U1", "1.0000mm", "2.0000mm", "Bottom", "180"]]


def test_jlcpcb_bom_groups_one_lcsc_part_whatever_its_values(tmp_path) -> None:
    """#423: 24 connectors on one LCSC part, valued MOTOR 1..24, were 24 BOM rows."""
    import csv

    from services.mcp.ecad_common import ecad_session

    board = _crossing_four_layer_board()
    fps = board["footprints"][:4]
    for i, fp in enumerate(fps, start=1):
        fp.update(ref=f"J{i}", value=f"MOTOR {i}" if i < 4 else "MOTOR 1",
                  fpid="Connector_JST:JST_ZH_B6B-ZR_1x06_P1.50mm_Vertical",
                  fields={"LCSC": "C495631"})
    board["footprints"] = fps
    s = ecad_session.open_session(board)
    out = tmp_path / "bom.csv"
    r = _call(_tools(), "ecad_export", kind="bom", path=str(out), doc_id=s.doc_id,
              opts={"format": "jlcpcb"})
    assert r["ok"], r
    rows = list(csv.reader(out.open()))
    assert rows[1:] == [["MOTOR 1", "J1,J2,J3,J4", "JST_ZH_B6B-ZR_1x06_P1.50mm_Vertical",
                         "C495631"]], rows
    r = _call(_tools(), "ecad_export", kind="bom", path=str(out), doc_id=s.doc_id,
              opts={"format": "jlcpcb", "group_by": "value"})
    assert r["ok"] and len(list(csv.reader(out.open()))) == 4, r
    bad = _call(_tools(), "ecad_export", kind="bom", path=str(out), doc_id=s.doc_id,
                opts={"format": "jlcpcb", "group_by": "mpn"})
    assert not bad["ok"]
