#pragma once
// Which lines of a view are hidden, from a triangle mesh of the bodies.
//
// HLRBRep_Algo::Hide() intersects every edge with every face that may hide it, on the exact
// surfaces. A scope of 200 faces took 20 s and an assembly with a few hundred freeform faces
// did not finish in a quarter of an hour. The lines themselves (edges, silhouettes,
// where each comes from) are ready after its Update(); only which stretches are hidden takes
// that long. Here a triangle mesh of the bodies answers that instead.
#include <HLRBRep_Algo.hxx>
#include <NCollection_DataMap.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Ax2.hxx>
#include <gp_Pnt.hxx>
#include <gp_XY.hxx>

#include <array>
#include <vector>

namespace chudware::doc {

// Triangles of the bodies, for any number of views of them.
struct HidingMesh {
    struct Triangle {
        std::array<gp_Pnt, 3> corners;  // counter-clockwise seen from outside the solid
        int piece;
        int face;  // in `faces`
        std::array<gp_XY, 3> uv;  // of the corners on a freeform face
    };
    std::vector<Triangle> triangles;
    std::vector<TopoDS_Face> faces;  // the exact ones
    std::vector<int> face_piece;     // [face]
    // Each solid of each body is a piece; faces of a body outside any solid form another.
    struct Piece {
        bool solid;         // it encloses a volume
        double deflection;  // how far its triangles may be off its surfaces, mm
    };
    std::vector<Piece> pieces;
    using Faces = NCollection_DataMap<TopoDS_Shape, int, TopTools_ShapeMapHasher>;
    std::vector<Faces> face_index;  // [body] in `faces`, of each of its faces
    bool complete = true;           // false when a piece could not be meshed at all
};

HidingMesh hiding_mesh(const std::vector<TopoDS_Shape>& shapes);

// In place of algo->Hide(): sets the hidden stretches of every line. `mesh` is that of the
// shapes added to the algorithm, in the same order, and `view` is its projector's frame.
void hide_by_mesh(const Handle(HLRBRep_Algo)& algo, const HidingMesh& mesh, const gp_Ax2& view);

}  // namespace chudware::doc
