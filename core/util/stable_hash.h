#pragma once
// A string hash that is the same on every OS, compiler and standard library, for values
// that are persisted or shared (selector sids, exported tool GUIDs). std::hash is
// implementation-defined: libstdc++, MSVC and libc++ all give different values.
//
// The algorithm is libstdc++'s 64-bit std::hash<std::string> (_Hash_bytes, seed
// 0xc70f6907), with little-endian loads spelled out, so ids written by the Linux builds
// before this existed keep their values.

#include <cstdint>
#include <string_view>

namespace chudware::util {

inline std::uint64_t stable_string_hash(std::string_view s) {
    constexpr std::uint64_t mul = (std::uint64_t{0xc6a4a793u} << 32) + 0x5bd1e995u;
    auto shift_mix = [](std::uint64_t v) { return v ^ (v >> 47); };
    auto load = [](const char* p, std::size_t n) {  // n bytes, little-endian
        std::uint64_t r = 0;
        for (std::size_t i = n; i-- > 0;) r = (r << 8) + static_cast<unsigned char>(p[i]);
        return r;
    };
    const std::size_t len = s.size();
    const char* p = s.data();
    const char* const end = p + (len & ~std::size_t{7});
    std::uint64_t hash = std::uint64_t{0xc70f6907u} ^ (static_cast<std::uint64_t>(len) * mul);
    for (; p != end; p += 8) {
        hash ^= shift_mix(load(p, 8) * mul) * mul;
        hash *= mul;
    }
    if (len & 7) {
        hash ^= load(end, len & 7);
        hash *= mul;
    }
    hash = shift_mix(hash) * mul;
    return shift_mix(hash);
}

}  // namespace chudware::util
