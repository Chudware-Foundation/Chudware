// Delaunay triangulation of points in the plane, for the display mesher (tessellate.cpp).
#pragma once

#include <functional>
#include <vector>

namespace geom {

// Gives `triangle` the indices of the points of every triangle, clockwise. `xy` holds x and y of
// each point in turn. No triangles when all points are on one line. False, before any triangle,
// when rounding broke the hull the triangles are read from: points on one circle can do that.
// Needs a long double that is wider than double, or that happens often.
bool delaunay_triangles(const std::vector<double>& xy,
                        const std::function<void(int, int, int)>& triangle);

}  // namespace geom
