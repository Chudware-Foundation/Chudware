// core/sim/lbm_rows.inc: the two inner loops of the CPU wind tunnel, eight cells at a time.
// Compiled twice, as baseline x86-64 / generic code (lbm_rows.cpp) and with AVX2
// (lbm_rows_avx2.cpp). Both run the same operations in the same order without fused
// multiply-add, so they give the same bits; only the speed differs.
// No std:: maths here: its inline functions would be shared with files built for older CPUs.
#include "sim/lbm_kernel.h"
#include "sim/lbm_rows.h"

#include <cstring>
#ifdef _MSC_VER
#include <immintrin.h>
#endif

namespace chudware::sim::LBM_ROWS_NS {
namespace {

#ifdef _MSC_VER
struct F8 {
    __m128 a, b;
    F8() = default;
    F8(float v) : a(_mm_set1_ps(v)), b(a) {}
    F8(__m128 x, __m128 y) : a(x), b(y) {}
};
LBM_HD F8 load(const float* p) { return {_mm_loadu_ps(p), _mm_loadu_ps(p + 4)}; }
LBM_HD void store(float* p, F8 v) { _mm_storeu_ps(p, v.a); _mm_storeu_ps(p + 4, v.b); }
LBM_HD F8 operator+(F8 x, F8 y) { return {_mm_add_ps(x.a, y.a), _mm_add_ps(x.b, y.b)}; }
LBM_HD F8 operator-(F8 x, F8 y) { return {_mm_sub_ps(x.a, y.a), _mm_sub_ps(x.b, y.b)}; }
LBM_HD F8 operator*(F8 x, F8 y) { return {_mm_mul_ps(x.a, y.a), _mm_mul_ps(x.b, y.b)}; }
LBM_HD F8 operator/(F8 x, F8 y) { return {_mm_div_ps(x.a, y.a), _mm_div_ps(x.b, y.b)}; }
LBM_HD float root1(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }
LBM_HD F8 root8(F8 x) { return {_mm_sqrt_ps(x.a), _mm_sqrt_ps(x.b)}; }
#else
typedef float V8 __attribute__((vector_size(32)));
struct F8 {
    V8 v;
    F8() = default;
    LBM_INLINE F8(float x) : v{x, x, x, x, x, x, x, x} {}
    LBM_INLINE explicit F8(const V8& x) : v(x) {}
};
LBM_HD F8 load(const float* p) { F8 r; std::memcpy(&r.v, p, sizeof r.v); return r; }
LBM_HD void store(float* p, const F8& x) { std::memcpy(p, &x.v, sizeof x.v); }
LBM_HD F8 operator+(const F8& x, const F8& y) { return F8(x.v + y.v); }
LBM_HD F8 operator-(const F8& x, const F8& y) { return F8(x.v - y.v); }
LBM_HD F8 operator*(const F8& x, const F8& y) { return F8(x.v * y.v); }
LBM_HD F8 operator/(const F8& x, const F8& y) { return F8(x.v / y.v); }
LBM_HD float root1(float x) { return __builtin_sqrtf(x); }
LBM_HD F8 root8(const F8& x) {
    F8 r;
    for (int i = 0; i < 8; ++i) r.v[i] = root1(x.v[i]);
    return r;
}
#endif

struct Root {
    LBM_INLINE float operator()(float x) const { return root1(x); }
    LBM_INLINE F8 operator()(const F8& x) const { return root8(x); }
};

}  // namespace

void scatter_row(const float* const s[], float* const f[], int n, float omega, float smag) {
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        F8 m[lbmk::NM], p[lbmk::NQ];
        for (int k = 0; k < lbmk::NM; ++k) m[k] = load(s[k] + i);
        lbmk::outgoing(m, omega, smag, Root{}, p);
        for (int q = 0; q < lbmk::NQ; ++q) store(f[q] + i, p[q]);
    }
    for (; i < n; ++i) {
        float m[lbmk::NM], p[lbmk::NQ];
        for (int k = 0; k < lbmk::NM; ++k) m[k] = s[k][i];
        lbmk::outgoing(m, omega, smag, Root{}, p);
        for (int q = 0; q < lbmk::NQ; ++q) f[q][i] = p[q];
    }
}

void gather_row(const float* const f[], float* const s[], int n) {
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        F8 m[lbmk::NM], p[lbmk::NQ];
        for (int q = 0; q < lbmk::NQ; ++q) p[q] = load(f[q] + i);
        lbmk::incoming(p, m);
        for (int k = 0; k < lbmk::NM; ++k) store(s[k] + i, m[k]);
    }
    for (; i < n; ++i) {
        float m[lbmk::NM], p[lbmk::NQ];
        for (int q = 0; q < lbmk::NQ; ++q) p[q] = f[q][i];
        lbmk::incoming(p, m);
        for (int k = 0; k < lbmk::NM; ++k) s[k][i] = m[k];
    }
}

}  // namespace chudware::sim::LBM_ROWS_NS
