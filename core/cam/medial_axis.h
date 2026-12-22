// core/cam/medial_axis.h — the medial axis of a 2D region (outer boundary plus holes):
// the centres of the circles that touch the boundary in two or more places, each with
// its radius. Built from Boost.Polygon's segment Voronoi diagram. Backs true V-carving
// (depth from the local width) and adaptive clearing's entry point. OCCT-free.
#pragma once

#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {

// One branch piece of the medial axis: a polyline and the inscribed-circle radius at
// each of its points (0 where the branch runs into a convex corner).
struct MedialBranch {
    Path2 points;
    std::vector<double> radius;
};

// The medial axis inside `region`. Curved pieces (between a corner and an edge) are
// split into steps of at most `step` mm. Empty for a degenerate region.
std::vector<MedialBranch> medial_axis(const Region& region, double step);

// Join branches that share end points into longer polylines (fewer retracts when a
// tool follows them). A branch may be reversed; radii stay matched to points.
std::vector<MedialBranch> chain_branches(std::vector<MedialBranch> branches, double tol = 1e-6);

// The largest circle inside `region` (holes excluded): false for a degenerate region.
bool max_inscribed_circle(const Region& region, Vec2& center, double& radius);

}  // namespace cam
}  // namespace chudware
