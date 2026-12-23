"""MCP antenna tools — design + analyze envelopes, openEMS skip.

Run:
  python -X utf8 -m pytest \\
      services/mcp/test_antenna_tools.py -q
"""
from __future__ import annotations

import json
import time
import unittest

import pytest

from services.mcp import antenna_tools


def _ms(t0: float) -> float:
    return (time.perf_counter() - t0) * 1e3


class _FakeMcp:
    """Minimal FastMCP stand-in that records @mcp.tool() registrations."""

    def __init__(self) -> None:
        self.tools: dict = {}

    def tool(self, *args, **kwargs):  # noqa: ARG002
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco


def _load() -> dict:
    mcp = _FakeMcp()
    antenna_tools.register_antenna_tools(mcp)
    return mcp.tools


def _call(tools: dict, name: str, **kwargs) -> dict:
    raw = tools[name](**kwargs)
    assert isinstance(raw, str), f"{name} must return a JSON string"
    return json.loads(raw)


class TestAntennaMcpTools(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = _load()

    def test_registered(self):
        for name in ("ecad_antenna_design", "ecad_antenna_analyze"):
            self.assertIn(name, self.tools)

    def test_design_patch(self):
        t0 = time.perf_counter()
        r = _call(self.tools, "ecad_antenna_design",
                  kind="patch", freq_hz=2.4e9,
                  substrate_er=4.4, substrate_h_mm=1.6)
        print(f"  mcp design patch ok={r.get('ok')} "
              f"W={r.get('dimensions', {}).get('width_mm')}  [{_ms(t0):.2f} ms]")
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["kind"], "patch")
        self.assertIn("dimensions", r)
        self.assertIn("geometry", r)
        self.assertGreater(r["dimensions"]["width_mm"], 20.0)
        self.assertIn("feed", r["dimensions"])
        self.assertAlmostEqual(r["dimensions"]["feed"]["z0"], 50.0, delta=1.0)
        self.assertIn("hint", r)
        self.assertIn("next_actions", r)
        # Geometry is real copper.
        g = r["geometry"]
        self.assertGreaterEqual(g.get("n_tracks", 0) + g.get("n_zones", 0), 1)

    def test_design_monopole_and_ifa(self):
        t0 = time.perf_counter()
        for kind in ("monopole", "ifa", "pifa"):
            r = _call(self.tools, "ecad_antenna_design",
                      kind=kind, freq_hz=2.45e9)
            self.assertTrue(r["ok"], f"{kind}: {r}")
            self.assertEqual(r["kind"], kind)
        print(f"  mcp design mono/ifa/pifa  [{_ms(t0):.2f} ms]")

    def test_design_bad_kind(self):
        r = _call(self.tools, "ecad_antenna_design", kind="yagi", freq_hz=1e9)
        self.assertFalse(r["ok"])
        self.assertIn("error", r)
        self.assertIn("hint", r)

    def test_array_preview_and_analysis(self):
        request = dict(kind="patch", array_count=4, steer_deg=-30)
        preview = _call(self.tools, "ecad_antenna_design", **request, net="RF")
        self.assertTrue(preview["ok"], preview)
        self.assertEqual(preview["geometry"]["feed_nets"], ["RF1", "RF2", "RF3", "RF4"])
        self.assertNotIn("placement", preview)
        result = _call(self.tools, "ecad_antenna_analyze", **request, want_fullwave=False)
        self.assertEqual(result["array"], preview["array"])
        self.assertNotIn("fullwave", result)
        self.assertIsNone(result["s11_min_db"])
        self.assertFalse(_call(self.tools, "ecad_antenna_design", **request, spacing_mm=1)["ok"])

    def test_analyze_analytic_only(self):
        t0 = time.perf_counter()
        r = _call(self.tools, "ecad_antenna_analyze",
                  kind="patch", freq_hz=2.4e9, want_fullwave=False)
        print(f"  mcp analyze analytic: f={r.get('f_res_ghz')} "
              f"source={r.get('source')}  [{_ms(t0):.2f} ms]")
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["source"], "analytic")
        self.assertIn("analytic", r)
        self.assertIsNone(r["s11_min_db"])
        self.assertTrue(r["analytic"]["ok"])
        self.assertIn("f_res_ghz", r)


if __name__ == "__main__":
    unittest.main()

def test_place_array_in_live_board(tmp_path, monkeypatch):
    from services.ecad import schema
    from services.mcp.ecad_common import ecad_session

    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    board = schema.new_board("array")
    board["outline"] = {"closed": True, "shapes": [
        {"type": "rect", "p1": [0, 0], "p2": [160, 100]}]}
    session = ecad_session.open_session(board, path=str(tmp_path / "array.kicad_pcb"))
    try:
        request = dict(doc_id=session.doc_id, base_revision=session.revision, place=True,
                       array_count=2, origin_x=40, origin_y=35, net="RF")
        tools = _load()
        outside = _call(tools, "ecad_antenna_design", **{**request, "origin_x": 0})
        assert not outside["ok"] and "bounds" in outside["error"]
        result = _call(tools, "ecad_antenna_design", **request)
        assert result["ok"], result
        assert result["placement"]["refs"] == ["ANT1", "ANT2"]
        assert result["placement"]["doc_id"] == session.doc_id
        assert not _call(tools, "ecad_antenna_design", **request)["ok"]
        state = ecad_session.tree(session)
        assert state["revision"] == result["placement"]["revision"]
        assert len(state["tree"]["zones"]) == 4
        assert {t["net"] for t in state["tree"]["tracks"]} == {"RF1", "RF2"}
        assert (tmp_path / "array.kicad_pcb").is_file()
    finally:
        ecad_session.close_session(session.doc_id)


FULLWAVE = {
    "ok": True, "skipped": False, "solver": "openems", "f_res_hz": 2.6e9, "f_res_ghz": 2.6, "off_target_pct": 6.1,
    "s11_min_db": -18.0, "s11_at_target_db": -5.0, "gain_dbi": 1.2, "radiation_efficiency": 0.4,
    "retune": {"velocity_factor": 0.743}, "freq_ghz": [2.4, 2.5], "s11_db": [-5.0, -6.0]}


@pytest.fixture
def simulated(monkeypatch):
    """The tools with the solver replaced; what it was asked is recorded."""
    asked = {}

    def fullwave(design, array=None, **options):
        asked.update(options, loss_tangent=design["dimensions"]["loss_tangent"], array=array)
        return dict(FULLWAVE)
    monkeypatch.setattr("services.sim.em.antenna_bridge.fullwave", fullwave)
    return asked


@pytest.mark.parametrize("tool, extra", (("ecad_antenna_analyze", {}), ("ecad_antenna_design", {"verify": True})))
def test_a_simulated_design_is_judged(simulated, tool, extra):
    r = _call(_load(), tool, kind="monopole", loss_tangent=0.009, ground_w_mm=40, ground_l_mm=70, **extra)
    assert simulated == {"ground_mm": (40, 70), "refine": 1.0, "loss_tangent": 0.009, "array": None}
    assert r["ok"] and r["fullwave"]["f_res_ghz"] == 2.6
    assert "s11_db" not in r["fullwave"]                      # the curve only with detail=True
    text = " ".join(r["warnings"])
    assert "velocity_factor=0.743" in text and "40%" in text  # mistuned, and most of the power lost
    if tool == "ecad_antenna_analyze":
        assert (r["source"], r["f_res_ghz"], r["s11_min_db"]) == ("fullwave-openems", 2.6, -18.0)


def test_nothing_is_simulated_unasked_or_without_openems(simulated, monkeypatch):
    tools = _load()
    assert "fullwave" not in _call(tools, "ecad_antenna_design", kind="patch") and not simulated
    assert not _call(tools, "ecad_antenna_analyze", kind="monopole", ground_w_mm=40)["ok"]
    monkeypatch.undo()
    monkeypatch.setattr("services.sim.em.openems.status",
                        lambda: {"installed": False, "version": None, "detail": "openEMS is not ready yet"})
    r = _call(tools, "ecad_antenna_analyze", kind="patch")
    assert r["ok"] and r["source"] == "analytic" and r["s11_min_db"] is None
    assert r["fullwave"]["skipped"] and "openEMS is not ready yet" in r["warnings"]


@pytest.mark.parametrize("tool", ("ecad_antenna_design", "ecad_antenna_analyze"))
def test_unmeasured_kinds_say_so(simulated, tool):
    tools = _load()
    for kind, gap in (("monopole", "19 %"), ("ifa", "10 %"), ("pifa", "10 %")):
        text = " ".join(_call(tools, tool, kind=kind)["warnings"])
        assert "compared with a measured board" in text and gap in text
    assert "Uncertain" not in " ".join(_call(tools, tool, kind="patch")["warnings"])


def test_a_long_run_goes_on_as_a_job(simulated, monkeypatch):
    monkeypatch.setattr("services.mcp.cad_common._solve_sync_or_handoff",
                        lambda kind, fn, progress: {"ok": True, "status": "running", "job_id": "job-1"})
    r = _call(_load(), "ecad_antenna_analyze", kind="patch")
    assert r["source"] == "analytic" and r["fullwave"]["job_id"] == "job-1" and "wait_job" in r["hint"]


def test_a_thick_laminate_is_called_out():
    tools = _load()
    thick, thin = (" ".join(_call(tools, "ecad_antenna_design", kind="patch", freq_hz=4.27e9, substrate_er=2.33,
                                  substrate_h_mm=h)["warnings"]) for h in (3.175, 0.8))
    assert "wavelengths thick" in thick and "wavelengths thick" not in thin
