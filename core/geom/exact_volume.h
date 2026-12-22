// The exact (mesh-free) volume of a body, with the parts of it kept for the next body.
#pragma once

#include <array>
#include <vector>

#include <Geom_Surface.hxx>
#include <NCollection_DataMap.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_XYZ.hxx>

namespace geom {

// What a volume is made of. OCCT integrates a face edge by edge, and an edit leaves most faces
// of a body, and most edges of a face it cuts into, as they were.
class VolumeParts {
public:
    // Make every part of `shape` that `earlier` has known here too.
    void keep(const TopoDS_Shape& shape, const VolumeParts& earlier);
    // How many edges were integrated for these parts, rather than kept.
    int integrated() const { return integrated_; }

private:
    friend double exact_volume(const TopoDS_Shape&, VolumeParts*, const VolumeParts*);

    // The volume seen from any point p is volume + (origin - p) . area / 3, so a part serves
    // every body it belongs to.
    struct Part {
        gp_XYZ area{0, 0, 0};  // integral of the normal
        double volume = 0.0;   // of the cone from `origin`
    };
    // The surface under a face and the stretch of it the face covers: what, besides the edge
    // itself, an edge's part depends on.
    struct Patch {
        Handle(Geom_Surface) surface;
        TopLoc_Location location;
        std::array<double, 4> bounds{};
        gp_XYZ origin{0, 0, 0};  // a point of the surface

        bool operator==(const Patch& other) const {
            return surface == other.surface && location == other.location && bounds == other.bounds;
        }
    };
    struct EdgePart : Part {
        Patch patch;
    };
    struct FacePart : Part {
        Patch patch;
    };

    const Part* edge_part(const TopoDS_Shape& edge, const Patch& patch) const;

    // By geometry and location, for the face seen forward; edges also by their orientation in
    // it. Holding the shape keeps the key valid.
    NCollection_DataMap<TopoDS_Shape, FacePart, TopTools_ShapeMapHasher> faces_;
    NCollection_DataMap<TopoDS_Shape, std::vector<EdgePart>> edges_;
    int integrated_ = 0;
};

// BRepGProp::VolumeProperties(shape).Mass() to within rounding, from the same sample points, on
// the shared pool when there is enough to do. Parts found in `known` or `earlier` are not
// integrated; every part of the shape is in `known` afterwards. The result does not depend on
// what was known. Both may be null. Throws what OCCT throws.
double exact_volume(const TopoDS_Shape& shape, VolumeParts* known = nullptr,
                    const VolumeParts* earlier = nullptr);

}  // namespace geom
