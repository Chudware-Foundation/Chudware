# Guide: Cam

```text
CAM / MACHINING GUIDE — generate real CNC toolpaths + G-code from the part.

The CAM suite turns a part into a machining JOB: a tree of SETUPS (each a stock + work
coordinate system + machine/platform) holding OPERATIONS (toolpaths), driven by a tool
library and a material-aware feeds-&-speeds engine, posted to controller G-code.

TYPICAL LOOP
  1. cam_new_job("Bracket", post="grbl")            create the job (pick a post dialect). The job
     is bound to the current part (or part_doc_id=): cam_extract and cam_simulate's gouge check
     read THAT part even when another part becomes current later.
  2. cam_add_tool(number=1, type="endmill_flat", diameter=6, flutes=3)   build a tool library.
  3. cam_extract(kind="all")  OR  cam_extract(kind="stock"|"holes"|"pockets"|"section"|"mesh")
     pull stock bounds, a mesh, planar regions, and drill points FROM THE JOB'S PART, or from
     path= (STEP/IGES/BREP/STL or a .step+ document). A section whose outline does not close
     is an error, never a cut-off polygon.
     For drilling from +Z, use only holes with top_accessible=true. Group them by diameter
     and bottom Z (z - depth). The points list excludes blocked and tilted holes. Review
     tool reach, holder and fixture clearance separately. Reorient for other setups.
     For pocket2d/adaptive2d use kind="pockets", one operation per entry: regions=[entry],
     heights.bottom = the entry's z (its floor). A section's regions are the part's MATERIAL,
     so pocketing one would machine the part away.
  4. cam_add_setup(name="Op1", machine="mill3", stock=<from extract>, material="aluminum").
     material: a cam_materials() id (aluminum, steel_mild, carbon_fiber, g10, ...) or a registry
     alias of one (6061, CFRP, FR4); anything else is refused. has_coolant=: routers, lasers,
     plasma and waterjets have none by default, so no M8 is posted for them.
  5. cam_add_operation(setup_id, type=..., tool_number=..., geometry=<from extract>, ...).
        2.5D mill: face, contour2d, pocket2d (islands), slot, chamfer2d, bore2d, engrave, adaptive2d
        holes:     drill (cycle=drill|peck|chipbreak|tap|ream|bore|spot), thread_mill
        3D mill:   parallel3d, contour3d (waterline), scallop3d, pencil3d, pocket3d, adaptive_clear3d, radial3d, spiral_finish3d
        turning:   turn_face, turn_rough, turn_finish, turn_groove, turn_thread, turn_part, turn_drill
        cutting:   cut2d (laser/plasma/waterjet — kerf, pierce, lead in/out); probe
        4/5-axis:  rotary_wrap, rotary4, swarf, multiaxis_finish; any op on a tilted wcs (3+2);
                   drill with geometry.axes (see MULTI-AXIS below)
     heights={clearance,retract,top,bottom} are absolute Z in PART coordinates, like the stock
     and the extracted geometry (top face Z20, 8 mm pocket: top=20, bottom=12). The setup's
     wcs={"origin":[x,y,z]} only says which part point the posted program calls zero.
     Feeds/speeds resolve automatically from the material + tool; override any of rpm/feed/
     plunge/stepover/stepdown on the op to pin it.
     PARAMETER NAMES: cam_op_types() lists every parameter (common_params) and each type's own
     (specific_params, e.g. bore2d diameter); any other name is refused with the valid ones
     (plunge_feed -> plunge, helix_radius -> ramp.diameter). Key ones:
       comp_side   outside | inside | on. outside keeps the region: its outer boundary is cut
                   outside it and its holes inside them (left/right = outside/inside).
       lead_in/out {type: arc|line|tangent|none, radius, length}, "none", 0/false, or a number
                   (arc radius). Leads sit on the waste side; in holes they shrink to fit.
       ramp        {type: helix|zigzag|plunge, angle, diameter}. pocket2d's helix diameter is
                   clamped to fit (a 2.2 mm hole with a 2 mm tool gets a 0.1 mm helix).
       bore2d      diameter (or geometry.holes [{x,y,dia}] from cam_extract kind="holes"):
                   helical descent, then full circles out to the diameter.
  6. cam_generate()    build the toolpaths (per setup / op).
  7. cam_simulate()    material-removal sim: removed/remaining volume, gouge + rapid-collision
                       checks, estimated cycle time.
  8. cam_post("fanuc") emit the NC program; cam_setup_sheet() for the operator sheet (rpm and
                       feed per operation).
  9. Audit: cam_audit — modal parse, envelope, feeds, tool and round-trip checks; ship only ok:true.
     It audits the current CAM job by default (doc_id is a CAM job id, never a part id).
  cam_post, cam_simulate, cam_audit and the setup sheet share one time estimate (moves, tool
  changes, spindle spin-up dwells). GRBL: posts T<n>, G4 P3 after spindle start, and M5 + M0 to
  pause for a manual change between tools.

FEEDS & SPEEDS ADVISOR (table-driven, aicad.calc/1 contract)
  Before cam_add_operation, call feeds_speeds() to get a recommended envelope:
    feeds_speeds("alu_6061", "endmill_flat", 10.0, "roughing")
    → {schema:"aicad.calc/1", answer:{rpm:{min,mid,max}, feed:{min,mid,max},
       stepdown:{min,mid,max}, stepover:{min,mid,max}, chipload, coolant, provenance}}
  After adding the op, call cam_check_feeds_envelope() to flag risky values:
    cam_check_feeds_envelope("alu_6061", "endmill_flat", 10.0, "roughing", rpm=50000)
    → {schema:"aicad.advisory/1", items:[{severity:"hint", candidate_fixes:[clamped_values]}]}
  For tap operations, get the drill size first:
    tap_drill("M6x1.0")  → {answer:{tap_drill_mm:5.0, pct_thread:75}}
    tap_drill("1/4-20")  → {answer:{tap_drill_mm:5.1, ...}}
  Supported tool_types: endmill_flat, endmill_ball, drill, tap, face_mill.
  Supported operations: roughing, finishing, slotting, drilling.
  Materials: every cam_materials() id and its registry aliases. Hand-tuned rows exist for
             alu_6061, steel_1018, steel_304_stainless, ti_6al4v, abs, pla, nylon_pa12,
             cast_iron_gray, inconel_718, carbon_fiber_cfrp, g10_fr4; other ids get ranges
             derived from their CuttingDB entry (noted in the result).

MULTI-AXIS (mill4 / mill5 setups)
  Machine: cam_add_setup(machine_profile="trunnion_5ax"|"vmc_4th_a") or pass kinematics=
    {type: table_table|head_table|head_head, primary:{letter,direction,point,min_deg,max_deg,
    continuous}, secondary:{...} (omit on a 4th axis), tcp}. Rotary centres matter for joint
    output: table axis points are program coordinates, head axis points are relative to the
    spindle gauge point.
  3+2: give an op params.wcs={"origin":[x,y,z],"z_dir":[i,j,k],"x_dir":[...]} whose z_dir is the
    tool axis. Its regions/contours and heights are read IN THAT PLANE (top=0 is the plane,
    bottom=-depth); meshes and drill points stay in part coordinates.
  5-axis drilling: drill with geometry.points + geometry.axes (one unit axis per hole, pointing
    out of the material); heights are measured along each hole axis from its point.
  rotary_wrap: 2D contours on the unrolled cylinder (x along part X, y = arc length at
    extra.wrap_radius); heights radial from that surface.
  rotary4: mesh machined about part X; extra.strategy finish|rough (extra.stock_radius),
    extra.pattern lines|spiral; stepover sets the angular step.
  swarf: geometry.rails [{bottom:[...], top:[...]}] (matching points = wall rulings);
    comp_side left|right of travel; explicit stepdown splits tall walls.
  multiaxis_finish: ball mill over a mesh; extra.axis_mode normal|toward_point|away_from_point|
    fixed (+ lead_deg, axis_point, axis, max_tilt_deg). Shank/holder contact tilts the axis
    toward +Z; unreachable points are skipped and reported.
  Post: fanuc (G43.4 TCP, G68.2/G53.1 for 3+2), haas (G234), linuxcnc/mach3/centroid/siemens
    (joint positions + G93); cam_post(multiaxis_mode=tcp|machine|plane) overrides. The post lifts
    Z (safe retract) before every reorientation and zeroes the rotaries before 3-axis ops.
    cam_audit reads A/B/C, G93, G68.2 and TCP back to tool-tip positions and checks rotary travel.
    The material-removal sim approximates tilted tools; trust the audit for limits.

PLATFORMS: 3-axis mill, router, 4/5-axis (3+2 and simultaneous), lathe / mill-turn, laser,
plasma, waterjet.
POSTS: grbl, linuxcnc, fanuc, haas, mach3, marlin (laser), siemens (840D), centroid/tormach —
  fully data-driven (cam_post_dialects() lists them); per-controller canned cycles, arc IJK/R,
  work offsets, tool changes, coolant, laser power gating.
REFERENCE: cam_post_dialects(), cam_materials() (cutting-data DB), cam_tool_types(), cam_op_types(),
           feeds_speeds(), cam_check_feeds_envelope(), tap_drill().
Address geometry the same plain-English way as modeling — extract regions/holes/sections from the
part, don't hand-type coordinates unless you must.
```

