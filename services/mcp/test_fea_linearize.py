"""fea_linearize: VIII-2 Annex 5-A stress linearization on a synthetic VTU.

A 10 mm slab (x through the wall) carries a stress field written in closed form, so
the membrane, bending and peak parts are known exactly:

  sigma_yy = A + B (x - 5) + C (x - 5)^2     tangent: membrane A + C t^2/12,
                                             bending at x = 0 equal to -5B,
                                             peak at a surface C (25 - t^2/12)
  sigma_xx = D (x - 5)                       normal to the section: no membrane,
                                             and its bending is excluded
  sigma_zz = E                               uniform tangent membrane
"""
from __future__ import annotations

import json
import math
import sys
from pathlib import Path

import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

pv = pytest.importorskip("pyvista")
np = pytest.importorskip("numpy")

from services.mcp.fea_probe import linearize_vtu  # noqa: E402

A, B, C, D, E = 100.0, 8.0, 0.6, 3.0, 40.0
T = 10.0


def _slab_vtu(tmp_path, quadratic: bool) -> str:
    grid = pv.ImageData(dimensions=(81, 5, 5), spacing=(T / 80, 1.0, 1.0),
                        origin=(0.0, -2.0, -2.0))
    mesh = grid.cast_to_unstructured_grid().triangulate()
    x = np.asarray(mesh.points)[:, 0] - 5.0
    stress = np.zeros((mesh.n_points, 6))
    stress[:, 0] = D * x
    stress[:, 1] = A + B * x + (C * x * x if quadratic else 0.0)
    stress[:, 2] = E
    mesh.point_data["stress"] = stress
    path = str(tmp_path / "slab.vtu")
    mesh.save(path)
    return path


def _vm(sxx, syy, szz):
    return math.sqrt(0.5 * ((sxx - syy) ** 2 + (syy - szz) ** 2 + (szz - sxx) ** 2))


def test_linear_field_splits_exactly(tmp_path):
    r = linearize_vtu(_slab_vtu(tmp_path, quadratic=False), [0, 0, 0], [T, 0, 0])
    assert r["ok"] and r["thickness_mm"] == pytest.approx(T)
    # Membrane: sigma_xx averages to 0, sigma_yy to A, sigma_zz = E.
    assert r["membrane"]["equivalent_mpa"] == pytest.approx(_vm(0.0, A, E), abs=1e-3)
    assert r["membrane"]["local_mpa"]["normal"] == pytest.approx(0.0, abs=1e-6)
    # Bending on sigma_yy only (sigma_xx is normal to the section and excluded):
    # -5B at the start surface, +5B at the end.
    assert r["membrane_plus_bending"]["equivalent_mpa_start"] == pytest.approx(
        _vm(0.0, A - 5 * B, E), abs=1e-3)
    assert r["membrane_plus_bending"]["equivalent_mpa_end"] == pytest.approx(
        _vm(0.0, A + 5 * B, E), abs=1e-3)
    # The total keeps sigma_xx = -/+5D; the peak is that normal part alone.
    assert r["total"]["equivalent_mpa_start"] == pytest.approx(_vm(-5 * D, A - 5 * B, E), abs=1e-3)
    assert r["peak"]["equivalent_mpa_start"] == pytest.approx(5 * D, abs=1e-3)
    assert "warnings" not in r


def test_quadratic_field_peak_and_membrane(tmp_path):
    r = linearize_vtu(_slab_vtu(tmp_path, quadratic=True), [0, 0, 0], [T, 0, 0], n_points=201)
    mem_yy = A + C * T * T / 12.0
    assert r["membrane"]["local_mpa"]["t1"] + r["membrane"]["local_mpa"]["t2"] == pytest.approx(
        mem_yy + E, rel=2e-3)
    peak_yy = C * (25.0 - T * T / 12.0)
    assert r["peak"]["equivalent_mpa_start"] == pytest.approx(
        _vm(-5 * D, peak_yy, 0.0), rel=2e-2)


def test_part5_checks_and_refusals(tmp_path):
    path = _slab_vtu(tmp_path, quadratic=False)
    pmb = _vm(0.0, A + 5 * B, E)
    r = linearize_vtu(path, [0, 0, 0], [T, 0, 0], allowable_mpa=100.0)
    checks = {c["check"]: c for c in r["checks"]}
    assert checks["Pm <= S"]["ok"] is True  # 87.2 MPa
    assert checks["Pm + Pb <= 1.5S"]["value_mpa"] == pytest.approx(pmb, rel=1e-4)
    assert r["passes"] is True
    r = linearize_vtu(path, [0, 0, 0], [T, 0, 0], allowable_mpa=60.0, category="local_primary")
    assert r["passes"] is False  # PL + Pb = 123.3 > 90
    r = linearize_vtu(path, [0, 0, 0], [T, 0, 0], allowable_mpa=40.0, yield_mpa=70.0,
                      category="primary_plus_secondary")
    assert r["checks"][0]["limit_mpa"] == pytest.approx(140.0)  # max(3S, 2Sy)
    # An SCL that stops short of the far surface is flagged.
    r = linearize_vtu(path, [0, 0, 0], [6, 0, 0])
    assert r["warnings"]
    with pytest.raises(ValueError, match="outside the mesh"):
        linearize_vtu(path, [0, 0, 0], [T + 3, 0, 0])
    with pytest.raises(ValueError, match="category"):
        linearize_vtu(path, [0, 0, 0], [T, 0, 0], category="peak")


def test_old_vtu_without_tensor_is_refused(tmp_path):
    grid = pv.ImageData(dimensions=(5, 5, 5)).cast_to_unstructured_grid().triangulate()
    grid.point_data["von_mises"] = np.ones(grid.n_points)
    path = str(tmp_path / "old.vtu")
    grid.save(path)
    with pytest.raises(ValueError, match="stress"):
        linearize_vtu(path, [0, 0, 0], [4, 0, 0])


def test_tool_reports_errors_as_json(tmp_path):
    from services.mcp.fea_probe import register_fea_probe

    tools = {}

    class _Mcp:
        def tool(self):
            def deco(fn):
                tools[fn.__name__] = fn
                return fn
            return deco

    register_fea_probe(_Mcp())
    path = _slab_vtu(tmp_path, quadratic=False)
    ok = json.loads(tools["fea_linearize"]([0, 0, 0], [T, 0, 0], vtu_path=path))
    assert ok["ok"] and ok["thickness_mm"] == pytest.approx(T)
    bad = json.loads(tools["fea_linearize"]([0, 0, 0], [0, 0, 0], vtu_path=path))
    assert bad["ok"] is False
