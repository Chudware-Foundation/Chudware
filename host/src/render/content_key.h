#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace render {

// Bounded content keys avoid retaining CPU copies merely to recognize no-op mesh uploads.
struct MeshContentKey {
    std::array<uint64_t, 2> value{{0x243f6a8885a308d3ULL, 0x13198a2e03707344ULL}};
    void word(uint64_t n) {
        value[0] ^= n + 0x9e3779b97f4a7c15ULL + (value[0] << 6) + (value[0] >> 2);
        value[0] *= 0xbf58476d1ce4e5b9ULL;
        value[1] ^= n;
        value[1] = ((value[1] << 27) | (value[1] >> 37)) * 0x94d049bb133111ebULL;
    }
    void bytes(const void* data, size_t size) {
        word(size);
        const auto* p = static_cast<const unsigned char*>(data);
        while (size >= sizeof(uint64_t)) {
            uint64_t n;
            std::memcpy(&n, p, sizeof(n));
            word(n);
            p += sizeof(n); size -= sizeof(n);
        }
        if (size) {
            uint64_t n = 0;
            std::memcpy(&n, p, size);
            word(n);
        }
    }
    template<class T> void scalar(const T& n) { bytes(&n, sizeof(n)); }
    template<class T> void vector(const std::vector<T>& v) { bytes(v.data(), v.size() * sizeof(T)); }
    // Any x/y/z type: the core tests build the loader without the GUI's vec_math.h.
    template<class V> void vec(const V& v) { scalar(v.x); scalar(v.y); scalar(v.z); }
};

}  // namespace render
