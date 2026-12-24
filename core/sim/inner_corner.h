// Sharp inner corners: CAD edges where the material fills more than a half turn. Linear elasticity
// has no finite stress there. Near the edge it grows as r^(q-1), where q follows from the angle
// alone (Williams 1952): sin(q w) + q sin(w) = 0 with w the angle of material. For a square inner
// corner q = 0.5445, so every halving of the elements raises the peak by 37 %. A headline stress
// that lies there is a figure of the mesh, not of the part.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/loose_elements.h"

class TopoDS_Shape;

namespace chudware::sim {

struct InnerEdge {
    double material_deg = 0.0;                  // 180 (flat) to 360 (a crack)
    double wall_mm = 0.0;                       // twice the volume over the surface of its body
    double on_mm = 0.0;                         // a mesh node this near lies on the edge
    std::vector<std::array<double, 3>> points;  // the edge as a polyline
};

// Inner edges of every solid of `shape` that turn by at least 15 degrees. Fifteen degrees raise
// the peak by 10 % for every halving.
std::vector<InnerEdge> sharp_inner_edges(const TopoDS_Shape& shape, double element_mm);

// A study that brings its own mesh can bring these beside it as "inner_edges".
void to_json(nlohmann::json& out, const InnerEdge& edge);
void from_json(const nlohmann::json& in, InnerEdge& edge);

// How much every halving of the elements raises the peak at such an edge: 0.37 for 270 degrees.
double inner_corner_rise(double material_deg);

// The inner edge whose corner stress each node carries, or -1. Those are the nodes on an element
// that touches the edge, over which averaging to the nodes spreads the corner, and from there on
// every node that the von Mises stress falls to, up to 0.4 of the wall: where the hot-spot method
// of the International Institute of Welding first reads a stress that no longer follows the mesh.
// Where the stress rises again, something else causes it, such as a hole beside the edge.
struct InnerCornerZone {
    std::vector<int> edge;       // empty when no node carries one
    std::vector<double> off_mm;  // distance to the nearest inner edge
};
InnerCornerZone inner_corner_zone(const std::vector<InnerEdge>& edges,
                                  const std::vector<double>& points, const std::vector<int>& tets,
                                  int nodes_per_elem, const std::vector<double>& von_mises);

// Marks the stresses and safety factors of `summary` that lie in the zone and lead the rest of the
// part by 5 % or more of the scalar and of the peak stress (mark_extremes, block "inner_corner").
// A smaller lead is not worth a mark, and a stress that runs along the edge, which does not rise
// there, never leads. Returns the sentence for the result's warnings, empty when nothing is marked.
std::string mark_inner_corner(nlohmann::json& summary, const InnerCornerZone& zone,
                              const std::vector<InnerEdge>& edges,
                              const std::vector<double>& points,
                              const std::vector<SummaryExtreme>& extremes);

}  // namespace chudware::sim
