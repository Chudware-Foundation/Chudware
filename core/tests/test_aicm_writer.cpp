// Standalone (OCCT-free) test of the AICM v1 writer geom/aicm.cpp. Hand-builds a
// tiny AicmBody, serializes it, and round-trips through the GUI's own loader
// (host/src/render/aicm_loader, render::parseAicm) to prove byte compatibility without
// needing the geometry kernel. Runs in the default CHUDWARE_WITH_OCCT=OFF build.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "environment_test_support.h"
#include "geom/aicm.h"
#include "aicm_loader.h"
#include "util/aicm_handoff.h"

namespace {

// A minimal valid body: a single triangle with one face, one 2-point edge, and
// three B-rep vertices. Exercises every chunk encoder.
aicm::AicmBody tiny_body() {
    aicm::AicmBody b;
    b.body_id = 7;
    b.name = "Tiny";
    b.color[0] = 0.1f;
    b.color[1] = 0.2f;
    b.color[2] = 0.3f;
    b.metallic = 0.25f;
    b.roughness = 0.75f;

    b.pos = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    b.nrm = {0, 0, 1, 0, 0, 1, 0, 0, 1};
    b.idx = {0, 1, 2};

    b.faces.push_back({1, 0, 1, 0});  // face_id 1, tri 0, 1 tri, plane

    b.edges.push_back({1, 0, 2, 0});  // edge_id 1, first_pt 0, 2 pts, line
    b.edge_pts = {0, 0, 0, 1, 0, 0};

    b.verts.push_back({1, {0, 0, 0}});
    b.verts.push_back({2, {1, 0, 0}});
    b.verts.push_back({3, {0, 1, 0}});
    return b;
}

uint64_t read_le(const std::vector<uint8_t>& bytes, size_t offset, size_t width) {
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) value |= uint64_t(bytes.at(offset + i)) << (8 * i);
    return value;
}

void set_le(std::vector<uint8_t>& bytes, size_t offset, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) bytes.at(offset + i) = uint8_t(value >> (8 * i));
}

std::vector<uint8_t> chunk_named(const std::vector<uint8_t>& bytes, const char* fourcc) {
    for (size_t offset = 12; offset + 12 <= bytes.size();) {
        const size_t end = offset + 12 + static_cast<size_t>(read_le(bytes, offset + 4, 8));
        REQUIRE(end <= bytes.size());
        if (std::memcmp(bytes.data() + offset, fourcc, 4) == 0)
            return {bytes.begin() + offset, bytes.begin() + end};
        offset = end;
    }
    FAIL("missing chunk " << fourcc);
    return {};
}

aicm::AicmBody region_body() {
    auto body = tiny_body();
    body.idx = {0, 1, 2, 2, 1, 0};
    // An untessellated face still owns its stable ID and material.
    body.faces = {{1, 0, 1, 0}, {2, 1, 0, 0}, {3, 1, 1, 0}};
    body.appearance_regions = {
        {1, 2, {0.8f, 0.1f, 0.2f}, 0.9f, 0.15f},
        {3, 1, {0.2f, 0.6f, 0.9f}, 0.0f, 0.8f},
    };
    return body;
}

// --- cross-process handoff ----------------------------------------------------------------
// Engines (hostd, webd, MCP/render workers) and their readers (GUI) are separate processes,
// and engines key publications identically ("compile_1", "doc-cpp00000001_r0"). The binary
// re-executes itself as a second publisher so the real OS objects are exercised: POSIX shm or
// Windows named mappings, plus the private-file fallback a held Windows mapping forces.

constexpr const char* kCrossProcessKey = "test_aicm_cross_process";
constexpr const char* kPublisherFlag = "--aicm-handoff-publisher";
constexpr const char* kReaderFlag = "--aicm-handoff-reader";
constexpr const char* kPublishOnceFlag = "--aicm-handoff-publish-once";
constexpr const char* kKilledFlag = "--aicm-handoff-killed";
constexpr const char* kGateEnv = "CHUDWARE_TEST_AICM_GATE";
constexpr const char* kParentUriEnv = "CHUDWARE_TEST_AICM_PARENT_URI";

std::string executable_path;

std::vector<uint8_t> named_mesh(const char* name) {
    auto body = tiny_body();
    body.name = name;
    return aicm::write_aicm({body});
}

// Body name behind `uri`, or "error: ..." when it cannot be mapped or parsed.
std::string mapped_body_name(const std::string& uri) {
    chudware::aicm_handoff::Mapping mapping;
    std::string err;
    if (!chudware::aicm_handoff::map(uri, mapping, err)) return "error: " + err;
    render::DocMesh mesh;
    const bool ok = render::parseAicm(mapping.data, mapping.size, mesh, err);
    chudware::aicm_handoff::unmap(mapping);
    if (!ok) return "error: " + err;
    return mesh.bodies.size() == 1 ? mesh.bodies[0].name : "error: body count";
}

bool wait_for_gate(const std::filesystem::path& gate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    std::error_code ec;
    while (!std::filesystem::exists(gate, ec)) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

void open_gate(const std::filesystem::path& gate) { std::ofstream(gate) << '1'; }

// Second publisher: same key as the parent, replaced while the parent holds the first object
// and again after it lets go, then released by the normal exit path (the atexit backstop)
// like a closing engine.
int run_handoff_publisher() {
    const char* gates = std::getenv(kGateEnv);
    const char* parent_uri = std::getenv(kParentUriEnv);
    if (!gates || !parent_uri) return 2;
    using chudware::aicm_handoff::publish;
    std::printf("uri %s\n", publish(kCrossProcessKey, named_mesh("Child")).c_str());
    std::fflush(stdout);
    if (!wait_for_gate(std::filesystem::path(gates) / "republish")) return 3;
    std::printf("uri %s\n", publish(kCrossProcessKey, named_mesh("ChildV2")).c_str());
    std::printf("parent %s\n", mapped_body_name(parent_uri).c_str());
    std::fflush(stdout);
    if (!wait_for_gate(std::filesystem::path(gates) / "republish-unheld")) return 3;
    std::printf("uri %s\n", publish(kCrossProcessKey, named_mesh("ChildV3")).c_str());
    std::fflush(stdout);
    return wait_for_gate(std::filesystem::path(gates) / "exit") ? 0 : 3;
}

// Quote the executable for the shell the pipe spawns (see test_twin.cpp): cmd.exe only takes
// double quotes, POSIX sh single quotes. Only the executable is quoted, which keeps cmd /c
// from stripping quotes; everything else reaches the child through the environment.
std::string shell_quote(std::string_view text) {
#if defined(_MSC_VER)
    std::string result = "\"";
    result.append(text);
    result.push_back('"');
    return result;
#else
    std::string result = "'";
    for (const char c : text) {
        if (c == '\'') result += "'\\''";
        else result.push_back(c);
    }
    result.push_back('\'');
    return result;
#endif
}

FILE* spawn_self(const char* flag) {
    return chudware::test::openPipe((shell_quote(executable_path) + " " + flag).c_str(), "r");
}

// Next "<tag> <value>" line from a child, or a "missing ..." string that fails the check.
std::string read_tagged(FILE* stream, const std::string& tag) {
    std::string line;
    std::array<char, 512> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), stream)) {
        line += buffer.data();
        if (line.back() == '\n') break;
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    const std::string prefix = tag + " ";
    return line.rfind(prefix, 0) == 0 ? line.substr(prefix.size()) : "missing " + tag + ": " + line;
}

bool is_error(const std::string& name) { return name.rfind("error: ", 0) == 0; }


}  // namespace

TEST_CASE("aicm writer round-trips through the host loader") {
    std::vector<aicm::AicmBody> bodies{tiny_body()};
    std::vector<uint8_t> bytes = aicm::write_aicm(bodies);

    render::DocMesh doc;
    std::string err;
    REQUIRE_MESSAGE(render::parseAicm(bytes.data(), bytes.size(), doc, err),
                    "host loader rejected AICM: " << err);

    CHECK(doc.version == 1);
    REQUIRE(doc.bodies.size() == 1);
    const render::BodyMesh& b = doc.bodies[0];

    CHECK(b.body_id == 7);
    CHECK(b.name == "Tiny");
    CHECK(b.color[0] == doctest::Approx(0.1f));
    CHECK(b.color[1] == doctest::Approx(0.2f));
    CHECK(b.color[2] == doctest::Approx(0.3f));
    CHECK(b.metallic == doctest::Approx(0.25f));
    CHECK(b.roughness == doctest::Approx(0.75f));
    CHECK(b.appearance_regions.empty());

    CHECK(b.n_verts == 3);
    CHECK(b.n_tris == 1);
    CHECK(b.pos.size() == 9);
    CHECK(b.nrm.size() == 9);
    CHECK(b.idx.size() == 3);

    REQUIRE(b.faces.size() == 1);
    CHECK(b.faces[0].face_id == 1);
    CHECK(b.faces[0].first_tri == 0);
    CHECK(b.faces[0].tri_count == 1);
    CHECK(b.faces[0].surf_type == 0);

    REQUIRE(b.edges.size() == 1);
    CHECK(b.edges[0].edge_id == 1);
    CHECK(b.edges[0].pt_count == 2);
    CHECK(b.edge_pts.size() == 6);

    REQUIRE(b.brep_verts.size() == 3);
    CHECK(b.brep_verts[2].vertex_id == 3);
    CHECK(b.brep_verts[2].xyz[1] == doctest::Approx(1.0f));
}

TEST_CASE("aicm writer is deterministic") {
    std::vector<aicm::AicmBody> bodies{tiny_body()};
    CHECK(aicm::write_aicm(bodies) == aicm::write_aicm(bodies));
}

TEST_CASE("multiple bodies retain their identities") {
    std::vector<aicm::AicmBody> bodies{tiny_body(), tiny_body()};
    bodies[1].body_id = 9;
    bodies[1].name = "Tiny2";
    std::vector<uint8_t> bytes = aicm::write_aicm(bodies);

    render::DocMesh doc;
    std::string err;
    REQUIRE(render::parseAicm(bytes.data(), bytes.size(), doc, err));
    REQUIRE(doc.bodies.size() == 2);
    CHECK(doc.bodies[0].body_id == 7);
    CHECK(doc.bodies[1].body_id == 9);
    CHECK(doc.bodies[1].name == "Tiny2");
}

TEST_CASE("appearance regions round-trip without changing topology or body fallback") {
    auto body = region_body();
    auto plain = tiny_body();
    plain.body_id = 42;
    const auto bytes = aicm::write_aicm({body, plain});
    render::DocMesh doc;
    std::string err;
    REQUIRE_MESSAGE(render::parseAicm(bytes.data(), bytes.size(), doc, err), err);
    REQUIRE(doc.bodies.size() == 2);
    const auto& decoded = doc.bodies[0];
    CHECK(decoded.body_id == body.body_id);
    CHECK(decoded.idx == body.idx.vec());
    REQUIRE(decoded.faces.size() == body.faces.size());
    for (size_t i = 0; i < body.faces.size(); ++i) {
        CHECK(decoded.faces[i].face_id == body.faces[i].face_id);
        CHECK(decoded.faces[i].first_tri == body.faces[i].first_tri);
        CHECK(decoded.faces[i].tri_count == body.faces[i].tri_count);
    }
    REQUIRE(decoded.appearance_regions.size() == body.appearance_regions.size());
    for (size_t i = 0; i < body.appearance_regions.size(); ++i) {
        const auto& got = decoded.appearance_regions[i];
        const auto& expected = body.appearance_regions[i];
        CHECK(got.first_face == expected.first_face);
        CHECK(got.face_count == expected.face_count);
        for (size_t c = 0; c < 3; ++c) CHECK(got.color[c] == expected.color[c]);
        CHECK(got.metallic == expected.metallic);
        CHECK(got.roughness == expected.roughness);
    }
    for (size_t c = 0; c < 3; ++c) CHECK(decoded.color[c] == body.color[c]);
    CHECK(decoded.metallic == body.metallic);
    CHECK(decoded.roughness == body.roughness);
    CHECK(doc.bodies[1].body_id == 42);
    CHECK(doc.bodies[1].appearance_regions.empty());

    // Older readers can skip APRG and consume precisely the original BODY payload.
    body.appearance_regions.clear();
    CHECK(chunk_named(bytes, "BODY") == chunk_named(aicm::write_aicm({body}), "BODY"));
}

// One AICM stream from pre-encoded chunks (the header counts top-level chunks only).
std::vector<uint8_t> stream_of(const std::vector<std::vector<uint8_t>>& chunks) {
    std::vector<uint8_t> bytes{'A', 'I', 'C', 'M', 1, 0, 0, 0, 0, 0, 0, 0};
    set_le(bytes, 8, chunks.size(), 4);
    for (const auto& chunk : chunks) bytes.insert(bytes.end(), chunk.begin(), chunk.end());
    return bytes;
}

TEST_CASE("an instance is the prototype placed by its transform") {
    const auto mesh = region_body();
    // Quarter turn about Z, then a translation.
    const double m[12] = {0, -1, 0, 10, 1, 0, 0, 20, 0, 0, 1, 30};
    const double identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const float red[3] = {0.9f, 0.1f, 0.2f}, blue[3] = {0.1f, 0.2f, 0.9f};
    const auto bytes = stream_of({
        aicm::prototype_chunk(5, mesh),
        aicm::instance_chunk(11, "A", red, 0.25f, 0.75f, 5, identity),
        aicm::instance_chunk(12, "B", blue, 1.0f, 0.5f, 5, m),
        aicm::appearance_chunk(12, mesh.appearance_regions),
    });
    render::DocMesh doc;
    std::string err;
    REQUIRE_MESSAGE(render::parseAicm(bytes.data(), bytes.size(), doc, err), err);
    REQUIRE(doc.bodies.size() == 2);  // the prototype is not a body

    // Placed at identity, an instance is byte-for-byte the body the flat writer emits.
    auto flat_body = mesh;
    flat_body.body_id = 11;
    flat_body.name = "A";
    std::copy(red, red + 3, flat_body.color);
    flat_body.metallic = 0.25f;
    flat_body.roughness = 0.75f;
    flat_body.appearance_regions.clear();
    const auto flat_bytes = aicm::write_aicm({flat_body});
    render::DocMesh flat;
    REQUIRE(render::parseAicm(flat_bytes.data(), flat_bytes.size(), flat, err));
    const auto& a = doc.bodies[0];
    const auto& f = flat.bodies[0];
    CHECK(a.body_id == 11);
    CHECK(a.name == "A");
    CHECK(a.pos == f.pos);
    CHECK(a.nrm == f.nrm);
    CHECK(a.idx == f.idx);
    CHECK(a.edge_pts == f.edge_pts);
    CHECK(a.faces.size() == f.faces.size());
    CHECK(a.edges.size() == f.edges.size());
    CHECK(a.brep_verts.size() == f.brep_verts.size());
    CHECK(a.color[0] == red[0]);
    CHECK(a.metallic == 0.25f);
    CHECK(a.roughness == 0.75f);
    CHECK(a.appearance_regions.empty());
    CHECK(a.faceIds == f.faceIds);
    CHECK(a.edgeLines == f.edgeLines);

    const auto& b = doc.bodies[1];
    CHECK(b.body_id == 12);
    CHECK(b.name == "B");
    CHECK(b.color[2] == blue[2]);
    CHECK(b.appearance_regions.size() == mesh.appearance_regions.size());
    REQUIRE(b.pos.size() == f.pos.size());
    for (size_t i = 0; i + 2 < b.pos.size(); i += 3) {
        CHECK(b.pos[i] == doctest::Approx(-f.pos[i + 1] + 10));
        CHECK(b.pos[i + 1] == doctest::Approx(f.pos[i] + 20));
        CHECK(b.pos[i + 2] == doctest::Approx(f.pos[i + 2] + 30));
        CHECK(b.nrm[i] == doctest::Approx(-f.nrm[i + 1]));
        CHECK(b.nrm[i + 1] == doctest::Approx(f.nrm[i]));
        CHECK(b.nrm[i + 2] == doctest::Approx(f.nrm[i + 2]));
    }
    REQUIRE(b.brep_verts.size() == f.brep_verts.size());
    for (size_t i = 0; i < b.brep_verts.size(); ++i) {
        CHECK(b.brep_verts[i].vertex_id == f.brep_verts[i].vertex_id);
        CHECK(b.brep_verts[i].xyz[0] == doctest::Approx(-f.brep_verts[i].xyz[1] + 10));
    }
    CHECK(b.idx == f.idx);  // winding and face ranges are the prototype's
    // Picking ids are derived per instance from its own body id.
    CHECK(a.faceIds != b.faceIds);
}

TEST_CASE("instanced and ordinary bodies mix in chunk order") {
    const auto mesh = tiny_body();
    const double identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const float grey[3] = {0.5f, 0.5f, 0.5f};
    auto plain = tiny_body();
    plain.body_id = 2;
    const auto plain_bytes = aicm::write_aicm({plain});
    std::vector<std::vector<uint8_t>> chunks{
        aicm::prototype_chunk(1, mesh), aicm::instance_chunk(1, "first", grey, 0, 0.5f, 1, identity)};
    for (const char* name : {"BODY", "FACE", "EDGE", "VERT"})
        chunks.push_back(chunk_named(plain_bytes, name));
    chunks.push_back(aicm::instance_chunk(3, "third", grey, 0, 0.5f, 1, identity));
    const auto bytes = stream_of(chunks);
    render::DocMesh doc;
    std::string err;
    REQUIRE_MESSAGE(render::parseAicm(bytes.data(), bytes.size(), doc, err), err);
    REQUIRE(doc.bodies.size() == 3);
    CHECK(doc.bodies[0].body_id == 1);
    CHECK(doc.bodies[1].body_id == 2);
    CHECK(doc.bodies[2].body_id == 3);
    CHECK(doc.bodies[1].faces.size() == plain.faces.size());
}

TEST_CASE("malformed instanced streams are refused") {
    const auto mesh = tiny_body();
    const double identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const float grey[3] = {0.5f, 0.5f, 0.5f};
    const auto proto = aicm::prototype_chunk(1, mesh);
    const auto inst = aicm::instance_chunk(1, "x", grey, 0, 0.5f, 1, identity);
    render::DocMesh doc;
    std::string err;
    auto refused = [&](const std::vector<uint8_t>& bytes) {
        const bool ok = render::parseAicm(bytes.data(), bytes.size(), doc, err);
        return !ok && !err.empty() && doc.empty();
    };
    REQUIRE(render::parseAicm(stream_of({proto, inst}).data(), stream_of({proto, inst}).size(),
                              doc, err));

    CHECK(refused(stream_of({inst})));                  // no prototype yet
    CHECK(refused(stream_of({inst, proto})));           // prototype after its instance
    CHECK(refused(stream_of({proto, proto, inst})));    // duplicate prototype id
    CHECK(refused(stream_of({proto, aicm::instance_chunk(1, "x", grey, 0, 0.5f, 2, identity)})));

    double bad[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    bad[3] = std::numeric_limits<double>::infinity();
    CHECK(refused(stream_of({proto, aicm::instance_chunk(1, "x", grey, 0, 0.5f, 1, bad)})));

    auto short_inst = inst;                              // truncated transform
    short_inst.resize(short_inst.size() - 8);
    set_le(short_inst, 4, short_inst.size() - 12, 8);
    CHECK(refused(stream_of({proto, short_inst})));

    auto long_inst = inst;                               // trailing bytes
    long_inst.push_back(0);
    set_le(long_inst, 4, long_inst.size() - 12, 8);
    CHECK(refused(stream_of({proto, long_inst})));

    // A prototype must nest exactly BODY, FACE, EDGE, VERT.
    auto nested_prot = proto;                            // its BODY replaced by a PROT
    std::memcpy(nested_prot.data() + 16, "PROT", 4);
    CHECK(refused(stream_of({nested_prot, inst})));
    auto short_prot = proto;                             // payload ends inside the mesh
    short_prot.resize(short_prot.size() - 4);
    set_le(short_prot, 4, short_prot.size() - 12, 8);
    CHECK(refused(stream_of({short_prot, inst})));
    auto padded_prot = proto;                            // bytes after the VERT chunk
    padded_prot.resize(padded_prot.size() + 4);
    set_le(padded_prot, 4, padded_prot.size() - 12, 8);
    CHECK(refused(stream_of({padded_prot, inst})));

    // FACE/EDGE/VERT cannot bind to an instance.
    std::vector<uint8_t> face(proto.begin() + 16, proto.end());
    const auto face_at = static_cast<size_t>(12 + read_le(face, 4, 8));
    const auto face_len = static_cast<size_t>(12 + read_le(face, face_at + 4, 8));
    std::vector<uint8_t> face_chunk(face.begin() + face_at, face.begin() + face_at + face_len);
    REQUIRE(std::memcmp(face_chunk.data(), "FACE", 4) == 0);
    CHECK(refused(stream_of({proto, inst, face_chunk})));
}

TEST_CASE("appearance chunks bind by body ID independent of chunk order") {
    auto body = region_body();
    body.appearance_regions.erase(body.appearance_regions.begin()); // partial coverage is valid
    auto bytes = aicm::write_aicm({body});
    const auto region = chunk_named(bytes, "APRG");
    std::rotate(bytes.begin() + 12, bytes.end() - region.size(), bytes.end());
    // A future unknown chunk must not disturb body association.
    std::vector<uint8_t> unknown{'F', 'U', 'T', 'R', 3, 0, 0, 0, 0, 0, 0, 0, 9, 8, 7};
    bytes.insert(bytes.end(), unknown.begin(), unknown.end());
    set_le(bytes, 8, read_le(bytes, 8, 4) + 1, 4);
    render::DocMesh doc;
    std::string err;
    REQUIRE_MESSAGE(render::parseAicm(bytes.data(), bytes.size(), doc, err), err);
    REQUIRE(doc.bodies.size() == 1);
    REQUIRE(doc.bodies[0].appearance_regions.size() == 1);
    CHECK(doc.bodies[0].appearance_regions[0].first_face == 3);
    CHECK(doc.bodies[0].color[0] == body.color[0]);
    CHECK(doc.bodies[0].metallic == body.metallic);
}

TEST_CASE("malformed appearance payloads are refused") {
    auto body = region_body();
    auto chunk = chunk_named(aicm::write_aicm({body}), "APRG");
    body.appearance_regions.clear();
    std::vector<std::vector<uint8_t>> extras;

    SUBCASE("truncated chunk header") { chunk.resize(10); }
    SUBCASE("truncated region header") { chunk.resize(16); set_le(chunk, 4, 4, 8); }
    SUBCASE("record overruns its chunk despite later file bytes") {
        chunk.pop_back();
        set_le(chunk, 4, chunk.size() - 12, 8);
        extras.push_back(std::vector<uint8_t>(128, 0));
    }
    SUBCASE("unbounded record count") { set_le(chunk, 16, UINT32_MAX, 4); }
    SUBCASE("overflowing chunk length") { set_le(chunk, 4, UINT64_MAX, 8); }
    SUBCASE("extra record bytes") {
        chunk.push_back(0);
        set_le(chunk, 4, chunk.size() - 12, 8);
    }
    SUBCASE("zero first face") { set_le(chunk, 20, 0, 4); }
    SUBCASE("empty face span") { set_le(chunk, 24, 0, 4); }
    SUBCASE("overflowing face span") { set_le(chunk, 20, UINT32_MAX, 4); }
    SUBCASE("span outside body faces") { set_le(chunk, 24, 4, 4); }
    SUBCASE("missing face inside span") { body.faces[1].face_id = 4; }
    SUBCASE("unknown body") { set_le(chunk, 12, 999, 4); }
    SUBCASE("overlapping regions") { set_le(chunk, 48, 2, 4); }
    SUBCASE("duplicate region chunk") { extras.push_back(chunk); }
    SUBCASE("duplicate face identity") { body.faces[1].face_id = 1; }

    extras.insert(extras.begin(), chunk);
    const auto bytes = aicm::write_aicm({body}, extras);
    render::DocMesh doc;
    std::string err;
    CHECK_FALSE(render::parseAicm(bytes.data(), bytes.size(), doc, err));
}

TEST_CASE("out-of-range BODY vertex indices are refused") {
    // A triangle naming a vertex past n_verts would make the renderer read beyond pos/nrm.
    for (const uint32_t bad : {3u, std::numeric_limits<uint32_t>::max()}) {
        CAPTURE(bad);
        auto body = tiny_body();
        body.idx = {0, 1, bad};
        const auto bytes = aicm::write_aicm({body});
        render::DocMesh doc;
        std::string err;
        CHECK_FALSE(render::parseAicm(bytes.data(), bytes.size(), doc, err));
    }
}

TEST_CASE("appearance material channels reject nonfinite and out-of-range values") {
    auto body = region_body();
    const auto valid_chunk = chunk_named(aicm::write_aicm({body}), "APRG");
    body.appearance_regions.clear();
    for (size_t channel = 0; channel < 5; ++channel) {
        for (float value : {-0.01f, 1.01f, std::numeric_limits<float>::infinity(),
                            std::numeric_limits<float>::quiet_NaN()}) {
            auto chunk = valid_chunk;
            uint32_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            set_le(chunk, 28 + 4 * channel, bits, 4);
            const auto bytes = aicm::write_aicm({body}, {chunk});
            render::DocMesh doc;
            std::string err;
            CHECK_FALSE(render::parseAicm(bytes.data(), bytes.size(), doc, err));
        }
    }
}

TEST_CASE("AICM packet sizes and little-endian words include overlays and partial triples") {
    auto b = region_body();
    b.name.assign(65540, 'a');
    std::vector<uint8_t> appended{1, 2, 3};
    CHECK(aicm::append_body_chunks(appended, b) == 5);
    CHECK(appended.size() == 3 + aicm::body_chunk_bytes(b));
    const auto encoded = aicm::write_aicm({b});
    REQUIRE(encoded.size() == 12 + aicm::body_chunk_bytes(b));
    CHECK(std::equal(encoded.begin() + 12, encoded.end(), appended.begin() + 3));
    CHECK(read_le(encoded, 28, 2) == 65535);
    const uint32_t bits = 0x7fc00021u;
    float nan;
    std::memcpy(&nan, &bits, sizeof(nan));
    const auto scalar = aicm::scalar_chunk(1, "x", {-0.f, 1.f, nan}, -1.f, 1.f);
    CHECK(read_le(scalar, 31, 4) == 0x80000000u);
    CHECK(read_le(scalar, 35, 4) == 0x3f800000u);
    CHECK(read_le(scalar, 39, 4) == bits);
    const auto disp = aicm::disp_chunk(1, 1.f, {1.f, 2.f, 3.f, 4.f});
    CHECK(disp.size() == 36);
    CHECK(read_le(disp, 20, 4) == 1);
    const std::vector<std::vector<float>> colors{{1.f}, {}};
    const auto lines = aicm::lines_chunk("a", {{1.f, 2.f, 3.f, 4.f}, {}}, &colors);
    CHECK(lines.size() == 48);
    const auto all = aicm::write_aicm({b}, {scalar, disp, lines});
    CHECK(read_le(all, 8, 4) == 8);
    CHECK(chunk_named(all, "SCLR") == scalar);
    CHECK(chunk_named(all, "DISP") == disp);
    CHECK(chunk_named(all, "LINS") == lines);
}

TEST_CASE("a packet in parts is the same packet and borrows its mesh") {
    auto plain = tiny_body();
    for (const auto& body : {region_body(), plain}) {
        const auto scalar = aicm::scalar_chunk(1, "x", {1.f, 2.f}, 1.f, 2.f);
        for (const auto& chunk : {scalar, std::vector<uint8_t>{}}) {
            const auto packet = aicm::aicm_parts(body, chunk);
            std::vector<uint8_t> joined;
            bool borrowed = false;
            for (const auto& [data, size] : packet.parts) {
                joined.insert(joined.end(), data, data + size);
                borrowed |= data == reinterpret_cast<const uint8_t*>(body.pos.data());
            }
            CHECK(joined == (chunk.empty() ? aicm::write_aicm({body}) : aicm::write_aicm({body}, {chunk})));
            CHECK(borrowed);
        }
    }
}

TEST_CASE("moving mesh data into an analysis reuses private storage and preserves readers") {
    aicm::CowVec<float> positions{1.f, 2.f, 3.f};
    const auto* data = positions.data();
    auto unique = std::move(positions).take();
    CHECK(unique.data() == data);
    aicm::CowVec<float> normals{0.f, 0.f, 1.f};
    const auto reader = normals.shared();
    auto copy = std::move(normals).take();
    REQUIRE(copy == *reader);
    copy[2] = -1.f;
    CHECK(reader->at(2) == 1.f);
}

TEST_CASE("a compiled packet stays shared until mutation and readers pin the original") {
    using namespace chudware::aicm_handoff;
    const std::string key = "test_aicm_shared_packet";
    struct Cleanup {
        const std::string& key;
        Mapping read;
        ~Cleanup() { unmap(read); release(key); }
    } guard{key, {}};
    aicm::CowVec<uint8_t> packet(named_mesh("Original"));
    auto expected = packet.shared();
    const auto uri = publish_shared(key, expected);
    REQUIRE_FALSE(uri.empty());
    std::string error;
    REQUIRE(map(uri, guard.read, error));
    CHECK(guard.read.data == expected->data());
    CHECK(guard.read.size == expected->size());
    const auto republished = publish_shared(key, packet.shared());
    if (is_shm_uri(uri)) CHECK(republished == uri);
    else CHECK(mapped_body_name(republished) == "Original");
    packet[0] = 0;
    CHECK(packet.data() != expected->data());
    expected.reset();
    CHECK(guard.read.data[0] == 'A');
    packet = named_mesh("Replacement");
    CHECK(mapped_body_name(publish_shared(key, packet.shared())) == "Replacement");
    release(key);
    CHECK(guard.read.data[0] == 'A');
    CHECK(publish_shared(key, nullptr).empty());
}

#if defined(__linux__)
TEST_CASE("private mesh reuse verifies the whole file and the selected root") {
    using namespace chudware::aicm_handoff;
    namespace fs = std::filesystem;
    std::string pattern = (fs::temp_directory_path() / "chudware-aicm-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    const fs::path root = pattern;
    const std::string key = "test_aicm_private";
    struct Cleanup {
        fs::path root;
        std::string key;
        ~Cleanup() {
            release(key);
            std::string err;
            set_publication_root("", err);
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    } cleanup{root, key};
    std::string err;
    REQUIRE_MESSAGE(set_publication_root(root.string(), err), err);
    const auto bytes = std::make_shared<const std::vector<uint8_t>>(40000, 7);
    const auto first = publish_shared(key, bytes);
    REQUIRE(fs::is_regular_file(first));
    CHECK(publish_shared(key, bytes) == first);
    {
        std::fstream file(first, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(-1, std::ios::end);
        file.put(1);
        REQUIRE(file.good());
    }
    const auto repaired = publish_shared(key, bytes);
    CHECK(repaired != first);
    CHECK_FALSE(fs::exists(first));
    REQUIRE(fs::file_size(repaired) == bytes->size());
    CHECK(publish_shared(key, bytes) == repaired);
    REQUIRE(fs::remove(repaired));
    const auto restored = publish_shared(key, bytes);
    REQUIRE(fs::is_regular_file(restored));
    REQUIRE_MESSAGE(set_publication_root((root / "other").string(), err), err);
    Mapping outside;
    CHECK_FALSE(map(restored, outside, err));
    const auto moved = publish_shared(key, bytes);
    CHECK(fs::path(moved).parent_path() == root / "other");
    CHECK_FALSE(fs::exists(restored));
    release(key);
    CHECK_FALSE(fs::exists(moved));
}
#endif

TEST_CASE("equal mesh revisions share storage until the last document closes") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() {
            release_doc("shared_A");
            release_doc("shared_B");
        }
    } cleanup;
    uint64_t budget = UINT64_MAX;
    SUBCASE("desktop default") {}
    SUBCASE("file fallback") { budget = 0; }
    const auto send = [budget](const char* id, int revision, const char* name) {
        auto packet = std::make_shared<const std::vector<uint8_t>>(named_mesh(name));
        return publish_shared(key_for(id, revision), std::move(packet), budget);
    };
    const auto uri = send("shared_A", 1, "Shared");
    REQUIRE_FALSE(uri.empty());
    if (!budget) CHECK_FALSE(is_shm_uri(uri));
    CHECK(send("shared_A", 2, "Shared") == uri);
    CHECK(send("shared_B", 1, "Shared") == uri);
    // Replace the first publisher in place, then age out that revision.
    const auto changed = send("shared_A", 1, "Edited");
    REQUIRE(changed != uri);
    CHECK(mapped_body_name(changed) == "Edited");
    CHECK(mapped_body_name(uri) == "Shared");
    release_older_than("shared_A", 2);
    release_doc("shared_A");
    CHECK(mapped_body_name(uri) == "Shared");
    release_doc("shared_B");
    Mapping unused;
    std::string err;
    CHECK_FALSE(map(uri, unused, err));
    CHECK_FALSE(map(changed, unused, err));
}

TEST_CASE("mesh sharing requires a full match and accounts for distinct mappings") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() { release_doc("large_assembly"); }
    } cleanup;
    std::vector<uint8_t> packet(64000, 7);
    const auto limit = packet.size() + 8;
    const auto send = [&](int rev, uint8_t middle) {
        packet[32000] = middle;
        return publish_shared(key_for("large_assembly", rev),
                              std::make_shared<const std::vector<uint8_t>>(packet), limit);
    };
    const auto a = send(1, 4);
    REQUIRE_FALSE(a.empty());
    CHECK(send(2, 4) == a);
    const auto b = send(3, 5);  // same size, prefix and suffix
    REQUIRE_FALSE(b.empty());
    CHECK(a != b);
    if (is_shm_uri(a)) CHECK_FALSE(is_shm_uri(b));
    Mapping reader;
    std::string err;
    REQUIRE(map(a, reader, err));
    REQUIRE(reader.size == packet.size());
    CHECK(reader.data[32000] == 4);
    REQUIRE(map(b, reader, err));
    REQUIRE(reader.size == packet.size());
    CHECK(reader.data[32000] == 5);
    release_older_than("large_assembly", 3);
    const auto c = send(4, 6);
    if (is_shm_uri(a)) CHECK(is_shm_uri(c));
}

TEST_CASE("an assembly can publish ranges borrowed from a live reader") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() { release_doc("range_test"); }
    } cleanup;
    uint64_t budget = 8 * 1024 * 1024;
    SUBCASE("shared memory when available") {}
    SUBCASE("file fallback") { budget = 0; }

    const auto first_key = key_for("range_test", 1);
    const auto next_key = key_for("range_test", 2);
    std::vector<uint8_t> packet(2 * 1024 * 1024, 5);
    packet.front() = 10;
    packet.back() = 7;
    const auto uri = publish_shared(first_key,
        std::make_shared<const std::vector<uint8_t>>(packet), budget);
    REQUIRE_FALSE(uri.empty());
    if (!budget) CHECK_FALSE(is_shm_uri(uri));
    std::string error;
    Mapping prior;
    REQUIRE_MESSAGE(map(uri, prior, error), error);
    REQUIRE(prior.size == packet.size());
    const auto offset = prior.size / 2;
    const uint8_t replacement = 99;
    const std::vector<ByteRange> parts{
        {prior.data, 12}, {nullptr, 0}, {prior.data + 12, offset - 12},
        {&replacement, 1}, {prior.data + offset + 1, prior.size - offset - 1}};
    auto split = parts;
    split[3].data = prior.data + offset;
    CHECK(publish_ranges(next_key, split, budget) == uri);
    release(first_key);
    const auto next = publish_ranges(next_key, parts, budget);
    REQUIRE_FALSE(next.empty());
    CHECK(next != uri);
    CHECK(prior.data[offset] == 5);
    packet[offset] = replacement;
    Mapping changed;
    REQUIRE_MESSAGE(map(next, changed, error), error);
    REQUIRE(changed.size == packet.size());
    CHECK(std::memcmp(changed.data, packet.data(), packet.size()) == 0);
    CHECK(publish_shared(first_key, std::make_shared<const std::vector<uint8_t>>(packet), budget) == next);
    CHECK(publish_ranges(next_key, {}, budget).empty());
    CHECK(publish_ranges(next_key, {{nullptr, 1}}, budget).empty());
    const auto too_many = std::numeric_limits<std::size_t>::max() - 8;
    CHECK(publish_ranges(next_key, {{prior.data, too_many}, {prior.data, 1}}, budget).empty());
    release_doc("range_test");
    CHECK(std::memcmp(changed.data, packet.data(), packet.size()) == 0);
    CHECK(prior.data[offset] == 5);
    unmap(prior);
    unmap(changed);
    for (const auto& path : {uri, next})
        if (!is_shm_uri(path)) CHECK_FALSE(std::filesystem::exists(std::filesystem::u8path(path)));
}

TEST_CASE("a truncated file cannot supply chunks to a later assembly display") {
    using namespace chudware::aicm_handoff;
    const auto key = key_for("short_packet", 1);
    struct Cleanup {
        std::string key;
        ~Cleanup() { release(key); }
    } cleanup{key};
    std::vector<uint8_t> packet(2 * 1024 * 1024, 11);
    SUBCASE("large file") {}
    SUBCASE("small file") { packet.resize(1024); }
    const std::vector<ByteRange> ranges{{packet.data(), 12}, {packet.data() + 12, packet.size() - 12}};
    const auto uri = publish_ranges(key, ranges, 0);
    REQUIRE_FALSE(uri.empty());
    REQUIRE_FALSE(is_shm_uri(uri));
    const auto file = std::filesystem::u8path(uri);
    std::filesystem::resize_file(file, 12);
    std::string error;
    Mapping reader;
    CHECK_FALSE(map(uri, reader, error));
    CHECK(reader.data == nullptr);
    const auto repaired = publish_ranges(key, ranges, 0);
    REQUIRE_FALSE(repaired.empty());
    REQUIRE(repaired != uri);
    CHECK_FALSE(std::filesystem::exists(file));
    REQUIRE_MESSAGE(map(repaired, reader, error), error);
    REQUIRE(reader.size == packet.size());
    CHECK(std::memcmp(reader.data, packet.data(), packet.size()) == 0);
}

TEST_CASE("reactivating a spilled mesh checks its own file after a different packet was published") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() { release_doc("spilled"); }
    } cleanup;
    const auto key = key_for("spilled", 1);
    auto bytes = std::make_shared<const std::vector<uint8_t>>(40000, 7);
    const auto uri = publish_shared(key, bytes, 0);
    REQUIRE_FALSE(uri.empty());
    REQUIRE_FALSE(is_shm_uri(uri));

    // A different packet with the same size and end samples evicts the hint.
    std::vector<uint8_t> changed(*bytes);
    changed[20000] = 9;
    const auto other = publish_shared(key_for("spilled", 2),
        std::make_shared<const std::vector<uint8_t>>(changed), 0);
    REQUIRE_FALSE(other.empty());
    CHECK(other != uri);
    CHECK(publish_shared(key, bytes, 0) == uri);
    const auto path = std::filesystem::u8path(uri);
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.write(reinterpret_cast<const char*>(changed.data()), changed.size()).good());
    }
    const auto repaired = publish_shared(key, bytes, 0);
    REQUIRE_FALSE(repaired.empty());
    CHECK(repaired != uri);
    CHECK_FALSE(std::filesystem::exists(path));
    bytes.reset();
    Mapping reader;
    std::string err;
    REQUIRE_MESSAGE(map(repaired, reader, err), err);
    REQUIRE(reader.size == changed.size());
    CHECK(reader.data[20000] == 7);
}

TEST_CASE("transient packets remain readable after their producer drops its heap buffer") {
    using namespace chudware::aicm_handoff;
    const std::string key = "test_aicm_transient";
    auto packet = std::make_shared<const std::vector<uint8_t>>(named_mesh("Overlay"));
    std::weak_ptr<const std::vector<uint8_t>> producer = packet;
    const auto uri = publish_shared(key, std::move(packet));
    REQUIRE_FALSE(uri.empty());
    CHECK(producer.expired());
    CHECK(mapped_body_name(uri) == "Overlay");
    release(key);
    CHECK(producer.expired());
}

TEST_CASE("mapped mesh survives replacement and release of its publication") {
    using namespace chudware::aicm_handoff;
    const std::string key = "test_aicm_retained_reader";
    const auto original = aicm::write_aicm({tiny_body()});
    auto replacement_body = tiny_body();
    replacement_body.name = "Replacement";
    const auto replacement = aicm::write_aicm({replacement_body});
    struct Reader {
        Mapping mapping;
        ~Reader() { unmap(mapping); }
    } old_reader, new_reader;
    struct Cleanup {
        std::string key;
        ~Cleanup() { release(key); }
    } cleanup{key};
    std::string error;
    SUBCASE("producer retains the packet") {
        REQUIRE(map(publish(key, original), old_reader.mapping, error));
        REQUIRE(map(publish(key, replacement), new_reader.mapping, error));
    }
    SUBCASE("readers use the backing objects after producer buffers expire") {
        auto send = [&](const std::vector<uint8_t>& packet) {
            return publish_shared(key, std::make_shared<const std::vector<uint8_t>>(packet));
        };
        REQUIRE_MESSAGE(map(send(original), old_reader.mapping, error), error);
        REQUIRE_MESSAGE(map(send(replacement), new_reader.mapping, error), error);
    }
    release(key);
    render::DocMesh old_mesh, new_mesh;
    REQUIRE(render::parseAicm(old_reader.mapping.data, old_reader.mapping.size, old_mesh, error));
    REQUIRE(render::parseAicm(new_reader.mapping.data, new_reader.mapping.size, new_mesh, error));
    REQUIRE(old_mesh.bodies.size() == 1);
    REQUIRE(new_mesh.bodies.size() == 1);
    CHECK(old_mesh.bodies[0].name == "Tiny");
    CHECK(new_mesh.bodies[0].name == "Replacement");
}

TEST_CASE("mesh readers release pinned storage on scope exit and reuse") {
    using namespace chudware::aicm_handoff;
    const auto key = key_for("test_mapping_lifetime", 1);
    std::weak_ptr<const std::vector<uint8_t>> retained;
    {
        Mapping reader;
        std::string error;
        auto bytes = std::make_shared<const std::vector<uint8_t>>(aicm::write_aicm({tiny_body()}));
        retained = bytes;
        REQUIRE(map(publish_shared(key, bytes), reader, error));
        release(key);
        bytes.reset();
        CHECK_FALSE(retained.expired());
        SUBCASE("failed remap") {
            CHECK_FALSE(map("", reader, error));
            CHECK(retained.expired());
            CHECK(reader.data == nullptr);
            CHECK(reader.size == 0);
        }
        SUBCASE("automatic release") {}
    }
    CHECK(retained.expired());
}

TEST_CASE("older simulation overlays remain readable when the mapping budget fills") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() { release_all(); }
    } cleanup;
    const auto packet = named_mesh("First");
    const auto limit = packet.size() + 8;
    const auto first = publish_study(packet, limit);
    REQUIRE_FALSE(first.empty());
    CHECK(publish_study(packet, limit) == first);
    const auto second = publish_study(named_mesh("Later"), limit);
    REQUIRE_FALSE(second.empty());
    CHECK_FALSE(is_shm_uri(second));
    CHECK(publish_study(named_mesh("Later"), limit) == second);
    CHECK(mapped_body_name(first) == "First");
    CHECK(mapped_body_name(second) == "Later");
    {
        const auto damaged = named_mesh("Other");
        std::ofstream out(std::filesystem::u8path(second), std::ios::binary | std::ios::trunc);
        REQUIRE(out.write(reinterpret_cast<const char*>(damaged.data()), damaged.size()).good());
    }
    const auto repaired = publish_study(named_mesh("Later"), limit);
    REQUIRE_FALSE(repaired.empty());
    CHECK(repaired != second);
    CHECK(mapped_body_name(repaired) == "Later");
    CHECK(publish_study(named_mesh("Later"), limit) == repaired);
    release_all();
    CHECK_FALSE(std::filesystem::exists(std::filesystem::u8path(second)));
    const auto third = publish_study(packet, limit);
    if (is_shm_uri(first)) CHECK(is_shm_uri(third));
    CHECK(mapped_body_name(third) == "First");

    if (is_shm_uri(third)) {
        std::string last;
        for (int i = 1; i <= 32; ++i) {
            last = publish_study(named_mesh(("Mode" + std::to_string(i)).c_str()), 1024 * 1024);
            REQUIRE_FALSE(last.empty());
        }
        CHECK_FALSE(is_shm_uri(last));
        CHECK(mapped_body_name(last) == "Mode32");
        CHECK(mapped_body_name(third) == "First");
    }
}

TEST_CASE("processes publishing one key keep isolated objects across replacement and exit") {
    using namespace chudware::aicm_handoff;
    struct Cleanup {
        ~Cleanup() { release(kCrossProcessKey); }
    } cleanup;
    const std::string parent_uri = publish(kCrossProcessKey, named_mesh("Parent"));
    REQUIRE(is_shm_uri(parent_uri));

    std::random_device entropy;
    const auto gates = std::filesystem::temp_directory_path() /
                       ("chudware_test_aicm_" + std::to_string(entropy()) + "_" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directories(gates));
    REQUIRE(chudware::test::setEnvironment(kGateEnv, gates.string().c_str()) == 0);
    REQUIRE(chudware::test::setEnvironment(kParentUriEnv, parent_uri.c_str()) == 0);
    // Always let the publisher run to completion and reap it, even when a check below fails.
    struct Publisher {
        FILE* stream;
        std::filesystem::path gates;
        int finish() {
            if (!stream) return -1;
            open_gate(gates / "republish");
            open_gate(gates / "republish-unheld");
            open_gate(gates / "exit");
            const int status = chudware::test::closePipe(stream);
            stream = nullptr;
            return status;
        }
        ~Publisher() {
            finish();
            std::error_code ec;
            std::filesystem::remove_all(gates, ec);
        }
    } publisher{spawn_self(kPublisherFlag), gates};
    REQUIRE(publisher.stream != nullptr);

    // Same key, two live processes: two objects, each holding its own publisher's mesh.
    const std::string child_uri = read_tagged(publisher.stream, "uri");
    REQUIRE(is_shm_uri(child_uri));
    CHECK(child_uri != parent_uri);
    CHECK(mapped_body_name(child_uri) == "Child");

    // A reader holds the child's object while the child republishes the key.
    // The held view keeps the original bytes and the new URI names a fresh object.
    struct Held {
        Mapping mapping;
        ~Held() { unmap(mapping); }
    } held;
    std::string err;
    REQUIRE(map(child_uri, held.mapping, err));
    open_gate(gates / "republish");
    const std::string replacement_uri = read_tagged(publisher.stream, "uri");
    CHECK(replacement_uri != child_uri);
    CHECK(read_tagged(publisher.stream, "parent") == "Parent");
    CHECK(mapped_body_name(replacement_uri) == "ChildV2");
    render::DocMesh held_mesh;
    REQUIRE(render::parseAicm(held.mapping.data, held.mapping.size, held_mesh, err));
    REQUIRE(held_mesh.bodies.size() == 1);
    CHECK(held_mesh.bodies[0].name == "Child");
    unmap(held.mapping);

    // Republish with no active readers and verify cleanup at exit.
    open_gate(gates / "republish-unheld");
    const std::string unheld_uri = read_tagged(publisher.stream, "uri");
    CHECK(is_shm_uri(unheld_uri));
    CHECK(mapped_body_name(unheld_uri) == "ChildV3");
    if (replacement_uri != unheld_uri) CHECK(is_error(mapped_body_name(replacement_uri)));

    // The child's exit releases everything it published and nothing of the parent's.
    CHECK(publisher.finish() == 0);
    CHECK(is_error(mapped_body_name(child_uri)));
    CHECK(is_error(mapped_body_name(replacement_uri)));
    CHECK(is_error(mapped_body_name(unheld_uri)));
    FILE* reader = spawn_self(kReaderFlag);
    REQUIRE(reader != nullptr);
    CHECK(read_tagged(reader, "name") == "Parent");
    CHECK(chudware::test::closePipe(reader) == 0);
}

#if defined(__linux__)
TEST_CASE("the next publisher removes what a killed one left and nothing a live one holds") {
    using namespace chudware::aicm_handoff;
    struct Object {
        std::string name;
        int fd;
        explicit Object(std::string object)
            : name(std::move(object)), fd(shm_open(name.c_str(), O_CREAT | O_RDWR, 0600)) {}
        ~Object() {
            if (fd >= 0) ::close(fd);
            shm_unlink(name.c_str());
        }
        bool exists() const { return ::access(("/dev/shm" + name).c_str(), F_OK) == 0; }
    };
    const auto publish_elsewhere = [](const char* flag) {
        FILE* stream = spawn_self(flag);
        REQUIRE(stream != nullptr);
        const std::string uri = read_tagged(stream, "uri");
        chudware::test::closePipe(stream);
        return uri;
    };
    struct Cleanup {
        ~Cleanup() { release(kCrossProcessKey); }
    } cleanup;
    const std::string own = publish(kCrossProcessKey, named_mesh("Parent"));
    REQUIRE(is_shm_uri(own));

    const std::string left = publish_elsewhere(kKilledFlag);
    REQUIRE(is_shm_uri(left));
    CHECK(mapped_body_name(left) == "Killed");
    // Ids above the kernel's limit: no such process here, as for one in another container.
    Object locked_owner("/chudware_p999999999_owner"), locked("/chudware_p999999999_packet_0");
    Object unowned("/chudware_p999999998_packet_0");
    REQUIRE(::flock(locked_owner.fd, LOCK_SH | LOCK_NB) == 0);
    Mapping reader;
    std::string err;
    REQUIRE(map(left, reader, err));

    const std::string once = publish_elsewhere(kPublishOnceFlag);
    REQUIRE(is_shm_uri(once));
    CHECK(is_error(mapped_body_name(once)));  // its own normal exit
    CHECK(is_error(mapped_body_name(left)));
    const std::string scope = left.substr(std::strlen("aicm-shm://"),
                                          left.find("_packet_") - std::strlen("aicm-shm://"));
    CHECK(::access(("/dev/shm" + scope + "_owner").c_str(), F_OK) != 0);
    render::DocMesh mesh;
    REQUIRE(render::parseAicm(reader.data, reader.size, mesh, err));
    CHECK(mesh.bodies.at(0).name == "Killed");
    unmap(reader);
    CHECK(mapped_body_name(own) == "Parent");
    CHECK(locked.exists());
    CHECK(unowned.exists());

    REQUIRE(::flock(locked_owner.fd, LOCK_UN) == 0);
    publish_elsewhere(kPublishOnceFlag);
    CHECK_FALSE(locked.exists());
    CHECK_FALSE(locked_owner.exists());
    CHECK(unowned.exists());
}
#endif

int main(int argc, char** argv) {
    executable_path = argc > 0 ? argv[0] : "";
#if defined(__linux__)
    if (argc == 2 && (std::string_view(argv[1]) == kPublishOnceFlag ||
                      std::string_view(argv[1]) == kKilledFlag)) {
        const bool killed = std::string_view(argv[1]) == kKilledFlag;
        std::printf("uri %s\n", chudware::aicm_handoff::publish(
                                    kCrossProcessKey, named_mesh(killed ? "Killed" : "Once")).c_str());
        std::fflush(stdout);
        if (killed) std::raise(SIGKILL);
        return 0;
    }
#endif
    if (argc == 2 && std::string_view(argv[1]) == kPublisherFlag) return run_handoff_publisher();
    if (argc == 2 && std::string_view(argv[1]) == kReaderFlag) {
        const char* uri = std::getenv(kParentUriEnv);
        if (!uri) return 2;
        std::printf("name %s\n", mapped_body_name(uri).c_str());
        return 0;
    }
    doctest::Context context(argc, argv);
    return context.run();
}
