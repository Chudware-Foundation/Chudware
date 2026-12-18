"""Tests for the machining-library MCP tools (cam_library_*, contracts/cam.md §9).

The wrapper tests fake the engine; the end-to-end test drives the real libchudware RPCs
against the shipped starter library and the format fixtures under
testdata/fixtures/mfg/tool_library, and skips when the native engine is unavailable.
"""
from __future__ import annotations

import asyncio
import json
import os
from pathlib import Path

import pytest

from services.mcp import core_bridge as cb
from services.mcp.test_cam_tools import _unshadow_mcp_sdk

_unshadow_mcp_sdk()

_REPO = Path(__file__).resolve().parents[2]
_FIXTURES = _REPO / "testdata" / "fixtures" / "mfg" / "tool_library"
_STARTER = _REPO / "core" / "data" / "cam" / "library.json"
_LIBRARY_TOOLS = {"cam_library_search", "cam_library_get", "cam_library_save", "cam_library_delete",
                  "cam_library_import", "cam_library_export", "cam_library_apply"}


def _registered(monkeypatch, fake_call):
    from mcp.server.fastmcp import FastMCP
    from services.mcp import cam_tools as ct

    monkeypatch.setattr(ct.cb, "call", fake_call)
    mcp = FastMCP("test-cam-library")
    ct.register_cam_tools(mcp)
    return ct, mcp


def _call(mcp, name, args):
    async def _run():
        _c, structured = await mcp.call_tool(name, args)
        text = structured.get("result") if isinstance(structured, dict) else None
        return json.loads(text) if isinstance(text, str) else text
    return asyncio.run(_run())


def test_library_tools_are_registered_and_documented(monkeypatch):
    from services.mcp.cad_guide import cad_guide_text
    from services.mcp import server
    from services.agent.tool_guidance import TOOL_GUIDANCE

    _ct, mcp = _registered(monkeypatch, lambda *a, **k: {})
    names = {t.name for t in asyncio.run(mcp.list_tools())}
    assert _LIBRARY_TOOLS <= names
    guide = cad_guide_text("cam")
    for name in _LIBRARY_TOOLS - {"cam_library_delete"}:
        assert name in guide, name
    assert "aicad.cam_library/1" in guide
    text = server._FULL_INSTRUCTIONS
    assert "cam_library_search" in text and "cam_library_apply" in text and "cam_library_import" in text
    for name in _LIBRARY_TOOLS:
        assert TOOL_GUIDANCE.get(name, {}).get("prompt_note"), name


def test_search_maps_tool_type_aliases_and_drops_empty_filters(monkeypatch):
    seen = {}

    def fake(method, params=None):
        seen[method] = dict(params or {})
        return {"results": [], "total": 0}

    _ct, mcp = _registered(monkeypatch, fake)
    _call(mcp, "cam_library_search", {"query": "ball", "type": "ballnose", "diameter": 6})
    assert seen["cam_library_search"] == {"limit": 25, "query": "ball", "type": "endmill_ball",
                                          "diameter": 6.0}
    _call(mcp, "cam_library_search", {"type": "adaptive2d"})
    assert seen["cam_library_search"]["type"] == "adaptive2d"  # an operation type passes through


def test_save_canonicalizes_type_and_refuses_unknown_types(monkeypatch):
    calls = []

    def fake(method, params=None):
        calls.append((method, params))
        return {"id": "x", "kind": "tool", "replaced": False, "path": "/lib.json"}

    _ct, mcp = _registered(monkeypatch, fake)
    out = _call(mcp, "cam_library_save", {"entry": {"name": "x", "tool": {"type": "Ball", "diameter": 6}}})
    assert calls[-1][1]["entry"]["tool"]["type"] == "endmill_ball"
    assert "saved" in out["changes"]
    calls.clear()
    out = _call(mcp, "cam_library_save", {"entry": {"name": "x", "tool": {"type": "spork", "diameter": 6}}})
    assert calls == [] and "unknown tool type" in json.dumps(out)


def test_apply_targets_the_current_job(monkeypatch):
    seen = {}

    def fake(method, params=None):
        seen[method] = dict(params or {})
        return {"op_id": "op7", "tool_number": 2, "notes": ["added T2 Flat end mill 6 mm"], "revision": 3}

    ct, mcp = _registered(monkeypatch, fake)
    monkeypatch.setitem(ct._CAM, "doc_id", None)
    assert "cam_new_job" in json.dumps(_call(mcp, "cam_library_apply", {"id": "adaptive_rough_6"}))
    monkeypatch.setitem(ct._CAM, "doc_id", "doc-9")
    out = _call(mcp, "cam_library_apply", {"id": "adaptive_rough_6", "kind": "template",
                                            "operation": {"geometry": {"regions": []}}})
    assert seen["cam_library_apply"]["doc_id"] == "doc-9"
    assert seen["cam_library_apply"]["operation"] == {"geometry": {"regions": []}}
    assert "op7" in out["changes"] and "added T2" in out["changes"]


def test_import_and_export_resolve_paths_in_the_project(tmp_path, monkeypatch):
    seen = {}

    def fake(method, params=None):
        seen[method] = dict(params or {})
        return {"imported": [{}], "format": "linuxcnc", "saved": True, "count": 2}

    _ct, mcp = _registered(monkeypatch, fake)
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    _call(mcp, "cam_library_import", {"path": "tools.tbl", "units": "inch"})
    assert seen["cam_library_import"]["path"] == str(tmp_path / "tools.tbl")
    assert seen["cam_library_import"]["units"] == "inch"
    _call(mcp, "cam_library_export", {"path": "out.fctl", "ids": ["endmill_flat_6"]})
    assert seen["cam_library_export"] == {"path": str(tmp_path / "out.fctl"), "ids": ["endmill_flat_6"]}


def test_starter_library_is_small_generic_and_well_formed():
    doc = json.loads(_STARTER.read_text(encoding="utf-8"))
    assert doc["schema"] == "aicad.cam_library/1"
    assert _STARTER.stat().st_size < 100_000
    ids = [e["id"] for k in ("tools", "holders", "templates") for e in doc[k]]
    assert len(ids) == len(set(ids))
    types = {t["tool"]["type"] for t in doc["tools"]}
    for needed in ("endmill_flat", "endmill_ball", "endmill_bull", "drill", "spot_drill", "center_drill",
                   "tap", "chamfer_mill", "vbit", "face_mill", "thread_mill", "turning_general",
                   "grooving_tool", "threading_tool", "parting_tool", "boring_bar_id", "laser_head",
                   "plasma_torch", "waterjet_head"):
        assert needed in types, needed
    taps = {t["tool"]["diameter"] for t in doc["tools"] if t["tool"]["type"] == "tap"}
    assert {3, 4, 5, 6, 8, 10, 12} <= taps
    holders = {h["id"] for h in doc["holders"]}
    tools = {t["id"] for t in doc["tools"]}
    for t in doc["tools"]:
        assert t.get("holder_id", next(iter(holders))) in holders
        assert "vendor" not in t and "product_id" not in t
    for tpl in doc["templates"]:
        assert tpl.get("tool_id", next(iter(tools))) in tools


@pytest.mark.skipif(not cb.available(), reason="native engine unavailable")
def test_engine_round_trip_import_apply(tmp_path, monkeypatch):
    """Real RPCs: import a LinuxCNC table into a private user library, search it, apply a
    starter template to a job and export the user tools to FreeCAD."""
    monkeypatch.setenv("CHUDWARE_CAM_LIBRARY", str(tmp_path / "user" / "library.json"))
    monkeypatch.setenv("CHUDWARE_BUNDLED_CAM_LIBRARY", str(_STARTER))
    if os.environ.get("CHUDWARE_ENGINE_DAEMON", "1") != "0":
        pytest.skip("the library env vars only reach an in-process engine (CHUDWARE_ENGINE_DAEMON=0)")
    imp = cb.call("cam_library_import", {"path": str(_FIXTURES / "linuxcnc_mill.tbl"), "id_prefix": "shop_"})
    assert imp["saved"] is True and len(imp["imported"]) == 6
    found = cb.call("cam_library_search", {"query": "spot", "origin": "user"})
    assert [r["id"] for r in found["results"]] == ["shop_spot_drill_90"]
    doc = cb.call("cam_new", {"name": "library"})["doc_id"]
    try:
        cb.call("cam_apply_ops", {"doc_id": doc, "base_revision": -1,
                                  "ops": [{"op": "add_setup", "setup": {"id": "s1"}}]})
        r = cb.call("cam_library_apply", {"doc_id": doc, "kind": "template", "id": "turn_rough_od"})
        assert r["tool_number"] == 1 and r["op_id"]
        tree = cb.call("cam_tree", {"doc_id": doc})["tree"]
        assert tree["tools"][0]["type"] == "turning_general"
        assert tree["setups"][0]["operations"][0]["type"] == "turn_rough"
    finally:
        cb.call("cam_close", {"doc_id": doc})
    out = cb.call("cam_library_export", {"path": str(tmp_path / "fc" / "Shop.fctl"), "origin": "user"})
    assert out["count"] == 6
    assert (tmp_path / "fc" / "shop_6mm_flat_end_mill_3fl.fctb").exists()
