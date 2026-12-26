// Where a part flows as it collapses, and how fine the mesh has to be there.
#pragma once

#include <vector>

namespace chudware::sim {

struct FlowZone {
    std::vector<double> points;  // xyz, mm: the nodes of the elements that take up the work
    double wall_mm = 0.0;        // the thinnest wall they go through
    double size_mm = 0.0;        // the length of their sides
    double volume_mm3 = 0.0;
};

// `power` is what each ten-node tet takes up in the last movement before collapse.
FlowZone flow_zone(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<double>& power);

}  // namespace chudware::sim
