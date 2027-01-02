// AICM v1 reader (contract: contracts/mesh_format.md). C++ counterpart of the Python
// reference writer/parser in engine/doc/tessellate.py. Parses a chunked AICM blob into a DocMesh:
// per-body tessellation with the picking metadata (per-FACE triangle ranges, per-EDGE polyline
// segments, B-rep VERTices) plus the SCLR/DISP/LINS/SEGS overlay arrays. Unknown fourccs are skipped
// by payload_len, so the loader is forward-compatible. Pure CPU — no GL here; render/id_pass and
// render/overlays build the GPU buffers from these arrays.
#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <unordered_map>
#include <string>
#include <vector>

#include "../mesh.h"

namespace render {

// One picking face: a contiguous run of triangles in the body's index buffer.
struct FaceRange {
    uint32_t face_id = 0;   // OCP TopExp face-map index (1-based, stable within a rebuild)
    uint32_t first_tri = 0; // first triangle (3 indices) belonging to this face
    uint32_t tri_count = 0;
    uint8_t surf_type = 0;  // 0 plane,1 cyl,2 cone,3 sphere,4 torus,5 bspline,6 other
};

// One picking edge: a polyline (run of points in the body's edge_pts array).
struct EdgeSegment {
    uint32_t edge_id = 0;   // OCP TopExp edge-map index
    uint32_t first_pt = 0;  // first point index into BodyMesh::edge_pts
    uint32_t pt_count = 0;
    uint8_t curve_type = 0; // 0 line,1 circle,2 ellipse,3 bspline,4 other
};

// One B-rep vertex (endpoint picking target).
struct BrepVertex {
    uint32_t vertex_id = 0; // OCP TopExp vertex-map index
    float xyz[3] = {0, 0, 0};
};

// Authored material over stable 1-based face IDs, independent of tessellation density.
struct AppearanceRegion {
    uint32_t first_face = 1;
    uint32_t face_count = 0;
    float color[3] = {0.62f, 0.70f, 0.82f};
    float metallic = 0.0f;
    float roughness = 0.5f;
};

// One renderable body: geometry + picking topology. GPU buffers are NOT here (CPU arrays only);
// the id pass / overlays upload from these.
struct BodyMesh {
    uint32_t body_id = 0;
    std::string name;
    float color[3] = {0.71f, 0.76f, 0.82f};
    // C32-A RealView material (dielectric default == pre-C32 look; absent in old AICM files).
    float metallic = 0.0f;
    float roughness = 0.5f;
    std::vector<AppearanceRegion> appearance_regions;

    uint32_t n_verts = 0;
    uint32_t n_tris = 0;
    std::vector<float> pos;     // 3*n_verts
    std::vector<float> nrm;     // 3*n_verts
    std::vector<uint32_t> idx;  // 3*n_tris (CCW outward)

    std::vector<FaceRange> faces;
    std::vector<EdgeSegment> edges;
    std::vector<float> edge_pts;  // 3*total_pts (polyline vertices referenced by EdgeSegment)
    std::vector<BrepVertex> brep_verts;

    // What only an upload reads, made on the loader thread from the arrays above. They take half
    // as much again, so a mesh kept in memory goes without (releaseUploadArrays below).
    std::vector<uint32_t> faceIds;
    std::vector<float> edgeLines;
    std::vector<uint32_t> edgeIds;
    std::vector<float> vertexPoints;
    std::vector<uint32_t> vertexIds;
    Vec3 bbMin, bbMax;
    // Fingerprint of pos, nrm, idx and edgeLines: the renderer skips an upload it already holds.
    std::array<uint64_t, 2> contentKey{};
    bool contentKeyReady = false;
    std::array<uint64_t, 2> pickKey{};  // the topology ids and B-rep vertices
};

// Per-vertex scalar overlay (Evaluate / FEA results). Stored, exposed for C16/C19; minimal use now.
struct ScalarField {
    uint32_t body_id = 0;
    std::string name;
    float vmin = 0, vmax = 0;
    std::vector<float> values;  // n == that body's n_verts (NaN = no data)
    size_t valueCount = 0;     // retained when values moves into Renderer
};

// Per-vertex displacement overlay (deformed FEA shape).
struct DispField {
    uint32_t body_id = 0;
    float scale_hint = 1.0f;
    std::vector<float> vec;  // 3*n
    size_t vectorSize = 0;     // retained when vec moves into Renderer
};

// A polyline set (streamlines / section curves), optionally with a per-point scalar.
struct LineSet {
    std::string name;
    std::vector<uint32_t> pts_per_line;
    std::vector<float> pts;     // 3*total_pts
    bool has_scalar = false;
    std::vector<float> scalar;  // total_pts (present iff has_scalar)
};

// Line segments between a body's vertices (SEGS): the outline or element edges of a result.
struct SegmentSet {
    uint32_t body_id = 0;
    std::string name;
    std::vector<uint32_t> pairs;  // 2 vertex indices per segment
};

// The whole document tessellation.
struct DocMesh {
    uint32_t version = 0;
    std::vector<BodyMesh> bodies;
    std::vector<ScalarField> scalars;
    std::vector<DispField> displacements;
    std::vector<DispField> laterDisplacements;  // DSPQ: one for each of them, or none
    std::vector<LineSet> lines;
    std::vector<SegmentSet> segments;
    bool derivedReady = false;
    std::unordered_map<uint64_t, std::array<float, 6>> faceNormalCache;
    std::unordered_map<uint64_t, std::array<float, 3>> edgeCentroidCache;
    std::unordered_map<uint32_t, std::array<float, 6>> bodyBBoxCache;
    std::unordered_map<uint64_t, std::array<float, 6>> faceBBoxCache;

    bool empty() const { return bodies.empty(); }
};

// Index of the displacement drawn with scalar `field` (nullptr = the body's first one), or -1. With
// one DISP per SCLR on the body they are pairs (contracts/mesh_format.md section 7); otherwise the
// first DISP serves every field.
int displacementFor(const DocMesh& mesh, uint32_t body_id, const ScalarField* field);

// Free the arrays only an upload reads (faceIds to vertexIds), and make them again. Without them
// derivedReady is false, and IdPass and Overlays build what they need for themselves.
void releaseUploadArrays(DocMesh& mesh);
void restoreUploadArrays(DocMesh& mesh);

// The edge polylines of a body as a line list, two points a segment.
std::vector<float> edgeLineList(const BodyMesh& body);

// Parse an AICM blob already in memory. Returns false (and sets err, clears out) for
// unsupported versions/known record sizes, truncated chunks, wide count/product
// overflows or invalid topology ranges. Counts are checked before narrowing or
// allocating; known sections must match their declared payload exactly. Trailing
// file bytes and unknown chunks remain forward-compatible.
bool parseAicm(const uint8_t* data, size_t size, DocMesh& out, std::string& err);

// Same validated decode for file thumbnails, without viewport picking buffers,
// per-face analysis or retained simulation results.
bool parseAicmThumbnail(const uint8_t* data, size_t size, DocMesh& out, std::string& err);

// Parse AICM bytes already in memory (alias of parseAicm; shared by file/mmap and web fetch).
bool loadAicmBytes(const uint8_t* data, size_t size, DocMesh& out, std::string& err);

// Convenience: map/read (native) or HTTP-fetch (web) the path/URI then parse.
// Web: aicm-cell: workspace/document grant → authenticated /files/aicm fetch.
bool loadAicmFile(const std::string& path, DocMesh& out, std::string& err);

}  // namespace render
