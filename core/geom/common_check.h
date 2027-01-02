#pragma once

#include <Bnd_Box.hxx>
#include <TopoDS_Shape.hxx>

#include <optional>
#include <vector>

// A Boolean Common of bodies that nearly coincide can come back empty, or with solids missing,
// while it is valid and has no warning. Its volumes cannot show it: the Cuts of the same pair
// then keep the missing material, so common + cut still adds up to the whole body.
namespace chudware::geom {

class LineMeshes;

// The volume that `a` and `b` share, measured along lines (line_volumes.h), when that proves
// `common` wrong; nothing when `common` can be right. Most pairs only pay for a few points just
// inside either surface: one that lies in both bodies must lie in `common`. `faces_a` and
// `faces_b` are the boxes of the faces in TopExp_Explorer order; empty: not known. `meshes` keeps
// what the lines were drawn through, for another check of the same bodies.
std::optional<double> corrected_common_volume(const TopoDS_Shape& a, const TopoDS_Shape& b,
                                              const TopoDS_Shape& common,
                                              const std::vector<Bnd_Box>& faces_a = {},
                                              const std::vector<Bnd_Box>& faces_b = {},
                                              LineMeshes* meshes = nullptr);

// Whether a Cut left in `result` some of the material that `a` shares with `b`. The same
// failure: the kernel can hand back all of `a` as a valid result.
bool cut_left_material(const TopoDS_Shape& a, const TopoDS_Shape& b, const TopoDS_Shape& result);

// The same volume when there is no Common to check. Nothing when the lines cannot tell it from
// zero, or do not fit the bodies.
std::optional<double> shared_volume_by_lines(const TopoDS_Shape& a, const TopoDS_Shape& b,
                                             LineMeshes* meshes = nullptr);

}  // namespace chudware::geom
