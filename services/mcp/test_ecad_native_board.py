"""The PCB flow without KiCad: native pour fill, DRC/ERC, 3D board and checked hand routes.

The web app and a fresh install have no KiCad. These tests force that (CHUDWARE_KICAD_CLI
points at nothing) and check that the board can still be poured, checked, routed by hand
around other nets' copper, and brought into the CAD app as a 3D part.

Run:  .venv-mcp/bin/python -m pytest services/mcp/test_ecad_native_board.py -q
"""
from __future__ import annotations

import itertools
import json
import os

import pytest

from services.mcp.ecad_common import ecad_session
from services.mcp.ecad_tools import _ECAD
from services.mcp.test_ecad_pcb_tools import _call, _divider_board, _pad, _tools


@pytest.fixture(autouse=True)
def _no_kicad(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    monkeypatch.setenv("CHUDWARE_KICAD_CLI", str(tmp_path / "no-kicad" / "kicad-cli"))
    monkeypatch.delenv("CHUDWARE_KICAD_DIR", raising=False)


def _errors(drc: dict, rules: tuple[str, ...]) -> list[dict]:
    return [v for v in drc["violations"]
            if v.get("severity") == "error" and v.get("rule") in rules]


def _poured_divider(tools: dict):
    """The divider with its MID pads routed and a whole-board GND pour on F.Cu, filled."""
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"], r
    z = _call(tools, "ecad_add_zone", net="GND", layer="F.Cu")
    assert z["ok"], z
    fill = _call(tools, "ecad_fill_zones")
    assert fill["ok"] and fill["zones_filled"] == 1, fill
    return ecad_session.get_session(_ECAD["current_pcb"])


def test_drc_and_erc_run_natively_without_kicad() -> None:
    tools = _tools()
    _poured_divider(tools)
    drc = _call(tools, "ecad_run_drc")
    assert drc["ok"] and drc["source"] == "native", drc
    assert "KiCad 10 is not installed" in drc["hint"]
    clearance = _errors(drc, ("clearance", "zone_clearance", "short"))
    assert not clearance, f"a correct fill must be clearance-clean: {clearance}"

    erc = _call(tools, "ecad_run_erc", doc_id=_ECAD["current_sch"])
    assert erc["ok"] and erc["source"] == "native", erc


def test_kicad_pours_refill_natively_and_stale_fill_is_flagged() -> None:
    """The demo failure: a board read back from .kicad_pcb has KiCad zones, KiCad is absent,
    and new copper crosses the old fill. The fill must still work, and DRC must say why."""
    tools = _tools()
    pcb = _poured_divider(tools)
    path = pcb.path
    assert path and path.endswith(".kicad_pcb"), path
    ecad_session.save(pcb)
    ecad_session.close_session(pcb.doc_id)  # ecad_open would hand back the live session
    opened = _call(tools, "ecad_open", path=path)
    assert opened["ok"], opened
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    assert all("kicad_extra" in z for z in pcb.doc["zones"]), "zones must come back from KiCad"

    # New copper through the poured area: the saved fill no longer clears it.
    ecad_session.apply_ops(pcb, pcb.revision, [
        {"op": "pcb_add_track", "net": "+5V", "layer": "F.Cu", "kind": "segment",
         "p1": [52.0, 2.0], "p2": [52.0, 28.0], "width": 0.25}])
    stale = _call(tools, "ecad_run_drc")
    assert stale["source"] == "native"
    assert _errors(stale, ("zone_clearance",)), "the stale pour must be reported"
    assert any("ecad_fill_zones" in a for a in stale["next_actions"]), stale["next_actions"]

    fill = _call(tools, "ecad_fill_zones")
    assert fill["ok"] and fill["zones_filled"] == 1, fill
    assert any("native filler" in w for w in fill["warnings"]), fill["warnings"]
    fresh = _call(tools, "ecad_run_drc")
    assert not _errors(fresh, ("clearance", "zone_clearance", "short")), fresh["violation_lines"]


def test_hand_route_goes_around_another_nets_pad_and_stays_drc_clean() -> None:
    """R2 sits beyond R1, so the straight MID line would cross R1's +5V pad."""
    tools = _tools()
    pcb = _divider_board(tools, r1_pos=(20.0, 10.0), r2_pos=(10.0, 10.0))
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"], r
    assert r["mode"] == "routed" and len(r["segments"]) > 1, r
    first, last = r["segments"][0], r["segments"][-1]
    assert max(abs(first["p1"][i] - a["xy"][i]) for i in (0, 1)) < 1e-6
    assert max(abs(last["p2"][i] - b["xy"][i]) for i in (0, 1)) < 1e-6
    drc = _call(tools, "ecad_run_drc")
    ids = {s["id"] for s in r["segments"]} | {v["id"] for v in r["vias"]}
    hits = [v for v in _errors(drc, ("clearance", "short", "edge_clearance"))
            if ids & set(v.get("items") or [])]
    assert not hits, hits


def test_blocked_hand_route_is_refused_naming_the_obstacle() -> None:
    tools = _tools()
    pcb = _divider_board(tools)
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    # A GND wall across the whole board between the two pads, on both layers.
    ecad_session.apply_ops(pcb, pcb.revision, [
        {"op": "pcb_add_track", "net": "GND", "layer": layer, "kind": "segment",
         "p1": [30.0, -1.0], "p2": [30.0, 31.0], "width": 1.0} for layer in ("F.Cu", "B.Cu")])
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    before = json.dumps(pcb.doc["tracks"], sort_keys=True)
    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert not r["ok"] and r["board_changed"] is False, r
    assert r["blockers"] and r["blockers"][0]["net"] == "GND", r["blockers"]
    assert r["blockers"][0]["kind"] == "track" and "GND" in r["error"], r
    after = ecad_session.get_session(_ECAD["current_pcb"])
    assert json.dumps(after.doc["tracks"], sort_keys=True) == before


def test_hand_route_changes_layer_through_a_via_when_one_side_is_walled() -> None:
    tools = _tools()
    pcb = _divider_board(tools)
    # THT MID pads so either layer can finish, and a GND wall on F.Cu only.
    doc = json.loads(json.dumps(pcb.doc))
    for fp in doc["footprints"]:
        for p in fp["pads"]:
            if p.get("net") == "MID":
                p.update(type="tht", layers=["F.Cu", "B.Cu"],
                         drill={"diameter": 0.4, "shape": "round", "offset": [0, 0]})
    ecad_session.swap_doc(pcb, doc)
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    ecad_session.apply_ops(pcb, pcb.revision, [
        {"op": "pcb_add_track", "net": "GND", "layer": "F.Cu", "kind": "segment",
         "p1": [30.0, -1.0], "p2": [30.0, 31.0], "width": 1.0}])
    pcb = ecad_session.get_session(_ECAD["current_pcb"])
    a = _pad(pcb, "R1", net="MID")
    b = _pad(pcb, "R2", net="MID")
    no_via = _call(tools, "ecad_route_pad_to_pad", from_ref="R1", from_pad=a["number"],
                   to_ref="R2", to_pad=b["number"], allow_vias=False)
    assert not no_via["ok"], no_via
    r = _call(tools, "ecad_route_pad_to_pad",
              from_ref="R1", from_pad=a["number"], to_ref="R2", to_pad=b["number"])
    assert r["ok"] and r["mode"] == "routed", r
    assert "B.Cu" in {s["layer"] for s in r["segments"]}, r["segments"]
    drc = _call(tools, "ecad_run_drc")
    ids = {s["id"] for s in r["segments"]} | {v["id"] for v in r["vias"]}
    hits = [v for v in _errors(drc, ("clearance", "short", "hole_to_hole", "edge_clearance"))
            if ids & set(v.get("items") or [])]
    assert not hits, hits


def test_board_to_3d_builds_natively(tmp_path) -> None:
    tools = _tools()
    _poured_divider(tools)
    out = tmp_path / "board.step"
    r = _call(tools, "ecad_to_3d", path=str(out))
    assert r["ok"] and r["engine"] == "native", r
    assert out.is_file() and out.stat().st_size > 1000
    names = [b["name"] for b in r["bodies"]]
    assert names[0] == "Board" and {"R1", "R2"} <= set(names), names
    from services.mcp import core_bridge as cb
    part = r["part_doc_id"]
    assert part
    tree = cb.call("doc_tree", {"doc_id": part})["tree"]
    imports = [f for f in tree["features"] if f.get("type") == "import"]
    assert imports, tree["features"]
    bad = _call(tools, "ecad_to_3d", engine="kicad", path=str(tmp_path / "k.step"))
    assert not bad["ok"] and "native" in json.dumps(bad), bad


def test_cutouts_that_meet_in_a_corner_keep_their_own_corners_in_step(tmp_path) -> None:
    """Separating them is left out for a board where no two loops meet. That must not carry over
    to the next STEP file: OCCT keeps the writer's steps in one object for the whole process."""
    tools = _tools()

    def corners(name: str, second: float) -> int:
        session = ecad_session.get_session(_call(tools, "ecad_new_pcb", name=name)["doc_id"])
        loops = [((0, 0), (20, 20)), ((3, 3), (6, 6)), ((second, second), (9, 9))]
        lines = [{"type": "line", "p1": list(a), "p2": list(b)}
                 for (x, y), (u, v) in loops
                 for a, b in itertools.pairwise([(x, y), (u, y), (u, v), (x, v), (x, y)])]
        ecad_session.apply_ops(session, session.revision, [
            {"op": "pcb_set_outline", "shapes": lines, "closed": True}])
        out = tmp_path / f"{name}.step"
        r = _call(tools, "ecad_to_3d", doc_id=session.doc_id, path=str(out))
        assert r["ok"], r
        return out.read_text().count("VERTEX_POINT(")

    apart = corners("apart", 7)
    assert apart == 24
    assert corners("meeting", 6) == apart
    assert corners("apart_again", 7) == apart
    assert corners("meeting_again", 6) == apart


def test_kicad_only_exports_name_the_native_alternative() -> None:
    tools = _tools()
    _divider_board(tools)
    r = _call(tools, "ecad_export", kind="step")
    assert not r["ok"] and "ecad_to_3d" in json.dumps(r["next_actions"]), r
    g = _call(tools, "ecad_export", kind="gerber", allow_errors=True)
    assert not g["ok"] and "KiCad 10" in g["error"], g


def test_an_import_error_says_to_reload_the_server(monkeypatch, tmp_path) -> None:
    """#382: a long-running server mixed old and new modules after a pull and answered
    "Check the board's closed Edge.Cuts outline" to an ImportError."""
    import sys
    import types

    tools = _tools()
    _poured_divider(tools)
    # A module that no longer has the name: "cannot import name ... from ...".
    monkeypatch.setitem(sys.modules, "services.ecad.threed",
                        types.ModuleType("services.ecad.threed"))
    r = _call(tools, "ecad_to_3d", path=str(tmp_path / "board.step"))
    assert not r["ok"] and "cannot import name" in r["error"], r
    assert r["code"] == "stale_server_code" and "Reload the MCP server" in r["hint"], r
    assert "Edge.Cuts" not in r.get("hint", ""), r


def test_a_board_scale_kicad_drc_reply_is_grouped_by_rule_and_part(monkeypatch) -> None:
    """#385: 341 KB of DRC reply for 291 parts, 50 lines of "Missing connection between
    items" without naming them, and by_rule[].nets empty."""
    from services.mcp import ecad_pcb_tools

    tools = _tools()
    _divider_board(tools)

    def item(text):
        return {"description": text, "uuid": "u", "xy": [0, 0]}

    unconnected = [{"severity": "error", "type": "unconnected_items",
                    "description": "Missing connection between items",
                    "items": [item(f"Pad 1 [N{i}] of R{i} on F.Cu"),
                              item(f"Pad 2 [N{i}] of C{i % 7} on F.Cu")]}
                   for i in range(120)]
    silk = [{"severity": "warning", "type": "silk_overlap", "description": "Silkscreen overlap",
             "items": [item("Line on F.Silkscreen of U1")]}] * 30
    real_rpc = ecad_pcb_tools._rpc

    def fake_rpc(method, params):
        if method == "ecad_kicad_check":
            return {"ok": False, "kind": "drc", "kicad_version": "10.0.9", "violations": silk,
                    "unconnected": unconnected, "parity": [],
                    "counts": {"error": 120, "warning": 30}}
        return real_rpc(method, params)

    monkeypatch.setattr(ecad_pcb_tools, "_rpc", fake_rpc)
    r = _call(tools, "ecad_run_drc")
    assert r["ok"] and r["errors"] == 120 and r["warnings"] == 30, r
    assert len(r["violations"]) == 50 and len(r["violation_lines"]) == 50
    assert r["findings_total"] == 150 and r["findings_omitted"] == 100
    assert "unconnected" not in r and "parity" not in r
    assert "Pad 1 [N0] of R0 on F.Cu" in r["violation_lines"][0], r["violation_lines"][0]
    group = next(g for g in r["by_rule"] if g["rule"] == "unconnected_items")
    assert group["count"] == 120 and len(group["nets"]) == 20 and group["nets_more"] == 100
    assert group["refs"][0] == "C0 (18)" and group["refs_more"] > 0, group["refs"][:3]
    assert len(json.dumps(r)) < 60_000


def test_bom_and_cpl_into_one_folder_keep_both_files(tmp_path, monkeypatch) -> None:
    """#380: both were written as <board>.csv into the folder; the second replaced the first."""
    from services.mcp import ecad_pcb_tools
    from services.mcp.ecad_common import OpError

    tools = _tools()
    _divider_board(tools)
    asked: list[str] = []
    real_rpc = ecad_pcb_tools._rpc

    def fake_rpc(method, params):
        if method == "ecad_export":  # what KiCad would be told to write; it is not installed
            asked.append(params["path"])
            raise OpError("kicad_unavailable", "no KiCad", {})
        return real_rpc(method, params)

    monkeypatch.setattr(ecad_pcb_tools, "_rpc", fake_rpc)
    folder = tmp_path / "fab"
    folder.mkdir()
    _call(tools, "ecad_export", kind="cpl", path=str(folder))
    _call(tools, "ecad_export", kind="bom", path=str(tmp_path / "new") + os.sep)
    _call(tools, "ecad_export", kind="bom", path=str(tmp_path / "mine.csv"))
    assert os.path.dirname(asked[0]) == str(folder) and asked[0].endswith("-cpl.csv"), asked
    assert os.path.dirname(asked[1]) == str(tmp_path / "new") and asked[1].endswith("-bom.csv")
    assert asked[2] == str(tmp_path / "mine.csv")
