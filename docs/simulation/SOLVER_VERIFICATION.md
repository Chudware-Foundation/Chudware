# Why the structural and thermal solvers can be trusted, and where they cannot

This document states what Chudware's finite element solvers assume, proves that the method
they use converges to the right answer, and links each proof to a test that checks the code.
It also says plainly what is **not** proven.

Three kinds of statement appear here. Keep them apart:

| Kind | What it means | Strength |
|---|---|---|
| **Proof** | A mathematical argument. If the assumptions hold, the conclusion holds. | Certain, given the assumptions |
| **Test** | The compiled solver was run and compared with the proof's prediction. | Strong evidence that the code does what the proof says. Not a proof of the code: a test covers the cases it runs |
| **Validation** | A real part was measured and compared with the result. | The only evidence that the *assumptions* fit your part. **Chudware has none registered yet** |

So the honest summary is: the method is proven, the code is tested against the proofs, and
your model of the real part is your responsibility to justify. Nothing here is a
certification; section 7 explains what would be.

Contents: [1. Assumptions](#1-the-assumptions-in-plain-language) ·
[2. Borrowed theorems](#2-theorems-we-use-without-proving) · [3. Proofs](#3-the-proofs) ·
[4. Results](#4-what-the-tests-measured) · [5. What is not proven](#5-what-is-not-proven) ·
[6. How to use this](#6-using-the-solvers-for-real-work) ·
[7. Certification](#7-getting-to-certified-engineering-work) · [8. Re-running](#8-re-running-the-evidence)

## 1. The assumptions, in plain language

Every proof below rests on these. If one is false for your part, the proofs still hold but
they are about a different part from yours.

| # | Assumption | In plain words | It fails when |
|---|---|---|---|
| A1 | Continuum | The material is a solid block with no gaps, layers or grains that matter at the size you care about. | Lattices, infill prints, composites modelled as solid, cracks |
| A2 | Equilibrium | Nothing accelerates: the forces on every small piece cancel. (Modal analysis replaces this with force = mass × acceleration.) | Impact, dropped parts, fast machinery |
| A3 | Small movement | The part barely changes shape, so forces can be balanced on the undeformed shape. | Thin flexible parts, large rotations, snap-fits |
| A4 | Hooke's law | Stress is proportional to strain, equally in every direction. Stiffness `E > 0`, Poisson ratio `−1 < ν < 1/2`. | Yielding (see P15), rubber, printed or rolled parts with a grain, creep, temperature-dependent properties |
| A5 | Supported | The supports stop the part from sliding or spinning freely. | A fixture that misses a direction. A free part is refused |
| A6 | Loads and supports are as drawn | The forces, fixed faces and material values entered are the real ones. | Very often. Usually the largest error in real work |
| A7 | The mesh fills the part | Elements fit together without gaps and are not folded inside out. | Folded elements are refused (P9). Faceting of curved faces shrinks with refinement |
| A8 | Smooth solution | The exact stress is finite and smooth. Needed only for the convergence *rates*. | Sharp internal corners, point loads, edges of a fixed face: the exact stress there is infinite, so no mesh converges |
| A9 | Fourier's law | Heat flows from hot to cold in proportion to the temperature slope, with constant `k > 0`; surface film coefficient `h ≥ 0`. | Radiation, boiling, properties that change with temperature |
| A10 | Exact arithmetic | The proofs ignore rounding. P17 deals with it separately. | Extremely ill-conditioned models |

## 2. Theorems we use without proving

These are textbook results. The proofs below are complete apart from them.

| # | Theorem | What it says |
|---|---|---|
| T1 | Divergence theorem | What flows out through the surface equals what is produced inside. |
| T2 | Korn's inequality | If the supports stop rigid motion, small strain everywhere means small movement everywhere. |
| T3 | Riesz representation | A stable linear problem has exactly one solution. |
| T4 | Bramble–Hilbert | Polynomials of degree `k` match a smooth function on elements of size `h` with error `C·h^(k+1)`, and its slope with error `C·h^k`. |
| T5 | Elliptic regularity | Smooth loads on a smooth or convex shape give smooth solutions. |
| T6 | Courant–Fischer | The `m`-th vibration eigenvalue is the smallest achievable maximum of (stiffness energy ÷ mass energy) over `m`-dimensional families of shapes. |
| T7 | Sylvester's law of inertia | Factoring a symmetric matrix reveals how many of its eigenvalues are negative. |

Sources: Ciarlet, *The Finite Element Method for Elliptic Problems* (1978); Strang and Fix,
*An Analysis of the Finite Element Method* (1973); Brenner and Scott, *The Mathematical
Theory of Finite Element Methods*; Simo and Hughes, *Computational Inelasticity* (1998).

## 3. The proofs

Notation: `u` is the exact displacement, `u_h` the computed one, `h` the element size, `k`
the element degree (tet4 and hex8: 1, tet10: 2). `ε(u)` is strain, `σ = C ε` is stress.
`a(u, v) = ∫ σ(u) : ε(v)` is the work the stresses of `u` do on the strains of `v`, and
`L(v)` is the work the loads do on `v`. The **energy norm** is `‖v‖_E = √a(v, v)`.

**Checked by** lines name two kinds of check. [C++] runs the compiled solver
([`test_fea_verification.cpp`](../../core/tests/test_fea_verification.cpp)). [algebra] has a
computer algebra system confirm the formulas used in the proof
([`test_solver_proofs.py`](../../services/sim/test_solver_proofs.py)). A test fails if a
proof here cites a check that does not exist.

### P1. Any strain stores positive energy

**In plain words.** You cannot deform the material for free, in any direction.

**Claim.** `ε : C ε ≥ c |ε|²` with `c = min(3K, 2μ) > 0`.

**Proof.**
1. Hooke's law (A4) gives `ε : C ε = λ (tr ε)² + 2μ |ε|²`.
2. Split strain into volume change and shape change: `ε = (tr ε / 3) I + e`, with `tr e = 0`.
3. Then `|ε|² = (tr ε)²/3 + |e|²`, because the two parts are perpendicular.
4. Substituting, `ε : C ε = K (tr ε)² + 2μ |e|²`, with `K = λ + 2μ/3 = E / (3(1 − 2ν))` and
   `μ = E / (2(1 + ν))`.
5. `E > 0` and `−1 < ν < 1/2` make both `K` and `μ` positive.
6. `K (tr ε)² = 3K · (tr ε)²/3`, so the sum is at least `min(3K, 2μ) · |ε|²`. ∎

As `ν → 1/2`, `K → ∞`. That is why nearly incompressible materials are difficult (section 4).

**Checked by.** [algebra] `test_strain_energy_is_a_sum_of_two_squares`

### P2. "Forces balance everywhere" equals "work balances for every small movement"

**In plain words.** The solver works with energy, not with forces at points. Nothing is lost.

**Claim.** For smooth `u`: `−div σ(u) = f` inside with `σ n = t` on loaded faces, if and only
if `a(u, v) = L(v) = ∫ f·v + ∫ t·v` for every movement `v` that respects the supports.

**Proof.**
1. (⇒) Multiply `−div σ = f` by `v` and integrate over the part.
2. T1 gives `−∫ div σ · v = ∫ σ : ∇v − ∫ σ n · v`.
3. `σ` is symmetric, so `σ : ∇v = σ : ε(v)`. On supports `v = 0`; on loaded faces `σ n = t`.
   The result is `a(u, v) = L(v)`.
4. (⇐) Run steps 3 to 1 backwards: `∫ (−div σ − f)·v + ∫ (σ n − t)·v = 0` for every `v`.
5. If `−div σ − f` were non-zero at some point, a `v` that is a small bump there would make
   the integral non-zero. So it is zero everywhere, and the same argument on the surface
   gives `σ n = t`. ∎

Exchanging the roles of two loads changes nothing, because `a(u, v) = a(v, u)`: load 1 does
the same work through movement 2 as load 2 through movement 1 (Maxwell–Betti).

**Checked by.** [C++] `elasticity: Maxwell-Betti reciprocity holds`
[algebra] `test_manufactured_elastic_fields_satisfy_equilibrium`

### P3. There is exactly one right answer

**In plain words.** A supported part has one deformed shape, not several and not none.

**Proof.**
1. P1 gives `a(v, v) ≥ c ∫ |ε(v)|²`.
2. T2 with A5 gives `∫ |ε(v)|² ≥ c' (∫ |v|² + ∫ |∇v|²)`.
3. So `a` behaves as a squared length: positive for every `v ≠ 0`. T3 then gives exactly one
   `u` with `a(u, v) = L(v)` for all `v`.
4. Directly: if `u₁` and `u₂` both solve it, `a(u₁ − u₂, v) = 0` for all `v`. Choose
   `v = u₁ − u₂`; then its energy is zero, so it is zero. ∎

**Checked by.** [algebra] `test_strain_energy_is_a_sum_of_two_squares`
(step 1; the rest needs only T2 and T3)

### P4. The computer's equations also have exactly one solution

**In plain words.** The matrix the solver factors cannot secretly allow a floppy motion.

**Claim.** On straight tetrahedra and box-shaped hexahedra, `K` is symmetric positive definite.

**Proof.**
1. For a nodal vector `U` with movement `v`, `Uᵀ K U` is a sum over integration points of
   (positive weight) × (`ε : C ε`). By P1 it is ≥ 0, and it is zero only if the strain is
   zero at every integration point.
2. *tet4*: the strain is constant, so one point decides it.
3. *tet10*: the strain is linear in position. A linear function that is zero at the four
   corners of a tetrahedron (the integration points form one) is zero everywhere.
4. *hex8* box: `∂u/∂x` contains only `1, y, z, yz`, which its values at 2×2 points determine,
   so it is zero everywhere. The same holds for `∂v/∂y` and `∂w/∂z`. Then `u` depends only on
   `y, z`, and so on, and each shear strain is linear in one variable and zero at two values
   of it, so it is zero.
5. Zero strain everywhere is a rigid motion. A connected, supported mesh (A5) allows none. So
   `Uᵀ K U = 0` only for `U = 0`. ∎

For distorted hexahedra and curved tetrahedra this argument does not apply. There the solver
relies on the factorisation, which hits a non-positive pivot if `K` is not positive definite.
Mesh pieces that reach no support are refused before the solve.

**Checked by.** [algebra] `test_reduced_strain_samples_leave_only_rigid_motion`

### P5. The solver finds the best answer its mesh can represent

**In plain words.** No other displacement on that mesh is closer to the truth, measured in
energy. The only way to do better is a better mesh.

**Proof.**
1. The exact solution satisfies `a(u, v) = L(v)` for all `v`; the computed one satisfies
   `a(u_h, v) = L(v)` for all mesh movements `v`. Subtract: `a(u − u_h, v) = 0`.
   The error is perpendicular to everything the mesh can do.
2. Take any mesh displacement `w`. Write `u − w = (u − u_h) + (u_h − w)`. The second part is a
   mesh displacement, so by step 1 Pythagoras applies:
   `‖u − w‖_E² = ‖u − u_h‖_E² + ‖u_h − w‖_E²`.
3. Hence `‖u − u_h‖_E ≤ ‖u − w‖_E` for every `w`. ∎
4. With `w = 0`: `‖u_h‖_E² = ‖u‖_E² − ‖u − u_h‖_E²`. **The computed strain energy is never too
   high.** Under loads and fixed supports the mesh is always too stiff, so a coarse mesh
   *under*-predicts overall movement. That is unsafe if you do not refine.

This needs exact integration, which straight tetrahedra have (P8).

**Checked by.** [C++] `elasticity: manufactured solution converges at the theoretical order`
(it compares both sides of step 4 to 0.1 %)

### P6. Finer meshes converge, at a known speed

**In plain words.** Halve the element size and the displacement error drops 4× for linear
elements and 8× for tet10. Stress error drops 2× and 4×. Code with a mistake in it almost
never hits these numbers, which is why they are the main test.

**Claim.** With A8: `‖u − u_h‖_E ≤ C h^k`. With T5 as well: `(∫|u − u_h|²)^½ ≤ C h^(k+1)`.

**Proof.**
1. Choose `w` in P5 as the polynomial interpolant of `u`. T4 bounds the error of its slope by
   `C h^k`, and strain is made of slopes. That is the first claim.
2. Let `e = u − u_h`. Let `z` be the displacement the part would have if loaded by `e` itself:
   `a(v, z) = ∫ e·v` for all `v`.
3. Put `v = e`: `∫ |e|² = a(e, z) = a(e, z − z_h)` for any mesh function `z_h`, by P5 step 1.
4. So `∫ |e|² ≤ ‖e‖_E ‖z − z_h‖_E`. The first factor is at most `C h^k`. T5 says `z` is
   smooth, so T4 makes the second at most `C h (∫|e|²)^½`.
5. Divide by `(∫|e|²)^½`: the error is at most `C h^(k+1)`. ∎

**Limit.** At a sharp internal corner the stress behaves as `r^(α−1)` with `α < 1`. A8 fails and
uniform refinement converges only as `h^α`, whatever the element. The peak stress there grows
for ever and means nothing.

**Checked by.** [C++] `elasticity: manufactured solution converges at the theoretical order`
[C++] `elasticity: pressurised cylinder converges to the Lame solution`
[C++] `elasticity: near-incompressible tet10 keeps converging where tet4 locks`
[C++] `benchmark: NAFEMS LE1 and LE10 stresses at point D`
[algebra] `test_manufactured_elastic_fields_satisfy_equilibrium`
[algebra] `test_lame_cylinder_satisfies_equilibrium_and_boundary_pressure`

### P7. Simple states are reproduced exactly

**In plain words.** If the true answer is something the mesh can represent, the solver returns
it to the last digits, on any mesh, however irregular.

**Proof.**
1. If `u` is itself a mesh displacement, take `w = u` in P5: `‖u − u_h‖_E ≤ 0`, so `u_h = u`.
2. *Constant strain*, `u = G x + c`: shape functions satisfy `Σ N_i = 1` and `Σ N_i x_i = x`,
   so `Σ N_i (G x_i + c) = G x + c`. Every element here contains it.
3. *Quadratic fields*: a straight tet10 contains every quadratic, so it reproduces them too. ∎

**Exception, proven in P8.** P5 needs exact integration. A tet10 with curved edges is
integrated approximately, so it reproduces constant strain only approximately.

**Checked by.** [C++] `elasticity: distorted patches reproduce every constant strain exactly`
[C++] `elasticity: tet10 reproduces a quadratic field exactly on affine elements`
[C++] `elasticity: curved tet10 patch error vanishes at the element's order`

### P8. The integration rules are accurate enough

**In plain words.** The solver adds up stiffness at a few points per element. That is exact for
straight tetrahedra. For curved ones it is slightly off, by an amount that fades faster than the
error already present.

**Proof.**
1. The 4-point rule integrates every polynomial of degree ≤ 2 exactly: checking the ten
   monomials `1, x, …, z²` is enough, because integration is linear.
2. *Straight tet10*: strain is linear, so stiffness is quadratic. Exact.
3. *hex8* force from constant stress: each integrand has degree ≤ 2 in each variable, and the
   2-point rule per direction is exact to degree 3. Exact, even when distorted.
4. *Curved tet10*: the same integrand is `det[∇N, ∇x_a, ∇x_b]`, a cubic. The 4-point rule is
   not exact for cubics.
5. Write each quadratic as its straight-line part plus a **bulge** at each mid-edge node (the
   node's value minus the average of its two corners). The straight parts contribute degree
   ≤ 2, integrated exactly. What is left is a sum of 3×3 determinants whose rows are the
   bulges of `N`, `x_a` and `x_b`.
6. If the element is straight, or all its edges bulge in the same direction, those rows are
   zero or proportional and the remainder is zero.
7. Otherwise two of the rows are bulges of the geometry. A smooth surface bulges by `O(h²)`
   over an edge of length `h`, so the remainder is `O(h⁴)` against element forces of `O(h²)`: a
   relative `O(h²)`, no slower than tet10's own strain error. The rate in P6 survives. ∎

**Checked by.** [algebra] `test_four_point_rule_is_exact_to_degree_two_and_not_three`
[algebra] `test_curved_tet10_remainder_is_made_of_determinants_of_edge_bulges`
[C++] `elasticity: curved tet10 patch error vanishes at the element's order`

### P9. An accepted element is never folded

**In plain words.** A folded element counts some volume as negative and produces nonsense. The
solver proves, not samples, that this does not happen in any tet10 it accepts.

**Proof.**
1. A tet10's shape derivative is linear in the corner weights: `J = Σ L_a J_a`, `L_a ≥ 0`,
   `Σ L_a = 1`.
2. A determinant is linear in each column, so `det J = Σ_{a,b,c} L_a L_b L_c D_abc`, where
   `D_abc` takes column 1 from `J_a`, column 2 from `J_b`, column 3 from `J_c`.
3. Collect equal products. `det J` becomes 20 averages of the `D_abc`, each multiplied by a
   weight that is ≥ 0, and the weights add up to `(Σ L_a)³ = 1`.
4. So `det J` at every point is a weighted average of those 20 numbers. If all 20 are positive,
   `det J > 0` everywhere in the element. ∎

The test is one-sided: a badly curved but valid element may be refused; a folded one never
passes. It covers each element by itself, not two elements overlapping each other.

This proof exposed a real defect. The static, thermal and modal solvers used to check `det J` only at
their four integration points, and accepted elements folded near an edge.

**Checked by.** [C++] `elements folded between their integration points are refused`
[algebra] `test_bernstein_coefficients_reproduce_the_jacobian_determinant`

### P10. Stress at the surface is extrapolated correctly

**In plain words.** Stress is computed inside elements, but bending peaks at the surface.
Averaging inside values under-reads the peak, which is unsafe.

**Proof.**
1. *tet10*: stress in a straight element is linear, `s = Σ L_a s_a`. The value at integration
   point `i` is `g_i = α s_i + β (Σ s − s_i)`, `α = (5 + 3√5)/20`, `β = (5 − √5)/20`.
2. `α + 3β = 1`, so `Σ g = Σ s`, and `s_i = (g_i − β Σ g)/(α − β) = √5 (g_i − β Σ g)`. Exact.
3. *hex8*: the eight points sit at `±1/√3`. In coordinates scaled by `√3` they are at `±1` and
   the corners are at `±√3`, so the ordinary trilinear formula evaluated at `√3` recovers every
   trilinear field exactly. ∎
4. *tet4* has one constant stress per element. There is nothing to extrapolate, so it reads the
   surface low by an amount proportional to `h`.

This proof also exposed a defect: hex8 stress was averaged over the element.

**Checked by.** [C++] `elasticity: extreme-fibre bending stress converges`
[C++] `elasticity: tet10 reproduces a quadratic field exactly on affine elements`
[algebra] `test_gauss_points_extrapolate_linear_and_trilinear_stress_exactly`

### P11. Steady temperature has the same guarantees

**In plain words.** Heat flow is the same mathematics with one number per point, not three.

**Proof.**
1. Heat balance `−div(k ∇T) = q`, with inflow `q_s` on heated faces and
   `−k ∂T/∂n = h (T − T∞)` on convecting faces, becomes, as in P2,
   `∫ k ∇T·∇v + ∫ h T v = ∫ q v + ∫ q_s v + ∫ h T∞ v`.
2. The left side with `v = T` is `∫ k |∇T|² + ∫ h T² ≥ 0`. It is zero only if `T` is constant,
   and then a fixed temperature or a convecting face forces that constant to be zero.
3. So P3 to P7 apply word for word: one solution, best on its mesh, error `O(h^(k+1))`. ∎

With no fixed temperature and no convection, step 2 fails: temperature is undetermined, and
the solver refuses.

**Checked by.** [C++] `thermal: harmonic fields with film and flux boundaries converge at order k+1`
[algebra] `test_heat_fields_and_backward_euler`

### P12. Time stepping never blows up

**In plain words.** Any time step gives a stable answer. A large one gives an inaccurate one,
which cools or heats too slowly.

**Proof.**
1. Each step solves `(M/Δt + K) Tⁿ⁺¹ = M/Δt Tⁿ + F`, with `M` and `K` symmetric and `M` positive.
2. Split `T` into the shapes that satisfy `K φ = λ M φ`, with `λ ≥ 0`. Each evolves by itself.
3. Measured from the steady state, each shape is multiplied per step by `1/(1 + λΔt)`, which
   lies in `(0, 1]`. It never grows and never changes sign. Stable for every `Δt`.
4. The exact factor is `e^(−λΔt)`. Since `e^x ≥ 1 + x`, the computed factor is never smaller:
   the numerical transient always lags.
5. The computed decay rate is `λ − λ²Δt/2 + …`, so the error is proportional to `Δt`. ∎

Step 3 is about each shape, not each node: near a sudden change a coarse mesh can still
overshoot locally. Lumped capacitance (the default) makes that rarer but reduces tet10 to
second order in `h`.

**Checked by.** [C++] `thermal transient: decaying eigenmode converges in space and time together`
[algebra] `test_heat_fields_and_backward_euler`

### P13. Natural frequencies are never under-predicted by the mesh

**In plain words.** A coarse mesh reports frequencies that are too high. That is unsafe when you
need to stay above an excitation frequency.

**Proof.**
1. By T6 the `m`-th eigenvalue is a minimum over all families of `m` shapes. The mesh offers
   only some of them. A minimum over fewer choices cannot be smaller: `λ_h ≥ λ`.
2. For how much larger, scale both mode shapes to unit mass and let `c` be their overlap. Then
   `‖u − u_h‖_E² = λ + λ_h − 2λc` and `‖u − u_h‖_M² = 2 − 2c`.
3. Subtract: `λ_h − λ = ‖u − u_h‖_E² − λ ‖u − u_h‖_M² ≤ ‖u − u_h‖_E²`.
4. The right side is `O(h^(2k))`, by the eigenvalue version of P6. Frequency is `√λ/2π`, so it
   has the same order. ∎

This needs exact integration (straight elements) and consistent mass, which the solver uses.

**Shaking the supports.** Vibration response uses the same modes. Let the supports move with
acceleration `a(t)` along the unit rigid motion `r`.
1. Write the motion as support motion plus relative motion `v`. Then `M v″ + C v′ + K v = −M r a`.
2. Put `v = Σ φ_i q_i`. Modes are orthogonal, so each `q_i` obeys its own equation,
   `q_i″ + 2ζω_i q_i′ + ω_i² q_i = −Γ_i a`, with `Γ_i = φ_iᵀM r / φ_iᵀM φ_i`.
3. For `a = A e^{iωt}` and `ρ = ω/ω_i`, the total acceleration at a point is
   `A (r + Σ Γ_i φ_i ρ² / (1 − ρ² + 2iζρ))`. The terms are complex: they must be added with their
   phases, not as magnitudes. ∎

`Γ_i` must use the full mass matrix `M`, supported nodes included. Guessing it from nodal averages
gave answers up to four times wrong, depending on how the mesh was graded (section 4).

**Checked by.** [C++] `modal: exact 3-D axial mode converges from above at order 2k`
[C++] `modal: base-motion participation is exact on unevenly refined meshes`
[algebra] `test_eigenvalue_error_identity`

### P14. The buckling load is the first one that makes the part unstable

**In plain words.** Below the reported factor the perfect part springs back; at it, it does not.

**Proof.**
1. Scaling the reference load by `s` changes the stiffness to `K + s G`, where `G` comes from
   the reference stresses. The part is stable while `φᵀ(K + sG)φ > 0` for every shape `φ`.
2. Solve `G φ = μ K φ`. `K` is positive definite (P4), so all `μ` are real; let `μ₁` be the
   smallest. Then `φᵀGφ ≥ μ₁ φᵀKφ`, with equality for its shape.
3. So `φᵀ(K + sG)φ ≥ (1 + s μ₁) φᵀKφ`. For `μ₁ < 0` this is positive exactly while
   `s < −1/μ₁`. That is the reported factor. If `μ₁ ≥ 0`, no load of that sign buckles it.
4. T7 on `G + εK` counts every `μ < −ε`, so the solver knows how many modes lie below its
   search limit and does not depend on the iteration finding them by luck. ∎

**Limit.** This is the perfect part. Real ones have dents and eccentricity and buckle earlier,
thin shells sometimes at a fraction of this load. Use a design-code knockdown factor.

**Checked by.** [C++] `buckling: column load converges from above to the shear-corrected Euler load`

### P15. The yielding law is solved exactly at each point

**In plain words.** When metal yields, the solver puts the stress exactly on the yield limit.

**Proof.**
1. Assume the step is elastic. This gives a trial von Mises stress `q` and a yield limit
   `Y + H p`, where `p` is the plastic strain so far. If `q ≤ Y + H p` it was elastic. Done.
2. Otherwise plastic flow `Δ` follows the shape-changing stress direction and lowers von Mises
   stress by `3μΔ`; volume is unchanged.
3. The stress must land on the new limit: `q − 3μΔ = Y + H (p + Δ)`.
4. That is linear, so `Δ = (q − Y − H p)/(3μ + H)`. The denominator is positive for `H ≥ 0`, so
   there is exactly one answer, and it is positive because `q > Y + H p`. ∎

Exact when the load keeps its direction. If the direction turns during a load step, each step
has an error that shrinks with step size: check the result against more increments.

**Checked by.** [C++] `plasticity: simple shear matches the exact J2 hardening solution`
[algebra] `test_radial_return_lands_on_the_yield_surface`

### P16. A settled contact solution is the right one for its springs

**In plain words.** Contact is modelled with stiff springs that push but never pull. If the
solver settles on which springs touch, that is the only correct choice. The springs let parts
sink into each other by a small, known amount.

**Proof.**
1. For a pair with gap `g(u)`, add the energy `½ κ min(g, 0)²`: nothing when open, a spring of
   stiffness `κ` when overlapping.
2. Total energy `½ UᵀKU − FᵀU + ½ κ Σ min(g, 0)²` is convex, because each term is, and strictly
   so if every body is supported (P4). It has exactly one minimum.
3. Its slope is zero there: `K U + κ Σ_{g<0} g ∇g = F`. Those are the solver's equations when
   the active pairs are exactly the overlapping ones. So a settled set gives *the* minimum.
4. Each spring carries `κ |g|`, so the overlap is force ÷ `κ`: for the same force it halves when `κ` doubles. ∎

The solver accepts "settled" within a small band (0.1 % of the interface element size and
0.01 % of the load), so step 3 holds to that band. A body held only by contact needs enough
touching pairs for step 2; the solver refuses a separated body. Friction is not modelled.

**Reported pressure** is force ÷ area, and the area is where care is needed. On a tet10 face a
uniform pressure loads only the three mid-edge nodes, a third each, and the corners not at all
(integrate the quadratic shape functions over a flat triangle). So mid-edge nodes own a third of
the face each. The peak is averaged over 1.5 element sizes, because a single node's force is
noise at the mesh scale. Section 4 compares it with Hertz's exact solution for a sphere.

**Checked by.** [C++] `contact: pressure under a sphere approaches the Hertz solution`
[algebra] `test_strain_energy_is_a_sum_of_two_squares`
(step 2 rests on P1; contact behaviour itself is covered by
[`test_fea_contact.cpp`](../../core/tests/test_fea_contact.cpp))

### P17. Rounding error is small, and balance does not mean accuracy

**In plain words.** The computer solves its equations to many digits. That tells you nothing
about whether the mesh is fine enough.

**Proof.**
1. Let `Û` be the computed solution and `r = F − K Û` what is left over. Then
   `U − Û = K⁻¹ r`, so `‖U − Û‖ ≤ ‖K⁻¹‖ ‖r‖`. Since `‖F‖ ≤ ‖K‖ ‖U‖`:
   `‖U − Û‖/‖U‖ ≤ κ(K) · ‖r‖/‖F‖`, with `κ` the condition number.
2. Rigid translation is a mesh movement with zero strain. Put it into `a(u_h, v) = L(v)`,
   counting support reactions as loads: loads + reactions = 0 **on every mesh**, coarse or fine. ∎

So a tiny `equilibrium_error_pct` shows that the equations were solved and no load was lost. It
is **not** evidence of an accurate stress. Only refinement is (P18).

**Checked by.** [C++] `elasticity: distorted patches reproduce every constant strain exactly`
(agreement to 10 digits bounds the rounding error directly)

### P18. How to put an error bar on your own result

**In plain words.** On a real part you do not know the exact answer. Solve on three meshes: how
fast the answer settles tells you how far it still has to go.

**Proof.**
1. By P6 the computed value behaves as `f(h) = F + C h^p` once the mesh is fine enough.
2. Two meshes with size ratio `r`: `f(rh) − f(h) = C h^p (r^p − 1)`. So the error left on the
   finer one is `f(h) − F = (f(rh) − f(h)) / (r^p − 1)`.
3. A third mesh, with ratio `s`, gives `p` from
   `(f(srh) − f(rh)) / (f(rh) − f(h)) = r^p (s^p − 1)/(r^p − 1)`, which increases with `p` and so
   has at most one answer. ∎
4. Real results follow step 1 only roughly, so the estimate is multiplied by a safety factor:
   1.25 when three meshes measure `p`, and 3 when `p` has to be assumed. This is Roache's **Grid
   Convergence Index** (GCI). The factors are experience, not a proof.

`run_fea_convergence` reports it as `discretization_uncertainty.gci_pct`, and says `converged`
only if that band is inside the tolerance. It is an estimate of **mesh** error alone.

**Checked by.** [algebra] `test_grid_convergence_estimate_is_exact_for_a_pure_power_law`
(the tool itself: `test_cad_sim_tools.py`)

## 4. What the tests measured

"Order" is the measured `p` in error ∝ `h^p`. The **manufactured solution** method picks a smooth
displacement, works out by hand the load that causes it, gives the solver only the load, and
compares. Meshes, shape functions, integration and loads in the test are written separately
from the solver.

| Check | tet4 (theory) | hex8 (theory) | tet10 (theory) |
|---|---|---|---|
| Displacement order, straight mesh | 1.95 (2) | 2.00 (2) | 3.07 (3) |
| Displacement order, distorted mesh | 1.95 (2) | 1.99 (2) | 3.07 (3) |
| Strain energy norm order, straight | 0.99 (1) | 1.00 (1) | 1.94 (2) |
| Strain energy norm order, distorted | 0.99 (1) | 1.00 (1) | 1.93 (2) |
| Nodal stress order, distorted | 1.50 | 1.44 | 1.89 |
| Temperature order (film / flux) | 1.97 / 1.96 (2) | – | 2.81 / 2.82 (3) |
| Transient order (consistent / lumped) | 1.88 / 2.00 (2) | – | 3.09 / 2.10 (3 / 2) |
| Frequency order | 1.99 (2) | – | 3.80 (4) |
| Peak bending stress error, 4 elements deep | **−31.6 %** | −3.0 % | 0.00 % |
| Peak bending stress error, 8 elements deep | **−13.1 %** | −0.8 % | 0.00 % |

| Reference problem | Result |
|---|---|
| Pressurised thick cylinder (Lamé), tet10 | displacement error 0.004 %, order 2.81; stress 0.29 %, order 1.97 |
| NAFEMS LE1, elliptic membrane, target 92.7 MPa | 93.88 MPa (+1.3 %) |
| NAFEMS LE10, thick plate, target −5.38 MPa | −5.44 MPa (+1.1 %) |
| Column buckling, against Euler with shear correction | −0.11 % |
| Constant strain on curved tet10 (P8) | energy error 0.014 % coarse, 0.0005 % fine, order 2.67 |

The NAFEMS geometry, supports, loads, material and targets match the published statements of
[LE1](https://help.autodesk.com/cloudhelp/ENU/Fusion-Simulate/files/GUID-D258911F-A85E-44C3-A510-74585BA992A2.htm)
and [LE10](https://www.seamplex.com/fino/cases/012-nafems-le10). Those are other vendors' copies;
the NAFEMS originals were not available.

**Contact against Hertz.** A shallow sphere pressed on a block, elements 0.4 to 0.85 of the contact
radius. Peak pressure error, with the contact force balancing the load:

| Element | Equal meshes | Sphere finer | Block finer |
|---|---|---|---|
| tet4 | +5.4 % | −0.6 % | +3.0 % |
| tet10 | −10.7 % | −0.9 % | +0.7 % |

**Against other programs and independent solutions.** The CalculiX, waveguide, pipe and laminate rows
re-run in [`test_independent_references.py`](../../services/sim/test_independent_references.py) (one
part for CalculiX), circuits in [`test_spice_netlist.cpp`](../../core/tests/test_spice_netlist.cpp),
fatigue in [`test_fatigue.cpp`](../../core/tests/test_fatigue.cpp), and vibration in
[`test_vibration.py`](../../services/sim/test_vibration.py). The composite strip was measured once.

| Solver | Reference | Largest difference |
|---|---|---|
| Static, tet10 | CalculiX, same mesh, three parts | displacement 0.00003 %; stress 0.3 to 1.1 % rms of the peak |
| Modal, tet10 | CalculiX, same mesh, three parts, six modes | 0.004 % |
| Vibration of a shaken beam | Closed form, three gradings | 0.5 % |
| Fatigue, five mean-stress rules | Hand calculation | none to 6 digits |
| Circuits: operating points | ngspice 47 | 0.01 % |
| Circuits: frequency response | ngspice 47 | below 0.01 % |
| Circuits: switching | ngspice 47 | error falls about 4 times per halved time step; slower where a diode has series resistance |
| Waveguide cutoffs, 160 cells | Analytic, first 8 modes | rectangular 0.014 %, circular 0.36 % |
| Looped pipe network | Separate solution of the same equations | 0.005 m³/h, 0.02 kPa |
| Laminate stiffness and strain | Separate derivation, unsymmetric four-ply | none to 12 digits |
| 3-D composite strip | Beam theory with layered shear | 16, 5 and 1.4 % on three finer meshes |
| OpenFOAM drag, sphere at Re 10 000 | Experiment, about 0.47 | 0.33, 0.38, 0.53 on three finer meshes: 30 % low to 12 % high, not settled |
| OpenFOAM drag, cube at Re 10 000 | Experiment, about 1.05 | 1.70, 1.74, 1.71: 61 to 66 % high, and refining does not help |

At a single hot spot two programs can differ much more than the rms figure: on one bracket the peak
was 35.0 MPa here and 29.3 in CalculiX. Refining the mesh gave 32 to 35.

**Nearly incompressible material.** Displacement error with the same number of nodes:

| Poisson ratio | 0.30 | 0.45 | 0.49 | 0.499 |
|---|---|---|---|---|
| tet4 | 6.3 % | 12.1 % | 31.1 % | **76.9 %** |
| tet10 | 1.0 % | 1.7 % | 3.8 % | 7.3 % |

**Defects found by this work and fixed:** folded tet10 elements accepted by the static and thermal
solvers (P9); hex8 surface stress under-read by 13 to 27 % in bending (P10); a convergence
verdict that two nearly equal meshes could satisfy (P18); no warning about tet4 with nearly
incompressible material; and a cylinder benchmark that compared total movement with a formula
for radial movement (it read 3.1 % and now reads 1.2 %, on a cylinder with one clamped end).

Found in the second round, and fixed:

| Where | What was wrong |
|---|---|
| Vibration response | Up to 4 times wrong, depending on mesh grading |
| Contact pressure | Between 68 % low and 93 % high with tet10 |
| Modal | Accepted folded tet10 elements |
| Fatigue | A load cycled −1 to 0 got no mean-stress penalty, though it is the same cycle as 0 to 1 |
| Large models, Linux | A factor past 2³¹ entries (about 1.4 million unknowns in a solid) crashed the program |
| Circuits | Zener breakdown, transistor gain effects, PNP and PMOS polarity, body diodes and junction capacitance were missing or wrong. Errors ranged from 10 % to several times the right value |
| Airflow | OpenFOAM drag was described as "trustworthy" and within 10 to 15 % of experiment. It is not |

## 5. What is not proven

- **The code itself.** Matching the theoretical order on the cases above makes a remaining error in
  those code paths unlikely. It does not exclude one. The tests call the solver kernels directly;
  meshing, face selection and unit conversion are covered by other tests, not by these proofs.
- **Your inputs** (A6) and whether A1 to A5 describe your part.
- **Peak stress at sharp corners, point loads and fixture edges** (A8). It has no finite value.
- **Fatigue life.** The formulas are checked; the material curves they use have large scatter.
- **Real buckling loads**, which imperfections lower (P14).

How far each solver can be relied on today:

| Solver | Evidence | Use |
|---|---|---|
| Static, tet10 | P1 to P10, exact orders, published benchmarks, CalculiX | Design work, with a convergence study and a hand check |
| Static, tet4 | Same proofs; converges slowly | Quick looks. Do not size a part in bending with it |
| Steady and transient heat | P11, P12, exact orders | Design work within A9 |
| Modal | P13, exact orders, CalculiX | Design work; coarse meshes read high |
| Vibration response | P13, shaken-beam closed form | Design work. Include enough modes, and use measured damping |
| Fatigue | Mean-stress rules checked by hand | Screening. Mean stress is taken as tensile everywhere |
| Linear buckling | P14, one column benchmark | With a knockdown factor |
| Plasticity | P15, bar and shear exact solutions | With care; check load increments |
| Contact, no friction | P16, force balance, Hertz | Load paths. Peak pressure was within 11 % with elements smaller than the contact radius; refine until it settles |
| Pipe flow | Compared with correlations only: straight pipe 2 to 10 % low, one 90° bend loss 65 % high | Estimates. Use published loss data for sizing |
| External airflow (LBM) | Sphere drag 23 % high; viscosity is limited, so the real Reynolds number is not reached | Comparing shapes only. Not for drag or lift values |
| OpenFOAM external airflow | Sphere and cube against experiment, section 4 | Comparing shapes. Drag of blunt shapes is wrong by tens of percent; streamlined shapes not measured |
| Circuits (SPICE) | ngspice, section 4 | Design work for the models in the [circuit contract](../../contracts/ecad/sim.md). The time step is yours and is not adapted: halve it and compare. A warning lists model parameters that were ignored |
| Waveguide modes | Analytic cutoffs | Rectangular guides, design work. Round guides need 160 cells or more |
| Other electromagnetics (antennas, driven, time domain) | Not examined in this work | See their own tests |
| Piping networks | Separate solution of a looped network | Design work; fitting losses depend on the K values you choose |
| Composite layup | Separate derivation | Stiffness and ply stress, design work with your own material data. The built-in cards are illustrative |
| 3-D composites | Beam theory, one case; delamination by exact cases in its own tests | With a convergence study: one element per ply was 16 % too stiff |
| Topology optimisation | Only its own tests: gradients against finite differences, closed-form optima | Finding shapes. Re-analyse the final part with tet10 |

## 6. Using the solvers for real work

1. Use **tet10** (`mesh_order=2`, the default for static studies). Contact studies default to tet4:
   ask for tet10. For `ν ≥ 0.45`, tet10 is required.
2. Run `run_fea_convergence` with three sizes, each at least 1.3 times finer, monitoring a point
   that is **not** a sharp corner. Quote the result with its `gci_pct`.
3. Compare with a hand calculation. If they differ by more than you can explain, neither is right yet.
4. Read `reactions`: the total must match the load you meant to apply (P17).
5. Apply the safety factor from the design code for your industry. The error bar covers the
   mesh, not the load, the material or the workmanship.
6. Where failure could hurt someone: solve it again with an independent program (the CalculiX
   route exists), test a physical part, and have a licensed engineer review it.

## 7. Getting to certified engineering work

**There is no certificate to obtain for FEA software.** We found no body that certifies an FEA
program as a product. What exists is a chain of responsibility: the program is *verified*, each kind of
model is *validated* by measurement, and a qualified person or authority accepts the *analysis*.

| Route | What it covers | What it needs |
|---|---|---|
| [NAFEMS](https://www.nafems.org/publications/code-verification/) | Benchmarks, which vendors run themselves. Its professional certification is for people | Run more of the benchmark set. Consider certification for the analyst |
| [ASME VVUQ standards](https://www.asme.org/codes-standards/vvuq-standards) | V&V 10 (solid mechanics), V&V 20 (fluids and heat), V&V 40 (medical devices): a process, no software certificate | Buy V&V 10 and map this document and a validation plan to it |
| ISO 9001, with NAFEMS QSS 001 for simulation | An accredited registrar certifies the *organisation's* quality system | Controlled procedures, records, training, audits |
| Licensed engineer (PE, CEng or local equivalent) | The person takes legal responsibility for a specific design | Your calculation package. Required by law for many structures |
| Aviation | Secondary sources say the authority approves data for a specific project and the applicant carries the validation burden. **Confirm with your authority**; the FAA page could not be read for this document | Agree the method before testing; correlate with tests |
| [NASA-STD-7009B](https://standards.nasa.gov/standard/nasa/nasa-std-7009) | Credibility of models; acceptance is set by each programme | A credibility assessment per use |
| [US NRC RG 1.231](https://www.govinfo.gov/content/pkg/FR-2016-12-29/html/2016-31603.htm) | Accepting commercial design and analysis programs for nuclear safety work | A dedication process by the user, under a nuclear quality programme |

Recommended order:

1. **Done here:** code verification for structures, heat, vibration and circuits.
2. **Next, and most valuable:** measure something. One strain-gauged bracket and one heated plate,
   with predictions written down *before* the test and measurement uncertainty stated. Without
   this no reviewer can accept the solver for your use.
3. Register the evidence under the
   [credibility program](ACCREDITATION_PROGRAM.md), which defines tiers S0 to S3. This document
   does not raise any solver's tier: that needs registered, reviewed records.
4. Freeze a release for engineering work. Evidence belongs to one build; re-run section 8 on
   every update.
5. Put a licensed engineer's review on each safety-relevant analysis.
6. Take on a quality system or a sector standard when a customer or regulator asks for one.

## 8. Re-running the evidence

```bash
cmake --build core/build-occt-linux --target test_fea_verification
core/build-occt-linux/bin/test_fea_verification
python -m pytest services/sim/test_solver_proofs.py
python -m pytest services/sim/test_independent_references.py   # the CalculiX part needs ccx
python -m tools.foam_validation                                # needs OpenFOAM
```

The first program prints every order in section 4. The first three are part of the `mesh_fea` test suite.
A failure here means a solver no longer matches its mathematics. Do not loosen the threshold: find
the cause.
