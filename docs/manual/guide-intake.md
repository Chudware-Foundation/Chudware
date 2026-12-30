# Guide: Intake

```text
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
  For machining pass tool_diameter_mm, the finishing cutter; without it a sharp vertical
  corner still fails, and the row names the largest cutter the rounded corners allow.
  For sheet metal fold the part first (no active flat pattern) and set the material. A bend
  that ends beside sheet it does not bend, or beside another bend, fails bend_relief: the row
  gives the place and size of the notch to cut. cam_bend_plan then checks tooling and force.
  dfm_check rows come sorted by urgency. not_evaluated rows say what to pass or set and keep
  dfm_pass null; not_applicable rows have nothing to check. Check the parts of an assembly one
  by one: on the assembly itself, thin regions and fixes are left out. Holes are measured on the part,
  so imported and cut holes count. Open concave fillet patches are not complete holes; split
  cylindrical bore faces can represent one hole. A simple custom bore is not a thread: specify actual thread
  style/designation and manufacturing strategy where applicable.
```

