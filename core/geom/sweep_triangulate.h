// Triangulation of a flat region with many holes by one sweep over its corners.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace geom {

// Triangles (corner numbers, counter-clockwise) of the region inside the first ring and outside
// the others. The corners are numbered consecutively through the rings; either way round will
// do. Takes O(n log n) time, where ear clipping slows down with the square of the hole count.
// Adds no points. Rings may meet at a corner that each of them has; that takes two triangles
// fewer. Returns nothing when they touch elsewhere, cross or repeat a point in a way the sweep
// cannot follow; check the area covered, since not every crossing is noticed.
std::vector<uint32_t> sweep_triangulate(
    const std::vector<std::vector<std::array<double, 2>>>& rings);

}  // namespace geom
