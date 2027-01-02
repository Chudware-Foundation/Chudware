# Why the solvers can be trusted, and where they cannot

Sections 1 to 3 are about structures and heat. Circuits, airflow, pipes and composites are in section
4, and trace impedance, power networks, waveguides and antennas have their own part of it:
[Electromagnetics](#electromagnetics).

This document states what Chudware's finite element solvers assume, proves that the method
they use converges to the right answer, and links each proof to a test that checks the code.
It also says plainly what is **not** proven.

Three kinds of statement appear here. Keep them apart:

| Kind | What it means | Strength |
|---|---|---|
| **Proof** | A mathematical argument. If the assumptions hold, the conclusion holds. | Certain, given the assumptions |
| **Test** | The compiled solver was run and compared with the proof's prediction. | Strong evidence that the code does what the proof says. Not a proof of the code: a test covers the cases it runs |
| **Validation** | A real part was measured and compared with the result. | The only evidence that the *assumptions* fit your part. [Seven published sets](../../benchmarks/measured/README.md), of simple test pieces, are compared; **none of your part** |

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
| A2 | Equilibrium | Nothing accelerates: the forces on every small piece cancel. (Modal analysis replaces this with force = mass × acceleration. A steady acceleration or rotation counts as a pull on the part, P19.) | Impact, dropped parts, fast machinery |
| A3 | Small movement | The part barely changes shape, so forces can be balanced on the undeformed shape. | Thin flexible parts, large rotations, snap-fits. Section 4 gives numbers |
| A4 | Hooke's law | Stress is proportional to strain, equally in every direction. Stiffness `E > 0`, Poisson ratio `−1 < ν < 1/2`. Frequency and vibration studies also take a stiffness for each direction (P1). | Yielding (see P15), rubber, printed or rolled parts with a grain, creep, temperature-dependent properties |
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

**With another stiffness in each direction** (`E1_mpa` and so on, in static, frequency and vibration studies) `C` is the inverse of a symmetric table
of nine numbers. The claim holds with `c` as its smallest eigenvalue. The solver computes the eigenvalues and refuses numbers that make one
of them zero or negative. The proofs of P2 to P6 and P13 use nothing else about `C`, so they hold unchanged.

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
[C++] `benchmark: NAFEMS T4 temperature at point E`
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
overshoot locally. The exact temperature cannot. Without heat going in, no point gets hotter than the
hottest start, held or surrounding temperature, and without heat going out none gets colder than the
coldest (the maximum principle). A reported temperature outside that range is moved to its edge. That
brings it closer to the exact one at every point, because the exact one lies inside. The next step
starts from the unmoved values, so no heat is lost.

`M` is the consistent capacitance with tet10. Lumping it, the default up to version 0.4.2, reduces tet10
to second order in `h`. Section 4 has both.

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

**No mode is missing.** The search for modes starts from one vector. What that vector lacks it cannot find, and rounding only
sometimes brings it back. Of twenty equal arms, one was left out and the twentieth frequency read 781 Hz instead of 393. So the
modes are counted.
1. Take a place `s` between two found values of `ω²`. By Sylvester's law of inertia `K − sM = L D Lᵀ` has as many negative numbers in the diagonal
   `D` as `K − sM` has negative eigenvalues.
2. In the modes, `φᵢᵀ(K − sM)φⱼ` is `ωᵢ² − s` for `i = j` and 0 otherwise. So that is the number of modes below `s`.
3. If fewer were found, the search is repeated at right angles to the known ones, from as many vectors as are missing, until the
   numbers agree. If they never do, the study is refused.
4. When the last mode asked for is one of many equal ones, `s` is put just below them. Then every mode below is known, and the list of
   frequencies is right whichever of the equal ones it holds. ∎

The count is that of a matrix that differs from `K − sM` by rounding, so `s` must be farther from every found mode than rounding
reaches. The solver measures how much its elimination enlarges rounding. If no such place exists, `all_modes_counted` is false and the warning
`modes_not_counted` comes. For a part that turns, `K − ω²M + iωC` has one more negative eigenvalue beyond each frequency, because for its mode
the derivative of `φ*(K − ω²M + iωC)φ` is `−(φ*Kφ + ω²φ*Mφ)/ω < 0`. The same count proves its list.

**Where the elimination does not fit in memory.** Then the modes come from a search that needs only products with `K` and `M` and a coarser model
of the part. It improves all modes asked for, and at least four more, together.
1. By Rayleigh's principle the `i`-th lowest value of `φᵀKφ / φᵀMφ` in any set of shapes is never below the `i`-th `ω²`. So each value found comes down to a
   true one, and a list can only be too high, by a mode that was passed over.
2. For a shape `φ` with the residual `r = Kφ − ω²Mφ`, `rᵀK⁻¹r / ω²` is about the square of the relative error of `φ`, and that is the relative error of
   `ω²`. With the coarser model in place of `K⁻¹` the search goes on until this is below 10⁻¹⁴, or below 10⁻¹⁰ if rounding stops it.
3. A second search, at right angles to those found, starts from other shapes. If it finds a
   lower one, that mode takes its place in the list and the search is repeated.
4. Then the modes are counted as above. The count needs only the signs of the pivots, so each part of the elimination is dropped as soon as it is used, and that takes
   half to two thirds of the memory of the factor. If the count finds more modes than the list has, that many more are searched for beside those found.

If even the count does not fit, step 3 is strong evidence but no proof. `all_modes_counted` is then false, and `modes_not_counted` says why. To test step 4, a mode
was taken out of the list before the count, the lowest, second, third, sixth or tenth: in 22 searches each it came back in its place. The direct solver stays the first
choice wherever it fits. Two bolted plates with 89,256 nodes have the same six frequencies either way, in all digits shown, and with 179,223 nodes the search and its
count took 7.6 GB. Both agree to 3 parts in 10⁸ on held and free beams, on rollers, with a mass 350 times that of the part, with ν = 0.499, on a thin sheet
and on twenty equal arms ([C++] `modal: the search without a factor finds the same modes`,
`modal: no mode is missing among many equal ones`), and a stiff block of 105,000 nodes on springs swings at the six frequencies of theory
([C++] `a block too large for the memory swings at the frequencies of theory too`). When a mode is
hidden from the first search, the second one finds it ([C++] `modal: a mode that the first search cannot see is found by the second`). A steady load only changes `K`,
so a loaded part takes the same path: from 2.2 times `EI/L²` in compression to 40 in tension both ways agree
([C++] `modal: a force along a beam raises or lowers its frequency exactly as the theory says`). A shape with `φᵀKφ < 0` proves that the part buckles under its load, and it is then refused.
A solid block of
402,900 unknowns took 31 s and 3.4 GB this way, and 148 s and 11.8 GB with the direct solver. Parts that turn, and four-node elements,
always need the direct solver.

The movement `u` under a steady load `f` is accepted when `rᵀK⁻¹r / fᵀu`, with `r = f − Ku`, is below 10⁻⁸: its error, measured by its energy, is then below
0.01 %. The size of `r` alone is no measure. A sheet of 200 x 150 x 1 mm moves so far under so little force that rounding leaves more than 10⁻⁶ of `f`, although `u` is right
to 6·10⁻⁸. On 400 x 300 x 1 mm the error is 2·10⁻⁶, and on 600 x 400 x 0.5 mm it is 4·10⁻⁵.

**Every mode up to a frequency.** The same count answers "what lies below 2000 Hz?" before any mode is known. With `up_to_hz` the solver
counts the modes below it, `n`, and then finds the `n + 1` lowest ones, whose list is proven as above. The last one lies above `up_to_hz`,
so none below it is missing. A vibration study does this by itself, up to 1.5 times the highest frequency of the sine and the random input.

**A part that nothing holds.** It has six modes at 0 Hz, which are its rigid motions, and so has every loose piece. They are
known without a solve. The solver puts them in and looks for the others at right angles to them, so a panel in orbit that swings
once in three seconds is not mistaken for a rigid motion. `n_rigid_modes` says how many there are.

**How much of the part a mode moves.** Launch and earthquake loads shake the supports. For the rigid motion `r` of the supports, mode `i`
carries the effective mass `mᵢ = (φᵢᵀM r)² / φᵢᵀMφᵢ`.
1. Over all modes the `mᵢ` add up to `tᵀM⁻¹t`, `t = M r` at the free nodes, because the modes scaled by `1/√(φᵢᵀMφᵢ)` satisfy `Σ φᵢφᵢᵀ = M⁻¹`.
2. That is the mass of the part, less what sits at the supports and moves with them. With a finer mesh the rest goes to 0.
3. Shaken with the acceleration `a` at the frequency of mode `i`, the supports feel the force `mᵢ a / 2ζ` from that mode, by step 3 of
   "Shaking the supports". So modes with little effective mass hardly load them. ∎

**As many modes as move a share of the part.** With `mass_percent` the solver adds up `mᵢ` along x, y and z after each solve and doubles the
number of modes until each sum reaches that share of `tᵀM⁻¹t`. It gives no more modes than that takes. Along a clamped rod the first mode
moves 8/π² = 81.06 % and the second 9.01 %, so 90 % must end with the second one, and it does: 20 modes with those of bending and twist.

`effective_mass.percent` is `mᵢ` in percent of that sum, for `r` along x, y, z and turning about them through the centre of mass.

**Supports that slide.** Holding only some directions of a face is one more condition on the shapes, for the part and for its
mesh alike, so every step above stays as it is. Supports can leave some rigid motions, like a slide or half of a free panel on its
plane of symmetry. Those are the combinations of the six that move no held node: the null space of a 6 × 6 matrix. They are built in like
those of a free part and come first, at 0 Hz, with the warning `free_to_move`. With loads or shaking such supports are refused, because
the part would move away.
A cut through a symmetric part, held only across itself, is such a support. It allows only shapes in which both halves move
alike, so by step 1 no frequency is lower than in the whole part, and those of the uneven shapes are missing. That is the unsafe
side, for a buckling load as well (P14), so a flat face held only across itself gives the warning `symmetry_plane`.

**How much too high.** By step 3 the squared frequency is too high by at most the energy of what the mesh leaves
out. The result estimates that energy for every mode: it averages the stress at the nodes, lets none of it push on a free
surface, and takes the energy of the difference from the elements' own stress (Zienkiewicz and Zhu, 1987). It is
`mesh_error_percent`, and above 3 % a warning comes. Section 4 compares it with the real error.

**A part that carries a load while it vibrates.** A pull makes it stiffer and a push softer, like a string.
1. The steady load is solved first, as a static study. Its stresses, the turning of a fluid's pressure and the arms of loads
   off their face give the matrix `G` of P14. For small swings about the loaded state, `(K + G) φ = ω² M φ`.
2. All `ω²` are real, because `K + G` is symmetric. All are positive exactly while the part does not buckle under the load
   (P14, step 3 with `s = 1`). The solver factorizes `K + G`, which fails otherwise. Then it reports that the part buckles.
3. For the share `s` of the load the first `ω²` is the least of `φᵀ(K + sG)φ / φᵀMφ` over all shapes. Each is a straight
   line in `s`, and the least of straight lines is a concave function. It is `ω₀²` without load and zero at the buckling
   factor `s_c`. So `ω² ≥ ω₀² (1 − s/s_c)` in between, with equality if both shapes are the same. ∎

Limits: movements must be small, and above 10 % of the size of the part a warning comes. A thin plate that bends by more
than its thickness gets stiffer than this says. The stress of heat is in `G` (P20), that of tightened bolts and welding is not. `G` comes from a computed stress, so with a
load the bound at the top of this proof holds only as closely as that stress is right. `mesh_error_percent` counts the lost
stiffness: near buckling the same error of the mesh weighs more. Until December 2026 loads were left out, with a note.

**Parts held by bolts.** Faces that are glued all over are stiffer than a bolted joint, which is pressed together only around each bolt.
1. The study with contact and tightened bolts is solved first (P16), with the steady loads. At each point of the faces it says whether they press
   on each other or stand apart.
2. In a small enough swing about that state a pressed point stays pressed, and an open one stays open, because the pressure and the gap
   change only a little. Bolted faces grip, so a pressed point does not slide either.
3. So the joint acts as a linear spring: at every pressed point the same stiffness as in the contact study, in all three directions, and
   each bolt with its own stiffness. That is added to `K`, and everything above holds for the sum. ∎

`joint` says how much of the touching faces is pressed together. Where the pressure is only just zero the smallest swing opens or closes a
point, but that is a line and has no area. Vibration that overcomes the grip or the clamp makes a joint softer and damps it. A vibration
study checks that ("Whether a bolted joint holds" below).

**A part that turns.** Seen from the part, which turns steadily with `ω` about the axis `n`, supports and pull stand still.
1. A point at `r` that moves by `u` is accelerated by `u″ + 2ω × u′ + ω × (ω × (r + u))`. The part that `r` gives is the pull of P19. It is
   a steady load, and its stress is in `G`. The part `−|ω|² m_⊥(u)` pulls a point farther out that is already out. The part `2ω × u′`
   pushes it sideways.
2. With `S = ∫ρ|ω|²(I − nnᵀ)`, and `C = ∫2ρ[ω]×`, which is antisymmetric, small swings obey `M u″ + C u′ + (K + G − S) u = 0`.
3. Try `u = Re(φ e^{iλt})` and multiply by `φ*`: `λ² m − λ c − k = 0`, where `m = φ*Mφ > 0`, `c = iφ*Cφ` is real because `C` is antisymmetric, and
   `k = φ*(K + G − S)φ`. If `K + G − S` is positive definite, `k > 0` and both roots are real, with opposite signs. So every swing
   keeps its size. The solver factorizes that matrix and refuses the study if it is not so: the speed is then at or
   above the first critical one, or the part buckles.
4. `φ` is complex, so a point runs in an ellipse: `u = Re φ cos λt − Im φ sin λt`. ∎
5. The solver turns this into a symmetric problem of twice the size, whose largest eigenvalues are `1/λ`. It enlarges its set of shapes until
   what is left over in step 2 is below 1e-7 for each frequency.

`mesh_error_percent` is a first-order estimate here: the energy `e` that the mesh leaves out moves `λ` by the share `e/(λ²m + k)`, with `m` and `k` from the shape.
Limits: the supports turn with the part. A shaft in bearings that stand still and do not give is right if they hold it all around alike.
The steady stress is solved without `S`, so near the critical speed it is too low. Weight across the axis is refused, because it goes round
the part. Damping, gas and oil films, which can make a rotor unstable, are not in it.

**Shaking the supports.** Vibration response uses the same modes. Let the supports move with
acceleration `a(t)` along the unit rigid motion `r`.
1. Write the motion as support motion plus relative motion `v`. Then `M v″ + C v′ + K v = −M r a`.
2. Put `v = Σ φ_i q_i`. Modes are orthogonal, so each `q_i` obeys its own equation,
   `q_i″ + 2ζω_i q_i′ + ω_i² q_i = −Γ_i a`, with `Γ_i = φ_iᵀM r / φ_iᵀM φ_i`.
3. For `a = A e^{iωt}` and `ρ = ω/ω_i`, the total acceleration at a point is
   `A (r + Σ Γ_i φ_i ρ² / (1 − ρ² + 2iζρ))`. The terms are complex: they must be added with their
   phases, not as magnitudes.
4. In random shaking with the spectrum `W(f)` its mean square is `∫ W |r + Σ …|² df`, the area below the spectrum of the
   response. The integral is taken over the given band, with 360 points around every resonance. ∎

Until December 2026 step 4 used Miles' equation, `√(π f_i Q W(f_i) / 2)` for every mode. It leaves out the motion of the supports, and it
takes the input to go on at `f_i` beyond the end of the spectrum. Under NASA's launch levels (20 to 2000 Hz) it gave the tip of a beam
38 % too little at 10 Hz and 5 times too much at 3000 Hz. Between 60 and 1900 Hz the two agree within 3 %.

A sine can have a level that changes with the frequency (`sine_levels`). The equations are linear, so the response at each frequency is that
to 1 g times the level there. The highest one is looked for at every resonance and every corner of the levels. The general launch levels
`gevs_qualification`, `gevs_acceptance` and `gevs_workmanship` are tables 2.4-3 and 2.4-4 of NASA GSFC-STD-7000. Their areas give the overall
levels printed there: 14.1, 10.0 and 6.8 g.

Damping measured at several frequencies (`damping_levels`) gives every mode a ratio `ζ_i` of its own. The equations of the modes stay apart, so the
steps above and below hold with `ζ_i` in place of `ζ`. Two modes of a shock then go together by the general form of the complete quadratic
combination, `8 √(ζ_i ζ_j) (ζ_i r + ζ_j) r^(3/2) / ((1 − r²)² + 4 ζ_i ζ_j r (1 + r²) + 4 (ζ_i² + ζ_j²) r²)`, `r = ω_i / ω_j`, which is the usual one for equal
ratios. A beam with 0.5 % in its first mode and 4 % in its second has the moment of theory at its clamp within 0.5 % and 2.1 %, and the stress
under random shaking within 0.3 %.

**Stress while it shakes.** Stress needs the relative motion `v`, and all of it, not only what the solved modes hold.
1. For the same `a`, `v = −A g Σ Γ_i φ_i H_i / ω_i²` with `H_i = 1 / (1 − ρ² + 2iζρ)`, over all modes.
2. At `ω = 0` every `H_i` is 1, and `v` is the static movement `u_s = −K⁻¹ M r g`. So
   `v = A [u_s − g Σ Γ_i φ_i (H_i − 1) / ω_i²]`. A mode far above `ω` has `H_i − 1 ≈ ρ²`, so leaving it out of the sum
   costs almost nothing. Its static part is in `u_s`, which the solver finds with one more solve.
3. Stress is linear in `v`, so it is the same sum over the stresses of `u_s` and of the modes.
4. The von Mises stress squared is a quadratic form `B(σ, σ)`. With `σ(t) = R cos ωt − I sin ωt` its largest value in a
   cycle is `(P + Q)/2 + √((P − Q)²/4 + B(R, I)²)`, `P = B(R, R)`, `Q = B(I, I)`.
5. Random shaking with the spectrum `W(f)` gives the mean square `Σ G_ij B(σ_i, σ_j)`, `G_ij = ∫ W Re(c_i c̄_j) df`,
   where `c_i` are the factors in step 2. The integral has 160 points around every resonance.
6. A load that stays on the part adds a stress `σ₀` that does not swing. In step 4 the square is then
   `B(σ₀ + σ(t), σ₀ + σ(t))`, a trigonometric polynomial of degree 2. It has at most four turning points in a cycle, so at most two
   maxima. The solver looks at 16 moments and finishes with Newton's method.
7. In step 5, `√B` is a seminorm: `√B(σ₀ + σ) ≤ √B(σ₀) + √B(σ)`. So the steady stress plus three times the root mean square is
   never too low. It is exact where both point the same way, as in a bent beam.
8. Against cracking, `σ(t)` alone swings. Goodman's rule takes `σ_m / S_u` off the endurance limit, `σ_m` the largest steady
   tension, 0 where the load only presses. This is the rule of the fatigue study.
9. The whole stress and what swings of it can be highest at different frequencies, so each safety factor is the lowest over
   the whole sweep. ∎

**A mass on the part.** A unit of mass `m` and inertia `J` follows the mean movement `T u` and the mean turn `W u` of its face.
1. It adds `m TᵀT + WᵀJW` to the mass matrix, in all `G Gᵀ` with six columns in `G` for each unit. So `M = M₀ + G Gᵀ`, `M₀` of the part alone.
2. As a sparse matrix that would join every node of the face with every other. The solver keeps `G` apart, so that the whole face counts:
   `M x = M₀ x + G (Gᵀ x)`, and `(K − σM)⁻¹ = A⁻¹ + σ A⁻¹G (1 − σ GᵀA⁻¹G)⁻¹ GᵀA⁻¹` with `A = K − σM₀` (Woodbury).
3. For the count, `K − pM` with `p > 0` is what is left of `[[K − pM₀, √p G], [√p Gᵀ, 1]]` when its last unknowns are eliminated. By
   Sylvester's law both have as many negative eigenvalues. ∎

Up to version 0.4.2 the unit hung on 250 nodes of its face. Between them the metal gave way, and where the mesh is fine each of them would leave a spot
of high stress. With 50 kg on a steel cube of 60 mm, held below, and 102,000 nodes the twist read 2325 Hz, not 2487, and shaking stressed the cube with
23 MPa, not 0.9.

**A mass on a part that turns** counts in `S` and `C` too ("A part that turns" above). `G` is again kept apart. Here it has only the three columns of the
movement for each unit, because a unit with a size of its own is refused, and `Ω` is the matrix with `Ωu = ω × u`.
1. `S` of the units is `G ΩΩᵀ Gᵀ` with `ΩΩᵀ = |ω|²(I − nnᵀ)`, and `C` is `2 G Ω Gᵀ`. Products with a shape need no more than that.
2. With `H = GΩ` the stiffness is `A − H Hᵀ`, `A` the one of the part alone. Woodbury gives its inverse from that of `A`. By Schur's complement it is positive
   definite just when `A` and the small matrix `1 − Hᵀ A⁻¹ H` are, so that matrix says whether the speed is critical.
3. For the count at `λ`, the units add `−G (λ² + ΩΩᵀ − 2iλΩ) Gᵀ`. Since `Ωᵀ = −Ω`, the bracket is `(λ − iΩ)²`, and `iΩ` is Hermitian. So it is `−B B*` with
   `B = G (λ − iΩ)`, which is what is left of `[[A − λ²M₀ + iλC₀, B], [B*, 1]]` when its last unknowns are eliminated. Both have as many negative eigenvalues. ∎

Up to version 0.4.2 the unit hung on 250 nodes here too. The steel cube of 60 mm with 50 kg, 40,000 nodes and a speed too slow to matter read 2391 Hz for its twist, at rest
2489. Now both read 2489. A disc of 5 kg on a shaft read 0.4 % low.

**A force on the part.** A motor, an unbalanced wheel or a shaker pushes the part itself while its supports rest (`base_motion.force`).
1. For a force `F e^{iωt}`, `M u″ + C u′ + K u = F e^{iωt}`, and with `u = Σ φ_i q_i` each `q_i` has `q_i = φ_iᵀF H_i / (m_i ω_i²)`,
   `m_i = φ_iᵀM φ_i`. That is step 1 of the stress above with `−φ_iᵀF / m_i` in place of `Γ_i g`.
2. At `ω = 0` it is the static movement `u_s = K⁻¹ F`. So steps 2 to 9 hold as they stand, with this `u_s`. The acceleration is `−ω² u`,
   without the motion of the supports.
3. When nothing holds the part, `K` has the rigid motions `R` as its null space. In those `u = −R (RᵀM R)⁻¹ RᵀF / ω²`: force over mass. The rest
   of the force, `F − M R (RᵀM R)⁻¹ RᵀF`, is in balance, so springs that only just hold the part carry nothing and change no strain. They make
   `K` solvable, and the rigid part of that solution is taken off again. ∎

A beam of 100 × 10 × 5 mm with the force at its end was compared with Timoshenko's beam, solved exactly, held at the other end and hanging free,
at eight frequencies from 20 to 4000 Hz: movement within 0.3 %, stress within 1.2 %,
force and moment at the clamp within 1 % ([C++] `vibration: a force that swings at the end of a beam moves and stresses it as the theory says (tet10)`). For the held beam Poisson's ratio
is 0 there, because a rigid clamp also stops the metal from shrinking sideways, which no beam theory has (1 % in the movement).

Not in it: a force that turns, as that of an unbalance. It is two forces across the shaft, a quarter turn apart. One run along each gives both, and
together they are at most the sum. What drives the part must not be much softer or heavier than it, or the two swing together and belong in one model.

**A shock.** A shock is given by its response spectrum `S(f)`: the highest acceleration of an oscillator of frequency `f` on the same supports.
1. At the peak of `q_i` its speed is 0, so `ω_i² |q_i| = |Γ_i| · |acceleration of the oscillator| ≤ |Γ_i| S(f_i)`. This holds for
   any damping, if the spectrum was made with that of the part.
2. The spectrum does not say when each mode peaks. But `√B` is a seminorm, so at every moment
   `√B(σ) ≤ Σ_i |Γ_i| S(f_i) √B(σ_i) / ω_i² + S_r √B(σ_r)`. That is the reported stress. Modes of one frequency, as in a
   square bar, have the same `q_i / Γ_i` at every moment, so they are added with their signs first. A mesh
   splits them a little. Two oscillators that differ by a share `δ` in frequency drift apart by at most `δ / (e ζ)` of their peak before they
   have died down, and modes count as one up to `δ = ζ / 20`, which is under 2 %.
3. `σ_r` is what the solved modes do not hold: the stress of `u_s` less that of every mode at rest. Modes above the solved ones follow the
   supports, and `S_r` is the highest level from the last solved frequency on. This step is exact only for modes that follow the supports, so
   a warning comes when the spectrum still rises beyond the last solved mode.
4. The absolute acceleration is bounded in the same way: `Σ |Γ_i φ_i| S(f_i) + |r − Σ Γ_i φ_i| S_r`. ∎

The likely stress is the usual estimate: the complete quadratic combination of the modes, or their sum with signs where that is more, as in a
stiff part. It is no bound. Three half-sine shocks of 0.4, 2 and 11 ms were followed step by step on a beam: the bound lies 1.4 % below to
16 % above the highest stress at the clamp (what is below is the mesh).

The acceleration counts them the same way: `u_s` less what the solved modes hold of it, times `−ω²`. For an exact beam shaken between its
first two modes and at 0.88 times the second, two modes and this term are within 0.5 %, and without the term 2 % off. A mode `f_n` above the
input has its share too low by `1/(1 − (f/f_n)²)`, 1.8 at `f_n = 1.5 f`, which is why the study solves modes to there.
**How long a part lasts under random shaking.** A test or a launch has an end, so a part above its endurance limit can still be good.
1. The strength line is that of the fatigue study: `N = 10⁶ (s / S_e)^(−k)` cycles at the amplitude `s`, through `0.9 S_u` at 1000 cycles, so
   `k = 3 / log₁₀(0.9 S_u / S_e)`. `S_e` has the machined surface and Goodman's share of the steady tension taken off. The line goes on
   below `S_e`, as small peaks count once larger ones have started a crack.
2. Each peak takes `1 / N` of the life (Miner). The peaks of a narrow band follow Rayleigh, so the mean of `s^k` is
   `(√2 σ)^k Γ(1 + k/2)`, `σ` the root mean square of what swings.
3. There are `ν = √(m₂ / m₀)` cycles a second, `m₂` the mean square of the change of stress over `(2π)²`, both with `B` of step 4 above
   (Preumont's equivalent von Mises stress). The life is `10⁶ / (ν (√2 σ / S_e)^k Γ(1 + k/2))`.

Where the stress keeps one direction, taking a wide band for a narrow one does not make the life longer than its cycles do. Where its
direction turns, this is an engineering estimate, no bound. On a beam it was 10 % below the life from ten minutes of stress with every
cycle counted. The line and Miner's rule are far less sure than that, so the life should be at least four times the time it shakes (NASA
GSFC-STD-7000, 2.4.2.1), over all axes together.

**How many sweeps of a sine a part lasts.** At `R` octaves a minute the frequency grows by the share `R ln 2 / 60` in a second, so it
makes `60 / (R ln 2) · df` cycles between `f` and `f + df`. Each takes `1 / N` of the life at the amplitude `s(f)` that the part has when
the sine stays there, by the same line. The integral is taken over 200 frequencies and 81 more around each resonance, a tenth of its
half width apart. For a weld the line is that of its class, and the damage may reach 0.5, as for random shaking.

A part that is swept through its resonance does not have the time to swing up fully, so this never makes the life too long in what was
tried: an oscillator of 20, 80 and 300 Hz with 0.5, 1 and 3 % damping was followed step by step through sweeps of 1 and 4 octaves a
minute, up and down, with `k` = 4, 8 and 14. Its cycles took between 97 % (slow) and next to nothing (fast, little damping) of what is
counted here. `life_s` of a sine is the time at the one frequency that tires the part soonest.

**All shaking together.** Miner's rule adds what every test takes of the life at one place, so `1 / life_factor` of a sine and of random
shaking add up, node by node, and the worst node is reported. For a held face, a weld and a bolt the highest shares are added, which
may be at two places: that is never too little. A study that shakes the part along two or three axes, one after the other, adds them the
same way, node by node. The results of each axis are those of a study along it alone, and three times along one axis take three times as much
([C++] `a part shaken along three axes in one run gives what three runs give, and their wear adds up`). The shares of other studies come in as one number, each at its own worst place, so that sum too is at least what any place takes.
It should stay below 1/4. When something tires under a sine and nobody said when that ends, there is no sum.

Resonances inside the band that were not solved are missing from the stress. Then `band_warning` comes and no limit passes.
Loads and the part's own weight (P19) are in the stress when the study holds them, and so is the tightening of its bolts.
With bolts the part at rest is the solved contact study (P16), and its movement `u₀` gives the stress `C ε(u₀)` that the shaking
is added to. The faces stay joined as they are at rest, so the sum is exact while the joint neither slips nor opens, which the
check below tells. What a bolt squeezes between head and nut is set aside wherever that lowers the stress, as in a static study:
the pressure under the head judges it. A bolt that the study does not model is not in the stress.

**What the supports carry.** This sizes the bolts that hold the part.
1. The supports push with what the equation of motion leaves over in the held rows: `R = K v + M(v″ + r a) + C v′`. Modes have `φ = 0` there.
2. For a mode this is `R_i = (K − ω_i² M) φ_i`, and for `u_s` it is `R_s = K u_s + M r g`. Both are read from the held rows of the matrices.
3. With `v` of step 2 above and all modes, everything else cancels: `R = A [R_s − g Σ Γ_i R_i (H_i − 1) / ω_i²]`. So the forces add up with the
   same factors as the stress.
4. The rows of each held place are summed, and their moment is taken about its middle. Nodes that hang together along held edges are one place, so
   every bolt hole has its own. ∎

The total along the shaking is `A g [m + Σ m_i (H_i − 1)]`, `m_i` the effective masses, and at rest `A g m`. Each component is the largest over
the cycle; for random shaking it is three times the root mean square, and for a shock all parts at their peak at once.

**Whether a bolted joint holds.** The frequencies and stresses above take the joint as tight. This checks it.
1. The joint is a linear spring here, so the pull in a bolt, the clamp of two faces and the friction around each bolt are linear in the
   movement. They are read from `u_s` and from every mode, and added with the same factors as the stress.
2. The steady loads and the tightening come from the contact study (P16), and the shaking is added to them.
3. Sine: 72 moments of the cycle at every frequency of the sweep. Between two of them a swing is missed by at most 0.1 % of itself.
4. Random: the movement is a sum of independent parts, so the root mean square of a force is the square root of the sum of their squares. It
   is taken three times, over all directions of the force together. Shock: every part at its peak at once, as for the stress.
5. In both, the least clamp is set against the largest friction force, though they need not come together. So the slip safety factor is
   never too high. The friction that is needed counts the force around each bolt and its twist, as in a contact study. ∎

`clamp_kept`, `slip_safety_factor` and `proof_used` have the limits of the contact study. `endurance_fos` is what the thread stands for ever
against the swing of its stress, pull and bending together at the worst spot of its rim: VDI 2230's `0.85 (150/d + 45)` MPa, or Goodman beside
the preload if that is less. Above that limit `s` the thread stands `2·10⁶ (s / a)³` swings of `a` (VDI 2230, threads rolled before
hardening), and below it the fifth power is taken instead of the third, `2k − 1` after Haibach, so that small swings between large ones
count. Sweeps and random shaking are added up with that line at 24 spots of the rim at head and nut, as above for the part. VDI 2230 gives its
line from 10⁴ swings on. Fewer would need a swing of 5.8 `s`, and the bolt is then past its proof load. `lifts_off_percent` and `closes_percent` say how much of the pressed area comes apart for a moment, and how much of the open area
meets. Then the joint is softer one way and stiffer the other, and its frequency depends on the level. On two thin rings pulled at the rim
the stiffness changed by 2 % one way and by 60 % the other when 30 % of the pressed area lifted. Above 25 % of either a warning
says that the frequencies are approximate.

`Γ_i` must use the full mass matrix `M`, supported nodes included. Guessing it from nodal averages
gave answers up to four times wrong, depending on how the mesh was graded (section 4).

**Checked by.** [C++] `modal: exact 3-D axial mode converges from above at order 2k`
[C++] `benchmark: NAFEMS FV12, FV32 and FV52 natural frequencies`
[C++] `half of a free panel on its plane of symmetry swings as the whole does`
[C++] `modal: every mode up to a frequency is found, and the next one`
[C++] `modal: modes are added until they move the share of the mass asked for`
[C++] `vibration: random shaking cracks a part when the damage of its peaks adds up to one`
[C++] `bolts: shaking tires a thread by every swing of its stress`
[C++] `a mass on a turning shaft swings at its frequency at rest less and plus the speed, in circles`
[C++] `a turning blade swings as fast as the theory of Southwell says, along and across its plane`
[C++] `a mass that stands off the tip of a turning arm swings as the pull on it says`
[C++] `a mass hangs on the whole of its face also in a part that turns`
[C++] `the units on a turning part count in full for its modes, though they stand beside the matrices`
[C++] `a mass on a wide face swings as if every node of the face carried it`
[C++] `a shaken unit pushes on the whole of its face, not on a sample of its nodes`
[C++] `the count with a border is that of the matrix with the masses which it stands for`
[C++] `modal: a block that is stiffer in some directions vibrates exactly as the theory says`
[C++] `modal: a part cut at an angle to its fibres is as stiff as the theory says`
[C++] `modal: turning a part together with the directions of its material changes nothing`
[C++] `measured: free sandwich panels with honeycomb and foam cores`
[C++] `a strip with a honeycomb core swings as sandwich theory says, and its core is judged by its own strengths`
[C++] `a fibre bar pulled at an angle to its fibres stretches and is stressed exactly as the theory of plies says`
[C++] `a material as strong in every direction breaks where the von Mises stress says, when one direction pulls and another pushes`
[C++] `a strip with a honeycomb core sags as sandwich theory says, and its core and facings are judged apart`
[C++] `modal: the size of an attached unit slows how it rocks and twists as the theory says`
[C++] `the size of an attached unit counts for the frequencies, not for its weight at rest`
[C++] `modal: base-motion participation is exact on unevenly refined meshes`
[C++] `modal: the stated mesh error follows the real one`
[C++] `modal: a thick plate on sliding edges converges to the exact 3-D frequencies`
[C++] `modal: no mode is missing among many equal ones`
[C++] `modal: no mode is missing among equal arms that turn on a hub`
[C++] `modal: the mass that each mode carries is that of beam theory`
[C++] `modal: the modes together carry all of the mass that can move`
[C++] `modal: a slow vibration of a free part is told from its rigid motions`
[C++] `frequencies and buckling with a far end that slides, and half a beam for the whole one`
[C++] `vibration: stress of a shaken beam, sine and random (tet10)`
[C++] `the launch levels are those of the NASA standard`
[C++] `welds: shaking loads a weld as an oscillator of one mass does`
[C++] `bolts: shaking loads the joint with the mass that it carries`
[C++] `bolts: a part that hardly shakes is stressed by what tightened and loaded it`
[C++] `each held place of a beam takes its share, at rest and while it shakes`
[C++] `a shock never stresses a beam more than its response spectrum says (tet10)`
[C++] `a shaken beam that carries a steady load is judged by both stresses together`
[C++] `modal: a force along a beam raises or lowers its frequency exactly as the theory says`,
`the frequency of a tube in the shape that buckles falls to zero as outside pressure nears its buckling pressure`
[C++] `a mass that stands on a column swings slower the nearer its weight is to buckling it`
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
4. So `K + sG` is positive definite exactly while no mode lies at or below `s`, and a Cholesky
   factorization exists exactly for positive definite matrices. The solver makes one just below the
   reported factor. It succeeds, so there is no lower mode, and nothing depends on the iteration
   having found the lowest one by luck. ∎

**Pressure.** The pressure of a fluid stays square to the wall as the wall moves, which adds a term to
`G`. Only its symmetric part is used. Where the edge of the loaded face is held, there is no other
part. Elsewhere, `φᵀ(K + sG)φ > 0` for all `φ` still rules out a second resting position. A solid that
presses keeps its direction instead, and has no such term. The part is solved both ways, and the lower
factor is reported.

**A load off its face.** A force `F` that acts at a point `r` from the middle of its face, or the weight of a mass there,
sits on a rigid arm that tilts with the face. When the face tilts by `t`, the point moves by `t × r + ½ t × (t × r)` and
further terms of third order. The nodal forces already do the work of the first part. The second is
`½ [(t·r)(t·F) − |t|² (r·F)]`, less what the same nodal forces already do in their own second-order movement. So `G` gets
the symmetric 3 × 3 matrix `(r·F) I − ½ (F rᵀ + r Fᵀ)`, with that correction, in terms of the mean tilt of the face. A
load that stands above a column tips it over sooner, and one that hangs below its top holds it up longer. Before December
2026 the term was missing: a load one column length above the top of a column read 3.3 times too high. A `moment` that is
given on its own has no such term, because its answer to a tilt depends on what makes it.

**Heat.** A heated part that cannot grow is pressed, and buckles from that alone. Its stress is `C ε(u) − p I` (P20), and both parts
grow in proportion to the rise above the temperature without stress, so `G` does as well and the steps above hold. With heat
alone the factor multiplies that rise, and the result gives the temperature at which the part buckles.

**Limit.** This is the perfect elastic part. Real ones have dents and eccentricity and buckle earlier, thin shells sometimes at a
fraction of this load. `design_load_factor` is an estimate of what a real part carries, a design rule and no proof:

1. *Thin curved walls.* The wall that moves most in the shape is measured in the mesh: its radius `r` and thickness `t`. From
   `r > 10 t` its load is multiplied by the lowest share that tests gave. For cylinders these are the rules of
   [NASA/SP-8007-2020](https://ntrs.nasa.gov/citations/20205011530): `1 − 0.901 (1 − e^(−√(r/t)/16))` in compression, 0.75 under outside
   pressure, 0.90 when a long tube turns oval, 0.67 in torsion. For domes under outside pressure it is `0.14 + 3.2/λ²` of NASA SP-8032, with
   half a sphere assumed. A tube that bends as a whole keeps its load. In bending the stricter rule for compression is used.
2. *Yielding.* Metal softens before it yields. At load `λ` a point with the von Mises stress `σ` of the reference load has reached the share
   `s = λσ/σy` of its yield stress. From `s = ½` on it keeps `τ = 4 s (1 − s)` of its stiffness, and none from `s = 1`. If `w` is the share of
   the shape's strain energy that lies at each integration point, the shape is held up to the load where `λ = λe Σ w τ(λσ/σy)`, with the
   elastic factor `λe` after step 1. The right side falls with `λ`, so there is one such load. Under even stress `λσ/σy = s` everywhere, and
   dividing `λ = 4 λe s (1 − s)` by `s` gives Johnson's parabola `λ = λy (1 − λy/(4 λe))` with `λy = σy/σ`: a quarter below both limits where
   they are equal. A peak of stress counts by how much the shape bends the part there. At the clamped ends of a short column that is little.

3. *Yielding in any shape, with the part bent by its load.* Step 2 keeps the shapes of the elastic part. One whose metal softens can find an easier
   shape, or give way in a limb that the elastic shapes do not bend at all: a stocky post that yields beside a slender one that buckles first. And a
   load that stands beside the axis of a column bends it, stands farther beside it then, and bends it more. So the balance of the softened part is
   solved again at the load itself.

   The rule of step 2, `ds/de = 4 s (1 − s)` from `s = ½` on, is the slope of one stress-strain curve: `s = e` up to ½ and `s = 1 / (1 + e^(2 − 4e))` above,
   where `e` is the strain as the stress an elastic part would have, over the yield stress. It levels off at the yield stress. At load `λ`
   the movement `λu` has to satisfy `(K_s(λu) + λ G_s(u)) u = f`, where `K_s` has the stiffness `s/e` and `G_s` the stress that the metal really carries. It holds when such a balance exists
   and is stable: `φᵀ(K_t + λ G_s)φ > 0` for every shape `φ`, with the stiffness `ds/de` for further strain, at least 2 %. A Cholesky factorization exists exactly then, as
   in step 4 of the proof. The load where that ends is found by halving, to 0.8 %.

Every shape that was found goes through steps 1 and 2, step 3 stands for all the others, and the lowest load counts.

*A straight part under even stress carries Johnson's load by step 3 too.* The load sets the stress, `s = λσ/σy`, whatever the movement. Then `K_t = τ(s) K`, so the
part is stable up to `λ = τ(λσ/σy) λe`, which is the equation of step 2. ∎ Where heat presses on a held part, the strain is set instead, yielding relieves
the stress, and step 2 stays the lower one.

*A load beside the axis.* While the metal is elastic, `(K + λG) u = f` is the equation of the secant formula: the top of a post that is clamped below moves by
`e (sec(½π √(λ/λe)) − 1)`. `yield_load_factor` is the load at which the stress of this movement reaches the yield stress. It is not in proportion to the load.

| Posts of 200 mm, E 70 GPa, yield 50 MPa, clamped below | Elastic | Johnson | Step 3 |
|---|---|---|---|
| 10 mm square | 36.0 MPa | 32.7 | 32.7 |
| 20 mm square | 143.5 MPa | 45.7 | 45.8 |
| 30 mm square | 320.4 MPa | 48.1 | 48.2 |
| 10 and 30 mm on one base under 3.6 and 23.1 MPa, one shape asked for: load factor | 9.73 | 2.08, the thick one | 2.08. Steps 1 and 2 alone: 8.93 |

Steel posts of 20 mm square (E 200 GPa, yield 250 MPa), clamped below, with the load beside the axis. Mean stress in MPa. The collapse was calculated apart from
the solver, from fibres along the post, with the curve above and with metal that is elastic until it yields:

| Length, load beside the axis | First yield: secant formula | `yield_load_factor` | Collapse: curve | Collapse: elastic until it yields | `design_load_factor` | Both before |
|---|---|---|---|---|---|---|
| 300 mm, 3.3 mm | 82.9 | 83.0 | 88.5 | 92.4 | 88.4 | 119 and 124 |
| 300 mm, 10 mm | 47.2 | 47.2 | 55.7 | 58.0 | 55.6 | 57.7 and 88.9 |
| 150 mm, 3.3 mm | 112.9 | 112.8 | 136.6 | 139.6 | 136.8 | 123 and 186 |

Dents and bends of the real part that the model does not have are still not counted, apart from the walls of step 1.

`design_load_factor` can still lie above `yield_load_factor`, which goes by the highest stress anywhere, and both have to be checked.

A part that bends first can hide a dent of a thin wall above the shapes that were asked for, and the dent can still give way first. So the search goes on:
let `κ` be the lowest share that any wall of the part can get, read from its radius and thickness at up to 300 places on its round surfaces. A shape
with the elastic factor `λ` keeps at least `κλ` of step 1, so once `κλ` of the highest shape found reaches the lowest load so far, no higher one can lower it by
step 1. Where `κλ` comes within 3 % of it, or within 10 % after 40 shapes, `κλ` itself is given as the load, which is on the safe side. Else the search ends at
40 shapes with the warning `wall_dents_not_all_judged`. Step 3 covers higher shapes that yield, but without the share
of step 1: a dent above the shapes that were found, in a thin curved wall that also nears yielding, can still be judged up to that share too high. A tube of radius 20, wall 0.4 and length 378 mm in plastic (E 2000 MPa), held at one end and pressed on the other, bends at 0.273 of
0.605 E t/R and its rim dents at 0.308, of which tests leave 0.678:

| | Shapes asked for | `design_load_factor` without the search | With it |
|---|---|---|---|
| One tube | 1 or 2 | 0.273 | 0.209 |
| One tube | 4 | 0.209 | 0.209 |
| Two such tubes on a foot | 4 | 0.274 | 0.229 |

**Crowded shapes.** A dome or a thin tube has dozens of shapes within a few percent of the same load. Of `G x = μ K x` their `μ` are then almost equal, and the
search does not settle. So where it has not after two rounds, it looks from just below the lowest load instead. With `s < λ₁` and `K x = −λ G x`,

```
K x = ν (K + s G) x,   ν = λ / (λ − s)
```

because `(K + s G) x = (1 − s/λ) K x`. At `s = 0.97 λ₁` two shapes 1 % apart in load have `ν` of 33 and 25. Every other shape has a smaller `ν`, and one
that no pressing load reaches, `λ < 0`, has `0 < ν < 1`. So the largest `ν` belong to the lowest loads, in the same order. `K + s G` has a Cholesky factor only
where no shape lies at or below `s`, as shown above. A first guess of `λ₁` that is too high is therefore noticed, and `s` is lowered. Both ways give the same
loads within a millionth (`buckling: a thin tube with crowded shapes gives the same ones alone, in a wider search, and in one that starts from an earlier answer`).

**Static studies look for it too.** The stress of a static study is that of a part that stays straight, so its safety factor does not show that the part
buckles. Each linear static study on ten-node elements therefore also finds `λ₁ = −1/μ₁`, as `summary.buckling_load_factor`. Where it factored `K`, by Lanczos
with that factor. Where it used the iterative solver, by improving four shapes at a time with the same coarser model. Both keep the highest
`−φᵀGφ / φᵀKφ` of the shapes they have seen, which is never above `−μ₁`. So the reported factor is never below `λ₁` of the mesh: stopping early can hide a
lower factor, not invent one. At `λ₁ ≤ 1` no safety factor is given. Below 10, where EN 1993-1-1 asks for the bending that grows with the load, a warning
says by how much it can grow. A force beside the axis of a column bends it `sec(π/2 √x)` times as much with `x = 1/λ₁`, which is at most
`(1 + 0.273 x)/(1 − x)`.

The search ends once its factor changes by less than 1e-4 in a step. Above 30 no verdict depends on the factor, so there a change of 1 % is enough, after 13 steps at the least. Such
a factor can be some 3 % high. On a sheet of 150,000 elements whose first shape lies at 100 times the load this takes a static study from 45 s to 33 s.

**With contact and bolts** the stress does not grow with the load: tight bolts press before there is any, and a gap that closes changes the way the load goes. A small
movement sideways leaves the faces that press on each other in touch, so the stiffness at the solved load is `K` with the springs of those faces and of the bolts. Let
`G` belong to all stress there and `G'` to the stress of more load alone, with `m` and `l` the lowest factors of `K + m G` and `K + l G'`. For every shape
`−φᵀGφ ≤ φᵀKφ/m` and `−φᵀG'φ ≤ φᵀKφ/l`, so

```
φᵀ(K + G + s G')φ ≥ (1 − 1/m − s/l) φᵀKφ > 0   for   s < l (1 − 1/m)
```

and the parts do not buckle below `1 + l (1 − 1/m)` times the load, as long as the same faces touch. Where stress follows the load, `m = l`, this is `m` itself. At `m ≤ 1` they
have buckled already, and `m` is reported. Checked by loading the same parts with the factor times the load, which must give 1:

| Parts | Load | Said | Then, at that many times the load |
|---|---|---|---|
| Post of 20 x 20 x 300 mm that stands loose on a base plate | 20 kN | 3.48; Euler on a rigid base 3.66 | |
| The same with a flange and four M8 bolts | 20 kN | 3.516; in one piece 3.519 | |
| Post of 8 x 8 x 120 mm with two M5 bolts, drawn up with 15 kN | 3 kN | 3.728 | 1.000 |
| Post of 6 x 6 x 150 mm that leans on a stop after 0.05 mm | 1.5 kN | 5.449 | 1.000 |
| The same, where only an edge touches so far | 0.3 kN | 23.5 | 1.158: more faces touch by then |

On the four-bolt post with a million unknowns it takes 23 s of 220.

**Parts that can slide.** The solve holds sliding faces with a spring of 1e-5 of the contact stiffness, so that nothing drifts off. That spring is stiffer than a slender post
that sways, and it propped one up. The check therefore lets its forces go and puts a spring of a hundredth of the load over the size of the parts in its place, which changes the
factor by 1 % at most. **With friction** that is solved for, points that stick hold on, and those that slide give way along their path. Across their path friction turns to where
they go, a spring of its force over the slip. Without that term the friction forces twisted a standing post off its base at 0.995 times the load. The result also has the factor for
parts that slide freely, `buckling_load_factor_without_friction`. Where it is much lower, the warning `held_by_friction` says so: friction stops a post only while it stands almost
straight. A post of 10 x 10 x 200 mm between a base and a block that can only move down, both loose, under 30 kN:

| Ends | Said | Reference |
|---|---|---|
| Held by friction, 0.001 to 0.3 | 4.75 to 4.76 | 4.81 in one piece, by `run_fea_buckling`; 5.48 between rigid ends |
| Free to slide | 1.215; 1.214 on a finer mesh | 1.37 between rigid ends; 1.274 said with end blocks of 40 mm instead of 10 |

A version between two releases said 2.46 for the last row. A post of 20 x 20 x 300 mm between such blocks gives 2.48 free to slide and 9.58 with friction on
33,000 unknowns, and 2.48 and 9.57 on 711,000. There the check takes 18 s of 37, and 52 s of 147 with friction. The loose post of 300 mm from the table above gives 3.49 to 3.50 with friction from 0.02 to 0.3, and 3.49 without. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_friction_decides_how_a_loose_post_buckles`.

**A part that lies loose** on a face slides off as soon as that face tilts. With nothing but that small spring to hold it, the check finds this as a shape of its own, whose factor
grows with the root of the spring. Ten times the spring then gives 3.2 times the factor, where buckling grows by less than 0.1. Such a slide is a motion that the study leaves out
and names in the warning `free_motion`, so the check goes on with the parts not sliding, and the warning says that. A strip of 20 x 2 mm with a loose block on its end read 0.011
for a load that it carries with a safety factor of 3.3. A block that lies loose on a post of 10 x 10 x 200 mm buckles with it at the load of a post of 210 mm, within 2 %. A post that
slides between its end blocks keeps the 1.215 of the table. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_a_loose_block_that_can_slide_off_is_not_taken_for_buckling`.

**In a load cycle** each end counts. A load that pulls a post and then reverses pushes it as hard, and `K x = −λ G x` has the factor for that with the same matrix. The warning names the
end that comes closest, and where it reaches 1 no life is given. A post of 10 x 10 x 300 mm under 7 kN, pulled first and then pushed, says 0.653 (Euler 0.653), and with a push of 0.4 times
the pull 1.63. Until January 2, 2027 it got a life and no warning. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_a_load_cycle_says_when_either_end_buckles_the_part`.

**Before a gap closes** a part stands without the help of what it touches later. The same solve gives the movement of the parts as they stand then, and with it the load at which
the first gap closes. Where they buckle at a lower load than that, this factor counts. A post of 8 x 8 x 200 mm with a cap of 10 mm, which comes to rest on a sleeve around the post
after 0.1 mm, under 10 kN: it gives way at 0.383 times the load, by theory for a load 10 mm above the end of the post at 0.382 times, and the gap would close at 0.64 times. Until
January 1, 2027 that study gave a safety factor of 8.3 and no warning. With a gap of 0.03 mm the sleeve helps in time. Not looked at: what happens between a first and a second
gap, and gaps beside tight bolts.

**With yielding metal** the factor is that of metal that does not yield, found with the matrix of the first, elastic step. Metal that yields is softer, so the part buckles sooner.
Where the [collapse load](#yielding) is known, the warning gives Rankine's rule for both together, `1/λ = 1/λ_buckling + 1/λ_collapse`, and no safety
factor is given when that is 1 or less. The warning starts below a factor of 15, where EN 1993-1-1 (5.2.1) asks for it when metal may yield. Posts of 20 x 20 mm,
free at the top, with 250 MPa, against column curve c of EN 1993-1-1 (6.3.1), as multiples of 50 kN:

| Length | Buckling alone | Collapse alone | Together | EN 1993-1-1 |
|---|---|---|---|---|
| 100 mm | 12.87 | 2.00 | 1.73 | 1.81 |
| 200 mm | 3.28 | 2.00 | 1.24 | 1.35 |
| 300 mm | 1.46 | 2.00 | 0.845 | 0.897 |
| 500 mm | 0.528 | 2.00 | 0.417 | 0.410 |

It is an estimate: judge the part by the `yield_load_factor` and `design_load_factor` of a buckling study.

| Load | Unknowns | Buckling study | Static study |
|---|---|---|---|
| Post of 20 x 20 x 300 mm, pressed on its end | 7,809 | 3.267 | 3.267 |
| The same, force 60 mm above the end and 10 mm beside the axis | 7,809 | 2.283 | 2.283 |
| Bar of 10 x 10 x 300 mm between two walls, 100 degrees warmer | 2,715 | 2.986 | 2.986 |
| Tube of radius 50, wall 4 and length 120 mm under outside pressure | 74,163 | 3.913 | 3.914 |

It counts parts of several materials and of materials with directions too. The honeycomb panels [below](#honeycomb-cores-and-fibres-that-run-one-way) with one end free, pressed with 200 MPa in the
facings, against a column that bends and shears, `1/P = 4L²/(π²EI) + c/(G b d²)`: 0.308 against 0.306 with a core of 12.7 mm, 1.145 against 1.146 with 25.4 mm
(`test_a_pressed_panel_with_a_free_end_buckles_as_a_whole`).

**Checked by.** [C++] `buckling: column load converges from above to the shear-corrected Euler load`,
`a static study finds the buckling load that a buckling study finds, with both of its solvers`,
`buckling: a tube under outside pressure fails at von Mises' load`,
`buckling: flat and thick walls have no share to lose`,
`buckling: pressure on the end of a column does not hold it up`,
`a load above a column buckles it sooner, and one that hangs below its top later`,
`the work of a force on a rigid arm is exact to second order in the tilt of its face`,
`buckling: yielding takes from the load well before the part yields as a whole`,
`buckling: a peak of stress lowers the load by how much the shape bends the part there`,
`buckling: a column whose metal softens gives way at Johnson's load`,
`buckling: a stocky post that yields is found beside a slender one that buckles first`,
`buckling: a column under a load beside its axis moves as the secant formula says`,
`buckling: a tube that yields under outside pressure collapses at Johnson's load, and sooner when the pressure turns with the wall`,
`buckling: a thin round wall gets the lowest share that tests gave, a tube that bends as a whole does not`,
`buckling: a thin tube with crowded shapes gives the same ones alone, in a wider search, and in one that starts from an earlier answer`.
Measured in [section 4](#buckling).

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

The law holds at the integration points. The surface value is extrapolated from them (P10), and the
same limit is applied to it again. Before December 2026 it was not: a bent bar with a yield stress of
250 MPa and no hardening showed 318 MPa at its surface, though the solved movement was right.

**What stays when the load is gone.** Taking the load off is adding the opposite load. While no point
yields on the way back, the part answers that like an elastic one, and there is one such answer (P3). So the
movement that stays is the movement under load less the movement of the same part had it never yielded.
The solver forms the stress that is left and compares it with the yield limit. Where it is beyond, the
metal yields again on the way back and the result says that its value is an estimate. Real metal
often yields earlier on the way back than going in, which the model leaves out.

**The load at which the part collapses.** Metal that does not harden cannot carry any load: once it yields across
the part, it flows on without more. The solver moves the loads further and further and solves for the size of the
loads that this takes. That size rises and levels off. Say it levels off at `F`.
1. The stress there balances `F` and is nowhere past the yield limit. A part that can balance a load like this does
   not collapse under a smaller one (the static theorem of limit analysis, Drucker, Prager and Greenberg 1952).
2. In the movement that goes on at `F`, the loads do exactly as much work as the flowing metal takes up. No larger load
   can be carried then (the kinematic theorem).
3. So `F` is the collapse load of the mesh, and there is one. It depends neither on the load given nor on the way
   there. ∎

A mesh can only move the way its elements let it, so its collapse load lies above that of the part and falls towards it
as the mesh gets finer. Linear elements cannot flow at constant volume. They read 7 to 53 % too much, or never level off, so
they give no collapse load. The search stops where twice the movement takes less than 0.7 % more load.

One or two elements through a thin wall read 2 to 8 % too much where it bends. So the load is found a second time, on finer
elements in the metal that flows, three to four of them through the thinnest wall there. By the kinematic theorem the lower of
the two is the nearer one, and it is the one reported.

**Checked by.** [C++] `plasticity: simple shear matches the exact J2 hardening solution`,
`plastic: the stress shown at the surface of a bent bar stays on the yield limit`,
`plastic: a hollow sphere yields under pressure as the exact solution says`,
`plastic: a weak body yields beside a strong one`,
`plastic: the collapse load is found, whatever load the study has`
[algebra] `test_radial_return_lands_on_the_yield_surface`. Measured in [section 4](#yielding).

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

The solver accepts "settled" when all wrong pushes together are at most 0.01 % of the load, or of the
contact pushes where those are larger, so step 3 holds to that band. A wrong push is the pull of a
pair counted as touching, or the missing push of an overlapping pair counted as open. A body held only by contact needs enough
touching pairs for step 2; the solver refuses a separated body. All of this is without friction, the
default. What changes with it is at the end of this section.

**How the touching pairs are found.** The first solve takes the pairs as touching whose gap is too small for
the mesh to tell. If those push and no other pair overlaps, that is the answer. Otherwise the search
steps down the energy of step 2:
1. From a state `u`, solve with the pairs that overlap at `u`. That gives a direction in which the
   energy falls, because the matrix is positive definite.
2. Go along it only as far as the energy keeps falling. Along a line the energy is convex, so its
   slope changes sign once and halving finds the place.
3. The energy falls at every step and has one minimum, so the steps end there. A weak spring from
   each state to the next keeps a part that touches nothing yet from flying off. It pulls in
   proportion to the step, so it carries nothing once the steps have died out. ∎

The first steps use softer springs: as soft as the load needs to close the widest gap, then ten times
stiffer after each step that fits. A softer spring only chooses where the next step starts. The answer
is accepted at the full stiffness alone, so by step 3 it is the same minimum.

Bolted faces are the exception. There the search guesses which pairs touch, solves, and guesses again.
They grip sideways while they touch, which has no such energy. At
the rim of the clamped zone neither state may be right: with the grip a pair pulls, without it the
pair overlaps. A pair that has opened twice and overlaps again is therefore left to slide, which is
what a surface that presses next to nothing does. All such pairs together may hold at most 1 % of
the pushes. With more than that, or when the search still does not settle, the study is refused.

**Free motion.** Without friction a pin can spin in its bore and a plate can swing on its pin. Such
a motion changes no gap and strains nothing, so no force resists it and the study cannot say how
large it is. The solver finds these motions (rigid motions `r` of a part with `Σ (∇g·r)² = 0`
over the touching pairs), takes them out of the movement shown and reports their size. Stress is
unaffected, because a rigid motion has no strain.

A mesh gives the directions `∇g` only to about 1e-4, so "= 0" needs a tolerance. A motion counts as free
when it changes the gaps of the touching pairs by less than a thousandth of itself. A pair that carries
under 1 % of the hardest push does not count as touching here. What is taken out never pushes other faces
into each other by more than that thousandth. When it still shifts the pushes, the study is solved once more from the
state without it. Weak springs along the touching faces, 1e-4 of the push stiffness, then hold the part against
the small sideways load that nothing resists. The answer is refused if they carry more than 10 % of the load.

With two or three touching points this decides the movement shown. A pin with 0.2 mm play, pushed at its end,
tilts until it bites at both ends of its bore, which moves that end by 0.333 mm. Before 2026-12-25 the solver
gave 3.4 mm on one mesh, because it took out a turn about a slightly wrong axis. That study was refused all the
same, for touching at too few points.

Where the first solve is the answer, and between bolted faces, a small sideways stiffness on the
touching pairs, 1e-5 of the push stiffness, keeps the equations solvable meanwhile. The search above
has none left in its answer. Lowering it to 1e-6 changed the highest stress under a pin by less than 0.1 %
on quadratic meshes, and by up to 11 % on one linear mesh. The 11 % was measured while the band was
still 0.1 % of the interface element size, which could leave out overlapping pairs, and has not been
repeated since.

**Where the springs sit.** The faces of the two bodies are cut against each other, as at [glued joints](#glued-joints).
Each piece they share gets three points of equal weight. They lie round its middle, √2 times as far out as the
piece spreads each way (its standard deviation), and so have the same area, middle and spread as the piece. That makes them add up
any polynomial of degree 2 over it exactly. Pieces at a sharp edge get points in their corners and in the middle of
their triangles instead, equally exact, so that a part is held right up to its edge.
A point stands for an area `A`, and its spring has `κ = 10·(E/h)·A`, with `h` the larger of the two elements and `E` of
the softer body. So springs side by side act as a pressure on the faces, whatever the two meshes look like. The push
goes along the CAD normal, and the gap is measured along it, between the two CAD surfaces that it passes through.

- Every push acts at one point `x` of one face and at the point `x + g n` right across from it, along the line `n`
  between them. The two are equal and opposite on the same line, so forces and moments balance exactly. The shape functions
  share a push out over the nodes of its face without changing its force or its moment, because they add up to 1 and
  reproduce `x`. ∎
- Friction `T` acts across that line, so while a gap `g` was open its two ends are `T·g` apart in moment. The report
  gives any such error (`moment_error_pct`).
- An even pressure reaches the nodes of both faces exactly as it is, because the shape functions have degree 2 at most.
  So two blocks pressed evenly have the same stress everywhere, whatever their meshes are (the argument is the one
  for glued joints). The worst node is less than 0.01 % off. With points spread over
  each face for itself it was up to 10.7 %.

Until December 2026 a spring joined a node to the nearest node of the other face. Unlike meshes then passed the
push on in lumps, and the stress right under a round contact could read twice too high (section 4).

**Reported pressure** is force ÷ area. The push at one point carries the mesh's own ripple, so the peak is
averaged over 0.75 of an element size around the point, the nearer the more, with a slope fitted to it. At the rim of a face
the points all lie to one side, and without the slope the rim got the lower pressure of what lies inside. With ten-node elements a curved
surface is fitted over 3.5 elements instead, or down to 1.5 where the parts leave each other within that. This evens out the scatter from point
to point, and a round peak is not flattened. Where the contact is too small even for that, the slope stays. It is never reported below the
contact force ÷ the area in contact. Section 4 compares it with Hertz's exact solution for a sphere.

**When only a few points touch.** A loose pin tilts until its ends bite at two or three points of the mesh. That is
too few for a pressure or a peak stress. How far the pin moves is another matter: its play sets that, and each
touching place only shifts it by a little. The study then gives the movement if this shift is small. At each place it adds up:
- *The squash of the real contact.* A push `P` on a round spot of radius `a` squashes the faces by at most
  `P/(2 E* a)`. Metal can't be pressed harder than about `3 σ_y`, so the spot is at least `a = √(P/(3π σ_y))` large. Together
  that is at most `√(3π σ_y P)/(2 E*)`.
- *How deep a spot of that size sits.* The gaps beside the place give the slope between the two faces, times `a`.
- *The angle between two mesh points that share the push.* A round face comes closer between them, by up to
  `1/cos(half the angle) − 1` of the clearance.

A rigid motion of the part closes these errors. The solver works out the smallest one for each place and adds
them up at the part's farthest corner, all in the worst direction. Above 5 % of the largest movement the study is refused, as
every such study was before. This is an estimate, not a proven bound: elastic bending on a coarse mesh comes on top.
It is also refused without CAD faces to measure the gaps on. A pin of 32 flat facets wedges itself in its bore by
turning 3 degrees, which a round pin does not.

**Symmetry planes.** Take parts, supports and loads that are their own mirror image across a plane.
1. The mirror image of the answer is an answer too, and there is only one (step 2). So the answer is its
   own mirror image: points on the plane stay on it, and nothing slides across it.
2. The energy of the whole is then twice that of one side, because each side has its own faces and so its own
   springs. The smallest energy of one side, held in its plane, is therefore the same answer. ∎

The solver takes a flat face that is held along its own normal as such a plane: it is a cut and not a
surface that can touch something. With friction step 1 fails,
because there may be several answers. The cut model then gives one that is symmetric.

**With friction.** `contact.friction` adds Coulomb's law at every contact spring. A pair that touches
sticks: its side force grows by `κ` per millimetre of sideways movement. The force never exceeds `μN`,
friction coefficient times push. Once it is there the pair slides, and the force stays at `μN`
against the movement. A pair that starts open sticks only over the last part of its way, after the
faces have met. The way there is taken as a straight line.

*What no longer holds.* This law has no energy. The limit `μN` changes with the push, and sliding
turns work into heat. So steps 2 and 3 say nothing here: a settled state obeys the law, but we do not
prove that it is the only one that does. With a large coefficient there can be several. The answer
also depends on the order in which loads arrive.

*What does.*
1. Hold the pushes in `μN` at fixed values. Then there is an energy again: the one of step 2 plus, for
   each pair, one that rises as a square up to the limit and as a straight line beyond it. Every term is
   convex, so there is one minimum, and the descent above finds it.
2. The solver then puts in the pushes it found and repeats, until the pushes used and the pushes found
   agree. Such a state obeys the real law. Nothing guarantees that the repeats end, so it is checked:
3. With each limit taken from the final push itself, the forces out of balance, summed over all nodes,
   must be at most 0.01 % of the load, or of all pushes where those are larger. No pair may still have
   moved more than 0.1 % of a contact element in the last pass. Without both after 200 passes there
   is no result, only an error that says how much force is left over.

*What it assumes.* The whole load goes on once, every part of it growing together from zero. Bolts are
tightened first and the load comes after. A press followed by a side load is a different history
and gives a different answer: the ball below slides at its rim in one and nowhere in the other. Loads
that go back and forth are not modelled, so a fatigue study refuses friction. It cannot be combined
with yielding (P15) either.

*A part that slides away.* Before the solve, statics asks whether any set of pushes, each leaning by no
more than the friction angle, balances the load on the parts that only contact holds. The cone is
replaced by 32 flat sides that touch it from outside, at most 0.5 % too wide. If more than 1 % of the
load is left over, the study is refused and the error names the part. A part that passes and still travels
farther than the size of the model during the solve is refused the same way.

*How close to sliding.* The reported share is the largest ratio, over all rigid motions that keep the
faces together, of the work of the friction forces to the most work friction could do. For a block
pushed straight along a flat face that is side load ÷ `μN`. The slip safety factor is its inverse.

**Checked by.** [C++] `contact: pressure under a sphere approaches the Hertz solution`
[C++] `contact: the highest pressure at the rim of a face is read at the rim, not averaged with what lies inside`
[C++] `bolts: the pressure at the hole is carried on to its edge, and what it still lacks is stated`
[C++] `contact: a ring turns on its pin unless the load passes through the pin`
[C++] `contact: a pin that tilts in its bore moves by the play, however few points touch`
[C++] `contact: a pin of flat facets that touches at a few points is refused`
[C++] `contact: the made-up sideways stiffness does not move the stress of a quadratic pin`
[C++] `contact: a part cut at its symmetry planes answers like the whole part`
[C++] `contact: a symmetry plane may pass beside a bolt but not through it`
[C++] `contact: a roller counts in a study with resting parts`
[C++] `friction: a block carries a side load up to friction times the push, and not beyond`
[C++] `friction: partial slip under a pulled ball matches Cattaneo and Mindlin`
[C++] `friction: a slanted load that grows in proportion slides nowhere below the limit`
[C++] `friction: a belt round a drum holds back exp(mu theta)`
[C++] `friction: a solve that has not settled is no answer`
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
is **not** evidence of an accurate stress. Only refinement is (P18). The percentage is measured
against the sum of all the load, not the net force, so it still means something when the loads
cancel, as in a pressurised bore.

**Checked by.** [C++] `elasticity: distorted patches reproduce every constant strain exactly`
(agreement to 10 digits bounds the rounding error directly)
[C++] `elasticity: the equilibrium error stays small when the loads cancel`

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

### P19. Weight and rotation load the part exactly

**In plain words.** A part that is accelerated or turned feels a pull on every bit of it. The solver puts
that pull on the mesh without any error of its own.

**Claim.** Let the pull per unit of mass be `a(x) = g + ω² (r − n (n·r)) − α × r`, `r = x − x₀`: weight or steady
acceleration `g`, rotation at `ω` about the axis `n` through `x₀`, and its change `α`. With `M` the mass matrix of the modal solve and `a_j = a(x_j)` at the
nodes, the nodal forces `F = M a` do exactly the work `∫ ρ a·v` of P2 on every movement `v` of the mesh.

**Proof.**
1. Seen from the moving part, "force = mass × acceleration" is a balance with the extra force `−ρ × acceleration` on
   every bit of it. A point that turns steadily is accelerated by `ω²` times its distance towards the axis, so the pull
   points away from the axis. When the rotation changes, the point is also accelerated by `α × r`. With `g` less the
   acceleration of `x₀` these are all the terms that a rigid body has, so any motion of a rigid part is covered.
2. `a(x)` is a constant plus a linear function of `x`.
3. The elements describe their own shape with their shape functions: `x = Σ N_j x_j`, also when they are curved, and
   `Σ N_j = 1`. So `a(x) = Σ N_j a(x_j)` without error.
4. `∫ ρ a·v = Σ_i Σ_j v_i · (∫ ρ N_i N_j) a_j = v · M a`. ∎

`M` is integrated exactly on straight elements. The sum of the forces is the mass of the mesh times the pull at its centre of
mass, and the result reports both, so a wrong density or unit is easy to see. A mass that is not in the model pulls on its
face at its own centre of gravity, as a force with a lever arm. In a buckling study the load factor multiplies the weight
together with the other loads. In a fatigue study it swings with them.

Not included in a static study: a rotating part gets stiffer or softer by its rotation. That is small far below the first critical speed,
which a frequency study with the same rotation checks (P13).

A moving part of an assembly gets these loads from its motion (`motion_fea_handoff`): the acceleration of its centre of mass,
its rotation and the change of it, in the axes of the part. Together with the joint reactions they must balance the reaction
of the fixed joint, in force and moment, or the study is refused.

**Checked by.** [C++] `a hanging bar stretches under its own weight exactly as the theory says`
[C++] `curved elements carry the whole weight and the whole pull of rotation`
[C++] `an attached mass pulls like the same force at its centre of gravity`
[C++] `a column buckles under its own weight where Greenhill says`
[C++] `a block that rests on another presses on it with its own weight`
[C++] `weight and rotation swing with the loads of a cycle, also where parts touch`
[C++] `a bar that is spun up bends backwards as the theory says`
(spinning ring and bending shelf through the tools: `test_end_to_end_theory_live.py`)

### P20. Heat loads the part exactly for the temperatures on its mesh

**In plain words.** A part that gets warmer wants to grow. Where it cannot, it is stressed. The solver turns the
temperatures at the nodes into forces without any error of its own, and takes the free growth off again when it reads the stress.

**Claim.** Let `T(x) = Σ N_j T_j` be the temperature on the mesh, `T₀` the temperature at which the part is free of stress and
`α` its expansion per degree. Free growth is the strain `α (T − T₀) I`, the same in every direction. With
`p = E α (T − T₀) / (1 − 2ν)`, the forces `F = ∫ Bᵀ p I` and the stress `σ = C ε(u) − p I` give the exact statement of P2 for
the heated part, with no other change to the solver.

**Proof.**
1. Only the strain beyond free growth is resisted: `σ = C (ε(u) − α (T − T₀) I)`.
2. For an isotropic material `C I = E / (1 − 2ν) I`, so `σ = C ε(u) − p I`.
3. Balance of work (P2) reads `∫ σ : ε(v) = L(v)`, so `∫ C ε(u) : ε(v) = L(v) + ∫ p div v`. The left side is the same as
   without heat, so P3 to P6 hold unchanged: one answer, and the best that the mesh can represent.
4. For `v = Σ N_i v_i` the added term is `Σ_i v_i · ∫ p ∇N_i`, which is `F`. ∎

Three things follow. Equal warming of a part that is free to grow gives no stress at all. A part that is held in every
direction has `σ = −p I`. And `p I` is the same in all directions, so it takes no part in yielding, which depends only on
the differences between the directions (P15).

`F` uses the four corner temperatures of each element, so inside an element the temperature is linear. The error of that
falls with the square of the element size, like the temperature itself.

Not included: `E`, `α` and the yield strength do not change with the temperature, and creep is not modelled. Give the
values of the hot metal. The movement does not change the flow of heat, also not across a gap that opens or closes. In a study with `transient` the stress is that of the
temperatures at its end, which need not be the worst moment. Heat is refused in fatigue studies and
together with bolts, never ignored. In frequency, vibration and buckling studies its stress is in `G` (P13, P14).

**Checked by.** [C++] `heat: a free part with a linear temperature has no stress, a held one the exact stress`
[C++] `heat: a tube that is hot inside converges to the exact stress`
[C++] `benchmark: NAFEMS LE11 stress from heat at point A`
[C++] `heat: a strip of two metals bends as Timoshenko calculated`
[C++] `heat: a held bar that yields keeps its yield strength and no more`
[C++] `a heated bar between two walls is pressed as the theory says, also from a heat study`
[C++] `a heated bar closes its gap first and is pressed by the rest`
[C++] `heat buckles a bar between two walls, and slows its vibration before that`
(numbers in [section 4](#stress-from-heat); bar and tube through the tools: `test_end_to_end_theory_live.py`)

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
| NAFEMS LE11, stress from heat in a cylinder, taper and ball, target −105 MPa | −98.7, −102.5 and −103.6 MPa on finer and finer meshes (−1.3 %) |
| NAFEMS T4, heat flow in a plate, target 18.3 °C | 17.97, 18.34 and 18.26 °C |
| Column buckling, against Euler with shear correction | −0.11 % |
| Constant strain on curved tet10 (P8) | energy error 0.014 % coarse, 0.0005 % fine, order 2.67 |

| NAFEMS FV12, free thin plate, 1.622 to 7.416 Hz, modes 7 to 12 | −0.8 to +0.1 % |
| NAFEMS FV32, tapered membrane, 44.623 to 391.44 Hz, modes 1 to 6 | 0 to +0.05 % |
| NAFEMS FV52, thick plate on the lower edges of its sides, modes 4 to 10 | −0.3 to +3.4 % on the published mesh, see below |

FV52 rests on bare edges. Under a line of force an edge gives way without limit, a little more on every finer mesh, so its frequencies keep
falling and have no exact value. There are two published sets: 44.092, 106.66, 106.66, 156.23, 193.58, 200.13 and 200.13 Hz (1990), and
45.897, 109.44, 109.44, 167.89, 193.59, 206.19 and 206.19 Hz. Chudware gives 44.04, 106.38, 106.83, 161.45, 193.64, 201.39 and 201.92 Hz on
8 × 8 × 3 cells, and up to 2.7 % below the first set on cells half as large. The mode at 193.6 Hz hardly loads the edges and stays.
Hold a face, not an edge, where a frequency matters.

The statements of FV12, FV32 and FV52 are those of the Abaqus Benchmarks Guide (sections 4.4.3, 4.4.7 and 4.4.10) and
[Altair's manual](https://help.altair.com/hwsolvers/os/topics/solvers/os/simply_supported_soid_square_plate_fv52_r.htm).
The NAFEMS geometry, supports, loads, material and targets of the others match the published statements of
[LE1](https://help.autodesk.com/cloudhelp/ENU/Fusion-Simulate/files/GUID-D258911F-A85E-44C3-A510-74585BA992A2.htm),
[LE10](https://www.seamplex.com/fino/cases/012-nafems-le10), and LE11 and T4 (Abaqus Benchmarks Guide, sections 4.2.11 and
4.3.15). Those are other vendors' copies;
the NAFEMS originals were not available.

**Contact against Hertz.** A shallow sphere pressed on a block, contact radius `a`, peak pressure `p₀`. The
contact force balances the load. With `ν = 0.3` the highest von Mises stress is exactly `0.620 p₀`, at `0.48 a` below
the middle. "On the faces" is the difference from the exact stress on both faces out to `2a`, as a
root mean square:

| Element, sphere on block | Element at the rim ÷ `a` | Peak pressure | Contact area | Highest stress ÷ `p₀` | On the faces ÷ `p₀` |
|---|---|---|---|---|---|
| tet10, 12 on 12 | 0.63 | 0.0 % | −0.2 % | 0.657 | 0.055 |
| tet10, 16 on 12 | 0.47 and 0.63 | +0.7 % | −2.1 % | 0.659 | 0.049 |
| tet10, 12 on 16 | 0.63 and 0.47 | +0.8 % | −0.4 % | 0.648 | 0.050 |
| tet4, 24 on 24 | 0.31 | +7.1 % | −22 % | 0.534 | 0.179 |
| tet4, 24 on 16 | 0.31 and 0.47 | +7.7 % | −20 % | 0.541 | 0.176 |
| tet4, 16 on 24 | 0.47 and 0.31 | +7.5 % | −22 % | 0.570 | 0.185 |
| tet4, 32 on 40 | 0.23 and 0.19 | +8.1 % | −18 % | 0.527 | 0.182 |

With tet10 the stress is right on unlike meshes too. Tet4 does not settle, one more reason that it gives no
safety factor. With springs from node to node, as before December 2026, a prototype read a highest
stress of `1.30 p₀` on unlike tet10 meshes, and the peak pressure was 10 to 14 % low.

A contact that is small for the mesh reads lower, so the result says by how much. It averages the peak over
twice the area as well: on a round contact the fall is about what the peak itself lacks
(`peak_pressure_loss`). Towards the rim of a face the pressure can rise steeply, and the elements smooth that away. There the number is what the pressure changes over 0.4 of an element: bolted discs lacked up to what it changes over 0.37. Where the pressure rises in a straight line across the whole face, as in bending, hardly anything is missing and the number is far too high. Above 5 % the result carries the warning `contact_pressure_coarse` with an element
size to try. The same dome as a CAD part, through the mesher and the tool, contact radius 2 mm, exact peak
1399 MPa, exact area 12.57 mm²:

| Elements at the contact | Peak | Real gap | Gap reported | Area | Peak before |
|---|---|---|---|---|---|
| Default | 1172 MPa | 16 % | 16 %, with the warning, which says 1.1 mm | 11.28 mm² | 726 MPa |
| 1.4 mm | 1420 MPa | −2 % | 0 %, no warning | 12.30 mm² | 1206 MPa |
| 1.0 mm | 1438 MPa | −3 % | 0 %, no warning | 12.39 mm² | 1283 MPa |

The same dome on the default mesh under smaller and larger loads shows how far the reported gap can be trusted.
It is a fair guide until the contact is smaller than an element. Then it reads about 40 %, while the real gap is
anywhere from 15 to 50 %:

| Contact radius, mm | 3.0 | 2.0 | 1.5 | 1.2 | 1.0 | 0.8 |
|---|---|---|---|---|---|---|
| Real gap | 8 % | 13 % | 30 % | 15 % | 22 % | 50 % |
| Gap reported | 7 % | 22 % | 32 % | 39 % | 41 % | 43 % |

**A peak at a rim.** Two square columns, 20 mm wide, one on the other under an eccentric push. Halfway up the pressure is `F/A + M x/I`,
highest at one side:

| Elements across | 3 | 4 | 6 |
|---|---|---|---|
| Highest pressure, now | 0.2 % low | 0.1 % low | 0.1 % low |
| With the slope from the points right at the rim | 1.5 % low | 1.1 % low | 0.7 % low |
| As an average only | 7.0 % low | 5.0 % low | 3.2 % low |

A quarter of the dome between two symmetry planes has its highest stress at `0.634 p₀` with 0.8 mm elements and
`0.632 p₀` with 0.5 mm. Before it read `1.45 p₀` and `0.76 p₀`.

**A pin in a bore.** A 10 mm aluminium pin, 20 mm long, pushed sideways at its free end with 1000 N, in a block with the bore
right through. There is no exact answer, so this shows how little the mesh matters. Movement of the pin's end in mm:

| Elements at the bore | Fills the bore, tet10 | Fills the bore, tet4 | 0.2 mm of play, tet10 | 0.2 mm of play, tet4 |
|---|---|---|---|---|
| 1.9 to 2.0 mm | 0.0265 | 0.0231 | 0.431 | 0.410 |
| 1.6 mm | 0.0266 | 0.0241 | 0.432 | 0.415 |
| 1.2 to 1.3 mm | 0.0266 | 0.0254 | 0.432 | 0.420 |
| 0.8 mm | | 0.0253 | | 0.424 |

Before, the loose pin was refused on most of these tet4 meshes, and a warning said that movement on a
coarse contact can be 25 % low to 76 % high. That warning is gone.

**Friction against exact solutions.** All of these have `ν = 0`, where the exact answers hold for two
elastic bodies. `μP` is the most friction the faces can give.

*A block on a block*, 20 x 20 x 10 mm each, pressed evenly and pushed sideways through its faces. Elements
of 5 mm above and 4 mm below, `μ = 0.3`:

| Side load ÷ `μP` | Answer | Friction against the side load | Reported share of the limit |
|---|---|---|---|
| 0.5, 0.9, 0.99 | Holds | within 0.011 % | within 0.0001 |
| 1.01, 1.5 | Refused, and the upper block is named | | |

The top moves as if the two were one piece, `2Hτ/G`, plus the give of the contact springs, which is force ÷
stiffness: 1.4 % here. The solve meets that sum within 0.01 % at half the limit and 0.1 % at 0.99 of it. Forces
balance to 4e-13 % and moments to 2e-11 %.

*A ball pressed on a flat, then pulled sideways* (Cattaneo and Mindlin). A ring at the rim slides, the
middle sticks, and the ball gives a little more than if it all stuck. The contact radius is 2 mm:

| Elements, ball on flat | Side load ÷ `μP` | Share of the push on the ring | Exact | Extra give against exact |
|---|---|---|---|---|
| tet10, 12 on 8 | 0.6 / 0.9 | 0.347 / 0.713 | 0.309 / 0.695 | −7 / −2 % |
| tet10, 12 on 12 | 0.6 / 0.9 | 0.349 / 0.716 | same | −7 / −2 % |
| tet10, 14 on 10 | 0.6 / 0.9 | 0.341 / 0.716 | same | +4 / +2 % |
| tet4, 24 on 16 | 0.6 / 0.9 | 0.431 / 0.789 | same | −8 / −5 % |
| tet4, 24 on 24 | 0.6 / 0.9 | 0.422 / 0.790 | same | −4 / −4 % |
| tet4, 36 on 24 | 0.6 / 0.9 | 0.416 / 0.782 | same | +2 / −1 % |

The friction force equals the side load within 0.07 % on every mesh. The extra give is a small
difference between two solves, 6 to 30 % of the stuck movement, so it is the most sensitive number here. It
depends on the few points at the rim of the contact: refine until it settles before you use it.

*The same ball with press and pull growing together* (Mindlin and Deresiewicz). The exact answer is that
nothing slides below `μP`. At 0.6 the points that slide carry less than a millionth of the push, in one step or in
three that each double the load. At 0.9 none slides in one step. In three, a few points at the rim do, which carry
2.3 % of the push, and 4.3 and 1.0 % on finer meshes. Both ways the ball moves the same within 0.03 %.

*A belt round a drum* (Euler and Eytelwein), 1 mm thick on a radius of 50 mm, tet10, elements of about 2 mm. The
exact share left at the held end is `exp(−μθ)`, with a small correction for the thickness:

| Coefficient and angle | Held end, of 100 | Exact | Difference |
|---|---|---|---|
| 0.2, 90° | 73.62 | 73.27 | +0.5 % |
| 0.3, 180° | 39.78 | 39.33 | +1.1 % |
| 0.5, 180° | 21.59 | 21.11 | +2.3 % |

**Against other programs and independent solutions.** The CalculiX, waveguide, pipe and laminate rows
re-run in [`test_independent_references.py`](../../services/sim/test_independent_references.py) (one
part for CalculiX), circuits in [`test_spice_netlist.cpp`](../../core/tests/test_spice_netlist.cpp),
fatigue in [`test_fatigue.cpp`](../../core/tests/test_fatigue.cpp), and vibration in
[`test_vibration.py`](../../services/sim/test_vibration.py).

| Solver | Reference | Largest difference |
|---|---|---|
| Static, tet10 | CalculiX, same mesh, three parts | displacement 0.00003 %; stress 0.3 to 1.1 % rms of the peak |
| Modal, tet10 | CalculiX, same mesh, three parts, six modes | 0.004 % |
| Vibration of a shaken beam: acceleration | Closed form, three gradings | 0.5 % |
| The same: stress in a shock | Beam theory followed step by step through three half-sine shocks | at most 1.4 % below and 16 % above |
| The same, random | One oscillator under white noise (Crandall and Mark) and under NASA's launch levels, 10 to 3000 Hz | 0.2 % |
| The same: stress, steady and random | Closed form with five modes | 0.6 % along the beam; 2.5 % at the clamp |
| Fatigue, five mean-stress rules | Hand calculation | none to 6 digits |
| Circuits: operating points | ngspice 47 | 0.01 % |
| Circuits: frequency response | ngspice 47 | below 0.01 % |
| Circuits: switching | ngspice 47 | error falls about 4 times per halved time step; slower where a diode has series resistance |
| Waveguide cutoffs, 160 cells | Analytic, first 8 modes | rectangular 0.014 %, circular 0.36 % |
| Looped pipe network | Separate solution of the same equations | 0.005 m³/h, 0.02 kPa |
| Laminate stiffness and strain | Separate derivation, unsymmetric four-ply | none to 12 digits |
| Ply failure factor, maximum stress, Tsai-Hill and Tsai-Wu | Separate derivation, 200 random stacks and loads | none to 14 digits |
| 3-D composite strips [0/90/0], [90/0/90] and 30°, five to six meshes each | Laminate beam theory | every accepted mesh within 5 % in deflection; the coarsest are refused |
| 3-D composite plate [0/90/0], length 4, 10 and 50 thicknesses | Exact elasticity (own derivation) | 0.8 to 1 % |
| 3-D composite plate [0/90/0], length 4 to 200 thicknesses, 12 x 12 quarter mesh | same | 0.3 to 0.6 % low in deflection |
| 3-D composite strip, NAFEMS R0031 test 1 | Published targets, read in two vendors' manuals; the original report was not read, and one support position is our reading | deflection within 0.2 %, peak stress 702 against 684 MPa, interlaminar shear 4.15 against 4.1 MPa |
| Thin 3-D strip, length 200 thicknesses | Beam theory | within 0.3 %. It was refused before |
| Cure stress and safety factor, cooling first and then load | Separate laminate theory, 200 random stacks | none to 13 digits; 52 of the 200 fail from cooling alone, and the tool says so |
| Stated rounding error of the 3-D solve | Same part at four or five places in space, 36 cases of five shapes | the real change was always below the stated error, by a factor of 1.3 or more |
| "Quasi-isotropic carbon epoxy" limit, 75 MPa | Separate search over every load direction, in plane and bending | lowest first-ply failure 75.2 MPa |
| OpenFOAM drag | See [Airflow](#airflow) | |

At a single hot spot two programs can differ much more than the rms figure: on one bracket the peak
was 35.0 MPa here and 29.3 in CalculiX. Refining the mesh gave 32 to 35.

**Linear against quadratic elements on the default mesh.** A bar 90 mm long, held at one end, bent
or twisted at the other, against beam and torsion theory in its free middle part. Bending is the
average error over the outer faces, twist the error of the peak. Measured in December 2026 on a
development version, before this change was combined with version 0.4.0:

| Case | tet4 | tet4 through a contact | tet10 | tet10 through a contact |
|---|---|---|---|---|
| 10 x 10 mm bar, bent | −34 % | −34 % | 0.0 % | 0.0 % |
| 10 x 10 mm bar, twisted | −43 % | −43 % | −0.5 % | −0.5 % |
| 20 x 2 mm strip, bent | −71 % | −71 % | −0.1 % | −0.1 % |
| 20 x 2 mm strip, twisted | −72 % | −73 % | +0.6 % | +1.1 % |

The largest single error with tet4 was −75 %, and movement was 22 to 73 % smaller than with tet10.
So a static result from tet4 has no safety factor. The eight tet10 cases must stay within 5 %:
`pytest services/mcp/test_element_order_live.py`. Time and memory of both element types:
`benchmarks/simsuite/element_order_size_study.py`.

**From the CAD part to the reported number.** The checks above start at the solver. These start from a
CAD part and go through meshing, face selection, unit conversion and the report, on the default mesh, with
the tools a user calls: [`test_end_to_end_theory_live.py`](../../services/mcp/test_end_to_end_theory_live.py).

| Part | Theory | Must agree within |
|---|---|---|
| Pulled bar: stress, movement, factor of safety | F/A | 0.2 % |
| The same bar in aluminium, and ten times larger | stress unchanged, stretch follows E and size | 0.1 % |
| Pulled plate with a hole | Heywood | 5 % |
| Tube under inner pressure: peak, and every node through the wall | Lamé | 5 % peak, 2 % rms |
| Twisted round shaft | Tr/J | 5 % |
| Natural frequencies of a clamped bar | Slender beam (Euler-Bernoulli) | 2 % |
| Buckling of a clamped column | Euler | 2 % |
| Tube crushed by outside pressure | von Mises, 1914 | between his value and the most that clamped ends can add |
| Heat through a tube wall: flux, and every temperature | logarithmic profile | 5 %, 0.8 °C of 80 |
| Sudden heat on one face of a steel block, after 0.1, 1 and 10 s | 2q√(t/πkρc) | 8, 4 and 0.2 % |
| One second of heat somewhere in 100 s, same block | the same formula | 3 % |
| The same block at 200 °C, one face suddenly at 20 °C | never above 200 °C | exact |
| Fatigue, zero to full load | Goodman by hand | 0.5 % |
| Fatigue, the same load pressing instead of pulling | Same amplitude, no penalty | 0.001 % |
| Fatigue, pulled along one side and pressed along the other | Mean = half the pull | 0.001 % |
| Fatigue, two posts that touch only when pushed down: 110 MPa of tension to 200 MPa of compression | 155 MPa by hand | 1 % |
| Fatigue, a block pushed to and fro in the hole of a strip | Goodman from the stresses of separate static studies, 307 MPa. The two ends alone would give 167 | 0.001 % |
| Fatigue, an arm that meets a stop under its middle at 62 to 77 % of the load | Beam theory: 66.7 MPa at the root when it touches, 15 % less at full load in the second case | 2 % |
| Static, an arm that meets a stop at 62 % of the load: the higher stress before | Beam theory: 66.7 MPa at 62 % of the load, 15 % less at the end | 2 % |
| Static, 40 arms over one to three stops at random places and gaps, once through (two of them kept in the tests) | The highest of 40 loads solved one by one, clear of sharp contact edges | 1.9 % below to 0.8 % above |
| Static, bolted rings pressed together: stressed most by the tightening | A study without load | 0.01 % |
| Fatigue, 24 arms over one to three stops at random places and gaps, once through (one of them kept in the tests) | Goodman for every pair of 41 loads solved one by one | never below; 1.2 % above, 9 % in one arm where a stop's sharp edge counts |
| Fatigue, 140 to 260 MPa on A36: yields on the first load | Yield strength over highest stress, 0.96 | 0.01 % |

**The two ends of a load cycle.** An alternating stress is half the difference between the stresses at the
two ends. Where the parts neither touch nor open, stress follows load, and one solve scaled to both ends is
exact. Contact opens and closes, and a bolt stays tight when the load is gone. Such a study is solved
at both ends, and the alternating stress is the von Mises stress of half the difference, taken in each element
before averaging. If a part flies off at one end, the study is refused and the error names that end.
A load that turns round also passes the unloaded state, where contact changes from one side to the other. A bridge
beside a pin is pulled whichever way the pin is pushed, so its two ends look alike although it goes slack between
them. That state therefore counts as a third point of the cycle, and each place gets the worst of its three pairs.
Between parts that touch without clearance stress follows load on either side of zero, so these three points
are exact. With clearance or bolts, stress can bend in between. The loads where it does are found and solved too.
A steel arm of 100 x 20 x 10 mm, held at one end and resting on a stop at the other, with 1000 N going down and
up: scaling one solve gave a factor of 4.5, and both ends give 2.2. Lifted off the stop it moves 0.372 mm, and
beam theory gives 0.375 mm.
The mean stress counts as its largest tension in any direction, at most its von Mises stress. Under a
compressive mean, Shigley's rule is the fatigue limit of a reversing load together with a check for
yielding, and both are applied. Residual stress is not known to the study: a weld that was not
stress-relieved holds tension of its own, so do not count on a compressive mean there.

**How large a movement is still small (A3).** A cantilever pushed sideways at its tip, linear theory
against the exact bending curve:

| Tip movement ÷ length | Movement too large by | Bending moment too large by |
|---|---|---|
| 0.1 | 1.0 % | 0.6 % |
| 0.5 | 22 % | 12 % |
| 1.0 | 66 % | 34 % |

A sheet that is held around its edge leaves the linear theory much sooner: once it sags about half its own thickness it also stretches, which makes it stiffer and pulls
on its supports. So a static study measures what its own movement `u` does, after Koiter:

1. The full strain is `ε(u) + η(u)` with `η = ½ ∇uᵀ∇u`. The linear solve leaves `η` out.
2. The part moves by `a u + a² v`. `v` is the movement that relieves the stretch `η` most while it does no work with the load: one more solve with the same
   stiffness, `K v = −∫Bᵀ C η − ∫ σ(u) ∇u · ∇N + μ K u`. A cantilever gets rid of all its stretch in this way, a sheet between walls of none that counts.
3. The energy is then a polynomial in `a`, and the load is in balance where `a + c₂ a² + c₃ a³ = 1`, with `c₂ = 3/2 · u·G u / u·K u` from the stress of the load and
   `c₃ = 4 (½∫η:C η − ½ v·K v) / u·K u` from the stretch that is left.

Step 2 can only lower the energy of the stretch, so where that is next to nothing without `v`, as in any stiff part, there is no second solve. This estimate read the sag of
a sheet up to 4 % too high and its stress up to 22 % too low. So where it changes the movement by more than 2 %, the whole balance is solved from there on, with every
shape the mesh can take: `K (u − u₀) + g(u) = 0`, with `u₀` the linear result and `g` what the full strain adds to the forces of the elements. It uses the matrix of
the study as it is (L-BFGS, 5 to 20 steps) and has settled when the forces left over are below 0.2 % of the load. The stress is that of the full strain,
`C (ε(u) + η(u))`, averaged at the nodes and read at a clamp like the linear one. Against exact solutions, with the highest von Mises stress:

| Part, steel | Sag: linear | Exact | Said | Pull on a support: exact, said | Stress: linear | Exact | Said |
|---|---|---|---|---|---|---|---|
| Strip between walls, 100 mm long, 1 mm thick, 0.02 MPa | 0.284 mm | 0.270 | 0.269 | 78.1, 77.8 N | 89.5 MPa | 89.3 | 89.9 |
| The same, 0.05 MPa | 0.709 mm | 0.573 | 0.572 | 352, 351 N | 224 MPa | 208.8 | 210.3 |
| The same, 0.1 MPa | 1.42 mm | 0.897 | 0.896 | 863, 862 N | 447 MPa | 370.0 | 372.8 |
| The same, 0.5 MPa | 7.09 mm | 1.927 | 1.926 | 4042, 4039 N | 2236 MPa | 1207 | 1219 |
| Round plate held around its edge, radius 50, 1 mm thick, 0.1 MPa | 0.533 mm | 0.475 | 0.474 | | 168 MPa | 164.4 | 165.3 |
| The same, 0.3 MPa | 1.60 mm | 1.014 | 1.014 | | 503 MPa | 432.1 | 433.2 |
| Cantilever 100 × 4 × 1 mm, 5 N | 24.9 mm | 23.6 | 23.8 | | | | |
| The same, 10 N | 49.8 mm | 41.1 | 43.5 | | | | |

The linear result of the strip has no pull at all. Screws that hold a thin cover are sized by it. An arm that bends far without a support to pull on turns too much for
these steps. It keeps the estimate, without a stress.

The real stress can also be the higher one. A bar of 200 × 10 × 6 mm is clamped at one end, pushed sideways with a small force `Q` at the other and pressed lengthwise. The sag grows
by `3 (tan x − x) / x³` and the bending at the clamp by `tan x / x`, with `x² = P L² / EI`. The estimate from one shape does not see that where the push does most of the work, so
from 50 times below the buckling load on the whole balance is solved. What the study says of the largest movement and the highest stress, in times the linear ones, against that theory
with the buckling load of the same mesh:

| Pressed with, of its buckling load | `Q` | Movement: theory | Said | Stress: theory | Said |
|---|---|---|---|---|---|
| 9 % | 20 N | 1.099 | 1.098 | 1.077 | 1.078 |
| 50 % | 5 N | 1.979 | 1.977 | 1.385 | 1.384 |
| 70 % | 2 N | 3.233 | 3.223 | 1.385 | 1.384 |
| 90 % | 1 N | 8.81 | 8.70 | 1.648 | 1.645 |
| 98 % | 0.1 N | 8.83 | 8.76 | 1.321 | 1.295 |

A post that is bolted to a block and pressed with 27 % of its buckling load moves 1.355 times as far, by the theory for a clamped one 1.361 times. Its bolts and the faces
between them are judged as the bent post really stands: with 63 % of the buckling load a push from the side adds 2.28 times as much to the difference between its two bolts as
without the press, by theory 2.36 times (`::test_a_post_that_is_pressed_pulls_harder_at_its_bolts`). A post that only friction holds gets
the warning `near_buckling` alone. The safety factor is that of the higher stress.
Checked by `services/mcp/test_buckling_and_sheets_live.py::test_a_thin_part_says_how_far_it_really_moves` and `::test_a_bar_that_is_pressed_while_it_bends_has_more_stress`.

**Thin lids on blocks or bolts.** The feet of a lid lie below its middle. In the linear result they turn outwards, push the blocks apart and press the lid lengthwise,
so it even seems near buckling. The real lid pulls. CalculiX 2.23 with large movement (CPE8, 4 elements through the lid) against a static study of the
same lid, 100 mm between its feet, 20 mm wide and 1 mm thick, on two blocks in one piece with it:

| Pressure | Sag: linear | CalculiX | Said | Pull on a block: linear | CalculiX | Said | Buckling factor |
|---|---|---|---|---|---|---|---|
| 0.02 MPa | 0.297 mm | 0.287 | 0.286 | −12 N | 62.8 | 62.3 | over 100 |
| 0.05 MPa | 0.743 mm | 0.615 | 0.613 | −31 N | 316 | 315 | 44.6 |
| 0.1 MPa | 1.485 mm | 0.966 | 0.964 | −62 N | 799 | 798 | 22.3 |
| 0.3 MPa | 4.456 mm | 1.677 | 1.675 | −187 N | 2457 | 2459 | 7.4 |
| 0.5 MPa | 7.427 mm | 2.083 | 2.082 | −312 N | 3819 | 3828 | 4.5 |

The floor of a can, radius 50 mm and 0.5 mm thick, with a wall as thin and 60 mm high, aluminium, against CalculiX 2.23 (CAX8): at 0.01 MPa 0.866 mm for 0.834, where
the linear result has 1.37, and at 0.05 MPa, where that one has 6.86 mm or 14 times the thickness, 1.95 for 1.84.

With a bolt through each foot the faces under it have to hold that pull by friction. At 0.1 MPa the linear result asks for 127 N and a slip safety factor of 7.5. With
the pull it is 763 N and 1.2. So a bolted study makes the same check, with the joint as it touches under the load, and adds the movement beside the
linear one to what each pressed face has to grip. The shanks of the bolts carry 11 to 15 N of it because the faces give a little, and the faces have to hold that as
well. The pull and the side force of each bolt itself stay those of the linear result: while the faces grip they change little.
A bolt presses only a ring around its hole, and there the lid gives more than in one piece with the block. CalculiX 2.23 in 3D (C3D20R, a quarter of the lid, joined to
the block in a ring of 5.5 mm radius and where it bends over the block's edge) has a sag of 1.020 mm and a pull of 785 N, and 826 N where the lid slides on that edge. The study
has 1.019 mm and 795 N on a support, and with a friction of 0.1 1.021 mm and 774 N.

A static result says `large_movement` when this changes the movement by more than 2 %, or when the part moves more than a tenth of its own size. It gives
no safety factor when it moves more than its size. A study with yielding gives the same figures while
nothing yields, and the warning alone once something does. Gaps that the bolts close while they are tightened change little: with
0.1 mm below the lid and a friction of 0.1 each foot has to hold 769 N, where the lid that lies flat has 774 N. Without this check the lid with 0.03 mm read
18 N and a slip safety factor of 34. Without `friction` the grip of points that close late counts from before they touched, so there a gap makes the force too
high: 929 and 1455 N with 0.1 mm. Gaps that only the load closes are solved for as described under **On a stop**. The estimate from one shape is given only ten times below the buckling load for a part that moves
further than in the linear result, and three times for one that moves less. The whole balance has no such limit. The pressure is taken to keep its direction.

**With heat** the load finds a part that is pressed or pulled already. The heat alone moves it by `T` and leaves the stress `σ₀ = C(ε(T) − αΔT)`, which takes one more solve. The steps
above then work on the movement by the load alone, and `σ₀` adds a term to the balance: `a (1 + c₁) + c₂ a² + c₃ a³ = 1` with `c₁ = 2∫σ₀:η / u·K u`. The strip of the
table between its walls, against the exact strip with the push of the heat in it:

| Pressure | Warmer by | Sag: linear | Exact | Said | Pull on a wall: linear | Exact | Said | Stress: linear | Exact | Said |
|---|---|---|---|---|---|---|---|---|---|---|
| 0.1 MPa | −50 °C | 1.42 mm | 0.417 | 0.416 | 3437 N | 3617 | 3625 | 587 MPa | 367 | 373 |
| 0.1 MPa | −20 °C | 1.42 mm | 0.640 | 0.639 | 1375 N | 1813 | 1815 | 534 MPa | 345 | 371 |
| 0.1 MPa | 5 °C | 1.42 mm | 0.975 | 0.973 | −344 N | 676 | 674 | 462 MPa | 382 | 385 |
| 0.05 MPa | 15 °C, 1.4 times from buckling | 0.71 mm | 0.855 | 0.854 | −1031 N | −246 | −249 | 286 MPa | 257 | 281 |
| 0.02 MPa | 15 °C, 1.4 times from buckling | 0.28 mm | 0.550 | 0.550 | −1031 N | −704 | −706 | 132 MPa | 169 | 192 |

The whole balance takes `σ₀` along too: the forces of an element are those of `C(ε(u) + η(u) − αΔT)`, turned with its surface. Where the stress reads high it is that of one node
where the clamp, which also holds the thickness of the warm or cold sheet, meets the side.

So the walls are pulled where the linear result has them pushed. A part that the heat alone bends until it stretches gets no figures unless it is pressed hard. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_heat_changes_how_far_a_thin_part_moves`.

**With contact and no bolts** a sheet can still be held by its supports while another part presses on it. Parts that only touch slide on each other as the sheet stretches, so the check
lets them, and says nothing where that alone changes the movement by more than 5 %. The strip of the table, pressed in its middle by a loose block 10 mm long, against the exact
strip with half the load at each edge of the block:

| Load | Sag: linear | Exact | Said | Pull on a wall: linear | Exact | Said |
|---|---|---|---|---|---|---|
| 100 N | 1.372 mm | 0.885 | 0.882 | 0 | 824 N | 821 |
| 200 N | 2.745 mm | 1.280 | 1.276 | 0 | 1710 N | 1704 |
| 400 N | 5.489 mm | 1.757 | 1.752 | 1 N | 3185 N | 3178 |

A small gap that closes does not matter: with 0.05 mm below the block the 400 N give 1.758 mm and 3179 N.

**On a stop.** Where the load brings a sheet to rest on another part, no single shape describes the way there. Then the whole balance is solved: with `u` the movement,
`K (u − u₀) + c(u) − c(u₀) + g(u) = 0`, where `u₀` is the linear result, `c` the forces where parts touch, which can open and close, and `g` what the full strain
`ε + ½ ∇uᵀ∇u` adds to the forces of the elements. It starts from `u₀`, and where other
points touch in the end the matrix is made anew. The strip with a stop of 10 mm 0.6 mm
below its middle, against the exact strip (clamped beam with the tension of its own stretch, finite differences, the stop as a limit):

| Pressure | Sag: linear | Exact | Said | Pull on a wall: exact | Said | Stress: linear | Exact | Said |
|---|---|---|---|---|---|---|---|---|
| 0.05 MPa | 0.600 mm | 0.573 | 0.570 | 352 N | 349 | 204 MPa | 208.8 | 212.9 |
| 0.1 MPa | 0.600 mm | 0.600 | 0.600 | 413 N | 408 | 264 MPa | 276.0 | 282.3 |
| 0.3 MPa | 0.625 mm | 0.616 | 0.615 | 571 N | 570 | | 473.3 | |
| 1 MPa | 1.077 mm | 0.909 | 0.907 | 1883 N | 1873 | 1254 MPa | 1122.9 | 1194 |

The stress is that on elements of 3 mm. On elements of 1.5 mm it is 274.9 MPa at 0.1 MPa and 1159 MPa at 1 MPa. At the lower loads the linear stress is the lower one.

The linear strip has no such pull, and at 0.05 MPa it touches a stop that the real one does not reach. As the sag can stay the same while the pull is twice the load, the
warning also comes when the supports carry more than a tenth of the load besides. A lid on one M5 bolt at each end with that stop, 0.1 MPa and a friction of 0.1: CalculiX with
large movement has a pull of 313.6 N on a block, the study 314.6 N, and each foot has to hold about that. The linear result has 12 N, a slip safety factor of 52. Only
faces that the bolts clamp count as gripping; the lid slides on the stop. Without `friction` it sticks there too, and the feet read 375 and 217 N. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_a_strip_that_comes_to_rest_on_a_stop_pulls` and `::test_a_bolted_lid_that_comes_to_rest_on_a_stop_pulls_at_its_bolts`.

**With heat** the balance starts from the heated linear result in the same way. The strip over that stop at 0.1 MPa, warmer or colder than its walls, which a minus sign shows pressed together:

| Warmer by | Pull on a wall: linear | Exact | Said | Stress: linear | Exact | Said |
|---|---|---|---|---|---|---|
| −10 °C | 689 N | 1084 | 1090 | 299 MPa | 304.7 | 326 |
| 8 °C | −552 N | −121 | −137 | 290 MPa | 247.9 | 269 |
| 15 °C | −1035 N | −600 | −611 | 317 MPa | 232 | 294 |

The stop grows and shrinks too. The stress is that at a rigid wall, which also keeps the strip from getting thicker there; the exact strip leaves that out. Checked by
`::test_a_heated_strip_that_comes_to_rest_on_a_stop_pulls`. Bolted parts take no heat in this study.

**Held by friction alone.** A post that stands on a plate under its load bends like one that is clamped, but the points under it lift off and slide as it does. The balance is solved with both:
each point holds up to its friction times the pressure on it. A steel post of 20 x 20 x 300 mm on a loose plate, pushed sideways at its top, against beam theory with the buckling load of the
study, `3 (tan x − x) / x³` with `x² = P L² / EI`:

| Load on top | From the side | Buckles at | Sideways movement grows: theory | Said |
|---|---|---|---|---|
| 30 kN | 100 N | 2.33 | 1.74 | 1.73 |
| 30 kN | 300 N | 2.33 | 1.74 | 1.75 |
| 50 kN | 150 N | 1.40 | 3.49 | 3.44 |

Before, such a part had only the warning `near_buckling`. Without `friction` nothing holds it, and it keeps that. Checked by `::test_a_post_that_friction_holds_bends_more_as_it_is_pressed`.

A cover that lies on its supports without bolts can pull on them with no more than the friction there. That pull is not given. Checked by
`services/mcp/test_buckling_and_sheets_live.py::test_a_strip_that_a_block_presses_on_stretches_too`.

**Frequencies under such a load.** A sheet that stretches is stiffer, and a frequency study with a steady load did not know that. It now finds `w` from the whole balance in the same way and takes
the modes about the part as it really stands: `K = ∫ B(w)ᵀ C B(w) + ∇Nᵀ S ∇N`, with `B(w)` the strain of a small movement on top of `w` and `S = C(ε(w) + η(w) − αΔT)`. The strip between its
walls, against small vibrations about the exact sagged strip. First frequency:

| Pressure | Warmer by | Exact | Said | Before |
|---|---|---|---|---|
| none | 0 | 545.6 Hz | 546.4 | 546.4 |
| 0.02 MPa | 0 | 586.8 Hz | 587.4 | 546.4 |
| 0.05 MPa | 0 | 711.1 Hz | 711.7 | 546.4 |
| 0.1 MPa | 0 | 893.6 Hz | 894.3 | 546.5 |
| 0.3 MPa | 0 | 1325.8 Hz | 1326.9 | 546.7 |
| 0.1 MPa | −20 °C | 904.6 Hz | 905.4 | |
| 0.05 MPa | 15 °C, 1.4 times from buckling | 745.7 Hz | 746.3 | 296.6 |
| 0.02 MPa | 15 °C | 535.7 Hz | 536.1 | 296.6 |

The second and third are within 0.2 % too. Not for a part that turns.

The stress of the steady load is then that of the full strain at `w`, its supports carry the pull too, and a small movement `φ` on top makes the stress `C (ε(φ) + sym(∇wᵀ ∇φ))`: a sagged sheet
also stretches as it swings. The strip shaken with 100 g far below its first frequency, which is as if 0.00765 MPa came and went. Highest von Mises stress, and the pull on a wall:

| Pressure | Steady stress: exact | Said | Swinging: exact | Said | Steady pull: exact | Said | Swinging: exact | Said |
|---|---|---|---|---|---|---|---|---|
| none | 0 | 0 | 34.0 MPa | 34.6 | 0 | 0 | 0 | 0 |
| 0.02 MPa | 89.3 MPa | 89.9 | 33.3 MPa | 33.8 | 78.1 N | 77.8 | 54.3 N | 54.7 |
| 0.1 MPa | 370.0 MPa | 372.8 | 22.2 MPa | 22.5 | 863 N | 862 | 76.3 N | 76.5 |
| 0.3 MPa | 839.7 MPa | 847.1 | 15.4 MPa | 15.6 | 2607 N | 2603 | 59.3 N | 59.2 |

The pressed bar of the table above has the same steady stress here as there: 48.7 MPa with half of its buckling load, where the linear stress is 35.2. A part that is bolted keeps the linear
steady stress. Checked by `::test_shaking_counts_how_a_load_stretches_a_sheet`, `::test_shaking_counts_how_a_pressed_bar_bends` and `services/mcp/test_buckling_and_sheets_live.py::test_a_sheet_that_a_load_stretches_vibrates_faster`.

**A life under such a load.** A fatigue study solved the full load once and took its share of that stress at each end of the cycle. Where a part moves that far its stress does not
follow the load, so both ends are solved, and no load between them when the load reverses, each with the stress of the full strain at `w`. The range is the von Mises stress of the
difference of two such states. Goodman's stress against the exact cycle of the strip above and of a bar 200 mm long, 10 x 6 mm, pressed with half of its buckling load and 5 N from the side
(its second order bending, `ν = 0`):

| Part | Cycle | Exact | Said | Share of the stress of one solve |
|---|---|---|---|---|
| Strip, 0.1 MPa | nothing to full | 186.7 MPa | 192.9 | 228 |
| Strip, 0.1 MPa | to and fro | 332.3 MPa | 342.1 | 447 |
| Bar, pressed | nothing to full | 24.4 MPa | 24.5 | 17.6 |
| Bar, pressed and pulled | to and fro | 39.7 MPa | 42.1 | 35.2 |

The strip reads high at the clamp, as on any mesh. The last bar reads high because a static study keeps the linear stress of a bar that is pulled, which is above the real one. The stress beside a
weld does not count this, and the result says so. Checked by `::test_a_life_counts_how_a_sheet_stretches` and `::test_a_life_counts_how_a_pressed_bar_bends`.

**With friction that is solved for** the feet slide outwards a little in the linear solve, and the pull of the lid goes against that, so they grip again. The pull is therefore solved with
everything gripping that touches, and each clamped face has to hold all of it. The lid of the table at 0.1 MPa on one M5 bolt at each end pulls with 799 N (CalculiX):

| Friction | Needed: before | Now | Safety against sliding: before | Now |
|---|---|---|---|---|
| Not solved for, 0.15 assumed | 791 N | 791 N | 1.20 | 1.20 |
| 0.2 | 16 N | 784 N | 78 | 1.61 |
| 0.1 | 21 N | 797 N | 29 | 0.79: it slides |

Checked by `services/mcp/test_buckling_and_sheets_live.py::test_the_bolts_of_a_thin_lid_have_to_hold_its_pull`. The stress and the sliding shown are still those of the linear solve.

To run it again: `test_fea_buckling`; `test_buckling_and_sheets_live.py`.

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
| Fatigue | The mean-stress penalty depended on how the load was written, and compression got it too. It now counts where the mean pulls |
| Fatigue | With contact or bolts one solve was scaled to both ends of the cycle. A part that rests on a stop one way and is free the other way got the stress of the supported end twice, 29 % too low in the example below. Both ends are now solved |
| Static with contact | A study told only of the full load. An arm that meets a stop on the way can be stressed 30 % more before that. The study now says at which load the stress is highest, and the safety factor there |
| Fatigue | Only the two ends of the cycle counted. An arm that meets a stop on the way is stressed most just then: 122 MPa at its bolt hole at 24 % of the load, 94 at full load. It showed a safety factor of 3.9 instead of 2.9. The load where parts begin or stop touching is now found and solved |
| Fatigue | A part that yields on the first load could still get an infinite life. A36 steel between 140 and 260 MPa showed a safety factor of 1.67, though it yields at 250. The highest stress is now checked against yield, and such a part gets no life |
| Buckling | A stocky part got only its buckling factor, although it yields long before. The result now also gives the load factor at which it yields, and says which comes first |
| Buckling | The pressure on a wall kept its direction while the wall moved. A long tube under outside pressure then stood up to a third more than it really does |
| Buckling | A tube pressed evenly from all sides was refused, or got a "critical load" in newtons that was only the unevenness of the mesh. It now gets a critical pressure |
| Buckling | From the Copilot, the mesh was 8 mm whatever the part. A tube with a 1 mm wall read a quarter too strong or more, without a warning. The size now suits the part, and the result states how much too high it reads |
| Large models, Linux | A factor past 2³¹ entries (about 1.4 million unknowns in a solid) crashed the program |
| Circuits | Zener breakdown, transistor gain effects, PNP and PMOS polarity, body diodes and junction capacitance were missing or wrong. Errors ranged from 10 % to several times the right value |
| Airflow | OpenFOAM drag was described as "trustworthy" and within 10 to 15 % of experiment, while a cube read 61 to 66 % high. The set-up has since been replaced; see [Airflow](#airflow) |

### Sudden heating and cooling

A steel bar of 40 × 10 × 10 mm at 200 °C with one end suddenly at 20 °C. Largest error of any
node against the exact error function, and the highest temperature before it is limited (P12):

| Elements | 5 mm | 2.5 mm | 1.25 mm |
|---|---|---|---|
| Consistent, after 1 s | 5.8 °C | 1.3 | 0.6 |
| Lumped, after 1 s | 13.9 | 7.8 | 2.8 |
| Consistent, after 5 s | 0.8 | 0.15 | 0.13 |
| Lumped, after 5 s | 6.0 | 1.8 | 0.6 |
| Highest temperature, consistent | 206.8 | 205.5 | 200.9 |
| Highest temperature, lumped | 215.7 | 214.0 | 209.4 |

The same block through `run_fea_thermal`, on the element size that the engine picks, heated on one face with 200 kW/m².
Error of the highest temperature rise, against 2q√(t/πkρc):

| After | 0.1 s | 1 s | 10 s |
|---|---|---|---|
| Consistent | +6.2 % | +2.7 % | 0.0 % |
| Lumped | −12.0 % | +3.6 % | +0.1 % |

The error is large while the heat has not got through the first element. The result then warns with `heat_layer_thin`.
**Heat pulses.** Each step spreads the heat of its time evenly, so a step longer than a pulse hides the peak. The engine
takes ten steps in the shortest pulse, up to 2000 in all. Peak rise of a 5 mm aluminium plate, 50 W/cm² on one face:

| Heat | 200 steps, as before | Chosen by the engine | 10,000 steps |
|---|---|---|---|
| Once for 1 s, in 100 s | 45.26 °C | 45.59 | 45.67 |
| 0.25 s of every second, 60 s | 235.9 | 239.1 | 239.6 |
| 1 s of every 10 s, 300 s | 123.1 | 125.5 | 125.7 |

With a time step of your own that is too long for a pulse, the result says about how many degrees are missing.

Steady heat has no such layer. The highest temperature of a finned heat sink and of a steel plate with a small hot pad, and
the lowest of a bracket, were within 0.4 % of a mesh with 10 to 90 times as many nodes.

### Parts that do not lie along the axes

The mesh is filled from a grid along X, Y and Z. Until version 0.4.0 a tilted part got dents along
its edges, and its stress was wrong in every kind of study. The part is now turned until its main
faces lie along the axes, meshed, and turned back.

Measured on a steel bar of 20 × 10 × 100 mm and an L bracket at the default setting with tet10,
tilted 20 and 37 degrees about one axis, and about two and three axes:

| Quantity | Theory | Straight | Tilted, before | Tilted, now |
|---|---|---|---|---|
| Tension, peak stress at mid length | 20 MPa | +0.2 % | +37 to +90 % | +0.2 % |
| Bending, peak stress at mid length | beam theory | −1.4 % | +11 to +27 % | −1.4 % |
| Tension, movement | 0.0100 mm | 0.00996 | 0.0120 to 0.0463 | 0.00996 |
| L bracket, factor of safety | – | 8.35 | 1.27 to 4.61 | 8.35 |
| First natural frequency of the clamped bar | 815 Hz | 816 | 799 to 810 | 816 |
| Buckling load of the clamped bar | 82.2 kN | 82.4 | 79.9 to 80.3 | 82.4 |
| Largest heat flux, 80 °C across the length | 40 kW/m² | 40.0 | 59 to 92 | 40.0 |

Two blocks that press on each other, or are glued, were tilted together and turned 30 degrees
against each other. The contact force follows the joint and equals the load. Peak stress differs
by up to 3 % between the positions, because the peak sits on a sharp edge.

A stem glued to its base and bent (3 mm elements) moves the same when straight and when tilted 37
degrees. Tilted about three axes it moved 4 to 5 % less, and the result carried the `mesh_shape`
warning: from there the nearest right-angled position is a different one, and the grid cut the
steps of the part differently.

Since December 2026 most parts are no longer filled from a grid, see the next section.
To run it again: `test_mesh_shape`.

### The shape of the mesh

Until December 2026 the grid filled sharp inward corners in part, stepped edges that crossed it, and cut
the rims of bores. The mesh now starts from the part: a node on every corner, a chain of nodes along
every edge, then the faces, then the inside. The grid is the fallback when that fails. Straight tubes
and parts made of boxes that fit the element size are meshed in regular layers, which also hold every edge.

Largest distance between the edges of the part and the edges of the mesh, straight-sided elements, at the
coarse, default and fine settings:

| Part | Grid mesh | Now |
|---|---|---|
| L bracket with holes | 0.97 / 0.78 / 0.64 mm | 0.14 / 0.12 / 0.10 mm |
| Plate with slot and notch, 2 mm thick | 0.94 / 1.00 / 0.61 mm | 0.04 / 0.04 / 0.03 mm |
| Wedge | 0.93 / 2.87 / 0.39 mm | 0 |
| Chamfered block | 1.13 / 1.44 / 0.77 mm | 0 |
| Stepped block with inner corners | 0 / 2.28 / 1.15 mm | 0 |
| The same, tilted | 0 / 1.32 / 1.35 mm | 0 |
| Plate with holes | 1.59 / 0.62 / 0.45 mm | 0.16 / 0.11 / 0.06 mm |
| Quarter tube, bore radius 20 mm | 1.87 / 1.40 / 1.11 mm | 0.25 / 0.13 / 0.09 mm |
| Block with a hole that touches its edge | 3.66 / 1.27 / 1.27 mm | 0.07 / 0.07 / 0.07 mm |
| Pin that rests in a wider bore | 1.90 / 0.72 / 0.40 mm | 0.12 / 0.10 / 0.06 mm |
| Ring of a propeller guard | 1.17 / 0.96 / 0.68 mm | 0.09 / 0.21 / 0.03 mm |

On a round edge the rest is the height of the arc over a straight element side. Quadratic elements,
the default, follow the arc.

A 30 × 25 × 2 mm plate with a slot and a notch, free, first four natural frequencies with tet10. Largest
error against a 0.6 mm mesh:

| Element size | Grid mesh | Now |
|---|---|---|
| 4.5 mm | 9.0 % | 2.3 % |
| Default | 3.0 % | 0.35 % |
| 0.8 mm | 0.9 % | 0.08 % |

**What the result says about its own mesh.** Aluminium parts, held at one end, first six modes. The real error
is against the finest mesh tried, 2 or 3 mm:

| Part | Elements | Really too high by | Stated |
|---|---|---|---|
| Plate 100 × 60 × 2 mm | 40 mm | 2.5 to 18 % | 2.3 to 23 % |
| | 10 mm | 1.0 to 4.2 % | 1.0 to 6.1 % |
| | default, 2 mm | the finest | 0.2 to 0.5 % |
| Bar 150 × 10 × 10 mm, bending | 40 mm | 1.5 to 9.2 % | 1.3 to 8.9 % |
| Bar, twisting | 40, 20 and 10 mm | 8.2 to 8.6 % | 22 to 33 % |
| | default | 0.8 % | 1.6 % |
| Angle bracket with two holes | 10 mm | 0.7 to 4.1 % | 1.8 to 7.7 % |
| | default | 0.1 to 0.3 % | 0.3 to 1.8 % |
| Block 40 × 30 × 50 mm | 40 mm | 1.6 to 7.3 % | 0.7 to 13 % |
| | default | 0.1 to 0.2 % | 0.1 to 0.2 % |

On the coarse meshes the stated error was between 0.4 and 4 times the real one, and largest against it where a
bar twists with one element across. On the bracket's default mesh it was up to 7 times the real one, which is then
below 0.3 %. None of these parts reached on its default mesh the 3 % where the warning starts. Every mesh with a mode really more than 3 % too high was
warned about, but the mode that the warning names need not be the first such one.

**Sharp inner corners.** Where two walls meet in a sharp inner corner, the stress has no limit, and what the elements miss there falls only about as fast as they
shrink: half the size, half the error, for eight times the elements. In parts of thin walls that was most of the error. A sheet of 200 × 150 × 1 mm without such a corner
read 0.04 % too high, an open box 1.5 % or more. So frequency and buckling studies halve the elements beside such edges until they are four times
smaller, and [static studies](#sharp-inner-corners) do too. Their number goes with the length of the edges, so this costs up to five times the nodes. It stops earlier at 100,000 elements (or twice those before), or
where the memory asks for fewer. Aluminium parts held at one face, six modes, default mesh:

| Part | Before: nodes, stated | Now: nodes, stated | The frequencies fell by |
|---|---|---|---|
| Bracket with two holes, 4 mm | 20,506, up to 1.4 % | 34,376, up to 0.4 % | 0.0 to 0.5 % |
| Clevis, 5 mm | 17,617, up to 2.8 % | 54,371, up to 0.7 % | 0.3 to 0.9 % |
| Plate with three ribs, 3 mm | 91,105, up to 1.1 % | 172,453, up to 0.3 % | 0.0 to 0.3 % |
| Open box with a post and holes, 2.5 mm | 27,462, up to 4.1 % | 127,998, up to 1.0 % | 0.4 to 1.6 % |
| Open box, 3 mm | 100,675, up to 1.6 % | 141,277, up to 0.6 % | 0.3 to 0.5 % |

For comparison, the clevis with 56,381 nodes of one size all over still states 1.6 %. Elements eight times smaller lower the box with the post by another
0.04 to 0.17 %. The buckling load of that box, pushed at its rim, fell by 1.6 % (stated 5.1 %, now 1.4 %), and that of the clevis by 0.8 % (2.7 %, now 0.6 %). A real
corner has a small radius. Draw it where it matters: the study then has the right stress there too.

Parts made of flat walls at right angles get a grid that keeps two layers in each wall. It is now used up to walls of two element sizes. Before, a finer setting
could push the elements just below the wall, and one layer took the place of two: at fineness 0.9 the open box read 1.2 % higher than on the default mesh.
([C++] `frequencies of a part with inner corners are right on the default mesh`, `a finer setting never takes a layer from the walls of a box`)

Linear elements read frequencies 2 to 145 % too high on their default mesh, most on the thin plate. The result says so, and the app
does not solve a vibration response with them.

A quarter tube, bore 20 mm, outside 40 mm, 30 mm high, default mesh:

| Quantity | Theory | Grid mesh | Now |
|---|---|---|---|
| Force of 50 MPa on the bore, each direction | 30000 N | 28505 and 28340 N | 30000 and 30000 N |
| Von Mises stress at the bore | 116.7 MPa | 49 to 144 MPa | 114.3 to 117.1 MPa |
| Largest heat flux, 80 °C across the wall | 288.5 kW/m² | 550.8 | 283.8 |

**Smaller elements at a contact.** The size asked for with `interface_size_mm` holds inside the part as
well as on its surface, and round rims beside the contact keep their shape. Until December 2026 the elements
right below a fine contact face could be nine times too long, and the rims were bent inward by about 0.05 mm.

**Bodies that touch along a line only**, such as a pin that rests in a wider bore, are meshed each on its
own. A line carries no load, so nothing passes between them until you declare a contact or set
`bond_gap_mm`. The mesher's note names the bodies.

**What it still cannot hold.** Where two faces touch, the gap between them narrows to nothing, and no
element fits in the last of it. The mesh stops there at a fiftieth of the element size, and its note says
where. A part whose faces close in on each other over a large area still uses the grid, with the warning.

**One element through a thin wall.** A linear element cannot bend there, a quadratic one can. Cantilevers 120 mm long and 30 mm wide, loaded at the end, against beam
theory, and a strip with a hole of 8 mm pulled lengthwise:

| Part | Elements | Movement, share of theory | Highest stress, share of theory |
|---|---|---|---|
| Plate of 2 mm | 2 mm | 1.000 | 1.00 |
| Plate of 2 mm | 15 mm | 0.996 | 1.02 |
| Plate of 1 mm | 8 mm | 0.998 | 1.02 |
| 1 mm with a hole | 0.7 to 8 mm | the same within 0.2 % | the same within 0.8 % |

Until January 2, 2027 the results of such plates said that a single element across a wall cannot bend, and below half an element across that they do not establish safety in
bending. Flat plates no longer get either, with bores or without. Parts with curved thin walls or sharp inner corners that no special mesh fits keep the second one. They bend almost as they
should: half a shell of radius 30 and 1 mm moves 6 % too little with elements of 8 mm, a bent bracket of 1 mm moves 2 % too little. But the stress at their sharp inner corners
comes out at about half of that with elements of 0.9 mm, and the note on the mesh now says that.

**Checked by.** `services/mcp/test_end_to_end_theory_live.py::test_one_element_through_a_thin_plate_bends_as_it_should`.

**Small holes in a plate** keep a round wall. Until December 2026 the clean-up of thin elements could pull
nodes of the wall into the plate, by 0.24 mm for a 2 mm hole and 0.12 mm for a 1 mm hole. The `mesh_shape`
warning looks for such dents. A 100 × 50 × 5 mm steel plate with one hole, pulled with 10 MPa, at the
default element size of 3.3 mm:

| Hole | Largest principal stress in a thin sheet | Solved | Largest von Mises stress | Elements |
|---|---|---|---|---|
| 10 mm | 31.4 MPa | 32.6 MPa | 31.0 MPa | 24192 |
| 4 mm | 30.2 MPa | 31.5 MPa | 29.5 MPa | 21384 |
| 2 mm | 30.0 MPa | 31.4 MPa, was 40.4 MPa | 28.3 MPa | 10813, was 40368 |
| 1 mm | 30.0 MPa | 31.3 MPa | 29.6 MPa | 14843 |

The plate is thicker than its smallest holes are wide. The material around such a hole holds its wall in the
direction of the thickness, so the stress there is not that of a thin sheet: the principal stress is a little
higher and the von Mises stress a little lower.

To run it again: `test_mesh_shape`, and `benchmarks/simsuite/mesh_fidelity.py` for the table.

### Which elements belong to a face

A load or support names a face of the CAD part, and the solver has to find the element faces on it. Three things decide: the element face lies on the CAD surface,
its middle lies inside the outline of the CAD face, and it looks outwards on the same side.

- The outline is exact. A cylinder, cone, ball or torus is unrolled into an angle and a height (or a second angle), its edges become lines within 0.002 mm, and a ray
  from the point counts how many it crosses: an odd number is inside. The ray runs along the seam where the surface closes, so it never crosses that one.
  Free-form faces still go by points on them.
- The side matters where the wall is thinner than the reach in which an element face counts as being on the surface, 0.15 of its own size.

| Case | Exact | Before | Now |
|---|---|---|---|
| Pressure inside a tube, radius 100, wall 1, hole of 10 mm: share of the face | 1 | 0.79 | 1.000 |
| The same: movement, for a free tube without a hole 0.50 µm | | 1.92 µm | 0.70 |
| Radius 100, wall 10, with a hole and a slot, outside: share of the face | 1 | 0.85 to 0.88 | 1.000 |
| Floor of a can, 0.5 mm thick, elements of 6 mm: force of the pressure inside | 78 N | 23 | 78 |
| The same: movement (1.37 mm with fine elements) | | 0.04 mm | 1.11 |

The last row is what such wide elements are worth, and the result says so. Bores, cones, dimples, grooves and bosses, mirrored and read from STEP, are covered to 0.1 %.

To run it again: `test_fea_prepare`; `test_end_to_end_theory_live.py -k pressure`.

### Sharp inner corners

The peak stress at a sharp inward corner has no finite value (A8), however exact the mesh is. The angle of
the corner alone sets how fast it rises (Williams 1952): 37.1 % for each halving of the elements at a right
angle. An L bracket with 10 mm walls, held at one end and bent open at the other:

| Elements | Peak at the inner edge | Rise | Peak in the rest of the part | Movement |
|---|---|---|---|---|
| 4 mm | 235.3 MPa | | 118.1 MPa | 0.1850 mm |
| 2 mm | 340.6 MPa | 45 % | 116.3 MPa | 0.1856 mm |
| 1 mm | 499.8 MPa | 47 % | 114.1 MPa | 0.1858 mm |

The highest single node scatters with the shape of its elements. The mean stress along the middle of the edge rises 1.98 times while the elements there get 3.9 times
smaller; the angle asks for 1.86 times.

With a 4 mm radius in the corner the peak settles, at 157.3 and then 159.0 MPa.

So a static or fatigue result whose peak lies at such an edge says so. It keeps the number, marks it, and
gives the peak and the safety factor for the rest of the part beside it. The rest leaves out the elements
that touch the edge and the stress that falls away from it, up to 0.4 of the wall thickness. A hole beside
the edge, where the stress rises again, stays in. The convergence study never calls a marked value converged.

- The values for the rest serve a ductile part under a steady load. A brittle part, or one under a changing
  load, cracks at such a corner first: draw its real radius and solve again.
- Not marked: point loads, the edges of a fixed face, and the edge where two bonded bodies meet.

The elements beside such an edge are up to four times smaller than the others, in static, fatigue, frequency and buckling studies of a STEP part. That is not for the
peak, which has no value, but for the rest: a corner with coarse elements makes the whole part too stiff. Aluminium parts held at one face and pushed at another,
default mesh:

| Part | Nodes | Movement | Against the finest mesh | Peak off the corner, and from which distance |
|---|---|---|---|---|
| Clevis, 5 mm, one size | 17,617 | 0.1902 mm | 1.6 % low | 53.1 MPa from 3.3 mm |
| Clevis, 5 mm, finer corners | 54,371 | 0.1927 mm | 0.3 % low | 55.4 MPa from 1.6 mm (finest: 54.5) |
| Open box with a post, 2.5 mm, one size | 27,462 | 0.03458 mm | 2.5 % low | 10.4 MPa from 3.7 mm |
| Open box with a post, finer corners | 127,998 | 0.03544 mm | below 0.1 % low | 11.6 MPa from 1.0 mm (finest: 11.8) |

So the marked value itself is now higher than before on the same setting, up to twice as high in these parts, and its safety factor lower. Neither was ever a property of
the part. ([C++] `frequencies of a part with inner corners are right on the default mesh`)

To run it again: `test_inner_corner`.

### Parts that press on a sharp edge

The same holds where a part bends over the sharp edge of another one. A steel arm of 120 x 20 x 10 mm, held at one end,
bends over a square stop with 2000 N at its tip. Beam theory gives 360 MPa over the edge of the stop:

| Elements | Peak | Factor of safety | Peak in the rest of the part | Factor of safety there |
|---|---|---|---|---|
| 10 mm | 350.0 MPa | 1.06 | 348.4 MPa | 1.06 |
| 5 mm | 452.3 MPa | 0.82 | 359.2 MPa | 1.03 |

The peak is marked in the same way when more than three quarters of the contact force sit on such edges, or more than half
where the edges are a small part of the contact. The rest leaves out the elements that touch the edge. When the peak lies
elsewhere, the result says so and its safety factor stands.

Tight bolts press the parts together many times as hard as the load does, so in a bolted joint such an edge holds only a small share of the force. There an
edge counts where it takes more than three quarters of the force within three elements of it and the stress is within a tenth of the peak. A plate of
10 mm, bolted down at one end with an M8 bolt, that 300 N bend over the sharp end of an equal plate below:

| Elements where the plates touch | Stress at the edge | Highest stress of the rest | Stated mesh error before | Now |
|---|---|---|---|---|
| 2.4 mm | 193 MPa | 99 MPa | | 28 % |
| 1.6 mm (automatic) | 112 MPa | 108 MPa | 37 % | 18 % |
| 1.2 mm | 408 MPa | 121 MPa | | 15 % |

The rest is the metal just outside the bolt, and its stress still rises with a finer mesh, as the stated error says.

**A clamp right beside a bolt** is another matter. The stress at a fixed face is read further in, and there the squeeze of the bolt counts and not
the clamp. With the clamp 2.5 mm from the nut the same joint read 180, 137 and 173 MPa with elements of 2.4, 1.6 and 1.3 mm, and with 1 mm between them 275 and 175.
No stated error covers that. So where the reading starts in the cone of metal that the bolt presses together, the result gives none and
says with `clamp_beside_bolt` to hold the part farther away. With 8 mm between clamp and nut, a little less than the plates are thick, it gives one again.
A vibration study takes the squeeze of the bolt off before it reads the clamp. Shaken with 5 g, the joint with 1 mm between clamp and nut reads 259, 247 and 258 MPa with elements of 4,
3 and 2.3 mm, inside the error it states, so it needs no such warning.

To run it again: `test_fatigue`, "an arm bent over a sharp edge is judged by the stress beside it", and
`services/mcp/test_fea_contact_live.py::test_the_edge_that_a_bolted_plate_bends_over_is_set_aside` and `::test_a_clamp_right_beside_a_bolt_gives_no_mesh_error`.

### The metal under a tight bolt

A bolt presses hard on the metal under its head. Pressing it past its yield strength is no failure by itself, because the
metal around holds it in. The bolt check limits the pressure instead, to the ultimate strength where that is known. The
safety factor used to count that pressure as well, so one result could say that the joint holds and that the part yields.

Two plates of A36 steel (yield 250 MPa, 12 and 15 mm thick) under an M5 bolt of grade 12.9 with 10.3 kN of preload and no
other load. The head presses with 312 MPa, and 400 are allowed:

| Element size, quadratic | Highest stress | Safety factor with the squeeze | Highest stress without it | Safety factor without it |
|---|---|---|---|---|
| 5 mm | 333 MPa | 0.75 | 178 MPa | 1.40 |
| 3.5 mm | 347 MPa | 0.72 | 150 MPa | 1.66 |

Only the pressure that tightening alone puts between head and nut is set aside, in every direction, because the seat also
pushes the metal inwards to the hole. The stress from the loads and any tension from the tightening count as before. The
result keeps the first values and marks them in `summary.bolt_squeeze`. A head that presses harder than its limit gets no
such mark. The value without the squeeze still depends on the mesh when the elements are as large as the seat, as here.

Beside a clamp, the lines that read the stress at the clamp could lead into the squeezed metal and report its stress at the
clamp. Two steel plates, 15 and 12 mm thick, held at one side 18 mm from an M5 bolt with 7 kN of preload, and 1 kN of pull:

| Element size, quadratic | Highest stress without the squeeze, before | Now | Stated mesh error, before | Now |
|---|---|---|---|---|
| 5 mm | 121 MPa | 121 MPa | 46 % | 46 % |
| 4 mm | 180 MPa, at the clamp | 102 MPa, beside the head | 189 % | 44 % |
| 3 mm | 106 MPa | 106 MPa | 27 % | 27 % |
| automatic | 143 MPa, at the clamp | 106 MPa, beside the head | 140 % | 27 % |

Only the upper plate of that model had a hole. With both drilled the automatic mesh gives the same 106 MPa and 27 %.

The stated error of a stress without the squeeze leaves out the share of the squeeze as well. It is still on the safe side: in a
block with the same bolt, elements of 3 and 1.3 mm give 115 and 99 MPa, and the stated error is 41 and 49 %.

The table above has elements of one size. The mesh is now finer under every head and nut: six elements from the axis of the bolt to
the edge of its seat. On the same joint, with both plates drilled:

| Elements to the edge of the seat | Elsewhere | Highest stress without the squeeze | Stated mesh error |
|---|---|---|---|
| as elsewhere, before | automatic | 106 MPa | 27 % |
| 5 | automatic | 107 MPa | 16 % |
| 6, now | 4 mm, 5 mm, automatic | 107, 114, 114 MPa | 15, 16, 15 % |
| 7 and 8 | automatic | 109 and 116 MPa | 10 and 12 % |
| 10 | 5 mm | 111 MPa | 7 % |

So the stress beside the head is near 111 MPa, and a mesh of six elements finds it within about 5 %. Many bolts share a budget of about 200,000
nodes in a static or fatigue study, and of 100,000 in the others and with friction or yielding. With several bolts the elements there are larger. A contact study with its own `interface_size_mm` keeps that size alone.
Two elements of that size also go around the hole wherever a bolt clamps two faces together, as long as four elements are left under each head: up to
seventeen M5 bolts with one joint each, or four with the smaller budget. From nine bolts on the elements under the heads give way to four for that. Thin parts press hardest there. In static studies without friction or yielding, joints with a plate
thinner than two bolt diameters also get a ring of elements of half the size at the edge of the hole. A life does not come from that pressure, so fatigue
studies go without. 

The bolt itself is six springs: along it, two across, two that bend and one that twists. Each joins the mean movement of the seat under the head with that
at the nut, so it couples all nodes of both. To keep the matrix small, 150 nodes stood for a seat. The preload went to all of them, but what the load adds
went through those 150, and the metal gave way between them. An angle on a plate, held by one M10 bolt with 780 nodes under its head and shaken with 20 g:

| Nodes per seat | Swing of the stress in the thread | Bending of the bolt | Force across it |
|---|---|---|---|
| 150, before | 5.73 MPa | 4.98 MPa | 13.9 N |
| 300 | 5.90 MPa | 5.30 MPa | 14.5 N |
| 450 | 6.00 MPa | 5.34 MPa | 14.6 N |
| 600 | 6.00 MPa | 5.42 MPa | 14.6 N |
| all 780 | 5.97 MPa | 5.60 MPa | 14.6 N |

The life of a thread falls with the third to fifth power of that swing, so it came out up to a fifth too long. The frequencies moved by less than 0.003 %.

Now all nodes carry it. In a static or fatigue study the matrix still has 150 of them, and the solver makes up for the rest: it corrects its answer until
the equations with every node hold, about six times for each state of the contact. That is the answer with all of them in the matrix, to nine digits
([C++] `bolts: a sample of the nodes in the matrix gives the answer of all of them`), and twelve bolts take no longer than before. A joint that is shaken
has up to 1100 nodes per seat in the matrix, and `1100/√n` with `n` bolts, never fewer than 150. The mesh of such a study puts no more under a head unless a
finer one is asked for ([C++] `bolts: the springs of a bolt act on every node under its head, and a sample of them is in the matrix`).

The highest pressure at the hole between two equal discs under one M5 bolt with six elements under its head, and what the result says is
missing (`peak_pressure_loss`):

| Thickness of each disc | Exact | Without the ring | As solved | Off by | Stated |
|---|---|---|---|---|---|
| 5 mm | 126.8 MPa | 123.0 MPa | 127.8 MPa | 0.8 % high | 1.7 % |
| 6.5 mm | 88.2 MPa | 85.3 MPa | 87.9 MPa | 0.3 % low | 0.7 % |
| 8 mm | 64.0 MPa | 62.7 MPa | 64.1 MPa | 0.2 % high | 0.4 % |
| 12 mm, no ring | 32.8 MPa | 32.5 MPa | 32.5 MPa | 0.8 % low | 0.6 % |

With fewer elements under the head, as many bolts get them:

| Elements under the head | 5 mm | Stated | 12 mm | Stated |
|---|---|---|---|---|
| no finer ones, no ring | 11.5 % low | 9.7 % | 6.2 % low | 0.5 % |
| 2 | 1.6 % low | 4.1 % | 0.5 % low | 1.1 % |
| 3 | 0.2 % high | 4.5 % | | |
| 4 | 1.0 % high | 3.1 % | 1.9 % low | 1.1 % |

So the stated share is a good guide, not a bound. With no finer elements in the thick discs, one element is as wide as the ring that presses, and nothing in
the solution shows what is missing. Whatever makes elements that large, more than some sixty bolts in a vibration study or a hundred in a static one, or a mesh that failed with the smaller ones, the result warns with
`bolt_seats_coarse` and names the size to use ([C++] `bolts: elements as wide as the ring under a head are named, whatever made them so large`).

Two plates of 5 mm, 25 mm wide, with an M5 bolt every 25 mm. Discs as wide as the plates give 129.2 MPa:

| Bolts | Nodes | Peak pressure | Stated | Memory |
|---|---|---|---|---|
| 3 | | 129.7 MPa | 1 % | |
| 8 | 418,714 | 129.6 MPa | 3 % | 4.7 GB |
| 12 | 626,535 | 129.2 MPa | 3 % | 6.9 GB |
| 16 | 839,375 | 128.9 MPa | 3 % | 9.1 GB |
| 12, as from 18 bolts on: none around the holes | 438,100 | 125.2 MPa | 5 % | 4.5 GB |

Twelve bolts take about half as long again as without those elements. Where the memory is too short for them, the study goes without and states the larger share.

Where memory is too short for six elements, the study is solved with four, or with none of its own there, and warns with `bolt_seats_coarse`.

Frequencies gain as well. Two square plates of 60 mm, 15 and 12 mm thick, held below, under one M8 bolt. The first two modes are the same rocking both ways,
so they should be equal:

| Mesh | Mode 1 | Mode 2 | Mode 3 |
|---|---|---|---|
| coarsest, without finer seats | 16,849 Hz | 16,933 Hz | 18,373 Hz |
| coarsest, with them | 16,796 Hz | 16,865 Hz | 18,249 Hz |
| 4 mm, without them | 16,591 Hz | 16,824 Hz | 17,759 Hz |
| 4 mm, with them | 16,726 Hz | 16,748 Hz | 17,825 Hz |

On the coarsest mesh the finer seats take much longer: minutes for these plates instead of seconds.

A strip pulled to 327 MPa between two bolt holes still fails, although its bolts squeeze it.

To run it again: `test_fea_contact`, "bolts: a head may press as hard as the calculator allows, and no harder" and "bolts:
only the squeeze of the bolt is set aside, not what else stresses the metal there" and "bolts: the mesh is finer under
every head and nut, within a budget"; and
`services/mcp/test_fea_contact_live.py::test_overloaded_metal_between_two_bolt_holes_is_not_passed`.

### How far the mesh can throw a peak stress off

An elastic static study says so in `summary.peak_stress_mesh_error_percent`, and the app shows it as "Mesh error". It is
the spread of the stress between the elements that meet at a node, over all places within a tenth of the peak. The exact
stress has no such spread inside one material. A peak at a fixed face is read from the stress at two depths further in. There the spread
of the nodes that it was read from counts, as often as their stress does in the reading, and 5 % is added for the reading itself. On five clamped bars with five
meshes each that covers the real error in all 19 cases that get a figure. In the other six the elements are too large for one.

Measured on 21 shapes (holes, cross holes, grooves, fillets of 0.5 to 5 mm, a lug, a tube, a ring, beams and a plate)
with 103 meshes, each against the finest mesh of its shape:

- 101 meshes got a figure, and on 94 of them the real error stayed within it. The largest figure was 8.9 %.
- Five of the other seven were meshes of the tube: up to 1.0 % off where about 0.5 % was stated. So read a figure below 1
  as 1.
- The other two were very coarse: a ring with elements as large as its wall, 9.4 % off with 7.3 % stated, and a block with
  two holes, 5.3 % off with 2.6 % stated. So the figure is an estimate, not a bound.
- Two meshes got no figure but a warning, because their elements were larger than the part is thick: 5.5 and 10.8 % off.

The finest meshes are not exact either: their own figures reach 6.7 %.

Above 10 % the result warns with `peak_stress_coarse`. A safety factor that is above 1 by less than the figure is no pass:
the result warns with `margin_within_mesh_error`, and the app says that the part may yield. The figure says nothing about loads, supports or the shape of the
part, and at a sharp inner corner the exact stress has no limit.

To run it again: `test_end_to_end_theory_live.py`, `ctest -R fixed_face_stress`.

### The stress at a fixed face

A perfectly rigid clamp makes the stress at its edge follow the mesh, so the two rows of elements beside a
fixed face do not count towards the reported peak. But the real peak of a cantilever or a clamped plate is
at that face. The solver therefore reads the stress on straight lines into the part, at two depths, and
continues it to the face. Weld design codes read a hot-spot stress the same way, at 0.4 and 1.0 of the
thickness. The depths here are the same, but at least two and four element sizes. So the value settles as the
mesh gets finer, where the field right at the clamp keeps growing. The reported peak counts the result.

The bending of a plate falls off in a curve, not on a straight line. So a third depth, twice as far as the second, tells
how much higher the curve ends. It counts from 2.5 % up, never beyond the limit below, and half of it counts as uncertain in the mesh error.
Until December 28, 2026 the line was straight. Peak stress of clamped plates against thin-plate theory:

| Plate, all edges clamped, pressure | Element size | Before | Now |
|---|---|---|---|
| Round, 100 mm wide, 2 mm thick | 4 mm | −2 % | +1 % |
| The same | 8 mm | −9 % | −3 % |
| Round, 4 mm thick | 8 mm | −10 % | −2 % |
| Round, 8 mm thick | 8 mm | −11 %, no warning | −4 to +2 % on two meshes, with a warning |
| Square, 100 x 4 mm | automatic | −7 % | 0 % |
| Long, 80 x 160 x 4 mm | automatic | −5 % | +1 % |

On its automatic mesh a plain plate now has two elements through its thickness where these fit the element budget, as
walls have; before it had one. A square plate of 100 x 8 mm reads 8 % under thin-plate theory on the automatic mesh and 3 % under it on the finest:
that thick, theory itself is about 3 % too high.

Some bending dies out before any line can catch it. A tube that is pulled gets narrower, its clamp does not let it, and the
wall bends within about two wall thicknesses. So the solver also takes the forces with which the clamp holds the part. They are
nearly exact on any mesh. Over a piece of the edge about as wide as the wall is thick to either side, it finds the evenly rising
stress with the same force and the same moment, as the stress of a wall is split into a pull and a bending part. The higher
of the two results counts. Peak stress:

| Part | Element size | Line and curve alone | With the forces |
|---|---|---|---|
| Tube, 30 mm outside, 2 mm wall, pulled | 2 mm | −7 %, no warning | +3 % |
| The same | automatic | −7 %, no warning | +2 % |
| Tube, 60 mm outside, 2 mm wall, pulled | 3 mm | −2 % | +3 % |
| Tube, 30 mm outside, 4 mm wall, pulled | automatic | −13 %, no warning | +1 % |
| The same | 4 mm | +4 % | +4 % |
| Square plate, 100 x 4 mm, pressure | 4 mm, one element thick | −7 % | 0 % |
| Sheet 20 x 3 mm, 100 mm long, side force | 1 to 3 mm | −1 to +3 % | +4 to +6 % |

The sheet and the plate are held against theory. The tubes are held against a separate axisymmetric calculation with elements of its
own: the evenly rising stress across the wall with the force and moment that it finds at the clamp. Taken for each millimeter around
the middle of the wall, its force and moment are those of shell theory within 0.5 % for a 2 mm wall and 2 % for a 4 mm wall. But the wall has more area outside than
inside, which shell theory leaves out, so its stress there is 2 to 9 % above the real one.

The forces are used in static and vibration studies with ten-node elements that do not yield. A part that shakes slowly at 100 g now reads the
same as one under 100 times its weight, within 0.3 %. Before, the clamped end of a tube read 14 % lower in the vibration study.

Where a hole, a dip or a groove is close to the clamp, such a line runs through its stress and leads far too high. So the
reading has a limit: 1.2 times the highest stress of any node when that node is beside the clamp and no such feature, 1.05 times where the
elements are larger than the part is thick, and else that stress itself. Each line has the first limit for its own place as well: 1.2 times the
highest stress of any node within two elements of where it starts. A line that leads into the metal under a tight bolt goes past that, and then
that node gives the stress at the clamp. Above the limit, the highest node counts. Until December 27, 2026
the highest node was always the limit. On coarse elements no node comes near the stress of a clamp, so that cut a good reading down:

| Bar, side force | Element size | Highest node | Before | Now |
|---|---|---|---|---|
| 30 x 10 x 10 mm | 5 mm | −12 % | −12 % | +1 % |
| The same | 3.5 mm | −7 % | −7 % | +1 % |
| 40 x 20 x 5 mm | 5 mm | −7 % | −7 % | 0 % |
| The same | 3.5 mm | −6 % | −6 % | −2 % |
| 100 x 10 x 5 mm, shaken at its second frequency | 2.5 mm | −8 % | −8 % | 0 % |

In 31 solves of plain bars, sheets and blocks the reading was at most 1.16 times the highest node and within about 6 % of theory. In 72 solves of
bars with holes, dips and grooves 0.5 to 10 mm from the clamp it was up to 1.84 times the highest node. Where it was only a little too high there, by up to
1.13 times, the highest node was at the hole and outside the two rows, so it stayed the limit. In one solve the
highest node was inside the rows and the reading too high, by 1.34 times: above the limit.

It is not better everywhere. On a mesh made by hand, with two elements over the height of a bar and each twice as long as wide, the reading
starts too close to the clamp: 9 % above theory now, 3 % below before. All other solves here are on meshes of the mesher.

Peak stress against theory:

| Part | Element size | Rows left out (before) | Reported now | Rows included |
|---|---|---|---|---|
| Bar 10 × 10, 30 mm long, side force | 2.1 mm | −15 % | −2 % | +3 % |
| The same | 1.2 mm | −11 % | −2 % | +35 % |
| The same | 0.8 mm | −9 % | −2 % | +44 % |
| Bar 10 × 10, 100 mm long, side force | 3 mm | −6 % | −1 % | −1 % |
| Rod 10 mm, 60 mm long, side force | 2.5 mm | −9 % | −3 % | −3 % |
| The same | 0.8 mm | −9 % | −4 % | +21 % |
| Sheet 20 × 1, 100 mm long, side force | 1 mm | −4 % | +2 % | +2 % |
| Round plate 100 × 2, rim clamped, pressure | 2.1 mm | −21 % | 0 % | 0 % |
| Round plate 100 × 6, rim clamped, pressure | 2 mm | −20 % | −2 % | +4 % |
| The same | 4.2 mm | −23 % | −1 % | −13 % |
| Bar pulled along its axis | 2.5 mm | +4 % | +6 % | +34 % |

Theory here is beam and thin-plate theory with the stress across the bar left out, so a few percent of
difference belong to it. Where the part is too thin behind a fixed face to read a line, the result says so in
a warning, with both numbers and the place.

A hole or a notch in those two rows must not go missing with them. The mesh follows curved surfaces with small elements,
so the rows there are thin and such a feature lies outside them. In 14 parts with holes, grooves, slots and dips
0.5 to 5 mm from the clamp, on elements of 5 to 0.4 mm, the reported peak was at most about 6 % below that of the finest
mesh. A shallow dip, or the seat of a bolt beside a held face, can still lie inside the rows on coarse elements. The clamp's own error is highest at the face:
beside plain clamps the next node read at most 1.24 times the stress of the face near it, beside dips more than 3
times. So a stress in the rows that is the highest of the whole part and at least 1.3 times that of the face near it counts,
unless the reading at the face gives the same within 5 %: on elements as large as a bar is thick, plain bending peaks a node
away from the clamp.
A lower one that is still above the reported peak cannot be told from the clamp's error, and the result warns with its value
and place. A bar of 10 x 10 mm with a round dip of 5 mm radius and 2 mm depth beside its clamp, pulled with 10 kN:

| Element size | Outside the rows | Reported |
|---|---|---|
| 5 mm | 278 MPa | 290 MPa |
| 3.5 mm | 271 MPa | 287 MPa |
| 2.5 mm | 291 MPa | 291 MPa |
| 1 mm | 287 MPa | 287 MPa |

Before, the reading at the face overshot to the same numbers on the two coarse meshes, by luck, and the result named the face
as the place.

To run it again: `ctest -R fixed_face_stress`.

A fatigue life uses the same reading. Before, it took the field at the clamp, and the life fell with every finer mesh. A
steel bar of 30 x 10 x 10 mm, held at one end, with 2000 N to and fro at the other: 360 MPa and 75,400 load cycles by
beam theory.

| Mesh fineness | Stress before | Life before | Stress now | Life now |
|---|---|---|---|---|
| 0.25 | 364 MPa | 71,600 | 360 MPa | 75,800 |
| 0.5 | 371 MPa | 63,900 | 354 MPa | 82,700 |
| 0.75 | 418 MPa | 33,900 | 352 MPa | 84,800 |
| 0.9 | 431 MPa | 29,000 | 354 MPa | 82,100 |

A small error of the stress is a large one of the life. So a fatigue result also gives the life for as much more stress as
the mesh can hide, here 5.8 % and 61,400 cycles on fineness 0.5.

To run it again: `ctest -R fixed_face_stress`, "the life of a bar held at one end settles with finer meshes".

### Weight and rotation

Peak stress and movement against theory, through the tools:

| Case | Theory | Result |
|---|---|---|
| Steel ring, 40 and 80 mm across, 4 mm thick, 30,000 rpm: stress at the bore | 107.69 MPa | 108.01, 107.87 and 107.84 MPa on fineness 0.25, 0.5 and 0.75 |
| Steel bar 300 × 20 × 10 mm held at one end, 20 g: stress at the held end | 41.57 MPa | 40.31 MPa on the default mesh with a warning that it is coarse, 40.83 and 40.86 MPa on fineness 0.7 and 0.9 |
| The same: movement of the free end | 0.935 mm | 0.927 to 0.930 mm |
| The same bar upright: weight that makes it buckle (Greenhill) | 6284 times its own | 6323 times |

The supports of the same bar shaken slowly at 20 g, as a vibration study, give the same movement within 0.02 % and the same
stress within 0.1 % on fineness 0.7 and 0.9. On the default mesh the two stresses are 3 % apart, because each study averages
the elements at a point in its own way. Both say that the mesh is too coarse there.

To run it again: `ctest -R body_load`, and `test_end_to_end_theory_live.py`.

### Supports that slide

CAD parts in steel through `run_fea_modal` and `run_fea_buckling`, on the default mesh. The beam is 10 × 10 × 300 mm.

| Part | Theory | Chudware | Stated mesh error |
|---|---|---|---|
| Beam, one end clamped, the other free to turn and to slide along the beam | Euler-Bernoulli: 397.3 Hz | 397.0 (−0.1 %) | 0.1 % |
| The same as a column | Euler: 37.39 kN | 37.00 (−1.0 %) | 0.2 % |
| Beam, one end clamped, the other free to move sideways only | 144.1 Hz | 144.3 (+0.2 %) | 0.1 % |
| Plate 100 × 80 × 20 on edges that slide, first six | Exact in 3-D: 10,519 to 24,906 Hz | +0.00 to +0.04 % | 0.00 to 0.04 % |

Euler leaves out shear, which lowers the column by 0.6 % or more. The plate has no such gap: its theory (Rayleigh and Lamb)
has no thin-plate assumption, which would give 12,181 Hz for the first. On finer meshes its error falls at order 3.7, where
theory says 4. Until December 2026 these studies refused such supports, and a clamp instead reads the first beam 45 % too high.

To run it again: `test_fea_verification`, `test_body_load`, `test_end_to_end_theory_live.py`.

### Units mounted on a part

A unit that the part carries is tied to the mean movement and turn of its face, with its mass at its centre of gravity. With its
outer size (`size_mm`) it also resists turning, as an even box does: `J = m (b² + c²)/12` about each axis. A real unit whose heavy
parts lie outside, or in the middle, differs from that. Without the size it is a point.

A steel bar of 10 × 10 × 400 mm that weighs next to nothing carries a cube of 100 mm and 500 g on its tip. For each plane the
theory has two unknowns, the movement and the turn of the tip:

| Motion | Theory | Chudware | As a point |
|---|---|---|---|
| Swinging | 20.15 Hz | 20.17 (+0.1 %) | 20.41 |
| Twisting | 92.89 Hz | 93.32 (+0.5 %) | none |
| Rocking | 233.3 Hz | 232.3 (−0.4 %) | none |
| Stretching | 1631 Hz | 1630 (−0.1 %) | 1630 |

As a point the unit has no twisting or rocking frequency at all, so a study would not show the ones at 93 and 233 Hz. The gap
in twisting comes from the mesh, three elements across the bar here. On a bar of half the length, with a unit of 60 × 80 × 120 mm,
it was 2.8 % with elements of 5 mm, 0.6 % with 3.3 mm and 0.2 % with 2.5 mm.

To run it again: `test_modal`, `test_body_load`.

### Supports that give way

Nothing that a part is mounted on is rigid. A fixture with a stiffness (`stiffness_n_mm`, N/mm for the whole support, or one
number each for x, y and z) is an even bed of springs on its faces. Each mesh face shares its part of the stiffness between
the middles of its three edges. That rule is exact for squares, so the push and the tilt of a face that stays flat are exact
on any mesh of quadratic elements: a face `b` wide resists tilting with `k b²/12`.

| Part | Theory | Chudware |
|---|---|---|
| Stiff block on a soft foot, its six swings and turns | Rigid body on springs: 1721.91 to 4267.67 Hz | within 0.001 % |
| Beam 10 × 10 × 120 mm on a soft foot, what the foot adds to the movement of its tip | `F/k + F L²/(k b²/12)`: 2.1625 mm | 2.1662 (+0.2 %) |
| Bar between two soft supports, pushed at one end; heated by 50 °C | Springs in a row | within 0.1 % |
| Column 10 × 10 × 200 mm whose foot can tilt | `u tan u = c L/EI`: 5.925 kN, 10.28 with a rigid foot | 5.921 (−0.07 %) |
| Force on the foot of a block shaken at its resonance, 2 % damping | `m a √(1 + 1/(4ζ²))`: 61.635 N | 61.645 (+0.02 %) |

The beam comes out a little softer than the formula because its end does not stay quite flat. No stress is left out beside such a
support, as there is beside a rigid one: the springs do not hold the face against bulging without limit. The result is only as
good as the stiffness given. A rigid fixture is the upper limit: with it every frequency is the highest that the part can have.
`study.scatter.supports` shows what an uncertain stiffness does.

To run it again: `test_soft_supports`.

### Honeycomb cores and fibres that run one way

A static, frequency or vibration study takes a stiffness for each direction of a material.

| Part | Theory | Chudware |
|---|---|---|
| Block whose faces slide freely in their plane, 12 modes, for two layouts of the directions | Exact, three waves at right angles | at most 0.13 % high |
| Slender bar cut along its fibres, at 30 degrees and across them | Beam with the modulus of that direction: 97.07, 38.90 and 25.54 Hz | 96.85, 39.16 and 25.58 Hz |
| Any part turned in space with the directions of its material | No change | none |
| Strip with two aluminium facings and a honeycomb core, held at one end, meshed from three solids | Beam that bends and shears: 233.96 and 1006.6 Hz | 235.42 (+0.6 %) and 1021.8 (+1.5 %) |

NASA measured square panels of 36 inches with aluminium facings of 0.016 inch and a core of about one inch, free at all edges
([TN D-3549](https://ntrs.nasa.gov/citations/19660024166), 1966). The stiffness of the honeycombs follows from their cells and walls. For the foam
the report gives about 500 psi. The panels are drawn as three solids and meshed with elements of 20 mm:

| Panel | Measured (Hz) | Chudware | Plate theory of the report, stiff in shear |
|---|---|---|---|
| Honeycomb, 83 kg/m³ | 117.5, 181.1, 226.5 | +1.5, −1.7, −0.8 % | +5.9, +1.2, +0.6 % |
| Honeycomb, 58 kg/m³ | 120.4, 185.0, 232.0 | +3.3, +0.7, +1.2 % | +8.7, +4.3, +3.3 % |
| Foam, 34 kg/m³ | 88.5, 117.1, 141.3 | +8.1, +24.3, +12.0 % | +79, +99, +105 % |

The foam panel is not a mesh error: a separate calculation, of a plate that bends and shears as a sum of polynomials, gives the same frequencies
within 0.5 % for all three panels. A softer foam would fit better, but no single modulus fits its three frequencies, and the cause is not known. So
measure the shear modulus of a soft core, or give `scatter` a wide range for it. Elements of 30 mm read up to 2 % higher than those of 20 mm.

The core is judged by its own strengths (`strength_mpa`). In a vibration study of the strip above, 10 mm and more from the
clamp, with 2 % damping:

| Highest shear in the core | Theory: the same beam | Chudware |
|---|---|---|
| Sine of 5 g at the first resonance | 0.1032 MPa | 0.1060 (+2.7 %) |
| Random, 0.05 g²/Hz, three times the root mean square of two modes | 0.0637 MPa | 0.0649 (+1.8 %) |

The theory spreads the shear evenly over the height of the core, and the solver finds it a little higher at the facings.

At a support the core can carry far more. When the strip is held by the end of its core alone, the shear there is ten times that further out, and it stays
at 1.16, 1.17 and 1.21 MPa on elements of 5, 3 and 2 mm. The reported factor leaves out the two rows of elements beside a held face, so a warning gives the
peak there, the verdict is not a pass while it is above the strength, and a `min_safety_factor` cannot pass on it.

In a static study:

| Part | Theory | Chudware |
|---|---|---|
| Bar pulled at 30 degrees to its fibres: its stretch, and the stress along the fibres, across them and in shear | Exact, even stress | the same in five digits |
| Strip above under 300 times its weight: how far its end sags | Beam that bends and shears: 2.039 mm | 2.015 (−1.2 %) |
| Highest shear in its core, off the clamp | Force over the height between the middles of the facings: 0.360 MPa | 0.366 (+1.7 %) |
| Stress on the outside of its facing, halfway along | The same beam: 11.98 MPa | 11.93 (−0.4 %) |

The safety factor and the peak of the facings leave the core out, and the core has its own factor beside them. Close to the clamp the facings also bend
by themselves, because the core shears, which adds to their stress there. The solver shows that, and the simple formula for sandwiches does not.

Stresses along several directions break a material sooner together than each would alone. The factor counts that with Hill's rule: the squares of
stress over strength add up to one when it breaks. NASA pulled carbon fibre strips cut at nine angles to their fibres until they broke
([TP-1082](https://ntrs.nasa.gov/citations/19780008155), 1978), one strip each:

| Angle to the fibres | Broke at | Chudware | Each direction judged alone |
|---|---|---|---|
| 5 degrees | 381 MPa | +10 % | +49 % |
| 10 degrees | 343 MPa | −22 % | −6 % |
| 15 degrees | 198 MPa | −6 % | +11 % |
| 30 degrees | 87 MPa | −5 % | +27 % |
| 45 degrees | 52 MPa | −5 % | +7 % |
| 60 degrees | 39 MPa | −10 % | −6 % |
| 75 degrees | 31 MPa | −6 % | −5 % |

The strengths along and across the fibres are those of the strips at 0 and 90 degrees. The shear strength of the report agrees with the strips at 5 to 15 degrees, so those
from 30 degrees on are the independent test. The authors think that the strip at 5 degrees broke too early.

Hill's rule also lets two stresses that both pull make up for each other, and so do two that both push. Fibre materials do not get stronger that way, so
Chudware leaves it out. While something shakes, the highest stress along each direction counts as if all came at the same moment, which can only
make the factor lower.

Limits. Only directions with a strength count, and those without are listed as not checked. A material that is weaker when pulled than when pushed has one strength here, the lower one. Repeated loads are not counted.
Where the core ends free, the pull through its glue has a peak at the edge that follows the mesh. A layup given as one body with average numbers has the wrong bending stiffness, because the outer plies count most
there. Give each ply its body. Fatigue, buckling and contact studies refuse such a material, and so do static ones with bolts, welds, heat or yielding.

A thin facing on a soft core can also wrinkle: it buckles in short waves, long before its metal yields. Where a study has a flat facing on both sides of a
core at least 20 times softer, Chudware works out the compression that is safe with the design rules of
[NASA CR-1457](https://ntrs.nasa.gov/citations/19700004831), section 2.2, and takes the lower of two. `E` and `t` are those of the facing, `Ec`, `G` and `tc` those of the core,
`G` along the compression that counts most, or the lower one where that is not clear:

| Core | It wrinkles at | The core shears first at |
|---|---|---|
| Honeycomb | `0.33 √(Ec E t / tc)` | `G tc / 2t` |
| Foam and other solid cores | `0.5 ∛(E Ec G / (1 − ν²))` | `G tc / 2t` |

The stress is the mean of both sides of the facing. Compression in a second direction counts by its third power, as in the report, and a pull does not help. In a test with
even stress the solver gives the safe compression of every row of the table within 0.1 %, and the shaken strip above gives the stress in its facings within 5 % of the beam.

Against nine panels that NASA pressed until they wrinkled ([TP-1785](https://ntrs.nasa.gov/citations/19810007613), 1981), with facings of 0.56 mm carbon
fibre on a glass honeycomb:

| Core | Wrinkled at, lowest and average of three | Chudware calls safe |
|---|---|---|
| 12.7 mm | 448 and 452 MPa | 299 MPa |
| 19.05 mm | 332 and 354 MPa | 244 MPa |
| 25.4 mm | 277 and 311 MPa | 211 MPa |

So it stays about a third below the average, and 24 % below the weakest panel. That is meant: the theory without the reduction gives 743, 607 and 525 MPa, far above what any
panel held, because real facings are never quite flat. The report calls its rule approximate and advises tests for a final design.

The rule is for even stress. Within half a wave of a held edge, 6 mm on these panels, a facing cannot wrinkle, and that strip does not count. Farther in, a peak counts in full,
even one too small for a wrinkle to form. At the corners of an end that is held rigidly in all directions that makes the factor of these panels up to a third lower, which is on the safe side.

Limits. It judges flat facings of one even thickness on both sides of the core, not curved ones, and in a facing drawn as several plies not the plies together. Dimples
in the facing over a single wide cell of a honeycomb are not judged and are listed as such. A buckling study of the panel as a whole is a separate question.

A sheet that bends alone needs elements of about its own thickness. A facing that is glued to a core mostly stretches, so without a size of your own Chudware sizes its
elements by the whole stack, but not wider than 40 times the facing. A plate of 300 x 200 mm with facings of 0.5 mm on 12 mm of foam, free at all edges, and one end of it held under 100 N:

| Elements | First three frequencies | Highest stress | Points |
|---|---|---|---|
| 40 mm | 657, 814 and 1593 Hz | 14.8 MPa | 4,700 |
| 24 mm | 644, 785 and 1149 Hz | 19.4 MPa | 7,000 |
| 12 mm | 646, 784 and 1148 Hz | 18.7 MPa | 19,800 |
| chosen by Chudware | 647, 784 and 1148 Hz | 18.9 MPa | 27,400 |

NASA's panel 5.2H in the comparison above gets the same frequencies within 0.1 % as with elements of 20 mm. A sheet that is loose, only touches, or spans between ribs is sized by its own thickness.

Elements as wide as the thickness of a sheet are more than a large one can have: a tray of 300 x 200 x 120 mm with walls of 1.5 mm needed 12 million and was refused.
Quadratic elements bend well even when they are much wider than that. So where there would be too many, Chudware lets them grow, to at most 8 times the thickness and
never past the size that the whole part asks for. Small parts keep the fine mesh. The parts here are of aluminium and steel, with no size given:

| Part | Compared with | Difference |
|---|---|---|
| Sheet of 400 x 300 x 1 mm held at one end, five frequencies | elements of 4 mm | at most 0.1 % |
| The same sheet pressed at its end until it buckles | exact, Euler | 0.01 % |
| Tray above, held at its bottom, five frequencies | elements of 4.5 mm | at most 0.3 % |
| Tube of 100 mm with a wall of 1 mm, 300 mm long, five frequencies and highest stress | elements of 4 mm | at most 0.9 % |
| Sheet above with a hole of 5, 10 and 30 mm, pulled: stress at the hole | handbook for a hole in a strip | +2.5 to +3.1 % |

The mesh of a given size does not depend on how much memory is free: `test_mesh` builds the tray with 2 and with 8 GB allowed and gets the same one.

To run it again: `test_modal`, `test_body_load`, `python -m benchmarks.measured.sandwich_panels`, `python -m benchmarks.measured.angled_fibres`, `python -m benchmarks.measured.facing_wrinkling`.

### Heat that presses on a held part

A steel beam 10 × 10 × 600 mm between two walls, through `run_fea_buckling` and `run_fea_modal` on the default mesh. The exact
values are Euler's load less shear, and the beam equation with that push in it. The square of the first frequency is given as a share of
that at 20 °C.

| Case | Theory | Chudware |
|---|---|---|
| Rise at which it buckles, equally hot all over | 75.9 °C | 75.7 (−0.4 %) |
| The same, 20 °C at one end and hotter to the other: temperature of the hot end | 171.9 °C | 171.3 °C |
| Frequency², 0.5 of the rise at which it buckles | 0.5083 | 0.5066 |
| 0.9 of it | 0.1033 | 0.1001 |
| Cooled by as much as the rise at which it buckles | 1.951 | 1.953 |

A real bar is never quite straight, so it starts to bend before that. Walls that give a little let it get hotter first.

To run it again: `ctest -R body_load`, `test_end_to_end_theory_live.py`.

### Vibration under a load

The square of the first frequency, as a share of that without load. The exact values are those of the beam equation with the
force in it, of a mass on the same beam, and of the straight line in P13, step 3.

| Case | Load | Theory | Chudware |
|---|---|---|---|
| Beam 10 × 6, 200 mm, one end free, force along it | pushes with 0.89 of its buckling load | 0.1165 | 0.1195 |
| | pushes with 0.49 of it | 0.5332 | 0.5348 |
| | pulls with 1.01 times it | 1.886 | 1.883 |
| | pulls with 4.05 times it | 4.156 | 4.144 |
| | pulls with 16.2 times it | 11.60 | 11.56 |
| Tube, middle radius 25, wall 2, 400 mm, outside pressure, in the shape in which it buckles | 0.5 of its buckling pressure | 0.5 | 0.5001 |
| | 0.9 of it | 0.1 | 0.1000 |
| | the same pressure from inside | 2 | 1.9995 |

A 5 kg mass that stands on a column 10 × 10 and 200 mm high swings at 5.71 Hz when it weighs 0.9 of what buckles the column.
Theory says 5.66 Hz. With its centre of gravity 60 mm above the top it is 3.88 against 3.84 Hz. At half that weight and when it hangs, both are within 1 %.

To run it again: `test_modal`, `test_fea_buckling`, `test_body_load`, `test_end_to_end_theory_live.py`.

### Vibration of a turning part

As the part feels it, in steel. A mass on a shaft that is equally stiff all around swings at its frequency at rest less and plus the speed. The blade follows
Southwell: the beam equation with its own pull in it, solved here to more digits than shown, and equal to the table of Wright, Smith,
Thresher and Wang (1982). In the plane of rotation the square of the speed is taken off.

| Case | Speed | Theory | Chudware |
|---|---|---|---|
| 2 kg on a shaft 10 × 10, 200 mm, as a share of the frequency at rest | 0.2 of the critical speed | 0.8 and 1.2 | 0.800 and 1.200 |
| | 0.7 of it | 0.3 and 1.7 | 0.300 and 1.700 |
| | 0.95 of it | 0.05 and 1.95 | 0.0500 and 1.950 |
| Blade 200 × 8 × 4, turning about its held end | 1 in units of √(EI/ρA)/L² | 85.63 and 163.50 Hz | 85.61 and 163.50 Hz |
| | 2 | 96.22 and 164.45 Hz | 96.17 and 164.44 Hz |
| | 4 | 129.89 and 168.09 Hz | 129.73 and 168.05 Hz |
| 500 g whose centre is 40 mm outside the tip of an arm 200 × 10 × 10 | 2865 rpm | 47.44 and 67.31 Hz | 47.50 and 67.38 Hz |

The top of the shaft runs in a circle: a quarter of a swing later it is as far out within 2 %, and square to where it was.

To run it again: `test_body_load`, `test_end_to_end_theory_live.py`.

### Buckling

CAD parts in steel through `run_fea_buckling`, on the element size that the engine picks:

| Part | Theory | Chudware | Stated mesh error |
|---|---|---|---|
| Column 20 × 10, 200 mm, one end free | Euler: 20.56 kN | 20.65 (+0.4 %) | 0.1 % |
| Sheet 200 wide, 2 thick, 100 mm high, one end free | 6.58 kN as a beam, 7.23 as a plate | 7.09 | 0.1 % |
| Tube, middle radius 25, wall 2, 800 mm, both ends held, outside pressure | von Mises: 28.31 to 28.44 MPa | 28.30 (−0.1 %) | 0.3 % |
| The same, 400 mm | 29.22 to 31.23 MPa | 30.92 | 0.3 % |
| The same, 300 mm, wall 3 | 100.8 to 110.2 MPa | 107.9 | 0.7 % |
| The same, 400 mm, one end held | Long ring, 3EI/R³: 28.13 MPa | 28.05 (−0.3 %) | 0.3 % |
| The same, 100 mm, both ends held, wall 1 | 14.75 to 22.70 MPa | 21.75 | 0.1 % |

The first value of von Mises is for ends that stay round but may tilt. The second is the most that clamped
ends can add. With pressure that keeps its direction, as before December 2026, the 400 mm tubes would have
read 34.5 and 37.7 MPa.

**A load off the top of a column**, 10 × 10 and 200 mm high, held at the bottom. Timoshenko and Gere: a load on a rigid arm
of height `h` buckles it at `x² EI/L²`, where `cos x = (h/L) x sin x`. Without the arm it is 10.28 kN.

| Height of the load above the top | 200 | 100 | −100 mm |
|---|---|---|---|
| Theory | 3084 N | 4832 N | 25,189 N |
| Chudware | 3089 (+0.2 %) | 4841 (+0.2 %) | 25,084 (−0.4 %) |
| Before December 2026 | 10,302 | 10,302 | 10,302 |

**A thin beam that tips sideways**, 30 high and 3 thick, held at one end, force at the other, against
Timoshenko's 4.013 √(EI·GJ)/L²:

| Length | 150 | 300 | 600 | 1200 mm |
|---|---|---|---|---|
| Chudware is higher by | 11.7 % | 5.9 % | 3.3 % | 1.9 % |

The formula lets the held end warp and contract, and leaves out the bending before the beam tips. The second makes 1.2 %
at any length. The rest falls with the length, as the effect of one held end must.

**A coarse mesh reads too high,** which is the unsafe side. The result estimates by how much, from the jumps
of the stress between elements, and warns above 3 %. Like the real error it falls with smaller elements.
The tube with the 1 mm wall:

| Elements round the tube | 16 | 24 | 32 |
|---|---|---|---|
| Too high by | 73 % | 25 % | 11 % |
| Stated | 72 % | 15 % | 13 % |

**Against measured columns.** Short aluminium columns with H, Z and channel sections, 43 sizes and 111 tests of 1946
([NACA ARR L6C19](https://digital.library.unt.edu/ark:/67531/metadc62232/)), whose walls buckle before the column does:

| Columns | Elastic load factor | The lower of that and yielding at the average stress | `design_load_factor` |
|---|---|---|---|
| 9 sizes that buckle below 40 ksi, well under the yield strength of 58.3 | 2 to 11 % above the test, 7 % on average | the same | 4 % below to 11 % above, 3 % above on average |
| The other 34 | up to 2.6 times the test | 5 % below to 17 % above | 8 to 18 % below, 15 % on average |

Every column carried more than its `design_load_factor` says before it failed, the weakest of each size at least 12 % more. The stated mesh
error is 1.1 to 1.6 %. The rest of the 7 % lies in the test: real walls are not flat, and the calculation holds the ends rigidly.
`yield_load_factor` is no measure of these columns. It goes by the peak at the clamped ends: for H 11 it says 32 ksi, and the column
buckled at 51 and failed at 52.

**Against measured cylinders.** 45 cylinders of aluminium sheet, pressed between stiff bulkheads until they collapsed
([NACA Report 473](https://archive.org/details/NASA_NTRS_Archive_19930091547), 1933). Stress over modulus, times 10⁴:

| Radius over wall | Length over radius | Tests | Weakest to strongest | Perfect cylinder | `design_load_factor` | Of the weakest |
|---|---|---|---|---|---|---|
| 358 | 0.5 and 1 | 5 | 7.45 to 9.0 | 18.2 and 17.5 | 6.8 and 6.6 | 92 and 88 % |
| 455 | 1 | 4 | 5.55 to 7.2 | 13.7 | 4.6 | 83 % |
| 625 to 687 | 0.5 to 3 | 21 | 2.95 to 5.65 | 9.2 to 10.1 | 2.5 to 2.9 | 61 to 86 % |
| 670 and 749 | 0.5 to 1.5 | 7 | 3.4 to 4.25 | 8.5 to 9.4 | 2.2 to 2.6 | 65 to 68 % |
| 920 | 1 | 2 | 2.1 to 2.25 | 6.8 | 1.6 | 76 % |
| 1290 | 0.25 | 1 | 2.0 | 5.2 | 1.0 | 50 % |
| 1400 and 1415 | 0.5 to 1 | 5 | 1.0 to 1.3 | 4.4 to 4.5 | 0.8 | 69 to 83 % |

None carried less than its `design_load_factor` says. The perfect cylinder comes out 3 to 10 % above the formula `0.605 t/r`, and the stated mesh error
is 3 to 6.5 %. The rule may have been drawn from these tests among others, so this checks the calculation around it more than the rule itself.
The values were read from figures 8 and 9 of the report, to about 2 to 5 %, and the elements were laid out by the script
([README](../../benchmarks/measured/README.md)).

**Very thin tubes on Chudware's own mesh,** at the size it picks: radius 100 and 100 mm long, clamped below and pressed on the free rim above. Load
over `0.605 E t/r`, against Donnell's equations solved for the same tube. A rim that nothing holds lowers the load far below 1: Nachbar and Hoff
found 0.38 for a long tube ([1962](https://www.ams.org/qam/1962-20-03/S0033-569X-1962-0140215-9)), and the same solution gives 0.380 there.

| Radius over wall | Theory | Plain tube, clamped at its end | Tube standing on a flange | Stated mesh error |
|---|---|---|---|---|
| 100 | 0.399 | 0.393, -1.6 % | 0.392, -1.8 % | 3.3 % |
| 150 | 0.394 | 0.391, -0.7 % | 0.390, -0.9 % | 3.3 % |
| 200 | 0.391 | 0.390, -0.2 % | 0.389, -0.4 % | 3.3 % |
| 300 | 0.386 | 0.389, +0.7 % | 0.390, +0.9 % | 4.0 and 4.7 % |
| 460 | 0.383 | 0.393, +2.6 % | 0.393, +2.6 % | 6.5 % |

The equations are made for walls with many waves and read about 2 % high at 7 waves, which is the first row. Between two end rings, as in the tests
above, a wall of 1/455 of the radius gives 1.01 of `0.605 E t/r`, and a design load of 81 % of the weakest of the four tests.

Such a wall gets one row of quadratic elements, laid out in rings, with thinner layers beside a flange. Under pressure inside, the bend at a clamp follows
shell theory within 2.2 % of the widening with elements of 3 mm on a wall of 0.5 mm, 1.0 % with 2 mm and 0.5 % with 1.4 mm. It works for parts made of
full cylinders round one axis and flat faces across it (`test_end_to_end_theory_live.py`, `test_tet10_thin_wall`).

**Thin walls of any outline:** tubes with holes, cones, domes, bent plates and the heads of tanks. The part must be one sheet of even thickness, with a radius
of more than 80 walls at the automatic size. One side gets even triangles with sides of 0.35 of the root of radius times wall, smaller beside small holes,
and one row of elements goes straight through the wall. Every node lies on the surface of the part (`test_sheet_mesh`). In aluminium, at the size
that Chudware picks:

| Part | Theory | Chudware over theory | Stated mesh error |
|---|---|---|---|
| Cone, radius 106 to 60 over 80 mm, wall 0.5, pressed along its axis between round rims | Seide (1956), `2πE t² cos²α / √(3(1−ν²))` | 1.002 | 1.7 % |
| Half a sphere, radius 60, wall 0.5, outside pressure, clamped | Zoelly (1915), `2E (t/R)² / √(3(1−ν²))`, without a clamp | 0.988 | 1.0 % |
| Tube, radius 100, wall 0.25 and 36 mm long, a hole of 2 mm, pressed on its free rim | as above, without the hole | within 3 % | |
| The same cone and dome under pressure inside, stress away from the rims | membrane theory | within 5 and 3 % | |
| Tube, radius 100, wall 1, a hole of 3 mm, pulled | Kirsch, 3 times the stress | 2.99 times, 3.00 to 3.04 with sizes of 15 to 3 mm | 3.2 % |

A size given by hand counts as far as the bend allows it. With 6 mm on a tube of radius 50, wall 0.5 and a hole of 10 mm the general mesher read the
movement 15 % and the stress 11 % too low and stated an error of 2.4 %. Now they are 2 and 4 % low, with 6 % stated.

The general mesher had no mesh for the tube after ten minutes, and the dome took its search longer than that. A hole in a flange, a tube closed by a floor and
walls of several thicknesses still go to the general mesher, which takes long over walls this thin and can refuse them.

**Thin round walls** through `run_fea_buckling`, steel, radius 60 and wall 0.6 mm where nothing else is given:

| Part | Theory of the perfect wall | Chudware | Share for a real wall | `design_load_factor` |
|---|---|---|---|---|
| Can, 60 mm high, pressed at its rim | 1210 MPa | 1197 | 0.58 | 696 |
| Half a sphere under outside pressure | 24.2 MPa | 23.8 | 0.145 | 3.44 |
| Tube, radius 60, wall 1.2 and 120 mm long, twisted between a clamp and a stiff cap | 814 MPa | 867 | 0.67 | 581 |
| Tube, radius 30, wall 1 and 600 mm long, under outside pressure between clamps | 2.19 to 2.54 MPa | 2.54 | 0.90 | 2.29 |

The formula for torsion lets the ends turn, and here both are clamped. For the long tube the theory gives the range between ends that turn
and clamped ones. Both were solved with elements of 4 mm: the stated mesh error is 1.4 and 1.2 %. With the size that Chudware picks it is 4 % for
the long tube, and 18 % for the capped tube with a wall of 0.6 mm; the result warns of both.

To run it again: `test_fea_buckling`, `test_end_to_end_theory_live.py`, `python -m benchmarks.measured.local_buckling`,
`python -m benchmarks.measured.thin_cylinders`.

### Yielding

A hollow sphere under inner pressure, bore 20 and outside 40 mm, yields from the bore outwards. How far, the
stress, the movement and the pressure that bursts it are known exactly (Hill, 1950). One eighth of it between
three symmetry planes, steel that yields at 250 MPa:

| Elements through the wall | 3 | 5 | 8 | 10 |
|---|---|---|---|---|
| Movement, largest error | 1.6 % | 0.5 % | 0.12 % | 0.12 % |
| Stress, largest error, of the yield stress | 12 % | 5 % | 5 % | 2 % |
| Bursting pressure over the exact one | 1.001 | 1.000 | 0.998 | 1.000 |

The stress is worst where yielded and elastic metal meet, because it has a kink there. A sphere that hardens has the same
errors. The movement that stays after unloading was within 1 % of the exact one on 5 elements.

The same sphere and a long tube as CAD parts through `run_fea_static`, on the mesh that the engine picks:

| | Theory | Chudware |
|---|---|---|
| Sphere yields to radius 27, 30, 34: outside moves | 0.01076, 0.01477, 0.02149 mm | −0.14, −0.25, −0.25 % |
| Sphere: yielded volume, of the whole | 20.9, 33.9, 55.9 % | 21.4, 34.1, 55.5 % |
| Sphere bursts at, found at 40 and at 90 % of it | 2Y ln(b/a) = 346.6 MPa | 346.9 and 346.9 (+0.1 %) |
| Tube 20/40 between end planes bursts at, likewise | (2Y/√3) ln(b/a) = 200.1 MPa | 200.1 and 200.1 (0.0 %) |

Every study without hardening gives the load at which the part collapses, whether it carries the load it was given
or not. Against theory:

| Collapse load | Theory | Chudware |
|---|---|---|
| Square bar, bent, at 30, 80 and 150 % of it | Yields through, `Y a³/4` | −0.2 % each time |
| Square bar, twisted, 2, 4 and 8 elements across | Shear limit times `a³/3` (Nadai) | +2.7, +0.3, −0.1 % |
| Strip pressed on a block between walls, 4, 8 and 12 elements across the strip | `(2 + π)` times the shear limit (Prandtl) | +2.4, +1.2, +0.8 % |
| Hollow sphere, at 20 to 200 % of it | `2Y ln(b/a)` | 0.0 % |
| CAD plate 40 × 4 mm with a 16 mm hole, pulled, default mesh | Rest of the section times `Y` | +1.5 % |
| Two blocks pressed on each other, at 33, 80, 125 and 200 % of it | Section times `Y` | 0.0 to +1.0 % |

The strip is the hard case, because the metal under it can only flow round corners. In bending the mesh matters more.
A 5 mm thick beam, clamped at one end, on a roller at the other and loaded in the middle:

| Element size, the same everywhere | Default, 1 through the thickness | 2.5 mm | 1.7 mm | 1.25 mm | 1.0 mm |
|---|---|---|---|---|---|
| Collapse load over that of a thin beam | 1.285 | 1.262 | 1.223 | 1.205 | 1.203 |

So the default mesh reads 7 % high here. What is left at 1.0 mm is real: the beam is wide, and its hinges form beside the
clamp and the loaded block. The second search, on finer elements only where the metal flows, gives nearly the same for a
fraction of the time. Each load is over the one from the plastic moment of the section:

| Part, default mesh | First search | Second, reported | Much finer mesh | Reported is high by | Said to be at most |
|---|---|---|---|---|---|
| Beam above | 1.285 | 1.217 | 1.203 | 1.1 % | 5.6 % |
| Strip 80 × 10 × 4 mm, clamped, pushed at its end | 1.156 | 1.130 | 1.122 | 0.7 % | 2.3 % |
| Plate 60 long, 80 wide, 4 mm thick, likewise | 1.111 | 1.052 | 1.040 | 1.2 % | 5.6 % |
| Angle of 3 mm sheet, one leg clamped | 1.071 | 1.028 | 1.027 | 0.1 % | 4.2 % |
| Strip 3 mm thick, clamped at both ends, loaded on a block | 1.319 | 1.265 | 1.225 | 3.3 % | 4.3 % |
| Plate with a hole, pulled, from the table before | 1.021 | 1.015 | 1 (theory) | 1.5 % | 2 % |

What was left in the bent parts was less than the step from the first search to the second. So that step is reported as how
much too high the load can still be, but never less than 2 %, because the search itself stops a little early. Without a second search it is 6 % where the mesh had
about two elements through the wall at first (2.5 mm in the table of the beam is 4.9 % high), and 8 % where it had fewer. A part that carries its load by less than this gets a warning. Halving the elements everywhere
is a poor test: the wide plate gave 1.111 and then 1.112.

An L-bracket with two holes gives 1.781 times its load on the default mesh and 1.783 on a
finer one.

**A third fault, found with the collapse load, also fixed.** Close to collapse the load steps could slide past it. The
beam above, on the default mesh and 1 % over its collapse load, came back as carrying the load, with a movement of 143 mm.
Now the collapse load is found first and a load past it is refused at once, with the number.

**Two faults that this found, fixed in December 2026.** With a material per body, only the yield strength of the first
material decided whether anything yields. A bar with one strong and one weak half, just above the
strength of the weak one, came back as unyielded with 276 MPa in metal that yields at 100, or right, depending on
which half was listed first. And symmetry planes were refused.

A part that yields shows a factor of safety near 1 however close it is to collapse, because its stress
cannot rise. The app now shows how much of it yields, what stays and the load at which it collapses, and the
result warns.

To run it again: `test_fea_plastic`, `test_end_to_end_theory_live.py`.

### Fillets on stepped shafts

The peak stress in a fillet was compared with a second solver, written for this purpose only
(`benchmarks/simsuite/shoulder_reference.py`). It solves the exact shape as a body of revolution with
its own elements and shares nothing with Chudware's engine or mesher. Three mesh sizes agree within
0.3 %, and a shallow half-round groove gives 3.02 where the textbook limit is 3.00.

A steel shaft stepping from 20 to 14 mm, default mesh, peak stress in the fillet:

| Load | Fillet | Exact | Chudware |
|---|---|---|---|
| Tension, 10 kN | 3 mm | 107.5 MPa | 110.3 (+2.6 %) |
| Tension, 10 kN | 1.5 mm | 132.3 MPa | 134.2 (+1.5 %) |
| Tension, 10 kN | 0.75 mm | 167.1 MPa | 172.0 (+3 %) |
| Bending, 50 N·m | 3 mm | 268.7 MPa | 266.5 (−0.8 %) |
| Bending, 50 N·m | 1.5 mm | 325.4 MPa | 324.3 (−0.4 %) |
| Torsion, 50 N·m, shear | 1.5 mm | 125.9 MPa | 128.0 (+1.7 %) |

A 0.4 mm fillet is too small for the default mesh here: the peak read 117 MPa instead of 210, with the
`mesh_shape` warning. Use an element size near the fillet radius for such details.

**The handbook charts read low.** The same solver shows how far Roark's and Peterson's chart formulas are
from the exact shape, for D/d from 1.2 to 3 and r/d from 0.025 to 0.2:

| Shape | Tension | Bending | Torsion |
|---|---|---|---|
| Stepped shaft | 5 to 21 % low | 9 % low to 2 % high | 1 to 2 % high |
| Stepped flat bar | 9 % low to 5 % high | 9 % low to 1 % high | – |
| Shaft with U-groove | 3 to 11 % low | 9 % low to 6 % high | 9 % low to 4 % high |

So a hand calculation for a stepped shaft in tension gives a lower stress than a correct simulation.
The `stress_concentration` calculator now uses fits of the exact solutions, within 2 % (3.5 % for a groove in
bending), and returns the handbook's value beside them as `kt_handbook`.

To run it again: `test_element_order_live.py`, `test_stress_concentration.py` and the benchmark above.

### Large parts and little memory

When a mesh is too large for the usual solver on your computer, the study uses one that needs less memory. It
first solves a coarser model of the part, and then improves the answer on the
full mesh until the forces balance to one part in ten billion, or to the rounding limit of the computer's
numbers. A result that does not get there is refused. Measured on a busy 11-core computer, meshing included:

| Steel part, one end fixed | Elements | Usual solver | The other solver | Difference in stress and movement |
|---|---|---|---|---|
| Box tube 40 × 40 × 2, 200 mm long | 148,800 | 100 s, 7.2 GB | 44 s, 1.6 GB | none in the 6 digits shown |
| Block 60 × 60 × 60 mm | 99,432 | 163 s, 4.0 GB | 44 s, 1.6 GB | none in the 4 digits shown |
| Box tube 40 × 40 × 2, 400 mm long | 297,600 | does not fit 16 GB | 116 s, 3.2 GB | |

The memory is the estimate that Chudware checks before it starts. Until December 2026 the third part did not
finish within 40 minutes.

A frequency study always takes the usual solver. Whether it fits is estimated from the part's own mesh, because a thin
part needs much less than a block of as many elements. Until December 2026 the number of elements alone decided, and a thin plate
of this size was refused at every mesh setting on a computer with 32 GB:

| Aluminium part, 13 modes, ten-node elements | Nodes | Estimate | Highest use measured |
|---|---|---|---|
| Plate 305 × 203 × 1.6 mm, elements of 1.8 mm | 265,637 | 10.6 GB | 6.5 GB |
| Block 200 × 200 × 200 mm, elements of 10 mm | 101,901 | 14.8 GB | 8.6 GB |

If it does not fit, the message names an element size that should.

These parts have ten-node elements. Their coarser model is made of the corner nodes only. For four-node
elements, and where the corner nodes are too many for the memory, neighbouring nodes form groups that move as
rigid pieces. On a computer with 22 threads, meshing included, for a plate that hangs with 0.35 mm play on a steel pin
and is pulled with 1500 N:

| Four-node elements | Usual solver | The other solver | Before the groups | Difference in stress and movement |
|---|---|---|---|---|
| 128,951 | 33 s | 49 s | 172 s | none in the digits shown |
| 359,705 | 48 s | 72 s | no answer after 159 s | none in the digits shown |

On 30 studies of this plate, with elements from 1.1 to 2.7 mm, loads from 5 to 6000 N and different play, both
solvers gave the same answer 22 times and the same refusal 8 times.

Contact and bolts factor the matrix again in every round, so from 40,000 ten-node nodes such a study uses the other
solver first, and the usual one if that gives up. With friction or yielding it stays with the usual one. Two steel
plates, 25 mm wide, with M5 bolts every 25 mm, on a computer with 22 threads, meshing included:

| Plates | Nodes | Usual solver | The other solver | Difference in stress, joint pressure and movement |
|---|---|---|---|---|
| 5 mm, one bolt, bent, coarser seats | 24,552 | 13 s, 1.7 GB | 15 s, 0.6 GB | none in the digits shown |
| 5 mm, one bolt, bent | 60,329 | 45 s, 5.7 GB | 34 s, 0.9 GB | none in the digits shown |
| 5 mm, two bolts, bent | 99,277 | 158 s, 9.4 GB | 72 s, 1.5 GB | none in the digits shown |
| 5 mm, three bolts | 163,180 | 153 s, 15.9 GB | 46 s, 2.0 GB | none in the digits shown |

A solid part on its own is quicker this way too, so from 40,000 ten-node nodes it also uses the other solver first. After 500 steps without an answer
the usual one takes over. In thin sheets the usual solver has little to do and stays the first choice: there are about 2 nodes per element in a sheet
one element thick and 1.4 in a solid, and the two solvers break even near 1.75. The border is set at 1.7. On the same computer:

| Part | Nodes | Usual solver | The other solver | Difference in stress and movement |
|---|---|---|---|---|
| Block 40 × 40 × 40 mm | 40,029 | 8.6 s, 2.1 GB | 3.3 s, 0.4 GB | none in the digits shown |
| Block 50 × 50 × 50 mm | 86,761 | 30.7 s, 5.8 GB | 6.5 s, 0.7 GB | none in the digits shown |
| Bar 200 × 40 × 40 mm | 292,826 | 151.7 s, 22.8 GB | 23.6 s, 2.4 GB | none in the digits shown |
| Rubber block, Poisson's ratio 0.499 | 58,330 | 14.7 s, 3.5 GB | 11.6 s, 0.5 GB | none in the digits shown |
| Rubber glued to steel, 40,000 times softer | 67,430 | 20.1 s, 4.9 GB | 7.0 s, 0.7 GB | none in the digits shown |
| Block held by a very soft spring | 58,330 | 14.7 s, 3.5 GB | 5.0 s, 0.5 GB | 1 part in 10 million |
| Sheet 300 × 200 × 1.5 mm | 172,894 | 15.7 s, 3.0 GB | 25.7 s, 0.9 GB | none in the digits shown |

The usual solver keeps its work for the next load on the same part, the other one starts again. A second load on such a block used to take
about a second and now takes as long as the first.

**Checked by.** [C++] `large solids take the iterative solver, sheets the direct one, and both give the exact stretch`

To run it again: `test_fea_contact -tc="ICCG*"`.

### Electromagnetics

**What these solvers assume**, in plain words. If one is false for your board, the result is about a
different board.

| # | Assumption | It fails when |
|---|---|---|
| E1 | A trace is long and uniform, so a slice through it says everything | Bends, vias, connectors, pads, gaps in the plane |
| E2 | The field around a trace looks like a static one (no dispersion) | The dielectric is thicker than about a twentieth of a wavelength in it: 1.6 mm above about 5 GHz |
| E3 | The reference plane is solid copper | Slots and splits. The board check refuses to pass a trace whose plane it cannot find |
| E4 | Laminate has one permittivity in every direction, as entered | Woven glass varies by a few percent. Usually the largest error in real work |
| E5 | A power network carries steady current, in copper at 20 °C | Copper gains 0.39 % resistance per degree. Decoupling and ripple are not modelled |
| E6 | A waveguide is straight, lossless and perfectly matched | Any real joint. S11 is zero by assumption, not a result |
| E7 | An antenna sits on a bare board with ground a fifth to a half of a wavelength square | Enclosures, batteries, cables, hands and other board sizes all detune it |

**How each was checked.** The formulas are compared with a field solver, and the field solver with exact
theory and other vendors' published results, so the chain ends outside Chudware.

| Solver | Reference | Largest difference |
|---|---|---|
| Field solver, coupled stripline | Exact theory (published table) | 0.4 %; test limit 1 % |
| Field solver, thin stripline | Cohn's exact solution | 0.4 % |
| Field solver, coated and etched pairs, single lines | Polar Instruments and HyperLynx published values | test limit 1 % |
| Microstrip formula, w/h 0.1 to 10, εr 1 to 10.2 | Field solver | 1.7 %; effective permittivity 3 % |
| Stripline formula, centred | Field solver | 0.6 % |
| Stripline formula, off centre 2:1, 3.5:1, 10:1 | Field solver | 2.2, 5.0 and **12.8 %** |
| Grounded coplanar formula, copper 0 to 70 µm | Field solver | 4.6 % |
| Pair formulas, copper 0, 35 and 70 µm | Field solver | 0.8, 3.2 and 6.9 % |
| Copper loss, 1 to 10 GHz, single lines and pairs | Current solved inside the metal, a separate method | 4.9 % |
| Copper loss, 5 to 100 MHz | The same | 9.4 % high |
| Crosstalk, near end | Exact even and odd modes | 3 % |
| Crosstalk, far end | The same | 10 % low when the gap is half the trace width, less when wider |
| Power network, track at any angle, arcs, wide copper | Sheet resistance × squares | 2 % |
| Power network, right-angle corner | Exact, 0.5587 squares (Hall 1968) | 0.6, 0.2 and 0.1 % at 0.25, 0.1 and 0.05 mm cells |
| Power network, peak current density | Current ÷ cross-section | −2 to +15 %. At a sharp corner it has no finite value and grows as cells shrink |
| Waveguide cutoffs, 10:1 guide, all names and modes | Exact | 0.64 % |
| Waveguide cutoffs, WR-90, square, round | Exact | 0.13, 0.03 and 1.4 % (0.5 % with 200 cells) |
| Waveguide pulse, 0.05 to 30 m | Nothing may arrive before light; energy in = energy out | 0.002 % arrives early; 0.13 % of the energy unaccounted for |

**openEMS**, an established open-source field solver that Chudware starts as a separate program, was checked before
it was used to judge anything:

| Case | Reference | Largest difference |
|---|---|---|
| Straight WR-90 guide, 100 mm, empty and filled | Exact | Phase 0.4° of 639°, transmission 0.05 dB |
| WR-62 guide, εr 1 and 3, chosen and run separately in review | Exact | Phase 0.3° of 653°, transmission 0.2 % |
| Guide narrowed to 9 mm, too small for the wave to pass | Exact decay | 0.5 % |
| Metal iris in WR-90 | Mode matching | 0.012 in S11 and S21 |
| Half-wave dipole | Moment method | Length 0.1 %, resistance 72.2 against 72.2 Ω |
| Three microstrip lines, εr 2.2 to 9.8 | Hammerstad and Jensen | Impedance 1.2 % |
| Three patch antennas that others built and measured | Published measurements | Resonance +1.8, +0.7 and −0.8 % |

The feed resistance of the third patch was 99 Ω against 73 measured; the cause is not known.

**Antenna sizes.** The calculators' copper was then simulated in openEMS on bare square boards. "Best match" is how
far from the target the antenna reflects least. S11 is in dB at a 50 Ω feed: −10 dB reflects a tenth of the power,
−6 dB a quarter. Laminate thickness is given in wavelengths in air: 1.6 mm is 0.013 at 2.45 GHz and 0.031 at 5.8 GHz.

| Antenna | Laminate | Cases | Best match against target | Error the tool states |
|---|---|---|---|---|
| Patch | Up to 0.02 | 8 | −1.4 to +0.8 % | 2.5 % |
| Patch | 0.025 to 0.045 | 6 | +1.0 to +8.4 % | 9 %, with a warning |
| Monopole | Up to 0.02 | 15 | −8.8 to +16.8 % | 17 % |
| Monopole | 0.031 | 4 | −24.6 to +22.0 % | 25 %, with a warning |
| Inverted-F, 0 to 3 folds | Up to 0.02 | 14 | −0.2 to +12.8 % | 13 % |
| Inverted-F | 0.031 | 2 | +5.8 and +30.0 % | 31 %, with a warning |

On thicker laminate than this the tool states no error, because nothing was simulated there. The worst cases are all
on low permittivity (2.2). The full list is in [EM_SIMULATION.md](../reference/EM_SIMULATION.md#how-far-to-trust-it).

What this says: the calculators give a starting size. A patch is close, but its band is only about 2.5 % wide, so
expect to trim it. A monopole or inverted-F on thin laminate usually still works at the target, because its band is
wide. On thick, low-permittivity laminate do not build one without simulating it.

A second solver written for this work
([`antennas.py`](../../benchmarks/electromagnetics/antennas.py)) puts monopoles up to 19 % and inverted-Fs up to 10 %
lower than openEMS. It moves towards openEMS as its grid is refined, so openEMS is the one used here, but this
disagreement is not fully explained. No monopole, inverted-F, gain, efficiency or bandwidth has been compared with
a measured board, and openEMS has not been run on Windows.

**Defects found by the electromagnetic work, and fixed:**

| Where | What was wrong |
|---|---|
| Impedance formulas | The IPC-2141 forms were used far outside their range. Wide microstrip and stripline read up to 100 % low; pairs from 25 % low to 19 % high |
| Trace loss | Copper loss read 70 to 230 % high |
| Power network | Tracks off the grid's axes read 15 to 58 % too resistive and up to twice the current density. Arc tracks counted as open. Long pads and wide copper were cut off at the edge of the grid |
| Waveguide modes | Modes missing from the tables were mislabelled or left without a name |
| Waveguide pulse | In guides longer than a few metres the late part of the pulse appeared at the start; past 10 m the whole pulse did |
| Monopole antenna | Tuned 36 to 43 % above the target, because it was sized as if ground ran under it. One fixed factor replaced that, and was still up to 18 % off on ordinary laminate; the size now depends on the laminate |
| Antenna error stated by the tool | One figure for all laminates. Thick laminates were up to 8 % off for patches, 25 % for monopoles and 30 % for inverted-Fs |
| Inverted-F antenna | No usable resonance near the target |
| Patch antenna | The feed was cut too deep, leaving about a fifth of the power reflected at best. Bandwidth was understated by half |
| Checks that proved nothing | Two compared a formula with itself. The antenna "analysis" returned the design target by construction and still does, but now says so |

### Airflow

Two solvers share the work by Reynolds number, which is speed times width divided by viscosity. The built-in wind
tunnel (a lattice-Boltzmann method) is for slow, small or viscous flow. OpenFOAM is for ordinary speeds; it is a separate
program that setup installs.

**Built-in wind tunnel.** All cases, references and failed attempts are in
[WIND_TUNNEL.md](../reference/WIND_TUNNEL.md).

| Check | Reference | Result |
|---|---|---|
| Decaying vortices, 16, 32 and 64 cells | Exact | 2.5, 0.63 and 0.16 %: second order, as the method predicts |
| Force on a body | Momentum lost by the air | within 0.1 % |
| Drag of a sphere (Re 1 to 1000), a cube (Re 5 to 200) and a long cylinder (Re 100) | Published correlations; one published value for the cylinder | -3.9 to +9.4 % |
| The same through the tool, on the cells it picks itself: sphere Re 0.64 to 50, cube Re 5 to 50 | Schiller and Naumann; Saha | +1.2 to +5.6 % |
| Drag of two spheroids and a round-ended rod at five angles, Re 10 to 1000 | Published fits to another lattice-Boltzmann program | -5.8 to +11.8 %. At Re 1000, 6 of the 15 positions were refused and have no number |
| Lift of the same shapes | same | -14.3 to +12.7 %. Two formulas agree for one shape; the other two have only this one |
| Drag of discs facing the stream, Re 10 to 100 | OpenFOAM on a body-fitted mesh | -4.2 to +8.2 % |

Each result states a drag error of at least 15 %. The first version of the label was 10 %; the rod exceeded it, so the rod
is no independent test of the present one. One published drag formula for the spheroid disagrees by up to 26 %; solving the
end-on position with OpenFOAM showed that formula to be off there, not the tunnel. Above Reynolds number 1000 the tunnel
gives no number. At 100 000 its error neither settled nor shrank with smaller cells; between the two nothing was measured.

**OpenFOAM**, steady flow with the k-omega SST turbulence model, coarse preset:

| Shape | Reference | Result | Error the tool states |
|---|---|---|---|
| Sphere, Re 10 000 | Fit to measurements, 6 % scatter | Cd 0.432, 3.5 % high | 20 % |
| Cube, Re 10 000 | Measured, 1.05 | Cd 1.033, 1.6 % low | 24 % |
| Car body (Ahmed, 25 degree slant), Re 4.2 million | Measured with stilts and near the ground, 0.285 to 0.299; ours has neither | Cd 0.341, 14 to 20 % high | 40 % |
| Wing, 6:1, 4 degrees, Re 6 million | Calculated from section data and lifting line, not measured | Cd 0.021, 54 % high (35 % of our own value); lift 9 % low | 50 %; the mesh error could not be estimated, and the result says so |
| Wing, 6:1, NACA 0012, 4.2 and 8.3 degrees, chord Re 3.2 million | Measured, NACA Report 460, read from its graph | Cd 0.018 and 0.040, 27 to 35 % high; lift 4 to 6 % low | none: its Reynolds number on the span lies just outside the checked range |
| Flat plate 5:1 across the flow | Measured, 1.20 | 25 to 45 % high, did not settle | none |

- **An error is stated only for cases like these**: the same kind of shape, the same preset, and a Reynolds number within a
  factor of three. Everything else reads "Unchecked". That includes all heat transfer.
- **No settled answer, no number to rely on.** Long blunt shapes shed vortices that a steady solver cannot follow. Such a
  result says that it is not settled and gets no error figure.
- **Lifting shapes read too high** on practical meshes. A NACA 0012 section was 5 to 15 % high at 10 degrees and 25 % high at
  15 degrees. Stall was not checked for wings.
- **Flat plates across the flow read too high**, by 12 to 45 % in our runs (10:1 plate 12 and 36 % on two meshes).
- **The program itself is checked before use.** Channel flow has an exact solution; the installed OpenFOAM must reproduce
  it in all six directions and with both flow solvers, or it is refused. One public package (conda-forge v2412) fails: it
  computed 0.55 and 1.10 where 1.008 is right. The official v2412 package and the build that Chudware installs on Linux give 1.007,
  and their drag for the sphere and the cube agrees within 0.01 %. The car body, the wing and the plates were run on the official
  package only.

### Hydraulic circuits and sizing

**What the simulator assumes**, in plain words.

| # | Assumption | It fails when |
|---|---|---|
| H1 | Pressure is the same everywhere in a hose at one instant | A valve shuts faster than a pressure wave can run to the end of the line and back. The result gives a separate water-hammer bound and warns |
| H2 | Hoses cause no friction loss in the simulated pressures | Long or narrow lines. The loss is reported per hose, and the piping handoff computes it properly |
| H3 | Pump and motor efficiencies are constants | Far from the rated point, and at standstill: a held motor does not creep |
| H4 | Accumulator gas exchanges no heat after charging | Dwells of minutes |
| H5 | Oil below about 0 bar absolute forms a cavity | Pressures after the cavity closes are indicative only |

**How it steps through time.** A fourth-order implicit Runge–Kutta scheme (ESDIRK4(3), Kennedy and
Carpenter 2003) that does not damp real oscillations away. Its coefficients satisfy all eight order
conditions to rounding. Peaks are taken between the saved samples as well as at them.

"Radau" is a different integrator (scipy) on separately written equations of the same circuit: it checks
the solution in time, not the component laws.

| Quantity | Reference | Before | Now | Reference value |
|---|---|---|---|---|
| Load on trapped oil, 1000 kg: frequency | Closed form | 19.82 Hz | 20.91 Hz | 20.91 Hz |
| The same: swing left after 20 cycles | Closed form (no damping) | none | 99.9 % | 100 % |
| Sudden load on an 80/45 mm cylinder: peak | Closed form, worked separately by the reviewer | not run | 191.7 bar | 191.8 bar |
| Spike, valve shut in 1 ms, 3 t, 2 % air | Radau | **19.5 bar** | 144.9 bar | 145.2 bar |
| Spike, 10 ms, 1 t, 0.2 % air | Radau | 58.3 bar | 28.9 bar | 27.9 bar |
| Pump into a closed line, 2 % air | Radau | 130.2 bar | 109.8 bar | 109.9 bar |
| Relief valve at 4 times its rated flow | Fixed orifice | **280 bar** | 3520 bar | 3520 bar |
| Relief valve opening in 25 ms: peak | Radau | not modelled | 232.1 bar | 232.1 bar |
| Water-hammer bound, 24 lines | Method of characteristics | no warning | never exceeded | |
| Accumulator, 5 L between 150 and 250 bar | NIST nitrogen data | **18.75 L** | 39.7 L | 39.8 L |
| Rod buckling, 63/36 mm, 800 mm stroke | Euler | not checked | 0.84 | 0.84 |
| Culvert outlet speed, pipe and box | MSMA chapter 27 examples | 2.89 m/s; refused | 3.74; 4.25 m/s | 3.6; 4.5 m/s |
| Runoff: travel time, depth, peak flow | TR-55 and NEH 630 examples | the same | 1.530 h, 2.805 in, 2349 ft³/s | 1.53, 2.81, 2356 |

Across 85 random circuits the peak at default settings was within 0.21 % of a run with a much finer step.

Found and fixed. The first four made a system look safer than it is:

| Where | What was wrong |
|---|---|
| Pressure spikes | The old scheme erased them, or invented them. Peaks were up to 88 % too low |
| Relief valves | Passed unlimited flow with almost no pressure rise |
| Accumulator size | Half of what is needed: ideal gas, constant temperature |
| Motors and pumps | NEMA motors on 50 Hz were not derated, pump size ignored leakage (5 % small), motor current was up to 11 % low |
| Load passed to FEA | Any pressure could be typed in, unchecked. It is now the simulated peak of each side |
| Misspelled settings | Silently ignored. Now refused by name |
| Parts placed from the library | Their sizes were stored where the simulator did not read them |
| Energy balance | Compared a number with itself, so it always read 0 % |

**Not checked:** measurements from a real hydraulic circuit (none were used), NEMA frames below 1 hp, and
culvert headwater against anything better than chart readings (8 % low for a pipe, 5 % high for a box).

### Pipe networks, ducts, pressure vessels and pipe strength

This covers the network calculation (`piping_solve`) and the sizing tools, which use published
correlations for friction and fittings. The 3-D flow inside a single fitting is a different solver.

**What it assumes**, in plain words.

| # | Assumption | It fails when |
|---|---|---|
| N1 | The flow is steady | Valves shut quickly or pumps trip. No water hammer is calculated here |
| N2 | A pipe's friction depends on its bore, wall roughness and speed only, by Colebrook's formula | The wall roughness is not known. Real new steel pipe and the formula differ, see below |
| N3 | Each fitting causes a loss of its own, as if long straight pipes sat on both sides | Fittings follow each other closely |
| N4 | Gas stays at one temperature along the pipe | Insulated, fast gas flow. Its largest possible flow is then up to 7 % higher |
| N5 | One fluid, one phase | Liquid boils or gas condenses. Refused when the inlet state is already on the wrong side |

**Is the network solved correctly?** The reference is a separate program that balances loops, where
Chudware balances the junctions.

| Quantity | Reference | Error |
|---|---|---|
| 200 random networks with loops and pumps, laminar to rough | Separate loop solver | 0.0001 % of the largest flow |
| Three-reservoir problem | Larock, Jeppson and Watters, example 2.7 | up to 0.13 % |
| Friction factor, Re 4000 to 10⁸ | Colebrook, iterated fully | 0.05 % |
| Pumps: duty point, speed, two in series, two and three in parallel | Worked separately | below 0.001 % |
| Gas pressure drop, up to Mach 0.78 and 1500 m of rise | The flow equation integrated along the pipe | 0.03 % |
| Choked gas flow | Closed form | 0.02 % |
| Published gas examples | Giles, Evett and Liu; Menon | up to 1.5 % |
| Water properties, 275 to 615 K | NIST | 0.02 % |
| Methane and nitrogen, to 10 and 20 MPa | NIST | density 0.3 %, viscosity 2.1 % |
| Carbon dioxide | NIST | density 1.3 %, viscosity 5.7 % near its condensing pressure |
| Pump suction head | Purdue and two other worked examples | 0.1 % |
| Site water networks (Hazen–Williams), 100 random | Balance of every junction and loop | below 0.0001 % |

**How far the correlations are from measurements.** This is the real uncertainty of a design, and no
solver removes it.

| Quantity | Measurement or other source | Chudware against it |
|---|---|---|
| Smooth pipe, Re 3×10⁴ to 3.5×10⁷ | Princeton superpipe | 0 to 5 % low |
| New steel pipe, 150 to 350 mm, default roughness | US Bureau of Reclamation | 1 % low to 20 % high, 8 % high on average |
| Sand-roughened pipe, between smooth and fully rough | Nikuradse | up to 19 % high |
| Orifice plates | ISO 5167-2 | 1 to 4 % low |
| 90° bends | Four other published formulas | From 61 % below to 4 times ours |
| Reducers | Six other published formulas | **At the low end:** others are up to 9 times ours |
| Tees | Crane's examples; Gardel; Ito and Imai | Crane 0.3 %; others differ by up to 0.4 velocity heads |

So the sum of many fittings can be wrong by tens of percent. For a loss that decides the design, enter
the maker's own K value.

**Strength checks.**

| Quantity | Reference | Error |
|---|---|---|
| Pipe wall, ASME B31.3 | Published example | 0.03 % |
| Vessel shell and head, ASME VIII-1 | CodeCalc; Farr and Jawad | 0.03 % |
| Nozzle reinforcement and neck wall | Published scrubber example | 0.02 % |
| Collapse under vacuum, allowable pressure | Five published examples | 0.2 % |
| Air pressure at altitude, for ducts | ISO 2533 | below 0.001 % |

Found and fixed. The first six could make a system look safer than it is:

| Where | What was wrong |
|---|---|
| Nozzles on a vessel under vacuum | Not checked for reinforcement under outside pressure, and the neck of a vacuum-only vessel was checked against the minimum plate thickness alone |
| Pipe wall | Welded pipe was treated as seamless, which overstates A312 by 25 % and A53 by 18 % |
| Pipe wall, very thick or very cold | Could still be reported as passed when the code asks for special design or impact testing |
| Checking a pipe against 3-D flow | Accepted the drag of a wind-tunnel run as the pressure loss inside the pipe |
| Site water networks | No warning when pressure fell below atmospheric |
| Pumps with thick liquids | The water curve was used unchanged. It is now corrected by ANSI/HI 9.6.7, or a warning asks for the best-efficiency point |
| Networks with tees | Some never settled. None of 24 000 random ones is refused now |
| Ducts | Sized with sea-level air at any altitude |

**Not checked:** measurements from a complete real pipe network. B31.3 flexibility, wind, earthquake and
branch reinforcement, and the brittle-fracture temperature of vessels (UCS-66), are **not calculated**;
the results list them. Some allowable stresses in the material tables could not be compared with a
published copy, so check them against your own edition of the code.

### Flow inside pipes and ducts

This is the 3-D solve (`run_pipe_flow`, and "From CFD" for one fitting). Two solvers share the work.

**How it is calculated.** The built-in solver divides the bore into cubes that are cut to fit the wall, and solves
steady, incompressible flow by a finite-volume method; turbulence uses the Spalart-Allmaras model with a wall
function. It handles laminar flow and turbulent straight pipe. It reads turbulent bends and area changes low, so it
refuses them and they go to OpenFOAM: a body-fitted mesh with wall layers, the k-omega SST model with wall functions,
developed inflow, 60 diameters of pipe after the fitting, and two meshes (14 and 20 cells across). Straight pipe is
added before and after a fitting for the solve, and its friction is taken off again.

| # | Assumption | It fails when |
|---|---|---|
| F1 | The flow is steady | It sheds vortices, or lies between Re 2300 and 4000, where nothing here predicts it |
| F2 | The fluid does not compress and has one viscosity | Fast gas, polymers, slurries |
| F3 | The flow that enters is fully developed | Another fitting sits close upstream |

**Built-in solver.**

| Case | Reference | Error |
|---|---|---|
| Round pipe, laminar, Re 1 to 2000, 20 cells across | Exact, 64/Re | -0.2 to -1.2 % |
| The same at Re 100 on 8, 12 and 16 cells | Exact | +0.2, -0.5 and -0.6 % |
| Velocity across the pipe | Exact | within 0.2 % |
| Square duct at two angles to the grid | Exact, 56.91/Re (White) | -1.7 and -1.8 % |
| 2:1 rectangle; ring with radius ratio 0.5 | Exact, 62.19/Re and 95.25/Re (White) | -1.4 and -1.2 % |
| Entry of a pipe, 6 diameters, Re 100 | Shah 1978 | +6.7 % |
| Friction inside a curved pipe, radius 5 diameters, Re 200, 10 and 16 cells | Ito 1959 | +5.9 and +4.5 % |
| The same at Re 1000 | same | -5.1 and +3.7 % |
| Sudden 1:2.6 expansion, laminar, Re 4 and 60 | Another solver, refined to its limit (Miranda, Pinho and Oliveira 2003) | -9.3 and -3.1 % |
| Whole 90° bend, laminar, radius 1.45 diameters, Re 472, 12 and 20 cells | OpenFOAM, not a measurement | -5.2 and +0.2 % |
| Smooth straight pipe, turbulent, Re 10⁵ and 10⁶, 10 cells | Colebrook | +3.0 and +2.3 % |
| The same with very rough walls, sand grain 0.01 of the bore | Colebrook | **12 to 14 % low**; the result says so |

**OpenFOAM, all at Re 10⁵.** `K` is the loss divided by the velocity head at the inlet.

| Case | Reference | 14 cells across | 20 cells across |
|---|---|---|---|
| Smooth straight pipe | Colebrook | -2.4 % | -2.4 % |
| Rough straight pipe, sand grain 0.001 of the bore | Colebrook | -6.5 % | -6.5 % |
| 90° bend, radius 1.5 diameters: K 0.240 and 0.253 | Ito 1960, K 0.227 | +5.6 % | +11.3 % |
| The same bend | Coffield 1995, K 0.323 | -25.6 % | -21.6 % |
| Sudden expansion, 10 to 20 mm | Borda-Carnot | +10.6 % | +8.4 % |
| Sudden contraction, 20 to 10 mm | Idelchik, diagram 4-9 | +6.1 % | +3.1 % |

**The two bend measurements disagree by 42 %.** Ito used polished brass bends, Coffield acrylic elbows; Coffield leaves
out the bend's own friction, which is added here before comparing. The result states an error that covers both, because
nothing here shows which one fits your bend. A third mesh, 28 cells across, gave 0.256 but had not settled, so it is
an average and no proof that the mesh is fine enough.

**Where the loss of a laminar bend arises.** Mostly in the pipe after it. The loss comes within 1 % of its final value
10 diameters after the bend at Re 100, 36 at Re 472 and 70 at Re 1000. The solver used to add 5 diameters whatever the
flow. For a radius of 1.45 diameters that missed 5 % of the loss at Re 100, 41 % at Re 472 and 61 % at Re 1000. It now adds pipe in step with the Reynolds number. `dp_pa` counts the whole
loss; `dp_run_ends_pa` is the drop between the ends of the run as drawn.

**Limits.**

- **OpenFOAM was compared at Re 10⁵ only**, on the shapes above. Any other Reynolds number, bend radius or area ratio
  reads "Unchecked" and has no error figure. Orifices, valves and tees are refused when the flow is turbulent.
- **Laminar bends are "Unchecked".** No measurement of a whole bend was found. Two solvers agree on one bend at one
  Reynolds number, and Ito's measurements cover only the friction inside the curve.
- **Laminar bends in bores that are not round can read about 10 % too low**, the unsafe side. The result says so.
  The method used there read 5 to 9 % low on round pipe at Re 472 and 1000, and 1 % low on a square bore at Re 200.
- **Laminar flow above Re 1000 after a bend may not settle.** One bend at Re 2000 had not after 3000 steps. A solve that
  has not settled gives no pressure drop, from either solver.
- **The 1-D elbow loss is high in laminar flow.** Hooper's formula gives K 1.99 for the bend at Re 472, about 1.4 times
  what both solvers find. That is the safe side for a pressure drop.

References: Ito 1959, as printed in Ciofalo, Di Liberto and Di Piazza (2012); Ito 1960, as printed in Crawford,
Cunningham and Spence (2007); Coffield et al. (1995), OSTI 78568; Idelchik, as printed in the Modelica Standard
Library. The formulas and their ranges are in
[`verify_pipe_flow.py`](../../benchmarks/pipe_flow/verify_pipe_flow.py), which repeats both tables (section 8).

### Steel and wood frames, and the member code checks

**What the check assumes.** The frame is elastic and drawn with its real supports, joints and releases. All loads,
including self weight, are in the load cases. Steel is A36 or A992, wood is No. 2 Douglas fir-larch,
spruce-pine-fir or cedar, dry and at normal temperature. Connections are strong enough.

**How it works.** Forces come from a frame solution that includes sway and the loss of stiffness under compression
(direct analysis method, AISC 360-16 chapter C). Strengths follow AISC 360-16 chapters E to H for steel and the
2018 NDS for wood. The dead, live, snow and wind combinations of ASCE 7-16 that the loads call for are all checked.

| Case | Reference | Difference |
|---|---|---|
| Beam bending, six cases with and without bracing, compact and slender flanges, W, HSS | AISC Design Examples F.1-1A, F.1-2A, F.1-3B, F.3, F.5, F.8B | 0.5 % |
| Column, W14x132, 30 ft | AISC E.1A, 893 kips | 0.5 % |
| Columns with slender walls | AISC E.2 and E.10 | 1 % |
| Shear, W and HSS | AISC G.1, G.4, G.6 | 0.5 % |
| Combined load, W14x99 | AISC H.1B | Strengths 0.5 %. Our ratio is higher, because bowing of the member is added |
| Wood column and beam stability factors | Aghayere and Vigil 5.6; Dlubal KB 1714 and 1587 | 1 % |
| Column that sways, with moment growth | AISC Commentary C2, case 2 | 3 % on moment, 5 % on deflection |
| Portal frame that sways | Enercalc example 4 | 3 % with second-order effects |
| 75 random 3-D frames, first order | A separate solver written for this check | 0.13 % |
| 24 random swaying frames, moments grown by up to 32 % | The same | 0.7 % |

The published values were read from pages and manuals that reproduce them; the AISC documents themselves were not
opened.

**Bracing decides most beam and column results, so it was attacked separately.** A joint shortens the unbraced
length only if the rest of the structure holds it, in the direction that matters, with the stiffness of AISC
Appendix 6. Three cases were worked out by hand before they were run: a 9 m beam with a loose piece hanging at
midspan, and two columns held at mid-height in one direction only. The first version of this rule passed all three
wrongly, at 0.85, 0.64 and 0.96; they now fail at 1.22, 1.07 and 1.11 (by hand 1.21, 1.04 and 1.06). In 60 random
beams and columns, adding loose members never lowered a ratio.

**Never a pass, reported as "not checked":** torsion of any size, bending of channels, solid bars and built-up
shapes, deep hollow sections that could twist, other steels and wood grades, wood columns that can sway.
**Never looked at:** connections, bolt holes, bearing, foundations, earthquakes, creep, fatigue, fire.

**Defects found, and fixed:**

| Where | What was wrong |
|---|---|
| Member check | Only yield was compared. Column buckling, sideways buckling of beams, shear, sway and snow were left out, and the member still "passed" |
| Building-code check | Wood posts passed without a height, and fasteners by name alone |
| Wood | Cedar was 74 % too stiff. Timbers 5 in and thicker used the stronger values of thin lumber |
| Lumber sizes | 4x6 weak-axis inertia 29 % low; 6x8, 6x10 and 6x12 a quarter inch too shallow |
| Load cases | Misspelled keys were ignored without a word |
| Cost estimate | A 2.4 m wood post was priced as steel by volume, at $29,528 instead of about $47. Prices are still unverified |

### Site drainage, sewers and buried pipe

| Case | Compared with | Result |
|---|---|---|
| Storm tables, Types I, IA, II and III, every 6 minutes | Read from USDA's own WinTR-20 program. IA and II against the Washington State road manual, III against the Victoria, Texas, drainage manual | same to the three printed digits. No second printed table was found for Type I |
| Storm runoff peak, all four types, time of concentration 0.1 to 10 h, initial loss 0.1 to 0.3 of the rain | TR-55 graphical method (Table F-1) | **8 % low to 15 % high** |
| The same, initial loss 0.35 to 0.5 of the rain | same | 7 % low to 40 % high; the worst is Type I at 0.4 |
| TR-55 example 4-1 | 345 cfs | 333 cfs, 4 % low |
| Critical buckling pressure of a buried iron pipe | DIPRA worked example (2022) | within 0.2 % |
| Buckling limit and total outside pressure, separate case | Hand calculation | same to four digits |
| Water networks over time, 30 random loops, 180 hours | The pipe law on every pipe and the flow balance at every node, worked separately | head loss within 0.002 % and flows balance to 1e-13 m³/s |
| Water networks over time, 396 cases with changing demand | Each hour solved again from scratch | all converge, same heads; 134 did not converge before |
| Pipe on 1 to 7 uneven spans | Separate beam solution | reactions and largest moment agree to 7 digits. Two equal spans had been given 25 % too little moment |
| Runoff from a site 80 % paved, unpaved CN 61, 120 mm rain | TR-55 Figure 2-3 by hand | 93.3 mm, the same. An imported SWMM model gave 30.7 mm before, because paving was ignored |
| Buried pipe wall thrust, wall area and ductile iron stress | NEH 636 chapter 52, examples 1 and 4 | the printed values; iron within 0.1 %. The strain formulas have no worked example and were checked by hand only |
| Earthwork volume between surfaces | Random sampling | inside the sampling error |
| Thrust on a bend | DIPRA method, over the outside diameter | same to four digits; it was up to 24 % low before, because the bore was used |

The storm band is a measured spread between two approximate methods, not an error against measured floods. The
graphical method is itself a curve fitted to computed hydrographs. In percent, for rain steps of 6 minutes or less:

| Initial loss, share of the rain | Time of concentration under 0.2 h | 0.2 to 1 h | 1 to 10 h |
|---|---|---|---|
| Under 0.1 (TR-55 uses its 0.1 curve) | 24 low to 8 high | 16 low to 14 high | 16 low to 11 high |
| 0.1 to 0.3 | 8 low to 12 high | 4 low to 15 high | 8 low to 7 high |
| Over 0.3, to 0.5 | 7 low to 40 high | 5 low to 25 high | 6 low to 35 high |

Each result states its own band. Longer rain steps flatten the peak: up to a quarter of the time of concentration
they are allowed, with up to 21 % low; beyond that the run is refused. Outside the ranges above there is nothing
to compare with, and the result says so.

Until this check, several results could look safe when they were not: buckling counted only pressure the user
typed in, a surcharged or flooded sewer raised no failure, sewers of 48 in and more were held to 2 ft/s
instead of the 3 ft/s of the Ten States Standards, an unconverged water network could pass, and the
thrusts above were too low. Storm peaks were up to 47 % low because the storm tables had one value per half hour. Results saved by an older version must be run again before they can
be used as evidence or passed to a stress study.

### Bolts, gears, bearings, shafts and springs

These are hand formulas from machine design textbooks, not a mesh. They size a part. They do not replace
a study of an unusual shape, or the full gear standards (AGMA 2101, ISO 6336).

**What they assume**, in plain words.

| # | Assumption | It fails when |
|---|---|---|
| D1 | Parts under a bolted joint are stiff, and the bolts share a tilt in proportion to their distance | Thin flanges bend and pry on the bolts |
| D2 | A bolt's clamp force follows from its torque, within the spread of the tightening method | Friction in the thread is unknown. The spread is then larger than any other error here |
| D3 | Gears have standard 20° full-depth straight teeth and are well aligned | Helical or profile-shifted teeth, bent shafts, shock loads |
| D4 | Tooth fatigue uses average strength, half of all teeth last longer and half fail sooner, with each tooth bent one way | Idler and reversing gears stand about 1.7 times less |
| D5 | Bearing life is the life 90 % of bearings reach, clean and well lubricated | Dirt, poor lubrication, misalignment |

| Quantity | Reference | Error |
|---|---|---|
| Gear bending and contact stress and safety, AGMA method | Shigley, example 14-4 | 0.1 % |
| Gear tooth bending stress | Shigley, example 14-1 | 0.2 % |
| Gear tooth fatigue strength | Shigley, example 14-2 | 1.1 % |
| The same, for a 20 and 60 tooth pair | Worked separately | 0.2 % |
| Smallest pinion that does not cut into its gear | Geometry of the tooth tips, 311 pairs | no difference |
| Contact ratio | Stepping along the line of contact, 7 pairs | 0.01 % |
| Shaft fatigue and yield | Shigley, example 7-1 | 0.2 % |
| Power screw torque | Shigley, example 8-1 | 0.05 % |
| Ball bearing equivalent load and life | JTEKT examples | load 1.0 %, life 2.7 % |
| Most loaded bolt of an off-centre group | Statics, every direction | below 0.01 % |
| Fillet weld stress, four shapes | The weld summed in short pieces | 0.02 % |
| Press fit pressure, hollow shaft | Thick-cylinder equations, solved separately | below 0.01 % |

Found and fixed. Each could make a part look safer than it is:

| Where | What was wrong |
|---|---|
| Bolted joint with a tilting load | The extra opening of the joint at the outer bolts was not counted. Four M10 bolts under 24 kN and 600 N·m showed a safety of 1.54 against opening; it is 1.18 |
| Gear pair | Tooth stress was compared with yield strength only. Surface wear and tooth fatigue are now checked: a pair that showed 5.4 has 3.2 for tooth fatigue and 0.94 for wear |
| Gear pair | Teeth that cut into each other passed. A 14 and 60 tooth pair is now "Not safe" |
| Fatigue in push and pull | Treated as bending, which is 6 % too strong for a 20 mm section |

**Not checked:** scuffing, the oil film, helical and profile-shifted gears, uneven contact across the
tooth, and overload. The gear results say so. Some textbook tables were typed from memory and not compared with
the printed page; the interference table and the gear notch factor are two of them.

### Glued joints

Parts declared as bonded keep their own meshes, and the two meshes rarely fit together at the joint. The faces are
cut against each other, and each shared piece is held together by a stiffness of `30 E/h` per unit of area, in every
direction. `h` is the element size and `E` the modulus of the softer part.

*Why an even pull stays even.* On one flat piece the movement of either side is a polynomial of degree 2, and the
points in the piece add up products of two of them exactly. An even pull `t` therefore puts exactly the forces on both
faces that `t` itself would. The state "both parts stretch evenly, the joint opens by `t h / 30E`" then balances
at every node, and by P3 it is the answer.

*Why the joint does not resist a turn.* Across a gap `g` a turn of the whole joint moves one face past the other. The
glue takes that part off, using the slope of each face: `u₂ − u₁ + ½ g (∇(u₁·n) + ∇(u₂·n))`. Under a shift this
is zero, and under a turn `ω` it is `g ω×n − g ω×n = 0`. So force and moment both cross the joint.

Steel, tet10, measured on 10 mm blocks and on a ring of 10 to 20 mm radius glued together at 15 mm:

| Case | Exact answer | Largest error at the joint before | Now |
|---|---|---|---|
| Even pull, 6 pairs of meshes | 100 MPa everywhere | 17 to 53 MPa | below 0.01 MPa |
| Bending | 100 MPa at the edge | 12 to 32 MPa | 0.3 to 0.5 MPa |
| Bending across a gap of 0.3 mm | 100 MPa at the edge | 62 to 175 MPa, growing with finer meshes | 0.4 to 0.5 MPa |
| Pressure in the ring, 32 to 96 elements around | Lamé, 33 to 167 MPa | 3.6 to 9.5 MPa | 0.3 to 2.0 MPa |
| The same with a gap of 0.1 mm | Lamé for the ring without the gap | 13 and 28 MPa | 2.0 and 1.7 MPa |

A joint gives by a thirtieth of what one element stretches: 0.6 % on two blocks with three elements each.

This costs time, because every node at the joint is tied to all nodes of the faces opposite it. A plate and bushing with a pin
took 25 % longer, and two thin slabs glued over their whole face 50 to 60 % longer, with 37 % more memory.

Not covered: whether the glue itself holds. The result shows the stress in the parts, not in the glue line. At the
outer edge of a joint between unlike materials the stress has no finite value, as at a sharp corner. Parts that
only meet along a line are tied from node to node.

To run it again: `ctest -R fea_contact`, the cases that start with "glued".

### Bolts and welds in a contact study

Here the bolts and welds hold real meshed parts together. A bolt is a short beam between its head and nut: it
stretches, bends, shears and twists. It is tightened first and loaded second. Whether pull and bending together
stretch it for good follows from a round section that has yielded all through, which is exact for a metal that
does not harden. A weld ties the parts along its line. The cases are the `bolts:` and
`welds:` tests in `core/tests/test_fea_contact.cpp`: two steel rings with one M10 bolt at 20 kN, and a 6 mm rib
on a plate with a 3 mm fillet weld on each side.

| Quantity | Reference | Difference |
|---|---|---|
| Clamp force after tightening, same and different meshes | The preload | below 0.001 % |
| Bolt force minus the clamp that is left, under 8 kN | The pull | up to 0.2 % |
| Share of a pull the bolt takes, pulled right at its head and nut | Two springs side by side | below 0.1 % |
| Stiffness of the clamped parts | Shigley, equation 8-20, itself an approximation | 14 % stiffer |
| Friction needed under a twist, two meshes | Each other | 1.0 % |
| Highest pressure between two equal discs of 36 mm under one M5 bolt, three meshes | 32.8 MPa, from an independent solution of their cross-section (`benchmarks/machine_elements/bolted_discs.py`) | 0.5 to 2 % low |
| The same with discs of 5 mm instead of 12, where it falls faster beside the hole | 126.8 MPa | 0.8 % high |
| Force in each weld, rib pulled off with 8 kN, seven meshes | Half of the pull | 0.6 to 4.1 % high. The plate bends and pulls the welds sideways too, 1.5 % on the finest |
| Stress in the weld throat, same cases | Force over throat area | 1 to 8 % high |
| Force in the pulled weld, rib pushed sideways, 2, 4 and 6 elements across | The least that statics allows, 2512 N | 49, 22 and 26 % above it, on the safe side |
| Peak stress at a tightened M8 bolt, 4 and 2.5 mm mesh, and 4 mm quadratic | The pressure under its head, 167 MPa | 15 % and 7 % below, 10 % above |
| Butt weld through a bent 10 mm plate, two meshes, its line on the face or in the middle | `6 M / (w t²)`, 180 MPa | below 2 % |
| Butt weld half through that plate, bent open | `6 M / (w d²)`, 360 MPa | below 5 % |
| Bending stress beside the welds of an 8 mm rib, same three meshes | Force times height over section modulus, 48.5 MPa | 14 % and 5 % below, 3 % above |
| Bending in a bolt that alone holds a ring, pulled 0.1 mm beside its axis | Pull times distance, 3200 N mm and 51.4 MPa | below 0.05 % |
| Bending in the bolt under a slow sideways shaking | The contact study with the same steady push, 0.750 MPa | 0.1 % |
| Frequencies of the joint with a ton on its rim, along the bolt and across | `√(k/m)/2π`, `k` from the contact study under a small force | 0.01 % and 0.05 % |
| The same with faces glued all over | The same | 12 times too high along the bolt |

The bolt takes less when the pull is applied away from it. On the same rings, a pull near the outer edge gave
the bolt 2.5 % of the load, where the spring formula says 15 %. The formula is on the safe side there.

Use at least 4 elements across a part that is bent. The 8 mm rib with 8 mm linear elements read half of the hand
value. A weld on a part with only one linear element through it does not get a pass. A study with bolts is not checked
for tipping: check that by hand. The results say both.

**Not checked against anything independent:** several bolts sharing an off-centre load, prying, welds loaded
along their length, the peak stress at the ends of a weld, and the width of the zone that the heat of
welding softens. Its strength comes from EN 1999-1-1 for common aluminum alloys and is an estimate, marked as one,
for cold-worked and high-strength steels.

**Measured.** NASA pulled on a cap held by one bolt and measured the force in the bolt with strain gauges, at three
preloads. The solver comes within 1.6 % while the joint stays closed and reads up to 7 % low as it opens
([bolted cap](../../benchmarks/measured/README.md)). For welds no case was compared with another program or a physical test.

**Welds under a repeated load.** A fatigue study gives each weld a life of its own by the rules of the International
Institute of Welding (IIW-1823-07). Before, it gave a welded part the life of plain metal, which can be endless where the
weld lasts 200,000 cycles. The cases are the `welds:` tests named above and one in
`services/mcp/test_fea_contact_live.py`: an 8 mm aluminum rib with 5.5 mm welds, 450 N to and fro at its top.

| Quantity | Reference | Difference |
|---|---|---|
| Stress range at the edge of the weld, elements of 5, 4, 3 and 2.2 mm, separate parts and one solid | Bending by hand, 48.5 MPa | 2 to 4 % above |
| Stress range through the throat, same meshes | Each other, 25.0 to 26.0 MPa | 4 % |
| Life of the first weld to crack, same meshes | Each other | 196,000 to 220,000 cycles |
| The same with 8 mm elements, one through the plate | The finer meshes | throat 20 % low and the life twice as long. The result warns |
| 6 mm steel rib with 3 mm welds, pushed to and fro and pulled, two meshes | Bending and pull by hand, 112.5 and 33.3 MPa | 3 to 5 % above, and within 2 % |
| Butt weld through a pulled and a bent plate | 50 and 63 MPa by hand | below 0.3 % |
| Butt weld half through a plate, pulled 2.5 mm off its middle | Pull and bending by hand, 100 + 300 MPa | below 5 % |

The rules hold for steel and aluminum; other metals get no weld life. They describe welds that nearly all last longer, and
no case was compared with a fatigue test. A crack from the root of a weld on one side only is not checked, and for parts
drawn as one solid neither is a crack through the weld.

The results list what they leave out next to the verdict: side shear in the bolt itself, stripped
threads, repeated loads, loosening, and tearing at the edge of a hole; for welds the peak stress at the ends and
root, repeated loads (run a fatigue or a vibration study for those), flaws, and a one-sided fillet weld being bent open.

**Welds while a part shakes.** A modal or vibration study joins the parts along the welds only, and the vibration study
judges each weld at its worst moment: its strength, and whether it cracks in the end. A frequency found with faces glued
all over reads too high when the weld is on one side. The cases are the `welds:` tests named above and one in
`services/mcp/test_fea_contact_live.py`.

| Quantity | Reference | Difference |
|---|---|---|
| Frequency of a mass on a welded rib, up and down | `√(g/u)/2π`, `u` the movement under its own weight | below 3 % |
| Force in the welds, shaken far below the resonance | The same acceleration as a steady load | below 3 % |
| Stress in a butt weld bent by the shaking, as deep as the plate or half through | The same acceleration as a steady load | below 2 % |
| Stress through the weld, 2 kg on the 8 mm rib, 20 g sideways, from the CAD parts | A fatigue study of the same push | below 5 % |

The bead is not in the model. How much that matters was measured on a slice of a 6 mm rib that carries 300 g, against the
same slice with its beads drawn:

| Welds | Beads drawn | Welds as ties, elements of 3, 2, 1 and 0.5 mm |
|---|---|---|
| 3 mm, both sides | 341 Hz | 8, 5, 4 and 3 % high |
| 5 mm, both sides | 381 Hz | 2 to 3 % low |
| 3 mm, one side | 178 Hz | 29 and 2 % high, 11 and 18 % low |
| 5 mm, one side | 277 Hz | 8 to 14 % low |

**A weld on one side is a hinge, and its stiffness is uncertain.** The result names the modes that turn about one
(`weld_hinge`). On elements larger than the bead such a frequency can read more than twice too high: an 8 mm rib with one
3 mm weld gave 229 Hz on 6 mm elements and 107 Hz on 2.5 mm. With welds on both sides the same meshes agree within 2 %.

The bead of a weld is not in the mesh, and the stress right at its line grows as the mesh gets finer. The peak
stress and safety factor of the parts leave out the strip that the bead covers, one leg wide. The force on the
weld judges that strip. If the mesh still shows more than the yield strength there, the weld is not passed and the
result names the place.

### Measured metal parts

Published tests, solved again with the engine. The numbers, their sources and what makes them differ are in
[benchmarks/measured](../../benchmarks/measured/README.md), with a script for each and room for tests of your own.

| Test | Measured | Difference |
|---|---|---|
| 20 machined plates held at one end, flat and twisted by up to 60 degrees ([NASA RP-1150](https://ntrs.nasa.gov/citations/19860001112)) | 162 frequencies, two laboratories | Median +6.5 %. Long plates: torsion +3 to +7 % but for one mode, first bending +2 to +6 %. Short thick plates: first bending +14 to +17 % |
| 6 sheets with notches or fillets, pulled ([NACA TN 2566](https://ntrs.nasa.gov/citations/19930083288)) | Stress at the root, elastic | +5 to +6 % at notches; −5, −8 and +14 % at fillets |
| The same sheets, yielding at the root to about 2 % strain | Stress at the root, 31 loads | Within 2.5 % for 29, at most 5.2 % |
| 2 steel beams bolted together at both ends, hung free, built and meshed by Chudware ([SAND2018-11908C](https://www.osti.gov/servlets/purl/1573568)) | 8 frequencies, after fitting the modulus to each beam alone | 5 within 0.7 %. The 3 that work the joint: −4.2 to −4.8 % with `bolts`, +1.5 to +2.9 % with the faces joined all over |
| Square steel bar of 721 mm with a lap joint and 3 bolts in its middle, hung free ([Lacayo and others](https://orbi.uliege.be/bitstream/2268/333933/1/Lacayo2019.pdf)), and one in one piece ([SAND2017-0777J](https://www.osti.gov/servlets/purl/1429623)) | 3 bending frequencies with the joint, 6 frequencies in one piece | One piece: bending within 0.3 %, torsion −1.5 %. With `bolts`, nothing fitted: −2.0, −0.8 and −1.6 %. The bolts were not weighed, which alone leaves about 2 % open. Under a swinging force the far end moves 0.49 g/N just below the first resonance against about 0.4 measured, and 0.63 against about 0.7 just above. At the three resonances 5.7, 32 and 15 g/N against 5.65, 31 and 7.6, with the damping that the authors give. The third is twice too high; their own models read it far too high as well, for a reason they do not know |
| Aluminium plate of 305 × 203 × 1.6 mm in a frame, shaken at random up to 2000 Hz ([NASA CR-164079](https://ntrs.nasa.gov/citations/19810011936)) | Acceleration at its middle: 4 resonances, their strength, and 2 frequencies where it stands still | Rigid edges: frequencies +7 to +13 %. After fitting the stiffness to one still frequency: the other +0.1 %, resonances +0.2 to +5.9 %, all the shaking together −0.9 %, each resonance alone −26 to +31 % |

The frequencies come out high because the calculation holds the plates perfectly rigid and the steel fixture gave way.
The report's own calculations came out high in the same way, and ours are within 1 % of its best one in the median.
**So expect a part on a real clamp to swing slower than calculated**, most of all a short thick one. Model what it is
bolted to when that matters. Past yield the alloy's curve is nearly flat: 1 % in stress is about 10 % in strain there.

**A bolted joint was stiffer than calculated with `bolts` and softer than with bonded faces.** The bolts press flat faces
together in a ring only, and real faces, never quite flat, also touch outside it. A frequency study with bolts gives both
ends of the range.

### Result pictures

The coloured part in the app is a second place where a correct answer could be shown wrongly, so it has its
own check: the colour on the screen is read back and compared with the legend colour of the value the solver
gave there. This tests the drawing. It says nothing about whether the solver itself is right.

| What | Compared with | Result |
|---|---|---|
| Colour of the part, 16 pictures of static, contact, fatigue, modal, buckling, thermal, external flow and topology results and a heated circuit board; 36,265 points | Legend colour for the solver's own value | No checked point off; largest difference in one colour channel 0.013 of full scale |
| Streamlines and velocity slices of an external flow, 1,627 points | Legend colour for the solved speed | No checked point off; largest difference 0.005 of full scale |
| The same lines, all 5,303 points they are drawn through | The surface of the part | None inside the part |
| Slope of the streamlines, on a block in a stream | The solved flow, followed in 100 small steps from each point to the next | Within 3% of the length of a step |
| Pressure and speed along a pipe network, 728 points | Legend colour for the exact pressure (friction and the weight of the liquid) and speed | No checked point off; largest difference 0.009 of full scale |
| Pressure fall along a pipe solved by the pipe CFD | Exact laminar solution, 32 μU/D² | 0.2% off |
| Legends of 20 pictures: colours of the bar, title, unit and both ends | The legend's own scale and the solved range | All match |
| Legend titles in a small window (1000 x 640), light and dark, 38 pictures | Title text | None cut off |
| Largest amplitude of a vibration or buckling shape | 1, by definition | 1; it could be up to 1.74 before |

How to read them:

- **Safety factor:** dark red is below 1, with a hard edge at 1: yielding in a static study, limited life in a
  fatigue study. Everything above 5 has the same blue; read exact values in the panel.
- **Vibration and buckling shapes** have no unit. Only the shape and the frequency or load factor mean something.
- **Deformed shapes** are enlarged by the factor in the legend. The grey outline is the unloaded part.
- **Ragged edges** come from the mesh, not from the drawing. The study says how far the mesh is from the part.

Checked on the running app with `CHUDWARE_SHOT=simvisual`, on one bracket: static, fatigue, modal, buckling, steady
and transient thermal, external flow and topology results, and two blocks that touch it: one glued and one loose in
a static study, one loose and one welded in a contact study. Also on a circuit board with two hot components and on
a pipe network. The pointer rests on the part while its colours are read. At every sampled point clear of drawn
lines and signs the colour is the legend colour of the solved value (topology: density). Except for topology, whose
shape is meant to differ, the drawn outline is that of the CAD part and the surface lies within 0.05 mm of it on a
100 mm part. The largest gap is at the 12 mm holes, where element sides cut across the arc. The velocity slice
stands in the middle of the part, each joint is marked on the faces that touch and each weld on its seam, a loose
block presses on the plate with the load on it, the board is hottest on the component with the most power, and the
inlet and outlet of the pipe CFD stand on the ends of the pipe. A point counts as wrong when one colour channel is
more than 5 of 255 off.

As a test of the check itself, the app was built to draw colours for 95% of the value. The check then failed for
the external flow, both kinds of flow line, the parts that touch, the circuit board and the pipes. Where nearly all
of a part is at the low end of the scale, 5% less hardly changes a colour: of the contact study only the
displacement picture failed, not the stress picture.

Not checked: results of thermal CFD. It needs OpenFOAM, which was not installed on the test computer; only its
setup picture was looked at. Two pictures do not exist: the contact pressure between parts is given as numbers for
each pair of faces, and the pipe CFD gives its pressure as a curve along the pipe, while the pipe itself keeps the
colours of the network solve, as its legend says.

A static and a buckling study with solver warnings were saved, closed and opened again: both still show the warnings. For a
scale that colour-blind users can read, turn on **Color blind friendly scale** in the settings; the same checks pass with it.

### Stress from heat

| Case | Theory | Result |
|---|---|---|
| Free part, temperature that rises evenly from side to side | no stress | below 10⁻⁹ of `E α ΔT` |
| Bar held at both ends, 100 °C warmer | 240 MPa of pressure | 240.000 MPa |
| The same bar, 0 to 200 °C warmer from end to end | 240 MPa in the middle | within 2 %. Its flat walls add 40 % at the ends, where the free bar would bow |
| Long tube, hot inside: all three stresses along its wall | Timoshenko and Goodier, art. 151 | within 0.7 % of `E α ΔT` with 8 elements through the wall, order 1.8 |
| Strip of two metals, 100 °C warmer: movement of its end | 0.9838 mm (Timoshenko 1925) | 0.9824 mm |
| Bar that closes a gap of 0.03 mm and then presses | 6998 N | 6961 N. The contact springs give way by 0.0002 mm (P16) |

The stress of LE11 is that at the inner edge, which the mesh approaches from below.

A fixed face cannot widen when the part gets warm. In the model that gives a high stress at the rim of the face, and the real
mounting may give way. The result carries the warning `heat_at_fixed_face`: hold the part in the directions in which its mounting
truly holds it.

To run it again: `ctest -R "fea_verification|body_load"`, and `test_end_to_end_theory_live.py`.

## 5. What is not proven

- **The code itself.** Matching the theoretical order on the cases above makes a remaining error in
  those code paths unlikely. It does not exclude one. The proofs call the solver kernels directly.
  Meshing, face selection and unit conversion are checked end to end on the nine simple parts in
  section 4, not on parts as complex as yours.
- **The shape of the mesh.** The proofs hold for the mesh the solver is given. Since December 2026 the mesh
  starts from the corners and edges of the CAD part, so corners and straight edges are exact
  ([section 4](#the-shape-of-the-mesh)). A few parts can still fall back to the older
  grid mesh, which fills inward corners and steps edges. When the mesh differs from the part, the result
  carries the warning `mesh_shape`: do not use its numbers near the place that the warning names.
- **Your inputs** (A6) and whether A1 to A5 describe your part.
- **Peak stress at sharp corners, point loads and fixture edges** (A8). It has no finite value. Sharp
  inner corners are [marked in the result](#sharp-inner-corners), and at fixed faces the stress is
  [read from outside the clamp's own error](#the-stress-at-a-fixed-face).
- **Fatigue life.** The formulas are checked; the material curves they use have large scatter.
- **Real buckling loads**, which imperfections lower. `design_load_factor` estimates them from tests of others (P14).

How far each solver can be relied on today:

| Solver | Evidence | Use |
|---|---|---|
| Static, tet10 | P1 to P10, exact orders, published benchmarks, CalculiX | Design work, with a convergence study and a hand check |
| Static and contact, tet4 | Same proofs; converges slowly. On the default mesh stress reads 34 to 75 % too low (section 4) | Trying out a setup. No safety factor is given, and fatigue and buckling refuse it |
| Steady and transient heat | P11, P12, exact orders, NAFEMS T4, [sudden heating](#sudden-heating-and-cooling) | Design work within A9. Heed the warnings `heat_layer_thin` and `pulse_between_steps` for short pulses |
| Weight, steady acceleration and rotation | P19; spinning ring, bending shelf, column, [section 4](#weight-and-rotation) | Design work, like the static solve that carries them. Every density must be right: compare `body_load.mass_g` with the scales |
| Stress from heat | P20; NAFEMS LE11, hot tube, two metals, held bars, [section 4](#stress-from-heat) | Design work, like the static solve that carries it. Give `E`, `α` and the yield strength of the hot metal: they do not change with the temperature here, and creep is not in it. After a heat-up over time, check more than one moment |
| Modal | P13, exact orders, thick plate on [sliding edges](#supports-that-slide), [soft feet](#supports-that-give-way), CalculiX, [measured plates and bolted beams](#measured-metal-parts) | Design work. A coarse mesh reads high, and `mesh_error_percent` says by how much. No mode is missing while `all_modes_counted` is true. For launch loads set `mass_percent` to 90: it solves the modes that move 90 % of the mass |
| Modal, with a load on the part | P13; loaded beam, tube under pressure and mass on a column, [section 4](#vibration-under-a-load) | Design work for loads well below buckling. Heat counts, the stress of tightened bolts does not |
| Modal and vibration, welded parts | P13; [section 4](#bolts-and-welds-in-a-contact-study) | Design work with welds on both sides. With a weld on one side, only with its bead drawn as part of the solid. No comparison with a test yet |
| Modal and vibration, bolted parts | P13; joint as stiff as in the contact study, [section 4](#bolts-and-welds-in-a-contact-study) | Design work while the joint neither slips nor opens. A vibration study checks that against mass times acceleration, within 1 % (sine) and 2 % (random). Glued faces instead read too high. Compared with [measured bolted beams](#measured-metal-parts) |
| Modal, of a turning part | P13; whirling shaft, blade after Southwell and a mass off its arm, [section 4](#vibration-of-a-turning-part) | Design work for parts that turn below their first critical speed, on supports that turn with them. Damping and oil films are not in it |
| Vibration response | P13, shaken-beam closed form for acceleration and stress, the same for a force on a held and on a free beam, and a [measured bolted bar](#measured-metal-parts) | Design work. A joint adds damping: in the first mode of the bolted bar 0.3 % in place of 0.2 %, which lowers that resonance by a third. In its third mode the calculation is twice too high even so. Include enough modes, and use measured damping: stress at a resonance is as wrong as the damping. Give the study the weight, the other steady loads and the bolts |
| Fatigue | Mean-stress rules, contact at both ends of the cycle and between them, and first-load yielding checked by hand | Screening. The cycle has two ends, so loads that peak at different times need a study each |
| Linear buckling | P14; columns, tubes under outside pressure and tipping beams, [section 4](#buckling), bars that [heat](#heat-that-presses-on-a-held-part) presses | Judge the part by `design_load_factor`, which counts yielding and the dents of thin curved walls. It is an estimate for design |
| Yielding | P15; exact bar, shear, hollow sphere and collapse loads, [section 4](#yielding), [measured notches](#measured-metal-parts) | Design work for one steady load up to a few percent of plastic strain, and the load at which a part collapses. [Buckling](#buckling) is estimated beside it, not followed. It is found on finer elements where the metal flows, and the result says how much too high it can still be. The yield curve is one straight line, movements are taken as small, and loading back and forth is not modelled. With contact, compare more load steps |
| Glued parts | Even pull exact on unlike meshes, bending and a ring against Lamé, [section 4](#glued-joints) | Design work for the parts. The strength of the glue itself is not judged |
| Contact without friction | P16, force balance, Hertz | Load paths. Peak pressure with tet10 was 4 % low with elements of half the contact radius, and the highest stress below it 5 to 7 % high. Heed the warning `contact_pressure_coarse` |
| Contact with friction | P16: each answer is checked, but not proven to be the only one. Exact blocks, partial slip and belts, section 4. No comparison with another program yet | Whether parts hold and how far they are from sliding, for a load put on once. Give the lowest coefficient you expect. The small extra movement from slip at the rim of a contact was within 8 % of the exact value |
| Flow inside pipes and ducts (3-D) | Exact laminar flow, correlations, two bend measurements that disagree by 42 %, [section 4](#flow-inside-pipes-and-ducts) | Straight pipe and duct: design work. Bends and area changes: only with the error the result states. "Unchecked" means that no comparable case was measured: use published loss data |
| Built-in wind tunnel (LBM) | Correlations, exact flows and a body-fitted reference, [Airflow](#airflow) | Drag at Reynolds numbers from 0.5 to 1000 on the width of the part, within the stated 15 %. Slower and faster flow is refused. Lift has no label: up to 14 % off on three shapes |
| OpenFOAM external airflow | Four shapes against references, [Airflow](#airflow) | Drag only where the result states an error, and with that error. "Unchecked" means that no comparable case was measured. Confirm a decision with a test |
| Circuits (SPICE) | ngspice, section 4 | Design work for the models in the [circuit contract](../../contracts/ecad/sim.md). The time step is yours and is not adapted: halve it and compare. A warning lists model parameters that were ignored |
| Waveguide modes | Analytic cutoffs | Rectangular guides, design work. Round guides need 160 cells or more |
| Trace impedance, board check (2D field solver) | Exact theory, other vendors' tools | Design work within E1 to E4. The laminate's real permittivity is the main error: ask the fab, and order a test coupon if it matters |
| Trace impedance formulas | Field solver | First sizing. Use the board check for the final width, and always for off-centre stripline |
| Trace loss and crosstalk | Current solved inside the metal; exact modes | Design work below E2's limit. Roughness uses Hammerstad's factor, which is not checked here and is too low above about 5 GHz on rough foil |
| Power network, DC | Exact resistances and corner | Design work. Add 0.39 % per degree above 20 °C. AC impedance and decoupling are **not modelled** |
| Waveguide driven and pulse | Exact, with energy and causality checks | An ideal straight guide only (E6) |
| Patch, monopole and inverted-F sizes | Separate wave simulation, section 4 | A starting size, never a final design. Simulate it, leave copper to trim and room for a matching network, and measure |
| Antenna arrays | Definition of the array factor | Beam direction. Coupling between elements is ignored |
| openEMS (full-wave S-parameters and antenna S11) | Exact guides, moment method, three measured patches, section 4 | Straight guides, irises and board antennas like those tested. Repeat an unusual shape with a finer `refine`. Set up by the Windows installer only; on Linux it must be built. Radiated emissions, vias, connectors and enclosures are not covered |
| Hydraulic circuits | Closed forms, a separate integrator, a water-hammer solution, section 4 | Design work for pressures, motion and valve-closure spikes within H1 to H5. Give relief valves a `response_ms`, and judge hoses on `peak_with_surge_bar` |
| Hydraulic sizing | NIST gas data, Euler, EU and maker tables | Choosing the next standard size up. Pass the real pin-to-pin length and gas temperature range |
| Culverts and runoff | Published worked examples; storm peaks against the TR-55 graphical method, section 4 | Design work where it does not refuse; allow 10 % on headwater, and the band stated in the result on an SCS storm peak. Give your own rainfall at steps of a quarter of the time of concentration or less |
| Buried pipe, sewers and fitting thrust | Published worked examples and hand calculation, section 4 | Design work with your own soil values. Cover is checked along the whole reach. Joints, bending along the pipe and pressure rating are not checked, and a row marked "not checked" is not a pass |
| Piping networks | Separate loop solver, NIST, published examples, measured friction, section 4 | Design work within N1 to N5. Allow 20 % on friction in steel pipe and more on fittings, or enter measured K values |
| Pipe strength and pressure vessels | Published ASME examples, section 4 | Preliminary sizing. Read the list of what is not checked. A vessel needs a qualified engineer and, where the law asks, an inspector |
| Duct sizing | Darcy friction, ISO 2533, section 4 | Design work |
| Steel and wood frames, forces | Two separate solvers, AISC and Enercalc cases, section 4 | Design work for elastic frames. Turn on `second_order` when anything can sway |
| Steel and wood member checks | Published AISC and NDS examples, section 4 | Preliminary sizing of common steel and No. 2 lumber. Read `missing_checks` and the bracing lengths in the result. An engineer must check connections and sign |
| Composite layup | Separate derivation | Stiffness, ply stress and first-ply failure, design work with your own material data. The built-in cards are illustrative. Give the cure and service temperature: cure stress alone can crack a laminate. Delamination, holes, joints, buckling, impact and fatigue are listed as not checked |
| 3-D composites | Laminate beam theory and exact plates, section 4; delamination by exact cases in its own tests | Design work with a finer mesh as a check. It refuses a mesh whose estimated stress error is over 15 %, but that estimate covers the whole part, so refine at local peaks yourself and do not judge strength at a clamp. Parts longer than about 200 thicknesses may be refused |
| "Carbon fiber" with no layup given | Not possible | Refused by FEA: strength is about 1800 MPa along the fibers and 40 MPa across them. The quasi-isotropic entry is for in-plane loads; in bending the plate can be 2.4 times softer |
| Topology optimisation | Only its own tests: gradients against finite differences, closed-form optima | Finding shapes. Re-analyse the final part with tet10 |

## 6. Using the solvers for real work

1. Use **tet10** (`mesh_order=2`), the default of every study. A static or contact study on tet4
   gives no safety factor, because its stress reads far too low. Up to version 0.4.0 contact studies
   started by the Copilot used tet4 unless told otherwise: run those again. For `ν ≥ 0.45`, tet10 is
   required.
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
| [ASME VVUQ standards](https://www.asme.org/codes-standards/vvuq-standards) | V&V 10 (solid mechanics), V&V 20 (fluids and heat), V&V 40 (medical devices): a process, no software certificate | Buy V&V 10 and check [our first map](NASA_STD_7009B.md#asme-vv-10) and a validation plan against it |
| ISO 9001, with NAFEMS QSS 001 for simulation | An accredited registrar certifies the *organisation's* quality system | Controlled procedures, records, training, audits |
| Licensed engineer (PE, CEng or local equivalent) | The person takes legal responsibility for a specific design | Your calculation package. Required by law for many structures |
| Aviation | Secondary sources say the authority approves data for a specific project and the applicant carries the validation burden. **Confirm with your authority**; the FAA page could not be read for this document | Agree the method before testing; correlate with tests |
| [NASA-STD-7009B](https://standards.nasa.gov/standard/nasa/nasa-std-7009) | Credibility of models; acceptance is set by each programme | A credibility assessment per use; [where we stand, requirement by requirement](NASA_STD_7009B.md) |
| [US NRC RG 1.231](https://www.govinfo.gov/content/pkg/FR-2016-12-29/html/2016-31603.htm) | Accepting commercial design and analysis programs for nuclear safety work | A dedication process by the user, under a nuclear quality programme |

Recommended order:

1. **Done here:** code verification for structures, heat, vibration, circuits and board electromagnetics.
2. **Next, and most valuable:** measure something of your own. [Published tests](#measured-metal-parts) cover simple
   pieces only. One strain-gauged bracket and one heated plate,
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
python -m pytest services/mcp/test_end_to_end_theory_live.py   # CAD part to reported number
python -m pytest services/sim/test_independent_references.py   # the CalculiX part needs ccx
python -m tools.foam_validation                                # needs OpenFOAM
core/build-occt-linux/bin/test_wind_tunnel                     # built-in wind tunnel, exact flows
core/build-occt-linux/bin/tunnel_study                         # its drag table; add holdout or fast; hours on a CPU
python -m benchmarks.openfoam.axisymmetric                     # body-fitted references for it; needs OpenFOAM
python -m pytest services/sim/test_foam_runner.py              # OpenFOAM against the exact channel flow
python -m pytest services/ecad/test_impedance.py services/ecad/test_board_em.py services/ecad/test_pdn.py
python -m pytest services/ecad/test_antenna.py services/sim/em
core/build-occt-linux/bin/test_structural                      # frames and member checks
python benchmarks/hydraulics/verify_hydraulics.py              # seconds; needs CHUDWARE_LIBCHUDWARE
python benchmarks/piping/network_verification.py               # a minute; needs the rpc_cli target
python benchmarks/pipe_flow/verify_pipe_flow.py                # an hour or more; needs CHUDWARE_LIBCHUDWARE
python benchmarks/pipe_flow/verify_pipe_flow.py openfoam       # several hours; needs OpenFOAM
python benchmarks/composites/verify_composites.py              # a minute; needs CHUDWARE_LIBCHUDWARE
python benchmarks/machine_elements/references.py               # seconds; needs CHUDWARE_LIBCHUDWARE
python benchmarks/electromagnetics/copper_loss.py              # seconds
python benchmarks/electromagnetics/antennas.py                 # up to an hour; needs a C++ compiler
python benchmarks/civil/verify_civil.py                        # ten seconds
python -m pytest -q services/civil services/mcp/test_civil_*.py
python benchmarks/electromagnetics/openems_checks.py           # needs openEMS; set CHUDWARE_OPENEMS to its folder
python benchmarks/electromagnetics/openems_designs.py          # the same
python benchmarks/electromagnetics/openems_install_check.py    # Windows: installs it first, then compares with Linux
```

The first program prints every order in section 4. The first four are part of the `mesh_fea` test suite.
A failure here means a solver no longer matches its mathematics. Do not loosen the threshold: find
the cause.
