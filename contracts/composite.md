# Composite layup v1

`composite_layup` is a read-only, document-independent native RPC and MCP tool in the
simulation family. It evaluates a flat laminate section and optionally plans a rectangular
vacuum-bagged panel. It does no meshing, purchasing or machine control.

## Example

A 300 × 100 mm panel carries 500 N uniformly across its 100 mm end. Divide by the loaded
width to get 5 N/mm. The following request compares four plies using illustrative material
data. The chosen thickness and process allowances are example inputs.

```json
{
  "plies": [
    {"material":"ud_carbon_epoxy_55","angle_deg":0,"thickness_mm":0.25},
    {"material":"ud_eglass_epoxy_55","angle_deg":90,"thickness_mm":0.25},
    {"material":"ud_eglass_epoxy_55","angle_deg":90,"thickness_mm":0.25},
    {"material":"ud_carbon_epoxy_55","angle_deg":0,"thickness_mm":0.25}
  ],
  "membrane_n_per_mm": [5,0,0],
  "panel": {
    "process":"prepreg", "length_mm":300, "width_mm":100,
    "trim_mm":10, "flange_mm":50, "waste_fraction":0.15
  }
}
```

Expect 1 mm thickness, 54 g finished mass, a 320 × 120 mm blank and a 420 × 220 mm tool.
The symmetric stack has zero extension–bending coupling within rounding. Moving both carbon
plies to one face leaves the mass unchanged but introduces coupling. To compare cases,
submit the new stack under the same section loads and inspect curvature and both ply faces.

## Inputs and material identity

- Give 1–128 `plies` in tool-to-bag order. Each needs a `material` ID, positive cured
  `thickness_mm` and `angle_deg` measured counterclockwise from panel x (length) to
  material axis 1, viewed from +z. The tool face is at −h/2 and the bag face at +h/2.
- Optional `membrane_n_per_mm` and `moment_n` are three-vectors in x, y, xy order.
  Moments are N mm per mm about the midplane. Positive curvature extends the +z face.
  `delta_t_c` is uniform temperature change from the stress-free state. Omitted loads
  and temperature change are zero. No restraints or loads are inferred from dimensions.
- The [registry](../core/data/materials/registry.json) includes `ud_carbon_epoxy_55`,
  `ud_eglass_epoxy_55` and `ud_aramid_epoxy_55`. These 55% fiber-volume examples use
  [NTNU TMM4175, Table 1](https://nilspv.folk.ntnu.no/TMM4175_LEGACY/material-properties.html).
  They are estimates for comparison. Use `research_material_lookup` for individual
  properties or the full card, including its condition and citation. Neither a generic
  isotropic carbon record nor a bare fiber datasheet describes a cured ply.
- For a specific system, supply `custom_cards` keyed by distinct new IDs and reference
  them in the stack. Each card requires `source` (test report or datasheet revision),
  `condition` (fiber, architecture, resin, volume fraction, cure, conditioning and test
  environment), `reinforcement` (supplier search phrase) and `mechanical` with the
  fields below. Use separate IDs for different conditions. Inputs are echoed for review.
  There is no interpolation, constituent mixing rule or automatic supplier substitution.

| Mechanical fields | Meaning |
|---|---|
| `density_g_cm3` | Cured bulk density |
| `E1_mpa`, `E2_mpa`, `G12_mpa`, `nu12` | Principal moduli, in-plane shear modulus and major Poisson ratio |
| `Xt_mpa`, `Xc_mpa`, `Yt_mpa`, `Yc_mpa`, `S12_mpa` | Positive axis 1 and 2 tension and compression limits and in-plane shear limit |
| `alpha1_ppm_k`, `alpha2_ppm_k` | Principal thermal expansion in ppm/K, required for nonzero temperature change |

## Response and limits

Invalid input returns `ok=false` and `error`. Success returns `ok=true` and
`schema=aicad.composite/1`. Success means the calculation completed. Check
`limit_reached` and the optional tooling checks separately.

The [classical laminate equations](https://ntrs.nasa.gov/citations/19950009349)
use plane stress, linear elasticity, engineering shear, small deformation and perfect
bonding. The solver integrates each transformed reduced stiffness over its thickness,
adds thermal force and moment resultants, and solves the coupled six-equation system.
It returns `A_n_per_mm`, `B_n`, `D_n_mm`, `midplane_strain`, `curvature_per_mm`,
loads and effective in-plane constants for zero applied moment with free bending.
`thickness_mm`, `density_g_cm3`, `mass_kg_m2` and resolved `materials` describe the stack.

Each numbered ply reports `bottom` and `top` with `z_mm`, `mechanical_strain_12`
(after thermal strain subtraction), `stress_12_mpa` in local 1, 2, 12 order and
`utilization`. The largest absolute stress divided by its sign-specific strength governs.
`max_utilization` at or above one reaches a limit. `critical` identifies the ply, face
and strength field, or is null for zero stress. This first-ply screen cannot establish
structural safety, combined-mode failure, fatigue, damage progression, buckling,
delamination, free-edge stresses, joint loads, drape, cure shrinkage or tool restraint.

## Optional manufacturing plan

Supply `panel` as in the example. Length and width are finished dimensions. Add
`trim_mm` per edge for the blank, then `flange_mm` per edge for the tool. The
`manufacturing` report includes inputs, `trimmed_mass_kg`, `blank_mm`, `tool`, `stock`
and `supplies`. All three process choices assume vacuum bagging.

- `prepreg` includes resin. Its estimated areal weight uses cured mass, excluding
  backing and bleed. For `wet_layup` or `infusion`, supply `dry_g_m2` per ply and
  `panel.resin` as a compatible mixed-system search phrase. Mixed resin mass is the
  difference between cured and dry mass over the untrimmed blank. Confirm retention,
  line fill, absorption and other losses for the actual process.
- Each ply adds `stock_envelope_mm` and four `cut_polygon_mm` corners in [along roll,
  across roll] coordinates relative to the envelope origin. Axis 1 follows the roll.
  Stock groups material and areal weight, reporting minimum roll width and the sum of
  independent envelope areas. `waste_fraction` adds to that area and consumables
  (0.15 adds 15%). These are planning quantities before roll rounding and nesting.
- Tool dimensions include release area. Optional `peak_c` and `tool_limit_c` give a
  thermal margin and `within_thermal_rating` (null when unchecked). Optional
  `tool_cte_ppm_k` and `tool_delta_c` give unconstrained length and width growth.
  Verify tool support, seal space, bag slack, process compatibility and temperature
  ratings independently.
- Pass stock and supply `part_search` objects or `tool.release_search` to the existing
  `part_search` tool. Check the returned candidate's grade, architecture, roll width,
  areal weight, cure, storage requirements and test conditions against the card.
  Catalog availability does not establish mechanical properties.
## Solid analysis

For spatially varying stresses, curved parts, ply damage and delamination,
use [3D composite FEA](composite_fea.md) with a meshed part and boundary conditions.
The two solvers share ply material IDs and angle conventions.

## Amendment 2026-12-22: first-ply failure by three criteria

- `failure` gives `safety_factor`, `governing` and one entry per criterion in `criteria`: `max_stress`,
  `tsai_hill` and `tsai_wu` (F12 = -0.5 sqrt(F11 F22)). The lowest governs. A safety factor multiplies
  `membrane_n_per_mm` and `moment_n` and leaves the stress from `delta_t_c` in place; 0 means the temperature
  change alone reaches the limit, null means no load can reach it. `load_index` scales loads and temperature
  together; 1 is the limit.
- `limit_reached` is true when any criterion reaches its limit. It used to follow maximum stress alone, which
  misses combined stress. `max_utilization` and `critical` keep their maximum-stress meaning.
- `verdict` is `limit_reached`, `below_checked_limits` or `no_load`. There is no pass.
- `not_checked` lists the failure modes outside this calculation: delamination, free edges and holes, bearing and
  joints, buckling, impact, fatigue, moisture, damage growth, and cure stress when `delta_t_c` is zero.
  `warnings` names the ones that this stack and load make likely.
- `stress_free_c` with `service_c` (both or neither, not with `delta_t_c`) set the temperature change of a cured
  laminate. `cure` then repeats them with `load_index`, the first-ply index of the temperature change alone. Without any
  temperature input, a warning gives that index for 100 C of cooling when the cards carry expansion data.
