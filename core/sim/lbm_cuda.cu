// core/sim/lbm_cuda.cu: CUDA backend of the wind tunnel. Every cell operation comes from
// lbm_kernel.h, which the CPU backend uses too, and the build turns off fused multiply-add,
// so both backends give the same numbers. This file only moves data and launches kernels.
#include "sim/lbm.h"
#include "sim/lbm_grid.h"

#include <cuda_runtime.h>

#include <algorithm>
#include <cmath>
#include <new>

namespace chudware::sim {
using namespace lbmk;

namespace {

// One level as the kernels see it: state (NM values) and outgoing populations (NQ values).
struct View {
    float *s, *f;
    int nx, ny, nz, NY, NZ;
    int hole[6];
    float omega, smag;
    size_t n;
    __device__ size_t at(int x, int y, int z) const {
        return (static_cast<size_t>(x + GHOST) * NY + (y + GHOST)) * NZ + (z + GHOST);
    }
    // Cells of the level grown by `ring`, minus the covered region shrunk by `margin`.
    __device__ bool active(int x, int y, int z, int ring, int margin) const {
        if (x < -ring || y < -ring || z < -ring || x >= nx + ring || y >= ny + ring || z >= nz + ring)
            return false;
        return !(x >= hole[0] + margin && x < hole[1] - margin && y >= hole[2] + margin &&
                 y < hole[3] - margin && z >= hole[4] + margin && z < hole[5] - margin);
    }
};
struct Root {
    __device__ __forceinline__ float operator()(float x) const { return sqrtf(x); }
};

#define CELL_INDEX (static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x)

__global__ void scatter_kernel(View v, int ring) {
    const size_t i = CELL_INDEX;
    if (i >= v.n) return;
    const int z = int(i % v.NZ) - GHOST, y = int(i / v.NZ % v.NY) - GHOST,
              x = int(i / (size_t(v.NZ) * v.NY)) - GHOST;
    if (!v.active(x, y, z, ring + 1, 1)) return;
    float s[NM], f[NQ];
    for (int k = 0; k < NM; ++k) s[k] = v.s[k * v.n + i];
    outgoing(s, v.omega, v.smag, Root{}, f);
    for (int q = 0; q < NQ; ++q) v.f[q * v.n + i] = f[q];
}

__global__ void gather_kernel(View v, int ring) {
    const size_t i = CELL_INDEX;
    if (i >= v.n) return;
    const int z = int(i % v.NZ) - GHOST, y = int(i / v.NZ % v.NY) - GHOST,
              x = int(i / (size_t(v.NZ) * v.NY)) - GHOST;
    if (!v.active(x, y, z, ring, 0)) return;
    float s[NM], f[NQ];
    for (int q = 0; q < NQ; ++q) f[q] = v.f[q * v.n + v.at(x - cx(q), y - cy(q), z - cz(q))];
    incoming(f, s);
    for (int k = 0; k < NM; ++k) v.s[k * v.n + i] = s[k];
}

struct WallView {
    const float* cut;       // NQ per cell
    const uint32_t* at;
    const float* pos;       // 3 per cell, from the torque reference point
    const float* drho;      // before this step
    float* acc;             // 9 per cell
    int n;
};
__global__ void wall_state_kernel(View v, WallView w, float* drho) {
    const size_t i = CELL_INDEX;
    if (i < size_t(w.n)) drho[i] = v.s[w.at[i]];
}
__global__ void wall_kernel(View v, WallView w, bool sample) {
    const size_t i = CELL_INDEX;
    if (i >= size_t(w.n)) return;
    const size_t c = w.at[i];
    float s[NM], f[NQ];
    auto at = [&](int dx, int dy, int dz, int q) {
        return v.f[q * v.n + c + (static_cast<long long>(dx) * v.NY + dy) * v.NZ + dz];
    };
    wall_populations(w.cut + i * NQ, w.pos + i * 3, w.drho[i], at, f, sample ? w.acc + i * 9 : nullptr);
    incoming(f, s);
    for (int k = 0; k < NM; ++k) v.s[k * v.n + c] = s[k];
}
__global__ void solid_kernel(View v, const uint32_t* at, int count) {
    const size_t i = CELL_INDEX;
    if (i >= size_t(count)) return;
    for (int k = 0; k < NM; ++k) v.s[k * v.n + at[i]] = 0.0f;
}
__global__ void edge_kernel(View v, const LbmEdge* e, int count, float u0) {
    const size_t i = CELL_INDEX;
    if (i < size_t(count)) edge_cell(v.s, v.n, e[i], u0);
}
__global__ void refine_kernel(View c, View f, const LbmLevel::Pair* p, int count, float shear) {
    const size_t i = CELL_INDEX;
    if (i < size_t(count))
        refine_cell(c.s, c.n, c.NY, c.NZ, f.s, f.n, f.NY, f.NZ, p[i].coarse, p[i].fine, shear);
}
__global__ void coarsen_kernel(View f, View c, const LbmLevel::Pair* p, int count, float shear) {
    const size_t i = CELL_INDEX;
    if (i < size_t(count))
        coarsen_cell(f.s, f.n, f.NY, f.NZ, c.s, c.n, p[i].coarse, p[i].fine, shear);
}
__global__ void add_kernel(float* mean, const float* s, size_t count) {
    const size_t i = CELL_INDEX;
    if (i < count) mean[i] += s[i];
}
__global__ void check_kernel(View v, int* bad) {
    const size_t i = CELL_INDEX;
    if (i >= v.n) return;
    const int z = int(i % v.NZ) - GHOST, y = int(i / v.NZ % v.NY) - GHOST,
              x = int(i / (size_t(v.NZ) * v.NY)) - GHOST;
    if (!v.active(x, y, z, 0, 0)) return;
    bool ok = fabsf(v.s[i]) < 0.9f;
    for (int k = 1; k < 4; ++k) ok = ok && fabsf(v.s[k * v.n + i]) < 1.0f;
    if (!ok) atomicExch(bad, 1);
}

template <class T>
struct Device {
    T* p = nullptr;
    ~Device() { if (p) cudaFree(p); }
    bool make(size_t n) { return n == 0 || cudaMalloc(&p, n * sizeof(T)) == cudaSuccess; }
    bool put(const std::vector<T>& v) {
        return make(v.size()) && (v.empty() || cudaMemcpy(p, v.data(), v.size() * sizeof(T),
                                                          cudaMemcpyHostToDevice) == cudaSuccess);
    }
};

class CudaBackend final : public LbmBackend {
    static constexpr int kBlock = 128;
    static unsigned blocks(size_t n) { return static_cast<unsigned>((n + kBlock - 1) / kBlock); }
    struct Data {
        Device<float> s, f, mean;
        Device<LbmLevel::Pair> refine, coarsen;
        View v{};
    };

public:
    bool init(const LbmGrid& g, const LbmFlow& flow, std::string& error) {
        int devices = 0;
        if (cudaGetDeviceCount(&devices) != cudaSuccess || devices < 1) { error = "no CUDA device"; return false; }
        if (!lbm_tables(g, flow, t_, error)) return false;
        levels_ = static_cast<int>(t_.level.size());
        u0_ = static_cast<float>(flow.u);
        size_t need = 0, free_bytes = 0, total = 0;
        for (const LbmLevel& L : t_.level) need += L.cells * (NM + NQ + 4) * sizeof(float);
        // Leave room for the desktop that shares this card.
        if (cudaMemGetInfo(&free_bytes, &total) != cudaSuccess || need > free_bytes / 4 * 3) {
            error = "not enough free CUDA memory for this lattice";
            return false;
        }
        data_ = std::vector<Data>(levels_);
        bool ok = true;
        for (int l = 0; l < levels_ && ok; ++l) {
            const LbmLevel& L = t_.level[l];
            Data& D = data_[l];
            ok = D.s.make(L.cells * NM) && D.f.make(L.cells * NQ) && D.mean.make(L.cells * 4) &&
                 D.refine.put(L.refine) && D.coarsen.put(L.coarsen);
            D.v = {D.s.p, D.f.p, L.box.nx, L.box.ny, L.box.nz, L.NY, L.NZ, {}, L.omega, L.smag, L.cells};
            std::copy(L.hole, L.hole + 6, D.v.hole);
        }
        std::vector<float> cut, pos;
        for (const LbmWallCell& w : g.wall) {
            cut.insert(cut.end(), w.cut.begin(), w.cut.end());
            pos.push_back(float(w.x - flow.centre[0]));
            pos.push_back(float(w.y - flow.centre[1]));
            pos.push_back(float(w.z - flow.centre[2]));
        }
        host_acc_.assign(g.wall.size() * 9, 0.0f);
        ok = ok && edge_.put(t_.edge) && cut_.put(cut) && pos_.put(pos) && wall_at_.put(t_.wall_at) &&
             solid_at_.put(t_.solid_at) && acc_.put(host_acc_) && drho_.make(g.wall.size()) && bad_.make(1);
        if (!ok) { error = "CUDA allocation failed for this lattice"; return false; }
        wall_ = {cut_.p, wall_at_.p, pos_.p, drho_.p, acc_.p, static_cast<int>(g.wall.size())};
        fill([&](int, int, int, int) { return std::array<float, 4>{0.0f, u0_, 0.0f, 0.0f}; });
        clear_mean();
        if (cudaGetLastError() != cudaSuccess) { error = "CUDA initialization failed"; return false; }
        return true;
    }
    void fill(const std::function<std::array<float, 4>(int, int, int, int)>& fn) override {
        for (int l = 0; l < levels_; ++l) {
            const LbmLevel& L = t_.level[l];
            std::vector<float> h(L.cells * NM, 0.0f);
            for (int x = -GHOST; x < L.box.nx + GHOST; ++x)
                for (int y = -GHOST; y < L.box.ny + GHOST; ++y)
                    for (int z = -GHOST; z < L.box.nz + GHOST; ++z) {
                        const auto v = fn(l, x, y, z);
                        for (int k = 0; k < 4; ++k) h[k * L.cells + L.at(x, y, z)] = v[k];
                    }
            check(cudaMemcpy(data_[l].s.p, h.data(), h.size() * sizeof(float), cudaMemcpyHostToDevice));
        }
        clear_solid();
    }
    void accumulate() override {
        for (int l = 0; l < levels_; ++l) {
            const size_t n = t_.level[l].cells * 4;
            add_kernel<<<blocks(n), kBlock>>>(data_[l].mean.p, data_[l].s.p, n);
        }
        ++samples_;
    }
    void clear_mean() override {
        for (int l = 0; l < levels_; ++l)
            check(cudaMemset(data_[l].mean.p, 0, t_.level[l].cells * 4 * sizeof(float)));
        samples_ = 0;
    }
    void read(int level, bool mean, std::array<std::vector<float>, 4>& out) override {
        const LbmLevel& L = t_.level[level];
        const bool m = mean && samples_ > 0;
        const float scale = m ? 1.0f / samples_ : 1.0f;
        std::vector<float> h(L.cells);
        for (int k = 0; k < 4; ++k) {
            const float* src = (m ? data_[level].mean.p : data_[level].s.p) + k * L.cells;
            check(cudaMemcpy(h.data(), src, L.cells * sizeof(float), cudaMemcpyDeviceToHost));
            out[k].resize(size_t(L.box.nx) * L.box.ny * L.box.nz);
            size_t i = 0;
            for (int x = 0; x < L.box.nx; ++x)
                for (int y = 0; y < L.box.ny; ++y)
                    for (int z = 0; z < L.box.nz; ++z) out[k][i++] = scale * h[L.at(x, y, z)];
        }
    }
    bool healthy(std::string& why) override {
        int bad = 0;
        check(cudaMemset(bad_.p, 0, sizeof(int)));
        for (const Data& D : data_) check_kernel<<<blocks(D.v.n), kBlock>>>(D.v, bad_.p);
        check(cudaMemcpy(&bad, bad_.p, sizeof(int), cudaMemcpyDeviceToHost));
        check(cudaGetLastError());
        if (error_ != cudaSuccess) { why = std::string("CUDA error: ") + cudaGetErrorString(error_); return false; }
        if (bad) { why = "the flow field became unbounded"; return false; }
        return true;
    }
    const char* name() const override { return "cuda"; }

protected:
    void edges() override {
        const int n = static_cast<int>(t_.edge.size());
        edge_kernel<<<blocks(n), kBlock>>>(data_[0].v, edge_.p, n, u0_);
    }
    void refine(int l) override {
        const int n = static_cast<int>(t_.level[l].refine.size());
        refine_kernel<<<blocks(n), kBlock>>>(data_[l - 1].v, data_[l].v, data_[l].refine.p, n,
                                             0.5f * t_.level[l - 1].omega / t_.level[l].omega);
    }
    void coarsen(int l) override {
        const int n = static_cast<int>(t_.level[l].coarsen.size());
        coarsen_kernel<<<blocks(n), kBlock>>>(data_[l].v, data_[l - 1].v, data_[l].coarsen.p, n,
                                              2.0f * t_.level[l].omega / t_.level[l - 1].omega);
    }
    void sweep(int l, int ring, bool sample) override {
        const View& v = data_[l].v;
        const bool walls = l + 1 == levels_ && wall_.n > 0;
        if (walls) wall_state_kernel<<<blocks(wall_.n), kBlock>>>(v, wall_, drho_.p);
        scatter_kernel<<<blocks(v.n), kBlock>>>(v, ring);
        gather_kernel<<<blocks(v.n), kBlock>>>(v, ring);
        if (walls) wall_kernel<<<blocks(wall_.n), kBlock>>>(v, wall_, sample);
        if (l + 1 == levels_) clear_solid();
    }
    void read_forces(int samples, LbmForces& out) override {
        const size_t bytes = host_acc_.size() * sizeof(float);
        if (bytes) {
            check(cudaMemcpy(host_acc_.data(), acc_.p, bytes, cudaMemcpyDeviceToHost));
            check(cudaMemset(acc_.p, 0, bytes));
        }
        lbm_sum_forces(host_acc_.data(), host_acc_.size() / 9, samples, out);
    }

private:
    void clear_solid() {
        const int n = static_cast<int>(t_.solid_at.size());
        if (n) solid_kernel<<<blocks(n), kBlock>>>(data_.back().v, solid_at_.p, n);
    }
    void check(cudaError_t e) { if (error_ == cudaSuccess) error_ = e; }

    LbmTables t_;
    float u0_ = 0.05f;
    std::vector<Data> data_;
    Device<LbmEdge> edge_;
    Device<float> cut_, pos_, drho_, acc_;
    Device<uint32_t> wall_at_, solid_at_;
    Device<int> bad_;
    WallView wall_{};
    std::vector<float> host_acc_;
    int samples_ = 0;
    cudaError_t error_ = cudaSuccess;
};

}  // namespace

bool lbm_cuda_available() {
    int devices = 0;
    return cudaGetDeviceCount(&devices) == cudaSuccess && devices > 0;
}

std::unique_ptr<LbmBackend> lbm_make_cuda(const LbmGrid& g, const LbmFlow& flow, std::string& error) {
    try {
        auto b = std::make_unique<CudaBackend>();
        if (!b->init(g, flow, error)) return nullptr;
        return b;
    } catch (const std::bad_alloc&) {
        error = "not enough host memory to prepare the CUDA lattice";
        return nullptr;
    }
}

}  // namespace chudware::sim
