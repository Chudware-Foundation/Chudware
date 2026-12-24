#pragma once

// A solid taken apart at flat faces with very many holes or bosses.
//
// OCCT's blend builder and its self-intersection check go through every edge of such a face for
// each hole in it, so their time grows with the square of the number of holes. A hole or boss
// that meets those faces only along whole inner wires can be left out, and what remains is still
// a closed solid. The same work on solids with a few holes each takes time in proportion.

#include <cstddef>
#include <vector>

#include <BRepBuilderAPI_MakeShape.hxx>
#include <BRepTools_History.hxx>
#include <Bnd_Box.hxx>
#include <NCollection_DataMap.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>

namespace geom {

class BodyParts {
public:
    // The faces of one hole or boss, by their place in faces().
    using Feature = std::vector<std::size_t>;
    static constexpr int kRest = -1;  // what no feature has

    explicit BodyParts(const TopoDS_Shape& body);

    // Empty when `body` is not a single shell with such a face.
    const std::vector<Feature>& features() const { return features_; }
    // Every face of the body, in order, with its orientation.
    const std::vector<TopoDS_Face>& faces() const { return faces_; }
    // The feature a face or an edge belongs to, or kRest.
    int feature_of_face(std::size_t face) const { return owner_[face]; }
    int feature_of(const TopoDS_Edge& edge) const;
    // Whether this is one of the flat faces the body is taken apart at.
    bool is_flat(std::size_t face) const { return !wires_[face].empty(); }

    // The body with only some of its features.
    struct Piece {
        std::vector<int> features;
        TopoDS_Shape solid;
        std::vector<TopoDS_Face> faces;  // those of faces() as they are here; null when left out
    };
    Piece with(std::vector<int> features) const;

    // The body after `ops` changed the pieces, none of which share a feature. Only the first may
    // also change the rest of the body. The faces are in the order OCCT gives them when it blends
    // `edges` on the whole body, and `histories` traces the body's faces and edges to the result.
    // Null when the changed pieces do not fit together, and when only a part of the edges around a
    // hole or boss was blended, because OCCT's order is not known then.
    TopoDS_Shape join(const std::vector<Piece>& pieces,
                      const std::vector<BRepBuilderAPI_MakeShape*>& ops,
                      const std::vector<TopoDS_Edge>& edges,
                      std::vector<Handle(BRepTools_History)>& histories) const;

private:
    struct Wire {
        TopoDS_Shape shape;
        int feature;
        bool outer;
    };

    TopoDS_Shape solid_, shell_;
    std::vector<TopoDS_Face> faces_;
    std::vector<int> owner_;
    std::vector<std::vector<Wire>> wires_;  // of each face; empty unless it is_flat
    std::vector<Feature> features_;
    NCollection_DataMap<TopoDS_Shape, int, TopTools_ShapeMapHasher> vertex_owner_;
};

}  // namespace geom
