#pragma once

#include <Bnd_Box.hxx>
#include <TopoDS_Shape.hxx>

namespace geom {

// The box BRepBndLib::AddOptimal(shape, box, false, with_tolerance) gives an empty box.
// OCCT searches every curved face numerically; this searches only the faces that can
// reach the outside, which on a detailed part is a few of thousands.
Bnd_Box optimal_box(const TopoDS_Shape& shape, bool with_tolerance);

}  // namespace geom
