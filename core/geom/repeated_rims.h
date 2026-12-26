// Holes that the kernel's STEP reader gives two rims.
#pragma once

#include <TopoDS_Shape.hxx>

namespace geom {

// Where a boss touches the edge of its plate, OCCT's STEP reader can walk the rim of the boss twice,
// the second time on new edges, although the file holds it once. The plate then has two holes on one
// spot, which count twice in the volume, and the wall of the boss runs round its rim twice.
// Returns `shape` with each such rim once, or `shape` itself when there is none.
TopoDS_Shape without_repeated_rims(const TopoDS_Shape& shape);

}  // namespace geom
