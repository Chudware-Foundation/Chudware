// core/sim/tunnel_grid.cpp: see tunnel_grid.h.
#include "sim/tunnel_grid.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace chudware::sim {
using namespace lbmk;

bool tunnel_size(const std::array<double, 3>& lo, const std::array<double, 3>& hi,
                 const TunnelSpec& s, TunnelGrid& out, std::string& error) {
    const double h = s.voxel_mm, D = s.size_mm;
    if (!(h > 0.0) || !(D > 0.0)) { error = "tunnel needs a positive cell and body size"; return false; }
    int levels = 1;
    while (levels < 8 && h * std::ldexp(1.0, levels) <= D * s.coarsest * (1.0 + 1e-9)) ++levels;
    // Finest cells counted from the body centre, which sits on a cell corner. Level k (0 =
    // finest) spans [a, b), both multiples of its parent's cell, 2^(k+1).
    double mid[3];
    for (int i = 0; i < 3; ++i) mid[i] = 0.5 * (lo[i] + hi[i]);
    std::vector<std::array<double, 6>> span(levels);
    for (int k = 0; k < levels; ++k) {
        const double grow = std::ldexp(1.0, k), own = grow, parent = 2.0 * grow;
        for (int i = 0; i < 3; ++i) {
            double before, after;
            if (k == levels - 1) {
                before = (i == 0 ? s.upstream : s.side) * D;
                after = (i == 0 ? s.downstream : s.side) * D;
            } else {
                before = std::max(s.near * D * grow, 4.0 * h);
                after = std::max((i == 0 ? s.wake : s.near) * D * grow, 4.0 * h);
            }
            double a = (lo[i] - mid[i] - before) / h, b = (hi[i] - mid[i] + after) / h;
            if (k > 0) {  // three cells of this level around the finer box
                a = std::min(a, span[k - 1][2 * i] - 4.0 * own);
                b = std::max(b, span[k - 1][2 * i + 1] + 4.0 * own);
            }
            span[k][2 * i] = std::floor(a / parent) * parent;
            span[k][2 * i + 1] = std::ceil(b / parent) * parent;
        }
    }
    out.grid.level.assign(levels, {});
    out.pitch_mm.assign(levels, 0.0);
    out.corner_mm.assign(levels, {});
    out.cells = out.work = 0.0;
    for (int l = 0; l < levels; ++l) {
        const int k = levels - 1 - l;
        const double own = std::ldexp(1.0, k);
        LbmBox& b = out.grid.level[l];
        int* n[3] = {&b.nx, &b.ny, &b.nz};
        int* o[3] = {&b.ox, &b.oy, &b.oz};
        double cells = 1.0;
        for (int i = 0; i < 3; ++i) {
            const double count = (span[k][2 * i + 1] - span[k][2 * i]) / own;
            if (count > 1e6) { error = "tunnel grid is too large"; return false; }
            *n[i] = static_cast<int>(count);
            if (l > 0) *o[i] = static_cast<int>((span[k][2 * i] - span[k + 1][2 * i]) / (2.0 * own));
            out.corner_mm[l][i] = mid[i] + span[k][2 * i] * h;
            cells *= count;
        }
        out.pitch_mm[l] = own * h;
        out.cells += cells;
        out.work += cells / own;
    }
    out.lo = lo;
    out.hi = hi;
    if (out.cells > s.max_cells) { error = "tunnel grid is too large"; return false; }
    return true;
}

double silhouette_mm2(const std::vector<double>& tri, int axis) {
    const int u = (axis + 1) % 3, v = (axis + 2) % 3;
    double lo[2] = {1e300, 1e300}, hi[2] = {-1e300, -1e300};
    for (size_t i = 0; i + 2 < tri.size(); i += 3) {
        lo[0] = std::min(lo[0], tri[i + u]); hi[0] = std::max(hi[0], tri[i + u]);
        lo[1] = std::min(lo[1], tri[i + v]); hi[1] = std::max(hi[1], tri[i + v]);
    }
    if (!(hi[0] > lo[0]) || !(hi[1] > lo[1])) return 0.0;
    // About four million samples, however slender the outline is.
    const double aspect = (hi[0] - lo[0]) / (hi[1] - lo[1]);
    const int nu = std::clamp(static_cast<int>(2048 * std::sqrt(aspect)), 64, 65536);
    const int nv = std::clamp(static_cast<int>(2048 / std::sqrt(aspect)), 64, 65536);
    const double du = (hi[0] - lo[0]) / nu, dv = (hi[1] - lo[1]) / nv;
    std::vector<uint8_t> hit(static_cast<size_t>(nu) * nv, 0);
    for (size_t t = 0; t + 8 < tri.size(); t += 9) {
        double p[3][2];
        for (int k = 0; k < 3; ++k) {
            p[k][0] = (tri[t + 3 * k + u] - lo[0]) / du - 0.5;
            p[k][1] = (tri[t + 3 * k + v] - lo[1]) / dv - 0.5;
        }
        const int j0 = std::max(0, static_cast<int>(std::ceil(std::min({p[0][1], p[1][1], p[2][1]}))));
        const int j1 = std::min(nv - 1, static_cast<int>(std::floor(std::max({p[0][1], p[1][1], p[2][1]}))));
        for (int j = j0; j <= j1; ++j) {
            double a = 1e300, b = -1e300;
            for (int k = 0; k < 3; ++k) {
                const double *A = p[k], *B = p[(k + 1) % 3];
                if ((A[1] <= j) == (B[1] <= j) && A[1] != j && B[1] != j) continue;
                if (A[1] == B[1]) { a = std::min({a, A[0], B[0]}); b = std::max({b, A[0], B[0]}); continue; }
                const double x = A[0] + (B[0] - A[0]) * (j - A[1]) / (B[1] - A[1]);
                a = std::min(a, x);
                b = std::max(b, x);
            }
            const int i0 = std::max(0, static_cast<int>(std::ceil(a)));
            const int i1 = std::min(nu - 1, static_cast<int>(std::floor(b)));
            for (int i = i0; i <= i1; ++i) hit[static_cast<size_t>(j) * nu + i] = 1;
        }
    }
    size_t count = 0;
    for (uint8_t h : hit) count += h;
    return count * du * dv;
}

bool tunnel_grid(const std::vector<double>& tri, const TunnelSpec& spec, TunnelGrid& out,
                 std::string& error) {
    if (tri.empty() || tri.size() % 9) { error = "no triangles"; return false; }
    std::array<double, 3> lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (size_t i = 0; i < tri.size(); ++i) {
        lo[i % 3] = std::min(lo[i % 3], tri[i]);
        hi[i % 3] = std::max(hi[i % 3], tri[i]);
    }
    if (!tunnel_size(lo, hi, spec, out, error)) return false;

    const LbmBox b = out.grid.level.back();
    const int dim[3] = {b.nx, b.ny, b.nz};
    const double h = out.pitch_mm.back();
    const size_t cells = size_t(b.nx) * b.ny * b.nz;
    auto at = [&](int x, int y, int z) { return (size_t(x) * b.ny + y) * b.nz + z; };
    std::vector<int32_t> slot(cells, -1);
    std::vector<LbmWallCell>& wall = out.grid.wall;
    wall.clear();
    auto cut = [&](int x, int y, int z, int q, double t) {
        int32_t& s = slot[at(x, y, z)];
        if (s < 0) {
            s = static_cast<int32_t>(wall.size());
            LbmWallCell w;
            w.x = x; w.y = y; w.z = z;
            w.cut.fill(-1.0f);
            wall.push_back(w);
        }
        float& c = wall[s].cut[q];
        const float v = static_cast<float>(std::clamp(t, 1e-3, 1.0));
        if (c < 0.0f || v < c) c = v;
    };
    out.wetted_mm2 = 0.0;
    for (size_t t = 0; t < tri.size(); t += 9) {
        double p[3][3];
        for (int k = 0; k < 9; ++k) p[k / 3][k % 3] = (tri[t + k] - out.corner_mm.back()[k % 3]) / h - 0.5;
        double e1[3], e2[3];
        for (int i = 0; i < 3; ++i) { e1[i] = p[1][i] - p[0][i]; e2[i] = p[2][i] - p[0][i]; }
        double n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                       e1[0] * e2[1] - e1[1] * e2[0]};
        const double nn = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        if (!(nn > 0.0)) continue;
        out.wetted_mm2 += 0.5 * std::sqrt(nn) * h * h;
        const double d = n[0] * p[0][0] + n[1] * p[0][1] + n[2] * p[0][2];
        // Grow each facet a little so that no link slips through the seam between two.
        const double grow = 1e-6 + 1e-6 / std::sqrt(nn);
        int a[3], c[3];
        for (int i = 0; i < 3; ++i) {
            a[i] = std::max(0, static_cast<int>(std::floor(std::min({p[0][i], p[1][i], p[2][i]}))) - 1);
            c[i] = std::min(dim[i] - 1, static_cast<int>(std::ceil(std::max({p[0][i], p[1][i], p[2][i]}))) + 1);
        }
        const double reach = std::abs(n[0]) + std::abs(n[1]) + std::abs(n[2]);
        // Walk the lattice plane by plane; the axis best aligned with the normal is solved for.
        int m = 0;
        for (int i = 1; i < 3; ++i) if (std::abs(n[i]) > std::abs(n[m])) m = i;
        const int u = (m + 1) % 3, v = (m + 2) % 3;
        for (int iu = a[u]; iu <= c[u]; ++iu)
            for (int iv = a[v]; iv <= c[v]; ++iv) {
                const double centre = (d - n[u] * iu - n[v] * iv) / n[m], half = reach / std::abs(n[m]);
                const int m0 = std::max(a[m], static_cast<int>(std::floor(centre - half)));
                const int m1 = std::min(c[m], static_cast<int>(std::ceil(centre + half)));
                for (int im = m0; im <= m1; ++im) {
                    int x[3];
                    x[u] = iu; x[v] = iv; x[m] = im;
                    const double side = d - n[0] * x[0] - n[1] * x[1] - n[2] * x[2];
                    for (int q = 14; q < NQ; ++q) {  // one of each pair of directions
                        const int cq[3] = {cx(q), cy(q), cz(q)};
                        const double along = n[0] * cq[0] + n[1] * cq[1] + n[2] * cq[2];
                        if (along == 0.0) continue;
                        const double s = side / along;
                        if (s < -1e-9 || s > 1.0 + 1e-9) continue;
                        double w[3];
                        for (int i = 0; i < 3; ++i) w[i] = x[i] + s * cq[i] - p[0][i];
                        const double wn1 = (w[1] * e2[2] - w[2] * e2[1]) * n[0] + (w[2] * e2[0] - w[0] * e2[2]) * n[1] +
                                           (w[0] * e2[1] - w[1] * e2[0]) * n[2];
                        const double wn2 = (e1[1] * w[2] - e1[2] * w[1]) * n[0] + (e1[2] * w[0] - e1[0] * w[2]) * n[1] +
                                           (e1[0] * w[1] - e1[1] * w[0]) * n[2];
                        const double b1 = wn1 / nn, b2 = wn2 / nn;
                        if (b1 < -grow || b2 < -grow || b1 + b2 > 1.0 + grow) continue;
                        cut(x[0], x[1], x[2], q, s);
                        const int y[3] = {x[0] + cq[0], x[1] + cq[1], x[2] + cq[2]};
                        if (y[0] >= 0 && y[1] >= 0 && y[2] >= 0 && y[0] < dim[0] && y[1] < dim[1] && y[2] < dim[2])
                            cut(y[0], y[1], y[2], NQ - 1 - q, 1.0 - s);
                    }
                }
            }
    }

    // Fluid = reachable from the edge of the finest box along uncut axis links.
    std::vector<uint8_t>& solid = out.grid.solid;
    solid.assign(cells, 1);
    std::vector<size_t> stack{0};
    solid[0] = 0;
    while (!stack.empty()) {
        const size_t i = stack.back();
        stack.pop_back();
        const int x[3] = {static_cast<int>(i / (size_t(b.ny) * b.nz)), static_cast<int>(i / b.nz % b.ny),
                          static_cast<int>(i % b.nz)};
        for (int q : {4, 22, 10, 16, 12, 14}) {
            if (slot[i] >= 0 && wall[slot[i]].cut[q] >= 0.0f) continue;
            const int y[3] = {x[0] + cx(q), x[1] + cy(q), x[2] + cz(q)};
            if (y[0] < 0 || y[1] < 0 || y[2] < 0 || y[0] >= dim[0] || y[1] >= dim[1] || y[2] >= dim[2]) continue;
            const size_t j = at(y[0], y[1], y[2]);
            if (!solid[j]) continue;
            solid[j] = 0;
            stack.push_back(j);
        }
    }
    // Keep the fluid side. A diagonal link into a pocket no axis link reaches is closed half way.
    for (int x = 0; x < b.nx; ++x)
        for (int y = 0; y < b.ny; ++y)
            for (int z = 0; z < b.nz; ++z) {
                if (!solid[at(x, y, z)]) continue;
                for (int q = 0; q < NQ; ++q) {
                    const int u = x + cx(q), v = y + cy(q), w = z + cz(q);
                    if (q == NQ / 2 || u < 0 || v < 0 || w < 0 || u >= b.nx || v >= b.ny || w >= b.nz) continue;
                    const size_t j = at(u, v, w);
                    if (solid[j] || (slot[j] >= 0 && wall[slot[j]].cut[NQ - 1 - q] >= 0.0f)) continue;
                    cut(u, v, w, NQ - 1 - q, 0.5);
                }
            }
    wall.erase(std::remove_if(wall.begin(), wall.end(),
                              [&](const LbmWallCell& w) { return solid[at(w.x, w.y, w.z)] != 0; }),
               wall.end());
    std::sort(wall.begin(), wall.end(), [&](const LbmWallCell& p, const LbmWallCell& q) {
        return at(p.x, p.y, p.z) < at(q.x, q.y, q.z);
    });
    if (wall.empty()) { error = "no surface found inside the tunnel"; return false; }
    out.frontal_mm2 = silhouette_mm2(tri, 0);
    out.plan_mm2 = silhouette_mm2(tri, 1);
    return true;
}

}  // namespace chudware::sim
