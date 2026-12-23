// core/sim/pipe_fv.cpp — see pipe_fv.h.
#include "sim/pipe_fv.h"

#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <queue>
#include <unordered_map>
#include <utility>
#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif

namespace chudware::sim::pipefv {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kFar = 1.75;          // corner distances are tracked to this many cells
constexpr double kMinVolume = 0.4;     // smaller volumes merge into a neighbour
constexpr double kMinAperture = 2e-3;  // smaller openings count as closed

// Threads worth using for a loop over `count` cells. Every loop ends in a barrier that waits for
// the slowest thread, which on a busy desktop takes longer than the loop itself for small counts
// (a 10 000-cell duct ran 20 times slower on 8 threads than on one).
int shares(size_t count, int threads) {
    return (int)std::clamp<size_t>(count / 25000, 1, (size_t)std::max(1, threads));
}
// Fixed slabs: every entry has one writer and results do not depend on the thread count.
template <class Body>
void each(size_t count, int threads, const Body& body) {
    const int slabs = shares(count, threads);
    auto slab = [&](int s) {
        for (size_t i = count * s / slabs; i < count * (s + 1) / slabs; ++i) body(i);
    };
    if (slabs <= 1) return slab(0);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(slabs)
    for (int s = 0; s < slabs; ++s) slab(s);
#else
    chudware::pool::shared().parallel_for(slabs, slab);
#endif
}
// Sums in fixed blocks, so the rounding is the same for any thread count.
template <class Term>
double sum(size_t count, int threads, const Term& term) {
    constexpr size_t kBlock = 1024;
    const size_t blocks = (count + kBlock - 1) / kBlock;
    std::vector<double> part(blocks, 0.0);
    const auto one = [&](size_t b) {
        double s = 0.0;
        for (size_t i = b * kBlock; i < std::min(count, (b + 1) * kBlock); ++i) s += term(i);
        part[b] = s;
    };
    const int slabs = shares(count, threads);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(slabs)
    for (int s = 0; s < slabs; ++s)
        for (size_t b = blocks * s / slabs; b < blocks * (s + 1) / slabs; ++b) one(b);
#else
    chudware::pool::shared().parallel_for(slabs, [&](int s) {
        for (size_t b = blocks * s / slabs; b < blocks * (s + 1) / slabs; ++b) one(b);
    });
#endif
    double s = 0.0;
    for (double v : part) s += v;
    return s;
}

// Closest point of triangle abc to p (Ericson, Real-Time Collision Detection, 5.1.5).
V3 closest_on_triangle(const V3& p, const V3& a, const V3& b, const V3& c) {
    const V3 ab = b - a, ac = c - a, ap = p - a;
    const double d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0) return a;
    const V3 bp = p - b;
    const double d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0.0 && d4 <= d3) return b;
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) return a + ab * (d1 / (d1 - d3));
    const V3 cp = p - c;
    const double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0.0 && d5 <= d6) return c;
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) return a + ac * (d2 / (d2 - d6));
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && d4 - d3 >= 0.0 && d5 - d6 >= 0.0)
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const double den = va + vb + vc;
    return a + ab * (vb / den) + ac * (vc / den);
}

// Visit every facet of the shells in cell units, cut into pieces no longer than `longest`.
template <class Visit>
void each_piece(const Grid& g, const std::vector<Shell>& shells, double longest,
                const Visit& visit) {
    std::vector<std::array<V3, 3>> stack;
    for (const Shell& s : shells)
        for (size_t t = 0; t + 2 < s.idx->size(); t += 3) {
            std::array<V3, 3> P;
            for (int k = 0; k < 3; ++k) {
                const float* q = &(*s.pos)[(size_t)(*s.idx)[t + k] * 3];
                P[k] = (V3{q[0], q[1], q[2]} - g.o) * (1.0 / g.v);
            }
            const V3 raw = cross(P[1] - P[0], P[2] - P[0]);
            const double twice = norm(raw);
            if (!(twice > 0.0)) continue;
            const V3 n = raw * (1.0 / twice);
            stack.assign(1, P);
            while (!stack.empty()) {
                const std::array<V3, 3> T = stack.back();
                stack.pop_back();
                int e = 0;
                double len = 0.0;
                for (int k = 0; k < 3; ++k) {
                    const double l = norm(T[(k + 1) % 3] - T[k]);
                    if (l > len) len = l, e = k;
                }
                if (len > longest) {
                    const V3 a = T[e], c = T[(e + 1) % 3], o = T[(e + 2) % 3];
                    const V3 m = (a + c) * 0.5;
                    stack.push_back({a, m, o});
                    stack.push_back({m, c, o});
                    continue;
                }
                visit(T, n);
            }
        }
}
// Index box of a piece grown by `margin`, clipped to 0..dim-1; `offset` is the position of
// index 0 (0 for grid corners, 0.5 for cell centres).
struct Box {
    int lo[3], hi[3];
};
Box box_of(const std::array<V3, 3>& T, double margin, double offset, int nx, int ny, int nz) {
    Box b;
    const int dim[3] = {nx, ny, nz};
    for (int k = 0; k < 3; ++k) {
        const double mn = std::min({comp(T[0], k), comp(T[1], k), comp(T[2], k)});
        const double mx = std::max({comp(T[0], k), comp(T[1], k), comp(T[2], k)});
        b.lo[k] = std::max(0, (int)std::ceil(mn - margin - offset));
        b.hi[k] = std::min(dim[k] - 1, (int)std::floor(mx + margin - offset));
    }
    return b;
}

// Open part of a tetrahedron / triangle under a linear signed distance (positive = open):
// its measure and its measure-weighted centroid.
struct Part {
    double m = 0.0;
    V3 mx;
    void add(double w, const V3& c) {
        m += w;
        mx = mx + c * w;
    }
};
double tet_volume(const V3& a, const V3& b, const V3& c, const V3& d) {
    return std::abs(dot(b - a, cross(c - a, d - a))) / 6.0;
}
void clip_tet(const V3 P[4], const double f[4], Part& out) {
    int in[4], ex[4], ni = 0, ne = 0;
    for (int k = 0; k < 4; ++k) (f[k] > 0.0 ? in[ni++] : ex[ne++]) = k;
    const auto cut = [&](int a, int b) { return P[a] + (P[b] - P[a]) * (f[a] / (f[a] - f[b])); };
    const auto add = [&](const V3& a, const V3& b, const V3& c, const V3& d, double s) {
        out.add(s * tet_volume(a, b, c, d), (a + b + c + d) * 0.25);
    };
    if (ni == 0) return;
    if (ni == 4) return add(P[0], P[1], P[2], P[3], 1.0);
    if (ni == 1) return add(P[in[0]], cut(in[0], ex[0]), cut(in[0], ex[1]), cut(in[0], ex[2]), 1.0);
    if (ni == 3) {
        add(P[0], P[1], P[2], P[3], 1.0);
        return add(P[ex[0]], cut(in[0], ex[0]), cut(in[1], ex[0]), cut(in[2], ex[0]), -1.0);
    }
    const V3 a = P[in[0]], b = P[in[1]];
    const V3 a0 = cut(in[0], ex[0]), a1 = cut(in[0], ex[1]), b0 = cut(in[1], ex[0]),
             b1 = cut(in[1], ex[1]);
    add(a, a0, a1, b1, 1.0);
    add(a, a0, b0, b1, 1.0);
    add(a, b, b0, b1, 1.0);
}
void clip_triangle(const V3 P[3], const double f[3], Part& out) {
    int in[3], ex[3], ni = 0, ne = 0;
    for (int k = 0; k < 3; ++k) (f[k] > 0.0 ? in[ni++] : ex[ne++]) = k;
    const auto cut = [&](int a, int b) { return P[a] + (P[b] - P[a]) * (f[a] / (f[a] - f[b])); };
    const auto add = [&](const V3& a, const V3& b, const V3& c, double s) {
        out.add(s * 0.5 * norm(cross(b - a, c - a)), (a + b + c) * (1.0 / 3.0));
    };
    if (ni == 0) return;
    if (ni == 1) return add(P[in[0]], cut(in[0], ex[0]), cut(in[0], ex[1]), 1.0);
    add(P[0], P[1], P[2], 1.0);
    if (ni == 2) add(P[ex[0]], cut(in[0], ex[0]), cut(in[1], ex[0]), -1.0);
}

// The eight corner distances of a cell and what they leave open. Cells split into six
// tetrahedra and faces into two triangles along matching diagonals, so neighbours agree on
// every shared face.
struct Corners {
    const Grid& g;
    const std::vector<float>& phi;
    size_t at(int x, int y, int z) const {
        return ((size_t)x * (g.ny + 1) + y) * (g.nz + 1) + z;
    }
    Part cell(int x, int y, int z) const {
        double f[8];
        int open = 0;
        for (int k = 0; k < 8; ++k) {
            f[k] = phi[at(x + (k & 1), y + ((k >> 1) & 1), z + (k >> 2))];
            open += f[k] > 0.0;
        }
        Part p;
        if (open == 0) return p;
        if (open == 8) {
            p.add(1.0, {x + 0.5, y + 0.5, z + 0.5});
            return p;
        }
        static constexpr int kPath[6][2] = {{1, 3}, {1, 5}, {2, 3}, {2, 6}, {4, 5}, {4, 6}};
        const auto corner = [&](int k) {
            return V3{(double)x + (k & 1), (double)y + ((k >> 1) & 1), (double)z + (k >> 2)};
        };
        for (const auto& t : kPath) {
            const V3 P[4] = {corner(0), corner(t[0]), corner(t[1]), corner(7)};
            const double d[4] = {f[0], f[t[0]], f[t[1]], f[7]};
            clip_tet(P, d, p);
        }
        return p;
    }
    // The face of cell (x, y, z) on its low side along `axis`.
    Part face(int x, int y, int z, int axis) const {
        const int u = axis == 0 ? 1 : 0, w = axis == 2 ? 1 : 2;  // in-plane axes, u < w
        const auto corner = [&](int a, int b) {
            int c[3] = {x, y, z};
            c[u] += a;
            c[w] += b;
            return std::array<int, 3>{c[0], c[1], c[2]};
        };
        const std::array<int, 3> c[4] = {corner(0, 0), corner(1, 0), corner(0, 1), corner(1, 1)};
        double f[4];
        V3 P[4];
        for (int k = 0; k < 4; ++k) {
            f[k] = phi[at(c[k][0], c[k][1], c[k][2])];
            P[k] = {(double)c[k][0], (double)c[k][1], (double)c[k][2]};
        }
        Part p;
        for (int mid : {1, 2}) {
            const V3 T[3] = {P[0], P[mid], P[3]};
            const double d[3] = {f[0], f[mid], f[3]};
            clip_triangle(T, d, p);
        }
        return p;
    }
};

// Set the grid corners inside one closed shell, by counting crossings along x.  Whether a line
// passes through a facet is decided edge by edge, and an edge gives the same answer for both of
// its facets, so a line through an edge or along a long thin facet is still counted right.
void mark_inside(const Grid& g, const Shell& s, std::vector<uint8_t>& inside) {
    const int nx = g.nx + 1, ny = g.ny + 1, nz = g.nz + 1;
    std::vector<std::vector<double>> hits((size_t)ny * nz);
    for (size_t t = 0; t + 2 < s.idx->size(); t += 3) {
        V3 P[3];
        for (int k = 0; k < 3; ++k) {
            const float* q = &(*s.pos)[(size_t)(*s.idx)[t + k] * 3];
            P[k] = (V3{q[0], q[1], q[2]} - g.o) * (1.0 / g.v);
        }
        const auto [y0, y1] = std::minmax({P[0].y, P[1].y, P[2].y});
        const auto [z0, z1] = std::minmax({P[0].z, P[1].z, P[2].z});
        const auto [x0, x1] = std::minmax({P[0].x, P[1].x, P[2].x});
        const V3 nrm = cross(P[1] - P[0], P[2] - P[0]);
        for (int z = std::max(0, (int)std::floor(z0)); z <= std::min(nz - 1, (int)std::ceil(z1)); ++z)
            for (int y = std::max(0, (int)std::floor(y0)); y <= std::min(ny - 1, (int)std::ceil(y1));
                 ++y) {
                bool in = false;
                for (int k = 0; k < 3; ++k) {
                    V3 a = P[k], b = P[(k + 1) % 3];
                    if ((a.z > z) == (b.z > z)) continue;
                    if (a.z > b.z) std::swap(a, b);
                    in ^= y < a.y + (b.y - a.y) * ((z - a.z) / (b.z - a.z));
                }
                if (!in) continue;
                // A facet along the line is crossed somewhere on its length.
                const double x = P[0].x - ((y - P[0].y) * nrm.y + (z - P[0].z) * nrm.z) / nrm.x;
                hits[(size_t)y * nz + z].push_back(std::isfinite(x) ? std::clamp(x, x0, x1) : x0);
            }
    }
    for (int y = 0; y < ny; ++y)
        for (int z = 0; z < nz; ++z) {
            auto& xs = hits[(size_t)y * nz + z];
            std::sort(xs.begin(), xs.end());
            for (size_t k = 0; k + 1 < xs.size(); k += 2)
                for (int x = std::max(0, (int)std::ceil(xs[k])); x <= std::min(nx - 1, (int)std::floor(xs[k + 1])); ++x)
                    inside[((size_t)x * ny + y) * nz + z] = 1;
        }
}

}  // namespace

CutGrid cut_grid(const Grid& g, const std::vector<Shell>& shells) {
    CutGrid out;
    const int nx = g.nx + 1, ny = g.ny + 1, nz = g.nz + 1;
    const size_t n = (size_t)nx * ny * nz;
    std::vector<uint8_t> inside(n, 0);
    for (const Shell& s : shells) mark_inside(g, s, inside);
    out.phi.assign(n, (float)kFar);
    each_piece(g, shells, 6.0, [&](const std::array<V3, 3>& T, const V3& nrm) {
        const Box b = box_of(T, kFar, 0.0, nx, ny, nz);
        for (int x = b.lo[0]; x <= b.hi[0]; ++x)
            for (int y = b.lo[1]; y <= b.hi[1]; ++y)
                for (int z = b.lo[2]; z <= b.hi[2]; ++z) {
                    const V3 p{(double)x, (double)y, (double)z};
                    float& f = out.phi[((size_t)x * ny + y) * nz + z];
                    if (std::abs(dot(p - T[0], nrm)) >= f) continue;
                    f = std::min(f, (float)norm(closest_on_triangle(p, T[0], T[1], T[2]) - p));
                }
    });
    for (size_t i = 0; i < n; ++i)
        if (!inside[i] || out.phi[i] < 1e-4f) out.phi[i] = -out.phi[i];
    const Corners c{g, out.phi};
    out.fraction.resize(g.size());
    for (int x = 0; x < g.nx; ++x)
        for (int y = 0; y < g.ny; ++y)
            for (int z = 0; z < g.nz; ++z)
                out.fraction[g.at(x, y, z)] = (float)c.cell(x, y, z).m;
    return out;
}

double open_face(const Grid& g, const CutGrid& cut, size_t c, int axis) {
    int x[3];
    g.coords(c, x[0], x[1], x[2]);
    if (x[axis] == 0) return 0.0;
    const double a = Corners{g, cut.phi}.face(x[0], x[1], x[2], axis).m;
    return a < kMinAperture ? 0.0 : a;
}

Mesh build_mesh(const Grid& g, const std::vector<Shell>& shells, const CutGrid& cut,
                const std::vector<uint8_t>& kind) {
    Mesh m;
    const Corners corners{g, cut.phi};
    const size_t strides[3] = {(size_t)g.ny * g.nz, (size_t)g.nz, 1};
    const int dims[3] = {g.nx, g.ny, g.nz};
    const auto kept = [&](size_t c) { return kind[c] == kKeep && cut.fraction[c] > 0.0f; };

    // ── Control volumes: full cells, cut cells, and small cut cells merged into the
    // neighbour they are most open to.
    m.cv_of.assign(g.size(), -1);
    for (size_t c = 0; c < g.size(); ++c)
        if (kept(c) && cut.fraction[c] >= kMinVolume) {
            m.cv_of[c] = (int32_t)m.cell.size();
            m.cell.push_back((int32_t)c);
        }
    m.vol.assign(m.cell.size(), 0.0);
    std::vector<V3> moment(m.cell.size());
    std::vector<size_t> small;
    const auto absorb = [&](size_t c, int32_t cv) {
        int x, y, z;
        g.coords(c, x, y, z);
        const Part p = corners.cell(x, y, z);
        m.vol[(size_t)cv] += p.m;
        moment[(size_t)cv] = moment[(size_t)cv] + p.mx;
    };
    for (size_t c = 0; c < g.size(); ++c) {
        if (m.cv_of[c] >= 0) absorb(c, m.cv_of[c]);
        else if (kept(c)) small.push_back(c);
    }
    for (int pass = 0; pass < 3 && !small.empty(); ++pass) {
        std::vector<std::pair<size_t, int32_t>> join;
        std::vector<size_t> left;
        for (size_t c : small) {
            int x[3];
            g.coords(c, x[0], x[1], x[2]);
            double best = kMinAperture;
            int32_t to = -1;
            for (int a = 0; a < 3; ++a)
                for (int side : {0, 1}) {
                    if (side ? x[a] + 1 >= dims[a] : x[a] == 0) continue;
                    const size_t nb = side ? c + strides[a] : c - strides[a];
                    if (m.cv_of[nb] < 0) continue;
                    int f[3] = {x[0], x[1], x[2]};
                    f[a] += side;
                    const double open = corners.face(f[0], f[1], f[2], a).m;
                    if (open > best) best = open, to = m.cv_of[nb];
                }
            if (to >= 0) join.push_back({c, to});
            else left.push_back(c);
        }
        for (const auto& [c, to] : join) m.cv_of[c] = to, absorb(c, to);
        small.swap(left);
    }
    const size_t n = m.cell.size();
    m.x.resize(n);
    for (size_t i = 0; i < n; ++i) m.x[i] = moment[i] * (1.0 / m.vol[i]);

    // ── Faces ───────────────────────────────────────────────────────────────────────────
    std::vector<Mesh::Face> in, out;
    m.wall_vec.assign(n, {});
    const auto close = [&](size_t cv, int axis, double s) {
        double* w = axis == 0 ? &m.wall_vec[cv].x : (axis == 1 ? &m.wall_vec[cv].y : &m.wall_vec[cv].z);
        *w -= s;
    };
    for (size_t c = 0; c < g.size(); ++c) {
        int x[3];
        g.coords(c, x[0], x[1], x[2]);
        for (int a = 0; a < 3; ++a) {
            if (x[a] == 0) continue;
            const size_t lo = c - strides[a];
            const int32_t i = m.cv_of[lo], j = m.cv_of[c];
            if ((i < 0 && j < 0) || i == j) continue;
            if (i < 0 && kind[lo] != kInlet && kind[lo] != kOutlet) continue;
            if (j < 0 && kind[c] != kInlet && kind[c] != kOutlet) continue;
            const Part p = corners.face(x[0], x[1], x[2], a);
            if (p.m < kMinAperture) continue;
            const V3 xf = p.mx * (1.0 / p.m);
            if (i >= 0) close((size_t)i, a, p.m);
            if (j >= 0) close((size_t)j, a, -p.m);
            if (i >= 0 && j >= 0) {
                m.face.push_back({i, j, (int8_t)a, 1, p.m, xf});
            } else {
                const uint8_t k = kind[i >= 0 ? c : lo];
                (k == kInlet ? in : out)
                    .push_back({i >= 0 ? i : j, -1, (int8_t)a, (int8_t)(i >= 0 ? 1 : -1), p.m, xf});
            }
        }
    }
    m.n_interior = m.face.size();
    m.n_inlet = in.size();
    m.n_outlet = out.size();
    m.face.insert(m.face.end(), in.begin(), in.end());
    m.face.insert(m.face.end(), out.begin(), out.end());
    m.cf_start.assign(n + 1, 0);
    for (const auto& f : m.face) {
        ++m.cf_start[(size_t)f.a + 1];
        if (f.b >= 0) ++m.cf_start[(size_t)f.b + 1];
    }
    for (size_t i = 0; i < n; ++i) m.cf_start[i + 1] += m.cf_start[i];
    m.cf.resize((size_t)m.cf_start[n]);
    {
        std::vector<int32_t> next(m.cf_start.begin(), m.cf_start.end() - 1);
        for (size_t f = 0; f < m.face.size(); ++f) {
            m.cf[(size_t)next[(size_t)m.face[f].a]++] = (int32_t)f;
            if (m.face[f].b >= 0) m.cf[(size_t)next[(size_t)m.face[f].b]++] = (int32_t)f;
        }
    }

    // ── Walls: wetted area, closest wall point, distance ────────────────────────────────
    // The closure vector gives the wetted area of a volume with one flat piece of wall exactly;
    // where the wall turns inside a volume (a duct's corner) the mesh says by how much more.
    m.wall_area.assign(n, 0.0);
    std::vector<V3> facing(n);
    each_piece(g, shells, 0.5, [&](const std::array<V3, 3>& T, const V3& nrm) {
        const V3 c = (T[0] + T[1] + T[2]) * (1.0 / 3.0);
        const int x0 = (int)std::floor(c.x), y0 = (int)std::floor(c.y), z0 = (int)std::floor(c.z);
        if (x0 < 0 || y0 < 0 || z0 < 0 || x0 >= g.nx || y0 >= g.ny || z0 >= g.nz) return;
        const uint8_t here = kind[g.at(x0, y0, z0)];
        if (here == kInlet || here == kOutlet) return;
        int32_t owner = m.cv_of[g.at(x0, y0, z0)];
        if (owner < 0) {
            double best = 2.0;
            for (int x = std::max(0, x0 - 1); x <= std::min(g.nx - 1, x0 + 1); ++x)
                for (int y = std::max(0, y0 - 1); y <= std::min(g.ny - 1, y0 + 1); ++y)
                    for (int z = std::max(0, z0 - 1); z <= std::min(g.nz - 1, z0 + 1); ++z) {
                        const int32_t i = m.cv_of[g.at(x, y, z)];
                        if (i < 0) continue;
                        const double d = norm(m.x[(size_t)i] - c);
                        if (d < best) best = d, owner = i;
                    }
        }
        if (owner < 0) return;
        const double a = 0.5 * norm(cross(T[1] - T[0], T[2] - T[0]));
        m.wall_area[(size_t)owner] += a;
        facing[(size_t)owner] = facing[(size_t)owner] + nrm * a;
    });
    for (size_t i = 0; i < n; ++i) {
        const double flat = norm(m.wall_vec[i]), turn = norm(facing[i]);
        m.wall_area[i] = flat < 1e-3 ? 0.0
                                     : flat * (turn > 0.0 ? std::min(m.wall_area[i] / turn, 3.0) : 1.0);
    }
    m.y.assign(n, kInf);
    m.wall_n.resize(n);
    m.foot.resize(n);
    auto& foot = m.foot;
    each_piece(g, shells, 4.0, [&](const std::array<V3, 3>& T, const V3& nrm) {
        const Box b = box_of(T, 2.0, 0.5, g.nx, g.ny, g.nz);
        for (int x = b.lo[0]; x <= b.hi[0]; ++x)
            for (int y = b.lo[1]; y <= b.hi[1]; ++y)
                for (int z = b.lo[2]; z <= b.hi[2]; ++z) {
                    const size_t c = g.at(x, y, z);
                    const int32_t cv = m.cv_of[c];
                    if (cv < 0 || (size_t)m.cell[(size_t)cv] != c) continue;
                    const size_t i = (size_t)cv;
                    if (std::abs(dot(m.x[i] - T[0], nrm)) >= m.y[i]) continue;
                    const V3 q = closest_on_triangle(m.x[i], T[0], T[1], T[2]);
                    const double d = norm(m.x[i] - q);
                    if (d >= m.y[i]) continue;
                    m.y[i] = d;
                    foot[i] = q;
                    m.wall_n[i] = d > 1e-4 ? (m.x[i] - q) * (1.0 / d) : nrm;
                }
    });
    // The closest wall point then spreads from volume to volume.
    using Item = std::pair<double, int32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pq;
    for (size_t i = 0; i < n; ++i) {
        if (!std::isfinite(m.y[i])) continue;
        m.y[i] = std::max(m.y[i], 0.05);
        pq.push({m.y[i], (int32_t)i});
    }
    const auto across = [&](size_t i, int32_t f) {
        const auto& fc = m.face[(size_t)f];
        return fc.b < 0 ? -1 : ((size_t)fc.a == i ? fc.b : fc.a);
    };
    while (!pq.empty()) {
        const auto [d, u] = pq.top();
        pq.pop();
        const size_t i = (size_t)u;
        if (d > m.y[i]) continue;
        for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
            const int32_t j = across(i, m.cf[(size_t)k]);
            if (j < 0) continue;
            const double nd = norm(m.x[(size_t)j] - foot[i]);
            if (nd >= m.y[(size_t)j] - 1e-9) continue;
            m.y[(size_t)j] = nd;
            foot[(size_t)j] = foot[i];
            m.wall_n[(size_t)j] = (m.x[(size_t)j] - foot[i]) * (1.0 / nd);
            pq.push({nd, j});
        }
    }
    // Around a re-entrant edge the wall can pass almost through the centroid. Its distance is then
    // not the volume's own scale, and the gradients built on it make the iteration blow up.
    for (size_t i = 0; i < n; ++i) {
        const double least = m.wall_area[i] > 0.0 ? 0.5 * m.vol[i] / m.wall_area[i] : 0.0;
        if (!std::isfinite(m.y[i]) || m.y[i] >= least) continue;
        m.y[i] = least;
        foot[i] = m.x[i] - m.wall_n[i] * least;
    }
    for (double& y : m.y)
        if (!std::isfinite(y)) y = 1.0;
    return m;
}

// ── Turbulence closure ──────────────────────────────────────────────────────────────────
namespace {
// Law of the wall, u+ = ln(y+)/kappa + B. These two values pass within 1% of the pipe
// measurements of McKeon et al. (JFM 501, 2004: kappa 0.421, B 5.60) for y+ 100 to 1000.
constexpr double kKarman = 0.41;
constexpr double kLogB = 5.2;
// Colebrook-White roughness: the log law shifts down by ln(1 + 0.3 ks+)/kappa.
constexpr double kRough = 0.3;
// Spalart-Allmaras (1992), standard constants.
constexpr double kCb1 = 0.1355, kCb2 = 0.622, kSigma = 2.0 / 3.0;
constexpr double kCw2 = 0.3, kCw3 = 2.0, kCv1 = 7.1;
constexpr double kCw1 = kCb1 / (kKarman * kKarman) + (1.0 + kCb2) / kSigma;
double eddy_viscosity(double nt, double nu) {
    const double c = nt / nu, c3 = c * c * c;
    return nt * c3 / (c3 + kCv1 * kCv1 * kCv1);
}
}  // namespace

double wall_friction_velocity(double u, double y, double nu, double ks, double guess) {
    // Spalding's formula y+ = u+ + e^{-kB} (e^{ku+} - 1 - ku+ - (ku+)^2/2 - (ku+)^3/6), whose
    // log branch carries the roughness, solved for u_tau by Newton.
    if (!(u > 0.0) || !(y > 0.0) || !(nu > 0.0)) return 0.0;
    const double E0 = std::exp(-kKarman * kLogB);
    double ut = guess > 0.0 ? guess : std::sqrt(nu * u / y);
    for (int it = 0; it < 60; ++it) {
        ut = std::max(ut, u / 80.0);  // u+ <= 80 keeps exp() finite
        const double E = E0 * (1.0 + kRough * ks * ut / nu);
        const double up = u / ut, k = kKarman * up, e = std::exp(k);
        const double tail = e - 1.0 - k - 0.5 * k * k - k * k * k / 6.0;
        const double f = up + E * tail - y * ut / nu;
        const double df = -(1.0 + E * kKarman * (e - 1.0 - k - 0.5 * k * k)) * up / ut - y / nu +
                          E0 * kRough * ks / nu * tail;
        double next = ut - f / df;
        if (!(next > 0.0) || !std::isfinite(next)) next = 0.5 * ut;
        const bool done = std::abs(next - ut) <= 1e-10 * ut;
        ut = next;
        if (done) break;
    }
    return ut;
}

namespace {

// Symmetric 3x3 inverse packed xx, xy, xz, yy, yz, zz.
using Sym = std::array<double, 6>;
Sym invert(Sym a) {
    const double floor = 1e-6 * (a[0] + a[3] + a[5]) + 1e-12;
    a[0] += floor;
    a[3] += floor;
    a[5] += floor;
    const double c0 = a[3] * a[5] - a[4] * a[4], c1 = a[2] * a[4] - a[1] * a[5],
                 c2 = a[1] * a[4] - a[2] * a[3];
    const double inv = 1.0 / (a[0] * c0 + a[1] * c1 + a[2] * c2);
    return {c0 * inv, c1 * inv, c2 * inv, (a[0] * a[5] - a[2] * a[2]) * inv,
            (a[1] * a[2] - a[0] * a[4]) * inv, (a[0] * a[3] - a[1] * a[1]) * inv};
}
V3 mul(const Sym& m, const V3& v) {
    return {m[0] * v.x + m[1] * v.y + m[2] * v.z, m[1] * v.x + m[3] * v.y + m[4] * v.z,
            m[2] * v.x + m[4] * v.y + m[5] * v.z};
}
void add_outer(Sym& m, const V3& d) {
    const double w = 1.0 / dot(d, d);
    m[0] += w * d.x * d.x;
    m[1] += w * d.x * d.y;
    m[2] += w * d.x * d.z;
    m[3] += w * d.y * d.y;
    m[4] += w * d.y * d.z;
    m[5] += w * d.z * d.z;
}

// Multigrid-preconditioned conjugate gradients for the pressure correction. Coarse levels
// merge the volumes in 2x2x2 blocks of the grid; coarse coefficients are sums of fine ones.
struct Poisson {
    struct Level {
        size_t n = 0;
        std::vector<int32_t> a, b;           // coupled pairs
        std::vector<int32_t> start, link;    // per row: pair index
        std::vector<double> c, bound, diag;  // pair coefficient, boundary part, diagonal
        std::vector<int32_t> up;             // row -> coarse row
        std::vector<int32_t> pair_up;        // pair -> coarse pair (-1 = inside one block)
        std::vector<double> x, r, t;
    };
    std::vector<Level> level;
    int threads;

    Poisson(const Mesh& m, const Grid& g, int threads_) : threads(threads_) {
        Level l0;
        l0.n = m.cells();
        for (size_t f = 0; f < m.n_interior; ++f) l0.a.push_back(m.face[f].a), l0.b.push_back(m.face[f].b);
        std::vector<std::array<int, 3>> pos(l0.n);
        for (size_t i = 0; i < l0.n; ++i) g.coords((size_t)m.cell[i], pos[i][0], pos[i][1], pos[i][2]);
        level.push_back(std::move(l0));
        while (true) {
            Level& f = level.back();
            index(f);
            if (f.n <= 40 || level.size() > 12) break;
            std::unordered_map<uint64_t, int32_t> block;
            std::vector<std::array<int, 3>> up_pos;
            f.up.resize(f.n);
            for (size_t i = 0; i < f.n; ++i) {
                const std::array<int, 3> q{pos[i][0] / 2, pos[i][1] / 2, pos[i][2] / 2};
                const uint64_t key = ((uint64_t)q[0] << 42) | ((uint64_t)q[1] << 21) | (uint64_t)q[2];
                const auto [it, fresh] = block.emplace(key, (int32_t)up_pos.size());
                if (fresh) up_pos.push_back(q);
                f.up[i] = it->second;
            }
            if (up_pos.size() * 10 > f.n * 9) {
                f.up.clear();
                break;
            }
            Level c;
            c.n = up_pos.size();
            std::unordered_map<uint64_t, int32_t> pair;
            f.pair_up.resize(f.a.size());
            for (size_t k = 0; k < f.a.size(); ++k) {
                int32_t p = f.up[(size_t)f.a[k]], q = f.up[(size_t)f.b[k]];
                if (p == q) {
                    f.pair_up[k] = -1;
                    continue;
                }
                if (p > q) std::swap(p, q);
                const auto [it, fresh] =
                    pair.emplace(((uint64_t)(uint32_t)p << 32) | (uint32_t)q, (int32_t)c.a.size());
                if (fresh) c.a.push_back(p), c.b.push_back(q);
                f.pair_up[k] = it->second;
            }
            pos.swap(up_pos);
            level.push_back(std::move(c));
        }
    }
    static void index(Level& l) {
        l.start.assign(l.n + 1, 0);
        for (size_t k = 0; k < l.a.size(); ++k) ++l.start[(size_t)l.a[k] + 1], ++l.start[(size_t)l.b[k] + 1];
        for (size_t i = 0; i < l.n; ++i) l.start[i + 1] += l.start[i];
        l.link.resize(2 * l.a.size());
        std::vector<int32_t> next(l.start.begin(), l.start.end() - 1);
        for (size_t k = 0; k < l.a.size(); ++k) {
            l.link[(size_t)next[(size_t)l.a[k]]++] = (int32_t)k;
            l.link[(size_t)next[(size_t)l.b[k]]++] = (int32_t)k;
        }
        l.c.assign(l.a.size(), 0.0);
        l.bound.assign(l.n, 0.0);
        l.diag.assign(l.n, 0.0);
        l.x.assign(l.n, 0.0);
        l.r.assign(l.n, 0.0);
        l.t.assign(l.n, 0.0);
    }
    // Fine coefficients are in level[0].c and .bound; build the rest.
    void assemble() {
        for (size_t s = 0; s < level.size(); ++s) {
            Level& l = level[s];
            each(l.n, threads, [&](size_t i) {
                double d = l.bound[i];
                for (int32_t k = l.start[i]; k < l.start[i + 1]; ++k) d += l.c[(size_t)l.link[(size_t)k]];
                l.diag[i] = d > 0.0 ? d : 1.0;
            });
            if (l.up.empty()) break;
            Level& c = level[s + 1];
            std::fill(c.c.begin(), c.c.end(), 0.0);
            std::fill(c.bound.begin(), c.bound.end(), 0.0);
            // Constant blocks overstate the coarse stiffness of a smooth field by the block
            // size, 2; the halved operator gives the correction its right length.
            for (size_t k = 0; k < l.c.size(); ++k)
                if (l.pair_up[k] >= 0) c.c[(size_t)l.pair_up[k]] += 0.5 * l.c[k];
            for (size_t i = 0; i < l.n; ++i) c.bound[(size_t)l.up[i]] += 0.5 * l.bound[i];
        }
    }
    void residual(const Level& l, const std::vector<double>& x, const std::vector<double>& b,
                  std::vector<double>& r) const {
        each(l.n, threads, [&](size_t i) {
            double s = b[i] - l.diag[i] * x[i];
            for (int32_t k = l.start[i]; k < l.start[i + 1]; ++k) {
                const size_t p = (size_t)l.link[(size_t)k];
                s += l.c[p] * x[(size_t)((size_t)l.a[p] == i ? l.b[p] : l.a[p])];
            }
            r[i] = s;
        });
    }
    // One symmetric V-cycle on level s for level[s].r, result in level[s].x.
    void cycle(size_t s) {
        Level& l = level[s];
        constexpr double kOmega = 0.8;
        const auto smooth = [&] {
            residual(l, l.x, l.r, l.t);
            each(l.n, threads, [&](size_t i) { l.x[i] += kOmega * l.t[i] / l.diag[i]; });
        };
        each(l.n, threads, [&](size_t i) { l.x[i] = kOmega * l.r[i] / l.diag[i]; });
        if (l.up.empty()) {
            for (int k = 0; k < 40; ++k) smooth();
            return;
        }
        smooth();
        residual(l, l.x, l.r, l.t);
        Level& c = level[s + 1];
        std::fill(c.r.begin(), c.r.end(), 0.0);
        for (size_t i = 0; i < l.n; ++i) c.r[(size_t)l.up[i]] += l.t[i];
        cycle(s + 1);
        each(l.n, threads, [&](size_t i) { l.x[i] += c.x[(size_t)l.up[i]]; });
        smooth();
        smooth();
    }
    // Solve A x = b to a relative residual `tol`, from x = 0.
    int solve(const std::vector<double>& b, std::vector<double>& x, double tol, int max_it) {
        Level& l = level[0];
        const size_t n = l.n;
        x.assign(n, 0.0);
        std::vector<double> r = b, d(n), q(n);
        const double b2 = sum(n, threads, [&](size_t i) { return b[i] * b[i]; });
        if (!(b2 > 0.0)) return 0;
        double rz = 0.0;
        for (int it = 1; it <= max_it; ++it) {
            l.r = r;
            cycle(0);
            const double next = sum(n, threads, [&](size_t i) { return r[i] * l.x[i]; });
            const double beta = it > 1 ? next / rz : 0.0;
            rz = next;
            each(n, threads, [&](size_t i) { d[i] = l.x[i] + beta * d[i]; });
            each(n, threads, [&](size_t i) {
                double s = l.diag[i] * d[i];
                for (int32_t k = l.start[i]; k < l.start[i + 1]; ++k) {
                    const size_t p = (size_t)l.link[(size_t)k];
                    s -= l.c[p] * d[(size_t)((size_t)l.a[p] == i ? l.b[p] : l.a[p])];
                }
                q[i] = s;
            });
            const double dq = sum(n, threads, [&](size_t i) { return d[i] * q[i]; });
            if (!(dq > 0.0)) return it;
            const double alpha = rz / dq;
            each(n, threads, [&](size_t i) {
                x[i] += alpha * d[i];
                r[i] -= alpha * q[i];
            });
            const double r2 = sum(n, threads, [&](size_t i) { return r[i] * r[i]; });
            if (r2 < tol * tol * b2) return it;
        }
        return max_it;
    }
};

}  // namespace

Potential path_potential(const Mesh& m, const Grid& g, int threads) {
    const size_t n = m.cells(), n_out0 = m.n_interior + m.n_inlet;
    Potential out;
    Poisson poisson(m, g, threads);
    auto& P0 = poisson.level[0];
    std::vector<double> rhs(n, 0.0);
    std::vector<Sym> G(n, Sym{});
    for (size_t f = 0; f < m.face.size(); ++f) {
        const auto& fc = m.face[f];
        const size_t i = (size_t)fc.a;
        const V3 d = (fc.b >= 0 ? m.x[(size_t)fc.b] : fc.x) - m.x[i];
        add_outer(G[i], d);
        if (fc.b >= 0) {
            add_outer(G[(size_t)fc.b], d);
            P0.c[f] = fc.area / std::max(comp(d, fc.axis), 0.3);
            continue;
        }
        const double c = fc.area / std::max(std::abs(comp(d, fc.axis)), 0.2);
        P0.bound[i] += c;
        if (f >= n_out0) rhs[i] += c;
    }
    poisson.assemble();
    poisson.solve(rhs, out.value, 1e-9, 400);
    out.grad.assign(n, {});
    for (size_t f = 0; f < m.face.size(); ++f) {
        const auto& fc = m.face[f];
        const size_t i = (size_t)fc.a;
        const V3 d = (fc.b >= 0 ? m.x[(size_t)fc.b] : fc.x) - m.x[i];
        const double far = fc.b >= 0 ? out.value[(size_t)fc.b] : (f >= n_out0 ? 1.0 : 0.0);
        const V3 s = d * ((far - out.value[i]) / dot(d, d));
        out.grad[i] = out.grad[i] + s;
        if (fc.b >= 0) out.grad[(size_t)fc.b] = out.grad[(size_t)fc.b] + s;
    }
    for (size_t i = 0; i < n; ++i) out.grad[i] = mul(invert(G[i]), out.grad[i]);
    return out;
}

Result solve(const Mesh& m, const Grid& g, const Config& cfg, std::vector<V3> u0,
             std::vector<double> p0, const std::function<bool()>& should_cancel,
             const std::function<void(int, double, double)>& on_iteration) {
    Result R;
    const size_t n = m.cells(), nf = m.face.size(), n_in0 = m.n_interior,
                 n_out0 = m.n_interior + m.n_inlet;
    const int threads = cfg.threads;
    const double nu = cfg.nu;
    const bool rans = cfg.turbulent;
    auto& u = R.u;
    auto& p = R.p;
    u = std::move(u0);
    p = std::move(p0);
    R.nut.assign(n, 0.0);
    R.u_tau.assign(n, 0.0);
    R.grad_p.assign(n, {});
    auto& F = R.flux;
    F.assign(nf, 0.0);

    // ── Fixed geometry: least-squares gradients and face interpolation ──────────────────
    const auto unit = [](int axis) {
        return V3{axis == 0 ? 1.0 : 0.0, axis == 1 ? 1.0 : 0.0, axis == 2 ? 1.0 : 0.0};
    };
    // Gp: neighbours + outlet; Gu: neighbours + inlet; Gw: Gu + the wall point (value 0).
    std::vector<Sym> Gp(n), Gu(n), Gw(n);
    struct FaceGeo {
        double wa, dn;  // weight of a; centroid distance along the axis (never tiny)
        V3 d, skew;     // b - a (boundary: face - a); face centroid - interpolation point
    };
    std::vector<FaceGeo> geo(nf);
    for (size_t f = 0; f < nf; ++f) {
        const auto& fc = m.face[f];
        const V3 xa = m.x[(size_t)fc.a];
        FaceGeo& e = geo[f];
        if (fc.b >= 0) {
            const V3 xb = m.x[(size_t)fc.b];
            e.d = xb - xa;
            const double da = std::max(1e-3, comp(fc.x - xa, fc.axis)),
                         db = std::max(1e-3, comp(xb - fc.x, fc.axis));
            e.wa = db / (da + db);
            e.dn = std::max(comp(e.d, fc.axis), 0.3);
            e.skew = fc.x - (xa * e.wa + xb * (1.0 - e.wa));
        } else {
            e.d = fc.x - xa;
            e.wa = 1.0;
            e.dn = std::max(std::abs(comp(e.d, fc.axis)), 0.2);
            e.skew = e.d;
        }
    }
    const auto other = [&](const Mesh::Face& f, size_t i) { return (size_t)((size_t)f.a == i ? f.b : f.a); };
    each(n, threads, [&](size_t i) {
        Sym nb{}, sp{}, su{};
        for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
            const size_t f = (size_t)m.cf[(size_t)k];
            if (f < n_in0) add_outer(nb, geo[f].d);
            else if (f < n_out0) add_outer(su, geo[f].d);
            else add_outer(sp, geo[f].d);
        }
        for (int k = 0; k < 6; ++k) sp[k] += nb[k], su[k] += nb[k];
        Gp[i] = invert(sp);
        Gu[i] = invert(su);
        if (m.wall_area[i] > 0.0) add_outer(su, m.foot[i] - m.x[i]);
        Gw[i] = invert(su);
    });
    // Gradient of phi; `bc(f)` gives (use, value) on boundary faces.
    const auto gradient = [&](const auto& phi, const std::vector<Sym>& G, bool wall, auto bc,
                              std::vector<V3>& out) {
        each(n, threads, [&](size_t i) {
            V3 s;
            const double c = phi(i);
            for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
                const size_t f = (size_t)m.cf[(size_t)k];
                const V3& d = geo[f].d;
                double dv;
                if (f < n_in0) {
                    dv = (size_t)m.face[f].a == i ? phi((size_t)m.face[f].b) - c
                                                  : c - phi((size_t)m.face[f].a);
                } else {
                    const std::pair<bool, double> v = bc(f);
                    if (!v.first) continue;
                    dv = v.second - c;
                }
                s = s + d * (dv / dot(d, d));
            }
            if (wall && m.wall_area[i] > 0.0) {
                const V3 d = m.foot[i] - m.x[i];
                s = s + d * (-c / dot(d, d));
            }
            out[i] = mul(G[i], s);
        });
    };

    // ── Inflow ──────────────────────────────────────────────────────────────────────────
    std::vector<double> uin = cfg.inlet_u, ntin(m.n_inlet, 0.0);
    const auto set_inflow = [&] {
        double q = 0.0;
        for (size_t k = 0; k < m.n_inlet; ++k) q += m.face[n_in0 + k].area * uin[k];
        const double s = q > 0.0 ? cfg.inlet_flux / q : 0.0;
        for (size_t k = 0; k < m.n_inlet; ++k) {
            uin[k] *= s;
            F[n_in0 + k] = -m.face[n_in0 + k].area * uin[k];  // outward
        }
    };
    set_inflow();
    const auto inlet_velocity = [&](size_t f) {
        return unit(m.face[f].axis) * (-m.face[f].sign * uin[f - n_in0]);
    };
    for (size_t f = 0; f < n_in0; ++f) {
        const auto& fc = m.face[f];
        F[f] = fc.area * (geo[f].wa * comp(u[(size_t)fc.a], fc.axis) +
                          (1.0 - geo[f].wa) * comp(u[(size_t)fc.b], fc.axis));
    }
    for (size_t f = n_out0; f < nf; ++f)
        F[f] = m.face[f].area * m.face[f].sign * comp(u[(size_t)m.face[f].a], m.face[f].axis);

    // ── Turbulence state ────────────────────────────────────────────────────────────────
    std::vector<double> nt(rans ? n : 0, 0.0), drag(n, 0.0);
    if (rans) {
        const double ut0 = std::sqrt(cfg.f_guess / 8.0);
        for (size_t i = 0; i < n; ++i) {
            const double xi = 1.0 - std::min(1.0, m.y[i] / cfg.radius);
            nt[i] = kKarman * ut0 * cfg.radius / 6.0 * (1.0 - xi * xi) * (1.0 + 2.0 * xi * xi);
            R.u_tau[i] = ut0;
        }
        for (size_t k = 0; k < m.n_inlet; ++k) ntin[k] = nt[(size_t)m.face[n_in0 + k].a];
    }
    std::vector<V3> gu(n), gv(n), gw(n), gp(n), gc(n), gn(rans ? n : 0), force(n);
    const auto velocity_gradients = [&] {
        const auto& G = rans ? Gu : Gw;
        const auto one = [&](int axis, std::vector<V3>& out) {
            gradient([&](size_t i) { return comp(u[i], axis); }, G, !rans,
                     [&](size_t f) {
                         return f < n_out0 ? std::pair<bool, double>{true, comp(inlet_velocity(f), axis)}
                                           : std::pair<bool, double>{false, 0.0};
                     },
                     out);
        };
        one(0, gu);
        one(1, gv);
        one(2, gw);
    };
    const auto update_walls = [&] {
        if (!rans) {
            each(n, threads, [&](size_t i) { drag[i] = nu * m.wall_area[i] / m.y[i]; });
            return;
        }
        // Wall function: friction velocity from the volume's own speed along the wall, and the
        // eddy viscosity of an equilibrium layer, nt = kappa u_tau y.
        each(n, threads, [&](size_t i) {
            if (!(m.wall_area[i] > 0.0)) return;
            const double speed = norm(u[i] - m.wall_n[i] * dot(u[i], m.wall_n[i]));
            R.u_tau[i] = wall_friction_velocity(speed, m.y[i], nu, cfg.ks, R.u_tau[i]);
            nt[i] = kKarman * R.u_tau[i] * m.y[i];
            drag[i] = speed > 0.0 ? R.u_tau[i] * R.u_tau[i] * m.wall_area[i] / speed : 0.0;
        });
    };
    const auto update_nut = [&] {
        each(n, threads, [&](size_t i) { R.nut[i] = eddy_viscosity(nt[i], nu); });
    };

    // ── Iteration ───────────────────────────────────────────────────────────────────────
    std::vector<double> ab(nf, 0.0), ba(nf, 0.0), ap(n), D(n), pc(n), rhs(n);
    std::vector<V3> b(n), next(n);
    Poisson poisson(m, g, threads);
    constexpr double kRelaxU = 0.8, kRelaxNt = 0.8;
    std::vector<double> dp_hist;
    const double flux_ref = cfg.inlet_flux;
    auto next_memory_check = std::chrono::steady_clock::now();
    const auto face_nu = [&](size_t f, const std::vector<double>& cell_nu) {
        const auto& fc = m.face[f];
        if (fc.b < 0) return cell_nu[(size_t)fc.a];
        return geo[f].wa * cell_nu[(size_t)fc.a] + (1.0 - geo[f].wa) * cell_nu[(size_t)fc.b];
    };
    // Momentum: the viscosity that gives the right stress between two points of a wall layer,
    // where the eddy viscosity varies strongly over one cell. For a uniform stress the velocity
    // difference is the integral of 1/(nu + nut), with nt linear in between (3-point Gauss).
    const auto stress_nu = [&](size_t f) {
        const auto& fc = m.face[f];
        if (!rans) return nu;
        const double a = nt[(size_t)fc.a], b = fc.b < 0 ? a : nt[(size_t)fc.b];
        if (std::abs(b - a) < 0.02 * (a + b)) return nu + eddy_viscosity(0.5 * (a + b), nu);
        const auto inv = [&](double s) { return 1.0 / (nu + eddy_viscosity(a + (b - a) * s, nu)); };
        return 18.0 / (5.0 * inv(0.1127016653792583) + 8.0 * inv(0.5) + 5.0 * inv(0.8872983346207417));
    };
    // Upwind + diffusion coefficients of a transported quantity with viscosity `mu(f)`.
    const auto coefficients = [&](const auto& mu) {
        each(nf, threads, [&](size_t f) {
            const auto& fc = m.face[f];
            const double k = mu(f) * fc.area / geo[f].dn;
            if (f < n_in0) {
                ab[f] = k + std::max(-F[f], 0.0);
                ba[f] = k + std::max(F[f], 0.0);
            } else {  // inflow brings the boundary value, outflow leaves with the volume's own
                ab[f] = (f < n_out0 ? k : 0.0) + std::max(-F[f], 0.0);
                ba[f] = 0.0;
            }
        });
    };
    const auto neighbours = [&](size_t i, const auto& visit) {
        for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
            const size_t f = (size_t)m.cf[(size_t)k];
            const bool mine = (size_t)m.face[f].a == i;
            visit(f, mine, mine ? ab[f] : ba[f]);
        }
    };

    if (rans) update_nut();
    for (int it = 1; it <= cfg.max_iterations; ++it) {
        R.iterations = it;
        // Momentum --------------------------------------------------------------------
        velocity_gradients();
        update_walls();
        if (rans) update_nut();
        gradient([&](size_t i) { return p[i]; }, Gp, false,
                 [&](size_t f) { return std::pair<bool, double>{f >= n_out0, 0.0}; }, gp);
        each(n, threads, [&](size_t i) {
            // Pressure force: face pressures over the open faces, the wall's own on the wall.
            V3 s;
            for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
                const size_t f = (size_t)m.cf[(size_t)k];
                const auto& fc = m.face[f];
                double pf = 0.0;  // relative to p[i]
                if (f < n_in0) {
                    const size_t j = other(fc, i);
                    const double w = (size_t)fc.a == i ? geo[f].wa : 1.0 - geo[f].wa;
                    pf = (1.0 - w) * (p[j] - p[i]) + 0.5 * dot(gp[i] + gp[j], geo[f].skew);
                } else {
                    pf = f < n_out0 ? dot(gp[i], geo[f].d) : -p[i];
                }
                const double sgn = fc.b < 0 ? fc.sign : ((size_t)fc.a == i ? 1.0 : -1.0);
                s = s - unit(fc.axis) * (sgn * fc.area * pf);
            }
            s = s - m.wall_vec[i] * dot(gp[i], m.foot[i] - m.x[i]);
            gc[i] = s * (-1.0 / m.vol[i]);  // the mean gradient this force stands for
            // At the wall nu u'' equals the pressure gradient along it, so the shear there is
            // nu u/y less half of gradient times y: exact for a parabolic profile.
            if (!rans && m.wall_area[i] > 0.0) {
                const V3 along = gp[i] - m.wall_n[i] * dot(gp[i], m.wall_n[i]);
                s = s + along * (0.5 * m.y[i] * m.wall_area[i]);
            }
            force[i] = s;
        });
        coefficients(stress_nu);
        each(n, threads, [&](size_t i) {
            double diag = drag[i];
            V3 src = force[i];
            neighbours(i, [&](size_t f, bool mine, double a) {
                diag += a;
                const auto& fc = m.face[f];
                const double out = fc.b < 0 || mine ? F[f] : -F[f];
                if (f >= n_out0) return;  // zero gradient
                if (f >= n_in0) {
                    src = src + inlet_velocity(f) * a;
                    return;
                }
                const size_t j = other(fc, i);
                // Second-order part of the convected value, explicit.
                const size_t up = out >= 0.0 ? i : j;
                const V3 r = fc.x - m.x[up];
                src = src - V3{dot(gu[up], r), dot(gv[up], r), dot(gw[up], r)} * out;
                // Diffusion the two-point difference misses, and the transpose stress.
                const double sgn = mine ? 1.0 : -1.0;
                const V3 e = unit(fc.axis);
                const V3 t = e - geo[f].d * (1.0 / geo[f].dn);
                const V3 mu_u = (gu[i] + gu[j]) * 0.5, mu_v = (gv[i] + gv[j]) * 0.5,
                         mu_w = (gw[i] + gw[j]) * 0.5;
                const double k = stress_nu(f) * fc.area * sgn;
                src = src + V3{dot(mu_u, t), dot(mu_v, t), dot(mu_w, t)} * k;
                src = src + V3{comp(mu_u, 0) * e.x + comp(mu_v, 0) * e.y + comp(mu_w, 0) * e.z,
                               comp(mu_u, 1) * e.x + comp(mu_v, 1) * e.y + comp(mu_w, 1) * e.z,
                               comp(mu_u, 2) * e.x + comp(mu_v, 2) * e.y + comp(mu_w, 2) * e.z} *
                                k;
            });
            ap[i] = diag;
            b[i] = src;
        });
        const auto residual_of = [&](size_t i) {
            V3 r = b[i] - u[i] * ap[i];
            neighbours(i, [&](size_t f, bool, double a) {
                if (f < n_in0) r = r + u[other(m.face[f], i)] * a;
            });
            return norm(r);
        };
        R.residual = sum(n, threads, residual_of) / flux_ref;
        for (size_t i = 0; i < n; ++i) b[i] = b[i] + u[i] * (ap[i] * (1.0 / kRelaxU - 1.0));
        for (int sweep = 0; sweep < 6; ++sweep) {
            each(n, threads, [&](size_t i) {
                V3 s = b[i];
                neighbours(i, [&](size_t f, bool, double a) {
                    if (f < n_in0) s = s + u[other(m.face[f], i)] * a;
                });
                next[i] = s * (kRelaxU / ap[i]);
            });
            u.swap(next);
        }
        // Pressure correction (SIMPLEC) ------------------------------------------------
        each(n, threads, [&](size_t i) {
            double off = 0.0;
            neighbours(i, [&](size_t f, bool, double a) {
                if (f < n_in0) off += a;
            });
            D[i] = m.vol[i] / std::max(ap[i] / kRelaxU - off, 0.05 * ap[i]);
        });
        Poisson::Level& P0 = poisson.level[0];
        std::fill(P0.bound.begin(), P0.bound.end(), 0.0);
        each(n_in0, threads, [&](size_t f) {
            const auto& fc = m.face[f];
            const size_t i = (size_t)fc.a, j = (size_t)fc.b;
            const FaceGeo& e = geo[f];
            const double Df = e.wa * D[i] + (1.0 - e.wa) * D[j];
            P0.c[f] = Df * fc.area / e.dn;
            const V3 uf = u[i] * e.wa + u[j] * (1.0 - e.wa);
            const V3 gf = gc[i] * e.wa + gc[j] * (1.0 - e.wa);
            const V3 s{dot(gu[i] + gu[j], e.skew), dot(gv[i] + gv[j], e.skew),
                       dot(gw[i] + gw[j], e.skew)};
            F[f] = fc.area * (comp(uf, fc.axis) + 0.5 * comp(s, fc.axis)) -
                   P0.c[f] * (p[j] - p[i] - dot(gf, e.d));
        });
        for (size_t f = n_out0; f < nf; ++f) {
            const auto& fc = m.face[f];
            const size_t i = (size_t)fc.a;
            const double c = D[i] * fc.area / geo[f].dn;
            P0.bound[i] += c;
            F[f] = fc.area * fc.sign * comp(u[i], fc.axis) - c * (-p[i] - dot(gc[i], geo[f].d));
        }
        const auto divergence = [&](size_t i) {
            double s = 0.0;
            for (int32_t k = m.cf_start[i]; k < m.cf_start[i + 1]; ++k) {
                const size_t f = (size_t)m.cf[(size_t)k];
                s += m.face[f].b < 0 || (size_t)m.face[f].a == i ? F[f] : -F[f];
            }
            return s;
        };
        each(n, threads, [&](size_t i) { rhs[i] = -divergence(i); });
        R.continuity = sum(n, threads, [&](size_t i) { return std::abs(rhs[i]); }) / flux_ref;
        poisson.assemble();
        poisson.solve(rhs, pc, 0.02, 60);
        each(n_in0, threads, [&](size_t f) {
            F[f] -= P0.c[f] * (pc[(size_t)m.face[f].b] - pc[(size_t)m.face[f].a]);
        });
        for (size_t f = n_out0; f < nf; ++f) {
            const size_t i = (size_t)m.face[f].a;
            F[f] += D[i] * m.face[f].area / geo[f].dn * pc[i];
        }
        gradient([&](size_t i) { return pc[i]; }, Gp, false,
                 [&](size_t f) { return std::pair<bool, double>{f >= n_out0, 0.0}; }, gc);
        each(n, threads, [&](size_t i) {
            u[i] = u[i] - gc[i] * D[i];
            p[i] += pc[i];
        });
        // Eddy viscosity ----------------------------------------------------------------
        if (rans) {
            gradient([&](size_t i) { return nt[i]; }, Gw, true,
                     [&](size_t f) {
                         return f < n_out0 ? std::pair<bool, double>{true, ntin[f - n_in0]}
                                           : std::pair<bool, double>{false, 0.0};
                     },
                     gn);
            coefficients([&](size_t f) { return (nu + face_nu(f, nt)) / kSigma; });
            each(n, threads, [&](size_t i) {
                if (m.wall_area[i] > 0.0) return;  // set by the wall function
                double diag = 0.0, src = 0.0;
                neighbours(i, [&](size_t f, bool mine, double a) {
                    diag += a;
                    const auto& fc = m.face[f];
                    if (f >= n_out0) return;
                    if (f >= n_in0) {
                        src += a * ntin[f - n_in0];
                        return;
                    }
                    const size_t j = other(fc, i);
                    const double out = mine ? F[f] : -F[f];
                    const size_t up = out >= 0.0 ? i : j, dn = out >= 0.0 ? j : i;
                    const double jump = nt[dn] - nt[up];  // van Leer limited
                    const V3 d = m.x[dn] - m.x[up];
                    const double back = 2.0 * dot(gn[up], d) - jump;
                    if (back * jump > 0.0) src -= out * back * jump / (back + jump);
                    const V3 t = unit(fc.axis) - geo[f].d * (1.0 / geo[f].dn);
                    src += (nu + face_nu(f, nt)) / kSigma * fc.area * (mine ? 0.5 : -0.5) *
                           dot(gn[i] + gn[j], t);
                });
                const double c = nt[i], y = m.y[i], kd2 = kKarman * kKarman * y * y;
                const V3 w{gw[i].y - gv[i].z, gu[i].z - gw[i].x, gv[i].x - gu[i].y};
                const double vort = norm(w);
                const double fv2 = 1.0 - c / (nu + eddy_viscosity(c, nu));
                const double s_hat = std::max(vort + c / kd2 * fv2, 0.3 * vort) + 1e-30;
                const double r = std::min(c / (s_hat * kd2), 10.0), r2 = r * r;
                const double gg = r + kCw2 * (r2 * r2 * r2 - r), g2 = gg * gg;
                constexpr double c6 = kCw3 * kCw3 * kCw3 * kCw3 * kCw3 * kCw3;
                const double fw = gg * std::pow((1.0 + c6) / (g2 * g2 * g2 + c6), 1.0 / 6.0);
                const double destroy = kCw1 * fw * c / (y * y) * m.vol[i];
                src += (kCb1 * s_hat * c + kCb2 / kSigma * dot(gn[i], gn[i])) * m.vol[i] +
                       destroy * c;
                diag += 2.0 * destroy;
                rhs[i] = src + diag * (1.0 / kRelaxNt - 1.0) * c;
                pc[i] = kRelaxNt / diag;
            });
            for (int sweep = 0; sweep < 6; ++sweep) {
                each(n, threads, [&](size_t i) {
                    if (m.wall_area[i] > 0.0) {
                        D[i] = nt[i];
                        return;
                    }
                    double s = rhs[i];
                    neighbours(i, [&](size_t f, bool, double a) {
                        if (f < n_in0) s += a * nt[other(m.face[f], i)];
                    });
                    D[i] = std::max(s * pc[i], 0.0);
                });
                nt.swap(D);
            }
        }
        if (!cfg.recycle.empty()) {
            for (size_t k = 0; k < m.n_inlet; ++k) {
                const int32_t s = cfg.recycle[k];
                if (s < 0) continue;
                const auto& fc = m.face[n_in0 + k];
                uin[k] = std::max(0.0, -fc.sign * comp(u[(size_t)s], fc.axis));
                if (rans) ntin[k] = nt[(size_t)s];
            }
            set_inflow();
        }
        // Monitoring --------------------------------------------------------------------
        double pin = 0.0, area = 0.0;
        for (size_t f = n_in0; f < n_out0; ++f) {
            const size_t i = (size_t)m.face[f].a;
            pin += m.face[f].area * (p[i] + dot(gp[i], geo[f].d));
            area += m.face[f].area;
        }
        R.dp = pin / area;
        if (!std::isfinite(R.dp) || !std::isfinite(R.residual) || std::abs(R.dp) > 1e8) {
            R.stop = Result::Stop::Diverged;
            return R;
        }
        dp_hist.push_back(R.dp);
        if (on_iteration) on_iteration(it, R.dp, R.residual);
        if (should_cancel && should_cancel()) {
            R.stop = Result::Stop::Cancelled;
            return R;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_memory_check) {
            if (chudware::governor::low_memory_now()) {
                R.stop = Result::Stop::LowMemory;
                return R;
            }
            next_memory_check = now + std::chrono::seconds(1);
        }
        constexpr size_t kWindow = 40;
        if (dp_hist.size() > 2 * kWindow) {
            // How much further the drop would drift if it keeps closing in at its present rate.
            const size_t e = dp_hist.size();
            double lo = kInf, hi = -kInf;
            for (size_t k = e - kWindow; k < e; ++k)
                lo = std::min(lo, dp_hist[k]), hi = std::max(hi, dp_hist[k]);
            const double d1 = dp_hist[e - 1] - dp_hist[e - 1 - kWindow],
                         d2 = dp_hist[e - 1 - kWindow] - dp_hist[e - 1 - 2 * kWindow];
            const double rate = d2 != 0.0 ? std::clamp(d1 / d2, 0.0, 0.95) : 0.0;
            const double scale = std::max(std::abs(R.dp), 1e-12);
            R.dp_drift = std::abs(d1) * std::max(1.0, rate / (1.0 - rate)) / scale;
            R.dp_swing = (hi - lo) / scale;
            if (R.dp_drift < cfg.tol && R.dp_swing < 2.0 * cfg.tol && R.residual < 0.02) {
                R.stop = Result::Stop::Converged;
                break;
            }
        }
    }
    R.grad_p = gp;
    velocity_gradients();
    R.grad_u.resize(n);
    for (size_t i = 0; i < n; ++i) R.grad_u[i] = {gu[i], gv[i], gw[i]};
    if (rans) {
        double s = 0.0, lo = kInf, hi = 0.0, a = 0.0;
        for (size_t i = 0; i < n; ++i) {
            if (!(m.wall_area[i] > 0.0)) continue;
            const double yp = m.y[i] * R.u_tau[i] / nu;
            s += yp * m.wall_area[i];
            a += m.wall_area[i];
            lo = std::min(lo, yp);
            hi = std::max(hi, yp);
        }
        R.yplus_mean = a > 0.0 ? s / a : 0.0;
        R.yplus_min = std::isfinite(lo) ? lo : 0.0;
        R.yplus_max = hi;
    }
    return R;
}

}  // namespace chudware::sim::pipefv
