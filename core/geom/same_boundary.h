#pragma once

#include <TopoDS_Shape.hxx>

namespace chudware::geom {

// True when two bodies are bounded by the same surface to within `tolerance` mm, so that they fill
// the same space: each face of one lies on a face of the other that looks the same way, with the
// same outline. How a surface is split into faces, and where its seam is, does not matter.
// False when they differ and also when it cannot tell: only planes, cylinders, cones, spheres
// and tori with edges on lines, circles and ellipses are compared.
bool same_boundary(const TopoDS_Shape& a, const TopoDS_Shape& b, double tolerance);

}  // namespace chudware::geom
