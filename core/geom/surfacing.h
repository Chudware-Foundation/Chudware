// Surfacing feature geometry — C++ port of engine/doc/features/surf_*.py.
//
// These build OPEN surface bodies (Face / Shell / Compound of shells) — sheet
// bodies with NO enclosed volume — plus the two surface->solid bridges
// (surf_thicken, and surf_knit when the sewn shell is watertight). The
// differential parity gate compares EXACT surface AREA + face/edge counts for the
// open-shell ops (volume ~= 0 is meaningless there), and exact VOLUME for the
// solid-producing ones (thicken / closed-knit), mirroring tools/cpp_surf_parity.py.
//
// PARITY DISCIPLINE: every builder mirrors the oracle's OCCT call exactly —
//   surf_planar    : the bounding sketch FACE (no thickness).
//   surf_extrude   : BRepPrimAPI_MakePrism over each boundary WIRE (side wall, no caps).
//   surf_revolve   : BRepPrimAPI_MakeRevol over the profile OUTER WIRE (open shell).
//   surf_sweep     : BRepOffsetAPI_MakePipe of the outer wire (open swept wall).
//   surf_loft      : BRepOffsetAPI_ThruSections(isSolid=false) through section wires.
//   surf_ruled     : BRepFill::Face_s between two single edges, else ruled ThruSections.
//   surf_offset    : BRepOffsetAPI_MakeOffsetShape::PerformBySimple on the face/shell.
//   surf_fill      : exact planar face or BRepFill_Filling on a closed loop.
//   surf_boundary  : same builder over the combined boundary edges.
//   surf_knit      : BRepBuilderAPI_Sewing -> shell; watertight -> MakeSolid.
//   surf_trim      : BRepAlgoAPI_Splitter face-by-face, keep a side, re-sew.
//   surf_delete_face: explode the solid, sew the KEPT faces into an open shell.
//   surf_replace_face: BOP-split the solid by the surface, keep the retained side.
//   surf_thicken   : BRepOffset_MakeOffset(Thickening=true) sheet -> solid.
#pragma once

#include <string>
#include <vector>

#include <Eigen/Dense>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Wire.hxx>

namespace geom {

// --- surf_extrude: sweep each boundary wire of a profile face into a side-wall
// shell (no caps). `dir` need not be unit; `amount` is the linear extent. When
// `mid_plane`, the wall straddles the sketch plane (-amount/2 .. +amount/2).
// Multiple profile faces / inner holes each contribute a shell into a compound.
// Empty on failure.
TopoDS_Shape surf_extrude_walls(const std::vector<TopoDS_Face>& faces,
                                const Eigen::Vector3d& dir, double amount,
                                bool mid_plane);

// --- surf_revolve: revolve each profile face's OUTER WIRE about the axis into an
// open shell (surface of revolution). `angle_rad` CCW about `axis_dir`.
TopoDS_Shape surf_revolve_walls(const std::vector<TopoDS_Face>& faces,
                                const Eigen::Vector3d& axis_pt,
                                const Eigen::Vector3d& axis_dir, double angle_rad);

// --- surf_sweep: sweep each profile face's outer wire along the spine into an
// open swept shell (BRepOffsetAPI_MakePipe, no caps).
TopoDS_Shape surf_sweep_walls(const std::vector<TopoDS_Face>& faces,
                              const TopoDS_Wire& spine);

// --- surf_loft: open lofted shell through >=2 section wires
// (BRepOffsetAPI_ThruSections, isSolid=false). `ruled` -> straight transitions.
TopoDS_Shape surf_loft_shell(const std::vector<TopoDS_Wire>& sections, bool ruled);

// --- surf_ruled: pair open single edges by the shorter endpoint connections
// and build a ruled face. Multi-edge rails use ruled ThruSections (a shell).
TopoDS_Shape surf_ruled_surface(const TopoDS_Wire& rail_a, const TopoDS_Wire& rail_b);

// --- surf_offset: parallel surface offset of the face set, signed `distance`
// along the face normals (BRepOffsetAPI_MakeOffsetShape::PerformBySimple). >1 face
// is sewn into a shell first.
TopoDS_Shape surf_offset_surface(const std::vector<TopoDS_Face>& faces, double distance);

// --- surf_fill / surf_boundary: one closed perimeter, including a single
// closed edge. G1/G2 require one supporting face per edge.
TopoDS_Shape surf_fill_patch(const std::vector<TopoDS_Edge>& edges, int continuity,
                             const std::vector<TopoDS_Face>& supports = {});

// --- surf_knit: sew the panels at tolerance `tol`. Promote only when all shells
// enclose separate, watertight solids. Otherwise preserve the complete sheet.
// `out_solid` distinguishes solid volume from surface area.
TopoDS_Shape surf_knit_bodies(const std::vector<TopoDS_Shape>& bodies, double tol,
                              bool& out_solid);

// --- surf_delete_face: explode `solid` into faces, sew back every face whose
// centroid is NOT in `delete_centroids` (within tol) -> an open shell.
TopoDS_Shape surf_delete_faces(const TopoDS_Shape& solid,
                               const std::vector<Eigen::Vector3d>& delete_centroids,
                               double tol);

// --- surf_trim: split each face of `surface` by `tool_face`, bucket the pieces
// along the tool normal, keep `keep` ("positive"|"negative"|"both"), re-sew. Sets
// `out_split_count` to the number of faces the tool actually divided.
TopoDS_Shape surf_trim_surface(const TopoDS_Shape& surface, const TopoDS_Face& tool_face,
                               const std::string& keep, int& out_split_count);

// --- non-planar split: divide solid `target` along the (possibly curved) `tool_face`
// using OCCT's general BOP splitter (BRepAlgoAPI_Splitter), returning the resulting
// positive-volume solid pieces. Empty when the face does not actually divide the body
// (a single piece comes back). C++ port of split.py::_split_by_surface. `keep` then
// buckets the pieces along the tool face's local normal at the MEDIAN projection,
// mirroring split.py::_bucket_pieces: "both" keeps all, "above" the +normal half,
// "below" the -normal half. The returned vector is the kept subset (>=1 when divided).
std::vector<TopoDS_Shape> split_solid_by_surface(const TopoDS_Shape& target,
                                                 const TopoDS_Face& tool_face,
                                                 const std::string& keep);

// --- surf_replace_face: split `solid` by the replacement `surface`, keep the
// piece(s) that do NOT carry any face at `target_centroids` (the retained side),
// fuse them into one solid. `diag` is the solid's bbox diagonal (tolerance scale).
// The replacement is tried as-is first (it may already cut clean through the
// solid); if that doesn't divide it, the tool face(s) are nudged a hair into the
// solid (handles a replacement coincident with the target face) and, for planar
// replacements, enlarged to safely span the solid (handles a replacement smaller
// than the target face's footprint) before retrying. Empty on a failure to heal
// a positive-volume solid.
TopoDS_Shape surf_replace_face_solid(const TopoDS_Shape& solid,
                                     const std::vector<Eigen::Vector3d>& target_centroids,
                                     const TopoDS_Shape& surface, double diag);

// --- surf_thicken: offset an open sheet (Face/Shell or compound) into material. `side` ∈
// "one"|"both"|"mid"; `thickness` > 0; `flip` reverses the one-side direction.
TopoDS_Shape surf_thicken_solid(const TopoDS_Shape& surface, double thickness,
                                const std::string& side, bool flip);

// --- helpers shared with document.cpp ---------------------------------------
// Surface area of a shape, and the volume of a solid, from its display mesh: right to about 0.1%.
// Faces without a mesh count with their exact geometry.
double shape_area(const TopoDS_Shape& shape);
double shape_volume(const TopoDS_Shape& shape);
// Face / edge counts (TopExp::MapShapes deduped maps).
int shape_face_count(const TopoDS_Shape& shape);
int shape_edge_count(const TopoDS_Shape& shape);
// Area centroid of a single face (for delete_face / trim bucketing).
Eigen::Vector3d face_centroid(const TopoDS_Face& f);

}  // namespace geom
