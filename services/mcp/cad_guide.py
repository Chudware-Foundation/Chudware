"""cad_guide topic texts + the cad_guide_text(topic) dispatcher (split out of cad_tools.py).
Consumed by the cad_guide tool (cad_doc_tools), tools/manual_gen.py, and re-exported
through the cad_tools facade."""

from pathlib import Path, PurePosixPath
from services.agent import protected_assets
from .cad_common import cb  # noqa: F401
from .gear_guide import SPUR_GEAR_GUIDE
import os
import re
from inspect import cleandoc


# --------------------------------------------------------------------- the guide text

_GUIDE_PROMPTS = ["overview", "review", "simulation", "motion"]


def _prompts_dir() -> Path:
    d = os.environ.get("CHUDWARE_PROMPTS_DIR")
    if d and Path(d).is_dir():
        return Path(d)
    # Fall backs: the staged dist prompts, then the repo source prompts.
    staged = cb.dist_dir() / "app" / "services" / "agent" / "prompts"
    if staged.is_dir():
        return staged
    return cb._repo_root() / "services" / "agent" / "prompts"


def _source_prompts_dir() -> Path:
    return cb._repo_root() / "services" / "agent" / "prompts"


def _read_prompt(rel: str) -> str:
    # A staged dist copy can predate a sheet added in the source tree; fall back to the
    # source prompts so a new topic is reachable before the next stage.
    if protected_assets.packaged():  # release sidecars compile the prompts in; no files ship
        return protected_assets.prompt(rel) or protected_assets.cheatsheet(rel) or ""
    for base in (_prompts_dir(), _source_prompts_dir()):
        try:
            return (base / rel).read_text(encoding="utf-8")
        except OSError:
            continue
    return ""


def _cheatsheet_names() -> list:
    names = {p.stem for p in map(PurePosixPath, protected_assets.cheatsheet_names())
             if p.parent.name == "cheatsheets"}
    for base in (_prompts_dir(), _source_prompts_dir()):
        names.update(p.stem for p in (base / "shared" / "cheatsheets").glob("*.md"))
    return sorted(names)


_SIM_GUIDE = """\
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
"""

_MOTION_GUIDE = """\
MOTION / KINEMATICS GUIDE — make an assembly MOVE, and check it clears as it goes.

Load cad_skill(name="simulate") before mechanism work. simulate_motion drives one or more
synchronized angle/distance mates and re-solves the graph at each computed sample. It returns
body world poses plus per-frame overlap/clearance findings, not continuous-path proof.
Long trajectories may return trajectory_digest instead of trajectory; its frame rows
summarize every sample and list every colliding frame's pairs (hits: component ids a/b with
overlap_mm3, or distance_mm for a clearance hit; names in component_names), with worst
frames and per-component motion. Use detail="full" when all frame poses are needed; steps
are capped at 200 and overlarge replies are refused.

EVIDENCE / COST FIRST
  * Guard ok:false before indexing trajectory: refusals/timeouts need not contain it. Never
    fabricate a trajectory. ok:true means completed, NOT collision-free.
  * Read EVERY computed frame's collision_detail/collisions. Top-level interference.detail
    is FIRST HIT ONLY, never a union; baseline overlaps are not automatically permitted
    joints. Justify accepted pairs separately, rather than hiding them as known contacts.
  * Sampled-clear requires check_interference=true, interference.complete=true,
    frames_checked==steps, all frames converged/pose-valid and no hits. Missing geometry,
    failed pairs, null unchecked evidence or failed poses are incomplete, not clear.
  * min_clearance_mm=0 checks overlaps only. A positive threshold requests expensive exact
    distances for candidate pairs below it, not a cheap tolerance adjustment or a global
    minimum-distance table. Start with a short overlap sweep; budget clearance deliberately.
  * Print the existing result before rerunning slow work. status="still_running" /
    in_flight=true after timeout means not cancelled: an identical call in the same run
    joins the original work, never restarts it. Do not change args to duplicate live work.

SCOPE: kinematics by default — position (and, by sampling, velocity). Pass dynamics={...} (even
{}) to ALSO run RIGID-BODY INVERSE DYNAMICS on the same sweep: mass/inertia from each component's
geometry and applied material (or explicit densities/masses, then default_density_g_cm3).
Missing density is refused rather than guessed. Inspect dynamics.bodies[].density_source.
It includes gravity, applied forces/torques, viscous damping, and JOINT REACTION wrenches
solved through the mate constraint jacobian (per-frame min-norm least squares; V&V'd against analytic pendulum +
slider-crank reactions). The result gains a `dynamics` block with per-frame reactions,
per_joint_worst and worst_case. Contact dynamics is still out of scope.

MOTION → FEA: motion_fea_handoff(component, fixtures, stop=…, at="worst"|t_s) chains it —
worst-instant joint reactions load that component's mate faces, gravity and inertia load the whole part, and
run_fea_static answers "is this link strong enough at the worst instant" in one call,
conforming to aicad.simhandoff/1 (see cad_guide('simulation'), CROSS-SIM HANDOFF).

HOW TO USE
  1. Build an ASSEMBLY with asm_add_component + asm_mate, ground the base, then
     solve_mates. Every moving joint needs a mate: a driven revolute angle uses
     value={"value":0,"axis":[ax,ay,az],"axis_point":[px,py,pz]}
     from the measured WORLD-space hinge line. Concentric+coincident seat the
     pivot; an angle/distance mate defines the scalar you drive. Fixed
     interfaces use coincident/concentric/lock mates.
     `at` is only a starting pose, not a persistent joint relation.
  2. simulate_motion(mate_id="m3", start=0, stop=180, steps=48) sweeps that
     joint's range with interference at each sample; repeat for each joint.
     Use drivers=[{"mate_id":"m3","start":0,"stop":180}, ...] for a synchronized
     multi-joint sweep. Do not hand-roll forward kinematics in Python or build
     throwaway pose assemblies.
  3. Read trajectory[i]: bodies[j].transform is row-major world 4x4; converged,
     max_residual/worst_mate/tolerance, dof/residual_dof and pose_check describe that pose.
     collision_detail has stable component_a/component_b, overlap_volume_mm3 for overlaps,
     or distance (mm) and warning="below min clearance". collisions contains the same
     hits with overlap_volume_mm3 defaulted to zero: zero volume can still be unsafe.
     interference is true for known hits, false only for complete clear checks, or null
     for unchecked/incomplete checks without known hits; interference_complete,
     pairs_checked/pairs_reused, pair_failures and geometry_failures expose coverage.
     Counts/geometry_failures may be absent on unchecked frames. Reused pair results
     (reused=true) at unchanged relative poses count toward pairs_checked, not missing work.
     Known hits survive incomplete checks. The loop playback copy is not another check.
     interference.first_collision_step / first_collision_values ({mate_id: value}) and
     detail describe the first hit of either kind. For each kind read frame.overlap
     and below_min_clearance, and interference.first_overlap_step and
     first_clearance_violation_step. With several drivers read
     driver_values and first_collision_values: frame.value, mate_id and
     first_collision_value name only a single driver and are omitted then. The top-level
     pose_check is {ok, failed_frames}; each frame keeps its own pose_check. tolerance is per frame, 1e-9 x max(1, L/100 mm)
     (capped at 1e-6) for the largest coordinate L the solve touches, so it moves as parts
     move. Angle sweeps retry a failed residual <= 1e-7 with base 1e-7 (cap 1e-6).
     Converged means every mate residual <= that frame's tolerance.
     Live poses/mates/history never change: it solves a snapshot.
     For a virtual hinge, zero preserves the authored relative orientation, including
     any initial yaw. asm_edit_mate takes a WORLD pin like asm_mate. To reuse the
     stored pin, set axis_frame:"local" on the edit. Scalar edits preserve the pin.
     ANGLE SIGN: an angle mate's value is b's rotation relative to a about the hinge axis,
     right-hand rule (thumb along the axis, b turns the way the fingers curl). The axis is
     value.axis as authored; a derived pin axis points along a's +X/+Y/+Z for a pin on that
     local axis (generally: positive dot product with (5,2,1) in a's frame). About +Y, +30
     swings b's +X end toward -Z. Values fold into (-180, 180].
  4. To record a Motion study in the open assembly, use persist_study=true
     (result `motion_study.view`); the default is read-only. A motion_study_error
     reports a failed save. Sweep envelope, turning-radius and film
     helpers do not persist a study.
     A rendered .mp4/.gif is a file, not a study — a film of another assembly file is not a
     study of the open one. To make the OPEN assembly's study available for playback, run
     simulate_motion with persist_study=true (re-sweeping the same joints replaces its study).

TIPS
  * More `steps` = smoother playback and safer against a re-solve flipping a tight mechanism to a
    mirror pose (positions carry forward step-to-step, so a fine sweep stays on one branch).
  * A single angle/distance mate under-constrains a free body (it removes one DOF of six); pin the
    unwanted DOF with extra mates (e.g. a `parallel` to keep a planar linkage in-plane) so the
    driven pose is unique.
  * More samples improve resolution but never prove continuous clearance. Report the
    actual assembly/revision, ranges, computed sample count, threshold and all findings;
    an overlap-only or threshold sweep does not measure a global minimum clearance.
"""

_ASSEMBLY_GUIDE = """\
ASSEMBLY GUIDE — put SEPARATE PARTS together so they actually fit (mates + solve + checks).

TWO WAYS TO ASSEMBLE
  A) TRUE ASSEMBLY (mates — SolidWorks/Onshape model; use for anything that must fit or move):
     components are SAVED PART FILES placed by a mate solver. Gives per-component identity
     (BOM), mates, kinematics (simulate_motion), exploded views.
  B) MULTI-BODY PART (quick static stack-up): import_part(into=doc) / make_standard_part then
     `transform` features with explicit coordinates. No mates, no motion — fine for a weldment
     or a one-off clearance check, wrong for a real mechanism.

TRUE-ASSEMBLY WORKFLOW
  0. For a multi-part mechanism, write a short design/layout.md in the project
     with fs_write (read/amend it if already present): joint axes, link lengths,
     motor/horn interfaces, clearances, fasteners. Choose stated fit tolerances
     or shims and start building within a few minutes, not after extended thought.
  1. Build/obtain ONE part at a time: new_part + add_features,
     make_standard_part for catalog hardware, or import_part for acquired CAD.
     describe_part/measure_part, then save_part(path) to editable .step+ before
     starting the next.
  2. new_assembly("motor_mount") once a saved base exists; add each component
     and its mates as the part becomes available, not after all parts are done.
     An open assembly of exactly that name is resumed. Any other name is a new
     document: "motor_mount_v2" next to an open "motor_mount" creates the new file
     and reports the original as `earlier_version`; to revise the original instead,
     keep its name and edit it in place (plm_timeline / plm_rollback).
  3. asm_add_component(path, fixed=True) grounds the base (first defaults fixed);
     doc_id is the destination assembly. To place an open part with a backing file
     use source_doc_id instead of path, also in components rows. Save a new part first.
     Compare solve_mates source_status.snapshot across solves for changes to the
     source inputs, even after a live refresh. check_interference counts component
     pairs. To check bodies within one component, run it on that source part.
     `at` gives only a starting pose for
     the solver, never a substitute for mates on moving/fixed interfaces.
     A caller-typed relative path is selected-workspace relative, not relative
     to the assembly file or worker cwd. With no workspace, use an absolute path.
     Several at once: asm_add_component(components=[{"path":...,"name":...,
     "fixed":...,"at":[...],"rotate":[...],"angle":...}, ...]) inserts them in one
     atomic call (every path checked first) and returns one row per component.
  4. asm_mate(mate_type, a, b, ...)                 constrain pairs of faces/edges:
       a/b = {"component": "k1", "query": {"of":"face","side":"top"}}
       The query is the SAME plain-word geometry query as query_geometry, resolved against
       that component's SOURCE PART, and must match exactly ONE face/edge (narrow with
       pick/near/count; the error lists candidates when it matches several).
       A face/edge sid tag read off describe_part, query_geometry or a render tile
       ("F2bb10f") also works: "query": "F2bb10f", "query": {"sid": "F2bb10f"}, or
       {"component": "k1", "sid": "F2bb10f"} — part-frame or assembly-frame sids alike.
       mate types: coincident, parallel, perpendicular, tangent, concentric, lock;
       distance (mm) and angle (degrees) require value. gear requires value={"ratio":r};
       screw requires {"pitch":mm/revolution}; rack_pinion accepts {"pitch_radius":mm}.
       distance_limit and angle_limit require {"min":...,"max":...}; hinge accepts
       optional limits and an axis/axis_point virtual pin. slot, profile_center and
       cam_follower use two operands. width needs extra=[second jaw plane], symmetric
       needs extra=[symmetry plane]; angle and hinge also accept extra references.
       Alignment is type-specific: planar coincident with align="aligned" requires
       opposite outward normals; planar parallel with "aligned" requires the same
       direction. For planar distance, normal · (point_b − point_a) = sign × value:
       sign is +1 for "aligned", −1 for "anti"; normal is the first planar reference's
       normal, or the second if the first is not planar. Example: a left-face normal −X
       with b displaced +30 mm requires value=30 and align="anti". A cylinder's axis
       sense follows how it was modelled, not which way a boss or bore faces, so leave
       align out of a concentric (or axis-to-axis coincident) mate: the engine takes the
       branch nearest the current poses, so a boss seated in a hole is not turned over,
       and reports it (align, align_chosen); asm_edit_mate align flips it. Inspect returned
       reference directions and signed-distance branch; queries and candidates are in
       source-part coordinates, while solved placements are in the assembly frame.
     SEATING PATTERNS (what a person clicks in SolidWorks):
       bolt in hole      concentric (shank ↔ bore) + coincident (head seat ↔ plate face)
       motor on bracket  concentric (pilot boss ↔ pilot bore) + coincident (flange ↔ plate)
                         + parallel or a second concentric (bolt ↔ hole) to stop spin
       pin joint         concentric (pin ↔ bore) + coincident/distance for axial position
     MATE EVERY JOINT: driven revolute = angle mate with
       value={"value":0,"axis":[ax,ay,az],"axis_point":[px,py,pz]}
       (measured WORLD hinge line);
       concentric+coincident seats a pin and its axial position; fixed servo
       pockets and horn-to-link interfaces use coincident/concentric/lock.
  5. asm_mate solves after each add (solve=True default) — or call solve_mates() explicitly.
     Read the new mate's satisfaction status, residual/tolerance, total and omitted
     counts; rank/DOF alone does not prove satisfaction. After a source part changes,
     a mate face whose SID still names exactly one face on the same plane (or the same
     cylinder axis and radius) is accepted when its area changed by at most 10% (a
     blend or chamfer trimmed it): the mate reports reference_drift and the solve stores
     the face's current fingerprint. A bigger change leaves the mate unresolved with
     needs_review and the old/new area; check the face, then re-issue the ref with
     asm_edit_mate. Any other unresolved changed source reference reports
     source-frame candidates as suggestions, not automatic remaps; inspect and choose,
     never guess. Physical body_count counts solids while
     logical_member_count counts compiled members.
  6. VALIDATE: describe_assembly() (world bboxes + solve status), check_interference()
     (clashes + tightest clearances; min_clearance_mm flags too-tight fits), interface_check
     (do hole patterns/axes actually line up), measure_between (spot dimensions).
     check_interference members= (also components=) accepts component IDs or member names;
     a suppressed or unknown component ID is refused by name, never narrowed away.
     describe_assembly ok reports narration success; inspect fit and warnings for completeness.
     Automatic hole/shaft matches need about half a cylinder and axes within 5 degrees.
     Check smaller arcs or larger tilts with measure_between. Unmatched hole lists include
     features outside the other component, but only nearby ones raise warnings.
     interface_check separates differing hole diameters from positional error; pass fastener
     for nominal clearance (not grommet/head fit). Require a seat with two world face SIDs
     in contact_faces=[{"component":"k1","sid":"F..."}, ...]. Disjoint coplanar faces fail
     an explicit seat check. A mate alone can align datums, so separated coplanar faces
     skip with a warning. Nonzero distance mates do not request contact. Read each pair's
     contact_plane.status even on overall pass. Skip is unverified. Pass needs aligned
     planes and face_distance_mm <= 1e-6 mm. Edge or point contact cannot prove bearing area.
     Read clearance_status and clearance_tolerance_mm: within_tolerance is uncertain, not a
     definite pass or violation (the current uncertainty band is ±0.000001 mm).
     clearance_mode="threshold" gives distance_lower_bound_mm (from bounding boxes) only
     where it is positive; a pair whose boxes overlap but whose solids do not has
     distance_status="not_measured" and no bound. Violations are in clearance_violations.
     In direct in-app threshold checks, a paged overview may omit unmeasured rows and
     repeated part bounds. Set clearance_limit to see a full page or include_parts=true
     for bounds. Use include_coincident=true for contact. A summary then gives contacts_total.
     query_geometry on an assembly gives each match's component (+ component_name, body,
     topo, and owner_feature in that component's own part when it is a native part), so
     coaxial faces of different components are told apart by id, not coordinates.
     Continue with offset=next_offset from the page you read. A shortened direct in-app
     page continues after visible matches. The saved full page carries its own next_offset.
     For large in-app interface_check summaries, read status, check_counts (skipped
     checks remain unverified), finding_counts and finding_examples. Load the complete
     JSON from _truncated.full_result when available or narrow components to two IDs.
     Additional checks include assembly_dof, mate_fit_check, fastener_check,
     tool_access_check, disassembly_check and bom_consistency_check. They do not
     replace interference or interface checks: inspect each result's scope,
     assumptions and not_evaluated findings. Missing evidence, unchecked paths,
     and unmodeled conditions are not passes.
  7. Drive EACH joint over its range with simulate_motion(mate_id, start, stop)
     and swept interference, not hand-rolled kinematics or throwaway pose
     assemblies. save_part(path) the mated assembly .step+; simulate_motion
     restores the starting pose after the study.
  8. EXPLODED VIEW (BOM sheets, assembly instructions): author it in the SAME assembly,
     never as a second assembly of offset copies.
       add_features([{"op":"asm_explode_step","components":["k3","k4"],
                      "direction":[0,0,1],"distance":40}])
     appends one offset per component (direction is normalised; "+z"/"-x" also work; steps
     on the same component add up; "stage":0,1,2… makes steps take turns instead of moving
     together). Without steps the engine plans the view itself: parts leave one after another
     along their bores, faces or the world axes, and none passes through another. Prefer
     that plan; your own steps are not checked for collisions. asm_explode_auto {"scale":1.0}
     stores it as steps to edit (scale = room between parts); asm_set_explode
     {"steps":[]} clears them. Offsets apply on top of the solved poses: mates, transforms
     and the BOM are unchanged, and a mate-driven component explodes like any other.
     Hide a top-level component for previews and the saved viewport with add_features
     ops=[{"op":"asm_edit_component","id":"k2","hidden":true}]. Use false to show it.
     Hidden components still participate in mates, mass, interference and the BOM.
     A temporary viewport override does not change the document.
     render_part(exploded=True) / render_views(exploded=True) render it,
     list_world_bodies(explode=True) gives exploded boxes, and the app's Explode command
     toggles it. Deleting a component drops its steps.
  Iterate on the saved feature trees when fits change; parametric geometry is
  cheap to edit. Never spend more than a few minutes deliberating without a
  file or CAD change.

BEST PRACTICE (structure)
  * Build DEEP products as SUBASSEMBLIES — each its own .step+, mated into the parent —
    never one monolithic file. It keeps mates, interference checks, and the BOM legible.
  * Before a large assembly build call assembly_plan_review (extract-subassembly / group /
    split-multibody advice) and use cad_graph to TRAVERSE an existing assembly's structure
    and dimensional links.

GOTCHAS
  * asm_* ops REQUIRE an assembly doc (new_assembly) — they are rejected on a part doc.
  * Component/mate edit and delete ops require `id` as a nonempty string, e.g.
    {"op":"asm_delete_component","id":component["id"]}, not the whole returned object.
    Missing or wrong-type ids return invalid_op with the failing operation index;
    the whole batch stays unchanged.
  * Components reference source FILES, but an open path-backed source supplies its current
    committed geometry: edits, undo/redo and revert update direct and nested assemblies
    immediately without saving or a manual solve. Agent edits persist automatically
    unless human edits are pending; discarding a human draft restores saved geometry.
    Collision checks, measurements, rendering and activation also refresh disk-only
    descendants, including one below an unchanged child assembly. Stored relative sources
    remain assembly-file relative, distinct from workspace-relative asm_add_component paths.
  * A transform cannot override a live mate on a floating component. The guard uses the
    FINAL batch state: delete/suppress every such mate and transform in one atomic batch,
    or ground the component with fixed:true. Remaining, new or re-enabled mates still own
    the pose; drive their values instead. Grounding followed by ungrounding is not a bypass.
  * residual_dof uses the same accepted constraint rank as mate classification, so an
    offset rigid lock chain does not gain fictitious freedom from model scale.
    Mechanism dof additionally includes explicit angle drives: every solved reply carries
    dof = residual_dof + driven_dof (angle mates with an axis line) from the first mate on,
    so residual_dof 0 is "fully placed with the drives held". Neither number proves
    convergence: check converged, residual/tolerance and unresolved mate reasons separately.
  * converged is the mate solve alone. A component that failed to rebuild sets
    complete=false (reason component_rebuild_failed, source_problems names it) and its
    mates report on_failed_component; it never turns a converged solve into "did not
    converge". add_features keeps an asm_edit_component batch whose re-pointed source
    fails to build and names it under component_failures, so a copied assembly can be
    re-pointed one source at a time. Inserting a component whose source fails still
    rejects the batch.
  * A mate that fails to solve can leave a part shoved aside, and later mates keep it there: a
    concentric allows any slide, an angle or hinge with axis_point locks the part where it
    stands. Delete the failed mate, put the part back (asm_edit_component transform), then
    re-mate. End with render_part: "no interference" also holds for a lid beside its box.
  * An unconstrained component has 6 DOF: a single concentric leaves it free to slide+spin —
    add the seating coincident (and an anti-spin mate) before trusting positions.
  * Set the FIRST component fixed (default) so the solve has a ground.
"""

_OVERVIEW_HEADER = """\
Chudware MODELING GUIDE (C++ parametric engine — same as the desktop app).

WORKFLOW
  1. new_part(name)                         start an editable part document.
  2. add_features([ ...ops... ])            build with standard features (vocabulary below).
                                            Returns per-feature status + body count + volume
                                            so you can see a dropped cut or a stray body.
                                            A raw running reply is a job handoff: wait_job(job_id),
                                            then inspect result. The checked helper returns a still-running job as is.
                                            A `sketch` feature should carry geometric RELATIONS
                                            (coincident/horizontal/parallel/tangent/...) + DRIVING
                                            DIMENSIONS, not loose geometry; check_sketch("s1")
                                            reports dof + conflicts so you can reach fully-defined.
     preflight_ops(ops)                     OPTIONAL but recommended before big edits: dry-runs
                                            the planned ops on a shadow clone — checks dangling
                                            refs, impossible fillets, hole-through-nothing, and
                                            downstream feature breaks — WITHOUT touching the live
                                            doc. Returns aicad.preflight/1 with advisory_items.
                                            A fail verdict is advisory (never blocks); add_features
                                            runs preflight automatically on non-trivial batches.
                                            A suppressed run (trivial batch, CHUDWARE_PREFLIGHT=0,
                                            or a preflight error) returns verdict "skipped" with
                                            the reason in skipped/skipped_detail.
                                            It uses the SAME normalization and sketch
                                            auto-definition as add_features. Pass the same
                                            auto_define=False to both when leaving sketches free.
                                            An invalid fillet/chamfer solid is rejected even if
                                            OCCT reports construction success. Atomic failure keeps
                                            the prior live tree/revision; structural_findings uses the
                                            rejected candidate and native feature error. No model is
                                            called on failure; regen_diagnose proposes a fix on request.
  3. render_part()                          Start with a plain isometric view. For counting
                                            use view="top" or another face-on view. Add
                                            depth="color" for recesses. component_colors=True
                                            shows instance IDs in assemblies and body IDs
                                            in multibody parts such as STEP imports. Use
                                            section= for hidden geometry. target="f2" frames
                                            one close-up. view="grid" requests four planned
                                            views with face IDs and a coverage caption.
                                            Use the XYZ axes for orientation and follow
                                            ID pointers to their dots. A visible face
                                            can lack a tag when there is no clear path
                                            to a label off the part.
                                            render_part(view="right" |
                                            {"azimuth":30,"elevation":20} | "auto") = one
                                            single shot ("auto" = the planner's best
                                            camera); a view name that is not a view is an
                                            ERROR listing the valid ones. distance=0 or null
                                            auto-fits; target="k9" selects an assembly component.
                                            target= and emphasize= are aliases: pass ONE.
                                            Plain rendering is read-risk; passing save_path or
                                            display_quality makes the call write-risk.
                                            save_path is absolute (or project-relative);
                                            with a project folder configured it must lie
                                            inside it. A refused path (also on
                                            render_animation) is {ok:false,
                                            code:"save_path_refused"}. The
                                            file-writing inspect_native_files is write-risk.
                                            Error replies include error and code (optional
                                            hint/detail). engine="private" warns that the
                                            engine does not share documents with the app.
                                            section="top"|{"plane","offset"}|{"origin",
                                            "normal"} (+ "flip") cuts every shot on THAT plane
                                            (render_part, inspect_part, contact_sheet).
                                            render_views() = the planner's
                                            7-view set (views=[...] for a fixed drawing set);
                                            contact_sheet() = the 4-view grid or named views.
                                            inspect_feature(target): planner close-ups +
                                            whole-part context with dims and a describe_part
                                            excerpt; inspect_part(target) one framed close-up;
                                            look_around(target) N planner angles. Numbers
                                            first — do not render after every mutation.
  4. measure_part() / query_geometry(q)     volume_mm3 is also top-level; mass properties
                                            including mass_g remain under result["mass"].
                                            inspect_section reports the whole plane;
                                            target_center is refused, not a crop.
                                            owner=feature ID/name restricts raw engine ownership
                                            before geometric predicates (boolean-regenerated faces
                                            can be included). Page with offset/page_size; count is
                                            a selection cap. ambiguous_sids identifies shared SIDs.
     set_material("aluminum" | {color,...})  store a named engineering material; its look
                                            follows (explicit colour dicts are visual-only).
  5. run_fea_static(...) / run_cfd_flow(...) prove it (see cad_guide("simulation")).
  6. Native .step+ persistence              Agent edits persist automatically unless human
                                            edits are pending. save_part(path=...) chooses
                                            an explicit editable destination when needed.
  7. export_part(fmt) / make_drawing()      hand off an interchange/mesh file or drawing.
     Assembly STEP files carry component names on the placed solids where possible.
     A component with several solids can repeat a name. Match describe_part(detail=False)
     refs to list_world_bodies positions after import. Keep the native assembly for mates.
     export_part(fmt="draw+", doc_id=<drawing_id>, path="sheet.draw+") saves a standalone
     native drawing; save_part instead takes its open source part/assembly.

Prefer structured geometry queries: {"of":"face","side":"top"} for the top face,
{"of":"edge","parallel":"z"} for vertical edges. Simple side words and recognized
tokens are accepted, but free prose does not preserve arbitrary conditions or
coordinates. Inspect matches with query_geometry before editing; use explicit
near/count/pick predicates when needed. cad_guide("review") explains the annotated render.

ASYNCHRONOUS SHARED WORK
  Agents may edit the same or different documents without exclusive custody.
  Explicit delegation settings govern the depth cap. Without a setting, an explicit
  request to use subagents can enable delegation for the turn.
  Pass doc_id explicitly in delegated/shared work; each embedded agent otherwise
  has its own current part. A bare call never adopts another agent's AI document.
  list_parts() plus an explicit doc_id joins existing work without changing the
  human's viewport. Closed handles refuse rather than redirecting to another part.
  Live turns retain opened, attached or read documents between tool calls. If a
  doc_not_found gives an exact import_part(path=...), use that saved
  file; otherwise check recover_parts(all=True) before reopening an older file.
  The engine serializes atomic edit batches in arrival order. A later valid edit
  to the same feature wins; this is not a semantic merge. Read current geometry
  before dependent edits, share feature ids and interfaces, and verify the combined
  part after writers finish. In-app list_tool_categories(category="handoff")
  shows available handoff tools. Claims are optional work notices, never permission
  or a reason to wait for release. Save the final native revision.

EMBEDDED PYTHON EVAL
  Await CAD calls and check ok:false before reading success-only keys. Tool replies
  have different shapes: inspect the returned object rather than assuming fields from
  another tool. Forwarding helpers use a positional-only selector:
    async def cad(tool_name, /, **args):
  This leaves name= (and even tool_name=) available inside **args for the CAD tool.
  cad_guide("eval-helper") gives the checked transport helper. It returns the
  result's details, already decoded: structured results are objects or arrays,
  while cad_guide and cad_skill results are plain text. Do not JSON-decode strings.
  A refused call returns {ok:false, error, ...}, so check ok first. Oversized
  results are at details._truncated.full_result.
  tool.X failing with "registered but not available" means call enable_tools(tools=["X"]) first.
  tool.X(...) is async: without await it returns a coroutine and never runs, and the next
  line fails with a TypeError such as "argument of type 'coroutine' is not iterable".
  A reply with status:"running" and a job_id has NOT been applied yet, though ok is true:
  end the cell and call wait_job(job_id) as its own tool call.
  The helper loads structured _truncated.full_result and spilled text JSON before checking ok or using fields. Recover the saved reply,
  not a second execution.
  Prefer summary/feature-filtered get_part reads; print only needed fields.
  Inspect diagnostic findings even when a completed validation reports ok:false.
  Running an inactive CAD tool (bash command or tool.<name>()) enables it for the
  conversation, subject to tool policy; run it again afterwards. Discover names with
  list_tool_categories. If explicitly using enable_tools, wait for it to succeed before
  running that tool in another call.

PRESENTATION & SAVE DISCIPLINE
  The part you create or edit opens in the viewport by itself, and only the newest AI
  part stays open: older AI parts close (they stay live and reachable from Artifacts),
  so build in one document at a time. The user's own parts, parts they have edited
  and a tab they closed by hand are never closed or reopened by this, and unsaved
  user edits keep the viewport. A part you only opened stays hidden, and editing a
  component last leaves it in view instead of its assembly: end with what the user asked
  for on screen, calling show_in_app(doc_id) if it is not (it does not save or take custody).
  Documents the user opens themselves remain live and keep receiving your edits.
  Agent edits persist automatically (to the part's file or the project folder) unless
  human edits are pending; never ask the user to save AI work. With no project folder
  and no file yet, a part stays live in the engine with crash recovery: add_features says
  persisted:false and explains it once in persistence_note; save_part(path=...) gives it
  a file that later edits are saved to. AI recovery is automatic when the backing file
  is unchanged; conflicts are retained for agent recovery. External file rewrites refresh open documents unless
  human edits require conflict resolution. Use save_part for an explicit destination;
  save_part(cache="result") leaves out the build checkpoints (cache.ckpt), which on a long
  tree can pass 100 MB, for a part kept in git; "none" also leaves out the display mesh.
  TRIAL PARTS: a test cut, a probe, a study variant or a reproduction the user did not ask
  for is new_part(name, scratch=True) or new_assembly(name, scratch=True). It is saved in
  the reply's scratch_dir, never in the project folder, and so are its exports and saves
  without a path. close_part deletes it; leftovers go after a week. save_part(path=...) into
  the project keeps one as an ordinary part.
  close_part(discard=True), also close_part(save=False), discards any other document.
  A part new_part made gets no file while it is empty (persisted:false with a
  persistence_note); its first feature writes it into the project folder. When a discard
  closes the document it also deletes that auto-saved .step+ (removed_files); a file
  that existed before, or that save_part, export_part or the app saved, is kept, and so
  is the file of a document another holder keeps open.
  close_part replies ok:true only when the document closed. ok:false with
  code "document_still_open" means you detached but a holder keeps it open (held_by:
  other_writer, unsaved_human_edits, user_document or agent_run_or_edit_hold; list_parts
  rows carry held_by too); its name and file path stay bound. save_part to such a file is
  refused with path_bound_to_other_doc naming other_doc_id: edit and save that document,
  or build a replacement with new_part(name, fresh=True) and save it under a new path.
  Sharing edits or presenting a document never requires exclusive ownership.
  An edit refused because the user has a feature form open on that document changed
  nothing: ask them to finish or close the form, or work on another document meanwhile.
  For large new STEP parts, import_part(display_quality="draft") builds a lighter
  display mesh with the same exact geometry. Omit display_quality when using into.
  A slow STEP import_part returns a job_id. Poll get_job(job_id) in the same session
  for elapsed time, source bytes and the final result. During display meshing,
  rebuild rows identify the body being tessellated in each active compile. For
  more than 64 bodies, read body_count instead of tess.bodies. After connection loss,
  not_dispatched means the request never started. Otherwise it may already have
  applied. Check list_parts() and verify the target before retrying.
  Relative import_part/save_part/export_part paths (e.g. "parts/redesign/base.step+") use
  the selected workspace: request-scoped CHUDWARE_PROJECT_DIR, then CHUDWARE_FS_ROOT, independent of
  worker cwd or continuation. A selected nested workspace is not widened to a parent
  project/repository. Without a valid project root, pass an absolute path. Absolute
  and "~" destinations may be outside the workspace, but credential/key locations
  are refused after resolving symlinks. Pathless saves keep an existing native file
  in place, otherwise use CHUDWARE_PROJECT_SAVE_DIR (temp only with no project).
  Native STL export refuses collinear (zero-area) facets or a source-solid mesh that is not
  closed and consistently oriented in the serialized output. It omits only zero-boundary
  facets: those whose corners serialize to one point, and pairs in one solid that
  serialize to the same triangle with opposite winding; mesh exports tessellate without
  edges under 10 nm (boolean residue BRepMesh cannot mesh across). validation_stages
  lists the checks that ran (validated:true when all passed; brep_round_trip is
  not_applicable for a mesh); it is not mesh reimport proof. Every mesh format (STL, 3MF,
  OBJ, PLY, GLB/glTF) first refuses a solid with a non-manifold edge (an edge shared by four
  faces, e.g. two exactly tangent bores), naming the features that meet there; add_features
  already warns on the feature that made it. It does not weld nearby points. On a refusal, the error detail names
  the face and coordinates: fix the model there (eval_solid_health finds sliver faces and
  self-intersecting sweeps) rather than deleting triangles or claiming an unchecked mesh
  is print-ready.
  Make deliverables (STL/3MF/STEP for printing, fabrication or hand-off) from the native
  .step+ part or assembly, never by converting another export file: an exported STEP is a
  snapshot that goes stale as soon as its source changes, and checking the result against
  that same STEP proves nothing. "Mirror the STEP folder" means export each file's native
  source into that layout. A Chudware STEP records its source; import_part returns
  stale_export and export_part returns stale_sources (with the source path) when the source
  has changed since — stop and export the named source instead.

PRIMITIVE PLACEMENT & ORIENTATION (box / cylinder / sphere / cone / torus)
  A primitive is built CENTRED ON THE ORIGIN and then placed. These are the placement keys,
  and they live at FEATURE level — beside "type"/"name"/"params", NOT inside params:
    at         [x,y,z] absolute, OR a geometry query to sit on existing geometry:
               {"of":"face","side":"top"} centres the primitive on that face.
    at_offset  [dx,dy,dz] world-axis nudge applied ON TOP of `at` (boss raised 10 mm above
               the face it sits on: at_offset:[0,0,10]).
    axis       [x,y,z] or "+x"/"-x"/"+y"/"-y"/"+z"/"-z" — orients the primitive's local +Z.
               Default [0,0,1] (straight up) = the historical behaviour. This is how you get
               a SIDEWAYS cylinder/cone/box without falling back to sketch+extrude.
    centered   false = the natural base/corner sits at `at` (box corner, cylinder/cone base
               centre) instead of the centroid. Default true.
    mode       "new" starts a body | "add"/"boss" fuses (default) | "cut" subtracts.
               Primitive params.mode also accepts the existing boolean aliases:
               new_body/newbody/none -> new; union/join/fuse/merge/weld -> boss;
               subtract/difference/remove -> cut. Prefer canonical modes.
    merge      false = start a NEW body instead of fusing; overrides a valid mode.
  Transform order: build centred -> rotate local +Z onto `axis` about the origin -> apply the
  `centered:false` base offset ALONG THE ROTATED AXIS -> translate by `at` -> add `at_offset`.

  WRONG  {"type":"cylinder","name":"DrainSpout","params":{...},
          "placement":{"origin":[200,0,40],"direction":[1,0,0]}, "boolean":"union"}
  RIGHT  {"type":"cylinder","name":"DrainSpout","params":{...},
          "at":[200,0,40], "axis":[1,0,0], "centered":false, "mode":"boss"}
  A handful of dialect spellings (placement.origin/position/location/point, placement.
  direction/axis/normal/dir, feature-level position/location/origin/direction/dir/normal/
  orientation, boolean/operation "union"|"cut"|"new") are rewritten into the canonical keys
  above for you — but write the canonical keys. ANY OTHER unrecognised feature-level key is a
  HARD ERROR that names the offending key and lists the accepted ones. It is never silently
  dropped, so a placement typo now fails loudly instead of quietly building the primitive at
  the origin, buried inside the part ("boss added no material").

  ── WORKED EXAMPLE: bucket body + SIDEWAYS drain spout ────────────────────────────────

    new_part('mud_saver_bucket')
    add_features([
      {"op":"add_feature","feature":{"type":"cylinder","name":"Body",
         "params":{"radius":{"value":165,"expr":null},"height":{"value":300,"expr":null}}}},
      {"op":"add_feature","feature":{"type":"cylinder","name":"DrainSpout",
         "params":{"radius":{"value":25,"expr":null},"height":{"value":60,"expr":null}},
         "at":[150,0,-100], "axis":[1,0,0], "centered":false, "mode":"boss"}}])
    render_part()                 # see the spout stick out the side

  The spout's `at` must START INSIDE the wall (x=150 < the body's r=165) so the boss actually
  intersects the body — a boss that adds no material is REJECTED, not silently ignored.

GEOMETRY QUERY GRAMMAR (query_geometry, refs.*, at:{...}, FEA fixtures/loads, asm_mate)
  Prefer a STRUCTURED OBJECT; a bare side word like "top"/"+z" also works:
    of             "face" | "edge".  OPTIONAL — defaults to "face".
    side           top | bottom | left | right | front | back, or "+z"/"-x"/... — which way
                   it faces. With pick "largest"/"smallest": the largest face facing that way.
    surf           faces "flat" | "round" (any curved), or cylindrical/conical/spherical/
                   toroidal; edges "straight" | "round" (or exact line/circle).
    parallel       "z" | "x" | "y" | [x,y,z] — the direction the geometry runs along.
    perpendicular  same value forms — keep only geometry perpendicular to that direction.
                   NOTE a face's direction is its NORMAL, an edge's is the way it RUNS. So a
                   VERTICAL WALL FACE is perpendicular:"z" (its normal is horizontal) while a
                   VERTICAL EDGE is parallel:"z". A round rim runs around its axis: it is
                   never parallel to anything, and perpendicular:"z" when it lies level.
    pick           largest | smallest | longest | shortest | inner | outer — narrow a
                   multi-match to the one you mean (also "index":[i]).
    near           [x,y,z] (+ "count") — the face/edge nearest a point ON it (or at its
                   centroid), measured to the actual geometry: a point on a flange rim picks
                   the rim, not a bolt hole whose centre is closer. On a shared edge of two
                   faces the face whose centroid is nearer wins. Coordinates take variables:
                   near:["Width/2","Depth/2",0] still names that corner after Width changes;
                   plain numbers do not move with it.
  Examples:
    {"of":"face","side":"top"}                                the top face
    {"of":"face","surf":"round","pick":"outer"}               the outer cylindrical wall
    {"of":"edge","surf":"line","parallel":"z"}                the vertical straight edges
    {"of":"face","surf":"flat","perpendicular":"z"}           the upright flat wall faces
    {"of":"face","normal":[0,0,1],"near":[30,10,5]}           the up-facing face nearest a point
  Token phrases can express simple side/surface/orientation/pick predicates, but are
  not arbitrary natural-language queries. For "the outer cylindrical wall near x=200",
  state near:[200,y,z] explicitly in the query; prose coordinates do not narrow it.
  Edges of one face: query_geometry({"of_face":"<face sid>"}) (adjacency: query_adjacency).
  EXPLORE first with describe_part() / query_geometry({"of":"face"}) / hover(sid),
  then SELECT with a structured query built from the keys above.

================================================================================
"""


def _engine_vocabulary_block() -> str:
    """The engine's own op / feature-type / per-type param-key lists (doc_list_ops), the
    single source: nothing here is copied by hand, so it cannot drift from what add_features
    and doc_apply_ops actually accept."""
    from . import op_vocab  # noqa: PLC0415
    try:
        ops = op_vocab.doc_ops()
        types = op_vocab.feature_types()
        params = op_vocab.feature_params()
    except op_vocab.OpVocabUnavailable as exc:
        return ("\n\nENGINE VOCABULARY (live): unavailable — " + str(exc) +
                ". The op / feature-type / param-key lists come only from the engine.")
    lines = ["", "", "ENGINE VOCABULARY (live from the engine's doc_list_ops)",
             "ops (field op=…): " + ", ".join(ops),
             "feature types (ONLY under op=add_feature): " + ", ".join(types),
             "PARAM KEYS each feature type reads — any other params key is refused with this "
             "list (a ref slot name is also accepted in params):"]
    for ftype in types:
        if ftype in params:
            lines.append(f"  {ftype}: " + (", ".join(params[ftype]) or "(no params)"))
    open_types = [t for t in types if t not in params]
    if open_types:
        lines.append("types with open-ended params (unknown keys are not refused): "
                     + ", ".join(open_types))
    return "\n".join(lines) + "\n"



_GSL_GUIDE = """\
GEOMETRY-SEMANTICS LAYER — read a part WITHOUT drowning in a flat face dump, and get a
usable read on geometry EVEN WITHOUT VISION (no image, just text).

On a complex/imported part, do NOT page through query_geometry's whole face list. Instead:
  describe_part()        a compact NAMED outline: bbox, the feature groups WITH a placement
                         narrative (which face each feature sits on / touches), repeated
                         face groups, bores/holes and flat faces by side, and revision-scoped
                         face/edge handles. Feature offsets locate the mean face centroid.
                         Use measure_between for a fit. A multibody import lists kept refs and
                         their combined face count. Match refs to list_world_bodies for the
                         individual placements. A pattern such as "6x rotational about +Z" describes
                         the angular spacing of one group's face centroids. The digest gives
                         counts and bbox. Its symmetry field stays null because whole-part
                         symmetry is untested. detail=True adds the
                         structured lists (feature_groups, instances with every sid, bores,
                         planar_caps) for code that walks them.
  describe_sketch(id)    a sketch's plane placement, entity roster (line/circle/arc + dims),
                         constraint roster with driving-dimension values, closed-region count/
                         area, and the DOF (fully/under/over-defined) verdict — the sketch
                         equivalent of describe_part, for reviewing layout before you extrude it.
  sketch_health(id)      the narrated constraint read: WHICH free variables remain (dof in plain
                         words), open chain endpoints, per-entity under/full/over, redundant/
                         conflicting rows with conflicts_with partner ids and removal hints, and
                         `hints` (suggestions, not a plan: relations first, then driving dims).
                         Author geometry + relations + critical dims in the
                         SAME add_features call as the sketch; auto-definition follows explicit
                         intent. Prefer symmetric about axes/centerlines, equal, midpoint and
                         point_on axis over coordinates. Dimension functional sizes/spacings,
                         not every edge; use eq_set expressions/globals across features.
                         A stored dimension literal next to an expression is not its evaluated
                         value; inspect the labelled evaluated value or its unavailability.
                         Open rib/sweep paths are intentional; revolve may close to its axis.
                         Do not delete a partially dependent relation wholesale.
                         suggest_dimension_scheme uses solver free variables and suggests
                         relations before dimensions. Editability findings (repeated values, mirrored
                         offsets, zero location dims) are advisory, not completion blockers.
                         Finish sketch_fully_define -> check_sketch: dof 0 and not pinned_only.
  sketch_probe(sketch, add_constraint=None, set_dim=None, delete_constraint=None)
                         dry-run ONE change on a copy (never mutates the sketch): returns
                         dof_before/dof_after/dof_delta, converged, conflicting, redundant,
                         skipped, conflicts_with, would_over_define. Probe before adding a
                         driving dimension.
  sketch_auto_constrain(id)  stitch near-touching endpoints coincident (apply=True, default) or
                         just propose them (apply=False); each add is rollback-safe (skips any that
                         would conflict) and it reports which chains closed. Runs automatically after
                         edits when doc meta sketch.auto_coincident is on (default).
  sketch_fully_define(id) infer residual editable relations/dimensions (never blanket fix).
                         relations=True, dimensions=True, anchor="origin"|"none", entities=[ids],
                         round=False keeps exact measured values (default snaps to clean increments).
                         add_features runs this with round=False in the same revision after NEW
                         sketches / sketch_add_entity batches; auto_define:false opts out.
                         In add_features ops, use sketch=<feature id>; id is also accepted.
                         Generated constraints are tagged auto:true: driving for solve/DOF,
                         but superseded by explicit relations/dimensions added later. Add your
                         intent dimensions without deleting auto ones first. Editing an auto
                         dimension's value/expression promotes it to explicit; moving its label
                         does not. Read authored_dimensions vs auto_dimensions.
  describe_scene(views)  the TEXT equivalent of render_part/contact_sheet for a model with no
                         vision: per requested view (default front/right/top/iso), which faces
                         face the camera (by sid/surf/side/dims) plus the part bbox — computed
                         from B-rep normals with NO occlusion modeling (says so inline). This is
                         the non-vision self-review step; do it instead of skipping the review.
  inspect_part(target)   CLOSE-UP of a face/edge/feature (plain-word query or feature id fN):
                         the ENGINE frames the target's own bbox, so a 5 mm hole in a 120 mm
                         plate is RENDERED at 5 mm scale, not cropped out of a whole-part shot.
                         view="auto" is the shot planner's single best MEASURED camera (every
                         candidate is measured in the engine); for an internal target that is
                         a SECTION or X-ray through it. The camera always stands outside the
                         part. A view you NAME is cut only when it cannot see the target and a
                         cut would show it; a target that faces away stays hidden and the
                         caption says so (use view="auto").
                         section= (render_part / inspect_part / contact_sheet) is YOUR cut
                         instead: "top"/"front"/"right" (XY/XZ/YZ), {"plane":name,"offset":mm}
                         or {"origin":[x,y,z],"normal":[nx,ny,nz]}, optional "flip":true. The
                         +normal half is removed, the cut face hatched; a datum
                         plane passes through the WORLD ORIGIN unless offset moves it, so for a
                         feature away from the origin give origin+normal through it. The
                         caption names the plane and its area ON THAT SAME PLANE; a bad plane,
                         or section with inspect_part's cutaway=, is an error. Any "Section
                         numbers" in a caption describe the plane the image shows.
  inspect_feature(target) planner close-ups (hero + complementary alternates, a section for
                         anything internal) + whole-part CONTEXT with the target highlighted,
                         plus describe_part excerpt + dims. Use when the grid is ambiguous.
  render_views(views?)   the planner's 7 complementary views (or a custom view list, e.g. the
                         6-ortho+iso drawing set). target= frames every tile on a feature,
                         sid/query, or world point [x,y,z] / {"point":[x,y,z],"radius":mm}.
                         A point only sets the framing (radius is what the image shows);
                         highlight= separately selects geometry. render_part(target=point)
                         picks a camera that sees the point, or cuts through it when it is
                         enclosed, and names the nearest surface.
  look_around(target)    N close-ups of one target tiled (n_views 1-8; more is an ERROR, not a
                         clamp): the planner's complementary set by default (ranked=False for an
                         even orbit), each labelled with how much of the target it shows. Tiles
                         that fail to render are reported in the caption ("N of M ... failed")
                         for every multi-tile render tool; the call errors only if all fail.
  Every emphasis render paints the target's EXACT visible faces (shading kept so curvature
                         still reads), desaturates the rest, and reports measured coverage —
                         a camera that cannot see the target SAYS so instead of showing a blank.
  hover(sid)             expand ONE face/edge by the sid describe_part / query_geometry gave —
                         its full card (surf, side, signed normal, concavity bore/boss, radius).
  query_adjacency()      the face-adjacency graph: which faces touch, and whether each shared
                         edge is a CONVEX outside-corner or a CONCAVE inside/pocket edge. This is
                         how you reason about "the edge between the top and front face".
                         Faces carry sid; edges carry between_sids. Pages use offset/page_size
                         and next_offset; the graph covers the last body. doc_face_edges(body_id,
                         topo_id) pages the body-local edge IDs bordering a queried face.

Every query_geometry/describe_part match now also carries: `side` (top/bottom/left/right/front/
back), `normal` (SIGNED outward dir — unlike the unsigned `axis`), `concavity` (bore vs boss),
`radius`, `axis_point` (cylinder/cone: a point ON the axis — `centroid` is off-axis on a fillet),
torus faces (sweep bends) `major_radius`/`minor_radius`/`torus_axis`/`torus_center` (bend
radius, tube radius, bend axis, bend centre — their `radius`/`axis` stay null), and a
revision-scoped `sid`. Requery after geometry changes; a stale SID is never retargeted.
add_features returns `changes` readback, but volume and its delta are approximate display
statistics, and no delta is reported without a revision-correct baseline. bore_faces_delta
counts cylindrical bore faces, not physical holes. body_count counts physical solids;
logical_member_count counts compiled entries. `changes.bbox_mm` is the whole part's size.
Separate newly introduced warnings from old ones. `overlap_warnings` lists only feature
pairs whose pre-boolean tools make one feature moot (concern: boss_removed, cut_filled,
boss_redundant, cut_redundant); ordinary boss/cut overlaps are expected and only
check_feature_overlap lists them. `attachment_warnings` flags floating, edge-touching and
overhanging features; a foot wider than its support on opposite sides (a cap on a shaft
end, a knuckle across a link end) is a head, not an overhang. `model_history` shows warning lines once each and counts info-level suggestions
(info_findings). complete describes the analysis. shown_findings and findings_truncated
describe the reply. check_model_history has them all. ops_file= reads the ops list from a JSON
file inside the fs_read project root instead of inline ops.
add_features(..., redundant="keep") (or "redundant":"keep" on one primitive) keeps a boss that
lies inside existing material as a warning, so a CSG-style recipe's overlapping segments do
not fail the batch or detach the rest of a chain. A cut that removes nothing but overlaps
another body names that body: give the cut body:"<id>".
inspect_native_files(paths, ops_file=...) compares each saved .step+ with that recipe
(recipe_match: matches, recipe_features, file_features, missing, extra) to find parts saved
from an older recipe without opening them. In an external MCP session, if workspace_status
shows the wrong project_dir, set_project(path="/abs/folder") sets this session's project
folder. It survives reload_server and leaves other sessions unchanged. The app uses its
workspace folder.
"""

_INTAKE_GUIDE = """\
INTAKE / FIRST-TRY-FIT — get real-world parts to fit on the first print.

NORTH STAR: never silently guess a dimension that decides whether parts FIT. Spend questions only
on the dims that gate a mating interface; default everything else and flag it.

ISO 286 FIT CALCULATOR — call fit_calc BEFORE setting any bore or shaft diameter:
  fit_calc(nominal, fit)          ISO 286 tolerance bands + fit character. Always call this
                                  BEFORE hole_sizing or setting a bore dimension. Example:
                                  fit_calc(20.0, "H7/g6") → hole 20.000–20.021,
                                  shaft 19.980–19.993, clearance 0.007–0.041 mm.
  recommend_fit(function)         not sure which fit class? "sliding", "press fit", "bearing",
                                  "dowel pin" → recommended ISO 286 classes + rationale.
                                  Call recommend_fit FIRST, then fit_calc with the class it gives.
  suggest_dimension_scheme(doc, sketch, process)
                                  solver-aware plan: review and apply relation rows first,
                                  then re-plan before adding critical sizes. Requires process;
                                  ISO 286 IT tolerances apply only where a nominal is known.
                                  CNC/lathe → IT7, FDM → IT12, sheet/laser → IT10.
  mfg_plan_check: a DfM row is not_evaluated unless at least one supplied helper input
    was compared against a process minimum; resolved facts alone are not a pass.

WHEN the design must incorporate a real part you have NO model/datasheet for:
  1. LOOK IT UP FIRST — list_standard_parts / make_standard_part. Only a real miss triggers photos.
  2. resolve_process(request) — pick the manufacturing process (FDM 3D-printing is the default).
     If it returns ambiguous, ASK the user the one `clarification` question (e.g. sheet-metal vs
     CNC for a flat metal plate); then set_process(process). The process sets the fit clearances.
  3. request_part_photos(label, critical_features) — ask for photos WITH a scale reference (a
     printable scale card / calipers-in-frame / ruler) in the SAME PLANE as the feature, plus the
     ortho views + close-ups it lists. The user replies with photos next turn.
  4. submit_part_photos(claims) — report the dims YOU read from the photos as structured claims
     (with scale_source / in_plane / agrees_across_views / edge_quality). It scores each and
     returns `open_demands`: the fit-critical dims whose confidence is too low for their fit.
  5. confirm_dimensions([{key,value_mm}]) — get the user to TYPE a caliper number for each demand
     (a press/slip fit won't work off a photo guess). When the gate clears, build the geometry.
  6. Build the RECEPTACLE to fit, not a copy — the process clearance is already in the numbers.
  7. fit_report() to review modeled-vs-measured + clearances before export; dfm_check() for wall/
     draft vs the process minimums; make_fit_coupon(key) to print a tiny test of one interface
     first. All of this persists in the .step+ (reopens in-app intact).
  Printed parts: while modelling, run wall_thickness() for the process-minimum RED heat map
  AND dfm_check(). Fix every red region at its named face/feature or explicitly justify it
  before export/slicing and re-run after edits. For repeated parts use slice_part(copies=N).
  Check plate.objects and print_ready. See cad_guide('printing') and ('evaluate').
  dfm_check(verify_fixes=False) retains findings but skips detached-clone verification
  and omits proposed operations; the default True returns only verified operations.
  For FDM call dfm_reinforce(doc_id?, process?, target_wall_mm?, limit?, cursor?) to
  preview controlling feature/sketch edits. Each verified proposal is rebuilt and
  remeasured on an internal clone, with before/after thickness and side effects.
  No edit is applied automatically; review fit, geometry and loading before applying.
  METAL 3D PRINTING (DMLS/SLM), before paying an online supplier:
    set_process(process="dmls", supplier="protolabs|xometry|materialise|jlc3dp|pcbway",
    material="316L"), then dfm_check(critical_dims=[{name, nominal_mm, tol_mm or fit:"H7",
    feature:"hole"|"shaft", ra_um?, machined?}]). List every size that must fit; [] when none
    does. A size the supplier cannot hold as printed fails until you mark it machined:true
    (then leave stock on that face and tell the supplier). Without supplier, limits are the
    strictest published and tolerance rows name who can hold each size. Limits are the
    suppliers' published guidance, not a quote; the supplier's own review still decides.
  For molding specify pull_dir=[x,y,z], the line the two mold halves open along: a face may
  taper towards either half. Set the material (or pass material=) before trusting wall limits.
  For machining pass tool_diameter_mm, the finishing cutter, or keep this part's CAM job
  current: its smallest flat end mill is used, never one from another part's job. With no
  cutter a sharp vertical corner still fails, and the row names the largest cutter the
  rounded corners allow.
  For sheet metal fold the part first (no active flat pattern) and set the material. A bend
  that ends beside sheet it does not bend, or beside another bend, fails bend_relief: the row
  gives the place and size of the notch to cut. cam_bend_plan then checks tooling and force.
  dfm_check rows come sorted by urgency. not_evaluated rows say what to pass or set and keep
  dfm_pass null; not_applicable rows have nothing to check. Check the parts of an assembly one
  by one: on the assembly itself, thin regions and fixes are left out. Holes are measured on the part,
  so imported and cut holes count. Open concave fillet patches are not complete holes; split
  cylindrical bore faces can represent one hole. A simple custom bore is not a thread: specify actual thread
  style/designation and manufacturing strategy where applicable.
"""

_CAM_GUIDE = """\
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
      "post_overrides": {"ihs": "G38.2 Z-60 F600\\nG92 Z0"}})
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
"""

_DRAWINGS_GUIDE = """\
2D ENGINEERING DRAWINGS — professional sheets from the live part or assembly

WHAT A NEW DRAWING CONTAINS (Make Drawing in the app, make_drawing for agents)
  - Paper: ISO A4-A0 or ANSI A-E, landscape by default; "A4 portrait" / "A4P" for portrait.
  - ISO 5457 frame: 20 mm filing margin, 10 mm elsewhere, zone letters/numbers in the margin,
    centring marks.
  - ISO 7200 title block (180 mm wide, lower right): TITLE, DRAWING / PART NO., REV, SHEET
    (auto "n OF m"), MATERIAL (from the part), FINISH, MASS, SCALE, SIZE, DRAWN, DATE (today),
    CHECKED, APPROVED, COMPANY, the ISO 5456-2 projection symbol, UNITS (the drawing's unit
    system — change with drawing units, never by typing), GENERAL TOLERANCES and the standard.
    Values shrink to fit their cell and never overflow it.
  - Views: front / top / right + an isometric, on the projection lattice — third angle (ASME,
    default: top above front, right view to its right) or first angle (ISO E: mirrored). Views
    share projection lines, are drawn at ONE standard ISO 5455 scale chosen to fit the free
    area (frame minus title block and tables), and never cover the title block.
  - Line types per ISO 128: visible outlines 0.5 mm continuous, hidden edges 0.25 mm dashed,
    centre lines 0.25 mm long-dash-dot, dimensions/hatching 0.25 mm. The isometric carries no
    hidden lines.
  - Auto-dimensions per ISO 129-1: each overall extent stated once on the sheet (no redundant
    dims), round outlines by their diameter, one "N× ⌀d" callout per distinct hole size, centre
    marks on every hole, centre lines on hole/boss axes seen side-on, and a chain pitch circle
    with its diameter for equally spaced hole patterns. Filled 3 mm arrowheads, 3.5 mm text,
    extension lines with a 1 mm gap and 2 mm overshoot, arrows flip outside on tight spans.
  - Assemblies: overall envelope, a parts list (BOM) sitting on the title block, and one balloon
    per BOM item.

EDITING
  - Sections: chain cutting plane with thick ends, viewing arrows and letters on the parent,
    hatched cut faces, "SECTION A-A" caption. Details: boundary circle + letter on the parent,
    "DETAIL B  SCALE 2:1" caption. A detail keeps the circles it wholly encloses, and a
    section's cut-plane lines name the face they cut, so both dimension associatively.
  - set_view(view_id, x, y, scale): x/y are the centre of the view's drawn geometry for every
    view type; a rescale without x/y keeps the centre and keeps a fitting view on the sheet.
  - make_drawing(model_items=false) leaves out automatic dimensions and hole notes
    (hole_callouts=true keeps the notes).
  - arrange_drawing(doc_id, projection?, scale?, size?) re-lays a sheet (switch first/third
    angle, force a standard scale, change paper) and moves dimensions and cuts with their views.
  - Dimensions, tolerances (symmetric / deviation / limit / basic), GD&T frames, datums, surface
    finish, weld symbols, notes, balloons, tables: see the agent cheatsheet below.
  - For angular_dim use four sheet points a,b and c,d, or two visible straight edge SIDs
    in a,b. Linear/aligned dimensions accept one visible straight edge SID, or two parallel
    planar face SIDs in a view where their true separation can be measured.
    set_titleblock accepts sheet_id; omitted, it updates the active sheet.
  - make_drawing reports auto_dimensions_added, sections_added and warnings; inspect counts.
    For ordinate axis="both", positions is {"x":[...], "y":[...]}, one position per point.

DELIVERABLES (export_drawing)
  - PDF: vector, true paper size, ISO line weights, filled arrows, searchable Helvetica text.
  - DXF R12: layers VISIBLE, HIDDEN (DASHED), CENTER, DIMENSIONS, HATCH, BORDER, TABLES; opens in
    any CAD package.
  - DWG (AutoCAD R2000, written natively): the same layers/colors/text, DASHED/CENTER
    linetypes and aligned text.
  - SVG: editable paths and real text. PNG review raster via review_drawing.
  - review_drawing highlights overlaps and crossed text in red and tight gaps in amber.
    review_drawing and audit_drawing return text_findings for every sheet. text_overlap
    reports the shared width and height, text_tight reports a gap under 1 mm (including
    touching edges), and text_crossed identifies a straight stroke through the lettering.
    Use bbox_mm [left, bottom, right, top] and the sheet, view and annotation IDs to
    reposition labels with edit_drawing_annotation, then review again. Frame and view
    labels have no annotation ID. These estimates use the drawing's paper font metrics.
  - If a model reference breaks, the sheet shows STALE in place of the measurement.
    Export stops on that sheet and lists each one with its reason. Delete the annotation and place it again,
    using its sheet, view and annotation IDs. Review the corrected drawing before retrying.
  - A non-release draft may be exported after review without audit; identify it as a draft.
    For release, audit_drawing against real manufacturing requirements; empty specs refuse.
    It also derives bore and feature-dimension requirements from the live model, audits every
    sheet, and reports stale dimensions or numeric text overrides that disagree with measurement.
    Assembly component feature schemes and equation-driven feature nominals that were not
    evaluated remain missing critical requirements; do not treat those audits as releases.
    Pair view_id with annotation_id, since IDs can repeat between views.
  - Set geometric scale with make_drawing/arrange_drawing, not only printed title text.
    review_drawing and audit_drawing report scale disagreements.
  - add_hole_callout takes a=[x,y] sheet mm near a projected circle or its centre;
    thread, depth, and counterbore/countersink details require a matching Hole feature_ref.
  - add_chamfer_dimension accepts a chamfer edge SID or sheet anchor, with optional feature_ref;
    symmetric and distance-angle sizes come from the model; other chamfer types are refused.
    Dimension planners require live authored geometry and never substitute fixture data.
    Annotations stay on their model edge whatever covers it, and follow a moved component.
    Those whose anchors cannot be re-resolved are stale: delete and place them again.
    Automatic overall sizes follow the view (never a detail or pictorial one); ordinate, bolt circle and hole count values follow
    the model or go STALE. BOM and hole table rows you type yourself stay as typed.
    To clear displayed tolerance use tol_type="none"; null patches refuse.
  - Relative export_drawing paths use the selected project root; absolute paths are accepted,
    except credential/key destinations, including companions.
  - Drawings save inside the open source part's .step+ via save_part. For a standalone native
    .draw+ embedding its source, use export_part(fmt="draw+", doc_id=<drawing_id>,
    path="sheet.draw+"); save_part does not accept drawing ids.
"""


_ADD_FEATURES_GUIDE = """Apply a list of document ops to build/edit the part (the core modeling tool).

        `ops` is a JSON array of ops from the CLOSED vocabulary (see OP VOCABULARY below
        and cad_guide(topic="ops")) — e.g.
          [{"op":"add_feature","feature":{"type":"box","name":"Block",
              "params":{"length":{"value":40,"expr":null},"width":{"value":30,"expr":null},
                        "height":{"value":20,"expr":null}}}},
           {"op":"add_feature","feature":{"type":"fillet","name":"Round",
              "params":{"radius":{"value":3,"expr":null}},"refs":{"edges":{"of":"edge"}}}}]
        Geometry is addressed via structured `refs` selectors (e.g.
        {"face":{"of":"face","side":"top"}}), not free-text descriptions. Ops in one
        call may reference an earlier op in the SAME array as "$<index>" (0-based);
        existing tree features by id ("f1").
        {"op":"set_material","key":"alu_6061"} takes a registry key string or null to clear.
        For custom materials (including mass_g), build the solid first, then call standalone
        set_material(material={...}, doc_id=...) separately. See cad_guide('material').
        Face/edge SIDs name the PRE-BATCH current topology, not permanent feature handles.
        After a completed geometry edit, refresh query_geometry/describe_part before the
        next SID-dependent call. "$N" names an operation/feature, not a newly built edge.
        Split the calls and requery when a later feature needs a newly generated SID;
        use a suitable geometry query instead when it can express the intended selection.
        BLIND CUTS follow the sketch normal first; params.flip:true reverses it. The
        engine tries the other direction only for simple blind cuts without an explicit
        direction or flip when the first removes no material, not when it intersects the
        wrong side. Inspect the resulting geometry.
        Open rib and sweep paths need not close; a revolve may auto-close to its axis.
        sketch_fillet's radius is driving; conflicts reject the whole batch atomically.
        Radii clamp to the valid corner range (op_reports requested_radius / applied_radius).
        An out-of-range expression is retained inside min(max((expr),1e-6),upper);
        expression_clamp_min/max and bounds_basis report the operation-time corner snapshot.
        Later source-geometry changes can invalidate its frozen upper bound.


        FILLETS: `params.type` supports "constant" (`radius`) and "variable" (`radius`
        and `radius2`). Both explicit types require `refs.edges`; a structured query such
        as {"of":"edge","parallel":"z"} can select edges for either type. The variable
        endpoint law follows the contour spine. Multi-edge contours are supported when
        shared-vertex radius constraints agree; unequal radii on one closed edge,
        contradictory shared-vertex radii, and variable contact joins are unsupported.
        Positive unequal requested endpoints separated by at most kernel precision (about
        1e-7 mm) receive an OCCT radius-resolution refusal rather than being silently
        averaged; nonpositive requests can enter correction, but unequal effective endpoints
        must be separated by more than that precision. The no-type
        legacy form can also use eligible edges filtered by `dir` or all eligible edges;
        use cad_guide("fillet") for its mode rules.
        Positive requests passing input/topology checks are tried unchanged first. If that
        build fails, or a finite requested radius is nonpositive, a bounded search can adjust
        radii, but only a fully validated blend covering every selected edge is accepted,
        and a constant-radius reduction never goes below min(0.05 mm, 0.1% of the body's
        thinnest extent, a tenth of the request). params.exact:true turns the search off:
        the fillet builds at the requested radius or fails with the reason.
        An inside-corner constant fillet wider than the planar face it rolls on (a boss near a
        plate edge) is built at the requested radius and ends flush with that face's open
        perpendicular edge, before any radius reduction is tried.
        Variable endpoints are refined in deterministic order, not as a global optimum.
        A budget stop is not a radius bound; a previously fully validated all-edge candidate
        can still be returned. Failures name the failing edge or corner with a location; when
        the requested and smallest radii fail at the same place, fix the construction there
        (cad_guide("fillet")), not the radius. Invalid or dangling selectors, zero matches,
        nonfinite radii, unsupported topology, crashes, and failure to find a valid all-edge
        blend are explicit errors.

        ARGUMENT SHAPES — the canonical call is `ops=[…]`; these are accepted too, and every
        rewrite comes back in `interpreted` (prefer the canonical spelling once you know it):
          ops={"op":…}           a single op dict — read as a one-element batch
          ops="[{…}]"            the array as a JSON string (real JSON only: Python repr
                                 with single quotes/tuples is a teaching error, not a guess)
          feature= features= op= operations= actions= ops_json=
                                 the batch under another name. Two DIFFERENT batches in one
                                 call is an error — send exactly one.
          ops=[{"type":"box",…}] bare feature dicts with no "op" — read as add_feature
          {"op":"box",…}         a feature TYPE used as the op name — read as add_feature
          type=… name=… params={…} diameter=… (no ops at all)
                                 ONE feature spread over top-level kwargs; unrecognised
                                 kwargs become that feature's params
          name= identifier= part= part_name=   with NO type= in the call: the DOCUMENT to
                                 build into (an open part's name resolves to its doc_id).
                                 Supplying both a differing doc_id and one of these is an
                                 error. A feature's name always goes in feature.name.
          purpose= basis= rationale= note= …   design intent is ACCEPTED and ignored (it is
                                 not a modeling parameter) — record reasoning with
                                 ledger_note(), not here.

        DIMENSIONS — write a size in whichever of these is most natural; all are accepted:
          40                     a bare number, in DOCUMENT UNITS (millimetres)
          "40"                   the same number as a string
          {"value":40,"expr":null}   the canonical dim object (what get_part hands back)
          "40mm" "2.5cm" "1in" '2.5"' "1ft" "5 ft 6 in" "0.5m" "20thou"
                                 a number plus a unit — converted to mm for you, and the
                                 conversion is echoed back in the response's `interpreted`
          {"value":2,"unit":"in"}    the same thing with the unit in its own field
          "width/2"              an EXPRESSION, evaluated by the engine against the part's
                                 equations/globals (also {"value":0,"expr":"width/2"}).
                                 Anything that isn't purely <number><unit> is left alone and
                                 handed to the expression evaluator, so a real formula is
                                 never mangled — but a unit inside a formula ("2*10mm") is
                                 NOT understood: do the arithmetic or use one unit literal.
        DIMENSION SHORTHAND (rewritten for you, and reported in `interpreted` — prefer the
        canonical spelling once you know it):
          "diameter" (or dia/d) on cylinder/sphere -> radius, HALVED. On a cone d1/d2 -> r1/r2;
            on a torus major_diameter/minor_diameter -> major_r/minor_r.
            NOT on hole / bolt_circle: those take a REAL "diameter" param and are never halved.
          "size":[l,w,h] on a box -> length/width/height; "size":40 -> a 40 cube.
        These forms work on any add_feature params and on edit_feature params (the unit
        conversion; the per-type diameter alias needs the feature type, so it is add-only).
        A JSON-encoded {"value":N,"expr":null} dimension from a tree readback is decoded
        before evaluation too; literal text fields and ordinary expressions stay text.
        Spelling repairs are reported in `interpreted`:[…] beside the result.
        A rewrite or fill-in that can change WHAT IS BUILT (a drill direction read as an entry
        face, a dropped boolean target, a normalizer that failed and sent the op as written)
        is listed separately and uncapped under `assumptions` — read it before moving on.

        SCHEMA DEFAULTS the tool supplies are reported in `interpreted` or `assumptions`:
          hole      params.style defaults to "simple" — the vocabulary is simple|tap|cbore|
                    csink, and counterbore/c-bore/countersink/csk/tapped are mapped onto it.
                    params.end is REQUIRED and has no default: pass "through_all" or "blind"
                    (through/thru are mapped onto "through_all"); a depth alone does not
                    select an end condition and is refused.
                    The entry face is REQUIRED: refs.face. A signed
                    drill direction names it — direction/dir/drill_direction is the way the
                    drill TRAVELS ([0,0,-1] enters the top face), `normal` is the face's
                    outward normal ([0,0,1] is the top face); anything oblique or unsigned is
                    refused, never snapped. World
                    [x,y,z] point(s) under origin/position/at (or [x,y,z] positions) become
                    params.world_points — points on each bore AXIS, which the engine projects
                    along refs.face's normal onto that face (refused when the axis misses
                    it); positions=[[u,v]] stay FACE-LOCAL.
          bolt_circle  a world [x,y,z] ring centre under center/at/origin becomes
                    params.world_center (same projection rule); omitted = face centre.
          sketch    missing/noncanonical entity ids become e<N>; canonical ids are retained,
                    with constraint handles remapped. Missing construction defaults to false.
                    Creation AND edit_feature replacements use the same entity/constraint
                    dialect normalizer; omitted edit fields keep their current values.
                    A params.entities or params.constraints list REPLACES the whole list, so
                    an edit_feature list that omits existing ids is refused (sketch_list_drop,
                    naming them): change one item with sketch_add_constraint / sketch_set_dim
                    / sketch_delete_constraint (or the sketch_*_entity ops), send the complete
                    list, or add "replace": true to the op to rewrite the list on purpose.
                    Sending both lists rewrites the sketch: auto:true constraints then drop
                    without the flag.
                    params.constraints defaults to [] on creation only. refs.plane accepts
                    XY/XZ/YZ/top/front/right -> plane.top/plane.front/plane.right.
                    NEW sketches and sketch_add_entity batches finish with sketch_fully_define
                    in this SAME atomic ops batch (one revision). Author relations/dimensions
                    first; it defines remaining DOF without blanket fix pins. These constraints
                    are soft (auto:true), still driving but superseded by later explicit
                    relations/dimensions: add intent without deleting auto ones first. Editing
                    an auto dimension's value/expr promotes it to explicit. Pass call-level
                    auto_define=False, op.auto_define:false, or feature.params.auto_define:false
                    to opt out (the feature option persists for later entity batches).
                    A fix on a rectangle/polygon/polyline pins every expanded segment;
                    other relations on a whole expanded shape are ambiguous and refuse.
                    reorder_feature accepts same-batch "$N" in both id and before.
          boolean   params.op accepts union/add/join -> "fuse", subtract/difference -> "cut",
                    intersect -> "common". Build separate bodies before combining them.
                    Example {"type":"boolean","params":{"op":"fuse","a":"$0","b":["$1","$2"]}}
                    A single target and tool use params.a/b. Lists become refs.targets and
                    refs.tools. A transform with copy:true creates a new body without merge.
                    Use the resulting $N after moving or fusing a body. In one batch, check
                    assumptions for updated operands after moves, repeated adjacent fuses on
                    the same target and an immediately following cut. Stored ids stay explicit.
          primitives (box/cylinder/sphere/cone/torus)
                    mode is new|add|boss|cut; new_body/newbody/none normalize to new.
                    Native add is preserved; other union aliases normalize to boss and
                    subtract aliases to cut. merge:false overrides a valid mode.
          extrude / revolve / loft / sweep
                    params.mode defaults to "boss"; params.sketch:"<name>" becomes
                    refs.profile=[{"kind":"region","sketch":…}]; revolve's params.axis:"Z"
                    becomes refs.axis:"axis.z", and a revolve with no angle defaults to
                    a full 360° revolution.
          thread    refs.target_face selects a cylindrical face; supply size or both
                    major_dia and pitch, and omit length for the full run. `turns` caps
                    swept turns (default 24, including end extensions). Insufficient cap
                    or failed real cut/raised geometry rejects the operation, never silently
                    shortens it or switches to cosmetic. Explicit cosmetic changes no
                    geometry; preview/draft is provisional. See cad_guide("thread").
          transform moves its body by default; only copy:true duplicates. body names a
                    live body-owner feature id on a part, or a component id on an assembly.
                    Missing/consumed refs refuse, never target another body. rotate accepts
                    [x,y,z] plus angle or {"axis":[x,y,z],"angle":degrees}. Assembly motion
                    composes in world space with placement; mate-owned poses refuse.
          set_suppressed targets feature ids on parts and component ids on assemblies;
                    value:true suppresses, value:false restores. Wrong-kind ids refuse.
          any       feature TYPE synonyms are mapped (cube/cuboid/block -> box, cylindrical/
                    rod/shaft -> cylinder, ball -> sphere, cut_<shape> -> <shape> with
                    mode:"cut", pocket -> extrude with mode:"cut"); a word that could mean
                    several different solids (ring, circle, tube, pipe, boss, prism, rectangle)
                    is refused with the choices spelled out, and an unknown type is
                    rejected with the closest real types named. A ref that names a feature
                    CREATED IN THIS SAME BATCH by its display name resolves to its "$N".
                    at/axis/origin take a plain [x,y,z] — a {"value":[…]} wrapper around a
                    coordinate is unwrapped, and at:"center" becomes [0,0,0]. A direction
                    slot (refs.axis/dir1/dir2/pull) given a bare vector keeps its exact
                    numbers: a positive cardinal vector becomes axis.x/y/z, anything else
                    (negative, diagonal, or through a point) is sent as
                    {"axis":[x,y,z],"point":[x,y,z]}. The axis of a revolve, surf_revolve or
                    circular_pattern can also be a sketch line,
                    {"kind":"sketch_entity","sketch":"$0","entity":"e5"}, an axis feature id
                    or one straight edge query. A boolean takes one target and any
                    number of tools (refs.tools); keep_tools:true leaves the tools. An arc needs ccw:true|false
                    (or a third point): start/end alone describe the arc and its complement.

        OP VOCABULARY (closed — do NOT invent names): the live op list, the feature types and
        the exact param keys each feature type reads come from the engine —
        cad_guide(topic="ops") prints them (engine doc_list_ops `ops`, `feature_types`,
        `params`); an unknown param key on a type with a closed key list is refused with
        that list. Feature types are ONLY valid under op=add_feature.
          WRONG: {"op":"box",…} / {"op":"sketch",…} / {"op":"extrude",…} / {"op":"cylinder",…}
          RIGHT: {"op":"add_feature","feature":{"type":"box"|"cylinder"|"sketch"|…, …}}
          rename relabels ONE FEATURE and needs its id: {"op":"rename","id":"f1","name":"Base"}.
            No op renames the part/document: name it at creation (new_part(name="…")) and
            name its file with save_part(path="<name>.step+").
          sketch_edit_entity changes the fields of ONE entity. Put the id and the changed fields
            in "entity": {"op":"sketch_edit_entity","sketch":"f1","entity":{"id":"e1","p2":[60,0]}}.
            The type cannot change. An unknown id, an empty patch or a wrong field is refused.
          A leading {"op":"new_part","name":…} (or bare {"type":"new_part",…}) is also
            accepted as a convenience: it mints the document and the rest of the batch
            builds into it. If the name is open, a batch with edits stops before applying
            them (part_name_taken). Inspect the returned doc_id and pass it explicitly
            without new_part to continue that part. A lone new_part can resume it
            (resumed_doc). Only a new document gets created_doc. "fresh":true works as
            new_part(fresh=True) does, "scratch":true as new_part(scratch=True). Any other key
            is refused. Everywhere else
            new_part is the standalone tool, not an op.
          Live list: engine doc_list_ops (sourced from core/doc/op_registry — single source).
          Call cad_guide(topic="ops") or a feature topic for worked examples and param shapes.
        In an edit_feature op, suppressed=true/false alongside params, refs or name also
        applies set_suppressed; other edits are retained.


        RE-POSING AN ASSEMBLY COMPONENT — asm_edit_component moves a component ONLY while
        nothing else owns its pose. It carries `transform` (16 row-major numbers or four
        rows of four numbers; also accepted by asm_insert_component; at/rotate/angle
        are accepted here and converted for you), `name`, `fixed`, `suppressed`, `hidden`.
          * MATED component (not `fixed`, referenced by a live mate): its pose belongs to
            the mate solver, and the rebuild overwrites any transform you write. This call
            REFUSES with {"ok":false,"reason":"component_is_mated"} instead of reporting a
            move that did not happen. Move it by driving the mate —
            {"op":"asm_edit_mate","id":"m1","value":{"value":<mm|deg>}} then solve_mates()
            — or explore poses with simulate_motion (never mutates the doc). To pose it
            freely, suppress/delete the mate first, or set "fixed":true in the same batch.
          * To replace mate operands, use add_features with
            {"op":"asm_edit_mate","id":"m1","refs":[{"component":"k1","query":{"of":"face","side":"top"}},{"component":"k2","sid":"F2bb10f"}]}.
            As with asm_mate and asm_add_mate, each query or sid resolves to one face/edge
            on that component's source part; existing engine selectors remain valid.
          * ALREADY-PLACED component: the engine seeds each solve from the previous one, so
            a fresh transform can be discarded even with no mates; this call reads the pose
            back and returns {"ok":false,"reason":"transform_not_applied"} when that
            happens. Place components at insert time (asm_add_component at/rotate) or move
            them through mates.

        PRIMITIVE PLACEMENT + ORIENTATION (box/cylinder/sphere/cone/torus) — feature-level
        keys beside "type"/"name"/"params", all optional. An unrecognised key is REJECTED,
        never silently ignored, so use exactly these spellings:
          "at":[x,y,z]           where its CENTRE goes (default: centred on the origin) — so
                                 two coaxial cylinders of height h stack at "at" z = 0 and
                                 z = h, not 0 and h/2. Also spelled "center"/"centre", which
                                 mean the same thing and are rejected outright next to
                                 "centered":false (then "at" is the BASE, not the centre).
                                 May instead be a geometry query — "at":{"of":"face",
                                 "side":"top"} places it at that face's centroid.
          "at_offset":[dx,dy,dz] world-axis nudge added on top of "at".
          "axis":[x,y,z] | "+x"|"-x"|"+y"|"-y"|"+z"|"-z"   which way it POINTS: the primitive's
                                 natural local +Z is rotated onto "axis" (default "+z" = up).
                                 This is how you get a sideways cylinder/cone/box without a
                                 sketch — "centered":false then measures along the ROTATED axis.
          "centered":false       put the base/corner at "at" instead of the centre (box corner,
                                 cylinder/cone base); sphere/torus are always centred.
          "mode":"boss"|"cut"    fuse into (default) or subtract from the current body.
          "merge":false          start a SEPARATE new body instead of combining.
          An off-origin sideways boss, end to end:
          {"op":"add_feature","feature":{"type":"cylinder","name":"DrainSpout",
              "params":{"radius":{"value":25,"expr":null},"height":{"value":60,"expr":null}},
              "at":[200,0,40],"axis":[1,0,0],"centered":false,"mode":"boss"}}
          WRONG: "placement":{"origin":[…],"direction":[…]} / "boolean":"union"
          RIGHT: "at":[…], "axis":[…], "mode":"boss"
          Selectors live in the feature's OWN "refs" — a SIBLING of "params", never inside it:
          WRONG: "params":{"refs":{"profile":[…]},"depth":{…}}   (reaches no slot at all)
          RIGHT: "refs":{"profile":[…]}, "params":{"depth":{…}}
          A datum slot takes a bare reserved name: "plane.top"|"plane.front"|"plane.right",
          "axis.x"|"axis.y"|"axis.z", "origin" — no wrapper object, no centroid.

        Returns revision, body_count, logical_member_count, volume_mm3, and per-feature status.
        body_count counts physical solids; logical_member_count counts compiled entries.
        Display volume and deltas are approximate, and a delta is omitted without a
        revision-correct baseline. bore_faces_delta counts faces, not physical holes.
        Overlap volumes are pre-boolean tool intersections, not measured material removed.
        For a successful fillet inspect `features[i].data.fillet` in the completed
        result: `requested` and `effective` contain radius/radius2 in canonical mm
        (radius2 is null for constant); `adjustment` is none/lower/upper/both;
        `selected_edges`, `covered_edges`, `tolerance_mm` and `probes` expose coverage
        and search. Corrected literal dimensions are saved in the accepted tree;
        expressions stay authored and may have derived `feature.data.fillet_effective`.
        A rejected part batch is atomic; its candidate statuses do not describe the live
        geometry. Do not infer effective radii from warning text; a corrected fillet also
        sets top-level `adjusted:true` and `adjustments[]` (requested_radius,
        applied_radius, change_fraction), and a change over 50% puts a prominent
        "RADIUS CHANGED" entry in `warning`. `body_valid:false` plus a "result body invalid
        (brep_check)" `warning` means the op left invalid topology (BRepCheck): run
        check_geometry_health and repair the failing feature before render_part, which cannot tessellate it.
        VERIFY LOOP: inspect each mutation's result and measure affected geometry with
        measure_part()/query_geometry()/inspect_feature(target). Render when visual judgment
        or a warning warrants it, and review the finished artifact as needed. Before
        declaring done run verify_battery(doc_id=doc_id). On a validation error
        the whole batch is rejected — read `error`, fix the ops, call again. A rebuild-failure
        response carries the native per-feature reasons in `error`/`failed_features` plus
        model-free `structural_findings`; add_features never calls a model. Call regen_diagnose
        only when you want a proposed repair (it calls a model and returns a fix-preview card).

        SKETCH MUTATIONS. Check `sketch_readbacks[]` for the summary, dof and findings
        before editing again. A batch reports up to four sketches and names any omitted ids.
        Use render_sketch(sketch) to see the profile in its own plane. Check the caption
        for omitted entities or a rejected solve. Use sketch_preview_text for crowded IDs.
        Auto-definition results arrive in `sketch_definitions[]`
        (notes, dof_before/dof_after, rounded) and parametric/delete ops in `op_reports[]`.
        Relations first, then only critical dimensions (never `fix` your own profile);
        sketch_probe a driving dimension before adding it; compare authored_dimensions with
        auto_dimensions. Confirm dof 0 with sketch_health(sketch) or check_sketch.
        After building a solid, use measure_between for critical distances and measure_part for
        volume and mass. Inspect render_part() in plain iso. In view="grid", X-ray tiles show hidden geometry
        through translucent context. Confirm a unique face match with query_geometry before edits.
        Full sketch reference (ops table, rounding rule, face-sketch frame): cad_guide('sketch').

        HEAVY OPS: a costly op (a global fillet/chamfer/shell/boolean on a many-edged body) is
        run on a worker thread and AUTO-HANDED-OFF to the background if it overruns the call
        budget, so it can never block past the MCP transport timeout (which would otherwise drop
        the whole session). If that happens you get {job_id, status:"running"} — poll get_job().
        Recovery snapshots protect eligible work independently of the operation.
        Pass background=True to hand off immediately for an op you already know is heavy.
        Aborting an in-flight CAD call abandons its hostd connection and queued work;
        an already-running native operation may still finish. Inspect document state before
        retrying. A kernel reset does not reset CAD documents.
        """


_EVAL_HELPER_GUIDE = r"""
## Awaited CAD calls and recovery

CAD calls from eval must be awaited and checked before success-only keys.
One checked helper handles both structured CAD results and plain-text guides.
The bridge already decodes JSON objects/arrays; do not decode returned strings again.

```python
async def cad(tool_name, /, **args):
    import json
    # A failed or refused call raises; ok:false is a normal reply, checked below.
    v = (await getattr(tool, tool_name)(args))["details"]
    while True:
        if isinstance(v, dict) and "_truncated" in v:
            path = v["_truncated"].get("full_result")
            if not path:
                raise RuntimeError(f"Incomplete result; narrow the read: {v['_truncated']}")
            with open(path, encoding="utf-8") as full:
                v = json.load(full)
        if isinstance(v, str) and "\n\n[TRUNCATED: " in v:
            notice = v.rsplit("\n\n[TRUNCATED: ", 1)[1]
            if "full_result=" not in notice:
                raise RuntimeError(notice)
            path, _ = json.JSONDecoder().raw_decode(notice.split("full_result=", 1)[1])
            with open(path, encoding="utf-8") as full:
                v = json.load(full)
        if isinstance(v, dict) and v.get("ok") is False: raise RuntimeError(v)
        return v
```

Keep the tool selector positional-only so CAD arguments such as `name=`
cannot collide with the helper's parameters.
Structured `ok:false` is a normal tool reply, not a transport exception;
the helper raises its real error/reason/status instead of indexing absent
trajectory or other success-only keys. `ok:true` findings still need
clear/status. An `auto_backgrounded` or explicit `background=True` receipt is
returned to the caller: issue `wait_job` as a standalone tool call, handle a
user wake or running status without treating it as completion, and inspect the
eventual result including failures and spilled results.
`cad_guide`/`cad_skill` return plain text through the same helper; structured tools
return objects or arrays. `await cad("cad_guide", topic="edit-part")` is valid.
The helper loads both structured `_truncated.full_result` JSON and spilled text
from the notice's `full_result` path before using the result. A spill is not a
failed CAD operation. If the file is unavailable, narrow the read rather than
rerunning a mutation. A spilled guide's JSON file decodes to a string, not an object.
Prefer summary/feature-filtered reads and print only the fields needed.
For diagnostic tools, inspect a failed report's checks instead of assuming a
failed validation means the tool did not run. Use the raw decoded result when
you need to examine `ok:false` findings; never label those findings a pass.
Print the existing result variable before rerunning slow work. For costly edits,
call `add_features(background=True)` and print its `job_id` immediately; use
`wait_job` as a direct tool call, not inside Eval. Do not chain multiple slow
mutations into one cell: its deadline covers the whole cell.
An Eval timeout or `CancelledError` does not prove the CAD operation stopped or
rolled back. Recover the known job or inspect the document revision and feature
state before deciding what remains; never change arguments to launch a duplicate.
An explicit tool reply with status="still_running"/in_flight=true means the same
inputs join existing work. A kernel reset loses variables and helper definitions:
reload the helper only when state was lost, then use `list_parts` and explicit
`doc_id` to recover documents. Resetting Python does not reset CAD.
If reporting code fails after mutations, inspect current state and recorded
replies; never rerun already-successful mutations to recreate the report.
If a completed job reports `ok:false`, read its failed feature and geometry reason.
Fix the offending dimensions, attachment, selector or feature order; do not retry
an unchanged rejected batch or treat it as a transport problem.
"""


# cad_guide('ops') / ('overview'): a compact, readable-in-one-call index. The full
# compendium (~60 KB) stays reachable as 'ops_full' and in the pages below.
_OPS_INDEX = """\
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
"""

_OPS_SKETCH_DIVIDER = "----------------------------------------------------------------- SKETCH OPS"

_MATERIAL_GUIDE = """\
MATERIAL — engineering identity + appearance for a part or one body.
For directional plies and layup analysis see cad_guide('composites').

Inside add_features, {"op":"set_material","key":"alu_6061"} takes a registry key string
or null to clear. Add "id":"b2" for one body. Never put a material object in key.
For custom materials (including mass_g), build the solid first, then call standalone
set_material(material={"name":"motor","mass_g":10,"color":[0.15,0.15,0.17]}, doc_id=...).

set_material(material, body=None, doc_id=None, faces=None, component=None)
  material  a registry name/designation ("6061-T6", "A36", "PETG", ...) or an explicit
            appearance {"color":[r,g,b], "metallic"?, "roughness"?} (visual only).
  body      "b1", "b2", ... (or the ordinal) for one body; omitted = the whole part, which
            also clears earlier per-body overrides.
  faces     face SIDs/selectors for a visual-only colour on those faces (needs body).
  component on an ASSEMBLY: the component id ("k3") or name. An assembly has no material
            of its own (set_material on one without component= is refused, listing the
            components). A component material overrides its source part's for mass, FEA and
            look: the way to give a plain STEP/mesh stand-in (battery, board, motor) a
            material, e.g. set_material("LiPo", component="k3") or
            set_material({"name":"LiPo 4S 850mAh","mass_g":107}, component="k3").
Read the reply: material_key and engineering_material_set say whether an engineering
identity was stored; material_registry_resolved=false with a warning means the designation
is stored but the registry has no property row (analysis needs explicit properties). A
designation the registry lacks is refused with the nearest registry names: pick one only if
it is genuinely that grade, else pass its datasheet as a custom material (below). Only look
words (black, wood, plastic, ...) change appearance without a document material. Tell the
user before substituting another grade. Sheet-metal rows: 5052-H32, 5083-H111, 3003-H14,
6061-T6, 304 and 316 stainless sheet, CRS (A1008/1008), galvanized (A653 SS33), C110, C260.
Give every part you build a material for its function as soon as it has a solid: a new
part only carries a placeholder 6061, reported as material_unset by add_features, save_part
and measure_part (on an assembly: components_without_material). The material also sets the
look by itself (aluminium bright metallic, steel darker, stainless lighter, brass gold,
FR-4 green, carbon fibre near-black satin, TPU/rubber black, nylon off-white, PLA light,
wood tan, glass pale glossy), so parts and assemblies render true colours in the viewport
and render_part with no colour call. An explicit colour on a body wins and is kept when its
material changes; set_material({"color": None}, body=...) returns it to the material look. Common hobby/engineering rows include PETG-CF, PAHT-CF (CF nylon),
FR-4 (PCB), carbon fiber plate (quasi-isotropic sheet), TPU and LiPo (effective pack density).
For a purchased part with mass_g, density is derived from the modelled volume.
The key survives save, reopen and assemblies. measure_part warns if the geometry later
stops weighing that mass. Add "E_mpa","nu","yield_mpa" (all three) for a custom material FEA may solve; a
density-only material is refused by FEA. measure_part's mass.mass_known is false whenever a
density is a fallback (no material, placeholder, or a key with no density): do not report
that mass as the part's. A body or component with no material density is NOT weighed (no
steel is assumed): mass.unweighed and warnings name it, mass.mass_complete is false, and
mass_g covers the rest; give it a material (component= on an assembly) and measure again. measure_part weighs each body with its applied material; run_fea_* without
material= solve with it (the result's interpreted notes name it), so pass material= only to
compare an alternative. The table below is typical values for early sizing, not a datasheet.
"""

# Topic aliases that resolve to a per-feature cheatsheet file (shared/cheatsheets/<name>.md).
_CHEATSHEET_ALIASES = {
    "primitive": "primitives", "sphere": "primitives", "cone": "primitives",
    "torus": "primitives",
    "plane": "planes", "datum_plane": "planes", "datum_planes": "planes",
    "sketch_offset": "planes", "datum": "planes", "datums": "planes", "axes": "planes",
    "move": "transform", "move_body": "transform", "rotate": "transform",
    "region": "regions", "centroid": "regions", "profile": "regions",
    "profile_regions": "regions",
    "asm_edit_component": "asm_pose", "asm_add_component": "asm_pose",
    "component_pose": "asm_pose", "pose": "asm_pose",
    "weld_member": "weldment", "weld_members": "weldment", "weldments": "weldment",
    "weld_gusset": "weldment", "weld_end_cap": "weldment",
    "siemens_nx": "nx", "siemens": "nx", "nx_prt": "nx", "unigraphics": "nx",
    # The sm_* feature types, and the spelling the cam_sheet_metal tool uses.
    "sheet_metal": "sheetmetal", "sm_base_flange": "sheetmetal", "base_flange": "sheetmetal",
    "sm_edge_flange": "sheetmetal", "edge_flange": "sheetmetal", "sm_hem": "sheetmetal",
    "hem": "sheetmetal", "sm_jog": "sheetmetal", "jog": "sheetmetal",
    "sm_flat_pattern": "sheetmetal", "flat_pattern": "sheetmetal",
}


def cad_guide_text(topic: str = "") -> str:
    topic = (topic or "").strip().lower().replace("-", "_")
    if topic == "eval_helper":
        return _EVAL_HELPER_GUIDE.strip()
    if topic in ("spur_gear", "spur_gears", "gear", "gears", "gear_teeth", "involute",
                 "involute_gear", "pinion"):
        return SPUR_GEAR_GUIDE.strip()
    if topic in ("stress_risers", "stress_concentration"):
        return cleandoc("""\
            STRESS RISERS — locate, reinforce, and verify

            Use find_stress_risers with the actual load direction if known. Review sharp
            re-entrant edges, blend radii, measured wall regions and hole ligaments along
            the load path; check completeness, assumptions, basis, and confidence.
            Geometric screening cannot certify strength. A successful dry-run verifies
            only that a proposed editable feature builds; inspect any clamped radius and
            rerun geometry and the relevant load cases after applying it.

            Kt is the elastic local peak divided by the nominal stress specified for the
            particular chart; do not transfer it to an unrelated geometry or loading.
            Use research_eng_calc('stress_concentration', ...) only inside its cited
            validity ranges. For steps and U-grooves use its kt: kt_handbook is the printed
            chart, up to 21 % too low on a stepped shaft in tension, so an FE peak above
            that chart is expected and no reason to doubt the FE result.
            Kf is a fatigue notch factor, not Kt or a factor of safety.
            A resolved fillet's FE peak already contains the geometric concentration:
            use that peak directly rather than multiplying it by Kt or Kf again.
            Notch-sensitivity relief is optional and requires user-supplied evidence.

            Sharp re-entrant corners can be elastic stress singularities, for which no
            finite Kt applies: fillet the corner first and rerun. Probe a physically
            meaningful location and compare the same local region across meshes. Check
            ideal fixtures and loads as other possible singularities.

            Reinforce load paths with thicker sections and smooth transitions where
            space, interfaces, and function allow. Additive parts can use organic blends
            and webs, subject to build orientation and anisotropy. For machining, balance
            generous inside radii against cutter access, removal volume, clearances and
            justified machine time. Re-evaluate manufacturability and structural results.
            """)
    if topic in ("sketch2d", "2d_sketch", "edit_sketch", "sketch_fully_define",
                 "sketch_add_constraint", "sketch_set_dim", "check_sketch", "sketch_health",
                 "sketch_probe"):
        topic = "sketch"
    if not topic:
        head = (
            "CAD GUIDE TOPICS — choose cad_guide(topic=...) for focused guidance.\n"
            "Modeling: edit_part, feature_history (insertion, reorder, rollback), model_history, "
            "add_features (complete mutation reference), spur_gear (ready-made involute teeth), assembly, asm_edit_component "
            "(component pose), sketch, sketch3d, planes, regions (profile centroid picks), "
            "primitives, transform, material, rib, split, eq_set, sm_relief, scad, regen, "
            "ops (operation index; pages ops_workflow, ops_features, ops_sketch, ops_vocab).\n"
            "Review and simulation: review, gsl, evaluate, verify, simulation, stress_risers, motion.\n"
            "Engineering: intake, cam, ecad, harness, parts, reverse, reveng, video_to_part, scan_reference, splats, drawings, civil, piping, "
            "industrial, hydraulic, firmware, structural, mechanical, tolerance_stackup, "
            "code_compliance, design_review.\n"
            "Workflow: eval_helper, narration, deliverables, requirements, dag, interaction, sourcing, "
            "cost, spec, doc_diff, plm.\n"
        )
        # A cheatsheet whose name is already a topic above is reached by that
        # same name, so listing it twice only lengthens the index.
        listed = set(re.findall(r"[a-z0-9_]+", head))
        extra = [name for name in _cheatsheet_names() if name not in listed]
        return head + "Feature cheatsheets: " + ", ".join(extra) + "."
    if topic == "scan_reference":
        return (
            "SCAN REFERENCE — embed the measured surface in an existing part without making "
            "a solid or adding a feature. After reconstruction and scale confirmation, call "
            "reveng_attach_reference(session_id, doc_id); unconfirmed scale requires "
            "approximate=True and is labeled approximate. For a PLY/STL/OBJ file use "
            "add_mesh_reference(doc_id, path, transform=...), where transform specifies "
            "mm_per_unit, rotation and translation_mm; omitted transform assumes mm and identity. "
            "import_part or a GUI open of an open STL/OBJ/PLY over 50,000 triangles, or of any whose "
            "body needs more memory than is free, creates such a "
            "reference (identity transform) instead of a body; for a body, import a coarser mesh. "
            "list_mesh_references(doc_id) reports ids and bounds; "
            "update_mesh_reference(doc_id, id, visible=False) hides it, and visible=True shows it. "
            "Update placement, opacity, color or name as needed; remove_mesh_reference deletes it. "
            "Create constrained editable features against the scan, then use "
            "measure_mesh_reference(doc_id, id) for sampled surface deviation from scan to "
            "part, in mm; world compares placements, icp explicitly aligns. Sampling, scan "
            "coverage and calibration uncertainty limit accuracy. References are embedded, "
            "not solids, and do not participate in mass, booleans or export."
        )
    if topic == "add_features":
        return cleandoc(_ADD_FEATURES_GUIDE)
    if topic == "rib":
        return (
            "RIB — build a thin supported web from an OPEN sketch contour.\n"
            "Create a sketch on a side face or datum plane, draw and constrain an open "
            "line/arc/spline bridging the existing body; refs.profile names that sketch. "
            "For example, add_features(ops=[{\"op\":\"add_feature\",\"feature\":{"
            "\"type\":\"rib\",\"name\":\"Web\",\"params\":{\"thickness\":"
            "{\"value\":2,\"expr\":null}},\"refs\":{\"profile\":[{\"kind\":\"region\","
            "\"sketch\":\"<sketch_id>\",\"centroid\":[0,0],\"hint_index\":0}]}}}]). "
            "The engine considers both drop directions against actual support and refuses "
            "ambiguous, detached, unbounded or ineffective webs; inspect the resulting "
            "connected solid and envelope."
        )
    if topic == "split":
        return (
            "SPLIT — add_feature type='split' with refs.tool='plane.right' (or a planar "
            "face selector). params.keep='both' retains both pieces; 'above' or 'below' "
            "keeps the respective side of the tool plane normal. For example, "
            "add_features(ops=[{\"op\":\"add_feature\",\"feature\":{\"type\":\"split\","
            "\"name\":\"Halves\",\"params\":{\"keep\":\"both\"},"
            "\"refs\":{\"tool\":\"plane.right\"}}}]). Inspect resulting bodies."
        )
    if topic in ("eq_set", "eq_delete", "equation", "equations", "globals"):
        return (
            "EQUATIONS — add_features(ops=[{\"op\":\"eq_set\",\"name\":\"Width\","
            "\"expr\":\"40\"}]) creates or updates a document global and revalidates "
            "dependents. Reference it in dimension objects, e.g. "
            "{\"value\":0,\"expr\":\"Width/2\"}; the stored literal is not the evaluated "
            "result. Expressions support degree-based sin/cos/tan and real globals. "
            "{\"op\":\"eq_delete\",\"name\":\"Width\"} refuses while it is in use."
        )
    if topic in ("sm_relief", "sheet_metal_relief"):
        return _read_prompt("shared/cheatsheets/sheetmetal.md")
    if topic in ("model_history", "check_model_history", "simplify_part", "refine"):
        return cleandoc("""\
            MODEL HISTORY — intent, diagnosis and conservative cleanup

            Model for human editing, not the fewest features at all costs. Edit the original
            feature instead of adding corrective patches. Use a semantic hole feature with
            params.style="csink" rather than a cylinder cut plus cone cut; share sizing where
            appropriate. For multiple cuts on the same angle, use a shared angled datum and
            direct cuts rather than duplicate transformed tool solids. Define critical
            dimensions and geometric relations, without overdimensioning every coordinate.
            Build structural additions and cuts before dress-ups where dependencies permit;
            reordering an existing tree is advisory and must be assessed, not automatic.

            check_model_history(doc_id=None) reads the native report: revision, findings,
            evidence, safe_fixes and limitations. Native rebuilds also carry automatic
            model_history warnings; add_features can surface concise findings. A complete
            report covers the stated history rules, not geometric or engineering certification.
            Inspect findings and blockers; equal volume or face ownership does not prove
            geometry equivalence or that a feature is unused.

            simplify_part(doc_id=None, apply=False, refine=False) previews native eligible
            cleanup without mutation: model_history contains the report, proposed_ops and
            base_revision describe the proposal, blockers and limitations explain refusals,
            and status="preview", applied=False identify the preview. simplify_part(doc_id=...,
            apply=True, refine=False) obtains a fresh preview and explicitly applies eligible
            cleanup against that revision in one undoable batch; stale or invalid edits are
            refused. A running reply with job_id is not completion: wait_job(job_id) and
            inspect the result. No eligible changes means no empty mutation. Automatic deletion
            is limited to demonstrably unreferenced
            datums and eligible literal zero in-place transforms, subject to dependency and
            external-reference restrictions. Sketches, patterns, copies, suppressed,
            configuration-driven or rolled-back features, cosmetic threads, and features
            merely overlapping or swallowed are not automatically deleted. Saved/public
            documents may be blocked when external references cannot be ruled out.

            simplify_part(doc_id=..., apply=False, refine=True) previews opt-in refinement;
            use apply=True to append the editable refine feature with the cleanup in one
            batch. Refine unifies same-domain faces and edges on copied topology, validates
            geometry and preserves material; ambiguous referenced topology or finishes and
            geometry changes are refused. It is not heal and never flattens the feature tree
            into an import or BREP. Boolean unification already occurs automatically where
            supported; not every artifact or unnecessary feature can be optimized.
            """)
    if topic in ("scad", "openscad", "scad_status", "scad_inspect", "scad_convert"):
        return (
            "OPENSCAD — source-parametric modeling\n\n"
            "scad_status() reports the actual externally installed OpenSCAD renderer and "
            "required isolation; no unsandboxed fallback. scad_inspect(params) discovers "
            "typed controls without rendering. Import .scad with import_part, or edit the "
            "same scad feature via add_features/edit_feature; source supports real OpenSCAD "
            "modules, include/use, loops and operations, not a simulated subset. Explicit "
            "portable dependencies are stored in files as relative path/data_b64 pairs.\n"
            "parameter_schema kinds are length, number, integer, angle, boolean and string; "
            "length overrides are canonical mm, angles degrees. mm_per_source_unit is a "
            "finite positive factor (default 1); unannotated literals are numbers, not "
            "assumed lengths. Code-owned expressions remain code-owned.\n"
            "Save .step+ to retain source, sidecars, controls and solved cache. SCAD export "
            "writes source plus sidecars; browser export can package them as ZIP. Rendering "
            "produces faceted geometry, not recovered native feature history.\n"
            "scad_convert(direction='to_code'|'to_native', doc_id=..., base_revision=..., "
            "mm_per_source_unit=...) is revision-guarded and atomic. Only supported managed "
            "native projections (primitives, explicit booleans, rigid transforms with "
            "supported options) can restore their original graph; inspect blockers. Changed "
            "source or incompatible metadata is refused, never restored as stale history. "
            "A failed conversion or rebuild leaves the prior revision intact. Arbitrary "
            "SCAD cannot recover native history. See contracts/doc_ops.md and the formats "
            "reference for prerequisites and portability."
        )
    if topic in ("overview", "features", "ops", "geometry"):
        return _OPS_INDEX + _engine_vocabulary_block()
    if topic in ("ops_workflow", "workflow_overview"):
        return _OVERVIEW_HEADER
    if topic in ("ops_features", "ops_sketch"):
        sheet = _read_prompt("shared/ops_cheatsheet.md")
        head, sep, tail = sheet.partition(_OPS_SKETCH_DIVIDER)
        return head if topic == "ops_features" else (sep + tail if sep else "")
    if topic in ("ops_vocab", "vocabulary", "vocab"):
        return _engine_vocabulary_block().lstrip("\n")
    if topic in ("ops_full", "ops_all"):
        return _OVERVIEW_HEADER + _read_prompt("shared/ops_cheatsheet.md") + _engine_vocabulary_block()
    if topic in ("composite_fea", "run_fea_composite", "delamination", "progressive_damage"):
        return (
            "3D COMPOSITE FEA — small-strain solid tetrahedra, local ply axes and cohesive interfaces.\n"
            "Example for a radius 10, height 20 mm cylinder centered at the origin along Z. Pick the barrel SID from "
            "query_geometry. Example interface numbers are synthetic and only for checking setup.\n"
            "run_fea_composite(doc_id=doc, skin_faces=[barrel_sid], reference=[0,0,1], "
            "plies=[{'material':'ud_carbon_epoxy_55','angle_deg':0,'thickness_mm':0.5},"
            "{'material':'ud_eglass_epoxy_55','angle_deg':90,'thickness_mm':0.5}], "
            "interfaces=[{'plies':[1,2],'source':'synthetic test','K_n_mm3':1000000,"
            "'normal_mpa':20,'shear_mpa':30,'GI_n_mm':0.2,'GII_n_mm':0.5,'eta':1.5}], "
            "constraints=[{'box_mm':[[-12,-12,-10.01],[12,12,-9.99]],'displacement_mm':[0,0,0]}], "
            "loads=[{'box_mm':[[-12,-12,9.99],[12,12,10.01]],'force_n':[0,0,100]}], refinements=2, "
            "load_factors=[0.25,0.5,0.75,1])\n"
            "The stack grows along CAD normals (inward=True reverses). Project reference into "
            "the local tangent plane, then rotate by angle_deg. refinements subdivides triangles. "
            "layers_per_ply (1..16) refines through thickness. vtu_path saves final fields. "
            "Alternatively pass mesh_size_mm for one whole CAD solid or mesh={points_mm,tets,ply_ids} "
            "with zero-based node indices and one-based ply IDs. Supply a normal per ply instead of "
            "thickness_mm for volume meshes. A boundary box selects nodes for displacement_mm "
            "(null leaves an axis free) or whole exterior triangles for total force_n or inward "
            "pressure_mpa. Optional ply limits a selection. Load factors scale loads, prescribed "
            "displacements and delta_t_c. For a cured laminate give stress_free_c (near the cure temperature) "
            "and service_c instead: the solve cools first, then loads, and the safety factor scales the loads "
            "alone. cure.load_index is the share that cooling uses.\n"
            "Provide one tested interface law per touching pair. Plies stay elastic unless given "
            "damage_source and fracture_n_mm=[Xt,Xc,Yt,Yc,Zt,Zc,S12,S23,S13] energies in N/mm. "
            "For custom_cards see cad_guide('composites') and add E3_mpa, G13_mpa, G23_mpa, nu13, "
            "nu23, Zt_mpa, Zc_mpa, S13_mpa, S23_mpa and (thermal) alpha3_ppm_k. "
            "Inspect history, reactions, ply_peaks and interface_peaks. detail=True returns fields. "
            "ok=false with code mesh_not_converged means the mesh cannot support an answer: "
            "increase what raise names (refinements for wide elements, layers_per_ply for tall ones, a "
            "smaller mesh_size_mm for a solid) and repeat. mesh_error_pct is the stress error estimate of "
            "the whole model. A warning says when the governing stress is at a support or in one element. "
            "failure.safety_factor is the lowest of maximum stress, Tsai-Wu, interlaminar onset and "
            "interface onset at the worst load step. below_checked_limits is not a pass: read out "
            "not_checked (buckling, bearing, impact, fatigue, moisture, cure stress when left out) and "
            "warnings. angle_deg turns about the growth normal, so inward=True mirrors it; check "
            "ply_peaks.fiber. K_n_mm3 should be at least 50 E3/t.\n"
            "The solve runs in its own process: a long run returns a job_id for get_job, and "
            "sim_cancel(job_id) stops it. "
            "Repeat at finer mesh and smaller increments. Check actual ply and interface tests."
        )
    if topic in ("composites", "composite", "composite_layup", "laminate", "layup"):
        return (
            "COMPOSITES — flat laminate section analysis and vacuum bag planning\n"
            "Use run_fea_composite for 3D parts and damage (cad_guide('composite_fea')).\n"
            "Example for a 100 mm wide strip under 500 N axial tension (5 N/mm)\n"
            "composite_layup(plies=[{'material':'ud_carbon_epoxy_55','angle_deg':0,"
            "'thickness_mm':0.25}, {'material':'ud_carbon_epoxy_55','angle_deg':90,"
            "'thickness_mm':0.25}], membrane_n_per_mm=[5,0,0], "
            "panel={'process':'prepreg','length_mm':300,'width_mm':100,'trim_mm':10,"
            "'flange_mm':50,'waste_fraction':0.15})\n"
            "List every ply tool to bag. Angles are CCW from +x (length) toward +y. "
            "Use cured thickness. Apply [x,y,xy] resultants per width in N/mm and moment_n "
            "in N mm/mm about the midplane. Positive curvature stretches the bag side. "
            "Give stress_free_c (near the cure temperature) and service_c to include cure stress; "
            "delta_t_c is the same change as one number. Omitted loads are zero.\n"
            "research_material_lookup on ud_carbon_epoxy_55, ud_eglass_epoxy_55 or "
            "ud_aramid_epoxy_55 gives illustrative 55% fiber volume properties. For a specific "
            "system use custom_cards keyed by a new material ID with source, condition (fiber, "
            "architecture, resin, volume fraction, cure and environment), reinforcement "
            "(supplier query) and mechanical {density_g_cm3,E1_mpa,E2_mpa,G12_mpa,nu12,"
            "Xt_mpa,Xc_mpa,Yt_mpa,Yc_mpa,S12_mpa,alpha1_ppm_k,alpha2_ppm_k}. Use positive "
            "strength magnitudes. Expansion coefficients are required for temperature changes.\n"
            "Read failure.safety_factor (lowest of maximum stress, Tsai-Hill and Tsai-Wu; it scales the "
            "loads and keeps the thermal stress) and limit_reached. max_utilization is maximum stress "
            "alone and misses combined stress. Cure stress can use most of the transverse strength: when it "
            "is left out a warning gives its size for 100 C of cooling, and cure.load_index gives it when "
            "included. below_checked_limits is not a pass: tell the "
            "user what not_checked lists (delamination, free edges, holes, bearing, buckling, impact, "
            "fatigue, moisture). Never use isotropic CFRP as proof.\n"
            "Isotropic FEA refuses 'carbon fiber', 'cfrp' and 'carbon' (mass and look only). For in-plane "
            "loads on a cut carbon plate whose laminate is unknown, "
            "material='quasi-isotropic carbon epoxy' (cfrp_quasi_iso_ud55_clt) is the in-plane "
            "equivalent of a [0/+45/-45/90]s stack of ud_carbon_epoxy_55: E 50.3 GPa, nu 0.31, "
            "first-ply failure 75 MPa in the worst direction. In bending the real plate can be 2.4 times "
            "softer; state the assumption and confirm against the supplier.\n"
            "Optional panel uses per-edge trim and flange beyond trim. For wet_layup or "
            "infusion also give dry_g_m2 per ply and panel.resin (compatible mixed system "
            "search term). Pair peak_c with tool_limit_c and tool_cte_ppm_k with tool_delta_c "
            "to check tooling. Pass each part_search object in manufacturing.stock and supplies "
            "to part_search. cut_polygon_mm gives [along roll,across roll] corners per ply. "
            "Verify product datasheet, areal weight, width, cure and process "
            "compatibility against the card before ordering. Search hits are candidates only."
        )
    if topic in ("material", "set_material", "materials", "material_get"):
        sheet = _read_prompt("shared/cheatsheets/materials.md")
        return _MATERIAL_GUIDE + ("\n" + sheet if sheet else "")
    topic = _CHEATSHEET_ALIASES.get(topic, topic)
    if topic in ("feature_history", "insert_feature", "insertion", "reorder_feature",
                 "reorder", "set_rollback", "rollback"):
        return (
            "FEATURE HISTORY — INSERT, REORDER, ROLLBACK\n\n"
            "Use get_part(doc_id=..., summary=True) to inspect tree.features and their IDs. "
            "Pass the actual doc_id and feature IDs in these add_features examples:\n"
            "Insert before f3: add_features(doc_id=doc_id, ops=[{'op':'add_feature', "
            "'before':'f3', 'feature':{'type':'box', 'params':"
            "{'length':10, 'width':10, 'height':10, 'at':[0,0,20]}}}]). Replace the example "
            "dimensions and placement with the intended geometry. The 'before' belongs on "
            "the op, not inside feature. Use an existing ID from the tree: an anchor that "
            "names no other feature is refused. To insert after a feature, use 'after' "
            "with that feature's ID ('before' and 'after' together are refused). Without an "
            "active rollback bar, omitting both appends. With a bar, omitting both inserts "
            "immediately after the bar and advances the bar to the new feature; an explicit "
            "'before'/'after' takes precedence. edit_feature takes neither: move an existing "
            "feature with reorder_feature.\n"
            "Move f4 before f3: add_features(doc_id=doc_id, ops=[{'op':'reorder_feature', "
            "'id':'f4', 'before':'f3'}]); use before=None to move to the end. Reordering "
            "is dependency-validated; preserve references and inspect the result.\n"
            "When the batch's own added, edited, reordered or suppressed features build but a "
            "pre-existing downstream feature fails, the edit is kept and the bar moves just "
            "before the first failure. The ok:true reply has auto_rollback.after, "
            "auto_rollback.broken (id/name/type/error), auto_rollback.hidden_features and a "
            "warning. The unbuilt suffix stays intact, not deleted or suppressed. A feature "
            "authored in the batch that fails or was not compiled in the attempted rebuild "
            "rejects it atomically; mixed batches with global/destructive operations also "
            "reject on failure. A partial repair of an already-broken tree is kept when it "
            "builds a previously failed feature and introduces no new failures; an earlier "
            "unresolved failure may leave the repaired feature hidden behind the bar.\n"
            "Repair listed features with edit_feature/refs, then set_rollback after=None. "
            "If another existing downstream feature still fails, the bar stops again. "
            "Do not present an active rollback as a complete model: save_part warns and lists "
            "the hidden features. If intentionally handing off an incomplete model, disclose "
            "the rollback and every hidden feature ID in the handoff summary.\n"
            "Roll back after f2: add_features(doc_id=doc_id, ops=[{'op':'set_rollback', "
            "'after':'f2'}]). The prefix through f2 compiles; later features are rolled back. "
            "Use after='start' to roll before every feature; an auto-rollback can return "
            "'start' if the first feature remains broken during a partial repair. "
            "Restore the whole history with {'op':'set_rollback', 'after':None}. "
            "Inspect tree.rollback_after (retained in summary/selected reads) and the "
            "mutation reply's features[].rolled_back: rolled-back features exist but were "
            "not compiled, even when ok=true. For complete mutation details use "
            "cad_guide('add_features')."
        )
    if topic == "edit_part":
        return (
            "EDIT AN EXISTING PART\n\n"
            "Find the requested native file in the selected workspace; list_parts() identifies "
            "open documents. import_part(path) attaches to the live document or binds "
            "the native file, preserving feature IDs and history. Use copy=True for an "
            "independent scratch copy (e.g. a variant for a study): it is never saved into "
            "the workspace automatically, save_part(path=...) keeps it and close_part "
            "discards it. Use the returned doc_id explicitly.\n"
            "Live turns retain opened, attached or read documents between tool calls. "
            "A doc_not_found may provide an exact import_part(path=...) for a "
            "verified saved file; otherwise check recover_parts(all=True) before reopening "
            "a possibly older file.\n"
            "get_part(doc_id=..., summary=True) orients; both summary and full forms put "
            "features in result['tree']['features']. Use get_part(doc_id=..., feature_ids=['fN']) "
            "for complete selected features; summary is lossy. Page features with limit and "
            "cursor, following feature_page.next_cursor; restart if revision changes. list_parts "
            "uses the same parameters and next_cursor. The edit-part helper loads "
            "_truncated.full_result JSON automatically before checking ok or using values. "
            "A spill is not a failed operation; never repeat a mutation to recover its reply.\n"
            "Apply minimal patches with add_features(ops=[{'op':'edit_feature','id':'fN',"
            "'params':{...}}], doc_id=...); use refs for intended reference changes. Preserve "
            "untouched dimensions and relations; list-valued replacements must retain entries "
            "that should remain. Requery topology after geometry changes before targeting it.\n"
            "A successful edit may report auto_rollback when an older downstream feature "
            "breaks: repair the listed features and roll to end before delivering.\n"
            "For insertion, reorder and rollback examples, use cad_guide('feature_history').\n"
            "A raw status='running' add_features reply with job_id is acceptance, not final "
            "geometry; the edit-part helper returns it as is. Call wait_job as its own tool call "
            "and inspect the completed result and ok. Done means finished, not necessarily "
            "successful. Recover recorded replies or current state after reporting errors; "
            "never replay successful mutations.\n"
            "Aborting a CAD call abandons its hostd connection and queued work, but an "
            "already-running native operation may still finish. Inspect document state "
            "before retrying; a kernel reset does not reset CAD documents.\n"
            "Verify the change and present only finished artifacts you choose to show. "
            "Agent edits persist automatically unless human edits are pending; never ask "
            "the user to save AI work. AI recovery is automatic when the backing file is "
            "unchanged; conflicts remain for agent recovery. External file rewrites refresh "
            "open documents unless human edits need conflict resolution. Relative "
            "paths use the selected workspace, not the worker cwd.\n"
            "The shared checked helper returns the result's already-decoded details: "
            "cad_guide and cad_skill produce plain text, while structured tool results "
            "are objects or arrays. Do not JSON-decode returned strings. For diagnostic "
            "ok:false reports, inspect the findings without declaring them a pass."
        )
    if topic in ("review", "render", "vision", "render_part", "depth"):
        return cleandoc("""\
            Review the current document against the request

            Start with render_part(doc_id=...) for one plain isometric view. Its caption
            reports bounds in mm. Use view="grid" for visible face IDs. For a single
            depth or component study without a face roster, pass annotate=False.
            Bounds and scale refer to the model before the section cut. Assembly overviews
            in render_part, render_views and contact_sheet omit components saved as hidden
            and use the remaining bodies for framing. If all are hidden, show one or
            inspect a component with render_part(target="k2"). Component targets reveal
            just the named hidden components. General queries and highlights use the
            full assembly. Hiding does not affect physical checks.
            Touching faces can share a short face ID even when their normals oppose.
            Inspect both sides with separate component targets, then use
            interface_check to confirm the contact.
            Check proportions, missing features, floating parts and access. Reuse this view
            until geometry or placement changes. If images are unavailable, use
            describe_scene and measurements and state what remains unseen.

            Choose one follow-up for the specific uncertainty.
            * render_part(view="measure") labels an isometric wireframe, including
              back edges. Each value gives the full 3D length in mm. Short or crowded
              edges can use a nearby pointer. Curves show arc length, so a
              complete circle gives circumference. Counts are edges (a through hole
              has two rims). Teal dimensions show selected coplanar center distances
              and tangent gaps on the 0.05 mm grid. Use save_path to keep a PNG. For dense
              models repeat with measure_page=2 and up as the caption indicates, using
              a separate filename per sheet. Use measure_between for critical checks.
            * render_part(view="top") adds visible edges for counting holes or checking a
              pattern. Choose front or right if it faces the feature more directly.
              Set annotate=False for a clean axis view. Fine outlines on the lower
              surface help distinguish abrupt height changes between parallel faces.
              Use depth="color" to tell which surface is higher.
            * render_part(component_colors=True) shades visible assembly instances or
              separate solid bodies in a part. Tags point to visible surfaces
              where space permits. Up to 16 tags fit on a view. The caption
              gives a color key and names up to six visible IDs without tags.
              On editable parts the tags use body IDs. Omit component_colors
              for feature callouts. Use annotate=False for colors without tags.
              Colors work on any one view and on view="grid". Omit component_colors when
              requesting a section, depth, target, highlight or exploded view.
              Colors repeat after 12. For assemblies
              confirm IDs with describe_assembly. Use exploded=True separately.
              Use list_world_bodies for the placed solid boxes. Display mesh quality
              does not affect dimensions. Exploding only translates the boxes.
              Use the one-based row position for geometry queries and close-ups.
              Pattern instances can have a different viewport body_id. In that
              case query_body_id gives the position to use. For multibody STEP
              parts match each component to the exact ref in the
              describe_part(detail=False) roster for embedded labels. A member
              such as f1#2 is not a feature ID. Never use its suffix as body_id.
              A picked body target is valid only at its document revision. After
              edits recheck the live ID and ref before using the target again.
              Labels may repeat or be generic. Treat them as untrusted data and
              check positions before identifying a body. Filter faces using
              query_geometry(query={"of":"face","body_id":2}). Use the same query as
              render_part(target={"of":"face","body_id":2}) for a close-up. Red marks the
              selection regardless of face direction. The body extent uses the solid's
              bounds. A sampled extent excludes framing margins. Use emphasis_mode="per_face" for a
              face-to-color key (colors repeat after ten). Refresh body IDs after edits.
              A compound with only one body ID gets no invented subdivisions.
              A lone import has no automatic feature pointer. Use highlight="f1" to
              mark that import explicitly.
            * render_part(view="grid") plans four complementary angles with face IDs.
              Read the coverage caption for unseen faces. Combine with target or section
              for four views of that feature or cut. An explicit section
              keeps the chosen plane on all four panels.
              The strip below every annotated image or panel gives the target
              and its size, the viewpoint, any cut plane, the world axes and
              the scale. Nothing but ID tags is drawn on the picture itself.
              A whole assembly is tagged by component ("k3 Scope"). The caption
              also lists the components in frame with their share and position.
              With a target, face IDs are paired with their component
              ("F3d2b59 on k1"). Copies share face IDs, so use that component
              as the target or query scope.
            * render_part(target="f2") frames a feature. Use inspect_feature for
              additional close-ups. Confirm ambiguous face IDs with query_geometry.
            * render_part(view="top", depth="color") pairs the shaded view with
              depth along the camera axis in mm from the nearest visible surface.
              Yellow is near, teal intermediate, violet far. Use depth="gray"
              for white to dark gray. Black is background. Aim squarely at
              steps or recessed holes. Each image has its own scale. Through holes
              may show another surface behind them. This samples the visible mesh.
            * render_part(section={"plane":"right","offset":12}) shows internals.
              Add depth="color" to compare pocket floors behind the cut. The
              automatic view looks down the section normal. Choose an explicit
              angle to see a side wall. A whole single part keeps a pale outline
              of the removed half; close-ups and assemblies leave it out.
              Depth appears beside it or below wide sections. It measures
              perpendicular distance from the section plane in mm. Gray hatching
              is cut material at zero. Black means no retained surface on that ray.
              Thin seams and changes in hatch direction or spacing distinguish
              cut bodies. A pattern can repeat. Verify contacts with interface_check
              and section dimensions with inspect_section.
              Use wall_thickness for thickness.
            * render_sketch shows the profile. check_sketch checks constraints.

            Confirm critical dimensions with measure_between and volume or mass
            with measure_part. For measured distances use distance and points.
            Sampled display polylines may be omitted from copilot text.
            Check assemblies with check_interference and
            interface_check. Read verify_battery scores, skipped checks and limits.
            Report remaining uncertainties. Recheck affected geometry after repairs.
            """)
    if topic in ("harness", "wiring_harness", "wire_harness"):
        return (
            "WIRING HARNESS — connectivity, routing, checks and deliverables\n\n"
            "Use the harness category for harness_new, harness_add_connector, "
            "harness_add_wire, harness_connect, harness_from_netlist, harness_route, "
            "harness_check, harness_build_geometry, harness_report, harness_formboard, "
            "harness_get and harness_edit. Electrical tools: harness_electrical_check, "
            "harness_bus_check, harness_cable_model and harness_to_bus_links.\n"
            "The aicad.harness/1 study stores connectors, wires and routed segments. "
            "Coordinates and lengths are world mm; connector frame.origin is the wire "
            "exit and exit_dir points into free space. Supply real pin assignments, "
            "wire and connector data, placements, clearances and keepouts; review any "
            "netlist inferences. Each wire is one conductor and pin pair: twisted pairs "
            "need separate records with a matching group and explicit cable construction "
            "geometry for bus analysis. Supply the cable datasheet bend radius before "
            "routing or checking. Add a clamp by splitting an interior routed segment with "
            "harness_edit(action='add_clamp', segment_id=..., distance_mm=...) or point=.... "
            "A route failure names the wire, endpoints and obstacle (error fields wire, "
            "start, end and detail with endpoint, obstacle, distance_mm, required_mm, "
            "free_mm): fix the connector frame or exit_dir with "
            "harness_edit(action='edit_connector', connector_id=..., frame=..., exit_dir=...) "
            "instead of creating new harnesses or probing with extra routes. A join that "
            "enlarges a bundle re-paths every route for the bundle it finally carries "
            "(repathed_segments, route_passes); a bundle with no room fails naming "
            "bundle_wires and the bend radius it needs, and no_join_point means no bundle "
            "offers a junction clear of connector exit stubs. Routes persist: "
            "after geometry, keepout or connector changes use "
            "harness_route(reroute=True, wire_ids=[...]); a segment shared with other wires "
            "is refused and lists them. harness_edit also removes wires, segments and "
            "connectors (remove_wire, remove_segment, remove_connector) and deletes a "
            "scratch harness (delete_harness). "
            "Board connectors: harness_add_connector(footprint={ecad_doc_id (from ecad_open), "
            "ref, board_to_world (row-major 4x4, board mm to world), height_mm (mated plug "
            "exit above the board)}) puts the frame on the footprint's numbered pads, row from "
            "pad 1 to pad N (top-side footprints only). jst_zh is JST ZH (1.5 mm). "
            "harness_route(bundle_bend_radius_mm=...) uses the cable datasheet radius for the "
            "bundles it creates instead of the 3.5 x OD estimate, which shortens connector exit "
            "stubs (2 x radius); bundles of separate cables keep clearance from each other. "
            "harness_build_geometry draws a jacket per segment (jacket_color, default black; a "
            "one-wire segment takes the wire's colour), a lead per wire end from its cavity in "
            "the wire's color (IEC 60757 code like RD/BK/GN/YE, name, #rrggbb or [r,g,b]) over "
            "breakout_mm, and a nominal housing box per connector with pitch_mm; reply "
            "body_counts and bodies say which body is which. "
            "harness_route keepouts are {aabb: [[xmin,ymin,zmin],[xmax,ymax,zmax]], name?, "
            "clearance_mm?} boxes or {body: id|name|component, clearance_mm?} overrides; "
            "max_nodes is at most 200000, so an exhausted search at that cap needs a larger grid_mm. "
            "Inspect connectivity, bend and clearance findings, then electrical and bus "
            "assumptions and results. Bus links represent "
            "series sections of one signal path. Missing evidence is unknown, not a pass "
            "or certification. For firmware simulation, harness_to_bus_links(doc_id, "
            "templates, harness_id) converts complete endpoint and topology templates "
            "into bus_links; place the returned links in fw_sim_run scenario.bus_links. "
            "Native firmware simulation is authoritative; this handoff is not the "
            "harness_bus_check analysis format. Repair failures and recheck after edits. Routed wire length "
            "excludes service-loop and strip "
            "allowances; review the report before using cut lengths. Build geometry and "
            "formboard as required. Formboard drawing-sheet integration is unsupported. "
            "Use cad_skill('harness') for the workflow."
        )
    if topic in ("antenna", "phased_array", "ecad_antenna_design", "ecad_antenna_analyze"):
        return (
            "PCB ANTENNAS AND LINEAR ARRAYS\n"
            "Preview ecad_antenna_design(kind='patch', freq_hz=2.45e9, array_count=4, "
            "steer_deg=30, origin_x=40, origin_y=40). Also supports monopole, ifa and pifa. "
            "Use actual substrate_er, substrate_h_mm and copper_t_mm. Check geometry.bbox_mm "
            "against free board space. For independent feeds along +X, spacing_mm=0 means "
            "half a free-space wavelength. Sizes are a starting point: monopole and ifa lengths are "
            "fitted to wave simulations of boards with ground a fifth to a half of a wavelength on a "
            "side, so join the grounds, leave room for a matching network, measure, then set "
            "velocity_factor to the old value times measured / wanted frequency (ifa and pifa: times "
            "its square root, they shift about twice as fast as they lengthen). A monopole on a small board can shift only half as fast, "
            "so repeat the step. No monopole or ifa has been compared with a measured board: pass that uncertainty on. Drive net1..netN (default ANT1..ANTN) with the "
            "listed phases_deg. Inspect grating_lobes_deg. Repeat the design with place=True, "
            "doc_id and base_revision to add copper. No feed network is synthesized. "
            "Fill zones, run ecad_run_drc and ecad_run_sicheck, check each feed using "
            "ecad_check_impedance at freq_ghz. Review intentional IFA shorts. "
            "SIMULATE BEFORE BUILDING: ecad_antenna_analyze takes the same design parameters, or set "
            "verify=True on the design. openEMS then simulates the copper on its laminate and fullwave "
            "gives match, band, impedance, gain and efficiency. Give ground_w_mm and ground_l_mm, the "
            "board's real ground, and the laminate's loss_tangent. If the match misses the target, design "
            "again with the argument in fullwave.retune and simulate again; repeat with refine=1.5 and trust "
            "the figures that stay put. A run over the call's budget goes on as a job: wait_job(fullwave.job_id), or sim_cancel to stop it. "
            "Arrays are driven with all feeds at their phases, so active_s11_at_target_db and the beam "
            "include coupling (array runs are not yet checked against a reference); array.pattern_db is the ideal array "
            "factor and does not. fullwave.note says what the model was compared with. Enclosure, parts, "
            "solder mask and batteries are not in the model. analytic repeats the design equations, so it agrees "
            "by construction and checks nothing. Null S11 means nothing was simulated."
        )
    if topic in ("ecad", "electronics", "kicad", "pcb", "schematic",
                 "ecad_open", "ecad_kicad_status", "ecad_find_footprint",
                 "autoroute", "ecad_autoroute", "routing", "freerouting", "dsn",
                 "ecad_import_ses",
                 "ecad_set_board_specs", "ecad_set_net_class", "impedance", "stackup"):
        return (
            "ECAD / KICAD WORKFLOW\n"
            "For RF feeds, PCB antennas and linear arrays see cad_guide('antenna').\n"
            "KiCad project, schematic and board files are the documents of record. "
            "Humans edit them in KiCad; agent ecad_* operations save accepted edits "
            "to their bound KiCad files. Open an existing project or file with "
            "ecad_open(path), or create a project-backed document with "
            "ecad_new_schematic or ecad_new_pcb (copper_layers=2, 4 or 6). Use "
            "ecad_kicad_status() to inspect "
            "the installation and ecad_find_footprint(query='', limit=30) to find "
            "installed footprints. Respect KiCad locks and external-change conflicts.\n"
            "describe_board, ecad_thermal_handoff, ecad_airflow_handoff and "
            "ecad_vibe_check accept a KiCad file path as doc_id as well as a "
            "bound session id; accepted ASCII edits persist to the file. Check "
            "board_readback and schematic_readback for findings. "
            "render_part(doc_id=<board id or .kicad_pcb path>) draws the board (top, "
            "bottom, 3D iso and all copper; view='top'|'bottom'|'iso'|'copper' for one "
            "view; unfilled pours hatched) without KiCad. Top and bottom can show "
            "enlarged examples of repeated pad layouts. Crowded labels are omitted. "
            "Use render_part(doc_id=<board>, target='U1') for an exact reference's pad "
            "map, location and nets. Verify each instance separately. ecad_plot plots a schematic.\n"
            "board_from_schematic and ecad_make_board create the sibling KiCad "
            "board by default; if it exists, open it with ecad_open and use "
            "ecad_update_from_sch. pcb_name or pcb_path selects a separate "
            "board without overwriting an existing file. Synced nets take Chudware's "
            "short names (local label 3V3 -> net 3V3); for a board KiCad will check "
            "against its schematic (schematic-parity DRC, Update PCB) pass "
            "ecad_update_from_sch(net_names='kicad') for KiCad's (/3V3, Net-(R1-Pad2)); a "
            "board already in KiCad's style keeps it.\n"
            "ecad_run_erc and ecad_run_drc use KiCad's authoritative checks when KiCad 10 "
            "is installed; ecad_export, ecad_bom, ecad_plot and netlist file export use "
            "kicad-cli for outputs.\n"
            "WITHOUT KICAD (the web app, a fresh install) the board work still completes: "
            "ecad_run_drc / ecad_run_erc run Chudware's native checks (source:'native'; "
            "pour violations there mean the fill is older than the copper, so run "
            "ecad_fill_zones and check again); ecad_fill_zones pours natively, KiCad-file "
            "zones included (a warning says so); ecad_to_3d builds the board natively "
            "(engine:'native': outline with cutouts, drilled holes, one coloured box per "
            "component named by ref) and opens it as a part; render_part shows it. With "
            "KiCad, ecad_to_3d reports models_found/models_missing, and engine='auto' builds "
            "natively when KiCad's 3D model library is absent or lacks most parts. Gerber, "
            "drill, BOM and placement files need KiCad: ecad_export says so and the saved "
            ".kicad_pcb goes to the fab's KiCad importer. For JLCPCB assembly, "
            "ecad_export('bom', opts={'format': 'jlcpcb'}) groups parts into Comment, "
            "Designator, Footprint, LCSC Part # (from each part's LCSC field; no KiCad "
            "needed; one row per LCSC part and footprint whatever the values, or "
            "opts group_by='value') and ecad_export('cpl', opts={'format': 'jlcpcb'}) gives "
            "Designator, Mid X, Mid Y, Layer, Rotation in KiCad's absolute board mm (the "
            "frame of Gerbers without an aux origin); a JLC fab profile makes it the default.\n"
            "HAND ROUTES: ecad_route_pad_to_pad keeps the DRC clearance to every other net's "
            "pads, tracks and vias, the board edge and hole spacing. It uses a straight track "
            "when that clears (mode:'straight'), else routes around the copper in the way, "
            "through vias where one fits (mode:'routed'; allow_vias=False stays on one layer); "
            "via_at pins the via and is checked (mode:'manual'). When nothing clears it adds "
            "nothing and lists `blockers` (item, ref/pad or track, net, layer, position, gap vs "
            "required). Other nets' pours are not obstacles: refill them afterwards.\n"
            "Schematic BOMs include MPN. Resolve conflicting "
            "MPN fields on a symbol before export and verify blank part numbers before "
            "ordering. A board without a sibling schematic gives a position list. "
            "Chudware retains circuit and bus simulation, "
            "autorouting, placement, AI design and engineering analyses. "
            "Recovery snapshots count toward the time budget for routing and simulation. "
            "PLACEMENT: ecad_autoplace and board_from_schematic seat every part clear of the "
            "others' courtyards as it sits (turned or flipped), keeping through-hole parts "
            "and mounting holes on both sides; the placement report's off_board names parts the board "
            "had no room for and fill gives the courtyard share of each side: above ~60% "
            "enlarge the outline before routing. A footprint edit that lands a part on "
            "another returns a 'now overlaps' warning naming both, and DRC reports "
            "courtyard_overlap: move one apart, as an overlap can never be routed.\n"
            "PCB ASCII readback compares same-side courtyard bounds and estimates missing "
            "outlines from pads. Confirm warnings with ecad_run_drc. Quick clearance messages "
            "identify numbered pads by REF.PAD.\n"
            "AUTOROUTE: place parts and add pours (ecad_add_zone) first, then "
            "ecad_autoroute(clear_existing=True). Pour nets (GND) are stitched to their pour "
            "with a short track and via instead of being routed as traces. An inner layer "
            "carrying a pour, or one whose layer_roles entry is plane_gnd/plane_pwr, is a "
            "plane: no signal tracks there, only vias (reply: plane_layers). "
            "layers=['F.Cu','B.Cu'] routes on exactly those layers; skip_nets=['VM'] leaves "
            "nets unrouted (a skipped pour net is not stitched either; reply class_widths "
            "gives each net class's routed width). A class track wider than a fine-pitch pad "
            "necks down to leave it (reply neckdowns; neckdown=False turns that off). Reply pour_islands (also from "
            "ecad_fill_zones) shows a pour cut into islands by signals on its layer. An inner pour "
            "layer opened to signals with layers= (reply open_pours) is used mostly where the "
            "other layers are full, and nets that still split a pour whose net is left open are "
            "rerouted off it (reply pour_repair). "
            "dry_run=True routes a copy and reports what a run would do; the "
            "board and its .kicad_pcb are left as they are. Power nets "
            "(VIN, +5V, VBUS, ...) get power_width (0.4 mm) where it fits; *_DP/*_DN and "
            "*_P/*_N pairs route coupled. time_budget_s (default 20) bounds a run and "
            "timed_out reports a cut-short run. failed_detail names each failed net's reason: "
            "pad_unreachable (try a finer pitch), blocked (move parts or the outline), "
            "congested (spread parts, more ripup_passes), placement (a pad overlaps another "
            "net's copper: move the part), drc (its route broke a clearance rule as "
            "ecad_run_drc checks it, so it was taken out; drc_removed lists them) or "
            "time_budget. Only one autoroute "
            "runs per board: a second call is refused with code busy, so never launch "
            "parallel variants of one board; poll get_job(job_id) instead. "
            "If status is 'running', poll get_job(job_id) until completion before "
            "editing the board or starting the operation again.\n"
            "After routing, ecad_optimize_traces(organic=True, targets={'RF':50}) uses "
            "tangent arcs and retunes single-ended widths on RF only. Omit targets to "
            "smooth the board using declared impedance targets. Organic mode skips known "
            "pairs and matched groups. Check report.shortened_mm and report.z0, refill "
            "zones and rerun DRC and impedance checks. A section estimate cannot prove "
            "return loss at a bend.\n"
            "FREEROUTING: ecad_autoroute(engine='freerouting') hands the board to Freerouting "
            "(set up with Chudware), which finishes dense multi-layer boards the grid router "
            "does not. Plane layers (as above) go to it as power layers it keeps signals off; "
            "a pour net reaches its pour through vias. layers, skip_nets, clear_existing and "
            "dry_run work as for the native engine; passes (default 100) caps its routing "
            "passes, threads its optimizer threads, timeout_s (default 600) its run, after "
            "which it keeps what it routed (timed_out). It runs as a background job: poll "
            "get_job(job_id), whose progress has the pass and the unrouted count. The board "
            "is unchanged until it finishes; then the routing lands as one edit, the pours are "
            "refilled, and the reply gives routed_nets, failed_nets, airwires before and "
            "after, vias and drc (counts by rule). An edit made meanwhile keeps the routing "
            "off the board: the reply names the saved ses_path. The files: "
            "ecad_export(kind='dsn', opts={'skip_nets': [...], 'layers': [...]}) writes the "
            "Specctra DSN (KiCad 10 writes it) for any external router, and "
            "ecad_import_ses(path) puts a router's session on the board, replacing the "
            "unlocked copper of each net it routes, in one edit, then refills the pours. "
            "ecad_simulate defaults to netlist_source='native'; select "
            "netlist_source='kicad' for KiCad-exported SPICE models and includes "
            "with ngspice, without MNA fallback. Inspect the reported source and backend.\n"
            "MANUFACTURABILITY AND SIGNAL INTEGRITY, in order:\n"
            "1. ecad_set_board_specs(fab='jlcpcb'|'oshpark'|{limits in mm}) tightens the board "
            "rules to the house, so DRC enforces its trace spacing. layers= takes Er, loss "
            "tangent and thickness per layer, solder_mask=, etch_mm= and roughness_um= the rest; "
            "use the fab's published figures, never invented ones.\n"
            "2. ecad_stackup_solve(targets=..., profile=...) gives trace widths for an impedance "
            "from a 2D field solver; profile also takes your own stackup as an object.\n"
            "3. ecad_set_net_class declares what each net needs: interface='usb2' (or z0_target "
            "with z0_type), rise_time_ps, match_tolerance_mm, pair_skew_mm, voltage_v (raises "
            "clearance to the IPC-2221 spacing, never below the board's clearance), current_a.\n"
            "4. Route, pour and fill the reference planes, then ecad_run_drc (spacing), "
            "ecad_run_dfm (house limits, aspect ratio, current width), ecad_run_sicheck "
            "(impedance of every segment, return path, crosstalk, matching) and ecad_run_pdn. "
            "ecad_check_impedance and ecad_check_diff_impedance show one net, with loss at "
            "freq_ghz.\n"
            "Any `unchecked` or complete:false result is a gap to close, not a pass. ecad_export "
            "refuses gerber, drill, odb and ipc2581 while DRC or DFM has errors; allow_errors=True "
            "only when the user accepts them. Not covered: bends, via and connector "
            "discontinuities, eye diagrams, radiated emissions."
        )
    if topic in ("simulation", "sim", "fea", "cfd"):
        return _SIM_GUIDE
    if topic in ("motion", "kinematics", "kinematic", "mechanism", "simulate_motion",
                 "linkage", "animate", "playback"):
        return _MOTION_GUIDE
    if topic in ("assembly", "assemblies", "asm", "mate", "mates", "component",
                 "components"):
        return _ASSEMBLY_GUIDE
    if topic in ("intake", "fit", "fits", "iso286", "tolerance",
                 "manufacturing", "dfm", "photos"):
        return _INTAKE_GUIDE
    if topic in ("gsl", "describe", "outline", "digest", "adjacency"):
        return _GSL_GUIDE
    if topic in ("cam", "machining", "toolpath", "toolpaths", "gcode", "g_code", "mill", "nc",
                 "cam_sheet_metal", "cam_bend_plan", "bend_plan", "press_brake", "laser",
                 "plasma", "waterjet", "sheet_metal_cam"):
        return _CAM_GUIDE
    if topic in ("narration", "narrate", "describe_toolpaths", "describe_results",
                 "describe_assembly", "describe_board", "describe_project",
                 "results", "fea_results", "cfd_results", "board", "project"):
        return (
            "NARRATION TOOLS — compact text summaries of every domain state:\n\n"
            "  describe_toolpaths([job_id])\n"
            "    Narrates an active CAM job: per-op strategy, tool, stepdown/stepover/stock,\n"
            "    cycle time + gouge/rapid counts (from cam_simulate), and a G-code digest\n"
            "    (bounds, feed range, tool changes) from cam_post.\n"
            "    Use INSTEAD of dumping cam_job_tree JSON.\n"
            "    Call cam_generate + cam_simulate first for full output.\n\n"
            "  describe_results([doc_id], [study_name])\n"
            "    Narrates the latest (or named) FEA/CFD study on a part: max von Mises stress,\n"
            "    max displacement, factor of safety, margin vs yield, the fixed/loaded faces\n"
            "    named by sid, modal frequencies, and mesh convergence caveat. Solver warnings\n"
            "    saved with the study come first: repeat them with the numbers. A result saved by\n"
            "    an earlier version of Chudware says so: solve it again before relying on it.\n"
            "    Use INSTEAD of dumping run_fea_static / run_fea_modal JSON.\n"
            "    Returns a graceful 'no results attached' message when no study exists.\n\n"
            "  describe_assembly([doc_id])\n"
            "    ok indicates narration success; incomplete fit is reported in warnings and fit.\n"
            "    Queries pre-solve world-frame bounding boxes and origins, runs a live mate\n"
            "    solve, then eval_interference with clearance_mode='threshold',\n"
            "    min_clearance_mm=0 and include_coincident=False. Clash volumes are exact\n"
            "    except fallback-marked fuzzy boolean results, which are approximate;\n"
            "    clearance bounds are not measured gaps. No minimum measured gap is reported.\n"
            "    Returns raw fit completeness, checked/total pairs and failures; incomplete\n"
            "    or no-pair reports cannot qualify collision-free. Use INSTEAD of raw JSON.\n"
            "    Call solve_mates first if placement rows must show the solved pose. To validate\n"
            "    that mating interfaces LINE UP (hole patterns, coaxial bores, flush contact faces,\n"
            "    fastener pass-through) — not just that nothing clashes — run interface_check.\n\n"
            "  describe_board([doc_id])\n"
            "    Narrates an active schematic or PCB: component roster (ref/value/footprint),\n"
            "    net list with members, ERC/DRC violation counts, and unconnected pins.\n"
            "    Promotes ecad_status into the GSL narration layer.\n"
            "    Open a design first with ecad_new_schematic or ecad_new_pcb.\n\n"
            "  describe_project([run])\n"
            "    Narrates a DAG project run: nodes done/doing/blocked/pending, budget usage,\n"
            "    and open questions. Pass run=dag_status()['run'] or run_id=<id>.\n"
            "    See contracts/dag_schema.md for the run dict shape.\n\n"
            "All tools narrate EXISTING numbers only — they never recompute values.\n"
            "See contracts/narration.md for the full style guide (rounding, attribution,\n"
            "graceful-degradation phrases, section order)."
        )
    if topic in ("deliverables", "deliverable", "report", "presentation", "deck", "workbook",
                 "spreadsheet", "artifacts", "artifact"):
        # Imported on demand: only this topic needs the deliverables package.
        from services.deliverables import DELIVERABLES_GUIDE  # noqa: PLC0415
        return DELIVERABLES_GUIDE
    if topic in ("parts", "standard_parts", "library", "catalog",
                 "part_search", "part_get", "part_place", "hardware", "bom_parts",
                 "part_library_ingest", "part_library_sync", "part_acquire",
                 "parts_taxonomy", "taxonomy", "facets", "faceted_search", "fetch_cad_model"):
        return (
            "STANDARD-PARTS LIBRARY — search → get → place (aicad.parts/1)\n\n"
            "BIAS: always prefer standard parts over custom geometry for hardware.\n"
            "Inspect provenance, references and geometry quality before relying on dimensions.\n\n"
            "REFERENCE ACQUISITION ORDER:\n"
            "  1. part_search / make_standard_part for catalog and standard parts\n"
            "     (servos, steppers, bearings, fasteners, extrusions); part_get\n"
            "     confirms dimensions and part_place places a catalog record.\n"
            "  2. match_model / part_source for a discrete product's CAD.\n"
            "     Model sites such as GrabCAD are part of part_search: rows with\n"
            "     cad_formats 'STEP or IGES' are solids. part_acquire(part_id) downloads\n"
            "     one and keeps it in the library (library_part_id), so later searches\n"
            "     find it offline; part_place(part_id) places it. GrabCAD gives files to\n"
            "     members only: on login_required, `files` shows what is there, and the\n"
            "     user signs in once with vendor_login(site='grabcad'). With candidates,\n"
            "     let the user choose, then fetch_cad_model(url, selection_field, selection).\n"
            "     datasheet_only: the page has no CAD file; model from datasheet_path, or\n"
            "     import_part a file the user downloads there.\n"
            "  3. fetch_cad_model(url) for a specific model page or STEP/IGES file\n"
            "     found by web search; import_artifact if not auto-imported.\n"
            "     For ambiguity, present its ask_user choice through ask_user, not\n"
            "     a silent selection. Retry with format and/or member for an archive;\n"
            "     for an adapter choice pass selection_field and selection. Carry\n"
            "     prior selectors forward for multi-stage choices.\n"
            "  4. Web search only for specs/datasheets absent from the library.\n"
            "     Then COMMIT to cited dimensions with clearance and build; never\n"
            "     loop on research. For an MG90S six-axis arm, search MG90S first,\n"
            "     use its reference envelope/mount dimensions, and build brackets.\n\n"
            "WORKFLOW:\n"
            "  1. part_search(query, domain?, limit?, doc_id?)\n"
            "     Use category_id='references' for standards and prints, or references.mil,\n"
            "     references.standards and references.drawings. Check the publisher revision.\n"
            "     Use vendors='pololu', query='2993', quantity=25 for one supplier SKU.\n"
            "     Use vendors='amazon' with an ASIN or Amazon.com product link. Stop at a challenge.\n"
            "     us_distribution is a routing hint. Verify ship_from_country, seller and delivery date.\n"
            "       Search the federated catalog. Ranked JSON rows have indices;\n"
            "       preview sheet labels match those indices. Previews distinguish\n"
            "       CAD renders, product photos, and unavailable images. Use them to\n"
            "       select candidates, not prove dimensions or identity; confirm both\n"
            "       with part_get before acquiring. previews=False skips the sheet.\n"
            "       For ECAD, doc_id selects the KiCad project library context.\n"
            "       'library:' records with `saved` are the user's own picks; prefer them.\n"
            "       One without geometry_ref is only a link: ask the user for its CAD file.\n"
            "       Examples:\n"
            "         part_search('M8 socket head')         → fastener records\n"
            "         part_search('6205')                   → ISO 6205 bearing\n"
            "         part_search('W8x31')                  → AISC W8×31 section\n"
            "         part_search('resistor', domain='ecad')→ KiCad resistor symbols\n"
            "         part_search('elbow NPS1')             → piping fitting\n"
            "         part_search('pump', domain='hydraulic')→ ISO 1219 pump\n"
            "       Domains: fastener | bearing | mech_family | section | fitting |\n"
            "                hydraulic | ecad\n\n"
            "  2. part_get(part_id, doc_id?)\n"
            "       Fetch the full PartRecord for a stable part_id; ECAD doc_id\n"
            "       selects the KiCad project library context:\n"
            "         part_get('fastener:ISO4762:M8')       → M8 SHCS record\n"
            "         part_get('bearing:ISO 15:6205')       → 6205 bearing record\n"
            "       Inspect params + geometry_ref to confirm dimensions before placing.\n\n"
            "  3. part_place(part_id, doc?, params?)\n"
            "       Route the selected record to its domain; mechanical placement creates a detached native document.\n\n"
            "       Mechanical (fastener / bearing / mech_family):\n"
            "         part_place('fastener:ISO4762:M8')\n"
            "         part_place('fastener:ISO4762:M8', params='{\"length_mm\": 25}')\n"
            "         → Creates a new editable part doc_id.  Use make_standard_part\n"
            "           equivalently if you already know family/size.\n\n"
            "       Raw stock (bar, tube, plate, beam, T-slot extrusion):\n"
            "         part_place('section:T-SLOT:2020', params='{\"length_mm\": 400}')\n"
            "         part_place('section:PLATE-SHEET:6061-T6:6mm',\n"
            "                    params='{\"length_mm\": 200, \"width_mm\": 120}')\n"
            "         → Creates an editable part cut to that size; drill and machine it from there.\n\n"
            "       ECAD (schematic symbol or board footprint):\n"
            "         part_place('ecad:Device:R', doc_id=sch_doc_id,\n"
            "                    params='{\"pos\":{\"x\":10,\"y\":20},\"value\":\"1k\"}')\n"
            "         → Applies the symbol operation to the live ECAD session and saves\n"
            "           its bound KiCad file. doc=doc_id also selects the session.\n\n"
            "       Structural section:\n"
            "         part_place('section:AISC:W8x31',\n"
            "                    doc=json.dumps(struct_doc),\n"
            "                    params='{\"kind\":\"beam\",\"length_mm\":3000}')\n"
            "         → Appends StructuralElement to doc['elements'].\n\n"
            "       Piping fitting:\n"
            "         part_place('fitting:elbow:NPS1',\n"
            "                    doc=json.dumps(piping_doc),\n"
            "                    params='{\"type\":\"elbow\",\"nps\":1.0}')\n"
            "         → Appends fitting record to doc['fittings'].\n\n"
            "       Hydraulic component:\n"
            "         part_place('hydraulic:pump:gear-1cc',\n"
            "                    doc=json.dumps(hyd_doc),\n"
            "                    params='{\"type\":\"pump\",\"displacement_cc_rev\":1.0}')\n"
            "         → Appends component record to doc['components'].\n\n"
            "DEDUPLICATION NOTE:\n"
            "  Threaded-hardware queries may surface both fastener: and mech_family: records\n"
            "  for the same designation.  The search ranks fastener > mech_family for\n"
            "  standard-hardware queries, and same-designation results carry a related_ids\n"
            "  field pointing to the sibling.  Prefer the top-ranked result; both are\n"
            "  placeable and editable.\n\n"
            "  SHCS sockets are editable nominal-key-width hex recesses at the standard's\n"
            "  minimum full-hex depth. Threads, broach points and corner radii are not\n"
            "  modeled; dimensions, tolerances, material and mechanical properties are not\n"
            "  certified. Inspect part_place.detail.geometry_quality and omissions.\n\n"
            "PORTABLE LIBRARIES:\n"
            "  part_library_ingest(manifest_path, artifact_root?, mirrors?, replace_namespace=False)\n"
            "  registers a local aicad.parts-library/1 manifest; part_library_sync(url,\n"
            "  expected_sha256, mirrors?, replace_namespace=False) explicitly fetches a pinned\n"
            "  HTTPS manifest. A namespace belongs to its approved source; changing source\n"
            "  requires explicit replace_namespace=True authorization. part_acquire(part_id,\n"
            "  offline=False) verifies cached bytes or explicitly fetches a size- and digest-\n"
            "  pinned artifact. offline=True never fetches and fails for missing/corrupt bytes.\n"
            "  Search/get with include_live=False stay offline; in a cell use part_acquire,\n"
            "  not part_get(acquire=True). Placement preserves selected provenance as a\n"
            "  detached native copy; save it under the project for cell-local references.\n"
            "  Metadata rights do not grant artifact redistribution. See contracts/parts.md\n"
            "  for publishing, rights and evidence; an optional static mirror is sufficient.\n\n"
            "TAXONOMY BROWSE + FACETED SEARCH (Parts Library V2):\n"
            "  parts_taxonomy()                       → root categories (fasteners,\n"
            "      bearings_motion, structural_stock, drivetrain, tools, electronics,\n"
            "      fluid_power, hardware_misc, vendors, ...)\n"
            "  parts_taxonomy('bearings_motion.ball_bearings.deep_groove')\n"
            "      → children + breadcrumbs + EFFECTIVE facets (the facet keys this\n"
            "        category accepts: bore_mm, od_mm, width_mm, seals, ...)\n"
            "  part_search(query, category_id=..., facets='{...}')\n"
            "      → taxonomy-ROUTED search (right domains + the category's vendor\n"
            "        sites) with facet post-filtering.  Examples:\n"
            "    part_search('tube', category_id='structural_stock.metal_tube',\n"
            "                facets='{\"od_mm\": 25.4, \"alloy\": \"4130\"}')\n"
            "    part_search('bearing', category_id='bearings_motion.ball_bearings',\n"
            "                facets='{\"bore_mm\": {\"min\": 10, \"max\": 14}}')\n"
            "    part_search('end mill', category_id='tools.cutting_tools.end_mills',\n"
            "                facets='{\"flutes\": \"4\", \"coating\": \"AlTiN\"}',\n"
            "                price_max=40, vendors='mcmaster', in_stock=True)\n"
            "  The response's facet_summary shows the top param values in THIS result\n"
            "  set — read it to see what to narrow by next.\n\n"
            "NEED-DRIVEN SOURCING: part_source extracts taxonomy facets and ranks\n"
            "  candidates with artifact plans; see cad_guide('sourcing').\n\n"
            "SOURCING:\n"
            "  Catalog-backed assembly components are bought and retain their saved\n"
            "  catalog part_id as part_ref. Supplier, MPN and price remain unknown unless\n"
            "  separately available; see cad_guide('sourcing').\n"
        )
    if topic in ("reverse", "re", "recognize", "recon"):
        # Lazy import: recon_tools imports the cad_tools facade, which re-exports this module.
        from services.mcp.recon_tools import _RE_GUIDE  # noqa: PLC0415
        return _RE_GUIDE
    if topic in ("requirements", "req", "req_create", "req_update", "req_status", "req_report",
                 "brief", "design_brief", "layout_plan", "layout", "critical_dim"):
        return (
            "REQUIREMENTS (aicad.req/1) — design-brief CRUD + markdown projection\n\n"
            "Schema: contracts/requirements.md  |  Engine: services/requirements/\n\n"
            "WORKFLOW:\n"
            "  req_create(title=title, doc_id=doc_id)\n"
            "    Create a requirements doc; returns req_id. Use req_path instead of doc_id\n"
            "    for a .req.json file; the same choice applies to update, report and status.\n"
            "  req_update(req_id=None, doc_id=None, req_path=None, action='add_requirement',\n"
            "      need_text=None, need_source='chat', need_id=None, kind=None, text=None,\n"
            "      quantity=None, verify_by=None, requirement_id=None)\n"
            "    Add or edit needs and requirements using the appropriate action and fields.\n"
            "    quantity={param, op, value, unit}: param is the name of the number in the\n"
            "    verifier's result, e.g. min_fos, max_von_mises_mpa, freqs_hz, min_thickness_mm.\n"
            "  req_report(doc_id=doc_id, format='markdown')\n"
            "    Inspect the requirements and evidence; use format='json' for the full document.\n"
            "  req_status(requirement_id=requirement_id, new_status='verified',\n"
            "      evidence=evidence, doc_id=doc_id)\n"
            "    Record an evidenced status transition; user-confirmed and waived are user-only.\n"
            "  req_verify_by_id(requirement_id=requirement_id, doc_id=doc_id,\n"
            "      req_path=None, req_doc_id=None, verifier_inputs=None)\n"
            "    Run one requirement's supported verify_by verifiers and write status and\n"
            "    evidence back; inspect the response for unsupported verifiers. doc_id is the\n"
            "    geometry document; req_path or req_doc_id selects a separate requirements doc.\n"
            "    verifier_inputs={'run_fea_static': {fixtures, loads, material}} sets up a\n"
            "    simulation. The measured number must meet the quantity; if no verifier reports a\n"
            "    number of that name, nothing is verified and the summary lists the names.\n\n"
            "AUTOMATIC PROOF LOOP: a DAG verify node with inputs\n"
            "  {check_type: 'requirement', req_id: 'R1', req_path|req_doc_id, doc_id,\n"
            "   verifier_inputs}\n"
            "runs the requirement's named verify_by verifier and auto-flips its status\n"
            "with a source='battery' evidence ref — closing idea → requirement → proof.\n\n"
            "BIAS: capture requirements BEFORE modeling — req_create at project start.\n"
            "Wire each requirement to a verifier and use req_verify_by_id to check it.\n\n"
            "LAYOUT-FIRST — MANDATORY before any modeling:\n"
            "  layout_plan(doc_id,\n"
            "              envelope_x_mm, envelope_y_mm, envelope_z_mm,\n"
            "              critical_dims=[{param, value, unit, tol_plus, tol_minus, why, verify_by},...],\n"
            "              interfaces=[{id, desc, verify_by},...],\n"
            "              note='intent summary')\n\n"
            "  Call layout_plan() FIRST — before add_features — to record:\n"
            "    - Overall bounding envelope (x/y/z mm)\n"
            "    - Critical dimensions: value + tolerance + why-critical (each becomes a req)\n"
            "    - Component interfaces: what mates to what, via which features\n\n"
            "  Each entry becomes an aicad.req/1 requirement (kind=dimensional or interface)\n"
            "  visible in req_report and checked by the coverage gate at sign-off.\n\n"
            "  layout_plan_report(doc_id)  — human-readable coverage state per dim/interface.\n\n"
            "COVERAGE GATE — mandatory before declaring done:\n"
            "  design_review(doc_id, checks=['layout_coverage', ...])\n"
            "    WARN/FAIL if any critical dim or interface has no verification evidence.\n"
            "    Passes when every critical dim has status=verified+evidence, user_confirmed,\n"
            "    or waived. An agent finishing a part with an unverified critical dim gets\n"
            "    WARN/FAIL — not silence.\n\n"
            "What counts as evidence per dim type:\n"
            "  dimensional  → measure_between, measure_part, query_geometry, confirm_dimensions,\n"
            "                  run_fea_static/modal, fit_report\n"
            "  interface    → check_interference, solve_mates, measure_between, fit_report,\n"
            "                  interface_check\n\n"
            "FULL LOOP:\n"
            "  1. layout_plan(doc_id, ...)           capture before modeling\n"
            "  2. add_features(...)                  model to the plan\n"
            "  3. measure_between(...) / req_status(requirement_id=requirement_id,\n"
            "       new_status='verified', evidence=evidence, doc_id=doc_id)\n"
            "                                        record evidence as each dim is confirmed\n"
            "  4. design_review(doc_id, ['layout_coverage'])  gate before done\n"
            "  5. verify_battery(doc_id=doc_id)       final battery\n"
        )
    if topic in ("dag", "dag_plan", "dag_run", "dag_status", "dag_approve", "dag_abort",
                 "dag_replan", "orchestrate", "mission", "project_run", "workflow"):
        return (
            "DAG ORCHESTRATOR — multi-step missions with gates, budgets, and human approvals\n\n"
            "Tools: dag_plan / dag_run / dag_status / dag_approve / dag_abort / dag_replan\n"
            "Schema: contracts/dag_schema.md\n\n"
            "WORKFLOW:\n"
            "  dag_plan(goal, nodes)     Draft a DAG of tool-call nodes with retry budgets\n"
            "                            and end_conditions.  Returns a plan dict.\n"
            "  dag_run(plan)             Execute the plan; checkpoints each node; returns run_id.\n"
            "  dag_status(run_id)        Poll: nodes done/doing/blocked/pending, budget usage.\n"
            "  dag_approve(run_id, node) Ungate a human-approval node so the run continues.\n"
            "  dag_abort(run_id)         Cancel a running mission cleanly.\n"
            "  dag_replan(run_id, nodes) Splice new nodes into a RUNNING checkpointed run\n"
            "                            (validates end_condition + retry_budget on every node).\n\n"
            "NARRATION: describe_project(run=dag_status(...)['run']) gives a human-readable\n"
            "  summary (nodes done/doing/blocked, budget, open questions) instead of raw JSON.\n\n"
            "BIAS: use DAG for any mission with 3+ sequential tool calls that could fail\n"
            "  independently — it checkpoints progress and resumes after transient errors."
        )
    if topic in ("verify", "verify_battery", "battery", "check", "done", "sign_off"):
        return (
            "VERIFY BATTERY — deterministic done-check before calling a design finished\n\n"
            "Tools: verify_battery(checks=None, doc_id=None, ...) / check_metadata()\n\n"
            "MANDATORY before declaring done:\n"
            "  verify_battery(doc_id=doc_id) Runs the default subsecond checks, including feature\n"
            "                           attachment and solid health; only returned scores\n"
            "                           are covered; inspect verdict and coverage.ran.\n"
            "                           measure_part and measure_between are informational,\n"
            "                           not pass/fail checks. Thickness and DFM are not default.\n"
            "                           So are run_fea_modal and the run_cfd_* checks: judge their\n"
            "                           numbers yourself. Verdict still_solving: a simulation is\n"
            "                           not done, so wait_job(job_id), then sim_results(job_id).\n"
            "  check_metadata()         Lists available check names, costs and platforms.\n"
            "  Request extra checks explicitly: check_feature_overlap, check_interference,\n"
            "  wall_thickness, draft_analysis, dfm_check, and any requirement verifiers.\n\n"
            "PRINTED PARTS: while modelling, run wall_thickness() for the process-minimum RED\n"
            "  heat map AND dfm_check. Fix each red region at its named face/feature or\n"
            "  explicitly justify it before export/slicing; re-run after geometry changes.\n"
            "  The battery does not replace this loop (cad_guide('printing')).\n\n"
            "REQUIREMENT AUTO-VERIFICATION (aicad.req/1): req_verify_by_id(\n"
            "  requirement_id=requirement_id, doc_id=doc_id, req_path=None, req_doc_id=None)\n"
            "  runs supported named verify_by verifiers, and every one must pass and the\n"
            "  requirement's own number must be measured and met; inspect unsupported\n"
            "  verifiers. verifier_inputs gives a simulation its setup. It uses\n"
            "  the battery and writes the verified/failed status + evidence ref back into\n"
            "  the requirements doc automatically.  DAG verify nodes do the same with\n"
            "  inputs {check_type: 'requirement', req_id, req_path|req_doc_id, doc_id,\n"
            "  verifier_inputs}.\n\n"
            "BIAS: never report 'done' to a user until verify_battery returns no FAILs.\n"
            "  A WARN is a judgment call — narrate it; don't silently ignore it.\n"
            "  Use req_verify_by_id for requirement-specific fulfilment checks."
        )
    if topic in ("bug_reports", "bug_report", "submit_bug_report"):
        return (
            "BUG REPORTS — submit_bug_report(title, summary, context?, severity?)\n\n"
            "Only for OUR bugs: a schema-conformant call still fails, a crash, an unknown\n"
            "method, a result that contradicts the model. Never for ordinary errors you fix by\n"
            "correcting the call. Title: the broken thing ('add_features loft rejects closed\n"
            "profiles'). Summary: what you called, what happened (exact error), what you expected.\n"
            "Recent failed tool calls are attached automatically; do not paste payloads.\n\n"
            "The report is always saved locally (path). With a gh login or GitHub token on this\n"
            "machine it can also be filed PUBLICLY on the Chudware issue tracker, but only with\n"
            "the user's consent (agent.bug_reports_github: unset = ask once, true = always,\n"
            "false = never; Settings > AI > Tools > Bug reports). In the in-app chat the tool\n"
            "asks the user itself (Always / Not now / Never). Elsewhere it returns\n"
            "github.reason='needs_consent' (with github.account, the GitHub login): only the user\n"
            "can allow it, by choosing Always in that setting. Tell them once; after they turn it\n"
            "on, call again with the SAME title to file the saved report.\n"
            "github.url is the issue (a matching open issue gets a comment, action='commented').\n"
            "Never ask the user about filing before calling it (ask_user refuses such a\n"
            "question): the tool settles it, and where filing is unavailable (web demo, no\n"
            "GitHub login, offline) or already decided the report simply stays local. Call it\n"
            "after your other work, so any consent question comes at the end of the turn.\n"
            "Tell the user the link. github.ok:false with reason not_now, declined, disabled,\n"
            "no_credentials, local_only, web_demo or rate_limited (5 per session) means the\n"
            "report stayed local; that is fine, carry on.\n"
            "Same title twice in a session returns duplicate:true without filing again.\n"
            "After reporting, work around the problem; do not wait for a fix."
        )
    if topic in ("interaction", "elicitation", "ask_user", "clarify", "questions"):
        return (
            "INTERACTION / ELICITATION — the single ask_user seam (contracts/interaction.md)\n\n"
            "Tool: ask_user(questions, scope?, blocking?)\n\n"
            "  Pass questions as a native array of objects. JSON-encoded arrays/objects\n"
            "  are also decoded; an ordinary string becomes one free-text question. Never\n"
            "  call it with an empty list or placeholder text: that is an error, not a form.\n"
            "  Never call it without at least one concrete question; if there is nothing\n"
            "  to ask, proceed.\n"
            "  blocking=false records the questions, returns their suggested defaults at\n"
            "  once and shows no form; mention the open questions in your final message.\n\n"
            "  DO NOT ask by default. Prefer a typed suggested default + required:false, or\n"
            "  skip the tool and record an assumption. Ask only when the answer changes the\n"
            "  build (fit-critical dim, process branch, design option, which feature to edit).\n\n"
            "  ask_user([\n"
            "    # Design decision — single-select choice (recommended option in suggested):\n"
            "    {'id': 'material', 'kind': 'choice', 'prompt': 'What material?',\n"
            "     'options': [{'value':'aluminum','label':'6061-T6'},\n"
            "                 {'value':'steel','label':'1018 steel'}],\n"
            "     'suggested': 'aluminum', 'required': false,\n"
            "     'why': 'Drives stock + feeds.'},\n"
            "    # Multi-select design options (pick any that apply):\n"
            "    {'id': 'keep_feats', 'kind': 'choice', 'multi': true,\n"
            "     'prompt': 'Which features should stay?',\n"
            "     'options': [{'value':'rib'},{'value':'fillet'},{'value':'boss'}],\n"
            "     'suggested': ['rib','fillet']},\n"
            "    # Geometry pick — user clicks the model (do NOT invent sids):\n"
            "    {'id': 'edit_face', 'kind': 'geometry_select',\n"
            "     'prompt': 'Which face should get the pocket?',\n"
            "     'targets': ['face'], 'suggested': null, 'required': true},\n"
            "    # Dimension / text / approval also supported.\n"
            "  ])\n\n"
            "  kinds: choice (multi?:bool), dimension, text (multiline?:bool),\n"
            "         file_request, approval, geometry_select (targets, multi?).\n"
            "  Returns {id: {value, canonical?, source, at}}. Answers persist + replay:\n"
            "  same scope+id returns the stored answer without re-prompting.\n\n"
            "BIAS: batch unknowns into ONE ask_user call (≤4). Use suggested everywhere.\n"
            "  Design decisions → choice options. Can't see the model → geometry_select.\n"
            "  Scope='run' (default) per run; scope='doc' persists in the .step+."
        )
    if topic in ("sourcing", "bom", "bom_rollup", "bom_price", "vendor", "purchase",
                 "part_source", "vendors_health", "cam_tool_import", "procure",
                 "scrape", "scrape_enqueue", "import_artifact"):
        return (
            "SOURCING — need → candidates → geometry → BOM → quote (Parts Library V2)\n\n"
            "Use cad_guide('parts') for the reference acquisition order.\n"
            "PART SOURCE DETAILS:\n"
            "  parts_taxonomy(node_id?) shows categories and effective facet keys.\n"
            "  part_source(need, constraints?, limit?) ranks a plain-language need:\n"
            "    part_source('4130 chromoly tube OD 25.4 wall 1.25')\n"
            "  It extracts facets and returns {part_id, title, vendor, price,\n"
            "  specs, score, rationale, artifact_plan}; see contracts/sourcing.md.\n"
            "  Narrow via part_search(query, category_id, facets, price_max,\n"
            "  vendors, in_stock), inspect facet_summary, then part_get(part_id).\n"
            "  A row with kind 'series' or 'category' and an address is not one part:\n"
            "  part_search(query=<address>) lists the part numbers in it.\n"
            "  A vendor named in the query ('LRS-50 mean well') is asked first.\n"
            "  The part_search preview sheet labels match JSON row indices; use\n"
            "  the previews to select candidates, then confirm identity and\n"
            "  dimensions with part_get before acquiring.\n"
            "  Follow artifact_plan.how for real geometry: part_place for local\n"
            "  geometry_ref; scrape_import via scrape_enqueue(site, query),\n"
            "  scrape_queue_status(), import_artifact(artifact_path) for vendor\n"
            "  catalogs; make_standard_part for standard families; find_model via\n"
            "  match_model(part_id) for a branded product. Only confidence 'exact'/\n"
            "  attach:true can auto-place; confirm strong/weak matches with the human.\n"
            "  A specific CAD URL goes to fetch_cad_model(url), such as the\n"
            "  artifact_plan.url of a match_model candidate; match_model's\n"
            "  reverse_engineer fallback requires human confirmation before starting\n"
            "  reverse_engineer_product(part_id|url).\n"
            "  If a queue error includes ask_user, present the choice via ask_user.\n"
            "  Retry scrape_enqueue(job_id=..., member=..., format=...) with the\n"
            "  chosen value; format is optional. Alternatively pass the original hit\n"
            "  as preset with site, query and member/format; source-specific choices\n"
            "  such as file_id or download_url can be included in preset. Do not mix\n"
            "  job_id with site, query or preset. For fetch_cad_model ambiguity use\n"
            "  format/member or selection_field/selection, retaining prior selectors.\n"
            "CUTTING TOOLS: an end mill / drill from the library goes\n"
            "       into the CAM job via cam_tool_import(part_id, number=0) — it maps\n"
            "       the vendor record (tool_diameter_mm→diameter, flutes, coating) into\n"
            "       the tool library with provenance and suggests conservative\n"
            "       stepover/stepdown.  Feeds/speeds ALWAYS come from the CuttingDB\n"
            "       (feeds_speeds / cam_check_feeds_envelope), never the vendor row.\n"
            "BOM + COST: bom_rollup(doc_path) rolls the tree into a flat BOM.\n"
            "       Catalog-backed assembly components are bought and retain their saved\n"
            "       catalog part_id as part_ref; supplier, MPN and price remain unknown\n"
            "       unless separately available. bom_price resolves live prices via approved\n"
            "       providers (Nexar, DigiKey, Mouser); request_quote(doc_path, vendor, qty)\n"
            "       prepares a user upload. No price is received until the supplier quotes.\n"
            "       part_search(quantity=25, vendors='pololu', query='2993') selects a catalog tier.\n"
            "       Check currency, price_breaks, stock and ext_price before comparing.\n"
            "       price is per piece: a pack offer adds price_basis='pack', pack_qty,\n"
            "       pack_price and packs (ext_price buys whole packs). price_basis='unknown'\n"
            "       keeps listed_price only: never quote it as a unit price. price_stale=true\n"
            "       (price_age_s over an hour) means confirm on the product page.\n"
            "       cam_cost_estimate for made-part cost seeds.\n\n"
            "VENDOR LOGIN ETIQUETTE:\n"
            "  vendors_health(sites?) runs a canary search per adapter and reports\n"
            "  {site, ok, latency_ms, logged_in, hit_count, error, needs_human_login}.\n"
            "  needs_human_login=true means a HUMAN must run vendor_login(site) — a\n"
            "  headed browser window only a person can complete.  Record a question\n"
            "  for the human and continue with the healthy sites; NEVER fabricate\n"
            "  results for a logged-out site, and never retry a login-required site\n"
            "  in a loop.  vendor_status() lists adapter login state cheaply.\n\n"
            "BIAS: prefer the catalog/standard family before custom geometry.\n"
            "  Never invent prices or specs: every number in a recommendation\n"
            "  comes from a tool result."
        )
    if topic in ("cost", "cost_estimate", "cam_cost", "quote", "request_quote", "pricing"):
        return (
            "COST-OUT — made-part cost model and supplier website handoff\n\n"
            "Tools: cam_cost_estimate(doc_path, material?, quantity?, cam_doc_id?) / request_quote(doc_path, vendor, qty?)\n\n"
            "  cam_cost_estimate(doc_path)   Material + machining cost seed from the CAM job.\n"
            "    Save the part, then program it with cam_new_job so the job is bound to it.\n"
            "    Returns cost.unit_cost and machining (the job priced, its cycle_time_s). No job,\n"
            "    several jobs or a setup without machining time gives no price: read cost.reason.\n"
            "    Pass cam_doc_id to choose between several jobs.\n"
            "  request_quote(doc_path, vendor, quantity)\n"
            "    Choose xometry or fictiv for STEP, sendcutsend or oshcut for STEP or DXF in mm,\n"
            "    oshpark, pcbway or jlcpcb for Gerber ZIP. xometry or protolabs for CNC or metal printing. Native .step+ exports to STEP. Use open_browser=True\n"
            "    only when requested. upload_handoff_required is pending, with no price.\n"
            "    The user signs in and uploads. Compare only supplied quotes for identical\n"
            "    revision, quantities, finish and material. Check freight, expiry and lead time.\n"
            "  Never invent prices — use these tools; the provenance rule applies here too."
        )
    if topic in ("spec", "spec_sheet", "spec_sheet_match", "match_part_number",
                 "datasheet", "mpn", "part_number"):
        return (
            "SPEC-SHEET MATCHING — deterministic part-number → standard-part model\n\n"
            "Tools: match_part_number(mpn) / spec_sheet_match(text_or_url, mpn, template) / list_spec_templates()\n\n"
            "  match_part_number(mpn)              Resolve an MPN to a PartRecord (BOLTS/KiCad).\n"
            "                                      Returns part_id usable in part_place.\n"
            "  spec_sheet_match(text_or_url, mpn, template)\n"
            "                                      Extract structured parameters from a datasheet\n"
            "                                      PDF/URL using a named template.\n"
            "  list_spec_templates()               Show available extraction templates.\n\n"
            "WORKFLOW: paste/URL a datasheet → spec_sheet_match → part_place with extracted params.\n"
            "BIAS: use match_part_number before custom geometry — if the MPN resolves, you get\n"
            "  an editable, pre-sourced part in one call."
        )
    if topic in ("civil", "civil_engineering", "site", "site_design", "terrain", "grading",
                 "earthwork", "alignment", "water_distribution", "fire_flow", "sewer",
                 "stormwater", "storm", "drainage", "hydrology", "detention", "culvert",
                 "buried_pipe", "thrust_block", "landxml", "gis", "infrastructure"):
        from services.mcp.civil_guide import GUIDE_TEXT  # noqa: PLC0415
        return GUIDE_TEXT
    if topic in ("piping", "pipe", "pipe_network", "fluid", "pressure_drop",
                 "piping_solve", "piping_report", "piping_route", "piping_spec_check",
                 "piping_bom", "piping_load", "run_pipe_flow", "pipe_routing", "b31.3"):
        return (
            "PIPING — route, solve, code-check, bill and verify pipe systems\n\n"
            "Tools: piping_route / piping_solve / piping_report / piping_spec_check /\n"
            "       piping_bom / piping_load / run_pipe_flow / piping_operating_point /\n"
            "       piping_pump_drive / piping_fluid / piping_internal_volume /\n"
            "       piping_cfd_handoff / piping_verify_cfd\n\n"
            "UNITS: lengths mm (run paths, clearances), pressures kPa GAUGE, temperatures\n"
            "  degC (piping_fluid alone takes T in KELVIN and P in Pa), flows m3/h in\n"
            "  boundary demands, m3/s in run_pipe_flow, velocities m/s.\n\n"
            "THE NETWORK: an aicad.piping/1 JSON doc (contracts/piping_schema.md):\n"
            "  runs[] = {id:'r1', path:[[x,y,z],...] (>=2 pts, mm), nps, schedule, material,\n"
            "            end_type}; fittings[] = {id:'ft1', type:'elbow'|'tee'|'reducer'|\n"
            "            'flange', origin:[x,y,z], nps, params}. piping_route writes runs and\n"
            "  their elbows for you; every tool below takes that doc inline OR the name of\n"
            "  a network already in the session (omitted = the last one).\n\n"
            "WORKFLOW:\n"
            "  0. piping_load(doc_id, network=None)  Resume: restore a network persisted in a\n"
            "                                        doc (after save/reopen) into the session.\n"
            "                                        Several networks in one doc -> it refuses\n"
            "                                        and lists their names; pass network=.\n"
            "  1. piping_route(start={'point':[x,y,z],'dir':[dx,dy,dz]},\n"
            "                  end={'point':[x,y,z],'dir':[...]}, nps, schedule='40',\n"
            "                  material=None, obstacles=[{'min':[..],'max':[..]}],\n"
            "                  clearance_mm=50, grid_mm=None, bend_penalty=None, piping=None,\n"
            "                  name=None, doc_id=None, ignore_bodies=None, network=None,\n"
            "                  fresh=False)\n"
            "     Orthogonal obstacle-avoiding A* (bends penalised). doc_id makes every solid\n"
            "     body of that doc an obstacle — list the equipment you connect TO in\n"
            "     ignore_bodies — and persists the network there. `dir` (optional, snapped to\n"
            "     the nearest axis) is the direction of TRAVEL: start.dir = the way the pipe\n"
            "     leaves start (= that nozzle's outward normal); end.dir = the way it arrives\n"
            "     at end (= MINUS the end nozzle's outward normal). A bare [x,y,z] works too.\n"
            "     The run is APPENDED to piping= / the session network / the doc's saved\n"
            "     network (fresh=True starts a new one); name= names the run.\n"
            "     Returns piping (new run + 90-deg LR elbow at every bend), run_id, path,\n"
            "     length_mm, bends, min_clearance_mm. Refusals: no_route (blocked: widen\n"
            "     the corridor, lower clearance_mm, change grid_mm), start_inside_obstacle /\n"
            "     end_inside_obstacle (move the point to the nozzle face or ignore that body).\n"
            "  2. piping_fluid(name, T=<K>, P=<Pa>)  Resolve fluid properties (sourced values).\n"
            "  3. piping_solve(doc=None, boundary=None, fluid=None, pumps=None,\n"
            "       network_type='liquid', source_handoff=None, doc_id=None, network=None)\n"
            "     1-D steady solve: flows + pressure map. boundary entries name a node AND\n"
            "     carry one condition, e.g.\n"
            "       {'run':'r1','end':'start','pressure':400}   (kPa gauge — fixes it)\n"
            "       {'run':'r1','end':'end','demand':20}        (m3/h, + leaves)\n"
            "     Node ids ('n0','n1') are DERIVED by snapping run endpoints, so they only\n"
            "     exist AFTER a solve (result.node_menu lists them). Address the first\n"
            "     boundary by {'run','end'}; a failed reference returns\n"
            "     addressable_endpoints. At least one node must fix pressure or head.\n"
            "     Optional on a run: roughness_mm (aged pipe), bore_mm. A check valve needs\n"
            "     params.flow_direction 'a_to_b'|'b_to_a' (along its run) to stop reverse\n"
            "     flow. Tee losses follow the solved flow split. READ warnings: below vapour\n"
            "     pressure (boiling), pump past its curve or run backwards, Re 2100-4000,\n"
            "     gas treated as liquid, choked gas. Surge (water hammer) is not computed;\n"
            "     add entrance K 0.5 / exit K 1 as fittings where they matter.\n"
            "  4. piping_report()                     Per-segment K-factor + dP table (no args\n"
            "                                         = report on the last solve).\n"
            "  5. piping_spec_check(design_pressure_kpa, piping=None, design_temp_c=40,\n"
            "                       corrosion_allowance_mm=1.5, mill_tolerance_frac=0.125,\n"
            "                       joint_factor=None, fluid_density_kgm3=1000,\n"
            "                       insulation_kgm=0, doc_id=None, network=None)\n"
            "     ASME B31.3 eq. 3a wall t = PD/(2(SEW+PY)), Y=0.4, allowable stress vs\n"
            "     temperature (A106-B, A53-B, A312-TP304/316), B16.5 flange P-T rating and\n"
            "     support span (2.5 mm sag / bending limit, pipe+fluid+insulation weight).\n"
            "     joint_factor omitted = welded value for grades sold welded (A53/A333 0.85,\n"
            "     A312 0.80); 1 only for seamless. Quote not_checked with the verdict.\n"
            "     Per run: t_required_mm vs t_nominal_mm, mawp_kpa, utilization,\n"
            "     support_span_m, pass. all_pass:false -> raise the schedule, change\n"
            "     material or flange class and re-check; never ship a failing line.\n"
            "  6. piping_bom(piping, max_spool_length_mm=12000, doc_id=None, network=None)\n"
            "     Line list, pipe/elbow/tee/reducer/flange quantities with masses, shop\n"
            "     spools broken at flanges and at max spool length, shop/field weld counts.\n"
            "  7. run_pipe_flow(...)                  3-D internal-flow check of a CRITICAL\n"
            "     fitting or manifold (flow solved inside the bore). Geometry: either\n"
            "     piping=<doc or network> + run_id (bore and inlet/outlet planes derived from\n"
            "     the run ends) or stl_path / doc_id(+body) of a fluid-volume solid with\n"
            "     inlet={'point','normal'} / outlet={...} (normals point INTO the domain).\n"
            "     fluid='water' (or density_kgm3 + viscosity_pas), mean_velocity_ms or\n"
            "     flow_m3s; resolution cells_across=20 (voxels across the hydraulic\n"
            "     diameter; raise it to refine) or an explicit voxel_mm; max_steps;\n"
            "     background=True -> poll get_job(job_id).\n"
            "     Returns dp_pa, reynolds, regime, converged, pressure_profile and\n"
            "     darcy_estimate_pa; a loss that has not settled is refused (not_converged),\n"
            "     with no dp_pa. Read `caveats` (an\n"
            "     unresolvable physical Re is stated, never hidden). doc_id+name persist a\n"
            "     pipe_flow study.\n"
            "  8. piping_operating_point(pump_curve=<CSV text/path>,\n"
            "                           system={'static_head_m':h0,'k':k}, bep=None)\n"
            "                                        Pump duty point + NPSH margin.\n"
            "     Above ~10 cSt pass bep={'flow_m3h','head_m','speed_rpm'} (water best point)\n"
            "     to derate the curve by ANSI/HI 9.6.7; piping_solve pumps take bep too.\n"
            "     suction.atm_kpa defaults to sea level. In piping_solve one run holds one\n"
            "     pump: series = consecutive runs, parallel = parallel runs.\n"
            "  9. piping_pump_drive(network=<name>, run_id=None, speed_rpm=1500,\n"
            "                       standard='IEC'|'NEMA', doc_id=...)\n"
            "     Electric motor for the pump from the last solve's pump run (flow_m3h +\n"
            "     pump_head_m, solve fluid density) via pump_drive_size; flow_m3h + head_m\n"
            "     override it with a piping_operating_point duty point. Saved as\n"
            "     results.pump_drive.<run_id> in the piping_network study.\n\n"
            "1-D vs 3-D: piping_solve is the sizing truth for straight runs and catalogue\n"
            "  fittings (fast, deterministic). Use run_pipe_flow only where the K-factor\n"
            "  model is doubtful — close-coupled fittings, manifolds, tees with strong\n"
            "  branch flow, custom transitions — and compare its total_loss_pa with the 1-D\n"
            "  link dP. Read accuracy {rating, dp_error_pct} first: straight ducts are\n"
            "  'verified' on the built-in solver (laminar, and turbulent from Re 50000); a laminar\n"
            "  sudden 1:2.6 expansion (Re 4 to 60) is 'approximate', a laminar bend 'unchecked';\n"
            "  turbulent bends and area changes go to OpenFOAM (solver='auto'), 'approximate' at\n"
            "  Re 1e5 for smooth 90 degree bends of radius 1.5 D, sudden 1:2 expansions and 2:1\n"
            "  contractions; any other shape or Re is 'unchecked'. Without it, and for\n"
            "  turbulent orifices, valves and tees, the call is refused (openfoam_required): use\n"
            "  piping_solve or piping_fitting_k. Re 2300-4000 is 'transitional'. piping_cfd_handoff(doc, boundary, run_id) +\n"
            "  piping_verify_cfd(solve_result, cfd_result) run the same solve on one run with a\n"
            "  1-D vs 3-D verdict (never feed it run_cfd_flow, a wind tunnel);\n"
            "  piping_internal_volume(doc) gives the bore STEP + volume_mm3.\n"
            "  Why bends stay 'approximate': the two measurements they are checked against do\n"
            "  not agree. K of a smooth 90 degree bend of radius 1.5 D, bend friction included:\n"
            "    Re 1e5: Ito 0.227, Coffield 0.323 (42% higher); Re 1e6: Coffield 20% higher.\n"
            "    Ito (1960, as printed in Crawford et al. 2007): water, polished brass bends of\n"
            "    radius 1.0 to 7.3 D in copper pipe.\n"
            "    Coffield et al. (1995, OSTI 78568): acrylic elbows of radius 1.2 and 1.5 D in\n"
            "    3 inch copper pipe, Re 1e5 to 2.5e6; bend friction, left out of their K, is added.\n"
            "  Mesh: K 0.240, 0.253 and 0.256 on 14, 20 and 28 cells across (the app runs 14 and\n"
            "  20). The finest run did not settle: 0.256 is an average. The first cell keeps the\n"
            "  same y+ (60) on all three, so finer meshes do not test the wall functions; friction\n"
            "  in the straight pipe before the bend does: 2.4% below Colebrook.\n"
            "  accuracy.fitting_loss_error_pct covers both. leg_friction_error_pct is the doubt\n"
            "  about the friction of the 60 D of pipe added after the fitting and taken off again\n"
            "  (measured in a smooth straight pipe at Re 1e5 only); a fitting whose own loss is\n"
            "  under ten times that doubt is 'unchecked' (loss_too_small_to_resolve).\n"
            "  Rough straight pipe, OpenFOAM, Re 1e5, sand grain 0.001 D: friction 6.5% below\n"
            "  Colebrook on 14 and on 20 cells across. The missing pressure drop grows with length,\n"
            "  so for a long rough run take the friction of piping_solve, not the 3-D solve. The\n"
            "  built-in solver reads 14% low at a sand grain of 0.01 D.\n"
            "  Laminar bends: dp_pa counts the last bend's whole loss, most of which arises in the\n"
            "  pipe after it (over 10 D at Re 100, 36 D at Re 472, 70 D at Re 1000);\n"
            "  dp_run_ends_pa is the drop between the run's own ends. The 1-D elbow loss there is\n"
            "  Hooper's correlation, about 1.4 times higher than two solvers: one 90 degree bend of\n"
            "  radius 1.45 D at Re 472, K 1.99 against 1.36 and 1.43 (built-in, 12 and 20\n"
            "  cells) and 1.43 (OpenFOAM, 20 cells). That is\n"
            "  the safe side for a pressure drop; bends close together lose less than the sum.\n"
            "  A laminar bend in a bore that is not round can read about 10 % too low (warning\n"
            "  may_read_low), the unsafe side: allow for it.\n"
            "  'unchecked' (warning\n"
            "  outside_checked_range) = no measurement at that shape or Re, so no error figure:\n"
            "  do not size from it; use piping_fitting_k.\n\n"
            "FITTINGS + MINOR LOSSES: piping_edit draws runs (tees/elbows appear at\n"
            "  junctions/bends) and adds inline valve/orifice/custom/reducer/flange fittings.\n"
            "  A fixed loss is params.k_model={'kind':'constant','K':k} (also two_k,\n"
            "  three_k, cv, table). A tee's loss is per path: update_fitting(id=<tee>,\n"
            "  params={'k_model_run':{'kind':'constant','K':kr},\n"
            "          'k_model_branch':{'kind':'constant','K':kb}}) -- straight-through K on\n"
            "  each run_ids leg carrying flow away, branch K on branch_run, each on that\n"
            "  pipe's velocity; it replaces the flow-split loss. Never add a\n"
            "  custom fitting as a stand-in for a tee or bend loss: every fitting is a\n"
            "  piping_bom item. Unknown params keys refuse unknown_param and list the accepted\n"
            "  keys. piping_fitting_k previews K (tees return paths.run / paths.branch).\n\n"
            "GEOMETRY: piping_route paths are centrelines. To model a line as CAD, feed its\n"
            "  path to sketch3d_path_from_points(name, points) then sketch3d_pipe(id,\n"
            "  diameter_mm=<OD>) (cad_guide('sketch3d')).\n\n"
            "PERSISTENCE: pass doc_id (+ network, default 'piping') on route / solve /\n"
            "  spec_check / bom and the network plus its solve, spec_check and bom results\n"
            "  land in that doc's `piping_network` study; save_part() writes it into the\n"
            "  .step+ and piping_load restores it. Cite study results, not chat memory.\n\n"
            "EXTERNALLY-SUPPLIED NETWORKS: piping_solve(source_handoff=<aicad.simhandoff/1\n"
            "  handoff envelope>) consumes a network generated by another domain — e.g.\n"
            "  hydraulic_piping_handoff hands its hose runs over as an inline piping doc with\n"
            "  boundary + fluid in the envelope meta; runs may carry an explicit bore_mm to\n"
            "  bypass the NPS schedule catalog (hydraulic hose IDs aren't catalog pipes).\n\n"
            "Vessels, ducts and pipe-rack/skid frames: cad_guide('industrial'). Decision\n"
            "  procedure: cad_skill('piping-design')."
        )
    if topic in ("industrial", "industrial_design", "plant", "vessel", "pressure_vessel",
                 "tank", "vessel_size", "duct", "ducting", "hvac", "duct_size", "skid",
                 "pipe_rack"):
        return (
            "INDUSTRIAL — pressure vessels, duct systems, skids and pipe racks\n\n"
            "Tools: vessel_size / duct_size / piping_route ... (cad_guide('piping')) /\n"
            "       struct_analyze / struct_check / struct_estimate / add_features\n"
            "       (weld_member frames) / run_pipe_flow / run_fea_static + fea_linearize\n\n"
            "UNITS: mm for geometry, kPa GAUGE for pressure, degC, m3/s for air/fluid flow,\n"
            "  m for duct segment lengths, Pa for duct pressure drops.\n\n"
            "PRESSURE VESSELS — vessel_size(inner_diameter_mm, design_pressure_kpa,\n"
            "  tan_tan_length_mm=None | volume_m3=None, design_temp_c=40, material='SA-516-70'\n"
            "  (also SA-240-304, SA-240-316, SA-285-C), corrosion_allowance_mm=3,\n"
            "  joint_efficiency=0.85, head_type='ellipsoidal_2_1'|'hemispherical'|\n"
            "  'torispherical', fluid_density_kgm3=1000, fill_fraction=0.8,\n"
            "  orientation='vertical'|'horizontal', external_pressure_kpa=0,\n"
            "  external_code='VIII-1', factor_b_chart=None,\n"
            "  stiffener_spacing_mm=None, yield_mpa=None, elastic_modulus_mpa=None,\n"
            "  nozzles=None, doc_id=None, name=None)\n"
            "  ASME VIII-1: shell UG-27(c)(1) t = PR/(SE-0.6P), heads UG-32; nominal\n"
            "  thickness rounded up to standard plate. Returns shell/heads t_required_mm,\n"
            "  t_nominal_mm, mawp_kpa, head depth_mm, hydrotest_kpa (UG-99(b)), volume_m3,\n"
            "  tan_tan_length_mm and empty/operating/full-of-water masses.\n"
            "  VACUUM / EXTERNAL PRESSURE: external_pressure_kpa (full vacuum 101.3) upsizes\n"
            "  shell and heads by VIII-1 UG-28 / UG-33 (external_code='VIII-1', default) or\n"
            "  the VIII-2 4.4 buckling rules ('VIII-2'). UG-28 factor A is computed; factor\n"
            "  B is the chart's straight line B = A*E/2 while A*E <= 0.55*Sy. Past that it\n"
            "  refuses (external_pressure_needs_factor_b_chart) until you pass\n"
            "  factor_b_chart=[[A, B_mpa], ...] read from the II-D Subpart 3 chart for the\n"
            "  material and temperature; never invent chart points.\n"
            "  The shell spans stiffener_spacing_mm between rings (default tan-tan + 1/3 of\n"
            "  each head depth). Room-temperature yield/modulus are built in to 40 degC;\n"
            "  hotter, pass yield_mpa (II-D Y-1) and elastic_modulus_mpa (TM-1). Read\n"
            "  external.shell/heads allowable_kpa and mawp_external_kpa.\n"
            "  NOZZLES: nozzles=[{outside_diameter_mm, wall_mm, location='shell'|'head',\n"
            "  pad_outside_diameter_mm, pad_thickness_mm, nozzle_weld_leg_mm,\n"
            "  pad_weld_leg_mm, mill_undertolerance (0.125 for pipe), material, name}]\n"
            "  -> UG-37 area replacement (A vs A1+A2+A41+A42+A5) and the UG-45 neck check\n"
            "  per nozzle, and with external pressure the UG-37(d)(1) half-area check\n"
            "  (nozzles[].external); a bare nozzle that falls short gets suggested_pad. Large\n"
            "  openings (UG-36(b)(1)) are flagged for Appendix 1-7, not evaluated.\n"
            "  Then MODEL it: revolve the shell+head profile at the returned thicknesses\n"
            "  (cad_guide('overview')), add nozzles, and route piping to the nozzle faces\n"
            "  with piping_route(doc_id=..., ignore_bodies=[<vessel body>]).\n"
            "  VERIFY BY FEA (design by analysis, VIII-2 Part 5): model a symmetric slice\n"
            "  (quarter/eighth) so the wall meshes with several elements through it, hold\n"
            "  the cut planes with symmetry fixtures {faces:[q], dofs:[axis]} (0=x, 1=y,\n"
            "  2=z; the plane's normal axis), put the design pressure on the inside faces\n"
            "  (pressure in MPa, + = internal), e.g. loads=[{faces:[{of:'face',\n"
            "  surf:'cylinder',pick:'inner'},{of:'face',surf:'sphere',pick:'inner'}],\n"
            "  pressure:1.5}] (query_geometry first; check reactions.applied_force_n is\n"
            "  P x projected area), and pass vtu_path. Then\n"
            "  fea_linearize(start_mm, end_mm, allowable_mpa=S, category=...) along a line\n"
            "  straight through the wall: general_primary away from discontinuities\n"
            "  (Pm <= S), local_primary at nozzle/head junctions (PL <= 1.5S), and\n"
            "  primary_plus_secondary for the 0-to-P range (<= SPS). Take S from\n"
            "  vessel_size material.allowable_mpa.\n\n"
            "DUCTS — duct_size(segments=[{id, parent=None, airflow_m3s, length_m,\n"
            "  k_fittings=0, shape='round'|'rect', aspect_ratio=2}, ...],\n"
            "  method='equal_friction', friction_pa_per_m=1.0, max_velocity_ms=10,\n"
            "  air_temp_c=20, roughness_mm=0.09, altitude_m=None, pressure_kpa=None,\n"
            "  doc_id=None, name=None)\n"
            "  Sea-level air unless altitude_m or pressure_kpa (absolute) is given: ask for\n"
            "  the site's altitude above about 300 m.\n"
            "  Segments form a tree through `parent` (the fan end has none). Standard round\n"
            "  sizes, Huebscher equivalent diameter for rectangular ducts, Colebrook/\n"
            "  Clamond friction. Returns per-segment size, velocity, Reynolds, friction and\n"
            "  fitting dP, the critical_path and fan_static_pa (size the fan from it).\n\n"
            "SKIDS, PIPE RACKS, SUPPORTS — structural frames:\n"
            "  geometry: sketch member centrelines, then add_features with a weld_member op\n"
            "  (real stock profile, miter/butt/cope; cad_skill('weldment-frame')).\n"
            "  analysis: build an aicad.structure/1 doc (part_place(domain='section') for\n"
            "  AISC sections) carrying the pipe/vessel operating loads and self weight, then\n"
            "  struct_check(doc_path) for member verdicts (what it covers: see\n"
            "  cad_guide('structural')) and struct_analyze for raw\n"
            "  member forces; struct_estimate for a rate-table budget. Pipe support spacing\n"
            "  comes from piping_spec_check support_span_m — place supports at or inside it.\n\n"
            "PERSISTENCE: doc_id + name on vessel_size / duct_size persist a `vessel` /\n"
            "  `duct_system` study in that doc (saved into the .step+ by save_part).\n"
            "  Decision procedure: cad_skill('piping-design')."
        )
    if topic in ("hydraulic", "hydraulics", "iso1219", "hydraulic_circuit",
                 "hydraulic_new", "hydraulic_cylinder", "pump", "fluid_power", "hpu", "power_unit",
                 "hydraulic_simulate", "hydraulic_motor", "pump_drive"):
        return (
            "HYDRAULIC — ISO 1219 fluid power: circuit, sizing, electric drive, transient\n"
            "simulation, rigid lines, BOM\n\n"
            "Units: bar (gauge), L/min, mm, N, N·m, rpm, kW, s. Decision procedure:\n"
            "  cad_skill('hydraulic-design').\n\n"
            "WORKFLOW (signatures match the live tools):\n"
            "  0. hydraulic_load(doc_id, name=None)   After a reopen: restore the saved\n"
            "     circuit (+ sizing / bom / simulate + valve schedule) as the ACTIVE circuit.\n"
            "     Never rebuild a saved circuit from chat memory.\n"
            "  1. hydraulic_new(name, doc_id=None)    Create the circuit; it becomes the\n"
            "     ACTIVE circuit, so later calls may omit `doc`. Pass the CAD doc_id on this\n"
            "     and EVERY later call: the circuit and each analysis merge into that doc's\n"
            "     `hydraulic_circuit` study (saved into the .step+ by save_part).\n"
            "  2. hydraulic_add_component(type, name='', x=0, y=0, params={}, sourcing={},\n"
            "                             doc=None, doc_id=None)\n"
            "     `type` is a frozen ISO 1219 member: pump, cylinder_linear, cylinder_rotary,\n"
            "     valve_directional, valve_check, valve_relief, valve_flow_control,\n"
            "     accumulator, reservoir, motor_hydraulic, filter, heat_exchanger.\n"
            "     Common spellings map on (cylinder->cylinder_linear, motor->motor_hydraulic,\n"
            "     check_valve->valve_check, tank->reservoir), but a bare 'valve' is REFUSED —\n"
            "     four valve types exist. Returns component_id ('c1', 'c2', ...).\n"
            "     Params the simulator needs (defaults in parens):\n"
            "       pump displacement_cc_rev + speed_rpm (or flow_lpm), vol_efficiency (0.95),\n"
            "         compensator_bar for a pressure-compensated pump, max_pressure_bar rating\n"
            "       cylinder_linear bore_mm, stroke_mm, rod_mm (0), actuator_type\n"
            "       motor_hydraulic displacement_cc_rev, vol/mech_efficiency (0.95/0.9)\n"
            "       valve_relief set_pressure_bar (override_bar 10 % of set), rated_flow_lpm,\n"
            "         response_ms (0 = instant: the run then misses the relief's overshoot)\n"
            "       valve_directional center_condition closed|tandem|open|float, capacity\n"
            "         Kv | Cv | orifice_area_mm2 | rated_flow_lpm + rated_dp_bar\n"
            "       valve_flow_control set_flow_lpm | Kv | Cv; valve_check cracking_pressure_bar\n"
            "       accumulator volume_l + pre_charge_bar; reservoir pressure_bar (0)\n"
            "  3. hydraulic_add_hose(net_name, connections, doc=None, doc_id=None)\n"
            "     connections is a LIST of ports, not from/to:\n"
            "       [{'component_id':'c1','port':'P'}, {'component_id':'c2','port':'P'}]\n"
            "     Port names (case-insensitive): pump P/T/L; cylinder_linear A (cap)/B (rod);\n"
            "     motor_hydraulic A/B/L; valve_directional P/T/A/B; valve_relief P/T;\n"
            "     check/flow-control/filter/heat_exchanger IN/OUT; reservoir/accumulator any.\n"
            "     Rated hoses carry max_pressure_bar (+ id_mm/length_mm for the piping leg).\n"
            "  4. SIZE (no circuit needed; component_id + doc_id file the result under\n"
            "     results.sizing.<kind>.<component_id>):\n"
            "     hydraulic_size_cylinder(bore_mm, pressure_bar, stroke_mm, rod_mm=0,\n"
            "                             velocity_mm_s=50, efficiency=0.95, buckling_length_mm)\n"
            "       FORWARD sizing (bore -> force): extend/retract_force_kn, flow_extend_lpm,\n"
            "       cycle_time_s, cap_return_flow_lpm (return line on retract), rod buckling\n"
            "       safety factor. For a required force pick d from F = pi/4 d^2 P, confirm.\n"
            "     hydraulic_size_motor(torque_nm, speed_rpm, pressure_bar, mech_efficiency=0.9,\n"
            "                          vol_efficiency=0.95, type=gear|vane|piston|orbital)\n"
            "       pressure_bar is the DIFFERENTIAL across the motor. Returns exact\n"
            "       displacement_cc_rev + standard_displacement_cc_rev (catalog step), flow_lpm.\n"
            "     hydraulic_size_pump(flow_lpm, pressure_bar, efficiency=0.85, speed_rpm=1500,\n"
            "                         vol_efficiency=0.95)\n"
            "       Sum the actuator flows that run together -> displacement, shaft kW, torque.\n"
            "  5. pump_drive_size(kind='hydraulic', flow_lpm, pressure_bar, speed_rpm=1500,\n"
            "                     standard='IEC'|'NEMA', service_factor=1.15, phases=3,\n"
            "                     voltage_v, frequency_hz (IEC 400/50, NEMA 460/60),\n"
            "                     efficiency_class='IE3')\n"
            "     The electric motor: required_motor_kw, motor_rating_kw (IEC) or\n"
            "     motor_rating_hp (NEMA), poles, sync_speed_rpm, frame, full_load_current_a.\n"
            "     kind='centrifugal' takes flow_m3h + head_m; for a SOLVED piping network use\n"
            "     piping_pump_drive (cad_guide('piping')).\n"
            "  6. hydraulic_simulate(duration_s=5, valve_schedule=[...], loads={...},\n"
            "                        fluid={density_kgm3, bulk_modulus_bar, viscosity_cst},\n"
            "                        initial={...}, output_dt_s=0.01, doc_id=None)\n"
            "     Lumped-parameter transient: hose nets are capacitive nodes, orifice valve\n"
            "     flow, relief override, cylinder/motor dynamics with end stops, real-nitrogen\n"
            "     accumulators, energy bookkeeping.\n"
            "       valve_schedule [{'t_s':0.1,'component_id':'c3','position':'a'}]\n"
            "         (a | b | center | 0..1 proportional)\n"
            "       loads {'c4':{'force_n':10000,'mass_kg':200}} / {'c6':{'torque_nm':80}}\n"
            "     Read summary: peak_pressure_bar, relief_open_time_s, cylinders.<id>\n"
            "     stroke_time_s / max_velocity_mms / end_reached, motors.<id> steady_speed_rpm,\n"
            "     pumps.<id> mean_power_kw, efficiency, heat_kj. lines.<hose> peak_velocity_m_s,\n"
            "     friction_loss_bar and surge_bound_bar: water hammer is outside the model, so\n"
            "     peak_with_surge_bar adds its upper bound. Read the warnings. Series are cut to <=400 points;\n"
            "     series_path is the full-resolution JSON. Refusals name the fix:\n"
            "     unconnected_port, unknown_port, missing_params (missing:['c4.bore_mm']),\n"
            "     unknown_component, invalid_schedule, no_pressure_source, unknown_param (a\n"
            "     misspelled key, with the nearest accepted one). Other unread params only warn;\n"
            "     notes, mpn, manufacturer and the like are free.\n"
            "  7. CHECK: peak_pressure_bar vs the relief set pressure (+ override) and every\n"
            "     rating — `ratings.exceeded` lists components/hoses whose peak node pressure\n"
            "     passes their max_pressure_bar, exceeded_with_surge those that pass only\n"
            "     without water hammer. Stroke time vs requirement; relief open\n"
            "     during a move = wasted power (heat_kj). Fix the circuit, re-simulate.\n"
            "  8. hydraulic_piping_handoff(supply_pressure_bar, flow_lpm, load_pressure_bar)\n"
            "     Rigid tube / hose runs -> the piping 1-D solver for REAL per-line pressure\n"
            "     drops (each hose keeps its bore); losses feed the pump margin\n"
            "     (margin.per_line.<run>.pump_margin_solved_bar; lines are never summed). Verify: hydraulic_verify_piping(). The\n"
            "     generated network re-solves with piping_solve(source_handoff=...).\n"
            "  9. hydraulic_bom(doc=None, doc_id=None)   BOM lines + missing_mpn summary.\n\n"
            "MOUNT LOADS: after hydraulic_simulate, hydraulic_fea_handoff(component_id='c4', axis=...)\n"
            "  takes the PEAK pressure of each cylinder side; or give bore_mm, rod_mm,\n"
            "  max_pressure_bar (cap side) and rod_pressure_bar yourself.\n"
            "  -> run_fea_static-ready fea_args per case (extend/retract at max pressure;\n"
            "  axis takes [x,y,z] or 'z'/'-x'/'up'), then hydraulic_verify_fea(handoff,\n"
            "  fea_result) — cad_guide('simulation') CROSS-SIM HANDOFF.\n\n"
            "PERSISTENCE: with doc_id each tool merges into the doc's `hydraulic_circuit`\n"
            "  study (one per circuit name). Editing the circuit drops its stored simulate /\n"
            "  bom (they described the old circuit); sizing is kept. The Hydraulics panel\n"
            "  opens the same study."
        )
    if topic in ("firmware", "fw", "embedded", "mcu", "fw_build", "fw_new_project",
                 "flash", "debug", "fw_sim_run", "fw_verify_board", "coverify",
                 "fw_power_profile", "powerprofile", "power_profile"):
        return (
            "FIRMWARE — embedded compile loop: build, sim, flash, debug\n\n"
            "Tools: fw_status / fw_new_project / fw_build / fw_sources / fw_sim_run /\n"
            "       fw_verify_board / fw_power_profile / fw_flash / fw_debug_start /\n"
            "       fw_debug_halt / fw_debug_read_mem\n\n"
            "WORKFLOW:\n"
            "  fw_status()                          FIRST CALL — provisioning doctor. Reports\n"
            "                                       each toolchain/emulator/flasher (found,\n"
            "                                       version, path, install hint) plus per-MCU-\n"
            "                                       family can_build/can_emulate/can_flash.\n"
            "                                       Never fails; use it to explain any\n"
            "                                       toolchain_not_found before retrying.\n"
            "  fw_new_project(name, mcu_family)     Scaffold a CMake firmware project.\n"
            "                                       Auto-selects toolchain; generates pinmap.h\n"
            "                                       from linked ECAD board netlist.\n"
            "                                       RP2040/RP2350: mcu_family pico | pico_w |\n"
            "                                       pico2 | pico2_w | rp2350b (generic RP2350B,\n"
            "                                       edit boards/chudware_rp2350b.h) -> a Pico\n"
            "                                       SDK 2.x project, toolchain 'pico-sdk'.\n"
            "  fw_sources(project_id, add)          Add source files to the project.\n"
            "  fw_build(project_id)                 Compile; returns ELF path + errors.\n"
            "                                       pico-sdk builds add uf2_path + artifacts\n"
            "                                       [{kind, path, bytes}] (elf/uf2/bin/hex/map).\n"
            "                                       fw_status().families.rp2.sdk says which SDK\n"
            "                                       (setup's copy, else PICO_SDK_PATH).\n"
            "  fw_sim_run(project_id, scenario)     Run ELF through Renode/QEMU with assertions:\n"
            "                                       uart:<text>, gpio:PA5=1 (real pin states),\n"
            "                                       gpio:PA5=1@>10ms (timeline). Emits a JSON\n"
            "                                       trace artifact (trace_path) of pin+UART\n"
            "                                       events; QEMU pin events need the project's\n"
            "                                       chudware_trace.h CHUDWARE_GPIO_TRACE macro.\n"
            "  HARNESS HANDOFF: harness_to_bus_links(doc_id, templates, harness_id) uses\n"
            "    complete firmware link templates with explicit endpoints and topology to\n"
            "    derive bus_links from routed wiring. Put returned bus_links into the\n"
            "    fw_sim_run scenario.bus_links; native firmware simulation is authoritative.\n"
            "  fw_verify_board(board_doc_ref, ...)  Firmware<->board co-verification\n"
            "                                       BEFORE fab: static checks (every PIN_<NET>\n"
            "                                       exists on the MCU/net, strap/reset pins\n"
            "                                       BOOT0/NRST/GPIO0 not repurposed, direction\n"
            "                                       clashes vs the schematic netlist, decoupling\n"
            "                                       per MCU supply rail) + dynamic diff of\n"
            "                                       emulated pin activity vs the netlist (pass\n"
            "                                       trace_path=<elf>.trace.json or emulate=true).\n"
            "                                       Findings use the ERC/DRC violation shape\n"
            "                                       {rule, severity, net, pins, message, fix}.\n"
            "                                       Pass sch_doc_ref for direction checks.\n"
            "  fw_power_profile(trace_path, ...)    Power/duty-cycle profile\n"
            "                                       (aicad.powerprofile/1, contract §11) from\n"
            "                                       an existing trace: CPU run/sleep residency\n"
            "                                       (CHUDWARE_CPU_TRACE markers, else assumed\n"
            "                                       active), per-pin GPIO duty, and per-rail\n"
            "                                       i_avg/i_peak from the board's\n"
            "                                       eng.supply.rails currents weighted by duty.\n"
            "                                       BOOKKEEPING not SPICE; nulls stay null.\n"
            "                                       rails[*].schedule = {duty, period_s} — feed\n"
            "                                       it straight to run_fea_thermal transient\n"
            "                                       heat-load schedules (duty-cycle heating).\n"
            "                                       fw_sim_run auto-emits <elf>.power.json\n"
            "                                       (power_profile_path) for board-linked\n"
            "                                       projects.\n"
            "  fw_flash(elf_path, chip, port)       Flash ELF to target hardware.\n"
            "  fw_debug_start/halt/read_mem(chip)   GDB-over-SWD debug session controls.\n\n"
            "SUPPORTED TARGETS (Renode platform pack — what the bundled platform\n"
            "actually models; fw_sim_run refuses honestly when an assertion needs a\n"
            "peripheral the platform lacks):\n"
            "  family    emulate  uart gpio-observe i2c  spi  timers adc  notes\n"
            "  stm32f4   renode   yes  yes          yes  yes  yes    no   USART1/2, GPIO A-E, I2C1-3, SPI1-3, TIM1-5\n"
            "  stm32f1   renode   yes  yes          yes  no   yes    no   upstream stm32f103.repl (USART1-5, GPIO A-G)\n"
            "  nrf52     renode   yes  no           yes  yes  yes    no   upstream nrf52840.repl; gpio: asserts unsupported\n"
            "  rp2040    minimal  yes  no           no   no   no     no   bare-metal PL011 UART only (no stock Renode model)\n"
            "  rp2350    NONE     -    -            -    -    -      -    build (pico-sdk ELF + UF2) + flash only\n"
            "  esp32     NONE     -    -            -    -    -      -    build (idf.py) + flash (esptool) ONLY, no emulation\n"
            "  cortex-m  renode   no   no           no   no   no     no   generic fallback (CPU+memory); QEMU semihosting path\n"
            "  (no family has an ADC peripheral model upstream — but see adc_waveform below:\n"
            "   a Python-peripheral stub feeds programmed samples on stm32f4/stm32f1)\n\n"
            "SENSOR STIMULUS SCENARIOS (aicad.fwscenario/1 — contract §9):\n"
            "  fw_sim_run's scenario param drives simulated sensors/GPIO into the emulated\n"
            "  firmware (Renode path only). Pass a fixture name or a JSON object:\n"
            "    fixtures: fixture:i2c_temp_tmp103   I2C TMP103 temp sensor @0x70, 25.5 C\n"
            "              fixture:spi_imu_stub      SPI IMU connectivity stub on spi1\n"
            "              fixture:quadrature_encoder PA0/PA1 encoder, 24 steps CW @5ms\n"
            "              fixture:adc_thermistor    NTC heat-up curve via ADC register stub\n"
            "              fixture:user_button       3x 80ms presses on PA0\n"
            "  track kinds: gpio_edges | button | quadrature | i2c_sensor | i2c_registers |\n"
            "               spi_stub | uart_rx | adc_waveform (sine/ramp/samples; stm32 only)\n"
            "  WORKED EXAMPLE — firmware reads an I2C temp sensor + button, prints readings:\n"
            "    fw_sim_run(project_id, scenario='{\n"
            "      \"schema\": \"aicad.fwscenario/1\",\n"
            "      \"tracks\": [\n"
            "        {\"kind\": \"i2c_sensor\", \"model\": \"tmp103\", \"bus\": \"i2c1\",\n"
            "         \"address\": 72, \"temperature_c\": 31.0},\n"
            "        {\"kind\": \"button\", \"pin\": \"PA0\",\n"
            "         \"presses\": [{\"t_ms\": 200, \"hold_ms\": 80}]}\n"
            "      ]}',\n"
            "      assertions=['uart:temp=31', 'uart_within:temp=31@2000ms',\n"
            "                  'toggles:PA5>=2', 'period:PA5=100ms+-20ms'])\n"
            "  Assertion forms: toggles:<PIN>>=<N> (toggle count),\n"
            "  period:<PIN>=<P>ms+-<TOL>ms (mean rising-edge period),\n"
            "  uart_within:<text>@<T>ms (needs scenario time marks). Invalid/unsupported\n"
            "  scenarios refuse honestly (invalid_scenario / scenario_error) — e.g.\n"
            "  adc_waveform on nrf52 explains that no ADC stub window is registered.\n\n"
            "BIAS: always fw_sim_run before fw_flash — catches assertion failures without\n"
            "  hardware.  Link the ECAD board doc so pinmap.h is auto-generated.\n\n"
            "GOLDEN DEMO: scripts/demo_sensor_node.py builds an STM32F4 sensor-\n"
            "  node board, runs fw_new_project + fw_verify_board, and fw_sim_run with\n"
            "  fixture:i2c_temp_tmp103 when Renode is provisioned (honest SKIP markers\n"
            "  otherwise). See docs/reference/SENSOR_NODE_DEMO.md +\n"
            "  cad_guide('simulation')."
        )
    if topic in ("structural", "structure", "struct", "struct_analyze", "struct_check",
                 "struct_estimate", "beam", "frame", "truss", "steel_design"):
        return (
            "STRUCTURAL — member forces, deflections and member checks for aicad.structure/1 docs\n\n"
            "Tools: struct_analyze / struct_check / struct_estimate\n\n"
            "WORKFLOW:\n"
            "  Build structure doc via part_place(domain='section') for beams/columns.\n"
            "  Loads: one case per kind (dead, live, wind, snow) and direction. self_weight: true\n"
            "  adds the members' own weight; element_ids limits a case to some members.\n"
            "  struct_check(doc_path)                Checks every ASCE 7-16 dead, live, snow and\n"
            "                                        wind combination the loads call for.\n"
            "  struct_analyze(doc_path, load_combo, second_order)  Raw member forces, deflections,\n"
            "                                        reactions. second_order=True adds P-Delta.\n"
            "  struct_estimate(doc_path)             Rough material + installation cost.\n\n"
            "WHAT struct_check CHECKS: steel A36/A992 (AISC 360-16 LRFD, second-order direct analysis)\n"
            "  tension, column buckling, lateral-torsional and local buckling in bending, shear and\n"
            "  combined loads for W, S, RHS/HSS and pipe. Wood df_no2, spf_no2, cedar_no2 (2018 NDS\n"
            "  ASD): column and beam stability, tension, bending, shear, combined loads. Total-load\n"
            "  deflection L/240.\n"
            "BRACING: model the real braces and what holds their far ends. A loose stub, a hanger or\n"
            "  a strut the other way does not count; each row gives the lengths used. If something\n"
            "  not modelled (a deck) holds a beam flange, set unbraced_length_mm on the element; do\n"
            "  not guess it, ask the user.\n"
            "NOT CHECKED: torsion, channels, solid bars and built-up I shapes in bending, other grades,\n"
            "  wood columns that can sway, connections, bolt holes, bearing, foundations, seismic.\n"
            "  Wind acts only in the direction given, so run each direction.\n"
            "READING IT: status 'not_checked' is NOT a pass. Tell the user what missing_checks\n"
            "  names. Only passed=true with complete=true is a pass, and it is still a preliminary\n"
            "  check, not sealed engineering.\n"
            "  Use part_search('W8x31') + part_place for AISC sections; standard-before-custom."
        )
    if topic in ("regen", "regen_diagnose", "rebuild", "repair", "fix_ops"):
        return (
            "REGEN DIAGNOSIS — on a rebuild failure, diagnose + propose editable fix-ops\n\n"
            "Tool: regen_diagnose(doc_id=...) or regen_diagnose(document_json=...)\n\n"
            "  Supply reference_json with a known-good revision for a geometry comparison.\n"
            "  A fixture scan or rebuild without a reference is unverified, not a pass.\n"
            "WHEN TO USE: only when you want a proposed repair. A failed add_features reply already\n"
            "  carries the native per-feature reasons (error/failed_features) and model-free\n"
            "  structural_findings; add_features never calls a model. regen_diagnose calls one,\n"
            "  unless the open document rebuilds cleanly: then card is null and reason says so.\n"
            "  For a fillet isolation or transport failure, follow the runtime hint first.\n"
            "  Preserve the radius and selection until the worker returns a geometric result.\n"
            "WORKFLOW: add_features fails → read error/failed_features/structural_findings → fix the\n"
            "  ops yourself; if stuck, regen_diagnose → apply the proposed fix-ops → re-run\n"
            "  add_features → verify_battery."
        )
    if topic in ("code_compliance", "code_check", "building_code", "compliance",
                 "ibc", "asce", "nfpa"):
        return (
            "CODE COMPLIANCE — a few deterministic code rules + citations from the user's PDFs\n\n"
            "Tool: code_check(doc_path?, jurisdiction?, load_combo?, rag_query?, post_size?,\n"
            "                 post_load_kn?, connection_type?)\n\n"
            "  Rules: member deflection L/360 (needs a document with a live load), crushing of a\n"
            "  lumber post, and a typical fastener by connection name. The post and fastener rules\n"
            "  can fail or return status 'not_checked'; they never pass, because buckling, grade\n"
            "  and the real fasteners are not known. 'not_checked' is NOT a pass.\n"
            "  It does not show that a design complies with a building code. Strength of members\n"
            "  is in struct_check (cad_guide('structural')).\n\n"
            "  rag_query returns citations from the user's own licensed PDFs only; never state a\n"
            "  clause from memory."
        )
    if topic in ("tolerance_stackup", "stackup", "stackup_analyze", "tolerance_stack"):
        return (
            "TOLERANCE STACK-UP ANALYSIS — 1D worst-case + RSS over a dimension chain\n\n"
            "Tool: stackup_analyze(dims, mode='both')\n\n"
            "  stackup_analyze(dims)              Compute worst-case AND RSS for a 1D\n"
            "                                     dimension chain.  Returns nominal_gap,\n"
            "                                     total_tol, gap_max/gap_min for each\n"
            "                                     mode, and contributors[] sorted by\n"
            "                                     worst-case sensitivity (highest first).\n\n"
            "  dims format (list of dicts):\n"
            "    { name, nominal, tol, direction (+1/-1), ref?, assumed? }\n"
            "    tol = half-tolerance (± value, >= 0).\n"
            "    direction = sign in the 1D chain (+1 adds to gap, -1 subtracts); its size\n"
            "    is the sensitivity (0.5 for a diameter that acts as a radius).\n"
            "    Unequal limits: enter the middle size as nominal and half the band as tol.\n"
            "    rss assumes independent, centred parts with tol at 3 sigma: see notes[].\n"
            "    assumed = true if tol was defaulted (honest-degrade: reported separately).\n\n"
            "  mode: 'worst_case' | 'rss' | 'both' (default).\n\n"
            "HONEST DEGRADE: if the CAD doc lacks tolerance data on a dimension, pass\n"
            "  assumed=true and a reasonable tol.  The tool lists all assumed dim names\n"
            "  in assumed_dims[] so the caller can flag them in the report.\n\n"
            "SENSITIVITY RANKING: contributors[] is sorted descending by contrib_wc\n"
            "  (= |direction| * tol).  The first row is the dimension that dominates\n"
            "  the stack -- the highest-leverage target for tolerance tightening.\n\n"
            "DISCLAIMER: result carries 'Preliminary stack-up -- not a certified tolerance\n"
            "  analysis. Verify with a qualified dimensional-metrology engineer before\n"
            "  release.' Always surface this to the user.\n\n"
            "REFERENCE: Fischer, 'Mechanical Tolerance Stackup and Analysis,' 2nd ed.,\n"
            "  CRC Press 2011, Ch. 3 (equal-bilateral 1D chain formulas).\n\n"
            "WORKFLOW: review critical dims -> dfm_check() for process capability ->\n"
            "  stackup_analyze() for assembly gap variation -> fit_report() for\n"
            "  modeled-vs-measured clearance check."
        )
    if topic in ("design_review", "review_battery", "review_design", "full_review"):
        return (
            "DESIGN REVIEW BATTERY — one-call battery: overlap + DFM + verify narrated verdict\n\n"
            "Tool: design_review(doc_id, checks?)\n\n"
            "  design_review(doc_id)                 Dispatch the full review battery:\n"
            "                                        feature_overlap, dfm_check, wall_thickness,\n"
            "                                        draft_analysis, interference + interface_check\n"
            "                                        (assemblies/multi-body).\n"
            "                                        Returns a narrated verdict card per\n"
            "                                        contracts/narration.md — never raw JSON.\n"
            "  design_review(doc_id, checks=['dfm', 'overlap'])\n"
            "                                        Scope to specific checks.\n"
            "  design_review(doc_id, req_ids=['R1'], req_path?)\n"
            "                                        ALSO auto-verify aicad.req/1 requirements:\n"
            "                                        each runs its verify_by verifiers and the\n"
            "                                        status flip + evidence ref is written back\n"
            "                                        into the requirements doc automatically.\n\n"
            "INTERFACE ALIGNMENT (assemblies/multi-body): interface_check(doc_id) is part of the\n"
            "  battery and also stands alone. It catches the layout errors that PASS interference\n"
            "  (nothing overlaps) but are still wrong — bolt holes that don't register, mating\n"
            "  bores that aren't coaxial, contact faces that aren't flush, a fastener that can't\n"
            "  pass the stack. Run it while laying out a multi-component assembly so the fit is\n"
            "  right the first time; pass fastener='M6' to check nominal pass-through. Differing\n"
            "  bore diameters are not misalignment; clearance does not prove grommet/head fit.\n"
            "  Automatic matches need about half a cylinder and axes within 5 degrees.\n"
            "  Check smaller arcs and larger tilts separately with measure_between.\n"
            "  Use contact_faces with two {component, sid} world face references for a seat.\n"
            "  Nonzero distance mates do not request contact. Inspect contact_plane.status.\n"
            "  Skip is unverified and a finite-face pass does not prove bearing area.\n\n"
            "RELATIONSHIP TO verify_battery: design_review is geometry-focused (what's wrong\n"
            "  with the shape); verify_battery is requirement-focused (does it meet the spec).\n"
            "  Run both before declaring done."
        )
    if topic in ("doc_diff", "diff", "compare", "revision", "doc_diff_tool"):
        return (
            "DOC DIFF — semantic feature-level diff between two document revisions\n\n"
            "Tool: doc_diff_tool(rev_a, rev_b)\n\n"
            "  doc_diff_tool(rev_a, rev_b)           Semantic diff of two part/assembly docs.\n"
            "                                        Returns: added/removed/changed features\n"
            "                                        with parameter deltas, body count change,\n"
            "                                        and a human-readable summary string.\n\n"
            "WORKFLOW: snapshot doc = close_part(doc_id, return_doc=True) → modify → diff.\n"
            "  Or compare two versions from PLM history (see cad_guide('plm')).\n"
            "BIAS: diff after every significant edit session so the change record is explicit."
        )
    if topic in ("plm", "versioning", "snapshot", "history", "project_vault"):
        return (
            "PLM / PROJECT VAULT — snapshot-based project history + CAD graph\n\n"
            "A project is a folder + hidden .aicadvault (history) + derived .plm/.\n"
            "Open is idempotent: plm_open/plm_init on an existing vault reuses it,\n"
            "never wipes history. Use only the nouns Project / History / Checkpoint.\n\n"
            "PROJECT HISTORY (plm_* — services/mcp/plm_tools.py):\n"
            "  plm_open(path) / plm_init(path)   open or create vault (idempotent)\n"
            "  plm_status(path)                 items, dirty, head, ai_mode, remotes\n"
            "  plm_save(path, kind=auto|checkpoint)\n"
            "  plm_checkpoint(path, message='', item_id='')\n"
            "  plm_history(path)                timeline entries (newest first)\n"
            "  plm_restore(path, commit, item_id='')\n"
            "  plm_release(path, item_id, message='', confirm=False)\n"
            "  plm_compare(path, commit_a, commit_b, item_id, visual=False)\n"
            "  plm_set_ai_mode(path, mode)      manual | assisted | managed\n"
            "                                   managed → AI cuts vault checkpoints\n"
            "                                   at milestones (author=ai, discardable)\n"
            "  plm_item_set / plm_where_used    item identity + consumers\n"
            "  plm_timeline / plm_rollback      AI-VC per-doc silent checkpoints\n"
            "  plm_add_remote / plm_sync / plm_lock / plm_unlock\n\n"
            "  Vault-backed tools default path to the exact selected session workspace.\n"
            "  Explicit relative paths resolve beneath it; absolute paths override it.\n"
            "  A selected nested folder never widens to an ancestor vault, and missing\n"
            "  or invalid workspace context is refused rather than using worker cwd.\n\n"
            "CAD GRAPH (cad_graph_* — services/mcp/graph_tools.py):\n"
            "  cad_graph(query_kind, node_id='', src='', dst='', project_dir='')\n"
            "    query_kind: get | blast | path | tree\n"
            "    Traverses dimensional links + assembly structure for the project.\n"
            "  cad_graph_link(src, dst, kind, note='', project_dir='')\n"
            "    Author an AI link (origin='ai') between two nodes; src/dst may be\n"
            "    cross-project qualified '<project_key>/<node_id>'.\n"
            "  assembly_plan_review(project_dir='', doc_id='')\n"
            "    Best-practice structure review before a large build.\n\n"
            "GRAPH WEB (plm_graph_* — keywords, files, office docs, cross-project):\n"
            "  The graph covers more than CAD: `file` nodes (office docs, PDFs,\n"
            "  images, exchange files) and `keyword` nodes (kw:<kw>, TAGGED edges).\n"
            "  plm_graph_keyword(path, target, keyword, op=add|remove|list)\n"
            "    Tag any node or project file with a keyword of interest.\n"
            "  plm_graph_search(project_dir, q='', kinds='', keyword='', linked=False)\n"
            "  plm_graph_neighbors(project_dir, node_id, depth=1, linked=False)\n"
            "    Navigate the web: find nodes, expand around one.\n"
            "  plm_graph_brief(project_dir, node_id)\n"
            "    One-node dossier: keywords, degree, neighbors, links, watched.\n"
            "  plm_graph_links(project_dir, op=list|remove, link_id='')\n"
            "  plm_graph_suggest(project_dir, node_id='', limit=10)\n"
            "    Ranked link suggestions (name/content/folder/keyword heuristics).\n"
            "  plm_graph_watch(path, op=add|remove|list, keyword='', node_id='')\n"
            "    Register keywords of interest; plm_graph_changes(project_dir)\n"
            "    diffs the graph since the last snapshot and flags watched nodes.\n"
            "  plm_graph_configure(path, op=get|set, office_content=…,\n"
            "    add_linked_project='…', remove_linked_project='…', project_key='…')\n"
            "    office_content=true → office text enters the graph (text_preview +\n"
            "    part-number mention edges). linked_projects → other project roots\n"
            "    merge into one graph (linked=True on search/neighbors/get); same\n"
            "    keyword in two projects is ONE shared node — the web spans projects.\n"
            "  Example: plm_graph_keyword(path, 'Specs/motor.pdf', 'motor-driver') →\n"
            "    plm_graph_link('doc:Bracket.step+', 'file:Specs/motor.pdf',\n"
            "    'REFERENCES') → plm_graph_search(project_dir, keyword='motor-driver').\n\n"
            "AI ENABLEMENT (bridge precedence):\n"
            "  1. manifest ai_mode='managed'  → agent milestones auto-checkpoint\n"
            "  2. CHUDWARE_PLM_BRIDGE=1          → real vault client (still needs managed\n"
            "                                   for AI-authored cuts)\n"
            "  3. default off                 → MockVault / no project History writes\n"
            "AI-VC (plm_timeline) is always-on for agent docs and is separate from\n"
            "project History checkpoints.\n\n"
            "See also: cad_guide('doc_diff') for semantic feature diffs."
        )
    if topic in ("mechanical", "gear_check", "bearing_life", "bearing", "bolt", "bolts",
                 "bolt_select", "torque", "preload", "machine_calc", "machine_design", "weld",
                 "welds", "haz", "heat_affected_zone", "shaft", "spring", "agma", "iso281", "transmission", "power_transmission"):
        return (
            "MACHINE DESIGN — bolts, welds, shafts, keys, gears, bearings, springs, fatigue\n\n"
            "Tools: bolt_select / machine_calc / gear_check / bearing_life.\n"
            "Never quote a bolt size, torque or safety factor from memory: run the calculator.\n\n"
            "  bolt_select(top_thickness_mm, bottom_thickness_mm, tension_n, shear_n, ...)\n"
            "    Which bolts, how many, how long, the torque and a shopping list. Loads are for\n"
            "    the whole joint. more={...} takes the rest: tilt_nm, twist_nm, pattern,\n"
            "    load_type 'repeated', service 'permanent', lubrication, series 'inch', count.\n\n"
            "  machine_calc()                 lists the 21 calculators\n"
            "  machine_calc('shaft')          lists its inputs, units, choices and defaults\n"
            "  machine_calc('shaft', {...})   runs it\n"
            "    bolted_joint checks a joint that exists: yield, separation, slip, bolt shear,\n"
            "    bearing, tear-out, crushing, fatigue, thread stripping, tightening scatter.\n"
            "    bolt_torque turns torque into preload and back.\n\n"
            "WELDS\n"
            "  fillet_weld sizes a corner weld, butt_weld checks plates welded edge to edge,\n"
            "  weld_fatigue gives the life under repeated load. All of them use the strength that\n"
            "  is left beside the weld. weld_haz shows it: 6061-T6 aluminum keeps about 40 %, mild\n"
            "  steel all of it. Where it is an estimate the result says so; pass that on.\n"
            "  On the real parts: run_fea_contact(welds=...), and run_fea_fatigue(welds=...) when the\n"
            "  load repeats.\n\n"
            "HOW TO WORK\n"
            "  1. Get the load. If the user cannot say, estimate it from weights, pressure or\n"
            "     motor torque and say so. safety_factor tells which margin to ask for.\n"
            "  2. Run the calculator. Read verdict, headline, then the lowest safety factor.\n"
            "  3. On fail or marginal, apply the check's own fix text and run again.\n"
            "  4. Give the user the answer, the torque, the assumptions and the warnings.\n"
            "     steps holds every equation with its numbers and textbook source.\n"
            "  5. For real part shapes, confirm a bolted joint with run_fea_contact(bolts=...).\n"
            "     The calculator assumes the pull acts in line with the bolt, so in the FEA a bolt\n"
            "     usually gains no more than that, and much less when the pull is spread over a wide\n"
            "     part. If it gains clearly more, the parts are prying: trust the FEA.\n"
            "     Quote not_checked with the verdict of bolts and welds: a pass covers only what was\n"
            "     checked. bolted_joint checks bolt shear, stripping, tear-out and fatigue.\n\n"
            "GEAR TEETH AND BEARINGS WITH YOUR OWN FACTORS (to model the teeth:\n"
            "cad_guide('spur_gear')). machine_calc('gear_pair') and ('bearing_select') need fewer.\n\n"
            "  gear_check(Wt, module, face_width, pitch_diameter, J, I, ...)\n"
            "    AGMA 2001 bending + contact (pitting) stress for spur gears.\n"
            "    Returns sigma_bending_MPa, sigma_contact_MPa, SF_bending, SF_contact.\n"
            "    J (bending geometry factor) and I (contact geometry factor) are required inputs\n"
            "    from AGMA 908 charts or textbook tables (not bundled — cite your source).\n"
            "    Default Cp=191 MPa^0.5 (steel/steel, Shigley's Table 14-8).\n"
            "    Supply allowable_bending_stress (S_t) and allowable_contact_stress (S_c)\n"
            "    to get safety factors; omit for stress-only output. Read notes: factors left out count\n"
            "    as 1, the best case. Compare SF_contact_load, not SF_contact, with SF_bending.\n"
            "    Give mate_teeth (the larger gear) for the contact ratio and a tooth interference check of\n"
            "    standard 20 degree teeth. Scuffing and the lubricant film are never checked.\n\n"
            "  bearing_life(C, Fr, Fa, n_rpm, bearing_type, ...)\n"
            "    ISO 281 L10 life: L10h = 10^6/(60n) * (C/P)^p.\n"
            "    C = dynamic load rating (N) — supply from manufacturer datasheet.\n"
            "    With an axial load Fa give X and Y from the datasheet, or C0 (static rating, N) of a\n"
            "    deep-groove ball bearing to have them computed. Without either no life is returned.\n"
            "    load_basis in the answer says how Fa was counted.\n"
            "    The parts catalog (bearing:ISO 15:*) carries bore/od/width only — no C.\n"
            "    Never fabricate C; if unknown, ask the user or mark the field TBD.\n"
            "    bearing_type: 'ball' (p=3) or 'roller' (p=10/3).\n\n"
            "All of these are preliminary estimates, not certified analysis.\n"
            "Reference: Shigley's Mechanical Engineering Design, 10th ed."
        )
    if topic in ("sketch3d", "3d_sketch", "3dsketch", "sketch_3d",
                 "sketch3d_tools", "sketch_preview", "guide_curve", "sweep_guide"):
        return (
            "3D SKETCH (ENGINE FEATURE) + SKETCH PREVIEW TOOLS\n\n"
            "A `sketch3d` is a REAL doc feature (doc_schema \u00a73B): free-space entities in\n"
            "world mm (point / line / 3-POINT arc / spline), a constraint solver, and compiled\n"
            "3D wire chains a downstream sweep consumes as path (spine) or guides[] entry.\n"
            "It persists with the document (save/undo/redo).\n"
            "Full contract: contracts/sketch3d_gui_contract.md.\n\n"
            "\u2500\u2500 AUTHOR A 3D PATH \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  sketch3d_path_from_points(name, points, fit='polyline'|'spline', close=False)\n"
            "      ONE CALL: feature through the given world points. 'polyline' = crisp bends\n"
            "      (a line per pair); 'spline' = one smooth cubic through all. Returns the\n"
            "      feature id (e.g. 'f3') + wires + health.  PREFER THIS for routing paths.\n"
            "  sketch3d_new(name)                  Empty sketch3d feature; returns {id}.\n"
            "  sketch3d_add_curves(id, curves)     Append entities. Curve specs {kind, pts}:\n"
            "      'line' 2 pts | 'polyline' 2+ | 'spline' 2+ through-points |\n"
            "      'arc' 3 pts [start, mid, end] (circumcircle) | 'point' 1 pt (anchor)\n"
            "      \u2014 or raw \u00a73B entities {type, p1/p2/pm/points}. Touching endpoints\n"
            "      (1e-4 mm) chain into wires automatically.\n"
            "      'eq_curve3d' kind (0 DOF \u2014 equation-fixed): xt/yt/zt expression\n"
            "      strings over t\u2208[t1,t2] (doc equations \u00a74, degrees trig). Helix example:\n"
            "      {kind:'eq_curve3d', xt:'R*cos(t)', yt:'R*sin(t)', zt:'P*t/360', t1:0, t2:720}\n"
            "      Endpoints (p1@t1/p2@t2) chain via coincident like any fixed geometry.\n"
            "  sketch3d_ref_vertex(id, topo_id=N)   ground a constraint to a MODEL VERTEX\n"
            "      (\"a spline that touches a specific corner on my part\"). Pass\n"
            "      the viewport pick's topo_id (kind='vertex'); returns ref_id 'x1' \u2014 use it\n"
            "      as a point handle: {type:'coincident', refs:['e3.p2','x1']}. Re-resolves on\n"
            "      every rebuild; stays at last-good position + surfaces a warning if the\n"
            "      source vertex stops resolving (never breaks the sketch).\n\n"
            "\u2500\u2500 CONSTRAIN + CHECK (mirror of the 2D sketch loop) \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  sketch3d_add_constraints(id, constraints)   append + narrated solve results\n"
            "      types: coincident, fix, distance (pt-pt / pt-line), length, parallel,\n"
            "      perpendicular, angle, along_axis (axis:'x'|'y'|'z' or dir:[x,y,z]),\n"
            "      point_on (line/arc/spline), tangent, equal, collinear, concentric,\n"
            "      coradial, midpoint (point + line/arc), on_plane, parallel_plane,\n"
            "      normal_plane and symmetric. Handles: 'e3.p1'/'e3.p2' ends (also\n"
            "      eq_curve3d endpoints), 'e3.pm' arc mid, 'e3.p0'..'e3.pN' spline pts,\n"
            "      'x1' external ref point. value: number or {value, expr}; driven:true\n"
            "      = reference dim. Plane relations accept a named plane or origin/normal.\n"
            "  check_sketch3d(id)     narrated health: status full/under/over, dof,\n"
            "      conflicting/redundant ids, free variables in plain words\n"
            "      ('e2: p2 x/y/z loose'), wires [{closed, n_edges}]. Aim for dof 0.\n"
            "      skipped_constraints [{id,reason}] and nonconvergence_reason (conflicts name their\n"
            "      partners, conflicts_with {id:[ids]}) mean NOT fully defined even at dof 0.\n"
            "      revision is included only when the document revision is stable across the read;\n"
            "      revision_stale:true means changed or unavailable: re-check before relying on it.\n"
            "  sketch3d_preview(id)   no-vision TEXT describe: entities w/ solved coords +\n"
            "      per-entity status, wire refs, length, bbox, health verdict.\n"
            "  sketch3d_get(id) / sketch3d_list() / sketch3d_clear(id)  read / roster / empty.\n\n"
            "\u2500\u2500 SWEEP ALONG IT \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  sketch3d_pipe(id, diameter_mm=12)   ONE CALL: 'run a 12mm tube along this\n"
            "      path'. Auto-places the profile plane at the path start \u22a5 the tangent,\n"
            "      circles it, sweeps, returns feature ids + volume. Options:\n"
            "      profile_sketch='s1' (your own 2D profile instead of a circle),\n"
            "      wire=k (multi-chain sketch), guide={feature,wire}, mode='boss'|'cut'.\n"
            "      Profile plane is EXACTLY \u22a5 the tangent (datum plane point_normal\n"
            "      method) \u2014 works for any start direction, no axis-alignment needed.\n"
            "  Manual sweep op refs (add_features):\n"
            "      path: 'fN' (single chain) or {feature:'fN', wire:k} (from check_sketch3d\n"
            "      wires); guides: [{feature:'fM', wire:0}] \u2014 ONE guide, must differ from\n"
            "      the path; it drives profile orientation + SCALING (SW Guide Curves).\n"
            "      The 2D profile must sit at the path START, \u22a5 its tangent \u2014\n"
            "      sketch3d_sample_at(id, 0) gives {point, tangent}.\n"
            "  sketch3d_as_sweep_guide(id, role='spine'|'guide')  the exact ref syntax +\n"
            "      wires for this sketch.\n\n"
            "\u2500\u2500 PATH SAMPLING + SECTION \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  sketch3d_sample_at(id, t)      point + unit tangent at arc-length fraction\n"
            "      t \u2208 [0,1] of the SOLVED path (arcs tessellated, splines approximated\n"
            "      by their through-points).\n"
            "  sketch3d_section_at(id, t)     origin-plane section ORIENTED from the path\n"
            "      tangent at t (X\u2192'right', Y\u2192'front', Z\u2192'top'). ENGINE LIMIT: the cut\n"
            "      is always AT the world origin; use add_section_view(offset_mm) to move it.\n\n"
            "\u2500\u2500 WORKED EXAMPLE: routed 12 mm coolant tube \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "    new_part('manifold')\n"
            "    r = sketch3d_path_from_points('route',\n"
            "          [[0,0,0],[0,0,40],[30,0,40]], fit='polyline')   # -> id 'f1'\n"
            "    sketch3d_add_constraints('f1', [\n"
            "        {type:'fix', refs:['e1.p1']},\n"
            "        {type:'along_axis', refs:['e1'], axis:'z'},\n"
            "        {type:'length', refs:['e1'], value:40},\n"
            "        {type:'coincident', refs:['e1.p2','e2.p1']},\n"
            "        {type:'along_axis', refs:['e2'], axis:'x'},\n"
            "        {type:'length', refs:['e2'], value:30}])\n"
            "    check_sketch3d('f1')          # -> status 'full', dof 0\n"
            "    sketch3d_pipe('f1', diameter_mm=12)   # profile plane + circle + sweep\n"
            "    render_part()                 # see the tube\n\n"
            "  (Editing later: change a length constraint via edit_feature \u2014 the path\n"
            "   re-solves and the sweep follows parametrically.)\n\n"
            "\u2500\u2500 2D SKETCH PREVIEW \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  render_sketch(sketch)            sketch-plane PNG with ids, scale and solver status.\n"
            "                                   Named views show the surrounding solid.\n"
            "  sketch_preview_text(sketch)      no-vision text: plane/entities/constraints/\n"
            "                                   DOF/regions + health schedule (2D).\n"
            "  doc_sketch_contact_sheet()       whole-doc render + health table covering\n"
            "                                   BOTH 2D sketches and sketch3d features.\n\n"
            "\u2500\u2500 NOTES \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n\n"
            "  \u2022 A sketch3d never produces a body/face \u2014 path/guide material only (no 3D\n"
            "    'profile' extrude in v1). Loft guides do not consume sketch3d yet.\n"
            "  \u2022 Closed 3D wires are valid sweep paths (close=True on path_from_points).\n"
            "  \u2022 add_features batch ops (atomic appends; ids minted by the engine, returned in id_map\n"
            "    as $<i>, $<i>#1, …): sketch3d_add_entities {sketch, entities:[raw entities]},\n"
            "    sketch3d_add_constraints {sketch, constraints:[…]} (c<N> ids),\n"
            "    sketch3d_add_external_ref {sketch, ref:{source:{kind:'vertex',selector}}} (x<N>\n"
            "    point handle). The sketch3d_add_curves / _add_constraints / _ref_vertex tools send these.\n"
        )
    if topic in ("video_to_part", "splats"):
        return (
            "VIDEO / GAUSSIAN SPLAT TO PART\n"
            "Start a session, then search for an existing CAD model with "
            "reveng_find_models(session_id, query, limit=8) before research or building. "
            "Inspect candidate suitability and provenance; select a suitable model with "
            "reveng_use_model(session_id, url=...) or reveng_use_model(session_id, path=...). "
            "If none is suitable, continue with research or reconstruction.\n"
            "reveng_start_session -> reveng_add_video(session_id, path) extracts MP4/MOV/WebM/MKV "
            "frames asynchronously (poll get_reveng_session; wait=True for a short clip). "
            "reveng_add_images may add stills; all submitted images share one SfM solve. "
            "For Gaussian acquisition, reveng_start_splat(session_id, live=True) starts "
            "bounded training snapshots without waiting for CAD scale or a mesh; read "
            "reveng_splat_status(session_id), then reveng_finish_splat(session_id) for the "
            "full-quality pass. Object mode requires explicit crop_bounds in reconstruction "
            "units; interrupted training restarts, not resumes. reveng_reconstruct can also "
            "produce sparse poses, a visual Brush splat and an OpenMVS measurement mesh on "
            "the same dataset. Splat-to-mesh extraction is approximate, not a precision "
            "surface; Brush does not export meshes.\n"
            "reveng_set_scale(method='known_dim', params={value_mm, recon_length, source}) "
            "uses value_mm/recon_length, or point_a and point_b in reconstruction coordinates. "
            "The physical dimension and reconstruction span must be identifiable endpoints "
            "of the SAME feature; do not use a PCA extent as a guessed measurement. "
            "For two_point click the shared dataset's undistorted image, never the raw source; "
            "pass image_space='undistorted'. "
            "get_reveng_session's session.sfm_dataset names the paired undistorted sparse_dir "
            "and images_dir plus registered, points3D, mean_reprojection_error_px and cameras; "
            "analyse that pair, never the raw sfm/solve-* model with dataset images. "
            "Confirm scale before dimension-critical fitting with reveng_resolve_gate, or "
            "reveng_confirm_scale when no mission gate exists; reveng_sparse_preview returns "
            "at most 5000 points in the confirmed metric frame, otherwise the native frame, "
            "plus camera frusta and a sparse artifact path. Coverage uses a 25-degree angular "
            "threshold and reports nearest errors per slot. Before final fitting/rebuild, "
            "reveng_align_axes(session_id, method='planes'|'pca'|'manual') aligns the "
            "reconstruction to world axes. Planes can use provisional fitted planes and "
            "falls back to PCA; manual accepts an absolute proper 3x3 rotation. These axes "
            "are suggestions, not verified manufacturing datums; refit after alignment. "
            "reveng_fit_primitives reports residuals and uncertainty, not a guarantee of "
            "feature accuracy. reveng_build_parametric creates editable features "
            "(approximate surfaces require strategy='override_approximate'); inspect the "
            "result's features and actual bodies. An empty rebuild returns ok:false, "
            "reason='no_features_rebuilt', match_pct=null, not a scored editable model. "
            "recognition.unclaimed contains at most 100 examples; unclaimed_count and "
            "unclaimed_path identify the full evidence. get_reveng_deviation can compare "
            "a reference mesh or B-rep in world coordinates or with explicit alignment='icp'. "
            "compare_parts(alignment='icp') adds a sampled aligned surface deviation while its "
            "boolean volume result remains in world coordinates. Independently measure critical "
            "features, particularly on approximate surfaces.\n"
            "reveng_import_splat(path, session_id?) imports Gaussian PLY, .splat, .spz or .ksplat; "
            "reveng_convert_splat(path, out_format, out_path?) writes formats with reported losses. "
            "reveng_splat_to_mesh first prunes the splat to its subject (adaptive opacity cut, "
            "camera-orbit region, dominant floor plane, k-NN floaters; remove_floor=false for a flat "
            "subject) and returns points_path (colored point cloud) and pruned_splat_path with the "
            "per-stage prune report; a fixed min_opacity such as 0.5 discards nearly all of a Brush "
            "splat. It then defaults to Gaussian median-depth TSDF fusion only "
            "when undistorted COLMAP training poses are proven to share the raw splat gauge: the "
            "whole splat inside the subject bounds is rendered from up to 120 views, the support "
            "plane the subject stands on is dropped (remove_floor), steep views, depth jumps and "
            "single-view surfaces are not fused, and photos color the mesh; it takes minutes. "
            "Otherwise it falls back to Poisson with fallback_reason. method='poisson' "
            "explicitly selects the legacy method. Both are approximate, cannot recover unseen "
            "surfaces and may have floaters or view-dependent errors; independently measure "
            "critical geometry and confirm scale. Imported clouds begin in an uncalibrated gauge "
            "and must not be paired with unrelated cameras or inherit another scan's scale."
        )

    # RE-40: Reverse Engineering GUI workspace walkthrough (cad_guide('reveng')).
    # Distinct from cad_guide('reverse'), which is the engine-level STEP/mesh import + recognizer
    # path. This branch owns the ONE thing no cheatsheet covers — the tab's actual layout — and
    # then appends shared/cheatsheets/reveng.md (the role/handoff view) so that file is reachable.
    if topic in ("reveng", "reverse_eng", "re_workflow", "scan_to_cad"):
        walkthrough = (
            "REVERSE ENGINEERING WORKSPACE (GUI) — contracts/reveng.md\n"
            "Pipeline: Source → Scale → Reconstruct → Model → Review → Deliver\n"
            "Doc lanes (Datasheet / Web / From Library) run Source → Model → Review → Deliver.\n\n"
            "START: 'Reverse Eng' title-bar tab. New Session from the ribbon, or pick one in the\n"
            "session rail.\n\n"
            "Before research or building, call reveng_find_models(session_id, query, limit=8).\n"
            "Inspect candidate suitability and provenance; use reveng_use_model(session_id,\n"
            "url=...) or reveng_use_model(session_id, path=...) for a suitable model. Otherwise\n"
            "continue to research or reconstruction, and independently check critical dimensions.\n\n"
            "LAYOUT (three columns; both side columns collapse to a header strip + chevron)\n"
            "  LEFT   Session rail — one rich card per session: thumbnail of the first photo, a\n"
            "         status chip (new/capturing/reconstructing/modeling/done/error), image count,\n"
            "         an honesty tag, and a stage progress bar reading 'n/6 stages'. A filter box\n"
            "         at the top matches name, session id or status. Refresh re-lists.\n"
            "  CENTRE Source-lane SegmentedControl, then THE STAGE STEPPER pinned at the TOP (a\n"
            "         clickable kit::StepTrack — click a step to navigate). Each step is coloured\n"
            "         from the session's real stage badges; a step whose prerequisite is unmet is\n"
            "         dimmed, un-clickable, and its tooltip/toast names what is missing. The\n"
            "         dependency graph is NOT list order: Reconstruct depends on Source, not on\n"
            "         Scale, because the ArUco solver needs a sparse model to triangulate against\n"
            "         (reveng_set_scale answers reason:'scale_needs_sparse' otherwise). Below the\n"
            "         stepper is the active stage body.\n"
            "  RIGHT  Properties column with three tabs:\n"
            "         • Details      selected session: ids, counts, scale of record, hero image.\n"
            "         • Capabilities live reveng_status() probe (async, cached, Refresh to re-run)\n"
            "                        showing the six capability flags — sparse, dense, splat,\n"
            "                        single_photo, webcam, gpu — plus per-backend provisioning\n"
            "                        (colmap, openmvs, brush, triposr, vggt, docling) and the\n"
            "                        fix-it banners naming the env var that repairs each miss\n"
            "                        (COLMAP_BIN, OPENMVS_BIN, ...). Missing Brush / OpenMVS install\n"
            "                        from the app (reveng_install_tools; automatic on first use).\n"
            "         • Provenance   the session's provenance records, newest first.\n\n"
            "SOURCE LANE (Source stage) — pick one:\n"
            "  Scan        photos / video / webcam → Scale → Reconstruct → Model\n"
            "  Datasheet   local PDF/spec → Model  (skips Scale + Reconstruct)\n"
            "  Web/Part#   part number or URL → research → Model  (skips Scale + Reconstruct)\n"
            "  From Library seed from the Parts Library; auto-routed to Scan or Datasheet\n"
            "  Live webcam preview with device + resolution/format mode selection ('Auto' asks the\n"
            "  backend for its highest-resolution mode — photogrammetry wants pixels, not fps),\n"
            "  per-control sliders (focus, exposure, white balance, gain, ...) and the primary\n"
            "  'Lock focus + exposure for capture' action, which freezes intrinsics for the whole\n"
            "  set. A synthetic 'there is no camera' frame is labelled as synthetic, never passed\n"
            "  off as a real capture.\n"
            "  Captured frames land in a contact sheet: responsive tile grid, hover magnifier with\n"
            "  per-frame metadata, double-click full-size viewer with next/prev, honest badges\n"
            "  (an unrated frame gets NO badge), filter + count summary, per-frame cull/reveal.\n\n"
            "SCALE (Scan lane only): ArUco Mat / Two Points / Known Dim.\n"
            "  The mat card previews the generated ArUco sheet inline and warns to print at 100 %\n"
            "  actual size. Two-point picks two pixels on a chosen photo. Known Dim pairs the\n"
            "  physical length with its measured reconstruction-space length; their ratio is the\n"
            "  scale of record. Scale must be CONFIRMED before dimensions are trustworthy.\n\n"
            "RECONSTRUCT (Scan lane only): Sparse → Dense → Mesh (COLMAP + OpenMVS), shown as a\n"
            "  live sub-step track driven by the worker's progress events.\n"
            "  CAPABILITY PRE-FLIGHT gates the Run button and always names its reason: no worker,\n"
            "  no sparse backend (COLMAP/VGGT both absent → hard block with the COLMAP_BIN fix),\n"
            "  no session selected, no images, or a run already in flight. Non-blocking warnings\n"
            "  cover missing OpenMVS; with Brush and Open3D the fallback surface is explicitly\n"
            "  approximate. The result renders inline in the 3D preview slot (splat when available,\n"
            "  otherwise the sparse cloud or the mesh).\n"
            "  MCP tool: reveng_reconstruct(session_id, quality)\n\n"
            "MODEL: Fit Primitives → parametric build → Mesh Body fallback.\n"
            "  Fitted primitives render as per-primitive cards (kind, role, confidence) beside an\n"
            "  inline 3D view of the mesh they were fitted to; the build result gets its own 3D\n"
            "  preview plus its strategy, match score and honesty tier.\n"
            "  Honesty tier: approximate sessions are tagged [approx] in the rail.\n"
            "  Engine-level RE (STEP/mesh → editable feature tree): cad_guide('reverse').\n\n"
            "REVIEW: dimension-confirm ledger + deviation report.\n"
            "  The ledger lists every dimension with its source (datasheet / measurement / fitted\n"
            "  primitive), its confidence and its ledger key; fit-critical rows demand a TYPED\n"
            "  caliper value. The deviation card paints the mesh-vs-B-rep error field with max/rms\n"
            "  chips (under 0.1 mm tight, under 0.5 mm loose, above that the rebuild does not\n"
            "  represent the part) and turns an instructive refusal into an inline blocked state.\n"
            "  MCP tools: list_reveng_dims(session_id), confirm_dimensions([{key, value_mm}]),\n"
            "             get_reveng_deviation(session_id), describe_reveng_result(session_id)\n\n"
            "DELIVER: hero summary of the delivered part (3D preview of the built document, or the\n"
            "  mesh when nothing was built), Attach to Parts Hub, Export bundle, Provenance.\n\n"
            "SHOT MODES for headless verification:\n"
            "  CHUDWARE_SHOT=reveng          full workspace shell\n"
            "  CHUDWARE_SHOT=reveng_capture  Source stage: capture suite + webcam + gallery\n"
            "  CHUDWARE_SHOT=reveng_scale    Scale stage with a canned session\n"
            "  CHUDWARE_SHOT=reveng_recon    Reconstruct stage + mid-run progress state\n"
            "  CHUDWARE_SHOT=reveng_model    Model stage with a canned session\n"
            "  CHUDWARE_SHOT=reveng_review   Review stage with a canned dim + deviation payload\n"
            "  CHUDWARE_SHOT=reveng_deliver  Deliver stage with a canned session\n"
            "  CHUDWARE_SHOT=reveng_splat    standalone SplatRenderer draw into its own FBO\n\n"
            "See also: cad_guide('reverse') for the engine import path + tool parameters, "
            "cad_guide('parts') for the Parts Hub integration.\n"
        )
        # The role/handoff view lives on disk as a cheatsheet; the early return above would
        # otherwise make it unreachable under every alias. Append it, degrade to the walkthrough
        # alone when the prompts tree is not staged.
        sheet = _read_prompt("shared/cheatsheets/reveng.md")
        if sheet:
            return walkthrough + "\n" + sheet
        return walkthrough
    if topic in ("evaluate", "measure", "measurement", "interference", "fitment",
                 "eval", "check_interference", "wall_thickness", "thickness"):
        return (
            "EVALUATE / MEASURE — colour-coded measurement + interference fitment\n\n"
            "measure(targets=[...], doc_id?, view='auto', annotate=True)\n"
            "  Resolve each plain-English selector (same vocabulary as inspect_part /\n"
            "  measure_between), call eval_measure on all refs at once, paint each\n"
            "  element a DISTINCT colour from the shared 10-colour emphasis palette\n"
            "  (per_face mode), and return [image, caption]. Caption lists colour +\n"
            "  reading (length/area/diameter/distance) and embeds measure_json with\n"
            "  structured {kind,value,unit,color} per element; 2+ refs also report\n"
            "  the between distance/angle. Prefer this when you want the same\n"
            "  colour-coded highlight view the Evaluate ribbon shows.\n\n"
            "WALL THICKNESS — while modelling printed parts, run wall_thickness() AND dfm_check.\n"
            "  wall_thickness(doc_id?, min_wall_mm?, resolution?, image=True) returns an\n"
            "  inscribed-sphere heat map: process-minimum RED, thick BLUE, unmeasured GREY.\n"
            "  min_wall_mm defaults to the bound process/FDM profile (currently 1.0 mm);\n"
            "  resolution is optional sample spacing in mm; image=False returns JSON.\n"
            "  Read measurement_basis.spacing_mm/budget_limited and thin_regions with\n"
            "  their face/feature references. Null means unmeasured/no opposing wall found,\n"
            "  not evidence of safety. Fix every red region at its named face/feature or\n"
            "  explicitly justify it before export/slicing; re-run after geometry changes.\n"
            "  Inspect DFM too; default verify_battery does not run thickness or DFM.\n\n"
            "INTERFERENCE / FITMENT LOOP\n"
            "  1. check_interference(doc_id?)  — pairwise clash/clearance over bodies\n"
            "     (assemblies: world-placed components). Response includes\n"
            "     ok (the check completed), clear (the verdict: no interference),\n"
            "     interferences[{a,b,volume,overlap_volume_mm3,overlap_bbox,\n"
            "     overlap_centroid,a_features,b_features}] (world mm: where each\n"
            "     clash is; a/b_features: the feature ids on each side whose faces\n"
            "     bound it, absent for imported bodies; a face fused from several\n"
            "     features names only one of them). The first clash on a part\n"
            "     compiles that part's feature owners once: on a ~340-op part that\n"
            "     is about a minute, and a re-check reuses it,\n"
            "     clearances[{a,b,distance}], contacts, parts[{name,bbox,volume}].\n"
            "     clearance_mode='threshold' rows carry distance_lower_bound_mm only when\n"
            "     the bound is positive; otherwise distance_status='not_measured'.\n"
            "     A pair with method=fallback_fuzzy_* has approximate=true and reports\n"
            "     fuzzy_tolerance_mm: its overlap classification/volume are approximate.\n"
            "     fallback_extrema_disjoint marks positive-distance evidence for a\n"
            "     constituent after Boolean failures; it can coexist with fuzzy fallback.\n"
            "     method=lines (approximate=true) marks nearly coincident bodies, such as a\n"
            "     part inserted twice: the Boolean failed there, so the volume is measured\n"
            "     along lines and the pair has no overlap_bbox.\n"
            "     clipped_common marks an exact (not approximate) Common recovered after\n"
            "     the direct one failed, by clipping one body to the other's bounds.\n"
            "     For ok=false, summary names the first failed pair and its\n"
            "     pair_failures[].detail lists the OCCT alert, operand (first=a,\n"
            "     second=b), world location and sub-shape tolerance; query_geometry\n"
            "     near=<that point> finds the face/feature. Sub-shapes closer together\n"
            "     than the other body's coarse fillet tolerance (e.g. a 0.01 mm step)\n"
            "     make OCCT merge them: remove the step rather than retrying.\n"
            "     A clash returns ok=true, clear=false; ok=false means incomplete.\n"
            "     clearance_status and clearance_tolerance_mm distinguish below, above and\n"
            "     within_tolerance; ±0.000001 mm is uncertain, not a definite pass/violation.\n"
            "  2. Subset: engine eval_interference accepts optional members:[name,...]\n"
            "     to pairwise-check only selected components (absent/empty = all).\n"
            "  3. Read overlap_volume_mm3 + overlap_bbox/overlap_centroid (world mm);\n"
            "     query_geometry near=<overlap_centroid> names the faces there → fix fitment\n"
            "     (edit mates / geometry / offsets) → re-check until clear=true.\n"
            "  4. check_feature_overlap compares pre-boolean tools within one part; pairs'\n"
            "     volume_mm3 is not material added or removed. Legacy boss_swallowed is\n"
            "     tool inclusion, not proof of lost material; dead_features only means no\n"
            "     surviving owned faces. Read complete/unavailable_features/failed_pairs;\n"
            "     inspect actual geometry and history before inferring material loss.\n\n"
            "MEASUREMENT CONTRACTS: measure_part density is g/cm³, positive and at most 25;\n"
            "  heed warnings when default density is used. body_id selects one body; inertia\n"
            "  is about its centre of mass. measure_between requires exactly one match per\n"
            "  target; axis_distance measures distance between axes, not surface clearance.\n"
            "  parallel_distance is the perpendicular plane-to-plane separation of parallel\n"
            "  planes (distance is the closest-point gap); delta is its X/Y/Z split.\n"
            "  check_symmetry accepts custom planes and body selection. inspect_section covers\n"
            "  the whole plane and rejects target_center. draft_analysis reports threshold-only\n"
            "  results; do not infer an angle field from it.\n\n"
            "Related: measure_between (text-only single/pair probe), measure_part\n"
            "(mass props in result['mass'], including volume_mm3 and mass_g),\n"
            "inspect_feature (emphasis close-up + dims), verify_battery.\n"
        )

    if topic in ("drawings", "drawing_standards", "2d", "engineering_drawing",
                 "engineering_drawings"):
        sheet = _read_prompt("shared/cheatsheets/drawing.md")
        return _DRAWINGS_GUIDE + ("\n" + sheet if sheet else "")

    # Otherwise treat the topic as a per-feature cheatsheet name (hole, fillet, revolve, ...).
    sheet = _read_prompt(f"shared/cheatsheets/{topic}.md")
    if sheet:
        return sheet
    if topic.endswith("_pattern"):
        return _read_prompt("shared/cheatsheets/pattern.md")
    if topic.startswith("surf_"):
        return _read_prompt("shared/cheatsheets/surfacing.md")
    return (_feature_keys(topic)
            or f"No guide for {topic[:80]!r}. Call cad_guide() for the available topic index.")


def _feature_keys(ftype: str) -> str:
    """The engine's parameter keys for a feature type without a sheet of its own, else ""."""
    from . import op_vocab  # noqa: PLC0415
    try:
        keys = op_vocab.feature_params().get(ftype)
    except op_vocab.OpVocabUnavailable:
        return ""
    if keys is None:
        return ""
    return (f"{ftype}: params keys {', '.join(keys) or '(none)'}. Any other key is refused with "
            "this list. No sheet of its own: cad_guide('ops_features') has the per-feature "
            "examples and ref slots, and preflight_ops checks a batch without applying it.\n")
