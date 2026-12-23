// core/sim/lbm.cpp: see lbm.h. The uniform-mask front end of the lattice.
#include "sim/lbm.h"

#include "prof/phases.h"
#include "sim/lbm_grid.h"
#include "util/resource_governor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <new>

namespace chudware::sim {
using namespace lbmk;

std::string lbm_backend_choice(const std::string& asked) {
    std::string want = asked;
    if (want.empty())
        if (const char* e = std::getenv("CHUDWARE_LBM_BACKEND")) want = e;
    if (want.empty()) want = "auto";
    for (char& c : want) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return want == "auto" || want == "cpu" || want == "cuda" ? want : std::string();
}

LbmResult lbm_run(const std::vector<uint8_t>& solid, int nx, int ny, int nz,
                  const LbmParams& p, int n_steps,
                  const std::function<void(int, int)>& on_progress,
                  const std::function<bool()>& should_cancel) {
    using Clock = std::chrono::steady_clock;
    LbmResult R;
    R.nx = nx;
    R.ny = ny;
    R.nz = nz;
    try {
        auto positive = [](double v) { return std::isfinite(v) && v > 0.0; };
        if (nx < 3 || ny < 3 || nz < 3) { R.error = "lbm_run: grid dims must each be >= 3"; return R; }
        if (double(nx) * ny * nz > double(std::numeric_limits<int32_t>::max())) {
            R.error = "lbm_run: grid is too large";
            return R;
        }
        const size_t cells = static_cast<size_t>(nx) * ny * nz;
        if (solid.size() != cells) { R.error = "lbm_run: solid mask size mismatch"; return R; }
        if (n_steps <= 0) { R.error = "lbm_run: n_steps must be positive"; return R; }
        if (!positive(p.u_lat) || p.u_lat > 0.1) {
            R.error = "lbm_run: u_lat must be finite and in (0, 0.1]";
            return R;
        }
        if (!std::isfinite(p.tau0) || p.tau0 <= 0.5 || p.tau0 > 2.0) {
            R.error = "lbm_run: tau0 must be finite and in (0.5, 2.0]";
            return R;
        }
        if (!positive(p.voxel_mm) || !positive(p.dx_m) || !positive(p.dt_s) || !positive(p.rho_air)) {
            R.error = "lbm_run: voxel_mm, dx_m, dt_s, and rho_air must be finite and positive";
            return R;
        }
        if (std::all_of(solid.begin(), solid.end(), [](uint8_t v) { return v != 0; })) {
            R.error = "lbm_run: solid mask contains no fluid cells";
            return R;
        }
        const std::string want = lbm_backend_choice(p.backend);
        if (want.empty()) { R.error = "lbm_run: backend must be 'auto', 'cpu', or 'cuda'"; return R; }

        chudware::prof::phases::StudyScope study("lbm");
        const auto t_init = Clock::now();
        LbmGrid grid;
        grid.level.push_back({nx, ny, nz, 0, 0, 0});
        grid.solid = solid;
        auto at = [&](int x, int y, int z) { return (static_cast<size_t>(x) * ny + y) * nz + z; };
        double frontal = 0.0;
        for (int y = 0; y < ny; ++y)
            for (int z = 0; z < nz; ++z)
                for (int x = 0; x < nx; ++x)
                    if (solid[at(x, y, z)]) { frontal += 1.0; break; }
        for (int x = 0; x < nx; ++x)
            for (int y = 0; y < ny; ++y)
                for (int z = 0; z < nz; ++z) {
                    if (solid[at(x, y, z)]) continue;
                    LbmWallCell w;
                    w.x = x; w.y = y; w.z = z;
                    w.cut.fill(-1.0f);
                    bool touches = false;
                    for (int q = 0; q < NQ; ++q) {
                        const int u = x + cx(q), v = y + cy(q), s = z + cz(q);
                        if (u < 0 || v < 0 || s < 0 || u >= nx || v >= ny || s >= nz) continue;
                        if (solid[at(u, v, s)]) { w.cut[q] = 0.5f; touches = true; }
                    }
                    if (touches) grid.wall.push_back(w);
                }
        LbmFlow flow;
        flow.u = p.u_lat;
        flow.nu = (p.tau0 - 0.5) / 3.0;
        flow.smag = 0.1;  // the caller may ask for any viscosity: keep fast flows stable
        std::unique_ptr<LbmBackend> lattice = lbm_make(want, grid, flow, R.backend_fallback, R.error);
        if (!lattice) return R;
        R.backend = lattice->name();
        chudware::prof::phases::add(
            "init", std::chrono::duration<double, std::milli>(Clock::now() - t_init).count());

        if (on_progress) on_progress(0, n_steps);
        auto last_progress = Clock::now();
        std::array<std::vector<float>, 4> m;
        auto imbalance = [&] {
            lattice->read(0, false, m);
            double in = 0.0, out = 0.0;
            for (int y = 0; y < ny; ++y)
                for (int z = 0; z < nz; ++z) {
                    const size_t a = at(0, y, z), b = at(nx - 1, y, z);
                    if (!solid[a]) in += (1.0 + m[0][a]) * m[1][a];
                    if (!solid[b]) out += (1.0 + m[0][b]) * m[1][b];
                }
            return std::abs(in - out) / std::max({std::abs(in), std::abs(out), 1e-30});
        };
        // A checkpoint every tenth step; the force is judged over a window of them.
        const size_t window = std::max(5, (std::max(50, n_steps / 5) + 9) / 10);
        std::vector<std::array<double, 3>> history;
        std::array<double, 3> mean{};
        double drift = std::numeric_limits<double>::infinity();
        double sampling_ms = 0.0;
        bool settled = false;
        int step = 0;
        const auto t_loop = Clock::now();
        while (step < n_steps && !settled) {
            ++step;
            const bool checkpoint = step % 10 == 0 || step == n_steps;
            LbmForces F;
            lattice->step(checkpoint ? &F : nullptr);
            if (checkpoint) {
                const auto t = Clock::now();
                history.push_back(F.total);
                if (history.size() > window) history.erase(history.begin());
                mean = {};
                for (const auto& h : history)
                    for (int k = 0; k < 3; ++k) mean[k] += h[k] / history.size();
                const size_t half = history.size() / 2;
                if (half >= 2) {
                    double early = 0.0, late = 0.0;
                    for (size_t i = 0; i < half; ++i) {
                        early += history[i][0] / half;
                        late += history[history.size() - half + i][0] / half;
                    }
                    drift = std::abs(late - early) / std::max(std::abs(mean[0]), 1e-30);
                }
                sampling_ms += std::chrono::duration<double, std::milli>(Clock::now() - t).count();
                R.steps_run = step;
                if (should_cancel && should_cancel()) {
                    R.error = "cancelled by sim_cancel at step " + std::to_string(step) + " of " +
                              std::to_string(n_steps);
                    return R;
                }
                if (chudware::governor::low_memory_now()) {
                    R.error = "CFD run stopped at step " + std::to_string(step) +
                              ": host memory critically low (governor); close other applications "
                              "and re-run";
                    return R;
                }
            }
            const auto now = Clock::now();
            if (on_progress && (step == n_steps ||
                                std::chrono::duration<double>(now - last_progress).count() >= 1.0)) {
                on_progress(step, n_steps);
                last_progress = now;
            }
            settled = checkpoint && history.size() >= window && step > n_steps / 5 && drift < 0.01 &&
                      (grid.wall.empty() || mean[0] > 0.0) && imbalance() < 0.02;
        }
        chudware::prof::phases::add(
            "loop", std::chrono::duration<double, std::milli>(Clock::now() - t_loop).count(),
            static_cast<unsigned long long>(step));
        chudware::prof::phases::add("convergence", sampling_ms,
                                    static_cast<unsigned long long>(history.size()));
        chudware::prof::phases::PhaseScope output("output");
        std::string why;
        if (!lattice->healthy(why)) {
            R.diverged = true;
            R.residual = 1.0;
            R.error = "lbm_run: " + why;
            return R;
        }
        R.mass_imbalance = imbalance();
        // Lattice force to newtons: density * dx^4 / dt^2.
        const double newton = p.rho_air * std::pow(p.dx_m, 4.0) / (p.dt_s * p.dt_s);
        R.drag_n = mean[0] * newton;
        R.lift_n = mean[1] * newton;
        R.side_n = mean[2] * newton;
        R.frontal_area_mm2 = frontal * p.voxel_mm * p.voxel_mm;
        const double speed = p.u_lat * p.dx_m / p.dt_s;
        const double q_area = 0.5 * p.rho_air * speed * speed * R.frontal_area_mm2 * 1e-6;
        R.cd = q_area > 0.0 ? R.drag_n / q_area : 0.0;
        // A short diagnostic run can end before there are enough samples to judge the force:
        // a valid result, just not a converged one.
        const bool judged = history.size() >= window && std::isfinite(drift);
        R.residual = judged ? drift : 1.0;
        R.converged = settled || (judged && drift < 0.01 && R.mass_imbalance < 0.02);
        for (size_t i = 0; i < cells; ++i) m[0][i] = solid[i] ? 0.0f : 1.0f + m[0][i];
        R.rho = std::move(m[0]);
        R.ux = std::move(m[1]);
        R.uy = std::move(m[2]);
        R.uz = std::move(m[3]);
        if (on_progress && step < n_steps) on_progress(n_steps, n_steps);
        R.ok = true;
        return R;
    } catch (const std::bad_alloc&) {
        R.error = "lbm_run: allocation failed for requested lattice";
    } catch (const std::exception& e) {
        R.error = std::string("lbm_run: solver failed: ") + e.what();
    }
    return R;
}

#ifndef CHUDWARE_WITH_CUDA
bool lbm_cuda_available() { return false; }
#endif

}  // namespace chudware::sim
