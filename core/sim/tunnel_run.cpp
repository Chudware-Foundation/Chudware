// core/sim/tunnel_run.cpp: see tunnel_run.h.
#include "sim/tunnel_run.h"

#include "prof/phases.h"
#include "util/resource_governor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace chudware::sim {
namespace {

constexpr double kSpeed = 0.1;           // lattice speed; 0.05 gave the same drag at twice the cost
constexpr double kMaxNu = 0.17;          // lattice viscosity: slower stream instead at low Re
constexpr double kMinReynolds = 0.5;     // on the width: below it the tunnel walls are felt
constexpr double kMaxReynolds = 1000.0;  // on the width
// Largest drag error against published values inside those limits, rounded up. It was 0.10 until
// tunnel_study holdout found 11.8% on a round-ended rod (docs/reference/WIND_TUNNEL.md).
constexpr double kModelError = 0.15;
constexpr double kMaxUpdates = 2.5e10;   // cell updates of one run: minutes on a desktop CPU
constexpr double kMinAcross = 4.0;
constexpr double kCoarser = 1.5;
constexpr double kBin = 15.0;            // averaging bin, widths travelled
constexpr double kLongest = 300.0;       // stop averaging here, widths travelled
constexpr double kWanted = 0.025, kAccepted = 0.08;  // 95% sampling error of the forces

// 97.5% point of Student's t.
double student(int dof) {
    static const double t[] = {12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36, 2.31, 2.26, 2.23,
                               2.20, 2.18, 2.16, 2.14, 2.13, 2.12, 2.11, 2.10, 2.09, 2.09};
    return dof < 1 ? t[0] : t[std::min(dof, 20) - 1];
}

// A number of 1000 or more to three digits, as people write it: 199600 -> "200,000".
std::string grouped(double value) {
    const double unit = std::pow(10.0, std::floor(std::log10(value)) - 2.0);
    char text[330];
    std::snprintf(text, sizeof text, "%.0f", std::round(value / unit) * unit);
    std::string s = text;
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), ",");
    return s;
}

struct Plan {
    TunnelSpec spec;
    TunnelGrid size;
    double u = 0.0, across = 0.0;
    double updates = 0.0;
};

// Grid and lattice speed for `across` cells over the width, coarsened until it fits.
bool make_plan(const std::array<double, 3>& lo, const std::array<double, 3>& hi, double width,
               double side, double reynolds, double across, Plan& p, std::string& error) {
    const uint64_t budget = chudware::governor::budget_bytes();
    for (;; across /= 1.1) {
        p.across = across;
        p.spec = {};
        p.spec.size_mm = width;
        p.spec.voxel_mm = width / across;
        // Few cells across still get three levels: two would fill the tunnel with small cells.
        p.spec.coarsest = std::max(p.spec.coarsest, 4.0 / across);
        // The tunnel walls keep clear of the frontal area, the fine boxes follow the width.
        const double far = std::max(1.0, side / width);
        p.spec.upstream *= far;
        p.spec.side *= far;
        p.spec.downstream *= far;
        const bool built = tunnel_size(lo, hi, p.spec, p.size, error);
        p.u = std::min(kSpeed, kMaxNu * reynolds / across);
        p.updates = p.size.work * across / p.u * 100.0;
        // Two states of ten floats, a mean of four, and the tables of the finest level.
        const double bytes = p.size.cells * 130.0;
        if (built && p.updates <= kMaxUpdates &&
            (budget == UINT64_MAX || bytes <= static_cast<double>(budget)))
            return true;
        if (across / 1.1 < kMinAcross) {
            if (built)
                error = "the part is too large for its thickness across the stream: this machine cannot "
                        "put " + std::to_string(static_cast<int>(kMinAcross)) + " cells over that thickness";
            return false;
        }
    }
}

// Mean and unsteadiness of the forces, in bins of kBin widths.
struct Averager {
    std::vector<std::array<double, 9>> bin;
    std::array<double, 9> open{}, total{};
    std::array<double, 3> square{};
    int in_open = 0, samples = 0, per_bin = 1;
    void add(const std::array<double, 9>& v) {
        for (int k = 0; k < 9; ++k) { open[k] += v[k]; total[k] += v[k]; }
        for (int k = 0; k < 3; ++k) square[k] += v[k] * v[k];
        ++samples;
        if (++in_open < per_bin) return;
        for (double& o : open) o /= in_open;
        bin.push_back(open);
        open = {};
        in_open = 0;
    }
    double mean(int k) const { return samples ? total[k] / samples : 0.0; }
    // 95% half width of the mean of component k from the scatter of the bins.
    double error(int k) const {
        const int n = static_cast<int>(bin.size());
        if (n < 3) return 1e30;
        double m = 0.0, s = 0.0;
        for (const auto& b : bin) m += b[k] / n;
        for (const auto& b : bin) s += (b[k] - m) * (b[k] - m);
        return student(n - 1) * std::sqrt(s / (n - 1) / n);
    }
};

struct Progress {
    const TunnelInput& in;
    double start, share;  // part of the whole job this run covers
    std::chrono::steady_clock::time_point last = {};
    void at(double fraction, bool force = false) {
        if (!in.on_progress) return;
        const auto now = std::chrono::steady_clock::now();
        if (!force && std::chrono::duration<double>(now - last).count() < 1.0) return;
        last = now;
        in.on_progress(static_cast<int>(1000.0 * (start + share * std::min(1.0, fraction))), 1000);
    }
};

bool run_once(const TunnelInput& in, const Plan& plan, double width, double reynolds, bool fields,
              Progress progress, TunnelRun& run, TunnelResult& out) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    if (!tunnel_grid(in.tri, plan.spec, run.grid, out.error)) return false;
    chudware::prof::phases::add("voxelize",
                                std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    chudware::prof::phases::StudyScope study("lbm");
    const auto t1 = Clock::now();
    const TunnelGrid& g = run.grid;
    const double h = g.pitch_mm.back();
    LbmFlow flow;
    flow.u = run.u = plan.u;
    run.cells_across = plan.across;
    flow.nu = plan.u * plan.across / reynolds;
    for (int a = 0; a < 3; ++a)
        flow.centre[a] = (0.5 * (g.lo[a] + g.hi[a]) - g.corner_mm.back()[a]) / h - 0.5;
    const std::string want = lbm_backend_choice(in.backend);
    if (want.empty()) { out.error = "backend must be 'auto', 'cpu', or 'cuda'"; return false; }
    out.backend_fallback.clear();
    std::unique_ptr<LbmBackend> lattice = lbm_make(want, g.grid, flow, out.backend_fallback, out.error);
    if (!lattice) return false;
    out.backend = lattice->name();
    chudware::prof::phases::add("init",
                                std::chrono::duration<double, std::milli>(Clock::now() - t1).count());

    // Time is counted in widths travelled by the stream.
    const int substeps = 1 << (g.grid.level.size() - 1);
    const double dt = substeps * plan.u / plan.across;
    const double warm = 20.0 + 1.5 * (g.hi[0] - g.lo[0]) / width;
    const double to_area = 2.0 * h * h / (plan.u * plan.u);
    const int check_every = std::max(1, static_cast<int>(2.0 / dt));
    const int field_every = std::max(1, static_cast<int>(0.1 / dt));
    Averager avg;
    avg.per_bin = std::max(1, static_cast<int>(kBin / dt));
    // A steady flow is recognised by looking back one short window.
    const int look = std::max(4, static_cast<int>(5.0 / dt));
    std::vector<std::array<double, 3>> recent(look);
    std::string why;
    bool steady = false, enough = false;
    double t = 0.0;
    double sampling_ms = 0.0;
    int n = 0;
    const auto t2 = Clock::now();
    while (!enough) {
        LbmForces F;
        lattice->step(&F);
        ++n;
        t = n * dt;
        run.steps = n * substeps;
        std::array<double, 9> v;
        for (int k = 0; k < 3; ++k) {
            v[k] = F.total[k] * to_area;
            v[3 + k] = F.pressure[k] * to_area;
            v[6 + k] = F.torque[k] * to_area * h;
        }
        recent[n % look] = {v[0], v[1], v[2]};
        if (t > warm) {
            avg.add(v);
            if (fields && avg.samples % field_every == 0) lattice->accumulate();
        }
        if (n % check_every) continue;
        const auto t3 = Clock::now();
        if (in.should_cancel && in.should_cancel()) {
            out.error = "cancelled by sim_cancel at step " + std::to_string(run.steps);
            return false;
        }
        if (chudware::governor::low_memory_now()) {
            out.error = "CFD run stopped: host memory critically low (governor); close other "
                        "applications and re-run";
            return false;
        }
        if (!lattice->healthy(why)) {
            out.diverged = true;
            out.error = "flow solve diverged: " + why;
            return false;
        }
        if (t > warm && avg.samples >= look) {
            double low[3] = {1e300, 1e300, 1e300}, high[3] = {-1e300, -1e300, -1e300}, spread = 0.0;
            for (const auto& r : recent)
                for (int k = 0; k < 3; ++k) { low[k] = std::min(low[k], r[k]); high[k] = std::max(high[k], r[k]); }
            for (int k = 0; k < 3; ++k) spread = std::max(spread, high[k] - low[k]);
            steady = spread < 0.002 * std::abs(avg.mean(0));
            double worst = 0.0;
            for (int k = 0; k < 3; ++k) worst = std::max(worst, avg.error(k));
            enough = steady || (avg.bin.size() >= 5 && worst < kWanted * std::abs(avg.mean(0))) ||
                     t > warm + kLongest;
        }
        sampling_ms += std::chrono::duration<double, std::milli>(Clock::now() - t3).count();
        // Most runs finish between 60 and 150 widths: show time against that.
        progress.at(1.0 - std::exp(-t / 60.0));
    }
    chudware::prof::phases::add("loop",
                                std::chrono::duration<double, std::milli>(Clock::now() - t2).count(),
                                static_cast<unsigned long long>(run.steps));
    chudware::prof::phases::add("convergence", sampling_ms,
                                static_cast<unsigned long long>(n / check_every));
    chudware::prof::phases::PhaseScope output("output");
    std::array<double, 9> m;
    for (int k = 0; k < 9; ++k) m[k] = avg.mean(k);
    if (steady) {  // the last window, free of what is left of the start-up
        for (int k = 0; k < 3; ++k) {
            m[k] = 0.0;
            for (const auto& r : recent) m[k] += r[k] / look;
        }
    }
    const double drag = std::max(std::abs(m[0]), 1e-30);
    for (int k = 0; k < 3; ++k) {
        run.force[k] = m[k];
        run.pressure[k] = m[3 + k];
        run.moment[k] = m[6 + k];
        run.rms[k] = steady ? 0.0 : std::sqrt(std::max(0.0, avg.square[k] / avg.samples - avg.mean(k) * avg.mean(k)));
        // A steady run ends once no component moves by more than this share of the drag.
        run.force_sampling[k] = steady ? 0.002 * drag : avg.error(k);
        run.sampling = std::max(run.sampling, run.force_sampling[k] / drag);
    }
    run.drag_sampling = steady ? 0.002 : avg.error(0) / drag;
    // From the body's centre to the tunnel origin.
    const double c[3] = {0.5 * (g.lo[0] + g.hi[0]), 0.5 * (g.lo[1] + g.hi[1]), 0.5 * (g.lo[2] + g.hi[2])};
    for (int k = 0; k < 3; ++k) {
        const int a = (k + 1) % 3, b = (k + 2) % 3;
        run.moment[k] += c[a] * m[b] - c[b] * m[a];
    }
    run.averaged = t - warm;
    run.converged = run.sampling <= kAccepted;
    if (!fields) return true;
    if (steady) lattice->clear_mean();
    for (size_t l = 0; l < g.grid.level.size(); ++l) {
        FlowField f;
        const LbmBox& b = g.grid.level[l];
        f.n = {b.nx, b.ny, b.nz};
        f.pitch_mm = g.pitch_mm[l];
        f.corner_mm = g.corner_mm[l];
        std::array<std::vector<float>, 4> r;
        lattice->read(static_cast<int>(l), !steady, r);
        const float iu = static_cast<float>(1.0 / plan.u);
        const float ip = static_cast<float>(2.0 / (3.0 * plan.u * plan.u));
        for (float& x : r[0]) x *= ip;
        for (int k = 1; k < 4; ++k) for (float& x : r[k]) x *= iu;
        f.cp = std::move(r[0]);
        f.ux = std::move(r[1]);
        f.uy = std::move(r[2]);
        f.uz = std::move(r[3]);
        out.field.push_back(std::move(f));
    }
    return true;
}

}  // namespace

TunnelResult tunnel_run(const TunnelInput& in) {
    TunnelResult out;
    if (in.tri.empty() || in.tri.size() % 9) { out.error = "no triangles"; return out; }
    std::array<double, 3> lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (size_t i = 0; i < in.tri.size(); ++i) {
        lo[i % 3] = std::min(lo[i % 3], in.tri[i]);
        hi[i % 3] = std::max(hi[i % 3], in.tri[i]);
    }
    const double frontal = silhouette_mm2(in.tri, 0);
    const double span = std::max(hi[1] - lo[1], hi[2] - lo[2]);
    if (!(frontal > 0.0) || !(span > 0.0)) { out.error = "the part has no frontal area"; return out; }
    // The wake scales with the narrow side of the outline: the diameter of a long cylinder
    // across the stream, the thickness of a wing.
    const double side = std::sqrt(frontal);
    const double width = out.width_mm = std::min(side, frontal / span);
    const double reynolds = out.reynolds_width = in.velocity_ms * width * 1e-3 / in.nu;
    if (!(reynolds >= kMinReynolds)) {
        char buf[200];
        std::snprintf(buf, sizeof buf,
                      "Reynolds number %.3g on the part's %.3g mm width is creeping flow, below the %.1f this "
                      "tunnel is good for", reynolds, width, kMinReynolds);
        out.error = buf;
        return out;
    }
    // Proven only while the wake is laminar or barely unsteady. Beyond that blunt bodies were up
    // to 31% off, spheres up to 20% and wings useless, without improving steadily on finer grids.
    // Numbers: docs/reference/WIND_TUNNEL.md.
    if (reynolds > kMaxReynolds) {
        out.unsupported = true;
        char buf[480];
        std::snprintf(buf, sizeof buf,
                      "Reynolds number %s on the part's %.3g mm width is above %.0f, the limit this "
                      "built-in solver is proven to: in tests beyond it blunt bodies came out up to 31%% "
                      "off, spheres up to 20%%, and wings had several times too much drag and no usable "
                      "lift. No force is reported. Use OpenFOAM for this flow.", grouped(reynolds).c_str(), width, kMaxReynolds);
        out.error = buf;
        return out;
    }
    // At least 10 cells over the width, and 5 through the laminar boundary layer (5 w/sqrt(Re)).
    const double needed = std::max(10.0, std::sqrt(reynolds));
    const double wanted = std::max(in.cells_across, needed);
    Plan fine, coarse;
    if (!make_plan(lo, hi, width, side, reynolds, wanted, fine, out.error)) return out;
    char note[320];
    if (fine.across < needed * 0.99) {
        out.unsupported = true;
        std::snprintf(note, sizeof note,
                      "Reynolds number %.3g needs %.0f cells across the part's %.3g mm width and this machine "
                      "can only run %.0f. No force is reported. Use OpenFOAM for this flow.", reynolds, std::ceil(needed), width, fine.across);
        out.error = note;
        return out;
    }
    if (fine.across < wanted * 0.99) {
        std::snprintf(note, sizeof note,
                      "grid reduced from %.0f to %.0f cells across the part's %.3g mm width to fit "
                      "this machine's memory and time budget", wanted, fine.across, width);
        out.note = note;
    }

    const bool compare = in.compare_grids && fine.across / kCoarser >= kMinAcross;
    if (compare) {
        if (!make_plan(lo, hi, width, side, reynolds, fine.across / kCoarser, coarse, out.error)) return out;
        const double share = coarse.updates / (coarse.updates + fine.updates);
        TunnelRun run;
        if (!run_once(in, coarse, width, reynolds, false, {in, 0.0, share}, run, out)) { out.fine = run; return out; }
        if (!run_once(in, fine, width, reynolds, in.fields, {in, share, 1.0 - share}, out.fine, out)) return out;
        for (int k = 0; k < 3; ++k) out.grid_difference[k] = std::abs(out.fine.force[k] - run.force[k]);
        out.grid_change = out.grid_difference[0] / std::max(std::abs(out.fine.force[0]), 1e-30);
    } else if (!run_once(in, fine, width, reynolds, in.fields, {in, 0.0, 1.0}, out.fine, out)) {
        return out;
    }

    out.drag_error = std::max({kModelError, out.grid_change, out.fine.sampling});
    out.ok = true;
    if (in.on_progress) in.on_progress(1000, 1000);
    return out;
}

}  // namespace chudware::sim
