"""Sheet-metal CAM: the cam_sheet_metal / cam_bend_plan MCP tools, their guide topic and
the engine RPCs behind them (cam_sheet_metal_flat, cam_sheet_setup, cam_bend_plan)."""
import json
from pathlib import Path

import pytest

from services.mcp import core_bridge as cb
from services.mcp.cad_guide import cad_guide_text


def _tools(monkeypatch, dispatch):
    from services.mcp import cam_tools

    tools = {}

    class Registry:
        def tool(self):
            return lambda fn: tools.setdefault(fn.__name__, fn)

    monkeypatch.setattr(cam_tools, "_wire_materials_registry", lambda: None)
    cam_tools.register_cam_tools(Registry())
    monkeypatch.setattr(cam_tools.cb, "call", dispatch)
    monkeypatch.setitem(cam_tools._CAM, "doc_id", None)
    return cam_tools, tools


def test_guide_routes_sheet_metal_topics():
    text = cad_guide_text("cam")
    for alias in ("cam_sheet_metal", "cam_bend_plan", "press_brake", "bend_plan"):
        assert cad_guide_text(alias) == text
    assert "cam_sheet_metal(" in text and "cam_bend_plan(" in text
    server = (Path(__file__).with_name("server.py")).read_text(encoding="utf-8")
    assert "cam_sheet_metal(process=" in server and "cam_bend_plan()" in server


def test_cam_sheet_metal_develops_the_current_part_into_the_current_job(monkeypatch):
    calls = []

    def dispatch(method, params):
        calls.append((method, params))
        assert method == "cam_sheet_metal_flat"
        return {"thickness": 2.0, "holes": [[[0, 0], [1, 0], [1, 1]]], "bends": [{}],
                "setup": {"doc_id": "cam7", "setup_id": "setup3", "op_ids": ["op1", "op2"],
                          "tree": {"tools": [{}], "setups": [{"operations": [{}, {}]}]}}}

    cam_tools, tools = _tools(monkeypatch, dispatch)
    monkeypatch.setitem(cam_tools._CUR, "doc_id", "part1")
    cam_tools._CAM["doc_id"] = "cam7"
    out = json.loads(tools["cam_sheet_metal"](process="plasma", etch_bends=True, kerf=1.2))
    method, params = calls[0]
    assert params["doc_id"] == "part1"
    assert params["setup"] == {"process": "plasma", "margin": 10.0, "etch_bends": True,
                               "kerf": 1.2, "cam_doc_id": "cam7"}
    assert out["setup"]["job_stats"] == {"tools": 1, "setups": 1, "operations": 2}
    assert "tree" not in out["setup"] and "setup" not in out["flat"]
    assert "plasma setup setup3 with 2 cut operation(s)" in out["changes"]

    calls.clear()
    tools["cam_sheet_metal"](new_job=True)
    assert "cam_doc_id" not in calls[0][1]["setup"]


def test_cam_sheet_metal_and_bend_plan_take_an_inline_flat(monkeypatch):
    flat = {"thickness": 1.5, "outer": [[0, 0], [50, 0], [50, 40], [0, 40]], "bends": []}
    seen = {}

    def dispatch(method, params):
        seen[method] = params
        if method == "cam_sheet_setup":
            return {"doc_id": "cam9", "setup_id": "s1", "op_ids": ["o1"], "tree": {}}
        return {"schema": "aicad.bend_plan/1", "ok": True}

    cam_tools, tools = _tools(monkeypatch, dispatch)
    monkeypatch.setitem(cam_tools._CUR, "doc_id", None)
    out = json.loads(tools["cam_sheet_metal"](flat=flat))
    assert seen["cam_sheet_setup"]["flat"] == flat and out["setup"]["doc_id"] == "cam9"
    assert cam_tools._CAM["doc_id"] == "cam9"
    plan = json.loads(tools["cam_bend_plan"](flat=flat, die={"v_opening": 12}, uts_mpa=300))
    assert plan["ok"] is True
    assert seen["cam_bend_plan"] == {"flat": flat, "die": {"v_opening": 12}, "uts_mpa": 300}
    refused = json.loads(tools["cam_bend_plan"]())
    assert "No current part" in json.dumps(refused)


@pytest.mark.skipif(not cb.available(), reason="native engine unavailable")
def test_engine_bracket_to_cutting_program_and_bend_plan(monkeypatch):
    monkeypatch.setenv("CHUDWARE_ENGINE_DAEMON", "0")
    doc = cb.call("doc_new", {"kind": "part", "name": "sheet_cam", "internal": True})["doc_id"]
    cam = None
    try:
        base = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sketch", "profile", {"entities": [{"type": "rectangle", "center": [0, 0],
                                                           "width": 80, "height": 50}]},
                    {"plane": "plane.top"}),
            cb.feat("sm_base_flange", "base", {"thickness": 2, "default_bend_radius": 2,
                                                  "k_factor": 0.45}, {"profile": "$0"}),
        ]})
        assert all(s.get("ok") for s in base["rebuild"]["feature_status"]), base
        edge = cb.call("doc_query", {"doc_id": doc, "query": {
            "of": "edge", "surf": "line", "near": [0, 25, 2], "count": 1}})["matches"][0]
        flange = cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
            cb.feat("sm_edge_flange", "lip", {"length": 25, "angle": 90}, {"edge": edge})]})
        assert all(s.get("ok") for s in flange["rebuild"]["feature_status"]), flange

        out = cb.call("cam_sheet_metal_flat", {"doc_id": doc, "setup": {
            "process": "laser", "etch_bends": True}})
        assert out["schema"] == "aicad.sheet_flat/1" and out["auto_flattened"] is True
        assert out["thickness"] == pytest.approx(2)
        assert len(out["bends"]) == 1 and out["bends"][0]["angle_deg"] == pytest.approx(90)
        assert out["bends"][0]["k_factor"] == pytest.approx(0.45)
        setup = out["setup"]
        cam = setup["doc_id"]
        assert len(setup["op_ids"]) == 2  # outline + bend etch (no holes)
        gen = cb.call("cam_generate", {"doc_id": cam})
        assert len(gen["toolpaths"]) == 2 and not gen["warnings"], gen["warnings"]
        post = cb.call("cam_post", {"doc_id": cam, "dialect": "marlin"})
        assert post["ok"] and "M5" in post["gcode"]

        plan = cb.call("cam_bend_plan", {"doc_id": doc, "uts_mpa": 400})
        assert plan["ok"] is True and len(plan["sequence"]) == 1
        assert plan["sequence"][0]["force_kn"] > 0
        short = cb.call("cam_bend_plan", {"doc_id": doc, "die": {"v_opening": 50}})
        assert short["ok"] is False and short["refused"][0]["code"] == "short_flange"
    finally:
        if cam:
            cb.call("cam_close", {"doc_id": cam})
        cb.call("doc_close", {"doc_id": doc})
