#pragma once

#include "doc/session_internal.h"
#include "geom/wall_thickness.h"

#include <Message_ProgressIndicator.hxx>
#include <Message_ProgressScope.hxx>
#include <TopoDS_Edge.hxx>
#include <gp_Pln.hxx>

#include <algorithm>

#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility push(hidden)
#endif
namespace chudware::doc::session_detail {

inline uint64_t analysis_cache_budget(uint64_t study_budget) {
    return std::min<uint64_t>(64ull * 1024 * 1024, study_budget / 32);
}

inline std::size_t mesh_buffer_bytes(const aicm::AicmBody& mesh) {
    return (mesh.pos.vec().capacity() + mesh.nrm.vec().capacity() +
            mesh.edge_pts.vec().capacity()) * sizeof(float) +
           mesh.idx.vec().capacity() * sizeof(uint32_t) +
           mesh.faces.vec().capacity() * sizeof(aicm::FaceRec) +
           mesh.edges.vec().capacity() * sizeof(aicm::EdgeRec) +
           mesh.verts.vec().capacity() * sizeof(aicm::VertRec);
}

// ----------------------------------------------------------- Wall-thickness study
// One body's inscribed-sphere thickness field (geom/wall_thickness.h) on a refined copy of its
// display tessellation. Shared by eval_thickness (the number + the colormap AICM) and the
// thickness render option (the picture an agent looks at), so both show the same field.
struct ThicknessStudy {
    aicm::AicmBody body;                  // refined; FaceRec runs rebuilt over the new triangles
    std::vector<uint32_t> tri_group;      // original face index per refined triangle
    chudware::geom::ThicknessResult field;
    std::vector<double> areas;            // per vertex, mm^2
    double spacing_mm = 0.0;
    bool budget_limited = false;          // the requested spacing was coarsened to fit
    std::vector<uint8_t> source;          // the display body it was measured from, as a packet

    std::size_t bytes() const {
        return mesh_buffer_bytes(body) + source.capacity() + tri_group.capacity() * sizeof(uint32_t) +
               areas.capacity() * sizeof(double) +
               (field.thickness.capacity() + field.opposing_cos.capacity() +
                field.center.capacity() + field.opposite.capacity()) * sizeof(float);
    }
};

// ── a time limit for OCCT booleans and intersection passes ───────────────────────────────
// OCCT's only cancellation seam is a Message_ProgressIndicator whose UserBreak() goes true.
// MEASURED on OCCT 7.9.1: a break neither raises nor sets HasErrors() — Perform() just
// returns with TRUNCATED results. So broke() is the ONLY evidence the run was cut short, and
// a caller that skips it reads a timeout as a clean answer. UserBreak may be called
// concurrently by design, hence the atomic.
class SelfIntersectBudget : public Message_ProgressIndicator {
public:
    explicit SelfIntersectBudget(double secs)
        : deadline_(std::chrono::steady_clock::now()
                    + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          std::chrono::duration<double>(secs))) {}
    bool broke() const { return broke_.load(std::memory_order_relaxed); }

protected:
    Standard_Boolean UserBreak() override {
        if (std::chrono::steady_clock::now() < deadline_) return Standard_False;
        broke_.store(true, std::memory_order_relaxed);
        return Standard_True;
    }
    void Show(const Message_ProgressScope&, const Standard_Boolean) override {}

private:
    std::chrono::steady_clock::time_point deadline_;
    std::atomic<bool> broke_{false};
};

Measurements& measurements_for_solve(Session& s);
// World placements before explode. Pass all shapes in doc_query order, even for a single ID.
const std::vector<Bnd_Box>& body_bounds_for_solve(
    Session& s, const std::vector<TopoDS_Shape>& shapes, int body_id = 0);
double sim_bbox_diag(const TopoDS_Shape& shape);
void mesh_for_analysis(const TopoDS_Shape& shape, double deflection);
// The same for faces without a mesh: this replaces the mesh of a large flat face, even a finer
// one. Much faster on a flat face with many holes.
void mesh_new_faces_for_analysis(const TopoDS_Shape& shape, double deflection);
[[noreturn]] void throw_no_bodies(const std::string& doc_id, const CompileResult& r,
                                         const char* action);
const TopoDS_Shape& eval_active_shape(const CompileResult& r, const std::string& doc_id,
                                      int body_id);
gp_Pln eval_resolve_plane(const json& plane_ref);
double eval_edge_length(const TopoDS_Edge& edge);
double eval_vol_or_zero(const TopoDS_Shape& shape);
TopoDS_Shape eval_resolve_ref(const json& ref, const TopoDS_Shape& shape, double diag);
// `known` carries the faces of a body from one reference to the next.
TopoDS_Shape measure_resolve_ref(const json& ref, const TopoDS_Shape& body,
                               bool picked, MeasuredFacesCache* known = nullptr);
// A solid by its topology and world placement; nullopt when it cannot be told apart that way.
std::optional<IntegrityWorldSolidKey> integrity_world_solid_key(const TopoDS_Shape& shape);

std::shared_ptr<const ThicknessStudy> thickness_study(Session& s, const CompileResult& r,
                                                      int body_id, double resolution_mm);
json wall_direction_json(const chudware::geom::ThicknessResult& f, std::size_t i);

const char* si_shape_kind(TopAbs_ShapeEnum t);

}  // namespace chudware::doc::session_detail
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
