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
  2. cam_library_search("flat", diameter=6) -> cam_library_apply("endmill_flat_6")   pick tools
     from the machining library (below); cam_add_tool(number=1, type="endmill_flat",
     diameter=6, flutes=3) only for a tool the library does not have.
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
     geometry={"extract": "mesh"} or {"extract": {"kind": "section", "z": 5}} (mesh|section|
     profile|walls) reads it from the job's part in full. Every 3D op needs that for its mesh:
     a cam_extract reply is cut at the result limit, and a cut-off mesh is refused.
        2.5D mill: face, contour2d, pocket2d (islands), slot, chamfer2d, bore2d, engrave, adaptive2d
        holes:     drill (cycle=drill|peck|chipbreak|tap|ream|bore|spot), thread_mill
        3D mill:   parallel3d, contour3d (waterline), scallop3d, pencil3d, pocket3d, adaptive_clear3d, radial3d, spiral_finish3d
        turning:   turn_face, turn_rough, turn_finish, turn_groove, turn_thread, turn_part, turn_drill
        cutting:   cut2d (laser/plasma/waterjet — kerf, pierce, lead in/out; see SHEET CUTTING); probe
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
       vcarve      engrave with a vbit (tip_angle set): extra={"vcarve": 1} carves the closed
                   geometry.regions along their medial axis, deeper where they are wider;
                   areas wider than the bit reaches stay at that depth (pocket2d their floors).
     3D finishing ops touch the mesh exactly (no gouge); stock_to_leave offsets the cutter.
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
    extra.wrap_radius); heights radial from that surface. cam_extract(kind='wrap') reads both
    off the part's largest cylinder about X.
  rotary4: mesh machined about part X; extra.strategy finish|rough (extra.stock_radius),
    extra.pattern lines|spiral; stepover sets the angular step.
  swarf: geometry.rails [{bottom:[...], top:[...]}] (matching points = wall rulings);
    comp_side left|right of travel; explicit stepdown splits tall walls. cam_extract(kind='walls')
    gives the rails of a part's slanted walls (cut them with comp_side='left').
  multiaxis_finish: ball mill over a mesh; extra.axis_mode normal|toward_point|away_from_point|
    fixed (+ lead_deg, axis_point, axis, max_tilt_deg). Shank/holder contact tilts the axis
    toward +Z; unreachable points are skipped and reported.
  Post: fanuc (G43.4 TCP, G68.2/G53.1 for 3+2), haas (G234), linuxcnc/mach3/centroid/siemens
    (joint positions + G93); cam_post(multiaxis_mode=tcp|machine|plane) overrides. The post lifts
    Z (safe retract) before every reorientation and zeroes the rotaries before 3-axis ops.
    cam_audit reads A/B/C, G93, G68.2 and TCP back to tool-tip positions and checks rotary travel.
    The material-removal sim approximates tilted tools; trust the audit for limits.

SHEET CUTTING (laser / plasma / waterjet, 2D/2.5D)
  1. cam_nest(sheets=[{width,height,quantity}], parts=[{id, contours:[outline, holes...], quantity}]
     or contours=[...flat list...], spacing>=kerf, margin=edge gap, rotation_step_deg=90,
     allow_mirror, part_in_part=true) — true-shape no-fit-polygon nesting, deterministic.
     Reply: placements, per-sheet utilization / used bbox / remnant (reusable area right of the
     parts), unplaced with reasons (nest_part_larger_than_sheet | nest_sheets_exhausted).
     add_cut_ops=True adds one cut2d op per sheet to the current job (op_params merges fields).
  2. cut2d on a laser/plasma/waterjet setup: geometry {contours, open_paths?}. comp_side "left"
     = kerf outside outlines and inside holes per contour (open paths cut on the line; "right"
     when the top-level loops are openings; "on" = no kerf). Order is automatic: marking pass,
     then part by part (nearest neighbour), parts-in-holes and holes before their outline;
     climb keeps the part on the right (outlines CW, holes CCW). Lead-ins go on a long straight
     side or part corner, are checked against the material and shrink / switch to a centre
     pierce (small holes) when they do not fit. Travel runs at heights.retract and rises to
     clearance over already cut loops (extra.travel="clearance" always rises).
     extra: small_hole_diameter + small_hole_feed_scale (plasma default 32 mm at 0.6),
     corner_feed_scale + corner_angle_deg + corner_slow_distance, overcut (mm),
     microjoint_count + microjoint_width (bridges on outlines; plasma/waterjet re-pierce),
     pierce_clearance, etch_open_paths + etch_feed + mark_power (marking pass on open paths),
     plasma_material (QtPlasmaC M190 material number).
  3. Posts for heads: grbl_laser (M4 dynamic power, no Z), qtplasmac (M3 $0 S1 / M5 $0, scribe
     $1 for marking, controller pierce/THC, no Z), mach3_plasma (M3/M5, Z pierce/cut heights,
     G4 pierce dwell), waterjet (M3/M5 jet + M8/M9 abrasive); cam_post options.overrides may
     set torch_on/torch_off/mark_on/mark_off (a newline separates blocks), power_max, head_z.
     A head dialect refuses a machine of another process.

MACHINING LIBRARY (aicad.cam_library/1 — persists across jobs)
  A shipped read-only starter library (metric end mills, ball/bull mills, DIN 338 drills incl. tap
  drills, spot/centre drills, taps M3-M12, chamfer mills/V-bits, face mill, thread mills, reamers,
  CNMG/DNMG/VNMG turning inserts, grooving/threading/parting, boring bars, a laser head, a plasma
  torch with 30-105 A consumables, a waterjet head, ER/Weldon/arbor holders, operation templates)
  plus the user's own library. A user entry with a starter id overrides it.
    cam_library_search(query="ball", diameter=6)      words + kind/type/diameter/material filters
    cam_library_search(kind="template", material="steel_mild")
                                                       material= keeps entries with their own
                                                       cutting data; most starter tools have none
                                                       (feeds come from the cutting database), so
                                                       search tools without it
    cam_library_get("insert_cnmg_120408")             full record (insert ISO fields, nose radius)
    cam_library_apply("endmill_flat_6")                copy into the job (holder + cutting data);
                                                       identical job tools are reused
    cam_library_apply("adaptive_rough_6", kind="template", operation={"geometry": {...},
                      "heights": {...}})               adds the op + its tool, feeds resolved for
                                                       the setup material from the template
    cam_library_apply("plasma_cut_profile", kind="template", consumable="65A")   kerf + heights
    cam_library_apply("haas_vf2", kind="machine")      setup machine + post dialect
    cam_library_apply("er32_collet_chuck", kind="holder", number=5)
    cam_library_save({"name": "Shop 6mm 4FL", "tool": {"type": "endmill_flat", "diameter": 6,
                      "flutes": 4}, "cutting_data": {"aluminum": {"vc": 280, "fz": 0.05}}})
  MACHINE PROFILES (kind="machine"): starter machines with real travel, rates and posts —
  Shapeoko 3 Standard/XL/XXL (belt, Z-Plus, HDZ), Shapeoko Pro/4/5, Nomad 3, X-Carve, X-Carve
  Pro, Onefinity, LongMill, Avid PRO4848, Genmitsu, Tormach PCNC, Haas VF-2 + HRT210 (4th A),
  Haas UMC-500/750/1000 (table-table B/C, G234), a head-head gantry, Langmuir CrossFire. Every
  one says verified=false: starting values, measure before trusting travel or rapids.
    cam_library_search(kind="machine", query="shapeoko")
    cam_library_get("shapeoko3_xl_hdz", kind="machine", head="plasma_torch")
                                                       fitted machine, post_dialect, fit warnings
    cam_add_setup(machine_profile="shapeoko3_xl_hdz", machine_head="vfd_80mm")
                                                       setup machine + set_post (+ overrides)
    cam_library_apply("haas_umc750", kind="machine")   same for an existing job setup
  STOCKS (kind="stock"): reusable blanks, bars and allowances.
    cam_library_save({"kind": "stock", "name": "6061 plate 120x80x25", "stock": {"type": "box",
                      "min": [-60, -40, -25], "max": [60, 40, 0], "material": "aluminum"}})
    cam_library_save({"kind": "stock", "name": "Router allowance", "stock": {"type": "box_offset",
                      "off_xy": 5, "off_ztop": 0.5, "material": "wood_soft"}})
    cam_library_apply("router_allowance", kind="stock", setup_id="s1")
                                                       an allowance is sized around the setup's
                                                       part (its current part + allowance stock)
  Types: box, box_offset (allowance around the part), cylinder (bar: base, radius, height),
  cylinder_offset. from_solid is per job and is not saved. Job tools and stocks are checked on
  every add/update: diameter > 0, corner radius 0..d/2, tip angle 0..<180, no negative lengths,
  flute/shoulder no longer than the tool (invalid_tool); a box needs max > min on every axis, a
  cylinder radius and height > 0, allowances >= 0 (invalid_stock).
  Toolheads: heads=[{id, label, type: spindle|router|laser|plasma|waterjet, ...fields it changes
  (min_rpm, max_rpm, speed_dial, post, kerf, coolant, post_overrides)}], default_head. A laser/
  plasma head turns the machine into that kind with its cut-head post (grbl_laser, grbl_plasma,
  firecontrol, ...). A router head with speed_dial=[[dial, rpm], ...] makes the post round the
  rpm to a dial setting and stop with "set the router speed dial to N" before the spindle starts.
  Your own machine: cam_library_save({"kind": "machine", "name": "My Shapeoko",
      "based_on": "shapeoko3_xl_hdz", "max_rpm": 24000, "heads": [{"id": "my_plasma",
      "type": "plasma", "post": "grbl_plasma", "kerf": 1.5}],
      "post_overrides": {"ihs": "G38.2 Z-60 F600\nG92 Z0"}})
    based_on copies every field you leave out; the save stores the whole machine. post_overrides
    sets any post setting (cam_post_dialects() lists them: max_line, dwell_seconds, first_line,
    program_trailer, ihs, thc_on/thc_off, tool_change, coolant_mist, ...); unknown keys are
    refused. The save is refused when the post cannot drive the machine (lathe/mill, cut head
    vs spindle, laser post on a plasma) and warns when a 4/5-axis machine has no rotary output.
  Router controllers: grbl (stock Grbl 1.1: no M6/G43/canned cycles/cutter comp, no M7, 80-char
  lines), carbide_motion, grblhal, fluidnc, masso (G4 in ms), uccnc, centroid, linuxcnc.
  Plasma: grbl_plasma (M3/M5 torch), firecontrol (FireControl: (v1.6-af) header, G38.2 IHS,
  H1/H0 THC, (PS<feed>) trailer), qtplasmac, mach3_plasma.
  cutting_data keys: a cam_materials() id, its group (nonferrous, steel, stainless, cast_iron,
  titanium, plastic, wood, composite, hardened) or "default"; fields vc (m/min) | sfm, fz, fpr
  (mm/rev, drills/turning), stepover, stepdown, feed (mm/min, 2D heads). They win over the
  cutting-data DB when feeds resolve.
  Bring existing libraries: cam_library_import(path) reads Fusion 360 (.json/.tools), LinuxCNC
  (.tbl, units="inch" for inch tables), FreeCAD (.fctb/.fctl) and chudware JSON; save=False
  previews. cam_library_export(path, format=...) writes the same formats. Unmappable fields
  come back as warnings — read them; nothing is guessed silently.

SHEET METAL (laser / plasma / waterjet blank + press brake)
  cam_sheet_metal(process="laser"|"plasma"|"waterjet", etch_bends=False)
     Develops the current sheet-metal part's flat pattern (its Flatten feature, or one
     developed from a copy of the history; the part is not changed) into closed contours
     (outline CCW, holes CW, mm, sheet on Z=0..thickness) and bend lines (up/down, angle,
     inner radius, allowance, deduction, k-factor), and adds a cutting setup: sheet stock
     = blank bbox + margin, holes cut inside-compensated, then the outline outside-
     compensated, then an optional low-power bend-line etch. Then cam_generate -> cam_post.
     A job it creates posts with the process's cut-head dialect (grbl_laser, mach3_plasma,
     waterjet); cam_post(dialect=...) picks another controller. A milling dialect on a cut
     head posts with a post_dialect_not_cut_head warning.
     The contours also feed any cut2d op or a nesting call.
  cam_bend_plan(die={"v_opening": 16}, press={"max_force_kn": 1000})
     Press-brake sequence: short flanges first, fewer flips, each step checked for flange
     collisions with the punch, holder, die and lower beam in 2D cross section; per step the
     orientation (which flat face faces the punch), back-gauge distance + direction, flange
     lengths and the air-bend force F = 1.33*UTS*L*T^2/V. V defaults to a standard size in
     6..12 x thickness matching the inner radius (air-bend radius ~0.16 V). `refused` lists
     bends that cannot be made with a reason: flange < min_flange_factor*V (default 0.7),
     angle sharper than the punch/die, a collision in every order, force above the press.
     A refused bend needs other tooling (smaller V, gooseneck punch, acute/hemming set).

TURNING (machine="lathe"; post with linuxcnc_lathe | fanuc_lathe | haas_lathe)
  Profiles are geometry.profile = [[z, radius], ...] (cam_extract(kind="profile")); a third value
  is a DXF bulge (tan(sweep/4), + = counter-clockwise with +Z right, +X up) for arcs. X posts as
  a diameter. Tools: corner_radius = nose radius, tip_angle = insert included angle (80 C, 55 D,
  35 V), lead_angle (default 95); grooving/parting tool diameter = insert width.
  Setup workholding={"kind":"three_jaw_chuck","body_face_z":..,"jaw_length":..,"tailstock":..,
  "tailstock_z":..,"tailstock_radius":..} refuses paths into the jaws or tailstock centre.
  turn_rough   OD, or ID with id_op=true (+ extra.bore_radius or geometry.stock_profile); pockets
               and undercuts are entered down their walls; what the insert cannot dive into is LEFT
               and named in the warnings (use back_turn=true, a sharper insert or a groove op).
               stepdown, stock_to_leave, stock_to_leave_axial. cycle="canned" posts G71 (+G70 when
               finish_passes>0) on fanuc_lathe/haas_lathe; long-hand elsewhere.
  turn_finish  nose radius compensated in CAM; comp_in_control=true posts G41/G42 on the profile.
               Refused (with the Z range) where the insert cannot follow the profile.
  turn_face    heights.top -> heights.bottom, crosses centre by the nose radius.
  turn_groove  geometry.grooves=[{z_lo,z_hi,bottom_r,top_r?}] (OD, ID with id_op) or
               [{face:true,r_in,r_out,z_bottom,z_top?}]; wide grooves get overlapping plunges;
               chamfer / finish_passes>0 add a finish pass; infeed = peck depth.
  turn_thread  thread_pitch, thread_depth (default ISO), infeed (first cut), infeed_mode
               constant_area|constant_depth, infeed_angle (flank, e.g. 29.5), thread_starts,
               thread_taper, id_op, back_turn, finish_passes = spring passes. Fixed rpm only.
               Posts G76 (LinuxCNC one-line, Fanuc two-line, Haas one-line) or cycle="longhand"
               G32/G33.
  turn_part    points=[[z, final_r]] (insert's chuck-side corner), chamfer, slow_radius +
               slow_feed_scale (reduced feed near centre), peck.
  turn_drill   on centre: cycle=drill|peck|chipbreak (break_chip)|tap (tool thread_pitch; G33.1
               on LinuxCNC, G32 + M4 reversal on Fanuc/Haas).
PLATFORMS: 3-axis mill, router, 4/5-axis (3+2 and simultaneous), lathe / mill-turn, laser,
plasma, waterjet.
POSTS: grbl, carbide_motion, grblhal, fluidnc, masso, uccnc, linuxcnc, fanuc, haas, mach3,
  marlin (laser), siemens (840D), centroid/tormach, grbl_laser, grbl_plasma, firecontrol,
  qtplasmac, mach3_plasma, waterjet; lathes: linuxcnc_lathe, fanuc_lathe,
  haas_lathe — fully data-driven (cam_post_dialects() lists them); per-controller canned
  cycles, arc IJK/R, work offsets, tool changes, coolant, laser power gating, torch/jet gating.
REFERENCE: cam_post_dialects(), cam_materials() (cutting-data DB), cam_tool_types(), cam_op_types(),
           feeds_speeds(), cam_check_feeds_envelope(), tap_drill(), cam_library_search().
Address geometry the same plain-English way as modeling — extract regions/holes/sections from the
part, don't hand-type coordinates unless you must.
```

