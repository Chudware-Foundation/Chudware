# Guide: Piping

```text
PIPING — route, solve, code-check, bill and verify pipe systems

Tools: piping_route / piping_solve / piping_report / piping_spec_check /
       piping_bom / piping_load / run_pipe_flow / piping_operating_point /
       piping_pump_drive / piping_fluid / piping_internal_volume /
       piping_cfd_handoff / piping_verify_cfd

UNITS: lengths mm (run paths, clearances), pressures kPa GAUGE, temperatures
  degC (piping_fluid alone takes T in KELVIN and P in Pa), flows m3/h in
  boundary demands, m3/s in run_pipe_flow, velocities m/s.

THE NETWORK: an aicad.piping/1 JSON doc (contracts/piping_schema.md):
  runs[] = {id:'r1', path:[[x,y,z],...] (>=2 pts, mm), nps, schedule, material,
            end_type}; fittings[] = {id:'ft1', type:'elbow'|'tee'|'reducer'|
            'flange', origin:[x,y,z], nps, params}. piping_route writes runs and
  their elbows for you; every tool below takes that doc inline OR the name of
  a network already in the session (omitted = the last one).

WORKFLOW:
  0. piping_load(doc_id, network=None)  Resume: restore a network persisted in a
                                        doc (after save/reopen) into the session.
                                        Several networks in one doc -> it refuses
                                        and lists their names; pass network=.
  1. piping_route(start={'point':[x,y,z],'dir':[dx,dy,dz]},
                  end={'point':[x,y,z],'dir':[...]}, nps, schedule='40',
                  material=None, obstacles=[{'min':[..],'max':[..]}],
                  clearance_mm=50, grid_mm=None, bend_penalty=None, piping=None,
                  name=None, doc_id=None, ignore_bodies=None, network=None,
                  fresh=False)
     Orthogonal obstacle-avoiding A* (bends penalised). doc_id makes every solid
     body of that doc an obstacle — list the equipment you connect TO in
     ignore_bodies — and persists the network there. `dir` (optional, snapped to
     the nearest axis) is the direction of TRAVEL: start.dir = the way the pipe
     leaves start (= that nozzle's outward normal); end.dir = the way it arrives
     at end (= MINUS the end nozzle's outward normal). A bare [x,y,z] works too.
     The run is APPENDED to piping= / the session network / the doc's saved
     network (fresh=True starts a new one); name= names the run.
     Returns piping (new run + 90-deg LR elbow at every bend), run_id, path,
     length_mm, bends, min_clearance_mm. Refusals: no_route (blocked: widen
     the corridor, lower clearance_mm, change grid_mm), start_inside_obstacle /
     end_inside_obstacle (move the point to the nozzle face or ignore that body).
  2. piping_fluid(name, T=<K>, P=<Pa>)  Resolve fluid properties (sourced values).
  3. piping_solve(doc=None, boundary=None, fluid=None, pumps=None,
       network_type='liquid', source_handoff=None, doc_id=None, network=None)
     1-D steady solve: flows + pressure map. boundary entries name a node AND
     carry one condition, e.g.
       {'run':'r1','end':'start','pressure':400}   (kPa gauge — fixes it)
       {'run':'r1','end':'end','demand':20}        (m3/h, + leaves)
     Node ids ('n0','n1') are DERIVED by snapping run endpoints, so they only
     exist AFTER a solve (result.node_menu lists them). Address the first
     boundary by {'run','end'}; a failed reference returns
     addressable_endpoints. At least one node must fix pressure or head.
     Optional on a run: roughness_mm (aged pipe), bore_mm. A check valve needs
     params.flow_direction 'a_to_b'|'b_to_a' (along its run) to stop reverse
     flow. Tee losses follow the solved flow split. READ warnings: below vapour
     pressure (boiling), pump past its curve or run backwards, Re 2100-4000,
     gas treated as liquid, choked gas. Surge (water hammer) is not computed;
     add entrance K 0.5 / exit K 1 as fittings where they matter.
  4. piping_report()                     Per-segment K-factor + dP table (no args
                                         = report on the last solve).
  5. piping_spec_check(design_pressure_kpa, piping=None, design_temp_c=40,
                       corrosion_allowance_mm=1.5, mill_tolerance_frac=0.125,
                       joint_factor=None, fluid_density_kgm3=1000,
                       insulation_kgm=0, doc_id=None, network=None)
     ASME B31.3 eq. 3a wall t = PD/(2(SEW+PY)), Y=0.4, allowable stress vs
     temperature (A106-B, A53-B, A312-TP304/316), B16.5 flange P-T rating and
     support span (2.5 mm sag / bending limit, pipe+fluid+insulation weight).
     joint_factor omitted = welded value for grades sold welded (A53/A333 0.85,
     A312 0.80); 1 only for seamless. Quote not_checked with the verdict.
     Per run: t_required_mm vs t_nominal_mm, mawp_kpa, utilization,
     support_span_m, pass. all_pass:false -> raise the schedule, change
     material or flange class and re-check; never ship a failing line.
  6. piping_bom(piping, max_spool_length_mm=12000, doc_id=None, network=None)
     Line list, pipe/elbow/tee/reducer/flange quantities with masses, shop
     spools broken at flanges and at max spool length, shop/field weld counts.
  7. run_pipe_flow(...)                  3-D internal-flow check of a CRITICAL
     fitting or manifold (flow solved inside the bore). Geometry: either
     piping=<doc or network> + run_id (bore and inlet/outlet planes derived from
     the run ends) or stl_path / doc_id(+body) of a fluid-volume solid with
     inlet={'point','normal'} / outlet={...} (normals point INTO the domain).
     fluid='water' (or density_kgm3 + viscosity_pas), mean_velocity_ms or
     flow_m3s; resolution cells_across=20 (voxels across the hydraulic
     diameter; raise it to refine) or an explicit voxel_mm; max_steps;
     background=True -> poll get_job(job_id).
     Returns dp_pa, reynolds, regime, converged, pressure_profile and
     darcy_estimate_pa; a loss that has not settled is refused (not_converged),
     with no dp_pa. Read `caveats` (an
     unresolvable physical Re is stated, never hidden). doc_id+name persist a
     pipe_flow study.
  8. piping_operating_point(pump_curve=<CSV text/path>,
                           system={'static_head_m':h0,'k':k}, bep=None)
                                        Pump duty point + NPSH margin.
     Above ~10 cSt pass bep={'flow_m3h','head_m','speed_rpm'} (water best point)
     to derate the curve by ANSI/HI 9.6.7; piping_solve pumps take bep too.
     suction.atm_kpa defaults to sea level. In piping_solve one run holds one
     pump: series = consecutive runs, parallel = parallel runs.
  9. piping_pump_drive(network=<name>, run_id=None, speed_rpm=1500,
                       standard='IEC'|'NEMA', doc_id=...)
     Electric motor for the pump from the last solve's pump run (flow_m3h +
     pump_head_m, solve fluid density) via pump_drive_size; flow_m3h + head_m
     override it with a piping_operating_point duty point. Saved as
     results.pump_drive.<run_id> in the piping_network study.

1-D vs 3-D: piping_solve is the sizing truth for straight runs and catalogue
  fittings (fast, deterministic). Use run_pipe_flow only where the K-factor
  model is doubtful — close-coupled fittings, manifolds, tees with strong
  branch flow, custom transitions — and compare its total_loss_pa with the 1-D
  link dP. Read accuracy {rating, dp_error_pct} first: straight ducts are
  'verified' on the built-in solver (laminar, and turbulent from Re 50000); a laminar
  sudden 1:2.6 expansion (Re 4 to 60) is 'approximate', a laminar bend 'unchecked';
  turbulent bends and area changes go to OpenFOAM (solver='auto'), 'approximate' at
  Re 1e5 for smooth 90 degree bends of radius 1.5 D, sudden 1:2 expansions and 2:1
  contractions; any other shape or Re is 'unchecked'. Without it, and for
  turbulent orifices, valves and tees, the call is refused (openfoam_required): use
  piping_solve or piping_fitting_k. Re 2300-4000 is 'transitional'. piping_cfd_handoff(doc, boundary, run_id) +
  piping_verify_cfd(solve_result, cfd_result) run the same solve on one run with a
  1-D vs 3-D verdict (never feed it run_cfd_flow, a wind tunnel);
  piping_internal_volume(doc) gives the bore STEP + volume_mm3.
  Why bends stay 'approximate': the two measurements they are checked against do
  not agree. K of a smooth 90 degree bend of radius 1.5 D, bend friction included:
    Re 1e5: Ito 0.227, Coffield 0.323 (42% higher); Re 1e6: Coffield 20% higher.
    Ito (1960, as printed in Crawford et al. 2007): water, polished brass bends of
    radius 1.0 to 7.3 D in copper pipe.
    Coffield et al. (1995, OSTI 78568): acrylic elbows of radius 1.2 and 1.5 D in
    3 inch copper pipe, Re 1e5 to 2.5e6; bend friction, left out of their K, is added.
  Mesh: K 0.240, 0.253 and 0.256 on 14, 20 and 28 cells across (the app runs 14 and
  20). The finest run did not settle: 0.256 is an average. The first cell keeps the
  same y+ (60) on all three, so finer meshes do not test the wall functions; friction
  in the straight pipe before the bend does: 2.4% below Colebrook.
  accuracy.fitting_loss_error_pct covers both. leg_friction_error_pct is the doubt
  about the friction of the 60 D of pipe added after the fitting and taken off again
  (measured in a smooth straight pipe at Re 1e5 only); a fitting whose own loss is
  under ten times that doubt is 'unchecked' (loss_too_small_to_resolve).
  Rough straight pipe, OpenFOAM, Re 1e5, sand grain 0.001 D: friction 6.5% below
  Colebrook on 14 and on 20 cells across. The missing pressure drop grows with length,
  so for a long rough run take the friction of piping_solve, not the 3-D solve. The
  built-in solver reads 14% low at a sand grain of 0.01 D.
  Laminar bends: dp_pa counts the last bend's whole loss, most of which arises in the
  pipe after it (over 10 D at Re 100, 36 D at Re 472, 70 D at Re 1000);
  dp_run_ends_pa is the drop between the run's own ends. The 1-D elbow loss there is
  Hooper's correlation, about 1.4 times higher than two solvers: one 90 degree bend of
  radius 1.45 D at Re 472, K 1.99 against 1.36 and 1.43 (built-in, 12 and 20
  cells) and 1.43 (OpenFOAM, 20 cells). That is
  the safe side for a pressure drop; bends close together lose less than the sum.
  A laminar bend in a bore that is not round can read about 10 % too low (warning
  may_read_low), the unsafe side: allow for it.
  'unchecked' (warning
  outside_checked_range) = no measurement at that shape or Re, so no error figure:
  do not size from it; use piping_fitting_k.

FITTINGS + MINOR LOSSES: piping_edit draws runs (tees/elbows appear at
  junctions/bends) and adds inline valve/orifice/custom/reducer/flange fittings.
  A fixed loss is params.k_model={'kind':'constant','K':k} (also two_k,
  three_k, cv, table). A tee's loss is per path: update_fitting(id=<tee>,
  params={'k_model_run':{'kind':'constant','K':kr},
          'k_model_branch':{'kind':'constant','K':kb}}) -- straight-through K on
  each run_ids leg carrying flow away, branch K on branch_run, each on that
  pipe's velocity; it replaces the flow-split loss. Never add a
  custom fitting as a stand-in for a tee or bend loss: every fitting is a
  piping_bom item. Unknown params keys refuse unknown_param and list the accepted
  keys. piping_fitting_k previews K (tees return paths.run / paths.branch).

GEOMETRY: piping_route paths are centrelines. To model a line as CAD, feed its
  path to sketch3d_path_from_points(name, points) then sketch3d_pipe(id,
  diameter_mm=<OD>) (cad_guide('sketch3d')).

PERSISTENCE: pass doc_id (+ network, default 'piping') on route / solve /
  spec_check / bom and the network plus its solve, spec_check and bom results
  land in that doc's `piping_network` study; save_part() writes it into the
  .step+ and piping_load restores it. Cite study results, not chat memory.

EXTERNALLY-SUPPLIED NETWORKS: piping_solve(source_handoff=<aicad.simhandoff/1
  handoff envelope>) consumes a network generated by another domain — e.g.
  hydraulic_piping_handoff hands its hose runs over as an inline piping doc with
  boundary + fluid in the envelope meta; runs may carry an explicit bore_mm to
  bypass the NPS schedule catalog (hydraulic hose IDs aren't catalog pipes).

Vessels, ducts and pipe-rack/skid frames: cad_guide('industrial'). Decision
  procedure: cad_skill('piping-design').
```

