"""Hierarchical KiCad schematics through the ECAD tools.

The fixture (testdata/fixtures/ecad/hierarchy) has a root sheet that shows amp.kicad_sch twice
(amp_a: R101, amp_b: R201) and sub/psu.kicad_sch, which shows filt.kicad_sch from its own
folder. Every part on a sub-sheet must reach the netlist and the board, as in KiCad.
"""
from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path
from typing import Any, Callable

import pytest

from services.mcp.ecad_tools import register_ecad_tools

FIXTURE = Path(__file__).resolve().parents[2] / "testdata" / "fixtures" / "ecad" / "hierarchy"

# KiCad's netlist of the fixture (kicad-cli sch export netlist), as sets of REF.pin.
KICAD_NETS = {
    frozenset({"R1.1", "R101.1"}),
    frozenset({"R1.2", "R201.1"}),
    frozenset({"R101.2", "R201.2", "R301.1"}),
    frozenset({"R301.2", "R401.1"}),
    frozenset({"R401.2"}),
}


@pytest.fixture(autouse=True)
def _isolated_project(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))


class _StubMCP:
    def __init__(self) -> None:
        self.tools: dict[str, Callable] = {}

    def tool(self, *args: Any, **kwargs: Any) -> Callable:
        def deco(fn: Callable) -> Callable:
            self.tools[fn.__name__] = fn
            return fn
        return deco


def _tools() -> dict[str, Callable]:
    mcp = _StubMCP()
    register_ecad_tools(mcp)
    return mcp.tools


def _call(_tools: dict, _name: str, **kwargs: Any) -> dict:
    """Underscore params so a tool's own name= keyword never collides."""
    return json.loads(_tools[_name](**kwargs))


def _project(tmp_path: Path) -> Path:
    target = tmp_path / "hierarchy"
    shutil.copytree(FIXTURE, target)
    return target / "hierarchy.kicad_sch"


def _nets(doc: dict) -> set[frozenset[str]]:
    from services.mcp.ecad_common import netlist_mod

    netlist = netlist_mod.build_netlist(doc)
    return {frozenset(f"{m['ref']}.{m['pin']}" for m in members)
            for members in netlist["nets"].values()}


def test_sub_sheet_parts_reach_the_netlist(tmp_path: Path) -> None:
    from services.mcp.ecad_common import ecad_session

    tools = _tools()
    opened = _call(tools, "ecad_open", path=str(_project(tmp_path)))
    assert opened["ok"], opened
    doc = ecad_session.get_session(opened["doc_id"]).doc
    assert {s["name"] for s in doc["sheets"]} == {"root", "amp_a", "amp_b", "psu", "filter"}
    assert sorted(s["ref"] for s in doc["symbols"]) == ["R1", "R101", "R201", "R301", "R401"]
    assert _nets(doc) == KICAD_NETS


@pytest.mark.skipif(shutil.which("kicad-cli") is None, reason="KiCad 10 is not installed")
def test_the_netlist_matches_kicad(tmp_path: Path) -> None:
    from services.mcp.ecad_common import ecad_session

    root = _project(tmp_path)
    out = tmp_path / "kicad.net"
    subprocess.run(["kicad-cli", "sch", "export", "netlist", "--format", "kicadxml",
                    "-o", str(out), str(root)], check=True, capture_output=True)
    import xml.etree.ElementTree as ET

    kicad = {frozenset(f"{n.get('ref')}.{n.get('pin')}" for n in net.iter("node"))
             for net in ET.parse(out).getroot().iter("net")}
    session = ecad_session.open_path(str(root))
    assert _nets(session.doc) == kicad == KICAD_NETS


def test_a_board_synced_from_a_hierarchy_has_every_part(tmp_path: Path) -> None:
    tools = _tools()
    root = _project(tmp_path)
    assert _call(tools, "ecad_open", path=str(root))["ok"]
    board = _call(tools, "ecad_new_pcb", name="hierarchy",
                  path=str(root.with_suffix(".kicad_pcb")))
    assert board["ok"], board
    synced = _call(tools, "ecad_update_from_sch", net_names="kicad")
    assert synced["ok"], synced
    assert sorted(synced["footprints_added"]) == ["R1", "R101", "R201", "R301", "R401"], synced


def test_an_edit_on_a_sub_sheet_is_saved_to_its_file(tmp_path: Path) -> None:
    tools = _tools()
    root = _project(tmp_path)
    assert _call(tools, "ecad_open", path=str(root))["ok"]
    edited = _call(tools, "ecad_edit_symbol", ref_or_id="R301", value="330")
    assert edited.get("ok"), edited
    psu = (root.parent / "sub" / "psu.kicad_sch").read_text(encoding="utf-8")
    assert '"330"' in psu
    assert '"330"' not in root.read_text(encoding="utf-8")



def test_a_save_creates_no_sheet_file_outside_the_project(tmp_path: Path) -> None:
    """A sheet's Sheetfile comes from the document: one that climbs above the root file's
    folder must not make a save create a file there."""
    import copy

    from services.mcp.ecad_common import OpError, ecad_session

    doc = copy.deepcopy(ecad_session.open_path(str(_project(tmp_path))).doc)
    for sheet in doc["sheets"]:
        if sheet.get("instances_of") == "sub/psu.kicad_sch":
            sheet["instances_of"] = "../escape.kicad_sch"
    trial = ecad_session.open_session(doc)
    (tmp_path / "copy").mkdir()
    with pytest.raises(OpError, match="sub-sheet file must be a .kicad_sch"):
        ecad_session.save(trial, str(tmp_path / "copy" / "root.kicad_sch"))
    assert not (tmp_path / "escape.kicad_sch").exists()
