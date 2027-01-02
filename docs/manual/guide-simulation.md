# Guide: Simulation

```text
SIMULATION GUIDE — FEA + CFD on the live part.

"Is it strong enough / will it hold / how far does it bend?" is answered by running FEA on
the part with real fixtures, loads and material, not by a hand calculation alone: the hand
calculation is the independent cross-check. If the user gives no load, state an assumed
load case (what, where, how big) and run it; refine the mesh or use run_fea_adaptive
before calling the result.

Faces for fixtures and loads are named with the SAME plain-English geometry queries you
build with: a bare side word ("bottom", "+z") or a full query ({"of":"face","side":"bottom",
"pick":"largest"}). Use query_geometry(...) first if unsure what faces a part has.

run_fea_static(fixtures, loads, material) — linear static stress.
  min_fos goes by stress alone. summary.buckling_load_factor says at how many times the load a perfect part buckles
  (null: far off), in run_fea_contact too. With the warning near_buckling judge the part by run_fea_buckling.
  With held_by_friction only friction keeps it straight: judge it by buckling_load_factor_without_friction or hold it against sliding.
  With the warning large_movement the part leaves the linear theory: summary.max_disp_large_movement_mm is how far it
  really moves, and reactions.supports[].stretch_force_n the pull on supports that the linear result lacks.
  summary.max_von_mises_large_movement_mpa is its real peak stress; min_fos counts the higher one.
  fixtures : list of face queries that are held fixed (encastre). e.g. ["bottom"].
             A symmetry plane or roller is {"faces": [query], "dofs": [axis]}: only those
             world axes (0=x, 1=y, 2=z) are held. A quarter model cut on x=0 and y=0 and
             floating in z needs a third dofs fixture to stop rigid motion (refused if not).
             dofs works in every structural study, with contact and plasticity too: a cut through
             parts that touch holds all of them. A cut model reports the forces of the piece that is
             modelled: a quarter model, a quarter of them. For frequencies and buckling solve the
             whole part: a cut misses the shapes in which its halves move unevenly.
             {"face": q, "stiffness_n_mm": 5e4} is a support that gives way: N/mm of the whole
             support, or [kx, ky, kz], spread evenly over the face, alone or with dofs. It works in
             every study but topology. Real mounts are never rigid: rigid fixtures give the
             highest frequency and buckling load. Take the stiffness from the mount's data sheet, a
             test, or force / movement of a static study of the bracket, and say which.
  loads    : list of dicts, each a face query plus a force or pressure:
               {"face": "top", "force": [0, 0, -500]}      # newtons, world XYZ
               {"face": "top", "pressure": 0.5}            # MPa, inward on the face
               {"face": "top", "force": [0, 0, -5], "at": [0, 40, 60]}  # acts at a point (mm)
                 off the face: the weight of a bolted-on part with its lever arm. "moment":
                 [mx,my,mz] (N*mm) adds a torque. Never work out force couples by hand.
  Check mesh_quality.pressure_area for each nonzero pressure. Compare mesh_area_mm2,
  coverage (mesh/CAD area, when available) and applied_force_n against the intended
  loaded region. Opposite normals cancel in the resultant. A warning above 2% area
  mismatch calls for checking the selection and refining the mesh. The solver leaves
  pressure unchanged. Even exact force balance can coexist with a missed patch.
  material : "steel" | "aluminum" | "titanium" | "stainless" | "brass" | "abs" | "pla"
             (or an explicit dict with E_mpa / nu / density_g_cm3 / yield_mpa).
  Returns max von-Mises stress (MPa), max displacement (mm), and the min factor of safety
  (yield / max stress). FoS above one is a result for the modeled load case and
  material under the solver's assumptions; assess the required margin, convergence
  and other failure modes before claiming adequacy.
  Static/contact mesh fill-guard refusal: use a smaller mesh_size_mm and, if necessary,
  lower min_size_mm (MCP sizes are millimetres; CLI -h values are metres). A retry may
  still be under-resolved; examine mesh quality and perform convergence checks.
  A closed_gap warning means the elements filled a gap the CAD leaves open, so its two
  sides are joined and that result is too stiff: re-solve with mesh_size_mm below the gap.
  A mesh_shape warning means the mesh cuts off or fills a corner, edge or face of the part;
  it names the place and distance (mesh_quality.shape.max_departure_mm, at_mm). Frequencies,
  deflection and stress there belong to a different shape: re-solve finer and compare, and
  say so when you quote the result.
  summary.peak_stress_mesh_error_percent estimates how far the mesh can throw the peak stress and min_fos
  off: quote it with them. With the warning peak_stress_coarse use a smaller mesh_size_mm and compare.
  With clamp_beside_bolt no mesh helps: fix the part farther from the bolt, by the thickness of the clamped parts or more.
  With margin_within_mesh_error the part passes by less than that: do not call it safe before a finer mesh does.
  A loose_elements warning means a headline value or a load/fixture lies on mesh elements that
  hang on the part by their corners only; stress and movement there can be false. Read
  <key>_note beside the value and summary.loose_elements.elsewhere for the rest of the part,
  quote both, or re-solve finer.
  An inner_corner_peak warning means the peak lies at an inner edge drawn without a radius. The
  exact stress there has no limit, so a finer mesh only raises it, and the elements there are
  always finer than the rest. Judge the part by
  summary.inner_corner.elsewhere and say what was left out (left_out_mm); to judge the corner
  itself, add its real fillet and solve again.
  When one of several picked faces lies wholly on such elements the numbers stay, but fos_note
  names the face and there is no min_fos, life or verdict: re-solve finer before quoting any.
  part_not_held refuses a movement above ten times the part's own size: fix the body it names.
  Between one and ten times min_fos is null with fos_note, and fatigue gives no life: quote no
  margin or verdict, and find out why the part moves so far.
  run_fea_convergence: give three sizes, each at least 1.3x finer. converged needs the last
  change AND discretization_uncertainty.gci_pct (estimated mesh error band) within tol_pct;
  quote gci_pct with the result. A small equilibrium error does not show mesh accuracy.
  run_fea_sensitivity(analysis="modal", setup={...}, scatter={"stiffness": 3, "density": 2}) solves the same setup
  with each input at its low and high end and with all of them off at once. Quote its range beside a frequency or margin that a decision rests on,
  and say where the scatter comes from. dimensions=[{"feature": "Plate", "param": "depth", "tolerance": 0.1}] does the
  same for sizes of the part, on a copy of it. scatter={"supports": 50} varies fixtures with a stiffness_n_mm.
  With analysis="fatigue" quote the low end of cycles: a stress 10 % higher can halve a life or end an endless one.
  Memory: a fine mesh on a thin part is admitted on its own factorization size when the
  solid-calibrated estimate refuses it; past that it falls back to an iterative solver that needs less
  (solver_notes and the running job's progress.note say so; slower only for mesh_order=1). Only a refusal that names a coarser
  mesh_size_mm means the machine cannot hold it; "ran out of memory" (or "most likely for
  running out of memory") means the solve was killed at the memory limit: coarsen.

CHECK THE SETUP: call render_study_setup with the same fixtures, loads and body_loads before the solve.
  It draws what is held and pushed, and lists each selection's faces and area, the resultant
  and any setup warnings. Static, contact, buckling and fatigue replies carry the same facts
  in "setup_check" ({fixtures, loads, warnings}); read warnings before quoting a result.
  - Pass a face as its sid ("F58db6d") or a query. {"centroid": [x,y,z]} from a record
    also names one face. {"area_or_len": ...} alone is refused: it would match every face.
  - +pressure on a bore pushes outward into the wall all round, so its net force is about 0.
  - "peak_note" means the reported peak sits in about one element. Do not quote it or its
    factor of safety until run_fea_convergence holds it; fea_probe reads the stress beside it.
  - A force on a face is the TOTAL for that query, spread evenly over all faces it matches.
    "faces":[a, b] applies the full force to EACH face.

WHICH CONDITION STANDS FOR WHICH MOUNT (every one is an idealization):
  welded or cast into something stiff: fix the joined face. The stress right at the fixed edge
    is singular and grows with refinement; read it a plate thickness away.
  bolted plate: fix the hole walls (or the washer area), not the whole back face. Holding the
    whole face makes the part too stiff and hides prying. Fixed holes are still stiffer than
    bolts, and the stress in them is not the bolt or bearing stress: use fastener_check.
  resting on a surface: {"face": q, "dofs": [normal axis]} plus what stops it sliding. It also
    holds the part DOWN. If the load can lift it, use run_fea_contact.
  pin, shaft or bearing force in a hole: a force on the whole hole wall gives right reactions
    and far-field stress, but it pulls on the unloaded half. The warning states the real
    one-sided peak. For stress at the hole load the touching half or model the pin with
    run_fea_contact.
  press fit: there is no interference load. Get the contact pressure from the Lame equations
    (fit_calc for the interference) and apply it as pressure to the bore.
  symmetry plane: dofs = [the axis normal to the cut]. Halve the load with the part.
  own weight, acceleration, rotation: body_loads={"gravity_g":[0,0,-1]} on run_fea_static,
    run_fea_contact, run_fea_buckling and run_fea_fatigue; [0,0,-5] is 5 g, {"rotation":
    {"axis":[0,0,1],"at":[0,0,0],"rpm":3000}} a wheel;
    "alpha_rad_s2":[0,0,50] in it adds starting or braking. "masses" adds what is bolted on. Leave weight
    out only when body_load.force_n is small against the loads.
  heat: temperature={"uniform_c":120,"reference_c":20} on run_fea_static and run_fea_contact, or the
    hot_faces, cold_faces and loads of run_fea_thermal in it. Give alpha_per_k from the data sheet.
    A part that is free to grow has no stress: fix only what really cannot move, and hold the rest with
    "dofs". "transient" gives the stress at t_end_s: the worst moment can be earlier, so try a few times.
    A slender or thin part held at both ends can buckle from heat alone, and its frequencies fall before that:
    give run_fea_buckling, run_fea_modal and run_fea_frequency_response the same temperature.
  pressure vessel with closed ends: the end force p*pi*r^2 acts along the axis. Pressurize
    the end caps too, or add that force when the model is an open tube.

sim_probe(study=study_id, doc_id=doc_id) lists the available solver curves. Supply
  series=1, samples=[1,2] for exact readings (both 1-based). Pass the returned samples
  to sim_report as probes. For unsaved results use the setup and study_result as below.
sim_report(output_path="study.html", study=study_id, doc_id=doc_id) saves a printable report
  from a stored result. For other solvers supply study={"type": ..., "name": ..., ...setup}
  and study_result=<full solver reply>. Include probes=fea_probe(points=...)["samples"]
  or unit-labeled rows. For additional graphs pass plots=[{"title": ..., "x_label": ...,
  "y_label": ..., "x": [...], "y": [...]}] using measured samples and labeled units.
  Preserve warnings and convergence evidence. A report alone is not a release check.
  For a design review or NASA-STD-7009B add review={...}: intended use, sources and scatter of the inputs, reviews,
  accepted risk, credibility levels. Only what the user or a document said. review={} prints the empty record.

fea_probe(point_mm|points|face_sid|region) samples the saved VTU; fea_linearize(start_mm,
  end_mm, allowable_mpa, category) linearizes the stress tensor along a line through a wall
  (VIII-2 Annex 5-A membrane/bending/peak) and applies the Part 5 limits — the pressure-vessel
  design-by-analysis check (cad_guide('industrial')). Both need vtu_path on the solve.

run_fea_modal(fixtures, material, n_modes, up_to_hz, mass_percent, masses, interfaces, bolts, welds, loads, body_loads) — natural frequencies (Hz) of the held part.
  A mode shape is relative, never a displacement in mm: its plot is scaled so the point that moves most is 1.
  A coarse mesh reads too high: mesh_error_percent estimates by how much for each mode, and above 3 % the
  warning mesh_too_coarse asks for smaller elements. Those beside sharp inner corners are made smaller by themselves.
  all_modes_counted true means that no mode is missing up to the last one, equal ones of symmetric or repeated
  parts included. False where even that count does not fit in memory: a second search found none missing, which is no proof.
  effective_mass.percent has one row per mode: the share of the mass that it moves when the supports
  shake along x, y, z or turn about them. up_to_hz=2000 finds every mode below 2000 Hz and the next one; modes_below is
  their number. For launch or seismic loads mass_percent=90 solves as many modes as it takes until sum_percent is 90 or
  more along x, y and z. The mode with the largest share along an axis is the one to keep away from the
  launcher's own frequencies.
  A bearing that lets a shaft along x slide is {"face": q, "dofs": [1, 2]}: fixing it reads too high.
  masses=[{"face": q, "mass_g": 72, "at": [x,y,z], "size_mm": [40,30,60]}] adds what the part carries (camera, motor,
  battery) at their centers of mass. Do not fuse a stand-in body into the part. size_mm is the outer
  size of the unit. Without it the unit is a point, and modes that rock or twist it read too high.
  loads and body_loads={"gravity_g":[0,0,-1]} are what the part carries while it vibrates. Tension
  raises the frequencies, compression lowers them to zero where the part buckles. Give them for
  slender and thin parts. A part that buckles under the load is refused.
  body_loads={"rotation":{"axis":[0,0,1],"at":[0,0,0],"rpm":3000}} gives the frequencies of a turning
  blade, wheel or shaft as the part feels them, below its first critical speed. What stands still
  outside shakes it at the speed in Hz and at multiples of that: keep the frequencies away from them.
  An assembly or mixed part: omit material and each body uses the one applied to it (name one
  body in per_body, without a default, to change only that body), or pass
  material={"per_body":{"1":"petg","2":"6061-T6"},"default":"steel"} (one-based STEP solid
  ordinals). Touching bodies are bonded; read interfaces.bonded to check every joint was found,
  or name them: interfaces={"bonded":[["arm","horn"]],"default":"free"}.
  A honeycomb panel: draw the two facings and the core as three bodies and give the core its own stiffness in each direction,
  material={"per_body":{"2":{"E1_mpa":1,"E2_mpa":1,"E3_mpa":1000,"G12_mpa":1,"G23_mpa":150,"G13_mpa":300,"nu12":0.3,"nu13":0,
  "nu23":0,"density_g_cm3":0.05,"axis1":[1,0,0],"axis3":[0,0,1]}},"default":"6061-T6"}: axis3 through the panel, axis1 along the
  ribbon, E3, G13 and G23 from the data sheet of the core. Add the glue to the density of the facings, it can be a tenth of the
  weight. In a vibration study add "strength_mpa":{"13":2.1,"23":1.2} from the data sheet: shaking.*.directional.fos then says
  whether the core shears off. Hold the ends of the facings as well as that of the core, each by its own entry: "-x" takes only
  the largest face on that side. min_fos is only that of the facings, and the glue is judged by "3" with the lower strength of glue and core. A core taken as rigid in shear reads too high, on a light foam by a factor of two. run_fea_static takes the same
  material: summary.directional_fos is the safety factor of the core, min_fos that of the facings. The same material form holds for a
  part whose fibres all run one way: give all six strengths then, because stress across the fibres and shear break it sooner
  together than each alone, and the factor counts only the strengths it has. For a layup give each ply its body, because the order of the plies decides how it bends.
  Thin flat facings on both sides of a soft core, honeycomb or foam, are also judged for wrinkling, in static and vibration studies and with any
  metal: the row with direction "wrinkling" in directional.stresses has the compression and what is safe (strength_mpa), and directional_fos
  counts it. The metal can be far from yielding then, so read it beside min_fos. A thicker facing or a stiffer core helps.
  Bonded faces make a bolted joint too stiff, so its frequencies read too high, sometimes many times.
  Pass bolts=[{"face": <hole wall>, "grade":"8.8"}] as in run_fea_contact: the parts are then joined only
  where the tightened bolts press them together (joint.pressed_area_mm2). joint.joined_hz has each mode with the faces joined all over: a real joint lies between
  the two, so give both for the modes that the warning joint_matters names. run_fea_frequency_response takes bolts too,
  and its shaking.sine/random/shock.bolts say whether the joint holds: verdict, used_with_bending, clamp_kept, slip_safety_factor.
  Welded parts: welds=[{"face": <face that ends at the joint>, "leg_mm": 5}] or a path, as in run_fea_contact. The parts are then
  joined only along the welds. A weld on one side is a hinge: the warning weld_hinge says for which modes that makes the
  frequency uncertain. While shaking, shaking.sine/random/shock.welds has used (above 1 it breaks) and crack (when it
  cracks). Welds crack long before the metal around them, so read these before min_fos and life_s.
  Mounting bolts that are not in the model: hold each hole, then shaking.*.supports (reactions.supports of a static study)
  has the force and moment at every one. Size the bolts with them: fastener_check.

  fixtures=[] solves the free part, as if hung on soft cords: freqs_hz then starts with six rigid motions at 0 Hz, and
  elastic_freqs_hz holds the first n_modes real vibrations, elastic_mesh_error_percent their mesh error.
  Supports that let the part slide or turn do the same with as many as they leave (n_rigid_modes).

run_fea_fatigue(fixtures, loads, material, load_type, theory) — high-cycle FATIGUE life.
  Reuses the static stress field, then applies the mean-stress theory (goodman/gerber/
  soderberg/asme/morrow) + Marin endurance correction + Shigley S-N line to report cycles-
  to-failure and a factor of safety. load_type "reversed"|"zero_based"|"ratio" sets the
  cyclic spectrum; a mean stress counts where it pulls and is ignored where it only presses. regime="infinite" ⇒ runout (>1e6 cycles). Same FEA backend as run_fea_static.
  regime="yields_first_cycle" (yield_fos < 1) ⇒ the part yields on the first load, so no life is given:
  lower the stress or use a stronger material, whatever fos_endurance says.
  Supply explicit kf >= 1. A kf above 1 requires stress_basis="nominal": only use it
  when the local notch is not already resolved in the FEA field. For a resolved notch,
  explicitly use kf=1 to avoid double-counting. Do not treat a global fatigue peak as
  a verified value at a particular hot spot.
  mesh_error gives the life when the stress is as much higher as the mesh can hide: quote it beside the life. With
  life_within_mesh_error do not call the life infinite before a finer mesh does.
  Parts that touch need contact={} (or run_fea_contact's settings) and bolted ones bolts=[...]: stress then
  does not follow the load, so both ends of the cycle are solved, and the loads between them where parts
  begin or stop touching. crit_loads names the two that count. No friction, one material for all bodies.
  A WELDED part needs welds=[...] as in run_fea_contact, also when it is drawn as one solid: a weld cracks at a
  fraction of the stress that the plain metal takes, so the life without them is far too long. Then cycles is the
  life of the first weld to crack (governed_by), and metal has the values of the plain metal. A stronger alloy does
  not help: lower the stress at the weld, move it, or make it larger if it cracks "through the weld".

run_fea_thermal(hot_faces, cold_faces, material) — steady heat conduction on the real
  part tet mesh using the engine. Temperature faces carry {face, temperature °C}.
  Flux/convection loads are supported; a fixed temperature or convection anchors the
  datum, so a heat source cooled by air needs only loads=[flux, convection]. Returns temperature extrema, flux_max_w_m2, mesh_quality/provenance; vtu_path
  writes the mesh with nodal temperature. No time axis and no external solver.
  Mesh: mesh_fineness (0..1) OR mesh_size_mm (exact element size, mm), plus optional
  min_size_mm, as in run_fea_static. Thin fins or a fill-guard refusal: pass a smaller
  mesh_size_mm (about the fin thickness or less).
  Loaded area: each flux/convection face's mesh area is checked against its CAD area
  (mesh_quality.load_area). Past 2 % the load is rescaled so q*A and h*A match the CAD
  faces and `warnings` names the face and its coverage. A rescale past 1.25x means the
  mesh is wrong there: that warning leads the list ("Temperatures near load N ..."), the entry
  has reliable:false and mesh_quality.load_area_unreliable counts them; re-run with a
  smaller mesh_size_mm before trusting temperatures near that face. Under 25 % or over
  200 % coverage the run is refused — mesh finer.

run_fea_thermal(..., transient={...}, loads=[...]) — TRANSIENT thermal on the REAL part mesh
  (C++ core, backward Euler). transient={"t_end_s":60, "dt_s":0.5,
  "t_init_c":20, "frame_times_s":[10,30,60]}. hot/cold faces are Dirichlet held for the run
  (may be empty — flux-only heat-up is fine). loads carry time-varying heat sources:
    {"face":"top", "flux_w_m2":5000, "schedule":{"duty":0.25, "period_s":1.0}}   duty cycle —
       the direct shape for an aicad.powerprofile/1 per-rail duty profile
    {"face":"top", "flux_w_m2":5000, "schedule":{"points":[[0,1],[2,0.2]], "period_s":4}}
       piecewise sample-and-hold; each load keeps its OWN independent schedule
    {"face":"left", "h_w_m2k":25, "t_amb_c":20}                                 convection film
  summary.max_temp_c is the highest nodal temperature at initialization or any time step,
  first reached at summary.max_temp_time_s. Each step uses the mean scheduled flux over
  that interval to preserve input energy. A peak can occur between steps. Choose dt_s
  short enough to resolve each pulse and reduce it until the peak converges. Requesting
  more frames alone does not refine the time steps.

run_fea_buckling(fixtures, load, material, n_modes, size_mm=None, vtu_path=None,
  max_load_factor=10000) — engine
  linear eigenvalue BUCKLING on the real CAD tet10 mesh, with static face/load syntax.
  modes contain load_factor and participation; critical_load_factor<1 buckles below the
  reference load. Read critical_load_n, mesh_quality and provenance.solver="engine".
  yield_load_factor is the multiple at which the most stressed spot yields, with the part bent by that load. Judge buckling of a real part by
  design_load_factor: it is lower than critical_load_factor where metal nears yielding, in any shape, and where a thin
  curved wall buckles, which real tubes and tanks do well below the load of a perfect one. Below 1, yield_load_factor
  fails the part too. curved_wall then gives the wall, the share of the load and its source. When a dent above
  the n_modes shapes sets the factor, more shapes come back than asked for.
  Outside pressure on a tube or tank works too: the forces balance, so critical_load_n is null and
  critical_pressure_mpa is the answer. pressure_direction says whether pressure that turns with the
  wall, like a fluid's, or pressure with a fixed direction buckles it first; the lower one is given.
  Leave size_mm out and the engine picks it. A coarse mesh reads too high: mesh_error_percent
  estimates by how much, and above 3 % the warning mesh_too_coarse asks for smaller elements.
  No mode below max_load_factor is refused, not infinite strength. VTU carries mode shapes.

run_fea_contact(fixtures, load, material, max_gap_mm, max_iterations, mesh_size_mm,
  mesh_order, friction, friction_pairs) — UNILATERAL CONTACT FEA on the document's own meshed
  bodies, with Coulomb friction when you give a coefficient.
  Surface pairs facing across <=max_gap_mm carry compression only; an active-set loop opens
  and closes them until the set settles. For slip-fit pins, bolted/shimmed stacks, seated
  parts. Returns the run_fea_static envelope plus "contact"
  {candidate_pairs, active_pairs, contact_iterations, converged, held_by_contact_only,
  pairs:[{bodies, contact_force_n, force_vector_n, max_contact_pressure_mpa, ...}]}.
  Clearances stay open, so a loose pin tilts and bites at the edges: with a contact_edge_peak
  warning its peak stress and FoS follow the mesh. Judge the part by
  summary.contact_edges.elsewhere, and round those edges to judge the stress there.
  A tight bolt squeezes the metal under its head, often past yield, and head_pressure_limit_mpa is the limit
  for that. summary.bolt_squeeze.elsewhere gives stress and FoS without it: decide by those. It is absent
  where a head presses too hard.
  closed_fit=True closes the clearances and can make movement and stress far too low.
  summary.higher_before gives a load on the way at which the part was stressed more than at the
  end (an arm that then meets a stop): judge the part by that min_fos.
  A bolt_seats_coarse warning means that the mesh under bolt heads is too coarse, mostly for lack of
  memory: stress beside a bolt can read about 10 % low.
  A contact_pressure_coarse warning says how much too low the peak contact pressure of a small
  contact (a ball, a roller) can read: solve again with the interface_size_mm it gives.
  With a contact_few_points warning only the largest movement and the forces hold; pressures and
  safety factors are null. contact.movement_error_percent says how good the movement is.
  A free_motion warning gives how far a part can still spin or swing where it touches; that
  motion is left out of the movement shown (contact.free_motion_mm).
  mesh_order defaults to 2 (quadratic elements), as in every other study. 1 (linear) is for
  trying out the setup: stress reads far too low, so it gives summary.draft and no safety
  factor. Fatigue and buckling refuse it. Quadratic contact takes minutes (10 to 20 on a slow
  computer): say so and keep waiting, never retry it with linear elements.
  FRICTION: faces slide freely unless you pass friction=0.15 (every touching pair) or
  friction_pairs=[["pin","bore",0.1]] (one pair, by name or solid ordinal). The solve finds
  which points stick and which slide. contact.pairs[].friction gives state (sticks / partly
  slides: points creep but the faces hold / slides / open), slip_safety_factor (how many times
  this side load the faces hold),
  force_n of limit_n and max_slip_mm. A part that slides away is refused and named. The whole
  load goes on once, all of it growing together: when a clamp comes first and the side load
  later, model the clamp with bolts. State the coefficient you assumed; real ones vary by 30 %
  and more. No plasticity with friction.
  No large sliding. Without bolts, a load that pulls the parts apart is refused
  as a mechanism, and so, without friction, is a part that can slide or turn: contact.load_path.
  unsupported_fraction is the share of the load the contact pushes leave unbalanced on a part
  they alone hold and unsupported_along_load the part of it along the load (warned above
  0.05 or 0.005, refused above 0.10 or 0.01). Support ends at the edge of the seat: a load past
  it is refused as tipping over. Press the part onto the faces it rests on, or fix the
  direction it can slide in. BOLTED JOINTS: bolts=[{"head":[x,y,z],"nut":[x,y,z],"size":"M8",
  "grade":"8.8"}] tightens them first, then applies the load; read bolts.verdict,
  bolts.bolts[].used_with_bending (pull and bending) and bolts.clamped_faces[].clamp_kept / slip_safety_factor.
  Model the holes, not the bolts, and size them first with bolt_select. {"face": the hole's
  wall} in place of head/nut finds the points, the size and the matching holes. WELDS:
  welds=[{"path":[[x,y,z],[x,y,z]],"leg_mm":5}] ties the parts along that line only and
  gives the metal beside it the lower strength of welded metal; read welds.verdict and
  welds.welds[].used / leg_needed_mm / beside_safety_factor. run_fea_static takes welds too,
  for a weldment modelled as one solid. In-house engine, no ccx. Bonded
  (tension-carrying) joints: run_fea_static with study bond_gap_mm — mutually exclusive.

run_fea_frequency_response(fixtures, excitation_dir, sweep_hz, zeta, base_accel_g, sine_levels,
  psd_breakpoints, shock_levels, vibration_spec, ...) — harmonic + random vibration and shock.
  Answers "does this part resonate and fail under the vibe spec", not just "what are its
  natural frequencies". Builds on run_fea_modal's modes via modal superposition:
    Harmonic: response acceleration (g) vs frequency (peak_accel_g, peak_freq_hz).
              base_accel_g sets the input amplitude, or sine_levels=[[f_hz, g], ...] a level
              that changes with the frequency, as in launcher user guides.
              sweep_hz=[20, 2000] is a band and always includes the resonances inside it.
              Leave n_modes out: every mode that the input can excite is then found. With
              "band_warning" some are missing, and no limit in vibration_spec passes.
              response_at=[[x,y,z], ...] adds what accelerometers there would show (harmonic.at,
              random.at): compare that with a shaker test, their weight added as masses.
    Force:    force=[{"face": ..., "force": [x,y,z]}] swings on the part itself while its supports rest: a motor, an
              unbalanced wheel, a shaker. It takes the place of excitation_dir and base_accel_g, and sine_levels and
              psd_breakpoints are then shares of it. An unbalance grows with the square of the speed: give the
              force at the highest speed f and sine_levels=[[f/10, 0.01], [f, 1]], and run it once along each direction
              across the shaft. fixtures=[] is then a part that hangs free, as in a test on soft cords.
    Random:   base motion and modes together over the whole spectrum → per-mode + total GRMS.
              REQUIRES psd_breakpoints=[[f_hz, g2_per_hz], ...] — with no PSD given the
              random field degrades to {ok:false, reason:"no_psd_provided"} (it NEVER
              assumes a default vibration profile).
    Launch:   levels of the launcher's user guide first. If they are not known,
              psd_breakpoints="gevs_qualification" (NASA GSFC-STD-7000), "gevs_acceptance" or
              "gevs_workmanship"; {"profile": ..., "mass_kg": m} for a unit above 22.7 kg.
              excitation_dir="xyz" runs all three axes, one after the other, in one solve.
    Shock:    shock_levels=[[f_hz, g], ...] is a shock response spectrum (separation, pyro), with
              shock_q=10 and zeta=0.05. shaking.shock takes every mode at its peak at the same
              moment, so its stress and max_accel_g are never too low; likely_von_mises_mpa is the
              usual estimate.
    Stress:   shaking.sine (at base_accel_g) and shaking.random (three times the root mean
              square): max_von_mises_mpa and where, max_disp_mm against the supports, min_fos
              against yield, endurance_fos against endless life of a machined surface. Below 1
              it yields, or cracks in time: shaking.random.life_s says after how long. With
              duration_s (120 for a NASA qualification) life_factor should be 4 or more. A sine that sweeps
              gets one too with sweep_oct_min (octaves a minute) and sweeps: life_sweeps over sweeps.
              shaking.life adds up what all of it takes of the life, over all axes with
              excitation_dir="xyz"; shaking.axes has the results of each. Pass what stays on the part meanwhile as loads and
              body_loads={"gravity_g": [...]}, and what it carries as masses: their stress is then
              counted (peak_parts_mpa) and steady tension lowers the endurance limit. With bolts
              the stress of their preload counts too, except what is pressed together under head and nut.
  vibration_spec {"max_peak_accel_g": g, "max_grms": g, "min_safety_factor": x,
    "min_endurance_factor": x, "min_life_factor": x} → pass/fail verdict (DAG-gateable). The last
    two do not pass while the lowest endurance_fos lies at a sharp inner corner: draw its radius.
  zeta damping default 0.02 (2%) — an ASSUMPTION, always echoed in the result. Stress at a
  resonance scales with 1/zeta: use a measured value before you rely on it. When it was measured
  at several frequencies, damping_levels=[[f_hz, ratio], ...] gives each mode its own.

HUMAN HYDRAULICS (Simulate -> Hydraulics):
  New Circuit -> Start: choose a power unit, cylinder circuit, motor circuit or blank.
  Nonblank templates include connected components and editable simulation setup. Drag components
  from the canvas toolbar onto the schematic; click two compatible ports or drag between
  them to connect immediately. Select a component or hose and press Delete; Ctrl+Z undoes.
  Circuit -> Design -> Simulate -> Results separates editing, sizing, setup and outcomes.
  Ribbon Simulate runs when ready and opens Results -> Outcome; otherwise it shows the
  setup blocker. Results also contains BOM and To Piping.
  3D Layout shows shaded component glyphs and pressure-coloured hoses in the native viewport.
  Its plane, offset, grid, snap and placement card appears only in 3D view; the selected
  component editor also retains 3D position fields and Place in 3D.
  Positions persist in params.layout3d; moving a component preserves simulation results.
  Agents share that layout through hydraulic_layout_3d. Glyphs are not manufactured CAD.

run_cfd_flow(velocity, aoa, fluid) — built-in LBM tunnel for slow, small or viscous external flow.
  velocity m/s, aoa degrees, fluid "air"|"water". Returns drag, lift and side force (N), Cd,
  frontal area, moments about the origin and Reynolds numbers.
  RANGE: proven up to Reynolds number 1000 on the part's width (air: 0.3 m/s on 50 mm). Above it
  the tool returns ok:false, code "outside_proven_range", no force, and next_actions with the
  run_cfd_accurate call (or that OpenFOAM is missing). Never report a guess in its place.
  CONVENTIONS (Z-up): freestream +X, lift +Z, side and span Y; +aoa pitches nose up.
  `drag_error_pct` is the expected drag error (at least 15%), `grid_change_pct` the change from a
  coarser grid. Quote lift as lift_n +/- `lift_error_n`, the run's own error
  (sampling plus the difference between its two grids); a lift no larger than that cannot be told from
  zero. Separately, lift was up to 15% off published solutions on the only shapes compared, two
  spheroids and a round-ended rod. n_steps is ignored: the run ends when the mean forces settle. For heavy runs pass
  background=True and poll get_job(job_id). Flow inside a pipe or duct: run_pipe_flow.

run_cfd_accurate(velocity, aoa, fluid, preset) — body-fitted OpenFOAM RANS (k-omega SST + prism
  layers): STL export → snappyHexMesh body-fit → simpleFoam steady RANS, all via OpenFOAM
  subprocesses (GPL isolation — never linked). The solver for ordinary speeds,
  where run_cfd_flow refuses. Solves in free air on two meshes and returns
  cd_error, the total drag error: cd_mesh_error (-1 = could not be estimated) plus
  cd_model_error, which covers the worst comparable case checked against a reference. Both are -1
  = unchecked for a kind of shape, preset or Reynolds number that was not compared: say so when
  you quote that drag. settled=false (then converged=false and every
  error -1) means the steady solver found no converged answer, common for long blunt shapes: do
  not quote that drag. cl_error is the mesh error of lift only; lift_error_n (N, -1 = unknown) adds half
  the lift's movement: a lift no larger than that cannot be told from zero. steady=false: cd is an average over
  shedding, cd_swing its range. ref_area_mm2 sets the coefficient area (planform for a wing).
  Chudware's setup installs OpenFOAM on Windows and Linux by itself; a build that
  fails an exact-flow check is refused (some published packages compute wrong forces). If none
  is ready the tool returns {ok:false} with the reason. Runs for
  MINUTES, always background → poll get_job(job_id) (live meshing/solve progress, like the LBM
  path). preset coarse|medium|fine|xfine. Refine while cd_mesh_error matters, and confirm a
  decision with test data. Conjugate-heat-transfer variant (steady chtMultiRegionSimpleFoam) lives at the engine seam:
  engine.sim.openfoam.run_openfoam_tunnel(thermal={enabled, mode:"conjugate", inlet_temp_c,
  solids:[{name, stl_path, kappa_w_mk, power_w}, ...]}) — multi-solid regions with per-solid
  volumetric heat sources (board + components handoff).

Heavy solves: run_cfd_flow / run_fea_* accept background=True (run_cfd_accurate is always
background) → return a job_id immediately; poll get_job(job_id) for the result. This keeps a long
solve from tripping the transport timeout (which would otherwise drop the session). After a
restart, recover_parts() reloads auto-saved docs.
get_job/wait_job status="done" means execution finished, NOT success. A completed
result with ok:false also sets the polling reply's ok:false; error/code/reason/detail
are exposed at the top level and the complete result remains under result.
Both report elapsed_s. A running add_features/simplify_part job past 5 min sets
overdue:true: the kernel is most likely stuck on that edit, and later edits to that document
queue behind it. sim_cancel(job_id) gives it up: the edit comes back refused, the document
is as it was, and every other document and session carries on. Then build that step another
way; the same step fails at once if you send it again. The engine does this by itself for a
step that runs longer than 20 min. restart_engine(force=True) is not needed for this.
CAD calls failing with hostd_unavailable or daemon_draining mean the shared engine is
wedged or draining: call restart_engine() yourself rather than asking the user.
add_features can also hand off automatically with status="running", auto_backgrounded:true
and job_id. That reply is acceptance, not completed geometry: its ok is null, neither
true nor false, and the edit must not be sent again. The edit-part checked
helper returns it too: call wait_job as its own tool call and inspect the completed
result before reading features, changes or id_map.
A part that looks empty after an edit says why: the edit is still running (wait for its
job_id) or was rejected as a whole (correct that batch). Do not build the part again first.
Load _truncated.full_result before counting all features/frames
or asserting that a requested collision/clearance pair is absent.

CROSS-SIM HANDOFF (aicad.simhandoff/1 — contracts/sim_handoff.md):
  When one physics domain feeds another (1D piping → 3D CFD, hydraulic → piping /
  hydraulic → FEA, motion → FEA and ECAD → thermal FEA today; thermal → CFD
  conjugate as it lands),
  the coupling follows one seam: a HANDOFF tool solves the source domain, derives geometry
  + boundary conditions with explicit units and provenance, and runs (or stages) the target
  study; a VERIFY tool then cross-checks a shared quantity between the two solvers at a
  tolerance and returns a PASS/FAIL verdict.
  Conforming tools embed a validated envelope under the reserved "simhandoff" key of their
  result: kind:"handoff" carries {source/target study refs, geometry[], conditions[] (each
  {name, kind, value, units, applied_to, provenance}), expectations[]}; kind:"verify"
  carries {checks[] ({quantity, units, source_value, target_value, deviation_pct,
  tolerance_pct, pass}), pass, verdict, advisories}. Study refs {domain, tool, doc_id?,
  study?, handoff_id?} let any sim result name exactly what produced it.
  Proven pair: piping_cfd_handoff (one-call 1D solve → bore STEP → run_pipe_flow at
  the 1D velocity) then piping_verify_cfd (1D vs 3D pressure-drop verdict + velocity-limit
  advisories). Hydraulic pairs: hydraulic_piping_handoff/hydraulic_verify_piping (hose
  runs → piping 1D solve, real line losses back into the pump margin; doc-to-doc — the
  generated piping doc rides INLINE in the envelope, consumable via
  piping_solve(source_handoff=...)) and hydraulic_fea_handoff/hydraulic_verify_fea
  (cylinder mount loads at max pressure → case-labelled static-FEA load cases).
  motion → FEA (LIVE): motion_fea_handoff(component, fixtures, stop=…) runs the motion
  study WITH rigid-body dynamics (simulate_motion dynamics={} — mass/inertia from
  geometry x density, gravity/loads/damping, joint reactions via the mate constraint
  jacobian), picks the worst-case frame (or `at`=time s), applies the joint reactions
  (forces and moments) on the selected component's mate faces, loads every bit of it with
  gravity and its own inertia, and runs run_fea_static on it — "is this
  link strong enough at the worst instant" in one call. Conditions are `case`-labelled
  per frame; dry_run=True builds loads + envelope without solving.
  ECAD → thermal FEA (LIVE): ecad_thermal_handoff(environment='still_air'|
  'forced_air'|'cold_plate'|custom h/t_amb, include_trace_heating=…) takes the ACTIVE
  routed board to a solved board-level thermal study in one call — fused board+component
  FEA solid with the FR4/copper stackup HOMOGENIZED to one effective material (in-plane
  rule-of-mixtures k, every assumption listed in the result), one heat_source condition
  PER component from its boardphys power metadata (components without power_w get NO
  source and are named in coverage.unpowered_refs), optional PDN I2R trace heating from
  ecad_run_pdn as distributed flux, environment-preset convection, quasi-steady core
  transient solve, then per-component case temp + Tj (case + P*theta_jc) map-back.
  ecad_verify_thermal() gives the per-component Tj-vs-limit margin table and a theta_ja
  hand-calc cross-check at a GENEROUS tolerance (JEDEC theta_ja assumes a standard test
  board; minor power contributors get advisories, not pass/fail — neighbor heating is
  invisible to theta_ja). dry_run=True builds geometry + BCs + envelope without solving.
  ECAD → CHT airflow (LIVE, coupling ecad_to_cht): when the convection PRESETS
  aren't enough (enclosures, fans), ecad_airflow_handoff(inlet_mps=…, inlet_temp_c=…,
  enclosure={"clearance_mm":10,"wall_mm":2}?) exports the board slab + every POWERED
  component as separate watertight STL solids and runs OpenFOAM chtMultiRegionSimpleFoam via
  the multi-solid CHT seam (per-region volumetric heat sources; optional passive
  4-wall enclosure duct open along the flow axis), mapping per-region mean/peak °C back
  to component refs. ecad_verify_airflow() then answers "was the film-coefficient
  assumption sane?" — a per-component preset-h vs CHT rise deviation table with
  guidance + an effective-h re-run suggestion whenever the preset was OPTIMISTIC.
  Without OpenFOAM the handoff degrades honestly (skipped:true + full envelope) and
  names the LBM wind tunnel as a NON-THERMAL advisory (creeping to Reynolds number 1000 only). Budget: even the 'coarse' preset is minutes of meshing + solving.
  ECAD → structural FEA (LIVE): ecad_vibe_check(band_lo_hz=20, band_hi_hz=2000,
  psd_breakpoints=…, mount_holes=…) — vibration reliability screen of the mounted board:
  reuses the ecad_thermal_handoff fused board+components solid with a mass-corrected effective
  density (component masses from package dims x a mold-compound density assumption, or
  eng mass metadata), detects mounting holes (mounting-hole footprints / NPTH pads /
  large un-netted plated holes, or explicit mount_holes=[[x,y],…]) and fixes them, runs
  the core modal solve, FLAGS every natural frequency inside the excitation band
  (default 20-2000 Hz random-vibe screening), then estimates the 3-sigma board
  deflection at the worst in-band mode (random response, Z=9.8*G/f^2) and screens each
  component against Steinberg's 0.00022*B/(C*h*r*sqrt(L)) deflection limit — a CITED
  HEURISTIC for solder-joint fatigue risk, not a life prediction. Default PSD is a
  flat 0.04 g^2/Hz screening level (echoed as an assumption); pass the qualification
  spectrum for a spec-true screen. dry_run=True builds mounts + mass model + envelope
  without solving.
  HEATSINK SELECTION: heatsink_select(component_ref, tj_target_c |
  t_case_target_c) closes the "pick a heatsink" loop on the LAST ecad_thermal_handoff
  study. Candidates = curated parts-library heatsinks (part_search domain "thermal",
  datasheet-class theta_sa + mass + cost) PLUS a parametric plain-finned aluminum
  generator sized to the component footprint (fin-efficiency theta_sa estimate;
  buildable via services.mcp.heatsink.sink_ops engine ops). Each candidate is
  "mounted" as bonded contact through a TIM bondline (default 0.1 mm @ 3.0 W/m-K,
  override tim_t_mm/tim_k_w_mk) and RE-SOLVED sequentially: because the core solver
  is single-material, the sink becomes an effective convection
  h_eff = 1/((R_tim + R_sa)*A_top) over the component top — board geometry is
  unchanged, so the baseline board MESH IS REUSED per candidate and board spreading +
  neighbor heating stay in the solve (sink-base overhang spreading is not modeled —
  conservative). Returns a ranked table {candidate, achieved_tj_c,
  delta_vs_target_c, mass_g, cost_usd}; winner = lightest candidate meeting the
  target, its study kept, result carries a verify envelope (coupling
  ecad_heatsink_to_thermal_fea). IMPOSSIBLE targets are honest: target_met=false with
  the best achievable candidate named; without a sim-enabled libchudware it degrades to
  a flagged network estimate (Tj = Ta + P*(theta_jc + R_tim + R_sa)).
  Helper builders/validator: services/mcp/simhandoff.py.

SYSTEM POWER BUDGET (aicad.powerbudget/1, tool: power_budget):
  Bookkeeping (NOT SPICE) rail-tree energy budget composing three seams: an
  aicad.boardphys/1 sidecar (ecad_to_3d — per-component supply-rail currents, sequencing,
  optional PDN block from ecad_run_pdn) supplies the LOADS; an aicad.powerprofile/1
  artifact (fw_sim_run / fw_power_profile — firmware emulation duty cycle) supplies the
  WEIGHTING; you supply the TREE: source {battery|supply, voltage_v, capacity_mah} →
  converters [{input, output, topology ldo|buck|boost, efficiency: fixed eta or
  [[load_frac, eta]] curve points, i_out_max_a}]. Verdict: battery life for the scenario,
  per-rail avg/peak vs converter rating with margins + worst-rail warning, PDN
  cross-check (copper drop / hotspots / stale-analysis), sequencing sanity note.
  No firmware profile → DEGRADED mode: datasheet-typ currents assumed always active,
  explicitly labelled; unknown currents stay null (sums become labelled floors), every
  number carries provenance. Also runs inside verify_battery as the 'power_budget'
  check (kwargs power_source / power_converters / board_path / power_profile_path).

GOLDEN DEMO (living E2E worked example):
  scripts/demo_sensor_node.py chains the full board → firmware → thermal → power surface
  on an STM32F4 sensor-node board: verification ladder (ERC/DRC/hostcheck/sicheck/FPGA/
  PDN) → firmware project + co-verify (fw_sim_run with fixture:i2c_temp_tmp103 when
  Renode is present) → ecad_thermal_handoff → heatsink_select(U1, tj_target_c=85) →
  power_budget → make_report. Run by scripts/gate.sh as the sensor-node demo stage
  (CHUDWARE_SKIP_SENSOR_DEMO=1 to opt out). Narrative + artifacts:
  docs/reference/SENSOR_NODE_DEMO.md. Prefer this script over
  inventing a new end-to-end recipe when demonstrating the content is finished.

TOPOLOGY OPTIMIZATION (study type "topology"; Simulate workspace → Topology ribbon tab, and
  the model tools topology_capabilities / run_topology_optimization). Both surfaces edit the
  SAME persisted study and run the same native sim_run_topology route. It searches for a
  material layout inside the part's current solid (the design domain) under a volume budget.
  The source part is only read (its exported STEP is hashed); it is never replaced.

  Capability matrix (read it live — the GUI Method form and topology_capabilities show the
  exact supported pairs, objectives, limits and parameters; never assume beyond them):
                     structural thermal modal buckling flow thermomechanical cht
    simp, ramp           yes      yes    yes    yes     yes        yes        yes
    beso, level_set      yes      yes    no     no      no         no         no
  BESO and level set are volume-budget only: compliance (structural) or thermal_compliance
  (thermal), no response limits, no mass objective. An unsupported pair shows its reason and
  cannot run. Formulations: SIMP rho^p / RAMP rho/(1+q(1-rho)) density interpolation with MMA
  updates and optional tanh projection; BESO = Huang-Xie soft-kill with binary removal AND
  reintroduction; level set = reaction-diffusion level set (phi in [-1,1], regularized
  Heaviside, linear ersatz material).

  Objectives (first = default; reported units) and optional limits (SIMP/RAMP only):
    structural        compliance N*mm | mass g        stress_limit_mpa, max_displacement_mm
                      (mass needs one of those limits)
    thermal           thermal_compliance W*K          max_temperature_c
    modal             frequency Hz (maximized)        min_frequency_hz
    buckling          buckling_factor (maximized)     min_buckling_factor
    flow              dissipation W                   max_pressure_drop_pa
    thermomechanical  compliance N*mm                 stress_limit_mpa, max_displacement_mm,
                                                      max_temperature_c
    cht               mean_temperature C              max_temperature_c, max_pressure_drop_pa
  Stress and max-temperature limits act on smooth (KS) aggregates of the relaxed design; the
  reanalysis of the reconstructed geometry (below) is what checks them on real geometry.

  Scalar settings (topology{}; defaults in parentheses; the pair's `parameters` list wins):
    volume_fraction (0,1] REQUIRED — budgets SOLID, except flow/cht where it budgets FLUID
    (rho = 1 is always solid). max_iterations 1..100000 (200); change_tolerance > 0 (0.01);
    filter_radius_mm >= 0 (absent: min_member_mm/2, else 2 x median element size);
    density_threshold (0,1) (0.5); min_density (0,1) property floor (1e-4). SIMP/RAMP:
    move_limit (0,1] (0.2), projection_beta >= 0 (0 = off). penalty >= 1 (3; SIMP, BESO);
    ramp_q >= 0 (5; RAMP); beso_evolution_rate (0,1) (0.02); level_set_regularization >= 0
    (5e-4). Clearing a GUI field erases the key, so the solver default applies.

  Units (converted once to SI inside the solver): geometry mm; force N; pressure and stress
    MPa; temperature C; heat W, W/m2, W/(m*K), W/(m2*K); flow m/s, Pa, Pa*s, kg/m3; material
    density g/cm3, alpha 1/K, cp J/(kg*K). Mesh is tet4 only (mesh_order 1; other orders are
    refused, never silently changed), which reads stress too low: check the final part with
    run_fea_static. Material keys required: structural/buckling E_mpa, nu;
    modal + density_g_cm3; thermal/cht k_w_mk; thermomechanical E_mpa, nu, k_w_mk,
    alpha_per_k; flow none (fluid properties live in flow{}).

  Several simulations, one design (topology.physics "multiphysics"; simp/ramp; model tools
  only: the GUI opens such a study and its results but cannot edit or run it):
    study.simulations [{name, physics (any of the seven), objective?, weight? >= 0 (1; 0 =
      limits only), limits?{the limit keys above}, material?{only what differs, such as a
      hot E_mpa; never density}, fixtures?, loads?, load_cases?, thermal?, flow?,
      temperature_from?, pressure_from?}]. topology{}, material, preserve, exclude and
      build_plate stay at the top and are shared; volume_fraction budgets SOLID. Every
      limit of every simulation is a constraint on the same material layout.
    Objectives: mass (needs a limit in some simulation) | weighted_sum (default; sum of
      weight x objective relative to the start) | worst_case (smooth maximum of those).
    Coupling, thermomechanical only: temperature_from names a thermal or cht simulation,
      pressure_from a flow or cht one. The gradient carries both back through their source.
      Fluid pressure pushes on the walls inside the design domain; load a wall outside it
      with an ordinary pressure load.
    Results: `simulations` by name (objective and each limit, optimized and re-solved on
      the reconstructed part). Read reanalysis per limit: it can fail where the relaxed
      design passed. Limits that conflict end infeasible with the violated one named.
    Rocket chambers and other printed hot parts: one simulation each for wall heat, hot-fire
      stress (temperature_from the heat one, hot E_mpa), proof pressure and vibration, with
      objective mass and volume_fraction 1. Preserve the gas-side wall. Combustion gas and
      engine coolant are far outside flow/cht (Re <= 1): give them as thermal flux or
      convection loads with a correlated film coefficient, plus pressure loads. Creep,
      plasticity, fatigue and burn-through are NOT modelled; the result is a concept to
      verify, never a hot-fire clearance.

  Setup by physics (sections a physics does not use stay saved but are not sent):
    structural / buckling / thermomechanical: fixtures [{faces, dofs?:[0,1,2]}] (no dofs =
      all) and loads {faces, type:"force", vec:[N,N,N]} | {faces, type:"pressure",
      magnitude: MPa inward}. Multi-load: load_cases [{name, weight > 0, fixtures?, loads}]
      add case fixtures to the shared ones; the objective is the weighted sum (buckling
      soft-mins the smallest positive load factor over cases, weights 1). Buckling needs a
      compressive pre-stress. Modal uses fixtures only (saved loads are kept, not sent).
    thermal / thermomechanical / cht: thermal{reference_temperature_c, fixtures [{faces,
      temperature_c}], loads {type:"flux", magnitude_w_m2} | {type:"power", power_w} |
      {type:"convection", h_w_m2k, ambient_c}}. Thermomechanical requires
      reference_temperature_c (the strain-free temperature).
    flow / cht: flow{viscosity_pa_s, density_kg_m3, inlets [{faces, velocity_m_s:[3],
      temperature_c (cht only, required there)}], outlets [{faces, pressure_pa}], walls?,
      brinkman_max (1e5), reference_length_mm (default: equivalent inlet diameter)}; cht adds
      fluid_k_w_mk and fluid_cp_j_kgk, and its heat input goes in thermal.loads. Every
      exterior face outside a port is a no-slip wall; walls overlapping a port refuse.

  Passive regions and ties:
    preserve (fixed solid) / exclude (fixed void): {faces, thickness_mm?} = elements touching
      the faces plus those within the thickness (default topology.preserve_thickness_mm /
      exclude_thickness_mm, 0), or {box_min_mm, box_max_mm} by element centroid. An element
      in both refuses (passive_conflict).
    Kept solid automatically: structural fixture and load patches; thermal fixture and load
      patches for thermal and thermomechanical (not cht). Kept fluid: flow inlets/outlets.
      A boundary inside an exclude refuses (boundary_in_keep_out), a port inside a preserve
      refuses (port_in_preserve), and fixed regions already above the budget refuse
      (volume_fraction_infeasible).
    symmetry_axes (+ symmetry_origin_mm, default bounding-box centre) and extrusion_axis tie
      design variables. A tied group touching a passive region becomes passive; one spanning
      fixed solid and fixed void refuses (tie_passive_conflict); a mesh without mirror images
      within the local element size refuses (symmetry_domain_mismatch).

  Manufacturing: intent vs enforcement vs measurement (result.manufacturing):
    intent only — min_member_mm sets the filter radius; member thickness is NOT measured.
    enforced — symmetry/extrusion ties; no_enclosed_voids (BESO and level set reject updates
      that enclose a void; SIMP/RAMP treat it as a feasibility check).
    heuristic — build_direction + overhang_angle_deg + overhang_penalty penalize unsupported
      material; this never guarantees a support-free part.
    measured on the reconstructed geometry — closed manifold surface, single body, passive
      regions kept, enclosed cavities, unsupported-overhang fraction, reanalysis response
      limits; each check row reads pass | fail | not_measured.

  Reading a result:
    ok = the computation finished, not a certified design. converged = a stationary design
    that also satisfies every constraint. feasible = the final re-evaluated constraints (and
    the enclosure rule) hold. An iteration limit, stall or violated limit is a finished but
    unconverged or infeasible run. termination: converged | max_iterations | stalled |
    line_search_failed | infeasible | stuck_at_bounds | cancelled | failed. Objective and
    fields are re-evaluated at the FINAL design (summary.fields_at); summary carries baseline
    vs final objective, volume fraction and mass, max_constraint_violation,
    convergence_criterion and iterations. Report units: mm, N, MPa, C, W, Pa, Hz, g.
    summary.mass_final_g and volume_fraction_final count partly dense elements; quote
    summary.mass_reconstructed_g, the thresholded part. When the two differ much the design
    is grey: raise projection_beta (8 to 16), refine the mesh or shorten the filter radius.
    Thresholded actual-domain reanalysis: a completed design is cut at density_threshold
    into a closed surface plus conforming clipped tets, the study's ORIGINAL selectors are
    resolved again on that new mesh, and the physics is solved once on it (solid physics:
    the clipped solid; flow: pure Stokes in the clipped fluid channel; cht: the two-phase
    solid + fluid mesh, solid still a Brinkman resistance). See reconstruction{},
    summary.reanalysis_objective / reanalysis_feasible / geometry_valid and the
    reconstruction_response check. A boundary that does not survive reconstruction is a
    named failure, never repaired. Unfinished runs are not reconstructed.

  Artifacts are created exclusively, SHA-256 hashed and never overwritten: run.json,
    study.json, normalized_spec.json, history.jsonl / history.json, checkpoint.json,
    density.vtu, reanalysis.vtu, overlay.aicm (viewport), surface.stl (only when the geometry
    is valid), result.json. Model-tool runs live under
    <project>/simulation/topology/<study>/<run_id>/ (or a project-relative
    topology.result_dir) with source.step, inputs/setup/provenance JSON. checkpoint.json holds
    retained optimizer state, but sim_run_topology takes no resume input: a cancelled,
    failed or killed run starts over from the beginning; its checkpoint iteration is only reported.
    reanalysis.vtu has a point field von_mises[@case] (MPa) and the cell field
    element_von_mises[@case]. To animate it, use render_animation(kind='fea', vtu_path=...).

  Animating any solved study: solve with vtu_path, then render_animation(kind='fea', vtu_path=...,
    save_path='x.mp4'|'x.gif'|'x.png'). field='von_mises' grows displacement and stress together
    (exact for a linear study; with contact, bolts or yielding only the full load was solved and the
    frames say so). field='mode_1' swings a vibration mode or grows a buckling shape; neither has a
    real size. field='temperature' plays a transient run; solve it with 20 to 40 transient.frame_times_s.
    there_and_back=True repeats without a jump, background is dark|light|transparent (not MP4), show
    picks from legend, outline, scale, footer, and frames_dir keeps the PNG sequence. In the app the
    same is under Results > Animation > Export.

  Human workflow (Topology tab): New Study (needs an open part with solid geometry) → Method
    (physics, method, objective, volume budget, limits; only supported pairs) → Material →
    Fixture / Force / Pressure / Heat / Flow (pick faces in the viewport; load cases in the
    boundary panel) → Preserve / Exclude → Mfg. Rules → Mesh → Run (progress, Cancel) →
    Results: convergence history, constraints, manufacturing checks, artifacts. "Show in
    viewport" overlays density/fields; Export copies a run file to a path you choose
    (surfaces only when geometry is valid); Compare sets a baseline run (metrics compare only
    for the same physics, objective and units); "Use these settings" restores a run's scalar
    settings. Every run is retained in the study, and the setup stays editable (locked only
    while a run is active). Reopening or renaming unchanged geometry keeps retained runs
    current; runtime document IDs and study history are excluded from the source digest.
    Runs made on other geometry are marked stale; model-tool runs are flagged unverified
    against the editor's geometry digest.

  Return to CAD: Results → Result geometry and export → Continue in CAD. A valid,
    available, non-stale surface opens as a separate solid in Model / Feature Manager;
    the source part and retained study remain unchanged. Add or cut features, then save
    the new part as .step+. The imported base is faceted geometry, not recovered sketches
    or smooth parametric history. Coplanar triangles share planar faces for selection.
    Solver convergence and feasibility do NOT establish valid reconstructed geometry;
    disconnected/invalid results cannot continue in CAD. DFAM checks remain separate.

  Model workflow: topology_capabilities → run_topology_optimization(study=…, background=True)
    (saved into the document as type "topology" BEFORE the solve, so the GUI shows it) →
    wait_job (standalone tool call, not a long-running eval cell) / get_job →
    sim_cancel(job_id) to stop → read ok / converged / feasible separately,
    result.constraints, the reanalysis, manufacturing checks and artifacts.
    run_topology_optimization(study_id=…) re-runs a GUI-authored study exactly as stored.

  Model limits:
    flow / cht: steady incompressible Stokes-Brinkman on MINI elements. Refused
      (flow_regime_invalid) when the prescribed-inlet Reynolds number exceeds 1 or when the
      solved velocity bound does. That covers pressure-driven flow the inlet check cannot see.
      No Navier-Stokes, no turbulence. Solid is a Brinkman resistance with finite leakage,
      reported (cht: thermal.heat_leakage). More than 1.5 M flow unknowns refuses
      (problem_too_large).
    cht: steady advection-diffusion with a constant fluid heat capacity rho_f*cp_f on the
      superficial velocity (energy-conservative) and interpolated conductivity; one-way
      flow → heat coupling.
    thermomechanical: one-way steady coupling (temperature drives thermal strain), linear
      elastic.
    multiphysics: steady one-way couplings; film coefficients do not follow the design.
    All physics are linear and small-strain: no contact, plasticity, geometric nonlinearity,
      post-buckling or design-dependent convection.
    The output is a mesh surface plus fields, NOT a reconstructed parametric CAD feature
      history.
    print_ready stays false. A DFAM check of the surface (model-tool runs) is evidence, not
      a print gate, and nothing is sliced automatically. Slice the exported surface.stl with
      slice_part; only its passing G-code check makes a part print-ready.

SIMULATE WORKSPACE (host GUI): every live simulation family has guided setup plus
  exact numeric fields, and Advanced parameters lists the remaining settings as
  labelled fields with units, including keys an agent added. Gestures are
  additive conveniences, not substitutes for solver parameters:
    Structural / modal / buckling / contact / fatigue / frequency-response /
      thermal FEA: click a setup tool, then each model face it applies to (click a
      face again to remove it, Esc to finish), or drag the tool onto a face or a
      face into a boundary well. Boundary chips identify targets;
      exact vectors, magnitudes, materials, mesh and solver controls remain editable.
    Topology: target wells cover all supported physics, preserve/exclude regions
      and manufacturing controls; keys an agent added are kept and stay editable.
    External flow / thermal CFD: one field per value; drag it or click to type.
      Fluid and surface presets fill in values that stay editable.
    Motion: click or drag a mate into a driver, reorder drivers, and edit exact
      sweep/dynamics controls. Driver identity follows the mate, not its row index.
    EM: click/drop waveguide presets or an STL, then edit custom geometry,
      excitation, spectrum, ports, boundaries and supported solver controls.
    Electronics: device/source/probe palettes complement exact operating-point,
      DC, AC and transient settings; PCB thermal and heatsink handoffs retain
      their native mesh, schedule, source and thermal-interface parameters.
    Firmware: the simulation panel and Firmware workspace share editable native
      scenarios and event tracks, and pass or fail checks (serial text, pin level, changes
      or period) as fields; scenario files can be loaded/dropped.
    Hydraulics: choose a Start template (power unit, cylinder circuit, motor circuit)
      or blank; drag components from the canvas toolbar and click two ports to connect.
      Delete removes a selection; Ctrl+Z undoes. Ribbon Simulate runs when ready and
      opens Results. The 3D Layout placement card appears only in 3D view; selected
      component editors retain 3D position fields. Components, hoses, fluid, simulation
      settings and handoff parameters remain fully editable.
    Piping: drop model faces into route endpoint wells; click/drop named ports
      into network/internal-flow boundaries; vessel and duct presets retain
      custom geometry, operating conditions and native solver definitions.
  Apply validates and commits a native draft atomically; Revert reloads the
    current definition. Invalid/stale drafts are retained for correction, not
    silently substituted. Unknown metadata and inactive settings survive edits.
    Native run requests use the committed supported parameters; document/source
    identity and resource-governor limits are not user-overridable solver fields.
  Background capability/project discovery does not interrupt a drag or Apply.
    Active document requests and solves still block conflicting setup changes.
  Leaving solver results or changing their setup restores the editable model
    and face picking. Temporary result meshes never replace the part's model cache.
  Drag payloads are fenced to their originating document/study or panel
    generation. Repeating the same face in the same boundary role does not
    duplicate its load; dropping it into a different role is an independent BC.
  Face unions use {facesets:[...]} with nonempty terminal children, preserving
    each child's points/tolerance/normal/surface rather than flattening disjoint
    samples into one envelope. One authored force stays one force over the union.
  Setup remains editable when an optional backend is unavailable; Run reports
    that capability limit rather than changing physics. Thermal CFD needs
    OpenFOAM; antennas and metal inside waveguides need openEMS. Contact/proxy, qualitative
    flow and firmware electrical-model limitations remain explicit in results.
  Multiphysics handoffs use aicad.simhandoff/1. Worker seam:
    services/sim/multiphysics_rpc.py (sim_caps / sim_run_contact /
    sim_freq_response / ecad_thermal_handoff / heatsink_select / piping_verify_cfd).
```

