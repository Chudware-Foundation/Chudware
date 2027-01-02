// core/cam/extract.h — the OCCT extraction adapter declaration. Turns a live
// B-rep part (a STEP/IGES/BREP/mesh file) into CAM geometry inputs (stock bounds,
// a triangle mesh, planar Z-section regions, and drill-hole points) that the
// OCCT-FREE operation generators consume.
//
// The DECLARATION is OCCT-free (json in / json out) so the libchudware dispatch can
// include it unconditionally; the IMPLEMENTATION (extract.cpp) is OCCT and lives
// in the chudware_doc lib (which links the OCCT data-exchange toolkits).
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace chudware {
namespace cam {

// cam_extract {path, kind, ...} -> extracted geometry.
//   kind:
//     "stock"    -> {box:{min,max}, cylinder:{base,radius,height}, bbox}
//     "mesh"     -> {mesh:{verts,tris}}                  (for 3D ops)
//     "section"  -> {regions:[Region...]}  at params.z   (planar silhouette), or at
//                   params.z_rel, a 0..1 fraction of the part height
//     "pockets"  -> {pockets:[{outer, holes, z}...]}     enclosed pockets open to +Z; z = floor
//     "sections" -> {levels:[{z, regions}...]} at params.z_levels (waterline)
//     "holes"    -> {points:[[x,y,z]...], holes:[{x,y,z,dia,depth,top_accessible}...]}
//                   points contains only round bores clear for a vertical approach from +Z.
//                   holes also describes features that require a different setup.
//     "walls"    -> {rails:[{bottom:[[x,y,z]..], top:[..]}..]}  drafted / ruled side walls for
//                   swarf: matching points on each wall's lower edge and up its rulings, the
//                   solid on the right of travel. Straight-up walls are not listed.
//     "wrap"     -> {radius, contours:[[[x,s]..]..], depth}  closed outlines on the largest
//                   cylinder about the X axis, unrolled (s = arc length, 0 at +Z), for
//                   rotary_wrap; depth reaches the next cylinder below (1 mm when none).
//     "profile"  -> {profile:[[z,x]...]}  the +X turning silhouette
//     "all"      -> stock + mesh + holes in one call
// `path` is a STEP/IGES/BREP/STL/OBJ/PLY/glTF file; without it, `doc_id` names an open part or
// assembly to read directly. Tessellation deflection via
// params.deflection (mm, default 0.1). Never throws across the boundary (returns
// {"error":...} on failure).
nlohmann::json cam_extract(const nlohmann::json& params);

// The mesh of an open document as cam_extract's "mesh", not as JSON. Returns why there is none,
// or "".
struct TriMesh;
std::string cam_part_mesh(const std::string& doc_id, double deflection, TriMesh& mesh);

// cam_sheet_metal_flat_extract {tolerance?} for the open part `doc_id` -> the developed
// blank as aicad.sheet_flat/1 raw data (contracts/cam.md): outline CCW and holes CW in a
// flat frame with its origin at the blank's lower-left corner and the sheet on
// Z = 0..thickness, one bend record per developed bend (centreline, up/down, angle, inner
// radius, allowance), the material and its tensile strength from the registry, and the
// flat -> model `frame`. Uses the part's latest flat pattern, or develops one from a copy
// of the history. Implementation: cam/sheet_extract.cpp. Returns {error, code} on failure.
nlohmann::json cam_sheet_metal_flat_extract(const std::string& doc_id,
                                            const nlohmann::json& params);

}  // namespace cam
}  // namespace chudware
