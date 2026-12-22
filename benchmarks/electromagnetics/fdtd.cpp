// Three-dimensional Maxwell time stepper (Yee grid, CPML absorbing walls) for antennas.py.
// It shares no code or formula with the antenna calculators it checks.
//
// Input file: nx ny nz steps edges pml (int32); cell size m, time step s (double); per cell the
// E-update factors Cax Cay Caz Cbx Cby Cbz (float); per driven edge axis i j k (int32), then its
// source factor (float); the source waveform (float).
// Output: the summed E of the driven edges at every step (double).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#if defined(__SSE__)
#include <xmmintrin.h>
#endif

using Field = std::vector<float>;

template <class T>
static bool read(std::FILE* f, T* out, size_t n) {
    return std::fread(out, sizeof(T), n, f) == n;
}

int main(int argc, char** argv) {
    std::FILE* in = argc == 2 ? std::fopen(argv[1], "rb") : nullptr;
    int head[6];
    double dx, dt;
    if (!in || !read(in, head, 6) || !read(in, &dx, 1) || !read(in, &dt, 1)) return 1;
    const int nx = head[0], ny = head[1], nz = head[2], steps = head[3], edges = head[4], pml = head[5];
    const size_t SY = nz, SX = size_t(ny) * nz, cells = size_t(nx) * SX;
    Field C[6], E[3], H[3], psi[12];
    for (auto& a : C) {
        a.resize(cells);
        if (!read(in, a.data(), cells)) return 1;
    }
    std::vector<int> port(size_t(edges) * 4);
    Field factor(edges), source(steps);
    if (!read(in, port.data(), port.size()) || !read(in, factor.data(), factor.size()) ||
        !read(in, source.data(), source.size()))
        return 1;
    std::fclose(in);
    for (auto& a : E) a.assign(cells, 0);
    for (auto& a : H) a.assign(cells, 0);
    for (auto& a : psi) a.assign(cells, 0);

    const double e0 = 8.8541878128e-12, m0 = 1.25663706212e-6, eta = std::sqrt(m0 / e0);
    const float D = float(dt / (m0 * dx));
    // CPML recursion factors, for E (whole cells) and H (half cells).
    Field be[3], ae[3], bh[3], ah[3];
    auto profile = [&](int n, double shift, Field& b, Field& a) {
        b.assign(n, 0);
        a.assign(n, 0);
        const double peak = 0.8 * 4 / (eta * dx);
        for (int i = 0; i < n; ++i) {
            const double x = i + shift;
            const double depth = std::min(1.0, std::max(pml - x, x - (n - 1 - pml)) / pml);
            if (depth <= 0) continue;
            const double sigma = peak * depth * depth * depth, alpha = 0.05 * (1 - depth);
            b[i] = float(std::exp(-(sigma + alpha) * dt / e0));
            a[i] = float(sigma / (sigma + alpha) * (b[i] - 1));
        }
    };
    for (int q = 0; q < 3; ++q) {
        profile(head[q], 0.0, be[q], ae[q]);
        profile(head[q], 0.5, bh[q], ah[q]);
    }
    auto in_pml = [&](int i, int n) { return i <= pml || i >= n - 2 - pml; };

#if defined(__SSE__)
#pragma omp parallel
    _mm_setcsr(_mm_getcsr() | 0x8040);  // flush denormals, which are many times slower
#endif

    float *Ex = E[0].data(), *Ey = E[1].data(), *Ez = E[2].data();
    float *Hx = H[0].data(), *Hy = H[1].data(), *Hz = H[2].data();
    std::vector<double> out(steps);
    double peak = 0, recent = 0;
    for (int n = 0; n < steps; ++n) {
#pragma omp parallel for schedule(static)
        for (int i = 0; i < nx - 1; ++i)
            for (int j = 0; j < ny - 1; ++j) {
                const size_t o = i * SX + j * SY;
#pragma omp simd
                for (int k = 0; k < nz - 1; ++k) {
                    const size_t q = o + k;
                    Hx[q] += D * ((Ey[q + 1] - Ey[q]) - (Ez[q + SY] - Ez[q]));
                    Hy[q] += D * ((Ez[q + SX] - Ez[q]) - (Ex[q + 1] - Ex[q]));
                    Hz[q] += D * ((Ex[q + SY] - Ex[q]) - (Ey[q + SX] - Ey[q]));
                }
                auto absorb = [&](int from, int to) {
#pragma omp simd
                    for (int k = from; k < to; ++k) {
                        const size_t q = o + k;
                        auto step = [&](int m, float b, float a, float d) {
                            return psi[m][q] = b * psi[m][q] + a * d;
                        };
                        Hx[q] += D * (step(0, bh[2][k], ah[2][k], Ey[q + 1] - Ey[q]) -
                                      step(1, bh[1][j], ah[1][j], Ez[q + SY] - Ez[q]));
                        Hy[q] += D * (step(2, bh[0][i], ah[0][i], Ez[q + SX] - Ez[q]) -
                                      step(3, bh[2][k], ah[2][k], Ex[q + 1] - Ex[q]));
                        Hz[q] += D * (step(4, bh[1][j], ah[1][j], Ex[q + SY] - Ex[q]) -
                                      step(5, bh[0][i], ah[0][i], Ey[q + SX] - Ey[q]));
                    }
                };
                if (in_pml(i, nx) || in_pml(j, ny)) {
                    absorb(0, nz - 1);
                } else {
                    absorb(0, pml + 1);
                    absorb(nz - 2 - pml, nz - 1);
                }
            }
#pragma omp parallel for schedule(static)
        for (int i = 1; i < nx - 1; ++i)
            for (int j = 1; j < ny - 1; ++j) {
                const size_t o = i * SX + j * SY;
                const float *ax = &C[0][o], *ay = &C[1][o], *az = &C[2][o];
                const float *bx = &C[3][o], *by = &C[4][o], *bz = &C[5][o];
#pragma omp simd
                for (int k = 1; k < nz - 1; ++k) {
                    const size_t q = o + k;
                    Ex[q] = ax[k] * Ex[q] + bx[k] * ((Hz[q] - Hz[q - SY]) - (Hy[q] - Hy[q - 1]));
                    Ey[q] = ay[k] * Ey[q] + by[k] * ((Hx[q] - Hx[q - 1]) - (Hz[q] - Hz[q - SX]));
                    Ez[q] = az[k] * Ez[q] + bz[k] * ((Hy[q] - Hy[q - SX]) - (Hx[q] - Hx[q - SY]));
                }
                auto absorb = [&](int from, int to) {
#pragma omp simd
                    for (int k = from; k < to; ++k) {
                        const size_t q = o + k;
                        auto step = [&](int m, float b, float a, float d) {
                            return psi[m][q] = b * psi[m][q] + a * d;
                        };
                        Ex[q] += bx[k] * (step(6, be[1][j], ae[1][j], Hz[q] - Hz[q - SY]) -
                                          step(7, be[2][k], ae[2][k], Hy[q] - Hy[q - 1]));
                        Ey[q] += by[k] * (step(8, be[2][k], ae[2][k], Hx[q] - Hx[q - 1]) -
                                          step(9, be[0][i], ae[0][i], Hz[q] - Hz[q - SX]));
                        Ez[q] += bz[k] * (step(10, be[0][i], ae[0][i], Hy[q] - Hy[q - SX]) -
                                          step(11, be[1][j], ae[1][j], Hx[q] - Hx[q - SY]));
                    }
                };
                if (in_pml(i, nx) || in_pml(j, ny)) {
                    absorb(1, nz - 1);
                } else {
                    absorb(1, pml + 1);
                    absorb(nz - 2 - pml, nz - 1);
                }
            }
        double sum = 0;
        for (int m = 0; m < edges; ++m) {
            const int* p = &port[size_t(m) * 4];
            float& e = E[p[0]][p[1] * SX + p[2] * SY + p[3]];
            e -= factor[m] * source[n];
            sum += e;
        }
        out[n] = sum;
        peak = std::max(peak, std::fabs(sum));
        recent = std::max(recent, std::fabs(sum));
        if (n % 600 == 599) {  // stop once the ringing has died away
            if (recent < 3e-4 * peak && n > steps / 8) break;
            recent = 0;
        }
    }
    return std::fwrite(out.data(), sizeof(double), out.size(), stdout) == out.size() ? 0 : 1;
}
