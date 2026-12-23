# Contract: industrial process sizing RPCs (`vessel_size`, `duct_size`)

> **Frozen seam.** Append-only; changes require maintainer sign-off (see
> `contracts/README.md`). Executable form: `core/piping/vessel.cpp` and
> `core/piping/duct.cpp` (library `chudware_piping`), dispatched by the piping
> method table; tests in `core/tests/test_industrial.cpp` (ctest `industrial`).
> Both are pure functions of their params (no document state, OCCT-free).

## 1. Conventions

- **Units:** lengths mm (duct segment lengths m), pressures kPa **gauge**
  (duct pressures Pa), temperatures °C, flows m³/s, densities kg/m³, masses kg.
- **Success envelope:** `{ok:true, …, warnings:[str], hint:str, next_actions:[str]}`.
- **Refusal envelope:** `{ok:false, reason:"<snake_case>", hint:str}`. Refusals never
  return partial numbers. A key that is present but not a finite number refuses with
  `invalid_parameter`; an absent or `null` key takes its default.
- **Persistence:** results are saved into the `.step+` through the existing
  `studies[]` records (`sim_study_add` / `sim_study_edit`) as
  `{type:"vessel"|"duct_system", name, engine:"cpp-industrial", params, results}`.

## 2. `vessel_size` — ASME Section VIII Division 1

### Request

| key | type | default | meaning |
|---|---|---|---|
| `inner_diameter_mm` | number > 0 | required | shell inside diameter (new condition) |
| `tan_tan_length_mm` | number ≥ 0 | — | tangent-to-tangent shell length; exactly one of this or `volume_m3` |
| `volume_m3` | number > 0 | — | target inside volume; the tan-tan length is solved |
| `design_pressure_kpa` | number > 0 | required | internal gauge design pressure **at the top** of the vessel |
| `design_temp_c` | number | 40 | design metal temperature |
| `material` | string | `SA-516-70` | `SA-516-70`, `SA-285-C`, `SA-240-304`, `SA-240-316` (spacing/hyphens/`Gr`/`TP` tolerated) |
| `corrosion_allowance_mm` | number ≥ 0 | 3 | added to every pressure thickness; R and D are taken corroded |
| `joint_efficiency` | (0, 1] | 0.85 | UW-12 E, applied to shell and heads |
| `head_type` | string | `ellipsoidal_2_1` | `ellipsoidal_2_1`, `hemispherical`, `torispherical` (standard F&D: L = D, r = 0.06L) |
| `fluid_density_kgm3` | number ≥ 0 | 1000 | operating fluid; 0 = gas service (no static head) |
| `fill_fraction` | [0, 1] | 0.8 | operating liquid fraction of the inside volume (mass only) |
| `orientation` | string | `vertical` | `vertical` or `horizontal` (sets the static-head height) |

### Method

All in mm and MPa; P is the calculation pressure, S the Table 1A allowable at the
design temperature, E the joint efficiency, R = D/2 + CA, D_c = D + 2·CA.

| part | formula | MAWP back-calc (t = t_nominal − CA) |
|---|---|---|
| shell, circumferential | UG-27(c)(1) `t = PR/(SE − 0.6P)` | `SEt/(R + 0.6t)` |
| shell, longitudinal | UG-27(c)(2) `t = PR/(2SE + 0.4P)` | `2SEt/(R − 0.4t)` |
| 2:1 ellipsoidal head | UG-32(d) `t = PD_c/(2SE − 0.2P)` | `2SEt/(D_c + 0.2t)` |
| hemispherical head | UG-32(f) `t = PL/(2SE − 0.2P)`, L = D_c/2 | `2SEt/(L + 0.2t)` |
| torispherical head | UG-32(e) `t = 0.885PL/(SE − 0.1P)`, L = D_c | `SEt/(0.885L + 0.1t)` |

- **Static head (UG-22(b)):** P = design pressure + ρ·g·H of the vessel full of the
  operating fluid, H = tan-tan + 2·head depth (vertical) or ID (horizontal). Reported
  MAWP values are **at the top**: component MAWP − static head.
- **Required thickness:** `t_required = max(t_pressure, 1.5 mm UG-16(b)) + CA`, then
  `t_nominal` = next plate in 3, 4, 5, 6, 8, 10, 12, 14, 16, 18, 20, 22, 25, 28, 30, 32,
  36, 40, 45, 50, 55, 60, 65, 70, 75, 80, 90, 100, 110, 120, 130, 140, 150 mm.
- **Allowable stress:** ASME II-D Table 1A customary-unit values (ksi × 6.894757),
  linear in °F; below the first tabulated temperature the first value holds down to the
  material minimum (−29 °C carbon steel, −196 °C austenitic). Austenitic values are the
  lower (non-G5) set.
- **Hydrotest (UG-99(b)):** `hydrotest_kpa = 1.3 · MAWP · S(20 °C)/S(design)` at the top;
  `hydrotest_bottom_kpa` adds the water head of the full vessel.
- **Geometry:** inside head volume = k·D³ with k = π/24 (2:1), π/12 (hemi), 0.0809
  (F&D); inside dish depth = 0.25D, 0.5D, 0.16934D. Volume = πD²/4·L_tt + 2·k·D³.
- **Masses:** shell ring + two heads (head metal = k·((D + 2t)³ − D³)) at the material
  density (7850 carbon, 7930 304, 7980 316 kg/m³); operating adds `fill_fraction`·V·ρ;
  full-water adds V·1000. Nozzles, supports, internals and straight flanges excluded.
- **Data sources:** BPVC II-D 2023 Table 1A (same values in 2021), cross-checked against the
  II-D values reproduced in ASME B31.1-2022 Tables A-1/A-3 and B31.3-2024 Table A-1C;
  `material.source` names the edition.

### Response

```
{ok:true, code:"ASME VIII-1",
 material:{name, description, allowable_mpa, allowable_test_mpa, density_kgm3, source},
 design:{pressure_kpa, temp_c, static_head_kpa, calc_pressure_kpa, corrosion_allowance_mm,
         joint_efficiency, orientation, fluid_density_kgm3, fill_fraction},
 shell:{inner_diameter_mm, t_pressure_mm, t_required_mm, t_nominal_mm, mawp_kpa, formula},
 heads:{type, t_pressure_mm, t_required_mm, t_nominal_mm, mawp_kpa, depth_mm,
        volume_each_m3, formula},
 mawp_kpa, governing:"shell"|"heads", lowest_stress_ratio, hydrotest_kpa,
 hydrotest_bottom_kpa, volume_m3, tan_tan_length_mm, overall_length_mm,
 mass_empty_kg, mass_operating_kg, mass_full_water_kg, warnings, hint, next_actions}
```

`t_pressure_mm` excludes CA; `t_required_mm` includes CA and the UG-16(b) minimum.

### Validity limits and refusals

| reason | when |
|---|---|
| `missing_inner_diameter` / `invalid_inner_diameter` | ID absent or ≤ 0 |
| `missing_length` / `conflicting_length` | neither / both of `tan_tan_length_mm`, `volume_m3` |
| `invalid_tan_tan_length` / `invalid_volume` | negative length / non-positive volume |
| `volume_too_small_for_diameter` | two heads alone exceed `volume_m3` |
| `missing_design_pressure` / `invalid_design_pressure` | absent / zero |
| `external_pressure_not_supported` | negative design pressure (UG-28 not covered) |
| `unknown_material` | material not in the table (hint lists supported) |
| `temperature_below_table` | below the material minimum (UCS-66/UHA-51 MDMT evaluation needed) |
| `temperature_above_table` | above the last Table 1A entry: SA-516-70 538 °C, SA-285-C 482 °C, SA-240-304/316 649 °C |
| `thick_wall_beyond_ug27` | P > 0.385SE or t > R/2 (Appendix 1-2 territory) |
| `thick_head_beyond_ug32` | hemispherical P > 0.665SE or t > 0.356L (Appendix 1-3) |
| `plate_beyond_series` | required thickness > 150 mm |
| `unknown_head_type`, `invalid_orientation`, `invalid_joint_efficiency`, `invalid_corrosion_allowance`, `invalid_fluid_density`, `invalid_fill_fraction` | bad enumerations / ranges |

Warnings: P within 80 % of 0.385SE; ellipsoidal/torispherical t/L < 0.002 (Appendix
1-4(f)); design pressure < 103 kPa (outside VIII-1 scope, U-1(c)(2)(h)); carbon steel
above 425 °C (creep/graphitization); tan-tan/ID outside 1.5–6.

## 3. `duct_size` — equal-friction air ducts

### Request

| key | type | default | meaning |
|---|---|---|---|
| `segments` | array, non-empty | required | duct tree, see below |
| `method` | string | `equal_friction` | only `equal_friction` is supported |
| `friction_pa_per_m` | number > 0 | 1.0 | target friction rate |
| `max_velocity_ms` | number > 0 | 10 | velocity cap; segments upsize until met |
| `air_temp_c` | number | 20 | air density (ideal gas, 101.325 kPa) and Sutherland viscosity via `fluid_properties("air")` |
| `roughness_mm` | number ≥ 0 | 0.09 | absolute roughness (galvanized steel 0.09) |

Segment: `{id: string|integer, parent?: id|null, airflow_m3s > 0, length_m ≥ 0,
k_fittings ≥ 0 = 0, shape: "round"|"rect" = "round", aspect_ratio ∈ [1, 8] = 2}`.
`parent` null/absent marks a root (fan outlet). `aspect_ratio` is width/height.

### Method

- Exact round diameter D*: bisection on `f·(1/D)·½ρV² = friction_pa_per_m` with
  V = Q/(πD²/4), Darcy f from Colebrook (Clamond's exact solution) for Re ≥ 2300,
  64/Re below.
- **Round:** next size ≥ D* in the ISO R20 / EN 1506 series 100, 112, 125, 140, 150, 160,
  180, 200, 224, 250, 280, 300, 315, 355, 400, 450, 500, 560, 600, 630, 710, 800, 900,
  1000, 1120, 1250, 1400, 1600, 1800, 2000 mm; upsized further while V > cap.
- **Rect:** Huebscher `De = 1.30·(ab)^0.625/(a+b)^0.25`; with w = AR·h, De = c·h,
  c = 1.30·AR^0.625/(1+AR)^0.25, so h = D*/c, w = AR·h, each rounded up to 50 mm
  (minimum 100 mm); width grows in 50 mm steps while V = Q/(wh) > cap.
- Friction uses the (equivalent) round diameter at the segment flow:
  `dp_friction = f·L/De·½ρV_De²`; fittings use the actual mean velocity:
  `dp_fittings = k·½ρV²`; `dp_total = dp_friction + dp_fittings`.
- `path_pa` = Σ dp_total from the root to the segment; `critical_path` = root→segment ids
  of the largest `path_pa`; `fan_static_pa` = that maximum (duct system only).

### Response

```
{ok:true, method:"equal_friction",
 air:{temp_c, density_kgm3, viscosity_pas, source},
 friction_pa_per_m, max_velocity_ms, roughness_mm,
 segments:[{id, parent, shape, airflow_m3s, length_m, diameter_exact_mm,
            diameter_mm (null for rect), width_mm?, height_mm?, equivalent_diameter_mm,
            velocity_ms, reynolds, friction_factor, friction_rate_pa_per_m,
            dp_friction_pa, dp_fittings_pa, dp_total_pa, path_pa,
            upsized_for_velocity, children:[ids]}],
 critical_path:[ids], fan_static_pa, warnings, hint, next_actions}
```

### Validity limits and refusals

| reason | when |
|---|---|
| `missing_segments` | no non-empty `segments` array |
| `invalid_segment`, `invalid_segment_id`, `duplicate_segment_id` | malformed segment / id |
| `invalid_parent` | parent not an id |
| `unknown_parent` | parent names no segment (hint names both ids) |
| `cycle_detected` | parent links loop (hint names the segment) |
| `missing_airflow` / `invalid_airflow` | airflow absent / ≤ 0 |
| `missing_length` / `invalid_length` | length absent / negative |
| `invalid_k_fittings`, `invalid_shape`, `invalid_aspect_ratio` | out-of-range segment fields |
| `unsupported_method` | method other than `equal_friction` |
| `invalid_friction_rate`, `invalid_max_velocity`, `invalid_roughness` | out-of-range globals |
| `air_properties_unavailable` | air model failed (e.g. temperature ≤ −273.15 °C) |
| `duct_exceeds_series` | a round segment needs > 2000 mm (or cannot meet the cap); split the flow or use `rect` |

Warnings: velocity upsizing; rounded rect aspect ratio > 4:1 (SMACNA); Re < 4000;
parent airflow below the sum of its children (continuity); multiple roots (treated as
parallel branches off one fan plenum). `fan_static_pa` excludes terminals, coils,
filters and dampers.

## 4. Revision 2 amendment (append-only): `vessel_size` external pressure and nozzles

Revision 2 adds optional request keys; a revision-1 request gets the same answer, except
that a negative `design_pressure_kpa` now refuses with `negative_design_pressure`
(superseding `external_pressure_not_supported` in §2) and names `external_pressure_kpa`.

### Added request keys

| key | type | default | meaning |
|---|---|---|---|
| `external_pressure_kpa` | number ≥ 0 | 0 | external pressure / vacuum (full vacuum 101.3); with it, `design_pressure_kpa` may be 0 |
| `external_code` | `"VIII-1"` \| `"VIII-2"` | `"VIII-1"` | external-pressure method: UG-28 / UG-33, or the VIII-2 4.4 buckling rules |
| `factor_b_chart` | array of ≥ 2 `[A, B_mpa]`, A strictly increasing, all > 0 | none | UG-28 factor B points from the II-D Subpart 3 chart for the material at the design temperature (`"VIII-1"` only) |
| `stiffener_spacing_mm` | number > 0 | tan-tan + 1/3 of each head depth | shell length between lines of support (UG-28(b) definition) |
| `yield_mpa`, `elastic_modulus_mpa` | numbers > 0, both or neither | built in to 40 °C | yield and modulus at the design temperature for the buckling rules |
| `nozzles` | array of objects | none | `{outside_diameter_mm, wall_mm, location:"shell"\|"head"="shell", pad_outside_diameter_mm?, pad_thickness_mm?, nozzle_weld_leg_mm=0, pad_weld_leg_mm=0, mill_undertolerance=0, material?=vessel, name?="N<i>"}` |

### External pressure method — ASME VIII-1 UG-28 / UG-33 (`external_code: "VIII-1"`, default)

Do = ID + 2·t_nominal, t = t_nominal − CA, Ey / Sy at the design temperature, S the
allowable stress.

- **Factor A, cylinder:** L/Do held to 0.05…50; `A = max(1.1/(Do/t)², 1.30(t/Do)^1.5 /
  (L/Do − 0.45(t/Do)^0.5))`, at most 0.1; for Do/t < 4, `A = 1.1/(Do/t)²`. These are the
  long-tube and Windenburg–Trilling elastic buckling strains Fig. G is drawn from; check A
  against Fig. G of the edition in force before stamping.
- **Factor A, sphere / formed head** (equivalent sphere radius as for VIII-2 below):
  `A = 0.125/(Ro/t)`.
- **Factor B:** with `factor_b_chart`, A left of the first point is on the straight line
  `B = A·Ey/2`, right of the last point takes the last B, otherwise log–log interpolation.
  Without a chart only the straight line is used, and only while `A·Ey ≤ 0.55·Sy` (the
  proportional limit of the VIII-2 4.4 rules); past it the request refuses with
  `external_pressure_needs_factor_b_chart`.
- **Pa:** cylinder `4B/(3·Do/t)` for Do/t ≥ 10; for Do/t < 10 the lesser of
  `(2.167/(Do/t) − 0.0833)·B` and `2S'/(Do/t)·(1 − 1/(Do/t))`, S' = min(2S, 0.9Sy);
  sphere / head `B/(Ro/t)`. Heads also hold 1.67·Pe as internal pressure (UG-33(a)(1)).
- Response parts carry `factor_a`, `factor_b_mpa`, `factor_b_source`, `allowable_kpa` and
  `division_2_4_4_allowable_kpa` for comparison, instead of the VIII-2 stress keys.

### External pressure method — ASME VIII-2 4.4 (`external_code: "VIII-2"`, Division 2 design margins)

Do = ID + 2·t_nominal, t = t_nominal − CA, Sy / Ey at the design temperature.

- **Shell (4.4.5.1):** `Mx = L/√(Ro·t)`; `Ch = 0.55t/Do` (Mx ≥ 2(Do/t)^0.94),
  `1.12Mx^−1.058` (13 < Mx), `0.92/(Mx − 0.579)` (1.5 < Mx ≤ 13), 1.0 otherwise;
  `Fhe = 1.6·Ch·Ey·t/Do`; `Fic = Sy` (Fhe/Sy ≥ 2.439), `0.7Sy(Fhe/Sy)^0.4` (> 0.552),
  `Fhe` otherwise; `Pa = 2·(Fic/FS)·t/Do`.
- **Heads (4.4.7.1)** as spheres of outside radius Ro = Do/2 (hemispherical), 0.9·Do
  (2:1, UG-33(d) K0) or the outside crown radius ID + t_nominal (F&D):
  `Fhe = 0.075·Ey·t/Ro`; `Fic = Sy` (Fhe/Sy ≥ 6.25), `1.31Sy/(1.15 + Sy/Fhe)` (> 1.6),
  `0.18Fhe + 0.45Sy` (> 0.55), `Fhe` otherwise; `Pa = 2·(Fic/FS)·t/Ro`. Heads also hold
  1.67·Pe as internal pressure with E = 1 (UG-33(a)(1)).
- **Design factor (4.4.2):** FS = 2.0 (Fic ≤ 0.55Sy), 2.407 − 0.741·Fic/Sy, 1.667 (Fic = Sy).
- Shell and heads step up the plate series until `Pa ≥ Pe`; the upsized nominal
  thicknesses then feed every revision-1 output (MAWP, hydrotest, masses).
- **Built-in Sy / Ey (≤ 40 °C):** the material specification minimum yield (SA-516-70
  38 ksi; SA-285-C, SA-240-304, SA-240-316 30 ksi) and Table TM-1 modulus at 70 °F
  (29.2·10⁶ psi carbon steel, 28.3·10⁶ psi austenitic). Both methods use them.

### Nozzle method — UG-37 area replacement, UG-45 neck

Set-through nozzle, no inward projection, F = 1, E1 = 1. d = OD − 2·wall + 2·CA,
t = available shell/head wall, tn = wall·(1 − mill_undertolerance) − CA,
fr1 = fr2 = fr3 = min(Sn/Sv, 1), fr4 = 1 (pad = vessel material).

- tr: shell `PR/(S − 0.6P)` (E = 1); 2:1 head `P·0.9D/(2S − 0.2P)`; hemispherical
  `P(D/2)/(2S − 0.2P)`; F&D crown `PD/(2S − 0.2P)` (Appendix 1-4(d), M = 1). trn = P·(d/2)/(Sn − 0.6P).
- `A = d·tr + 2·tn·tr(1 − fr1)`; `A1 = max(d(t − tr), 2(t + tn)(t − tr)) − 2tn(t − tr)(1 − fr1)`;
  `A2 = min(5(tn − trn)fr2·t, 5(tn − trn)fr2·tn)`, with a pad `min(5(tn − trn)fr2·t, 2(tn − trn)(2.5tn + te)fr2)`;
  `A41 = leg41²·fr3`; `A42 = leg42²·fr4`; `A5 = (min(Dp, limit) − d − 2tn)·te·fr4`,
  limit = 2·max(d, d/2 + tn + t).
- UG-45: neck wall ≥ max(trn + CA, tr + CA) (the UG-45(b)(4) standard-wall cap is not applied: conservative).
  Superseded 2026-12-22: neck wall ≥ max(ta, tb), ta = trn + CA, tb = min(tb3, max(tb1, tb2)) + CA, with
  tb3 = Table UG-45 (87.5 % of the B36.10M standard wall) and tb1 / tb2 the seamless wall at the
  opening for the internal / external pressure taken as internal, at least 1.5 mm.
- UG-36(c)(3) exemption: d ≤ 89 mm in a wall ≤ 10 mm, d ≤ 60 mm otherwise. UG-36(b)(1)
  large openings are warned (Appendix 1-7 not evaluated).
- A bare failing nozzle gets `suggested_pad`: the thinnest series plate (≤ 2× wall) of
  diameter min(2d, limit) that closes the balance, pad weld not counted.

### Added response keys

```
external?:{pressure_kpa, code, note, unsupported_length_mm, unsupported_length_basis,
           yield_mpa, elastic_modulus_mpa, material_basis, mawp_external_kpa,
           governing:"shell"|"heads",
           shell:{allowable_kpa, elastic_buckling_stress_mpa, inelastic_buckling_stress_mpa,
                  design_factor, allowable_hoop_stress_mpa, mx, ch, t_nominal_mm,
                  t_internal_mm, governed_by_external, formula},
           heads:{allowable_kpa, elastic_buckling_stress_mpa, inelastic_buckling_stress_mpa,
                  design_factor, allowable_hoop_stress_mpa, t_nominal_mm, t_internal_mm,
                  t_ug33_a1_mm, equivalent_sphere_outside_radius_mm, governed_by_external,
                  formula}},
nozzles?:[{name, location, material?, allowable_mpa, opening_diameter_mm, tr_mm, tr_basis,
           trn_mm, t_available_mm, tn_available_mm, area_required_mm2,
           area_available_mm2:{A1_shell, A2_neck, A41_nozzle_weld, A42_pad_weld, A5_pad, total},
           reinforcement_ok, ug36_c3_exempt, neck:{t_required_ug45_mm, t_available_mm, ok},
           ok, suggested_pad?:{pad_outside_diameter_mm, pad_thickness_mm, note}, warnings}],
nozzles_ok?
```

`shell.t_nominal_mm` / `heads.t_nominal_mm` report the final (possibly external-pressure
governed) plates; `external.*.t_internal_mm` keeps the internal-pressure plate.

### Added refusals

| reason | when |
|---|---|
| `negative_design_pressure` | `design_pressure_kpa` < 0 (supersedes `external_pressure_not_supported`) |
| `invalid_design_pressure` | now also: zero internal pressure with no external pressure |
| `invalid_external_pressure` / `invalid_stiffener_spacing` | negative / non-positive |
| `invalid_material_override` | only one of `yield_mpa` / `elastic_modulus_mpa`, or ≤ 0 |
| `external_pressure_needs_material_data` | external pressure above 40 °C without the overrides |
| `external_pressure_needs_factor_b_chart` | UG-28 with A·Ey > 0.55·Sy and no `factor_b_chart` |
| `invalid_external_code` / `invalid_factor_b_chart` | not `"VIII-1"`/`"VIII-2"`; a malformed chart, or a chart with `"VIII-2"` |
| `plate_beyond_series` | now also: no plate ≤ 150 mm carries the external pressure (add rings) |
| `invalid_nozzle` | missing OD/wall, wall ≥ OD/2, half a pad, pad not larger than the OD, bad location |

## Amendment 2026-12-22

- `vessel_size` nozzles gain `neck.standard_wall_mm` (Table UG-45 + CA). With
  `external_pressure_kpa` they gain `external:{tr_mm, trn_mm, area_required_mm2,
  area_available_mm2, basis}`: UG-37(d)(1), half the area with tr from UG-28 / UG-33, the neck
  counted as a long tube. `reinforcement_ok` needs both balances.
- `duct_size` accepts `altitude_m` (ISO 2533 standard atmosphere, -500 to 11000 m) or
  `pressure_kpa` (absolute, 20 to 1000 kPa), not both; default 101.325 kPa. `air` gains
  `pressure_kpa` and, when given, `altitude_m`.
