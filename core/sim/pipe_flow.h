// core/sim/pipe_flow.h — flow inside a closed fluid volume (sim_run_pipe_flow).
//
// The input mesh IS the fluid: a watertight shell such as a pipe bore from
// piping_internal_volume, a duct, a manifold or a valve cavity. It is placed in a frame whose X
// axis is the inlet axis and solved by the cut-cell finite-volume solver of pipe_fv.h at the
// physical Reynolds number:
//   * laminar (Re < 2300): exact developed inlet profile from a cross-section Poisson solve;
//   * turbulent (Re >= 2300): steady RANS, Spalart-Allmaras with a (rough) wall function, inflow
//     recycled from the straight inlet leg so that it is fully developed;
//   * unless the duct is straight and of constant section, its end legs are lengthened and dp is
//     read between the given end planes.
// Every result carries `accuracy`: what the solver was measured to do on that kind of flow. It is
// right for laminar flow and turbulent straight ducts. Turbulent bends and area changes read
// 10-50 % low, so it refuses them (openfoam_required); services/sim/foam_pipe.py solves those with
// OpenFOAM. Evidence: benchmarks/pipe_flow/.
// darcy_estimate_pa is the 1-D straight friction over the same path (64/Re, a round-pipe value,
// when laminar); with piping + run_id one_d_estimate_pa adds that run's fitting K-factors
// (core/piping/solve.h run_loss_1d).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::sim {

// 1-D loss model of one piping run at a flow (chudware::piping::run_loss_1d — the sim library
// does not link the piping library, so the caller injects it): (piping doc, run_id, rho kg/m3,
// mu Pa·s, flow m3/s, roughness_mm (< 0 = run material)) -> {ok, total_pa, friction_pa,
// fittings:[{id,type,K,method,dp_pa}], bends, ...} | {ok:false, reason, hint}.
using PipeRunLossFn = nlohmann::json (*)(const nlohmann::json& piping, const std::string& run_id,
                                         double rho, double mu, double flow_m3s,
                                         double roughness_mm);

// One closed triangle shell (mm): pos = flat 3*nverts, idx = flat 3*ntris.
struct PipeFlowShell {
    std::vector<float> pos;
    std::vector<uint32_t> idx;
};

// Params (lengths mm, SI otherwise):
//   inlet {point:[3], normal:[3]}, outlet {point:[3], normal:[3]} — plane points and normals.
//     Normals may point either way; both are oriented toward the fluid side automatically.
//   density_kgm3, viscosity_pas — fluid (required here; the RPC layer resolves `fluid` names).
//   fluid (string label only), mean_velocity_ms | flow_m3s (exactly one, > 0).
//   voxel_mm? | cells_across? (default 20, across the hydraulic diameter of the narrower end),
//   max_fluid_cells? (default 3e6, also capped by the memory governor), max_steps? (iterations,
//   default 3000), tolerance?, inlet_profile? ("auto" = developed | "developed" | "uniform"),
//   roughness_mm? (sand-grain height as in Colebrook's formula; 3-D wall and 1-D estimates,
//   default 0 = smooth), piping? + run_id? (the aicad.piping/1 document and run this bore was
//   extracted from: enables the fittings-aware 1-D comparison; needs one_d_fn), probe_points?
//   ([[x,y,z], ...] world mm -> probes), shells_stl_path? (writes the fluid volume as binary STL),
//   survey? (measure the bore and evaluate the 1-D estimates only; its dp is meaningless),
//   job_id? (sim_cancel registry key),
//   progress_path? ({pct,step,n_steps,stage} file). sim.progress events (phase
//   "pipe_flow_solve", iteration.metrics {dp_pa, mass_imbalance, max_density_deviation}) go to
//   the armed progress sink at every check and at least every 5 s.
// Success: {ok:true, dp_pa (static), total_loss_pa (total pressure), accuracy {rating:
//   "verified" | "approximate" | "unchecked" | "transitional" | "not_converged",
//   dp_error_pct, basis}, mean_velocity_ms, flow_m3s, reynolds, model, regime,
//   hydraulic_diameter_mm, inlet_area_mm2, outlet_area_mm2, section_area_mm2 {min, max}, path_length_mm (extensions
//   excluded), mass_imbalance, converged, steps, voxels, pressure_profile:[{s_mm,p_pa}] (gauge
//   to the outlet plane; lengthened legs show as s < 0 and s > path_length_mm),
//   darcy_estimate_pa, darcy_friction_factor, bends_detected (anything but one straight constant
//   section), dp_domain_pa? + extended_legs? {inlet_mm, outlet_mm, domain_path_length_mm},
//   one_d_estimate_pa?, cfd_over_one_d? (total_loss_pa / estimate), one_d_breakdown? {run_id,
//   friction_pa, fittings:[{id,type,K,method,dp_pa}], fittings_pa, fittings_K, friction_factor,
//   reynolds, velocity_ms, dynamic_pressure_pa, inner_dia_mm, centreline_length_mm,
//   bend_radius_mm, roughness_mm, material_roughness_mm}, probes? [{point, inside, velocity_ms,
//   p_pa}], fluid, caveats, warnings, hint, next_actions, provenance:{engine:"cpp-fv-internal",
//   voxel_mm, grid, y_plus_first_cell, inlet_profile, inlet_leg_gradient_pa_per_m, residual,
//   dp_drift, dp_swing, ...}}.
// Refusal: {ok:false, reason, hint} (never throws). Reasons: invalid_params, invalid_geometry,
//   no_geometry, mesh_not_watertight, grid_too_large, grid_too_coarse, insufficient_memory,
//   no_fluid_cells, no_inlet_cells, no_outlet_cells, inlet_outlet_overlap,
//   inlet_outlet_disconnected, pipe_too_short, openfoam_required, solver_diverged, cancelled, invalid_stl,
//   one_d_unavailable, and the 1-D model's unknown_run / invalid_piping / degenerate_run.
nlohmann::json run_pipe_flow(const std::vector<PipeFlowShell>& shells,
                             const nlohmann::json& params, PipeRunLossFn one_d_fn = nullptr);

// stl_path front end: loads the STL (mm) as one shell, then run_pipe_flow.
nlohmann::json run_pipe_flow_stl(const nlohmann::json& params, PipeRunLossFn one_d_fn = nullptr);

// Darcy friction factor: 64/Re below Re 2100, else the exact Colebrook solution (Clamond
// 2009 — same form as core/piping/solve.cpp). eD = roughness / diameter.
double darcy_friction_factor(double reynolds, double eD);

}  // namespace chudware::sim
