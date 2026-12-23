// core/sim/lbm_kernel.h: the per-cell physics of the wind tunnel, shared word for word by
// the CPU loops (lbm_rows.inc, scalar and SIMD) and the CUDA backend (lbm_cuda.cu), so the
// two cannot drift apart.
//
// Method: D3Q27 cumulant lattice Boltzmann (Geier, Schonherr, Pasquali, Krafczyk 2015,
// doi:10.1016/j.camwa.2015.05.001). Every cumulant above second order relaxes straight to
// equilibrium, so a cell's state is just its density, velocity and second central moments:
// ten numbers. Populations are rebuilt from those ten when they stream.
//
// Everything is stored as a deviation from the fluid at rest (density 1, weights w): that
// keeps single precision accurate and removes the hydrostatic term from the wall force.
#pragma once

#include <cstddef>

#ifdef __CUDACC__
#define LBM_INLINE __host__ __device__ __forceinline__
#elif defined(_MSC_VER)
#define LBM_INLINE __forceinline
#else
#define LBM_INLINE inline __attribute__((always_inline))
#endif
// Static, so each file keeps its own copy: one built with AVX2 must never be linked elsewhere.
#define LBM_HD static LBM_INLINE

namespace chudware::sim::lbmk {

constexpr int NQ = 27;  // direction q = (cx+1)*9 + (cy+1)*3 + (cz+1); opposite = 26-q
constexpr int NM = 10;  // drho, ux, uy, uz, Sxx, Syy, Szz, Sxy, Sxz, Syz
constexpr int GHOST = 2;

LBM_HD constexpr int cx(int q) { return q / 9 - 1; }
LBM_HD constexpr int cy(int q) { return (q / 3) % 3 - 1; }
LBM_HD constexpr int cz(int q) { return q % 3 - 1; }
LBM_HD constexpr float w1(int c) { return c == 0 ? 2.0f / 3.0f : 1.0f / 6.0f; }
LBM_HD constexpr float weight(int q) { return w1(cx(q)) * w1(cy(q)) * w1(cz(q)); }

// One 1-D step of the central-moment -> population transform, in deviation form:
// k0, k2 are deviations from K and K/3; the results are deviations from K/6, 2K/3, K/6.
template <class T>
LBM_HD void to_line(T k0, T k1, T k2, float K, T u, T u2, T& m, T& z, T& p) {
    const T k = k0 + K;
    const T even = 0.5f * (k * u2 + k2) + u * k1;
    const T odd = 0.5f * (k * u + k1);
    m = even - odd;
    p = even + odd;
    z = k0 - 2.0f * even;
}

// Collide a cell (pre-collision state s) and return its 27 outgoing populations (minus w).
// omega0 = 1/(3 nu + 1/2). smag = (Cs*dx)^2 of the subgrid model; 0 switches it off.
template <class T, class Sqrt>
LBM_HD void outgoing(const T s[NM], float omega0, float smag, Sqrt root, T f[NQ]) {
    const T rho = s[0] + 1.0f;
    const T ir = 1.0f / rho;
    const T ux = s[1], uy = s[2], uz = s[3];
    const T ux2 = ux * ux, uy2 = uy * uy, uz2 = uz * uz;
    const T tr = s[4] + s[5] + s[6];
    T om = T(omega0);
    if (smag > 0.0f) {
        // |S| from the second moments: nu_t = smag*|S|, solved together with tau in closed form.
        const T t3 = tr * (1.0f / 3.0f);
        const T a = s[4] - t3, b = s[5] - t3, c = s[6] - t3;
        const T q = root(2.0f * (a * a + b * b + c * c) +
                         4.0f * (s[7] * s[7] + s[8] * s[8] + s[9] * s[9])) * ir;
        const float tau0 = 1.0f / omega0;
        om = 2.0f / (tau0 + root(q * (18.0f * smag) + tau0 * tau0));
    }
    // Velocity gradients from the moments, for the cubic (Galilean) correction.
    const T h = 0.5f * om * ir, g = 0.5f * ir * tr;
    const T dx = T(0.0f) - (h * (3.0f * s[4] - tr) + g) * ux2;
    const T dy = T(0.0f) - (h * (3.0f * s[5] - tr) + g) * uy2;
    const T dz = T(0.0f) - (h * (3.0f * s[6] - tr) + g) * uz2;
    const T keep = 1.0f - om;
    const T cor = 3.0f * rho * (1.0f - 0.5f * om);
    const T a = keep * (s[4] - s[5]) - cor * (dx - dy);
    const T b = keep * (s[4] - s[6]) - cor * (dx - dz);
    const T t = -1.5f * rho * (dx + dy + dz);  // bulk relaxes fully in one step
    const T third = T(1.0f / 3.0f);
    const T xx = third * (a + b + t) * ir;
    const T yy = third * (t + b - 2.0f * a) * ir;
    const T zz = third * (t + a - 2.0f * b) * ir;
    const T xy = keep * s[7] * ir, xz = keep * s[8] * ir, yz = keep * s[9] * ir;
    // Central moments of a joint Gaussian with that covariance (all higher cumulants zero).
    const T d = s[0];
    const T k200 = d * third + rho * xx, k020 = d * third + rho * yy, k002 = d * third + rho * zz;
    const T k110 = rho * xy, k101 = rho * xz, k011 = rho * yz;
    const T cxx = xx + 1.0f / 3.0f, cyy = yy + 1.0f / 3.0f, czz = zz + 1.0f / 3.0f;
    const T xy2 = 2.0f * xy * xy, xz2 = 2.0f * xz * xz, yz2 = 2.0f * yz * yz;
    const T n = d * (1.0f / 9.0f);
    const T k220 = n + rho * (third * (xx + yy) + xx * yy + xy2);
    const T k202 = n + rho * (third * (xx + zz) + xx * zz + xz2);
    const T k022 = n + rho * (third * (yy + zz) + yy * zz + yz2);
    const T k211 = rho * (cxx * yz + 2.0f * xy * xz);
    const T k121 = rho * (cyy * xz + 2.0f * xy * yz);
    const T k112 = rho * (czz * xy + 2.0f * xz * yz);
    const T k222 = d * (1.0f / 27.0f) +
                   rho * ((xx + yy + zz) * (1.0f / 9.0f) +
                          third * (xx * yy + xx * zz + yy * zz) + xx * yy * zz + cxx * yz2 +
                          cyy * xz2 + czz * xy2 + 8.0f * xy * xz * yz);
    const T O = T(0.0f);
    // x, then y, then z. g_[i][b][c]: x done, y/z still moments of order b, c.
    T gx[3][3][3];
    to_line(d, O, k200, 1.0f, ux, ux2, gx[0][0][0], gx[1][0][0], gx[2][0][0]);
    to_line(O, k110, O, 0.0f, ux, ux2, gx[0][1][0], gx[1][1][0], gx[2][1][0]);
    to_line(O, k101, O, 0.0f, ux, ux2, gx[0][0][1], gx[1][0][1], gx[2][0][1]);
    to_line(k011, O, k211, 0.0f, ux, ux2, gx[0][1][1], gx[1][1][1], gx[2][1][1]);
    to_line(k020, O, k220, 1.0f / 3.0f, ux, ux2, gx[0][2][0], gx[1][2][0], gx[2][2][0]);
    to_line(k002, O, k202, 1.0f / 3.0f, ux, ux2, gx[0][0][2], gx[1][0][2], gx[2][0][2]);
    to_line(O, k121, O, 0.0f, ux, ux2, gx[0][2][1], gx[1][2][1], gx[2][2][1]);
    to_line(O, k112, O, 0.0f, ux, ux2, gx[0][1][2], gx[1][1][2], gx[2][1][2]);
    to_line(k022, O, k222, 1.0f / 9.0f, ux, ux2, gx[0][2][2], gx[1][2][2], gx[2][2][2]);
    for (int i = 0; i < 3; ++i) {
        const float wi = i == 1 ? 2.0f / 3.0f : 1.0f / 6.0f;
        T gy[3][3];
        to_line(gx[i][0][0], gx[i][1][0], gx[i][2][0], wi, uy, uy2, gy[0][0], gy[1][0], gy[2][0]);
        to_line(gx[i][0][1], gx[i][1][1], gx[i][2][1], 0.0f, uy, uy2, gy[0][1], gy[1][1], gy[2][1]);
        to_line(gx[i][0][2], gx[i][1][2], gx[i][2][2], wi * (1.0f / 3.0f), uy, uy2, gy[0][2],
                gy[1][2], gy[2][2]);
        for (int j = 0; j < 3; ++j) {
            const float wij = wi * (j == 1 ? 2.0f / 3.0f : 1.0f / 6.0f);
            T* o = f + i * 9 + j * 3;
            to_line(gy[j][0], gy[j][1], gy[j][2], wij, uz, uz2, o[0], o[1], o[2]);
        }
    }
}

// The new state of a cell from its 27 incoming populations (minus w).
template <class T>
LBM_HD void incoming(const T f[NQ], T s[NM]) {
    // Sum over z first, then y, then x.
    T a0[9], a1[9], a2[9];
    for (int r = 0; r < 9; ++r) {
        const T m = f[r * 3], z = f[r * 3 + 1], p = f[r * 3 + 2];
        a2[r] = m + p;
        a1[r] = p - m;
        a0[r] = a2[r] + z;
    }
    T b00[3], b10[3], b20[3], b01[3], b11[3], b02[3];  // [x], orders (y, z)
    for (int i = 0; i < 3; ++i) {
        const int r = i * 3;
        const T s0 = a0[r] + a0[r + 2];
        b20[i] = s0;
        b10[i] = a0[r + 2] - a0[r];
        b00[i] = s0 + a0[r + 1];
        b01[i] = a1[r] + a1[r + 1] + a1[r + 2];
        b11[i] = a1[r + 2] - a1[r];
        b02[i] = a2[r] + a2[r + 1] + a2[r + 2];
    }
    const T pxx = b00[0] + b00[2];
    const T d = pxx + b00[1];
    const T rho = d + 1.0f, ir = 1.0f / rho;
    const T jx = b00[2] - b00[0];
    const T jy = b10[0] + b10[1] + b10[2];
    const T jz = b01[0] + b01[1] + b01[2];
    const T third = d * (1.0f / 3.0f);
    s[0] = d;
    s[1] = jx * ir;
    s[2] = jy * ir;
    s[3] = jz * ir;
    s[4] = pxx - third - jx * s[1];
    s[5] = b20[0] + b20[1] + b20[2] - third - jy * s[2];
    s[6] = b02[0] + b02[1] + b02[2] - third - jz * s[3];
    s[7] = b10[2] - b10[0] - jx * s[2];
    s[8] = b01[2] - b01[0] - jx * s[3];
    s[9] = b11[0] + b11[1] + b11[2] - jy * s[3];
}

// Population returning from a wall that cuts the link at fraction `cut` of its length
// (Bouzidi, Firdaouss, Lallemand 2001, linear). `out` left this cell towards the wall,
// `back` left it away from the wall, `behind` left the next cell away from the wall towards
// this one; without such a cell (`has_behind` false) the wall falls back to half way.
LBM_HD float wall_return(float cut, float out, float back, float behind, bool has_behind) {
    if (cut >= 0.5f) {
        const float r = 0.5f / cut;
        return r * out + (1.0f - r) * back;
    }
    return has_behind ? 2.0f * cut * out + (1.0f - 2.0f * cut) * behind : out;
}

// Second-order Lagrange weights at a quarter cell from the middle of three cells.
LBM_HD constexpr float interp_weight(int k, bool upper) {
    // offsets +-1/4: s(s-1)/2, 1-s^2, s(s+1)/2
    return k == 1 ? 15.0f / 16.0f : ((k == 2) == upper ? 5.0f / 32.0f : -3.0f / 32.0f);
}

// Second moments carry the strain per time step, so they change scale between levels.
// ratio = omega_from/omega_to * (2 going to the coarser level, 1/2 going to the finer one).
LBM_HD void rescale(float s[NM], float shear, float bulk) {
    const float t = (s[4] + s[5] + s[6]) * (1.0f / 3.0f);
    for (int k = 4; k < 7; ++k) s[k] = (s[k] - t) * shear + t * bulk;
    for (int k = 7; k < 10; ++k) s[k] *= shear;
}

// Ghost cell of the outer box (LbmEdge). The inlet lets sound out and holds the free stream;
// the outlet holds the pressure and passes the wake; the sides are mirrors (free slip).
template <class Edge>
LBM_HD void edge_cell(float* s, size_t n, const Edge& e, float u0) {
    float v[NM];
    for (int k = 0; k < NM; ++k) v[k] = s[k * n + e.source];
    if (e.kind & 4u) { v[2] = -v[2]; v[7] = -v[7]; v[9] = -v[9]; }
    if (e.kind & 8u) { v[3] = -v[3]; v[8] = -v[8]; v[9] = -v[9]; }
    if (e.kind & 1u) {
        const float cs = 0.57735027f;
        const float out = 0.5f * ((v[1] - u0) - cs * v[0]);
        for (int k = 2; k < NM; ++k) v[k] = 0.0f;
        v[1] = u0 + out;
        v[0] = -out / cs;
    }
    if (e.kind & 2u) v[0] = 0.0f;
    for (int k = 0; k < NM; ++k) s[k * n + e.ghost] = v[k];
}

// Fill the eight children of a coarse cell from its 27 neighbours (tensor quadratic).
LBM_HD void refine_cell(const float* c, size_t cn, int cNY, int cNZ, float* f, size_t fn, int fNY,
                        int fNZ, size_t coarse, size_t fine, float shear) {
    float v[8][NM];
    for (int k = 0; k < NM; ++k) {
        const float* p = c + k * cn + coarse;
        for (int o = 0; o < 8; ++o) v[o][k] = 0.0f;
        for (int a = 0; a < 3; ++a) {
            float row[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};  // [y half][z half]
            for (int b = 0; b < 3; ++b) {
                const float* r = p + ((a - 1) * static_cast<long long>(cNY) + (b - 1)) * cNZ;
                for (int h = 0; h < 2; ++h) {
                    const float z = interp_weight(0, h) * r[-1] + interp_weight(1, h) * r[0] +
                                    interp_weight(2, h) * r[1];
                    row[0][h] += interp_weight(b, false) * z;
                    row[1][h] += interp_weight(b, true) * z;
                }
            }
            for (int o = 0; o < 8; ++o) v[o][k] += interp_weight(a, o & 4) * row[(o >> 1) & 1][o & 1];
        }
    }
    for (int o = 0; o < 8; ++o) {
        rescale(v[o], shear, 0.5f);
        const size_t i = fine + (static_cast<size_t>((o >> 2) & 1) * fNY + ((o >> 1) & 1)) * fNZ + (o & 1);
        for (int k = 0; k < NM; ++k) f[k * fn + i] = v[o][k];
    }
}

// Bring the value at a coarse cell's centre back from the 4x4x4 fine cells around it (cubic).
LBM_HD void coarsen_cell(const float* f, size_t fn, int fNY, int fNZ, float* c, size_t cn,
                         size_t coarse, size_t fine, float shear) {
    float v[NM];
    for (int k = 0; k < NM; ++k) {
        const float* p = f + k * fn + fine;
        float sum = 0.0f;
        for (int a = -1; a < 3; ++a) {
            float plane = 0.0f;
            for (int b = -1; b < 3; ++b) {
                const float* r = p + (a * static_cast<long long>(fNY) + b) * fNZ;
                const float line = 0.5625f * (r[0] + r[1]) - 0.0625f * (r[-1] + r[2]);
                plane += (b == 0 || b == 1 ? 0.5625f : -0.0625f) * line;
            }
            sum += (a == 0 || a == 1 ? 0.5625f : -0.0625f) * plane;
        }
        v[k] = sum;
    }
    rescale(v, shear, 2.0f);
    for (int k = 0; k < NM; ++k) c[k * cn + coarse] = v[k];
}

// Incoming populations of a cell that touches the body, and what the body received.
// drho = the cell's density deviation before the step. at(dx,dy,dz,q) reads the outgoing
// population q of the cell at that offset. acc, when given, gains force, pressure force and
// torque about the reference point (pos = this cell from it).
template <class At>
LBM_HD void wall_populations(const float* cut, const float pos[3], float drho, const At& at,
                             float f[NQ], float* acc) {
    for (int q = 0; q < NQ; ++q) {
        const int o = NQ - 1 - q;  // towards the wall when this link is cut
        const int ox = cx(o), oy = cy(o), oz = cz(o);
        const float c = cut[o];
        if (c < 0.0f) {
            f[q] = at(ox, oy, oz, q);
            continue;
        }
        const float out = at(0, 0, 0, o);
        const bool behind = cut[q] < 0.0f;
        f[q] = wall_return(c, out, at(0, 0, 0, q), behind ? at(-ox, -oy, -oz, o) : 0.0f, behind);
        if (!acc) continue;
        const float g = out + f[q];
        const float p = 2.0f * weight(o) * drho;
        const float F[3] = {g * ox, g * oy, g * oz};
        const float r[3] = {pos[0] + c * ox, pos[1] + c * oy, pos[2] + c * oz};
        acc[0] += F[0]; acc[1] += F[1]; acc[2] += F[2];
        acc[3] += p * ox; acc[4] += p * oy; acc[5] += p * oz;
        acc[6] += r[1] * F[2] - r[2] * F[1];
        acc[7] += r[2] * F[0] - r[0] * F[2];
        acc[8] += r[0] * F[1] - r[1] * F[0];
    }
}

}  // namespace chudware::sim::lbmk
