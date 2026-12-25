#pragma once

// Flat faces made wider by the same distance all round. BRepOffsetAPI_MakeOffset does this for
// simple outlines only: of the letters and digits of a common font it gets one in seven wrong.

#include <vector>

#include <TopoDS_Face.hxx>

namespace geom {

// Everything within `by` of `faces`, which lie in one plane and face the same way, as faces in
// that plane bounded by lines and arcs. Outside corners of up to 90 degrees stay sharp, others are
// rounded. Curves other than lines and circles are followed to a thousandth of `by`. Empty when
// the outline does not close.
std::vector<TopoDS_Face> widened_outline(const std::vector<TopoDS_Face>& faces, double by);

}  // namespace geom
