#pragma once

#include <TopoDS_Shape.hxx>
#include <gp_Ax2.hxx>

#include <array>
#include <vector>

// Volumes shared by two bodies, measured without a Boolean. A Boolean between bodies that
// nearly coincide can run for minutes, or lose most of the volume and still report success. A
// grid of parallel lines through a fine mesh shows where each line is inside either body.
// `count` is the number of lines along each side of the grid, `deflection` a share of the
// body's diagonal. The bodies themselves are not meshed or changed.
namespace chudware::geom {

// How far a body is from its own mirror image. Along a line square to the plane, mirroring
// only flips the stretches inside the body.
struct MirrorLines {
    double deviation = 0;  // mm^3
    double error = 0;      // mm^3: the most the mesh can be off, plus the spread of the grid
    double volume = 0;     // mm^3, from the same lines: overlapping solids count twice
    double bad = 0;        // share of the lines that do not leave the body as often as they enter it
    double deflection = 0; // what the mesh reached, as a share of the body's diagonal
};
MirrorLines mirror_lines(const TopoDS_Shape& body, const gp_Ax2& plane, int count,
                         double deflection, bool parallel);

// A connected piece that only one of two bodies has.
struct LineRegion {
    bool only_a = false;
    double volume = 0;
    std::array<double, 3> min{}, max{};
};
struct PairLines {
    double common = 0, only_a = 0, only_b = 0;  // mm^3
    double volume_a = 0, volume_b = 0;
    double error = 0;  // mm^3, as above
    double bad = 0;
    std::vector<LineRegion> regions;  // largest first; not the slivers within the mesh error
};
PairLines pair_lines(const TopoDS_Shape& a, const TopoDS_Shape& b, int count, double deflection,
                     bool parallel);

}  // namespace chudware::geom
