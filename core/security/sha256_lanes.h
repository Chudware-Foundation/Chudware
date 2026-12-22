#pragma once
// SHA-256 over eight independent messages at once with AVX2, for x86-64 CPUs that lack the SHA
// extensions (Intel before Ice Lake). Verifying an installed payload hashes about a thousand
// separate files, and there eight lanes move ~3.5x the bytes of one CNG or scalar stream per
// core. CPUs with SHA extensions are faster one file at a time, so usable() is false for them.
// Included by integrity.cpp only; its tests compare every digest with the one-stream hashers.
#include <cstddef>
#include <cstdint>

#if defined(_M_X64) || (defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)))
#define CHUDWARE_SHA256_LANES 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#define CHUDWARE_AVX2
#else
#include <cpuid.h>
#define CHUDWARE_AVX2 __attribute__((target("avx2")))
#endif

namespace chudware::security::sha256_lanes {

constexpr std::size_t kLanes = 8;

inline bool usable() {
    static const bool ok = [] {
        unsigned leaf1[4] = {}, leaf7[4] = {};
#if defined(_MSC_VER)
        int regs[4];
        __cpuid(regs, 0);
        if (regs[0] < 7) return false;
        __cpuid(reinterpret_cast<int*>(leaf1), 1);
        __cpuidex(reinterpret_cast<int*>(leaf7), 7, 0);
#else
        if (__get_cpuid_max(0, nullptr) < 7) return false;
        __cpuid(1, leaf1[0], leaf1[1], leaf1[2], leaf1[3]);
        __cpuid_count(7, 0, leaf7[0], leaf7[1], leaf7[2], leaf7[3]);
#endif
        const bool osSavesState = (leaf1[2] >> 27) & 1, avx = (leaf1[2] >> 28) & 1;
        const bool avx2 = (leaf7[1] >> 5) & 1, shaExtensions = (leaf7[1] >> 29) & 1;
        if (!osSavesState || !avx || !avx2 || shaExtensions) return false;
#if defined(_MSC_VER)
        const unsigned long long enabled = _xgetbv(0);
#else
        unsigned low = 0, high = 0;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        const unsigned long long enabled = low;
#endif
        return (enabled & 6) == 6;  // the OS saves both XMM and YMM registers
    }();
    return ok;
}

inline const std::uint32_t* roundConstants() {
    static const std::uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    return K;
}

// Rows of eight 32-bit words become columns.
CHUDWARE_AVX2 inline void transpose(__m256i* r) {
    __m256i a[8], b[8];
    for (int i = 0; i < 4; ++i) {
        a[2 * i] = _mm256_unpacklo_epi32(r[2 * i], r[2 * i + 1]);
        a[2 * i + 1] = _mm256_unpackhi_epi32(r[2 * i], r[2 * i + 1]);
    }
    for (int i = 0; i < 2; ++i) {
        b[4 * i] = _mm256_unpacklo_epi64(a[4 * i], a[4 * i + 2]);
        b[4 * i + 1] = _mm256_unpackhi_epi64(a[4 * i], a[4 * i + 2]);
        b[4 * i + 2] = _mm256_unpacklo_epi64(a[4 * i + 1], a[4 * i + 3]);
        b[4 * i + 3] = _mm256_unpackhi_epi64(a[4 * i + 1], a[4 * i + 3]);
    }
    for (int i = 0; i < 4; ++i) {
        r[i] = _mm256_permute2x128_si256(b[i], b[i + 4], 0x20);
        r[i + 4] = _mm256_permute2x128_si256(b[i], b[i + 4], 0x31);
    }
}

#define CHUDWARE_ROR(v, n) _mm256_or_si256(_mm256_srli_epi32(v, n), _mm256_slli_epi32(v, 32 - (n)))
#define CHUDWARE_XOR3(a, b, c) _mm256_xor_si256(_mm256_xor_si256(a, b), c)
// Working variables are renamed from round to round instead of moved.
#define CHUDWARE_ROUND(a, b, c, d, e, f, g, h, i)                                                   \
    {                                                                                              \
        const __m256i t = _mm256_add_epi32(                                                        \
            _mm256_add_epi32(                                                                      \
                _mm256_add_epi32(h, CHUDWARE_XOR3(CHUDWARE_ROR(e, 6), CHUDWARE_ROR(e, 11),         \
                                                  CHUDWARE_ROR(e, 25))),                           \
                _mm256_xor_si256(g, _mm256_and_si256(e, _mm256_xor_si256(f, g)))),                 \
            _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(K[r + i])), w[i]));                \
        d = _mm256_add_epi32(d, t);                                                                \
        h = _mm256_add_epi32(                                                                      \
            t, _mm256_add_epi32(                                                                   \
                   CHUDWARE_XOR3(CHUDWARE_ROR(a, 2), CHUDWARE_ROR(a, 13), CHUDWARE_ROR(a, 22)),    \
                   _mm256_or_si256(_mm256_and_si256(a, b),                                         \
                                   _mm256_and_si256(c, _mm256_or_si256(a, b)))));                  \
    }

// Compress `blocks` 64-byte blocks of every lane. state[word][lane] holds the hash words.
CHUDWARE_AVX2 inline void compress(std::uint32_t state[8][kLanes], const unsigned char* const* data,
                                   std::size_t blocks) {
    const std::uint32_t* const K = roundConstants();
    const __m256i bigEndian = _mm256_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3,
                                              12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
    __m256i s[8];
    for (int i = 0; i < 8; ++i) s[i] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(state[i]));
    for (std::size_t offset = 0; offset < blocks * 64; offset += 64) {
        __m256i w[16];
        for (std::size_t half = 0; half < 2; ++half) {
            for (std::size_t lane = 0; lane < kLanes; ++lane)
                w[half * 8 + lane] = _mm256_shuffle_epi8(
                    _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data[lane] + offset + half * 32)),
                    bigEndian);
            transpose(w + half * 8);
        }
        __m256i a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
        for (int r = 0; r < 64; r += 16) {
            if (r) {
                for (int i = 0; i < 16; ++i) {
                    const __m256i x = w[(i + 1) & 15], y = w[(i + 14) & 15];
                    w[i] = _mm256_add_epi32(
                        _mm256_add_epi32(w[i], w[(i + 9) & 15]),
                        _mm256_add_epi32(CHUDWARE_XOR3(CHUDWARE_ROR(x, 7), CHUDWARE_ROR(x, 18),
                                                       _mm256_srli_epi32(x, 3)),
                                         CHUDWARE_XOR3(CHUDWARE_ROR(y, 17), CHUDWARE_ROR(y, 19),
                                                       _mm256_srli_epi32(y, 10))));
                }
            }
            CHUDWARE_ROUND(a, b, c, d, e, f, g, h, 0)
            CHUDWARE_ROUND(h, a, b, c, d, e, f, g, 1)
            CHUDWARE_ROUND(g, h, a, b, c, d, e, f, 2)
            CHUDWARE_ROUND(f, g, h, a, b, c, d, e, 3)
            CHUDWARE_ROUND(e, f, g, h, a, b, c, d, 4)
            CHUDWARE_ROUND(d, e, f, g, h, a, b, c, 5)
            CHUDWARE_ROUND(c, d, e, f, g, h, a, b, 6)
            CHUDWARE_ROUND(b, c, d, e, f, g, h, a, 7)
            CHUDWARE_ROUND(a, b, c, d, e, f, g, h, 8)
            CHUDWARE_ROUND(h, a, b, c, d, e, f, g, 9)
            CHUDWARE_ROUND(g, h, a, b, c, d, e, f, 10)
            CHUDWARE_ROUND(f, g, h, a, b, c, d, e, 11)
            CHUDWARE_ROUND(e, f, g, h, a, b, c, d, 12)
            CHUDWARE_ROUND(d, e, f, g, h, a, b, c, 13)
            CHUDWARE_ROUND(c, d, e, f, g, h, a, b, 14)
            CHUDWARE_ROUND(b, c, d, e, f, g, h, a, 15)
        }
        s[0] = _mm256_add_epi32(s[0], a);
        s[1] = _mm256_add_epi32(s[1], b);
        s[2] = _mm256_add_epi32(s[2], c);
        s[3] = _mm256_add_epi32(s[3], d);
        s[4] = _mm256_add_epi32(s[4], e);
        s[5] = _mm256_add_epi32(s[5], f);
        s[6] = _mm256_add_epi32(s[6], g);
        s[7] = _mm256_add_epi32(s[7], h);
    }
    for (int i = 0; i < 8; ++i) _mm256_storeu_si256(reinterpret_cast<__m256i*>(state[i]), s[i]);
}
#undef CHUDWARE_ROUND
#undef CHUDWARE_XOR3
#undef CHUDWARE_ROR

}  // namespace chudware::security::sha256_lanes
#endif
