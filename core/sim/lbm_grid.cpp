// core/sim/lbm_grid.cpp: see lbm_grid.h. Tables shared by both backends, and the CPU backend.
#include "sim/lbm_grid.h"

#include "sim/lbm_rows.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif
#ifdef _MSC_VER
#include <immintrin.h>
#include <intrin.h>
#endif

namespace chudware::sim {
using namespace lbmk;

void LbmBackend::step(LbmForces* forces) {
    advance(0, 0, forces != nullptr);
    if (forces) read_forces(1 << (levels_ - 1), *forces);
}

void LbmBackend::advance(int level, int ring, bool sample) {
    const bool finest = level + 1 == levels_;
    if (level == 0) edges();
    if (!finest) refine(level + 1);
    sweep(level, ring, sample && finest);
    if (!finest) {
        advance(level + 1, 1, sample);
        advance(level + 1, 0, sample);
        coarsen(level + 1);
    }
}

void lbm_sum_forces(const float* acc, size_t cells, int samples, LbmForces& out) {
    double sum[9] = {};
    for (size_t i = 0; i < cells; ++i)
        for (int k = 0; k < 9; ++k) sum[k] += acc[i * 9 + k];
    for (int k = 0; k < 3; ++k) {
        out.total[k] = sum[k] / samples;
        out.pressure[k] = sum[3 + k] / samples;
        out.torque[k] = sum[6 + k] / samples;
    }
}

bool lbm_tables(const LbmGrid& g, const LbmFlow& flow, LbmTables& t, std::string& error) {
    const int n = static_cast<int>(g.level.size());
    if (n < 1) { error = "lattice has no levels"; return false; }
    if (!(flow.nu > 0.0) || !(flow.u > 0.0) || flow.u > 0.15 || !(flow.smag >= 0.0)) {
        error = "lattice speed must be in (0, 0.15], viscosity positive, Cs non-negative";
        return false;
    }
    t.level.resize(n);
    for (int l = n - 1; l >= 0; --l) {
        LbmLevel& L = t.level[l];
        L.box = g.level[l];
        const LbmBox& b = L.box;
        if (b.nx < 3 || b.ny < 3 || b.nz < 3) { error = "every lattice level needs 3 cells per axis"; return false; }
        L.NY = b.ny + 2 * GHOST;
        L.NZ = (b.nz + 2 * GHOST + 7) / 8 * 8;
        const double cells = double(b.nx + 2 * GHOST) * L.NY * L.NZ;
        if (cells >= double(std::numeric_limits<int32_t>::max())) { error = "lattice level is too large"; return false; }
        L.cells = static_cast<size_t>(cells);
        const double nu = std::ldexp(flow.nu, l - (n - 1));
        L.omega = static_cast<float>(1.0 / (3.0 * nu + 0.5));
        // (Cs*dx)^2 in the cells of this level.
        L.smag = static_cast<float>(flow.smag * flow.smag);
    }
    for (int l = 1; l < n; ++l) {
        LbmLevel &C = t.level[l - 1], &F = t.level[l];
        const LbmBox &b = F.box, &c = C.box;
        const int m[3] = {b.nx / 2, b.ny / 2, b.nz / 2}, o[3] = {b.ox, b.oy, b.oz};
        const int cn[3] = {c.nx, c.ny, c.nz};
        if (b.nx % 2 || b.ny % 2 || b.nz % 2) { error = "a refined level needs an even cell count"; return false; }
        for (int a = 0; a < 3; ++a)
            if (o[a] < 3 || o[a] + m[a] > cn[a] - 3 || m[a] < 6) {
                error = "a refined level must lie 3 cells inside the coarser one";
                return false;
            }
        for (int a = 0; a < 3; ++a) { C.hole[2 * a] = o[a] + 1; C.hole[2 * a + 1] = o[a] + m[a] - 1; }
        for (int x = -1; x <= m[0]; ++x)
            for (int y = -1; y <= m[1]; ++y)
                for (int z = -1; z <= m[2]; ++z) {
                    const int depth = std::min({x, y, z, m[0] - 1 - x, m[1] - 1 - y, m[2] - 1 - z});
                    const LbmLevel::Pair p{static_cast<uint32_t>(C.at(o[0] + x, o[1] + y, o[2] + z)),
                                           static_cast<uint32_t>(F.at(2 * x, 2 * y, 2 * z))};
                    // The two solutions overlap by one coarse cell (depth 0): both compute it.
                    if (depth < 0) F.refine.push_back(p);
                    else if (depth == 1) F.coarsen.push_back(p);
                }
    }
    // Ghosts of the outer box.
    const LbmLevel& L0 = t.level[0];
    const LbmBox& b0 = L0.box;
    for (int x = -1; x <= b0.nx; ++x)
        for (int y = -1; y <= b0.ny; ++y)
            for (int z = -1; z <= b0.nz; ++z) {
                if (x >= 0 && x < b0.nx && y >= 0 && y < b0.ny && z >= 0 && z < b0.nz) continue;
                uint32_t kind = 0;
                int s[3] = {x, y, z};
                const int dims[3] = {b0.nx, b0.ny, b0.nz};
                for (int a = 0; a < 3; ++a) {
                    if (s[a] >= 0 && s[a] < dims[a]) continue;
                    const bool low = s[a] < 0;
                    if (g.side[a] == LbmSide::periodic) { s[a] = low ? dims[a] - 1 : 0; continue; }
                    s[a] = low ? 0 : dims[a] - 1;
                    kind |= a == 0 ? (low ? 1u : 2u) : (a == 1 ? 4u : 8u);
                }
                t.edge.push_back({static_cast<uint32_t>(L0.at(x, y, z)),
                                  static_cast<uint32_t>(L0.at(s[0], s[1], s[2])), kind});
            }
    const LbmLevel& F = t.level[n - 1];
    for (const LbmWallCell& w : g.wall) {
        if (w.x < 0 || w.y < 0 || w.z < 0 || w.x >= F.box.nx || w.y >= F.box.ny || w.z >= F.box.nz) {
            error = "wall cell outside the finest level";
            return false;
        }
        const uint32_t i = static_cast<uint32_t>(F.at(w.x, w.y, w.z));
        if (!t.wall_at.empty() && t.wall_at.back() >= i) { error = "wall cells are not sorted"; return false; }
        t.wall_at.push_back(i);
    }
    if (!g.solid.empty()) {
        if (g.solid.size() != size_t(F.box.nx) * F.box.ny * F.box.nz) { error = "solid mask size mismatch"; return false; }
        size_t i = 0;
        for (int x = 0; x < F.box.nx; ++x)
            for (int y = 0; y < F.box.ny; ++y)
                for (int z = 0; z < F.box.nz; ++z, ++i)
                    if (g.solid[i]) t.solid_at.push_back(static_cast<uint32_t>(F.at(x, y, z)));
    }
    return true;
}

namespace {

// Static, disjoint slabs. OpenMP builds avoid queue allocations; others use the shared pool.
template <class Body>
void slabs_for(int count, int threads, const Body& body) {
    const int n = std::min(count, threads);
    auto slab = [&](int s) { body(int(int64_t(count) * s / n), int(int64_t(count) * (s + 1) / n), s); };
    if (n <= 1) { if (count > 0) body(0, count, 0); return; }
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static, 1) num_threads(n)
    for (int s = 0; s < n; ++s) slab(s);
#else
    chudware::pool::shared().parallel_for(n, slab);
#endif
}

bool cpu_has_avx2() {
    if (!lbm_avx2::built()) return false;
#if defined(_MSC_VER) && defined(_M_X64)
    int r[4];
    __cpuidex(r, 1, 0);
    if (!(r[2] & (1 << 27)) || (_xgetbv(0) & 6) != 6) return false;
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 5)) != 0;
#elif defined(__x86_64__)
    return __builtin_cpu_supports("avx2");
#else
    return false;
#endif
}

class CpuBackend final : public LbmBackend {
public:
    bool init(const LbmGrid& g, const LbmFlow& flow, std::string& error) {
        if (!lbm_tables(g, flow, t_, error)) return false;
        levels_ = static_cast<int>(t_.level.size());
        flow_ = flow;
        u0_ = static_cast<float>(flow.u);
        wall_ = g.wall;
        acc_.assign(wall_.size() * 9, 0.0f);
        size_t cells = 0;
        data_.resize(levels_);
        for (int l = 0; l < levels_; ++l) {
            const size_t n = t_.level[l].cells;
            cells += n;
            data_[l].now.assign(n * NM, 0.0f);
            data_[l].next.assign(n * NM, 0.0f);
        }
        // Wall and solid cells of every (x, y) row of the finest level.
        const LbmLevel& F = t_.level.back();
        rows_wall_.assign(size_t(F.box.nx) * F.box.ny + 1, 0);
        for (const auto& w : wall_) ++rows_wall_[size_t(w.x) * F.box.ny + w.y + 1];
        for (size_t i = 1; i < rows_wall_.size(); ++i) rows_wall_[i] += rows_wall_[i - 1];
        threads_ = 1;
        if (cells >= 64 * 1024 && !chudware::pool::shared().in_worker()) {
            const auto plan = chudware::governor::plan_for(uint64_t(cells) * 96, "lbm", 0);
            threads_ = std::max(1, std::min(plan.workers, 12));
            if (const char* e = std::getenv("CHUDWARE_LBM_THREADS")) {
                const int asked = std::atoi(e);
                if (asked >= 1) threads_ = std::min(threads_, asked);
            }
#ifndef CHUDWARE_HAVE_OPENMP
            threads_ = std::min(threads_, chudware::pool::shared().max_workers());
#endif
        }
        scratch_.resize(threads_);
        const bool fast = cpu_has_avx2();
        scatter_ = fast ? lbm_avx2::scatter_row : lbm_base::scatter_row;
        gather_ = fast ? lbm_avx2::gather_row : lbm_base::gather_row;
        fill([&](int, int, int, int) { return std::array<float, 4>{0.0f, u0_, 0.0f, 0.0f}; });
        return true;
    }

    void fill(const std::function<std::array<float, 4>(int, int, int, int)>& f) override {
        for (int l = 0; l < levels_; ++l) {
            const LbmLevel& L = t_.level[l];
            Data& D = data_[l];
            std::fill(D.now.begin(), D.now.end(), 0.0f);
            const LbmBox& b = L.box;
            for (int x = -GHOST; x < b.nx + GHOST; ++x)
                for (int y = -GHOST; y < b.ny + GHOST; ++y)
                    for (int z = -GHOST; z < b.nz + GHOST; ++z) {
                        const auto v = f(l, x, y, z);
                        const size_t i = L.at(x, y, z);
                        for (int k = 0; k < 4; ++k) D.now[k * L.cells + i] = v[k];
                    }
        }
        clear_solid(data_.back().now);
    }

    void accumulate() override {
        for (int l = 0; l < levels_; ++l) {
            Data& D = data_[l];
            const size_t n = t_.level[l].cells * 4;
            if (D.mean.size() != n) D.mean.assign(n, 0.0f);
            slabs_for(4 * 16, threads_, [&](int a, int b, int) {
                for (size_t i = n * a / 64; i < n * b / 64; ++i) D.mean[i] += D.now[i];
            });
        }
        ++samples_;
    }
    void clear_mean() override {
        for (Data& D : data_) std::fill(D.mean.begin(), D.mean.end(), 0.0f);
        samples_ = 0;
    }
    void read(int level, bool mean, std::array<std::vector<float>, 4>& out) override {
        const LbmLevel& L = t_.level[level];
        const Data& D = data_[level];
        const bool m = mean && samples_ > 0;
        const float* p = m ? D.mean.data() : D.now.data();
        const float s = m ? 1.0f / samples_ : 1.0f;
        for (int k = 0; k < 4; ++k) {
            out[k].resize(size_t(L.box.nx) * L.box.ny * L.box.nz);
            size_t i = 0;
            for (int x = 0; x < L.box.nx; ++x)
                for (int y = 0; y < L.box.ny; ++y)
                    for (int z = 0; z < L.box.nz; ++z) out[k][i++] = s * p[k * L.cells + L.at(x, y, z)];
        }
    }
    bool healthy(std::string& why) override {
        for (int l = 0; l < levels_; ++l) {
            const LbmLevel& L = t_.level[l];
            const float* p = data_[l].now.data();
            for (int x = 0; x < L.box.nx; ++x)
                for (int y = 0; y < L.box.ny; ++y)
                    for (int z = 0; z < L.box.nz; ++z) {
                        const size_t i = L.at(x, y, z);
                        if (inside_hole(L, x, y, z)) continue;
                        bool ok = std::abs(p[i]) < 0.9f;
                        for (int k = 1; k < 4; ++k) ok = ok && std::abs(p[k * L.cells + i]) < 1.0f;
                        if (!ok) { why = "the flow field became unbounded"; return false; }
                    }
        }
        return true;
    }
    const char* name() const override { return "cpu"; }

protected:
    void edges() override {
        const size_t n = t_.level[0].cells;
        float* s = data_[0].now.data();
        for (const LbmEdge& e : t_.edge) edge_cell(s, n, e, u0_);
    }
    void refine(int l) override {
        const LbmLevel &C = t_.level[l - 1], &F = t_.level[l];
        const float shear = 0.5f * C.omega / F.omega;
        slabs_for(int(F.refine.size()), threads_, [&](int a, int b, int) {
            for (int i = a; i < b; ++i)
                refine_cell(data_[l - 1].now.data(), C.cells, C.NY, C.NZ, data_[l].now.data(),
                            F.cells, F.NY, F.NZ, F.refine[i].coarse, F.refine[i].fine, shear);
        });
    }
    void coarsen(int l) override {
        const LbmLevel &C = t_.level[l - 1], &F = t_.level[l];
        const float shear = 2.0f * F.omega / C.omega;
        slabs_for(int(F.coarsen.size()), threads_, [&](int a, int b, int) {
            for (int i = a; i < b; ++i)
                coarsen_cell(data_[l].now.data(), F.cells, F.NY, F.NZ, data_[l - 1].now.data(),
                             C.cells, F.coarsen[i].coarse, F.coarsen[i].fine, shear);
        });
    }

    void sweep(int l, int ring, bool sample) override {
        const LbmLevel& L = t_.level[l];
        const bool finest = l + 1 == levels_;
        const LbmBox& b = L.box;
        const float* now = data_[l].now.data();
        float* next = data_[l].next.data();
        const size_t plane = size_t(L.NY) * L.NZ;
        slabs_for(b.nx + 2 * ring, threads_, [&](int first, int last, int thread) {
            std::vector<float>& buf = scratch_[thread];
            buf.resize(std::max(buf.size(), plane * NQ * 3));
            // Outgoing populations of planes x-1, x, x+1 live in a rolling window.
            auto pop = [&](int x, int q) { return buf.data() + (size_t((x + 30) % 3) * NQ + q) * plane; };
            auto scatter = [&](int x) {
                for (int y = -ring - 1; y < b.ny + ring + 1; ++y)
                    spans(L, x, y, 1, ring + 1, [&](int z0, int z1) {
                        const float* s[NM];
                        float* f[NQ];
                        const size_t i = L.at(x, y, z0);
                        const size_t j = size_t(y + GHOST) * L.NZ + (z0 + GHOST);
                        for (int k = 0; k < NM; ++k) s[k] = now + k * L.cells + i;
                        for (int q = 0; q < NQ; ++q) f[q] = pop(x, q) + j;
                        scatter_(s, f, z1 - z0, L.omega, L.smag);
                    });
            };
            const int x0 = first - ring, x1 = last - ring;
            scatter(x0 - 1);
            scatter(x0);
            for (int x = x0; x < x1; ++x) {
                scatter(x + 1);
                for (int y = -ring; y < b.ny + ring; ++y) {
                    spans(L, x, y, 0, ring, [&](int z0, int z1) {
                        const float* f[NQ];
                        float* s[NM];
                        const size_t i = L.at(x, y, z0);
                        for (int q = 0; q < NQ; ++q)
                            f[q] = pop(x - cx(q), q) + size_t(y - cy(q) + GHOST) * L.NZ + (z0 - cz(q) + GHOST);
                        for (int k = 0; k < NM; ++k) s[k] = next + k * L.cells + i;
                        gather_(f, s, z1 - z0);
                    });
                    if (!finest || x < 0 || y < 0 || x >= b.nx || y >= b.ny) continue;
                    const size_t r = size_t(x) * b.ny + y;
                    for (uint32_t w = rows_wall_[r]; w < rows_wall_[r + 1]; ++w)
                        wall_cell(L, wall_[w], pop, next, sample ? &acc_[size_t(w) * 9] : nullptr);
                }
            }
        });
        data_[l].now.swap(data_[l].next);
        if (finest) clear_solid(data_[l].now);
    }
    void read_forces(int samples, LbmForces& out) override {
        lbm_sum_forces(acc_.data(), wall_.size(), samples, out);
        std::fill(acc_.begin(), acc_.end(), 0.0f);
    }

private:
    struct Data { std::vector<float> now, next, mean; };

    static bool inside_hole(const LbmLevel& L, int x, int y, int z) {
        const int* h = L.hole;
        return x >= h[0] && x < h[1] && y >= h[2] && y < h[3] && z >= h[4] && z < h[5];
    }
    // The z ranges of row (x, y) that need computing: all of it, or the parts either side of
    // the region the finer level covers (that region shrunk by `margin`).
    template <class Fn>
    static void spans(const LbmLevel& L, int x, int y, int margin, int ring, const Fn& fn) {
        const int* h = L.hole;
        const int z0 = -ring, z1 = L.box.nz + ring;
        if (x >= h[0] + margin && x < h[1] - margin && y >= h[2] + margin && y < h[3] - margin &&
            h[5] - margin > h[4] + margin) {
            fn(z0, h[4] + margin);
            fn(h[5] - margin, z1);
        } else {
            fn(z0, z1);
        }
    }
    void clear_solid(std::vector<float>& s) const {
        const size_t n = t_.level.back().cells;
        for (int k = 0; k < NM; ++k)
            for (uint32_t i : t_.solid_at) s[k * n + i] = 0.0f;
    }
    template <class Pop>
    void wall_cell(const LbmLevel& L, const LbmWallCell& w, const Pop& pop, float* next, float* acc) const {
        auto at = [&](int x, int y, int z, int q) {
            return pop(x, q)[size_t(y + GHOST) * L.NZ + (z + GHOST)];
        };
        const float pos[3] = {float(w.x - flow_.centre[0]), float(w.y - flow_.centre[1]),
                              float(w.z - flow_.centre[2])};
        const size_t i = L.at(w.x, w.y, w.z);
        float f[NQ], s[NM];
        wall_populations(w.cut.data(), pos, data_.back().now[i],
                         [&](int dx, int dy, int dz, int q) { return at(w.x + dx, w.y + dy, w.z + dz, q); },
                         f, acc);
        incoming(f, s);
        for (int k = 0; k < NM; ++k) next[k * L.cells + i] = s[k];
    }

    LbmTables t_;
    LbmFlow flow_;
    float u0_ = 0.05f;
    std::vector<Data> data_;
    std::vector<LbmWallCell> wall_;
    std::vector<uint32_t> rows_wall_;
    std::vector<float> acc_;
    std::vector<std::vector<float>> scratch_;
    int threads_ = 1;
    int samples_ = 0;
    decltype(&lbm_base::scatter_row) scatter_ = nullptr;
    decltype(&lbm_base::gather_row) gather_ = nullptr;
};

}  // namespace

std::unique_ptr<LbmBackend> lbm_make_cpu(const LbmGrid& g, const LbmFlow& flow, std::string& error) {
    auto b = std::make_unique<CpuBackend>();
    if (!b->init(g, flow, error)) return nullptr;
    return b;
}

std::unique_ptr<LbmBackend> lbm_make(const std::string& backend, const LbmGrid& g,
                                     const LbmFlow& flow, std::string& note, std::string& error) {
    if (backend != "cpu") {
#ifdef CHUDWARE_WITH_CUDA
        std::string why;
        if (auto b = lbm_make_cuda(g, flow, why)) return b;
        note = why;
#else
        if (backend == "cuda") note = "CUDA not built into this libchudware (CHUDWARE_WITH_CUDA=OFF)";
#endif
    }
    return lbm_make_cpu(g, flow, error);
}

}  // namespace chudware::sim
