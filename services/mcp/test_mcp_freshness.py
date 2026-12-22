"""Behavioral checks for cad_guide topic aliases."""

from services.mcp.cad_guide import cad_guide_text


def test_thickness_guide_aliases_route_to_evaluate():
    text = cad_guide_text("evaluate")
    assert cad_guide_text("thickness") == text
    assert cad_guide_text("wall_thickness") == text


def test_sketch_tool_names_route_to_the_sketch_topic():
    text = cad_guide_text("sketch")
    for alias in ("sketch_probe", "sketch_health", "check_sketch", "sketch_fully_define"):
        assert cad_guide_text(alias) == text


def test_composite_guide_and_rpc(monkeypatch):
    import json
    from services.mcp import mechanical_tools

    guide = cad_guide_text("composites")
    assert cad_guide_text("composite_layup") == guide
    assert "dry_g_m2" in guide and "membrane_n_per_mm" in guide
    tools = {}

    class Registry:
        def tool(self):
            return lambda fn: tools.setdefault(fn.__name__, fn)

    mechanical_tools.register_mechanical_tools(Registry())
    args = {"plies": [{"material": "ud_carbon_epoxy_55", "angle_deg": 30, "thickness_mm": 0.2}],
            "moment_n": [5, 0, -1], "delta_t_c": -50}

    def dispatch(method, params):
        assert method == "composite_layup" and params == args
        return {"ok": True, "max_utilization": 0.25}

    monkeypatch.setattr(mechanical_tools.cb, "call", dispatch)
    assert json.loads(tools["composite_layup"](**args))["max_utilization"] == 0.25


def test_machine_design_guide_and_rpc(monkeypatch):
    import json
    from services.mcp import mechanical_tools

    guide = cad_guide_text("mechanical")
    for alias in ("bolt_select", "machine_calc", "torque", "bolts"):
        assert cad_guide_text(alias) == guide
    tools, sent = {}, []

    class Registry:
        def tool(self):
            return lambda fn: tools.setdefault(fn.__name__, fn)

    def dispatch(method, params):
        sent.append((method, params))
        return {"ok": True, "calcs": [{"id": "shaft", "group": "Rotating parts", "title": "Shaft diameter",
                                       "summary": "s", "fields": [{"key": "torque_nm"}]}]}

    mechanical_tools.register_mechanical_tools(Registry())
    monkeypatch.setattr(mechanical_tools.cb, "call", dispatch)
    tools["bolt_select"](10, 12, tension_n=5000, more={"count": 4})
    assert sent[-1][0] == "design_calc" and sent[-1][1]["calc"] == "bolt_select"
    assert sent[-1][1]["inputs"]["count"] == 4 and sent[-1][1]["inputs"]["tension_n"] == 5000
    listing = json.loads(tools["machine_calc"]())["calculators"]
    assert listing == [{"id": "shaft", "group": "Rotating parts", "title": "Shaft diameter", "summary": "s"}]
    tools["machine_calc"]("shaft")
    assert sent[-1] == ("design_calc_list", {"calc": "shaft"})
    tools["machine_calc"]("shaft", {"torque_nm": 40})
    assert sent[-1] == ("design_calc", {"calc": "shaft", "inputs": {"torque_nm": 40}})


def test_stress_guide_alias():
    assert cad_guide_text("stress-concentration") == cad_guide_text("stress_risers")


def test_invalid_body_and_fillet_adjustment_helpers():
    from services.mcp import cad_doc_tools as cdt
    assert cdt._invalid_body_warning({"invalid_bodies": []}) is None
    assert cdt._invalid_body_warning(None) is None
    text = cdt._invalid_body_warning({"invalid_bodies": [0]})
    assert text.startswith("result body invalid (brep_check)"), text
    feats = [{"id": "f2", "data": {"fillet": {
        "adjustment": "upper", "requested": {"radius": 3.0}, "effective": {"radius": 0.3}}}},
        {"id": "f3", "data": {"fillet": {"adjustment": "none", "requested": {"radius": 1},
                                         "effective": {"radius": 1}}}},
        {"id": "f4", "data": None}]
    rows = cdt._adjusted_dress(feats)
    assert [r["id"] for r in rows] == ["f2"]
    assert rows[0]["adjusted"] is True and rows[0]["change_fraction"] == 0.9


def test_render_failure_reason_distinguishes_empty_from_no_mesh(monkeypatch):
    from services.mcp import cad_common
    from services.mcp import core_bridge as cb
    assert cad_common.render_failure_reason("d", {"reason": "boom"}) == "boom"

    def fake(method, params=None, *a, **k):
        if method == "doc_bbox":
            return {"size": [1, 1, 1]}
        return {"bodies": [{}, {}]}
    monkeypatch.setattr(cb, "call", fake)
    msg = cad_common.render_failure_reason("d", {})
    assert "no mesh" in msg and "2 bodies" in msg and "check_geometry_health" in msg
    monkeypatch.setattr(cb, "call", lambda m, p=None, *a, **k: {})
    assert cad_common.render_failure_reason("d", {}) == "no bodies to render"


def test_read_tools_answer_compactly_unless_detail_is_asked(monkeypatch):
    import json
    from services.mcp import cad_doc_tools, workspace_tools
    from services.mcp import core_bridge as cb
    from services.mcp.cad_eval_tools import _brief_advisory

    row = {"doc_id": "doc-1", "name": "frame", "kind": "part", "feature_count": 6,
           "dirty": False, "path": None, "revision": 3, "empty": False, "presented": True,
           "native_source_path": "/work/frame.step+", "file_stamp": {"ino": 1},
           "lastWriter": {"actor_key": "demo"}, "saved_revision": 3, "presented_seq": 7,
           "reproducible_from": ["/work/frame.step+"], "component_count": 0}
    assert workspace_tools.compact_doc_row(row) == {
        "doc_id": "doc-1", "name": "frame", "kind": "part", "feature_count": 6, "dirty": False,
        "path": None, "revision": 3, "presented": True, "native_source_path": "/work/frame.step+"}

    tools = {}

    class Registry:
        def tool(self, *a, **k):
            return lambda fn: tools.setdefault(fn.__name__, fn)

    cad_doc_tools.register_cad_doc_tools(Registry())
    monkeypatch.setattr(cb, "call", lambda method, params=None, *a, **k: {"docs": [row]})
    monkeypatch.setattr(cb, "lease_documents", lambda rows: None)
    monkeypatch.setattr(cb, "note_doc_identities", lambda rows: None)
    monkeypatch.setattr(cad_doc_tools, "open_drawings", lambda *a, **k: None)
    brief = json.loads(tools["list_parts"]())
    assert brief["docs"] == [workspace_tools.compact_doc_row(row)]
    assert json.loads(tools["list_parts"](detail=True))["docs"] == [row]

    fixes = [{"action": "delete_constraint", "params": {"id": "c9"}, "basis": "trial",
              "confidence": "kernel"}, {"action": "keep"}]
    advisory = [{"candidate_fixes": fixes, "check": "sketch_redundant", "severity": "hint",
                 "finding": "constraint c9 is redundant", "schema": "aicad.advisory/1",
                 "source": {"kind": "kernel"}, "refs": {"constraints": ["c9"]}}]
    assert _brief_advisory(advisory) == [{
        "severity": "hint", "check": "sketch_redundant", "finding": "constraint c9 is redundant",
        "fix": {"action": "delete_constraint", "params": {"id": "c9"}}, "more_fixes": 1}]
    assert _brief_advisory(None) is None
