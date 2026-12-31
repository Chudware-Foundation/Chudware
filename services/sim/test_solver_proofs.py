"""Machine check of the algebra behind docs/simulation/SOLVER_VERIFICATION.md.

Each test proves an identity one of the written proofs uses, symbolically or in exact
rational arithmetic. The compiled solvers are checked in core/tests/test_fea_verification.cpp;
this file checks that the mathematics those tests rely on is itself right.
"""
from __future__ import annotations

import itertools
import re
from pathlib import Path

import numpy as np
import pytest

sp = pytest.importorskip("sympy")

ROOT = Path(__file__).resolve().parents[2]
DOC = ROOT / "docs/simulation/SOLVER_VERIFICATION.md"
X = x, y, z = sp.symbols("x y z", real=True)
LAM, MU, E, K = sp.symbols("lambda mu E k", positive=True)
NU = sp.symbols("nu", real=True)

# Quadratic tetrahedron in Chudware node order.
BARY = [1 - x - y - z, x, y, z]
EDGES = [(0, 1), (1, 2), (2, 0), (3, 0), (3, 2), (3, 1)]
SHAPE10 = [L * (2 * L - 1) for L in BARY] + [4 * BARY[a] * BARY[b] for a, b in EDGES]
GA, GB = (5 + 3 * sp.sqrt(5)) / 20, (5 - sp.sqrt(5)) / 20
RULE4 = [{v: GA if i == j else GB for i, v in enumerate(X, 1)} for j in range(4)]


def zero(expr) -> bool:
    return sp.simplify(expr) == 0


def tet_integral(p):
    """Exact integral of a polynomial over the unit tetrahedron."""
    f = sp.factorial
    return sum(c * f(i) * f(j) * f(k) / f(i + j + k + 3)
               for (i, j, k), c in sp.Poly(sp.expand(p), *X).terms())


def tet_rule(p):
    return sum(sp.sympify(p).subs(q) for q in RULE4) / 24


def body_force(u):
    """-div(sigma) of a displacement field, straight from the definitions."""
    g = sp.Matrix(3, 3, lambda i, j: sp.diff(u[i], X[j]))
    e = (g + g.T) / 2
    s = LAM * e.trace() * sp.eye(3) + 2 * MU * e
    return sp.Matrix([-sum(sp.diff(s[i, j], X[j]) for j in range(3)) for i in range(3)])


def lap(f):
    return sum(sp.diff(f, v, 2) for v in X)


def test_strain_energy_is_a_sum_of_two_squares():
    e = sp.Matrix(3, 3, lambda i, j: sp.Symbol(f"e{min(i, j)}{max(i, j)}", real=True))
    tr, dev = e.trace(), e - e.trace() / 3 * sp.eye(3)
    square = lambda m: sum(v**2 for v in m)
    energy = LAM * tr**2 + 2 * MU * square(e)
    assert zero(energy - ((LAM + 2 * MU / 3) * tr**2 + 2 * MU * square(dev)))
    assert zero(square(e) - tr**2 / 3 - square(dev))
    lam, mu = E * NU / ((1 + NU) * (1 - 2 * NU)), E / (2 * (1 + NU))
    assert zero(lam + 2 * mu / 3 - E / (3 * (1 - 2 * NU)))


def test_manufactured_elastic_fields_satisfy_equilibrium():
    a = sp.Matrix(sp.symbols("a1:4"))
    phi = sp.prod([sp.sin(sp.pi * v) for v in X])
    want = 3 * sp.pi**2 * MU * phi * a - (LAM + MU) * sp.hessian(phi, X) * a
    assert sp.simplify(body_force(phi * a) - want) == sp.zeros(3, 1)

    psi = sp.prod([sp.sin(sp.pi * v) ** 2 for v in X])
    u = sp.Matrix([sp.diff(psi, y), -sp.diff(psi, x), 0])
    assert zero(sum(sp.diff(u[i], X[i]) for i in range(3)))
    assert sp.simplify(body_force(u) + MU * u.applyfunc(lap)) == sp.zeros(3, 1)

    m = sp.Matrix(3, 3, sp.symbols("m1:10"))
    want = -(2 * MU * m[:, 0] + (LAM + MU) * (m[0, :].T + m.trace() * sp.Matrix([1, 0, 0])))
    assert sp.simplify(body_force(x * (m * sp.Matrix(X))) - want) == sp.zeros(3, 1)


def test_lame_cylinder_satisfies_equilibrium_and_boundary_pressure():
    r, a, b, p = sp.symbols("r a b p", positive=True)
    A, nu = p * a**2 / (b**2 - a**2), NU
    B = A * b**2
    u = ((1 - nu) * A * r + (1 + nu) * B / r) / E
    radial, hoop = A - B / r**2, A + B / r**2
    assert zero(sp.diff(radial, r) + (radial - hoop) / r)
    assert zero(sp.diff(u, r) - (radial - nu * hoop) / E)
    assert zero(u / r - (hoop - nu * radial) / E)
    assert zero(radial.subs(r, a) + p) and zero(radial.subs(r, b))


def test_four_point_rule_is_exact_to_degree_two_and_not_three():
    for i, j, k in itertools.product(range(3), repeat=3):
        if i + j + k <= 2:
            assert zero(tet_rule(x**i * y**j * z**k) - tet_integral(x**i * y**j * z**k))
    assert not zero(tet_rule(x**3) - tet_integral(x**3))


def test_curved_tet10_remainder_is_made_of_determinants_of_edge_bulges():
    """The rule's error on grad(f) . (grad(g) x grad(h)) depends only on 3x3 determinants of
    the bulges (mid-edge value minus chord average), so it is zero for straight elements and
    for elements bulged in a single direction."""
    def error(f, g, h):
        d = sp.expand(sp.Matrix(3, 3, lambda i, j: sp.diff((f, g, h)[i], X[j])).det())
        return sp.simplify(tet_rule(d) - tet_integral(d))

    bubbles = SHAPE10[4:]
    coef = {t: error(*(bubbles[i] for i in t)) for t in itertools.combinations(range(6), 3)}
    assert any(c != 0 for c in coef.values())
    # Three unrelated quadratics given by integer nodal values.
    values = [[3, -1, 4, 1, -5, 9, 2, -6, 5, 3], [2, 7, -1, 8, 2, -8, 1, 8, -2, 8],
              [-1, 6, 1, 8, 0, 3, -3, 9, 8, 8]]
    fields = [sum(v * n for v, n in zip(vals, SHAPE10)) for vals in values]
    bulge = [[vals[4 + m] - sp.Rational(vals[a] + vals[b], 2)
              for m, (a, b) in enumerate(EDGES)] for vals in values]
    predicted = sum(c * sp.Matrix(3, 3, lambda i, j: bulge[i][t[j]]).det()
                    for t, c in coef.items())
    assert error(*fields) != 0
    assert zero(error(*fields) - predicted)


def test_bernstein_coefficients_reproduce_the_jacobian_determinant():
    L = sp.symbols("L0:4")
    # Integer corner Jacobians: J = sum L_a J_a, columns are natural directions.
    seeds = [[2, 1, 0, 0, 3, 1, 1, 0, 2], [1, 0, 1, 2, 1, 0, 0, 1, 3],
             [3, 1, 1, 0, 2, 1, 1, 1, 1], [1, 2, 0, 1, 1, 1, 0, 0, 4]]
    corner = [sp.Matrix(3, 3, s) for s in seeds]
    det = sp.expand(sum((L[a] * corner[a] for a in range(4)), sp.zeros(3, 3)).det())
    total = 0
    for ijk in itertools.combinations_with_replacement(range(4), 3):
        mixed = [sp.Matrix.hstack(*(corner[a][:, c] for c, a in enumerate(perm))).det()
                 for perm in itertools.permutations(ijk)]
        count = len(set(itertools.permutations(ijk)))
        total += sp.Rational(sum(mixed), 6) * count * sp.prod([L[a] for a in ijk])
    assert sp.expand(total - det) == 0
    weights = sum(len(set(itertools.permutations(t))) * sp.prod([L[a] for a in t])
                  for t in itertools.combinations_with_replacement(range(4), 3))
    assert sp.expand(weights - sum(L) ** 3) == 0


def test_gauss_points_extrapolate_linear_and_trilinear_stress_exactly():
    v = sp.symbols("v0:4")
    g = [sum(v[j] * (GA if i == j else GB) for j in range(4)) for i in range(4)]
    for i in range(4):
        assert zero(sp.sqrt(5) * (g[i] - GB * sum(g)) - v[i])
    # Hexahedron: corners at +-1, Gauss points at +-1/sqrt(3).
    signs = list(itertools.product((-1, 1), repeat=3))
    for powers in itertools.product((0, 1), repeat=3):
        f = lambda q: sp.prod([c**n for c, n in zip(q, powers)])
        for corner in signs:
            value = sum(sp.prod([(1 + sp.sqrt(3) * a * b) / 2 for a, b in zip(corner, s)])
                        * f([sp.Integer(b) / sp.sqrt(3) for b in s]) for s in signs)
            assert zero(value - f(corner))


def test_reduced_strain_samples_leave_only_rigid_motion():
    """Rank of the strain samples: 30 - 6 for a straight tet10, 24 - 6 for a box hex8."""
    def rank(shape, points):
        rows = []
        for q in points:
            g = [[sp.diff(n, v).subs(q) for v in X] for n in shape]
            for i, j in ((0, 0), (1, 1), (2, 2), (0, 1), (1, 2), (0, 2)):
                row = []
                for dn in g:
                    c = [0, 0, 0]
                    c[i] += dn[j]
                    if i != j:
                        c[j] += dn[i]
                    row += c
                rows.append([float(t) for t in row])
        return np.linalg.matrix_rank(rows, tol=1e-9)

    signs = list(itertools.product((-1, 1), repeat=3))
    hex8 = [sp.prod([(1 + s * v) / 2 for s, v in zip(c, X)]) for c in signs]
    gauss8 = [{v: s / sp.sqrt(3) for s, v in zip(c, X)} for c in signs]
    assert rank(SHAPE10, RULE4) == 24
    assert rank(hex8, gauss8) == 18


def test_radial_return_lands_on_the_yield_surface():
    q, Y, H, eq = sp.symbols("q Y H eq", positive=True)
    d = (q - (Y + H * eq)) / (3 * MU + H)
    assert zero((q - 3 * MU * d) - (Y + H * (eq + d)))
    # Simple shear: q = sqrt(3) tau, and the engineering shear gains sqrt(3) per unit eq.
    tau = sp.symbols("tau", positive=True)
    p = (sp.sqrt(3) * tau - Y) / H
    trial = MU * (tau / MU + sp.sqrt(3) * p)  # trial shear stress from the exact strain
    step = (sp.sqrt(3) * trial - Y) / (3 * MU + H)
    assert zero(step - p)
    assert zero(trial - MU * sp.sqrt(3) * step - tau)


def test_heat_fields_and_backward_euler():
    a, g = sp.symbols("a g", positive=True)
    T = sp.cos(a * x) * sp.cosh(a * y)
    assert zero(lap(T + g * z))
    film = -K * sp.diff(T, x) - K * a * sp.tan(a) * T
    assert zero(film.subs(x, 1))
    t, lam, dt = sp.symbols("t lam dt", positive=True)
    T = sp.exp(-t) * sp.prod([sp.sin(sp.pi * v) for v in X])
    assert zero(sp.diff(T, t) - lap(T) / (3 * sp.pi**2))
    rate = sp.series(sp.log(1 / (1 + lam * dt)) / dt, dt, 0, 2).removeO()
    assert zero(rate - (-lam + lam**2 * dt / 2))


def test_eigenvalue_error_identity():
    # a(u,u) = l, a(uh,uh) = lh, (u,u) = (uh,uh) = 1, a(u,uh) = l (u,uh).
    l, lh, c = sp.symbols("l lh c", positive=True)
    energy_error, mass_error = l + lh - 2 * l * c, 2 - 2 * c
    assert zero(energy_error - l * mass_error - (lh - l))


def test_grid_convergence_estimate_is_exact_for_a_pure_power_law():
    r, s, h, p = sp.symbols("r s h p", positive=True)
    limit, c = sp.symbols("F C")
    f = lambda size: limit + c * size**p
    assert zero((f(r * h) - f(h)) / (r**p - 1) - (f(h) - limit))
    ratio = (f(s * r * h) - f(r * h)) / (f(r * h) - f(h))
    assert zero(ratio - r**p * (s**p - 1) / (r**p - 1))


def test_every_proof_cites_tests_that_exist():
    text = DOC.read_text(encoding="utf-8")
    cases, *others = (
        set(re.findall(r'TEST_CASE\("([^"]+)"\)', (ROOT / "core/tests" / name).read_text(encoding="utf-8")))
        for name in ("test_fea_verification.cpp", "test_fea_contact.cpp", "test_fea_plastic.cpp",
                     "test_modal.cpp", "test_supernodal_llt.cpp", "test_body_load.cpp", "test_animation_states.cpp",
                     "test_soft_supports.cpp", "test_mesh_shape.cpp"))
    algebra = set(re.findall(r"^def (test_\w+)", Path(__file__).read_text(encoding="utf-8"), re.M))
    cited_cases = set(re.findall(r"\[C\+\+\] `([^`]+)`", text))
    cited_algebra = set(re.findall(r"\[algebra\] `([^`]+)`", text))
    assert cases <= cited_cases  # every verification case backs a proof
    assert cited_cases <= cases.union(*others)
    assert cited_algebra == algebra - {"test_every_proof_cites_tests_that_exist"}
    proofs = re.findall(r"^### (P\d+)\..*?(?=^### |^## |\Z)", text, re.M | re.S)
    bodies = re.findall(r"^### P\d+\..*?(?=^### |^## |\Z)", text, re.M | re.S)
    assert proofs == [f"P{i}" for i in range(1, len(proofs) + 1)]
    for body in bodies:
        assert "**In plain words.**" in body and "**Checked by.**" in body, body[:60]
