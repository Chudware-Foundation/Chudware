// mesh_ahead.h — meshes the bodies of a document side by side, for a caller that takes them in
// order.
#pragma once

#include <TopoDS_Shape.hxx>

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include "geom/tessellate.h"

namespace chudware::doc {

// The caller goes through the bodies as it would without this, so a build that has to be given up
// is still blamed on the body it waits for. It never waits for a body no worker has started:
// compiles run on workers of the same pool, which may all be waiting for one.
class MeshAhead {
public:
    struct Body {
        TopoDS_Shape shape;
        bool ahead;  // false: left to the caller, with every body that shares a face or edge
    };
    // Bodies that share a face or an edge are meshed in their order, one after another.
    MeshAhead(const std::vector<Body>& bodies, ::geom::DisplayQuality quality);
    // Bodies not started yet are left out.
    ~MeshAhead();
    MeshAhead(const MeshAhead&) = delete;
    MeshAhead& operator=(const MeshAhead&) = delete;

    // tessellate_body of bodies[i], without number, name and look; its time counts for this
    // thread. Nothing when the caller has to mesh the body itself. Ask once for each, in order.
    std::optional<aicm::AicmBody> take(std::size_t i);

private:
    struct State;
    std::shared_ptr<State> state_;  // the workers' too: a build that was given up may leave first
};

}  // namespace chudware::doc
