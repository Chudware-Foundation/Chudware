// core/sim/pipe_fv.h — steady incompressible flow solver behind sim_run_pipe_flow.
//
// Finite volumes on a Cartesian grid whose cells are cut by the true wall surface: the open
// area of every face, the volume and centroid of every cell and the wall area it holds come
// from the mesh, so there are no staircase walls. Cells left with little volume are merged
// into a neighbour. Collocated velocity and pressure (Rhie-Chow), second-order linear-upwind
// convection, SIMPLEC with a multigrid-preconditioned pressure solve.
//   laminar:   no-slip walls at their true distance;
//   turbulent: Spalart-Allmaras (1992) eddy viscosity and a law-of-the-wall drag with
//              Colebrook-White roughness, u+ = ln(y+ / (1 + 0.3 ks+)) / 0.41 + 5.2.
// Lengths are in cells and velocities in units of the mean inlet velocity throughout.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

namespace chudware::sim::pipefv {

struct V3 {
    double x = 0.0, y = 0.0, z = 0.0;
};
inline V3 operator+(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(const V3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline double dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(const V3& a, const V3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double norm(const V3& a) { return std::sqrt(dot(a, a)); }
inline double comp(const V3& a, int k) { return k == 0 ? a.x : (k == 1 ? a.y : a.z); }

struct Grid {
    int nx = 0, ny = 0, nz = 0;
    double v = 1.0;  // cell size, mm
    V3 o;            // origin corner, mm
    size_t size() const { return (size_t)nx * ny * nz; }
    size_t at(int x, int y, int z) const { return ((size_t)x * ny + y) * nz + z; }
    void coords(size_t c, int& x, int& y, int& z) const {
        z = (int)(c % (size_t)nz);
        y = (int)((c / (size_t)nz) % (size_t)ny);
        x = (int)(c / ((size_t)ny * nz));
    }
    V3 center(size_t c) const {
        int x, y, z;
        coords(c, x, y, z);
        return {o.x + (x + 0.5) * v, o.y + (y + 0.5) * v, o.z + (z + 0.5) * v};
    }
    // Neighbour cell index (c + dir), or SIZE_MAX outside the grid.
    size_t step(size_t c, int dx, int dy, int dz) const {
        int x, y, z;
        coords(c, x, y, z);
        x += dx;
        y += dy;
        z += dz;
        if (x < 0 || y < 0 || z < 0 || x >= nx || y >= ny || z >= nz) return SIZE_MAX;
        return at(x, y, z);
    }
};

using Tri = std::vector<uint32_t>;
struct Shell {
    const std::vector<float>* pos;  // mm, local frame
    const Tri* idx;
};

// The cut-cell mesh, in cell units with the grid origin at 0. A control volume is one grid
// cell or a few merged ones; `cv_of` maps grid cells to them.
struct Mesh {
    struct Face {        // interior face between control volumes, normal +axis from a to b
        int32_t a, b;    // boundary faces: b = -1 and `sign` gives the outward direction
        int8_t axis;
        int8_t sign;
        double area;
        V3 x;            // centroid of the open part
    };
    std::vector<double> vol;
    std::vector<V3> x;                 // centroids
    std::vector<int32_t> cell;         // master grid cell
    std::vector<int32_t> cv_of;        // per grid cell, -1 = none
    std::vector<Face> face;            // interior faces, then inlet, then outlet
    size_t n_interior = 0, n_inlet = 0, n_outlet = 0;
    std::vector<int32_t> cf_start, cf;  // faces of each control volume (CSR)
    std::vector<V3> wall_vec;           // wall area vector (out of the fluid), closes each volume
    std::vector<double> wall_area;      // true wetted area held by the volume
    std::vector<V3> wall_n;             // unit normal into the fluid at the closest wall point
    std::vector<double> y;              // centroid to closest wall
    std::vector<V3> foot;               // closest wall point
    size_t cells() const { return vol.size(); }
};

// What the caller decided about each grid cell. A face between a Keep cell and an Inlet or
// Outlet cell is an open end; any other face of a Keep cell to a cell not kept is closed.
enum CellKind : uint8_t { kDrop = 0, kKeep = 1, kInlet = 2, kOutlet = 3 };

// Fraction of each grid cell inside the shells (0..1) plus everything needed to build a mesh.
struct CutGrid {
    std::vector<float> phi;        // signed distance at grid corners, cells (+ inside), capped
    std::vector<float> fraction;   // open volume per grid cell
};
CutGrid cut_grid(const Grid& g, const std::vector<Shell>& shells);
// Open area between cell c and its neighbour one step down `axis` (0 = closed).
double open_face(const Grid& g, const CutGrid& cut, size_t c, int axis);
Mesh build_mesh(const Grid& g, const std::vector<Shell>& shells, const CutGrid& cut,
                const std::vector<uint8_t>& kind);

struct Config {
    bool turbulent = false;
    double nu = 1.0;             // 1 / Re_cell: kinematic viscosity / (mean velocity * cell)
    double ks = 0.0;             // sand-grain roughness, cells
    double radius = 1.0;         // half the hydraulic diameter, cells (initial eddy viscosity)
    double f_guess = 0.02;       // Darcy friction factor for the initial field
    int max_iterations = 2000;
    double tol = 1e-3;           // steadiness of the inlet-to-outlet pressure drop
    int threads = 1;
    // Developed inflow: per inlet face, the control volume at the same place in the section
    // some way downstream whose profile is fed back (-1 = keep the given profile).
    std::vector<int32_t> recycle;
    std::vector<double> inlet_u;  // per inlet face: velocity normal to it; flux-normalized
    double inlet_flux = 1.0;      // total inflow (cells^2 * mean velocity)
};

struct Result {
    enum class Stop { Converged, Iterations, Cancelled, LowMemory, Diverged } stop = Stop::Iterations;
    int iterations = 0;
    double dp = 0.0, dp_drift = 0.0, dp_swing = 0.0;  // drop, its change and spread at the end
    double residual = 1.0;  // momentum residual / momentum flux
    double continuity = 0.0;
    std::vector<V3> u;
    std::vector<double> p, nut, u_tau;  // u_tau per control volume with a wall
    std::vector<V3> grad_p;
    std::vector<std::array<V3, 3>> grad_u;  // of u, v, w
    std::vector<double> flux;           // per face, along its +axis (boundary: outward)
    double yplus_mean = 0.0, yplus_min = 0.0, yplus_max = 0.0;
};
Result solve(const Mesh& m, const Grid& g, const Config& cfg, std::vector<V3> u0,
             std::vector<double> p0,
             const std::function<bool()>& should_cancel,
             const std::function<void(int, double, double)>& on_iteration);

// Potential between the openings (0 at the inlet, 1 at the outlet, no flux through walls), and
// its gradient. Its level sets are the cross-sections of a straight or evenly curved pipe.
struct Potential {
    std::vector<double> value;
    std::vector<V3> grad;
};
Potential path_potential(const Mesh& m, const Grid& g, int threads);

// u_tau from the wall-parallel speed `u` at distance `y` (Spalding's profile with roughness).
double wall_friction_velocity(double u, double y, double nu, double ks, double guess);

}  // namespace chudware::sim::pipefv
