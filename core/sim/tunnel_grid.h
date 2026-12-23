// core/sim/tunnel_grid.h: triangles in, nested lattice out (see lbm_grid.h).
//
// The wall is not turned into cubes. Every link between two cell centres is intersected with
// the real triangles, so the solver sees where the surface is to a fraction of a cell, thin
// plates included. Fluid is whatever the tunnel can reach without crossing a triangle, which
// also handles overlapping bodies, reversed facets and sealed cavities.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "sim/lbm_grid.h"

namespace chudware::sim {

struct TunnelSpec {
    double voxel_mm = 1.0;   // finest cell
    double size_mm = 1.0;    // body size across the stream: every distance below is a multiple
    double near = 0.35;      // finest box beyond the body, upstream and sideways
    double wake = 1.0;       // finest box behind the body
    double upstream = 7.0, side = 7.0, downstream = 13.0;  // tunnel walls from the body
    double coarsest = 1.0 / 3.0;  // largest cell allowed in the outer box
    double max_cells = 6.0e7;
};

struct TunnelGrid {
    LbmGrid grid;
    std::vector<double> pitch_mm;                    // per level
    std::vector<std::array<double, 3>> corner_mm;    // per level: low corner of cell (0,0,0)
    double cells = 0;       // all levels
    double work = 0;        // cell updates per finest step
    double frontal_mm2 = 0; // silhouette seen along the flow (x), overlaps counted once
    double plan_mm2 = 0;    // silhouette seen along the lift axis (y)
    double wetted_mm2 = 0;  // area of all facets
    std::array<double, 3> lo{}, hi{};
};

// tri: nine coordinates per triangle, mm, flow along +x, lift along +y.
bool tunnel_grid(const std::vector<double>& tri, const TunnelSpec& spec, TunnelGrid& out,
                 std::string& error);

// Just the cell count and work for a pitch, without building anything.
bool tunnel_size(const std::array<double, 3>& lo, const std::array<double, 3>& hi,
                 const TunnelSpec& spec, TunnelGrid& out, std::string& error);

// Area of the union of the triangles projected along `axis`.
double silhouette_mm2(const std::vector<double>& tri, int axis);

}  // namespace chudware::sim
