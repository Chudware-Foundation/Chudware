"""Independent analytic anchors for the native transient thermal kernel.

Complements test_thermal_transient.py with different closed-form references:

  1. semi-infinite solid — early-time surface step, probe point vs the erf solution
     T(x,t) = Ts + (T0-Ts)·erf(x / (2√(αt)))            (Incropera §5.7, eq. 5.60)
  2. adiabatic flux heat-up — discrete energy conservation of backward Euler:
     with no Dirichlet node and no convection, K·1 = 0 (zero row sums of the
     conductivity matrix), so  Σᵢ cᵢ·ΔTᵢ = Δt·Σᵢ fᵢ  holds EXACTLY per step and the
     capacitance-weighted mean temperature rises by q·A·t / (ρcp·V) to round-off
     (first law: E_in = q·A·t, ΔU = ρcp·V·ΔT_mean).
  3. fin (pin fin / rod) — steady limit of the transient solve with lateral
     convection vs 1-D fin theory with adiabatic tip:
     θ(L)/θ_b = 1/cosh(mL),  m = √(hP/(kA))             (Incropera Table 3.4 case B)

Boundary node sets may span several planes. Only true exterior tetrahedron faces are
loaded; shared interior faces are excluded even when all three corners belong to the set.
"""

from __future__ import annotations

import math
import os
import sys

import numpy as np
import pytest

# realpath: pytest may collect this file through a symlinked package dir
# (e.g. services/engine -> engine_oracle); dirname() without resolving
# yields services/ and putting THAT on sys.path shadows the third-party
# `mcp` SDK with services/mcp (collection-time ImportError).
_ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.realpath(__file__)), "..", ".."))
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.sim.fea_thermal_transient import (  # noqa: E402
    Convection, FluxLoad, Schedule, box_mesh, solve_transient)


def _lumped_capacity(pts, tets, rho_cp):
    c = np.zeros(len(pts))
    for el in tets:
        a, b, cc, d = pts[el[0]], pts[el[1]], pts[el[2]], pts[el[3]]
        vol = abs(np.linalg.det(np.stack([b - a, cc - a, d - a]))) / 6.0
        c[el] += rho_cp * vol / 4.0
    return c


def _exterior_faces(tets):
    faces = {}
    local = ((0, 1, 2), (0, 1, 3), (0, 2, 3), (1, 2, 3))
    for el in tets:
        for f in local:
            cn = tuple(int(el[i]) for i in f)
            key = tuple(sorted(cn))
            faces.setdefault(key, []).append(cn)
    return [owners[0] for owners in faces.values() if len(owners) == 1]


def test_semi_infinite_solid_probe_matches_erf_solution():
    # Bar long enough that the far end stays at T0 for the whole run (penetration
    # depth √(αt) = 5 mm << L = 40 mm; erf(L/(2√(αt))) = erf(4) ≈ 1).
    L, k, rho_cp = 40.0, 0.05, 0.004        # mm, W/(mm·K), J/(mm^3·K)
    alpha = k / rho_cp                       # 12.5 mm^2/s
    T0, Ts = 20.0, 100.0
    t_pr, x_pr = 2.0, 4.0
    pts, tets, x0, xL = box_mesh(L, 6.0, 6.0, 40, 2, 2)
    r = solve_transient(pts, tets, k, x0, [Ts] * len(x0), [], [], rho_cp,
                        t_end=t_pr, dt=t_pr / 400.0, t_init=T0)
    assert r.ok, r.error
    _, T = r.frames[-1]
    probe = [i for i in range(len(pts)) if abs(pts[i, 0] - x_pr) < 1e-9]
    got = float(np.mean(T[probe]))
    # T(x,t) = Ts + (T0-Ts)·erf(x/(2√(αt)))  — Incropera §5.7 eq. 5.60.
    ref = Ts + (T0 - Ts) * math.erf(x_pr / (2.0 * math.sqrt(alpha * t_pr)))
    assert abs(got - ref) / abs(ref - T0) < 0.01, f"probe {got} vs erf {ref}"
    # Far end still undisturbed — validates the semi-infinite assumption itself.
    far = float(np.mean(T[xL]))
    assert abs(far - T0) < 0.01 * (Ts - T0)


def test_adiabatic_flux_heatup_conserves_energy_exactly():
    # No Dirichlet node, no convection: pure-Neumann TRANSIENT is well-posed and the
    # backward-Euler update conserves energy exactly (see module docstring).
    L, b, k, rho_cp, q, T0 = 30.0, 10.0, 0.05, 0.004, 0.01, 20.0
    t_end = 5.0
    pts, tets, x0, _ = box_mesh(L, b, b, 6, 2, 2)
    r = solve_transient(pts, tets, k, [], [], [FluxLoad(nodes=x0, q=q)], [], rho_cp,
                        t_end=t_end, dt=0.7, t_init=T0)
    assert r.ok, r.error
    _, T = r.frames[-1]
    c = _lumped_capacity(pts, tets, rho_cp)
    V, A = L * b * b, b * b
    # First law: ΔU = ρcp·V·ΔT_mean = E_in = q·A·t  →  ΔT_mean = q·A·t/(ρcp·V).
    dT_mean_ref = q * A * t_end / (rho_cp * V)
    dT_mean_got = float(np.dot(c, T - T0) / c.sum())
    assert abs(c.sum() - rho_cp * V) / (rho_cp * V) < 1e-12   # lumping partitions V
    assert abs(dT_mean_got - dT_mean_ref) / dT_mean_ref < 1e-9, \
        f"energy balance {dT_mean_got} vs {dT_mean_ref}"


@pytest.mark.parametrize("dt", [0.125, 0.37, 1.0, 2.7, 6.0])
@pytest.mark.parametrize("lumped", [True, False])
def test_two_scheduled_sources_preserve_their_energy_at_any_step_size(dt, lumped):
    # Area 10 x 10 mm. Left face supplies 1 W for 0.25 s each second.
    # Right face supplies 2 W once for 0.15 s, then removes 1 W from 2 s on.
    pts, tets, x0, xL = box_mesh(10.0, 10.0, 10.0, 2, 1, 1)
    t0, rho_cp = 20.0, 0.004
    fluxes = [
        FluxLoad(x0, 0.01, Schedule([0.0, 0.25], [1.0, 0.0], 1.0)),
        FluxLoad(xL, 0.02, Schedule([0.0, 0.4, 0.55, 2.0], [0.0, 1.0, 0.0, -0.5])),
    ]
    r = solve_transient(pts, tets, 0.05, [], [], fluxes, [], rho_cp,
                        t_end=3.125, dt=dt, t_init=t0, lumped=lumped)
    assert r.ok, r.error
    # For tet4, summing a consistent capacity matrix over all rows gives
    # the same nodal weights as the lumped model.
    stored_j = float(np.dot(_lumped_capacity(pts, tets, rho_cp), r.frames[-1][1] - t0))
    applied_j = (3 * 0.25 + 0.125) + 2.0 * 0.15 - (3.125 - 2.0)
    assert stored_j == pytest.approx(applied_j, abs=1e-10)


@pytest.mark.parametrize("all_fixed", [False, True])
def test_frame_times_preserve_subpicosecond_steps(all_fixed):
    pts, tets, x0, _ = box_mesh(1.0, 1.0, 1.0, 1, 1, 1)
    fixed = list(range(len(pts))) if all_fixed else x0
    dt = 1e-13
    want = [i * dt for i in range(4)]
    result = solve_transient(pts, tets, 1.0 / dt, fixed, [0.0] * len(fixed),
                             [], [], 4.0, t_end=3 * dt, dt=dt, t_init=1.0,
                             frame_times=want)
    assert result.ok, result.error
    assert [t for t, _ in result.frames] == want


def test_merged_surface_flux_counts_only_exterior_area():
    lx, ly, lz = 12.0, 8.0, 5.0
    k, rho_cp, q, t0 = 0.05, 0.004, 0.01, 20.0
    t_end = 1.3
    pts, tets, _, _ = box_mesh(lx, ly, lz, 3, 2, 2)
    result = solve_transient(
        pts, tets, k, [], [],
        [FluxLoad(nodes=list(range(len(pts))), q=q)], [], rho_cp,
        t_end=t_end, dt=0.5, t_init=t0)
    assert result.ok, result.error
    _, temperatures = result.frames[-1]
    c = _lumped_capacity(pts, tets, rho_cp)
    exterior_area = 2.0 * (lx * ly + lx * lz + ly * lz)
    energy_gain = float(np.dot(c, temperatures - t0))
    assert energy_gain == pytest.approx(q * exterior_area * t_end, rel=1e-10)


def test_convection_energy_loss_matches_backward_euler_boundary_flux():
    lx, ly, lz = 10.0, 7.0, 4.0
    k, rho_cp, h = 0.05, 0.004, 0.002
    t0, t_amb, t_end = 80.0, 20.0, 0.3
    pts, tets, _, _ = box_mesh(lx, ly, lz, 2, 2, 2)
    result = solve_transient(
        pts, tets, k, [], [], [],
        [Convection(nodes=list(range(len(pts))), h=h, t_amb=t_amb)],
        rho_cp, t_end=t_end, dt=1.0, t_init=t0)
    assert result.ok, result.error
    _, temperatures = result.frames[-1]
    c = _lumped_capacity(pts, tets, rho_cp)
    heat_loss_rate = 0.0
    for cn in _exterior_faces(tets):
        a, b, cc = pts[list(cn)]
        area = 0.5 * float(np.linalg.norm(np.cross(b - a, cc - a)))
        heat_loss_rate += h * area * float(np.mean(temperatures[list(cn)] - t_amb))
    energy_change = float(np.dot(c, temperatures - t0))
    assert energy_change < 0.0
    assert energy_change == pytest.approx(-t_end * heat_loss_rate, rel=1e-10)


def test_malformed_or_undriven_transient_setup_fails_closed():
    pts, tets, x0, _ = box_mesh(10.0, 5.0, 5.0, 2, 1, 1)
    no_driver = solve_transient(
        pts, tets, 0.05, [], [], [], [], 0.004,
        t_end=1.0, dt=0.1, t_init=20.0)
    assert no_driver.ok is False
    assert "boundary or heat source" in no_driver.error

    zero_source = solve_transient(
        pts, tets, 0.05, [], [], [FluxLoad(nodes=x0, q=0.0)], [], 0.004,
        t_end=1.0, dt=0.1, t_init=20.0)
    assert zero_source.ok is False
    assert "non-zero" in zero_source.error

    nonfinite_film = solve_transient(
        pts, tets, 0.05, [], [], [],
        [Convection(nodes=x0, h=float("nan"), t_amb=20.0)], 0.004,
        t_end=1.0, dt=0.1, t_init=20.0)
    assert nonfinite_film.ok is False
    assert "finite" in nonfinite_film.error


def test_fin_steady_limit_matches_1d_fin_theory():
    # 100×10×10 mm pin fin, base held at Tb, four lateral faces under a film h.
    # Transverse Biot h·(b/2)/k = 2.5e-3 << 0.1 → 1-D fin theory is the truth here.
    Lf, bf = 100.0, 10.0
    k = 0.2          # 200 W/(m·K) aluminium-grade, in W/(mm·K)
    h = 1e-4         # 100 W/(m^2·K) in W/(mm^2·K)
    Tb, Tamb, rho_cp = 100.0, 25.0, 0.004
    pts, tets, x0, xL = box_mesh(Lf, bf, bf, 25, 2, 2)
    # One convection set PER lateral plane (see the module docstring note).
    lat_sets = []
    for ax in (1, 2):
        for v in (0.0, bf):
            lat_sets.append([i for i in range(len(pts)) if abs(pts[i, ax] - v) < 1e-9])
    tau = rho_cp * Lf * Lf / k
    r = solve_transient(pts, tets, k, x0, [Tb] * len(x0), [],
                        [Convection(nodes=s, h=h, t_amb=Tamb) for s in lat_sets],
                        rho_cp, t_end=8.0 * tau, dt=tau / 40.0, t_init=Tamb)
    assert r.ok, r.error
    _, T = r.frames[-1]
    # θ(L)/θ_b = 1/cosh(mL), m = √(hP/(kA)) — Incropera Table 3.4 case B (adiabatic
    # tip; the tip face carries no film because its interior nodes are not in any
    # lateral plane set).
    m = math.sqrt(h * 4.0 * bf / (k * bf * bf))
    tip_ref = Tamb + (Tb - Tamb) / math.cosh(m * Lf)
    tip_got = float(np.mean(T[xL]))
    assert abs(tip_got - tip_ref) / abs(tip_ref - Tamb) < 0.01, \
        f"fin tip {tip_got} vs 1D theory {tip_ref}"
    # Base-to-tip monotone decay (no interior extremum — maximum principle).
    planes = sorted(set(round(float(x), 9) for x in pts[:, 0]))
    means = [float(np.mean(T[[i for i in range(len(pts))
                              if abs(pts[i, 0] - xp) < 1e-9]])) for xp in planes]
    assert all(means[i] >= means[i + 1] - 1e-9 for i in range(len(means) - 1))


if __name__ == "__main__":
    import pytest
    raise SystemExit(pytest.main([__file__, "-q"]))
