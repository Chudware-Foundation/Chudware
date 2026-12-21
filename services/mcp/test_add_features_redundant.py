"""add_features(redundant="keep") tags primitive bosses only, never cuts or explicit values."""
import pytest

import services.mcp.cad_doc_tools as M


def test_apply_redundant_tags_primitive_bosses_only():
    ops = [{"op": "add_feature", "feature": {"type": "cylinder", "name": "A"}},
           {"op": "add_feature", "feature": {"type": "box", "name": "B", "mode": "cut"}},
           {"op": "add_feature", "feature": {"type": "box", "name": "C",
                                             "params": {"mode": "cut"}}},
           {"op": "add_feature", "feature": {"type": "sphere", "redundant": "fail"}},
           {"op": "add_feature", "feature": {"type": "extrude", "name": "E"}},
           {"op": "edit_feature", "id": "f1"}]
    notes = []
    out = M._apply_redundant(ops, "keep", notes)
    assert out[0]["feature"]["redundant"] == "keep"
    assert "redundant" not in out[1]["feature"] and "redundant" not in out[2]["feature"]
    assert out[3]["feature"]["redundant"] == "fail"
    assert "redundant" not in out[4]["feature"]
    assert notes == ['redundant="keep" on 1 primitive boss(es)']


def test_apply_redundant_rejects_unknown_values():
    with pytest.raises(ValueError, match="redundant must be"):
        M._apply_redundant([], "warn", [])
