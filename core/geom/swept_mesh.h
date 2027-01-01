#pragma once

#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>
#include <gp_Vec.hxx>
#include <gp_XYZ.hxx>

#include <array>
#include <optional>
#include <vector>

// Whether a body meets another one on a straight move, from meshes of both. They only ever prove
// an answer: each triangle carries the most that the real surface can be away from it, and what is
// closer than that stays open.
namespace chudware::geom {

class BoundedMesh {
public:
    // Meshes a copy. `deflection` is in mm. Throws std::runtime_error when that fails or a solid
    // is inside out.
    BoundedMesh(const TopoDS_Shape& body, double deflection);

    double size() const;  // mm, its diagonal
    // Whether the point lies in one of the solids. Nothing when rays from it disagree, or when
    // a face is so broken that it is replaced with more of its surface.
    std::optional<bool> holds(const gp_Pnt& point) const;
    // The least distance that the real surface is sure to keep from the point.
    double clearance(const gp_Pnt& point) const;

private:
    friend struct SweptMeshes;
    struct Triangle {
        std::array<gp_Pnt, 3> corners;
        double error;  // mm
        int face, solid;  // face: 0-based in the order of TopExp::MapShapes; solid: -1 for none
    };
    struct Node {
        gp_XYZ low, high;
        double error;
        int first, count;  // of the triangles in a leaf; an inner node has count 0
        int right;         // its left child follows it
    };
    int build(int first, int count);
    template <class Visit>
    void crossings(const gp_Pnt& from, const gp_Vec& along, const Visit& visit) const;

    std::vector<Triangle> triangles_;
    std::vector<Node> nodes_;
    std::vector<gp_Pnt> face_points_;  // one of each face
    int solids_ = 0;
    bool closed_ = true;  // no broken face
};

// The parts of a sweep to look at: the part where it starts, and the prisms of some faces.
struct SweptParts {
    bool start = false;
    std::vector<bool> faces;
};
// True when no point of those parts of the sweep lies in the other body.
bool sweep_misses(const BoundedMesh& part, const SweptParts& parts, const gp_Vec& move, const BoundedMesh& other);
// The volume of a ball that the part carries through the other body on the way, more than
// `limit`. 0 when none was found.
double sweep_hits(const BoundedMesh& part, const gp_Vec& move, const BoundedMesh& other, double limit);

}  // namespace chudware::geom
