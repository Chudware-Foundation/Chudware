// past_meshes.h — the display meshes of bodies that a document no longer shows.
//
// Every edit of a body replaces some of its faces. The replaced ones stay in the history for undo
// and for edits further back, and so did their meshes: 18 MB for each hole added to a plate with
// 900. Only the meshes of large flat faces weigh that much, and those are quick to make again.
#pragma once

#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>

#include <cstddef>
#include <optional>
#include <vector>

#include "geom/tessellate.h"

namespace chudware::doc {

// Use it under the document's lock, and change meshes only while nobody reads shapes of the
// document without that lock.
class PastMeshes {
public:
    // `shown` are the bodies the document shows from now on. Of those it showed before, half of
    // `budget` bytes keeps the large flat meshes, the last left first, and the other half the
    // triangles of those before them.
    void leave(const std::vector<TopoDS_Shape>& shown, std::size_t budget);
    // Makes the meshes again that were taken off faces of these bodies.
    void bring_back(const std::vector<TopoDS_Shape>& bodies);

private:
    struct Face {
        TopoDS_Face face;
        std::optional<::geom::FlatMesh> mesh;  // once its mesh was taken off
    };
    std::vector<TopoDS_Shape> shown_;
    std::vector<Face> past_;  // the last left at the back
};

// While one exists, shapes of a document may be read without its lock.
class UnlockedShapeUse {
public:
    UnlockedShapeUse();
    ~UnlockedShapeUse();
    UnlockedShapeUse(const UnlockedShapeUse&) = delete;
    UnlockedShapeUse& operator=(const UnlockedShapeUse&) = delete;
    static bool any();
};

}  // namespace chudware::doc
