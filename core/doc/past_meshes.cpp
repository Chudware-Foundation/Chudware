// past_meshes.cpp — see past_meshes.h.
#include "doc/past_meshes.h"

#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>

#include <atomic>
#include <iterator>
#include <unordered_set>

namespace chudware::doc {

namespace {
std::atomic<int> g_unlocked_uses{0};

template <typename Visit>
void each_face(const std::vector<TopoDS_Shape>& bodies, Visit visit) {
    for (const TopoDS_Shape& body : bodies)
        for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next())
            visit(TopoDS::Face(ex.Current()));
}
}  // namespace

UnlockedShapeUse::UnlockedShapeUse() { ++g_unlocked_uses; }
UnlockedShapeUse::~UnlockedShapeUse() { --g_unlocked_uses; }
bool UnlockedShapeUse::any() { return g_unlocked_uses > 0; }

void PastMeshes::leave(const std::vector<TopoDS_Shape>& shown, std::size_t budget) {
    const auto key = [](const TopoDS_Shape& shape) -> const void* { return shape.TShape().get(); };
    std::unordered_set<const void*> now, bodies, left;
    each_face(shown, [&](const TopoDS_Face& face) { now.insert(key(face)); });
    for (const TopoDS_Shape& body : shown)
        if (!body.IsNull()) bodies.insert(key(body));
    std::vector<Face> last;
    for (const TopoDS_Shape& body : shown_) {
        if (body.IsNull() || bodies.count(key(body))) continue;
        each_face({body}, [&](const TopoDS_Face& face) {
            if (!now.count(key(face)) && ::geom::FlatMesh::bytes(face) && left.insert(key(face)).second)
                last.push_back({face, std::nullopt});
        });
    }
    std::vector<Face> past;
    for (Face& face : past_) {
        // Held by nothing but this list: the state it belonged to is gone.
        if (face.face.TShape()->GetRefCount() <= (face.mesh ? 2 : 1)) continue;
        if (!left.count(key(face.face))) {
            past.push_back(std::move(face));
            continue;
        }
        for (Face& again : last)
            if (again.face.IsPartner(face.face)) again.mesh = std::move(face.mesh);
    }
    past.insert(past.end(), std::make_move_iterator(last.begin()), std::make_move_iterator(last.end()));
    past_ = std::move(past);
    shown_ = shown;

    std::size_t meshes = 0, triangles = 0;
    for (std::size_t i = past_.size(); i-- > 0;) {
        Face& face = past_[i];
        if (now.count(key(face.face))) continue;
        const std::size_t bytes = ::geom::FlatMesh::bytes(face.face);
        if (bytes) {
            if (meshes + bytes <= budget / 2) {
                meshes += bytes;
                continue;
            }
            if (!face.mesh || !face.mesh->on()) face.mesh = ::geom::FlatMesh::describe(face.face);
            if (!face.mesh) {
                past_.erase(past_.begin() + static_cast<std::ptrdiff_t>(i));
                continue;
            }
            face.mesh->take_off();
        }
        if (!face.mesh) continue;
        triangles += face.mesh->triangle_bytes();
        if (triangles > budget / 2) face.mesh->drop_triangles();
    }
}

void PastMeshes::bring_back(const std::vector<TopoDS_Shape>& bodies) {
    std::vector<::geom::FlatMesh*> off;
    std::unordered_set<const void*> wanted;
    for (Face& past : past_) {
        if (!past.mesh || past.mesh->on()) continue;
        if (wanted.empty())
            each_face(bodies, [&](const TopoDS_Face& face) { wanted.insert(face.TShape().get()); });
        if (wanted.count(past.face.TShape().get())) off.push_back(&*past.mesh);
    }
    if (!off.empty()) ::geom::FlatMesh::put_back(off);
}

}  // namespace chudware::doc
