"""Strength studies use quadratic elements by default and hit beam and torsion theory.

A bar 90 mm long, held at one end, is bent or twisted at the other, as one piece and through a
contact. With linear elements these cases read stress 34 to 75 % too low, so an explicit linear
run must come back as a draft without a safety factor. Reference: beam theory, and Saint-Venant
torsion of a rectangle (0.208 and 0.312 are the handbook factors for 1:1 and 10:1).
"""
from __future__ import annotations

import inspect
import json
import math
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import numpy as np
import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import core_bridge as cb  # noqa: E402
from services.mcp.cad_tools import register_cad_tools  # noqa: E402
from services.mcp.test_fea_contact_live import _CaptureMCP, _contact_result  # noqa: E402

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)

STEEL = {"name": "steel", "E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85, "yield_mpa": 250.0}
SECTIONS = {"square": (10.0, 10.0, 500.0, 0.208), "strip": (20.0, 2.0, 10.0, 0.312)}


@pytest.fixture(scope="module")
def tools() -> dict:
    mcp = _CaptureMCP()
    register_cad_tools(mcp)
    return mcp.tools


def _solve(tools, section, case, contact, vtu, **extra) -> dict:
    width, height, force, _ = SECTIONS[section]
    twist = case == "twist"

    def box(name, length, depth, tall, at, mode):
        return {"op": "add_feature", "feature": {
            "type": "box", "name": name, "mode": mode, "at": at,
            "params": {"length": length, "width": depth, "height": tall}}}

    pad = "new" if contact else "add"
    ops = [box("Bar", width, 90, height, [0, 0, 0], "new"),
           box("Head", 20, 10, 20, [0, 50, 0], "add"),
           box("Top", 10, 10, 5, [5 if twist else 0, 50, 12.5], pad)]
    loads = [{"face": "top", "force": [0, 0, -force]}]
    if twist:
        ops.append(box("Bottom", 10, 10, 5, [-5, 50, -12.5], pad))
        loads.append({"face": "bottom", "force": [0, 0, force]})
    doc = json.loads(tools["new_part"](name=f"{section} {case} {contact} {extra}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=ops))
    assert built.get("ok"), built
    common = dict(fixtures=["front"], material=STEEL, doc_id=doc, vtu_path=str(vtu), **extra)
    out = json.loads(tools["run_fea_contact"](load=loads, **common) if contact
                     else tools["run_fea_static"](loads=loads, **common))
    out = _contact_result(tools, out)
    assert out.get("ok"), out
    return out


def _nodes(vtu: Path) -> tuple[np.ndarray, np.ndarray]:
    arrays = {(a.get("Name") or "Points"): np.array(a.text.split(), float)
              for a in ET.parse(vtu).iter("DataArray") if a.text and a.get("format") == "ascii"}
    points = next(v for k, v in arrays.items() if k.lower() == "points").reshape(-1, 3)
    return points, arrays["von_mises"]


@pytest.mark.parametrize("contact", [False, True], ids=["one piece", "contact"])
@pytest.mark.parametrize("case", ["bend", "twist"])
@pytest.mark.parametrize("section", list(SECTIONS))
def test_default_elements_match_theory(tools, tmp_path, section, case, contact):
    width, height, force, factor = SECTIONS[section]
    out = _solve(tools, section, case, contact, tmp_path / "r.vtu")
    assert "draft" not in out["summary"]
    assert out["summary"]["min_fos"] > 0
    points, stress = _nodes(tmp_path / "r.vtu")
    middle = np.abs(points[:, 1]) < 20
    if case == "bend":
        faces = middle & (np.abs(np.abs(points[:, 2]) - height / 2) < 1e-6)
        exact = 6 * force * (50 - points[faces, 1]) / (width * height**2)
        assert np.abs(stress[faces] / exact - 1).max() < 0.05
    else:
        exact = math.sqrt(3) * force * 10 / (factor * width * height**2)
        assert stress[middle].max() == pytest.approx(exact, rel=0.05)


def test_linear_elements_give_a_draft_without_a_safety_factor(tools, tmp_path):
    out = _solve(tools, "square", "bend", True, tmp_path / "r.vtu", mesh_order=1)
    assert out["summary"]["draft"].startswith("Draft: linear elements read too low.")
    assert "min_fos" not in json.dumps(out["summary"])
    assert "factor_of_safety" not in json.dumps(out)
    assert "Draft: linear elements" in tools["describe_results"](doc_id=out["doc_id"])


def test_no_strength_study_defaults_to_linear_elements(tools):
    asked = [name for name in tools if name.startswith("run_fea_")
             and "mesh_order" in inspect.signature(tools[name]).parameters]
    assert "run_fea_contact" in asked
    for name in asked:
        assert inspect.signature(tools[name]).parameters["mesh_order"].default == 2, name
