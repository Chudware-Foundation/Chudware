"""Recon feature recognition over exact native NX imports, seeded with NX's own records.

Two layers:
  - pure helpers (no engine): matching an engine face card to an NX face record, NX's chamfer
    distances replacing a measured candidate, NX feature names for the rebuilt tree, and the
    drill-point and hole-rim chamfer cones;
  - end-to-end over corpora/nx_fixtures: import_part(resolve_features=True) on the NIST window
    must rebuild it to a full boolean match with the features NX used (extrude, simple hole,
    chamfer), named the way NX names them.

The end-to-end layer skips when the core library or the NX reader's JavaScript runtime is not
available on the host.

Run:  scripts/testbox.py --suite formats
"""
from __future__ import annotations

import json
import math
import os
import sys

import pytest

_HERE = os.path.dirname(os.path.realpath(__file__))
_REPO_ROOT = os.path.dirname(os.path.dirname(_HERE))
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from services.mcp.test_recon_tools import _unshadow_mcp_sdk  # noqa: E402

_unshadow_mcp_sdk()

from services.mcp import core_bridge as cb  # noqa: E402
from services.mcp import recon_nx_hints as nxh  # noqa: E402
from services.mcp import recon_tools as rt  # noqa: E402

_FIXTURES = os.path.join(_REPO_ROOT, "corpora", "nx_fixtures")


# ---------------------------------------------------------------- pure helpers

def _plane_card(sid, c, n):
    return {"sid": sid, "surf": "plane", "centroid": list(c), "normal": list(n)}


def test_face_records_match_cards_by_surface_and_position():
    cards = [_plane_card("top", (0, 0, 10), (0, 0, 1)), _plane_card("bot", (0, 0, 0), (0, 0, -1)),
             {"sid": "bore", "surf": "cylinder", "centroid": [5, 0, 5], "axis": [0, 0, -1],
              "axis_point": [5, 0, 5], "radius": 2.0, "concavity": "bore"},
             {"sid": "tip", "surf": "cone", "centroid": [5, 0, 0.5], "axis": [0, 0, 1],
              "axis_point": [5, 0, 0.5]}]
    hints = {"faces": [
        {"surf": "plane", "point": [3, 3, 10], "normal": [0, 0, 1], "nx": [[10, 1]]},
        {"surf": "plane", "point": [3, 3, 0], "normal": [0, 0, -1], "nx": [[10, 2]]},
        {"surf": "cylinder", "point": [5, 0, 99], "axis": [0, 0, 1], "radius": 2.0,
         "nx": [[20, 1]]},
        # a cone card carries no radius: the axis line alone matches it
        {"surf": "cone", "point": [5, 0, 1.2], "axis": [0, 0, 1], "radius": 2.0,
         "half_angle_deg": 59, "nx": [[20, 2]]},
    ]}
    fmap = nxh.face_map(cards, hints)
    assert fmap == {"top": 0, "bot": 1, "bore": 2, "tip": 3}


def test_rebuilt_features_take_nx_type_names_in_tree_order():
    applied = [{"id": "f1", "type": "extrude", "role": "base"},
               {"id": "f2", "type": "extrude", "role": "pocket"},
               {"id": "f3", "type": "hole", "role": "hole"},
               {"id": "f4", "type": "hole", "role": "hole"},
               {"id": "f5", "type": "chamfer", "role": "dressup"},
               {"id": "f6", "type": "fillet", "role": "dressup"}]
    hints = {"feature_types": ["DATUM_CSYS", "EXTRUDE", "SIMPLE HOLE", "CHAMFER"]}
    ops = nxh.renames(applied, hints)
    assert [(o["id"], o["name"]) for o in ops] == [
        ("f1", "Extrude 1"), ("f2", "Extrude 2"), ("f3", "Simple Hole 1"),
        ("f4", "Simple Hole 2"), ("f5", "Chamfer 1")]
    assert applied[5].get("name") is None  # NX has no BLEND here: Recon's name stands


def test_drill_point_and_rim_chamfer_cones_are_told_apart():
    r, depth_end = 3.0, (0.0, 0.0, -10.0)
    out = (0.0, 0.0, -1.0)
    # 118 deg drill point: area pi*r*s, centroid a third of its height beyond the shaft end
    h = r / math.tan(math.radians(59.0))
    s = math.hypot(r, h)
    tip = {"sid": "tip", "surf": "cone", "axis": [0, 0, 1], "axis_point": [0, 0, -10],
           "centroid": [0, 0, -10 - h / 3.0], "area_or_len": math.pi * r * s}
    got = rt._cone_beyond(rt._cone_groups([tip]), depth_end, out, r, {})
    assert got and got["kind"] == "tip"
    assert got["angle_deg"] == pytest.approx(118.0, abs=1e-3)
    # 45 deg x 0.5 rim chamfer: a frustum from r to r + d
    d = 0.5
    area = math.pi * (2 * r + d) * d * math.sqrt(2.0)
    zc = (3 * r + 2 * d) * d / (3 * (2 * r + d))
    rim = {"sid": "rim", "surf": "cone", "axis": [0, 0, 1], "axis_point": [0, 0, 0],
           "centroid": [0, 0, zc], "area_or_len": area}
    got = rt._cone_beyond(rt._cone_groups([rim]), (0.0, 0.0, 0.0), (0.0, 0.0, 1.0), r, {})
    assert got and got["kind"] == "chamfer"
    assert got["depth"] == pytest.approx(d, abs=1e-6)


def test_loop_helpers_tell_drilled_circles_from_outlines():
    half = [{"type": "arc", "center": [5, 0], "radius": 2.0, "start": 0, "end": 180},
            {"type": "arc", "center": [5, 0], "radius": 2.0, "start": 180, "end": 360}]
    assert rt._loop_circle(half) == ((5, 0), 2.0)
    square = [{"type": "line", "p1": [0, 0], "p2": [4, 0]},
              {"type": "line", "p1": [4, 0], "p2": [4, 3]},
              {"type": "line", "p1": [4, 3], "p2": [0, 3]},
              {"type": "line", "p1": [0, 3], "p2": [0, 0]}]
    assert rt._loop_circle(square) is None
    assert rt._loop_bbox(square) == (0, 0, 4, 3)
    bore = {"sid": "b", "surf": "cylinder", "concavity": "bore", "radius": 2.0,
            "axis": [0, 0, 1], "axis_point": [5, 0, 0], "centroid": [5, 0, 0],
            "sweep_deg": 360.0}
    res = rt._RESERVED["z"]
    assert rt._is_drilled(((5, 0), 2.0), 3.0, res, (0.0, 0.0, 1.0), [bore])
    assert not rt._is_drilled(((9, 0), 2.0), 3.0, res, (0.0, 0.0, 1.0), [bore])


# ---------------------------------------------------------------- end-to-end fixture

def _import_tool():
    from mcp.server.fastmcp import FastMCP
    from services.mcp.cad_exchange_tools import register_cad_exchange_tools

    m = FastMCP("test_recon_nx")
    register_cad_exchange_tools(m)
    return m._tool_manager.get_tool("import_part").fn


@pytest.mark.skipif(not cb.available(), reason="libchudware not staged")
def test_nx_window_rebuilds_with_nx_feature_names():
    path = os.path.join(_FIXTURES, "NIST mtc crada polycarb.prt")
    r = json.loads(_import_tool()(path=path, resolve_features=True))
    if not r.get("ok") and any(k in str(r.get("error")) for k in ("runtime", "node", "converter")):
        pytest.skip(f"native NX reader unavailable: {str(r.get('error'))[:160]}")
    assert r.get("import_fidelity") == "exact_native_brep", r.get("error")
    rec = r.get("feature_recovery") or {}
    assert rec.get("match_pct") == pytest.approx(100.0, abs=1e-3), rec
    assert r.get("feature_resolved") is True
    names = [(f["type"], f["name"]) for f in rec["features"]]
    assert names == [("extrude", "Extrude 1"), ("hole", "Simple Hole 1"),
                     ("chamfer", "Chamfer 1")], names
    hole = next(f for f in rec["features"] if f["type"] == "hole")
    assert hole["diameter_mm"] == pytest.approx(4.5) and hole["positions"] == 10
    chamfer = next(f for f in rec["features"] if f["type"] == "chamfer")
    assert chamfer["length"] == pytest.approx(0.25)
