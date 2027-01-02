#include "aicm.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace aicm {

namespace {

// The wire format is little-endian on every host.
inline void put_u8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }

inline void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

inline void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

inline void put_u64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

inline void put_f32(std::vector<uint8_t>& b, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);  // bit-cast; IEEE-754 single
    put_u32(b, u);
}

inline size_t text_length(const std::string& s) {
    return s.size() > 0xFFFF ? 0xFFFF : s.size();
}

inline void put_str(std::vector<uint8_t>& b, const std::string& s) {
    // u16 byte_len + UTF-8 bytes, no terminator. Strings are short display names;
    // clamp defensively so an absurd name can't overflow the u16 length field.
    size_t n = text_length(s);
    put_u16(b, static_cast<uint16_t>(n));
    b.insert(b.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n));
}

// Positions, normals and triangle indices account for most of a packet.
// Copy contiguous words, preserving floating-point bit patterns (including NaN).
template <typename T>
void put_words(std::vector<uint8_t>& b, const T* data, size_t count) {
    static_assert(sizeof(T) == 4, "AICM requires 32-bit words");
    if (!count) return;
    const uint32_t one = 1;
    if (*reinterpret_cast<const unsigned char*>(&one) == 1) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(data);
        b.insert(b.end(), bytes, bytes + count * sizeof(T));
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t word;
        std::memcpy(&word, data + i, sizeof(word));
        put_u32(b, word);
    }
}

void chunk_header(std::vector<uint8_t>& out, const char fourcc[4], uint64_t payload_size) {
    out.insert(out.end(), fourcc, fourcc + 4);
    put_u64(out, payload_size);
}

// Wire sizes, excluding the 12-byte chunk header. Use actual array lengths
// even when the caller supplies a partial record.
struct BodySizes {
    explicit BodySizes(const AicmBody& b)
        : body(34 + text_length(b.name) + 4ull * (b.pos.size() + b.nrm.size() + b.idx.size())),
          face(4 + 13ull * b.faces.size()),
          edge(8 + 13ull * b.edges.size() + 4ull * b.edge_pts.size()),
          vert(4 + 16ull * b.verts.size()),
          regions(b.appearance_regions.empty() ? 0 : 8 + 28ull * b.appearance_regions.size()) {}

    uint64_t total() const {
        return 4 * 12 + body + face + edge + vert + (regions ? 12 + regions : 0);
    }
    uint64_t body, face, edge, vert, regions;
};

// The chunks of a body are this, its positions, normals and indices, and append_body_tail.
BodySizes append_body_head(std::vector<uint8_t>& p, const AicmBody& bt) {
    if (bt.appearance_regions.size() > std::numeric_limits<uint32_t>::max())
        throw std::length_error("too many AICM appearance regions");
    const BodySizes sizes(bt);
    chunk_header(p, "BODY", sizes.body);
    put_u32(p, bt.body_id);
    put_str(p, bt.name);
    put_f32(p, bt.color[0]);
    put_f32(p, bt.color[1]);
    put_f32(p, bt.color[2]);
    put_u32(p, bt.n_verts());
    put_u32(p, bt.n_tris());
    return sizes;
}

uint32_t append_body_tail(std::vector<uint8_t>& p, const AicmBody& bt, const BodySizes& sizes);

}  // namespace

size_t body_chunk_bytes(const AicmBody& body) {
    const uint64_t size = BodySizes(body).total();
    if (size > std::numeric_limits<size_t>::max())
        throw std::length_error("AICM body too large");
    return static_cast<size_t>(size);
}

// Emit the body directly into its final packet, without allocating a second mesh.
uint32_t append_body_chunks(std::vector<uint8_t>& p, const AicmBody& bt) {
    const BodySizes sizes = append_body_head(p, bt);
    put_words(p, bt.pos.data(), bt.pos.size());
    put_words(p, bt.nrm.data(), bt.nrm.size());
    put_words(p, bt.idx.data(), bt.idx.size());
    return append_body_tail(p, bt, sizes);
}

namespace {

uint32_t append_body_tail(std::vector<uint8_t>& p, const AicmBody& bt, const BodySizes& sizes) {
    // C32-A material trailer (metallic, roughness) appended after idx.
    put_f32(p, bt.metallic);
    put_f32(p, bt.roughness);

    chunk_header(p, "FACE", sizes.face);
    put_u32(p, static_cast<uint32_t>(bt.faces.size()));
    for (const FaceRec& fr : bt.faces) {
        put_u32(p, fr.face_id);
        put_u32(p, fr.first_tri);
        put_u32(p, fr.tri_count);
        put_u8(p, fr.surf_type);
    }

    chunk_header(p, "EDGE", sizes.edge);
    put_u32(p, static_cast<uint32_t>(bt.edges.size()));
    for (const EdgeRec& er : bt.edges) {
        put_u32(p, er.edge_id);
        put_u32(p, er.first_pt);
        put_u32(p, er.pt_count);
        put_u8(p, er.curve_type);
    }
    put_u32(p, bt.total_edge_pts());
    put_words(p, bt.edge_pts.data(), bt.edge_pts.size());

    chunk_header(p, "VERT", sizes.vert);
    put_u32(p, static_cast<uint32_t>(bt.verts.size()));
    for (const VertRec& vr : bt.verts) {
        put_u32(p, vr.vertex_id);
        put_f32(p, vr.xyz[0]);
        put_f32(p, vr.xyz[1]);
        put_f32(p, vr.xyz[2]);
    }

    if (!sizes.regions) return 4;
    chunk_header(p, "APRG", sizes.regions);
    put_u32(p, bt.body_id);
    put_u32(p, static_cast<uint32_t>(bt.appearance_regions.size()));
    for (const AppearanceRegion& region : bt.appearance_regions) {
        put_u32(p, region.first_face);
        put_u32(p, region.face_count);
        for (float color : region.color) put_f32(p, color);
        put_f32(p, region.metallic);
        put_f32(p, region.roughness);
    }
    return 5;
}

}  // namespace

// --- Overlay chunk encoders (contracts/mesh_format.md §2 SCLR/DISP/LINS) ---

std::vector<uint8_t> scalar_chunk(uint32_t body_id, const std::string& name,
                                  const std::vector<float>& values, float vmin, float vmax) {
    std::vector<uint8_t> p;
    const size_t size = 18 + text_length(name) + 4 * values.size();
    p.reserve(12 + size);
    chunk_header(p, "SCLR", size);
    put_u32(p, body_id);
    put_str(p, name);
    put_f32(p, vmin);
    put_f32(p, vmax);
    put_u32(p, static_cast<uint32_t>(values.size()));
    put_words(p, values.data(), values.size());
    return p;
}

std::vector<uint8_t> disp_chunk(uint32_t body_id, float scale_hint,
                                const std::vector<float>& vectors, bool later) {
    std::vector<uint8_t> p;
    const size_t n3 = (vectors.size() / 3) * 3;
    p.reserve(24 + 4 * n3);
    chunk_header(p, later ? "DSPQ" : "DISP", 12 + 4 * n3);
    put_u32(p, body_id);
    put_f32(p, scale_hint);
    // n = floor(len/3) (contract: u32 n · f32[3*n]).
    put_u32(p, static_cast<uint32_t>(vectors.size() / 3));
    // Only the first 3*n floats are written so the payload length always matches n;
    // a non-multiple-of-3 trailing remainder is dropped.
    put_words(p, vectors.data(), n3);
    return p;
}

std::vector<uint8_t> segments_chunk(uint32_t body_id, const std::string& name,
                                    const std::vector<uint32_t>& pairs) {
    std::vector<uint8_t> p;
    const size_t n2 = pairs.size() / 2 * 2, size = 10 + text_length(name) + 4 * n2;
    p.reserve(12 + size);
    chunk_header(p, "SEGS", size);
    put_u32(p, body_id);
    put_str(p, name);
    put_u32(p, static_cast<uint32_t>(n2 / 2));
    put_words(p, pairs.data(), n2);
    return p;
}

std::vector<uint8_t> lines_chunk(const std::string& name,
                                 const std::vector<std::vector<float>>& polylines,
                                 const std::vector<std::vector<float>>* scalars) {
    std::vector<uint8_t> p;
    size_t size = 11 + text_length(name) + 4 * polylines.size();
    for (const auto& pl : polylines) size += 12 * (pl.size() / 3);
    if (scalars)
        for (const auto& s : *scalars) size += 4 * s.size();
    p.reserve(12 + size);
    chunk_header(p, "LINS", size);
    put_str(p, name);
    put_u32(p, static_cast<uint32_t>(polylines.size()));
    uint32_t total_pts = 0;
    for (const auto& pl : polylines) {
        uint32_t n = static_cast<uint32_t>(pl.size() / 3);
        put_u32(p, n);
        total_pts += n;
    }
    put_u32(p, total_pts);
    for (const auto& pl : polylines) {
        const size_t n3 = (pl.size() / 3) * 3;
        put_words(p, pl.data(), n3);
    }
    const uint8_t has_scalar = scalars ? 1 : 0;
    put_u8(p, has_scalar);
    if (scalars) {
        for (const auto& s : *scalars) put_words(p, s.data(), s.size());
    }
    return p;
}

std::vector<uint8_t> prototype_chunk(uint32_t prototype_id, const AicmBody& mesh) {
    AicmBody plain = mesh;  // COW: shares the buffers
    plain.body_id = 0;
    plain.name.clear();
    plain.appearance_regions.clear();
    const uint64_t payload = 4 + BodySizes(plain).total();
    if (payload > std::numeric_limits<size_t>::max() - 12)
        throw std::length_error("AICM body too large");
    std::vector<uint8_t> out;
    out.reserve(12 + static_cast<size_t>(payload));
    chunk_header(out, "PROT", payload);
    put_u32(out, prototype_id);
    append_body_chunks(out, plain);
    return out;
}

std::vector<uint8_t> instance_chunk(uint32_t body_id, const std::string& name,
                                    const float color[3], float metallic, float roughness,
                                    uint32_t prototype_id, const double m[12]) {
    std::vector<uint8_t> p;
    chunk_header(p, "INST", 126 + text_length(name));
    put_u32(p, body_id);
    put_str(p, name);
    for (int i = 0; i < 3; ++i) put_f32(p, color[i]);
    put_f32(p, metallic);
    put_f32(p, roughness);
    put_u32(p, prototype_id);
    for (int i = 0; i < 12; ++i) {
        uint64_t bits;
        std::memcpy(&bits, &m[i], 8);
        put_u64(p, bits);
    }
    return p;
}

std::vector<uint8_t> appearance_chunk(uint32_t body_id,
                                      const std::vector<AppearanceRegion>& regions) {
    if (regions.size() > std::numeric_limits<uint32_t>::max())
        throw std::length_error("too many AICM appearance regions");
    std::vector<uint8_t> p;
    p.reserve(20 + 28 * regions.size());
    chunk_header(p, "APRG", 8 + 28ull * regions.size());
    put_u32(p, body_id);
    put_u32(p, static_cast<uint32_t>(regions.size()));
    for (const AppearanceRegion& region : regions) {
        put_u32(p, region.first_face);
        put_u32(p, region.face_count);
        for (float color : region.color) put_f32(p, color);
        put_f32(p, region.metallic);
        put_f32(p, region.roughness);
    }
    return p;
}

std::vector<uint8_t> write_aicm(const std::vector<AicmBody>& bodies,
                                const std::vector<std::vector<uint8_t>>& extra_chunks) {
    std::vector<uint8_t> out;
    // Header: four topology chunks per body, optional APRG, then extra chunks.
    constexpr size_t max_chunks = std::numeric_limits<uint32_t>::max();
    if (bodies.size() > max_chunks / 4 || extra_chunks.size() > max_chunks - bodies.size() * 4)
        throw std::length_error("too many AICM chunks");
    size_t chunk_count = bodies.size() * 4 + extra_chunks.size();
    size_t bytes = 12;
    auto add_size = [&](size_t n) {
        if (n > out.max_size() - bytes) throw std::length_error("AICM packet too large");
        bytes += n;
    };
    for (const AicmBody& bt : bodies) {
        add_size(body_chunk_bytes(bt));
        if (bt.appearance_regions.empty()) continue;
        if (chunk_count == max_chunks) throw std::length_error("too many AICM chunks");
        ++chunk_count;
    }
    for (const auto& ec : extra_chunks) add_size(ec.size());
    out.reserve(bytes);
    const char magic[4] = {'A', 'I', 'C', 'M'};
    out.insert(out.end(), magic, magic + 4);
    put_u32(out, 1);
    put_u32(out, static_cast<uint32_t>(chunk_count));

    for (const AicmBody& bt : bodies) append_body_chunks(out, bt);
    // Append pre-encoded extra chunks (SCLR/DISP/LINS) after the body chunks — the same
    // order as services/sim/tessellate.py: all_chunks = body_chunks + list(extra_chunks).
    for (const std::vector<uint8_t>& ec : extra_chunks)
        out.insert(out.end(), ec.begin(), ec.end());
    return out;
}

PacketParts aicm_parts(const AicmBody& body, const std::vector<uint8_t>& extra_chunk) {
    PacketParts out;
    const auto add = [&](const void* data, size_t size) {
        if (size) out.parts.emplace_back(static_cast<const uint8_t*>(data), size);
    };
    const uint32_t one = 1;
    if (*reinterpret_cast<const unsigned char*>(&one) != 1) {  // the arrays are not as on the wire
        out.head = extra_chunk.empty() ? write_aicm({body}) : write_aicm({body}, {extra_chunk});
        add(out.head.data(), out.head.size());
        return out;
    }
    for (const char c : {'A', 'I', 'C', 'M'}) put_u8(out.head, static_cast<uint8_t>(c));
    put_u32(out.head, 1);
    put_u32(out.head, 4 + !body.appearance_regions.empty() + !extra_chunk.empty());
    const BodySizes sizes = append_body_head(out.head, body);
    append_body_tail(out.tail, body, sizes);
    add(out.head.data(), out.head.size());
    add(body.pos.data(), 4 * body.pos.size());
    add(body.nrm.data(), 4 * body.nrm.size());
    add(body.idx.data(), 4 * body.idx.size());
    add(out.tail.data(), out.tail.size());
    add(extra_chunk.data(), extra_chunk.size());
    return out;
}

bool write_aicm_file(const std::string& path, const std::vector<AicmBody>& bodies,
                     const std::vector<std::vector<uint8_t>>& extra_chunks) {
    std::vector<uint8_t> blob = write_aicm(bodies, extra_chunks);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t want = blob.size();
    size_t got = want ? std::fwrite(blob.data(), 1, want, f) : 0;
    std::fclose(f);
    return got == want;
}

}  // namespace aicm
