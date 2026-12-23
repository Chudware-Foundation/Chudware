# Guide: Industrial

```text
INDUSTRIAL — pressure vessels, duct systems, skids and pipe racks

Tools: vessel_size / duct_size / piping_route ... (cad_guide('piping')) /
       struct_analyze / struct_check / struct_estimate / add_features
       (weld_member frames) / run_pipe_flow / run_fea_static + fea_linearize

UNITS: mm for geometry, kPa GAUGE for pressure, degC, m3/s for air/fluid flow,
  m for duct segment lengths, Pa for duct pressure drops.

PRESSURE VESSELS — vessel_size(inner_diameter_mm, design_pressure_kpa,
  tan_tan_length_mm=None | volume_m3=None, design_temp_c=40, material='SA-516-70'
  (also SA-240-304, SA-240-316, SA-285-C), corrosion_allowance_mm=3,
  joint_efficiency=0.85, head_type='ellipsoidal_2_1'|'hemispherical'|
  'torispherical', fluid_density_kgm3=1000, fill_fraction=0.8,
  orientation='vertical'|'horizontal', external_pressure_kpa=0,
  external_code='VIII-1', factor_b_chart=None,
  stiffener_spacing_mm=None, yield_mpa=None, elastic_modulus_mpa=None,
  nozzles=None, doc_id=None, name=None)
  ASME VIII-1: shell UG-27(c)(1) t = PR/(SE-0.6P), heads UG-32; nominal
  thickness rounded up to standard plate. Returns shell/heads t_required_mm,
  t_nominal_mm, mawp_kpa, head depth_mm, hydrotest_kpa (UG-99(b)), volume_m3,
  tan_tan_length_mm and empty/operating/full-of-water masses.
  VACUUM / EXTERNAL PRESSURE: external_pressure_kpa (full vacuum 101.3) upsizes
  shell and heads by VIII-1 UG-28 / UG-33 (external_code='VIII-1', default) or
  the VIII-2 4.4 buckling rules ('VIII-2'). UG-28 factor A is computed; factor
  B is the chart's straight line B = A*E/2 while A*E <= 0.55*Sy. Past that it
  refuses (external_pressure_needs_factor_b_chart) until you pass
  factor_b_chart=[[A, B_mpa], ...] read from the II-D Subpart 3 chart for the
  material and temperature; never invent chart points.
  The shell spans stiffener_spacing_mm between rings (default tan-tan + 1/3 of
  each head depth). Room-temperature yield/modulus are built in to 40 degC;
  hotter, pass yield_mpa (II-D Y-1) and elastic_modulus_mpa (TM-1). Read
  external.shell/heads allowable_kpa and mawp_external_kpa.
  NOZZLES: nozzles=[{outside_diameter_mm, wall_mm, location='shell'|'head',
  pad_outside_diameter_mm, pad_thickness_mm, nozzle_weld_leg_mm,
  pad_weld_leg_mm, mill_undertolerance (0.125 for pipe), material, name}]
  -> UG-37 area replacement (A vs A1+A2+A41+A42+A5) and the UG-45 neck check
  per nozzle, and with external pressure the UG-37(d)(1) half-area check
  (nozzles[].external); a bare nozzle that falls short gets suggested_pad. Large
  openings (UG-36(b)(1)) are flagged for Appendix 1-7, not evaluated.
  Then MODEL it: revolve the shell+head profile at the returned thicknesses
  (cad_guide('overview')), add nozzles, and route piping to the nozzle faces
  with piping_route(doc_id=..., ignore_bodies=[<vessel body>]).
  VERIFY BY FEA (design by analysis, VIII-2 Part 5): model a symmetric slice
  (quarter/eighth) so the wall meshes with several elements through it, hold
  the cut planes with symmetry fixtures {faces:[q], dofs:[axis]} (0=x, 1=y,
  2=z; the plane's normal axis), put the design pressure on the inside faces
  (pressure in MPa, + = internal), e.g. loads=[{faces:[{of:'face',
  surf:'cylinder',pick:'inner'},{of:'face',surf:'sphere',pick:'inner'}],
  pressure:1.5}] (query_geometry first; check reactions.applied_force_n is
  P x projected area), and pass vtu_path. Then
  fea_linearize(start_mm, end_mm, allowable_mpa=S, category=...) along a line
  straight through the wall: general_primary away from discontinuities
  (Pm <= S), local_primary at nozzle/head junctions (PL <= 1.5S), and
  primary_plus_secondary for the 0-to-P range (<= SPS). Take S from
  vessel_size material.allowable_mpa.

DUCTS — duct_size(segments=[{id, parent=None, airflow_m3s, length_m,
  k_fittings=0, shape='round'|'rect', aspect_ratio=2}, ...],
  method='equal_friction', friction_pa_per_m=1.0, max_velocity_ms=10,
  air_temp_c=20, roughness_mm=0.09, altitude_m=None, pressure_kpa=None,
  doc_id=None, name=None)
  Sea-level air unless altitude_m or pressure_kpa (absolute) is given: ask for
  the site's altitude above about 300 m.
  Segments form a tree through `parent` (the fan end has none). Standard round
  sizes, Huebscher equivalent diameter for rectangular ducts, Colebrook/
  Clamond friction. Returns per-segment size, velocity, Reynolds, friction and
  fitting dP, the critical_path and fan_static_pa (size the fan from it).

SKIDS, PIPE RACKS, SUPPORTS — structural frames:
  geometry: sketch member centrelines, then add_features with a weld_member op
  (real stock profile, miter/butt/cope; cad_skill('weldment-frame')).
  analysis: build an aicad.structure/1 doc (part_place(domain='section') for
  AISC sections) carrying the pipe/vessel operating loads and self weight, then
  struct_check(doc_path) to find members that fail (it cannot pass a beam: see
  cad_guide('structural')) and struct_analyze for raw
  member forces; struct_estimate for a rate-table budget. Pipe support spacing
  comes from piping_spec_check support_span_m — place supports at or inside it.

PERSISTENCE: doc_id + name on vessel_size / duct_size persist a `vessel` /
  `duct_system` study in that doc (saved into the .step+ by save_part).
  Decision procedure: cad_skill('piping-design').
```

