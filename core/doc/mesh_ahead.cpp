// mesh_ahead.cpp — see mesh_ahead.h.
#include "doc/mesh_ahead.h"

#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>

#include <algorithm>
#include <atomic>
#include <future>
#include <numeric>
#include <unordered_map>
#include <utility>

#include "util/hardware_fault.h"
#include "util/thread_pool.h"

namespace chudware::doc {

struct MeshAhead::State {
    struct Work {
        TopoDS_Shape shape;
        std::size_t group = 0;
        std::optional<aicm::AicmBody> mesh;
        ::geom::TessTiming took;
        std::promise<void> done;
    };
    struct Group {
        std::vector<std::size_t> bodies;
        std::atomic<bool> taken{false};
        bool by_caller = false;
    };
    ::geom::DisplayQuality quality;
    std::vector<Work> bodies;
    std::vector<Group> groups;
    std::atomic<bool> left{false};

    void mesh(Work& body) const {
        const float color[3] = {};
        const auto d = ::geom::display_deflections(quality, body.shape);
        const ::geom::TessTiming before = ::geom::tess_timing_read();
        body.mesh = ::geom::tessellate_body(body.shape, 0, {}, color, d.lin, d.ang);
        body.took = ::geom::tess_timing_read() - before;
    }

    void run(Group& group) {
        if (left || group.taken.exchange(true)) return;
        std::size_t next = 0;
        try {
            util::guarded([&] {
                for (; next < group.bodies.size() && !left; ++next) {
                    Work& body = bodies[group.bodies[next]];
                    mesh(body);
                    body.done.set_value();
                }
            });
        } catch (...) {
            // The caller meshes this body again and meets the failure itself.
        }
        for (; next < group.bodies.size(); ++next) {
            Work& body = bodies[group.bodies[next]];
            body.mesh.reset();
            body.done.set_value();
        }
    }
};

MeshAhead::MeshAhead(const std::vector<Body>& bodies, ::geom::DisplayQuality quality) {
    auto& pool = chudware::pool::shared();
    const auto wanted = [](const Body& body) { return body.ahead; };
    if (std::count_if(bodies.begin(), bodies.end(), wanted) < 2 || chudware::pool::in_forked_child() || pool.in_worker() ||
        pool.max_workers() < 2)
        return;

    // Meshing a body writes to its faces and edges.
    std::vector<std::size_t> parent(bodies.size());
    std::iota(parent.begin(), parent.end(), std::size_t{0});
    const auto root = [&](std::size_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    std::unordered_map<const void*, std::size_t> owner;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        TopTools_IndexedMapOfShape parts;
        TopExp::MapShapes(bodies[i].shape, TopAbs_FACE, parts);
        TopExp::MapShapes(bodies[i].shape, TopAbs_EDGE, parts);
        for (int k = 1; k <= parts.Extent(); ++k) {
            const auto [known, fresh] = owner.emplace(parts(k).TShape().get(), i);
            if (!fresh) parent[root(i)] = root(known->second);
        }
    }
    auto state = std::make_shared<State>();
    state->quality = quality;
    state->bodies = std::vector<State::Work>(bodies.size());
    std::unordered_map<std::size_t, std::size_t> group_of;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        state->bodies[i].shape = bodies[i].shape;
        state->bodies[i].group = group_of.emplace(root(i), group_of.size()).first->second;
    }
    if (group_of.size() < 2) return;
    state->groups = std::vector<State::Group>(group_of.size());
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        State::Group& group = state->groups[state->bodies[i].group];
        group.bodies.push_back(i);
        if (!bodies[i].ahead) group.by_caller = true;
    }
    state_ = state;
    for (State::Group& group : state->groups)
        if (!group.by_caller) pool.submit([state, &group] { state->run(group); });
}

MeshAhead::~MeshAhead() {
    if (state_) state_->left = true;
}

std::optional<aicm::AicmBody> MeshAhead::take(std::size_t i) {
    if (!state_) return std::nullopt;
    State::Work& body = state_->bodies.at(i);
    State::Group& group = state_->groups[body.group];
    if (group.by_caller || !group.taken.exchange(true)) {
        group.by_caller = true;
        return std::nullopt;
    }
    body.done.get_future().wait();
    if (body.mesh) ::geom::tess_timing_add(body.took);
    return std::exchange(body.mesh, std::nullopt);
}

}  // namespace chudware::doc
