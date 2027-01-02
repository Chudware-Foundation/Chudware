// File import/export — C++ port of engine/doc/formats.py over OCCT's data-exchange
// toolkits (TKDESTEP / TKDEIGES / TKDESTL / TKRWMesh / TKXCAF …).
//
// B-rep lanes (P20): STEP / IGES / BREP read+write.
// Mesh lanes (P27, this increment): STL / OBJ / PLY / glTF / GLB read+write.
//   * EXPORT: surviving solids are tessellated (BRepMesh, Python defaults) and written
//     out as triangle meshes — STL via RWStl with native-pole exclusion and exact
//     serialized solid-closure checks, OBJ/PLY via deterministic hand writers,
//     glTF/GLB via OCCT's RWGltf_CafWriter (XCAF doc carrier).
//   * IMPORT: the triangle soup is read (RWStl/RWObj/RWGltf reader or the hand PLY
//     reader) into a Poly_Triangulation, then SEWN into a shell and (when closed)
//     promoted to a SOLID — the C++ analogue of the Python oracle's "as_solid"
//     conversion. The resulting TopoDS_Shape flows through the SAME import-feature
//     pipeline as a B-rep body (volume / bbox / AICM tessellation all work unchanged),
//     so the C++ core has no separate MeshBody type: a mesh becomes a real B-rep body
//     on import.
//
// Optional/proprietary lanes: 3MF and 3DM compile when their provisioned libraries are present.
// Modern SolidWorks parts/assemblies import portably from saved display tessellations, with
// Windows COM -> STEP preferred for exact analytic B-rep; Parasolid still requires COM.
#pragma once

#include <array>
#include <map>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

#include <TopoDS_Shape.hxx>

class DESTEP_Parameters;
class STEPControl_Writer;

namespace chudware::doc {

// Detect the format code from a path's extension: "step"/"iges"/"brep"/"stl"/"obj"/
// "ply"/"gltf"/"glb"/"3mf"/"3dm"/"sldprt"/… (mirrors formats.py::_EXT_TO_FORMAT).
// Throws OpError("invalid_op") on an unknown extension.
std::string detect_format(const std::string& path);

// One row of the import/export format matrix (port of formats.py::FormatInfo). The
// host builds its File > Open/Import/Export filters from this via the doc_formats
// RPC, so the UI never lists a format the engine can't handle (and vice-versa).
//   lane: "brep" (OCCT solids) | "mesh" (triangle soup) | "rhino" | "proprietary"
struct FormatInfo {
    std::string fmt;                 // format key, e.g. "step"
    std::string label;               // human label, e.g. "STEP"
    std::vector<std::string> exts;   // extensions incl. leading dot, primary first
    std::string lane;
    bool can_import = true;
    bool can_export = true;
};

// The full format matrix in registry order — a byte-parity port of formats.py::
// FORMAT_REGISTRY (the doc_formats RPC payload source). Single source of truth;
// detect_format's extension map is a projection of these entries.
const std::vector<FormatInfo>& format_registry();

// True iff COM automation of SolidWorks is opted into (CHUDWARE_SOLIDWORKS_COM=1) and
// SldWorks.Application is registered. Cheap registry probe; never launches SolidWorks.
// Always false off Windows.
bool solidworks_available();

// SolidWorks/Parasolid → STEP via SolidWorks COM (port of engine/doc/formats_solidworks.py
// sw_com_export_step). Opens `src_path` (.sldprt/.sldasm/.x_t/.x_b — SolidWorks reads
// Parasolid) invisibly, Save-As STEP to a temp file, closes the doc, and returns the STEP
// path for the normal B-rep import lane. Throws OpError("import_failed") with an actionable
// "Save As STEP" message when SolidWorks/COM is unavailable or the automation fails.
std::string sw_export_step(const std::string& src_path);

// Convert a DWG through LibreDWG's `dwg2dxf` (dwg.h). Public only so the focused native
// boundary test can verify literal argv handling; callers normally use import_bodies.
std::string dwg_to_temp_dxf(const std::string& path);

// Number of ENTITIES-section entities in an ASCII DXF (block definitions excluded). The DWG
// writer uses it to prove a written file re-reads completely.
std::size_t dxf_entity_count(const std::string& path);

// A raw triangle-soup mesh (the C++ analogue of engine/doc/mesh_body.py::MeshBody used
// only internally by the mesh readers/writers — the public body model stays TopoDS).
// `verts` is N*3 doubles (x,y,z row-major); `tris` is M*3 0-based vertex indices.
// Shading normals are NOT carried here: the mesh lane derives smooth per-vertex normals
// from the triangle soup itself (mesh_to_shape, 40 deg crease angle), because the only
// authored normals any reader ever recovered — SolidWorks' saved display strips — measured
// wrong on real parts.
struct MeshData {
    std::vector<double> verts;     // 3*N
    std::vector<uint32_t> tris;    // 3*M (0-based)
    std::size_t vertex_count() const { return verts.size() / 3; }
    std::size_t triangle_count() const { return tris.size() / 3; }
};

// Tessellation quality controls for mesh-format export (STL/OBJ/PLY/3MF/glTF/3DM).
// Defaults reproduce the historical hardcoded behaviour (0.05mm linear / 0.35rad
// angular, absolute deflection, binary STL) so callers that don't set them are
// unchanged.
struct TessOptions {
    double lin_deflection = 0.05;  // max chord deviation; mm (absolute) or a fraction (relative)
    double ang_deflection = 0.35;  // max normal deviation, radians
    bool relative = false;         // scale linear deflection by each edge size (size-robust)
    bool ascii = false;            // STL only: ASCII vs binary container
    int units = 4;                 // dxf/dwg/sat: $INSUNITS code of the written coordinates
};

// Millimetres per unit of a DXF $INSUNITS code (0 = unitless counts as mm). Throws
// OpError("invalid_op") on an unknown code.
double insunits_mm(int code);

// "mm" | "in" | "ft" | "cm" | "m" | "um" | "mil" | "dm" (or a numeric code) -> $INSUNITS code.
// Throws OpError("invalid_op") naming the accepted values.
int parse_units(const std::string& units);

// Tessellate a TopoDS_Shape (solid or shell) into a triangle soup at the given
// tessellation quality (defaults to 0.05mm linear / 0.35rad angular). Used by the mesh
// writers. The existing triangulation is cleared first so the requested deflection is
// honored exactly even if the shape was previously meshed at a different quality.
// Tangent boundary cusps are sampled on their exact curves before face meshing;
// located instances of shared native edges use synchronized parameter samples.
// This prevents overlapping chords without modifying the source B-rep.
MeshData shape_to_mesh(const TopoDS_Shape& shape, const TessOptions& tess = TessOptions{});

// BRepMesh can lay a facet A-B-M with M on the line A-B, along a face boundary that a vertex
// divides. It covers no area, so an STL reader may drop it and leave the two sides unmatched.
// Swapping its long edge A-B for M-D, D being the far corner of the facet beyond A-B, keeps
// every node and the same outline. `solid[i]` is the solid facet i belongs to; facets of
// different solids are never joined. Returns the index of a facet that has no such neighbour,
// or -1 when none is left.
std::ptrdiff_t flip_flat_facets(std::vector<std::array<int, 3>>& facets,
                                const std::vector<int>& solid,
                                const std::vector<std::array<double, 3>>& points);

// Count the triangles/vertices a mesh export would produce at the given quality, without
// writing a file. Returns {triangles, vertices} summed over the bodies. Used by the GUI
// export dialog's live estimate.
std::pair<std::size_t, std::size_t> estimate_tessellation(
    const std::vector<TopoDS_Shape>& bodies, const TessOptions& tess = TessOptions{});

// Read a mesh file into a triangle soup (no sewing). Supported fmt: stl/obj/ply/gltf/
// glb/3mf. Throws OpError("import_failed") on an unsupported format or a read failure.
MeshData read_mesh(const std::string& path, const std::string& fmt);

// Read a mesh file into its RAW per-object (name, triangle-soup) list — NO sewing,
// NO concatenation, NO welding. For 3MF this is one entry per mesh object, the exact
// shape the Python oracle's _import_3mf returns. Used by the bit-parity gate to
// compare the raw lib3mf extraction (vertex coords + triangle indices + names) against
// the Python lib3mf path. Other mesh formats return a single ("<stem>", soup) entry.
std::vector<std::pair<std::string, MeshData>> read_mesh_raw(const std::string& path,
                                                            const std::string& fmt);

constexpr std::size_t kAnyMeshSize = std::numeric_limits<std::size_t>::max();

// The memory the bodies from one mesh file need until the document with them is saved, which is
// when they take the most. Each face of such a body takes far more than its triangle did, so a
// scan that is small as a file may not fit as a body.
class MeshMemory {
public:
    void next_mesh() { earlier_ = needed_; }
    // Counts the body about to be built from the current mesh. Throws OpError("mesh_too_large")
    // with the reason "memory" when it and those before it need more than is free.
    void admit(std::size_t triangles, std::size_t faces, std::size_t edges);

private:
    std::uint64_t earlier_ = 0, needed_ = 0, free_ = 0;  // free_: when the first body was counted
    bool started_ = false;
};

// Build a TopoDS_Shape from a triangle soup. A welded, closed, consistently wound single-
// shell mesh becomes a SOLID directly, one planar face per coplanar triangle set (curved
// regions stay faceted); any other soup is sewn into a shell and promoted to a SOLID when
// the shell is closed (the "as_solid" path). Empty mesh -> a null shape. A soup that needs
// sewing and has more than `max_sewn_triangles` triangles throws OpError("mesh_too_large").
// `memory`: also refuse a body that needs more memory than is free, before building it.
TopoDS_Shape mesh_to_shape(const MeshData& mesh,
                           std::size_t max_sewn_triangles = kAnyMeshSize,
                           MeshMemory* memory = nullptr);

// Sewing limit for opened/imported mesh files (STL/OBJ/PLY/glTF). Sewing is super-linear
// in triangle count (an open 100k-triangle grid sews in 25 s, a scan of that size far
// slower), so a larger open or non-manifold mesh is refused instead of tying up the engine.
constexpr std::size_t kMaxSewnMeshTriangles = 50000;

// Write surviving solid and non-solid bodies to `path` in `fmt`. Supported: step, iges,
// brep, stl, obj, ply, gltf, glb, 3mf, 3dm, dxf, dwg, sat (mesh formats tessellate at `tess`).
// DXF/DWG write solid/shell bodies as editable ACIS 3DSOLID/BODY entities (DXF R2000, DWG
// R2000) and 2D/wire bodies as LINE/ARC/CIRCLE/polylines, one layer per body when there are
// several; SAT writes ACIS 7.0 text. These three write coordinates in `tess.units`.
// Bodies are merged into one compound for the B-rep writers (mirrors formats.py::
// _shapes_to_export_list). Throws OpError("export_failed") on an unsupported format or
// a writer failure. Returns the absolute path written.
// The saved native document a STEP export was written from. A STEP export carries it in
// FILE_DESCRIPTION, so importing that file later can tell that the source has since changed
// and the export is stale (a re-export from the STEP would ship old geometry).
struct ExportProvenance {
    std::string source;    // absolute path of the saved .step+ (the file stores it relative to itself)
    std::string doc_hash;  // stepplus_doc_hash of the exported document revision
};
// Optional STEP occurrence labels align with input bodies, before splitting disjoint solids.
// The IGES writer reads its file back to prove it; `readback` receives those bodies.
std::string export_bodies(const std::vector<TopoDS_Shape>& bodies,
                          const std::string& path, const std::string& fmt,
                          const TessOptions& tess = TessOptions{},
                          const ExportProvenance& provenance = ExportProvenance{},
                          const std::vector<std::string>& step_names = {},
                          std::vector<std::pair<std::string, TopoDS_Shape>>* readback = nullptr);

// The provenance a Chudware STEP export carries, or nullopt for any other STEP file.
std::optional<ExportProvenance> read_step_provenance(const std::string& path);

// Read solid and non-solid bodies from `path`. Supported: step (multi-body), iges (sewn+healed),
// brep, mesh formats stl/obj/ply/gltf/glb/3mf/3dm (sewn into a shell/solid),
// dxf/dwg (one 2D profile body of faces + wires, one mesh body per layer of
// 3DFACE/POLYFACE/mesh entities, and one exact B-rep body per ACIS 3DSOLID/BODY/REGION/
// SURFACE entity; INSERT blocks expanded), sat (ACIS .sat/.sab) and
// modern sldprt/sldasm saved-display tessellations. Returns (name, shape) pairs in file
// order; SolidWorks assemblies retain flattened hierarchy/instance path names and world
// transforms. Partial STEP/IGES transfer returns surviving bodies only when `warnings`
// is supplied; otherwise it refuses rather than silently losing source roots.
// `source_units` (optional) receives the file's drawing units as a DXF $INSUNITS code
// (1 inch, 4 mm, ...) for dxf/dwg/sat, 0 when unknown or another format.
// Throws OpError("import_failed") on an unsupported format, malformed stream,
// unavailable optional dependency, or empty result. x_t/x_b must route through COM -> STEP.
std::vector<std::pair<std::string, TopoDS_Shape>> import_bodies(
    const std::string& path, const std::string& fmt,
    std::vector<std::string>* warnings = nullptr, int* source_units = nullptr);

// The kernel's own STEP, IGES and BREP readers, in this process: for a file Chudware has just
// written, and inside the worker import_bodies hands every other file to. With `stream`, a STEP
// file's contents come from there and `path` only names it.
std::vector<std::pair<std::string, TopoDS_Shape>> read_kernel_bodies(
    const std::string& path, const std::string& fmt,
    std::vector<std::string>* warnings = nullptr, std::istream* stream = nullptr);

// Keep solid body ordinals stable, then append uncovered non-solid remnants.
// Shapes without solids retain their existing whole-shape grouping.
std::vector<TopoDS_Shape> split_import_bodies(const TopoDS_Shape& shape);

// What to hand a STEP writer for `unit`. OCCT's reader can take a patch of sphere that holds
// the sphere's poles for the whole sphere: the solid still passes BRepCheck but has a wrong or
// negative volume. Such faces are rebuilt on another axis here; `shape` is then only good for
// writing. `pcurves` is false when no axis helped and the parametric curves are better left
// out. Only units with a spherical face are test-written; others are returned at once.
struct StepUnit {
    TopoDS_Shape shape;
    bool pcurves = true;
};
StepUnit step_unit(const TopoDS_Shape& unit);

// step_unit() for the units of one file. Placed copies of one shape (same TShape, different
// Location) are decided once: whether the reader keeps a patch of sphere does not depend on
// where the solid sits, and the test write behind that decision is most of the cost of
// writing an assembly whose components repeat.
class StepUnits {
public:
    StepUnit get(const TopoDS_Shape& unit);

private:
    std::map<std::pair<const void*, int>, StepUnit> decided_;
};

// Whether a solid occurs more than once in `units`, under different Locations, and can be written
// once: OCCT shares by TShape alone, so not when one occurs both forward and reversed.
bool repeats_a_solid(const std::vector<TopoDS_Shape>& units);

// Call this once on every new STEP writer, still under lock_step_tables. The kernel's writers all
// take their settings from one object of the process, so what one of them sets also holds for those
// of other threads. This gives `writer` one of its own. It also keeps the writer from printing its
// statistics.
void isolate_step_writer(STEPControl_Writer& writer);

// Call this before each transfer with the shapes it takes, after isolate_step_writer. Before it
// writes a face the kernel compares every two of its loops, to separate those that share a corner.
// That takes the square of the number of holes, and is left out when no two loops do.
void choose_step_preparation(STEPControl_Writer& writer, const std::vector<TopoDS_Shape>& shapes);

// Transfer `units` as a STEP assembly: each distinct solid once, each occurrence as a usage of it
// with its own placement. `labels`, one per unit or none, name the occurrences (empty: no name).
// Without `graph` the kernel makes no graph of the entities, which only STEPControl_Writer::Write
// needs.
bool transfer_step_assembly(STEPControl_Writer& writer, DESTEP_Parameters params,
                            const std::vector<TopoDS_Shape>& units,
                            const std::vector<std::string>& labels = {}, bool graph = true);

// Serialize a shape to a base64-encoded OCCT BREP blob, and back. Used to BAKE imported
// geometry directly into the .step+ container (document.json) so a saved assembly no
// longer depends on the original source file surviving on disk (Bug N-8). The BREP is the
// kernel's own lossless format, so the round-trip is exact. brep_b64_to_shape returns a
// null shape on a malformed/empty blob, and says why in `why`. A blob this computer did not
// write is read by the worker (doc/foreign_shapes.h).
std::string shape_to_brep_b64(const TopoDS_Shape& shape);
TopoDS_Shape brep_b64_to_shape(const std::string& b64, std::string* why = nullptr);

}  // namespace chudware::doc
