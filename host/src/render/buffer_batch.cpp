#include "buffer_batch.h"

#include "gl_compat.h"

namespace render {

void BatchBuffer::upload(unsigned int target, const std::vector<BufferSlice>& slices) {
    size_t total = 0;
    for (const auto& s : slices) total += s.bytes;
    if (!total) {
        release();
        return;
    }
    if (total > capacity_) release();  // before the new one, so the card never holds both
    // The element binding belongs to a vertex array, and a core context has none by default.
    unsigned int vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    if (id) {
        glBindBuffer(target, id);
    } else {
        glGenBuffers(1, &id);
        glBindBuffer(target, id);
        glBufferData(target, (GLsizeiptr)total, nullptr, GL_STATIC_DRAW);
        capacity_ = total;
    }
    // Small neighbours are gathered here; a large slice goes straight to the driver.
    constexpr size_t kGather = size_t(1) << 20;
    std::vector<unsigned char> gathered;
    size_t gatheredAt = 0;
    const auto flush = [&] {
        if (!gathered.empty())
            glBufferSubData(target, (GLintptr)gatheredAt, (GLsizeiptr)gathered.size(),
                            gathered.data());
        gathered.clear();
    };
    for (const auto& w : bufferWrites(held_, slices)) {
        const auto& s = slices[w.slice];
        if (gatheredAt + gathered.size() != w.at || gathered.size() + s.bytes > kGather)
            flush();
        if (s.bytes > kGather) {
            glBufferSubData(target, (GLintptr)w.at, (GLsizeiptr)s.bytes, s.data);
            continue;
        }
        if (gathered.empty()) gatheredAt = w.at;
        const auto* bytes = static_cast<const unsigned char*>(s.data);
        gathered.insert(gathered.end(), bytes, bytes + s.bytes);
    }
    flush();
    glBindVertexArray(0);
    glBindBuffer(target, 0);
    glDeleteVertexArrays(1, &vao);
    held_ = slices;
    for (auto& s : held_) s.data = nullptr;  // the caller's arrays do not outlive the upload
}

void BatchBuffer::release() {
    if (id) glDeleteBuffers(1, &id);
    id = 0;
    capacity_ = 0;
    held_.clear();
}

ModelBuffers::~ModelBuffers() {
    for (auto* b : {&positions, &normals, &indices, &edgeLines}) b->release();
}

}  // namespace render
