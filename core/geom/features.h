// Minimal OCCT feature builders (stand-ins for the real sketch->profile compilers,
// which arrive later with the doc model). Each returns a TopoDS_Shape suitable for
// geom::tessellate_body. Used by core/tests/test_geom_aicm.cpp.
#pragma once

#include <vector>

#include <Eigen/Dense>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Wire.hxx>

namespace geom {

// Axis-aligned box of size dx x dy x dz with its min corner at the origin
// (BRepPrimAPI_MakeBox). A canonical 6-plane / 12-edge / 8-vertex solid.
TopoDS_Shape make_box(double dx, double dy, double dz);

// Extrude a w x h rectangle (in the world XY plane, min corner at origin) along +Z
// by `depth`: BRepBuilderAPI_MakePolygon -> MakeFace -> BRepPrimAPI_MakePrism.
// Geometrically equivalent to a box, but built through the sketch->prism path.
TopoDS_Shape extrude_rect(double w, double h, double depth);

// Extrude a planar face along `dir` (unit) by `depth`. If `mid_plane`, the solid
// is centered on the face's plane: the face is first translated by -dir*depth/2
// and then prismed the full depth, so the result straddles the sketch symmetrically
// (SolidWorks "Mid Plane" end condition). BRepPrimAPI_MakePrism under the hood.
TopoDS_Shape extrude_face(const TopoDS_Face& face, const Eigen::Vector3d& dir,
                          double depth, bool mid_plane = false);

// Revolve a planar face `angle_rad` about the axis (point + unit direction):
// BRepPrimAPI_MakeRevol about a gp_Ax1. Angle in radians (CCW about axis_dir).
// A profile offset from the axis sweeps a tube/annulus (matches revolve.py).
TopoDS_Shape revolve_face(const TopoDS_Face& face, const Eigen::Vector3d& axis_pt,
                          const Eigen::Vector3d& axis_dir, double angle_rad);

// --- primitives (centered on the origin, matching engine/doc/features/primitives.py
//     default Align.CENTER) — the SolidWorks base-primitive features. ---
TopoDS_Shape make_box_centered(double l, double w, double h);
TopoDS_Shape make_cylinder_centered(double r, double h);   // axis +Z, z in [-h/2, h/2]
TopoDS_Shape make_sphere(double r);                         // centered at origin
TopoDS_Shape make_cone_centered(double r1, double r2, double h);  // axis +Z, centered
TopoDS_Shape make_torus(double major_r, double minor_r);   // axis +Z, centered

// Build a rib slab from an OPEN contour wire (the rib's top trace): each contour
// edge is extruded along the in-plane drop direction (perpendicular to the contour,
// flipped toward `toward`) by `reach` into a silhouette face, then thickened to
// `thickness` centered on the sketch plane (along `normal`). Returns the unfused,
// untrimmed slab (the caller trims to the body bbox + fuses). Empty on failure.
// Port of the parallel/centered path of engine/doc/features/rib.py.
TopoDS_Shape make_rib_slab(const TopoDS_Wire& contour, const Eigen::Vector3d& normal,
                           const Eigen::Vector3d& toward, double thickness, double reach);

// An axis-aligned box with min corner at (x,y,z) and size dx x dy x dz (for bbox
// clipping). Empty on non-positive size.
TopoDS_Shape make_box_at(double x, double y, double z, double dx, double dy, double dz);

// Convert a filled planar profile `face` into a thin-WALL ring face. `outer_off` /
// `inner_off` are signed offsets (mm) applied to the face's outer wire to form the
// ring's outer + inner boundaries (positive = outward, negative = inward); the result
// is Face(outer, inner-as-hole). Port of
// engine/doc/features/extrude.py::_thin_profile_face (Kind.INTERSECTION sharp-corner
// 2D wire offset). Null face on failure (e.g. thickness too large for the profile).
TopoDS_Face thin_ring_face(const TopoDS_Face& face, double outer_off, double inner_off);

// Extrude planar `face` along unit `dir` by `depth` with a DRAFT taper of `taper_deg`
// degrees. Positive taper narrows the profile toward the extrude direction (SolidWorks
// "draft inward"); negative grows it. Built as a loft between the base profile and a
// top profile offset by depth*tan(taper) (inward for +), so it matches build123d
// extrude(..., taper=). Null shape on failure. If `face` has inner (hole) wires they
// are tapered too. `mid_plane` centers the taper symmetrically about the sketch plane.
TopoDS_Shape extrude_face_tapered(const TopoDS_Face& face, const Eigen::Vector3d& dir,
                                  double depth, double taper_deg, bool mid_plane = false);

// Sweep a planar profile face (outer boundary + hole wires) along a spine wire
// using BRepOffsetAPI_MakePipeShell — the general, robust sweeper that handles
// curved/helical spines, caps the ends into a solid, and carves swept holes so a
// washer profile yields a hollow tube (threads/pipes). `orientation` selects the
// frame law: 0=follow_path (CorrectedFrenet, default), 1=frenet, 2=keep_normal.
// Falls back to BRepOffsetAPI_MakePipe on shell failure. The profile should sit at
// the spine start, roughly perpendicular to its tangent (SolidWorks pierce rule).
// Empty shape only when every strategy fails.
//
// `guides` supplies optional guide curve(s): a guide is an auxiliary spine that
// drives the profile's orientation + scaling as it travels (SolidWorks "Guide
// Curves"). MakePipeShell drives one auxiliary spine, so only guides.front() is
// used; when a guide is present it overrides the `orientation` frame law and the
// MakePipe fallback is disabled (that fallback cannot honour a guide, so a shell
// failure returns empty rather than silently ignoring the guide).
TopoDS_Shape sweep_profile(const TopoDS_Face& profile, const TopoDS_Wire& spine,
                           int orientation = 0,
                           const std::vector<TopoDS_Wire>& guides = {});

// Loft a solid through an ordered list of section wires (BRepOffsetAPI_ThruSections,
// isSolid=true). `ruled` makes straight transitions between sections; otherwise a
// smooth surface through every section, built with ThruSections' smoothing (degree <= 5)
// from five sections on, where a single interpolating span would swing between them.
// Needs >= 2 wires, ordered + consistently oriented along the loft direction. Empty shape
// on kernel failure. Port of engine/doc/features/loft.py's plain ThruSections path
// (guides/centerline/thin deferred).
TopoDS_Shape loft_sections(const std::vector<TopoDS_Wire>& sections, bool ruled);

// Loft an ordered set of planar faces, preserving corresponding through holes.
// Reject mismatched or ambiguous holes before returning an incomplete solid.
TopoDS_Shape loft_profiles(const std::vector<TopoDS_Face>& sections, bool ruled);

}  // namespace geom
