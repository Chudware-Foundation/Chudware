// core/sim/flow_run.cpp: see flow_run.h. Geometry checks, axes, units, notes and the overlay
// around the wind tunnel itself (tunnel_run.h), and the voxel fill the internal-flow solver uses.
#include "sim/flow_run.h"
#include "sim/sim_cache.h"
#include "sim/sim_cancel.h"
#include "sim/progress.h"
#include "sim/overlay.h"
#include "sim/tunnel_run.h"
#include "util/thread_pool.h"

#include <nlohmann/json.hpp>

#include "util/resource_governor.h"
#include "prof/phases.h"  // per-phase timers (StudyScope "flow_run")

#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <limits>
#include <new>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

namespace chudware {
namespace sim {

namespace {

struct V3 { double x, y, z; };

// Barycentric inside-test in the YZ plane; on success interpolate the triangle's X at (py,pz).
inline bool tri_x_at(double py, double pz, const V3& A, const V3& B, const V3& C, double& xout) {
    double v0y = B.y - A.y, v0z = B.z - A.z;
    double v1y = C.y - A.y, v1z = C.z - A.z;
    double v2y = py - A.y, v2z = pz - A.z;
    double d00 = v0y * v0y + v0z * v0z;
    double d01 = v0y * v1y + v0z * v1z;
    double d11 = v1y * v1y + v1z * v1z;
    double d20 = v2y * v0y + v2z * v0z;
    double d21 = v2y * v1y + v2z * v1z;
    double denom = d00 * d11 - d01 * d01;
    if (std::abs(denom) < 1e-12) return false;  // triangle edge-on to X (no YZ area)
    double v = (d11 * d20 - d01 * d21) / denom;
    double w = (d00 * d21 - d01 * d20) / denom;
    double u = 1.0 - v - w;
    const double eps = -1e-9;
    if (u < eps || v < eps || w < eps) return false;
    xout = u * A.x + v * B.x + w * C.x;
    return true;
}

}  // namespace

// X-scanline parity fill one body's triangles into `mask` (OR) — see flow_run.h.
void voxelize_body(const std::vector<float>& pos, const std::vector<uint32_t>& idx,
                   std::vector<uint8_t>& mask, int Nx, int Ny, int Nz, double voxel,
                   bool center_sample) {
    // crossings[(iy*Nz)+iz] = sorted x-intersections for that column.
    std::vector<std::vector<double>> col((size_t)Ny * Nz);
    const size_t ntri = idx.size() / 3;
    const auto plan = chudware::governor::plan_for(
        static_cast<uint64_t>(mask.size()) + static_cast<uint64_t>(col.size()) * 24,
        "flow voxelization");
    const int slabs = std::max(1, std::min({Nz, plan.workers, 8}));
    chudware::pool::shared().parallel_for(slabs, [&](int slab) {
    const int zfirst = Nz * slab / slabs, zlast = Nz * (slab + 1) / slabs;
    for (size_t t = 0; t < ntri; ++t) {
        uint32_t i0 = idx[3 * t], i1 = idx[3 * t + 1], i2 = idx[3 * t + 2];
        if (3u * i0 + 2 >= pos.size() || 3u * i1 + 2 >= pos.size() || 3u * i2 + 2 >= pos.size())
            continue;
        V3 A{pos[3 * i0], pos[3 * i0 + 1], pos[3 * i0 + 2]};
        V3 B{pos[3 * i1], pos[3 * i1 + 1], pos[3 * i1 + 2]};
        V3 C{pos[3 * i2], pos[3 * i2 + 1], pos[3 * i2 + 2]};
        double ymin = std::min({A.y, B.y, C.y}), ymax = std::max({A.y, B.y, C.y});
        double zmin = std::min({A.z, B.z, C.z}), zmax = std::max({A.z, B.z, C.z});
        int iy0 = std::max(0, (int)std::floor(ymin / voxel));
        int iy1 = std::min(Ny - 1, (int)std::ceil(ymax / voxel));
        int iz0 = std::max(zfirst, (int)std::floor(zmin / voxel));
        int iz1 = std::min(zlast - 1, (int)std::ceil(zmax / voxel));
        for (int iy = iy0; iy <= iy1; ++iy) {
            double yc = (iy + 0.5) * voxel;
            for (int iz = iz0; iz <= iz1; ++iz) {
                double zc = (iz + 0.5) * voxel;
                double x;
                if (tri_x_at(yc, zc, A, B, C, x)) col[(size_t)iy * Nz + iz].push_back(x);
            }
        }
    }
    for (int iy = 0; iy < Ny; ++iy)
        for (int iz = zfirst; iz < zlast; ++iz) {
            auto& xs = col[(size_t)iy * Nz + iz];
            if (xs.size() < 2) continue;
            std::sort(xs.begin(), xs.end());
            // A scanline exactly on the shared diagonal of a triangulated face intersects both
            // coplanar triangles at the same X. Count that geometric crossing once; otherwise
            // [entry,entry,exit,exit] pairs into two zero-thickness fills and opens a leak.
            const double merge_eps = std::max(1e-9, voxel * 1e-7);
            size_t out = 0;
            for (double x : xs) {
                if (out == 0 || std::abs(x - xs[out - 1]) > merge_eps)
                    xs[out++] = x;
            }
            xs.resize(out);
            // Fill between consecutive entry/exit pairs (parity). The default fill is
            // conservative along X (any cell the interior span touches); center_sample keeps
            // only cells whose CENTER lies inside, matching the Y/Z center sampling.
            for (size_t k = 0; k + 1 < xs.size(); k += 2) {
                int ix0, ix1;
                if (center_sample) {
                    ix0 = std::max(0, (int)std::ceil(xs[k] / voxel - 0.5));
                    ix1 = std::min(Nx - 1, (int)std::floor(xs[k + 1] / voxel - 0.5));
                } else {
                    ix0 = std::max(0, (int)std::floor(xs[k] / voxel));
                    ix1 = std::min(Nx - 1, (int)std::floor(xs[k + 1] / voxel));
                }
                for (int ix = ix0; ix <= ix1; ++ix)
                    mask[((size_t)ix * Ny + iy) * Nz + iz] = 1;
            }
        }
    });
}

namespace {

// Scalars only: runs that keep the flow field are not cached.
nlohmann::json result_to_json(const LbmResult& R) {
    return nlohmann::json{
        {"nx", R.nx}, {"ny", R.ny}, {"nz", R.nz},
        {"cd", R.cd}, {"drag_n", R.drag_n}, {"lift_n", R.lift_n}, {"side_n", R.side_n},
        {"frontal_area_mm2", R.frontal_area_mm2}, {"steps_run", R.steps_run},
        {"residual", R.residual}, {"converged", R.converged},
        {"voxel_mm", R.voxel_mm}, {"ref_length_mm", R.ref_length_mm},
        {"min_feature_mm", R.min_feature_mm}, {"min_feature_voxels", R.min_feature_voxels},
        {"warning", R.warning}, {"backend", R.backend}, {"backend_fallback", R.backend_fallback},
        {"drag_pressure_n", R.drag_pressure_n}, {"moment_nm", R.moment_nm},
        {"drag_rms_n", R.drag_rms_n}, {"lift_rms_n", R.lift_rms_n},
        {"width_mm", R.width_mm}, {"reynolds_width", R.reynolds_width},
        {"cells_across", R.cells_across}, {"averaged_widths", R.averaged_widths},
        {"sampling_error_pct", R.sampling_error_pct}, {"grid_change_pct", R.grid_change_pct},
        {"drag_error_pct", R.drag_error_pct},
        {"lift_sampling_n", R.lift_sampling_n}, {"lift_grid_change_n", R.lift_grid_change_n},
        {"side_sampling_n", R.side_sampling_n}, {"side_grid_change_n", R.side_grid_change_n},
    };
}

LbmResult result_from_json(const nlohmann::json& j) {
    LbmResult R;
    R.ok = true;
    j.at("nx").get_to(R.nx); j.at("ny").get_to(R.ny); j.at("nz").get_to(R.nz);
    j.at("cd").get_to(R.cd); j.at("drag_n").get_to(R.drag_n);
    j.at("lift_n").get_to(R.lift_n); j.at("side_n").get_to(R.side_n);
    j.at("frontal_area_mm2").get_to(R.frontal_area_mm2); j.at("steps_run").get_to(R.steps_run);
    j.at("residual").get_to(R.residual); j.at("converged").get_to(R.converged);
    j.at("voxel_mm").get_to(R.voxel_mm); j.at("ref_length_mm").get_to(R.ref_length_mm);
    j.at("min_feature_mm").get_to(R.min_feature_mm);
    j.at("min_feature_voxels").get_to(R.min_feature_voxels);
    j.at("warning").get_to(R.warning); j.at("backend").get_to(R.backend);
    j.at("backend_fallback").get_to(R.backend_fallback);
    j.at("drag_pressure_n").get_to(R.drag_pressure_n); j.at("moment_nm").get_to(R.moment_nm);
    j.at("drag_rms_n").get_to(R.drag_rms_n); j.at("lift_rms_n").get_to(R.lift_rms_n);
    j.at("width_mm").get_to(R.width_mm); j.at("reynolds_width").get_to(R.reynolds_width);
    j.at("cells_across").get_to(R.cells_across); j.at("averaged_widths").get_to(R.averaged_widths);
    j.at("sampling_error_pct").get_to(R.sampling_error_pct);
    j.at("grid_change_pct").get_to(R.grid_change_pct);
    j.at("drag_error_pct").get_to(R.drag_error_pct);
    j.at("lift_sampling_n").get_to(R.lift_sampling_n);
    j.at("lift_grid_change_n").get_to(R.lift_grid_change_n);
    j.at("side_sampling_n").get_to(R.side_sampling_n);
    j.at("side_grid_change_n").get_to(R.side_grid_change_n);
    return R;
}

// Content-addressed key for a wind-tunnel call: geometry + every FlowParams field.
// progress_path, job_id and n_steps are left out: they do not change the answer.
std::string cfd_input_hash(const std::vector<std::vector<float>>& body_pos,
                           const std::vector<std::vector<uint32_t>>& body_idx,
                           const FlowParams& fp) {
    nlohmann::json bodies = nlohmann::json::array();
    for (size_t b = 0; b < body_pos.size(); ++b) {
        nlohmann::json body;
        body["pos"] = body_pos[b];
        if (b < body_idx.size()) body["idx"] = body_idx[b];
        bodies.push_back(std::move(body));
    }
    nlohmann::json inputs = {
        {"solver_revision", 7},
        {"bodies", bodies},
        {"velocity_ms", fp.velocity_ms},
        {"aoa_deg", fp.aoa_deg},
        {"nu_fluid", fp.nu_fluid},
        {"rho_fluid", fp.rho_fluid},
        {"cells", fp.cells},
    };
    return chudware::sim::cache::hash_cfd(inputs);
}

}  // namespace

LbmResult run_wind_tunnel(const std::vector<std::vector<float>>& body_pos,
                          const std::vector<std::vector<uint32_t>>& body_idx, const FlowParams& fp,
                          double* reynolds_out) {
    LbmResult R;
    try {
    if (body_pos.empty()) { R.error = "no geometry"; return R; }
    if (body_pos.size() != body_idx.size()) {
        R.error = "geometry body/triangle-list count mismatch";
        return R;
    }
    if (!std::isfinite(fp.velocity_ms) || fp.velocity_ms <= 0.0 ||
        !std::isfinite(fp.nu_fluid) || fp.nu_fluid <= 0.0 ||
        !std::isfinite(fp.rho_fluid) || fp.rho_fluid <= 0.0 ||
        !std::isfinite(fp.aoa_deg) || fp.cells < 16 || fp.n_steps <= 0) {
        R.error = "invalid flow parameters: speed, density, viscosity and steps must be "
                  "positive and finite; cells must be >= 16";
        return R;
    }
    std::vector<std::vector<uint32_t>> valid_body_idx(body_idx.size());
    for (size_t b = 0; b < body_pos.size(); ++b) {
        const auto& p = body_pos[b];
        const auto& input_idx = body_idx[b];
        auto& idx = valid_body_idx[b];
        if (p.size() < 9 || p.size() % 3 != 0 ||
            input_idx.size() < 3 || input_idx.size() % 3 != 0) {
            R.error = "malformed triangle geometry";
            return R;
        }
        if (!std::all_of(p.begin(), p.end(), [](float v) { return std::isfinite(v); })) {
            R.error = "geometry contains non-finite coordinates";
            return R;
        }
        const size_t nverts = p.size() / 3;
        for (uint32_t i : input_idx) {
            if (static_cast<size_t>(i) >= nverts) {
                R.error = "geometry triangle index out of range";
                return R;
            }
        }
        idx.reserve(input_idx.size());
        for (size_t t = 0; t < input_idx.size(); t += 3) {
            const size_t ia = static_cast<size_t>(input_idx[t]) * 3;
            const size_t ib = static_cast<size_t>(input_idx[t + 1]) * 3;
            const size_t ic = static_cast<size_t>(input_idx[t + 2]) * 3;
            const double abx = p[ib] - p[ia], aby = p[ib + 1] - p[ia + 1];
            const double abz = p[ib + 2] - p[ia + 2];
            const double acx = p[ic] - p[ia], acy = p[ic + 1] - p[ia + 1];
            const double acz = p[ic + 2] - p[ia + 2];
            const double cx = aby * acz - abz * acy;
            const double cy = abz * acx - abx * acz;
            const double cz = abx * acy - aby * acx;
            // OCCT tessellation can emit zero-area padding facets around seams. They
            // carry no surface area and are safe to discard; the closed-manifold check
            // below still rejects any resulting hole or otherwise incomplete shell.
            if (cx * cx + cy * cy + cz * cz <= 1e-24) continue;
            idx.push_back(input_idx[t]);
            idx.push_back(input_idx[t + 1]);
            idx.push_back(input_idx[t + 2]);
        }
        if (idx.empty()) {
            R.error = "geometry contains no non-degenerate triangles";
            return R;
        }
        using VertexKey = std::array<uint32_t, 3>;
        auto vertex_key = [&](uint32_t vi) {
            VertexKey key{};
            for (size_t axis = 0; axis < 3; ++axis) {
                float value = p[static_cast<size_t>(vi) * 3 + axis];
                if (value == 0.0f) value = 0.0f;  // canonicalize negative zero
                std::memcpy(&key[axis], &value, sizeof(value));
            }
            return key;
        };
        std::map<std::pair<VertexKey, VertexKey>, int> edge_counts;
        for (size_t t = 0; t < idx.size(); t += 3) {
            for (int e = 0; e < 3; ++e) {
                VertexKey a = vertex_key(idx[t + e]);
                VertexKey c = vertex_key(idx[t + (e + 1) % 3]);
                if (c < a) std::swap(a, c);
                ++edge_counts[{a, c}];
            }
        }
        if (std::any_of(edge_counts.begin(), edge_counts.end(),
                        [](const auto& edge) { return edge.second != 2; })) {
            R.error = "geometry is not a closed two-manifold triangle surface";
            return R;
        }
    }

    // Cancel registration (sim_cancel): an empty job_id is an anonymous run and registers
    // nothing. The guard unregisters on every return path (cache hit, error, cancel, done).
    const SimCancelToken cancel_tok = sim_job_register(fp.job_id);
    struct JobGuard {
        const std::string& id;
        const SimCancelToken& token;
        ~JobGuard() { sim_job_unregister(id, token); }
    } _job_guard{fp.job_id, cancel_tok};
    std::function<bool()> should_cancel;
    if (cancel_tok) should_cancel = [cancel_tok] { return cancel_tok->load(); };

    auto on_progress = [&](int step, int total) {
        const int pct = total > 0 ? (int)std::lround(100.0 * step / total) : 0;
        if (progress_enabled()) {
            auto event = progress_detail::event("lbm_solve", std::nullopt);
            event["pct"] = pct;
            event["step"] = step;
            event["n_steps"] = total;
            progress_detail::emit(event);
        }
        if (!fp.progress_path.empty()) {
            // Windows rename cannot replace an existing file. Readers ignore a torn
            // JSON snapshot and retain the preceding progress value.
            std::ofstream file(fp.progress_path, std::ios::binary | std::ios::trunc);
            if (file) file << "{\"pct\":" << pct << ",\"step\":" << step
                           << ",\"n_steps\":" << total << ",\"stage\":\"lbm_solve\"}";
        }
    };
    // Longest span of the part in the wind frame: the length of the reported Reynolds number.
    // Tunnel axes are x downstream, y lift (CAD Z), z side (CAD Y); a positive angle of attack
    // pitches the nose up about CAD Y.
    const double a = fp.aoa_deg * 3.14159265358979323846 / 180.0;
    const double ca = std::cos(a), sa = std::sin(a);
    TunnelInput in;
    double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
    for (size_t b = 0; b < body_pos.size(); ++b) {
        const std::vector<float>& p = body_pos[b];
        for (size_t t = 0; t < valid_body_idx[b].size(); t += 3) {
            double c[3][3];
            for (int k = 0; k < 3; ++k) {
                const size_t i = static_cast<size_t>(valid_body_idx[b][t + k]) * 3;
                const double x = p[i], y = p[i + 1], z = p[i + 2];
                c[k][0] = x * ca + z * sa;
                c[k][1] = -x * sa + z * ca;
                c[k][2] = y;
                for (int axis = 0; axis < 3; ++axis) {
                    lo[axis] = std::min(lo[axis], c[k][axis]);
                    hi[axis] = std::max(hi[axis], c[k][axis]);
                    in.tri.push_back(c[k][axis]);
                }
            }
        }
    }
    const double part[3] = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    const double longest = std::max({part[0], part[1], part[2]});
    if (longest <= 1e-6) { R.error = "degenerate bounding box"; return R; }
    if (reynolds_out) *reynolds_out = fp.velocity_ms * longest * 1e-3 / fp.nu_fluid;

    const std::string input_hash = fp.fields ? std::string() : cfd_input_hash(body_pos, body_idx, fp);
    if (!fp.fields) {
        auto hit = chudware::sim::cache::lookup(chudware::sim::cache::Kind::Cfd, input_hash);
        if (hit.hit) {
            R = result_from_json(hit.result);
            on_progress(1, 1);
            return R;
        }
    }

    chudware::prof::phases::StudyScope _study("flow_run");
    const auto t_solve = std::chrono::steady_clock::now();
    in.velocity_ms = fp.velocity_ms;
    in.nu = fp.nu_fluid;
    in.cells_across = fp.cells / 5.0;
    in.fields = fp.fields;
    in.on_progress = on_progress;
    in.should_cancel = should_cancel;
    TunnelResult T = tunnel_run(in);
    chudware::prof::phases::add("solve", std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - t_solve).count());
    const TunnelRun& run = T.fine;
    R.steps_run = run.steps;
    R.diverged = T.diverged;
    R.backend = T.backend;
    R.backend_fallback = T.backend_fallback;
    R.ref_length_mm = longest;
    R.min_feature_mm = std::min({part[0], part[1], part[2]});
    R.width_mm = T.width_mm;
    R.reynolds_width = T.reynolds_width;
    R.unsupported = T.unsupported;
    if (!T.ok) { R.error = T.error; return R; }

    const LbmBox& finest = run.grid.grid.level.back();
    R.nx = finest.nx; R.ny = finest.ny; R.nz = finest.nz;
    R.voxel_mm = run.grid.pitch_mm.back();
    R.min_feature_voxels = static_cast<int>(std::floor(R.min_feature_mm / R.voxel_mm));
    // Newtons per mm^2 of drag area, newton metres per mm^3.
    const double q = 0.5 * fp.rho_fluid * fp.velocity_ms * fp.velocity_ms;
    const double newton = q * 1e-6, newton_metre = q * 1e-9;
    R.frontal_area_mm2 = run.grid.frontal_mm2;
    R.drag_n = run.force[0] * newton;
    R.lift_n = run.force[1] * newton;
    R.side_n = run.force[2] * newton;
    R.drag_pressure_n = run.pressure[0] * newton;
    R.cd = run.force[0] / R.frontal_area_mm2;
    // The tunnel axes are a mirror image of (downstream, side, lift), so moments change sign.
    R.moment_nm = {-run.moment[0] * newton_metre, -run.moment[2] * newton_metre,
                   -run.moment[1] * newton_metre};
    R.drag_rms_n = run.rms[0] * newton;
    R.lift_rms_n = run.rms[1] * newton;
    R.cells_across = run.cells_across;
    R.averaged_widths = run.averaged;
    R.residual = run.sampling;
    R.converged = run.converged;
    R.sampling_error_pct = 100.0 * run.drag_sampling;
    R.grid_change_pct = 100.0 * T.grid_change;
    R.drag_error_pct = 100.0 * T.drag_error;
    R.lift_sampling_n = run.force_sampling[1] * newton;
    R.side_sampling_n = run.force_sampling[2] * newton;
    R.lift_grid_change_n = T.grid_difference[1] * newton;
    R.side_grid_change_n = T.grid_difference[2] * newton;
    R.field = std::move(T.field);

    std::vector<std::string> warnings;
    char buf[200];
    if (!run.converged) {
        std::snprintf(buf, sizeof buf,
                      "the unsteady forces were still uncertain by %.0f%% of the drag after averaging over "
                      "%.0f body widths of flow", 100.0 * run.sampling, run.averaged);
        R.error = std::string("flow solve did not converge: ") + buf;
        return R;
    }
    if (fp.rho_fluid < 50.0 && fp.velocity_ms > 100.0)
        warnings.push_back("this solver is incompressible: above about 100 m/s in air the real drag is higher");
    if (!T.note.empty()) warnings.push_back(T.note);
    for (const std::string& w : warnings) R.warning += (R.warning.empty() ? "" : "; ") + w;
    R.ok = true;
    if (!fp.fields)
        chudware::sim::cache::store(chudware::sim::cache::Kind::Cfd, input_hash, result_to_json(R));
    return R;
    } catch (const std::bad_alloc&) {
        R.ok = false;
        R.error = "CFD allocation failed for the requested grid";
        return R;
    } catch (const std::exception& e) {
        R.ok = false;
        R.error = std::string("CFD setup/solve failed: ") + e.what();
        return R;
    }
}

nlohmann::json flow_quality_json(const LbmResult& R) {
    return nlohmann::json{
        {"drag_error_pct", R.drag_error_pct},
        {"sampling_error_pct", R.sampling_error_pct},
        {"grid_change_pct", R.grid_change_pct},
        {"lift_error_n", R.lift_sampling_n + R.lift_grid_change_n},
        {"lift_sampling_n", R.lift_sampling_n},
        {"lift_grid_change_n", R.lift_grid_change_n},
        {"side_error_n", R.side_sampling_n + R.side_grid_change_n},
        {"side_sampling_n", R.side_sampling_n},
        {"side_grid_change_n", R.side_grid_change_n},
        {"reynolds_width", R.reynolds_width},
        {"width_mm", R.width_mm},
        {"cells_across", R.cells_across},
        {"averaged_widths", R.averaged_widths},
        {"drag_pressure_n", R.drag_pressure_n},
        {"moment_nm", R.moment_nm},
        {"drag_rms_n", R.drag_rms_n},
        {"lift_rms_n", R.lift_rms_n},
        {"backend", R.backend},
    };
}

// ────────────────────────────────────────────────────────────────────────────────────────────
// run_flow_stl — see flow_run.h. STL-shaped front-end mirroring the retired Python sim
// worker's sim_run_flow (engine_oracle/sim/worker.py + engine_oracle/sim/lbm.py).
// ────────────────────────────────────────────────────────────────────────────────────────────

namespace {

// FlowParams::cells of each preset; 0 for an unknown name.
int preset_cells(const std::string& name) {
    if (name == "coarse") return 48;
    if (name == "medium") return 64;
    if (name == "fine")   return 96;
    if (name == "xfine")  return 128;
    return 0;
}

}  // namespace

#include "sim/stl_read.inc"

namespace {

struct Vec3 { double x, y, z; };
Vec3 vcross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
double vnorm(const Vec3& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
Vec3 vscale(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }

// Compose the incoming flow unit vector from a base axis + AoA + sideslip.
// Mirrors engine_oracle/sim/lbm.py::_compose_flow_dir (world is Z-up).
Vec3 compose_flow_dir(const Vec3& base, double aoa_deg, double sideslip_deg) {
    const double pi = 3.14159265358979323846;
    Vec3 f0 = vscale(base, 1.0 / (vnorm(base) + 1e-12));
    Vec3 z{0.0, 0.0, 1.0};
    Vec3 side0 = vcross(z, f0);
    if (vnorm(side0) < 1e-9) side0 = {0.0, 1.0, 0.0};
    side0 = vscale(side0, 1.0 / vnorm(side0));
    Vec3 up0 = vcross(f0, side0);
    up0 = vscale(up0, 1.0 / (vnorm(up0) + 1e-12));
    const double a = aoa_deg * pi / 180.0, b = sideslip_deg * pi / 180.0;
    Vec3 flow{
        std::cos(a) * std::cos(b) * f0.x + std::sin(a) * up0.x + std::cos(a) * std::sin(b) * side0.x,
        std::cos(a) * std::cos(b) * f0.y + std::sin(a) * up0.y + std::cos(a) * std::sin(b) * side0.y,
        std::cos(a) * std::cos(b) * f0.z + std::sin(a) * up0.z + std::cos(a) * std::sin(b) * side0.z};
    return vscale(flow, 1.0 / (vnorm(flow) + 1e-12));
}

nlohmann::json flow_error(const std::string& code, const std::string& msg) {
    return nlohmann::json{{"ok", false}, {"error", msg}, {"code", code}, {"message", msg}};
}

// Reads the nested field: the finest level that holds the point, trilinear between cell centres.
struct FieldReader {
    const std::vector<FlowField>& level;
    // Velocity over the free stream at a tunnel point (mm); false outside or in the body. Beside
    // the body it comes from the cells in the fluid, so it reaches up to half a cell into the body.
    // `fluid` is the middle of the heaviest of those cells.
    bool velocity(const Vec3& p, Vec3& u, double* pitch = nullptr, Vec3* fluid = nullptr) const {
        for (size_t l = level.size(); l-- > 0;) {
            const FlowField& f = level[l];
            const double g[3] = {(p.x - f.corner_mm[0]) / f.pitch_mm - 0.5,
                                 (p.y - f.corner_mm[1]) / f.pitch_mm - 0.5,
                                 (p.z - f.corner_mm[2]) / f.pitch_mm - 0.5};
            int c[3];
            bool inside = true;
            for (int a = 0; a < 3; ++a) {
                c[a] = static_cast<int>(std::floor(g[a]));
                inside = inside && c[a] >= 0 && c[a] + 1 < f.n[a];
            }
            if (!inside) continue;
            u = {0.0, 0.0, 0.0};
            double weight = 0.0, heaviest = 0.0;
            for (int k = 0; k < 8; ++k) {
                const int d[3] = {k >> 2 & 1, k >> 1 & 1, k & 1};
                double w = 1.0;
                for (int a = 0; a < 3; ++a) w *= d[a] ? g[a] - c[a] : 1.0 - (g[a] - c[a]);
                const size_t i = at(f, c[0] + d[0], c[1] + d[1], c[2] + d[2]);
                if (empty(f, i)) continue;
                u.x += w * f.ux[i]; u.y += w * f.uy[i]; u.z += w * f.uz[i];
                weight += w;
                if (!fluid || w <= heaviest) continue;
                heaviest = w;
                *fluid = {f.corner_mm[0] + (c[0] + d[0] + 0.5) * f.pitch_mm,
                          f.corner_mm[1] + (c[1] + d[1] + 0.5) * f.pitch_mm,
                          f.corner_mm[2] + (c[2] + d[2] + 0.5) * f.pitch_mm};
            }
            if (weight < 0.5) return false;
            u = vscale(u, 1.0 / weight);
            if (pitch) *pitch = f.pitch_mm;
            return vnorm(u) > 1e-6;
        }
        return false;
    }
    // Nearest fluid cell of the finest level within four cells; false when there is none.
    bool wall(const Vec3& p, float& cp, float& speed) const {
        const FlowField& f = level.back();
        const double g[3] = {(p.x - f.corner_mm[0]) / f.pitch_mm - 0.5,
                             (p.y - f.corner_mm[1]) / f.pitch_mm - 0.5,
                             (p.z - f.corner_mm[2]) / f.pitch_mm - 0.5};
        int c[3];
        for (int a = 0; a < 3; ++a) c[a] = static_cast<int>(std::lround(g[a]));
        double best = std::numeric_limits<double>::infinity();
        for (int r = 0; r <= 4 && best > (r - 0.5) * (r - 0.5); ++r)
            for (int x = std::max(0, c[0] - r); x <= std::min(f.n[0] - 1, c[0] + r); ++x)
                for (int y = std::max(0, c[1] - r); y <= std::min(f.n[1] - 1, c[1] + r); ++y)
                    for (int z = std::max(0, c[2] - r); z <= std::min(f.n[2] - 1, c[2] + r); ++z) {
                        const size_t i = at(f, x, y, z);
                        const double d = (x - g[0]) * (x - g[0]) + (y - g[1]) * (y - g[1]) + (z - g[2]) * (z - g[2]);
                        if (d >= best || empty(f, i)) continue;
                        best = d;
                        cp = f.cp[i];
                        speed = static_cast<float>(vnorm({f.ux[i], f.uy[i], f.uz[i]}));
                    }
        return std::isfinite(best);
    }
    static size_t at(const FlowField& f, int x, int y, int z) {
        return (static_cast<size_t>(x) * f.n[1] + y) * f.n[2] + z;
    }
    // The solver zeroes the cells inside the body.
    static bool empty(const FlowField& f, size_t i) {
        return f.ux[i] == 0.0f && f.uy[i] == 0.0f && f.uz[i] == 0.0f && f.cp[i] == 0.0f;
    }
};

// Shading normals of a triangle soup: each corner averages the triangles that meet at its point and
// face within 40 degrees of its own, so curved faces look smooth and real edges stay sharp.
void smooth_soup_normals(const std::vector<float>& pos, aicm::CowVec<float>& nrm) {
    const std::vector<float> own(nrm.begin(), nrm.end());  // area-weighted, one triangle per corner
    std::vector<uint32_t> order(pos.size() / 3);
    std::iota(order.begin(), order.end(), 0u);
    auto less = [&](uint32_t a, uint32_t b) {
        return std::lexicographical_compare(&pos[a * size_t(3)], &pos[a * size_t(3)] + 3,
                                            &pos[b * size_t(3)], &pos[b * size_t(3)] + 3);
    };
    std::sort(order.begin(), order.end(), less);
    auto normal = [&](uint32_t v) {
        return Vec3{own[v * size_t(3)], own[v * size_t(3) + 1], own[v * size_t(3) + 2]};
    };
    const double fold = std::cos(40.0 * 3.14159265358979323846 / 180.0);
    for (size_t i = 0, j; i < order.size(); i = j) {
        for (j = i + 1; j < order.size() && !less(order[i], order[j]);) ++j;
        for (size_t a = i; a < j; ++a) {
            const Vec3 n = normal(order[a]);
            Vec3 sum = n;
            for (size_t b = i; b < j; ++b) {
                const Vec3 m = normal(order[b]);
                const double dot = n.x * m.x + n.y * m.y + n.z * m.z;
                if (b == a || dot < fold * vnorm(n) * vnorm(m)) continue;
                sum = {sum.x + m.x, sum.y + m.y, sum.z + m.z};
            }
            const double length = vnorm(sum);
            const float unit[3] = {(float)sum.x, (float)sum.y, (float)sum.z};
            if (length > 0.0)
                for (int k = 0; k < 3; ++k) nrm[order[a] * size_t(3) + k] = (float)(unit[k] / length);
        }
    }
}

// The surface of the result plot. A drawing's triangles are too coarse to carry the pressure (a
// block has corners only), so their edges are halved until none is longer than a solver cell. Two
// triangles that share an edge split it alike, so no cracks open.
struct PlotSurface {
    std::vector<float> model, tunnel, normal;  // three corners per triangle
};
PlotSurface refine_surface(const std::vector<float>& model, const std::vector<float>& tunnel,
                           const aicm::CowVec<float>& normal, double cell_mm) {
    using Corner = std::array<float, 9>;  // model, tunnel and normal vectors
    using Triangle = std::array<Corner, 3>;
    auto middle = [](const Corner& a, const Corner& b) {
        Corner m;
        for (size_t k = 0; k < m.size(); ++k) m[k] = 0.5f * (a[k] + b[k]);
        return m;
    };
    const size_t corners = model.size() / 3;
    const size_t most = std::max<size_t>(400000, 2 * corners / 3);  // triangles; else larger pieces
    PlotSurface out;
    for (double longest = cell_mm;; longest *= 1.5) {
        out = {};
        auto split = [&](const Corner& a, const Corner& b) {
            const double x = double(a[0]) - b[0], y = double(a[1]) - b[1], z = double(a[2]) - b[2];
            return x * x + y * y + z * z > longest * longest;
        };
        std::vector<Triangle> stack;
        for (size_t v = 0; v + 2 < corners && out.model.size() <= 9 * most; v += 3) {
            Triangle first;
            for (size_t c = 0; c < 3; ++c)
                for (size_t k = 0; k < 3; ++k) {
                    first[c][k] = model[3 * (v + c) + k];
                    first[c][3 + k] = tunnel[3 * (v + c) + k];
                    first[c][6 + k] = normal[3 * (v + c) + k];
                }
            stack.push_back(first);
            while (!stack.empty() && out.model.size() <= 9 * most) {
                Triangle t = stack.back();
                stack.pop_back();
                int cuts = 0;
                bool cut[3];
                for (int e = 0; e < 3; ++e) cuts += cut[e] = split(t[e], t[(e + 1) % 3]);
                if (!cuts) {
                    for (const Corner& c : t) {
                        out.model.insert(out.model.end(), c.begin(), c.begin() + 3);
                        out.tunnel.insert(out.tunnel.end(), c.begin() + 3, c.begin() + 6);
                        out.normal.insert(out.normal.end(), c.begin() + 6, c.end());
                    }
                    continue;
                }
                // Turn it so that a lone cut is edge 0 and a lone whole edge is edge 2.
                int turn = 0;
                while (cuts < 3 && (cuts == 1 ? !cut[turn] : cut[(turn + 2) % 3])) ++turn;
                std::rotate(t.begin(), t.begin() + turn, t.end());
                const Corner ab = middle(t[0], t[1]);
                if (cuts == 1) {
                    stack.push_back({t[0], ab, t[2]});
                    stack.push_back({ab, t[1], t[2]});
                    continue;
                }
                const Corner bc = middle(t[1], t[2]);
                stack.push_back({ab, t[1], bc});
                if (cuts == 2) {
                    stack.push_back({t[0], ab, bc});
                    stack.push_back({t[0], bc, t[2]});
                    continue;
                }
                const Corner ca = middle(t[2], t[0]);
                stack.push_back({t[0], ab, ca});
                stack.push_back({ab, bc, ca});
                stack.push_back({ca, bc, t[2]});
            }
        }
        if (out.model.size() <= 9 * most) return out;
    }
}

// The part's surface, sorted into boxes of one size, to tell whether a short line passes through it.
class SurfaceIndex {
public:
    // `soup` is a triangle soup in (downstream, side, lift).
    SurfaceIndex(const std::vector<float>& soup, double box_mm) : soup_(soup), box_(box_mm) {
        for (uint32_t t = 0; t < soup.size() / 9; ++t) {
            const Vec3 c[3] = {corner(t, 0), corner(t, 1), corner(t, 2)};
            each_box({std::min({c[0].x, c[1].x, c[2].x}), std::min({c[0].y, c[1].y, c[2].y}),
                      std::min({c[0].z, c[1].z, c[2].z})},
                     {std::max({c[0].x, c[1].x, c[2].x}), std::max({c[0].y, c[1].y, c[2].y}),
                      std::max({c[0].z, c[1].z, c[2].z})},
                     [&](uint64_t key) { boxes_[key].push_back(t); return true; });
        }
    }
    // Between two points in tunnel axes (downstream, lift, side).
    bool crossed(const Vec3& a, const Vec3& b) const {
        return !each_box({std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)},
                         {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}, [&](uint64_t key) {
            const auto box = boxes_.find(key);
            if (box == boxes_.end()) return true;
            for (const uint32_t t : box->second) if (hits(t, a, b)) return false;
            return true;
        });
    }

private:
    Vec3 corner(uint32_t t, int k) const {
        const float* p = &soup_[size_t(t) * 9 + size_t(k) * 3];
        return {p[0], p[2], p[1]};
    }
    template <class Visit> bool each_box(const Vec3& lo, const Vec3& hi, Visit&& visit) const {
        const auto index = [&](double v) { return int64_t(std::floor(v / box_)); };
        for (int64_t x = index(lo.x); x <= index(hi.x); ++x)
            for (int64_t y = index(lo.y); y <= index(hi.y); ++y)
                for (int64_t z = index(lo.z); z <= index(hi.z); ++z)
                    if (!visit((uint64_t(x) & 0x1fffff) << 42 | (uint64_t(y) & 0x1fffff) << 21 |
                               (uint64_t(z) & 0x1fffff))) return false;
        return true;
    }
    bool hits(uint32_t t, const Vec3& a, const Vec3& b) const {
        const Vec3 o = corner(t, 0), p = corner(t, 1), q = corner(t, 2);
        const Vec3 e{p.x - o.x, p.y - o.y, p.z - o.z}, f{q.x - o.x, q.y - o.y, q.z - o.z};
        const Vec3 d{b.x - a.x, b.y - a.y, b.z - a.z}, s{a.x - o.x, a.y - o.y, a.z - o.z};
        const Vec3 h = vcross(d, f), r = vcross(s, e);
        const auto dot = [](const Vec3& m, const Vec3& n) { return m.x * n.x + m.y * n.y + m.z * n.z; };
        const double det = dot(e, h);
        if (det == 0.0) return false;  // along the triangle
        const double u = dot(s, h) / det, v = dot(d, r) / det, at = dot(f, r) / det;
        constexpr double kEdge = 1e-6;  // no gap between two triangles
        return u >= -kEdge && v >= -kEdge && u + v <= 1.0 + kEdge && at >= 0.0 && at <= 1.0;
    }
    const std::vector<float>& soup_;
    double box_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> boxes_;
};

// Surface pressure and speed, streamlines and a mid-span slice of the time-averaged flow.
// `cp_range` is the lowest and highest pressure coefficient on the surface.
std::string flow_overlay(const std::vector<float>& model_pos,
                         const std::vector<float>& rotated_pos, const LbmResult& R,
                         const Vec3& drag, const Vec3& side, const Vec3& lift,
                         double speed_ms, float (&cp_range)[2]) {
    if (model_pos.size() / 9 > kMaxOverlayTris || R.field.empty()) return {};
    const FieldReader field{R.field};
    auto world = [&](const Vec3& p) {
        return Vec3{drag.x * p.x + lift.x * p.y + side.x * p.z,
                    drag.y * p.x + lift.y * p.y + side.y * p.z,
                    drag.z * p.x + lift.z * p.y + side.z * p.z};
    };
    // Area-weighted normals, one triangle per corner, then smoothed over curved faces.
    aicm::CowVec<float> normal;
    normal.assign(model_pos.size(), 0.0f);
    for (size_t t = 0; t + 8 < model_pos.size(); t += 9) {
        const float* p = &model_pos[t];
        const Vec3 n = vcross({p[3] - p[0], p[4] - p[1], p[5] - p[2]},
                              {p[6] - p[0], p[7] - p[1], p[8] - p[2]});
        for (size_t c = t; c < t + 9; c += 3) {
            normal[c] = (float)n.x;
            normal[c + 1] = (float)n.y;
            normal[c + 2] = (float)n.z;
        }
    }
    smooth_soup_normals(model_pos, normal);
    PlotSurface surface = refine_surface(model_pos, rotated_pos, normal, field.level.back().pitch_mm);
    const size_t corners = surface.model.size() / 3;
    std::vector<uint32_t> order(corners);
    std::iota(order.begin(), order.end(), 0u);
    std::vector<float> cp(corners), speed(corners);
    Vec3 lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
    double speed_max = speed_ms;
    for (size_t v = 0; v < corners; ++v) {
        const size_t k = v * 3;
        // The rotated soup is (downstream, side, lift); the tunnel is (downstream, lift, side).
        const Vec3 p{surface.tunnel[k], surface.tunnel[k + 2], surface.tunnel[k + 1]};
        lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
        hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
        if (!field.wall(p, cp[v], speed[v])) return {};  // no fabricated wall sample
        speed[v] *= (float)speed_ms;
        speed_max = std::max(speed_max, (double)speed[v]);
        const double n = vnorm({surface.normal[k], surface.normal[k + 1], surface.normal[k + 2]});
        if (n > 0.0) for (size_t a = 0; a < 3; ++a) surface.normal[k + a] /= (float)n;
    }
    const auto range = std::minmax_element(cp.begin(), cp.end());
    cp_range[0] = *range.first;
    cp_range[1] = *range.second;
    aicm::AicmBody body;
    body.body_id = 1;
    body.name = "Flow surface";
    body.pos = std::move(surface.model);
    body.nrm = std::move(surface.normal);
    body.idx = std::move(order);
    body.faces.push_back({1, 0, (uint32_t)(corners / 3), 6});
    std::vector<std::vector<float>> streams, stream_speed, slices, slice_speed;
    constexpr int kSheetLines = 24;
    streams.reserve(2 * kSheetLines); stream_speed.reserve(2 * kSheetLines);
    auto append = [&](std::vector<float>& line, std::vector<float>& values, const Vec3& p, double s) {
        const Vec3 w = world(p);
        line.insert(line.end(), {(float)w.x, (float)w.y, (float)w.z});
        values.push_back((float)(s * speed_ms));
    };
    const double size = R.width_mm;
    // A line is drawn in the fluid only: it ends at its last point before the part.
    const SurfaceIndex part(surface.tunnel, field.level.back().pitch_mm);
    // Two sheets of lines through the middle of the part, one upright and one across, so the flow
    // around it shows and the part stays in sight. At most 450 points each: <22k segments.
    for (int line_no = 0; line_no < 2 * kSheetLines; ++line_no) {
        const bool upright = line_no < kSheetLines;
        const double along = -0.25 + 1.5 * (line_no % kSheetLines + 0.5) / kSheetLines;
        Vec3 p{lo.x - size, lo.y + (hi.y - lo.y) * (upright ? along : 0.5),
               lo.z + (hi.z - lo.z) * (upright ? 0.5 : along)};
        std::vector<float> line, values;
        line.reserve(450*3); values.reserve(450);
        for (int j = 0; j < 450 && p.x < hi.x + 8.0 * size; ++j) {
            Vec3 u;
            double pitch = 0.0;
            if (!field.velocity(p, u, &pitch)) break;
            append(line,values,p,vnorm(u));
            // Four midpoint steps to the next drawn point: a single one of this length leaves the
            // flow where it turns around an edge.
            Vec3 next = p;
            bool open = true;
            for (int quarter = 0; quarter < 4 && open; ++quarter) {
                if (quarter && !(open = field.velocity(next, u))) break;
                const double reach = 0.65 / 4 * pitch, dt = reach / vnorm(u);
                const Vec3 mid{next.x+0.5*dt*u.x, next.y+0.5*dt*u.y, next.z+0.5*dt*u.z};
                Vec3 um;
                if (!(open = field.velocity(mid, um))) break;
                const double h = std::min(dt, reach / vnorm(um));
                next = {next.x+h*um.x, next.y+h*um.y, next.z+h*um.z};
            }
            if (!open || part.crossed(p, next)) break;
            p = next;
        }
        if (values.size() >= 2) {
            streams.push_back(std::move(line)); stream_speed.push_back(std::move(values));
        }
    }
    // Mid-span velocity vectors: sampled field data, speed in m/s on both endpoints.
    for (int a = 0; a < 40; ++a) for (int b = 0; b < 24; ++b) {
        const Vec3 p{lo.x - 1.5 * size + (hi.x - lo.x + 6.5 * size) * (a + 0.5) / 40,
                     lo.y - 1.5 * size + (hi.y - lo.y + 3.0 * size) * (b + 0.5) / 24,
                     0.5 * (lo.z + hi.z)};
        Vec3 u, fluid;
        if (!field.velocity(p, u, nullptr, &fluid) || part.crossed(fluid, p)) continue;
        const double s = vnorm(u), length = 0.1 * size / s;
        const Vec3 end{p.x+length*u.x, p.y+length*u.y, p.z+length*u.z};
        Vec3 unused;
        if (!field.velocity(end, unused) || part.crossed(p, end)) continue;
        std::vector<float> line, values;
        append(line,values,p,s); append(line,values,end,s);
        slices.push_back(std::move(line)); slice_speed.push_back(std::move(values));
    }
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(aicm::scalar_chunk(1,"pressure_cp",cp,cp_range[0],cp_range[1]));
    chunks.push_back(aicm::scalar_chunk(1,"velocity",speed,0.0f,(float)speed_max));
    chunks.push_back(aicm::lines_chunk("streamlines",streams,&stream_speed));
    chunks.push_back(aicm::lines_chunk("slices",slices,&slice_speed));
    return publish_overlay_aicm(body,chunks);
}


}  // namespace

nlohmann::json run_flow_stl(const nlohmann::json& params) {
    try {
    // The OpenFOAM bridge was a Python-worker feature (engine.sim.openfoam); the C++ core is
    // LBM-only. Fail loud rather than silently running the wrong solver.
    const std::string solver = params.value("solver", std::string("lbm"));
    if (solver != "lbm") {
        if (solver == "openfoam")
            return flow_error("unsupported_solver",
                              "OpenFOAM is not available in the C++ flow core (LBM only).");
        return flow_error("invalid_params", "solver must be 'lbm'");
    }

    const std::string stl_path = params.value("stl_path", std::string());
    if (stl_path.empty()) return flow_error("invalid_params", "sim_run_flow_stl: missing stl_path");

    std::vector<float> pos;
    std::vector<uint32_t> idx;
    std::string lerr;
    if (!load_stl_soup(stl_path, pos, idx, lerr)) return flow_error("invalid_stl", lerr);

    // Params (defaults mirror the Python worker).
    const double speed_mps = params.value("speed_mps", 10.0);
    const double aoa_deg = params.value("aoa_deg", 0.0);
    const double sideslip_deg = params.value("sideslip_deg", 0.0);
    const double roughness_um = params.value("roughness_um", 0.0);
    const double ref_area_mm2 = params.value("ref_area_mm2", 0.0);
    if (!std::isfinite(speed_mps) || speed_mps <= 0.0 ||
        !std::isfinite(aoa_deg) || !std::isfinite(sideslip_deg) ||
        !std::isfinite(roughness_um) || roughness_um < 0.0 ||
        !std::isfinite(ref_area_mm2) || ref_area_mm2 < 0.0) {
        return flow_error("invalid_params",
                          "speed must be positive; angles/roughness/reference area must be finite");
    }

    const int preset = preset_cells(params.value("preset", std::string("coarse")));
    if (preset == 0)
        return flow_error("invalid_params", "unknown preset (coarse|medium|fine|xfine)");

    // Fluid (default air). Explicit invalid values are rejected rather than silently replaced.
    std::string fluid_name = "air";
    double rho_fluid = 1.225, nu_fluid = 1.5e-5;
    if (params.contains("fluid")) {
        if (!params["fluid"].is_object())
            return flow_error("invalid_params", "fluid must be an object");
        const auto& fl = params["fluid"];
        fluid_name = fl.value("name", fluid_name);
        rho_fluid = fl.value("density_kgm3", rho_fluid);
        nu_fluid = fl.value("kinematic_visc_m2s", nu_fluid);
    }
    if (!std::isfinite(rho_fluid) || rho_fluid <= 0.0 ||
        !std::isfinite(nu_fluid) || nu_fluid <= 0.0)
        return flow_error("invalid_params", "fluid density and kinematic viscosity must be positive");

    // Align the composed flow direction to the tunnel's +X. run_wind_tunnel assumes flow on
    // CAD-X with lift on CAD-Z (it axis-swaps Z->LBM-Y), so rotate the soup into an
    // orthonormal (drag, side, lift) basis: drag=flow_dir -> +X, side -> +Y, lift -> +Z.
    // AoA/sideslip are baked into flow_dir, so FlowParams.aoa_deg stays 0.
    Vec3 base{1.0, 0.0, 0.0};
    if (params.contains("direction")) {
        if (!params["direction"].is_array() || params["direction"].size() != 3)
            return flow_error("invalid_params", "direction must be a 3-vector");
        base = {params["direction"][0].get<double>(), params["direction"][1].get<double>(),
                params["direction"][2].get<double>()};
    }
    if (!std::isfinite(base.x) || !std::isfinite(base.y) || !std::isfinite(base.z) ||
        vnorm(base) <= 1e-12)
        return flow_error("invalid_params", "direction must be finite and non-zero");
    const Vec3 drag_dir = compose_flow_dir(base, aoa_deg, sideslip_deg);
    Vec3 side_raw = vcross({0.0, 0.0, 1.0}, drag_dir);
    if (vnorm(side_raw) < 1e-9) side_raw = vcross({1.0, 0.0, 0.0}, drag_dir);
    const Vec3 side_dir = vscale(side_raw, 1.0 / (vnorm(side_raw) + 1e-12));
    const Vec3 lift_dir = vscale(vcross(drag_dir, side_dir),
                                 1.0 / (vnorm(vcross(drag_dir, side_dir)) + 1e-12));
    // p_rot = M p with M's rows = (drag_dir, side_dir, lift_dir).
    const bool want_overlay = params.value("overlay", true);
    const std::vector<float> model_pos = want_overlay ? pos : std::vector<float>{};
    for (size_t i = 0; i + 2 < pos.size(); i += 3) {
        const double x = pos[i], y = pos[i + 1], z = pos[i + 2];
        pos[i]     = (float)(drag_dir.x * x + drag_dir.y * y + drag_dir.z * z);
        pos[i + 1] = (float)(side_dir.x * x + side_dir.y * y + side_dir.z * z);
        pos[i + 2] = (float)(lift_dir.x * x + lift_dir.y * y + lift_dir.z * z);
    }

    FlowParams fp;
    fp.velocity_ms = speed_mps;
    fp.aoa_deg = 0.0;  // baked into the rotation above
    fp.nu_fluid = nu_fluid;
    fp.rho_fluid = rho_fluid;
    fp.cells = params.value("cells", preset);
    fp.n_steps = params.value("n_steps", fp.n_steps);
    fp.fields = want_overlay;
    if (fp.cells < 16 || fp.n_steps <= 0)
        return flow_error("invalid_params", "cells must be >= 16 and n_steps must be positive");
    fp.progress_path = params.value("progress_path", std::string());
    fp.job_id = params.value("job_id", std::string());

    double reynolds = 0.0;
    LbmResult R = run_wind_tunnel({pos}, {idx}, fp, &reynolds);
    if (!R.ok) {
        const std::string code = R.unsupported ? "outside_proven_range" :
                                 R.diverged ? "solver_diverged" :
                                 (!R.converged && R.residual >= 0.0 ? "not_converged" :
                                  "sim_flow_error");
        nlohmann::json err = flow_error(code, R.error.empty() ? "flow solve failed" : R.error);
        err["diverged"] = R.diverged;
        err["converged"] = R.converged;
        err["steps_run"] = R.steps_run;
        err["residual"] = R.residual;
        return err;
    }

    std::vector<std::string> notes;
    const double drag_n = R.drag_n;
    const double lift_n = R.lift_n;
    char nbuf[512];
    // Coefficients on the caller's reference area, else the frontal area.
    const double ref_area_used_mm2 = (ref_area_mm2 > 0.0) ? ref_area_mm2 : R.frontal_area_mm2;
    const char* ref_area_src = (ref_area_mm2 > 0.0) ? "user" : "auto-frontal";
    const double ref_area_m2 = ref_area_used_mm2 * 1e-6;
    const double dyn_pressure = 0.5 * rho_fluid * speed_mps * speed_mps;
    double cd = 0.0, cl = 0.0;
    if (ref_area_m2 > 0.0 && dyn_pressure > 0.0) {
        cd = drag_n / (dyn_pressure * ref_area_m2);
        cl = lift_n / (dyn_pressure * ref_area_m2);
    }
    const double ld = (std::abs(drag_n) > 1e-9) ? lift_n / drag_n : 0.0;

    double vmax_mps = 0.0;
    if (!R.field.empty()) {
        const FlowField& f = R.field.back();
        for (size_t i = 0; i < f.ux.size(); ++i)
            vmax_mps = std::max(vmax_mps, speed_mps * vnorm({f.ux[i], f.uy[i], f.uz[i]}));
    }

    std::snprintf(nbuf, sizeof nbuf,
                  "%.0f cells of %.3g mm across the part's %.3g mm width, coarser away from it; %s "
                  "(rho=%.4g kg/m^3, nu=%.3g m^2/s); AoA=%.1f deg, sideslip=%.1f deg; ref area=%.1f mm^2 (%s).",
                  R.cells_across, R.voxel_mm, R.width_mm, fluid_name.c_str(), rho_fluid, nu_fluid,
                  aoa_deg, sideslip_deg, ref_area_used_mm2, ref_area_src);
    notes.push_back(nbuf);
    std::snprintf(nbuf, sizeof nbuf,
                  "Averaged over %.0f body widths of flow: sampling error %.1f%% of the drag; drag moved "
                  "%.1f%% from a run on 1.5 times larger cells.",
                  R.averaged_widths, R.sampling_error_pct, R.grid_change_pct);
    notes.push_back(nbuf);
    std::snprintf(nbuf, sizeof nbuf,
                  "Expected drag error about %.0f%%, from comparisons with experiment and published solutions.",
                  R.drag_error_pct);
    notes.push_back(nbuf);
    std::snprintf(nbuf, sizeof nbuf,
                  "Lift's \xc2\xb1 is this run's own error: %.2g N of sampling error plus %.2g N, the difference "
                  "between the two grids. Two grids do not show how much a finer one would still change.",
                  R.lift_sampling_n, R.lift_grid_change_n);
    notes.push_back(nbuf);
    notes.push_back("Not part of that \xc2\xb1: against published solutions lift was up to 15% off on the only shapes "
                    "compared, two spheroids and a round-ended rod.");
    if (roughness_um > 0.0)
        notes.push_back("Surface roughness is not modelled by this solver: the forces are for a smooth wall.");
    std::string overlay_path;
    float cp_range[2] = {0.0f, 0.0f};
    if (want_overlay) {
        try {
            overlay_path = flow_overlay(model_pos, pos, R, drag_dir, side_dir, lift_dir, speed_mps,
                                        cp_range);
        } catch (const std::exception& e) {
            notes.push_back(std::string("Flow overlay could not be packaged: ") + e.what());
        }
        if (overlay_path.empty())
            notes.push_back("Flow overlay unavailable: surface exceeded the display budget, "
                            "wall samples were unavailable, or publishing failed.");
    }
    if (!R.warning.empty()) notes.push_back(R.warning);

    std::snprintf(nbuf, sizeof nbuf, "%s, Re %.3g on the longest side (%.4g mm), %.3g on the width (%.3g mm)",
                  fluid_name.c_str(), reynolds, R.ref_length_mm, R.reynolds_width, R.width_mm);
    const std::string reynolds_note = nbuf;

    nlohmann::json out{
        {"ok", true},
        {"drag_n", drag_n},
        {"lift_n", lift_n},
        {"side_n", R.side_n},
        {"cd", cd},
        {"cl", cl},
        {"ld", ld},
        {"reynolds", reynolds},
        {"frontal_area_mm2", R.frontal_area_mm2},
        {"ref_area_mm2", ref_area_used_mm2},
        {"reynolds_note", reynolds_note},
        {"diverged", R.diverged},
        // No drag history is kept; the panel's live view follows progress_path instead.
        {"trace", nlohmann::json::array()},
        {"cp_min", cp_range[0]},  // on the surface; 0 without an overlay
        {"cp_max", cp_range[1]},
        {"vmax_mps", vmax_mps},
        {"solver_notes", notes},
        {"scalar_fields", overlay_path.empty() ? nlohmann::json::array()
                                             : nlohmann::json{"pressure_cp", "velocity"}},
        {"overlay_aicm", overlay_path},
        {"steps_run", R.steps_run},
        {"converged", R.converged},
        {"residual", R.residual},
        {"voxel_mm", R.voxel_mm},
        {"min_feature_mm", R.min_feature_mm},
        {"min_feature_voxels", R.min_feature_voxels},
        {"grid", {R.nx, R.ny, R.nz}},
    };
    if (!R.warning.empty()) out["warning"] = R.warning;
    out.update(flow_quality_json(R));
    return out;
    } catch (const nlohmann::json::exception& e) {
        return flow_error("invalid_params", std::string("invalid flow parameter type: ") + e.what());
    } catch (const std::exception& e) {
        return flow_error("sim_flow_error", e.what());
    }
}

}  // namespace sim
}  // namespace chudware
