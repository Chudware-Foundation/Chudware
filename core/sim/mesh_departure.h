// How far does a finished mesh depart from the CAD part it was made from?
#pragma once

#include "sim/mesher.h"

#include <geom/cad_model.hpp>
#include <geom/cad_topology.hpp>

namespace chudware::sim {

// Measures CAD corners against boundary nodes, sharp CAD edges against boundary
// edges, and points on the CAD faces against the boundary itself. Straight
// elements may cut the arc of a curve; that sag is allowed for from the
// curvature, everything else is a departure. Then the boundary nodes against the
// CAD faces, where no sag is allowed for. The mesh is read in its delivered form,
// corner nodes only.
CadDeparture measure_cad_departure(const polymesh::geom::CadModel &cad,
                                   const polymesh::geom::CadTopology &topology,
                                   const MeshOut &mesh);

} // namespace chudware::sim
