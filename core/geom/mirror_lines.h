#pragma once

#include <TopoDS_Shape.hxx>
#include <gp_Ax2.hxx>

namespace chudware::geom {

// How far a body is from its own mirror image, measured without a Boolean. Along a line
// square to the plane, mirroring only flips the stretches inside the body, so a grid of such
// lines through a fine mesh gives the volume that the body and its image do not share.
struct MirrorLines {
    double deviation = 0;  // mm^3
    double error = 0;      // mm^3: the most the mesh can be off, plus the spread of the grid
    double volume = 0;     // mm^3, from the same lines: overlapping solids count twice
    double bad = 0;        // share of the lines that do not leave the body as often as they enter it
    double deflection = 0; // what the mesh reached, as a share of the body's diagonal
};
// `count` is the number of lines along each side of the grid, `deflection` a share of the
// body's diagonal. The body itself is not meshed or changed.
MirrorLines mirror_lines(const TopoDS_Shape& body, const gp_Ax2& plane, int count, double deflection,
                         bool parallel);

}  // namespace chudware::geom
