// core/sim/flow_run.h: wind tunnel for CAD geometry, in SI units.
//
// Checks the triangles, turns them into the wind frame, runs the tunnel (tunnel_run.h) and
// reports forces, moments, how well they are known and what they must not be used for. Pure
// numerics: no OCCT, no doc layer (the caller supplies the tessellated triangles).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/lbm.h"

namespace chudware {
namespace sim {

struct FlowParams {
    double velocity_ms = 10.0;  // physical inlet speed (m/s)
    double aoa_deg = 0.0;       // angle of attack (deg, pitch about Y; flow is +X, lift +Z)
    double nu_fluid = 1.5e-5;   // kinematic viscosity (air ~1.5e-5, water ~1.0e-6) m^2/s
    double rho_fluid = 1.225;   // density (air 1.225, water ~1000) kg/m^3
    int cells = 96;             // resolution: a fifth of it is the cells across the body's width
    int n_steps = 2000;         // kept for old callers, must be positive; the run ends by itself
                                // once the mean forces are known well enough
    bool fields = false;        // keep the time-averaged flow field (not cached)
    // Optional progress side-channel: writes {"pct","step","n_steps","stage"}
    // at start, approximately every second (at completed steps), and completion.
    // sim.progress events use the same pct independently of this file.
    std::string progress_path;
    // Optional cancel identity: if set, the run registers in the sim-job registry
    // (sim/sim_cancel.h) for its duration so sim_cancel(job_id) stops it at the next LBM
    // checkpoint. Empty = anonymous run (not registered, not cancellable).
    std::string job_id;
};

// X-scanline parity fill of one closed triangle shell into `mask` (OR), grid (Nx,Ny,Nz) of
// `voxel` mm cells with its origin at 0 (callers shift positions into the grid first).
// pos = flat 3*nverts, idx = flat 3*ntris. Y/Z sample cell centers; along X the default fill
// is conservative (every cell the interior span touches — the wind tunnel's solid mask),
// while center_sample=true keeps only cells whose center lies inside (an unbiased fluid
// volume for internal flow, sim/pipe_flow.h).
void voxelize_body(const std::vector<float>& pos, const std::vector<uint32_t>& idx,
                   std::vector<uint8_t>& mask, int Nx, int Ny, int Nz, double voxel,
                   bool center_sample = false);

// Load a binary or ASCII STL (mm) into a triangle soup: pos = flat 3*nverts, idx = flat
// 3*ntris sequential (no vertex dedup). False with `err` on any malformed input.
bool load_stl_soup(const std::string& path, std::vector<float>& pos,
                   std::vector<uint32_t>& idx, std::string& err);

// Wind tunnel around the given bodies. Each body is a closed triangle soup: positions = flat
// 3*nverts (mm), indices = flat 3*ntris into that body's positions. Flow along +X, lift +Z,
// side +Y; moments about the model origin in those wind axes. Writes Reynolds (on the longest
// span) through the optional pointer. Bad geometry, creeping flow, divergence, forces that never
// settle, and flows outside the proven range (`unsupported`: Reynolds number above 1000 on the
// body's width, or too few cells for it) return ok=false. Never throws.
LbmResult run_wind_tunnel(const std::vector<std::vector<float>>& body_pos,
                          const std::vector<std::vector<uint32_t>>& body_idx,
                          const FlowParams& fp, double* reynolds_out = nullptr);

// The fields that say how far a result can be trusted, shared by every JSON front end.
nlohmann::json flow_quality_json(const LbmResult& R);

// JSON front end for an STL file (the sim panel). Params, all optional except stl_path:
//   stl_path (str, mm), direction [x,y,z] (base flow axis, default [1,0,0]), speed_mps (10),
//   preset ("coarse"|"medium"|"fine"|"xfine") or cells, n_steps (see FlowParams), aoa_deg,
//   sideslip_deg, fluid {name, density_kgm3, kinematic_visc_m2s} (default air), roughness_um
//   (accepted, not modelled, said so in solver_notes), ref_area_mm2 (0 = frontal), solver
//   ("lbm" only; "openfoam" returns unsupported_solver), job_id, progress_path, overlay (bool,
//   true; false skips the spatial overlay).
// The flow direction (base + AoA + sideslip) is turned onto the tunnel's +X.
//
// Returns drag_n, lift_n, side_n, cd, cl, ld, reynolds, areas, flow_quality_json(), notes,
// cp_min/cp_max/vmax_mps, scalar_fields and overlay_aicm: surface pressure coefficient and
// speed, streamlines and a mid-span slice of the time-averaged flow. Failures return
// {"ok": false, "error", "code", "message"}; never throws.
nlohmann::json run_flow_stl(const nlohmann::json& params);

}  // namespace sim
}  // namespace chudware
