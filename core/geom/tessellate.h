// OCCT tessellation -> AICM (contract: contracts/mesh_format.md). Ported from the
// Python tessellate_body now in services/sim/tessellate.py; the defaults here have
// since moved on (size-relative linear deflection, display-quality tiers below).
// Meshes a TopoDS_Shape with BRepMesh_IncrementalMesh and emits an aicm::AicmBody:
// per-face contiguous triangle ranges, edge polylines, B-rep vertices. The
// resulting body is serialized by geom/aicm.{h,cpp}; host/src/render/aicm_loader
// is the round-trip consumer.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "geom/aicm.h"

class TopoDS_Face;
class TopoDS_Shape;
class gp_Trsf;

struct IMeshTools_Parameters;

namespace geom {

// Size-relative default linear deflection:
// clamp(bbox_diag * 6e-4, 0.02 mm, 1.0 mm). A ~50 mm part (diag ~86.6 mm) lands
// on ~0.05 mm — the old fixed default — so small/medium parts keep their prior
// mesh density, while multi-metre parts no longer mesh at millions of triangles.
// Falls back to 0.05 mm when the shape has no measurable bbox.
double auto_linear_deflection(const TopoDS_Shape& shape);

// ---- display tessellation quality (viewport / render smoothness) --------------
// One knob for "how smooth does the DISPLAY mesh look", used by the document
// compile AICM build and every session tessellation path. Imported real B-rep
// (frame tubes, 508 mm wheels) rendered visibly faceted at the historical
// Draft numbers: a 2.6 m frame meshed at a 1.0 mm chord with ~0.35 rad angular
// deflection (~18 segments per full circle). Finer tiers scale BOTH terms down.
//
//   tier     | lin = clamp(bbox_diag * rel, floor, ceil) mm      | ang (rad)
//   ---------|--------------------------------------------------|----------
//   Draft    | rel 6.0e-4, floor 0.02,  ceil 1.0                | 0.35
//   Standard | rel 3.0e-4, floor 0.01,  ceil 0.5                | 0.20
//   Fine     | rel 1.5e-4, floor 0.005, ceil 0.25               | 0.10
//
// Fine is the default (see default_display_quality). tessellate_body still
// applies its kDisplayMaxAngularDeflection ceiling, so Draft's 0.35 rad is
// bounded to that clamp and Draft/Standard differ in chord tolerance only.
enum class DisplayQuality { Draft = 0, Standard = 1, Fine = 2 };

// BRepMesh tolerances for one quality tier applied to one shape (mm, radians).
struct DisplayDeflections {
    double lin = 0.0;
    double ang = 0.0;
};
DisplayDeflections display_deflections(DisplayQuality q, const TopoDS_Shape& shape);

// Wire names: "draft" | "standard" | "fine". parse returns false (leaving `out`
// untouched) for anything else, so an RPC can refuse instead of guessing.
const char* display_quality_name(DisplayQuality q);
bool display_quality_parse(const std::string& name, DisplayQuality& out);

// Process default for a new document: `CHUDWARE_DISPLAY_QUALITY` (draft|standard|
// fine) when set to a valid name, else Fine. Read once and cached, so headless
// renders and the GUI in the same process agree.
DisplayQuality default_display_quality();

// Populate the same per-face triangulations as tessellate_body, without extracting
// or allocating an AICM packet. Component compilers retain these exact meshes for
// the final assembly display pass rather than serializing discarded part packets.
// Spline-bearing shapes use a deflection-relative minimum mesh edge size to
// bound OCCT's refinement of highly segmented surfaces, capped for round edges.
// This affects display triangulation only, never the underlying B-rep.
DisplayDeflections mesh_body(const TopoDS_Shape& shape, double lin_deflection = 0.0,
                              double ang_deflection = 0.35);

// How to make a large flat face's display mesh again, to the last bit, once it was taken off the
// face to save memory. Its edges keep their nodes on the faces next to it, and the triangles are
// an eighth of the mesh; without those it takes a few times longer.
class FlatMesh {
public:
    // What the mesh of such a face takes, about. 0 for any other face or mesh.
    static std::size_t bytes(const TopoDS_Face& face);
    // Nothing when the face's mesh could not be made again exactly.
    static std::optional<FlatMesh> describe(const TopoDS_Face& face);
    // Whether the mesh described is on the face.
    bool on() const;
    void take_off();
    // Faces that were meshed again in the meantime are left as they are.
    static void put_back(const std::vector<FlatMesh*>& meshes);
    // The triangles kept of a mesh that is off.
    std::size_t triangle_bytes() const;
    void drop_triangles();

private:
    struct Recipe;
    std::shared_ptr<const Recipe> recipe_;
};

// Tessellate one OCCT shape into an AICM body.
//   lin_deflection / ang_deflection : BRepMesh tolerances (mm, radians).
//   lin_deflection <= 0 (the default) selects the size-relative auto value
//   (auto_linear_deflection above); an explicit positive value wins unchanged.
//   ang_deflection default 0.35 rad (as services/sim/tessellate.py). metallic/roughness
//   fill the C32-A trailer.
aicm::AicmBody tessellate_body(const TopoDS_Shape& shape, uint32_t body_id,
                               const std::string& name, const float color[3],
                               double lin_deflection = 0.0,
                               double ang_deflection = 0.35,
                               float metallic = 0.0f, float roughness = 0.5f);

// Rigidly transform an already-tessellated body IN PLACE: positions, normals
// (rotation only), edge polylines and B-rep vertex records. Lets the assembly
// path tessellate each component ONCE in its local frame, cache the AicmBody,
// and emit per-instance world meshes with a cheap vertex walk instead of
// re-running BRepMesh per open/re-solve. Rigid transforms only (no scale/mirror
// — callers keep the tessellate-the-world-shape path for those).
void transform_body_rigid(aicm::AicmBody& body, const gp_Trsf& t);

// --- tessellation micro-profiling (opt-in; near-zero when unread) ---------------
// Splits tessellate_body's wall time into the BRepMesh meshing pass vs the
// triangle/edge extraction that builds the AicmBody, so the compile profiler can
// tell whether an incremental edit's tessellation cost is meshing (geometry truly
// changed) or extraction (re-walking unchanged faces — the reuse opportunity).
// Per-compiling-thread accumulators; reset before the document's sequential
// tessellation phase, read after it.
struct TessTiming {
    double mesh_ms = 0.0;
    double extract_ms = 0.0;
    long bodies = 0;
    long faces = 0;

    TessTiming operator-(const TessTiming& o) const {
        return {mesh_ms - o.mesh_ms, extract_ms - o.extract_ms, bodies - o.bodies, faces - o.faces};
    }
};
void tess_timing_reset();
TessTiming tess_timing_read();
void tess_timing_add(const TessTiming& other);  // what another thread did for this one

// Meshes a shape as asked, leaving faces alone that have such a mesh already.
using Mesher = std::function<void(const TopoDS_Shape&, const IMeshTools_Parameters&)>;

// Mesh with `mesher`, except flat faces with a long boundary, such as a plate with hundreds of
// holes, which the kernel takes seconds for: they are cut into triangles between the nodes that
// the faces beside them have on the shared edges. `mesher` gets those it cannot do. The deflection
// must not be relative.
void mesh_with_flat_faces_apart(const TopoDS_Shape& shape, const IMeshTools_Parameters& params,
                                const Mesher& mesher);

}  // namespace geom
