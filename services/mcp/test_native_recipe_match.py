"""inspect_native_files(ops_file=...) flags a .step+ saved from an older recipe."""
import json

import services.mcp.cad_doc_tools as M


def test_recipe_names_reads_add_feature_ops_only():
    ops = [{"op": "new_part", "name": "index_pp"},
           {"op": "add_feature", "feature": {"type": "box", "name": "Body"}},
           {"op": "add_feature", "feature": {"type": "cylinder"}},
           {"type": "add_feature", "name": "Flat"},
           {"op": "edit_feature", "id": "f1"}]
    assert M._recipe_names(ops) == ["Body", "Flat"]


def test_recipe_match_reports_missing_and_extra():
    entry = {"features": [{"id": "f1", "name": "Body"}, {"id": "f2", "name": "OldSlot"}]}
    got = M._recipe_match(["Body", "Loop"], entry)
    assert got["matches"] is False
    assert got["missing"] == ["Loop"] and got["extra"] == ["OldSlot"]
    assert (got["recipe_features"], got["file_features"]) == (2, 2)
    assert M._recipe_match(["Body", "OldSlot"], entry)["matches"] is True


def test_inspect_native_files_attaches_recipe_match(monkeypatch, tmp_path):
    (tmp_path / "r3.json").write_text(json.dumps(
        [{"op": "add_feature", "feature": {"type": "box", "name": "Body"}}]), encoding="utf-8")
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(tmp_path))
    part = tmp_path / "pp.step+"
    part.write_text("x", encoding="utf-8")
    monkeypatch.setattr(M, "_native_file_path", lambda p, *_a, **_k: str(p))
    reply = {"ok": True, "action": "inspect", "files": [
        {"ok": True, "path": str(part), "features": [{"id": "f1", "name": "Body"},
                                                      {"id": "f2", "name": "R2Only"}]}]}
    monkeypatch.setattr(M.cb, "call", lambda method, args: json.loads(json.dumps(reply)))
    from mcp.server.fastmcp import FastMCP  # noqa: PLC0415
    mcp = FastMCP("test-recipe-match")
    M.register_cad_doc_tools(mcp)
    fn = mcp._tool_manager._tools["inspect_native_files"].fn
    out = json.loads(fn([str(part)], ops_file="r3.json"))
    rm = out["files"][0]["recipe_match"]
    assert rm["matches"] is False and rm["extra"] == ["R2Only"]
