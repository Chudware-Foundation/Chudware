// core/sim/tunnel_run.h: a closed body in, time-averaged forces with an error estimate out.
//
// Picks the nested grid (tunnel_grid.h), runs the lattice (lbm_grid.h) at the real Reynolds
// number until the mean forces are known well enough, and repeats the run on coarser cells to
// see how much the grid matters. Flows it is not proven for are refused before running.
#pragma once

#include <array>
#include <functional>
#include <string>
#include <vector>

#include "sim/lbm.h"
#include "sim/tunnel_grid.h"

namespace chudware::sim {

struct TunnelInput {
    // Nine coordinates per triangle, mm; flow along +x, lift along +y, side along +z.
    std::vector<double> tri;
    double velocity_ms = 10.0;
    double nu = 1.5e-5;       // m^2/s
    double cells_across = 19; // finest cells over the body's width across the stream
    bool compare_grids = true;
    bool fields = false;      // keep the time-averaged flow field
    std::string backend;      // see LbmParams::backend
    std::function<void(int, int)> on_progress;
    std::function<bool()> should_cancel;
};

// Everything measured on one grid. Forces are in units of (1/2 rho U^2), so they read as mm^2,
// and moments, about the tunnel origin, as mm^3.
struct TunnelRun {
    std::array<double, 3> force{}, pressure{}, moment{};
    std::array<double, 3> rms{};
    double sampling = 0.0;   // 95% error of the worst mean force component, fraction of the drag
    double drag_sampling = 0.0;
    std::array<double, 3> force_sampling{};  // 95% error of each mean force component, in its units
    double averaged = 0.0;   // widths travelled while averaging
    bool converged = false;
    int steps = 0;
    TunnelGrid grid;
    double cells_across = 0.0;
    double u = 0.0;          // lattice speed used
};

struct TunnelResult {
    bool ok = false, diverged = false;
    bool unsupported = false;  // outside the proven range, refused before running
    std::string error, note;
    TunnelRun fine;
    double grid_change = 0.0;  // drag against the coarser grid, fraction
    std::array<double, 3> grid_difference{};  // each force component against the coarser grid
    double width_mm = 0.0, reynolds_width = 0.0;
    double drag_error = 0.0;   // expected, fraction
    std::vector<FlowField> field;
    std::string backend, backend_fallback;
};

TunnelResult tunnel_run(const TunnelInput& in);

}  // namespace chudware::sim
