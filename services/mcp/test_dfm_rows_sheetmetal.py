"""Sheet-metal rows on evidence real parts do not show; test_dfm_known_faults.py has the parts."""
import math

import numpy as np
import pytest

from services.dfam.mesh import PrintMesh
from services.mcp.dfm_common import DfmContext
from services.mcp import dfm_rows_sheetmetal as sheet


@pytest.fixture
def evidence(monkeypatch):
    record = {"feature_id": "f2", "thickness_mm": 2.0, "radius_mm": 1.0, "start": [0, 0, 0],
              "wall_length_mm": 6.0, "angle_deg": 90.0,
              "bend_allowance_mm": math.pi / 2 * 1.8}

    def call(method, _params):
        if method == "eval_sheet_metal_bends":
            return {"records": [record]}
        raise AssertionError(method)
    monkeypatch.setattr(sheet.cb, "call", call)
    profile = {"params": {"rules": {"k_factor_min": 0.3, "k_factor_max": 0.5},
                          "rule_sources": {"k_factor_min": "test rule"}}}
    ctx = DfmContext("d", "sheet_metal", profile, [0, 0, 1], "default", options={"verify_fixes": False})
    ctx._cache["features"] = [{"id": "f1", "type": "sm_base_flange", "params": {}},
                              {"id": "f2", "type": "sm_edge_flange", "params": {}}]
    ctx._cache["faces"] = []
    return ctx, record


def test_k_factor_is_read_back_from_the_bend_allowance(evidence):
    ctx, record = evidence
    row = sheet.rows(ctx, ["k_factor"])[0]
    assert row["status"] == "pass" and row["metrics"]["k_factor"] == pytest.approx(0.4)
    record["bend_allowance_mm"] = math.pi / 2 * 2.4
    row = sheet.rows(ctx, ["k_factor"])[0]
    assert row["status"] == "warn" and row["regions"][0]["k_factor"] == pytest.approx(0.7)
    del ctx.profile["params"]["rules"]["k_factor_min"]
    assert sheet.rows(ctx, ["k_factor"])[0]["status"] == "not_applicable"


def test_unreadable_faces_never_pass(evidence):
    ctx, _ = evidence
    names = [n for n in sheet.CHECKS if n != "k_factor"]
    assert not [r for r in sheet.rows(ctx, names) if r["status"] == "pass"]


def test_solid_at_counts_the_walls_above_a_point():
    # A 10 x 10 x 2 plate with its underside at z = 0.
    v = np.array([[x, y, z] for z in (0, 2) for y in (0, 10) for x in (0, 10)], dtype=float)
    t = [[0, 2, 1], [1, 2, 3], [4, 5, 6], [5, 7, 6], [0, 1, 4], [1, 5, 4],
         [2, 6, 3], [3, 6, 7], [0, 4, 2], [2, 4, 6], [1, 3, 5], [3, 7, 5]]
    ctx = DfmContext("d", "sheet_metal", {"params": {}}, [0, 0, 1], "default")
    ctx._cache["mesh"] = PrintMesh.from_arrays(v, t)
    points = np.array([[3.1, 4.3, 1.0], [12.0, 4.3, 1.0], [-0.1, 4.3, 1.0], [9.9, 9.7, 1.0]])
    assert sheet._solid_at(ctx, points, np.array([0.0, 0.0, 1.0])).tolist() == [True, False, False, True]


@pytest.mark.parametrize("order", [("top", "bottom"), ("bottom", "top")])
def test_hole_to_edge_uses_outer_wire_not_inner_hole(evidence, monkeypatch, order):
    ctx, _ = evidence
    ctx._cache["faces"].extend([
        {"sid": "bore", "surf": "cylinder", "concavity": "bore", "body": 1,
         "axis": [0, 0, 1], "axis_point": [2, 5, 0], "radius": 1,
         "centroid": [2, 5, 1], "owner_feature": "hole"},
        {"sid": "top", "surf": "plane", "normal": [0, 0, 1], "body": 1,
         "centroid": [5, 5, 0], "owner_feature": "sheet"},
        {"sid": "bottom", "surf": "plane", "normal": [0, 0, -1], "body": 1,
         "centroid": [5, 5, -2], "owner_feature": "sheet"}])
    call = sheet.cb.call
    def geometry(method, params):
        if method == "doc_adjacency":
            return {"edges": [{"between_sids": ["bore", sid]} for sid in order]}
        if method == "doc_face_wires":
            return {"plane_frame": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
                    "wires": [{"outer": True, "entity_ids": ["a", "b", "c", "d"]}],
                    "entities": [
                        {"id": "a", "type": "line", "p1": [0, 0], "p2": [10, 0]},
                        {"id": "b", "type": "line", "p1": [10, 0], "p2": [10, 10]},
                        {"id": "c", "type": "line", "p1": [10, 10], "p2": [0, 10]},
                        {"id": "d", "type": "line", "p1": [0, 10], "p2": [0, 0]}]}
        return call(method, params)
    monkeypatch.setattr(sheet.cb, "call", geometry)
    ctx.process = "cnc_mill"
    ctx.profile["params"]["rules"]["hole_to_edge_diameter_factor"] = 1.5
    ctx.profile["params"]["rule_sources"]["hole_to_edge_diameter_factor"] = "test rule"
    result = sheet._hole_to_edge(ctx)
    assert result["check"] == "hole_edge_distance"
    assert result["status"] == "warn"
    # 1.5 diameters from the hole's centre leave one diameter of material.
    assert result["regions"][0]["minimum_mm"] == pytest.approx(2)
    # Both faces are equally near: the answer follows the model, not the hash seed.
    assert result["regions"][0]["faces"] == ["bore", order[0]]
