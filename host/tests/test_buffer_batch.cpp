// The slices an edit sends to a buffer shared by many bodies: after any edit the buffer must
// hold exactly what a full upload would, and what did not change must not be sent.
#include "render/buffer_batch.h"
#include "render/content_key.h"

#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace render;

static int failures = 0;
#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
    ++failures; } } while (0)

using Body = std::vector<uint32_t>;

static std::vector<BufferSlice> slicesOf(const std::vector<Body>& bodies, bool keyed = true) {
    std::vector<BufferSlice> out;
    for (const auto& b : bodies) {
        MeshContentKey key;
        key.vector(b);
        out.push_back(keyed ? bufferSlice(b, key.value, 0) : bufferSlice(b));
    }
    return out;
}

int main() {
    const Body a{1, 2, 3}, b{4, 5}, c{6, 7, 8, 9}, changed{4, 6}, longer{4, 5, 6};
    const auto held = slicesOf({a, b, c});
    CHECK(bufferWrites({}, held).size() == 3);
    CHECK(bufferWrites(held, held).empty());
    const auto one = bufferWrites(held, slicesOf({a, changed, c}));
    CHECK(one.size() == 1 && one[0].slice == 1 && one[0].at == a.size() * sizeof(uint32_t));
    CHECK(bufferWrites(held, slicesOf({a, longer, c})).size() == 2);  // c moved along
    CHECK(bufferWrites(held, slicesOf({a, c})).size() == 1);
    CHECK(bufferWrites(held, slicesOf({a, b, c}, false)).size() == 3);  // content not known
    CHECK(bufferWrites(slicesOf({a, b, c}, false), held).size() == 3);

    // One key names several arrays of a body; equal sizes must not make them the same.
    MeshContentKey key;
    key.vector(a);
    CHECK(bufferWrites({bufferSlice(a, key.value, 0)}, {bufferSlice(a, key.value, 1)}).size() == 1);

    // Picking may draw from the 3D view's buffer only when it holds exactly the same bodies.
    CHECK(sameSlices(held, held));
    CHECK(sameSlices(held, slicesOf({a, {}, b, c})));  // no bytes, no difference
    CHECK(!sameSlices(held, slicesOf({a, changed, c})));
    CHECK(!sameSlices(held, slicesOf({a, b})) && !sameSlices(slicesOf({a, b}), held));
    CHECK(!sameSlices(held, slicesOf({b, a, c})));
    CHECK(!sameSlices(slicesOf({a}, false), slicesOf({a}, false)));  // content not known

    std::mt19937 rng(7);
    const auto pick = [&](size_t n) { return size_t(rng() % n); };
    const auto random = [&] {
        Body body(pick(4));
        for (auto& v : body) v = uint32_t(pick(3));
        return body;
    };
    std::vector<Body> bodies;
    std::vector<BufferSlice> before;
    std::vector<uint32_t> buffer;
    for (int step = 0; step < 20000; ++step) {
        const size_t kind = pick(4);
        if (kind == 0 || bodies.empty()) bodies.insert(bodies.begin() + pick(bodies.size() + 1), random());
        else if (kind == 1) bodies.erase(bodies.begin() + pick(bodies.size()));
        else if (kind == 2) bodies[pick(bodies.size())] = random();
        else std::swap(bodies[pick(bodies.size())], bodies[pick(bodies.size())]);
        std::vector<uint32_t> want;
        for (const auto& body : bodies) want.insert(want.end(), body.begin(), body.end());
        const auto slices = slicesOf(bodies, pick(20) != 0);
        buffer.resize(want.size());
        for (const auto& w : bufferWrites(before, slices))
            std::memcpy(reinterpret_cast<unsigned char*>(buffer.data()) + w.at,
                        slices[w.slice].data, slices[w.slice].bytes);
        if (buffer != want) { CHECK(!"the buffer differs from a full upload"); break; }
        before = slices;
        for (auto& s : before) s.data = nullptr;
    }
    if (!failures) std::printf("test_buffer_batch: ok\n");
    return failures ? 1 : 0;
}
