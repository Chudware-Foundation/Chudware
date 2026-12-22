"""Internal turbulent flow through OpenFOAM: geometry, case setup, routing and one real solve."""
import math
import struct

import numpy as np
import pytest

from services.sim import foam_pipe as fp
from services.sim.foam_runner import get_runner


def _ring(centre, along, radius, n=48):
    """Counter-clockwise about ``along`` (a direction in the x-y plane)."""
    side = np.array([-along[1], along[0], 0.0])
    a = 2 * np.pi * np.arange(n) / n
    return centre + radius * (np.outer(np.cos(a), side) + np.outer(np.sin(a), [0, 0, 1.0]))


def _tube(sections):
    """Closed outward shell through (centre, direction, radius) sections."""
    rings = [_ring(np.array(c, float), np.array(d, float), r) for c, d, r in sections]
    n = len(rings[0])
    tris = []
    for a, b in zip(rings, rings[1:]):
        for i in range(n):
            j = (i + 1) % n
            tris += [(a[i], a[j], b[j]), (a[i], b[j], b[i])]
    first, last = np.array(sections[0][0], float), np.array(sections[-1][0], float)
    for i in range(n):
        j = (i + 1) % n
        tris += [(first, rings[0][j], rings[0][i]), (last, rings[-1][i], rings[-1][j])]
    return np.array(tris, np.float32)


def _save(path, tris):
    with open(path, "wb") as out:
        out.write(b" " * 80 + struct.pack("<I", len(tris)))
        for t in tris:
            out.write(struct.pack("<12fH", 0, 0, 0, *t.reshape(-1), 0))
    return str(path)


def _straight(path, length=20.0, r1=5.0, r2=5.0):
    x = (1.0, 0.0, 0.0)
    half = length / 2
    sections = [((0, 0, 0), x, r1), ((half, 0, 0), x, r1)]
    if r2 != r1:
        sections.append(((half, 0, 0), x, r2))
    return _save(path, _tube(sections + [((length, 0, 0), x, r2)]))


def _bend(path, radius=15.0, leg=10.0):
    sections = [((0, 0, 0), (1.0, 0.0, 0.0), 5.0)]
    for a in np.linspace(0, math.pi / 2, 17):
        sections.append(((leg + radius * math.sin(a), radius * (1 - math.cos(a)), 0),
                         (math.cos(a), math.sin(a), 0.0), 5.0))
    sections.append(((leg + radius, radius + leg, 0), (0.0, 1.0, 0.0), 5.0))
    return _save(path, _tube(sections))


IN = {"point": [0, 0, 0], "normal": [1, 0, 0]}
BEND_OUT = {"point": [25, 25, 0], "normal": [0, 1, 0]}


def _ends(mesh, out):
    return (fp.find_end(mesh, IN["point"], IN["normal"], "inlet"),
            fp.find_end(mesh, out["point"], out["normal"], "outlet"))


def test_caps_give_the_outward_side_whatever_normal_was_passed(tmp_path):
    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    ends = _ends(mesh, BEND_OUT)
    assert ends[0].outward == pytest.approx([-1, 0, 0], abs=1e-6)
    assert ends[1].outward == pytest.approx([0, 1, 0], abs=1e-6)
    assert ends[0].diameter == pytest.approx(10 * math.cos(math.pi / 48), rel=1e-4)


def test_a_plane_off_the_end_cap_is_refused(tmp_path):
    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    with pytest.raises(ValueError, match="no flat end cap"):
        fp.find_end(mesh, [5, 0, 0], [1, 0, 0], "inlet")


def test_lengthened_bore_is_closed_and_adds_exactly_the_legs(tmp_path):
    import trimesh

    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    ends = _ends(mesh, BEND_OUT)
    parts = fp.extended_surfaces(mesh, ends, (60.0, 150.0))
    tris = np.concatenate(list(parts.values()))
    whole = trimesh.Trimesh(tris.reshape(-1, 3), np.arange(len(tris) * 3).reshape(-1, 3))
    whole.merge_vertices(digits_vertex=5)
    assert whole.is_watertight and whole.is_winding_consistent
    assert whole.volume == pytest.approx(mesh.volume + 210.0 * ends[0].area, rel=1e-5)


def test_first_cell_stays_out_of_the_buffer_layer():
    # Friction reads 4 to 16 % high with the first cell at y+ 5 to 15.
    for re_ in (4e3, 1e4, 2.9e4, 3e4, 1e5, 1e6, 1e7):
        wall_functions, y_plus, first, layers = fp.wall_layers(re_, 0.05, 0.0)
        assert y_plus <= 1.0 or y_plus >= 30.0
        assert wall_functions == (y_plus >= 30.0)
        u_tau = math.sqrt(fp.colebrook(re_) / 8)
        assert first / 2 * u_tau * re_ == pytest.approx(y_plus)


def test_roughness_shifts_the_log_law_as_colebrook_does():
    # Fully rough: Colebrook's shift 1 + 0.3 ks+ against 1 + 0.5 ks+ of Nikuradse's grains.
    assert fp.sand_grain(1000.0) == pytest.approx(600.0, rel=1e-6)
    # ks/D 0.001 at Re 1e6, Moody chart 0.0199.
    assert fp.colebrook(1e6, 1e-3) == pytest.approx(0.0199, abs=1e-4)


def test_loss_keeps_the_kinetic_change_and_removes_the_legs():
    # Synthetic pressures of a 1:2 expansion with loss 0.3 (units rho U^2) between the ends.
    info = fp.PipeCase(1e5, 10.0, 20, True, 43.0, 5, (6.0, 30.0), 4.0, 2.0,
                       {**{f"in{i}": float(i) for i in range(1, 6)},
                        **{f"out{i}": 30.0 * i / 8 for i in range(1, 8)}})
    g1 = fp.colebrook(1e5) / 2
    g2 = fp.colebrook(5e4) / 2 / 16 / 2
    p = {n: (g2 * 30 + 0.3 + g1 * (6 - s)) if n.startswith("in") else g2 * s
         for n, s in info.stations.items()}
    out = fp.loss_from_stations(info, p.__getitem__)
    assert out["dp"] == pytest.approx(0.3, rel=1e-6)
    assert out["outlet_recovery_left"] == pytest.approx(0.0, abs=1e-9)


def test_laminar_and_transitional_flow_is_refused(tmp_path):
    with pytest.raises(ValueError, match="not fully turbulent"):
        fp.run_openfoam_pipe(_straight(tmp_path / "s.stl"), IN, {"point": [20, 0, 0],
                             "normal": [1, 0, 0]}, 1000.0, 1e-3, mean_velocity_ms=0.3)


def _native(calls, **over):
    def native(params):
        calls.append(params)
        return {"ok": True, "dp_pa": 1.0, "total_loss_pa": 1.0, "reynolds": 1e5,
                "bends_detected": True, "mean_velocity_ms": 10.0, "caveats": [], "warnings": [],
                "fluid": {"density_kgm3": 1000.0, "viscosity_pas": 1e-3},
                "accuracy": {"rating": "fitting_loss_unreliable"}, "path_length_mm": 43.6,
                "pressure_profile": [1], "one_d_estimate_pa": 50.0, **over}
    return native


def test_turbulent_fitting_goes_to_openfoam_and_keeps_the_one_d_comparison(monkeypatch):
    monkeypatch.setattr("services.sim.foam_runner.get_runner", lambda: object())
    monkeypatch.setattr(fp, "run_openfoam_pipe", lambda *a, **k: {
        "dp_pa": 60.0, "total_loss_pa": 55.0, "accuracy": {"rating": "verified"}})
    calls = []
    out = fp.solve_bore(_native(calls), {"inlet": IN, "outlet": BEND_OUT}, lambda e: None,
                        required=False, quality="quick")
    assert out["dp_pa"] == 60.0 and out["accuracy"]["rating"] == "verified"
    assert out["cfd_over_one_d"] == pytest.approx(1.1) and out["path_length_mm"] == 43.6
    assert "pressure_profile" not in out      # it belonged to the unsolved survey
    assert len(calls) == 1 and calls[0]["max_steps"] == 1


@pytest.mark.parametrize("over", [{"bends_detected": False}, {"reynolds": 900.0}])
def test_flows_the_built_in_solver_is_right_for_stay_there(monkeypatch, over):
    monkeypatch.setattr("services.sim.foam_runner.get_runner",
                        lambda: pytest.fail("OpenFOAM is not needed"))
    calls = []
    out = fp.solve_bore(_native(calls, **over), {"inlet": IN, "outlet": BEND_OUT},
                        lambda e: None, required=False, quality="quick")
    assert out["dp_pa"] == 1.0 and "max_steps" not in calls[-1]


def test_without_openfoam_the_label_stays_and_required_refuses(monkeypatch):
    monkeypatch.setattr("services.sim.foam_runner.get_runner", lambda: None)
    args = ({"inlet": IN, "outlet": BEND_OUT}, lambda e: None)
    out = fp.solve_bore(_native([]), *args, required=False, quality="quick")
    assert out["accuracy"]["rating"] == "fitting_loss_unreliable"

    def missing(*a, **k):
        raise RuntimeError("OpenFOAM is not available")
    monkeypatch.setattr(fp, "run_openfoam_pipe", missing)
    out = fp.solve_bore(_native([]), *args, required=True, quality="quick")
    assert not out["ok"] and "not available" in out["hint"]


@pytest.mark.skipif(get_runner() is None, reason="OpenFOAM is not installed")
def test_meshed_bend_keeps_every_boundary_and_its_wall_layers(tmp_path):
    import re

    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    case = str(tmp_path / "case")
    info = fp.build_case(case, mesh, _ends(mesh, BEND_OUT), 1e5, fp.CELLS["coarse"], inlet_leg=5.0, outlet_leg=2.0)
    log = []
    runner = get_runner()
    for app, args in (("blockMesh", []), ("surfaceFeatureExtract", []),
                      ("snappyHexMesh", ["-overwrite"])):
        runner.run(case, app, args, on_line=log.append)
    assert fp.recycle_inlet(case) > 5000
    rows = [m for m in (re.match(r"wall\s+\d+\s+(\d+)\s+(\S+)\s", ln) for ln in log) if m]
    assert float(rows[-1].group(2)) > 0.95 * info.layers


@pytest.mark.parametrize("kind", ["bend", "expansion", "straight"])
def test_a_fitting_loss_says_which_way_it_is_off_and_by_how_much(tmp_path, monkeypatch, kind):
    class Runner:
        def require_sound(self):
            pass

        def version(self):
            return "test"

    monkeypatch.setattr("services.sim.openfoam._require_runner", Runner)
    monkeypatch.setattr(fp, "solve_case", lambda *a: {
        "dp": 0.1, "cells": 1, "iterations": 1, "drift": 0.0, "developed_friction_ratio": 1.0,
        "outlet_recovery_left": 0.0, "y_plus": 40.0, "layer_pct": 99.0,
        "info": fp.PipeCase(1e5, 10.0, 14, True, 43.0, 5, (6.0, 15.0), 1.0, 1.0)})
    path = (_bend(tmp_path / "b.stl") if kind == "bend" else
            _straight(tmp_path / "s.stl", r2=10.0 if kind == "expansion" else 5.0))
    out = fp.run_openfoam_pipe(path, IN, BEND_OUT if kind == "bend" else {"point": [20, 0, 0],
                               "normal": [1, 0, 0]}, 1000.0, 1e-3, mean_velocity_ms=10.0)
    assert ("fitting_loss_reads_low" in out["warnings"]) == (kind == "bend")
    if kind == "straight":
        assert "fitting_loss_error_pct" not in out["accuracy"]
        assert out["accuracy"]["rating"] == "verified"
        return
    low, high = out["accuracy"]["fitting_loss_error_pct"]
    assert out["accuracy"]["rating"] == "approximate" and low < 0.0
    assert (high == 0.0 and "LOW" in out["caveats"][0]) if kind == "bend" else (
        high > 0.0 and "HIGH" in out["caveats"][0])
