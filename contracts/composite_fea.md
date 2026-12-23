# 3D composite FEA v1

Use `run_fea_composite` for a quasi-static solid analysis in mm, N and MPa.
`cad_guide('composite_fea')` shows the tool syntax. For section resultants and
rectangular panel planning see [composite_layup](composite.md).

## A two-ply tube on a CAD tool

Create a cylinder centered at the origin, radius 10 mm, height 20 mm along Z.
Use `query_geometry` to find the curved barrel face. Replace `BARREL_SID` with
that face SID in this MCP request. The active document supplies the geometry.
The barrel is a mold surface. The solver builds the two plies outside it and
excludes the mold. The interface numbers below are synthetic test data.

```json
{
  "skin_faces": ["BARREL_SID"],
  "reference": [0,0,1],
  "plies": [
    {"material":"ud_carbon_epoxy_55","angle_deg":0,"thickness_mm":0.5},
    {"material":"ud_eglass_epoxy_55","angle_deg":90,"thickness_mm":0.5}
  ],
  "interfaces": [
    {"plies":[1,2],"source":"synthetic test","K_n_mm3":10000,
     "normal_mpa":20,"shear_mpa":30,"GI_n_mm":0.2,"GII_n_mm":0.5,"eta":1.5}
  ],
  "constraints": [
    {"box_mm":[[-12,-12,-10.01],[12,12,-9.99]],"displacement_mm":[0,0,0]}
  ],
  "loads": [
    {"box_mm":[[-12,-12,9.99],[12,12,10.01]],"force_n":[0,0,100]}
  ],
  "load_factors":[0.25,0.5,0.75,1]
}
```

Check for approximately 2.38 g and a support reaction of −100 N along Z at the last
step. Inspect the axial carbon fibers and circumferential glass fibers with
`vtu_path`. Repeat with `refinements=1`, then increase `layers_per_ply` and halve
the load increments. Compare displacements, reactions, local stresses and damage
onset. Force balance alone does not establish mesh convergence.

## Geometry and axes

Choose exactly one geometry input. The first two take an optional `doc_id`.

- `skin_faces` selects distinct, consistently oriented faces of one body. Vertices
  are welded at seven decimal places in mm. `refinements` (0–5, default 0) splits
  every triangle into four per pass on the existing faceted surface. Each ply
  grows by `thickness_mm` along angle-weighted node normals. `inward=true` reverses
  growth and the material normal. `layers_per_ply` (1–16, default 1) subdivides the
  thickness without introducing extra cohesive interfaces.
- `mesh_size_mm` exports the current document to temporary STEP and meshes the
  whole solid as one homogeneous orthotropic region. Specify one ply with a fixed
  global `normal`. This route requires the native volume mesher.
- `mesh` supplies a conforming volume directly with `points_mm` (xyz triples),
  `tets` (four zero-based node indices per cell), and one-based `ply_ids` per tet.
  Supply a fixed `normal` per ply. Touching regions must share original facet
  indices. Alternatively provide `points_mm`, zero-based `triangles` and optional
  sweep settings inside `mesh` for an explicit tool surface.

Native RPC `sim_run_composite` receives `{"study":{...}}` with the explicit `mesh`
and solver inputs. The MCP adapter handles CAD conversion and file export, and runs
the RPC as a durable simulation job in its own process. A solve that outlasts the
reply budget returns a `job_id` for `get_job`, and `sim_cancel` terminates it. Use
one face-connected mesh up to 100,000 tet4 cells, subject to the memory budget.
Inspect offsets for global self-intersection. Local fold and connectivity checks
cannot detect every overlap. Use a conforming volume for sharp corners, ply
drops or regions that cannot be swept.

Give 1–128 `plies` in tool-to-bag order with `material` and `angle_deg`. For swept
plies the local 3-axis follows the averaged growth direction of each triangle.
Project the global `reference` into the local tangent plane and rotate by the ply
angle about axis 3 to get fiber axis 1. Axis 2 is 3 cross 1. Parallel references
are rejected. This convention does not predict fiber drape.

## Material and damage inputs

The three [registry cards](composite.md) use [NTNU Table 1](https://nilspv.folk.ntnu.no/TMM4175_LEGACY/material-properties.html)
comparison estimates. Match reinforcement, fiber fraction, resin, cure and
environment to characterized data in `custom_cards`. Use the same card format
as the section solver, adding `E3_mpa`, `G13_mpa`, `G23_mpa`, `nu13`, `nu23`,
`Zt_mpa`, `Zc_mpa`, `S13_mpa`, `S23_mpa`, and `alpha3_ppm_k` for thermal loading.
The reciprocal 3D compliance must be positive definite. All strengths are
positive magnitudes. There are no default fracture or interface properties.

- For progressive damage add `damage_source` and nine positive `fracture_n_mm`
  energies to **each ply that should soften**, ordered Xt, Xc, Yt, Yc, Zt, Zc,
  S12, S23, S13. Omitted energies leave the ply elastic even above its strength.
  For each local component, the absolute undamaged effective stress divided by
  the sign-specific strength gives the onset ratio r. The normal tension and
  compression branches share irreversible damage. The end ratio is
  `rf = 2 G E / (length × strength²)` with the corresponding axial or shear modulus.
  Length is projected tet span for normal stress and cube root of volume for shear.
  Refine if rf ≤ 1. This is a directional maximum-stress model using
  [energy regularization](https://docs.software.vt.edu/abaqusv2026/English/SIMACAEMATRefMap/simamat-c-damageevolfibercomposite.htm).
- Supply one `interfaces` entry per touching pair with ascending one-based `plies`,
  `source` and the six positive parameters shown above. Separate nodes across
  those faces allow opening and shear slip. At each of three quadrature points
  per triangle, onset uses the Euclidean norm of positive normal and shear trial
  tractions divided by their respective strengths. The common penalty K is in
  N/mm³. For positive opening g and slip magnitude s, the mixed energy is
  `GI + (GII − GI) × (s² / (g² + s²))^eta` in N/mm. The end ratio is
  `2 G / (K × onset_separation²)`. Compression retains the full normal penalty.
  This uses a bilinear [mixed-mode cohesive law](https://ntrs.nasa.gov/citations/20020053651)
  with the current separation mix and no friction.
- Both laws retain the largest converged damage, with `d = rf (r − 1) / (r (rf − 1))`
  between onset and full failure. Solid stiffness is scaled on both sides by
  diagonal square roots of retained stiffness. A numerical floor of 1e−8 remains.
  A failed mode carrying over 1e−4 of strength through that floor triggers
  `loss_of_capacity`. Use displacement control through post-peak softening.

## Boundary conditions and results

`constraints` select nodes by inclusive global `box_mm` bounds. Each
`displacement_mm` has three components, with null for a free direction. Avoid
overlapping prescribed components and restrain all rigid modes. Optional `loads`
select complete exterior triangles by the same boxes. Give total `force_n`
distributed by area or `pressure_mpa` positive inward. Optional `ply` limits either
selection to one ply. `load_factors` (1–200 numbers, default [1]) scale prescribed
displacements, loads and uniform `delta_t_c` together, including unloading.

Each increment reassembles and solves the 3D equilibrium equations until the
maximum damage change is at most 1e−9 and the normalized free residual is at most
1e−7. The iteration limit is 100. Check `ok` before using results. Nonconvergence
and loss of capacity include the failed factor and earlier converged history.
Native callers pass `job_id` for cancellation through the `sim_cancel` RPC.

Success returns `schema=aicad.composite_fea/1`, mesh counts, mass, material sources,
solver provenance, reactions per constraint in N, peaks and increment history.
`separated_area_mm2` sums quadrature weights at full interface failure.
`detail=true` adds final nodal displacements and reactions, tet fields and any
interface samples. Stresses (MPa) and damage use local order 11, 22, 33, 12, 23, 13.
Displacements, tractions and positions use global axes. `vtu_path` exports tet
cells with positive ply IDs and vertex cells at interface samples with ply 0.
The samples move by mean trace displacement. Inapplicable cell fields are NaN.

This small-strain, constant-strain tet4 model can be overly stiff in bending.
It excludes buckling, large sliding, general contact, fatigue and cracks outside
declared interfaces except for smeared ply damage. Check increment and mesh
sensitivity, material calibration and physical coupon or part tests before
relying on strength or failure predictions.

## Amendment 2026-12-22: ten-node elements, mesh check and failure block

- Every tetrahedron is raised to ten nodes with straight sides. Constant-strain elements made thin plates up to
  170 times too stiff. `mesh_quality.tet4` still counts tetrahedra, `nodes` includes mid-side nodes and
  `elements[].nodes` lists ten indices (corners, then edges 01, 12, 20, 03, 13, 23). Each tetrahedron keeps its damage
  at four points; `elements[]` reports the mean stress and the largest damage. Each interface triangle has six
  integration points.
- `mesh_error_pct` is a Zienkiewicz-Zhu estimate of the stress error in the energy norm, taken on the first loaded
  step. Above 15, or when the longest edge exceeds 0.35 of the model diagonal and the estimate exceeds 1, the reply is
  `ok=false`, `code=mesh_not_converged` with no stress, deflection or safety factor. It is a whole-model figure:
  local peaks still need a refinement study.
- `max_effective_ratio` and `ply_peaks` now include the corners of each tetrahedron, which lie on the bottom and top of
  each ply. `ply_peaks` adds `tsai_wu_index`, `fiber` and `normal`.
- `failure` describes the most demanding load step: `load_factor`, `safety_factor`, `governing` and `criteria`
  (`max_stress`, `tsai_wu`, `interlaminar_onset` and, with interfaces, `interface_onset`). The factor scales every input
  of that step, temperature included. `limit_reached`, `verdict`, `not_checked` and `warnings` follow
  [composite_layup](composite.md). A warning names an interface whose penalty stiffness is below 50 E3/t.
- With `inward=true`, or a tool surface wound the other way, the ply normal reverses and so does the sense of
  `angle_deg` seen from a fixed side. Check `ply_peaks[].fiber`.
- `stress_free_c` with `service_c` (both or neither, not with `delta_t_c`) describe a cured laminate. The solve adds a
  first history step, `stage=cooling`, with the temperature change alone. Every load step then keeps the whole
  temperature change, and `safety_factor` scales loads and prescribed displacements only. `cure` repeats the
  temperatures and gives `load_index`, the first-ply index of cooling alone. `delta_t_c` keeps its v1 meaning and scales
  with `load_factors`; a warning says so.
- `solution_error` in each step replaces the free residual as the accuracy test and must stay below 1e-3. It is the
  relative error of the solved stresses in the energy norm, measured by iterative refinement with residuals in twice
  the working precision. `relative_residual` is now the force imbalance over the applied force, without a 1 N floor:
  the old test depended on the size of the load and refused correct answers for length/thickness of 200. The top-level
  `solution_error` is the largest of the run, and `warnings` states it above 1e-4.
- `mesh_not_converged` adds `raise`: `refinements`, `layers_per_ply` or `mesh_size_mm`.
- `failure.governing` adds `local_spread_pct`, how far the governing element stands from the average with its neighbours,
  and `at_support`. `warnings` reports either when it matters.
- The worked tube example above now needs `refinements=2`: the bare tessellation is refused. Its K = 10000 N/mm3 is
  synthetic and soft enough to raise that warning.
