#pragma once

#include <Bnd_Box.hxx>
#include <TopoDS_Shape.hxx>

namespace geom {

// Exact (analytic, mesh-free) bounds of `shape` with no gap, as BRepBndLib::AddOptimal reports
// them. AddOptimal bounds every face on its own, and for a torus or a spline that is a numeric
// optimization costing tens of milliseconds: a body with a few hundred fillet faces took
// seconds. Only the faces that can reach the outside of the shape are optimized here.
//
// `with_tolerance` widens the box by the tolerances of its faces and edges, so it surely
// encloses the shape, and equals AddOptimal's. Without it a face reaching at most
// Precision::Confusion() further may be left out: a fillet tangent to the top face reaches that
// face's plane to within rounding, and the optimizer itself resolves no finer.
Bnd_Box optimal_box(const TopoDS_Shape& shape, bool with_tolerance);

}  // namespace geom
