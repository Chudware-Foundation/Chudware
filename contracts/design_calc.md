# Machine-design calculators v1

`design_calc` and `design_calc_list` are read-only, document-independent native RPCs. The
Design Calculators window, the `bolt_select` and `machine_calc` MCP tools and preloaded
bolts in the contact solver all use the same code (`core/mechanical/`), so a person, the
copilot and the FEA cannot be told different things about one bolt.

Units are mm, N, MPa, N·m, °C and rpm. A number may also be text with a unit (`"1/2 in"`,
`"30 ft-lb"`, `"2 kN"`); it is converted on input and the reply is always in the units above.

## `design_calc_list`

Request `{"group"?, "calc"?}`. Reply `chudware.design_calc_list/1`:

```json
{"ok": true, "schema": "chudware.design_calc_list/1",
 "calcs": [{"id": "bolt_torque", "title": "...", "group": "Bolts", "summary": "...",
            "use_when": "...",
            "fields": [{"key": "size", "label": "...", "kind": "text", "quantity": "", "unit": "",
                        "default": "M8", "help": "...", "required": false, "advanced": false,
                        "choices": [{"value": "...", "label": "..."}]}]}]}
```

`kind` is `number`, `integer`, `bool`, `choice`, `material` or `text`. Forms and tool help are
generated from this list; no client keeps its own copy of the fields.

## `design_calc`

Request `{"calc": id, "inputs": {key: value}}`. An unknown calculator or field, a missing
required field, or a value outside its physical range is an error that names the field.
A material is a registry name or `{"yield_mpa", "ultimate_mpa"?, "E_mpa"?, "nu"?, "name"?}`.

Reply `chudware.design_calc/1`:

| Key | Meaning |
|-----|---------|
| `verdict` | `pass`, `marginal`, `fail`, or `info` when nothing was judged |
| `headline` | the answer in one sentence |
| `inputs` | every value used, defaults included |
| `results[]` | `key, label, value, unit, quantity, note` |
| `checks[]` | `key, name, demand, capacity, unit, safety_factor, required, status, meaning, fix, advisory` |
| `governing_check` | key of the check with the least margin |
| `steps[]` | `title, equation, numbers, value, unit, source`: each equation as used |
| `assumptions`, `warnings`, `advice` | sentences to pass on to the user |
| `data` | calculator-specific, below |

Bolt calculators put in `data`: `options` (ranked alternatives), `shopping_list`, `drawing`
(dimensions for the section view) and `fea_bolt`, one entry of `study.bolts` complete but for the
two seat points `head` and `nut`.

Calculators: `bolt_select`, `bolted_joint`, `bolt_torque`, `tapped_hole`, `pin_joint`,
`fillet_weld`, `butt_weld`, `weld_haz`, `weld_fatigue`, `press_fit`, `beam`, `column`,
`shaft`, `shaft_key`, `bearing_select`, `gear_pair`, `power_screw`, `compression_spring`, `fatigue`, `combined_stress`,
`safety_factor`. Results are preliminary estimates, not certified analysis.

## Preloaded bolts in contact FEA: `study.bolts`

`sim_run_static` with `contact` enabled accepts 1 to 200 bolts:

```json
{"bolts": [{"head": [0,0,40], "nut": [0,0,0], "size": "M10", "grade": "8.8", "preload_n": 20000}],
 "bolt_friction": 0.15}
```

- `head` and `nut` are points in mm on the bolt axis, on the faces under the head and the nut.
  With `"tapped": true`, `nut` is where the thread starts and `engagement_mm` (default 1.5 d)
  its depth. The parts carry the holes; the bolt itself is not modelled.
- `preload_n`, or `torque_nm` with `nut_factor` (default 0.20). Neither means 75 % of proof load.
- `grade` defaults to 8.8 (SAE5 for inch sizes), `washers` to true.

The study is solved twice: tightened with no other load, then with the working loads while each
bolt is a short beam of its own stiffness (along it Shigley Eq. 8-17). `loads` may be empty, which reports
the tightened joint. Bolts cannot be combined with `material.plasticity`. Contact between the
clamped parts resists sliding in this study; the friction that takes is reported against
`bolt_friction` times the clamp, and a joint that needs more than it has fails.

The result adds `bolts`: `verdict`, `headline`, `friction`, `warnings`, `assumptions`, `not_checked`,
`bolts[]` (`bolt_force_n, added_by_load_n, side_force_n, bolt_stress_mpa, bending_moment_nmm, bending_stress_mpa, proof_load_n,
proof_used`: of the pull alone, `used_with_bending`: of both together, which the verdict takes, `head_pressure_mpa, head_pressure_limit_mpa, bolt_stiffness_n_per_mm, parts_stiffness_n_per_mm, load_share, clamp_kept`: what is left of the clamp around this bolt) and
`clamped_faces[]` (`group, clamp_tightened_n, clamp_in_service_n, clamp_kept,
friction_needed_n, friction_available_n, slip_safety_factor`; null where not applicable).

## Welds in FEA: `study.welds`

`sim_run_static` accepts 1 to 200 welds:

```json
{"welds": [{"path": [[-3,0,10], [-3,40,10]], "leg_mm": 3, "thickness_mm": 6}]}
```

- `path` is two or more points in mm along the line where the welded faces meet; repeat the first
  point to close it. One entry is one weld bead.
- `type` is `fillet` (default, needs `leg_mm`) or `butt` (needs `depth_mm`).
- Optional: `thickness_mm` of the metal (default the weld size), `process` (`mig`, `tig`, `stick`),
  `filler_mpa`, `haz_yield_mpa` and `name`.

Separate parts need `contact`: they are tied along the welds and only touch elsewhere. On one
solid the welds tie nothing and mark the heat-affected zone. Elements in that zone keep their
stiffness and get the yield strength of welded metal, which the safety factors then use. Welds
cannot be combined with `material.plasticity`.

The result adds `welds`: `verdict`, `headline`, `warnings`, `assumptions`, `not_checked` and `welds[]`
(`haz_yield_mpa, base_yield_mpa, haz_reach_mm, haz_is_estimate, haz_basis, beside_stress_mpa,
beside_safety_factor`, and for welds that join parts `force_n, force_per_length_n_mm,
weld_stress_mpa, weld_allowed_mpa, base_stress_mpa, base_allowed_mpa, used, leg_needed_mm`).
`weld_stress_mpa` of a butt weld includes bending through its depth, `6 M / depth²` for each mm of weld,
from the forces the weld carries; `bending_stress_mpa` is that part alone. A fillet weld on one side only
being bent open is not checked. Without `thickness_mm`, a metal that welding softens gets a warning.

## Stress peaks at welds

A weld ties the parts along its line and the bead itself is not in the mesh, so the stress at the line
grows as the mesh gets finer. `summary.max_von_mises_mpa`, `min_fos` and the other masked keys leave out
the nodes within one weld leg (or butt depth) of the line, besides the two element rings at fixtures, and
`summary.max_von_mises_reduction` is then `node_averaged_excluding_fixture_ring2_and_weld_bead`.
A part with more than half of its nodes in that strip keeps them all. `max_von_mises_raw_mpa` and
`min_fos_raw` include every node. `welds[]` judges the strip by the force on the weld; when an element
there is above yield, `verdict` is `marginal` at best and `warnings[]` gives the stress and the place.
Bolts leave nothing out: the preload is an even pressure over the ring under the head and nut.
`head_pressure_limit_mpa` is the ultimate strength of the part, as in `bolted_joint`, when its material is in
the library, and the yield strength otherwise. Above it `verdict` is `marginal` at best.

## Amendment 2026-12-22

- Text inputs: `µ` and `μ` mean micro, `²`, `°`, `·` and inch marks are understood, and any other
  sign that is not part of a known unit is an error. Such signs used to be passed over.
- `bearing_select` adds the result `static_load_n` (never less than the radial load) and the
  check `static` against C0.
- `compression_spring` takes the strength of `stainless_302` wire from ASTM A313/A313M-03 Table 5
  by diameter instead of one `A / d^m` for every size.
- Bolted joints: `separation` and `slip` take the whole outside pull off the clamp; heating that
  tightens the bolt counts in every bolt check; fatigue strength is also limited by thread size;
  `strip` uses the softer of bolt and part. `max_torque_nm` is the torque at which an average bolt
  yields, not a target.
- `fatigue` takes `loading` (`bending`, the default, or `axial`). `bearing_select` limits the axial load
  to C0/4 in the 60 series and in bores up to 12 mm, C0/2 otherwise.
- `gear_pair` adds the check `wear` for steel gears; other materials say that wear is not checked.
- `gear_pair` adds the checks `pinion_fatigue` and `gear_fatigue` for each steel gear (endurance strength of the
  tooth, Shigley Ex. 14-2) beside `pinion_bending` and `gear_bending`, which compare with yield strength; the
  results `contact_ratio` and `fewest_pinion_teeth`; and the failing check `interference` when standard 20 degree
  teeth dig into each other. `gear_check` takes `mate_teeth` and returns `contact_ratio` and `min_pinion_teeth`.

## Amendment 2026-12-24

- A study with `bolts` may give `contact.friction` ([worker_rpc.md](worker_rpc.md), "Friction between
  touching bodies") instead of `bolt_friction`, not both. The clamped faces then stick or slide as the
  friction law says, and the bolts carry in shear what friction does not. `bolts.friction` is `null`,
  `friction_available_n` is the friction limit solved, `friction_needed_n` the part of it in use
  against sliding, and a joint that slides fails with `slip_safety_factor` 1.
