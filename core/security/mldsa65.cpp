#include "security/mldsa65.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

// ML-DSA-65 verification after FIPS 204 (August 2024): Algorithm 3 (ML-DSA.Verify)
// and Algorithm 8 (ML-DSA.Verify_internal), with the encodings of section 7.
// Comments name the FIPS 204 algorithm each helper implements. The signer is
// the release pipeline (pyca/cryptography on OpenSSL); the updater tests verify
// signatures it produced, so this file is checked against an independent
// implementation rather than only against itself.

namespace chudware::security::mldsa65 {
namespace {

// --- SHAKE128 / SHAKE256 (FIPS 202) -----------------------------------------

constexpr std::uint64_t kRoundConstants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL,
    0x8000000080008000ULL, 0x000000000000808bULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008aULL,
    0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL,
    0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800aULL, 0x800000008000000aULL, 0x8000000080008081ULL,
    0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL};
constexpr unsigned kRho[24] = {1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
                               27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44};
constexpr unsigned kPi[24] = {10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
                              15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1};

std::uint64_t rotl(std::uint64_t value, unsigned count) {
    return (value << count) | (value >> (64 - count));
}

void keccakF1600(std::array<std::uint64_t, 25>& s) {
    for (const std::uint64_t roundConstant : kRoundConstants) {
        std::uint64_t c[5];
        for (int x = 0; x < 5; ++x) c[x] = s[x] ^ s[x + 5] ^ s[x + 10] ^ s[x + 15] ^ s[x + 20];
        for (int x = 0; x < 5; ++x) {
            const std::uint64_t d = c[(x + 4) % 5] ^ rotl(c[(x + 1) % 5], 1);
            for (int y = 0; y < 25; y += 5) s[y + x] ^= d;
        }
        std::uint64_t carried = s[1];
        for (int i = 0; i < 24; ++i) {
            const std::uint64_t next = s[kPi[i]];
            s[kPi[i]] = rotl(carried, kRho[i]);
            carried = next;
        }
        for (int y = 0; y < 25; y += 5) {
            std::uint64_t row[5];
            for (int x = 0; x < 5; ++x) row[x] = s[y + x];
            for (int x = 0; x < 5; ++x) s[y + x] = row[x] ^ (~row[(x + 1) % 5] & row[(x + 2) % 5]);
        }
        s[0] ^= roundConstant;
    }
}

class Shake {
public:
    explicit Shake(std::size_t rate) : rate_(rate) {}

    void absorb(const unsigned char* bytes, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            xorByte(position_++, bytes[i]);
            if (position_ == rate_) {
                keccakF1600(state_);
                position_ = 0;
            }
        }
    }

    void squeeze(unsigned char* out, std::size_t count) {
        if (!squeezing_) {
            xorByte(position_, 0x1f);
            xorByte(rate_ - 1, 0x80);
            keccakF1600(state_);
            position_ = 0;
            squeezing_ = true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (position_ == rate_) {
                keccakF1600(state_);
                position_ = 0;
            }
            out[i] = static_cast<unsigned char>(state_[position_ / 8] >> (8 * (position_ % 8)));
            ++position_;
        }
    }

    unsigned char squeezeByte() {
        unsigned char value = 0;
        squeeze(&value, 1);
        return value;
    }

private:
    void xorByte(std::size_t index, unsigned char value) {
        state_[index / 8] ^= static_cast<std::uint64_t>(value) << (8 * (index % 8));
    }

    std::array<std::uint64_t, 25> state_{};
    std::size_t rate_;
    std::size_t position_ = 0;
    bool squeezing_ = false;
};

Shake shake128() { return Shake(168); }
Shake shake256() { return Shake(136); }

// --- ML-DSA-65 parameters (FIPS 204 table 1) ---------------------------------

constexpr std::int32_t kQ = 8380417;
constexpr int kD = 13;
constexpr int kTau = 49;
constexpr std::size_t kCTildeBytes = 48;  // lambda / 4
constexpr std::int32_t kGamma1 = 1 << 19;
constexpr std::int32_t kGamma2 = (kQ - 1) / 32;
constexpr int kK = 6;
constexpr int kL = 5;
constexpr std::int32_t kBeta = 196;  // tau * eta
constexpr int kOmega = 55;
constexpr std::size_t kT1PolyBytes = 320;  // 256 coefficients x 10 bits
constexpr std::size_t kZPolyBytes = 640;   // 256 coefficients x 20 bits
constexpr std::size_t kW1PolyBytes = 128;  // 256 coefficients x 4 bits
static_assert(32 + kK * kT1PolyBytes == kPublicKeyBytes, "ML-DSA-65 public key size");
static_assert(kCTildeBytes + kL * kZPolyBytes + kOmega + kK == kSignatureBytes,
              "ML-DSA-65 signature size");

using Poly = std::array<std::int32_t, 256>;

std::int32_t modQ(std::int64_t value) {
    value %= kQ;
    return static_cast<std::int32_t>(value < 0 ? value + kQ : value);
}

std::int32_t powMod(std::int64_t base, unsigned exponent) {
    std::int64_t result = 1;
    base %= kQ;
    while (exponent) {
        if (exponent & 1) result = result * base % kQ;
        base = base * base % kQ;
        exponent >>= 1;
    }
    return static_cast<std::int32_t>(result);
}

// zetas[k] = 1753^BitRev8(k) mod q (FIPS 204 appendix B).
const std::array<std::int32_t, 256>& zetas() {
    static const std::array<std::int32_t, 256> table = [] {
        std::array<std::int32_t, 256> out{};
        for (unsigned k = 0; k < 256; ++k) {
            unsigned reversed = 0;
            for (int bit = 0; bit < 8; ++bit) reversed |= ((k >> bit) & 1u) << (7 - bit);
            out[k] = powMod(1753, reversed);
        }
        return out;
    }();
    return table;
}

// Algorithm 41, NTT.
void ntt(Poly& w) {
    const auto& zeta = zetas();
    int m = 0;
    for (int len = 128; len >= 1; len /= 2) {
        for (int start = 0; start < 256; start += 2 * len) {
            const std::int64_t z = zeta[static_cast<std::size_t>(++m)];
            for (int j = start; j < start + len; ++j) {
                const std::int32_t t = modQ(z * w[j + len]);
                w[j + len] = modQ(static_cast<std::int64_t>(w[j]) - t);
                w[j] = modQ(static_cast<std::int64_t>(w[j]) + t);
            }
        }
    }
}

// Algorithm 42, NTT^-1.
void inverseNtt(Poly& w) {
    const auto& zeta = zetas();
    int m = 256;
    for (int len = 1; len < 256; len *= 2) {
        for (int start = 0; start < 256; start += 2 * len) {
            const std::int64_t z = kQ - zeta[static_cast<std::size_t>(--m)];
            for (int j = start; j < start + len; ++j) {
                const std::int32_t t = w[j];
                w[j] = modQ(static_cast<std::int64_t>(t) + w[j + len]);
                w[j + len] = modQ(z * modQ(static_cast<std::int64_t>(t) - w[j + len]));
            }
        }
    }
    constexpr std::int64_t f = 8347681;  // 256^-1 mod q
    for (auto& c : w) c = modQ(f * c);
}

// Algorithm 30, RejNTTPoly, seeded with rho || s || r as ExpandA (Algorithm 32) does.
Poly expandAEntry(const unsigned char* rho, int row, int column) {
    Shake g = shake128();
    unsigned char seed[34];
    std::memcpy(seed, rho, 32);
    seed[32] = static_cast<unsigned char>(column);
    seed[33] = static_cast<unsigned char>(row);
    g.absorb(seed, sizeof seed);
    Poly a{};
    std::size_t j = 0;
    while (j < a.size()) {
        unsigned char b[3];
        g.squeeze(b, 3);
        const std::int32_t candidate = static_cast<std::int32_t>(b[0]) |
            (static_cast<std::int32_t>(b[1]) << 8) |
            (static_cast<std::int32_t>(b[2] & 0x7f) << 16);
        if (candidate < kQ) a[j++] = candidate;
    }
    return a;
}

// Algorithm 29, SampleInBall.
Poly sampleInBall(const unsigned char* cTilde) {
    Shake h = shake256();
    h.absorb(cTilde, kCTildeBytes);
    unsigned char signBytes[8];
    h.squeeze(signBytes, sizeof signBytes);
    std::uint64_t signs = 0;
    for (int i = 0; i < 8; ++i) signs |= static_cast<std::uint64_t>(signBytes[i]) << (8 * i);
    Poly c{};
    for (int i = 256 - kTau; i < 256; ++i) {
        int j = h.squeezeByte();
        while (j > i) j = h.squeezeByte();
        c[i] = c[j];
        c[j] = (signs >> (i + kTau - 256)) & 1 ? kQ - 1 : 1;
    }
    return c;
}

// Little-endian bit unpacking shared by SimpleBitUnpack and BitUnpack (Algorithms 18, 19).
void unpackBits(const unsigned char* bytes, int bits, Poly& out) {
    std::uint64_t buffer = 0;
    int held = 0;
    std::size_t index = 0;
    for (auto& value : out) {
        while (held < bits) {
            buffer |= static_cast<std::uint64_t>(bytes[index++]) << held;
            held += 8;
        }
        value = static_cast<std::int32_t>(buffer & ((1u << bits) - 1));
        buffer >>= bits;
        held -= bits;
    }
}

// Algorithm 21, HintBitUnpack.
bool unpackHints(const unsigned char* y, std::array<std::array<bool, 256>, kK>& h) {
    for (auto& row : h) row.fill(false);
    int index = 0;
    for (int i = 0; i < kK; ++i) {
        const int end = y[kOmega + i];
        if (end < index || end > kOmega) return false;
        const int first = index;
        while (index < end) {
            if (index > first && y[index - 1] >= y[index]) return false;
            h[static_cast<std::size_t>(i)][y[index]] = true;
            ++index;
        }
    }
    for (int i = index; i < kOmega; ++i) {
        if (y[i] != 0) return false;
    }
    return true;
}

// Algorithms 36 (Decompose) and 40 (UseHint) for gamma2 = (q - 1) / 32.
std::int32_t useHint(bool hint, std::int32_t r) {
    constexpr std::int32_t alpha = 2 * kGamma2;
    std::int32_t r0 = r % alpha;
    if (r0 > kGamma2) r0 -= alpha;
    std::int32_t r1;
    if (r - r0 == kQ - 1) {
        r1 = 0;
        r0 -= 1;
    } else {
        r1 = (r - r0) / alpha;
    }
    if (!hint) return r1;
    return r0 > 0 ? (r1 + 1) % 16 : (r1 + 15) % 16;
}

}  // namespace

bool verify(const unsigned char* publicKey, std::size_t publicKeyLength,
            const unsigned char* message, std::size_t messageLength,
            const unsigned char* signature, std::size_t signatureLength) {
    if (!publicKey || !signature || (!message && messageLength) ||
        publicKeyLength != kPublicKeyBytes || signatureLength != kSignatureBytes)
        return false;

    // sigDecode (Algorithm 27) and the norm bound on z.
    const unsigned char* cTilde = signature;
    std::array<Poly, kL> z{};
    for (int i = 0; i < kL; ++i) {
        unpackBits(signature + kCTildeBytes + static_cast<std::size_t>(i) * kZPolyBytes, 20,
                   z[static_cast<std::size_t>(i)]);
        for (auto& c : z[static_cast<std::size_t>(i)]) {
            c = kGamma1 - c;
            if (c >= kGamma1 - kBeta || c <= -(kGamma1 - kBeta)) return false;
        }
    }
    std::array<std::array<bool, 256>, kK> hints{};
    if (!unpackHints(signature + kCTildeBytes + kL * kZPolyBytes, hints)) return false;

    // pkDecode (Algorithm 23).
    const unsigned char* rho = publicKey;
    std::array<Poly, kK> t1{};
    for (int i = 0; i < kK; ++i)
        unpackBits(publicKey + 32 + static_cast<std::size_t>(i) * kT1PolyBytes, 10,
                   t1[static_cast<std::size_t>(i)]);

    // tr = H(pk, 64); mu = H(tr || M', 64), M' = 0 || |ctx| || ctx || M with ctx empty.
    unsigned char tr[64], mu[64];
    {
        Shake h = shake256();
        h.absorb(publicKey, publicKeyLength);
        h.squeeze(tr, sizeof tr);
    }
    {
        Shake h = shake256();
        const unsigned char prefix[2] = {0, 0};
        h.absorb(tr, sizeof tr);
        h.absorb(prefix, sizeof prefix);
        h.absorb(message, messageLength);
        h.squeeze(mu, sizeof mu);
    }

    Poly c = sampleInBall(cTilde);
    ntt(c);
    for (auto& zi : z) {
        for (auto& coefficient : zi) coefficient = modQ(coefficient);
        ntt(zi);
    }

    // w'_Approx = NTT^-1(A_hat o NTT(z) - NTT(c) o NTT(t1 * 2^d)); w1' = UseHint(h, w'_Approx).
    std::vector<unsigned char> w1Encoded(kK * kW1PolyBytes);
    for (int row = 0; row < kK; ++row) {
        Poly t = t1[static_cast<std::size_t>(row)];
        for (auto& coefficient : t) coefficient = modQ(static_cast<std::int64_t>(coefficient) << kD);
        ntt(t);
        Poly w{};
        for (int column = 0; column < kL; ++column) {
            const Poly a = expandAEntry(rho, row, column);
            const Poly& zc = z[static_cast<std::size_t>(column)];
            for (std::size_t n = 0; n < w.size(); ++n)
                w[n] = modQ(w[n] + static_cast<std::int64_t>(a[n]) * zc[n]);
        }
        for (std::size_t n = 0; n < w.size(); ++n)
            w[n] = modQ(w[n] - static_cast<std::int64_t>(c[n]) * t[n]);
        inverseNtt(w);
        // w1Encode (Algorithm 28): SimpleBitPack with 4-bit coefficients.
        unsigned char* out = w1Encoded.data() + static_cast<std::size_t>(row) * kW1PolyBytes;
        const auto& hint = hints[static_cast<std::size_t>(row)];
        for (std::size_t n = 0; n < w.size(); n += 2) {
            const std::int32_t lo = useHint(hint[n], w[n]);
            const std::int32_t hi = useHint(hint[n + 1], w[n + 1]);
            out[n / 2] = static_cast<unsigned char>(lo | (hi << 4));
        }
    }

    unsigned char expected[kCTildeBytes];
    Shake h = shake256();
    h.absorb(mu, sizeof mu);
    h.absorb(w1Encoded.data(), w1Encoded.size());
    h.squeeze(expected, sizeof expected);
    return std::memcmp(expected, cTilde, kCTildeBytes) == 0;
}

}  // namespace chudware::security::mldsa65
