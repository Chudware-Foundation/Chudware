// core/sim/lbm_grid.h: nested lattice, its bookkeeping and the backend interface.
//
// The tunnel is a stack of boxes. Level 0 is the coarsest and fills the whole tunnel; each
// further level halves the cell size inside a smaller box around the body and its near wake,
// and the body lies wholly in the finest one. Every level carries two ghost layers.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "sim/lbm_kernel.h"

namespace chudware::sim {

struct LbmBox {
    int nx = 0, ny = 0, nz = 0;  // cells, ghosts not counted
    int ox = 0, oy = 0, oz = 0;  // position of cell (0,0,0), in cells of the next coarser level
};

// A fluid cell next to the body. cut[q] is where the wall crosses the link in direction q,
// as a fraction of the link length in (0, 1]; negative means the link is open.
struct LbmWallCell {
    int x = 0, y = 0, z = 0;
    std::array<float, lbmk::NQ> cut;
};

enum class LbmSide { tunnel, periodic };  // x: inlet/outlet or periodic; y, z: slip or periodic

struct LbmGrid {
    std::vector<LbmBox> level;
    LbmSide side[3] = {LbmSide::tunnel, LbmSide::tunnel, LbmSide::tunnel};
    std::vector<LbmWallCell> wall;  // finest level, sorted by (x, y, z)
    std::vector<uint8_t> solid;     // finest level, x-major, 1 inside the body; may be empty
};

struct LbmFlow {
    double u = 0.05;       // free stream, cells per step (same on every level)
    double nu = 0.01;      // viscosity on the finest level, lattice units
    double smag = 0.0;     // Smagorinsky constant (0 = no subgrid model)
    double centre[3] = {0, 0, 0};  // torque reference point, finest-level cells
};

// What a coarse step reports: averages over its finest steps, lattice units of the finest level.
struct LbmForces {
    std::array<double, 3> total{}, pressure{}, torque{};
};

// Index tables shared by both backends, all built on the host.
struct LbmLevel {
    LbmBox box;
    int NY = 0, NZ = 0;       // padded strides
    size_t cells = 0;         // padded size
    int hole[6] = {0, 0, 0, 0, 0, 0};  // x0,x1,y0,y1,z0,z1 not computed: covered by the finer level
    float omega = 1.0f, smag = 0.0f;
    struct Pair { uint32_t coarse, fine; };  // fine = the (0,0,0) child of the coarse cell
    std::vector<Pair> refine, coarsen;       // from / to the coarser level
    size_t at(int x, int y, int z) const {
        return (static_cast<size_t>(x + lbmk::GHOST) * NY + (y + lbmk::GHOST)) * NZ +
               (z + lbmk::GHOST);
    }
};
struct LbmEdge { uint32_t ghost, source; uint32_t kind; };  // kind: 1 inlet, 2 outlet, 4 flip y, 8 flip z

struct LbmTables {
    std::vector<LbmLevel> level;
    std::vector<LbmEdge> edge;      // ghost cells of level 0
    std::vector<uint32_t> wall_at;  // padded index of every wall cell
    std::vector<uint32_t> solid_at; // padded index of every solid cell
};
bool lbm_tables(const LbmGrid& g, const LbmFlow& flow, LbmTables& t, std::string& error);

class LbmBackend {
public:
    virtual ~LbmBackend() = default;
    // One step of the coarsest level (2^(levels-1) steps of the finest).
    void step(LbmForces* forces);
    // Set drho, ux, uy, uz everywhere; stresses start at zero.
    virtual void fill(const std::function<std::array<float, 4>(int level, int x, int y, int z)>& f) = 0;
    virtual void accumulate() = 0;    // add the current field to the running mean
    virtual void clear_mean() = 0;
    // drho, ux, uy, uz of the interior cells, x-major: now, or averaged since clear_mean().
    virtual void read(int level, bool mean, std::array<std::vector<float>, 4>& out) = 0;
    virtual bool healthy(std::string& why) = 0;  // finite, bounded and, on CUDA, no device error
    virtual const char* name() const = 0;

protected:
    virtual void edges() = 0;
    virtual void refine(int level) = 0;
    virtual void coarsen(int level) = 0;
    virtual void sweep(int level, int ring, bool walls) = 0;
    virtual void read_forces(int samples, LbmForces& out) = 0;
    int levels_ = 1;

private:
    void advance(int level, int ring, bool sample);
};

// Sum the nine accumulated components of every wall cell in a fixed order.
void lbm_sum_forces(const float* acc, size_t cells, int samples, LbmForces& out);

std::unique_ptr<LbmBackend> lbm_make_cpu(const LbmGrid& g, const LbmFlow& flow, std::string& error);
#ifdef CHUDWARE_WITH_CUDA
std::unique_ptr<LbmBackend> lbm_make_cuda(const LbmGrid& g, const LbmFlow& flow, std::string& error);
#endif
// backend: "auto" (CUDA when built and present, else CPU), "cpu" or "cuda". `note` says why a
// CUDA request ran on the CPU.
std::unique_ptr<LbmBackend> lbm_make(const std::string& backend, const LbmGrid& g,
                                     const LbmFlow& flow, std::string& note, std::string& error);

}  // namespace chudware::sim
