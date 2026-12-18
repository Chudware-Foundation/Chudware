"""Tests for the ``cam_nest`` MCP tool: request shaping and nest-to-cut2d handoff."""
from __future__ import annotations

import asyncio
import json

import pytest

pytest.importorskip("mcp")

from mcp.server.fastmcp import FastMCP  # noqa: E402
from services.mcp import cam_tools as ct  # noqa: E402

_SQUARE = [[0, 0], [10, 0], [10, 10], [0, 10]]
_NEST = {
    "schema": "aicad.cam_nest/1", "ok": True, "complete": True, "warnings": [],
    "placements": [{"part_id": "part1", "instance": 0, "sheet": 0, "rotation_deg": 0,
                    "mirrored": False, "translate": [5, 5]}],
    "sheets": [{"index": 0, "sheet_id": "S1", "utilization": 0.1, "part_count": 1,
                "contours": [[[5, 5], [15, 5], [15, 15], [5, 15]]], "open_paths": []}],
    "unplaced": [], "stats": {"sheets_used": 1, "parts_placed": 1, "parts_requested": 1},
}


def _call_tool(mcp, name: str, args: dict) -> dict:
    async def _run():
        _content, structured = await mcp.call_tool(name, args)
        text = structured.get("result") if isinstance(structured, dict) else None
        return json.loads(text) if isinstance(text, str) else text

    return asyncio.run(_run())


def _register(monkeypatch, calls: list):
    def fake_call(method, params=None):
        calls.append((method, params))
        if method == "cam_nest":
            return json.loads(json.dumps(_NEST))
        if method == "cam_apply_ops":
            return {"revision": 2, "id_map": {"_s0": "op7"}, "tree": {"setups": []}}
        raise AssertionError(f"unexpected engine method {method}")

    monkeypatch.setattr(ct.cb, "call", fake_call)
    monkeypatch.setitem(ct._CAM, "doc_id", "cam-1")
    mcp = FastMCP("cam-nest")
    ct.register_cam_tools(mcp)
    return mcp


def test_cam_nest_passes_plain_contours_and_options(monkeypatch):
    calls: list = []
    mcp = _register(monkeypatch, calls)
    result = _call_tool(mcp, "cam_nest", {
        "sheets": [{"width": 100, "height": 50}], "contours": [_SQUARE], "quantity": 3,
        "spacing": 2, "margin": 5, "rotation_step_deg": 0})
    assert result["ok"] is True
    method, params = calls[0]
    assert method == "cam_nest"
    assert params["contours"] == [_SQUARE] and params["quantity"] == 3
    assert params["spacing"] == 2 and params["margin"] == 5 and params["rotation_step_deg"] == 0
    assert "parts" not in params
    assert result["sheets"][0]["contours"]  # raw contours returned when no ops are added


def test_cam_nest_adds_one_cut2d_op_per_sheet(monkeypatch):
    calls: list = []
    mcp = _register(monkeypatch, calls)
    result = _call_tool(mcp, "cam_nest", {
        "sheets": [{"width": 100, "height": 50}],
        "parts": [{"id": "a", "contours": [_SQUARE], "quantity": 1}],
        "add_cut_ops": True, "tool_number": 3, "op_params": {"feed_rate": 2500}})
    assert [c[0] for c in calls] == ["cam_nest", "cam_apply_ops"]
    op = calls[1][1]["ops"][0]["operation"]
    assert op["type"] == "cut2d" and op["tool_number"] == 3 and op["comp_side"] == "left"
    assert op["feed_rate"] == 2500
    assert op["geometry"] == {"contours": _NEST["sheets"][0]["contours"]}
    sheet = result["sheets"][0]
    assert sheet["op_id"] == "op7" and "contours" not in sheet
    assert "1 cut2d operation" in result["changes"]
