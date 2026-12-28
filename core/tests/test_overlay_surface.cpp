// Unit tests for the FEA boundary-surface extractor (chudware::sim::fea_surface_body).
//
// Result plots (stress colormap + deformed shape) must render on the FEA mesh
// BOUNDARY surface — which has nodes all along the part — not the CAD body's OCCT
// tessellation (a flat box face is only its 8 corners, so a bent beam renders as a
// straight tilt). This pins the boundary-face extraction, winding (outward normals),
// tet10 mid-edge subdivision, and the surf_to_vol compaction the overlays index
// fields through.
//
// OCCT-free / gmsh-free: we build a structured box-beam tet mesh in code (the same
// Freudenthal split helper used by test_tet10.cpp), so no STEP/mesher is needed.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "sim/overlay.h"
#include "util/aicm_handoff.h"

using chudware::sim::fea_surface_body;
using chudware::sim::FeaSurface;

namespace {

// ── Structured box tet mesh (mirrors test_tet10.cpp's BoxMesh helpers) ─────────
struct BoxMesh {
    std::vector<double> points;  // n*3 flat
    std::vector<int> tets;       // m*K flat
    int nodes_per_elem = 4;
    int nx = 0, ny = 0, nz = 0;
    double Lx = 0, Ly = 0, Lz = 0;
};

BoxMesh make_box_tet4(int nx, int ny, int nz, double Lx, double Ly, double Lz) {
    BoxMesh m;
    m.nx = nx; m.ny = ny; m.nz = nz; m.Lx = Lx; m.Ly = Ly; m.Lz = Lz;
    m.nodes_per_elem = 4;
    const int NX = nx + 1, NY = ny + 1, NZ = nz + 1;
    auto gid = [&](int i, int j, int k) { return (k * NY + j) * NX + i; };
    m.points.resize(static_cast<size_t>(NX) * NY * NZ * 3);
    for (int k = 0; k < NZ; ++k)
        for (int j = 0; j < NY; ++j)
            for (int i = 0; i < NX; ++i) {
                const int id = gid(i, j, k);
                m.points[id * 3 + 0] = Lx * i / nx;
                m.points[id * 3 + 1] = Ly * j / ny;
                m.points[id * 3 + 2] = Lz * k / nz;
            }
    static const int TET[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                  {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    for (int k = 0; k < nz; ++k)
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                const int c[8] = {gid(i, j, k),         gid(i + 1, j, k),
                                  gid(i + 1, j + 1, k), gid(i, j + 1, k),
                                  gid(i, j, k + 1),     gid(i + 1, j, k + 1),
                                  gid(i + 1, j + 1, k + 1), gid(i, j + 1, k + 1)};
                for (auto& tt : TET)
                    for (int v = 0; v < 4; ++v) m.tets.push_back(c[tt[v]]);
            }
    return m;
}

BoxMesh promote_to_tet10(const BoxMesh& m4) {
    BoxMesh m = m4;
    m.nodes_per_elem = 10;
    m.tets.clear();
    std::map<std::pair<int, int>, int> edge_mid;
    auto mid_node = [&](int a, int b) {
        auto key = std::make_pair(std::min(a, b), std::max(a, b));
        auto it = edge_mid.find(key);
        if (it != edge_mid.end()) return it->second;
        const int id = static_cast<int>(m.points.size() / 3);
        for (int c = 0; c < 3; ++c)
            m.points.push_back(0.5 * (m4.points[a * 3 + c] + m4.points[b * 3 + c]));
        edge_mid[key] = id;
        return id;
    };
    static const int EDGES[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    const int n4 = static_cast<int>(m4.tets.size() / 4);
    for (int e = 0; e < n4; ++e) {
        const int* t = &m4.tets[e * 4];
        for (int v = 0; v < 4; ++v) m.tets.push_back(t[v]);
        for (auto& ed : EDGES) m.tets.push_back(mid_node(t[ed[0]], t[ed[1]]));
    }
    return m;
}

// All boundary tet-faces (sorted global corner-id triples that occur in exactly one
// tet) of a tet4/tet10 corner connectivity — the reference set the extractor must hit.
std::set<std::array<int, 3>> boundary_face_keys(const BoxMesh& m) {
    static const int FACE[4][3] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
    const int stride = m.nodes_per_elem;
    const int nt = static_cast<int>(m.tets.size() / stride);
    std::map<std::array<int, 3>, int> cnt;
    for (int e = 0; e < nt; ++e) {
        const int* t = &m.tets[e * stride];
        for (auto& f : FACE) {
            std::array<int, 3> key = {t[f[0]], t[f[1]], t[f[2]]};
            std::sort(key.begin(), key.end());
            ++cnt[key];
        }
    }
    std::set<std::array<int, 3>> b;
    for (auto& kv : cnt)
        if (kv.second == 1) b.insert(kv.first);
    return b;
}

// The set of corner-node ids that lie on at least one boundary face.
std::set<int> boundary_corner_nodes(const BoxMesh& m) {
    std::set<int> s;
    for (const auto& key : boundary_face_keys(m))
        for (int g : key) s.insert(g);
    return s;
}

double mesh_centroid(const std::vector<float>& pos, double c[3]) {
    const size_t nv = pos.size() / 3;
    c[0] = c[1] = c[2] = 0.0;
    for (size_t i = 0; i < nv; ++i)
        for (int k = 0; k < 3; ++k) c[k] += pos[i * 3 + k];
    if (nv) { c[0] /= nv; c[1] /= nv; c[2] /= nv; }
    return static_cast<double>(nv);
}

uint16_t u16le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t u32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t u64le(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= static_cast<uint64_t>(p[i]) << (8 * i);
    return value;
}

float f32le(const uint8_t* p) {
    const uint32_t bits = u32le(p);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct ScalarWire {
    float min = 0.0f;
    float max = 0.0f;
    std::vector<float> values;
};

struct HandoffCleanup {
    ~HandoffCleanup() { chudware::aicm_handoff::release_all(); }
};

bool read_scalar_wire(const std::string& uri, const std::string& wanted,
                      ScalarWire& scalar) {
    chudware::aicm_handoff::Mapping mapping;
    std::string err;
    if (!chudware::aicm_handoff::map(uri, mapping, err)) return false;
    const uint8_t* data = mapping.data;
    const size_t size = mapping.size;
    bool found = false;
    if (size >= 12 && std::memcmp(data, "AICM", 4) == 0) {
        const uint32_t chunks = u32le(data + 8);
        size_t off = 12;
        for (uint32_t i = 0; i < chunks && off <= size; ++i) {
            if (size - off < 12) break;
            const uint8_t* tag = data + off;
            const uint64_t payload_size = u64le(data + off + 4);
            off += 12;
            if (payload_size > size - off) break;
            const uint8_t* payload = data + off;
            if (std::memcmp(tag, "SCLR", 4) == 0 && payload_size >= 18) {
                const uint16_t name_size = u16le(payload + 4);
                const size_t metadata = 4 + 2 + static_cast<size_t>(name_size) + 4 + 4 + 4;
                if (metadata <= payload_size) {
                    const std::string name(reinterpret_cast<const char*>(payload + 6),
                                           name_size);
                    const uint8_t* range = payload + 6 + name_size;
                    const uint32_t count = u32le(range + 8);
                    if (count <= (payload_size - metadata) / 4 && name == wanted) {
                        scalar.min = f32le(range);
                        scalar.max = f32le(range + 4);
                        scalar.values.resize(count);
                        const uint8_t* values = range + 12;
                        for (uint32_t j = 0; j < count; ++j)
                            scalar.values[j] = f32le(values + static_cast<size_t>(j) * 4);
                        found = true;
                        break;
                    }
                }
            }
            off += static_cast<size_t>(payload_size);
        }
    }
    chudware::aicm_handoff::unmap(mapping);
    return found;
}

// The k-th DISP chunk of an overlay, or the k-th of another tag with the same payload.
std::vector<float> read_shape_wire(const std::string& uri, int k, const char* tag = "DISP") {
    chudware::aicm_handoff::Mapping mapping;
    std::string err;
    std::vector<float> out;
    if (!chudware::aicm_handoff::map(uri, mapping, err)) return out;
    for (size_t off = 12; off + 12 <= mapping.size;) {
        const uint8_t* p = mapping.data + off + 12;
        const uint64_t size = u64le(mapping.data + off + 4);
        if (std::memcmp(mapping.data + off, tag, 4) == 0 && k-- == 0) {
            out.resize(static_cast<size_t>(u32le(p + 8)) * 3);
            for (size_t i = 0; i < out.size(); ++i) out[i] = f32le(p + 12 + i * 4);
            break;
        }
        off += 12 + static_cast<size_t>(size);
    }
    chudware::aicm_handoff::unmap(mapping);
    return out;
}

double length_of(const FeaSurface& fs, const std::vector<uint32_t>& pairs) {
    double sum = 0.0;
    for (size_t i = 0; i + 1 < pairs.size(); i += 2) {
        const float *a = &fs.body.pos[pairs[i] * 3], *b = &fs.body.pos[pairs[i + 1] * 3];
        sum += std::hypot(double(a[0]) - b[0], std::hypot(double(a[1]) - b[1], double(a[2]) - b[2]));
    }
    return sum;
}

}  // namespace

TEST_CASE("result surface: a box is shaded flat to its edges and outlined by its 12 edges") {
    const BoxMesh m4 = make_box_tet4(4, 3, 2, 4.0, 3.0, 2.0);
    for (const BoxMesh& m : {m4, promote_to_tet10(m4)}) {
        const FeaSurface fs = fea_surface_body(m.points, m.tets, m.nodes_per_elem);
        // Every triangle corner has the normal of its own box side, also at the edges.
        for (size_t t = 0; t < fs.body.idx.size(); t += 3) {
            const float *a = &fs.body.pos[fs.body.idx[t] * 3], *b = &fs.body.pos[fs.body.idx[t + 1] * 3],
                        *c = &fs.body.pos[fs.body.idx[t + 2] * 3];
            const double lim[3] = {4, 3, 2};
            double side[3] = {0, 0, 0};
            for (int k = 0; k < 3; ++k)
                if (a[k] == b[k] && b[k] == c[k]) side[k] = a[k] == 0 ? -1 : (a[k] == lim[k] ? 1 : 0);
            for (int v = 0; v < 3; ++v)
                for (int k = 0; k < 3; ++k)
                    CHECK(fs.body.nrm[fs.body.idx[t + v] * 3 + k] == doctest::Approx(side[k]));
        }
        CHECK(length_of(fs, fs.outline) == doctest::Approx(4 * (4 + 3 + 2)));
        // Element edges: each unit square of the surface has 4 shared sides and one diagonal.
        const double squares = 2 * (4 * 3 + 4 * 2 + 3 * 2);
        CHECK(length_of(fs, fs.elements) == doctest::Approx(squares * (2 + std::sqrt(2.0))));
    }
}

TEST_CASE("result surface: a curved face stays smooth and its rims stay sharp") {
    // A quarter ring: radius 10..12, 24 elements around (3.75 degrees each), height 2.
    BoxMesh m = make_box_tet4(24, 2, 2, 1.0, 2.0, 2.0);
    const double quarter = std::acos(0.0);
    for (size_t i = 0; i < m.points.size(); i += 3) {
        const double r = 10 + m.points[i + 1], a = m.points[i] * quarter;
        m.points[i] = r * std::sin(a);
        m.points[i + 1] = r * std::cos(a);
    }
    const FeaSurface fs = fea_surface_body(m.points, m.tets, 4);
    int curved = 0;
    for (size_t v = 0; v < fs.surf_to_vol.size(); ++v) {
        const float *p = &fs.body.pos[v * 3], *n = &fs.body.nrm[v * 3];
        const double r = std::hypot(p[0], p[1]);
        if (std::fabs(n[2]) > 0.5) { CHECK(std::fabs(n[2]) == doctest::Approx(1)); continue; }
        const double radial = (n[0] * p[0] + n[1] * p[1]) / r;
        if (std::fabs(radial) < 0.5) continue;  // the two flat ends
        ++curved;
        CHECK(std::fabs(radial) > std::cos(2.0 * quarter / 90));  // within 2 degrees of the true normal
    }
    CHECK(curved == 2 * 25 * 3);
    const double chord = 48 * std::sin(quarter / 48);
    CHECK(length_of(fs, fs.outline) == doctest::Approx(2 * chord * (10 + 12) + 4 * 2 + 4 * 2));
}

TEST_CASE("thermal overlay: a linear temperature is exact at every drawn vertex") {
    const BoxMesh m = promote_to_tet10(make_box_tet4(3, 2, 2, 3.0, 2.0, 2.0));
    const auto at = [](const float* p) { return 20.0 + 3.0 * p[0] - 2.0 * p[1] + p[2]; };
    std::vector<double> temperature, peak;
    for (size_t i = 0; i < m.points.size(); i += 3) {
        const float p[3] = {float(m.points[i]), float(m.points[i + 1]), float(m.points[i + 2])};
        temperature.push_back(at(p));
        peak.push_back(at(p) + 5.0);
    }
    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::thermal_overlay(m.points, m.tets, 10, temperature, peak, why);
    REQUIRE_FALSE(uri.empty());
    CHECK(why == "");
    const FeaSurface fs = fea_surface_body(m.points, m.tets, 10);
    ScalarWire now, high;
    REQUIRE(read_scalar_wire(uri, "temperature", now));
    REQUIRE(read_scalar_wire(uri, "temperature_peak", high));
    REQUIRE(now.values.size() == fs.surf_to_vol.size());
    for (size_t v = 0; v < now.values.size(); ++v) {
        CHECK(now.values[v] == doctest::Approx(at(&fs.body.pos[v * 3])));
        CHECK(high.values[v] == doctest::Approx(at(&fs.body.pos[v * 3]) + 5.0));
    }
    CHECK(now.min == doctest::Approx(20 - 4));
    CHECK(now.max == doctest::Approx(20 + 9 + 2));
    CHECK(chudware::sim::thermal_overlay(m.points, m.tets, 10, {1.0}, {}, why).empty());

    // The states of a transient run, each named by its time.
    std::vector<double> start(temperature.size(), 20.0);
    const std::string played = chudware::sim::thermal_overlay(
        m.points, m.tets, 10, temperature, peak, why, {{0.0, start}, {2.5, temperature}});
    ScalarWire first, last;
    REQUIRE(read_scalar_wire(played, "temperature@0", first));
    REQUIRE(read_scalar_wire(played, "temperature@2.5", last));
    CHECK(first.values == std::vector<float>(fs.surf_to_vol.size(), 20.0f));
    CHECK(last.values == now.values);
}

TEST_CASE("result plots keep a peak in the middle of a flat face and the true safety factor") {
    // Stress peaks at the centre of the top face; the box's own corners all read 2 MPa.
    const BoxMesh m = promote_to_tet10(make_box_tet4(4, 4, 1, 4.0, 4.0, 1.0));
    const size_t n = m.points.size() / 3;
    std::vector<double> peak(n);
    for (size_t i = 0; i < n; ++i) {
        const double dx = m.points[3*i] - 2.0, dy = m.points[3*i+1] - 2.0;
        peak[i] = 2.0 + 98.0 * std::max(0.0, 1.0 - dx*dx/4.0) * std::max(0.0, 1.0 - dy*dy/4.0) *
                            m.points[3*i+2];
    }
    HandoffCleanup cleanup;
    std::string why;
    auto drawnMax = [&](const std::string& uri, const char* field) {
        ScalarWire wire;
        REQUIRE(read_scalar_wire(uri, field, wire));
        return *std::max_element(wire.values.begin(), wire.values.end());
    };
    const std::string fea = chudware::sim::static_overlay(
        "", m.points, m.tets, 10, peak, std::vector<double>(n, 0.0), std::vector<double>(3 * n, 0.0),
        {}, {}, {}, {200.0}, nlohmann::json::object(), why);
    CHECK(drawnMax(fea, "von_mises") == 100.0f);
    CHECK(drawnMax(fea, "fos") == 100.0f);  // 200 / 2, not a cap
    CHECK(drawnMax(chudware::sim::thermal_overlay(m.points, m.tets, 10, peak, {}, why),
                   "temperature") == 100.0f);
    CHECK(drawnMax(chudware::sim::fatigue_overlay("", m.points, m.tets, 10, peak, peak, peak, why),
                   "fatigue_fos") == 100.0f);
}

TEST_CASE("safety factor plot uses the yield strength of each body") {
    // Two separate tets at 100 MPa: body 0 yields at 400, body 1 at 200.
    std::vector<double> points = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (int i = 0; i < 12; ++i) points.push_back(points[static_cast<size_t>(i)] + (i % 3 == 0 ? 5.0 : 0.0));
    const std::vector<int> tets = {0, 1, 2, 3, 4, 5, 6, 7};
    const nlohmann::json result = {{"material_id", {0, 1}}, {"material_yield_mpa", {400.0, 200.0}}};
    const auto yield = chudware::sim::node_yield_mpa(result, tets, 4, 8, 250.0);
    CHECK(yield == std::vector<double>{400, 400, 400, 400, 200, 200, 200, 200});
    // A node shared by two materials (metal softened beside a weld) takes the weaker one.
    CHECK(chudware::sim::node_yield_mpa(result, {0, 1, 2, 3, 3, 1, 2, 4}, 4, 5, 250.0) ==
          std::vector<double>{400, 200, 200, 200, 200});
    CHECK(chudware::sim::node_yield_mpa(nlohmann::json::object(), tets, 4, 8, 250.0) ==
          std::vector<double>{250});
    // A honeycomb core has strengths along its directions and no yield strength.
    const nlohmann::json core = {{"material_id", {0, 1}}, {"material_yield_mpa", {400.0, nullptr}}};
    CHECK(chudware::sim::node_yield_mpa(core, tets, 4, 8, 250.0) ==
          std::vector<double>{400, 400, 400, 400, 250, 250, 250, 250});
    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::static_overlay(
        "", points, tets, 4, std::vector<double>(8, 100.0), std::vector<double>(8, 0.0),
        std::vector<double>(24, 0.0), {}, {}, {}, yield, nlohmann::json::object(), why);
    ScalarWire fos;
    REQUIRE(read_scalar_wire(uri, "fos", fos));
    const FeaSurface fs = fea_surface_body(points, tets, 4);
    for (size_t v = 0; v < fos.values.size(); ++v)
        CHECK(fos.values[v] == doctest::Approx(fs.surf_to_vol[v] < 4 ? 4.0 : 2.0));
    const std::string judged_apart = chudware::sim::static_overlay(
        "", points, tets, 4, std::vector<double>(8, 100.0), std::vector<double>(8, 0.0),
        std::vector<double>(24, 0.0), {}, {}, {}, chudware::sim::node_yield_mpa(core, tets, 4, 8, 250.0),
        {{"min_fos", 4.0}, {"directional_fos", 2.0}, {"fos_by_direction", true}}, why);
    ScalarWire none, stress;
    CHECK(read_scalar_wire(judged_apart, "von_mises", stress));
    CHECK_FALSE(read_scalar_wire(judged_apart, "fos", none));
}

TEST_CASE("a weak body bonded to a strong one does not lower its safety factor") {
    // Bonded bodies keep their own nodes at the joint, so the seam holds both answers.
    const BoxMesh box = promote_to_tet10(make_box_tet4(2, 2, 1, 2.0, 2.0, 1.0));
    const int n = static_cast<int>(box.points.size() / 3), elems = static_cast<int>(box.tets.size() / 10);
    std::vector<double> points = box.points;
    std::vector<int> tets = box.tets, ids(elems, 0);
    for (int i = 0; i < n; ++i)
        points.insert(points.end(), {box.points[3*i], box.points[3*i+1], box.points[3*i+2] + 1.0});
    for (int node : box.tets) tets.push_back(node + n);
    ids.insert(ids.end(), elems, 1);
    const nlohmann::json result = {{"material_id", ids}, {"material_yield_mpa", {100.0, 500.0}}};
    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::static_overlay("", points, tets, 10,
        std::vector<double>(2 * n, 50.0), std::vector<double>(2 * n, 0.0),
        std::vector<double>(6 * n, 0.0), {}, {}, {},
        chudware::sim::node_yield_mpa(result, tets, 10, 2 * n, 250.0), nlohmann::json::object(), why);
    ScalarWire fos;
    REQUIRE(read_scalar_wire(uri, "fos", fos));
    const auto fs = chudware::sim::fea_surface_body(points, tets, 10);
    REQUIRE(fos.values.size() == fs.surf_to_vol.size());
    int weak_seam = 0, strong_seam = 0;
    for (size_t v = 0; v < fos.values.size(); ++v) {
        const int node = fs.surf_to_vol[v];
        CHECK(fos.values[v] == (node < n ? 2.0f : 10.0f));
        if (std::abs(points[3*node+2] - 1.0) < 1e-12) ++(node < n ? weak_seam : strong_seam);
    }
    CHECK(weak_seam > 0);
    CHECK(strong_seam > 0);
}

TEST_CASE("modal overlay: every mode keeps its own shape and amplitude") {
    const BoxMesh m = promote_to_tet10(make_box_tet4(6, 2, 2, 12.0, 1.0, 1.0));
    const size_t nodes = m.points.size() / 3;
    // Mode 1 is rigid (a step along y), mode 2 pure bending: w = x^2/L^2, u = -2 x z / L^2.
    std::vector<double> shapes;
    for (size_t i = 0; i < nodes; ++i) shapes.insert(shapes.end(), {0.0, 1.0, 0.0});
    const auto bend = [](double x, double z, int k) {
        return k == 0 ? -2 * x * z / 144 : k == 2 ? x * x / 144 : 0.0;
    };
    for (size_t i = 0; i < nodes; ++i)
        for (int k = 0; k < 3; ++k) shapes.push_back(bend(m.points[i * 3], m.points[i * 3 + 2], k));
    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::modal_overlay("", m.points, m.tets, 10, shapes, 0.0, why);
    REQUIRE_FALSE(uri.empty());
    CHECK(why == "");
    const FeaSurface fs = fea_surface_body(m.points, m.tets, 10);
    ScalarWire rigid, bent;
    REQUIRE(read_scalar_wire(uri, "mode_amplitude", rigid));
    REQUIRE(read_scalar_wire(uri, "mode_amplitude_2", bent));
    const auto first = read_shape_wire(uri, 0), second = read_shape_wire(uri, 1);
    REQUIRE(first.size() == fs.body.pos.size());
    REQUIRE(second.size() == fs.body.pos.size());
    CHECK(read_shape_wire(uri, 2).empty());
    CHECK(read_shape_wire(uri, 0, "DSPQ").empty());
    for (size_t v = 0; v < fs.surf_to_vol.size(); ++v) {
        const float* p = &fs.body.pos[v * 3];
        CHECK(rigid.values[v] == 1.0f);
        CHECK(first[v * 3 + 1] == 1.0f);
        const double u = bend(p[0], p[2], 0), w = bend(p[0], p[2], 2);
        CHECK(second[v * 3] == doctest::Approx(u));
        CHECK(second[v * 3 + 2] == doctest::Approx(w));
        CHECK(bent.values[v] == doctest::Approx(std::hypot(u, w) / std::hypot(1.0, 2.0 / 12.0)));
    }
    CHECK(*std::max_element(bent.values.begin(), bent.values.end()) == 1.0f);
    shapes.pop_back();
    CHECK(chudware::sim::modal_overlay("", m.points, m.tets, 10, shapes, 0.0, why).empty());
}

TEST_CASE("modal overlay: the points of a turning part keep both ends of their ellipse, and its longest reach as color") {
    const BoxMesh m = promote_to_tet10(make_box_tet4(6, 2, 2, 12.0, 1.0, 1.0));
    const size_t nodes = m.points.size() / 3;
    std::vector<double> now, later;
    for (size_t i = 0; i < 2 * nodes; ++i) now.insert(now.end(), {0.0, 1.0, 0.0});
    // Mode 1 goes on across it, up to twice as far. Mode 2 goes on along it, so the points run on a line.
    for (size_t i = 0; i < nodes; ++i) later.insert(later.end(), {0.0, 0.0, m.points[i * 3] / 6});
    for (size_t i = 0; i < nodes; ++i) later.insert(later.end(), {0.0, m.points[i * 3] / 12, 0.0});
    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::modal_overlay("", m.points, m.tets, 10, now, 0.0, why, "mode_amplitude", later);
    REQUIRE_FALSE(uri.empty());
    const FeaSurface fs = fea_surface_body(m.points, m.tets, 10);
    ScalarWire across, along;
    REQUIRE(read_scalar_wire(uri, "mode_amplitude", across));
    REQUIRE(read_scalar_wire(uri, "mode_amplitude_2", along));
    const auto first = read_shape_wire(uri, 0, "DSPQ"), second = read_shape_wire(uri, 1, "DSPQ");
    REQUIRE(first.size() == fs.body.pos.size());
    REQUIRE(second.size() == fs.body.pos.size());
    CHECK(read_shape_wire(uri, 1).size() == second.size());
    for (size_t v = 0; v < fs.surf_to_vol.size(); ++v) {
        const double x = fs.body.pos[v * 3] / 12.0;
        CHECK(first[v * 3 + 2] == doctest::Approx(2 * x));
        CHECK(second[v * 3 + 1] == doctest::Approx(x));
        CHECK(across.values[v] == doctest::Approx(std::max(1.0, 2 * x) / 2));
        CHECK(along.values[v] == doctest::Approx(std::hypot(1.0, x) / std::sqrt(2.0)));
    }
    later.pop_back();
    CHECK(chudware::sim::modal_overlay("", m.points, m.tets, 10, now, 0.0, why, "mode_amplitude", later).empty());
}

// ── tet4: vertices = unique boundary nodes; no interior node leaks ─────────────
TEST_CASE("fea_surface_body tet4: boundary nodes only, valid indices") {
    BoxMesh m = make_box_tet4(4, 2, 2, 4.0, 1.0, 1.0);
    FeaSurface fs = fea_surface_body(m.points, m.tets, 4);

    const size_t nv = fs.body.pos.size() / 3;
    CHECK(nv == fs.surf_to_vol.size());
    CHECK(nv > 8);  // far more than the 8 STEP corners — that's the whole point

    // For a solid box beam EVERY corner node is on the surface (no interior corner).
    std::set<int> ref = boundary_corner_nodes(m);

    // surf_to_vol carries exactly the boundary-node set (no interior node leaked in).
    std::set<int> got(fs.surf_to_vol.begin(), fs.surf_to_vol.end());
    CHECK(got == ref);
    // One vertex per side of the box: 2 (5*3 + 5*3 + 3*3).
    CHECK(nv == 78);

    // Every idx entry is a valid vertex.
    REQUIRE(fs.body.idx.size() % 3 == 0);
    for (uint32_t i : fs.body.idx) CHECK(static_cast<size_t>(i) < nv);

    MESSAGE("tet4 boundary verts = ", nv, "  tris = ", fs.body.idx.size() / 3);
}

// ── Boundary correctness: every emitted triangle came from a real boundary face ─
TEST_CASE("fea_surface_body tet4: no interior faces leaked") {
    BoxMesh m = make_box_tet4(3, 2, 2, 3.0, 2.0, 2.0);
    FeaSurface fs = fea_surface_body(m.points, m.tets, 4);
    std::set<std::array<int, 3>> ref = boundary_face_keys(m);

    // Each emitted triangle's GLOBAL corner triple (via surf_to_vol) must be a boundary
    // face key. (tet4 -> one triangle per boundary face, so counts match exactly too.)
    const size_t ntri = fs.body.idx.size() / 3;
    std::set<std::array<int, 3>> seen;
    for (size_t t = 0; t < ntri; ++t) {
        std::array<int, 3> key = {fs.surf_to_vol[fs.body.idx[t * 3 + 0]],
                                  fs.surf_to_vol[fs.body.idx[t * 3 + 1]],
                                  fs.surf_to_vol[fs.body.idx[t * 3 + 2]]};
        std::sort(key.begin(), key.end());
        CHECK(ref.count(key) == 1);  // came from exactly one tet (boundary)
        seen.insert(key);
    }
    CHECK(seen.size() == ref.size());        // every boundary face emitted
    CHECK(ntri == ref.size());               // exactly one tri per boundary face
}

// ── tet10: mid-edge boundary nodes included; each face -> 4 sub-triangles ───────
TEST_CASE("fea_surface_body tet10: mid-edge nodes + 4 sub-tris per face") {
    BoxMesh m4 = make_box_tet4(3, 2, 2, 3.0, 2.0, 2.0);
    BoxMesh m10 = promote_to_tet10(m4);

    FeaSurface fs4 = fea_surface_body(m4.points, m4.tets, 4);
    FeaSurface fs10 = fea_surface_body(m10.points, m10.tets, 10);

    const size_t nv4 = fs4.body.pos.size() / 3;
    const size_t nv10 = fs10.body.pos.size() / 3;
    // tet10 surface adds the boundary mid-edge nodes -> strictly more verts.
    CHECK(nv10 > nv4);

    // Each boundary face is subdivided into 4 sub-triangles.
    const size_t nbf = boundary_face_keys(m4).size();
    CHECK(fs10.body.idx.size() / 3 == 4 * nbf);

    // Indices valid; one vertex per node and side of the box: 2 (7*5 + 7*5 + 5*5).
    for (uint32_t i : fs10.body.idx) CHECK(static_cast<size_t>(i) < nv10);
    CHECK(fs10.surf_to_vol.size() == 190);

    MESSAGE("tet10 boundary verts = ", nv10, " (tet4 = ", nv4,
            ")  tris = ", fs10.body.idx.size() / 3);
}

// ── Normals point outward (convex box): n . (vertex - centroid) >= ~0 ──────────
TEST_CASE("fea_surface_body normals point outward (convex box)") {
    BoxMesh m = make_box_tet4(3, 3, 3, 3.0, 3.0, 3.0);
    FeaSurface fs = fea_surface_body(m.points, m.tets, 4);

    double c[3];
    const size_t nv = static_cast<size_t>(mesh_centroid(fs.body.pos, c));
    REQUIRE(fs.body.nrm.size() == nv * 3);
    for (size_t i = 0; i < nv; ++i) {
        const double rx = fs.body.pos[i * 3 + 0] - c[0];
        const double ry = fs.body.pos[i * 3 + 1] - c[1];
        const double rz = fs.body.pos[i * 3 + 2] - c[2];
        const double nx = fs.body.nrm[i * 3 + 0];
        const double ny = fs.body.nrm[i * 3 + 1];
        const double nz = fs.body.nrm[i * 3 + 2];
        // Normalized normal (guard already applied) — must point away from centroid.
        const double dot = nx * rx + ny * ry + nz * rz;
        // Allow a small negative tolerance for edge/corner averaging.
        CHECK(dot > -0.2);
        // Normals must be unit length.
        CHECK(std::sqrt(nx * nx + ny * ny + nz * nz) == doctest::Approx(1.0).epsilon(1e-4));
    }
}

TEST_CASE("fea_surface_body rejects malformed and non-finite meshes") {
    const std::vector<double> points = {
        0, 0, 0,
        1, 0, 0,
        0, 1, 0,
        0, 0, 1,
    };
    const std::vector<int> tet = {0, 1, 2, 3};
    CHECK_FALSE(fea_surface_body(points, tet, 4).body.pos.empty());

    CHECK(fea_surface_body(points, {0, 1, 2, 4}, 4).body.pos.empty());
    CHECK(fea_surface_body(points, {0, 1, 2}, 4).body.pos.empty());
    CHECK(fea_surface_body(points, tet, 6).body.pos.empty());
    CHECK(fea_surface_body(points, {0, 1, 1, 3}, 4).body.pos.empty());

    std::vector<double> coplanar = points;
    coplanar[3 * 3 + 2] = 0.0;
    coplanar[3 * 3 + 0] = 0.25;
    coplanar[3 * 3 + 1] = 0.25;
    CHECK(fea_surface_body(coplanar, tet, 4).body.pos.empty());

    std::vector<double> nonfinite = points;
    nonfinite[0] = std::numeric_limits<double>::infinity();
    CHECK(fea_surface_body(nonfinite, tet, 4).body.pos.empty());
}

TEST_CASE("fea_surface_body rejects non-manifold faces") {
    const std::vector<double> points = {
        0, 0, 0,
        1, 0, 0,
        0, 1, 0,
        0, 0, 1,
        0, 0, -1,
        0.25, 0.25, 2,
    };
    const std::vector<int> three_on_one_face = {
        0, 1, 2, 3,
        0, 1, 2, 4,
        0, 1, 2, 5,
    };
    FeaSurface fs = fea_surface_body(points, three_on_one_face, 4);
    CHECK(fs.body.pos.empty());
    CHECK(fs.surf_to_vol.empty());
}

// Two pyramids that touch only in their tips, as the mesher leaves them where a small void
// meets a face: the surface normals at the shared node cancel exactly.
TEST_CASE("a node where two facing sheets touch keeps the result plot") {
    BoxMesh m;
    m.points = {0, 0, 0};
    for (double z : {1.0, -1.0})
        for (int c = 0; c < 4; ++c)
            m.points.insert(m.points.end(), {c == 0 || c == 3 ? -1.0 : 1.0, c < 2 ? -1.0 : 1.0, z});
    m.tets = {0, 1, 2, 3, 0, 1, 3, 4, 0, 5, 6, 7, 0, 5, 7, 8};
    HandoffCleanup cleanup;
    for (const BoxMesh& mesh : {m, promote_to_tet10(m)}) {
        const FeaSurface fs = fea_surface_body(mesh.points, mesh.tets, mesh.nodes_per_elem);
        REQUIRE_FALSE(fs.body.idx.empty());
        REQUIRE(fs.body.pos.size() == fs.surf_to_vol.size() * 3);
        REQUIRE(fs.body.nrm.size() == fs.body.pos.size());
        for (size_t v = 0; v < fs.surf_to_vol.size(); ++v)
            for (size_t c = 0; c < 3; ++c)
                CHECK(fs.body.pos[v * 3 + c] ==
                      static_cast<float>(mesh.points[static_cast<size_t>(fs.surf_to_vol[v]) * 3 + c]));
        for (size_t t = 0; t < fs.body.idx.size(); t += 3) {
            const float* p[3];
            for (size_t k = 0; k < 3; ++k) p[k] = &fs.body.pos[fs.body.idx[t + k] * 3];
            const double u[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]};
            const double v[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
            const double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
                                 u[0] * v[1] - u[1] * v[0]};
            for (size_t k = 0; k < 3; ++k) {
                if (fs.surf_to_vol[fs.body.idx[t + k]] != 0) continue;
                const float* got = &fs.body.nrm[fs.body.idx[t + k] * 3];
                CHECK(got[0] * n[0] + got[1] * n[1] + got[2] * n[2] > 0.0);
            }
        }

        const size_t nodes = mesh.points.size() / 3;
        std::vector<double> stress(nodes), zero(nodes, 0.0), still(nodes * 3, 0.0);
        for (size_t i = 0; i < nodes; ++i) stress[i] = 10.0 + static_cast<double>(i);
        std::string why;
        const std::string uri = chudware::sim::static_overlay(
            "", mesh.points, mesh.tets, mesh.nodes_per_elem, stress, zero, still,
            {}, {}, {}, {200.0}, nlohmann::json::object(), why);
        CHECK(why == "");
        ScalarWire wire;
        REQUIRE(read_scalar_wire(uri, "von_mises", wire));
        REQUIRE(wire.values.size() == fs.surf_to_vol.size());
        for (size_t v = 0; v < wire.values.size(); ++v)
            CHECK(wire.values[v] == static_cast<float>(stress[static_cast<size_t>(fs.surf_to_vol[v])]));
        CHECK_FALSE(chudware::sim::fatigue_overlay("", mesh.points, mesh.tets, mesh.nodes_per_elem,
                                                   stress, stress, stress, why).empty());
        CHECK_FALSE(chudware::sim::modal_overlay("", mesh.points, mesh.tets, mesh.nodes_per_elem,
                                                 std::vector<double>(nodes * 3, 0.5), 10.0, why).empty());
    }
}

TEST_CASE("a triangle with no area in float keeps the result plot") {
    // Nodes 1 and 4 are one float apart in double only.
    const std::vector<double> points = {0, 0, 0, 1000, 0, 0, 0, 1000, 0, 0, 0, 1000, 1000 + 1e-7, 0, 0};
    const std::vector<int> tets = {0, 1, 2, 3, 1, 4, 2, 3};
    const FeaSurface fs = fea_surface_body(points, tets, 4);
    REQUIRE(fs.body.idx.size() == 6 * 3);
    CHECK(std::set<int>(fs.surf_to_vol.begin(), fs.surf_to_vol.end()).size() == 5);
    for (float n : fs.body.nrm) CHECK(std::isfinite(n));
}

TEST_CASE("map_to_surface preserves exact node correspondence and fails closed") {
    const std::vector<double> volume = {
        0, 0, 0,
        2, 0, 0,
        0, 2, 0,
    };
    const std::vector<double> surface = {
        2, 0, 0,
        0, 0, 0,
        0, 2, 0,
    };
    const std::vector<double> vectors = {
        10, 11, 12,
        20, 21, 22,
        30, 31, 32,
    };
    const std::vector<double> mapped =
        chudware::sim::map_to_surface(surface, volume, vectors, 3);
    CHECK(mapped == std::vector<double>{20, 21, 22, 10, 11, 12, 30, 31, 32});

    CHECK(chudware::sim::map_to_surface(surface, volume, {1, 2}, 1).empty());
    CHECK(chudware::sim::map_to_surface(surface, volume, vectors, 0).empty());
    std::vector<double> bad_values = vectors;
    bad_values[4] = std::numeric_limits<double>::quiet_NaN();
    CHECK(chudware::sim::map_to_surface(surface, volume, bad_values, 3).empty());
}

TEST_CASE("overlay writers reject mismatched nodal fields") {
    const std::vector<double> points = {
        0, 0, 0,
        1, 0, 0,
        0, 1, 0,
        0, 0, 1,
    };
    const std::vector<int> tet = {0, 1, 2, 3};
    const std::vector<double> scalar(4, 1.0);

    const std::vector<double> displacement(12, 0.0);
    std::string why;
    CHECK(chudware::sim::static_overlay(
              "", points, tet, 4, {1.0, 2.0}, scalar, displacement,
              {}, {}, {}, {200.0}, nlohmann::json::object(), why)
              .empty());
    CHECK(why == "a result field is incomplete or holds invalid values");
    why.clear();
    CHECK(chudware::sim::fatigue_overlay(
              "", points, tet, 4, scalar, {1.0, 2.0}, scalar, why)
              .empty());
    CHECK(why == "a result field is incomplete or holds invalid values");
    why.clear();
    CHECK(chudware::sim::modal_overlay(
              "", points, tet, 4, {0.0, 0.0, 0.0}, 10.0, why)
              .empty());
    CHECK(why == "a result field is incomplete or holds invalid values");
}

TEST_CASE("static_overlay maps exact nodal stress and emits a finite honest range") {
    const std::vector<double> points = {
        0, 0, 0,
        1, 0, 0,
        0, 1, 0,
        0, 0, 1,
    };
    const std::vector<int> tet = {0, 1, 2, 3};
    const std::vector<double> stress = {10, 20, 30, 40};
    const std::vector<double> displacement(12, 0.0);
    const std::vector<double> disp_mag(4, 0.0);
    const FeaSurface fs = fea_surface_body(points, tet, 4);
    REQUIRE(fs.surf_to_vol.size() == 12);  // four sharp corners, three faces at each

    HandoffCleanup cleanup;
    std::string why;
    const std::string uri = chudware::sim::static_overlay(
        "", points, tet, 4, stress, disp_mag, displacement,
        {}, {}, {}, {200.0}, nlohmann::json::object(), why);
    REQUIRE_FALSE(uri.empty());
    CHECK(why.empty());
    ScalarWire wire;
    REQUIRE(read_scalar_wire(uri, "von_mises", wire));
    REQUIRE(wire.values.size() == fs.surf_to_vol.size());
    for (size_t i = 0; i < wire.values.size(); ++i)
        CHECK(wire.values[i] ==
              doctest::Approx(stress[static_cast<size_t>(fs.surf_to_vol[i])]));
    CHECK(std::isfinite(wire.min));
    CHECK(std::isfinite(wire.max));
    CHECK(wire.min == doctest::Approx(0.0f));
    CHECK(wire.max == doctest::Approx(40.0f));
    CHECK(wire.max > wire.min);
    ScalarWire zero_range;
    REQUIRE(read_scalar_wire(uri, "displacement_mag", zero_range));
    CHECK(std::isfinite(zero_range.min));
    CHECK(std::isfinite(zero_range.max));
    CHECK(zero_range.max > zero_range.min);
}
