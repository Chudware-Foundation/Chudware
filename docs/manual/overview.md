# Overview

```text
Chudware OPERATION INDEX (C++ parametric engine). The full compendium is paged:
  cad_guide('ops_workflow')  workflow, render/measure/save/export discipline, primitive
                             placement, geometry query grammar (~19 KB)
  cad_guide('ops_features')  every add_feature family with params/refs (~25 KB)
  cad_guide('ops_sketch')    sketch ops, edit_feature, worked examples (~12 KB)
  cad_guide('ops_vocab')     the live engine vocabulary printed below
  cad_guide('ops_full')      all of the above in one reply (~60 KB, may exceed a client limit)
  cad_guide('add_features')  the complete mutation reference (batch shapes, replies)

LOOP: new_part(name) -> add_features([{"op":"add_feature","feature":{...}}, ...]) ->
render_part() -> measure_part()/query_geometry() -> simulate -> export_part()/make_drawing().
Units mm and degrees; dimensions are {"value":n,"expr":null}; "$N" names op N of the SAME call,
"fN" a feature from get_part.

FEATURE TOPICS (cad_guide(<name>)):
  primitives (box, cylinder, sphere, cone, torus) | sketch, planes, regions |
  extrude, revolve, loft, sweep, helix, rib, split | fillet, chamfer, shell |
  hole, thread, pattern, mirror, transform | sheetmetal, sm_relief, weldment (weld_member),
  surfacing | text, airfoil, hardware | material | assembly, asm_edit_component.
  draft and standard_part are covered in cad_guide('ops_features').

PITFALLS (details in the topics above):
  - Primitives are CENTRED on `at`; centered:false puts a box corner / cylinder base at `at`.
    A boss fuses into every body it touches; mode:"cut" subtracts from the CURRENT (last
    built) body only. params.body:"f3" picks the one body to cut or to join; merge:false
    keeps a separate body. A boss that adds no material or a cut that removes none is refused.
  - plane.top/front/right pass through the origin; normals +Z / -Y / +X. A sketch `offset`
    and a blind extrude run along that normal (plane.front goes toward -Y).
  - An extrude can also take flat faces of the body as its profile, holes included:
    refs.profile=[{"of":"face","side":"top"}]. It grows away from the face; mode:"cut" goes into
    the body. Several faces must share one plane; a curved face is refused.
  - A blind cut starts along the sketch normal; params.flip:true reverses it. Without flip,
    the engine retries the other direction only when the first removes no material.
  - Region centroid picks choose one closed-loop region, voids included: omit centroid for
    tubes/washers (cad_guide('regions')).
  - transform targets body:"fN" (or "$N" in the same call), never b1..bN ids or refs.body.
  - {"op":"set_material","key":"alu_6061"} takes a registry key string or null to clear.
    For mass_g or other custom materials, build the solid first, then call standalone
    set_material(material={...}, doc_id=...) as shown in cad_guide('material').
  - Mesh exports report validation_stages; a non-manifold edge is refused by every mesh
    format, naming the features that meet there; fix the model there
    (cad_guide('ops_workflow')).


ENGINE VOCABULARY (live from the engine's doc_list_ops)
ops (field op=…): add_feature, edit_feature, scad_convert, delete_feature, simplify_history, reorder_feature, set_suppressed, set_folder, rename, set_units, set_material, set_appearance, set_rollback, eq_set, eq_delete, sketch_add_entity, sketch_add_constraint, sketch_edit_entity, sketch_delete_entity, sketch_delete_constraint, sketch_set_dim, sketch_toggle_construction, sketch_convert, sketch_fully_define, sketch_break_external_ref, sketch_trim, sketch_extend, sketch_offset, sketch_fillet, sketch_chamfer, sketch_mirror_entities, sketch_pattern_entities, sketch_move, sketch_rotate, asm_insert_component, asm_edit_component, asm_delete_component, asm_add_mate, asm_edit_mate, asm_delete_mate, asm_set_explode, asm_explode_step, asm_explode_auto, copy_feature, paste_feature, paste_feature_as_derived, sketch_paste_entities, sketch3d_add_entities, sketch3d_add_constraints, sketch3d_add_external_ref
feature types (ONLY under op=add_feature): asm_circular_pattern, asm_linear_pattern, axis, bolt_circle, boolean, box, chamfer, circular_pattern, cone, csys, cylinder, draft, extrude, fillet, heal, helix, hole, import, linear_pattern, loft, mirror, plane, point, refine, revolve, rib, scad, script, shell, sketch, sketch3d, sm_base_flange, sm_edge_flange, sm_flat_pattern, sm_hem, sm_jog, sphere, split, standard_part, surf_boundary, surf_delete_face, surf_extrude, surf_fill, surf_knit, surf_loft, surf_offset, surf_planar, surf_replace_face, surf_revolve, surf_ruled, surf_sweep, surf_thicken, surf_trim, surf_untrim, sweep, text, thread, torus, transform, weld_end_cap, weld_gusset, weld_member
PARAM KEYS each feature type reads — any other params key is refused with this list (a ref slot name is also accepted in params):
  asm_circular_pattern: angle, count, equal_spacing, suppressed
  asm_linear_pattern: count1, spacing1, suppressed
  axis: method, suppressed
  bolt_circle: body, bolt, bolt_circle_d, bore, bore_dia, bore_diameter, bore_radius, cbore_d, cbore_depth, count, csink_angle, csink_d, d, depth, dia, diameter, end, fastener, hole_dia, hole_diameter, pcd, r, radius, screw, size, standard, start_angle, style, suppressed, tap, thread, world_center
  boolean: a, b, keep_tools, op, suppressed
  box: at, at_offset, axis, axis_dir, body, centered, height, length, merge, mode, redundant, suppressed, width
  chamfer: angle, body, dir, distance, hem_type, length, length2, suppressed, type
  circular_pattern: angle, axis_dir, axis_pt, count, equal_spacing, seed, suppressed
  cone: at, at_offset, axis, axis_dir, body, centered, height, merge, mode, r1, r2, redundant, suppressed
  csys: suppressed
  cylinder: at, at_offset, axis, axis_dir, body, centered, height, merge, mode, radius, redundant, suppressed
  draft: angle, body, mode, plane_normal, plane_point, pull_dir, suppressed
  extrude: body, depth, depth2, dir, draft, draft_outward, end, end2, end2_offset, end_offset, flip, merge, mid_plane, mode, offset, offset2, one_sided, start, start_offset, suppressed, thin, thin_side, thin_thickness
  fillet: body, dir, exact, hem_type, radius, radius2, suppressed, type
  heal: body, fix_orientation, fix_small_edges, max_volume_change_pct, rebuild_fuzzy_mm, rebuild_solid, sew_tolerance_mm, suppressed, tolerance, unify_faces
  helix: ccw, height, pitch, pitch_table, radius, shape, spiral, start_angle, start_radius, suppressed, taper, turns
  hole: body, bolt, bore, bore_dia, bore_diameter, bore_radius, cbore_d, cbore_depth, csink_angle, csink_d, d, depth, dia, diameter, dx, dy, end, fastener, hole_dia, hole_diameter, nx, ny, r, radius, screw, size, standard, style, suppressed, tap, thread, tip_angle, world_points
  import: as_solid, editable_as, embedded_bodies, embedded_body_names, embedded_brep, exclude_bodies, format, import_fidelity, keep_bodies, original_name, source_path, source_units, suppressed, vendor_part_number, vendor_product_url, vendor_supplier
  linear_pattern: count1, count2, seed, spacing1, spacing2, suppressed
  loft: body, merge, mode, ruled, suppressed, tangency_end, tangency_start
  mirror: body, merge, plane_normal, plane_point, seed, suppressed
  plane: angle, flip, fraction, method, normal, offset, origin, suppressed, t, x_dir
  point: body, coordinate, fraction, method, other, suppressed, t, uv, x, y, z
  refine: body, suppressed
  revolve: angle, angle2, axis_dir, axis_pt, body, dir2, end, flip, merge, mode, suppressed, thin, thin_side, thin_thickness
  rib: body, draft, flip, side, suppressed, thickness
  scad: files, mm_per_source_unit, native_projection, parameter_schema, parameters, source, suppressed
  script: code, suppressed
  shell: body, outward, suppressed, thickness
  sketch: auto_define, constraints, entities, external_refs, offset, suppressed
  sketch3d: constraints, entities, external_refs, suppressed
  sm_base_flange: default_bend_radius, k_factor, suppressed, thickness
  sm_edge_flange: angle, flip, k_factor, length, position, radius, suppressed
  sm_flat_pattern: suppressed
  sm_hem: flip, hem_type, k_factor, length, radius, suppressed, type
  sm_jog: angle, flip, k_factor, length, offset, position, radius, suppressed
  sphere: at, at_offset, axis, axis_dir, body, centered, merge, mode, radius, redundant, suppressed
  split: keep, suppressed
  standard_part: L, bore, designation, family, kind, length, length_mm, options, size, suppressed, thread, type
  surf_boundary: continuity, suppressed
  surf_delete_face: body, suppressed
  surf_extrude: depth, end, flip, suppressed
  surf_fill: continuity, suppressed
  surf_knit: suppressed
  surf_loft: ruled, suppressed
  surf_offset: body, distance, suppressed
  surf_planar: suppressed
  surf_replace_face: body, suppressed
  surf_revolve: angle, axis_dir, axis_pt, suppressed
  surf_ruled: suppressed
  surf_sweep: suppressed
  surf_thicken: flip, side, suppressed, thickness
  surf_trim: keep, suppressed
  surf_untrim: body, suppressed
  sweep: body, merge, mode, orientation, suppressed, twist_degrees, twist_turns
  text: body, depth, face, font, halign, height, mode, offset, size, string, suppressed, text, valign, value
  thread: body, custom_size, draft, face, flip, flip_direction, form, from, full_length, handedness, length, major_dia, mode, pitch, preview, profile, reverse, size, start, start_ref, starts, style, suppressed, turns
  torus: at, at_offset, axis, axis_dir, body, centered, major_r, merge, minor_r, mode, redundant, suppressed
  transform: angle, axis, body, copy, pivot, rotate, suppressed, translate
  weld_end_cap: hem_type, offset, overhang, suppressed, thickness, type
  weld_gusset: d1, d2, hem_type, location, offset, suppressed, thickness, type
  weld_member: angle, h, joint, justify, leg, od, profile, size, suppressed, tf, thickness, trim_corners, tw, w
```

