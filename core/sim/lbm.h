// core/sim/lbm.h: the wind-tunnel result, and the lattice on a plain voxel mask.
//
// The solver itself is lbm_grid.h (nested lattice, CPU and CUDA) over lbm_kernel.h (the
// physics). Real parts go through tunnel_run.h, which cuts the lattice with the true surface
// and picks grid, averaging time and error estimate. lbm_run() below is the bare lattice on
// one uniform grid with a caller-made mask, for the sim_lbm call, tests and timing.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace chudware::sim {

struct LbmParams {
    double u_lat = 0.05;     // lattice inlet speed, at most 0.1
    double tau0 = 1.0;       // relaxation time: viscosity = (tau0 - 1/2)/3 lattice units
    double voxel_mm = 1.0;   // voxel pitch (mm), for the frontal area
    double dx_m = 1.0e-3;    // voxel pitch (m)
    double dt_s = 1.0e-6;    // physical timestep (s)
    double rho_air = 1.225;  // density of the fluid (kg/m^3)
    // "auto" (CUDA if built and present, else CPU), "cpu" or "cuda". Empty string = honour
    // CHUDWARE_LBM_BACKEND, else "auto".
    std::string backend;
};

// Time-averaged flow on one level of the nested grid. Fields are x-major, over the tunnel axes
// (x downstream, y along lift, z along side); inside the body and where a finer level covers
// this one the values are zero or meaningless, so read the finest level that holds a point.
struct FlowField {
    std::array<int, 3> n{};
    double pitch_mm = 0.0;
    std::array<double, 3> corner_mm{};  // low corner of cell (0,0,0)
    std::vector<float> ux, uy, uz;      // divided by the free-stream speed
    std::vector<float> cp;              // pressure coefficient
};

struct LbmResult {
    int nx = 0, ny = 0, nz = 0;  // lbm_run: the grid. Wind tunnel: its finest level.
    std::vector<float> ux, uy, uz, rho;  // lbm_run only: lattice units, zero density = solid
    double cd = 0.0;             // on the frontal area
    double drag_n = 0.0;
    double lift_n = 0.0;
    double side_n = 0.0;
    double frontal_area_mm2 = 0.0;
    int steps_run = 0;
    bool diverged = false;
    // lbm_run: drift between the two half-window mean drag forces, and both that and the mass
    // balance under their limits. Wind tunnel: 95% sampling error of the mean forces as a
    // fraction of the drag, and that under its limit.
    double residual = -1.0;
    bool converged = false;
    double mass_imbalance = -1.0;  // inlet against outlet mass flux, fraction; -1 = unknown
    double voxel_mm = 0.0;         // (finest) grid pitch
    double ref_length_mm = 0.0;    // longest part span, used for the reported Reynolds number
    double min_feature_mm = 0.0;   // smallest side of the part's bounding box
    int min_feature_voxels = 0;
    std::string warning;
    std::string backend;           // "cpu" | "cuda"
    std::string backend_fallback;  // why a CUDA request ran on the CPU
    bool ok = false;
    std::string error;

    // Wind tunnel only.
    double drag_pressure_n = 0.0;            // the part of the drag that is pressure
    std::array<double, 3> moment_nm{};       // about the model origin, wind axes (x downstream, z lift)
    double drag_rms_n = 0.0, lift_rms_n = 0.0;  // unsteadiness about the mean
    double width_mm = 0.0;                   // body size across the stream that sets the wake
    double reynolds_width = 0.0;             // Reynolds number on that width
    double cells_across = 0.0;               // finest cells over that width
    double averaged_widths = 0.0;            // averaging time, in widths travelled by the stream
    double sampling_error_pct = 0.0;         // of the mean drag, 95%
    double grid_change_pct = 0.0;            // drag against a run on 1.5 times larger cells
    // This run's own error of lift and side force: 95% sampling error, and the difference
    // from the run on 1.5 times larger cells. Errors against references are not in here.
    double lift_sampling_n = 0.0, lift_grid_change_n = 0.0;
    double side_sampling_n = 0.0, side_grid_change_n = 0.0;
    bool unsupported = false;                // outside the proven range: refused, not run
    double drag_error_pct = 0.0;             // expected drag error
    std::vector<FlowField> field;            // coarsest level first
};

// Uniform lattice around a voxel mask for at most n_steps; stops early once the force window
// settles and mass flux balances. Inlet at x = 0, outlet at the far end, free-slip sides, and
// a wall half way along every link into a solid cell.
//   solid : flat (nx,ny,nz) x-major, non-zero = solid.
// Never throws; a bad mask or parameter returns ok=false with an error string.
// `on_progress(step, n_steps)` is invoked at the start, about every second, and at the end.
// `should_cancel()` is polled at every tenth step; when true the run returns ok=false, error
// "cancelled by sim_cancel at step ...", and the completed step count in steps_run.
LbmResult lbm_run(const std::vector<uint8_t>& solid, int nx, int ny, int nz,
                  const LbmParams& p, int n_steps,
                  const std::function<void(int, int)>& on_progress = {},
                  const std::function<bool()>& should_cancel = {});

// The backend a caller asked for: its own choice, else CHUDWARE_LBM_BACKEND, else "auto".
// Empty when the name is not one of auto, cpu, cuda.
std::string lbm_backend_choice(const std::string& asked);

// True when this build was compiled with CHUDWARE_WITH_CUDA and a CUDA device is present.
bool lbm_cuda_available();

}  // namespace chudware::sim
