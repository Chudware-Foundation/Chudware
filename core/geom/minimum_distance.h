// Minimum distance between two shapes, for callers that need only the number.
#pragma once

#include <functional>
#include <vector>

#include <Bnd_Array1OfBox.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS_Shape.hxx>

#include "geom/hull_gap.h"

namespace geom {

// One shape's vertices, edges and faces with their boxes. Building it is a noticeable part of
// a distance, so build it once for a shape that is measured against several others. Safe to
// share between threads.
struct DistanceOperand {
    explicit DistanceOperand(const TopoDS_Shape& shape);

    struct Elements {
        TopTools_IndexedMapOfShape shapes;
        Bnd_Array1OfBox boxes;
    };
    TopoDS_Shape shape;
    Elements vertices, edges, faces;
    // Boxes of consecutive pieces of each edge (empty for an edge without a 3D curve).
    std::vector<std::vector<Bnd_Box>> edge_pieces;
    Hull hull;  // of the whole shape
    std::vector<Hull> edge_hulls, face_hulls;
};

// The distance BRepExtrema_DistShapeShape gives, but without its list of every closest point:
// the search ends at contact, and a gap within Precision::Confusion() is 0. For shapes side by
// side the distance of their convex hulls proves the result without a search. Otherwise it
// comes from the same element-to-element measurements, of those elements that can be the
// closest. Also 0 when a corner of one lies inside the other and that one is a solid;
// `boundaries_only` skips that test for shapes known not to overlap.
// Throws Standard_Failure as OCCT does, and std::runtime_error when no distance was found.
// `between` runs before each measurement and gives up by throwing.
double minimum_distance(const DistanceOperand& a, const DistanceOperand& b,
                        bool boundaries_only = false, const std::function<void()>& between = {});

}  // namespace geom
