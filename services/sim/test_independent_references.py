"""Solver results against answers worked out without the solver.

Each reference here comes from another program or from a second derivation: CalculiX on the
same mesh, textbook waveguide cutoffs, a pipe network written as plain simultaneous equations,
and lamination theory with the plies rotated as fourth-order tensors.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import numpy as np
import pytest

_REPO = Path(__file__).resolve().parents[2]


def _core():
    from services.mcp import core_bridge

    if not core_bridge.available():
        pytest.skip("libchudware not available")
    return core_bridge.call


# ── CalculiX ────────────────────────────────────────────────────────────────

_EDGES = [(0, 1), (1, 2), (2, 0), (0, 3), (1, 3), (2, 3)]  # C3D10 mid-side order


def _ccx(folder, name, points, tets, fixed, step):
    lines = ["*NODE,NSET=N"]
    lines += [f"{i + 1},{x:.12e},{y:.12e},{z:.12e}" for i, (x, y, z) in enumerate(points)]
    lines += ["*ELEMENT,TYPE=C3D10,ELSET=E"]
    lines += [",".join(str(n) for n in (i + 1, *(t + 1))) for i, t in enumerate(tets)]
    lines += ["*MATERIAL,NAME=M", "*ELASTIC", "70000.,.33", "*DENSITY", "2.7e-9",
              "*SOLID SECTION,ELSET=E,MATERIAL=M", "*NSET,NSET=FX"]
    lines += [f"{n + 1}," for n in fixed]
    lines += ["*BOUNDARY", "FX,1,3", "*STEP", *step, "*END STEP", ""]
    (folder / f"{name}.inp").write_text("\n".join(lines))
    run = subprocess.run(["ccx", name], cwd=folder, capture_output=True, text=True, timeout=300,
                         env={**os.environ, "OMP_NUM_THREADS": "2"})
    text = (folder / f"{name}.dat").read_text()
    assert text, run.stdout[-1500:]
    return text


def _frd_stress(path):
    rows, inside = [], False
    for line in path.read_text().splitlines():
        if line.startswith(" -4  STRESS"):
            inside = True
        elif inside and line.startswith(" -3"):
            break
        elif inside and line.startswith(" -1"):
            rows.append([float(line[13 + 12 * k:25 + 12 * k]) for k in range(6)])
    return np.array(rows)


def test_static_and_modal_match_calculix_on_the_same_mesh(tmp_path):
    if not shutil.which("ccx"):
        pytest.skip("CalculiX (ccx) not installed")
    call = _core()
    part = _REPO / "third_party/polymesh/src/tests/fixtures/parts/plate_hole.step"
    if not part.exists():
        pytest.skip("polymesh fixtures not checked out")
    mesh = call("sim_mesh", {"step_path": str(part), "order": 2, "target_size_mm": 0.015})
    # The fixture is drawn in metres and read as mm.
    points = 1000.0 * np.array(mesh["points"]).reshape(-1, 3)
    tets = np.array(mesh["tets"]).reshape(-1, 10)
    x = points[:, 0]
    fixed = np.where(x < x.min() + 1e-6)[0]
    loaded = np.where(x > x.max() - 1e-6)[0]
    force = np.zeros_like(points)
    force[loaded] = np.array([120.0, -250.0, 400.0]) / len(loaded)
    common = {"points": points.ravel().tolist(), "tets": tets.ravel().tolist(), "E_mpa": 70000.0,
              "nu": 0.33, "fixed_nodes": fixed.tolist(), "nodes_per_elem": 10}
    static = call("sim_fea_static", {**common, "yield_mpa": 250.0,
                                     "nodal_forces": force.ravel().tolist()})
    modal = call("sim_fea_modal", {**common, "density_g_cm3": 2.7, "n_modes": 6})

    # CalculiX's node order, read off the geometry instead of assumed.
    corners = points[tets[:, :4]]
    mids = [min(range(4, 10), key=lambda k: np.linalg.norm(
        points[tets[:, k]] - 0.5 * (corners[:, i] + corners[:, j]), axis=1).sum())
        for i, j in _EDGES]
    theirs = tets[:, [0, 1, 2, 3, *mids]]
    left_handed = np.linalg.det(corners[:, 1:] - corners[:, :1]) < 0
    theirs[left_handed] = theirs[left_handed][:, [0, 2, 1, 3, 6, 5, 4, 7, 9, 8]]

    load = [f"{n + 1},{k + 1},{force[n, k]:.12e}" for n in loaded for k in range(3)]
    text = _ccx(tmp_path, "static", points, theirs, fixed,
                ["*STATIC", "*CLOAD", *load, "*NODE PRINT,NSET=N", "U", "*NODE FILE", "U",
                 "*EL FILE", "S"])
    reference = np.array([[float(v) for v in line.split()[1:4]] for line in text.splitlines()
                          if re.match(r"\s*\d+\s+-?\d\.", line)])
    ours = np.array(static["displacement"]).reshape(-1, 3)
    assert np.abs(ours - reference).max() < 1e-5 * np.abs(reference).max()

    s = _frd_stress(tmp_path / "static.frd")
    mises = np.sqrt(0.5 * ((s[:, 0] - s[:, 1]) ** 2 + (s[:, 1] - s[:, 2]) ** 2
                           + (s[:, 2] - s[:, 0]) ** 2) + 3.0 * (s[:, 3:] ** 2).sum(axis=1))
    at = np.unique(tets[:, :4])
    difference = np.array(static["von_mises"])[at] - mises[at]
    assert np.sqrt(np.mean(difference ** 2)) < 0.02 * mises[at].max()

    text = _ccx(tmp_path, "modal", points, theirs, fixed, ["*FREQUENCY", "6"])
    frequencies = [float(line.split()[3]) for line in text.splitlines()
                   if re.match(r"\s+[1-6]\s+\d\.\d+E", line)][:6]
    assert modal["freqs_hz"] == pytest.approx(frequencies, rel=1e-4)


# ── Waveguide cutoffs ───────────────────────────────────────────────────────

@pytest.mark.parametrize("shape, tolerance", [("rectangular", 0.001), ("circular", 0.004)])
def test_waveguide_cutoffs_converge_to_the_analytic_modes(shape, tolerance):
    special = pytest.importorskip("scipy.special")
    from services.sim.em.fdfd import solve_eigenmodes

    c = 299792458.0
    if shape == "rectangular":
        a, b = 0.02286, 0.01016  # WR-90
        te = [np.hypot(m / a, n / b) for m in range(6) for n in range(6) if m + n]
        tm = [np.hypot(m / a, n / b) for m in range(1, 6) for n in range(1, 6)]
        exact = 0.5 * c * np.sort(te + tm)[:8]
    else:
        a = b = 0.01
        roots = [z for n in range(5)
                 for z in [*special.jnp_zeros(n, 3), *special.jn_zeros(n, 3)]
                 for _ in range(1 if n == 0 else 2)]  # n > 0 comes in two orientations
        exact = c * np.sort(roots)[:8] / (2.0 * np.pi * a)

    def error(cells):
        modes = solve_eigenmodes(shape, a, b, 8, cells)["modes"]
        return np.abs(np.array([m["fc_hz"] for m in modes]) / exact - 1.0).max()

    fine = error(160)
    assert fine < tolerance
    # Second order with walls on the grid, first order for a round wall in square cells.
    assert error(80) / fine > (3.5 if shape == "rectangular" else 1.7)


# ── Pipe network ────────────────────────────────────────────────────────────

def test_looped_pipe_network_matches_its_simultaneous_equations():
    optimize = pytest.importorskip("scipy.optimize")
    call = _core()
    at = [(0, 0, 0), (80000, 0, 0), (80000, 60000, 3000), (0, 60000, 0), (160000, 0, 5000),
          (160000, 60000, 0)]
    pipes = [(0, 1, 4), (1, 2, 3), (2, 3, 2), (3, 0, 3), (1, 4, 3), (4, 5, 2), (5, 2, 2)]
    bore = {4: 0.10226, 3: 0.07793, 2: 0.05250}
    demand = {2: 18.0, 3: 9.0, 4: 12.0, 5: 7.0}
    runs = [{"id": f"r{k}", "name": f"r{k}", "suppressed": False,
             "path": [list(map(float, at[a])), list(map(float, at[b]))], "nps": nps,
             "schedule": "40", "material": None, "bend_radius": None, "end_type": "BW",
             "bore_mm": None} for k, (a, b, nps) in enumerate(pipes)]
    doc = {"schema": "aicad.piping/1", "id": "d", "name": "loops", "units": {"system": "MMGS"},
           "material": "A106-B", "runs": runs, "fittings": []}
    menu = call("piping_solve", {"doc": doc, "boundary": [{"node": "n0", "pressure": 600}]})
    name = {i: n["node"] for n in menu["node_menu"] for i in range(6)
            if n.get("xyz") and np.allclose(n["xyz"], at[i])}
    out = call("piping_solve", {"doc": doc, "boundary": [
        {"node": name[0], "pressure": 600}, *({"node": name[i], "demand": q}
                                              for i, q in demand.items())]})
    assert out["converged"]
    rho, mu = out["fluid"]["rho"], out["fluid"]["mu"]

    def drop_kpa(q, k):
        a, b, nps = pipes[k]
        d = bore[nps]
        v = q / 3600.0 / (np.pi * d * d / 4.0)
        re_ = max(abs(v) * d * rho / mu, 1.0)
        f = 64.0 / re_ if re_ < 2300 else optimize.brentq(
            lambda x: x ** -0.5 + 2.0 * np.log10(4.572e-5 / d / 3.7 + 2.51 / re_ / x ** 0.5),
            1e-3, 0.2)
        length = np.linalg.norm(np.subtract(at[a], at[b])) / 1e3
        lift = (at[b][2] - at[a][2]) / 1e3
        return (f * length / d * rho * v * abs(v) / 2.0 + rho * 9.80665 * lift) / 1e3

    def residual(u):
        q, p = u[:7], np.r_[600.0, u[7:]]
        momentum = [p[a] - p[b] - drop_kpa(q[k], k) for k, (a, b, _) in enumerate(pipes)]
        mass = [sum(q[k] * ((b == i) - (a == i)) for k, (a, b, _) in enumerate(pipes))
                - demand.get(i, 0.0) for i in range(1, 6)]
        return momentum + mass

    exact, _, found, why = optimize.fsolve(
        residual, [30, 15, -5, -20, 15, 3, -4, 550, 550, 550, 550, 550], full_output=True)
    assert found == 1, why
    flow = {link["id"]: link["flow_m3h"] for link in out["links"]}
    pressure = {node["id"]: node["pressure_kpa"] for node in out["nodes"]}
    assert [flow[f"r{k}"] for k in range(7)] == pytest.approx(exact[:7], abs=0.01)
    assert [pressure[name[i]] for i in range(1, 6)] == pytest.approx(exact[7:], abs=0.05)


# ── Laminate ────────────────────────────────────────────────────────────────

def test_unsymmetric_laminate_matches_tensor_rotation():
    call = _core()
    plies = [(23, 0.3, "ud_carbon_epoxy_55"), (-41, 0.5, "ud_eglass_epoxy_55"),
             (77, 0.2, "ud_carbon_epoxy_55"), (10, 0.4, "ud_eglass_epoxy_55")]
    load = [50.0, -20.0, 15.0, 4.0, -2.0, 3.0]
    out = call("composite_layup", {
        "plies": [{"angle_deg": a, "thickness_mm": t, "material": m} for a, t, m in plies],
        "membrane_n_per_mm": load[:3], "moment_n": load[3:]})
    cards = out["materials"]
    cards = cards if isinstance(cards, dict) else {c["key"]: c for c in cards}

    stiffness = np.zeros((6, 6))
    z = -0.5 * sum(t for _, t, _ in plies)
    pairs = [(0, 0), (1, 1), (0, 1)]
    for angle, t, material in plies:
        m = cards[material]["mechanical"]
        e1, e2, nu, g = m["E1_mpa"], m["E2_mpa"], m["nu12"], m["G12_mpa"]
        d = 1.0 - nu * nu * e2 / e1
        q = np.zeros((2, 2, 2, 2))
        q[0, 0, 0, 0], q[1, 1, 1, 1] = e1 / d, e2 / d
        q[0, 0, 1, 1] = q[1, 1, 0, 0] = nu * e2 / d
        for i in ((0, 1, 0, 1), (1, 0, 1, 0), (0, 1, 1, 0), (1, 0, 0, 1)):
            q[i] = g
        c, s = np.cos(np.radians(angle)), np.sin(np.radians(angle))
        r = np.array([[c, -s], [s, c]])
        turned = np.einsum("ai,bj,ck,dl,ijkl->abcd", r, r, r, r, q)
        plane = np.array([[turned[i + j] for j in pairs] for i in pairs])
        for row, col, power in ((0, 0, 1), (0, 3, 2), (3, 0, 2), (3, 3, 3)):
            stiffness[row:row + 3, col:col + 3] += plane * ((z + t) ** power - z ** power) / power
        z += t

    a, b, d = (np.array(out[k]) for k in ("A_n_per_mm", "B_n", "D_n_mm"))
    np.testing.assert_allclose(np.block([[a, b], [b, d]]), stiffness, rtol=1e-9, atol=1e-7)
    np.testing.assert_allclose([*out["midplane_strain"], *out["curvature_per_mm"]],
                               np.linalg.solve(stiffness, load), rtol=1e-9)
