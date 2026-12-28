#include "sim/overlay.h"

#include "prof/phases.h"  // per-phase timers (overlay generation studies)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "geom/aicm.h"
#include "sim/result_surface.h"
#include "sim/shaking_study.h"
#include "util/aicm_handoff.h"

namespace chudware::sim {

namespace {

// ── Result-overlay size cap ───────────────────────────────────────────────────
// The result overlay is the FEA BOUNDARY surface: its triangles are uploaded to a
// single GL VBO, re-deformed on the CPU on every deform-scale change, and each vertex
// carries ~15 per-node scalar fields. That triangle budget is what bounds interactive
// render + upload cost. We CANNOT decimate to honour the cap: every surface vertex is
// tied to a volume node via surf_to_vol, and the per-node solver fields are mapped by
// DIRECT INDEXING through it — dropping vertices would corrupt that mapping and silently
// falsify the plotted field. So the cap is enforced as a HARD GUARD, not a decimation:
// above it we refuse to emit the overlay (return "" — the study still returns its scalar
// summary + narration; only the spatial contour is withheld, and the UI already handles
// an empty overlay path by falling back to the editable model mesh). The number below is
// deliberately generous — a correctly-set mesh_fineness never approaches it; hitting it
// means the mesh is pathologically fine and the user should lower mesh_fineness (or use
// mesh_order 1 / draft) to get a contour. ~1.5M boundary tris ≈ 750k surface verts ≈
// 45 MB of f32 positions + normals + 15 scalar fields, an interactive-render ceiling.
// The cap itself, kMaxOverlayTris, is declared in sim/overlay.h so every AICM result
// surface writer (FEA overlays, topology surfaces) enforces the same render budget.

// True when the built boundary surface is within the render/upload budget. `where` is a
// short label for the diagnostic log (best-effort, cap breach is rare).
bool overlay_within_cap(const aicm::AicmBody& bt, const char* where) {
    const size_t ntri = bt.idx.size() / 3;
    if (ntri <= kMaxOverlayTris) return true;
    std::fprintf(stderr,
                 "[sim] %s: result surface has %zu boundary triangles (cap %zu) — "
                 "skipping contour overlay; lower mesh_fineness or use draft (order 1) "
                 "meshing for a spatial plot.\n",
                 where, ntri, kMaxOverlayTris);
    return false;
}

// Surface vertex positions promoted to double for deformation metadata.
std::vector<double> surface_verts(const aicm::AicmBody& bt) {
    std::vector<double> out(bt.pos.size());
    for (size_t i = 0; i < bt.pos.size(); ++i) out[i] = static_cast<double>(bt.pos[i]);
    return out;
}


bool finite_f32(double x) {
    return std::isfinite(x) &&
           std::abs(x) <= static_cast<double>(std::numeric_limits<float>::max());
}

bool to_f32_exact(const std::vector<double>& v, std::vector<float>& out) {
    out.clear();
    out.reserve(v.size());
    for (double x : v) {
        if (!finite_f32(x)) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<float>(x));
    }
    return true;
}

bool finite_field(const std::vector<double>& v, size_t nodes, size_t dim) {
    if (dim == 0 || nodes > std::numeric_limits<size_t>::max() / dim ||
        v.size() != nodes * dim)
        return false;
    for (double x : v)
        if (!finite_f32(x)) return false;
    return true;
}

// All mode shapes of a study share one file: 16 bytes per vertex and mode.
constexpr size_t kMaxModeBytes = size_t(256) << 20;
// The saved states of a transient run: 4 bytes per vertex and state.
constexpr size_t kMaxFrameBytes = size_t(64) << 20;

struct ScalarRange {
    float min = 0.0f;
    float max = 1.0f;
};

bool scalar_range(const std::vector<double>& v, bool include_zero, ScalarRange& range) {
    if (v.empty()) return false;
    double mn = std::numeric_limits<double>::infinity();
    double mx = -std::numeric_limits<double>::infinity();
    for (double x : v) {
        if (!finite_f32(x)) return false;
        mn = std::min(mn, x);
        mx = std::max(mx, x);
    }
    if (include_zero) {
        mn = std::min(mn, 0.0);
        mx = std::max(mx, 0.0);
    }
    range.min = static_cast<float>(mn);
    range.max = static_cast<float>(mx);
    if (!(range.max > range.min)) {
        if (range.min == 0.0f) {
            range.max = 1.0f;
        } else {
            range.min = std::nextafter(range.min, -std::numeric_limits<float>::infinity());
            range.max = std::nextafter(range.max, std::numeric_limits<float>::infinity());
        }
    }
    return std::isfinite(range.min) && std::isfinite(range.max) && range.max > range.min;
}

// bbox diagonal of finite surface verts. Invalid/degenerate geometry returns 0.
double bbox_diag(const std::vector<double>& surf) {
    if (surf.empty() || surf.size() % 3 != 0) return 0.0;
    double lo[3] = {surf[0], surf[1], surf[2]};
    double hi[3] = {surf[0], surf[1], surf[2]};
    for (double c : surf)
        if (!std::isfinite(c)) return 0.0;
    for (size_t i = 1; i < surf.size() / 3; ++i)
        for (int k = 0; k < 3; ++k) {
            const double c = surf[3 * i + static_cast<size_t>(k)];
            lo[k] = std::min(lo[k], c);
            hi[k] = std::max(hi[k], c);
        }
    const double dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    const double diag = std::sqrt(dx * dx + dy * dy + dz * dz);
    return std::isfinite(diag) ? diag : 0.0;
}

// Exact per-node mapping. A short/malformed/non-finite field invalidates the
// overlay; silently zero-filling would attach values to the wrong surface nodes.
bool map_to_surface_direct(const std::vector<int>& surf_to_vol,
                           const std::vector<double>& vol_values, size_t vol_nodes,
                           size_t dim, std::vector<double>& out) {
    if (!finite_field(vol_values, vol_nodes, dim)) return false;
    if (surf_to_vol.size() > std::numeric_limits<size_t>::max() / dim) return false;
    out.resize(surf_to_vol.size() * dim);
    for (size_t i = 0; i < surf_to_vol.size(); ++i) {
        const int g = surf_to_vol[i];
        if (g < 0 || static_cast<size_t>(g) >= vol_nodes) {
            out.clear();
            return false;
        }
        for (size_t k = 0; k < dim; ++k)
            out[i * dim + k] = vol_values[static_cast<size_t>(g) * dim + k];
    }
    return true;
}

bool append_scalar(std::vector<std::vector<uint8_t>>& chunks, const char* name,
                   const std::vector<double>& values, bool include_zero) {
    std::vector<float> f32;
    ScalarRange range;
    if (!to_f32_exact(values, f32) || !scalar_range(values, include_zero, range))
        return false;
    chunks.push_back(aicm::scalar_chunk(1, name, f32, range.min, range.max));
    return !chunks.back().empty();
}

bool append_displacement(std::vector<std::vector<uint8_t>>& chunks, double scale_hint,
                         const std::vector<double>& displacement, bool later = false) {
    if (!finite_f32(scale_hint) || !(scale_hint > 0.0)) return false;
    std::vector<float> f32;
    if (!to_f32_exact(displacement, f32) || f32.empty()) return false;
    chunks.push_back(aicm::disp_chunk(1, static_cast<float>(scale_hint), f32, later));
    return !chunks.back().empty();
}

std::string publish_surface(const FeaSurface& fs, std::vector<std::vector<uint8_t>>& chunks) {
    chunks.push_back(aicm::segments_chunk(1, "outline", fs.outline));
    chunks.push_back(aicm::segments_chunk(1, "elements", fs.elements));
    return publish_overlay_aicm(fs.body, chunks);
}

}  // namespace

FeaSurface fea_surface_body(const std::vector<double>& vol_points,
                            const std::vector<int>& tets, int nodes_per_elem) {
    FeaSurface fs;
    if (nodes_per_elem != 4 && nodes_per_elem != 8 && nodes_per_elem != 10)
        return fs;
    const bool hex = nodes_per_elem == 8;
    const size_t stride = static_cast<size_t>(nodes_per_elem);
    if (vol_points.empty() || vol_points.size() % 3 != 0 ||
        tets.empty() || tets.size() % stride != 0)
        return fs;
    const size_t n_nodes = vol_points.size() / 3;
    const size_t n_tets = tets.size() / stride;
    for (double c : vol_points)
        if (!finite_f32(c)) return FeaSurface{};
    auto corner_jacobian = [&](size_t e) {
        const int* el = &tets[e * stride];
        const int i0 = el[0], i1 = el[1];
        const int i2 = hex ? el[3] : el[2];
        const int i3 = hex ? el[4] : el[3];
        const double* p0 = &vol_points[static_cast<size_t>(i0) * 3];
        const double* p1 = &vol_points[static_cast<size_t>(i1) * 3];
        const double* p2 = &vol_points[static_cast<size_t>(i2) * 3];
        const double* p3 = &vol_points[static_cast<size_t>(i3) * 3];
        const double a[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        const double b[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        const double c[3] = {p3[0] - p0[0], p3[1] - p0[1], p3[2] - p0[2]};
        return a[0] * (b[1] * c[2] - b[2] * c[1]) -
               a[1] * (b[0] * c[2] - b[2] * c[0]) +
               a[2] * (b[0] * c[1] - b[1] * c[0]);
    };
    for (size_t e = 0; e < n_tets; ++e) {
        for (size_t j = 0; j < stride; ++j) {
            const int g = tets[e * stride + j];
            if (g < 0 || static_cast<size_t>(g) >= n_nodes) return FeaSurface{};
            for (size_t k = 0; k < j; ++k)
                if (tets[e * stride + k] == g) return FeaSurface{};
        }
        const double jacobian = corner_jacobian(e);
        if (!std::isfinite(jacobian) || jacobian == 0.0) return FeaSurface{};
    }

    fs.body.body_id = 1;
    fs.body.name = "Body1";
    fs.body.color[0] = 0.71f;
    fs.body.color[1] = 0.76f;
    fs.body.color[2] = 0.82f;

    // The 4 triangular faces of a tet (corner locals) + the opposite corner local for
    // each (used to orient the face outward).
    static const int FACE_LOCAL[4][3] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
    static const int FACE_OPP[4] = {3, 2, 1, 0};
    // tet10 mid-edge locals per face (m_ab, m_bc, m_ca on the face corners A,B,C).
    // gmsh tet10 mids: 4=edge(0,1),5=edge(1,2),6=edge(2,0),7=edge(3,0),8=edge(3,2),9=edge(3,1).
    //   F0 (0,1,2): m01=4, m12=5, m20=6
    //   F1 (0,1,3): m01=4, m13=9, m30=7
    //   F2 (0,2,3): m02=6, m23=8, m30=7
    //   F3 (1,2,3): m12=5, m23=8, m31=9
    static const int FACE_MID[4][3] = {{4, 5, 6}, {4, 9, 7}, {6, 8, 7}, {5, 8, 9}};

    auto pt = [&](int g, double out[3]) {
        out[0] = vol_points[static_cast<size_t>(g) * 3 + 0];
        out[1] = vol_points[static_cast<size_t>(g) * 3 + 1];
        out[2] = vol_points[static_cast<size_t>(g) * 3 + 2];
    };

    // ── Pass 1: count occurrences of each tet-face key (sorted global corner ids). ──
    std::map<std::array<int, 3>, int> face_count;
    std::map<std::array<int, 3>, std::array<int, 3>> face_mids;
    if (!hex)
        for (size_t e = 0; e < n_tets; ++e) {
            const int* t = &tets[e * stride];
            for (int f = 0; f < 4; ++f) {
                std::array<int, 3> key = {t[FACE_LOCAL[f][0]], t[FACE_LOCAL[f][1]],
                                          t[FACE_LOCAL[f][2]]};
                std::sort(key.begin(), key.end());
                if (++face_count[key] > 2) return FeaSurface{};
                if (nodes_per_elem == 10) {
                    std::array<int, 3> mids = {t[FACE_MID[f][0]], t[FACE_MID[f][1]],
                                               t[FACE_MID[f][2]]};
                    std::sort(mids.begin(), mids.end());
                    auto [it, inserted] = face_mids.emplace(key, mids);
                    if (!inserted && it->second != mids) return FeaSurface{};
                }
            }
        }

    // ── Pass 2: for each boundary face, decide outward winding + emit triangles. ──
    // Global node id -> compacted surface vertex index (deduped, first-seen order).
    std::map<int, int> g2s;
    auto compact = [&](int g) -> int {
        auto it = g2s.find(g);
        if (it != g2s.end()) return it->second;
        const int s = static_cast<int>(fs.surf_to_vol.size());
        g2s.emplace(g, s);
        fs.surf_to_vol.push_back(g);
        fs.body.pos.push_back(static_cast<float>(vol_points[static_cast<size_t>(g) * 3 + 0]));
        fs.body.pos.push_back(static_cast<float>(vol_points[static_cast<size_t>(g) * 3 + 1]));
        fs.body.pos.push_back(static_cast<float>(vol_points[static_cast<size_t>(g) * 3 + 2]));
        return s;
    };
    // Emit one triangle by GLOBAL ids (with the already-decided winding flip applied).
    auto emit_tri = [&](int gA, int gB, int gC, bool flip) {
        const int a = compact(gA), b = compact(gB), c = compact(gC);
        if (flip) {
            fs.body.idx.push_back(static_cast<uint32_t>(a));
            fs.body.idx.push_back(static_cast<uint32_t>(c));
            fs.body.idx.push_back(static_cast<uint32_t>(b));
        } else {
            fs.body.idx.push_back(static_cast<uint32_t>(a));
            fs.body.idx.push_back(static_cast<uint32_t>(b));
            fs.body.idx.push_back(static_cast<uint32_t>(c));
        }
    };

    std::vector<std::pair<int, int>> element_edges;
    auto element_edge = [&](int a, int b) {
        element_edges.emplace_back(std::min(a, b), std::max(a, b));
    };

    for (size_t e = 0; !hex && e < n_tets; ++e) {
        const int* t = &tets[e * static_cast<size_t>(stride)];
        for (int f = 0; f < 4; ++f) {
            const int gA = t[FACE_LOCAL[f][0]];
            const int gB = t[FACE_LOCAL[f][1]];
            const int gC = t[FACE_LOCAL[f][2]];
            std::array<int, 3> key = {gA, gB, gC};
            std::sort(key.begin(), key.end());
            if (face_count[key] != 1) continue;  // interior face (shared) -> skip

            // Outward-winding decision: normal of (A,B,C); flip if it points TOWARD the
            // opposite corner (dot(n, opp - centroid) > 0 means n faces the interior).
            double A[3], B[3], C[3], O[3];
            pt(gA, A); pt(gB, B); pt(gC, C); pt(t[FACE_OPP[f]], O);
            const double e1[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]};
            const double e2[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
            const double nx = e1[1] * e2[2] - e1[2] * e2[1];
            const double ny = e1[2] * e2[0] - e1[0] * e2[2];
            const double nz = e1[0] * e2[1] - e1[1] * e2[0];
            const double cen[3] = {(A[0] + B[0] + C[0]) / 3.0, (A[1] + B[1] + C[1]) / 3.0,
                                   (A[2] + B[2] + C[2]) / 3.0};
            const double dot = nx * (O[0] - cen[0]) + ny * (O[1] - cen[1]) +
                               nz * (O[2] - cen[2]);
            const bool flip = (dot > 0.0);

            if (stride == 4) {
                emit_tri(gA, gB, gC, flip);
                element_edge(gA, gB);
                element_edge(gB, gC);
                element_edge(gC, gA);
            } else {
                // tet10: subdivide using the 3 mid-edge global nodes. mAB on A-B,
                // mBC on B-C, mCA on C-A. Sub-tris: (A,mAB,mCA),(mAB,B,mBC),
                // (mCA,mBC,C),(mAB,mBC,mCA) — same flip applied to all four.
                const int mAB = t[FACE_MID[f][0]];
                const int mBC = t[FACE_MID[f][1]];
                const int mCA = t[FACE_MID[f][2]];
                emit_tri(gA, mAB, mCA, flip);
                emit_tri(mAB, gB, mBC, flip);
                emit_tri(mCA, mBC, gC, flip);
                emit_tri(mAB, mBC, mCA, flip);
                element_edge(gA, mAB); element_edge(mAB, gB);
                element_edge(gB, mBC); element_edge(mBC, gC);
                element_edge(gC, mCA); element_edge(mCA, gA);
            }
        }
    }

    // ── hex8 boundary surface: 6 quad faces; a quad on exactly one element is on the
    //    boundary; emit it as 2 triangles (winding from the element centroid). ──
    if (hex) {
        static const int HEX_FACE[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4},
                                           {2, 3, 7, 6}, {0, 3, 7, 4}, {1, 2, 6, 5}};
        std::map<std::array<int, 4>, int> qcount;
        for (size_t e = 0; e < n_tets; ++e) {
            const int* t = &tets[e * static_cast<size_t>(stride)];
            for (int f = 0; f < 6; ++f) {
                std::array<int, 4> key = {t[HEX_FACE[f][0]], t[HEX_FACE[f][1]],
                                          t[HEX_FACE[f][2]], t[HEX_FACE[f][3]]};
                std::sort(key.begin(), key.end());
                ++qcount[key];
            }
        }
        for (const auto& [key, count] : qcount) {
            (void)key;
            if (count > 2) return FeaSurface{};
        }
        for (size_t e = 0; e < n_tets; ++e) {
            const int* t = &tets[e * static_cast<size_t>(stride)];
            double cen[3] = {0, 0, 0};
            for (int j = 0; j < 8; ++j) {
                double p[3];
                pt(t[j], p);
                cen[0] += p[0] / 8.0; cen[1] += p[1] / 8.0; cen[2] += p[2] / 8.0;
            }
            for (int f = 0; f < 6; ++f) {
                const int gA = t[HEX_FACE[f][0]], gB = t[HEX_FACE[f][1]];
                const int gC = t[HEX_FACE[f][2]], gD = t[HEX_FACE[f][3]];
                std::array<int, 4> key = {gA, gB, gC, gD};
                std::sort(key.begin(), key.end());
                if (qcount[key] != 1) continue;  // interior quad (shared) -> skip
                double A[3], B[3], C[3];
                pt(gA, A); pt(gB, B); pt(gC, C);
                const double e1[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]};
                const double e2[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
                const double nx = e1[1] * e2[2] - e1[2] * e2[1];
                const double ny = e1[2] * e2[0] - e1[0] * e2[2];
                const double nz = e1[0] * e2[1] - e1[1] * e2[0];
                // flip if the face normal points toward the element centroid (interior).
                const double dot = nx * (cen[0] - A[0]) + ny * (cen[1] - A[1]) +
                                   nz * (cen[2] - A[2]);
                const bool flip = (dot > 0.0);
                emit_tri(gA, gB, gC, flip);  // quad ABCD -> tris ABC + ACD
                emit_tri(gA, gC, gD, flip);
                element_edge(gA, gB); element_edge(gB, gC);
                element_edge(gC, gD); element_edge(gD, gA);
            }
        }
    }

    if (fs.body.pos.empty() || fs.body.idx.empty()) return FeaSurface{};
    const std::vector<int> nodes = std::move(fs.surf_to_vol);
    ResultEdges edges =
        finish_result_surface(fs.body, std::vector<uint32_t>(nodes.begin(), nodes.end()));
    if (edges.source.empty()) return FeaSurface{};
    fs.surf_to_vol.clear();
    fs.surf_to_vol.reserve(edges.source.size());
    for (uint32_t v : edges.source) fs.surf_to_vol.push_back(nodes[v]);
    fs.outline = std::move(edges.outline);

    // Element edges, each once, on any vertex of the node: copies of one node coincide.
    std::unordered_map<int, uint32_t> vertex_of;
    for (size_t v = 0; v < fs.surf_to_vol.size(); ++v)
        vertex_of.emplace(fs.surf_to_vol[v], static_cast<uint32_t>(v));
    std::sort(element_edges.begin(), element_edges.end());
    element_edges.erase(std::unique(element_edges.begin(), element_edges.end()),
                        element_edges.end());
    fs.elements.reserve(element_edges.size() * 2);
    for (const auto& [a, b] : element_edges) {
        fs.elements.push_back(vertex_of.at(a));
        fs.elements.push_back(vertex_of.at(b));
    }
    return fs;
}

std::vector<double> map_to_surface(const std::vector<double>& surf_xyz,
                                   const std::vector<double>& vol_xyz,
                                   const std::vector<double>& vol_values, int dim) {
    if (dim <= 0 || surf_xyz.size() % 3 != 0 || vol_xyz.empty() ||
        vol_xyz.size() % 3 != 0)
        return {};
    const size_t m = surf_xyz.size() / 3;
    const size_t n = vol_xyz.size() / 3;
    const size_t d = static_cast<size_t>(dim);
    if (!finite_field(vol_values, n, d) ||
        m > std::numeric_limits<size_t>::max() / d)
        return {};
    for (double c : surf_xyz)
        if (!finite_f32(c)) return {};
    for (double c : vol_xyz)
        if (!finite_f32(c)) return {};

    std::vector<double> out(m * d);
    for (size_t i = 0; i < m; ++i) {
        const double sx = surf_xyz[3 * i + 0];
        const double sy = surf_xyz[3 * i + 1];
        const double sz = surf_xyz[3 * i + 2];
        double best = std::numeric_limits<double>::infinity();
        size_t best_j = 0;
        for (size_t j = 0; j < n; ++j) {
            const double dx = sx - vol_xyz[3 * j + 0];
            const double dy = sy - vol_xyz[3 * j + 1];
            const double dz = sz - vol_xyz[3 * j + 2];
            const double d2 = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(d2)) return {};
            if (d2 < best) {
                best = d2;
                best_j = j;
            }
        }
        for (size_t k = 0; k < d; ++k)
            out[i * d + k] = vol_values[best_j * d + k];
    }
    return out;
}

std::vector<double> node_yield_mpa(const nlohmann::json& result, const std::vector<int>& tets,
                                   int nodes_per_elem, size_t nodes, double fallback) {
    const auto ids = result.find("material_id"), yields = result.find("material_yield_mpa");
    if (ids == result.end() || yields == result.end() || nodes_per_elem < 1 ||
        ids->size() * static_cast<size_t>(nodes_per_elem) != tets.size())
        return {fallback};
    const auto id = ids->get<std::vector<size_t>>();
    std::vector<double> yield;  // a material with directions has none
    for (const auto& y : *yields) yield.push_back(y.is_number() ? y.get<double>() : std::numeric_limits<double>::infinity());
    std::vector<double> out(nodes, std::numeric_limits<double>::infinity());
    for (size_t e = 0; e < id.size(); ++e)
        for (int k = 0; k < nodes_per_elem; ++k)
            if (const int node = tets[e * static_cast<size_t>(nodes_per_elem) + static_cast<size_t>(k)];
                id[e] < yield.size() && node >= 0 && static_cast<size_t>(node) < nodes)
                out[static_cast<size_t>(node)] = std::min(out[static_cast<size_t>(node)], yield[id[e]]);
    for (double& y : out)
        if (!std::isfinite(y)) y = fallback;
    return out;
}

std::string static_overlay(const std::string& step_path,
                           const std::vector<double>& vol_points,
                           const std::vector<int>& tets, int nodes_per_elem,
                           const std::vector<double>& von_mises,
                           const std::vector<double>& disp_mag,
                           const std::vector<double>& displacement,
                           const std::vector<double>& principal1,
                           const std::vector<double>& principal3,
                           const std::vector<double>& max_shear,
                           const std::vector<double>& yield_mpa, const nlohmann::json& summary,
                           std::string& why, const std::vector<double>& plastic_strain,
                           const std::vector<double>& permanent, const std::vector<double>& temperature_c) {
    (void)step_path;
    // Rounded summaries must never define exact contour ranges. A null safety factor means the
    // solver gives none, and so does `draft`, so there is none to draw either. A body with
    // directions is judged along each of them, which a yield strength cannot show.
    const bool with_fos = !summary.contains("draft") && !summary.contains("fos_by_direction") &&
                          !(summary.contains("min_fos") && summary["min_fos"].is_null());
    try {
        chudware::prof::phases::StudyScope _study("overlay_static");
        why = "the material has no valid yield strength";
        if (yield_mpa.size() != 1 && yield_mpa.size() != vol_points.size() / 3) return {};
        for (double y : yield_mpa)
            if (!std::isfinite(y) || !(y > 0.0)) return {};
        why = "the outer surface of the mesh could not be built";
        FeaSurface fs = fea_surface_body(vol_points, tets, nodes_per_elem);
        const aicm::AicmBody& bt = fs.body;
        const size_t vol_nodes = vol_points.size() / 3;
        if (bt.pos.empty() || fs.surf_to_vol.empty()) return {};
        why = "the mesh surface has too many triangles to draw; use a coarser mesh";
        if (!overlay_within_cap(bt, "static_overlay")) return {};
        why = "a result field is incomplete or holds invalid values";

        std::vector<double> vm_s, dm_s, dvec_s;
        if (!map_to_surface_direct(fs.surf_to_vol, von_mises, vol_nodes, 1, vm_s) ||
            !map_to_surface_direct(fs.surf_to_vol, disp_mag, vol_nodes, 1, dm_s) ||
            !map_to_surface_direct(fs.surf_to_vol, displacement, vol_nodes, 3, dvec_s))
            return {};
        for (size_t i = 0; i < dm_s.size(); ++i) {
            const double magnitude =
                std::hypot(dvec_s[3 * i + 0],
                           std::hypot(dvec_s[3 * i + 1], dvec_s[3 * i + 2]));
            const double tolerance = 1e-10 * std::max(1.0, magnitude);
            if (!finite_f32(magnitude) || std::abs(dm_s[i] - magnitude) > tolerance)
                return {};
        }
        for (double x : vm_s)
            if (x < 0.0) return {};
        for (double x : dm_s)
            if (x < 0.0) return {};

        const auto yield_at = [&](size_t i) {
            return yield_mpa.size() == 1 ? yield_mpa[0]
                                         : yield_mpa[static_cast<size_t>(fs.surf_to_vol[i])];
        };
        std::vector<double> fos_s(vm_s.size());
        for (size_t i = 0; i < vm_s.size(); ++i)
            fos_s[i] = yield_at(i) / std::max(vm_s[i], 1e-9);  // the true value; the legend caps the colours

        const double bb_diag = bbox_diag(surface_verts(bt));
        if (!(bb_diag > 0.0)) return {};
        const double peak_dm = *std::max_element(dm_s.begin(), dm_s.end());
        const double scale_hint = peak_dm > 1e-12 ? 0.1 * bb_diag / peak_dm : 1.0;

        std::vector<std::vector<uint8_t>> chunks;
        if (!append_scalar(chunks, "von_mises", vm_s, true) ||
            !append_scalar(chunks, "displacement_mag", dm_s, true) ||
            (with_fos && !append_scalar(chunks, "fos", fos_s, true)) ||
            !append_displacement(chunks, scale_hint, dvec_s))
            return {};

        const size_t m = fs.surf_to_vol.size();
        std::vector<double> dx_s(m), dy_s(m), dz_s(m);
        for (size_t i = 0; i < m; ++i) {
            dx_s[i] = dvec_s[3 * i + 0];
            dy_s[i] = dvec_s[3 * i + 1];
            dz_s[i] = dvec_s[3 * i + 2];
        }
        if (!append_scalar(chunks, "disp_x", dx_s, false) ||
            !append_scalar(chunks, "disp_y", dy_s, false) ||
            !append_scalar(chunks, "disp_z", dz_s, false))
            return {};

        std::vector<double> p1_s, p3_s;
        if (!principal1.empty()) {
            if (!map_to_surface_direct(fs.surf_to_vol, principal1, vol_nodes, 1, p1_s) ||
                !append_scalar(chunks, "p1", p1_s, false))
                return {};
        }
        if (!principal3.empty()) {
            if (!map_to_surface_direct(fs.surf_to_vol, principal3, vol_nodes, 1, p3_s) ||
                !append_scalar(chunks, "p3", p3_s, false))
                return {};
        }
        if (!max_shear.empty()) {
            std::vector<double> ms_s;
            if (!map_to_surface_direct(fs.surf_to_vol, max_shear, vol_nodes, 1, ms_s) ||
                !append_scalar(chunks, "max_shear", ms_s, true))
                return {};
        }

        if (!plastic_strain.empty()) {
            std::vector<double> strain;
            if (!map_to_surface_direct(fs.surf_to_vol, plastic_strain, vol_nodes, 1, strain) ||
                !append_scalar(chunks, "plastic_strain", strain, true))
                return {};
        }
        if (!permanent.empty()) {
            std::vector<double> stays, size(m);
            if (!map_to_surface_direct(fs.surf_to_vol, permanent, vol_nodes, 3, stays)) return {};
            for (size_t i = 0; i < m; ++i)
                size[i] = std::hypot(stays[3 * i], stays[3 * i + 1], stays[3 * i + 2]);
            if (!append_scalar(chunks, "permanent_disp", size, true)) return {};
        }
        if (!temperature_c.empty()) {
            std::vector<double> warm;
            if (!map_to_surface_direct(fs.surf_to_vol, temperature_c, vol_nodes, 1, warm) ||
                !append_scalar(chunks, "temperature", warm, false))
                return {};
        }
        // Derived criteria exist only when both principal fields exist. Empty
        // optional inputs must not become fabricated all-zero contour fields.
        if (!p1_s.empty() && !p3_s.empty()) {
            std::vector<double> tr_s(m), ap_s(m), fos_tr(m), fos_rk(m);
            for (size_t i = 0; i < m; ++i) {
                const double tr = p1_s[i] - p3_s[i];
                const double ap = std::max(std::abs(p1_s[i]), std::abs(p3_s[i]));
                if (!finite_f32(tr) || !finite_f32(ap) || tr < 0.0) return {};
                tr_s[i] = tr;
                ap_s[i] = ap;
                fos_tr[i] = yield_at(i) / std::max(tr, 1e-9);
                fos_rk[i] = yield_at(i) / std::max(ap, 1e-9);
            }
            if (!append_scalar(chunks, "tresca", tr_s, true) ||
                !append_scalar(chunks, "abs_principal", ap_s, true) ||
                (with_fos && (!append_scalar(chunks, "fos_tresca", fos_tr, true) ||
                              !append_scalar(chunks, "fos_rankine", fos_rk, true))))
                return {};
        }
        why = "the plot could not be stored";
        const std::string uri = publish_surface(fs, chunks);
        if (!uri.empty()) why.clear();
        return uri;
    } catch (...) {
        return {};
    }
}

std::string fatigue_overlay(const std::string& step_path,
                            const std::vector<double>& vol_points,
                            const std::vector<int>& tets, int nodes_per_elem,
                            const std::vector<double>& fatigue_fos,
                            const std::vector<double>& life_log10,
                            const std::vector<double>& von_mises_peak, std::string& why) {
    (void)step_path;
    try {
        chudware::prof::phases::StudyScope _study("overlay_fatigue");
        why = "the outer surface of the mesh could not be built";
        FeaSurface fs = fea_surface_body(vol_points, tets, nodes_per_elem);
        const aicm::AicmBody& bt = fs.body;
        const size_t vol_nodes = vol_points.size() / 3;
        if (bt.pos.empty() || fs.surf_to_vol.empty()) return {};
        why = "the mesh surface has too many triangles to draw; use a coarser mesh";
        if (!overlay_within_cap(bt, "fatigue_overlay")) return {};
        why = "a result field is incomplete or holds invalid values";

        std::vector<double> ff_s, life_s, vm_s;
        const bool with_life = !fatigue_fos.empty();  // none when no life can be given
        if ((with_life &&
             (!map_to_surface_direct(fs.surf_to_vol, fatigue_fos, vol_nodes, 1, ff_s) ||
              !map_to_surface_direct(fs.surf_to_vol, life_log10, vol_nodes, 1, life_s))) ||
            !map_to_surface_direct(fs.surf_to_vol, von_mises_peak, vol_nodes, 1, vm_s))
            return {};
        for (double x : ff_s)
            if (x < 0.0) return {};
        for (double x : vm_s)
            if (x < 0.0) return {};

        std::vector<std::vector<uint8_t>> chunks;
        if ((with_life && (!append_scalar(chunks, "fatigue_fos", ff_s, true) ||
                           !append_scalar(chunks, "life_log10", life_s, false))) ||
            !append_scalar(chunks, "von_mises", vm_s, true))
            return {};
        why = "the plot could not be stored";
        const std::string uri = publish_surface(fs, chunks);
        if (!uri.empty()) why.clear();
        return uri;
    } catch (...) {
        return {};
    }
}

std::string modal_overlay(const std::string& step_path,
                          const std::vector<double>& vol_points,
                          const std::vector<int>& tets, int nodes_per_elem,
                          const std::vector<double>& mode_shapes, double freq_hz,
                          std::string& why, const std::string& field, const std::vector<double>& quarter) {
    (void)step_path;
    try {
        chudware::prof::phases::StudyScope _study("overlay_modal");
        why = "the mode has no valid frequency";
        if (!std::isfinite(freq_hz) || freq_hz < 0.0) return {};
        why = "the outer surface of the mesh could not be built";
        FeaSurface fs = fea_surface_body(vol_points, tets, nodes_per_elem);
        const aicm::AicmBody& bt = fs.body;
        const size_t vol_nodes = vol_points.size() / 3;
        if (bt.pos.empty() || fs.surf_to_vol.empty()) return {};
        why = "the mesh surface has too many triangles to draw; use a coarser mesh";
        if (!overlay_within_cap(bt, "modal_overlay")) return {};
        why = "a result field is incomplete or holds invalid values";

        const size_t mode_size = vol_nodes * 3, modes = mode_shapes.size() / mode_size;
        if (modes == 0 || mode_shapes.size() % mode_size != 0) return {};
        const bool ellipses = !quarter.empty();
        if (ellipses && quarter.size() != mode_shapes.size()) return {};
        const size_t m = fs.surf_to_vol.size();
        const size_t shown = std::min(modes, std::max<size_t>(1, kMaxModeBytes / (m * (ellipses ? 28 : 16))));
        const double bb_diag = bbox_diag(surface_verts(bt));
        if (!(bb_diag > 0.0)) return {};

        std::vector<std::vector<uint8_t>> chunks;
        for (size_t k = 0; k < shown; ++k) {
            const auto on_surface = [&](const std::vector<double>& shapes, std::vector<double>& out) {
                const auto first = shapes.begin() + static_cast<std::ptrdiff_t>(k * mode_size);
                return map_to_surface_direct(fs.surf_to_vol, std::vector<double>(first, first + static_cast<std::ptrdiff_t>(mode_size)),
                                             vol_nodes, 3, out);
            };
            std::vector<double> dvec_s, later_s;
            if (!on_surface(mode_shapes, dvec_s) || (ellipses && !on_surface(quarter, later_s))) return {};
            std::vector<double> mag(m);
            for (size_t i = 0; i < m; ++i) {
                mag[i] = std::hypot(dvec_s[3 * i + 0],
                                    std::hypot(dvec_s[3 * i + 1], dvec_s[3 * i + 2]));
                if (ellipses) {  // the longest of now * cos + later * sin
                    double now = 0, later = 0, both = 0;
                    for (size_t c = 3 * i; c < 3 * i + 3; ++c) {
                        now += dvec_s[c] * dvec_s[c];
                        later += later_s[c] * later_s[c];
                        both += dvec_s[c] * later_s[c];
                    }
                    mag[i] = std::sqrt(0.5 * (now + later) + std::hypot(0.5 * (now - later), both));
                }
                if (!finite_f32(mag[i])) return {};
            }
            const double peak_mag = *std::max_element(mag.begin(), mag.end());
            const double scale_hint = peak_mag > 1e-12 ? 0.15 * bb_diag / peak_mag : 1.0;
            // A mode has no size of its own: 1 is the point that moves most.
            if (peak_mag > 1e-12)
                for (double& a : mag) a /= peak_mag;
            const std::string name = k ? field + "_" + std::to_string(k + 1) : field;
            if (!append_scalar(chunks, name.c_str(), mag, true) ||
                !append_displacement(chunks, scale_hint, dvec_s) ||
                (ellipses && !append_displacement(chunks, scale_hint, later_s, true)))
                return {};
        }
        why = "the plot could not be stored";
        const std::string uri = publish_surface(fs, chunks);
        if (!uri.empty())
            why = shown == modes ? std::string()
                                 : "The result plot holds the first " + std::to_string(shown) +
                                       " of " + std::to_string(modes) + " mode shapes.";
        return uri;
    } catch (...) {
        return {};
    }
}

std::string shaking_overlay(const std::vector<double>& vol_points, const std::vector<int>& tets, int nodes_per_elem,
                            const nlohmann::json& shaking, std::string& why) {
    try {
        chudware::prof::phases::StudyScope _study("overlay_shaking");
        why = "the outer surface of the mesh could not be built";
        const FeaSurface fs = fea_surface_body(vol_points, tets, nodes_per_elem);
        const size_t vol_nodes = vol_points.size() / 3;
        if (fs.body.pos.empty() || fs.surf_to_vol.empty()) return {};
        why = "the mesh surface has too many triangles to draw; use a coarser mesh";
        if (!overlay_within_cap(fs.body, "shaking_overlay")) return {};
        why = "a result field is incomplete or holds invalid values";
        const double diagonal = bbox_diag(surface_verts(fs.body));
        std::vector<std::vector<uint8_t>> chunks;
        for (const std::string kind : kShakingKinds) {
            if (!shaking.contains(kind)) continue;
            std::vector<double> stress, movement;
            if (!map_to_surface_direct(fs.surf_to_vol, shaking[kind].at("von_mises").get<std::vector<double>>(), vol_nodes, 1, stress) ||
                !map_to_surface_direct(fs.surf_to_vol, shaking[kind].at("movement").get<std::vector<double>>(), vol_nodes, 3, movement))
                return {};
            double most = 0.0;
            for (size_t i = 0; i < movement.size(); i += 3)
                most = std::max(most, std::hypot(movement[i], std::hypot(movement[i + 1], movement[i + 2])));
            if (!append_scalar(chunks, ("shaking_" + kind).c_str(), stress, true) ||
                !append_displacement(chunks, most > 1e-12 ? 0.15 * diagonal / most : 1.0, movement))
                return {};
        }
        if (chunks.empty()) return {};
        why = "the plot could not be stored";
        const std::string uri = publish_surface(fs, chunks);
        if (!uri.empty()) why.clear();
        return uri;
    } catch (...) {
        return {};
    }
}

std::string thermal_overlay(const std::vector<double>& vol_points,
                            const std::vector<int>& tets, int nodes_per_elem,
                            const std::vector<double>& temperature,
                            const std::vector<double>& envelope_max, std::string& why,
                            const std::vector<ThermalFrame>& frames) {
    try {
        chudware::prof::phases::StudyScope _study("overlay_thermal");
        why = "the outer surface of the mesh could not be built";
        const FeaSurface fs = fea_surface_body(vol_points, tets, nodes_per_elem);
        const size_t vol_nodes = vol_points.size() / 3;
        if (fs.body.pos.empty() || fs.surf_to_vol.empty()) return {};
        why = "the mesh surface has too many triangles to draw; use a coarser mesh";
        if (!overlay_within_cap(fs.body, "thermal_overlay")) return {};
        why = "a result field is incomplete or holds invalid values";
        std::vector<std::vector<uint8_t>> chunks;
        std::vector<double> t_s;
        if (!map_to_surface_direct(fs.surf_to_vol, temperature, vol_nodes, 1, t_s) ||
            !append_scalar(chunks, "temperature", t_s, false))
            return {};
        if (!envelope_max.empty() &&
            (!map_to_surface_direct(fs.surf_to_vol, envelope_max, vol_nodes, 1, t_s) ||
             !append_scalar(chunks, "temperature_peak", t_s, false)))
            return {};
        const size_t fits = std::max<size_t>(2, kMaxFrameBytes / (4 * fs.surf_to_vol.size()));
        const size_t shown = std::min(frames.size(), fits);
        for (size_t k = 0; shown > 1 && k < shown; ++k) {
            const ThermalFrame& frame = frames[k * (frames.size() - 1) / (shown - 1)];
            char name[48];
            std::snprintf(name, sizeof name, "temperature@%.9g", frame.t_s);
            if (!map_to_surface_direct(fs.surf_to_vol, frame.temperature, vol_nodes, 1, t_s) ||
                !append_scalar(chunks, name, t_s, false))
                return {};
        }
        why = "the plot could not be stored";
        const std::string uri = publish_surface(fs, chunks);
        if (!uri.empty()) why.clear();
        return uri;
    } catch (...) {
        return {};
    }
}

}  // namespace chudware::sim
