#pragma once

#include "gl_compat.h"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace render {

struct BufferSlice {
    const void* data = nullptr;
    size_t bytes = 0;
};

template <class T>
BufferSlice bufferSlice(const std::vector<T>& values) {
    return {values.data(), values.size() * sizeof(T)};
}

// Uploads the slices one after another into a new static buffer; 0 when they hold no bytes.
// Drivers charge tens of microseconds for each buffer they create or fill, so an assembly whose
// parts each owned their buffers froze the window for as long as it took to upload them.
inline unsigned int uploadTogether(GLenum target, const std::vector<BufferSlice>& slices) {
    size_t total = 0;
    for (const auto& s : slices) total += s.bytes;
    if (!total) return 0;
    // The element binding belongs to a vertex array, and a core context has none by default.
    unsigned int vao = 0, buffer = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &buffer);
    glBindBuffer(target, buffer);
    glBufferData(target, (GLsizeiptr)total, nullptr, GL_STATIC_DRAW);
    // Small slices are gathered here; a large one goes straight to the driver.
    constexpr size_t kGather = size_t(1) << 20;
    std::vector<unsigned char> gathered;
    gathered.reserve(std::min(total, kGather));
    size_t written = 0;
    const auto write = [&](const void* data, size_t bytes) {
        if (!bytes) return;
        glBufferSubData(target, (GLintptr)written, (GLsizeiptr)bytes, data);
        written += bytes;
    };
    for (const auto& s : slices) {
        if (gathered.size() + s.bytes > kGather) {
            write(gathered.data(), gathered.size());
            gathered.clear();
        }
        if (s.bytes > kGather) {
            write(s.data, s.bytes);
        } else if (s.bytes) {
            const auto* bytes = static_cast<const unsigned char*>(s.data);
            gathered.insert(gathered.end(), bytes, bytes + s.bytes);
        }
    }
    write(gathered.data(), gathered.size());
    glBindVertexArray(0);
    glBindBuffer(target, 0);
    glDeleteVertexArrays(1, &vao);
    return buffer;
}

}  // namespace render
