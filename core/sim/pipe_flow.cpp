// core/sim/pipe_flow.cpp — see pipe_flow.h. Setup and reporting around the solver in pipe_fv.
#include "sim/pipe_flow.h"

#include "sim/flow_run.h"
#include "sim/pipe_fv.h"
#include "sim/progress.h"
#include "sim/sim_cancel.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <new>
#include <queue>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::sim {

double darcy_friction_factor(double reynolds, double eD) {
    if (!std::isfinite(reynolds) || reynolds <= 0.0) return 0.0;
    if (reynolds < 2100.0) return 64.0 / reynolds;
    if (!std::isfinite(eD) || eD < 0.0) eD = 0.0;
    // Clamond (2009) exact Colebrook solution — identical to core/piping/solve.cpp clamond().
    const double X1 = eD * reynolds * 0.1239681863354175460160858261654858382699;
    const double X2 = std::log(reynolds) - 0.7793974884556819406441139701653776731705;
    double F = X2 - 0.2;
    double X1F = X1 + F;
    double X1F1 = 1.0 + X1F;
    double E = (std::log(X1F) - 0.2) / X1F1;
    F = F - (X1F1 + 0.5 * E) * E * X1F / (X1F1 + E * (1.0 + (1.0 / 3.0) * E));
    X1F = X1 + F;
    X1F1 = 1.0 + X1F;
    E = (std::log(X1F) + F - X2) / X1F1;
    const double b = X1F1 + E * (1.0 + (1.0 / 3.0) * E);
    F = b / (b * F - ((X1F1 + 0.5 * E) * E * X1F));
    return 1.325474527619599502640416597148504422899 * (F * F);
}

namespace {

using json = nlohmann::json;
using pipefv::Grid;
using pipefv::V3;

constexpr int kDefaultCellsAcross = 20;
// Straight end legs (diameters) the domain is extended to: developed inflow, and the wake of a
// fitting clear of the constant-pressure outlet.
constexpr double kEndLegDiameters = 5.0;
// A laminar wake decays over a length proportional to Re. Measured on 90 degree bends of radius
// 1.45 and 5 D: K comes within 1 % of its final value 10 D after the bend at Re 100, 36 D at
// Re 472 and 70 D at Re 1000.
double laminar_wake_diameters(double re) { return std::max(kEndLegDiameters, 3.0 + 0.07 * re); }
constexpr double kMaxWakeDiameters = 73.0;  // Re 1000; at Re 2000 a longer leg did not settle
constexpr double kDefaultMaxFluidCells = 3.0e6;
constexpr double kMaxDenseCells = 48.0e6;
// Peak memory of the solver per fluid cell (fields, faces, gradients, multigrid) and of the
// setup per cell of the bounding box.
constexpr double kBytesPerFluidCell = 1300.0;
constexpr double kBytesPerDenseCell = 24.0;

json refuse(const std::string& reason, const std::string& hint) {
    return json{{"ok", false}, {"reason", reason}, {"hint", hint}};
}

std::string fmt(const char* f, double a) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, a);
    return buf;
}

std::string vec_str(const V3& v) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "[%.3g, %.3g, %.3g]", v.x, v.y, v.z);
    return buf;
}

bool parse_vec3(const json& j, V3& out) {
    if (!j.is_array() || j.size() != 3) return false;
    for (const auto& e : j)
        if (!e.is_number()) return false;
    out = {j[0].get<double>(), j[1].get<double>(), j[2].get<double>()};
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

struct Plane {
    V3 p, n;  // n unit, oriented into the fluid once resolved
};

bool parse_plane(const json& params, const char* key, Plane& out) {
    if (!params.contains(key) || !params[key].is_object()) return false;
    const json& j = params[key];
    if (!j.contains("point") || !j.contains("normal")) return false;
    if (!parse_vec3(j["point"], out.p) || !parse_vec3(j["normal"], out.n)) return false;
    const double l = norm(out.n);
    if (!(l > 1e-12)) return false;
    out.n = out.n * (1.0 / l);
    return true;
}

// Drop zero-area facets and check the shell is a closed two-manifold (every undirected edge
// shared by exactly two facets, vertices matched by exact coordinates so STL soups work).
// Returns the number of non-manifold edges (0 = watertight); `idx_out` gets the kept facets.
size_t clean_shell(const PipeFlowShell& s, std::vector<uint32_t>& idx_out) {
    const auto& p = s.pos;
    idx_out.clear();
    idx_out.reserve(s.idx.size());
    for (size_t t = 0; t + 2 < s.idx.size(); t += 3) {
        const size_t ia = (size_t)s.idx[t] * 3, ib = (size_t)s.idx[t + 1] * 3,
                     ic = (size_t)s.idx[t + 2] * 3;
        const V3 a{p[ia], p[ia + 1], p[ia + 2]}, b{p[ib], p[ib + 1], p[ib + 2]},
            c{p[ic], p[ic + 1], p[ic + 2]};
        const V3 n = cross(b - a, c - a);
        if (dot(n, n) <= 1e-24) continue;
        idx_out.push_back(s.idx[t]);
        idx_out.push_back(s.idx[t + 1]);
        idx_out.push_back(s.idx[t + 2]);
    }
    if (idx_out.empty()) return 1;
    using Key = std::array<uint32_t, 3>;
    auto key = [&](uint32_t vi) {
        Key k{};
        for (int a = 0; a < 3; ++a) {
            float v = p[(size_t)vi * 3 + a];
            if (v == 0.0f) v = 0.0f;  // canonicalize -0
            std::memcpy(&k[a], &v, sizeof v);
        }
        return k;
    };
    std::map<std::pair<Key, Key>, int> edges;
    for (size_t t = 0; t < idx_out.size(); t += 3)
        for (int e = 0; e < 3; ++e) {
            Key a = key(idx_out[t + e]), b = key(idx_out[t + (e + 1) % 3]);
            if (b < a) std::swap(a, b);
            ++edges[{a, b}];
        }
    size_t bad = 0;
    for (const auto& e : edges)
        if (e.second != 2) ++bad;
    return bad;
}

// Lengthen a straight end leg: the planar end cap lying on plane (p, n) — the connected set of
// coplanar facets around p — moves `len` mm outward (away from the fluid) and a wall strip
// joins its rim to the moved cap. Works on indexed meshes and STL soups (vertices matched by
// exact coordinates, as clean_shell does). On success `p` moves with the cap and true is
// returned; false when no cap facets sit on the plane (the shell is left untouched).
bool extrude_cap(std::vector<PipeFlowShell>& shells, V3& p, const V3& n, double len, double tol) {
    using Key = std::array<uint32_t, 3>;
    auto vkey = [](const float* q) {
        Key k{};
        for (int a = 0; a < 3; ++a) {
            float v = q[a];
            if (v == 0.0f) v = 0.0f;
            std::memcpy(&k[a], &v, sizeof v);
        }
        return k;
    };
    for (auto& s : shells) {
        const size_t nt = s.idx.size() / 3;
        auto P = [&](uint32_t vi) {
            return V3{s.pos[(size_t)vi * 3], s.pos[(size_t)vi * 3 + 1], s.pos[(size_t)vi * 3 + 2]};
        };
        // Coplanar facets (every corner on the plane, facet normal along it).
        std::vector<char> onp(nt, 0);
        size_t seed = SIZE_MAX;
        double best = 1e300;
        for (size_t t = 0; t < nt; ++t) {
            const V3 a = P(s.idx[3 * t]), b = P(s.idx[3 * t + 1]), c = P(s.idx[3 * t + 2]);
            if (std::abs(dot(a - p, n)) > tol || std::abs(dot(b - p, n)) > tol ||
                std::abs(dot(c - p, n)) > tol)
                continue;
            const V3 fn = cross(b - a, c - a);
            const double l = norm(fn);
            if (!(l > 0.0) || std::abs(dot(fn, n)) < 0.999 * l) continue;
            onp[t] = 1;
            const double d = norm((a + b + c) * (1.0 / 3.0) - p);
            if (d < best) best = d, seed = t;
        }
        if (seed == SIZE_MAX) continue;
        // The cap is the edge-connected coplanar patch containing the facet nearest p.
        std::map<std::pair<Key, Key>, std::vector<size_t>> by_edge;
        for (size_t t = 0; t < nt; ++t)
            if (onp[t])
                for (int e = 0; e < 3; ++e) {
                    Key a = vkey(&s.pos[(size_t)s.idx[3 * t + e] * 3]),
                        b = vkey(&s.pos[(size_t)s.idx[3 * t + (e + 1) % 3] * 3]);
                    if (b < a) std::swap(a, b);
                    by_edge[{a, b}].push_back(t);
                }
        std::vector<char> cap(nt, 0);
        std::vector<size_t> stack{seed};
        cap[seed] = 1;
        while (!stack.empty()) {
            const size_t t = stack.back();
            stack.pop_back();
            for (int e = 0; e < 3; ++e) {
                Key a = vkey(&s.pos[(size_t)s.idx[3 * t + e] * 3]),
                    b = vkey(&s.pos[(size_t)s.idx[3 * t + (e + 1) % 3] * 3]);
                if (b < a) std::swap(a, b);
                for (size_t u : by_edge[{a, b}])
                    if (!cap[u]) cap[u] = 1, stack.push_back(u);
            }
        }
        const V3 out = n * -1.0;  // n points into the fluid
        // Rim edges (used once by the cap) in cap winding, then the moved cap + wall strip.
        std::map<std::pair<Key, Key>, int> use;
        for (size_t t = 0; t < nt; ++t)
            if (cap[t])
                for (int e = 0; e < 3; ++e) {
                    Key a = vkey(&s.pos[(size_t)s.idx[3 * t + e] * 3]),
                        b = vkey(&s.pos[(size_t)s.idx[3 * t + (e + 1) % 3] * 3]);
                    if (b < a) std::swap(a, b);
                    ++use[{a, b}];
                }
        std::map<Key, uint32_t> moved;
        auto moved_of = [&](uint32_t vi) {
            const Key k = vkey(&s.pos[(size_t)vi * 3]);
            auto it = moved.find(k);
            if (it != moved.end()) return it->second;
            const V3 q = P(vi) + out * len;
            const uint32_t ni = (uint32_t)(s.pos.size() / 3);
            s.pos.push_back((float)q.x);
            s.pos.push_back((float)q.y);
            s.pos.push_back((float)q.z);
            moved.emplace(k, ni);
            return ni;
        };
        std::vector<uint32_t> strip;
        for (size_t t = 0; t < nt; ++t) {
            if (!cap[t]) continue;
            const uint32_t v0 = s.idx[3 * t], v1 = s.idx[3 * t + 1], v2 = s.idx[3 * t + 2];
            const uint32_t tv[3] = {v0, v1, v2};
            for (int e = 0; e < 3; ++e) {
                const uint32_t u = tv[e], w = tv[(e + 1) % 3];
                Key a = vkey(&s.pos[(size_t)u * 3]), b = vkey(&s.pos[(size_t)w * 3]);
                if (b < a) std::swap(a, b);
                if (use[{a, b}] != 1) continue;
                const uint32_t u2 = moved_of(u), w2 = moved_of(w);
                strip.insert(strip.end(), {u, w, w2, u, w2, u2});
            }
            s.idx[3 * t] = moved_of(v0);
            s.idx[3 * t + 1] = moved_of(v1);
            s.idx[3 * t + 2] = moved_of(v2);
        }
        s.idx.insert(s.idx.end(), strip.begin(), strip.end());
        p = p + out * len;
        return true;
    }
    return false;
}

constexpr uint8_t kSolid = 0, kFluid = 1;  // cell states

// The boundary layer for a plane: the one-voxel-thick slab of fluid cells nearest the plane
// on its fluid side (centers within half a voxel of the plane when the plane cuts through the
// volume; the first cell layer inside an end cap that does not sit on a cell face), restricted
// to the 26-connected component nearest the plane point so a coplanar far-away crossing of
// another leg is never picked up.
std::vector<size_t> plane_layer(const Grid& g, const std::vector<uint8_t>& state,
                                const std::vector<size_t>& fluid, const Plane& pl,
                                double seed_limit) {
    const double eps = 1e-9 * g.v;
    double d_near = std::numeric_limits<double>::infinity();
    for (size_t c : fluid) {
        if (state[c] != kFluid) continue;
        const V3 ctr = g.center(c);
        const double d = dot(ctr - pl.p, pl.n);
        if (d > -0.5 * g.v + eps && norm(ctr - pl.p) <= seed_limit) d_near = std::min(d_near, d);
    }
    std::vector<size_t> layer;
    if (!std::isfinite(d_near)) return layer;
    std::vector<uint8_t> cand(g.size(), 0);
    size_t seed = SIZE_MAX;
    double seed_dist = std::numeric_limits<double>::infinity();
    for (size_t c : fluid) {
        if (state[c] != kFluid) continue;
        const V3 ctr = g.center(c);
        const double d = dot(ctr - pl.p, pl.n);
        if (d >= d_near - eps && d < d_near + g.v - eps) {
            cand[c] = 1;
            const double r = norm(ctr - pl.p);
            if (r < seed_dist) {
                seed_dist = r;
                seed = c;
            }
        }
    }
    if (seed == SIZE_MAX || seed_dist > seed_limit) return layer;
    std::vector<size_t> stack{seed};
    cand[seed] = 2;
    while (!stack.empty()) {
        const size_t c = stack.back();
        stack.pop_back();
        layer.push_back(c);
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    if (!dx && !dy && !dz) continue;
                    const size_t nb = g.step(c, dx, dy, dz);
                    if (nb == SIZE_MAX || cand[nb] != 1) continue;
                    cand[nb] = 2;
                    stack.push_back(nb);
                }
    }
    std::sort(layer.begin(), layer.end());
    return layer;
}

// Plane section of the shells: area and wetted perimeter of the cut, restricted to segments
// inside `lo..hi` (the inlet layer's box) so another leg crossing the same plane is excluded.
// Holes subtract through the consistent segment orientation (n x facet normal).
struct Section {
    double area_mm2 = 0.0, perimeter_mm = 0.0;
};
Section slice_section(const std::vector<PipeFlowShell>& shells,
                      const std::vector<std::vector<uint32_t>>& idx, const Plane& pl,
                      const V3& lo, const V3& hi) {
    Section s;
    double signed_area = 0.0;
    auto inside = [&](const V3& q) {
        return q.x >= lo.x && q.y >= lo.y && q.z >= lo.z && q.x <= hi.x && q.y <= hi.y &&
               q.z <= hi.z;
    };
    for (size_t b = 0; b < shells.size(); ++b) {
        const auto& p = shells[b].pos;
        const auto& id = idx[b];
        for (size_t t = 0; t + 2 < id.size(); t += 3) {
            V3 P[3];
            double d[3];
            for (int k = 0; k < 3; ++k) {
                const size_t o = (size_t)id[t + k] * 3;
                P[k] = {p[o], p[o + 1], p[o + 2]};
                d[k] = dot(P[k] - pl.p, pl.n);
            }
            V3 pts[2];
            int np = 0;
            for (int e = 0; e < 3 && np < 2; ++e) {
                int i = e, j = (e + 1) % 3;
                if ((d[i] >= 0.0) == (d[j] >= 0.0)) continue;
                // Canonical edge order so a shared edge yields bit-identical points.
                if (std::make_tuple(P[j].x, P[j].y, P[j].z) <
                    std::make_tuple(P[i].x, P[i].y, P[i].z))
                    std::swap(i, j);
                const double tt = d[i] / (d[i] - d[j]);
                pts[np++] = P[i] + (P[j] - P[i]) * tt;
            }
            if (np != 2 || !inside(pts[0]) || !inside(pts[1])) continue;
            const V3 dir = cross(pl.n, cross(P[1] - P[0], P[2] - P[0]));
            V3 a = pts[0], c = pts[1];
            if (dot(c - a, dir) < 0.0) std::swap(a, c);
            s.perimeter_mm += norm(c - a);
            signed_area += 0.5 * dot(pl.n, cross(a - pl.p, c - pl.p));
        }
    }
    s.area_mm2 = std::abs(signed_area);
    return s;
}

// Developed laminar inlet profile: solve -lap(u) = 1 over the control volumes behind the inlet
// faces, no slip at the wall. This is the solver's own discrete momentum balance in a straight
// pipe of that section, so the flow enters fully developed. Values per control volume.
std::vector<double> developed_profile(const pipefv::Mesh& m) {
    std::vector<double> x(m.cells(), 0.0);
    std::vector<int32_t> slot(m.cells(), -1);
    std::vector<size_t> cv;
    for (size_t k = 0; k < m.n_inlet; ++k) {
        const size_t i = (size_t)m.face[m.n_interior + k].a;
        if (slot[i] < 0) slot[i] = (int32_t)cv.size(), cv.push_back(i);
    }
    const size_t n = cv.size();
    std::vector<double> diag(n), r(n), z(n), p(n), q(n), u(n, 0.0);
    const auto pairs = [&](size_t s, auto visit) {
        const size_t i = cv[s];
        for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
            const auto& f = m.face[(size_t)m.cf[(size_t)k]];
            if (f.b < 0 || f.axis == 0) continue;
            const size_t j = (size_t)f.a == i ? (size_t)f.b : (size_t)f.a;
            if (slot[j] < 0) continue;
            visit((size_t)slot[j], f.area / std::max(comp(m.x[(size_t)f.b] - m.x[(size_t)f.a], f.axis), 0.3));
        }
    };
    double rz = 0.0;
    for (size_t s = 0; s < n; ++s) {
        const size_t i = cv[s];
        diag[s] = m.wall_area[i] / m.y[i] + 1e-9;
        pairs(s, [&](size_t, double a) { diag[s] += a; });
        r[s] = m.vol[i] - 0.5 * m.y[i] * m.wall_area[i];  // see the wall shear in pipe_fv
        p[s] = z[s] = r[s] / diag[s];
        rz += r[s] * z[s];
    }
    const double stop = 1e-20 * rz;
    for (size_t it = 0; it < 10 * n + 100 && rz > stop; ++it) {
        double pq = 0.0;
        for (size_t s = 0; s < n; ++s) {
            q[s] = diag[s] * p[s];
            pairs(s, [&](size_t j, double a) { q[s] -= a * p[j]; });
            pq += p[s] * q[s];
        }
        const double alpha = rz / pq;
        double next = 0.0;
        for (size_t s = 0; s < n; ++s) {
            u[s] += alpha * p[s];
            r[s] -= alpha * q[s];
            z[s] = r[s] / diag[s];
            next += r[s] * z[s];
        }
        for (size_t s = 0; s < n; ++s) p[s] = z[s] + next / rz * p[s];
        rz = next;
    }
    for (size_t s = 0; s < n; ++s) x[cv[s]] = std::max(u[s], 0.0);
    return x;
}

// Winding number of the closed shells around x: +-1 inside the fluid, 0 outside.
double winding(const std::vector<PipeFlowShell>& shells, const V3& x) {
    double omega = 0.0;
    for (const auto& s : shells)
        for (size_t t = 0; t + 2 < s.idx.size(); t += 3) {
            V3 r[3];
            for (int k = 0; k < 3; ++k) {
                const size_t o = (size_t)s.idx[t + k] * 3;
                if (o + 2 >= s.pos.size()) return 0.0;
                r[k] = V3{s.pos[o], s.pos[o + 1], s.pos[o + 2]} - x;
            }
            const double a = norm(r[0]), b = norm(r[1]), c = norm(r[2]);
            omega += 2.0 * std::atan2(dot(r[0], cross(r[1], r[2])),
                                      a * b * c + dot(r[0], r[1]) * c + dot(r[1], r[2]) * a +
                                          dot(r[2], r[0]) * b);
        }
    return omega / (4.0 * 3.14159265358979323846);
}

// Point `pl.n` into the fluid. On an end cap the cap itself says which side that is (also for a
// ring, whose centre is not in the fluid); a plane that cuts through the bore keeps the side it
// was given unless only the other one is inside.
void orient_end(const std::vector<PipeFlowShell>& shells, Plane& pl) {
    V3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (const auto& s : shells)
        for (size_t i = 0; i + 2 < s.pos.size(); i += 3) {
            const V3 p{s.pos[i], s.pos[i + 1], s.pos[i + 2]};
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    const double size = norm(hi - lo);
    if (!(size > 0.0) || !std::isfinite(size)) return;
    // A point of the cap facet nearest the plane point, else the plane point.
    V3 on = pl.p;
    double best = 1e300;
    for (const auto& s : shells)
        for (size_t t = 0; t + 2 < s.idx.size(); t += 3) {
            V3 P[3];
            bool flat = true;
            for (int k = 0; k < 3; ++k) {
                const size_t o = (size_t)s.idx[t + k] * 3;
                if (o + 2 >= s.pos.size()) return;
                P[k] = {s.pos[o], s.pos[o + 1], s.pos[o + 2]};
                flat = flat && std::abs(dot(P[k] - pl.p, pl.n)) < 2e-3 * size;
            }
            if (!flat || !(norm(cross(P[1] - P[0], P[2] - P[0])) > 0.0)) continue;
            const V3 c = (P[0] + P[1] + P[2]) * (1.0 / 3.0);
            if (norm(c - pl.p) < best) best = norm(c - pl.p), on = c;
        }
    const double step = 5e-3 * size;
    const bool ahead = std::abs(winding(shells, on + pl.n * step)) > 0.5,
               behind = std::abs(winding(shells, on - pl.n * step)) > 0.5;
    if (behind && !ahead) pl.n = pl.n * -1.0;
}

struct LineFit {
    bool ok = false;
    double a = 0.0, b = 0.0;  // p = a + b s
};
LineFit fit_line(const std::vector<double>& s, const std::vector<double>& p,
                 const std::vector<double>& w) {
    LineFit f;
    if (s.size() < 2) return f;
    double sw = 0, ss = 0, sp = 0, sss = 0, ssp = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        sw += w[i];
        ss += w[i] * s[i];
        sp += w[i] * p[i];
        sss += w[i] * s[i] * s[i];
        ssp += w[i] * s[i] * p[i];
    }
    const double den = sw * sss - ss * ss;
    if (!(std::abs(den) > 1e-12 * std::max(1.0, sw * sss))) return f;
    f.b = (sw * ssp - ss * sp) / den;
    f.a = (sp - f.b * ss) / sw;
    f.ok = std::isfinite(f.a) && std::isfinite(f.b);
    return f;
}

// The fluid volume as one binary STL, for a solver that runs outside this process.
bool save_stl(const std::vector<PipeFlowShell>& shells, const std::string& path) {
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary);
    uint32_t count = 0;
    for (const auto& s : shells) count += (uint32_t)(s.idx.size() / 3);
    const std::string header(80, ' ');
    out.write(header.data(), 80);
    out.write(reinterpret_cast<const char*>(&count), 4);
    for (const auto& s : shells)
        for (size_t t = 0; t + 2 < s.idx.size(); t += 3) {
            float facet[12] = {};  // readers take the normal from the vertex order
            for (int k = 0; k < 3; ++k) {
                const size_t o = (size_t)s.idx[t + k] * 3;
                if (o + 2 >= s.pos.size()) return false;
                for (int a = 0; a < 3; ++a) facet[3 + 3 * k + a] = s.pos[o + a];
            }
            const uint16_t attribute = 0;
            out.write(reinterpret_cast<const char*>(facet), sizeof facet);
            out.write(reinterpret_cast<const char*>(&attribute), 2);
        }
    return (bool)out.flush();
}

int solver_threads(size_t nodes) {
    if (nodes < 8 * 1024 || chudware::pool::shared().in_worker()) return 1;
    const uint64_t est = (uint64_t)((double)nodes * kBytesPerFluidCell);
    const auto plan = chudware::governor::plan_for(est, "pipe_flow", 0);
    int n = std::max(1, std::min(plan.workers, 8));
    if (const char* e = std::getenv("CHUDWARE_LBM_THREADS")) {
        const int requested = std::atoi(e);
        if (requested >= 1) n = std::min(n, requested);
    }
#ifndef CHUDWARE_HAVE_OPENMP
    n = std::min(n, chudware::pool::shared().max_workers());
#endif
    return n;
}

void write_progress_file(const std::string& path, int step, int total) {
    if (path.empty()) return;
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "{\"pct\":%d,\"step\":%d,\"n_steps\":%d,\"stage\":\"pipe_flow_solve\"}",
                  (int)std::lround(100.0 * step / std::max(1, total)), step, total);
    // Overwrite in place (same convention as flow_run.cpp's progress side-channel).
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (f) f << buf;
}

}  // namespace

json run_pipe_flow(const std::vector<PipeFlowShell>& world_shells, const json& params,
                   PipeRunLossFn one_d_fn) {
    try {
        // ── Parameters ───────────────────────────────────────────────────────────────────
        Plane inlet, outlet;
        if (!parse_plane(params, "inlet", inlet))
            return refuse("invalid_params",
                          "inlet must be {point:[x,y,z], normal:[dx,dy,dz]} (mm) on the inlet face");
        if (!parse_plane(params, "outlet", outlet))
            return refuse("invalid_params",
                          "outlet must be {point:[x,y,z], normal:[dx,dy,dz]} (mm) on the outlet face");
        const double rho_phys = params.value("density_kgm3", 0.0);
        const double mu_phys = params.value("viscosity_pas", 0.0);
        if (!std::isfinite(rho_phys) || rho_phys <= 0.0 || !std::isfinite(mu_phys) ||
            mu_phys <= 0.0)
            return refuse("invalid_params",
                          "fluid density_kgm3 and viscosity_pas must be positive (or pass a "
                          "known fluid name)");
        const std::string fluid_name = params.value("fluid", std::string("custom"));
        const bool has_u =
            params.contains("mean_velocity_ms") && !params["mean_velocity_ms"].is_null();
        const bool has_q = params.contains("flow_m3s") && !params["flow_m3s"].is_null();
        if (has_u == has_q)
            return refuse("invalid_params", "give exactly one of mean_velocity_ms or flow_m3s");
        const double u_given = has_u ? params["mean_velocity_ms"].get<double>() : 0.0;
        const double q_given = has_q ? params["flow_m3s"].get<double>() : 0.0;
        if ((has_u && !(u_given > 0.0 && std::isfinite(u_given))) ||
            (has_q && !(q_given > 0.0 && std::isfinite(q_given))))
            return refuse("invalid_params", "the inlet velocity / flow rate must be positive");
        const bool cells_given = params.contains("cells_across");
        const int cells_across = params.value("cells_across", kDefaultCellsAcross);
        if (cells_across < 4 || cells_across > 128)
            return refuse("invalid_params", "cells_across must be in [4, 128]");
        const double voxel_req = params.value("voxel_mm", 0.0);
        if (!std::isfinite(voxel_req) || voxel_req < 0.0)
            return refuse("invalid_params", "voxel_mm must be positive when given");
        const double max_fluid = params.value("max_fluid_cells", kDefaultMaxFluidCells);
        if (!(max_fluid >= 1000.0)) return refuse("invalid_params", "max_fluid_cells must be >= 1000");
        const int max_steps_req = params.value("max_steps", 0);
        const bool survey = params.value("survey", false);
        if (max_steps_req < 0) return refuse("invalid_params", "max_steps must be positive");
        const double roughness_mm = params.value("roughness_mm", 0.0);
        if (!std::isfinite(roughness_mm) || roughness_mm < 0.0)
            return refuse("invalid_params", "roughness_mm must be >= 0");
        const double tol = params.value("tolerance", 1e-3);
        if (!(tol > 0.0 && tol < 0.5))
            return refuse("invalid_params", "tolerance must be in (0, 0.5)");
        const std::string profile_req = params.value("inlet_profile", std::string("auto"));
        if (profile_req != "auto" && profile_req != "developed" && profile_req != "uniform")
            return refuse("invalid_params", "inlet_profile must be auto|developed|uniform");
        const std::string job_id = params.value("job_id", std::string());
        const std::string progress_path = params.value("progress_path", std::string());
        // Points to report velocity and pressure at (mm, world frame).
        std::vector<V3> probes;
        if (params.contains("probe_points") && !params["probe_points"].is_null()) {
            const json& list = params["probe_points"];
            if (!list.is_array() || list.size() > 1000)
                return refuse("invalid_params", "probe_points must be up to 1000 [x,y,z] points (mm)");
            for (const json& j : list) {
                V3 p;
                if (!parse_vec3(j, p))
                    return refuse("invalid_params", "each probe point must be [x,y,z] in mm");
                probes.push_back(p);
            }
        }
        // Optional 1-D comparison: the aicad.piping/1 document + run this bore came from.
        const bool has_piping = params.contains("piping") && !params["piping"].is_null();
        const std::string run_id =
            params.contains("run_id") && params["run_id"].is_string()
                ? params["run_id"].get<std::string>()
                : std::string();
        if (has_piping != !run_id.empty())
            return refuse("invalid_params", "piping and run_id go together (the run of the "
                                            "aicad.piping/1 document this fluid volume bores)");
        int piping_bends = 0;
        double run_d_mm = 0.0, run_in_straight_mm = 0.0, run_out_straight_mm = 0.0;
        if (has_piping) {
            if (!params["piping"].is_object())
                return refuse("invalid_params", "piping must be an aicad.piping/1 object");
            if (!one_d_fn)
                return refuse("one_d_unavailable",
                              "this build has no piping 1-D loss model; omit piping/run_id");
            // Validate the run up front (and count its bends); the estimate itself is
            // evaluated after the solve at the flow that was solved.
            const json probe = one_d_fn(params["piping"], run_id, rho_phys, mu_phys,
                                        has_q ? q_given : u_given * 1e-3, roughness_mm);
            if (!probe.value("ok", false))
                return refuse(probe.value("reason", std::string("invalid_piping")),
                              probe.value("hint", std::string()));
            piping_bends = probe.value("bends", 0);
            for (const auto& ft : probe["fittings"])
                if (ft.value("type", std::string()) == "elbow") piping_bends = std::max(piping_bends, 1);
            run_d_mm = probe.value("inner_dia_mm", 0.0);
            run_in_straight_mm = probe.value("inlet_straight_mm", 0.0);
            run_out_straight_mm = probe.value("outlet_straight_mm", 0.0);
        }
        double run_out_d_mm = run_d_mm;

        const std::string shells_out = params.value("shells_stl_path", std::string());
        if (!shells_out.empty() && !save_stl(world_shells, shells_out))
            return refuse("write_failed", "could not write " + shells_out);

        // Both normals point into the fluid from here on, whichever way they were given.
        orient_end(world_shells, inlet);
        orient_end(world_shells, outlet);

        // ── Solver frame: inlet axis -> +X, outlet axis in the XY plane ─────────────────
        // Straight runs, elbows and tees then present axis-aligned (and, at the inlet,
        // face-aligned) boundary planes to the grid whatever their world orientation.
        const V3 e1 = inlet.n;
        V3 t_out = outlet.n - e1 * dot(outlet.n, e1);
        if (norm(t_out) < 1e-6)
            t_out = std::abs(e1.x) < 0.9 ? V3{1.0, 0.0, 0.0} - e1 * e1.x
                                         : V3{0.0, 1.0, 0.0} - e1 * e1.y;
        const V3 e2 = t_out * (1.0 / norm(t_out));
        const V3 e3 = cross(e1, e2);
        auto to_local = [&](const V3& p) { return V3{dot(p, e1), dot(p, e2), dot(p, e3)}; };
        auto to_world = [&](const V3& p) { return e1 * p.x + e2 * p.y + e3 * p.z; };
        inlet.p = to_local(inlet.p);
        inlet.n = {1.0, 0.0, 0.0};
        outlet.p = to_local(outlet.p);
        outlet.n = to_local(outlet.n);
        outlet.n.z = 0.0;
        if (std::abs(outlet.n.x) < 1e-12) outlet.n.x = 0.0;
        if (std::abs(outlet.n.y) < 1e-12) outlet.n.y = 0.0;
        outlet.n = outlet.n * (1.0 / norm(outlet.n));
        std::vector<PipeFlowShell> shells(world_shells.size());
        for (size_t b = 0; b < world_shells.size(); ++b) {
            const auto& wp = world_shells[b].pos;
            auto& lp = shells[b].pos;
            lp.resize(wp.size());
            for (size_t i = 0; i + 2 < wp.size(); i += 3) {
                const V3 q = to_local(V3{wp[i], wp[i + 1], wp[i + 2]});
                lp[i] = (float)q.x;
                lp[i + 1] = (float)q.y;
                lp[i + 2] = (float)q.z;
            }
            shells[b].idx = world_shells[b].idx;
        }

        // ── Geometry: closed shells, volume, area, bbox ─────────────────────────────────
        if (shells.empty())
            return refuse("no_geometry", "pass stl_path or a doc_id with a solid fluid volume");
        std::vector<std::vector<uint32_t>> idx(shells.size());
        double vol = 0.0, area = 0.0;
        // Area moments of the wall about the inlet axis: a straight duct (reducers included) is
        // a surface of revolution about it — lateral centroid on the axis, isotropic spread.
        double m_y = 0.0, m_z = 0.0, m_yy = 0.0, m_zz = 0.0, m_yz = 0.0, across = 0.0;
        V3 lo, hi;
        auto measure = [&]() -> json {
            vol = area = m_y = m_z = m_yy = m_zz = m_yz = across = 0.0;
            lo = {1e300, 1e300, 1e300};
            hi = {-1e300, -1e300, -1e300};
            for (size_t b = 0; b < shells.size(); ++b) {
                const auto& s = shells[b];
                if (s.pos.size() < 9 || s.pos.size() % 3 || s.idx.size() < 3 || s.idx.size() % 3)
                    return refuse("invalid_geometry", "malformed triangle shell");
                const size_t nv = s.pos.size() / 3;
                for (uint32_t i : s.idx)
                    if ((size_t)i >= nv)
                        return refuse("invalid_geometry", "triangle index out of range");
                for (float val : s.pos)
                    if (!std::isfinite(val)) return refuse("invalid_geometry", "non-finite vertex");
                const size_t open = clean_shell(s, idx[b]);
                if (open)
                    return refuse("mesh_not_watertight",
                                  std::to_string(open) +
                                      " edge(s) are not shared by exactly two facets: the fluid "
                                      "volume must be one closed solid (e.g. "
                                      "piping_internal_volume or a capped bore); close the open "
                                      "ends and retry");
                double sv = 0.0;
                for (size_t t = 0; t < idx[b].size(); t += 3) {
                    V3 P[3];
                    for (int k = 0; k < 3; ++k) {
                        const size_t o = (size_t)idx[b][t + k] * 3;
                        P[k] = {s.pos[o], s.pos[o + 1], s.pos[o + 2]};
                        lo = {std::min(lo.x, P[k].x), std::min(lo.y, P[k].y),
                              std::min(lo.z, P[k].z)};
                        hi = {std::max(hi.x, P[k].x), std::max(hi.y, P[k].y),
                              std::max(hi.z, P[k].z)};
                    }
                    sv += dot(P[0], cross(P[1], P[2])) / 6.0;
                    const double ta = 0.5 * norm(cross(P[1] - P[0], P[2] - P[0]));
                    area += ta;
                    across += 0.5 * std::abs(cross(P[1] - P[0], P[2] - P[0]).x);
                    const double cy = (P[0].y + P[1].y + P[2].y) / 3.0 - inlet.p.y;
                    const double cz = (P[0].z + P[1].z + P[2].z) / 3.0 - inlet.p.z;
                    m_y += ta * cy;
                    m_z += ta * cz;
                    m_yy += ta * cy * cy;
                    m_zz += ta * cz * cz;
                    m_yz += ta * cy * cz;
                }
                vol += std::abs(sv);
            }
            if (!(vol > 0.0) || !(area > 0.0))
                return refuse("invalid_geometry", "the fluid volume encloses no volume");
            return nullptr;
        };
        if (json bad = measure(); !bad.is_null()) return bad;

        std::vector<std::string> warnings, caveats;
        const uint64_t mem_budget = chudware::governor::budget_bytes();
        const double mem_cells =
            mem_budget == UINT64_MAX ? max_fluid : (double)mem_budget / kBytesPerFluidCell;
        const double fluid_cap = std::max(1000.0, std::min(max_fluid, mem_cells));

        // ── Straight end legs of at least 5 D ─────────────────────────────────────────────
        // Loss coefficients include the fitting's downstream recovery and assume developed
        // inflow, and a constant-pressure outlet on a skewed or recirculating exit flow adds a
        // spurious loss. So unless the duct is straight and of constant section, its end legs
        // are lengthened to kEndLegDiameters diameters (as far as the cell budget allows) and dp
        // is read between the given end planes.
        double ext_in = 0.0, ext_out = 0.0;
        double leg_out_d = kEndLegDiameters;  // straight pipe wanted after the last fitting
        bool wake_cut = false;                // laminar, and that length did not fit
        bool straight = false;  // one constant section from inlet to outlet
        bool constant = false;  // the same section all along, bends included
        bool checked_step = false;  // the sudden round 1:2.6 expansion compared with a reference
        {
            const V3 off = outlet.p - inlet.p;
            const Section a = slice_section(shells, idx, {inlet.p + inlet.n * (1e-4 * norm(hi - lo)), inlet.n}, lo, hi);
            const double prism = a.area_mm2 * (hi.x - lo.x);
            straight = piping_bends == 0 && outlet.n.x < -0.9999 && off.x > 0.0 &&
                       std::abs(vol / prism - 1.0) < 0.005 &&
                       std::abs(area / (2.0 * a.area_mm2 + a.perimeter_mm * (hi.x - lo.x)) - 1.0) <
                           0.005;
            // A plate with a hole hardly shows in the volume and the wall area of a long pipe. But in a
            // straight pipe only the two ends face along it, and the plate adds to that area.
            const bool narrowed = straight && across > 1.05 * 2.0 * a.area_mm2;
            straight = straight && !narrowed;
            const auto round = [](const Section& c) {
                return 4.0 * std::acos(-1.0) * c.area_mm2 > 0.97 * c.perimeter_mm * c.perimeter_mm;
            };
            const Section b = slice_section(shells, idx, {outlet.p + outlet.n * (1e-4 * norm(hi - lo)), outlet.n}, lo, hi);
            // Swept along any path, a section has the same wall area per volume (Pappus).
            constant = straight || (!narrowed && std::abs(b.area_mm2 / a.area_mm2 - 1.0) < 0.02 &&
                                    std::abs((area - a.area_mm2 - b.area_mm2) * a.area_mm2 /
                                                 (a.perimeter_mm * vol) - 1.0) < 0.01);
            if (!straight && outlet.n.x < -0.9999 && off.x > 0.0 && round(a)) {
                const double ratio = std::sqrt(b.area_mm2 / a.area_mm2);
                if (round(b) && std::hypot(off.y, off.z) < 0.01 * b.perimeter_mm &&
                    ratio > 2.5 && ratio < 2.7) {
                    // A step at this distance gives the volume; only a sudden one the wall area.
                    const double first = (b.area_mm2 * off.x - vol) / (b.area_mm2 - a.area_mm2);
                    const double sudden = a.perimeter_mm * first + b.perimeter_mm * (off.x - first) +
                                          2.0 * b.area_mm2;
                    checked_step = first > 0.0 && first < off.x && std::abs(area / sudden - 1.0) < 0.01;
                }
            }
            if (!has_piping && !straight) {
                // No legs are known, so each end gets the full length.
                run_d_mm = a.perimeter_mm > 0.0 ? 4.0 * a.area_mm2 / a.perimeter_mm : 0.0;
                run_out_d_mm = b.perimeter_mm > 0.0 ? 4.0 * b.area_mm2 / b.perimeter_mm : 0.0;
            }
        }
        if (run_d_mm > 0.0 && run_out_d_mm > 0.0 && !straight) {
            // A uniform inlet profile asks for the entrance loss at the given plane.
            const double want_in = profile_req == "uniform" ? 0.0 :
                std::max(0.0, kEndLegDiameters * run_d_mm - run_in_straight_mm);
            const double bore_mm2 = std::acos(-1.0) / 4.0 * run_d_mm * run_d_mm;
            const double re_out = (has_u ? u_given : q_given / (bore_mm2 * 1e-6)) * rho_phys /
                                  mu_phys * run_d_mm * 1e-3 * run_d_mm / run_out_d_mm;
            if (re_out < 2300.0) leg_out_d = laminar_wake_diameters(re_out);
            const double full_out = std::max(0.0, leg_out_d * run_out_d_mm - run_out_straight_mm);
            double want_out = std::min(full_out, kMaxWakeDiameters * run_out_d_mm);
            {
                // A long leg must not blow up the grid's bounding box, which would coarsen the cells.
                const double h = voxel_req > 0.0 ? voxel_req : std::min(run_d_mm, run_out_d_mm) / cells_across;
                const auto box = [&](double leg) {
                    const V3 end = outlet.p - outlet.n * leg;
                    const double r = 0.5 * run_out_d_mm;
                    return ((std::max(hi.x, end.x + r) - std::min(lo.x, end.x - r)) / h + 6.0) *
                           ((std::max(hi.y, end.y + r) - std::min(lo.y, end.y - r)) / h + 6.0) *
                           ((std::max(hi.z, end.z + r) - std::min(lo.z, end.z - r)) / h + 6.0);
                };
                while (want_out > kEndLegDiameters * run_out_d_mm && box(want_out) > 0.8 * kMaxDenseCells)
                    want_out *= 0.9;
            }
            if (want_in + want_out > 0.0) {
                // Cell budget at the resolution the run will get.
                const double v_pred = voxel_req > 0.0 ? voxel_req : std::min(run_d_mm, run_out_d_mm) / cells_across;
                const double quarter_pi = 0.25 * 3.14159265358979323846;
                const double legs = quarter_pi * (run_d_mm * run_d_mm * want_in +
                                                  run_out_d_mm * run_out_d_mm * want_out);
                const double room = fluid_cap * v_pred * v_pred * v_pred - vol;
                double scale = 1.0;
                if (legs > room) scale = std::max(0.0, room / legs);
                const double tol = std::max(1e-3, 2e-3 * run_d_mm);
                if (want_in * scale > 0.0 &&
                    extrude_cap(shells, inlet.p, inlet.n, want_in * scale, tol))
                    ext_in = want_in * scale;
                if (want_out * scale > 0.0 &&
                    extrude_cap(shells, outlet.p, outlet.n, want_out * scale, tol))
                    ext_out = want_out * scale;
                wake_cut = re_out < 2300.0 && ext_out < full_out;
                if ((want_in > 0.0 && ext_in < want_in) || (full_out > 0.0 && ext_out < full_out)) {
                    warnings.push_back("end_legs_short");
                    caveats.push_back(
                        "The straight end legs could not all be extended to " +
                        fmt("%.0f", kEndLegDiameters) + " D and " + fmt("%.0f", leg_out_d) +
                        " D (inlet +" + fmt("%.0f", ext_in) +
                        " of " + fmt("%.0f", want_in) + " mm, outlet +" + fmt("%.0f", ext_out) +
                        " of " + fmt("%.0f", full_out) + " mm: " +
                        (scale < 1.0 || (ext_out > 0.0 && ext_out >= 0.999 * want_out && want_out < full_out)
                             ? "cell budget"
                             : "no planar end cap on the port plane") +
                        "); " + (wake_cut ? "part of the last fitting's loss is missing."
                                                : "losses next to a short leg read high."));
                }
                if (ext_in > 0.0 || ext_out > 0.0)
                    if (json bad = measure(); !bad.is_null()) return bad;
            }
        }
        // Hydraulic diameter of the passage; the narrower end governs the resolution.
        double d_est = 4.0 * vol / area;
        if (run_d_mm > 0.0 && run_out_d_mm > 0.0)
            d_est = std::min({d_est, run_d_mm, run_out_d_mm});
        const bool bent = !straight;  // bends, area changes and any other fitting

        // ── Voxel size + budgets ─────────────────────────────────────────────────────────
        const V3 ext = hi - lo;
        auto dense_cells = [&](double vx) {
            return (ext.x / vx + 6.0) * (ext.y / vx + 6.0) * (ext.z / vx + 6.0);
        };
        double v = voxel_req;
        if (v > 0.0) {
            if (vol / (v * v * v) > fluid_cap || dense_cells(v) > kMaxDenseCells) {
                double v_min = std::cbrt(vol / fluid_cap);
                while (dense_cells(v_min) > kMaxDenseCells) v_min *= 1.05;
                return refuse("grid_too_large",
                              "voxel_mm " + fmt("%.3g", v) + " needs ~" +
                                  fmt("%.3g", vol / (v * v * v)) +
                                  " fluid cells; raise voxel_mm to at least " +
                                  fmt("%.3g", v_min) + " mm or simulate a shorter section");
            }
        } else {
            v = d_est / cells_across;
            double v_final = std::max(v, std::cbrt(vol / fluid_cap));
            while (dense_cells(v_final) > kMaxDenseCells) v_final *= 1.05;
            if (v_final > v * 1.0001) {
                warnings.push_back("grid_coarsened");
                caveats.push_back("Voxel coarsened from " + fmt("%.3g", v) + " to " +
                                  fmt("%.3g", v_final) +
                                  " mm to fit the cell/memory budget (max_fluid_cells, "
                                  "CHUDWARE_MEM_FRAC); simulate a shorter section for more "
                                  "resolution.");
            }
            v = v_final;
        }
        if (d_est / v < 3.0)
            return refuse("grid_too_coarse",
                          "the flow passage (~" + fmt("%.3g", d_est) +
                              " mm) spans fewer than 3 voxels at " + fmt("%.3g", v) +
                              " mm; lower voxel_mm or simulate a shorter section of the network");
        {
            std::string why;
            if (!chudware::governor::admit((uint64_t)(vol / (v * v * v) * kBytesPerFluidCell +
                                                      dense_cells(v) * kBytesPerDenseCell),
                                           "pipe-flow grid", why))
                return refuse("insufficient_memory", why);
        }

        // ── Open the ends: the caps move out of the way so that the planes cut open pipe ──
        for (Plane* pl : {&inlet, &outlet}) {
            V3 p = pl->p;
            extrude_cap(shells, p, pl->n, 4.0 * v, 1.5 * v);
        }
        if (json bad = measure(); !bad.is_null()) return bad;

        // ── Grid: the inlet plane is a grid plane ────────────────────────────────────────
        Grid g;
        g.v = v;
        g.o = {inlet.p.x - v * std::ceil((inlet.p.x - lo.x) / v + 2.0), lo.y - 2.0 * v,
               lo.z - 2.0 * v};
        g.nx = (int)std::ceil((hi.x + 2.0 * v - g.o.x) / v) + 1;
        g.ny = (int)std::ceil((hi.y + 2.0 * v - g.o.y) / v) + 1;
        g.nz = (int)std::ceil((hi.z + 2.0 * v - g.o.z) / v) + 1;
        if ((double)g.nx * g.ny * g.nz > kMaxDenseCells * 1.2)
            return refuse("grid_too_large",
                          "the voxel grid bounding the fluid volume is too large; raise "
                          "voxel_mm or simulate a shorter section");
        report_progress("pipe_flow_voxelize");
        std::vector<pipefv::Shell> views;
        for (size_t b = 0; b < shells.size(); ++b) views.push_back({&shells[b].pos, &idx[b]});
        const pipefv::CutGrid cut = pipefv::cut_grid(g, views);
        std::vector<uint8_t> state(g.size(), kSolid);
        std::vector<size_t> fluid;
        for (size_t c = 0; c < state.size(); ++c)
            if (cut.fraction[c] >= 0.5f) state[c] = kFluid, fluid.push_back(c);
        if (fluid.empty())
            return refuse("no_fluid_cells", "no voxel center falls inside the fluid volume at " +
                                                fmt("%.3g", v) + " mm; lower voxel_mm");
        report_progress("pipe_flow_voxelize", fluid.size());

        // ── Inlet / outlet layers ────────────────────────────────────────────────────────
        const double seed_limit = std::max(3.0 * v, d_est);
        auto no_cells = [&](const Plane& pl, const std::string& which) {
            return refuse("no_" + which + "_cells",
                          "the " + which + " plane at " + vec_str(to_world(pl.p)) +
                              " (normal " + vec_str(to_world(pl.n)) +
                              ") does not cut the fluid volume within " +
                              fmt("%.3g", seed_limit) + " mm; put the point on the " + which +
                              " end face and the normal along the pipe axis");
        };
        std::vector<size_t> in_cells = plane_layer(g, state, fluid, inlet, seed_limit);
        if (in_cells.empty()) return no_cells(inlet, "inlet");
        std::vector<size_t> out_cells = plane_layer(g, state, fluid, outlet, seed_limit);
        if (out_cells.empty()) return no_cells(outlet, "outlet");
        {
            std::vector<size_t> both;
            std::set_intersection(in_cells.begin(), in_cells.end(), out_cells.begin(),
                                  out_cells.end(), std::back_inserter(both));
            if (!both.empty())
                return refuse("inlet_outlet_overlap",
                              "the inlet and outlet planes select the same voxels; move them "
                              "apart along the flow path");
        }

        // ── What is solved: everything reachable from the inlet layer between the planes ──
        std::vector<uint8_t> kind(g.size(), pipefv::kDrop);
        const auto depth = [&](size_t c, const Plane& pl) {
            return dot(g.center(c) - pl.p, pl.n) / v;
        };
        const auto each_near = [&](size_t c, auto visit) {
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dz = -1; dz <= 1; ++dz) {
                        const size_t nb = g.step(c, dx, dy, dz);
                        if (nb != SIZE_MAX) visit(nb);
                    }
        };
        // The first cells beyond an end plane, over the section and its wall.
        const auto mark_end = [&](const std::vector<size_t>& layer, const Plane& pl, uint8_t as) {
            double first = std::numeric_limits<double>::infinity();
            for (size_t c : layer) first = std::min(first, depth(c, pl));
            std::vector<size_t> open = layer, rim;
            std::vector<uint8_t> seen(g.size(), 0);
            for (size_t c : layer) seen[c] = 1;
            while (!open.empty()) {
                const size_t c = open.back();
                open.pop_back();
                each_near(c, [&](size_t nb) {
                    const double d = depth(nb, pl);
                    if (seen[nb] || d > first - 1e-6 || d < first - 2.6) return;
                    seen[nb] = 1;
                    kind[nb] = as;
                    if (cut.fraction[nb] > 0.0f) open.push_back(nb);
                    else rim.push_back(nb);
                });
            }
            for (size_t c : rim)
                each_near(c, [&](size_t nb) {
                    const double d = depth(nb, pl);
                    if (!seen[nb] && d <= first - 1e-6 && d >= first - 2.6 &&
                        cut.fraction[nb] <= 0.0f)
                        seen[nb] = 1, kind[nb] = as;
                });
        };
        mark_end(in_cells, inlet, pipefv::kInlet);
        mark_end(out_cells, outlet, pipefv::kOutlet);
        std::vector<size_t> cell;  // node -> grid cell
        std::vector<int32_t> node_of(g.size(), -1);
        const auto take = [&](size_t c) {
            kind[c] = pipefv::kKeep;
            node_of[c] = (int32_t)cell.size();
            cell.push_back(c);
        };
        for (size_t c : in_cells) take(c);
        const size_t strides[3] = {(size_t)g.ny * g.nz, (size_t)g.nz, 1};
        for (size_t k = 0; k < cell.size(); ++k)
            for (int a = 0; a < 3; ++a)
                for (int side : {0, 1}) {
                    const size_t c = cell[k], nb = side ? c + strides[a] : c - strides[a];
                    if (nb >= g.size() || kind[nb] != pipefv::kDrop || !(cut.fraction[nb] > 0.0f))
                        continue;
                    if (pipefv::open_face(g, cut, side ? nb : c, a) > 0.0) take(nb);
                }
        const pipefv::Mesh M = pipefv::build_mesh(g, views, cut, kind);
        if (!M.n_inlet) return no_cells(inlet, "inlet");
        if (!M.n_outlet)
            return refuse("inlet_outlet_disconnected",
                          "no fluid path connects the inlet layer to the outlet layer at " +
                              fmt("%.3g", v) +
                              " mm voxels; check both planes sit on the same passage, or lower "
                              "voxel_mm if a narrow section closes up");
        if (M.cells() < 2 * in_cells.size() + 8)
            return refuse("pipe_too_short",
                          "fewer than 2 voxels between the inlet and outlet planes; "
                          "lower voxel_mm or move the planes apart");
        const size_t N = M.cells();
        {
            // Thin sections can occupy more cells than the volume estimate.
            std::string why;
            if ((double)N > 1.2 * vol / (v * v * v) &&
                !chudware::governor::admit((uint64_t)((double)N * kBytesPerFluidCell),
                                           "pipe-flow grid", why))
                return refuse("insufficient_memory", why);
        }

        // ── Flow path: cross-sections are level sets of the potential between the ends, and
        // the path runs through their centres ────────────────────────────────────────────────
        const int threads = solver_threads(N);
        const pipefv::Potential pot = pipefv::path_potential(M, g, threads);
        std::vector<int32_t> slice_of(N);
        std::vector<double> slice_s, slice_vol, slice_len;  // centre distance (mm), volume, length
        double path_mm = 0.0;
        {
            std::vector<int32_t> order(N);
            std::iota(order.begin(), order.end(), 0);
            std::sort(order.begin(), order.end(), [&](int32_t a, int32_t b) {
                return pot.value[(size_t)a] != pot.value[(size_t)b]
                           ? pot.value[(size_t)a] < pot.value[(size_t)b]
                           : a < b;
            });
            // Slices about one voxel long.
            std::vector<double> slice_phi;
            for (size_t k = 0; k < N;) {
                double w = 0.0, w2 = 0.0, vol_sum = 0.0, phi = 0.0;
                const double start = pot.value[(size_t)order[k]];
                for (; k < N; ++k) {
                    const size_t i = (size_t)order[k];
                    if (w > 0.0 && pot.value[i] - start > 0.9 * w2 / w) break;
                    const double a = norm(pot.grad[i]);
                    slice_of[i] = (int32_t)slice_vol.size();
                    w += a * M.vol[i];
                    w2 += a * a * M.vol[i];
                    phi += pot.value[i] * M.vol[i];
                    vol_sum += M.vol[i];
                }
                slice_vol.push_back(vol_sum);
                slice_phi.push_back(phi / vol_sum);
            }
            // Path centres half a diameter apart, each from the cells of three slices moved along
            // the flow onto the middle one (flux weights keep stagnant corners out). Between two
            // centres the length goes by volume.
            const size_t ns = slice_vol.size();
            const size_t stride = std::max<size_t>(1, (size_t)std::lround(0.5 * d_est / v));
            std::vector<int32_t> node_at(ns, -1);
            std::vector<size_t> nodes;
            for (size_t k = 0; k < ns; k += stride) {
                if (k > 0 && ns - 1 - k < stride / 2 + 1) k = ns - 1;
                node_at[k] = (int32_t)nodes.size();
                nodes.push_back(k);
                if (k == ns - 1) break;
                if (k + stride > ns - 1) k = ns - 1 - stride;
            }
            std::vector<V3> centre(nodes.size());
            std::vector<double> weight(nodes.size(), 0.0);
            for (size_t i = 0; i < N; ++i)
                for (int d = -1; d <= 1; ++d) {
                    const int k = slice_of[i] + d;
                    if (k < 0 || k >= (int)ns || node_at[(size_t)k] < 0) continue;
                    const size_t c = (size_t)node_at[(size_t)k];
                    const double g2 = dot(pot.grad[i], pot.grad[i]);
                    if (!(g2 > 0.0)) continue;
                    const V3 on = pot.grad[i] * ((slice_phi[(size_t)k] - pot.value[i]) / g2);
                    if (norm(on) > 3.0) continue;
                    const double w = std::sqrt(g2) * M.vol[i];
                    centre[c] = centre[c] + (M.x[i] + on) * w;
                    weight[c] += w;
                }
            for (size_t c = 0; c < nodes.size(); ++c)
                centre[c] = g.o + centre[c] * (v / std::max(weight[c], 1e-300));
            slice_s.assign(ns, 0.0);
            slice_s[0] = std::max(0.0, dot(centre[0] - inlet.p, inlet.n));
            for (size_t c = 1; c < nodes.size(); ++c) {
                const double len = norm(centre[c] - centre[c - 1]), s0 = slice_s[nodes[c - 1]];
                double all = 0.0, run = 0.0;
                for (size_t k = nodes[c - 1] + 1; k <= nodes[c]; ++k)
                    all += 0.5 * (slice_vol[k - 1] + slice_vol[k]);
                for (size_t k = nodes[c - 1] + 1; k <= nodes[c]; ++k) {
                    run += 0.5 * (slice_vol[k - 1] + slice_vol[k]);
                    slice_s[k] = s0 + len * run / all;
                }
            }
            path_mm = slice_s[ns - 1] + std::max(0.0, dot(centre.back() - outlet.p, outlet.n));
            if (straight) {  // the length is known
                const double k = dot(outlet.p - inlet.p, inlet.n) / path_mm;
                for (double& s : slice_s) s *= k;
                path_mm *= k;
            }
            for (size_t k = 0; k < slice_s.size(); ++k) {
                const double a = k ? 0.5 * (slice_s[k - 1] + slice_s[k]) : 0.0;
                const double b = k + 1 < slice_s.size() ? 0.5 * (slice_s[k] + slice_s[k + 1]) : path_mm;
                slice_len.push_back(std::max(b - a, 0.05 * v));
            }
        }

        // ── Sections: area + wetted perimeter from the exact mesh cuts ────────────────────
        const auto section_at = [&](const Plane& pl, const std::vector<size_t>& layer) {
            V3 blo{1e300, 1e300, 1e300}, bhi{-1e300, -1e300, -1e300};
            for (size_t c : layer) {
                const V3 ctr = g.center(c);
                blo = {std::min(blo.x, ctr.x), std::min(blo.y, ctr.y), std::min(blo.z, ctr.z)};
                bhi = {std::max(bhi.x, ctr.x), std::max(bhi.y, ctr.y), std::max(bhi.z, ctr.z)};
            }
            Plane at = pl;
            at.p = pl.p + pl.n * (0.5 * v);
            const V3 pad{2.0 * v, 2.0 * v, 2.0 * v};
            return slice_section(shells, idx, at, blo - pad, bhi + pad);
        };
        const Section sec = section_at(inlet, in_cells), sec_out = section_at(outlet, out_cells);
        double area_mm2 = sec.area_mm2, dh_mm = 0.0;
        if (sec.area_mm2 > 0.0 && sec.perimeter_mm > 0.0) {
            dh_mm = 4.0 * sec.area_mm2 / sec.perimeter_mm;
        } else {
            area_mm2 = (double)in_cells.size() * v * v;
            dh_mm = d_est;
            warnings.push_back("inlet_section_estimated");
            caveats.push_back("The inlet plane cut no clean mesh section; the inlet area is the "
                              "voxel count and the hydraulic diameter is 4V/S of the volume.");
        }
        const double area_out_mm2 = sec_out.area_mm2 > 0.0 ? sec_out.area_mm2 : area_mm2;
        shells.clear();
        idx.clear();
        const double area_m2 = area_mm2 * 1e-6;
        const double u_phys = has_u ? u_given : q_given / area_m2;
        const double nu_phys = mu_phys / rho_phys;
        const double re_phys = u_phys * (dh_mm * 1e-3) / nu_phys;
        const std::string regime =
            re_phys < 2300.0 ? "laminar" : (re_phys <= 4000.0 ? "transitional" : "turbulent");
        if (re_phys >= 2300.0 && bent && !survey) {
            // Measured: 10 to 50 % low on bends and area changes, and never checked on orifices,
            // valves, tees or chambers. No number is better than one that undersizes a pump.
            json out = refuse(
                "openfoam_required",
                std::string(re_phys < 4000.0
                                ? "Use a handbook loss: Re 2300 to 4000 is transitional and no "
                                  "steady model predicts it"
                                : "Use OpenFOAM or a handbook loss for turbulent bends, area "
                                  "changes and fittings") +
                    " (Re " + fmt("%.0f", re_phys) +
                    "). The built-in solver reads such losses 10 to 50% low, so it gives none. The "
                    "run_pipe_flow tool solves turbulent bends and area changes with OpenFOAM; "
                    "piping_solve and piping_fitting_k give the handbook loss.");
            out["reynolds"] = re_phys;
            return out;
        }
        const double d_lat = dh_mm / v;
        const double l_lat = path_mm / v;
        const bool turbulent = re_phys >= 2300.0;
        // The solve is laminar up to Re 2300, so its friction is too.
        const auto friction = [&](double relative_roughness) {
            return turbulent ? darcy_friction_factor(re_phys, relative_roughness) : 64.0 / re_phys;
        };
        const double f_smooth = friction(roughness_mm / dh_mm);

        // Open area (cells) along the path, over three slices.
        const auto slice_area = [&](size_t k) {
            double vs = 0.0, ls = 0.0;
            for (size_t j = k ? k - 1 : 0; j <= std::min(k + 1, slice_s.size() - 1); ++j)
                vs += slice_vol[j], ls += slice_len[j] / v;
            return vs / ls;
        };

        // ── Inflow profile ───────────────────────────────────────────────────────────────
        pipefv::Config cfg;
        cfg.turbulent = turbulent;
        cfg.nu = d_lat / re_phys;
        cfg.ks = roughness_mm / v;
        cfg.radius = 0.5 * d_lat;
        cfg.f_guess = f_smooth;
        cfg.tol = tol;
        cfg.inlet_flux = area_mm2 / (v * v);
        cfg.inlet_u.assign(M.n_inlet, 1.0);
        std::string profile_used = "uniform";
        const double n_pow =
            std::clamp(-1.7 + 1.8 * std::log10(std::max(re_phys, 4000.0)), 6.0, 10.0);
        const auto inlet_cv = [&](size_t k) { return (size_t)M.face[M.n_interior + k].a; };
        if (profile_req != "uniform") {
            if (!turbulent) {
                const std::vector<double> prof = developed_profile(M);
                for (size_t k = 0; k < M.n_inlet; ++k) cfg.inlet_u[k] = prof[inlet_cv(k)];
                profile_used = "developed_laminar";
            } else {
                for (size_t k = 0; k < M.n_inlet; ++k)
                    cfg.inlet_u[k] =
                        std::pow(std::min(1.0, M.y[inlet_cv(k)] / cfg.radius), 1.0 / n_pow);
                profile_used = "power_law_1/" + fmt("%.1f", n_pow);
            }
        }
        std::string inflow = profile_used;
        int k_recycle = 0;  // recycle plane, cells downstream of the inlet
        if (turbulent && profile_req != "uniform") {
            // Recycling plane: up to 4 hydraulic diameters (60% of the straight inlet leg —
            // the run of +X cells that keeps the whole inlet section) downstream.
            int k_max = 0;
            for (int k = 1; k < g.nx; ++k) {
                bool same = true;
                for (size_t c : in_cells) {
                    const size_t t = g.step(c, k, 0, 0);
                    if (t == SIZE_MAX || node_of[t] < 0 ||
                        std::abs(cut.fraction[t] - cut.fraction[c]) > 0.05f) {
                        same = false;
                        break;
                    }
                }
                if (!same) break;
                k_max = k;
            }
            const int k_r = (int)std::min(0.6 * k_max, 4.0 * d_lat);
            if (k_r >= std::max(3.0, d_lat)) {
                k_recycle = k_r;
                cfg.recycle.assign(M.n_inlet, -1);
                for (size_t k = 0; k < M.n_inlet; ++k) {
                    const V3 xf = M.face[M.n_interior + k].x;
                    cfg.recycle[k] = M.cv_of[g.at((int)std::floor(xf.x + 0.5) + k_r,
                                                  (int)std::floor(xf.y), (int)std::floor(xf.z))];
                }
                inflow = "recycled_developed (" + fmt("%.1f", k_r / d_lat) + " D_h downstream)";
            }
        }

        // ── Initial field: the mean speed along the path, the profile across it ──────────
        std::vector<V3> u0(N);
        std::vector<double> p0(N);
        const double a_in = cfg.inlet_flux;
        for (size_t i = 0; i < N; ++i) {
            const size_t k = (size_t)slice_of[i];
            const double gn = norm(pot.grad[i]);
            const V3 t = gn > 0.0 ? pot.grad[i] * (1.0 / gn) : inlet.n;
            const double eta = std::min(1.0, M.y[i] / cfg.radius);
            const double shape = turbulent ? 1.22 * std::pow(eta, 1.0 / n_pow) : 2.0 * eta * (2.0 - eta);
            u0[i] = t * (shape * std::min(4.0, a_in / slice_area(k)));
            p0[i] = f_smooth / d_lat * 0.5 * std::max(0.0, l_lat - slice_s[k] / v);
        }

        const SimCancelToken cancel_tok = sim_job_register(job_id);
        struct JobGuard {
            const std::string& id;
            const SimCancelToken& token;
            ~JobGuard() { sim_job_unregister(id, token); }
        } job_guard{job_id, cancel_tok};
        std::function<bool()> should_cancel;
        if (cancel_tok) should_cancel = [cancel_tok] { return cancel_tok->load(); };

        cfg.threads = threads;
        cfg.max_iterations = survey ? 1 : max_steps_req > 0 ? max_steps_req : 3000;
        const double p_scale = rho_phys * u_phys * u_phys;
        auto last_beat = std::chrono::steady_clock::now();
        const auto on_iteration = [&](int it, double dp, double residual) {
            const auto now = std::chrono::steady_clock::now();
            if (it > 1 && std::chrono::duration<double>(now - last_beat).count() < 1.0) return;
            last_beat = now;
            if (progress_enabled()) {
                auto event = progress_detail::event("pipe_flow_solve", N);
                event["pct"] = 100.0 * it / cfg.max_iterations;
                event["step"] = it;
                event["n_steps"] = cfg.max_iterations;
                event["iteration"] = {{"index", it},
                                      {"max", cfg.max_iterations},
                                      {"objective", dp * p_scale},
                                      {"metrics", {{"dp_pa", dp * p_scale}, {"residual", residual}}}};
                progress_detail::emit(event);
            }
            write_progress_file(progress_path, it, cfg.max_iterations);
        };
        using Stop = pipefv::Result::Stop;
        const pipefv::Result S = pipefv::solve(M, g, cfg, std::move(u0), std::move(p0),
                                               should_cancel, on_iteration);
        if (S.stop == Stop::Cancelled)
            return json{{"ok", false},
                        {"reason", "cancelled"},
                        {"hint", "sim_cancel stopped the run at step " + std::to_string(S.iterations)},
                        {"steps", S.iterations}};
        if (S.stop == Stop::LowMemory)
            return refuse("insufficient_memory",
                          "pipe flow stopped at step " + std::to_string(S.iterations) +
                              " because available memory fell below the safety margin. "
                              "Close other applications or raise voxel_mm and try again.");
        if (S.stop == Stop::Diverged)
            return refuse("solver_diverged",
                          "the solution blew up at step " + std::to_string(S.iterations) +
                              "; change voxel_mm or cells_across");
        const bool converged = S.stop == Stop::Converged;
        write_progress_file(progress_path, cfg.max_iterations, cfg.max_iterations);
        if (progress_enabled()) {
            auto event = progress_detail::event("pipe_flow_solve", N);
            event["pct"] = 100.0;
            event["step"] = S.iterations;
            event["n_steps"] = cfg.max_iterations;
            progress_detail::emit(event);
        }

        // ── Post-processing (solver -> physical) ─────────────────────────────────────────
        const double mass_imbalance = S.continuity;
        // Pressure by flow-path distance: volume means over the slices, each cell's pressure
        // carried along the path to the slice centre.
        const size_t nbins = slice_s.size();
        std::vector<double> bs(nbins, 0.0), bp(nbins, 0.0), bw(nbins, 0.0), bphi(nbins, 0.0);
        for (size_t i = 0; i < N; ++i) bphi[(size_t)slice_of[i]] += pot.value[i] * M.vol[i];
        for (size_t i = 0; i < N; ++i) {
            const size_t k = (size_t)slice_of[i];
            const double g2 = dot(pot.grad[i], pot.grad[i]);
            const double carry = g2 > 0.0 ? (bphi[k] / slice_vol[k] - pot.value[i]) / g2 : 0.0;
            const V3 step = pot.grad[i] * carry;
            const double lim = std::min(1.0, 1.0 / std::max(norm(step), 1e-12));
            bs[k] += slice_s[k] * M.vol[i];
            bp[k] += (S.p[i] + lim * dot(S.grad_p[i], step)) * p_scale * M.vol[i];
            bw[k] += M.vol[i];
        }
        std::vector<double> ps, pp, pw;
        for (size_t k = 0; k < nbins; ++k)
            if (bw[k] > 0) {
                ps.push_back(bs[k] / bw[k]);
                pp.push_back(bp[k] / bw[k]);
                pw.push_back(bw[k]);
            }
        // Extrapolate each end to its plane with a line fit over the nearest few voxels.
        auto window_fit = [&](double s0, double s1) {
            std::vector<double> s, p, w;
            for (size_t k = 0; k < ps.size(); ++k)
                if (ps[k] >= s0 && ps[k] <= s1) {
                    s.push_back(ps[k]);
                    p.push_back(pp[k]);
                    w.push_back(pw[k]);
                }
            return fit_line(s, p, w);
        };
        const double s_first = ps.empty() ? 0.0 : ps.front();
        const LineFit fit_in = window_fit(s_first, s_first + 3.0 * v);
        const LineFit fit_out = window_fit(path_mm - 4.0 * v, path_mm);
        double p_in_plane = fit_in.ok ? fit_in.a : S.dp * p_scale;
        // Recycled (fully developed) turbulent inflow: the pressure falls linearly along the
        // inlet leg; the line fitted between the inlet and the recycle plane gives both its
        // developed gradient and the inlet-plane pressure.
        double developed_grad_pa_mm = std::numeric_limits<double>::quiet_NaN();
        if (k_recycle > 0) {
            const LineFit leg = window_fit(0.25 * k_recycle * v, k_recycle * v);
            if (leg.ok && leg.b < 0.0) {
                developed_grad_pa_mm = -leg.b;
                p_in_plane = leg.a;
            }
        }
        const double p_out_plane = fit_out.ok ? fit_out.a + fit_out.b * path_mm : 0.0;
        const double dp_domain = p_in_plane - p_out_plane;
        // Extended piping run: dp between the run's own end planes (s = ext_in and
        // path - ext_out along the flow path). Inlet: the developed inflow line carried to the
        // run's inlet plane. Outlet: the developed downstream line — fitted over the far half
        // of the final straight (run leg + extension) — extrapolated back to the run's outlet
        // plane, the way a fitting's K (with its downstream recovery) is measured.
        const bool round = area_mm2 / (std::acos(-1.0) / 4.0 * dh_mm * dh_mm) < 1.05;
        const double s_run_in = ext_in, s_run_out = path_mm - ext_out;
        double p_run_in = p_in_plane, p_run_out = p_out_plane;
        if (ext_in > 0.0) {
            if (std::isfinite(developed_grad_pa_mm)) {
                p_run_in = p_in_plane - developed_grad_pa_mm * s_run_in;
            } else {
                const LineFit at = window_fit(s_run_in - 1.5 * v, s_run_in + 1.5 * v);
                if (at.ok) p_run_in = at.a + at.b * s_run_in;
            }
        }
        if (ext_out > 0.0) {
            const double tail = ext_out + std::max(0.0, run_out_straight_mm);
            LineFit down = window_fit(path_mm - 0.5 * tail, path_mm - 2.0 * v);
            if (!down.ok) down = window_fit(s_run_out - 1.5 * v, s_run_out + 1.5 * v);
            if (down.ok) p_run_out = down.a + down.b * s_run_out;
            // Round laminar pipe: carry the far-end pressure back with the exact gradient, 64/Re. A
            // line through a fading wake is too steep and took a tenth off K; the gradient of the
            // short inlet leg has not settled, which 70 D of outlet turned into a tenth too much.
            const LineFit end = window_fit(path_mm - dh_mm, path_mm - 2.0 * v);
            if (!turbulent && constant && round && end.ok) {
                const double s_end = path_mm - 0.5 * dh_mm;
                p_run_out = end.a + end.b * s_end +
                            f_smooth / dh_mm * 0.5 * rho_phys * u_phys * u_phys * (s_end - s_run_out);
            }
        }
        const double dp_pa = p_run_in - p_run_out;
        // What a gauge at each end plane would read: the wake beyond the outlet plane is left out.
        double dp_ends_pa = dp_pa;
        if (ext_out > 0.0) {
            const LineFit at = window_fit(s_run_out - 1.5 * v, s_run_out + 1.5 * v);
            if (at.ok) dp_ends_pa = p_run_in - (at.a + at.b * s_run_out);
        }
        const double run_path_mm = s_run_out - s_run_in;
        // Profile along the run (s from the run's inlet plane, gauge to its outlet plane); an
        // extended run's legs show as s < 0 and s > path_length_mm.
        json profile = json::array();
        profile.push_back({{"s_mm", 0.0 - s_run_in}, {"p_pa", p_in_plane - p_run_out}});
        {
            const size_t stride = std::max<size_t>(1, (ps.size() + 199) / 200);
            for (size_t k = 0; k < ps.size(); k += stride) {
                double s = 0, p = 0, w = 0;
                for (size_t j = k; j < std::min(ps.size(), k + stride); ++j) {
                    s += ps[j] * pw[j];
                    p += pp[j] * pw[j];
                    w += pw[j];
                }
                profile.push_back({{"s_mm", s / w - s_run_in}, {"p_pa", p / w - p_run_out}});
            }
        }
        profile.push_back({{"s_mm", path_mm - s_run_in}, {"p_pa", p_out_plane - p_run_out}});
        if (ext_in > 0.0 || ext_out > 0.0)
            caveats.push_back(
                "The run's straight end legs were extended for the solve (inlet +" +
                fmt("%.0f", ext_in) + " mm, outlet +" + fmt("%.0f", ext_out) + " mm, to " +
                fmt("%.0f", kEndLegDiameters) + " and " + fmt("%.0f", leg_out_d) +
                " D). dp_pa counts the whole loss of the last fitting, also the part that arises in "
                "the pipe after the run, as standard K-factors do. Between the run's own end planes "
                "alone the drop is " + fmt("%.4g", dp_ends_pa) + " Pa (dp_run_ends_pa); "
                "dp_domain_pa (" + fmt("%.4g", dp_domain) + " Pa) spans the extended domain.");

        // Darcy straight-pipe friction estimate over the same path for comparison.
        const double f_darcy = friction(roughness_mm / dh_mm);
        const double darcy_pa =
            f_darcy * (run_path_mm / dh_mm) * 0.5 * rho_phys * u_phys * u_phys;

        // ── Caveats / warnings ───────────────────────────────────────────────────────────
        const std::string model = turbulent ? "spalart_allmaras+wall_function" : "laminar";
        caveats.insert(caveats.begin(),
                       "Finite-volume solve on a Cartesian grid cut to the exact wall, " +
                           fmt("%.3g", v) + " mm cells: " + fmt("%.1f", d_lat) +
                           " across the inlet's hydraulic diameter.");
        // Errors measured against exact solutions and published measurements at 10 to 16 cells
        // across (benchmarks/pipe_flow); `basis` names them.  Only a case with such a check is
        // "verified", and dp_error_pct covers the worst result found in its range.
        const double a_out = area_out_mm2 / (v * v);
        double least = std::min(a_in, a_out), most = std::max(a_in, a_out);  // sections, cells
        for (size_t k = 1; !constant && k + 1 < slice_s.size(); ++k) {
            least = std::min(least, slice_area(k));
            most = std::max(most, slice_area(k));
        }
        const double rel_rough = roughness_mm / dh_mm;
        json accuracy;
        const auto rate = [&](bool checked, double error_pct, const char* basis) {
            accuracy = {{"rating", checked ? "verified" : "approximate"},
                        {"dp_error_pct", error_pct}, {"basis", basis}};
        };
        // Solved, but at conditions no reference was compared at: no error figure.
        const auto unchecked = [&](const char* basis, const std::string& range) {
            accuracy = {{"rating", "unchecked"}, {"dp_error_pct", nullptr}, {"basis", basis}};
            warnings.push_back("outside_checked_range");
            caveats.push_back("No error figure: " + range + ", and this case is outside that.");
        };
        if (!turbulent && !bent && profile_used == "uniform") {
            rate(false, 10.0, "developing laminar flow against Shah's correlation; reads high");
        } else if (!turbulent && !bent) {
            rate(true, 3.0, "exact laminar friction of round, square and annular ducts");
        } else if (!turbulent && constant) {
            unchecked("no measured loss of a whole laminar bend",
                      "in laminar bends only the friction inside the curve was compared with "
                      "measurements, not the loss in the pipe after it (one 90 degree bend of "
                      "radius 1.45 D at Re 472 agrees with OpenFOAM within 5 %)");
            if (!round) {
                warnings.push_back("may_read_low");
                caveats.push_back("This bore is not round: after a laminar bend the pressure drop can "
                                  "read about 10 % too low, which is the unsafe side. Allow for it.");
            }
        } else if (!turbulent) {
            const char* basis = "laminar 1:2.6 sudden expansion against Miranda, Pinho & "
                                "Oliveira 2003; reads low";
            if (!checked_step || wake_cut || re_phys < 3.6 || re_phys > 66.0)
                unchecked(basis, "of the laminar area changes only a sudden 1:2.6 expansion was "
                                 "checked, at Re 4 and 60");
            else
                rate(false, 15.0, basis);
        } else if (straight) {
            // Measured: smooth +1 to +4 % from Re 5e4, +11 % below; ks/D 0.001 -3 %, 0.01 -14 %.
            const bool smooth_enough = rel_rough <= 0.0011;
            const bool checked = round && re_phys >= 4.9e4 && re_phys <= 1.1e6 &&
                                 smooth_enough && profile_used != "uniform";
            const char* basis = roughness_mm > 0.0
                                    ? "rough-pipe friction against Colebrook; reads low"
                                    : "smooth-pipe friction against Colebrook; reads high";
            if (!round || re_phys > 1.1e6 || rel_rough > 0.0105 || profile_used == "uniform")
                unchecked(basis, "turbulent friction was checked for developed flow in round "
                                 "pipes, Re up to 1e6 and roughness up to 0.01 of the diameter");
            else
                rate(checked, re_phys < 4.9e4 || !smooth_enough ? 16.0 : 5.0, basis);
            if (!smooth_enough)
                caveats.push_back("Friction of very rough walls reads low: by 12 to 14% at a "
                                  "roughness of 0.01 of the diameter.");
        } else {
            // Reached by a survey only: the loss is not solved, and not reported as one.
            accuracy = {{"rating", "not_converged"}, {"dp_error_pct", nullptr},
                        {"basis", "geometry survey; no loss was solved"}};
        }
        if (turbulent) {
            caveats.push_back(
                "Steady RANS: Spalart-Allmaras with a wall function, inflow " + inflow +
                ", wall roughness " + fmt("%.3g", roughness_mm) + " mm" +
                (roughness_mm > 0.0 ? "." : " (hydraulically smooth)."));
            if (straight && re_phys < 4.9e4)
                caveats.push_back("Straight-pipe friction reads 4 to 16% high between Re 4000 and "
                                  "50000.");
        }
        if (re_phys >= 2300.0 && re_phys <= 4000.0) {
            warnings.push_back("transitional");
            const double laminar_pa = 64.0 / re_phys * (run_path_mm / dh_mm) * 0.5 * rho_phys *
                                      u_phys * u_phys;
            caveats.push_back("Re " + fmt("%.0f", re_phys) +
                              " is transitional: the real flow switches between laminar and "
                              "turbulent, and no steady model predicts it. This result assumes "
                              "turbulence; fully laminar straight-pipe friction would be " +
                              fmt("%.4g", laminar_pa) + " Pa.");
            accuracy["rating"] = "transitional";
        }
        if (d_lat < 9.5) {
            warnings.push_back("coarse_cross_section");
            caveats.push_back("Only " + fmt("%.1f", d_lat) +
                              " cells span the hydraulic diameter, fewer than the 10 the accuracy "
                              "was measured at; lower voxel_mm or raise cells_across.");
            if (accuracy["rating"] == "verified") accuracy["rating"] = "approximate";
        }
        {
            // The tightest section on the path.
            const double throat = std::sqrt(least / a_in);  // relative size
            if (!turbulent && re_phys / throat > 2300.0) {
                warnings.push_back("throat_may_be_turbulent");
                caveats.push_back("The narrowest section runs at about Re " +
                                  fmt("%.0f", re_phys / throat) +
                                  ", where the flow may turn turbulent; this solve is laminar.");
            }
            if (throat * d_lat < 8.0 && throat < 0.9) {
                warnings.push_back("coarse_throat");
                caveats.push_back("The narrowest section is only about " +
                                  fmt("%.1f", throat * d_lat) +
                                  " cells wide; lower voxel_mm to resolve it.");
            }
        }
        if (turbulent && S.yplus_mean > 5000.0) {
            warnings.push_back("wall_function_out_of_range");
            caveats.push_back("Mean first-cell y+ is " + fmt("%.0f", S.yplus_mean) +
                              ", beyond the log layer; lower voxel_mm.");
        }
        if (profile_used == "uniform")
            caveats.push_back("Uniform inlet profile: dp includes the entrance-region loss.");
        if (!converged) accuracy["rating"] = "not_converged";  // a survey, or refused below
        if (mass_imbalance > 0.01) {
            warnings.push_back("mass_imbalance");
            caveats.push_back("Continuity is violated by " + fmt("%.1f", 100.0 * mass_imbalance) +
                              "% of the flow.");
        }
        // Total-pressure loss between the end planes, on mean speeds: what a loss coefficient is
        // made of. It differs from dp where the area changes.
        const double u_out = u_phys * area_mm2 / area_out_mm2;
        const double total_loss_pa =
            dp_pa + 0.5 * rho_phys * (u_phys * u_phys - u_out * u_out);

        // 1-D comparison for a piping run: Darcy friction + fitting K at the solved flow.
        json one_d = nullptr;
        if (has_piping) {
            one_d = one_d_fn(params["piping"], run_id, rho_phys, mu_phys, u_phys * area_m2,
                             roughness_mm);
            if (!one_d.value("ok", false)) {
                warnings.push_back("one_d_unavailable");
                caveats.push_back("No 1-D estimate: " + one_d.value("hint", std::string()));
                one_d = nullptr;
            }
            for (const auto& w : one_d.is_object() ? one_d.value("warnings", json::array()) : json::array())
                caveats.push_back("one_d_estimate_pa: " + w.get<std::string>());
            if (one_d.is_object() && one_d.value("material_roughness_mm", 0.0) >
                       one_d.value("roughness_mm", 0.0) + 1e-9) {
                caveats.push_back(
                    "one_d_estimate_pa uses roughness_mm " +
                    fmt("%.3g", one_d.value("roughness_mm", 0.0)) +
                    " like the solved walls; the run's material is " +
                    fmt("%.3g", one_d.value("material_roughness_mm", 0.0)) +
                    " mm (piping_solve uses it) — pass roughness_mm for the commercial-pipe "
                    "1-D figure.");
            }
            if (one_d.is_object() && !turbulent && piping_bends > 0)
                caveats.push_back(
                    "The 1-D elbow loss in laminar flow is Hooper's correlation, which reads about "
                    "1.4 times higher than two solvers: for one 90 degree bend of radius 1.45 D at "
                    "Re 472 it gives K 1.99, this solver 1.36 to 1.43 and OpenFOAM 1.43. It is on the safe "
                    "side for a pressure drop.");
        }
        std::string hint =
            std::string(ext_in > 0.0 || ext_out > 0.0
                            ? "dp_pa is the pressure drop with the last fitting's whole loss; "
                              "dp_run_ends_pa is the drop between the run's own end planes"
                            : "dp_pa is the pressure drop between the inlet and outlet planes") +
            std::string(turbulent ? " (steady RANS)" : "");
        if (!one_d.is_null()) {
            const double est = one_d["total_pa"].get<double>();
            hint += "; the 1-D estimate for run " + run_id + " is " + fmt("%.4g", est) +
                    " Pa (straight friction " + fmt("%.4g", one_d["friction_pa"].get<double>()) +
                    " Pa + " + std::to_string(one_d["fittings"].size()) + " fitting(s) " +
                    fmt("%.4g", one_d["fittings_pa"].get<double>()) + " Pa), CFD/1-D = " +
                    fmt("%.2f", total_loss_pa / est);
        } else {
            hint += "; darcy_estimate_pa is straight-pipe friction only";
            if (bent) hint += " — bends and fittings add to it; pass piping + run_id for the "
                              "fittings-aware 1-D estimate";
        }

        json out{
            {"ok", true},
            {"dp_pa", dp_pa},
            {"total_loss_pa", total_loss_pa},
            {"dp_run_ends_pa", dp_ends_pa},
            {"outlet_area_mm2", area_out_mm2},
            {"accuracy", accuracy},
            {"mean_velocity_ms", u_phys},
            {"flow_m3s", u_phys * area_m2},
            {"reynolds", re_phys},
            {"model", model},
            {"regime", regime},
            {"hydraulic_diameter_mm", dh_mm},
            {"section_area_mm2", {{"min", least * v * v}, {"max", most * v * v}}},
            {"inlet_area_mm2", area_mm2},
            {"path_length_mm", run_path_mm},
            {"mass_imbalance", mass_imbalance},
            {"converged", converged},
            {"steps", S.iterations},
            {"voxels", N},
            {"pressure_profile", profile},
            {"darcy_estimate_pa", darcy_pa},
            {"darcy_friction_factor", f_darcy},
            {"fluid",
             {{"name", fluid_name}, {"density_kgm3", rho_phys}, {"viscosity_pas", mu_phys}}},
            {"caveats", caveats},
            {"warnings", warnings},
            {"hint", hint},
            {"next_actions",
             json::array({"persist with sim_study_add {type:'pipe_flow', engine:"
                          "'cpp-fv-internal', params, results}",
                          "compare against the 1-D network with piping_verify_cfd"})},
            {"provenance",
             {{"engine", "cpp-fv-internal"},
              {"voxel_mm", v},
              {"grid", {g.nx, g.ny, g.nz}},
              {"y_plus_first_cell",
               turbulent ? json{{"mean", S.yplus_mean}, {"min", S.yplus_min}, {"max", S.yplus_max}}
                         : json(nullptr)},
              {"inlet_leg_gradient_pa_per_m",
               std::isfinite(developed_grad_pa_mm) ? json(developed_grad_pa_mm * 1000.0)
                                                   : json(nullptr)},
              {"inlet_profile", inflow},
              {"residual", S.residual},
              {"dp_drift", S.dp_drift},
              {"dp_swing", S.dp_swing},
              {"threads", threads},
              {"inlet_normal", {to_world(inlet.n).x, to_world(inlet.n).y, to_world(inlet.n).z}},
              {"outlet_normal",
               {to_world(outlet.n).x, to_world(outlet.n).y, to_world(outlet.n).z}}}},
        };
        if (!converged && !survey) {
            json failed = refuse(
                "not_converged",
                "No pressure drop is given: it had not settled after " + std::to_string(S.iterations) +
                    " iterations and still moved by " +
                    fmt("%.2g", 100.0 * std::max(S.dp_drift, S.dp_swing)) +
                    " %. Use the 1-D network solve, or try smaller cells." +
                    (!turbulent && bent && re_phys > 1000.0
                         ? " Above Re 1000 the flow after a bend may not become steady."
                         : ""));
            for (const char* key : {"converged", "steps", "voxels", "reynolds", "regime", "provenance"})
                failed[key] = out[key];
            if (one_d.is_object()) failed["one_d_estimate_pa"] = one_d["total_pa"];
            return failed;
        }
        out["bends_detected"] = bent;
        if (ext_in > 0.0 || ext_out > 0.0) {
            out["dp_domain_pa"] = dp_domain;
            out["extended_legs"] = {{"inlet_mm", ext_in},
                                    {"outlet_mm", ext_out},
                                    {"domain_path_length_mm", path_mm}};
        }
        out["provenance"]["cells_across_default"] =
            cells_given || voxel_req > 0.0 ? json(nullptr)
                                           : json("auto");
        if (!one_d.is_null()) {
            const double est = one_d["total_pa"].get<double>();
            out["one_d_estimate_pa"] = est;
            out["cfd_over_one_d"] = est > 0.0 ? json(total_loss_pa / est) : json(nullptr);
            json bd = {{"friction_pa", one_d["friction_pa"]},
                       {"fittings", one_d["fittings"]}};
            for (const char* k : {"fittings_pa", "fittings_K", "friction_factor", "reynolds",
                                  "velocity_ms", "dynamic_pressure_pa", "inner_dia_mm",
                                  "centreline_length_mm",
                                  "bend_radius_mm", "roughness_mm", "material_roughness_mm"})
                bd[k] = one_d[k];
            bd["run_id"] = run_id;
            out["one_d_breakdown"] = std::move(bd);
        }
        if (!probes.empty()) {
            json list = json::array();
            for (const V3& w : probes) {
                const V3 x = (to_local(w) - g.o) * (1.0 / v);
                json at{{"point", {w.x, w.y, w.z}}, {"inside", false}};
                const int i = (int)std::floor(x.x), j = (int)std::floor(x.y), k = (int)std::floor(x.z);
                const bool in = i >= 0 && j >= 0 && k >= 0 && i < g.nx && j < g.ny && k < g.nz;
                const int32_t c = in ? M.cv_of[g.at(i, j, k)] : -1;
                if (c >= 0) {
                    const V3 d = x - M.x[(size_t)c];
                    const auto& G = S.grad_u[(size_t)c];
                    const V3 u = to_world(S.u[(size_t)c] + V3{dot(G[0], d), dot(G[1], d), dot(G[2], d)}) * u_phys;
                    at["inside"] = true;
                    at["velocity_ms"] = {u.x, u.y, u.z};
                    at["p_pa"] = (S.p[(size_t)c] + dot(S.grad_p[(size_t)c], d)) * p_scale - p_run_out;
                }
                list.push_back(std::move(at));
            }
            out["probes"] = std::move(list);
        }
        return out;
    } catch (const std::bad_alloc&) {
        return refuse("insufficient_memory",
                      "the pipe-flow grid did not fit in memory; raise voxel_mm");
    } catch (const json::exception& e) {
        return refuse("invalid_params", std::string("invalid parameter type: ") + e.what());
    } catch (const std::exception& e) {
        return refuse("pipe_flow_error", e.what());
    }
}

json run_pipe_flow_stl(const json& params, PipeRunLossFn one_d_fn) {
    const std::string path = params.value("stl_path", std::string());
    if (path.empty()) return refuse("invalid_params", "stl_path is required");
    PipeFlowShell s;
    std::string err;
    if (!load_stl_soup(path, s.pos, s.idx, err)) return refuse("invalid_stl", err);
    return run_pipe_flow({std::move(s)}, params, one_d_fn);
}

}  // namespace chudware::sim
