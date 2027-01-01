#include "geom/exact_volume.h"

#include <algorithm>
#include <atomic>

#include <BRepGProp.hxx>
#include <BRepGProp_Face.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <math.hxx>
#include <math_Vector.hxx>

#include "util/thread_pool.h"

namespace geom {
namespace {

bool bounds_material(const TopoDS_Shape& s) {
    return s.Orientation() == TopAbs_FORWARD || s.Orientation() == TopAbs_REVERSED;
}

// BRepGProp_Gauss's integral for the edge loaded in `surface`: for every point along the edge,
// the strip of the face from its first u to that point.
void integrate_edge(const BRepGProp_Face& surface, const std::array<double, 4>& bounds,
                    const gp_XYZ& origin, gp_XYZ& area, double& volume) {
    const auto [u_min, u_max, v_min, v_max] = bounds;
    const int order = std::min(std::max(surface.IntegrationOrder(), surface.VIntegrationOrder()),
                               math::GaussPointsMax());
    math_Vector at(1, order), weight(1, order);
    math::GaussPoints(order, at);
    math::GaussWeights(order, weight);
    const double middle = 0.5 * (surface.LastParameter() + surface.FirstParameter());
    const double half = 0.5 * (surface.LastParameter() - surface.FirstParameter());
    for (int i = 1; i <= order; ++i) {
        gp_Pnt2d uv;
        gp_Vec2d along;
        surface.D12d(middle + half * at(i), uv, along);
        const double u = std::min(std::max(u_min, uv.X()), u_max);
        const double v = std::min(std::max(uv.Y(), v_min), v_max);
        const double u_middle = 0.5 * (u + u_min), u_half = 0.5 * (u - u_min);
        const double strip = along.Y() * weight(i) * u_half * half;
        // An edge along u, or on the first u, adds nothing: half the edges of most faces.
        if (strip == 0.0) continue;
        gp_XYZ strip_area(0, 0, 0);
        double strip_volume = 0.0;
        for (int j = 1; j <= order; ++j) {
            gp_Pnt point;
            gp_Vec normal;
            surface.Normal(u_middle + u_half * at(j), v, point, normal);
            strip_area += normal.XYZ() * weight(j);
            strip_volume += (point.XYZ() - origin).Dot(normal.XYZ()) * weight(j);
        }
        area += strip_area * strip;
        volume += strip_volume * strip / 3.0;
    }
}

}  // namespace

const VolumeParts::Part* VolumeParts::edge_part(const TopoDS_Shape& edge, const Patch& patch) const {
    if (const std::vector<EdgePart>* parts = edges_.Seek(edge))
        for (const EdgePart& part : *parts)
            if (part.patch == patch) return &part;
    return nullptr;
}

void VolumeParts::keep(const TopoDS_Shape& shape, const VolumeParts& earlier) {
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Shape face = ex.Current().Oriented(TopAbs_FORWARD);
        const FacePart* had = faces_.IsBound(face) ? nullptr : earlier.faces_.Seek(face);
        if (!had) continue;
        faces_.Bind(face, *had);
        for (TopExp_Explorer e(face, TopAbs_EDGE); e.More(); e.Next()) {
            const Part* part = earlier.edge_part(e.Current(), had->patch);
            if (!part || edge_part(e.Current(), had->patch)) continue;
            if (!edges_.IsBound(e.Current())) edges_.Bind(e.Current(), {});
            edges_.ChangeFind(e.Current()).push_back({*part, had->patch});
        }
    }
}

double exact_volume(const TopoDS_Shape& shape, VolumeParts* known, const VolumeParts* earlier) {
    using Part = VolumeParts::Part;
    using Patch = VolumeParts::Patch;
    VolumeParts local;
    VolumeParts& parts = known ? *known : local;
    if (earlier) parts.keep(shape, *earlier);

    struct NewFace {
        TopoDS_Face face;
        Patch patch;
        std::vector<TopoDS_Edge> edges;
        std::vector<Part> found;
        std::vector<int> todo;  // of `edges`, those to integrate
    };
    std::vector<NewFace> fresh;
    gp_XYZ centre(0, 0, 0);
    int vertices = 0;
    bool plain = true;
    TopTools_MapOfShape seen;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); plain && ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current().Oriented(TopAbs_FORWARD));
        NewFace add{face, {}, {}, {}, {}};
        add.patch.surface = BRep_Tool::Surface(face, add.patch.location);
        // A triangulated face without a surface, or a surface without edges, is left to OCCT.
        plain = !add.patch.surface.IsNull() && face.NbChildren() > 0;
        if (plain && !parts.faces_.IsBound(face) && seen.Add(face)) fresh.push_back(std::move(add));
    }
    for (TopExp_Explorer ex(shape, TopAbs_VERTEX); plain && ex.More(); ex.Next(), ++vertices)
        centre += BRep_Tool::Pnt(TopoDS::Vertex(ex.Current())).XYZ();

    std::atomic<bool> failed{!plain || !vertices};
    const auto run = [&failed](int count, int worth_sharing, const auto& one) {
        const auto guarded = [&](int i) {
            try {
                one(i);
            } catch (...) {
                failed = true;
            }
        };
        if (count < worth_sharing || chudware::pool::in_forked_child())
            for (int i = 0; i < count; ++i) guarded(i);
        else
            chudware::pool::shared().parallel_for(count, guarded);
    };
    // A few consecutive edges of one face.
    struct Batch {
        int face, first, last;
    };
    std::vector<Batch> batches;
    constexpr int kBatch = 16;
    const auto integrate = [&failed](NewFace& f, BRepGProp_Face& surface, int first, int last) {
        for (int k = first; k < last; ++k) {
            const int e = f.todo[k];
            if (!surface.Load(f.edges[e])) {  // no curve in the surface: OCCT gives up too
                failed = true;
                return;
            }
            integrate_edge(surface, f.patch.bounds, f.patch.origin, f.found[e].area,
                           f.found[e].volume);
        }
    };
    if (!failed) {
        run(static_cast<int>(fresh.size()), 48, [&](int i) {
            NewFace& f = fresh[i];
            BRepGProp_Face surface;
            surface.Load(f.face);
            auto& [u_min, u_max, v_min, v_max] = f.patch.bounds;
            surface.Bounds(u_min, u_max, v_min, v_max);
            gp_Pnt origin;
            gp_Vec normal;
            surface.Normal(u_min, v_min, origin, normal);
            f.patch.origin = origin.XYZ();
            for (TopExp_Explorer ex(f.face, TopAbs_EDGE); ex.More(); ex.Next())
                if (bounds_material(ex.Current())) f.edges.push_back(TopoDS::Edge(ex.Current()));
            f.found.resize(f.edges.size());
            for (std::size_t e = 0; e < f.edges.size(); ++e) {
                const Part* part = parts.edge_part(f.edges[e], f.patch);
                if (!part && earlier) part = earlier->edge_part(f.edges[e], f.patch);
                if (part) f.found[e] = *part;
                else f.todo.push_back(static_cast<int>(e));
            }
            // Loading a face takes longer than integrating a few edges.
            if (f.todo.size() <= kBatch) integrate(f, surface, 0, static_cast<int>(f.todo.size()));
        });
        // Each batch loads its face again, which walks all its edges, so a face with thousands of
        // edges gets larger batches rather than more of them.
        constexpr int kBatchesOfFace = 48;
        for (int i = 0; i < static_cast<int>(fresh.size()); ++i) {
            const int n = static_cast<int>(fresh[i].todo.size());
            const int size = std::max(kBatch, (n + kBatchesOfFace - 1) / kBatchesOfFace);
            for (int first = 0; n > kBatch && first < n; first += size)
                batches.push_back({i, first, std::min(first + size, n)});
        }
    }
    if (!failed)
        run(static_cast<int>(batches.size()), 8, [&](int i) {
            NewFace& f = fresh[batches[i].face];
            BRepGProp_Face surface;
            surface.Load(f.face);
            integrate(f, surface, batches[i].first, batches[i].last);
        });
    if (failed) {  // and let the caller see the kernel's own exception
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    }
    for (const NewFace& f : fresh) {
        VolumeParts::FacePart face;
        face.patch = f.patch;
        parts.integrated_ += static_cast<int>(f.todo.size());
        for (std::size_t e = 0; e < f.edges.size(); ++e) {
            face.area += f.found[e].area;
            face.volume += f.found[e].volume;
            if (parts.edge_part(f.edges[e], f.patch)) continue;
            if (!parts.edges_.IsBound(f.edges[e])) parts.edges_.Bind(f.edges[e], {});
            parts.edges_.ChangeFind(f.edges[e]).push_back({f.found[e], f.patch});
        }
        parts.faces_.Bind(f.face, face);
    }

    // Seen from the mean vertex, as OCCT does, which keeps the parts small.
    centre /= vertices;
    double volume = 0.0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        if (!bounds_material(ex.Current())) continue;
        const VolumeParts::FacePart& face = parts.faces_.Find(ex.Current());
        const double part = face.volume + (face.patch.origin - centre).Dot(face.area) / 3.0;
        volume += ex.Current().Orientation() == TopAbs_FORWARD ? part : -part;
    }
    return volume;
}

}  // namespace geom
