#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace render {

// One body's share of a buffer that holds many bodies. The key names the content; all zero
// means it is not known, and the bytes are always sent.
struct BufferSlice {
    const void* data = nullptr;
    size_t bytes = 0;
    std::array<uint64_t, 2> key{};
    bool keyed() const { return (key[0] | key[1]) != 0; }
};

template <class T>
BufferSlice bufferSlice(const std::vector<T>& values) {
    return {values.data(), values.size() * sizeof(T)};
}

// `array` tells apart the arrays that share one content key.
template <class T>
BufferSlice bufferSlice(const std::vector<T>& values, std::array<uint64_t, 2> key, uint64_t array) {
    if (key[0] | key[1]) key[0] += (array + 1) * 0x9e3779b97f4a7c15ULL;
    return {values.data(), values.size() * sizeof(T), key};
}

struct BufferWrite { size_t slice = 0, at = 0; };

// The slices to send so that a buffer holding `held` holds `wanted`: every one that is not
// already in its place. A slice that only moved is sent again, because copying it on the card
// took a laptop driver ten times as long.
inline std::vector<BufferWrite> bufferWrites(const std::vector<BufferSlice>& held,
                                             const std::vector<BufferSlice>& wanted) {
    std::vector<BufferWrite> writes;
    size_t heldAt = 0, at = 0;
    for (size_t i = 0; i < wanted.size(); ++i) {
        const auto& s = wanted[i];
        const bool kept = i < held.size() && heldAt == at && s.keyed() && held[i].key == s.key &&
                          held[i].bytes == s.bytes;
        if (s.bytes && !kept) writes.push_back({i, at});
        if (i < held.size()) heldAt += held[i].bytes;
        at += s.bytes;
    }
    return writes;
}

// Whether both lists name the same bytes. Empty slices do not count.
inline bool sameSlices(const std::vector<BufferSlice>& a, const std::vector<BufferSlice>& b) {
    size_t i = 0, j = 0;
    while (true) {
        while (i < a.size() && !a[i].bytes) ++i;
        while (j < b.size() && !b[j].bytes) ++j;
        if (i == a.size() || j == b.size()) return i == a.size() && j == b.size();
        if (!a[i].keyed() || a[i].key != b[j].key || a[i].bytes != b[j].bytes) return false;
        ++i; ++j;
    }
}

// A static buffer holding the slices of many bodies one after another. Drivers charge tens of
// microseconds for each buffer they create or fill, so an assembly whose parts each owned their
// buffers froze the window for as long as it took to upload them. After an edit only the slices
// that changed or moved are sent. Needs the current GL context.
class BatchBuffer {
public:
    unsigned int id = 0;  // 0 when the slices hold no bytes
    void upload(unsigned int target, const std::vector<BufferSlice>& slices);
    // Whether it holds exactly these slices, which takes a content key for each of them.
    bool holds(const std::vector<BufferSlice>& slices) const { return sameSlices(held_, slices); }
    void release();

private:
    std::vector<BufferSlice> held_;
    size_t capacity_ = 0;
};

// The plain bodies of a model on the card. The 3D view fills it; picking and the highlights draw
// from it too (IdPass::setDoc), and the last of them to let go frees it.
struct ModelBuffers {
    enum Array : uint64_t { kPositions, kNormals, kIndices, kEdgeLines };  // tell their keys apart
    BatchBuffer positions, normals, indices, edgeLines;
    ModelBuffers() = default;
    ModelBuffers(const ModelBuffers&) = delete;
    ModelBuffers& operator=(const ModelBuffers&) = delete;
    ~ModelBuffers();
};

}  // namespace render
