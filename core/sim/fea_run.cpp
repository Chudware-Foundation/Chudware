// fea_run.cpp — see fea_run.h. The combined mesh+resolve+solve glue.
#include "sim/body_load.h"
#include "sim/fea_element.h"
#include "sim/heat_load.h"
#include "sim/fea_run.h"

#include "prof/phases.h"
#include "sim/flow_zone.h"
#include "doc/native_policy.h"
#include "util/time_local.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef __linux__
#include <sys/resource.h>
#endif

// OCCT supplies geometry-only contact preflights and the analytic gap oracle;
// the mesher still owns volume generation. NOMINMAX is set project-wide so the
// OCCT -> windows.h transitive include cannot clobber std::min/std::max below.
#include <BRepAdaptor_Surface.hxx>
#include <GeomAPI_ProjectPointOnSurf.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <Bnd_Box.hxx>
#include <Extrema_ExtFlag.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <Precision.hxx>
#include "util/exchange_init.h"
#include <STEPControl_Reader.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs_State.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Solid.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Pnt.hxx>
#include <gp_Vec.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Lin.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Vec.hxx>

#include "sim/engine_build_id.h"
#include "sim/stress_path.h"
#include "sim/fea_bolts.h"
#include "sim/fea_welds.h"
#include "sim/fea_contact.h"
#include "sim/buckling_design.h"
#include "sim/fea_buckling.h"
#include "sim/fea_prepare.h"
#include "sim/fea_modal.h"
#include "sim/fea_selection.h"
#include "sim/fea_static.h"
#include "sim/fea_thermal.h"
#include "sim/fixed_face_stress.h"
#include "sim/inner_corner.h"
#include "sim/loose_elements.h"
#include "sim/shaking_study.h"
#include "sim/part_movement.h"
#include "sim/part_place.h"
#include "sim/mesher.h"
#include "materials/isotropic_refusal.h"
#include "sim/directional_material.h"
#include "sim/facing_wrinkling.h"
#include "sim/sim_cache.h"
#include "sim/sim_cancel.h"
#include "sim/progress.h"
#include "sim/vtu_writer.h"
#include "sim/load_path.h"
#include "util/resource_governor.h"
#include "geom/face_normal.h"  // surface_outward_sign — frame handedness + orientation

using nlohmann::json;

namespace chudware::sim {

json mesh_governor_json(const MeshOut& mesh, int dof_per_node) {
    json probes = json::array();
    json delivered = nullptr;
    for (const auto& probe : mesh.governor_probes) {
        json row{{"h", probe.h}, {"elems", probe.elems},
                 {"rss_gb", probe.rss_gb},
                 {"elapsed_s", probe.elapsed_s}, {"phase", probe.phase},
                 {"predicted_elems", probe.predicted_elems > 0.0
                                         ? json(probe.predicted_elems) : json(nullptr)},
                 {"exponent", probe.exponent}};
        probes.push_back(row);
        if (probe.h == mesh.char_len_mm &&
            probe.elems == static_cast<uint64_t>(mesh.n_elems))
            delivered = row;
    }
    json skipped = json::array();
    for (const auto& probe : mesh.governor_skipped_probes)
        skipped.push_back({{"h", probe.h}, {"predicted_s", probe.predicted_s},
                           {"remaining_s", probe.remaining_s}, {"reason", probe.reason}});
    return json{
        {"mode", "measured_octave"},
        {"reason", mesh.governor_reason},
        {"estimate_gb", chudware::governor::fea_peak_bytes(
                            mesh.n_elems, mesh.nodes_per_elem, dof_per_node) /
                            1073741824.0},
        {"estimated_elems", mesh.n_elems},
        {"measured_probe", delivered},
        {"probes", std::move(probes)},
        {"skipped_probes", std::move(skipped)},
        {"probe_budget_s", mesh.governor_probe_budget_s},
        {"elapsed_s", mesh.governor_elapsed_s},
        {"budget_origin", mesh.governor_budget_origin},
        {"model", "measured_octave"},
        {"calibration", {{"count", "geometry_local_power_fit_max_one_octave"},
                   {"solve_peak", chudware::governor::fea_calibration_basis()},
                   {"rss_stage", "mesh_before_assembly"},
                   {"dof_per_node", dof_per_node}}}};
}

namespace detail {
// The one advisor->JSON shape. Every study route that can carry a learned-advisor
// envelope reports THIS object, sim/fea_adaptive.cpp included (it declares this
// function and attaches the envelope its own mesher produced), so no route can drift
// into a second spelling of the same telemetry.
json mesh_advisor_json(const MeshAdvisor& advisor) {
    return json{{"available", advisor.available},
                {"applied", advisor.applied},
                {"vetoed", advisor.vetoed},
                {"budget_refusal", advisor.budget_refusal},
                {"mesher", advisor.mesher},
                {"h_rel", advisor.h_rel},
                {"order", advisor.order},
                {"adapt_passes", advisor.adapt_passes},
                {"eta_target", advisor.eta_target},
                {"predicted_dof", advisor.predicted_dof},
                {"predicted_mesh_ms", advisor.predicted_mesh_ms},
                {"predicted_solve_ms", advisor.predicted_solve_ms},
                {"failure_prob", advisor.failure_prob},
                {"ood_distance", advisor.ood_distance},
                {"model_revision", advisor.model_revision},
                {"note", advisor.note}};
}

// ── Run evidence: mesh quality, provenance, and the optional .vtu artifact ───────
// Every solve route reports the same three objects, assembled here so a static, an
// adaptive, a modal and a thermal result cannot describe their mesh or their build
// in three different dialects.

// Quality metrics of the mesh a study actually solved, carried out of resolve_mesh.
// `valid` is false when the metrics do not apply (non-tetrahedral inline mesh) or
// could not be computed, in which case `note` says why and the metric values are
// reported as null rather than as a plausible-looking zero.
struct MeshQualityFacts {
    bool valid = false;
    double aspect_min = 0.0;
    double aspect_avg = 0.0;
    double aspect_max = 0.0;
    double jacobian_min = 0.0;
    double pct_poor = 0.0;
    double min_tet_volume_mm3 = 0.0;
    double max_tet_edge_ratio = 0.0;
    // How many tet10 elements kept straight mid-edge nodes because projecting
    // them onto the CAD boundary folded the element (thin walls / tight
    // curvature). Always reported: it is a count, not a metric, and a nonzero
    // value is exactly why a thin-wall study can run at order 2 at all.
    int quadratic_fallback_elems = 0;
    // Fill cells Chudware had to correct before the mesh could carry a solve
    // (mesher.h MeshOut): `reoriented` were listed left-handed (node order
    // only, no geometry change), `inflated` were shipped FLAT and were given
    // volume by moving one node inside a hard bound. Both are counts, both ride
    // with every mesh: a nonzero value is why an order-2 study on a sharp-edged
    // part runs at all, and it is also the evidence that the delivered geometry
    // is not byte-identical to the fill's.
    int reoriented_elems = 0;
    int degenerate_elems_inflated = 0;
    // Node-adjacency components over the elements (mesher.h MeshOut). 0 means
    // the count was not available for this mesh.
    int connected_components = 0;
    // Components that reach NO fixture DOF, resolved by the static route once
    // its fixtures are known: each one is free to translate and rotate, so the
    // system is a mechanism and its "solution" is arbitrary. -1 means the route
    // never resolved fixtures (a mesh-level report, modal, thermal), which is
    // NOT the same statement as zero.
    int unfixed_components = -1;
    // Hanging-element repair (mesher.h MeshOut). A corner node referenced by ONE
    // element is a rigid-body mechanism that every connectivity check passes, so
    // the counts ride with every mesh: repaired is what the mesher dissolved,
    // remaining is what it could not, and remaining > 0 is a refusal.
    int lonely_nodes_repaired = 0;
    chudware::sim::LooseTets loose_tets;
    int lonely_nodes_remaining = 0;
    int hanging_elems_dropped = 0;
    // Thinnest wall in element sizes (mesher.h MeshOut). 0 = unavailable.
    double thin_wall_ratio = 0.0;
    double min_wall_mm = 0.0;
    // CAD area left inside the mesh by a gap the elements closed (mesher.h).
    double buried_cad_area_mm2 = 0.0;
    std::array<double, 3> buried_cad_point{};
    chudware::sim::CadDeparture departure;
    std::vector<chudware::sim::InnerEdge> inner_edges;
    // The discretization the study ACTUALLY solved: the mesh's characteristic
    // element length in mm (mesher.h MeshOut::char_len_mm — for a multi-body
    // mesh the worst, i.e. smallest, of the parts). This is the DELIVERED size,
    // not the requested one: the memory governor coarsens a request against its
    // element budget, and a convergence ladder asked for 1.6/1.2/0.9 mm was
    // delivered at 5.62/5.43/5.42 mm with nothing in the result saying so. 0
    // means the route has no mesh length to report (an inline points/tets mesh
    // Chudware never sized), and it is emitted as null rather than as a
    // plausible-looking zero.
    double char_len_mm = 0.0;
    double size_band_applied_floor_mm = 0.0;
    std::string size_band_reason = "none";
    double edge_min_mm = 0.0, edge_median_mm = 0.0, edge_max_mm = 0.0;
    double edge_typical_mm = 0.0;  // MeshOut
    json governor;
    // ── The refined region's own quality (mesher.h MeshOut) ──────────────────
    // A local size contract is delivered by conforming bisection, which is
    // shapely nowhere except at the interface it was asked for: a rover
    // hinge-latch packet shipped a study whose interface was exactly the
    // requested size and whose mesh one layer out carried aspect_max 263 and
    // jacobian_min 0.0029. So the mesher runs a bounded quality pass over that
    // region and reports what it found and what it left. `active` is false when
    // the study made no local request, in which case the block is omitted
    // rather than reported as a row of zeros.
    bool local_refine_active = false;
    int local_refine_waves = 0;
    double local_refine_transition_depth_mm = 0.0;
    std::uint64_t local_refine_transition_marks = 0;
    std::uint64_t local_refine_outside_transition_marks = 0;
    std::uint64_t local_refine_outside_transition_checks = 0;
    int local_refine_smoothing_passes = 0;
    double local_refine_jacobian_min_before = 0.0;
    double local_refine_jacobian_min_after = 0.0;
    double local_refine_aspect_max_before = 0.0;
    double local_refine_aspect_max_after = 0.0;
    std::uint64_t local_refine_cells_below_floor_before = 0;
    std::uint64_t local_refine_cells_below_floor_after = 0;
    bool local_refine_resplit = false;
    // ── Solids the mesher FUSED, and the sub-element debris it dissolved ────
    // Both are edits to the DOMAIN the study solves, so both ride with the
    // packet: a fused body is a different structure from two touching solids
    // (it carries moment across the weld), and the volume delta is the
    // interpenetration the design model contained. `bodies` carries one entry
    // per meshed body with the 1-based STEP solid ordinals that went into it,
    // which is what lets a rigid-body refusal name an island's body.
    std::vector<chudware::sim::MeshOut::Body> bodies;
    int fused_groups = 0;
    int fused_solids = 0;
    double fused_overlap_mm3 = 0.0;
    int debris_components_dissolved = 0;
    int debris_elems_dropped = 0;
    double debris_volume_mm3 = 0.0;
    std::string note;
};

json mesh_quality_json(const MeshQualityFacts& quality, std::size_t n_nodes,
                       std::size_t n_elems, int nodes_per_elem) {
    json out = {{"n_nodes", n_nodes},
                {"n_elems", n_elems},
                {"order", nodes_per_elem == 10 ? 2 : 1}};
    // Beside n_elems because it is the same fact from the other side, and it is
    // the one a reader compares against what they asked for.
    out["char_len_mm"] =
        (std::isfinite(quality.char_len_mm) && quality.char_len_mm > 0.0)
            ? json(quality.char_len_mm)
            : json(nullptr);
    out["size_band"] = {{"applied_floor_mm", quality.size_band_applied_floor_mm},
                        {"reason", quality.size_band_reason}};
    out["edge_mm"] = {{"min", quality.edge_min_mm}, {"median", quality.edge_median_mm},
                      {"max", quality.edge_max_mm}};
    static constexpr const char* kMetrics[] = {
        "aspect_min", "aspect_avg", "aspect_max", "jacobian_min",
        "pct_poor",   "min_tet_volume_mm3",       "max_tet_edge_ratio"};
    const double values[] = {quality.aspect_min,        quality.aspect_avg,
                             quality.aspect_max,        quality.jacobian_min,
                             quality.pct_poor,          quality.min_tet_volume_mm3,
                             quality.max_tet_edge_ratio};
    for (std::size_t i = 0; i < std::size(kMetrics); ++i)
        out[kMetrics[i]] = quality.valid ? json(values[i]) : json(nullptr);
    out["lonely_nodes_repaired"] = quality.lonely_nodes_repaired;
    out["lonely_nodes_remaining"] = quality.lonely_nodes_remaining;
    out["hanging_elems_dropped"] = quality.hanging_elems_dropped;
    out["quadratic_fallback_elems"] = quality.quadratic_fallback_elems;
    out["reoriented_elems"] = quality.reoriented_elems;
    out["degenerate_elems_inflated"] = quality.degenerate_elems_inflated;
    // Connectivity and thin-wall facts are null when unavailable rather than a
    // plausible-looking 1 / 0 the reader would take for a measurement.
    out["connected_components"] = quality.connected_components > 0
                                      ? json(quality.connected_components)
                                      : json(nullptr);
    out["thin_wall_ratio"] = quality.thin_wall_ratio > 0.0
                                 ? json(quality.thin_wall_ratio)
                                 : json(nullptr);
    if (quality.thin_wall_ratio > 0.0 && quality.thin_wall_ratio < 0.5 &&
        quality.min_wall_mm > 0.0 && quality.char_len_mm > 2.0 * quality.min_wall_mm)
        out["underresolved_wall"] = {{"min_wall_mm", quality.min_wall_mm},
                                      {"elements_across", quality.thin_wall_ratio}};
    if (quality.buried_cad_area_mm2 > 0.0)
        out["closed_gap"] = {{"area_mm2", quality.buried_cad_area_mm2},
                             {"near_mm", quality.buried_cad_point}};
    if (quality.departure.measured)
        out["shape"] = chudware::sim::cad_departure_json(quality.departure);
    // Present only on a route that actually resolved fixtures; a modal or
    // mesh-level report must not imply it checked.
    if (quality.unfixed_components >= 0)
        out["unfixed_components"] = quality.unfixed_components;
    // The refined region's before/after, only where a local request was made.
    // These describe the REGION the size contract was delivered in, not the
    // whole mesh — the aspect_max / jacobian_min above still do that — because
    // a 300 k-element mesh whose refined shell is debris reads healthy on a
    // whole-mesh statistic.
    if (quality.local_refine_active)
        out["local_refine"] =
            json{{"waves", quality.local_refine_waves},
                 {"transition_depth_mm", quality.local_refine_transition_depth_mm},
                 {"transition_marks", quality.local_refine_transition_marks},
                 {"outside_transition_marks", quality.local_refine_outside_transition_marks},
                 {"outside_transition_checks", quality.local_refine_outside_transition_checks},
                 {"smoothing_passes", quality.local_refine_smoothing_passes},
                 {"jacobian_min_before", quality.local_refine_jacobian_min_before},
                 {"jacobian_min_after", quality.local_refine_jacobian_min_after},
                 {"aspect_max_before", quality.local_refine_aspect_max_before},
                 {"aspect_max_after", quality.local_refine_aspect_max_after},
                 {"cells_below_floor_before",
                  quality.local_refine_cells_below_floor_before},
                 {"cells_below_floor_after",
                  quality.local_refine_cells_below_floor_after},
                 {"resplit", quality.local_refine_resplit}};
    // ── What the mesher did to the DOMAIN before solving it ─────────────────
    // Present only when it happened, so a study on one clean solid carries
    // neither block. `fused_bodies` is per fused body: which 1-based STEP
    // solid ordinals were welded, the fused volume, and the overlap the fuse
    // removed — the interpenetration the design model carried, measured.
    if (quality.fused_groups > 0) {
        json fused = json::array();
        for (const auto& body : quality.bodies) {
            if (body.source_ordinals.size() < 2) continue;
            fused.push_back(json{{"body_ordinals", body.source_ordinals},
                                 {"volume_mm3", body.volume_mm3},
                                 {"overlap_removed_mm3", body.fused_overlap_mm3}});
        }
        out["fused_bodies"] = std::move(fused);
        out["fused_solids"] = quality.fused_solids;
        out["fused_overlap_mm3"] = quality.fused_overlap_mm3;
    }
    if (quality.debris_components_dissolved > 0)
        out["debris_islands_dissolved"] =
            json{{"components", quality.debris_components_dissolved},
                 {"elements", quality.debris_elems_dropped},
                 {"volume_mm3", quality.debris_volume_mm3}};
    if (!quality.note.empty()) out["note"] = quality.note;
    return out;
}

// A gap the mesh closed joins two faces the CAD keeps apart, so the model is
// stiffer than the part. Said as a warning because nothing else in the result
// looks wrong.
std::string closed_gap_warning(double area_mm2, const std::array<double, 3>& at, double size_mm) {
    char text[416];
    std::snprintf(text, sizeof(text),
                  "closed_gap: the mesh filled a gap or small hole that the CAD leaves open "
                  "(%.4g mm2 of CAD face is inside the mesh, for example near [%.4g, %.4g, %.4g] mm), "
                  "so its two sides are joined and the result is too stiff there. Solve again with "
                  "mesh_size_mm below the gap (delivered here: %.4g mm), or widen the gap in the "
                  "analysis model.",
                  area_mm2, at[0], at[1], at[2], size_mm);
    return text;
}

void warn_closed_gap(json& out, const MeshQualityFacts& quality) {
    if (!(quality.buried_cad_area_mm2 > 0.0)) return;
    if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
    out["warnings"].push_back(closed_gap_warning(quality.buried_cad_area_mm2, quality.buried_cad_point, quality.char_len_mm));
}

// Both ways a mesh can be a different part from the CAD model it stands for.
void warn_mesh_shape(json& out, const MeshQualityFacts& quality, bool thermal = false) {
    warn_closed_gap(out, quality);
    const std::string text = thermal
        ? chudware::sim::cad_departure_warning(quality.departure, "temperatures and heat flow there belong")
        : chudware::sim::cad_departure_warning(quality.departure);
    if (text.empty()) return;
    if (out.contains("mesh_quality") && out["mesh_quality"].contains("shape"))
        out["mesh_quality"]["shape"]["warning"] = text;
    if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
    out["warnings"].push_back(text);
}

// What the loose elements of the mesh (sim/loose_elements.h) mean for this study: what is
// fixed or loaded there, and which headline values of `out["summary"]` come from there.
void warn_loose_elements(json& out, const MeshQualityFacts& quality,
                         const std::vector<double>& points, const std::vector<int>& tets,
                         int nodes_per_elem, const std::vector<std::string>& selections,
                         const std::vector<chudware::sim::SummaryExtreme>& extremes = {}) {
    if (quality.loose_tets.empty()) return;
    if (out.contains("mesh_quality"))
        out["mesh_quality"]["loose_elements"] =
            chudware::sim::loose_elements_json(quality.loose_tets, points);
    std::vector<std::string> texts = selections;
    if (!extremes.empty() && out.contains("summary")) {
        const std::string text = chudware::sim::mark_loose_extremes(
            out["summary"],
            chudware::sim::loose_zone(quality.loose_tets, tets, nodes_per_elem, points.size() / 3),
            points, extremes);
        if (!text.empty()) texts.insert(texts.begin(), text);
    }
    if (texts.empty()) return;
    if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
    for (const std::string& text : texts) out["warnings"].push_back(text);
}

std::string utc_now_iso8601() {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
    if (!chudware::util::gmTime(now, parts)) return std::string();
    char buf[32] = {0};
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &parts) == 0)
        return std::string();
    return std::string(buf);
}

// Which engine, which mesher, which commit, when — the reproducibility half of a
// result. `solver` is the canonical route name ("chudware/fea_static", …).
json provenance_json(const char* solver) {
    json out{{"engine_build_id", engine_build_id},
             {"polymesh_commit", CHUDWARE_POLYMESH_COMMIT},
             {"solver", solver},
             {"mesher", "polyhedral-fea/graded-tet"},
             {"timestamp_utc", utc_now_iso8601()}};
#ifdef __linux__
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        out["peak_rss_gb"] = static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0);
        out["peak_rss_scope"] = "solver_process_lifetime";
    }
#endif
    return out;
}

bool vtu_evidence_missing(const nlohmann::json& study) {
    if (!study.is_object() || !study.contains("vtu_path") ||
        !study["vtu_path"].is_string())
        return false;
    const std::string path = study["vtu_path"].get<std::string>();
    if (path.empty()) return false;
    std::error_code ec;
    const bool present = std::filesystem::exists(std::filesystem::u8path(path), ec);
    return ec ? true : !present;
}

bool write_result_vtu(const nlohmann::json& study, const std::vector<double>& points,
                      const std::vector<int>& tets, int nodes_per_elem,
                      const nlohmann::json& result, std::string& path_out,
                      std::string& error) {
    path_out.clear();
    error.clear();
    if (!study.is_object() || !study.contains("vtu_path")) return true;
    const json& requested = study["vtu_path"];
    if (!requested.is_string() || requested.get<std::string>().empty()) {
        error = "vtu_path must be a non-empty absolute path";
        return false;
    }
    const std::string path = requested.get<std::string>();
    if (!std::filesystem::u8path(path).is_absolute()) {
        error = "vtu_path must be an absolute path, got '" + path + "'";
        return false;
    }
    const std::size_t n_nodes = points.size() / 3;
    auto nodal = [&](const char* key) {
        std::vector<double> values;
        if (result.contains(key) && result[key].is_array()) {
            values.reserve(result[key].size());
            for (const auto& x : result[key])
                values.push_back(x.is_number() ? x.get<double>() : 0.0);
        }
        return values;
    };
    std::vector<VtuPointField> fields;
    {
        for (const char* vector : {"displacement", "permanent_displacement"}) {
            std::vector<double> disp = nodal(vector);
            if (disp.size() == n_nodes * 3)
                fields.push_back(VtuPointField{vector, 3, std::move(disp)});
        }
    }
    // von_mises is the node-averaged nodal field the summary reduces; summary_node
    // is the 1/0 mask that reduction uses (0 = inside the ideal-fixture ring the
    // solver excludes as a clamp singularity). Both ride in the file, so
    //   max{ von_mises[i] : summary_node[i] == 1 } == summary.max_von_mises_masked_mpa
    //   max{ von_mises[i] }                        == summary.max_von_mises_raw_mpa
    // hold by construction and the field can never silently contradict the packet.
    // equivalent_plastic_strain rides beside them on an elastic-plastic run: it is the
    // field that says WHERE the redistribution happened, and a von Mises plot capped
    // at the flow stress is uninterpretable without it.
    for (const char* scalar :
         {"von_mises", "summary_node", "temperature", "equivalent_plastic_strain", "factor_of_safety"}) {
        std::vector<double> values = nodal(scalar);
        if (values.size() == n_nodes)
            fields.push_back(VtuPointField{scalar, 1, std::move(values)});
    }
    // The node-averaged stress tensor (MPa) as one 6-component field in VTK's
    // symmetric-tensor order xx, yy, zz, xy, yz, xz. Through-wall stress
    // linearization (VIII-2 Annex 5-A) needs every component, not von Mises.
    {
        const char* keys[6] = {"stress_xx", "stress_yy", "stress_zz",
                               "stress_xy", "stress_yz", "stress_xz"};
        std::vector<std::vector<double>> comp;
        for (const char* k : keys) comp.push_back(nodal(k));
        if (std::all_of(comp.begin(), comp.end(),
                        [&](const std::vector<double>& c) { return c.size() == n_nodes; })) {
            std::vector<double> tensor(n_nodes * 6);
            for (std::size_t i = 0; i < n_nodes; ++i)
                for (std::size_t k = 0; k < 6; ++k) tensor[i * 6 + k] = comp[k][i];
            fields.push_back(VtuPointField{"stress", 6, std::move(tensor)});
        }
    }
    // Modal: mode_shapes is flat n_modes*n*3, so each eigenvector becomes its own
    // 3-vector field and a reader can animate one mode at a time. The shapes a quarter of a swing later, of a
    // part that turns, follow under names of their own.
    for (const auto& [key, prefix] : {std::pair{"mode_shapes", "mode_"}, std::pair{"quarter_shapes", "quarter_mode_"}}) {
        const std::vector<double> shapes = nodal(key);
        const std::size_t per_mode = n_nodes * 3;
        if (per_mode > 0 && !shapes.empty() && shapes.size() % per_mode == 0) {
            const std::size_t n_modes = shapes.size() / per_mode;
            for (std::size_t m = 0; m < n_modes; ++m)
                fields.push_back(VtuPointField{
                    prefix + std::to_string(m + 1), 3,
                    std::vector<double>(shapes.begin() + static_cast<std::ptrdiff_t>(m * per_mode),
                                        shapes.begin() +
                                            static_cast<std::ptrdiff_t>((m + 1) * per_mode))});
        }
    }
    // Transient conduction: the final field is `temperature`, and each saved time is its own field
    // named by its time in seconds, so one file holds the whole history.
    const char* history = result.contains("plot_frames") ? "plot_frames" : "frames";
    if (result.contains(history) && result[history].is_array() && result[history].size() > 1) {
        for (const auto& frame : result[history]) {
            auto values = frame["temperature"].get<std::vector<double>>();
            if (values.size() != n_nodes) continue;
            char name[48];
            std::snprintf(name, sizeof name, "temperature@%.9g", frame["t_s"].get<double>());
            fields.push_back(VtuPointField{name, 1, std::move(values)});
        }
    }
    // What a reader needs to animate the file honestly: whether part of the load gives that part
    // of the result, and the frequency or load factor of each mode.
    std::vector<VtuRunField> run_fields;
    if (result.contains("von_mises"))
        run_fields.push_back({"proportional_to_load", {proportional_to_load(result) ? 1.0 : 0.0}});
    for (const char* key : {"freqs_hz", "load_factors"})
        if (result.contains(key) && result[key].is_array() && !result[key].empty())
            run_fields.push_back({key, result[key].get<std::vector<double>>()});
    if (fields.empty()) {
        error = "vtu_path was requested but the result carries no nodal field "
                "matching the solved mesh";
        return false;
    }
    const auto material_ids = result.contains("material_id")
        ? result["material_id"].get<std::vector<uint16_t>>() : std::vector<uint16_t>{};
    if (!write_vtu(path, points, tets, nodes_per_elem, fields, error, material_ids, run_fields))
        return false;
    path_out = path;
    return true;
}
}  // namespace detail

namespace {

// Round half-away-from-zero to `nd` decimals, matching Python's round() closely
// enough for the summary fields (values are positive magnitudes here). Python's
// round() is banker's rounding, but the oracle's parity gate compares the
// summary at rel 1e-5, far coarser than the rounding step, so a standard
// half-away round reproduces the displayed value within tolerance. We keep the
// rounding ONLY to mirror the oracle's reported precision.
double round_nd(double v, int nd) {
    double scale = std::pow(10.0, nd);
    return std::round(v * scale) / scale;
}

bool finite3(const json& v) {
    if (!v.is_array() || v.size() != 3) return false;
    for (const auto& x : v) {
        if (!x.is_number()) return false;
        const double d = x.get<double>();
        if (!std::isfinite(d)) return false;
    }
    return true;
}

bool nonzero3(const json& v) {
    double n2 = 0.0;
    for (const auto& x : v) {
        const double d = x.get<double>();
        n2 += d * d;
    }
    return std::isfinite(n2) && n2 > 0.0;
}

bool has_mesh_source(const json& study) {
    const bool step = study.contains("step_path") && study["step_path"].is_string() &&
                      !study["step_path"].get<std::string>().empty();
    const bool inl = study.contains("points") && study["points"].is_array() &&
                     !study["points"].empty() && study.contains("tets") &&
                     study["tets"].is_array() && !study["tets"].empty();
    return step || inl;
}
bool finite_vec3_json(const json& value) {
    if (!value.is_array() || value.size() < 3) return false;
    for (int i = 0; i < 3; ++i)
        if (!value[i].is_number() ||
            !std::isfinite(value[i].get<double>()))
            return false;
    return true;
}

// Sum of the CAD face areas (mm^2) a faceset names through doc_face_points'
// cad_area_mm2, or 0 when any face lacks one (an inline mesh, a hand-built faceset).
double faceset_cad_area(const json& fs) {
    auto one = [](const json& f) {
        if (!f.is_object() || !f.contains("cad_area_mm2") || !f["cad_area_mm2"].is_number())
            return 0.0;
        const double a = f["cad_area_mm2"].get<double>();
        return std::isfinite(a) && a > 0.0 ? a : 0.0;
    };
    if (!fs.is_object() || !fs.contains("facesets")) return one(fs);
    double total = 0.0;
    for (const auto& child : fs["facesets"]) {
        const double a = one(child);
        if (!(a > 0.0)) return 0.0;
        total += a;
    }
    return total;
}

// The middle of the CAD faces by their exact areas, or nullopt when any face lacks it.
std::optional<Eigen::Vector3d> faceset_cad_centroid(const json& fs) {
    const double total = faceset_cad_area(fs);
    if (!(total > 0.0)) return std::nullopt;
    Eigen::Vector3d sum = Eigen::Vector3d::Zero();
    const auto add = [&](const json& f) {
        if (!f.contains("cad_centroid_mm")) return false;
        const json& c = f["cad_centroid_mm"];
        sum += f["cad_area_mm2"].get<double>() *
               Eigen::Vector3d(c[0].get<double>(), c[1].get<double>(), c[2].get<double>());
        return true;
    };
    if (!fs.contains("facesets")) {
        if (!add(fs)) return std::nullopt;
    } else {
        for (const auto& child : fs["facesets"])
            if (!add(child)) return std::nullopt;
    }
    return Eigen::Vector3d(sum / total);
}

bool validate_faceset_input(const json& fs, std::string& error) {
    if (!fs.is_object()) {
        error = "faceset must be an object";
        return false;
    }
    if (fs.contains("facesets")) {
        for (const char* key : {"points", "tol_mm", "perp_tol_mm", "face_normal", "plane_edges", "surface"}) {
            if (fs.contains(key)) {
                error = std::string("compound faceset cannot contain ") + key +
                        "; geometry belongs on each terminal faceset";
                return false;
            }
        }
        const auto& children = fs["facesets"];
        if (!children.is_array() || children.empty()) {
            error = "compound faceset requires a non-empty facesets array";
            return false;
        }
        for (size_t i = 0; i < children.size(); ++i) {
            if (children[i].is_object() && children[i].contains("facesets")) {
                error = "compound faceset children must be terminal facesets";
                return false;
            }
            if (!validate_faceset_input(children[i], error)) {
                error = "compound faceset child " + std::to_string(i) + ": " + error;
                return false;
            }
        }
        return true;
    }
    if (!fs.contains("points") || !fs["points"].is_array() ||
        fs["points"].empty()) {
        error = "faceset requires a non-empty points array";
        return false;
    }
    size_t flat_count = 0;
    for (const auto& point : fs["points"]) {
        if (point.is_array()) {
            if (!finite_vec3_json(point)) {
                error = "faceset points must contain finite 3-vectors";
                return false;
            }
            flat_count += 3;
        } else if (point.is_number() &&
                   std::isfinite(point.get<double>())) {
            ++flat_count;
        } else {
            error = "faceset points must contain finite numbers";
            return false;
        }
    }
    if (flat_count < 3 || flat_count % 3 != 0) {
        error = "faceset points must contain complete 3-vectors";
        return false;
    }
    for (const char* key : {"tol_mm", "perp_tol_mm"}) {
        if (!fs.contains(key)) continue;
        if (!fs[key].is_number() ||
            !std::isfinite(fs[key].get<double>()) ||
            !(fs[key].get<double>() > 0.0)) {
            error = std::string("faceset ") + key +
                    " must be finite and positive";
            return false;
        }
    }
    if (fs.contains("cad_centroid_mm") && !finite_vec3_json(fs["cad_centroid_mm"])) {
        error = "faceset cad_centroid_mm must be a finite 3-vector";
        return false;
    }
    if (fs.contains("face_normal")) {
        if (!finite_vec3_json(fs["face_normal"])) {
            error = "faceset face_normal must be a finite 3-vector";
            return false;
        }
        double norm2 = 0.0;
        for (int i = 0; i < 3; ++i) {
            const double x = fs["face_normal"][i].get<double>();
            norm2 += x * x;
        }
        if (!std::isfinite(norm2) || !(norm2 > 0.0)) {
            error = "faceset face_normal must be non-zero";
            return false;
        }
    }
    if (fs.contains("outward") &&
        (!fs["outward"].is_number() || std::fabs(fs["outward"].get<double>()) != 1.0)) {
        error = "faceset outward must be 1 or -1";
        return false;
    }
    if (fs.contains("plane_edges")) {
        const json& edges = fs["plane_edges"];
        if (!fs.contains("face_normal") || fs.contains("surface") ||
            !edges.is_array() || edges.empty()) {
            error = "faceset plane_edges requires a plane normal and boundary edges";
            return false;
        }
        for (const auto& line : edges) {
            if (!line.is_array() || line.size() < 2 ||
                !std::all_of(line.begin(), line.end(), finite_vec3_json)) {
                error = "faceset plane_edges requires polylines of finite 3-vectors";
                return false;
            }
        }
    }
    if (fs.contains("surface")) {
        const json& surface = fs["surface"];
        if (!surface.is_object() || !surface.contains("type") ||
            !surface["type"].is_string()) {
            error = "faceset surface requires a string type";
            return false;
        }
        const std::string type = surface["type"].get<std::string>();
        auto positive_number = [&](const char* key) {
            return surface.contains(key) && surface[key].is_number() &&
                   std::isfinite(surface[key].get<double>()) &&
                   surface[key].get<double>() > 0.0;
        };
        auto valid_axis = [&](const json& value) {
            if (!finite_vec3_json(value)) return false;
            double norm2 = 0.0;
            for (int i = 0; i < 3; ++i) {
                const double x = value[i].get<double>();
                norm2 += x * x;
            }
            return std::isfinite(norm2) && norm2 > 0.0;
        };
        if (!finite_vec3_json(surface.value("origin", json::array()))) {
            error = "faceset surface requires a finite origin";
            return false;
        }
        if (surface.contains("trim")) {
            if (!faceset_trim_valid(fs)) {
                error = "invalid surface trim: expected x, y and z directions, the least coordinates and edges of [angle, place] pairs";
                return false;
            }
        }
        if (type == "sphere") {
            if (!positive_number("radius")) {
                error = "sphere faceset requires a positive finite radius";
                return false;
            }
        } else if (type == "cylinder") {
            if (!positive_number("radius") ||
                !valid_axis(surface.value("axis", json::array()))) {
                error = "cylinder faceset requires positive radius and non-zero finite axis";
                return false;
            }
            FacesetSurface parsed;
            if (surface.contains("cylinder_trim") && !faceset_surface(fs, parsed)) {
                error = "invalid cylinder_trim: expected ordered axial limits, radial direction and half-angle";
                return false;
            }
        } else if (type == "cone") {
            if (!positive_number("semi_angle_rad") ||
                surface["semi_angle_rad"].get<double>() >= 1.5707963 ||
                !valid_axis(surface.value("axis", json::array()))) {
                error = "cone faceset requires a valid semi-angle and non-zero finite axis";
                return false;
            }
        } else if (type == "torus") {
            if (!positive_number("major_radius") ||
                !positive_number("minor_radius") ||
                !valid_axis(surface.value("axis", json::array()))) {
                error = "torus faceset requires positive radii and non-zero finite axis";
                return false;
            }
        } else {
            error = "unsupported faceset surface type '" + type + "'";
            return false;
        }
    }
    return true;
}


// Pull a flat double array from a JSON node (array of numbers); empty if absent.
std::vector<double> json_doubles(const json& j) {
    std::vector<double> v;
    if (j.is_array()) {
        v.reserve(j.size());
        for (const auto& x : j) v.push_back(x.get<double>());
    }
    return v;
}

// Pull a flat int array from a JSON node.
std::vector<int> json_ints(const json& j) {
    std::vector<int> v;
    if (j.is_array()) {
        v.reserve(j.size());
        for (const auto& x : j) v.push_back(x.get<int>());
    }
    return v;
}

// Flatten a faceset's points field ([[x,y,z],...] OR an already-flat [x,y,z,...])
// into a flat k*3 sample array.
std::vector<double> faceset_sample(const json& points_node) {
    std::vector<double> sample;
    if (!points_node.is_array()) return sample;
    for (const auto& p : points_node) {
        if (p.is_array()) {
            for (const auto& c : p) sample.push_back(c.get<double>());
        } else {
            sample.push_back(p.get<double>());  // tolerate a pre-flattened list
        }
    }
    return sample;
}

// Extract face_normal and perp_tol from a faceset JSON object.
// Returns true when the normal is present and valid (all 3 components set).
// face_normal out: [nx, ny, nz], perp_tol out: mm threshold in normal direction.
bool faceset_normal(const json& fs, std::array<double, 3>& face_normal, double& perp_tol) {
    if (!fs.contains("face_normal") || !fs["face_normal"].is_array() ||
        fs["face_normal"].size() < 3)
        return false;
    const auto& nj = fs["face_normal"];
    face_normal = {nj[0].get<double>(), nj[1].get<double>(), nj[2].get<double>()};
    perp_tol = fs.value("perp_tol_mm", 1.5);
    const double norm = std::sqrt(face_normal[0] * face_normal[0] +
                                  face_normal[1] * face_normal[1] +
                                  face_normal[2] * face_normal[2]);
    if (!std::isfinite(norm) || !(norm > 0.0) || !std::isfinite(perp_tol) ||
        !(perp_tol > 0.0))
        return false;
    for (double& x : face_normal) x /= norm;
    return true;
}

// The two numbers the MESH needs out of study.contact, read leniently: the
// contact block's own strict validation runs later (it has to, because a
// malformed block must refuse the STUDY, not the mesh), and this pass only ever
// asks the mesher for MORE resolution. A block that is not an object, disabled,
// or carries a non-positive size simply requests nothing.
double contact_interface_size_mm(const json& study) {
    if (!study.contains("contact") || !study["contact"].is_object()) return 0.0;
    const json& c = study["contact"];
    if (!c.value("enabled", true)) return 0.0;
    const double size = c.value("interface_size_mm", 0.0);
    return std::isfinite(size) && size > 0.0 ? size : 0.0;
}

// How far the DELIVERED interface size may sit above the requested one before
// the study is refused. The number and its reasoning live in sim/mesher.h
// (kLocalContractSlack), because the mesher's own last-resort re-fill decides
// whether to spend a whole second fill on the same question and the two must
// not disagree about whether a contract was met.
constexpr double kInterfaceContractSlack = chudware::sim::kLocalContractSlack;

double contact_max_gap_mm(const json& study) {
    if (!study.contains("contact") || !study["contact"].is_object()) return 0.5;
    const double gap = study["contact"].value("max_gap_mm", 0.5);
    return std::isfinite(gap) && gap > 0.0 ? gap : 0.5;
}

// One policy parser for both refinement seeds and the final physics pairing.
// Refining a bonded/free pair as if it were contact fills a thin sleeve from
// both sides even when only its inner running fit needs the requested size.
bool contact_interface_policy(const json& study, bool contact_enabled,
                              ContactCandidateOptions& options, std::string& error) {
    if (!study.contains("interfaces") || study["interfaces"].is_null()) return true;
    const auto& spec = study["interfaces"];
    auto fail = [&](std::string message) { error = "fea_static: " + message; return false; };
    if (!spec.is_object()) return fail("interfaces must be an object");
    if (spec.contains("default") && !spec["default"].is_string())
        return fail("interfaces.default must be contact, bonded or free");
    const std::string mode = spec.value("default", contact_enabled ? "contact" : "free");
    if (mode != "contact" && mode != "bonded" && mode != "free")
        return fail("interfaces.default must be contact, bonded or free");
    options.default_interface = mode == "contact" ? InterfaceKind::Contact :
        mode == "bonded" ? InterfaceKind::Bonded : InterfaceKind::Free;
    for (const char* key : {"bonded", "contact"}) {
        if (!spec.contains(key)) continue;
        if (!spec[key].is_array())
            return fail(std::string("interfaces.") + key + " must be a list of body pairs");
        auto& pairs = std::strcmp(key, "bonded") == 0 ? options.bonded_pairs : options.contact_pairs;
        for (const auto& pair : spec[key]) {
            if (!pair.is_array() || pair.size() != 2 ||
                !pair[0].is_number_integer() || !pair[1].is_number_integer())
                return fail("interfaces pair " + pair.dump() +
                    " needs two STEP solid ordinals; resolve document body names before meshing");
            pairs.push_back({pair[0].get<int>(), pair[1].get<int>()});
        }
    }
    if (study.contains("bond_gap_mm")) {
        const auto& gap = study["bond_gap_mm"];
        if (!gap.is_number() || !std::isfinite(gap.get<double>()) || gap.get<double>() < 0.0)
            return fail("bond_gap_mm must be finite and non-negative");
        options.bond_gap_mm = gap.get<double>();
    }
    return true;
}

// study.contact.friction is the coefficient for every pair of touching bodies;
// study.contact.friction_pairs [[1, 2, 0.3], ...] sets another one for a pair, by STEP solid
// ordinals as in study.interfaces.
struct ContactFrictionInput {
    double all = 0.0;
    std::map<std::array<int, 2>, double> pairs;  // the lower ordinal first
    double between(int a, int b) const {
        const auto it = pairs.find({std::min(a, b), std::max(a, b)});
        return it != pairs.end() ? it->second : all;
    }
    bool any() const {
        return all > 0.0 || std::any_of(pairs.begin(), pairs.end(), [](const auto& p) { return p.second > 0.0; });
    }
};

bool contact_friction_input(const json& study, ContactFrictionInput& out, std::string& error) {
    if (!study.contains("contact") || !study["contact"].is_object()) return true;
    const json& contact = study["contact"];
    const auto coefficient = [&](const json& value, double& into) {
        into = value.is_number() ? value.get<double>() : -1.0;
        return into >= 0.0 && into <= 2.0;
    };
    if (contact.contains("friction") && !contact["friction"].is_null() &&
        !coefficient(contact["friction"], out.all)) {
        error = "fea_static: contact.friction must be a friction coefficient from 0 to 2";
        return false;
    }
    if (!contact.contains("friction_pairs") || contact["friction_pairs"].is_null()) return true;
    bool good = contact["friction_pairs"].is_array();
    if (good)
        for (const json& row : contact["friction_pairs"]) {
            double value = 0.0;
            good = row.is_array() && row.size() == 3 && row[0].is_number_integer() &&
                   row[1].is_number_integer() && row[0] != row[1] && coefficient(row[2], value);
            if (!good) break;
            const int a = row[0].get<int>(), b = row[1].get<int>();
            good = out.pairs.emplace(std::array<int, 2>{std::min(a, b), std::max(a, b)}, value).second;
            if (!good) break;
        }
    if (!good)
        error = "fea_static: contact.friction_pairs must list each pair of bodies once, as [first "
                "body, second body, friction coefficient from 0 to 2] with STEP solid ordinals, "
                "for example [[1, 2, 0.3]]";
    return good;
}

// Has the study DECLARED how the interfaces between its bodies are treated? A
// `contact` block (enabled) or a positive `bond_gap_mm` says the bodies are
// meant to stay separate and to interact through their surfaces, so the mesher
// must not fuse touching solids into one body (mesher.h
// MeshOptions::declared_interfaces). Read leniently for the same reason as the
// two above: a malformed block refuses the STUDY later, not the mesh.
bool declares_body_interfaces(const json& study) {
    if (study.contains("interfaces") && study["interfaces"].is_object()) return true;
    if (study.contains("contact") && study["contact"].is_object() &&
        study["contact"].value("enabled", true))
        return true;
    if (study.contains("bond_gap_mm") && study["bond_gap_mm"].is_number() &&
        study["bond_gap_mm"].get<double>() > 0.0)
        return true;
    if (const char* env = std::getenv("CHUDWARE_FEA_BOND_GAP_MM")) {
        char* end = nullptr;
        const double parsed = std::strtod(env, &end);
        if (end != env && *end == '\0' && std::isfinite(parsed) && parsed > 0.0)
            return true;
    }
    return false;
}

// The contact.resolution block: the discretization facts a reader needs to know
// whether "contact_force_n / contact_area_mm2" is a pressure or an artefact.
// Same shape whether the study was refused before the solve (the a-priori
// clause: this mesh cannot describe the interface) or after it (the load
// crossed through too few pairs), so a caller parses one thing.
//
// `criterion` says WHICH a-priori test was applied, and the numbers that follow
// are the ones that test uses: a clearance carries ratio/max_ratio, two
// TOUCHING faces have no clearance and carry the candidate patch area and the
// coarsest element size that patch admits. Printing "clearance 0 mm" beside a
// ratio of 0 read as a resolved interface however coarse the mesh was.
// Share of the contact force on sharp edges above which a study is an edge bite. A flat pad
// two elements wide still has about half of it on its rim.
constexpr double kEdgeBiteFraction = 0.75;
// A contact-held part that carries less of the load than this is below what the solve resolves.
constexpr double kMinJudgedShare = 0.01;
constexpr const char* kClosedFitNote =
    "The clearance was closed as asked, so the parts start in contact. The movement leaves out "
    "the clearance and any tilt within it, and the load spreads wider than in the real fit: "
    "movement and peak stress can both be far too low. Leave closed_fit off to include the clearance.";

json contact_resolution_json(const ContactResolution& r) {
    json out{{"h_interface_mm", round_nd(r.h_interface_mm, 6)},
             {"gap_mm", round_nd(r.gap_mm, 6)},
             {"mode", r.closed_fit_pairs > 0 ? "closed_fit" : "resolved"},
             {"criterion", r.criterion ? r.criterion : kCriterionClearance},
             {"candidate_pairs", r.candidate_pairs},
             {"seatable_pairs", r.seatable_pairs},
             // The LENGTH that decided seatable_pairs: a candidate at or below it is
             // a gap this mesh cannot tell from touching, so it starts the solve
             // seated (fea_contact.h kSeatFractionH). initial_penetration_max_mm is
             // how deep the placement/facet error pushed a node through the partner
             // face; it was clamped to a touching gap rather than turned into force.
             {"seat_limit_mm", round_nd(r.seat_limit_mm, 6)},
             {"initial_penetration_max_mm", round_nd(r.initial_penetration_max_mm, 6)},
             {"seatable_nodes", r.seatable_nodes},
             {"min_active_nodes", r.min_active_nodes},
             {"candidate_area_mm2", round_nd(r.candidate_area_mm2, 6)},
             {"required_interface_size_mm", round_nd(r.required_interface_size_mm, 4)},
             // Where gap_mm came from, and what the mesh alone would have said.
             // On a curved fit those are different numbers and the difference is
             // the whole reason the guard used to be unsatisfiable: the rover
             // hinge's 0.300 mm saddle clearance read 0.03665 mm on the facets
             // and demanded an interface size no mesher could deliver
             // (fea_contact.h ContactGapProbe). `gap_source` is "cad_faces" when
             // the analytic surfaces answered, "mesh_facets" when there was
             // nothing to project onto; `gap_fallback_nodes` counts the nodes in
             // repaired/dissolved regions that kept the facet value anyway.
             {"gap_source", r.gap_analytic ? "cad_faces" : "mesh_facets"},
             {"gap_facet_mm", round_nd(r.gap_facet_mm, 6)},
             {"facet_error_mm", round_nd(r.facet_error_mm, 6)},
             {"gap_fallback_nodes", r.gap_fallback_nodes},
             {"resolved", r.resolved}};
    if (r.closed_fit_pairs > 0)
        out["closed_fit"] = json{
            {"pairs", r.closed_fit_pairs},
            {"gap_mm_max", round_nd(r.closed_fit_gap_mm_max, 6)},
            {"limit_mm", round_nd(r.closed_fit_limit_mm, 6)},
            {"note", kClosedFitNote}};
    if (criterion_is(r.criterion, kCriterionPatchArea)) {
        out["max_h_interface_mm"] = round_nd(r.max_h_interface_mm, 4);
        out["min_elements_across_patch"] = kContactMinPatchElems;
    } else {
        out["ratio"] = round_nd(r.ratio, 4);
        out["max_ratio"] = r.max_ratio;
    }
    if (r.active_nodes >= 0) {
        out["active_nodes"] = r.active_nodes;
        out["contact_area_mm2"] = round_nd(r.contact_area_mm2, 6);
    }
    if (!r.reason.empty()) out["reason"] = r.reason;
    return out;
}

// The parts of a STEP or BREP file, null when it cannot be read.
TopoDS_Shape read_geometry(const std::string &path) {
  TopoDS_Shape shape;
  try {
    std::string ending = std::filesystem::u8path(path).extension().string();
    for (char &c : ending) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ending == ".brep") {
      BRep_Builder builder;
      if (!BRepTools::Read(shape, path.c_str(), builder)) return {};
      return shape;
    }
    chudware::init_exchange_translators();
    STEPControl_Reader reader;
    if (reader.ReadFile(path.c_str()) != IFSelect_RetDone) return {};
    reader.TransferRoots();
    return reader.OneShape();
  } catch (const Standard_Failure &) {
  } catch (const std::exception &) {
  }
  return {};
}

// Where faces square to a bolt lie between its head and its nut: the joints it clamps.
void find_joints(const std::string &step_path, std::vector<chudware::sim::BoltSpec> &bolts) {
  const TopoDS_Shape shape = read_geometry(step_path);
  if (shape.IsNull()) return;
  try {
    IntCurvesFace_ShapeIntersector faces;
    faces.Load(shape, Precision::Confusion());
    for (chudware::sim::BoltSpec &b : bolts) {
      const double length = (b.nut - b.head).norm(), slack = 0.05 * b.d;
      const Eigen::Vector3d axis = (b.nut - b.head) / length, at = b.head + 0.5 * (0.5 * b.d + b.seat_radius) * axis.unitOrthogonal();
      const gp_Dir along(axis.x(), axis.y(), axis.z());
      faces.Perform(gp_Lin(gp_Pnt(at.x(), at.y(), at.z()), along), slack, b.tapped ? length + slack : length - slack);
      if (!faces.IsDone()) continue;
      for (int i = 1; i <= faces.NbPnt(); ++i) {
        const double depth = faces.WParameter(i);
        const BRepAdaptor_Surface surface(faces.Face(i));
        if (surface.GetType() == GeomAbs_Plane && surface.Plane().Axis().Direction().IsParallel(along, 0.05) &&
            std::none_of(b.joints_mm.begin(), b.joints_mm.end(), [&](double other) { return std::abs(other - depth) < slack; }))
          b.joints_mm.push_back(depth);
      }
    }
  } catch (const Standard_Failure &) {
  }
}

// The mesh of a STEP study with everything that asks for smaller elements somewhere: null with a reason in `err`.
std::shared_ptr<const MeshOut> mesh_step_part(const json &study, MeshOptions options, const MeshLocalRefine *finer,
                                              json &governor, std::string &err) {
  if (finer) options.local_refine = *finer;
  const std::string step_path = study["step_path"].get<std::string>();
  // A contact interface with its own size keeps it: one mesh has one local size.
  std::vector<chudware::sim::BoltSpec> bolts;
  std::string unreadable;  // the study itself refuses such bolts
  const double seat_elements = study.value("bolt_seat_elements", chudware::sim::kSeatElements);
  if (!finer && seat_elements > 0.0 && study.contains("bolts") && !(contact_interface_size_mm(study) > 0.0) &&
      chudware::sim::parse_bolts(study["bolts"], bolts, unreadable) && !bolts.empty()) {
    find_joints(step_path, bolts);
    const double nodes = study.value("bolt_seat_nodes", chudware::sim::kSeatNodes);
    options.local_refine = chudware::sim::finer_seats(bolts, seat_elements, nodes,
                                                      nodes >= chudware::sim::kSeatNodesStatic && study.value("bolt_rims", true));
  }
  auto mesh = mesh_step_cached(step_path, options);
  for (const double across : {0.5 * seat_elements, 0.0}) {  // the seats alone are no reason to refuse a part
    if (mesh->ok || bolts.empty()) break;
    options.local_refine = across > 0.0 ? chudware::sim::finer_seats(bolts, across) : MeshLocalRefine{};
    mesh = mesh_step_cached(step_path, options);
  }
  governor = mesh_governor_json(*mesh);
  if (!mesh->ok) {
    err = "mesh failed: " + mesh->error;
    return nullptr;
  }
  // ── contact.interface_size_mm: LOCAL refinement of the contact faces ──────
  // The candidate faces are only knowable from a mesh, so this is a two-pass
  // operation: mesh once, find the pairs the study's own max_gap_mm produces,
  // then re-mesh with those candidate nodes as local refinement seeds. It is
  // the interface that gets refined, not the part — the whole reason the knob
  // exists is that resolving a 0.35 mm clearance with a uniform element size
  // costs a million elements.
  if (const double interface_size = contact_interface_size_mm(study);
      interface_size > 0.0) {
    // No gap probe here, deliberately: this pass wants SEED LOCATIONS. With
    // interface_sample_mm set, faces count up to max_gap_mm plus what flat facets
    // can lie off a round surface, so every face the study will later judge is
    // refined, plus a few that turn out to be further apart. Paying for a second
    // CAD read to refine slightly fewer faces would be the wrong trade.
    ContactCandidateOptions seed_options;
    seed_options.max_gap_mm = contact_max_gap_mm(study);
    seed_options.interface_sample_mm = 2.0 * interface_size;
    if (!contact_interface_policy(study, true, seed_options, err)) return nullptr;
    if (!mesh->bodies.empty())
        seed_options.node_body_ordinal = [&](int node) {
            for (const auto& body : mesh->bodies)
                if (node >= body.node_begin && node < body.node_end)
                    return body.source_ordinals.empty() ? 0 : body.source_ordinals.front();
            return 0;
        };
    const ContactCandidateSet probe = fea_contact_candidates(
        mesh->points, mesh->tets, mesh->nodes_per_elem, /*E_mpa=*/1.0,
        seed_options);
    if (probe.error.empty() && !probe.springs.empty()) {
      MeshOptions refined = options;
      refined.local_refine.size_mm = interface_size;
      // One coarse element of influence around each seed, and never less than
      // the requested size: the coarse candidates are a node spacing apart,
      // so a narrower band would refine dots instead of the interface.
      refined.local_refine.band_mm =
          std::max(mesh->char_len_mm, 2.0 * interface_size);
      refined.local_refine.max_depth_mm = 3.0 * interface_size;
      refined.local_refine.label = "contact interface";
      // Seeds at the candidate NODES themselves and at points between them wherever the
      // two faces are that close — on both bodies, so both faces are refined — deduped
      // onto a grid of the requested size so a dense set cannot blow the seed count up.
      // The midpoint of the pair was tried first and is worse: it lies in the clearance,
      // i.e. outside both solids, and the fill carves those cells away.
      std::set<std::array<long long, 3>> cells;
      const double cell = std::max(interface_size, 1e-6);
      auto seed = [&](const double* p) {
          const std::array<long long, 3> key{
              static_cast<long long>(std::floor(p[0] / cell)),
              static_cast<long long>(std::floor(p[1] / cell)),
              static_cast<long long>(std::floor(p[2] / cell))};
          if (!cells.insert(key).second) return;
          for (int c = 0; c < 3; ++c)
              refined.local_refine.points.push_back(p[c]);
      };
      for (const ContactSpring& s : probe.springs) {
          seed(&mesh->points[static_cast<size_t>(s.a) * 3]);
          seed(&mesh->points[static_cast<size_t>(s.b) * 3]);
      }
      for (size_t i = 0; i + 2 < probe.interface_points.size(); i += 3)
          seed(&probe.interface_points[i]);
      const auto refined_mesh = mesh_step_cached(step_path, refined);
      governor = mesh_governor_json(*refined_mesh);
      // A refinement contract that cannot be met is a REFUSAL, not a silent
      // fallback to the coarse mesh the study asked to get away from.
      if (!refined_mesh->ok) {
        err = "mesh failed with contact.interface_size_mm = " +
              std::to_string(interface_size) + " mm: " + refined_mesh->error;
        return nullptr;
      }
      // ── The contract is VERIFIED, not assumed ────────────────────────────
      // Every lever that can raise a local size raises it silently: the
      // lattice cannot place below background/4, polymesh floors the
      // background at its own grid-cell budget, and the element ceiling stops
      // the bisection waves. The live keyway asked for 0.35 mm and solved a
      // 1.299 mm interface — converged, balanced, and physically meaningless.
      // So the achieved size is measured on the mesh and a miss refuses,
      // naming what bound and what IS achievable.
      const double achieved = refined_mesh->local_refine_achieved_mm;
      if (achieved > kInterfaceContractSlack * interface_size) {
        char text[768];
        if (refined_mesh->local_refine_ceiling_bound)
          std::snprintf(
              text, sizeof(text),
              "contact.interface_size_mm = %.4g mm was not delivered: the local "
              "refinement stopped at this machine's mesh element ceiling of %llu "
              "elements (%d element(s) added over %d bisection wave(s)), so the "
              "element size AT the interface is %.4g mm. Free memory (the ceiling "
              "is the study memory budget divided by the measured mesh cost per "
              "element) or isolate a smaller assembly — %.4g mm is what this "
              "ceiling affords here",
              interface_size,
              static_cast<unsigned long long>(
                  refined_mesh->local_refine_element_ceiling),
              refined_mesh->local_refine_elems_added,
              refined_mesh->local_refine_waves, achieved, achieved);
        else {
          // ── The remedy has to be a LEGAL value, and it was not ───────────
          // `interface_size_mm` becomes the h_min of the mesher's own graded
          // size field, whose h_max is the background, so a request ABOVE the
          // background is not a coarser request — it is an illegal one
          // (`GradedSizing: need 0 < h_min <= h_max`, reproduced on a rover
          // hinge saddle at a 1.2 mm background). Advising "pass `achieved` or
          // coarser" when `achieved` exceeded the background therefore closed
          // the box: every request at or below the background was refused as
          // undeliverable and every request above it mesh-FAILED, which is the
          // "no legal value exists" dead end for contact studies.
          // The field now clamps h_min to the background (mesher.cpp
          // local_size_field), so a coarse request is legal and trivially met;
          // this text must still only ever name a value inside (0, background].
          const double background = refined_mesh->char_len_mm;
          const double legal = std::min(achieved, background);
          if (achieved <= background)
            std::snprintf(
                text, sizeof(text),
                "contact.interface_size_mm = %.4g mm was not delivered: after "
                "%d bisection wave(s) the element size AT the interface is "
                "%.4g mm (background %.4g mm, the fill's own graded floor "
                "%.4g mm — bisection is what goes below that). The study is "
                "refused rather than solved on an interface coarser than it "
                "asked for. Legal remedies: pass interface_size_mm between "
                "%.4g mm and the %.4g mm background (it is the size field's "
                "h_min and must satisfy 0 < interface_size_mm <= "
                "mesh_size_mm), lower mesh_size_mm to about %.4g mm so the "
                "fill itself places the request, or re-isolate the bodies so "
                "the interface carries fewer candidate faces",
                interface_size, refined_mesh->local_refine_waves, achieved,
                background, background * 0.25, legal, background,
                4.0 * interface_size);
          else
            std::snprintf(
                text, sizeof(text),
                "contact.interface_size_mm = %.4g mm was not delivered: after "
                "%d bisection wave(s) the element size AT the interface is "
                "%.4g mm, which is COARSER than the %.4g mm background itself "
                "— the faces carrying this interface are stretched, not merely "
                "unrefined, so no interface_size_mm is deliverable here "
                "(the request is the size field's h_min and must satisfy "
                "0 < interface_size_mm <= mesh_size_mm, so nothing above the "
                "background is legal either). Legal remedies: lower "
                "mesh_size_mm to about %.4g mm so the fill places the request "
                "on its own lattice, or re-isolate the bodies so the interface "
                "carries fewer candidate faces",
                interface_size, refined_mesh->local_refine_waves, achieved,
                background, 4.0 * interface_size);
        }
        err = text;
        // What the mesher itself hit, when it hit something nameable (a
        // bisection closure that could not conform, a wave that grew nothing):
        // the refusal is only actionable if it says so.
        if (!refined_mesh->local_refine_limit.empty())
          err += " — " + refined_mesh->local_refine_limit;
        return nullptr;
      }
      mesh = refined_mesh;
    }
  }
  return mesh;
}

// Resolve the mesh: inline points/tets if present, otherwise mesh the STEP
// file. `quality` reports the metrics of whichever mesh was resolved, so every
// study result can describe the discretization it actually solved.
bool resolve_mesh(const json &study, std::vector<double> &points,
                  std::vector<int> &tets, int &nodes_per_elem,
                  std::string &mesh_type_used, std::string &note,
                  std::optional<MeshAdvisor> &advisor,
                  detail::MeshQualityFacts &quality, std::string &err,
                  bool iterative_solver = false, const MeshLocalRefine *finer = nullptr) {
  nodes_per_elem = 4;
  mesh_type_used.clear();
  note.clear();
  advisor.reset();
  quality = detail::MeshQualityFacts{};
  const bool has_step = study.contains("step_path") &&
                        study["step_path"].is_string() &&
                        !study["step_path"].get<std::string>().empty();
  if (has_step) {
    static constexpr const char *kRemovedMeshOptions[] = {
        "density",         "curvature",        "curv_elems_per_circle",
        "optimize",        "mesher_backend",   "structured",
        "mesh_type",       "auto_type",        "quad_surface",
        "fallback_to_tet", "thin_wall_layers", "algorithm3d"};
    for (const char *key : kRemovedMeshOptions) {
      if (study.contains(key)) {
        err = std::string("mesh option '") + key +
              "' was removed with the Polyhedral-FEA cutover";
        return false;
      }
    }
  }
  if (!has_step && study.contains("points") && study["points"].is_array() &&
      study.contains("tets") && study["tets"].is_array()) {
    points = json_doubles(study["points"]);
    tets = json_ints(study["tets"]);
    if (points.empty() || tets.empty()) {
      err = "inline mesh has empty points/tets";
      return false;
    }
    nodes_per_elem = study.value("nodes_per_elem", 4);
    if (study.contains("inner_edges")) study["inner_edges"].get_to(quality.inner_edges);
    if (study.value("learned_advisor", false)) {
      MeshAdvisor unavailable;
      unavailable.order = nodes_per_elem == 10 ? 2 : 1;
      unavailable.mesher = "inline";
      unavailable.model_revision = "not-loaded";
      unavailable.note =
          "advisor unavailable: learned advising requires STEP geometry; "
          "configured inline mesh retained";
      advisor = std::move(unavailable);
    }
    // Inline meshes report the SAME metrics a meshed study does: fill_quality only
    // reads points/tets/nodes_per_elem, so the arrays are moved into a probe and
    // straight back out rather than copied.
    if (nodes_per_elem == 4 || nodes_per_elem == 10) {
      MeshOut probe;
      probe.points = std::move(points);
      probe.tets = std::move(tets);
      probe.nodes_per_elem = nodes_per_elem;
      if (detail::fill_quality(probe)) {
        detail::measure_edges(probe);
        quality.edge_min_mm = probe.edge_min_mm;
        quality.edge_median_mm = probe.edge_median_mm;
        quality.edge_typical_mm = probe.edge_typical_mm;
        quality.edge_max_mm = probe.edge_max_mm;
        quality.valid = true;
        quality.aspect_min = probe.aspect_min;
        quality.aspect_avg = probe.aspect_avg;
        quality.aspect_max = probe.aspect_max;
        quality.jacobian_min = probe.jacobian_min;
        quality.pct_poor = probe.pct_poor;
        quality.min_tet_volume_mm3 = probe.min_tet_volume_mm3;
        quality.max_tet_edge_ratio = probe.max_tet_edge_ratio;
        quality.connected_components = probe.connected_components;
        // An inline mesh is the caller's own array; it is COUNTED, never silently
        // repaired, so a hanging fragment becomes a refusal naming it rather than
        // an edit to a mesh someone else owns.
        quality.lonely_nodes_remaining = detail::count_lonely_nodes(probe);
        quality.loose_tets = std::move(probe.loose_tets);
        if (quality.lonely_nodes_remaining < 0) {
          err = probe.error;
          return false;
        }
      } else {
        quality.note = probe.error;
      }
      points = std::move(probe.points);
      tets = std::move(probe.tets);
    } else {
      quality.note = "tetrahedral quality metrics do not apply to a " +
                     std::to_string(nodes_per_elem) + "-node element mesh";
    }
    return true;
  }
  if (has_step) {
    MeshOptions options = mesh_options_from_study(study);
    options.iterative_solver = iterative_solver;
    const auto mesh = mesh_step_part(study, options, finer, quality.governor, err);
    if (!mesh) return false;
    points = mesh->points;
    tets = mesh->tets;
    nodes_per_elem = mesh->nodes_per_elem;
    mesh_type_used = mesh->mesh_type_used;
    note = mesh->note;
    advisor = mesh->advisor;
    quality.valid = true;
    quality.aspect_min = mesh->aspect_min;
    quality.aspect_avg = mesh->aspect_avg;
    quality.aspect_max = mesh->aspect_max;
    quality.jacobian_min = mesh->jacobian_min;
    quality.pct_poor = mesh->pct_poor;
    quality.quadratic_fallback_elems = mesh->quadratic_fallback_elems;
    quality.reoriented_elems = mesh->reoriented_elems;
    quality.degenerate_elems_inflated = mesh->degenerate_elems_repaired;
    quality.min_tet_volume_mm3 = mesh->min_tet_volume_mm3;
    quality.max_tet_edge_ratio = mesh->max_tet_edge_ratio;
    quality.connected_components = mesh->connected_components;
    quality.thin_wall_ratio = mesh->thin_wall_ratio;
    quality.min_wall_mm = mesh->min_wall_mm;
    quality.buried_cad_area_mm2 = mesh->buried_cad_area_mm2;
    quality.buried_cad_point = mesh->buried_cad_point;
    quality.departure = mesh->departure;
    quality.inner_edges = mesh->inner_edges;
    // The size the mesher DELIVERED (after its own governor), which for a
    // contact study is the refined mesh's — `mesh` is reseated above.
    quality.char_len_mm = mesh->char_len_mm;
    quality.size_band_applied_floor_mm = mesh->size_band_applied_floor_mm;
    quality.size_band_reason = mesh->size_band_reason;
    quality.edge_min_mm = mesh->edge_min_mm;
    quality.edge_median_mm = mesh->edge_median_mm;
    quality.edge_typical_mm = mesh->edge_typical_mm;
    quality.edge_max_mm = mesh->edge_max_mm;
    quality.governor = mesh_governor_json(*mesh);
    quality.lonely_nodes_repaired = mesh->lonely_nodes_repaired;
    quality.lonely_nodes_remaining = mesh->lonely_nodes_remaining;
    quality.loose_tets = mesh->loose_tets;
    quality.hanging_elems_dropped = mesh->hanging_elems_dropped;
    quality.bodies = mesh->bodies;
    quality.fused_groups = mesh->fused_groups;
    quality.fused_solids = mesh->fused_solids;
    quality.fused_overlap_mm3 = mesh->fused_overlap_mm3;
    quality.debris_components_dissolved = mesh->debris_components_dissolved;
    quality.debris_elems_dropped = mesh->debris_elems_dropped;
    quality.debris_volume_mm3 = mesh->debris_volume_mm3;
    // Only a study that actually asked for a local size carries the region
    // report; `local_refine_size_mm` is the request, and it is zero otherwise.
    if (mesh->local_refine_size_mm > 0.0) {
      quality.local_refine_active = true;
      quality.local_refine_waves = mesh->local_refine_waves;
      quality.local_refine_transition_depth_mm = mesh->local_refine_transition_depth_mm;
      quality.local_refine_transition_marks = mesh->local_refine_transition_marks;
      quality.local_refine_outside_transition_marks = mesh->local_refine_outside_transition_marks;
      quality.local_refine_outside_transition_checks = mesh->local_refine_outside_transition_checks;
      quality.local_refine_smoothing_passes = mesh->local_refine_smoothing_passes;
      quality.local_refine_jacobian_min_before =
          mesh->local_refine_jacobian_min_before;
      quality.local_refine_jacobian_min_after =
          mesh->local_refine_jacobian_min_after;
      quality.local_refine_aspect_max_before = mesh->local_refine_aspect_max_before;
      quality.local_refine_aspect_max_after = mesh->local_refine_aspect_max_after;
      quality.local_refine_cells_below_floor_before =
          mesh->local_refine_cells_below_floor_before;
      quality.local_refine_cells_below_floor_after =
          mesh->local_refine_cells_below_floor_after;
      quality.local_refine_resplit = mesh->local_refine_resplit;
    }
    return true;
  }
  err = "study must have inline points/tets or a step_path";
  return false;
}

// ── Work-equivalent (consistent) surface-load distribution ───────────────────────
// A uniform surface traction does NOT split equally across the nodes of a quadratic
// (tet10) face. On a flat tri6, the work-equivalent rule is corner=0 and each midside=1/3
// of the total; mapped quadrature generalizes those weights to curved quadratic faces. The prior
// code lumped the whole face onto the 3 CORNER nodes (and never touched the mid-side
// nodes that actually carry the quadratic load), which is why an axial FORCE produced a
// large corner stress spike and a PRESSURE on a tet10 bar read δ/σ several-fold high.
//
// We accumulate, per loaded boundary face, the consistent nodal weights w_i = ∫ N_i dA
// and the area-weighted outward normal, then:
//   • force  load: distribute the TOTAL force F by w_i / Σw (the resultant stays exactly
//                  F, but the spatial distribution is correct so no spurious corner spike).
//   • pressure load: add −p · (∫ N_i n̂ dA) per node (the textbook consistent pressure
//                    load), the area-weighted form of the same weights. The MINUS is the
//                    convention: n̂ is the OUTWARD normal and a positive pressure PUSHES
//                    INTO the surface, so +p on a bore is internal pressurisation
//                    (documented as "MPa, inward" by run_fea_static / the resultant the
//                    render annotation quotes).
// A linear element face contributes A/n to each corner. A shared node collects
// contributions from every incident loaded face, so its total can be much larger.
struct FaceTab {
    int corner[4];  // corner local node indices (3 used for tets, 4 for hex)
    int mid[3];     // tet10 mid-edge local node indices (unused for tet4/hex8)
};
// tet faces with the matching tet10 mid-edge local node per edge of the face (mesher edge
// order {0,1}=4 {1,2}=5 {2,0}=6 {3,0}=7 {3,2}=8 {3,1}=9).
static const FaceTab kTetFaces[4] = {
    {{0, 1, 2, -1}, {4, 5, 6}},  // edges (0,1)=4 (1,2)=5 (2,0)=6
    {{0, 1, 3, -1}, {4, 9, 7}},  // edges (0,1)=4 (1,3)=9 (3,0)=7
    {{0, 2, 3, -1}, {6, 8, 7}},  // edges (0,2)=6 (2,3)=8 (3,0)=7
    {{1, 2, 3, -1}, {5, 8, 9}},  // edges (1,2)=5 (2,3)=8 (3,1)=9
};
static const int kHexFaces[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4},
                                    {2, 3, 7, 6}, {0, 3, 7, 4}, {1, 2, 6, 5}};

bool tri6_face_weights(const std::vector<double>& points, const int* el,
                       const FaceTab& ft, double weights[6],
                       double normal_weights[6][3], double& area) {
    int fn[6] = {el[ft.corner[0]], el[ft.corner[1]], el[ft.corner[2]],
                 el[ft.mid[0]], el[ft.mid[1]], el[ft.mid[2]]};
    auto coord = [&](int local, int component) {
        return points[static_cast<size_t>(fn[local]) * 3 + component];
    };
    auto eval = [&](double r, double s, double N[6], double dNr[6],
                    double dNs[6], double p[3], double xr[3], double xs[3]) {
        const double L0 = 1.0 - r - s;
        const double Nv[6] = {
            L0 * (2.0 * L0 - 1.0), r * (2.0 * r - 1.0),
            s * (2.0 * s - 1.0), 4.0 * L0 * r, 4.0 * r * s,
            4.0 * s * L0};
        const double drv[6] = {
            1.0 - 4.0 * L0, 4.0 * r - 1.0, 0.0,
            4.0 * (L0 - r), 4.0 * s, -4.0 * s};
        const double dsv[6] = {
            1.0 - 4.0 * L0, 0.0, 4.0 * s - 1.0,
            -4.0 * r, 4.0 * r, 4.0 * (L0 - s)};
        for (int c = 0; c < 3; ++c) p[c] = xr[c] = xs[c] = 0.0;
        for (int i = 0; i < 6; ++i) {
            N[i] = Nv[i];
            dNr[i] = drv[i];
            dNs[i] = dsv[i];
            for (int c = 0; c < 3; ++c) {
                p[c] += N[i] * coord(i, c);
                xr[c] += dNr[i] * coord(i, c);
                xs[c] += dNs[i] * coord(i, c);
            }
        }
    };
    double N0[6], dr0[6], ds0[6], face_center[3], xr0[3], xs0[3];
    eval(1.0 / 3.0, 1.0 / 3.0, N0, dr0, ds0, face_center, xr0, xs0);
    const double reference_normal[3] = {
        xr0[1] * xs0[2] - xr0[2] * xs0[1],
        xr0[2] * xs0[0] - xr0[0] * xs0[2],
        xr0[0] * xs0[1] - xr0[1] * xs0[0]};
    const double reference_norm2 =
        reference_normal[0] * reference_normal[0] +
        reference_normal[1] * reference_normal[1] +
        reference_normal[2] * reference_normal[2];
    if (!(reference_norm2 > 0.0) || !std::isfinite(reference_norm2))
        return false;
    // The four-corner centroid can lie outside a curved tet. Orient the
    // normal against the local inward tangent of the quadratic volume map.
    // For barycentrics ((1-t)/3, (1-t)/3, (1-t)/3, t) in face-first order,
    // X'(0) = X_face - X_opposite + 4/3 (sum of spoke mids - sum of face mids).
    const int opposite = 6 - ft.corner[0] - ft.corner[1] - ft.corner[2];
    double outward_dot = 0.0;
    for (int c = 0; c < 3; ++c) {
        double mid_delta = 0.0;
        for (int i = 4; i < 10; ++i) {
            const bool on_face = i == ft.mid[0] || i == ft.mid[1] || i == ft.mid[2];
            const double offset =
                points[static_cast<size_t>(el[i]) * 3 + c] - face_center[c];
            mid_delta += on_face ? -offset : offset;
        }
        const double inward = face_center[c] -
            points[static_cast<size_t>(el[opposite]) * 3 + c] + (4.0 / 3.0) * mid_delta;
        outward_dot -= reference_normal[c] * inward;
    }
    if (outward_dot == 0.0 || !std::isfinite(outward_dot)) return false;
    const double orientation = outward_dot > 0.0 ? 1.0 : -1.0;
    static constexpr double gx[5] = {
        0.0469100770306680, 0.2307653449471585, 0.5,
        0.7692346550528415, 0.9530899229693320};
    static constexpr double gw[5] = {
        0.1184634425280945, 0.2393143352496832, 0.2844444444444444,
        0.2393143352496832, 0.1184634425280945};
    area = 0.0;
    for (int i = 0; i < 6; ++i) {
        weights[i] = 0.0;
        for (int c = 0; c < 3; ++c) normal_weights[i][c] = 0.0;
    }
    for (int iu = 0; iu < 5; ++iu)
        for (int iv = 0; iv < 5; ++iv) {
            const double r = gx[iu], s = (1.0 - r) * gx[iv];
            double N[6], dNr[6], dNs[6], p[3], xr[3], xs[3];
            eval(r, s, N, dNr, dNs, p, xr, xs);
            const double cross[3] = {
                xr[1] * xs[2] - xr[2] * xs[1],
                xr[2] * xs[0] - xr[0] * xs[2],
                xr[0] * xs[1] - xr[1] * xs[0]};
            const double jac =
                std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] +
                          cross[2] * cross[2]);
            const double alignment =
                cross[0] * reference_normal[0] +
                cross[1] * reference_normal[1] +
                cross[2] * reference_normal[2];
            if (!(jac > 0.0) || !(alignment > 0.0) ||
                !std::isfinite(jac) || !std::isfinite(alignment))
                return false;
            const double duffy_weight =
                (1.0 - r) * gw[iu] * gw[iv];
            area += jac * duffy_weight;
            for (int i = 0; i < 6; ++i) {
                weights[i] += N[i] * jac * duffy_weight;
                for (int c = 0; c < 3; ++c)
                    normal_weights[i][c] +=
                        orientation * N[i] * cross[c] * duffy_weight;
            }
        }
    return std::isfinite(area) && area > 0.0;
}

// A compound keeps one oracle per CAD face. Facets must pass ONE complete
// child's oracle, never a mixture of corners selected by different children.
struct FacesetPlane {
    bool valid = false;
    std::array<double, 3> normal{};
    double offset = 0.0;
};
struct FaceTrim {
    struct Segment { double x, y, y2, dx, dy, length2, eps; };
    int u = 0, v = 1;
    std::vector<Segment> segments;
    // A curved face, unrolled: across its axis (x) and round it (y), both in mm.
    FacesetSurface surface;
    double first[3] = {}, second[3] = {}, axis[3] = {};  // where the angle is 0, 90 degrees, and the axis
    double from = 0.0, middle = 0.0, tube_from = 0.0;    // least angle and its middle; round the tube of a torus
    double around = 1.0, across = 1.0;                   // mm per unit of each
    void add(double x, double y, double x2, double y2, double eps);
    bool contains(const double* point, double reach = 0.0) const;
    bool holds(double x, double y, double reach) const;
};
struct FacesetFacetGroup {
    std::vector<int> nodes;
    FacesetSurface surface;
    FacesetPlane plane;  // flat faces that carry their normal
    FaceTrim trim;
    double outward = 0.0;  // 1 where the part's outside lies along the normal, -1 against it, 0 unknown
};
using FacesetFacetGroups = std::vector<FacesetFacetGroup>;
FacesetFacetGroups compound_faceset_groups(const json& fs,
                                          const std::vector<double>& points);
bool faceset_facet_matches(const FacesetFacetGroups& groups,
                           const std::vector<double>& points,
                           const int* element, const int* face, int corners);

// Face ownership depends only on corner IDs. Filter by the selected IDs
// before counting, so a small pick does not build a tree for the whole mesh.
// Matching owners see the same filter even when their corner order differs.
// A byte per element retains the original integration and diagnostic order.
template <bool WholeFace, class Nodes>
std::vector<uint8_t> selected_exterior_faces(size_t node_count, const std::vector<int>& elements,
                                            int stride, const Nodes& selected) {
    const bool hex = stride == 8;
    const int corners = hex ? 8 : 4, per_face = hex ? 4 : 3, faces = hex ? 6 : 4;
    const size_t count = elements.size() / stride;
    std::vector<uint8_t> active(node_count, 0);
    for (int node : selected)
        if ((size_t)node < node_count) active[node] = 1;
    if (!WholeFace && stride == 10) {
        // A midside-only pick is valid. Mark its element's corners as
        // candidates even if another owner has different midside IDs.
        // Bit 1 is separate so that these marks do not propagate.
        for (size_t e = 0; e < count; ++e) {
            const int* el = &elements[e * stride];
            for (int j = 4; j < 10; ++j) {
                if ((size_t)el[j] >= node_count || !(active[el[j]] & 1)) continue;
                for (int i = 0; i < 4; ++i)
                    if ((size_t)el[i] < node_count) active[el[i]] |= 2;
                break;
            }
        }
    }
    unsigned required[6] = {};
    for (int f = 0; f < faces; ++f) {
        const int* tab = hex ? kHexFaces[f] : kTetFaces[f].corner;
        for (int j = 0; j < per_face; ++j) required[f] |= 1u << tab[j];
    }
    size_t candidates = 0;
    std::vector<uint8_t> mask(count, 0);
    for (size_t e = 0; e < count; ++e) {
        const int* el = &elements[e * stride];
        unsigned hits = 0;
        for (int j = 0; j < corners; ++j) {
            if ((size_t)el[j] >= node_count)
                throw std::out_of_range("boundary element corner outside the mesh");
            if (active[el[j]]) hits |= 1u << j;
        }
        if (!hits) continue;
        for (int f = 0; f < faces; ++f) {
            const unsigned common = hits & required[f];
            if (WholeFace ? common == required[f] : common != 0) {
                mask[e] |= uint8_t(1u << f);
                ++candidates;
            }
        }
    }

    // The first owner's element and face identify the exact corner key. The
    // table is at most 2/3 full, even on a mesh of completely separate cells.
    // Retain the first owner of shared faces so all later owners also cancel.
    if (!candidates) return mask;
    const auto key_at = [&](size_t e, int f) {
        const int* el = &elements[e * stride];
        const int* tab = hex ? kHexFaces[f] : kTetFaces[f].corner;
        std::array<int, 4> key{el[tab[0]], el[tab[1]], el[tab[2]], hex ? el[tab[3]] : -1};
        std::sort(key.begin(), key.end());
        return key;
    };
    const auto count_owners = [&](auto empty) {
        using Slot = decltype(empty);
        std::vector<Slot> owner(candidates + candidates / 2 + 1, empty);
        for (size_t e = 0; e < count; ++e) {
            if (!mask[e]) continue;
            for (int f = 0; f < faces; ++f) {
                if (!(mask[e] & (1u << f))) continue;
                const auto key = key_at(e, f);
                size_t h = 0;
                for (int id : key) h = (h ^ uint32_t(id)) * 0x9e3779b1u;
                size_t bucket = h % owner.size();
                while (owner[bucket] != empty) {
                    const size_t slot = owner[bucket];
                    if (key_at(slot / 8, int(slot % 8)) == key) {
                        mask[slot / 8] &= uint8_t(~(1u << (slot % 8)));
                        mask[e] &= uint8_t(~(1u << f));
                        break;
                    }
                    if (++bucket == owner.size()) bucket = 0;
                }
                if (owner[bucket] == empty) owner[bucket] = static_cast<Slot>(8 * e + f);
            }
        }
    };
    // Three low bits encode the local face. Use wider slots only when needed.
    if (count <= std::numeric_limits<uint32_t>::max() / 8)
        count_owners(std::numeric_limits<uint32_t>::max());
    else
        count_owners(std::numeric_limits<size_t>::max());
    return mask;
}

// Visit every exterior element face whose CORNER nodes are ALL in `node_set`, in
// element/face order, as one BoundaryFacet (fea_prepare.h) carrying the consistent
// boundary integrals of that face:
//   • weights[i]           = ∫ N_i dA
//   • normal_weights[i][c] = ∫ N_i n̂_c dA   (outward)
// Tet10 uses mapped tri6 quadrature so curved midside geometry contributes the correct
// scalar and vector surface Jacobians; tet4/hex8 use the linear equal-per-corner rule
// (A/n per corner, flat fan normal). Returns the visited boundary area. Handles
// tet4/tet10/hex8.
//
// kFull=false fills only what accumulate_face_weights consumes (tet10: nodes, weights,
// normal_weights; linear: nodes, weights, unit normal); kFull=true also completes the
// linear normal_weights and the tet10 unit normal for prepared boundary selections.
//
// A tet10 face whose projected mid nodes still fold it after the mesher's element-local
// straight-edge fallback (detail::repair_folded_quadratic) is unusable: the surface
// Jacobian reverses inside the face, so the integral is meaningless. That returns NaN and
// fills `fold_detail` with the offending element index and its location, because "somewhere
// in your mesh a face is folded" is not an actionable diagnostic on a 200k-element frame.
template <bool kFull, class Visit>
double visit_selected_boundary_faces(const std::vector<double>& points,
                                     const std::vector<int>& tets, int nodes_per_elem,
                                     const std::unordered_set<int>& node_set,
                                     std::string& fold_detail, Visit&& visit,
                                     const FacesetFacetGroups& groups = {}) {
    // P5: a boundary face needs ALL 3 (tet) / 4 (hex) corners in the set — under 3 nodes
    // no face can qualify, so the loaded area is exactly 0 and the whole element sweep is
    // a no-op. Exact short-circuit (the caller's w_sum fallback branch fires, as before);
    // saves O(n_loads * n_elems) on oracle-style many-single-node-load studies.
    if (node_set.size() < 3) return 0.0;
    const bool hexEl = (nodes_per_elem == 8);
    const bool tet10 = (nodes_per_elem == 10);
    const int n_faces = hexEl ? 6 : 4;
    const int fk = hexEl ? 4 : 3;  // corners per face
    const size_t stride = static_cast<size_t>(nodes_per_elem);
    const size_t m = tets.size() / stride;
    const auto exterior =
        selected_exterior_faces<true>(points.size() / 3, tets, nodes_per_elem, node_set);
    double total_area = 0.0;
    BoundaryFacet facet;
    for (size_t e = 0; e < m; ++e) {
        if (!exterior[e]) continue;
        const int* el = &tets[e * stride];
        for (int f = 0; f < n_faces; ++f) {
            if (!(exterior[e] & (1u << f))) continue;
            const int* fc = hexEl ? kHexFaces[f] : kTetFaces[f].corner;
            int cn[4];
            for (int i = 0; i < fk; ++i) cn[i] = el[fc[i]];
            if (!groups.empty() &&
                !faceset_facet_matches(groups, points, el, fc, fk)) continue;
            facet.element = static_cast<int>(e);
            facet.face = f;
            if (tet10) {
                double curved_area = 0.0;
                const FaceTab& ft = kTetFaces[f];
                for (int mid : ft.mid)
                    if ((size_t)el[mid] >= points.size() / 3)
                        throw std::out_of_range("boundary element midpoint outside the mesh");
                if (!tri6_face_weights(points, el, ft, facet.weights, facet.normal_weights,
                                       curved_area)) {
                    double centroid[3] = {0.0, 0.0, 0.0};
                    for (int i = 0; i < 4; ++i)
                        for (int c = 0; c < 3; ++c)
                            centroid[c] +=
                                points[static_cast<size_t>(el[i]) * 3 + c] / 4.0;
                    char where[160];
                    std::snprintf(where, sizeof(where),
                                  " (element %zu, face %d, at (%.3f, %.3f, %.3f) mm)",
                                  e, f, centroid[0], centroid[1], centroid[2]);
                    fold_detail = where;
                    return std::numeric_limits<double>::quiet_NaN();
                }
                const int fn[6] = {cn[0], cn[1], cn[2], el[ft.mid[0]],
                                   el[ft.mid[1]], el[ft.mid[2]]};
                for (int i = 0; i < 6; ++i) facet.nodes[static_cast<size_t>(i)] = fn[i];
                facet.node_count = 6;
                facet.area_mm2 = curved_area;
                if constexpr (kFull) {
                    // Σ_i ∫ N_i n̂ dA = ∫ n̂ dA (partition of unity): the area-averaged
                    // outward direction of the curved face.
                    double sum[3] = {0.0, 0.0, 0.0};
                    for (int i = 0; i < 6; ++i)
                        for (int c = 0; c < 3; ++c) sum[c] += facet.normal_weights[i][c];
                    const double norm =
                        std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
                    for (int c = 0; c < 3; ++c)
                        facet.normal[static_cast<size_t>(c)] = norm > 0.0 ? sum[c] / norm : 0.0;
                }
                visit(static_cast<const BoundaryFacet&>(facet));
                total_area += curved_area;
                continue;
            }
            // Area-weighted normal via fan triangulation from the first corner.
            const double* p0 = &points[static_cast<size_t>(cn[0]) * 3];
            double nvx = 0.0, nvy = 0.0, nvz = 0.0;
            for (int i = 1; i < fk - 1; ++i) {
                const double* pa = &points[static_cast<size_t>(cn[i]) * 3];
                const double* pb = &points[static_cast<size_t>(cn[i + 1]) * 3];
                const double ax = pa[0] - p0[0], ay = pa[1] - p0[1], az = pa[2] - p0[2];
                const double bx = pb[0] - p0[0], by = pb[1] - p0[1], bz = pb[2] - p0[2];
                nvx += 0.5 * (ay * bz - az * by);
                nvy += 0.5 * (az * bx - ax * bz);
                nvz += 0.5 * (ax * by - ay * bx);
            }
            const double area = std::sqrt(nvx * nvx + nvy * nvy + nvz * nvz);
            if (area < 1e-12) continue;
            double nx = nvx / area, ny = nvy / area, nz = nvz / area;
            // Orient the fan normal OUTWARD. The face-table windings (kTetFaces/kHexFaces)
            // are not consistently CCW-from-outside, so the raw fan normal can point into
            // the element for some faces — mixed signs across a loaded surface corrupt the
            // pressure resultant (measured 585% error on a plain bar). A boundary face's
            // outward normal always points AWAY from its own element's centroid, so flip
            // when it doesn't. Corner-node centroid is enough — exact for straight-edged
            // faces and never near-tangent for any non-degenerate element.
            {
                const int nc = hexEl ? 8 : 4;  // corner nodes of the element
                double cx = 0.0, cy = 0.0, cz = 0.0;
                for (int i = 0; i < nc; ++i) {
                    const double* p = &points[static_cast<size_t>(el[i]) * 3];
                    cx += p[0]; cy += p[1]; cz += p[2];
                }
                cx /= nc; cy /= nc; cz /= nc;
                double fx = 0.0, fy = 0.0, fz = 0.0;
                for (int i = 0; i < fk; ++i) {
                    const double* p = &points[static_cast<size_t>(cn[i]) * 3];
                    fx += p[0]; fy += p[1]; fz += p[2];
                }
                fx /= fk; fy /= fk; fz /= fk;
                if (nx * (fx - cx) + ny * (fy - cy) + nz * (fz - cz) < 0.0) {
                    nx = -nx; ny = -ny; nz = -nz;
                }
            }
            facet.normal = {nx, ny, nz};
            facet.node_count = fk;
            facet.area_mm2 = area;
            // tri3 (tet4) / quad (hex8): equal A/fk per corner.
            for (int i = 0; i < fk; ++i) {
                const double w = area / static_cast<double>(fk);
                facet.nodes[static_cast<size_t>(i)] = cn[i];
                facet.weights[i] = w;
                if constexpr (kFull) {
                    facet.normal_weights[i][0] = w * nx;
                    facet.normal_weights[i][1] = w * ny;
                    facet.normal_weights[i][2] = w * nz;
                }
            }
            visit(static_cast<const BoundaryFacet&>(facet));
            total_area += area;
        }
    }
    return total_area;
}

// Adds to each node of a flat face the integral of its shape function over the part of the face
// that a bolt seat covers.
void add_covered_area(const std::vector<double>& points, const BoundaryFacet& face, const BoltSeat& seat,
                      std::vector<double>& w) {
    const auto at = [&](int i) {
        const double* p = &points[static_cast<size_t>(face.nodes[static_cast<size_t>(i)]) * 3];
        const Eigen::Vector3d r = Eigen::Vector3d(p[0], p[1], p[2]) - seat.centre;
        return Eigen::Vector3d(r - r.dot(seat.axis) * seat.axis);
    };
    const bool quadratic = face.node_count == 6;
    for (int half = 0; half < (face.node_count == 4 ? 2 : 1); ++half) {
        const int corner[3] = {0, 1 + half, 2 + half};
        const Eigen::Vector3d a = at(corner[0]), b = at(corner[1]), c = at(corner[2]);
        const double longest = std::max({(b - a).norm(), (c - b).norm(), (a - c).norm()});
        if ((a + b + c).norm() / 3.0 - longest > seat.radius) continue;
        const int cuts = std::clamp(static_cast<int>(std::ceil(longest / (0.05 * seat.radius))), 4, 400);
        const double piece = 0.5 * (b - a).cross(c - a).norm() / (cuts * cuts);
        for (int i = 0; i < cuts; ++i) {
            for (int j = 0; j < 2 * (cuts - i) - 1; ++j) {  // upright and upside-down pieces in turn
                const double third = (j % 2 ? 2.0 : 1.0) / 3.0;
                const double r = (i + third) / cuts, s = (j / 2 + third) / cuts;
                const double at_corner[3] = {1.0 - r - s, r, s};
                if ((at_corner[0] * a + r * b + s * c).norm() > seat.radius) continue;
                for (int k = 0; k < 3; ++k) {
                    const double l = at_corner[k];
                    w[static_cast<size_t>(face.nodes[static_cast<size_t>(corner[k])])] += piece * (quadratic ? l * (2.0 * l - 1.0) : l);
                    if (quadratic) w[static_cast<size_t>(face.nodes[static_cast<size_t>(3 + k)])] += piece * 4.0 * l * at_corner[(k + 1) % 3];
                }
            }
        }
    }
}

// Accumulate the consistent boundary integral over every element face whose CORNER nodes
// are ALL in `node_set`. For each loaded face it adds, per node:
//   • node_w[i]   += ∫ N_i dA                  (scalar tributary, for the force split)
//   • node_nw[3i] += (∫ N_i dA) · n̂_face       (vector pressure weight ∫ N_i n̂ dA — the
//                                               per-face outward normal so a CURVED loaded
//                                               surface gets the right directional load).
// Returns the loaded boundary area, or NaN with `fold_detail` on a folded tet10 face
// (visit_selected_boundary_faces above owns the face rules).
double accumulate_face_weights(const std::vector<double>& points, const std::vector<int>& tets,
                               int nodes_per_elem, const std::unordered_set<int>& node_set,
                               std::vector<double>& node_w, std::vector<double>& node_nw,
                               std::string& fold_detail,
                               const FacesetFacetGroups& groups = {},
                               std::vector<FeaPressureFacet>* facets = nullptr) {
    const bool tet10 = (nodes_per_elem == 10);
    return visit_selected_boundary_faces<false>(
        points, tets, nodes_per_elem, node_set, fold_detail,
        [&](const BoundaryFacet& facet) {
            if (tet10) {
                if (facets) {
                    FeaPressureFacet face;
                    std::copy_n(facet.nodes.begin(), 6, face.nodes.begin());
                    Eigen::Vector3d x[3], out = Eigen::Vector3d::Zero();
                    for (int i = 0; i < 3; ++i)
                        x[i] = Eigen::Map<const Eigen::Vector3d>(
                            &points[static_cast<size_t>(facet.nodes[static_cast<size_t>(i)]) * 3]);
                    for (const auto& normal : facet.normal_weights)
                        out += Eigen::Map<const Eigen::Vector3d>(normal);
                    if ((x[1] - x[0]).cross(x[2] - x[0]).dot(out) < 0.0) {
                        std::swap(face.nodes[1], face.nodes[2]);
                        std::swap(face.nodes[3], face.nodes[5]);
                    }
                    facets->push_back(face);
                }
                for (int i = 0; i < 6; ++i) {
                    const size_t node = static_cast<size_t>(facet.nodes[static_cast<size_t>(i)]);
                    node_w[node] += facet.weights[i];
                    for (int c = 0; c < 3; ++c)
                        node_nw[node * 3 + c] += facet.normal_weights[i][c];
                }
                return;
            }
            for (int i = 0; i < facet.node_count; ++i) {
                const size_t node = static_cast<size_t>(facet.nodes[static_cast<size_t>(i)]);
                const double w = facet.weights[i];
                node_w[node] += w;
                node_nw[node * 3 + 0] += w * facet.normal[0];
                node_nw[node * 3 + 1] += w * facet.normal[1];
                node_nw[node * 3 + 2] += w * facet.normal[2];
            }
        }, groups);
}

// Complete a tet10 loaded-face node set with its MID-SIDE (mid-edge) nodes.
//
// WHY: nodes_in_faceset() resolves the load faceset GEOMETRICALLY — a node is kept iff it
// lies within tol of one of the CAD face's triangulation sample points. For a flat end
// face the CAD triangulation is just the 4 face corners, so on a real tet10 mesh only
// the FEA corner nodes (and the handful of mid-side nodes that happen to fall within tol of
// a corner sample) get picked; the mid-side nodes sitting in the face INTERIOR are dropped.
// On a flat tri6 face, the work-equivalent rule puts ALL the consistent load on the
// mid-side nodes (corner weight = 0, each mid-side = A/3). So `w_sum`, summed over
// the corner-dominated geometric set, collapses toward 0 → the work-consistent branch is
// skipped / divides by ~0 and the force falls back to an equal per-corner split, which is
// both wrong (puts load where the consistent rule says 0) AND non-convergent (a uniform
// axial traction read ~21× / 2.1× high, mesh-fineness dependent). See Bug Z1.
//
// FIX: a mid-edge node belongs to the loaded face exactly when BOTH of its endpoint corner
// nodes are already in the set. We walk the tet10 connectivity and add every such mid-edge
// node. Topologically exact, mesh-independent, and adds nothing for tet4/hex8 (no mid
// nodes). After this, every midside node needed by either flat or curved tri6 quadrature is
// in node_ids and the consistent resultant is preserved.
void add_midside_face_nodes(const std::vector<int>& tets, int nodes_per_elem,
                            std::unordered_set<int>& node_set,
                            const FacesetFacetGroups& groups = {}) {
    if (nodes_per_elem != 10) return;  // tet4 / hex8 have no mid-side nodes — unchanged.
    // P5: an edge completes only when BOTH endpoint corners are in the set — with fewer
    // than 2 nodes nothing can ever be added, so skip the full element sweep. Exact
    // short-circuit; matters because oracle-style consistent-load studies carry hundreds
    // of single-node loads, each of which used to pay this whole-mesh scan.
    if (node_set.size() < 2) return;
    const size_t stride = 10;
    const size_t m = tets.size() / stride;
    // Mesher edge order: local 4={0,1} 5={1,2} 6={2,0} 7={3,0} 8={3,2} 9={3,1}.
    static const int kEdgeEnds[6][3] = {{4, 0, 1}, {5, 1, 2}, {6, 2, 0},
                                        {7, 3, 0}, {8, 3, 2}, {9, 3, 1}};
    for (size_t e = 0; e < m; ++e) {
        const int* el = &tets[e * stride];
        for (const auto& ee : kEdgeEnds) {
            const int a = el[ee[1]], b = el[ee[2]];
            if (!node_set.count(a) || !node_set.count(b)) continue;
            if (!groups.empty() &&
                std::none_of(groups.begin(), groups.end(), [&](const auto& group) {
                    // A trimmed plane already supplied its whole exterior facets.
                    // Endpoints alone could bridge a hole or a reentrant corner.
                    return group.trim.segments.empty() &&
                           std::binary_search(group.nodes.begin(), group.nodes.end(), a) &&
                           std::binary_search(group.nodes.begin(), group.nodes.end(), b);
                })) continue;
            node_set.insert(el[ee[0]]);
        }
    }
}

}  // namespace

int mesh_order_of(const json& study) {
    return study.value("mesh_order", study.value("order", 2));
}

void allow_more_seat_nodes(json& study) {
    if (!study.is_object() || !study.contains("bolts") || study.contains("bolt_seat_nodes") || mesh_order_of(study) != 2) return;
    const json none = json::object();
    const auto part = [&](const char* key) -> const json& { return study.contains(key) && study[key].is_object() ? study[key] : none; };
    if ((study.contains("plasticity") && !study["plasticity"].is_null() && study["plasticity"] != false) || part("contact").contains("friction") ||
        part("contact").contains("friction_pairs"))
        return;
    study["bolt_seat_nodes"] = kSeatNodesMost;
}

json solve_with_seats_that_fit(json& study, const std::function<json(const json&)>& solve) {
    json out = solve(study);
    if (!study.is_object() || !study.contains("bolts") || study.contains("bolt_seat_elements") || contact_interface_size_mm(study) > 0.0)
        return out;
    const auto short_of_memory = [&] { return !out.value("ok", false) && chudware::governor::is_refusal(out.value("error", std::string())); };
    if (short_of_memory() && study.value("bolt_seat_nodes", 0.0) > kSeatNodesStatic) {  // many bolts: none around the holes
        study["bolt_seat_nodes"] = kSeatNodesStatic;
        out = solve(study);
    }
    for (const double elements : {4.0, 0.0}) {
        if (!short_of_memory()) return out;
        study["bolt_seat_elements"] = elements;
        study.erase("bolt_seat_nodes");
        out = solve(study);
        if (!out.value("ok", false)) continue;
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(
            std::string("bolt_seats_coarse: this computer is short of memory for the usual fine elements under the bolt heads, so they are ") +
            (elements > 0.0 ? "larger there" : "as large there as elsewhere") +
            ". The stress beside a bolt can read about 10 % low. Close other programs and solve again for the usual mesh");
    }
    return out;
}

std::shared_ptr<const MeshOut> mesh_of_study(const json& study, const MeshOptions& options, std::string& error) {
    json governor;
    return mesh_step_part(study, options, nullptr, governor, error);
}

MeshOptions mesh_options_from_study(const json& study) {
    MeshOptions options;
    options.fineness = study.value("fineness", 0.5);
    options.order = mesh_order_of(study);
    options.target_size_mm = study.value("target_size_mm", 0.0);
    options.min_size_mm = study.value("min_size_mm", 0.0);
    options.max_size_mm = study.value("max_size_mm", 0.0);
    options.learned_advisor = study.value("learned_advisor", false);
    options.advisor_max_dof = study.value("advisor_max_dof", uint32_t{0});
    options.inner_corner_ratio = options.order == 2 ? study.value("inner_corner_ratio", 0.0) : 0.0;
    options.declared_interfaces = declares_body_interfaces(study);
    {
        const bool touching = study.contains("contact") && study["contact"].is_object() && study["contact"].value("enabled", true);
        ContactCandidateOptions policy;
        std::string malformed;  // refuses the study later, not the mesh
        const bool declared = study.contains("interfaces") && !study["interfaces"].is_null();
        if (contact_interface_policy(study, touching, policy, malformed)) {
            options.glued = declared ? policy.default_interface == InterfaceKind::Bonded : !touching;
            options.glued_pairs = policy.bonded_pairs;
            options.unglued_pairs = policy.contact_pairs;
        }
    }
    if (study.contains("governor_probes")) {
      for (const auto& p : study.at("governor_probes")) {
        MeshGovernorProbe probe;
        probe.h = p.at("h").get<double>();
        probe.elems = p.at("elems").get<uint64_t>();
        if (!(std::isfinite(probe.h) && probe.h > 0.0 && probe.elems > 0))
          throw std::invalid_argument("governor probes require positive measured sizes and counts");
        probe.elapsed_s = p.value("elapsed_s", 0.0);
        probe.rss_gb = p.value("rss_gb", 0.0);
        probe.predicted_elems = p.value("predicted_elems", json()).is_number()
            ? p.at("predicted_elems").get<double>() : 0.0;
        probe.exponent = p.value("exponent", 1.0);
        const auto phase = p.value("phase", std::string("background"));
        probe.phase = phase == "combined" ? "combined" :
                      phase == "local_refine" ? "local_refine" :
                      phase == "admission_fallback" ? "admission_fallback" : "background";
        options.governor_probes.push_back(probe);
      }
    }
    return options;
}

namespace detail {

namespace {

// ── The CAD-face gap oracle (fea_run.h make_cad_gap_probe) ────────────────────
// One solid per body, each with its faces and their bounding boxes. A query is
//   1. which solid does this node belong to?  -> the one the mesh names. Where it
//      names none, the one whose boundary is nearest: a midside node on a chord can
//      be nearer to the other body than to its own when the clearance is small,
//   2. how far is the point from the face of either solid that the push goes through?
// Answers are kept, because the same point is asked about more than once.
class CadGapProbe final : public ContactGapProbe {
public:
    CadGapProbe(std::vector<TopoDS_Solid> solids, double reach_mm,
                std::function<int(int)> solid_of_node)
        : solid_of_node_(std::move(solid_of_node)), reach_(reach_mm) {
        bodies_.reserve(solids.size());
        for (TopoDS_Solid& solid : solids) {
            Body body;
            for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) {
                Facet facet;
                facet.face = TopoDS::Face(ex.Current());
                BRepBndLib::Add(facet.face, facet.box);
                facet.box.SetGap(facet.box.GetGap() + reach_);
                body.faces.push_back(std::move(facet));
            }
            if (body.faces.empty()) {
                solid_of_node_ = nullptr;  // the numbers no longer match
                continue;
            }
            // BRepClass3d_SolidClassifier is neither copyable nor movable (its
            // solid explorer's copy ctor is private), so the body owns one.
            body.classifier =
                std::make_unique<BRepClass3d_SolidClassifier>(solid);
            bodies_.push_back(std::move(body));
        }
    }

    std::size_t bodies() const { return bodies_.size(); }

    bool gap_at(int node, const double* p, int other, const double* q, const double* toward,
                double& gap_mm) const override {
        const int own = owner(node, p), across = owner(other, q);
        if (own < 0 || across < 0 || own == across) return false;
        // A point of a flat facet lies off its own round face, on a coarse mesh by several hundredths
        // of a millimetre. That is not part of the gap.
        const double gap = facing(p, across, toward).away - facing(p, own, toward).away;
        if (std::isfinite(gap)) gap_mm = gap;
        return std::isfinite(gap);
    }

    bool normal_at(int node, const double* p, int other, const double* q,
                   std::array<double, 3>& normal) const override {
        const int own = owner(node, p), across = owner(other, q);
        if (own < 0 || across < 0 || own == across) return false;
        const Measurement& found = measurement(p, across);
        if (!(found.gap > 1e-8)) return false;
        normal = found.direction;
        return true;
    }

    bool push_line(int node, const double* p, int other, const double* q, const double* toward,
                   std::array<double, 3>& direction) const override {
        const int own_p = owner(node, p), own_q = owner(other, q);
        if (own_p < 0 || own_q < 0) return false;
        int body = std::min(own_p, own_q);
        // Without a name from the mesh, both nodes can read as one body's where the gap closes.
        for (int b = 0; own_p == own_q && b < body; ++b)
            if (std::isfinite(measurement(p, b).gap) && std::isfinite(measurement(q, b).gap)) body = b;
        direction = facing(p, body, toward).normal;
        return true;
    }

private:
    struct Measurement {
        double gap = std::numeric_limits<double>::quiet_NaN();
        std::array<double, 3> direction{};
    };
    struct Facet {
        TopoDS_Face face;
        Bnd_Box box;  // grown by reach_, so a hit means "worth measuring"
    };
    struct Body {
        std::vector<Facet> faces;
        // BRepClass3d_SolidClassifier gives the SIGN without needing a surface
        // normal at the projection (which is undefined when the closest point
        // lands on a seam edge or a vertex): inside the material is negative.
        std::unique_ptr<BRepClass3d_SolidClassifier> classifier;
    };

    // Signed distance from `p` to body `b`, measured once per point and body. Not a number when
    // no face of that body lies within reach_ of the point.
    const Measurement& measurement(const double* p, int b) const {
        std::lock_guard<std::mutex> lock(mu_);
        const auto [it, fresh] = memo_.try_emplace({p[0], p[1], p[2], static_cast<double>(b)});
        if (fresh) it->second = measure(p, b);
        return it->second;
    }

    // The nearest face of body `b` that a push along `toward` goes through, more or less square to it.
    struct Facing {
        double away = std::numeric_limits<double>::quiet_NaN();  // from the point to the face, mm, signed along the push
        std::array<double, 3> normal{};  // of the face, on the side of the push; zero when there is none
    };
    const Facing& facing(const double* p, int b, const double* toward) const {
        std::lock_guard<std::mutex> lock(mu_);
        const auto [it, fresh] = facing_.try_emplace(
            {p[0], p[1], p[2], toward[0], toward[1], toward[2], static_cast<double>(b)});
        if (!fresh) return it->second;
        const gp_Pnt pnt(p[0], p[1], p[2]);
        const gp_Vec wanted(toward[0], toward[1], toward[2]);
        const TopoDS_Vertex vertex = BRepBuilderAPI_MakeVertex(pnt);
        double nearest = reach_;
        for (const Facet& facet : bodies_[static_cast<std::size_t>(b)].faces) {
            if (facet.box.IsOut(pnt)) continue;
            BRepExtrema_DistShapeShape dss(vertex, facet.face, Extrema_ExtFlag_MIN);
            if (!dss.IsDone() || dss.NbSolution() < 1 || !(dss.Value() < nearest)) continue;
            // The whole surface, not the face's edge: at a rim that is still along the radius.
            GeomAPI_ProjectPointOnSurf foot(pnt, BRep_Tool::Surface(facet.face));
            if (foot.NbPoints() < 1) continue;
            double u = 0.0, v = 0.0;
            foot.LowerDistanceParameters(u, v);
            gp_Pnt on;
            gp_Vec du, dv;
            BRep_Tool::Surface(facet.face)->D1(u, v, on, du, dv);
            gp_Vec normal = du.Crossed(dv);
            if (normal.Magnitude() < 1e-12) continue;
            normal.Normalize();
            const double square = normal.Dot(wanted) / std::max(wanted.Magnitude(), 1e-12);
            if (std::abs(square) <= 0.5) continue;
            if (square < 0.0) normal.Reverse();
            nearest = dss.Value();
            it->second = {gp_Vec(pnt, on).Dot(normal), {normal.X(), normal.Y(), normal.Z()}};
        }
        return it->second;
    }

    // Called under mu_.
    Measurement measure(const double* p, int b) const {
        const gp_Pnt pnt(p[0], p[1], p[2]);
        const Body& body = bodies_[static_cast<std::size_t>(b)];
        const TopoDS_Vertex vertex = BRepBuilderAPI_MakeVertex(pnt);
        Measurement best;
        for (const Facet& facet : body.faces) {
            if (facet.box.IsOut(pnt)) continue;
            BRepExtrema_DistShapeShape dss(vertex, facet.face, Extrema_ExtFlag_MIN);
            if (!dss.IsDone() || dss.NbSolution() < 1) continue;
            const double distance = dss.Value();
            if (!std::isfinite(distance) || distance > reach_) continue;
            if (!std::isfinite(best.gap) || distance < best.gap) {
                best.gap = distance;
                const gp_Pnt projected = dss.PointOnShape2(1);
                const double length = pnt.Distance(projected);
                if (length > 1e-8)
                    for (int axis = 0; axis < 3; ++axis)
                        best.direction[axis] = (projected.Coord(axis + 1) - p[axis]) / length;
            }
        }
        if (!std::isfinite(best.gap)) return best;
        body.classifier->Perform(pnt, Precision::Confusion());
        if (body.classifier->State() == TopAbs_IN) best.gap = -best.gap;
        return best;
    }

    int owner(int node, const double* p) const {
        const int solid = solid_of_node_ ? solid_of_node_(node) : 0;
        if (solid >= 1 && solid <= static_cast<int>(bodies_.size())) return solid - 1;
        int best = -1;
        double best_d = std::numeric_limits<double>::infinity();
        for (std::size_t b = 0; b < bodies_.size(); ++b) {
            const double d = std::abs(measurement(p, static_cast<int>(b)).gap);
            if (d < best_d) {
                best_d = d;
                best = static_cast<int>(b);
            }
        }
        return best;
    }

    std::vector<Body> bodies_;
    std::function<int(int)> solid_of_node_;  // counted from 1; 0 where the mesh does not say
    double reach_ = 0.0;
    mutable std::mutex mu_;
    mutable std::map<std::array<double, 4>, Measurement> memo_;
    mutable std::map<std::array<double, 7>, Facing> facing_;
};

}  // namespace

std::unique_ptr<ContactGapProbe> make_cad_gap_probe(const std::string& geometry_path,
                                                    double reach_mm, std::string& note,
                                                    std::function<int(int)> solid_of_node) {
    note.clear();
    if (geometry_path.empty() || !(reach_mm > 0.0)) {
        note = "no geometry file to measure contact gaps against";
        return nullptr;
    }
    const TopoDS_Shape shape = read_geometry(geometry_path);
    if (shape.IsNull()) {
        note = "contact gaps stayed on the mesh facets: the study geometry could not "
               "be re-read for an analytic measurement";
        return nullptr;
    }
    std::vector<TopoDS_Solid> solids;
    for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next())
        solids.push_back(TopoDS::Solid(ex.Current()));
    if (solids.size() < 2) {
        note = "contact gaps stayed on the mesh facets: the study geometry carries " +
               std::to_string(solids.size()) +
               " solid(s), so there is no second body's face to measure against";
        return nullptr;
    }
    auto probe = std::make_unique<CadGapProbe>(std::move(solids), reach_mm,
                                               std::move(solid_of_node));
    if (probe->bodies() < 2) {
        note = "contact gaps stayed on the mesh facets: fewer than two of the study "
               "geometry's solids carry faces";
        return nullptr;
    }
    note = "contact clearances measured on the CAD faces of " +
           std::to_string(probe->bodies()) +
           " solid(s), not on the mesh facets (a linear facet of a curved fit "
           "understates the clearance by up to the whole of it)";
    return probe;
}

}  // namespace detail

// Face sample grid. Indexing may over-select candidates. The distance check
// decides membership, and walking the mesh once gives sorted unique IDs.
namespace {
template <class Eligible, class Within>
std::vector<int> nodes_near_samples(const std::vector<double>& points,
                                    const std::vector<double>& sample, double reach,
                                    const Eligible& eligible, const Within& within) {
    const size_t n = points.size() / 3, k = sample.size() / 3;
    if (!n || !k) return {};
    // For a handful of samples a scan beats 27 hash probes per node.
    constexpr size_t kDirect = 8;
    // Multiplication by a power of two preserves cell boundaries. Rounding
    // the reciprocal of 0.1, for example, can otherwise put accepted points
    // in cells 1 and 3. Leave room for rounding in the distance test too.
    constexpr double padding = 1.0 + 8 * std::numeric_limits<double>::epsilon();
    int exponent = 0;
    const double width = std::max(reach, 1e-9) * padding;
    std::frexp(width, &exponent);
    const double scale = std::isfinite(width) ? std::ldexp(1.0, -exponent) : 0.0;
    const auto cell = [scale](double x) -> uint64_t {
        const double v = std::floor(x * scale);
        // Very small tolerances can put a coordinate outside int64. Merge
        // distant cells at the limit, then do all hash arithmetic unsigned.
        constexpr int64_t lo = std::numeric_limits<int64_t>::min();
        constexpr int64_t hi = std::numeric_limits<int64_t>::max();
        if (!(v > double(lo))) return uint64_t(lo);
        if (v >= double(hi)) return uint64_t(hi);
        return uint64_t(int64_t(v));
    };
    const auto key = [](uint64_t x, uint64_t y, uint64_t z) {
        return (x * 73856093u) ^ (y * 19349663u) ^ (z * 83492791u);
    };
    std::unordered_map<uint64_t, std::vector<size_t>> grid;
    if (k > kDirect) {
        grid.reserve(k);
        for (size_t s = 0; s < k; ++s) {
            const double* q = &sample[3 * s];
            grid[key(cell(q[0]), cell(q[1]), cell(q[2]))].push_back(s);
        }
    }
    const auto hit = [&](const double* p) {
        if (k <= kDirect) {
            for (size_t s = 0; s < k; ++s)
                if (within(p, &sample[3 * s])) return true;
            return false;
        }
        const uint64_t x = cell(p[0]), y = cell(p[1]), z = cell(p[2]);
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const auto it = grid.find(key(x + dx, y + dy, z + dz));
                    if (it == grid.end()) continue;
                    for (size_t s : it->second)
                        if (within(p, &sample[3 * s])) return true;
                }
        return false;
    };
    std::vector<int> ids;
    for (size_t i = 0; i < n; ++i) {
        const double* p = &points[i * 3];
        if (eligible(p) && hit(p)) ids.push_back(static_cast<int>(i));
    }
    return ids;
}
}  // namespace

std::vector<int> nodes_in_faceset(const std::vector<double>& points,
                                  const std::vector<double>& sample, double tol_mm,
                                  const double* face_normal, double perp_tol_mm) {
    const bool planar = face_normal && perp_tol_mm > 0.0;
    if (!planar) {
        // Legacy Euclidean distance, including its rounding at the threshold.
        return nodes_near_samples(points, sample, tol_mm, [](const double*) { return true; },
                                 [&](const double* p, const double* q) {
            const double x = p[0] - q[0], y = p[1] - q[1], z = p[2] - q[2];
            return std::sqrt(x * x + y * y + z * z) <= tol_mm;
        });
    }

    // Reject nodes outside the perpendicular reach of every sample before
    // probing buckets. Use relative coordinates for parts far from the origin.
    const auto projection = [&](double x, double y, double z) {
        return x * face_normal[0] + y * face_normal[1] + z * face_normal[2];
    };
    const auto offset = [&](const double* p) {
        return projection(p[0] - sample[0], p[1] - sample[1], p[2] - sample[2]);
    };
    const double reach = std::hypot(tol_mm, perp_tol_mm);
    double lo = 0.0, hi = 0.0, extent = 0.0;
    for (size_t j = 3; j + 2 < sample.size(); j += 3) {
        for (int c = 0; c < 3; ++c)
            extent = std::max(extent, std::abs(sample[j + c] - sample[c]));
        const double d = offset(&sample[j]);
        lo = std::min(lo, d);
        hi = std::max(hi, d);
    }
    // The two dot products can lose precision on a long, oblique plane.
    // Widen only this coarse test, never the final pairwise comparison.
    const double margin = perp_tol_mm + 1e-9 +
                          32 * std::numeric_limits<double>::epsilon() * (extent + reach);
    const auto in_band = [&](const double* p) {
        const double d = offset(p);
        return d >= lo - margin && d <= hi + margin;
    };
    const auto matches = [&](const double* p, const double* q) {
        const double x = p[0] - q[0], y = p[1] - q[1], z = p[2] - q[2];
        const double perp = std::fabs(projection(x, y, z));
        if (perp > perp_tol_mm) return false;
        const double r2 = x * x + y * y + z * z;
        return std::sqrt(std::max(0.0, r2 - perp * perp)) <= tol_mm;
    };
    // A planar selection can be farther than tol_mm from its closest sample
    // in 3D. Both components must fit inside one grid-cell width.
    return nodes_near_samples(points, sample, reach, in_band, matches);
}

// Parse faceset["surface"] (see fea_run.h). Returns true iff a usable descriptor exists.
bool faceset_surface(const json& fs, FacesetSurface& out) {
    if (!fs.contains("surface") || !fs["surface"].is_object()) return false;
    const json& sj = fs["surface"];
    const std::string type = sj.value("type", std::string());
    auto vec3 = [&](const char* key, double* dst) {
        if (!sj.contains(key) || !sj[key].is_array() || sj[key].size() < 3) return false;
        for (int i = 0; i < 3; ++i) dst[i] = sj[key][i].get<double>();
        return true;
    };
    auto unit_axis = [&] {
        const double n = std::sqrt(out.axis[0] * out.axis[0] + out.axis[1] * out.axis[1] +
                                   out.axis[2] * out.axis[2]);
        if (n < 1e-12) return false;
        for (double& c : out.axis) c /= n;
        return true;
    };
    if (type == "cylinder") {
        out.kind = FacesetSurface::kCylinder;
        out.r1 = sj.value("radius", 0.0);
        if (!vec3("origin", out.origin) || !vec3("axis", out.axis) || !unit_axis() ||
            !(out.r1 > 0.0)) return false;
        out.axial_min = out.axial_max = 0.0;
        if (!sj.contains("cylinder_trim")) return true;
        const auto& trim = sj["cylinder_trim"];
        if (!trim.is_object() || !trim.contains("axial_mm") ||
            !trim.contains("mid_radial") || !finite_vec3_json(trim["mid_radial"]) ||
            !trim.contains("half_angle_rad") || !trim["half_angle_rad"].is_number()) return false;
        const auto& limits = trim["axial_mm"];
        if (!limits.is_array() || limits.size() != 2 ||
            !limits[0].is_number() || !limits[1].is_number()) return false;
        const double lo = limits[0].get<double>(), hi = limits[1].get<double>();
        const double half = trim["half_angle_rad"].get<double>();
        const double pi = std::acos(-1.0);
        if (!(std::isfinite(lo) && std::isfinite(hi) && lo < hi &&
              half > 0.0 && half <= pi + 1e-9)) return false;
        double length2 = 0.0, dot = 0.0;
        for (int i = 0; i < 3; ++i) {
            const double r = trim["mid_radial"][i].get<double>();
            out.mid_radial[i] = r;
            length2 += r * r;
            dot += out.axis[i] * r;
        }
        if (std::abs(length2 - 1.0) > 1e-8 || std::abs(dot) > 1e-8) return false;
        out.axial_min = lo;
        out.axial_max = hi;
        out.min_cos = std::cos(std::min(half, pi));
        return true;
    }
    if (type == "sphere") {
        out.kind = FacesetSurface::kSphere;
        out.r1 = sj.value("radius", 0.0);
        return vec3("origin", out.origin) && out.r1 > 0.0;
    }
    if (type == "cone") {
        out.kind = FacesetSurface::kCone;
        out.semi_angle = sj.value("semi_angle_rad", 0.0);
        return vec3("origin", out.origin) && vec3("axis", out.axis) && unit_axis() &&
               out.semi_angle > 0.0 && out.semi_angle < 1.5707963;
    }
    if (type == "torus") {
        out.kind = FacesetSurface::kTorus;
        out.r1 = sj.value("major_radius", 0.0);
        out.r2 = sj.value("minor_radius", 0.0);
        return vec3("origin", out.origin) && vec3("axis", out.axis) && unit_axis() &&
               out.r1 > 0.0 && out.r2 > 0.0;
    }
    return false;
}

double faceset_surface_distance(const FacesetSurface& s, const double* p) {
    const double vx = p[0] - s.origin[0], vy = p[1] - s.origin[1], vz = p[2] - s.origin[2];
    switch (s.kind) {
        case FacesetSurface::kSphere:
            return std::fabs(std::sqrt(vx * vx + vy * vy + vz * vz) - s.r1);
        case FacesetSurface::kCylinder: {
            const double h = vx * s.axis[0] + vy * s.axis[1] + vz * s.axis[2];
            const double rx = vx - h * s.axis[0], ry = vy - h * s.axis[1], rz = vz - h * s.axis[2];
            return std::fabs(std::sqrt(rx * rx + ry * ry + rz * rz) - s.r1);
        }
        case FacesetSurface::kCone: {
            const double h = vx * s.axis[0] + vy * s.axis[1] + vz * s.axis[2];
            const double rx = vx - h * s.axis[0], ry = vy - h * s.axis[1], rz = vz - h * s.axis[2];
            const double r = std::sqrt(rx * rx + ry * ry + rz * rz);
            return std::fabs(r * std::cos(s.semi_angle) - h * std::sin(s.semi_angle));
        }
        case FacesetSurface::kTorus: {
            const double h = vx * s.axis[0] + vy * s.axis[1] + vz * s.axis[2];
            const double rx = vx - h * s.axis[0], ry = vy - h * s.axis[1], rz = vz - h * s.axis[2];
            const double r = std::sqrt(rx * rx + ry * ry + rz * rz);
            const double dr = r - s.r1;
            return std::fabs(std::sqrt(dr * dr + h * h) - s.r2);
        }
        case FacesetSurface::kNone: break;
    }
    return std::numeric_limits<double>::infinity();
}

bool faceset_surface_normal(const FacesetSurface& s, const double* p,
                            double* normal) {
    const double vx = p[0] - s.origin[0], vy = p[1] - s.origin[1],
                 vz = p[2] - s.origin[2];
    const double h = vx * s.axis[0] + vy * s.axis[1] + vz * s.axis[2];
    const double rx = vx - h * s.axis[0], ry = vy - h * s.axis[1],
                 rz = vz - h * s.axis[2];
    const double radial = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (s.kind == FacesetSurface::kSphere) {
        const double n = std::sqrt(vx * vx + vy * vy + vz * vz);
        if (!(n > 1e-12)) return false;
        normal[0] = vx / n; normal[1] = vy / n; normal[2] = vz / n;
        return true;
    }
    if (!(radial > 1e-12)) return false;
    const double ux = rx / radial, uy = ry / radial, uz = rz / radial;
    if (s.kind == FacesetSurface::kCylinder) {
        normal[0] = ux; normal[1] = uy; normal[2] = uz;
        return true;
    }
    if (s.kind == FacesetSurface::kCone) {
        normal[0] = std::cos(s.semi_angle) * ux -
                    std::sin(s.semi_angle) * s.axis[0];
        normal[1] = std::cos(s.semi_angle) * uy -
                    std::sin(s.semi_angle) * s.axis[1];
        normal[2] = std::cos(s.semi_angle) * uz -
                    std::sin(s.semi_angle) * s.axis[2];
        return true;
    }
    if (s.kind == FacesetSurface::kTorus) {
        const double dr = radial - s.r1;
        const double q = std::sqrt(dr * dr + h * h);
        if (!(q > 1e-12)) return false;
        normal[0] = (dr * ux + h * s.axis[0]) / q;
        normal[1] = (dr * uy + h * s.axis[1]) / q;
        normal[2] = (dr * uz + h * s.axis[2]) / q;
        return true;
    }
    return false;
}

std::vector<int> nodes_in_faceset_surface(const std::vector<double>& points,
                                          const std::vector<double>& sample, double tol_mm,
                                          const FacesetSurface& surface, double perp_tol_mm) {
    if (surface.kind == FacesetSurface::kNone) return {};
    if (surface.kind == FacesetSurface::kCylinder && surface.axial_min < surface.axial_max) {
        // Test the sector in 3D, including a sector crossing the parameter seam.
        // Do not extend it into the next face just to cover a gap between samples.
        std::vector<int> out;
        const size_t n = points.size() / 3;
        for (size_t i = 0; i < n; ++i) {
            const double* p = &points[3 * i];
            double v[3], h = 0.0;
            for (int j = 0; j < 3; ++j) {
                v[j] = p[j] - surface.origin[j];
                h += v[j] * surface.axis[j];
            }
            if (h < surface.axial_min - 1e-6 || h > surface.axial_max + 1e-6) continue;
            double radius2 = 0.0, dot = 0.0;
            for (int j = 0; j < 3; ++j) {
                const double r = v[j] - h * surface.axis[j];
                radius2 += r * r;
                dot += r * surface.mid_radial[j];
            }
            const double radius = std::sqrt(radius2);
            if (radius > 0.0 && std::abs(radius - surface.r1) <= perp_tol_mm &&
                dot >= radius * (surface.min_cos - 1e-12))
                out.push_back(static_cast<int>(i));
        }
        return out;
    }
    const double tol2 = tol_mm * tol_mm;
    const auto on_surface = [&](const double* p) {
        return faceset_surface_distance(surface, p) <= perp_tol_mm;
    };
    return nodes_near_samples(points, sample, tol_mm, on_surface,
                              [&](const double* p, const double* q) {
        const double x = p[0] - q[0], y = p[1] - q[1], z = p[2] - q[2];
        return x * x + y * y + z * z <= tol2;
    });
}

// Resolve a faceset object to mesh node indices with the best available geometry test,
// in priority order: analytic surface (curved faces, C2) > face plane normal (planar,
// Z1/Z2) > legacy pure-Euclidean proximity. Single entry point for every load/fixture/BC
// resolution in this file so the three paths can never drift apart.
//
// Per-mesh faceset cache: multi-load studies re-resolve the same faceset against the
// same points vector many times. Hash the actual coordinates (including edits
// in place) once per compound, then extend the hash with each face descriptor.
namespace {
uint64_t faceset_fnv1a(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
std::vector<double> faceset_sample_local(const nlohmann::json& points_node) {
    std::vector<double> sample;
    if (!points_node.is_array()) return sample;
    for (const auto& p : points_node) {
        if (p.is_array() && p.size() >= 3) {
            sample.push_back(p[0].get<double>());
            sample.push_back(p[1].get<double>());
            sample.push_back(p[2].get<double>());
        } else if (p.is_number()) {
            sample.push_back(p.get<double>());
        }
    }
    return sample;
}
bool faceset_normal_local(const nlohmann::json& fs, std::array<double, 3>& face_normal,
                          double& perp_tol) {
    if (!fs.contains("face_normal") || !fs["face_normal"].is_array() ||
        fs["face_normal"].size() < 3)
        return false;
    const auto& nj = fs["face_normal"];
    face_normal = {nj[0].get<double>(), nj[1].get<double>(), nj[2].get<double>()};
    perp_tol = fs.value("perp_tol_mm", 1.5);
    const double norm = std::sqrt(face_normal[0] * face_normal[0] +
                                  face_normal[1] * face_normal[1] +
                                  face_normal[2] * face_normal[2]);
    if (!std::isfinite(norm) || !(norm > 0.0) || !std::isfinite(perp_tol) ||
        !(perp_tol > 0.0))
        return false;
    for (double& x : face_normal) x /= norm;
    return true;
}
bool faceset_plane(const nlohmann::json& fs, FacesetPlane& out) {
    std::array<double, 3> normal{};
    double perp_tol = 0.0;
    const auto sample = faceset_sample_local(fs.value("points", nlohmann::json::array()));
    if (sample.size() < 3 || !faceset_normal_local(fs, normal, perp_tol)) return false;
    out.valid = true;
    out.normal = normal;
    out.offset = sample[0] * normal[0] + sample[1] * normal[1] + sample[2] * normal[2];
    return true;
}

// Project onto the coordinate plane with the greatest area. A ray crosses
// all wires, so inner loops remove holes and no winding convention is needed.
// Keep nodes on the trim, including the chord error of a sampled curved edge.
void FaceTrim::add(double x, double y, double x2, double y2, double eps) {
    const double dx = x2 - x, dy = y2 - y, length2 = dx * dx + dy * dy;
    if (length2 > 0.0) segments.push_back({x, y, y2, dx, dy, length2, eps});
}

FaceTrim planar_trim(const json& edges, const std::array<double, 3>& normal) {
    FaceTrim trim;
    int drop = 0;
    for (int i = 1; i < 3; ++i)
        if (std::abs(normal[i]) > std::abs(normal[drop])) drop = i;
    const int u = trim.u = (drop + 1) % 3;
    const int v = trim.v = (drop + 2) % 3;
    for (const auto& line : edges) {
        const double eps = line.size() == 2 ? 1e-6 : 0.001;
        for (size_t i = 1; i < line.size(); ++i)
            trim.add(line[i - 1][u].get<double>(), line[i - 1][v].get<double>(),
                     line[i][u].get<double>(), line[i][v].get<double>(), eps);
    }
    return trim;
}

// The outline of a curved face from surface["trim"]: {x, y, z: where the angle about the axis
// is 0 and 90 degrees, and the axis; from: the least of both coordinates; edges: polylines of
// [angle, place]}. The place is the height above the surface's origin for a cylinder or cone,
// and an angle from the equator for a sphere or the tube of a torus. False when it is malformed.
bool curved_trim(const json& fs, const FacesetSurface& surface, FaceTrim& out) {
    const json& j = fs["surface"]["trim"];
    if (!j.is_object()) return false;
    for (const char* key : {"x", "y", "z"})
        if (!j.contains(key) || !finite_vec3_json(j[key])) return false;
    const auto pair = [](const json& p) {
        return p.is_array() && p.size() == 2 && p[0].is_number() && p[1].is_number() &&
               std::isfinite(p[0].get<double>()) && std::isfinite(p[1].get<double>());
    };
    if (!j.contains("from") || !pair(j["from"]) || !j.contains("edges") ||
        !j["edges"].is_array() || j["edges"].empty()) return false;
    out.surface = surface;
    for (int i = 0; i < 3; ++i) {
        out.first[i] = j["x"][i].get<double>();
        out.second[i] = j["y"][i].get<double>();
        out.axis[i] = j["z"][i].get<double>();
    }
    out.from = j["from"][0].get<double>();
    out.tube_from = j["from"][1].get<double>();
    double farthest = 0.0, most = out.from;
    for (const auto& line : j["edges"]) {
        if (!line.is_array() || line.size() < 2 || !std::all_of(line.begin(), line.end(), pair))
            return false;
        for (const auto& p : line) {
            most = std::max(most, p[0].get<double>());
            farthest = std::max(farthest, std::fabs(p[1].get<double>()));
        }
    }
    out.middle = 0.5 * (out.from + most);
    switch (surface.kind) {
        case FacesetSurface::kCylinder: out.around = surface.r1; break;
        case FacesetSurface::kCone:
            out.around = farthest * std::tan(surface.semi_angle);
            out.across = 1.0 / std::cos(surface.semi_angle);
            break;
        case FacesetSurface::kSphere: out.around = out.across = surface.r1; break;
        case FacesetSurface::kTorus:
            out.around = surface.r1 + surface.r2;
            out.across = surface.r2;
            break;
        default: return false;
    }
    for (const auto& line : j["edges"])
        for (size_t i = 1; i < line.size(); ++i)
            out.add(line[i - 1][1].get<double>() * out.across, line[i - 1][0].get<double>() * out.around,
                    line[i][1].get<double>() * out.across, line[i][0].get<double>() * out.around, 0.001);
    return !out.segments.empty() && out.around > 0.0;
}

// Within `reach` of the outline counts as inside.
bool FaceTrim::contains(const double* point, double reach) const {
    if (surface.kind == FacesetSurface::kNone) return holds(point[u], point[v], reach);
    double h = 0.0, a = 0.0, b = 0.0;
    for (int i = 0; i < 3; ++i) {
        const double d = point[i] - surface.origin[i];
        h += d * axis[i];
        a += d * first[i];
        b += d * second[i];
    }
    const double turn = 2.0 * std::acos(-1.0), radial = std::hypot(a, b);
    const auto wrapped = [&](double angle, double least) {
        return angle - turn * std::floor((angle - least) / turn);
    };
    // The tip of a cone and the poles of a sphere lie at every angle.
    const double angle = radial > 1e-6 * around ? wrapped(std::atan2(b, a), from) : middle;
    double place = h;
    if (surface.kind == FacesetSurface::kSphere) place = std::atan2(h, radial);
    const bool tube = surface.kind == FacesetSurface::kTorus;
    if (tube) place = wrapped(std::atan2(h, radial - surface.r1), tube_from);
    // A point a hair before the first edge has wrapped to the far end: look there as well.
    for (const double y : {angle, angle - turn})
        for (const double x : {place, place - turn}) {
            if (holds(x * across, y * around, reach)) return true;
            if (!tube) break;
        }
    return false;
}

// The ray runs along x. On a curved face that is along the seam, which it therefore never crosses.
bool FaceTrim::holds(double x, double y, double reach) const {
    bool inside = false;
    for (auto s : segments) {
        s.eps = std::max(s.eps, reach);
        const double a = x - s.x, b = y - s.y;
        if (b < std::min(0.0, s.dy) - s.eps || b > std::max(0.0, s.dy) + s.eps ||
            a > std::max(0.0, s.dx) + s.eps) continue;
        if (a >= std::min(0.0, s.dx) - s.eps) {
            const double t = std::clamp((a * s.dx + b * s.dy) / s.length2, 0.0, 1.0);
            const double du = a - t * s.dx, dv = b - t * s.dy;
            if (du * du + dv * dv <= s.eps * s.eps) return true;
        }
        if ((s.y > y) != (s.y2 > y) && a < b * s.dx / s.dy) inside = !inside;
    }
    return inside;
}

// The label a refusal can hand back to the caller. A mesh ordinal is useless to
// act on and, worse, MISLEADING: the MCP layer expands one face query into as
// many facesets as it matched, so `fixtures[3]` in the study is not fixtures[3]
// in the request. `selector` is the original query text stamped on the faceset by
// cad_sim_tools, `sid` the face id; the bare number is the last resort for a
// hand-written study. Messages say "fixture " or "load " before it and count from 1,
// as the study's own list in the app does.
std::string selector_label(const nlohmann::json& fs, std::size_t ordinal) {
    const std::string positional = std::to_string(ordinal + 1);
    if (!fs.is_object()) return positional;
    for (const char* key : {"selector", "sid"})
        if (fs.contains(key) && fs[key].is_string() &&
            !fs[key].get<std::string>().empty())
            return positional + " (" + fs[key].get<std::string>() + ")";
    return positional;
}
struct FacesetLookup {
    uint64_t point_hash;
    uint64_t byte_limit;
    explicit FacesetLookup(const std::vector<double>& points)
        : point_hash(faceset_fnv1a(points.data(), points.size() * sizeof(double))),
          byte_limit(chudware::governor::low_memory_now() ? 0 :
                     std::min<uint64_t>(32u << 20, chudware::governor::budget_bytes() / 64)) {}
};

std::vector<int> cached_membership(const json& fs, const std::vector<double>& points,
                                   const FacesetLookup& lookup) {
    const std::string fsdump = fs.dump();
    const uint64_t key = faceset_fnv1a(fsdump.data(), fsdump.size(), lookup.point_hash);
    // Keep both limits. A broad selection can contain every node on a mesh.
    static std::mutex cache_mtx;
    static std::list<std::pair<uint64_t, std::vector<int>>> lru;
    static uint64_t bytes = 0;
    const auto trim = [&](uint64_t incoming = 0) {
        while (!lru.empty() && (!lookup.byte_limit || bytes + incoming > lookup.byte_limit ||
                               lru.size() > 64)) {
            bytes -= lru.back().second.capacity() * sizeof(int);
            lru.pop_back();
        }
    };
    const auto find = [&]() {
        return std::find_if(lru.begin(), lru.end(),
                            [&](const auto& row) { return row.first == key; });
    };
    {
        std::lock_guard<std::mutex> lk(cache_mtx);
        trim();
        auto it = find();
        if (it != lru.end()) {
            lru.splice(lru.begin(), lru, it);
            return it->second;
        }
    }

    std::vector<int> ids;
    if (fs.contains("facesets")) {
        for (const auto& child : fs["facesets"]) {
            auto child_ids = cached_membership(child, points, lookup);
            ids.insert(ids.end(), child_ids.begin(), child_ids.end());
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    } else {
        const std::vector<double> sample =
            faceset_sample_local(fs.value("points", nlohmann::json::array()));
        const double tol = fs.value("tol_mm", 1.0);
        FacesetSurface surf;
        if (faceset_surface(fs, surf)) {
            const double perp0 = fs.value("perp_tol_mm", 1.5);
            FaceTrim trim;
            if (fs["surface"].contains("trim") && curved_trim(fs, surf, trim)) {
                // The nodes may miss the outline by as much as the surface. Which facets
                // belong to the face is decided by their middles.
                for (size_t i = 0; 3 * i < points.size(); ++i)
                    if (faceset_surface_distance(surf, &points[3 * i]) <= perp0 &&
                        trim.contains(&points[3 * i], perp0))
                        ids.push_back(static_cast<int>(i));
            } else if (std::isfinite(perp0) && perp0 > 0.0)
                ids = nodes_in_faceset_surface(points, sample, tol, surf, perp0);
        } else {
            std::array<double, 3> fn{};
            double perp_tol = 0.0;
            const bool has_fn = faceset_normal_local(fs, fn, perp_tol);
            if (has_fn) {
                ids = nodes_in_faceset(points, sample, tol, fn.data(), perp_tol);
                if (fs.contains("plane_edges")) {
                    const auto trim = planar_trim(fs["plane_edges"], fn);
                    ids.erase(std::remove_if(ids.begin(), ids.end(), [&](int id) {
                        return !trim.contains(&points[3 * size_t(id)]);
                    }), ids.end());
                }
            } else {
                ids = nodes_in_faceset(points, sample, tol, nullptr, 0.0);
            }
        }
    }
    if (lookup.byte_limit && ids.size() <= lookup.byte_limit / sizeof(int)) {
        std::lock_guard<std::mutex> lk(cache_mtx);
        if (find() == lru.end()) {
            trim(ids.size() * sizeof(int));
            lru.emplace_front(key, ids);
            bytes += lru.front().second.capacity() * sizeof(int);
            trim();
        }
    }
    return ids;
}
}  // namespace

bool faceset_trim_valid(const nlohmann::json& fs) {
    FacesetSurface surface;
    FaceTrim trim;
    return faceset_surface(fs, surface) && curved_trim(fs, surface, trim);
}

std::vector<int> faceset_membership(const nlohmann::json& fs,
                                    const std::vector<double>& points) {
    return cached_membership(fs, points, FacesetLookup(points));
}

namespace {
FacesetFacetGroups compound_faceset_groups(const json& fs,
                                          const std::vector<double>& points) {
    FacesetFacetGroups groups;
    const bool curved = fs.contains("surface") && fs["surface"].contains("trim");
    if (!fs.contains("facesets") && !fs.contains("plane_edges") && !curved) return groups;
    const FacesetLookup lookup(points);
    auto append = [&](const json& child) {
        FacesetFacetGroup group;
        group.nodes = cached_membership(child, points, lookup);
        group.outward = child.value("outward", 0.0);
        if (!faceset_surface(child, group.surface)) faceset_plane(child, group.plane);
        else if (child["surface"].contains("trim")) curved_trim(child, group.surface, group.trim);
        if (group.plane.valid && child.contains("plane_edges"))
            group.trim = planar_trim(child["plane_edges"], group.plane.normal);
        groups.push_back(std::move(group));
    };
    if (fs.contains("facesets")) {
        groups.reserve(fs["facesets"].size());
        for (const auto& child : fs["facesets"]) append(child);
    } else {
        append(fs);
    }
    return groups;
}

// Does this exterior facet lie on the selected face, or merely near it? perp_tol_mm (1.5 mm)
// is a generous reach for a mesh that missed the CAD surface. On its own it also takes the
// adjoining sides' nodes beside the face, which clamps the part 1.5 mm deep, and the far
// side of a sheet that thin. So the facet must face the way the surface does, and its
// corners must be close to the surface relative to the facet's own size. That size can be
// more than a thin wall, so a face that says where its outside is takes no facet of the
// other side, which faces the opposite way.
enum class FacetFit { kOff, kNear, kOn };
FacetFit facet_fit(const FacesetFacetGroup& target, const std::vector<double>& points,
                   const int* element, const int* face, int corners) {
    const bool curved = target.surface.kind != FacesetSurface::kNone;
    if (!curved && !target.plane.valid) return FacetFit::kOn;
    double center[3] = {};
    for (int i = 0; i < corners; ++i)
        for (int c = 0; c < 3; ++c)
            center[c] += points[static_cast<size_t>(element[face[i]]) * 3 + c] / corners;
    const double* p0 = &points[static_cast<size_t>(element[face[0]]) * 3];
    const double* p1 = &points[static_cast<size_t>(element[face[1]]) * 3];
    const double* p2 = &points[static_cast<size_t>(element[face[2]]) * 3];
    const double a[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
    const double b[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
    const double normal[3] = {a[1] * b[2] - a[2] * b[1],
                              a[2] * b[0] - a[0] * b[2],
                              a[0] * b[1] - a[1] * b[0]};
    const double norm = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] +
                                  normal[2] * normal[2]);
    if (!(norm > 1e-12)) return FacetFit::kOff;
    const auto& plane = target.plane;
    double want[3] = {plane.normal[0], plane.normal[1], plane.normal[2]};
    if (curved && !faceset_surface_normal(target.surface, center, want)) return FacetFit::kOff;
    double alignment = (normal[0] * want[0] + normal[1] * want[1] + normal[2] * want[2]) / norm;
    if (target.outward != 0.0) {
        const int count = corners == 4 ? 8 : 4;  // corners of the element
        double out = 0.0;  // the facet's normal towards its own element: negative is outwards
        for (int i = 0; i < count; ++i)
            for (int c = 0; c < 3; ++c)
                out += normal[c] * (points[static_cast<size_t>(element[i]) * 3 + c] - center[c]);
        alignment *= out < 0.0 ? target.outward : -target.outward;
    } else {
        alignment = std::fabs(alignment);
    }
    if (alignment < 0.5) return FacetFit::kOff;
    // All three corners can be on the boundary of a hole.
    if (!target.trim.segments.empty() && !target.trim.contains(center)) return FacetFit::kOff;
    const double reach = std::max(0.1, 0.15 * std::sqrt(norm));
    for (int i = 0; i < corners; ++i) {
        const double* p = &points[static_cast<size_t>(element[face[i]]) * 3];
        const double distance =
            curved ? faceset_surface_distance(target.surface, p)
                   : std::fabs(p[0] * want[0] + p[1] * want[1] + p[2] * want[2] -
                               plane.offset);
        if (distance > reach) return FacetFit::kNear;
    }
    return FacetFit::kOn;
}

bool faceset_group_facet_matches(const FacesetFacetGroup& group,
                                 const std::vector<double>& points,
                                 const int* element, const int* face, int corners) {
    for (int i = 0; i < corners; ++i)
        if (!std::binary_search(group.nodes.begin(), group.nodes.end(), element[face[i]]))
            return false;
    return facet_fit(group, points, element, face, corners) != FacetFit::kOff;
}

bool faceset_facet_matches(const FacesetFacetGroups& groups,
                           const std::vector<double>& points,
                           const int* element, const int* face, int corners) {
    return std::any_of(groups.begin(), groups.end(), [&](const auto& group) {
        return faceset_group_facet_matches(group, points, element, face, corners);
    });
}
}  // namespace

// Face selections describe the exterior skin. Analytic/planar tolerances are
// deliberately wider than a fine volume-mesh layer, so applying them to every
// volume node also captures near-surface interior nodes. Intersect the geometric
// match with nodes that actually belong to an exterior element face.
std::vector<int> boundary_faceset_membership(
    const nlohmann::json& fs, const std::vector<double>& points,
    const std::vector<int>& tets, int nodes_per_elem,
    const FacesetFacetGroups& prepared_groups = {}) {
    FacesetFacetGroups local;
    if (prepared_groups.empty()) local = compound_faceset_groups(fs, points);
    const auto& targets = prepared_groups.empty() ? local : prepared_groups;
    std::vector<int> ids;
    if (targets.empty()) {
        ids = faceset_membership(fs, points);
    } else {
        // Use the already resolved children. The union determines candidate
        // facets, but each target still applies its own complete geometric test.
        std::vector<uint8_t> covered(points.size() / 3, 0);
        for (const auto& target : targets)
            for (int node : target.nodes) covered[node] = 1;
        for (size_t i = 0; i < covered.size(); ++i)
            if (covered[i]) ids.push_back(static_cast<int>(i));
    }
    if (ids.empty() || tets.empty()) return ids;
    const bool hex = nodes_per_elem == 8;
    if (!hex && nodes_per_elem != 4 && nodes_per_elem != 10) return ids;
    const int nfaces = hex ? 6 : 4;
    const int corners_per_face = hex ? 4 : 3;
    const size_t stride = static_cast<size_t>(nodes_per_elem);
    const auto exterior =
        selected_exterior_faces<false>(points.size() / 3, tets, nodes_per_elem, ids);
    if (targets.empty()) {
        local.emplace_back();
        local[0].nodes = ids;
        local[0].outward = fs.value("outward", 0.0);
        if (!faceset_surface(fs, local[0].surface)) faceset_plane(fs, local[0].plane);
    }
    // Per selected face: the nodes of facets that lie on it, and those the generous reach
    // alone would take. The second set serves only a face no facet lies on, so a mesh that
    // missed the surface still resolves.
    std::vector<std::unordered_set<int>> on(targets.size()), nearby(targets.size());
    for (size_t e = 0; e < tets.size() / stride; ++e) {
        if (!exterior[e]) continue;
        const int* element = &tets[e * stride];
        for (int face = 0; face < nfaces; ++face) {
            if (!(exterior[e] & (1u << face))) continue;
            const int* table = hex ? kHexFaces[face] : kTetFaces[face].corner;
            for (size_t t = 0; t < targets.size(); ++t) {
                const auto& target = targets[t];
                auto selected = [&](int node) {
                    return std::binary_search(target.nodes.begin(), target.nodes.end(), node);
                };
                int corners_in = 0;
                for (int i = 0; i < corners_per_face; ++i)
                    corners_in += selected(element[table[i]]);
                // A curved faceset owns whole facets, not isolated near-surface nodes. A
                // chamfer can have a radial normal and a midside node within tolerance
                // while one corner lies off the face: do not let that facet admit it.
                const bool curved = target.surface.kind != FacesetSurface::kNone;
                const bool trimmed = !target.trim.segments.empty();
                if ((curved || trimmed) && corners_in < corners_per_face) continue;
                const FacetFit fit =
                    facet_fit(target, points, element, table, corners_per_face);
                if ((curved || trimmed) && fit == FacetFit::kOff) continue;
                auto& into = fit == FacetFit::kOn ? on[t] : nearby[t];
                auto take = [&](int node) { if (selected(node)) into.insert(node); };
                for (int i = 0; i < corners_per_face; ++i) take(element[table[i]]);
                if (nodes_per_elem == 10) {
                    for (int i = 0; i < 3; ++i) {
                        const int mid = element[kTetFaces[face].mid[i]];
                        // A chord midpoint may lie just inside a circular bore.
                        if (trimmed || selected(mid)) into.insert(mid);
                    }
                }
            }
        }
    }
    std::unordered_set<int> boundary;
    for (size_t t = 0; t < targets.size(); ++t) {
        const auto& chosen = on[t].empty() ? nearby[t] : on[t];
        boundary.insert(chosen.begin(), chosen.end());
    }
    ids.assign(boundary.begin(), boundary.end());
    std::sort(ids.begin(), ids.end());
    return ids;
}

namespace {

// Shared mechanical study gates and load deposition: static and buckling must
// use the same exterior faces, tet10 work-equivalent weights and pressure sign.
// The list gates are shared with the prepared-problem seams (fea_prepare.h);
// `ctx` is the error prefix, "fea_static" for every study route.
json validate_mechanical_fixture_list(const json& fixtures, const std::string& ctx) {
    if (!fixtures.is_array() || fixtures.empty())
        return json{{"ok", false},
                    {"error", ctx + ": at least one fixture is required"}};
    for (size_t i = 0; i < fixtures.size(); ++i) {
        const auto& fixture = fixtures[i];
        if (!fixture.is_object())
            return json{{"ok", false},
                        {"error", ctx + ": fixture " + std::to_string(i + 1) +
                                      " must be an object"}};
        std::string faceset_error;
        if (!validate_faceset_input(fixture, faceset_error))
            return json{{"ok", false},
                        {"error", ctx + ": fixture " + std::to_string(i + 1) +
                                      ": " + faceset_error}};
        if (fixture.contains("tol_mm") && !fixture["tol_mm"].is_number())
            return json{{"ok", false},
                        {"error", ctx + ": fixture " + std::to_string(i + 1) +
                                      " has non-numeric tol_mm"}};
        const double tol = fixture.value("tol_mm", 1.0);
        if (!std::isfinite(tol) || !(tol > 0.0))
            return json{{"ok", false},
                        {"error", ctx + ": fixture " + std::to_string(i + 1) +
                                      " has invalid tol_mm"}};
    }
    return nullptr;
}

// A force load may act at a point away from its face ("at", mm) and carry a moment ("moment",
// N*mm). Callers validate the vectors first.
bool remote_force(const json& load) { return load.contains("at") || load.contains("moment"); }
bool force_load_is_zero(const json& load) {
    return !nonzero3(load["vector"]) && !(load.contains("moment") && nonzero3(load["moment"]));
}

json validate_mechanical_load_list(const json& loads, const std::string& ctx) {
    if (!loads.is_array() || loads.empty())
        return json{{"ok", false},
                    {"error", ctx + ": at least one non-zero load is required"}};
    bool have_nonzero_load = false;
    for (size_t i = 0; i < loads.size(); ++i) {
        const auto& load = loads[i];
        if (!load.is_object() || !load.contains("faces") ||
            !load["faces"].is_object())
            return json{{"ok", false},
                        {"error", ctx + ": load " + std::to_string(i + 1) +
                                      " requires a faces object"}};
        if (load["faces"].contains("tol_mm") &&
            !load["faces"]["tol_mm"].is_number())
            return json{{"ok", false},
                        {"error", ctx + ": load " + std::to_string(i + 1) +
                                      " has non-numeric tol_mm"}};
        const double tol = load["faces"].value("tol_mm", 1.0);
        std::string faceset_error;
        if (!validate_faceset_input(load["faces"], faceset_error))
            return json{{"ok", false},
                        {"error", ctx + ": load " + std::to_string(i + 1) +
                                      ": " + faceset_error}};
        if (!std::isfinite(tol) || !(tol > 0.0))
            return json{{"ok", false},
                        {"error", ctx + ": load " + std::to_string(i + 1) +
                                      " has invalid tol_mm"}};
        if (!load.contains("type") || !load["type"].is_string())
            return json{{"ok", false},
                        {"error", ctx + ": load " + std::to_string(i + 1) +
                                      " requires a string type"}};
        const std::string type = load.value("type", std::string());
        if (type == "force") {
            if (!load.contains("vector") || !finite3(load["vector"]))
                return json{{"ok", false},
                            {"error", ctx + ": force load " + std::to_string(i + 1) +
                                          " requires a finite 3-vector"}};
            for (const char* key : {"at", "moment"})
                if (load.contains(key) && !finite3(load[key]))
                    return json{{"ok", false},
                                {"error", ctx + ": force load " + std::to_string(i + 1) + " '" + key +
                                              "' must be a finite 3-vector"}};
            have_nonzero_load = have_nonzero_load || !force_load_is_zero(load);
        } else if (type == "pressure") {
            if (!load.contains("magnitude") || !load["magnitude"].is_number()) {
                return json{{"ok", false},
                            {"error", ctx + ": pressure load " + std::to_string(i + 1) +
                                          " requires a finite magnitude"}};
            }
            const double magnitude = load["magnitude"].get<double>();
            if (!std::isfinite(magnitude))
                return json{{"ok", false},
                            {"error", ctx + ": pressure load " + std::to_string(i + 1) +
                                          " requires a finite magnitude"}};
            have_nonzero_load = have_nonzero_load || magnitude != 0.0;
        } else {
            return json{{"ok", false},
                        {"error", ctx + ": unsupported load type '" + type + "'"}};
        }
    }
    if (!have_nonzero_load)
        return json{{"ok", false},
                    {"error", ctx + ": at least one non-zero load is required"}};
    return nullptr;
}

constexpr const char* kSafetyFactorKeys[] = {"min_fos", "min_fos_masked", "min_fos_raw", "min_fos_large_movement",
                                             "min_fos_tresca", "min_fos_rankine"};

// The stress says nothing about strength, for the given reason.
void withhold_safety_factor(json& out, const std::string& why) {
    json& summary = out["summary"];
    for (const char* key : kSafetyFactorKeys)
        if (summary.contains(key)) summary[key] = nullptr;
    summary["fos_note"] = why;
    for (const char* key : {"factor_of_safety", "element_factor_of_safety", "low_fos_regions"})
        out.erase(key);
    if (out.contains("hot_spots"))
        for (json& spot : out["hot_spots"]) spot.erase("factor_of_safety");
    if (out["material"].contains("body_summary"))
        for (json& body : out["material"]["body_summary"])
            if (body.contains("min_fos")) body["min_fos"] = nullptr;
    for (const char* joint : {"bolts", "welds"}) {
        if (!out.contains(joint) || !out[joint].is_object() || out[joint].value("verdict", "") == "fail") continue;
        out[joint]["verdict"] = "not_valid";
        out[joint]["headline"] = why + ".";
    }
}

chudware::sim::LooseSelections loose_selections(const json& study,
                                                const chudware::sim::LooseTets& loose,
                                                const std::vector<double>& points,
                                                const std::vector<int>& tets,
                                                int nodes_per_elem) {
    return chudware::sim::check_loose_selections(
        study, loose, points, tets, nodes_per_elem, [&](const json& faces) -> std::vector<int> {
            try {
                return boundary_faceset_membership(faces, points, tets, nodes_per_elem);
            } catch (const std::exception&) {
                return {};  // a malformed selection is named by the study's own check
            }
        });
}

json validate_mechanical_boundary_conditions(const json& study) {
    static const std::string kContext = "fea_static";
    static const json kAbsent;
    const json& fixtures = study.contains("fixtures") ? study["fixtures"] : kAbsent;
    if (json failure = validate_mechanical_fixture_list(fixtures, kContext);
        !failure.is_null())
        return failure;
    const json& loads = study.contains("loads") ? study["loads"] : kAbsent;
    BodyLoads body;
    if (const std::string bad = read_body_loads(study, body); !bad.empty())
        return json{{"ok", false}, {"error", kContext + ": " + bad}};
    if (!body.any() && study.contains("masses") && !study["masses"].empty())
        return json{{"ok", false},
                    {"error", kContext + ": attached masses load the part only with gravity_g or rotation"}};
    // Tightening the bolts is a load case of its own, and so are weight, rotation and heat.
    if ((study.contains("bolts") || body.any() || has_heat_load(study)) && (loads.is_null() || (loads.is_array() && loads.empty())))
        return nullptr;
    return validate_mechanical_load_list(loads, kContext);
}

// Only plain Euclidean point selectors share the same exterior-node test.
// Normals, trims and curved faces all have their own facet ownership rules.
const json* force_point(const json& load) {
    if (load["type"] != "force" || !nonzero3(load["vector"]) || remote_force(load))
        return nullptr;
    const auto& fs = load["faces"];
    if (fs.contains("facesets") || fs.contains("face_normal") ||
        fs.contains("plane_edges") || fs.contains("surface")) return nullptr;
    const auto& samples = fs["points"];
    if (samples.size() == 1) return &samples[0];
    if (samples.size() == 3 && finite_vec3_json(samples)) return &samples;
    return nullptr;
}

struct PointLoadCandidates {
    std::vector<int> nodes;
    std::vector<double> coordinates;
};

std::optional<PointLoadCandidates> point_load_candidates(
    const json& loads, const std::vector<double>& points,
    const std::vector<int>& tets, int nodes_per_elem) {
    constexpr size_t min_batch = 16;
    if (loads.size() < min_batch || chudware::governor::low_memory_now()) return {};
    json samples = json::array();
    double reach = 0.0;
    for (const auto& load : loads) {
        if (const auto* point = force_point(load)) {
            samples.push_back(*point);
            reach = std::max(reach, load["faces"].value("tol_mm", 1.0));
        }
    }
    if (samples.size() < min_batch) return {};

    // Use the widest tolerance to collect a superset of eligible exterior
    // nodes in one mesh pass. Each load still applies its own exact distance
    // test to that subset. No loads or force vectors are combined.
    const json cloud = {{"points", std::move(samples)}, {"tol_mm", reach}};
    PointLoadCandidates out;
    out.nodes = boundary_faceset_membership(cloud, points, tets, nodes_per_elem);
    out.coordinates.reserve(3 * out.nodes.size());
    for (int node : out.nodes) {
        const double* p = &points[3 * size_t(node)];
        out.coordinates.insert(out.coordinates.end(), p, p + 3);
    }
    return out;
}

// Equilibrium checks the loads that reached the mesh. Even perfect balance
// cannot detect a missed patch. Keep area and vector resultant separate:
// opposing facets add area while their pressure forces cancel.
struct PressureReport {
    json patches = json::array();
    std::vector<std::string> warnings;
    std::vector<FeaPressureFacet> facets;  // of quadratic elements
    std::vector<LeverArm> arms;            // of the forces that act off their face

    void record(std::size_t index, const json& faces, double area,
                const std::array<double, 3>& force) {
        json patch{{"load", index}, {"mesh_area_mm2", area}, {"applied_force_n", force}};
        const double cad = faceset_cad_area(faces);
        if (cad > 0.0 && std::isfinite(cad)) {
            const double coverage = area / cad;
            patch["cad_area_mm2"] = cad;
            patch["coverage"] = coverage;
            // Same disclosure threshold as thermal. Scaling p cannot repair
            // a wrong normal, lever arm or distribution on the selected face.
            if (coverage < 0.98 || coverage > 1.02) {
                char pct[64];
                std::snprintf(pct, sizeof(pct), "%.1f%%", 100.0 * coverage);
                warnings.push_back(
                    "Pressure on load " + selector_label(faces, index) +
                    " acts on " + pct + " of the CAD face area. The pressure itself was "
                    "not changed, so the total force can be off. Check the face "
                    "selection, or run again with a smaller element size.");
            }
        }
        patches.push_back(std::move(patch));
    }
};

// Deposit a validated load list (study.loads syntax) into `nodal_forces`.
json deposit_mechanical_load_list(
    const json& loads, const std::vector<double>& points,
    const std::vector<int>& tets, int nodes_per_elem,
    std::vector<double>& nodal_forces, std::vector<std::string>& notes,
    std::vector<std::pair<std::string, std::vector<int>>>* load_selections,
    const std::string& ctx, PressureReport* report = nullptr) {
    const int n_nodes = static_cast<int>(points.size() / 3);
    const int n_dof = n_nodes * 3;
    nodal_forces.assign(static_cast<size_t>(n_dof), 0.0);
    std::size_t loads_seen = 0;
    if (loads.is_array()) {
        const auto candidates = point_load_candidates(loads, points, tets, nodes_per_elem);
        for (const auto& load : loads) {
            const std::size_t load_ordinal = loads_seen++;
            const json faces = load.contains("faces") ? load["faces"] : json::object();
            const double tol = faces.value("tol_mm", 1.0);
            const std::string type = load.value("type", std::string());
            // A load that deposits nothing is a no-op, so it is decided BEFORE the
            // selection is judged: refusing a whole study over a ZERO load's
            // unresolvable faceset reports a fault where there is no load. Upstream
            // validation already guarantees `vector`/`magnitude` exist and are finite
            // here, and `have_nonzero_load` guarantees the study carries a real load.
            // (Witness: a consistent-pressure oracle sums the traction over every
            // element face and relies on interior faces cancelling identically —
            // Zienkiewicz & Taylor §2 — so a coarse bore mesh yields a handful of
            // O(1e-15) forces sitting on INTERIOR mid-side nodes, which
            // boundary_faceset_membership correctly resolves to nothing. Ordering the
            // refusal first killed the whole Lamé study over 32 numerically-zero
            // loads out of 1208.)
            if ((type == "force" && force_load_is_zero(load)) ||
                (type == "pressure" && load["magnitude"].get<double>() == 0.0))
                continue;
            FacesetFacetGroups groups;
            std::vector<int> node_ids;
            if (candidates && force_point(load)) {
                node_ids = nodes_in_faceset(candidates->coordinates,
                                            faceset_sample_local(faces["points"]), tol,
                                            nullptr, 0.0);
                for (int& id : node_ids) id = candidates->nodes[id];
            } else {
                groups = compound_faceset_groups(faces, points);
                node_ids = boundary_faceset_membership(faces, points, tets, nodes_per_elem, groups);
            }
            if (node_ids.empty())
                return json{{"ok", false},
                            {"error", ctx + ": load faces resolved to 0 mesh nodes "
                                      "(tol=" +
                                          std::to_string(tol) + " mm)"}};
            // Consistent boundary-load weights w_i = ∫ N_i dA over the loaded faces.
            // Tet10 uses mapped tri6 quadrature; tet4/hex8 use A/n per corner. Shared by
            // force and pressure deposition.
            std::unordered_set<int> node_set(node_ids.begin(), node_ids.end());
            // For tet10, the geometric faceset pick (corners only on a flat face) MUST be
            // completed with the mid-side nodes that actually carry the work-equivalent load,
            // or w_sum collapses to ~0 and the force degenerates to a wrong, non-convergent
            // corner split (Bug Z1). add_midside_face_nodes inserts every mid-edge node whose
            // two endpoint corners are already selected; no-op for tet4/hex8.
            add_midside_face_nodes(tets, nodes_per_elem, node_set, groups);
            // Re-materialise node_ids from the completed set (sorted, unique) so the force /
            // pressure deposition loops below land on the SAME nodes the weights were put on.
            node_ids.assign(node_set.begin(), node_set.end());
            std::sort(node_ids.begin(), node_ids.end());
            if (load_selections)
                load_selections->emplace_back(
                    selector_label(faces, load_ordinal), node_ids);
            // P5: the consistent-weight arrays are only meaningful when the set can hold a
            // complete boundary face (>= 3 nodes) — oracle-style studies carry hundreds of
            // single-node loads, and zero-filling 4*n_nodes doubles per load was real time.
            std::vector<double> node_w, node_nw;
            std::vector<FeaPressureFacet> facets;
            double loaded_area = 0.0;
            if (node_set.size() >= 3) {
                node_w.assign(static_cast<size_t>(n_nodes), 0.0);
                node_nw.assign(static_cast<size_t>(n_nodes) * 3, 0.0);
                std::string fold_detail;
                loaded_area = accumulate_face_weights(points, tets, nodes_per_elem,
                                                      node_set, node_w, node_nw,
                                                      fold_detail, groups, &facets);
                if (!std::isfinite(loaded_area))
                    return json{{"ok", false},
                                {"error", ctx + ": invalid or folded quadratic "
                                          "boundary face" + fold_detail}};
            }
            double w_sum = 0.0;
            if (!node_w.empty())
                for (int nid : node_ids) w_sum += node_w[static_cast<size_t>(nid)];

            if (type == "force") {
                std::array<double, 3> fv{0.0, 0.0, 0.0};
                if (load.contains("vector") && load["vector"].is_array()) {
                    const auto& v = load["vector"];
                    for (size_t c = 0; c < 3 && c < v.size(); ++c) fv[c] = v[c].get<double>();
                }
                const auto cad_middle = faceset_cad_centroid(faces);
                if (remote_force(load)) {
                    // The point is tied to the face's area-weighted mean motion, so the
                    // nodal forces sum to F and their moment is (at - centroid) x F + M.
                    std::vector<double> weights(node_ids.size(), 0.0);
                    for (size_t i = 0; i < node_ids.size() && !node_w.empty(); ++i)
                        weights[i] = node_w[static_cast<size_t>(node_ids[i])];
                    const auto rp = RemotePoint::build(points, node_ids, weights);
                    if (!rp)
                        return json{{"ok", false},
                                    {"error", ctx + ": load " + std::to_string(load_ordinal + 1) +
                                                  " has 'at' or 'moment', which needs a face with "
                                                  "area; the selection has none"}};
                    const auto vec = [&](const char* key, const Eigen::Vector3d& absent) {
                        return load.contains(key)
                            ? Eigen::Vector3d(load[key][0].get<double>(), load[key][1].get<double>(),
                                              load[key][2].get<double>())
                            : absent;
                    };
                    const Eigen::Vector3d force(fv[0], fv[1], fv[2]);
                    const Eigen::Vector3d moment =
                        (vec("at", cad_middle.value_or(rp->centroid)) - rp->centroid).cross(force) +
                        vec("moment", Eigen::Vector3d::Zero());
                    for (size_t i = 0; i < rp->nodes.size(); ++i) {
                        const Eigen::Vector3d f = rp->nodal_force(points, i, force, moment);
                        for (int c = 0; c < 3; ++c) nodal_forces[rp->nodes[i] * 3 + c] += f[c];
                    }
                    if (report && load.contains("at"))
                        if (auto arm = LeverArm::build(points, *rp, vec("at", rp->centroid), force))
                            report->arms.push_back(std::move(*arm));
                    notes.push_back("Remote load coupled to " + std::to_string(rp->nodes.size()) +
                                    " nodes of its face (the face stays free to deform)");
                } else if (w_sum > 1e-12) {
                    // Each node carries the SHARE of the total force proportional to its
                    // boundary tributary w_i/Σw. Resultant == F exactly; on a tet10 face the
                    // corners get 0 and the mid-sides 1/3 each, which removes the bogus corner
                    // stress spike the old equal split produced (Bug F1).
                    const double invw = 1.0 / w_sum;
                    for (int nid : node_ids) {
                        const double s = node_w[static_cast<size_t>(nid)] * invw;
                        for (int c = 0; c < 3; ++c) nodal_forces[nid * 3 + c] += fv[c] * s;
                    }
                    // The mesh of a round face is a polygon whose middle is a little off the
                    // face's own, so the force would also twist the part. Turn it back, so
                    // that it acts through the middle of the CAD face.
                    if (cad_middle) {
                        std::vector<double> weights;
                        for (int nid : node_ids) weights.push_back(node_w[static_cast<size_t>(nid)]);
                        if (const auto rp = RemotePoint::build(points, node_ids, weights)) {
                            const Eigen::Vector3d moment = (*cad_middle - rp->centroid)
                                .cross(Eigen::Vector3d(fv[0], fv[1], fv[2]));
                            for (size_t i = 0; i < rp->nodes.size(); ++i) {
                                const Eigen::Vector3d f =
                                    rp->nodal_force(points, i, Eigen::Vector3d::Zero(), moment);
                                for (int c = 0; c < 3; ++c) nodal_forces[rp->nodes[i] * 3 + c] += f[c];
                            }
                        }
                    }
                    notes.push_back("Force spread work-consistently over " +
                                    std::to_string(node_ids.size()) + " nodes");
                } else {
                    // Points and edges have no loaded face area. Share the
                    // force equally between the selected nodes in that case.
                    const double inv = 1.0 / static_cast<double>(node_ids.size());
                    for (int nid : node_ids)
                        for (int c = 0; c < 3; ++c) nodal_forces[nid * 3 + c] += fv[c] * inv;
                    notes.push_back("Force spread equally over " +
                                    std::to_string(node_ids.size()) + " nodes");
                }
            } else if (type == "pressure") {
                const double pressure =
                    load.contains("magnitude") && !load["magnitude"].is_null()
                        ? load["magnitude"].get<double>()
                        : 0.0;
                if (loaded_area > 1e-12 && w_sum > 1e-12) {
                    // Consistent pressure load: f_i = −p · ∫ N_i n̂ dA, accumulated per node
                    // with the PER-FACE outward normal (node_nw), so a curved loaded surface
                    // gets the right directional load and the resultant spans p·A·(−n̂). The
                    // load lands on the mid-side nodes for tet10 (the prior code lumped p·A
                    // onto corner nodes only, which drove the δ/σ several-fold error).
                    //
                    // SIGN (V&V, 2026-09-05): the minus is the CONTRACT. `pressure` is
                    // documented "MPa, inward" (cad_sim_tools.run_fea_static, cad_guide,
                    // and cad_render_tools, which quotes p·A "N inward"), and a positive
                    // pressure pushing into the surface is the universal engineering
                    // convention. Depositing +p·n̂ made +20 MPa on a Lamé bore read
                    // σ_hoop = −29.6 MPa (external pressurisation) against Lamé's +33.33,
                    // i.e. every bore/vessel study needed a hand-flipped magnitude.
                    std::array<double, 3> resultant{};
                    for (int nid : node_ids)
                        for (int c = 0; c < 3; ++c) {
                            const double traction =
                                pressure * node_nw[static_cast<size_t>(nid) * 3 + c];
                            nodal_forces[nid * 3 + c] -= traction;
                            resultant[c] -= traction;
                        }
                    if (report) {
                        report->record(load_ordinal, faces, loaded_area, resultant);
                        for (FeaPressureFacet& facet : facets) facet.mpa = pressure;
                        report->facets.insert(report->facets.end(), facets.begin(), facets.end());
                    }
                    notes.push_back("Pressure on loaded area " + std::to_string(loaded_area) +
                                    " mm2 (work-consistent, +p acts inward)");
                } else {
                    return json{{"ok", false},
                                {"error", ctx + ": pressure selection contains no "
                                          "complete exterior boundary face"}};
                }
            }
        }
    }
    return nullptr;
}

json resolve_mechanical_loads(
    const json& study, const std::vector<double>& points,
    const std::vector<int>& tets, int nodes_per_elem,
    std::vector<double>& nodal_forces, std::vector<std::string>& notes,
    std::vector<std::pair<std::string, std::vector<int>>>* load_selections = nullptr,
    PressureReport* report = nullptr) {
    static const json kAbsent;
    return deposit_mechanical_load_list(
        study.contains("loads") ? study["loads"] : kAbsent, points, tets,
        nodes_per_elem, nodal_forces, notes, load_selections, "fea_static", report);
}

// Attached masses: bought parts the mesh does not contain, each tied to every node of its face. Returns what is wrong, or "".
std::string read_attached_masses(const json& study, const std::vector<double>& points, const std::vector<int>& tets,
                                 int nodes_per_elem, std::vector<FeaAttachedMass>& attached) {
    if (study.contains("masses") && !study["masses"].is_array())
        return "masses must be a list";
    for (const auto& entry : study.value("masses", json::array())) {
        const std::string where = "mass " + std::to_string(attached.size());
        if (!entry.is_object() || !entry.contains("faces") || !entry.contains("mass_g") ||
            !entry["mass_g"].is_number() || !(entry["mass_g"].get<double>() > 0.0) ||
            !std::isfinite(entry["mass_g"].get<double>()) ||
            (entry.contains("at") && !finite_vec3_json(entry["at"])))
            return where + " needs faces, a positive mass_g and, if given, a finite 3-vector 'at'";
        Eigen::Vector3d size = Eigen::Vector3d::Zero();
        if (const json given = entry.value("size_mm", json()); !given.is_null()) {
            if (!finite_vec3_json(given)) return where + ": size_mm must be the lengths of its box along x, y and z";
            for (int c = 0; c < 3; ++c) size[c] = given[c].get<double>();
            if (size.minCoeff() < 0.0 || (size.array() > 0.0).count() < 2)
                return where + ": size_mm must be the lengths of its box along x, y and z, at most one of them 0";
            if (study.contains("rotation") && !study["rotation"].is_null())
                return where + ": size_mm does not count in a part that turns. Leave it out, or fuse a body of that size into the part";
        }
        const FacesetFacetGroups groups = compound_faceset_groups(entry["faces"], points);
        const std::vector<int> ids =
            boundary_faceset_membership(entry["faces"], points, tets, nodes_per_elem, groups);
        std::unordered_set<int> on_face(ids.begin(), ids.end());
        add_midside_face_nodes(tets, nodes_per_elem, on_face, groups);
        std::vector<double> node_w(points.size() / 3, 0.0), node_nw(points.size(), 0.0);
        std::string fold;
        if (!std::isfinite(accumulate_face_weights(points, tets, nodes_per_elem, on_face, node_w,
                                                   node_nw, fold, groups)))
            return where + ": folded boundary face" + fold;
        std::vector<int> nodes(on_face.begin(), on_face.end());
        std::sort(nodes.begin(), nodes.end());
        nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                                   [&](int id) { return !(node_w[id] > 0.0); }), nodes.end());
        std::vector<double> weights;
        for (int id : nodes) weights.push_back(node_w[id]);
        auto tie = RemotePoint::build(points, nodes, weights);
        if (!tie)
            return where + " resolved to no face area on the mesh";
        FeaAttachedMass mass{entry["mass_g"].get<double>(), tie->centroid, std::move(*tie)};
        if (entry.contains("at"))
            for (int c = 0; c < 3; ++c) mass.at[c] = entry["at"][c].get<double>();
        mass.inertia = mass.mass_g / 12.0 * (Eigen::Vector3d::Constant(size.squaredNorm()) - size.cwiseAbs2());  // an even box
        attached.push_back(std::move(mass));
    }
    return {};
}

// Own weight, steady acceleration and rotation of the part and of what is attached to it (sim/body_load.h).
// `packet` stays null without them. Returns what is wrong, or "".
std::string deposit_body_loads(const json& study, const std::vector<double>& points, const std::vector<int>& tets,
                               int nodes_per_elem, const std::function<double(std::size_t)>& density_of,
                               std::vector<double>& nodal_forces, json& packet,
                               std::vector<LeverArm>* arms = nullptr) {
    BodyLoads loads;
    if (std::string bad = read_body_loads(study, loads); !bad.empty()) return bad;
    if (!loads.any()) return {};
    BodyLoadSum sum;
    if (std::string bad = add_body_loads(loads, points, tets, nodes_per_elem, density_of, nodal_forces, sum); !bad.empty())
        return bad;
    std::vector<FeaAttachedMass> attached;
    if (std::string bad = read_attached_masses(study, points, tets, nodes_per_elem, attached); !bad.empty())
        return bad;
    double attached_g = 0.0;
    for (const FeaAttachedMass& mass : attached) {
        const Eigen::Vector3d force = add_attached_mass(loads, mass.mass_g, mass.at, mass.tie, points, nodal_forces, sum);
        if (arms)
            if (auto arm = LeverArm::build(points, mass.tie, mass.at, force)) arms->push_back(std::move(*arm));
        attached_g += mass.mass_g;
    }
    packet = {{"mass_g", round_nd(sum.mass_g, 4)},
              {"force_n", {round_nd(sum.force_n.x(), 6), round_nd(sum.force_n.y(), 6), round_nd(sum.force_n.z(), 6)}}};
    if (attached_g > 0.0) packet["attached_g"] = round_nd(attached_g, 4);
    return {};
}

// CAD-only load-path preflight. The normal envelope is over WHOLE analytic
// candidate faces (including parameter extrema), not mesh nodes or a sampled
// active set. Unsupported surface combinations leave the proof undecided.
struct CadPreflightFace {
    TopoDS_Face face;
    Bnd_Box box;
    std::vector<std::array<double, 3>> normals;
};

std::vector<std::array<double, 3>> cad_face_normal_envelope(const TopoDS_Face& face) {
    BRepAdaptor_Surface surface(face);
    std::vector<std::array<double, 3>> normals;
    if (surface.GetType() == GeomAbs_Plane) {
        const auto pln = surface.Plane();
        const double sign = chudware::geom::surface_outward_sign(face, pln.Position());
        const auto n = pln.Axis().Direction();
        normals.push_back({sign * n.X(), sign * n.Y(), sign * n.Z()});
    } else if (surface.GetType() == GeomAbs_Cylinder) {
        const auto frame = surface.Cylinder().Position();
        const double sign = chudware::geom::surface_outward_sign(face, frame);
        const auto x = frame.XDirection(), y = frame.YDirection();
        const double u0 = surface.FirstUParameter(), u1 = surface.LastUParameter();
        if (!std::isfinite(u0) || !std::isfinite(u1)) return normals;
        auto append = [&](double u) {
            normals.push_back({sign * (x.X() * std::cos(u) + y.X() * std::sin(u)),
                               sign * (x.Y() * std::cos(u) + y.Y() * std::sin(u)),
                               sign * (x.Z() * std::cos(u) + y.Z() * std::sin(u))});
        };
        // Intermediate directions give the arc diagnostic; extrema make the
        // coordinate-sign proof exact even for rotated cylinders.
        for (int i = 0; i <= 64; ++i) append(u0 + (u1 - u0) * i / 64.0);
        const double pi = std::acos(-1.0);
        for (int axis = 1; axis <= 3; ++axis) {
            const double u = std::atan2(y.Coord(axis), x.Coord(axis));
            for (int k = static_cast<int>(std::floor((u0 - u) / pi));
                 k <= static_cast<int>(std::ceil((u1 - u) / pi)); ++k)
                if (u + k * pi >= u0 && u + k * pi <= u1) append(u + k * pi);
        }
    }
    return normals;
}

// 1 = retain complete analytic normal envelopes, 0 = provably cannot oppose
// within the declared gap, -1 = unsupported surface family. A radial cut face
// has |n_plane . n_pin| <= (axis-to-plane distance + gap) / radius.
int cad_face_opposition(const TopoDS_Face& a, const TopoDS_Face& b, double gap) {
    BRepAdaptor_Surface sa(a), sb(b);
    // Outward sign of each face's frame-positive normal (plane Z / cylinder radial):
    // REVERSED orientation AND a left-handed frame (revolve end faces) each flip it.
    auto frame_sign = [](const TopoDS_Face& f, const BRepAdaptor_Surface& s) {
        if (s.GetType() == GeomAbs_Plane)
            return chudware::geom::surface_outward_sign(f, s.Plane().Position());
        if (s.GetType() == GeomAbs_Cylinder)
            return chudware::geom::surface_outward_sign(f, s.Cylinder().Position());
        return f.Orientation() == TopAbs_REVERSED ? -1.0 : 1.0;
    };
    const double orientation = frame_sign(a, sa) * frame_sign(b, sb);
    if (sa.GetType() == GeomAbs_Plane && sb.GetType() == GeomAbs_Plane)
        return orientation * sa.Plane().Axis().Direction().Dot(sb.Plane().Axis().Direction())
                       <= -0.35 ? 1 : 0;
    if (sa.GetType() == GeomAbs_Cylinder && sb.GetType() == GeomAbs_Cylinder) {
        const auto ca = sa.Cylinder(), cb = sb.Cylinder();
        if (std::abs(ca.Axis().Direction().Dot(cb.Axis().Direction())) > 1.0 - 1e-10 &&
            gp_Lin(ca.Axis()).Distance(cb.Location()) < 1e-6)
            return orientation < 0.0 ? 1 : 0;
        return 1; // both complete analytic normal envelopes are conservative
    }
    if (sa.GetType() == GeomAbs_Plane && sb.GetType() == GeomAbs_Cylinder)
        return cad_face_opposition(b, a, gap);
    if (sa.GetType() == GeomAbs_Cylinder && sb.GetType() == GeomAbs_Plane) {
        const auto cylinder = sa.Cylinder();
        const auto plane = sb.Plane();
        const double axial = std::abs(cylinder.Axis().Direction().Dot(plane.Axis().Direction()));
        if (axial > 1.0 - 1e-10) return 0;
        if (axial < 1e-10) {
            const double axis_offset = gp_Vec(plane.Location(), cylinder.Location()).Dot(
                gp_Vec(plane.Axis().Direction()));
            // Every cylinder point within gap of the plane has this bounded
            // normal dot product, independent of trimming or tessellation.
            const double minimum_dot = (-orientation * axis_offset - gap) / cylinder.Radius();
            if (minimum_dot > -0.35) return 0;
        }
        return 1; // cannot exclude this pair; retain the WHOLE face envelope
    }
    return -1;
}

json cad_contact_preflight(const json& study) {
    if (!study.contains("step_path") || !study["step_path"].is_string() ||
        !declares_body_interfaces(study)) return nullptr;
    const bool enabled = study.contains("contact") && study["contact"].is_object() &&
                         study["contact"].value("enabled", true);
    if (!enabled && !study.contains("interfaces")) return nullptr;
    // Bolts and welds hold what contact alone cannot.
    if (study.contains("bolts") || study.contains("welds")) return nullptr;
    ContactFrictionInput friction;
    std::string friction_error;
    if (enabled && !contact_friction_input(study, friction, friction_error))
        return json{{"ok", false}, {"error", friction_error}};
    if (enabled && friction.any()) return nullptr;  // so does friction; the solve checks it
    ContactCandidateOptions options;
    std::string error;
    if (!contact_interface_policy(study, enabled, options, error))
        return json{{"ok", false}, {"error", error}};
    if (enabled) options.max_gap_mm = contact_max_gap_mm(study);
    const auto start = std::chrono::steady_clock::now();
    report_progress("contact.geometry_preflight", 0);
    auto refusal = [&](json packet) {
        packet["ok"] = false;
        packet["elapsed_s"] = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start).count();
        packet["n_elems"] = 0;
        packet["n_nodes"] = 0;
        packet["mesh_quality"] = detail::mesh_quality_json({}, 0, 0,
            mesh_order_of(study) == 2 ? 10 : 4);
        packet["provenance"] = detail::provenance_json("chudware/fea_contact_preflight");
        packet["provenance"]["governor"] = {
            {"mode", "not_started"}, {"estimated_elems", 0}, {"estimate_gb", 0},
            {"probes", json::array()}, {"reason", "geometry_preflight_refused_before_fill"}};
        report_progress("contact.geometry_refused", 0);
        return packet;
    };
    try {
        const TopoDS_Shape shape = read_geometry(study["step_path"]);
        if (shape.IsNull()) return nullptr; // mesh entry reports geometry read errors
        std::vector<std::vector<CadPreflightFace>> bodies;
        std::vector<Bnd_Box> body_bounds;
        std::vector<double> samples;
        std::vector<int> sample_body, sample_face;
        std::vector<gp_Vec> sample_normal;
        int face_index = 0;
        for (TopExp_Explorer solid(shape, TopAbs_SOLID); solid.More(); solid.Next()) {
            const int body = static_cast<int>(bodies.size());
            bodies.emplace_back();
            body_bounds.emplace_back();
            BRepBndLib::Add(solid.Current(), body_bounds.back());
            for (TopExp_Explorer it(solid.Current(), TopAbs_FACE); it.More(); it.Next()) {
                CadPreflightFace face;
                face.face = TopoDS::Face(it.Current());
                BRepBndLib::Add(face.face, face.box);
                face.box.Enlarge(options.max_gap_mm);
                face.normals = cad_face_normal_envelope(face.face);
                BRepAdaptor_Surface surface(face.face);
                const double u0 = surface.FirstUParameter(), u1 = surface.LastUParameter();
                const double v0 = surface.FirstVParameter(), v1 = surface.LastVParameter();
                if (std::isfinite(u0) && std::isfinite(u1) &&
                    std::isfinite(v0) && std::isfinite(v1)) {
                    const int nu = surface.GetType() == GeomAbs_Cylinder ? 64 : 8;
                    for (int i = 0; i <= nu; ++i) for (int j = 0; j <= 8; ++j) {
                        const double u = u0 + (u1 - u0) * i / nu;
                        const double v = v0 + (v1 - v0) * j / 8.0;
                        BRepClass_FaceClassifier classifier(face.face, gp_Pnt2d(u, v), 1e-7);
                        if (classifier.State() != TopAbs_IN && classifier.State() != TopAbs_ON) continue;
                        gp_Pnt p;
                        gp_Vec du, dv;
                        surface.D1(u, v, p, du, dv);
                        samples.insert(samples.end(), {p.X(), p.Y(), p.Z()});
                        sample_body.push_back(body);
                        sample_face.push_back(face_index);
                        sample_normal.push_back(du.Crossed(dv));
                    }
                }
                bodies.back().push_back(std::move(face));
                ++face_index;
            }
        }
        const int count = static_cast<int>(bodies.size());
        if (count < 2) return nullptr;
        auto kind = [&](int a, int b) {
            for (const auto& pair : options.bonded_pairs)
                if (std::min(pair[0], pair[1]) == a + 1 && std::max(pair[0], pair[1]) == b + 1)
                    return InterfaceKind::Bonded;
            for (const auto& pair : options.contact_pairs)
                if (std::min(pair[0], pair[1]) == a + 1 && std::max(pair[0], pair[1]) == b + 1)
                    return InterfaceKind::Contact;
            return options.default_interface;
        };
        std::set<std::pair<int, int>> declared;
        for (const auto* pairs : {&options.bonded_pairs, &options.contact_pairs})
            for (const auto& pair : *pairs)
                if (pair[0] < 1 || pair[1] < 1 || pair[0] > count || pair[1] > count ||
                    pair[0] == pair[1] ||
                    !declared.emplace(std::min(pair[0], pair[1]), std::max(pair[0], pair[1])).second)
                    return refusal({{"error", "fea_static: invalid or duplicate interface body pair " +
                                              json(pair).dump()}});
        std::vector<ContactCandidateSet> support(count);
        std::vector<bool> unknown(count, false), bonded(count, false), fixed(count, false);
        std::vector<std::pair<int, int>> contact_pairs;
        json interfaces{{"bonded", json::array()}, {"contact", json::array()},
                        {"unmatched", json::array()}};
        for (int body = 0; body < count; ++body) {
            support[body].n_components = count;
            for (int i = 0; i < count; ++i) support[body].component.push_back(i);
        }
        report_progress("contact.interface_classification", 0);
        for (int a = 0; a < count; ++a) for (int b = a + 1; b < count; ++b) {
            const auto mode = kind(a, b);
            if (mode == InterfaceKind::Free) continue;
            bool found = false;
            const double gap = mode == InterfaceKind::Bonded && options.bond_gap_mm >= 0.0
                                   ? options.bond_gap_mm : options.max_gap_mm;
            for (const auto& fa : bodies[a]) for (const auto& fb : bodies[b]) {
                if (fa.box.IsOut(fb.box)) continue;
                const int opposition = cad_face_opposition(fa.face, fb.face, gap);
                if (opposition == 0) continue;
                BRepExtrema_DistShapeShape distance(fa.face, fb.face, Extrema_ExtFlag_MIN);
                if (!distance.IsDone()) { unknown[a] = unknown[b] = true; continue; }
                if (distance.Value() > gap + 1e-7) continue;
                found = true;
                if (mode == InterfaceKind::Bonded) continue;
                if (opposition < 0 || fa.normals.empty() || fb.normals.empty()) {
                    if (std::getenv("CHUDWARE_FEA_PROFILE")) {
                        BRepAdaptor_Surface sa(fa.face), sb(fb.face);
                        std::fprintf(stderr, "[fea preflight] unresolved faces bodies %d/%d types %d/%d gap %.9g\n",
                                     a + 1, b + 1, int(sa.GetType()), int(sb.GetType()), distance.Value());
                        std::fflush(stderr);
                    }
                    unknown[a] = unknown[b] = true;
                    continue;
                }
                auto append = [&](int target, int partner, const CadPreflightFace& face) {
                    for (const auto& normal : face.normals) {
                        ContactSpring spring{};
                        spring.a = partner;
                        spring.b = target;
                        spring.group = a * count + b;
                        spring.normal = normal;
                        support[target].springs.push_back(spring);
                    }
                };
                append(a, b, fb);
                append(b, a, fa);
            }
            const auto pair = json::array({a + 1, b + 1});
            if (!found) { interfaces["unmatched"].push_back(pair); continue; }
            if (mode == InterfaceKind::Bonded) {
                bonded[a] = bonded[b] = true;
                interfaces["bonded"].push_back(pair);
            } else {
                contact_pairs.emplace_back(a, b);
                interfaces["contact"].push_back(pair);
            }
        }
        report_progress("contact.selector_preflight", 0);
        // A face that only shares an edge with the selected one lies within its tolerance
        // there. It is selected when it faces the same way and more than a line of it matches.
        auto selected_bodies = [&](auto&& self, const json& selector) -> std::set<int> {
            std::set<int> selected;
            if (selector.contains("facesets")) {
                for (const auto& child : selector["facesets"]) {
                    const auto child_bodies = self(self, child);
                    selected.insert(child_bodies.begin(), child_bodies.end());
                }
                return selected;
            }
            FacesetSurface curved;
            FacesetPlane plane;
            const bool has_surface = faceset_surface(selector, curved);
            const bool has_plane = !has_surface && faceset_plane(selector, plane);
            std::map<int, std::vector<int>> by_face;
            for (int node : faceset_membership(selector, samples)) {
                const double* p = &samples[static_cast<std::size_t>(node) * 3];
                double want[3] = {plane.normal[0], plane.normal[1], plane.normal[2]};
                if (has_surface && !faceset_surface_normal(curved, p, want)) continue;
                const gp_Vec& n = sample_normal[node];
                if ((has_surface || has_plane) &&
                    std::abs(n.X() * want[0] + n.Y() * want[1] + n.Z() * want[2]) <
                        0.5 * n.Magnitude()) continue;
                by_face[sample_face[node]].push_back(node);
            }
            const auto point = [&](int node) {
                const double* p = &samples[static_cast<std::size_t>(node) * 3];
                return gp_Pnt(p[0], p[1], p[2]);
            };
            for (const auto& [face, nodes] : by_face) {
                gp_Vec line;
                double width = 0.0;
                for (int node : nodes) {
                    const gp_Vec to(point(nodes.front()), point(node));
                    if (to.Magnitude() > line.Magnitude()) line = to;
                }
                for (int node : nodes)
                    width = std::max(width, line.Crossed(gp_Vec(point(nodes.front()), point(node)))
                                                .Magnitude());
                if (width > 1e-6 * line.SquareMagnitude() && width > 1e-9)
                    selected.insert(sample_body[nodes.front()]);
            }
            return selected;
        };
        // The samples above can PROVE a selector spans two bodies, but cannot
        // prove absence on a small unsampled patch. Use a conservative bounding
        // envelope for fixture exclusion and unique load-body attribution.
        auto possible_bodies = [&](auto&& self, const json& selector) -> std::set<int> {
            std::set<int> possible;
            if (selector.contains("facesets")) {
                for (const auto& child : selector["facesets"]) {
                    const auto child_bodies = self(self, child);
                    possible.insert(child_bodies.begin(), child_bodies.end());
                }
                return possible;
            }
            const auto cloud = faceset_sample_local(selector.value("points", json::array()));
            const double tol = selector.value("tol_mm", 1.0);
            std::array<double, 3> normal{};
            double perpendicular = 0.0;
            const bool planar = faceset_normal_local(selector, normal, perpendicular);
            for (int body = 0; body < count; ++body) {
                if (body_bounds[body].IsVoid()) continue;
                const auto lo = body_bounds[body].CornerMin(), hi = body_bounds[body].CornerMax();
                if (planar && cloud.size() >= 3) {
                    double minimum = 0.0, maximum = 0.0;
                    for (int axis = 0; axis < 3; ++axis) {
                        const double a = normal[axis] * (lo.Coord(axis + 1) - cloud[axis]);
                        const double b = normal[axis] * (hi.Coord(axis + 1) - cloud[axis]);
                        minimum += std::min(a, b);
                        maximum += std::max(a, b);
                    }
                    if (minimum > perpendicular || maximum < -perpendicular) continue;
                }
                for (std::size_t p = 0; p + 2 < cloud.size(); p += 3) {
                    double distance2 = 0.0;
                    for (int axis = 0; axis < 3; ++axis) {
                        const double distance = cloud[p + axis] -
                            std::clamp(cloud[p + axis], lo.Coord(axis + 1), hi.Coord(axis + 1));
                        distance2 += distance * distance;
                    }
                    if (distance2 <= tol * tol) { possible.insert(body); break; }
                }
            }
            return possible;
        };
        auto span = [&](const std::set<int>& selected, const std::string& label,
                        const char* type) -> json {
            for (const auto& [a, b] : contact_pairs)
                if (selected.count(a) && selected.count(b))
                    return refusal({{"error", "fea_static: " + std::string(type) + " " +
                                              label + " spans contact bodies " +
                                              std::to_string(a + 1) + " and " + std::to_string(b + 1)},
                        {"selection_spans_contact", {{"kind", type}, {"selector", label},
                            {"bodies", {a + 1, b + 1}}, {"source", "cad_boundary_samples"}}}});
            return nullptr;
        };
        if (study.contains("fixtures")) for (std::size_t i = 0; i < study["fixtures"].size(); ++i) {
            const auto& fixture = study["fixtures"][i];
            const auto selected = selected_bodies(selected_bodies, fixture);
            if (selected.empty()) return nullptr;
            if (auto out = span(selected, selector_label(fixture, i), "fixture"); !out.is_null())
                return out;
            for (int body : possible_bodies(possible_bodies, fixture)) fixed[body] = true;
        }
        std::vector<std::array<double, 3>> loads(count);
        if (study.contains("loads")) for (std::size_t i = 0; i < study["loads"].size(); ++i) {
            const auto& load = study["loads"][i];
            const auto& faces = load.value("faces", json::object());
            const auto selected = possible_bodies(possible_bodies, faces);
            if (auto out = span(selected_bodies(selected_bodies, faces), selector_label(faces, i), "load"); !out.is_null())
                return out;
            if (selected.size() != 1 || load.value("type", "force") != "force" || remote_force(load) ||
                !load.contains("vector") || !load["vector"].is_array() || load["vector"].size() != 3) {
                // A pressure resultant or ambiguous body attribution needs the
                // existing boundary quadrature. Never guess a force for the proof.
                if (selected.empty()) std::fill(unknown.begin(), unknown.end(), true);
                else for (int body : selected) unknown[body] = true;
                continue;
            }
            for (int axis = 0; axis < 3; ++axis)
                loads[*selected.begin()][axis] += load["vector"][axis].get<double>();
        }
        // What weight, rotation and heat do to each body is only known with its mesh.
        BodyLoads body;
        if (!read_body_loads(study, body).empty() || body.any() || has_heat_load(study)) std::fill(unknown.begin(), unknown.end(), true);
        report_progress("contact.normal_cone_preflight", 0);
        for (int body = 0; body < count; ++body) {
            if (std::getenv("CHUDWARE_FEA_PROFILE")) {
                std::fprintf(stderr, "[fea preflight] body %d fixed=%d bonded=%d unknown=%d normals=%zu load=[%g,%g,%g]\n",
                             body + 1, int(fixed[body]), int(bonded[body]), int(unknown[body]),
                             support[body].springs.size(), loads[body][0], loads[body][1], loads[body][2]);
                std::fflush(stderr);
            }
            if (fixed[body] || bonded[body] || unknown[body]) continue;
            const auto cone = fea_contact_support_cone(support[body], body, loads[body]);
            if (!cone.excludes_load) continue;
            json pair = json::array();
            if (cone.group >= 0) pair = {cone.group / count + 1, cone.group % count + 1};
            const std::string axis(1, "XYZ"[cone.separating_axis]);
            std::string reason = "contact pair " + pair.dump() +
                " cannot carry the applied resultant: all admissible CAD contact normals share sign in " +
                axis + "; no equilibrium without friction or an opposing bearing surface. "
                "Refining the clearance cannot supply the missing reaction";
            if (std::abs(cone.load_direction[cone.separating_axis]) > 0.99)
                reason = "contact separated: " + reason;
            return refusal({{"error", reason}, {"contact", {
                {"enabled", true}, {"interfaces", interfaces}, {"contact_pressure_reliable", false},
                {"resolution", {{"resolved", false}, {"reason", reason},
                                {"required_interface_size_mm", 0}}},
                {"load_path_refusal", {
                    {"criterion", "normal_cone_excludes_load"}, {"bodies", pair},
                    {"axis", axis}, {"supported_arc_deg", cone.supported_arc_deg},
                    {"normal_range", {{"min", cone.normal_min}, {"max", cone.normal_max}}},
                    {"load_direction", cone.load_direction},
                    {"normal_population", "whole_cad_candidate_face_superset"},
                    {"normal_source", "cad_analytic_face_extrema"}}}}}});
        }
    } catch (const Standard_Failure&) {
        // CAD proof unavailable; normal meshing retains its diagnostic/error path.
    }
    report_progress("contact.geometry_preflight_complete", 0);
    return nullptr;
}

// Rank of the six rigid-body modes (3 translations, 3 rotations about the centroid
// of the referenced nodes, coordinates scaled by the bounding-box diagonal)
// restricted to the fixed DOFs: 6 means no rigid motion survives the constraints.
// Pivoted elimination of the 6x6 Gram matrix with a trace-relative tolerance, so a
// collinear or single-point support (an exact zero rotation) reads rank-deficient.
int rigid_body_rank_points(const std::vector<double>& points,
                           const std::vector<std::uint8_t>& referenced,
                           const std::vector<std::uint8_t>& fixed_dof) {
    const std::size_t n = points.size() / 3;
    double lo[3] = {std::numeric_limits<double>::infinity(),
                    std::numeric_limits<double>::infinity(),
                    std::numeric_limits<double>::infinity()};
    double hi[3] = {-lo[0], -lo[1], -lo[2]};
    double centroid[3] = {0.0, 0.0, 0.0};
    std::size_t count = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!referenced[i]) continue;
        for (int c = 0; c < 3; ++c) {
            const double x = points[i * 3 + c];
            centroid[c] += x;
            lo[c] = std::min(lo[c], x);
            hi[c] = std::max(hi[c], x);
        }
        ++count;
    }
    if (count == 0) return 0;
    for (double& c : centroid) c /= static_cast<double>(count);
    double scale = std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) +
                             (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                             (hi[2] - lo[2]) * (hi[2] - lo[2]));
    if (!(scale > 0.0) || !std::isfinite(scale)) scale = 1.0;
    double gram[6][6] = {};
    for (std::size_t i = 0; i < n; ++i) {
        for (int d = 0; d < 3; ++d) {
            if (!fixed_dof[i * 3 + static_cast<std::size_t>(d)]) continue;
            double x[3];
            for (int c = 0; c < 3; ++c) x[c] = (points[i * 3 + c] - centroid[c]) / scale;
            // Component d of each mode: translations e_d, rotations (e_a × x)_d.
            double row[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
            row[d] = 1.0;
            if (d == 0) { row[4] = x[2]; row[5] = -x[1]; }
            if (d == 1) { row[3] = -x[2]; row[5] = x[0]; }
            if (d == 2) { row[3] = x[1]; row[4] = -x[0]; }
            for (int a = 0; a < 6; ++a)
                for (int b = 0; b < 6; ++b) gram[a][b] += row[a] * row[b];
        }
    }
    double trace = 0.0;
    for (int a = 0; a < 6; ++a) trace += gram[a][a];
    if (!(trace > 0.0)) return 0;
    const double tol = 1e-10 * trace;
    bool used[6] = {false, false, false, false, false, false};
    int rank = 0;
    for (int step = 0; step < 6; ++step) {
        int pivot_index = -1;
        double best = tol;
        for (int a = 0; a < 6; ++a)
            if (!used[a] && gram[a][a] > best) {
                best = gram[a][a];
                pivot_index = a;
            }
        if (pivot_index < 0) break;
        used[pivot_index] = true;
        ++rank;
        const double pivot = gram[pivot_index][pivot_index];
        for (int a = 0; a < 6; ++a) {
            if (used[a]) continue;
            for (int b = 0; b < 6; ++b)
                if (!used[b])
                    gram[a][b] -= gram[a][pivot_index] * gram[pivot_index][b] / pivot;
        }
    }
    return rank;
}

// Which of x, y and z a fixture holds: all, or only its `dofs`. Returns what is wrong with those, or "".
std::string held_axes(const json& fixture, std::array<bool, 3>& held) {
    held = {true, true, true};
    if (!fixture.contains("dofs")) return "";
    const json& dofs = fixture["dofs"];
    if (!dofs.is_array() || dofs.empty() || dofs.size() > 3) return " dofs must be a non-empty subset of [0,1,2]";
    held = {false, false, false};
    for (const auto& dof : dofs) {
        const long long d = dof.is_number_integer() ? dof.get<long long>() : -1;
        if (d < 0 || d > 2 || held[static_cast<std::size_t>(d)])
            return " dofs must list distinct integers 0 (x), 1 (y), 2 (z)";
        held[static_cast<std::size_t>(d)] = true;
    }
    return "";
}

// How stiff a support is that gives way (`stiffness_n_mm`), N/mm along x, y and z. Returns what is wrong with it, or "".
std::string soft_stiffness(const json& fixture, const std::array<bool, 3>& held, std::array<double, 3>& k) {
    const json& given = fixture["stiffness_n_mm"];
    const bool each = given.is_array() && given.size() == 3;
    for (std::size_t d = 0; d < 3; ++d) {
        const json& one = each ? given[d] : given;
        k[d] = !held[d] ? 0.0 : one.is_number() ? one.get<double>() : -1.0;
        if (held[d] && !(k[d] > 0.0 && std::isfinite(k[d])))
            return " stiffness_n_mm must be above 0: one number, or three for x, y and z";
    }
    return "";
}

// The supports of a study of shapes (frequencies, buckling).
struct Supports {
    std::vector<int> fixed_nodes;  // held in every direction, sorted
    std::vector<int> roller_dofs;  // 3 * node + axis, held in that direction only, sorted
    std::vector<std::vector<int>> fixtures;  // the nodes of each
    std::vector<SoftSupport> soft;  // those that give way
    int left_free = 0;             // of the six rigid motions, when rollers leave some
    bool mirror = false;           // one holds a flat face across itself, as a cut through a symmetric part would
    std::string error;
    bool none() const { return fixed_nodes.empty() && roller_dofs.empty() && soft.empty(); }
};
constexpr const char* kMirrorWarning =
    "symmetry_plane: a support holds a flat face only across itself. If that is a cut through a symmetric part, the shapes "
    "in which its halves move unevenly are missing here, perhaps the lowest one too. Solve the whole part then.";

// `may_slide`: supports that leave a rigid motion are no error.
Supports resolve_supports(const json& fixtures, const std::vector<double>& points, const std::vector<int>& tets,
                          int nodes_per_elem, bool may_slide = false) {
    Supports out;
    if (!fixtures.is_array()) return out;
    const std::size_t n = points.size() / 3;
    std::vector<std::uint8_t> held(n * 3, 0), full(n, 0), used(n, 0), stops(n * 3, 0);
    for (std::size_t i = 0; i < fixtures.size(); ++i) {
        std::array<bool, 3> axes;
        out.error = "fixture " + std::to_string(i + 1);
        if (const std::string bad = held_axes(fixtures[i], axes); !bad.empty()) {
            out.error += bad;
            return out;
        }
        const std::vector<int> nodes = boundary_faceset_membership(fixtures[i], points, tets, nodes_per_elem);
        if (nodes.empty()) {
            out.error += " resolved to 0 mesh nodes";
            return out;
        }
        out.fixtures.push_back(nodes);
        const int count = axes[0] + axes[1] + axes[2];
        if (fixtures[i].contains("stiffness_n_mm")) {
            SoftSupport soft{static_cast<int>(i), nodes, {}};
            if (const std::string bad = soft_stiffness(fixtures[i], axes, soft.k); !bad.empty()) {
                out.error += bad;
                return out;
            }
            for (const int node : nodes)
                for (std::size_t d = 0; d < 3; ++d) stops[static_cast<std::size_t>(node) * 3 + d] |= axes[d];
            out.soft.push_back(std::move(soft));
            continue;
        }
        for (std::size_t d = 0; d < 3; ++d) {
            if (!axes[d]) continue;
            double low = std::numeric_limits<double>::infinity(), high = -low;
            for (const int node : nodes) {
                const std::size_t at = static_cast<std::size_t>(node) * 3 + d;
                held[at] = 1;
                if (count == 3) full[static_cast<std::size_t>(node)] = 1;
                low = std::min(low, points[at]);
                high = std::max(high, points[at]);
            }
            out.mirror = out.mirror || (count == 1 && high - low < 1e-6 * (1.0 + std::abs(high)));
        }
    }
    out.error.clear();
    for (std::size_t i = 0; i < n; ++i) {
        if (full[i]) out.fixed_nodes.push_back(static_cast<int>(i));
        else
            for (std::size_t d = 0; d < 3; ++d)
                if (held[3 * i + d]) out.roller_dofs.push_back(static_cast<int>(3 * i + d));
    }
    if (out.roller_dofs.empty() && out.soft.empty()) return out;
    for (const int node : tets) used[static_cast<std::size_t>(node)] = 1;
    for (std::size_t d = 0; d < held.size(); ++d) stops[d] |= held[d];
    out.left_free = 6 - rigid_body_rank_points(points, used, stops);
    if (out.left_free > 0 && (!may_slide || !out.soft.empty()))
        out.error = "the fixtures leave " + std::to_string(out.left_free) +
                    " of 6 rigid-body modes free: supports that hold one direction (dofs) let the part slide or rotate "
                    "without strain. Hold more axes or fix a face";
    return out;
}

bool valid_fea_material(const json& m) {
    if (!m.is_object() || !m.contains("E_mpa") || !m["E_mpa"].is_number() ||
        !m.contains("nu") || !m["nu"].is_number()) return false;
    const double E = m["E_mpa"].get<double>(), nu = m["nu"].get<double>();
    if (!std::isfinite(E) || E <= 0 || !std::isfinite(nu) || nu <= -1 || nu >= 0.5)
        return false;
    for (const char* key : {"yield_mpa", "density", "density_g_cm3"})
        if (m.contains(key) && (!m[key].is_number() ||
            !std::isfinite(m[key].get<double>()) || m[key].get<double>() <= 0))
            return false;
    return true;
}

// The solver asks every material for a yield strength, also where nothing is judged against it.
// For one without, the elastic solve gets this number and the result no safety factor
// (missing_yield).
double yield_for_solve(const json& m) { return m.value("yield_mpa", 250.0); }

// Why a study with this material can give no safety factor, or "".
std::string missing_yield(const json& material) {
    std::string bodies;
    // A material with directions is judged by itself, in `directional`.
    const char* kByDirection = "One number does not hold for a material that is stronger in some directions. See the factor along each direction";
    if (!material.contains("per_body"))
        return is_directional(material) ? kByDirection : material.contains("yield_mpa") ? "" : "Not known: the material has no yield strength (yield_mpa)";
    bool ordinary = material.contains("default") && !is_directional(material["default"]);
    for (const auto& m : material["per_body"]) ordinary = ordinary || !is_directional(m);
    if (!ordinary) return kByDirection;
    for (auto it = material["per_body"].begin(); it != material["per_body"].end(); ++it)
        if (!it.value().contains("yield_mpa") && !is_directional(it.value())) bodies += (bodies.empty() ? "" : ", ") + it.key();
    if (!bodies.empty()) return "Not known: the material of body " + bodies + " has no yield strength (yield_mpa)";
    if (material.contains("default") && !material["default"].contains("yield_mpa") && !is_directional(material["default"]))
        return "Not known: the default material has no yield strength (yield_mpa)";
    return "";
}

double fea_density(const json& m) { return m.value("density_g_cm3", m.value("density", 0.0)); }

// NaN when not given.
double fea_expansion(const json& m) {
    return m.contains("alpha_per_k") && m["alpha_per_k"].is_number() ? m["alpha_per_k"].get<double>()
                                                                     : std::numeric_limits<double>::quiet_NaN();
}

constexpr const char* kOneSolid =
    "a material that is stiffer in some directions (E1_mpa and so on) works in static, frequency and vibration studies with parts that are bonded";

// The solver's form of a material, of either kind. `error` says what is wrong with one that has directions.
FeaMaterial solver_material(const json& m, std::string& error) {
    if (!is_directional(m)) return {m["E_mpa"].get<double>(), m["nu"].get<double>(), yield_for_solve(m), fea_density(m), fea_expansion(m)};
    DirectionalMaterial read = read_directional(m);
    error = std::move(read.error);
    FeaMaterial out{read.largest_modulus_mpa, 0.0, yield_for_solve(m), fea_density(m)};
    out.stiffness_mpa = std::move(read.stiffness_mpa);
    return out;
}

// What is wrong with a material {per_body: {"1": {...}}, default?: {...}}, or "".
std::string per_body_input_error(const json& input) {
    const auto& entries = input["per_body"];
    if (!entries.is_object() || (entries.empty() && !input.contains("default")))
        return "material.per_body must be an ordinal map with assignments or a default";
    for (auto it = entries.begin(); it != entries.end(); ++it)
        if (it.key().empty() || it.key()[0] == '0' ||
            it.key().find_first_not_of("0123456789") != std::string::npos ||
            !(valid_fea_material(it.value()) || is_directional(it.value())))
            return "invalid material for body ordinal '" + it.key() + "'";
        else if (const auto why = materials::isotropic_refusal(it.value()); !why.empty())
            return why;
    const auto yields = [](const json& m) {
        const json law = m.is_object() ? m.value("plasticity", json()) : json();
        return law.is_object() && law.value("enabled", json(true)) != json(false);
    };
    if (yields(input.value("default", json())) || std::any_of(entries.begin(), entries.end(), yields))
        return "yielding is switched on for the whole study: put plasticity in material, not in the material of a body";
    return "";
}

// The mesh body a node belongs to; bodies.size() when it is in none.
size_t body_index_of(const detail::MeshQualityFacts& mesh, int node) {
    const auto& bodies = mesh.bodies;
    auto it = std::upper_bound(bodies.begin(), bodies.end(), node,
        [](int n, const chudware::sim::MeshOut::Body& b) { return n < b.node_begin; });
    if (it == bodies.begin()) return bodies.size();
    --it;
    return node < it->node_end ? static_cast<size_t>(it - bodies.begin()) : bodies.size();
}

// The bodies whose material is stiffer in some directions, with their strengths.
std::vector<chudware::sim::DirectionalBody> directional_bodies(const json& material, const detail::MeshQualityFacts& mesh, std::size_t nodes) {
    std::vector<chudware::sim::DirectionalBody> out;
    const auto add = [&](std::string name, const json& own, int begin, int end) {
        if (!is_directional(own)) return;
        const auto read = chudware::sim::read_directional(own);
        out.push_back({std::move(name), begin, end, read.axes, read.strength_mpa});
    };
    if (!material.contains("per_body")) {
        add("the part", material, 0, static_cast<int>(nodes));
        return out;
    }
    for (const auto& body : mesh.bodies) {
        const std::string ordinal = body.source_ordinals.empty() ? "?" : std::to_string(body.source_ordinals.front());
        const json& entries = material["per_body"];
        add("body " + ordinal, entries.contains(ordinal) ? entries[ordinal] : material.value("default", json()), body.node_begin, body.node_end);
    }
    return out;
}

// The thin facings of sandwich panels among the bodies, to be judged with them.
std::vector<chudware::sim::DirectionalBody> sandwich_facings(const json& material, const detail::MeshQualityFacts& mesh, const std::vector<double>& points,
                                                             const std::vector<int>& tets) {
    if (!material.contains("per_body")) return {};
    std::vector<chudware::sim::SandwichPart> parts;
    for (const auto& body : mesh.bodies) {
        const std::string ordinal = body.source_ordinals.empty() ? "?" : std::to_string(body.source_ordinals.front());
        const json& entries = material["per_body"];
        const json own = entries.contains(ordinal) ? entries[ordinal] : material.value("default", json());
        std::string error;
        const FeaMaterial m = solver_material(own, error);
        chudware::sim::SandwichPart part{"body " + ordinal, body.node_begin, body.node_end};
        if (m.stiffness_mpa) {
            part.stiffness = *m.stiffness_mpa;
            part.first = chudware::sim::read_directional(own).axes.row(0).transpose();
        } else {
            const double shear = m.E_mpa / (2 * (1 + m.nu)), side = m.E_mpa * m.nu / ((1 + m.nu) * (1 - 2 * m.nu));
            for (std::size_t i = 0; i < 6; ++i) part.stiffness[7 * i] = i < 3 ? side + 2 * shear : shear;
            for (const std::size_t at : {1u, 2u, 6u, 8u, 12u, 13u}) part.stiffness[at] = side;
        }
        parts.push_back(std::move(part));
    }
    return chudware::sim::wrinkling_facings(parts, points, tets);
}

// The warning about those of them that have no strength, or "". `where` is the block with their stresses.
std::string without_strengths(const std::vector<chudware::sim::DirectionalBody>& bodies, const char* where) {
    std::string names;
    for (const auto& body : bodies)
        if (std::none_of(body.strength_mpa.begin(), body.strength_mpa.end(), [](double s) { return s > 0.0; }))
            names += (names.empty() ? "" : ", ") + body.name;
    if (names.empty()) return "";
    return "direction_not_judged: no safety factor counts the stress of " + names +
           ", because a material with directions is not equally strong in all of them. Give its strength_mpa, for a honeycomb core "
           "the shear strengths along (13) and across the ribbon (23), or compare the stresses in " + where + " with them.";
}

// Give every element and mesh body its own material from a per_body block that
// per_body_input_error accepted. `packet` records what each ordinal got. Returns the
// problem, or "".
std::string assign_body_materials(const json& input, const detail::MeshQualityFacts& mesh,
                                  const std::vector<int>& tets, int nodes_per_elem,
                                  FeaMaterials& table, std::vector<uint16_t>& body_material,
                                  json& packet) {
    if (mesh.bodies.empty()) return "per_body material requires mesh body ordinal ranges";
    const auto& entries = input["per_body"];
    std::set<std::string> ordinals;
    for (const auto& body : mesh.bodies)
        for (int ordinal : body.source_ordinals) ordinals.insert(std::to_string(ordinal));
    for (auto it = entries.begin(); it != entries.end(); ++it)
        if (!ordinals.count(it.key()))
            return "material body ordinal " + it.key() + " is not in the mesh";
    packet["per_body"] = json::object();
    std::string wrong;
    auto register_material = [&](const json& m) -> uint16_t {
        const FeaMaterial value = solver_material(m, wrong);
        for (size_t i = 0; i < table.materials.size(); ++i) {
            const auto& v = table.materials[i];
            if (v.E_mpa == value.E_mpa && v.nu == value.nu && v.yield_mpa == value.yield_mpa &&
                v.density_g_cm3 == value.density_g_cm3 &&
                !v.stiffness_mpa == !value.stiffness_mpa && (!v.stiffness_mpa || *v.stiffness_mpa == *value.stiffness_mpa) &&
                (v.alpha_per_k == value.alpha_per_k || (std::isnan(v.alpha_per_k) && std::isnan(value.alpha_per_k))))
                return static_cast<uint16_t>(i);
        }
        table.materials.push_back(value);
        return static_cast<uint16_t>(table.materials.size() - 1);
    };
    for (const auto& body : mesh.bodies) {
        int first_id = -1;
        for (int ordinal : body.source_ordinals) {
            const std::string key = std::to_string(ordinal);
            if (!entries.contains(key) && !input.contains("default"))
                return "no material or default for body ordinal " + key;
            json m = entries.contains(key) ? entries[key] : input["default"];
            if (table.materials.size() >= 65535) return "too many distinct body materials";
            const uint16_t id = register_material(m);
            if (!wrong.empty()) return "body " + key + ": " + wrong;
            if (first_id >= 0 && id != first_id)
                return "bodies " + json(body.source_ordinals).dump() + " touch and have different materials, so say how they are "
                       "joined: interfaces {\"default\": \"bonded\"} glues them";
            first_id = id;
            m["material_id"] = id;
            packet["per_body"][key] = std::move(m);
        }
        if (first_id < 0) return "meshed body has no source ordinal";
        body_material.push_back(static_cast<uint16_t>(first_id));
    }
    table.elem_material.reserve(tets.size() / nodes_per_elem);
    for (size_t e = 0; e < tets.size(); e += nodes_per_elem) {
        const size_t body = body_index_of(mesh, tets[e]);
        if (body == mesh.bodies.size()) return "element first node has no material body range";
        table.elem_material.push_back(body_material[body]);
    }
    return "";
}

}  // namespace

// Linear tetrahedra read stress far too low (by a third in a bent square bar, by half beside a
// 12 mm radius pin), so such a result carries no safety factor.
// docs/simulation/SOLVER_VERIFICATION.md has the cases.
constexpr const char* kLinearDraft =
    "Coarse mesh: use it to try out the setup, not for a safety factor. Linear elements read "
    "stress far too low. Set Element order to Quadratic and solve again.";

static void mark_linear_draft(nlohmann::json& out) {
    using nlohmann::json;
    json& summary = out["summary"];
    summary["draft"] = kLinearDraft;
    for (const char* key : kSafetyFactorKeys) summary.erase(key);
    for (const char* list : {"reduction_masked_keys", "reduction_unmasked_keys"}) {
        if (!summary.contains(list)) continue;
        json kept = json::array();
        for (const auto& key : summary[list])
            if (key.get<std::string>().rfind("min_fos", 0) != 0) kept.push_back(key);
        summary[list] = std::move(kept);
    }
    for (const char* key : {"factor_of_safety", "element_factor_of_safety", "low_fos_regions"})
        out.erase(key);
    if (out.contains("hot_spots"))
        for (auto& spot : out["hot_spots"]) spot.erase("factor_of_safety");
    if (out.contains("material") && out["material"].contains("body_summary"))
        for (auto& body : out["material"]["body_summary"]) body.erase("min_fos");
    for (const char* joint : {"bolts", "welds"}) {
        if (!out.contains(joint) || !out[joint].is_object() || out[joint]["verdict"] != "pass") continue;
        out[joint]["verdict"] = "draft";
        out[joint]["headline"] = kLinearDraft;
    }
    if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
    out["warnings"].insert(out["warnings"].begin(), kLinearDraft);
}

// A bolted joint after tightening and loading, for studies of small motions about that state.
struct TightenedParts {
    std::vector<double> points;
    std::vector<int> tets;
    int nodes_per_elem = 4;
    std::string mesh_type_used, mesh_note;
    std::optional<MeshAdvisor> mesh_advisor;
    detail::MeshQualityFacts mesh_quality;
    std::vector<BondSpring> bonds;
    ContactCandidateSet pairs;
    TightJoint joint;
    json bolts;
    std::vector<double> displacement;                // n*3, mm: by the tightening and the steady loads
    std::array<std::vector<double>, 6> squeeze;      // LoadState::squeeze
};
// With `tightened` a bolted study stops there: the reply is only ok or an error, and nothing is cached. It may then have no
// fixtures, because tightening does not push the parts anywhere.
static nlohmann::json fea_run_static_impl(const nlohmann::json& study, const SimCancelToken& inherited_token,
                                          const MeshLocalRefine* finer = nullptr, TightenedParts* tightened = nullptr);
static nlohmann::json fea_run_thermal_impl(const nlohmann::json& study, const SimCancelToken& inherited_token);

// Six degrees of freedom that hold a part without squeezing it, on nodes far apart.
static std::vector<int> six_dofs(const std::vector<double>& points, const std::vector<int>& tets) {
    std::vector<int> nodes = tets;
    std::sort(nodes.begin(), nodes.end());
    nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
    const auto at = [&](int node) { return Eigen::Vector3d(Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(node)])); };
    const auto farthest = [&](const auto& distance) {
        return *std::max_element(nodes.begin(), nodes.end(), [&](int a, int b) { return distance(at(a)) < distance(at(b)); });
    };
    const Eigen::Vector3d first = at(nodes.front());
    const int a = farthest([&](const Eigen::Vector3d& p) { return (p - first).norm(); });
    const int b = farthest([&](const Eigen::Vector3d& p) { return (p - at(a)).norm(); });
    const Eigen::Vector3d line = (at(b) - at(a)).normalized();
    const int c = farthest([&](const Eigen::Vector3d& p) { return (p - at(a)).cross(line).norm(); });
    const double reach = (at(b) - at(a)).norm();
    Eigen::Matrix<double, 6, 9> motions;  // how much each rigid motion moves each of the nine
    for (int i = 0; i < 3; ++i) {
        const int node = std::array{a, b, c}[static_cast<std::size_t>(i)];
        const Eigen::Vector3d p = (at(node) - at(a)) / reach;
        motions.block<3, 3>(0, 3 * i).setIdentity();
        motions.block<3, 3>(3, 3 * i) << 0, -p(2), p(1), p(2), 0, -p(0), -p(1), p(0), 0;
    }
    const Eigen::ColPivHouseholderQR<Eigen::Matrix<double, 6, 9>> best(motions);
    std::vector<int> out;
    for (int i = 0; i < 6; ++i) {
        const int k = best.colsPermutation().indices()(i);
        out.push_back(3 * std::array{a, b, c}[static_cast<std::size_t>(k / 3)] + k % 3);
    }
    return out;
}

// Adds what `temperature` of a study does to a held part: its nodal forces, and the stress to take off again.
static std::string deposit_heat(const json& study, const std::vector<double>& points, const std::vector<int>& tets,
                                int nodes_per_elem, const SimCancelToken& token, const FeaMaterials& materials,
                                const FeaMaterial& single, HeatLoad& heat, std::vector<double>& held_mpa,
                                std::vector<double>& nodal_forces, std::vector<std::string>& warnings) {
    if (const std::string bad = read_heat_load(study, points, tets, nodes_per_elem,
                                               [&](const json& one) { return fea_run_thermal_impl(one, token); }, heat, warnings);
        !bad.empty())
        return bad;
    if (const std::string bad = held_heat(heat, tets, nodes_per_elem,
                                          [&](std::size_t e) {
                                              return materials.materials.empty() ? single
                                                                                 : materials.materials[materials.elem_material[e]];
                                          },
                                          held_mpa);
        !bad.empty())
        return bad;
    return fea_add_held_heat(points, tets, nodes_per_elem, held_mpa, nodal_forces) ? "" : "an element of the mesh is folded";
}
static constexpr const char* kHeldHeatWarning =
    "heat_at_fixed_face: a fixed face does not expand, so the part is stressed there as if it were welded to "
    "something that stays cold and never gives. If the real support warms up or lets the part slide, hold the part "
    "with supports that block one direction each";

// Where a part flows as it collapses. A size of a wall over 2.25 comes out as three to four elements through it, and
// 1 mm3 takes up to 100 nodes at a size of 1 mm.
static constexpr double kFlowParts = 2.25, kFlowNodes = 100.0, kFlowBudget = 40000.0;
// How much too high a mesh puts the collapse load, in percent, on the parts measured: with one element through the
// wall, with about two, after a second search that ran out of elements, and at best, because the search stops a little early.
static constexpr double kCoarseCollapse = 8.0, kFineCollapse = 6.0, kSecondCollapse = 3.0, kLeastCollapse = 2.0;

static constexpr int kInnerCorner = 2, kBoltSqueeze = 8;  // their bits in SummaryExtreme::marked

// Parts that press on sharp edges. The exact stress there has no limit, so it follows the mesh. Marks the
// values that lie beside such an edge, and returns the sentence for the warnings. Past yield the stress stays at the
// material's own limit and the plastic strain has none, so nothing is marked.
static std::string report_contact_edges(json& summary, const std::vector<std::uint8_t>& beside, double force_share,
                                        double off_mm, const std::vector<double>& points,
                                        const std::vector<SummaryExtreme>& extremes, bool yields, bool most_strain) {
    char text[640];
    if (yields) {
        std::snprintf(text, sizeof text,
                      "%s: %.0f %% of the contact force sits on sharp edges. The plastic strain there keeps rising "
                      "with a finer mesh and has no real value.%s A real edge is rounded: model its radius to judge "
                      "the strain there",
                      most_strain ? "contact_edge_peak" : "contact_edge_stress", 100.0 * force_share,
                      most_strain ? " The largest strain of this result is there." : " The largest strain of this "
                                                                                      "result is elsewhere.");
        if (most_strain) summary["peak_stress_converges"] = false;
        return text;
    }
    std::vector<SummaryExtreme> follow_the_mesh;
    for (const SummaryExtreme& x : extremes)
        if (std::string(x.key) != "max_disp_mm") follow_the_mesh.push_back(x);
    mark_extremes(summary, "contact_edges", beside, points, follow_the_mesh, [](const std::string& spot) {
        return "Lies beside a sharp edge that a part presses on, near " + spot +
               ". The exact stress there has no limit, so it follows the mesh.";
    });
    const json elsewhere = summary.value("contact_edges", json::object()).value("elsewhere", json::object());
    if (summary.contains("contact_edges")) summary["contact_edges"]["left_out_mm"] = round_nd(off_mm, 4);
    if (!elsewhere.contains("max_von_mises_mpa") && !elsewhere.contains("min_fos")) {
        std::snprintf(text, sizeof text,
                      "contact_edge_stress: %.0f %% of the contact force sits on sharp edges. The stress right at "
                      "those edges keeps rising with a finer mesh and has no real value. The peak stress of this "
                      "result lies elsewhere. A real edge is rounded: model its radius to judge the stress there",
                      100.0 * force_share);
        return text;
    }
    summary["peak_stress_converges"] = false;
    char factor[60] = "";
    const json peak = elsewhere.value("max_von_mises_mpa", summary["max_von_mises_away_from_contact_edges_mpa"]);
    if (const json fos = elsewhere.value("min_fos", json()); fos.is_number())
        std::snprintf(factor, sizeof factor, " and the factor of safety %.3g", fos.get<double>());
    std::snprintf(text, sizeof text,
                  "contact_edge_peak: %.0f %% of the contact force sits on sharp edges, and the peak stress lies there. "
                  "It keeps rising with a finer mesh, so neither it nor a factor of safety from it is a real figure. "
                  "%.4g mm away from those edges the peak is %.4g MPa%s%s. A real edge is rounded: model its radius to "
                  "judge the stress there, or a closer fit to stop the part tilting",
                  100.0 * force_share, off_mm, peak.is_number() ? peak.get<double>() : 0.0, factor,
                  summary["contact_edges"].contains("also_left_out") ? ", leaving out the other marked places too" : "");
    return text;
}

// Touching parts can be stressed more on the way to the full load than there (sim/stress_path.h). The straight lines
// from no load and from the full one say whether a load between them matters. Only then is it solved. `share`
// turns the stress of a node into a share of its own strength. `marked` has the nodes of every mark. They
// don't count, except inner corners that the full load says nothing about.
static void report_higher_before(const json& study, const SimCancelToken& token, const FeaStaticResult& r,
                                 const std::vector<double>& share, const std::vector<std::uint8_t>& marked,
                                 json& out) {
    const bool bolted = study.contains("bolts") && !study["bolts"].empty();
    if (!bolted && r.stress_rate_start == r.stress_rate) return;  // no gap closes, so stress follows load
    const auto weigh = [&](std::array<std::vector<double>, 6>& tensor, double by) {
        for (auto& part : tensor)
            for (std::size_t i = 0; i < part.size(); ++i) part[i] *= share[i] * by;
    };
    std::vector<LoadState> states(1);
    states[0] = load_state_of(r);
    states[0].set_squeeze_aside();
    const bool corners_count = !out["summary"].contains("inner_corner");
    std::vector<std::uint8_t> counted = r.summary_node;
    for (std::size_t i = 0; i < marked.size(); ++i)
        if (marked[i] & (corners_count ? ~(kInnerCorner | kBoltSqueeze) : ~kBoltSqueeze)) counted[i] = 0;
    states[0].counted = counted;
    weigh(states[0].tensor, 1.0);
    std::vector<SolvedLoad> loads = {{1.0, 0, r.stress_rate}};
    weigh(loads[0].rate, 1.0);
    const bool start_known = !bolted && !r.stress_rate_start[0].empty();
    if (!start_known && !falls_from_more(states[0], loads[0])) return;

    const auto worse = [](const json& a, const json& b) {
        if (a["min_fos"].is_number() && b["min_fos"].is_number())
            return a["min_fos"].get<double>() < 0.98 * b["min_fos"].get<double>();
        return a["max_von_mises_mpa"].is_number() && b["max_von_mises_mpa"].is_number() &&
               a["max_von_mises_mpa"].get<double>() > 1.02 * b["max_von_mises_mpa"].get<double>();
    };
    const auto headline = [&](const json& result, double factor) {
        json summary = result["summary"];
        if (corners_count) summary.erase("inner_corner");
        return json{{"load", round_nd(factor, 4)},
                    {"max_von_mises_mpa", own_value(summary, "max_von_mises_mpa")},
                    {"min_fos", own_value(summary, "min_fos")}};
    };
    const json full = headline(out, 1.0);
    json worst = full;
    std::string failed;
    const auto solve_at = [&](double factor) {
        const double applied = std::max(factor, 1e-6);  // bolts alone, with a load that shows how the stress goes on
        json one = at_load(study, applied);
        one["stress_rate"] = one["inside_cycle"] = true;
        for (const char* file : {"vtu_path", "export_system_path"}) one.erase(file);
        const json result = fea_run_static_impl(one, token);
        if (!result.value("ok", false) || result["von_mises"].size() != share.size() || !result.contains("stress_rate")) {
            failed = result.value("error", std::string("no answer at one of the loads"));
            return false;
        }
        LoadState state;
        SolvedLoad load{factor, states.size(), {}};
        const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz", "stress_xy", "stress_yz", "stress_xz"};
        for (std::size_t k = 0; k < 6; ++k) {
            state.tensor[k] = result[parts[k]].get<std::vector<double>>();
            load.rate[k] = result["stress_rate"][k].get<std::vector<double>>();
        }
        state.von_mises = result["von_mises"].get<std::vector<double>>();
        if (result.contains("bolt_squeeze"))
            state.squeeze = result["bolt_squeeze"].get<std::array<std::vector<double>, 6>>();
        state.set_squeeze_aside();
        state.counted = counted;
        weigh(state.tensor, 1.0);
        weigh(load.rate, 1.0 / applied);
        states.push_back(std::move(state));
        loads.push_back(std::move(load));
        if (const json here = headline(result, factor); worse(here, worst)) worst = here;
        return true;
    };
    bool all = true;
    if (bolted) {
        all = solve_at(0.0);
    } else {
        states.push_back(states[0].times(0.0));
        loads.push_back({0.0, 1, r.stress_rate_start});
        weigh(loads[1].rate, 1.0);
    }
    all = all && solve_between(states, loads, 0.0, 0.03, solve_at);
    char text[420];
    if (worst != full) {
        out["summary"]["higher_before"] = worst;
        const double at = worst["load"].get<double>();
        char where[120], factor[120] = "";
        if (at > 0.0)
            std::snprintf(where, sizeof where, "at %.2g %% of it, where parts begin or stop touching", 100.0 * at);
        else
            std::snprintf(where, sizeof where, "once the bolts are tight, without any load");
        if (worst["min_fos"].is_number() && full["min_fos"].is_number())
            std::snprintf(factor, sizeof factor, ". The factor of safety is %.3g there and %.3g at the full load",
                          worst["min_fos"].get<double>(), full["min_fos"].get<double>());
        std::snprintf(text, sizeof text,
                      "stress_higher_before: the part is stressed most before the full load: %.4g MPa %s%s",
                      worst["max_von_mises_mpa"].get<double>(), where, factor);
    } else if (!all) {
        std::snprintf(text, sizeof text,
                      "stress_higher_before: parts begin or stop touching while the load is applied, and the stress can "
                      "be higher before the full load than at it. The highest was not found (%.200s)",
                      failed.empty() ? "parts begin and stop touching at many loads" : failed.c_str());
    } else {
        return;
    }
    if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
    out["warnings"].push_back(text);
}

static nlohmann::json fea_run_static_impl(
    const nlohmann::json& study, const SimCancelToken& inherited_token, const MeshLocalRefine* finer, TightenedParts* tightened) {
    SimJobScope job(study, inherited_token);
    const SameJoint same_joint;
    if (!study.is_object())
        return json{{"ok", false}, {"error", "fea_static: study must be an object"}};
    if (!has_mesh_source(study))
        return json{{"ok", false},
                    {"error", "fea_static: a non-empty STEP path or inline mesh is required"}};
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_static: cancelled"}};

    // Refuse unsafe exports before a warm solve-cache return can hide the request.
    std::string export_system_path;
    if (study.contains("export_system_path") && !study["export_system_path"].is_null()) {
        const auto& reference = study["export_system_path"];
        if (!reference.is_string() || reference.get_ref<const std::string&>().empty())
            return json{{"ok", false},
                        {"error", "fea_static: export_system_path must be a non-empty string path"},
                        {"notes", json::array()}};
        try {
            export_system_path = doc::native_policy::resolve_reference(
                reference.get_ref<const std::string&>());
        } catch (const std::exception& exc) {
            return json{{"ok", false},
                        {"error", "fea_static: export_system_path refused: " +
                                      std::string(exc.what())},
                        {"notes", json::array()}};
        }
    }

    const json material_input = study.value("material", json::object());
    const bool per_body_material = material_input.is_object() && material_input.contains("per_body");
    json scalar_material = material_input;
    if (per_body_material) {
        if (const std::string bad = per_body_input_error(material_input); !bad.empty())
            return json{{"ok", false}, {"error", "fea_static: " + bad}};
        const auto& entries = material_input["per_body"];
        scalar_material = material_input.contains("default") ? material_input["default"] : entries.begin().value();
    }
    bool directions = is_directional(material_input);
    if (per_body_material) {
        directions = is_directional(material_input.value("default", json()));
        for (const auto& m : material_input["per_body"]) {
            directions = directions || is_directional(m);
            if (is_directional(scalar_material) && !is_directional(m)) scalar_material = m;
        }
    }
    if (directions) {
        for (const char* key : {"bolts", "welds", "temperature", "adapt"})
            if (study.contains(key) && !study[key].empty() && study[key] != json(false))
                return json{{"ok", false}, {"error", std::string("fea_static: ") + key + " cannot be used here yet: " + kOneSolid}};
        if (const json law = material_input.value("plasticity", json()); law.is_object() && law.value("enabled", json(true)) != json(false))
            return json{{"ok", false}, {"error", std::string("fea_static: a study in which metal yields cannot be used here yet: ") + kOneSolid}};
        // Contact that only turns up in the mesh is refused once it is found.
        if (const json pairs = study.value("interfaces", json());
            pairs.is_object() && (pairs.value("default", json()) == "contact" || !pairs.value("contact", json()).empty()))
            return json{{"ok", false}, {"error", std::string("fea_static: contact cannot be used here yet: ") + kOneSolid}};
        if (is_directional(scalar_material)) {  // the rest of the study asks for one modulus
            const auto read = read_directional(scalar_material);
            if (!read.error.empty()) return json{{"ok", false}, {"error", "fea_static: " + read.error}};
            scalar_material = {{"E_mpa", read.largest_modulus_mpa}, {"nu", 0.0}, {"density_g_cm3", fea_density(scalar_material)}};
        }
    }
    if (!valid_fea_material(scalar_material))
        return json{{"ok", false}, {"error", "fea_static: material requires finite E_mpa>0, -1<nu<0.5 and positive yield_mpa/density"}};
    if (const auto why = materials::isotropic_refusal(scalar_material); !why.empty())
        return json{{"ok", false}, {"error", "fea_static: " + why}};
    const std::string no_yield = missing_yield(material_input);
    const double yield_input = no_yield.empty() ? scalar_material["yield_mpa"].get<double>()
                                                : std::numeric_limits<double>::quiet_NaN();
    double E_input = scalar_material["E_mpa"].get<double>();
    if (per_body_material)
        for (const auto& m : material_input["per_body"])
            if (!is_directional(m)) E_input = std::min(E_input, m["E_mpa"].get<double>());
    // ── material.plasticity ──────────────────────────────────────────────────
    // Validated at the study gate (not at the solver) so a malformed elastic-plastic
    // request costs no mesh. yield_mpa defaults to the material's own yield strength,
    // which is the number summary.min_fos is already measured against.
    if (material_input.contains("plasticity") &&
        !material_input["plasticity"].is_null()) {
        const json& pl = material_input["plasticity"];
        if (!pl.is_object())
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity must be an object "
                                  "{yield_mpa, hardening_mpa, max_increments, tol}"}};
        for (auto it = pl.begin(); it != pl.end(); ++it) {
            static const std::set<std::string> known = {
                "enabled", "yield_mpa", "hardening_mpa", "max_increments", "tol"};
            if (!known.count(it.key()))
                return json{{"ok", false},
                            {"error", "fea_static: material.plasticity has unsupported "
                                      "key '" + it.key() +
                                          "' — refusing to ignore it. Supported: "
                                          "enabled, yield_mpa, hardening_mpa, "
                                          "max_increments, tol"}};
        }
        const bool pl_on = pl.value("enabled", json(true)) != json(false);
        if (per_body_material && pl_on && !pl.value("yield_mpa", json()).is_null())
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity.yield_mpa cannot be combined with material.per_body, where "
                                  "each body yields at its own yield_mpa. Leave it out"}};
        const double pl_yield = pl.contains("yield_mpa") && pl["yield_mpa"].is_number()
                                    ? pl["yield_mpa"].get<double>()
                                    : yield_input;
        const double pl_hard = pl.contains("hardening_mpa")
                                   ? (pl["hardening_mpa"].is_number()
                                          ? pl["hardening_mpa"].get<double>()
                                          : std::numeric_limits<double>::quiet_NaN())
                                   : 0.0;
        const double pl_tol =
            pl.contains("tol") ? (pl["tol"].is_number()
                                      ? pl["tol"].get<double>()
                                      : std::numeric_limits<double>::quiet_NaN())
                               : 1e-3;
        if (!std::isfinite(pl_yield) || !(pl_yield > 0.0))
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity.yield_mpa must be "
                                  "finite and > 0 (omit it to use material.yield_mpa)"},
                        {"notes", no_yield.empty() ? json::array() : json::array({no_yield})}};
        // Safety factors and stress are judged by the limit at which the metal really yields here.
        if (pl_on && !per_body_material) scalar_material["yield_mpa"] = pl_yield;
        if (!std::isfinite(pl_hard) || pl_hard < 0.0)
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity.hardening_mpa is the "
                                  "rise of stress per plastic strain in MPa (not a ratio of E) and "
                                  "must be finite and >= 0; 0 means perfectly plastic"}};
        if (pl_hard >= E_input)
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity.hardening_mpa (" +
                                      std::to_string(pl_hard) +
                                      " MPa) is at or above Young's modulus (" +
                                      std::to_string(E_input) +
                                      " MPa), so the post-yield branch would be stiffer "
                                      "than the elastic one. Real metals sit near "
                                      "E/100 to E/20."}};
        if (pl.contains("max_increments")) {
            if (!pl["max_increments"].is_number_integer())
                return json{{"ok", false},
                            {"error", "fea_static: material.plasticity.max_increments "
                                      "must be an integer from 1 through 1000"}};
            const int inc = pl["max_increments"].get<int>();
            if (inc < 1 || inc > 1000)
                return json{{"ok", false},
                            {"error", "fea_static: material.plasticity.max_increments "
                                      "must be an integer from 1 through 1000"}};
        }
        if (!std::isfinite(pl_tol) || !(pl_tol > 0.0) || !(pl_tol < 1.0))
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity.tol is a RELATIVE "
                                  "residual tolerance (||out-of-balance|| / ||applied "
                                  "load||) and must be in (0, 1)"}};
        if (study.contains("adapt") && !study["adapt"].is_null())
            return json{{"ok", false},
                        {"error", "fea_static: material.plasticity cannot be combined "
                                  "with an adaptive (error-estimator) run — the ZZ "
                                  "estimator is derived for linear elasticity and its "
                                  "indicator is meaningless once the material yields. "
                                  "Converge the mesh elastically, then re-solve that "
                                  "mesh with plasticity at an explicit mesh_size_mm."}};
    }
    std::vector<BoltSpec> bolt_specs;
    double bolt_friction = kBoltFriction;
    if (study.contains("bolts")) {
        std::string error;
        if (!parse_bolts(study["bolts"], bolt_specs, error))
            return json{{"ok", false}, {"error", "fea_static: " + error}};
        if (!study.contains("contact") || !study["contact"].is_object() ||
            !study["contact"].value("enabled", true))
            return json{{"ok", false},
                        {"error", "fea_static: bolts clamp separate parts together, so the study "
                                  "needs contact between them ({\"contact\":{\"max_gap_mm\":0.1}})"}};
        if (material_input.contains("plasticity") && !material_input["plasticity"].is_null())
            return json{{"ok", false},
                        {"error", "fea_static: bolts cannot be combined with material.plasticity"}};
        if (study.contains("bolt_friction")) {
            const json& mu = study["bolt_friction"];
            bolt_friction = mu.is_number() ? mu.get<double>() : -1.0;
            if (!(bolt_friction > 0.0) || bolt_friction > 1.0)
                return json{{"ok", false},
                            {"error", "fea_static: bolt_friction must be above 0 and at most 1"}};
        }
    }
    std::vector<WeldSpec> weld_specs;
    if (study.contains("welds")) {
        std::string error;
        if (!parse_welds(study["welds"], weld_specs, error))
            return json{{"ok", false}, {"error", "fea_static: " + error}};
        if (material_input.contains("plasticity") && !material_input["plasticity"].is_null())
            return json{{"ok", false},
                        {"error", "fea_static: welds cannot be combined with material.plasticity"}};
    }
    // Bolts, welds and the yielding of a body are judged by the material's own strength.
    if (!no_yield.empty() && (!bolt_specs.empty() || !weld_specs.empty() ||
                              (per_body_material && !material_input.value("plasticity", json()).is_null())))
        return json{{"ok", false},
                    {"error", "fea_static: bolts, welds and yielding are judged by the yield strength of each "
                              "material. " + no_yield}};
    const bool afloat = tightened && study.value("fixtures", json::array()).empty();
    if (json failure = afloat ? json() : validate_mechanical_boundary_conditions(study); !failure.is_null())
        return failure;
    if (json failure = cad_contact_preflight(study); !failure.is_null())
        return failure;
    // Content-addressed solve-result cache (sim_cache): HIT returns the stored result
    // (O(load)); ANY input change is a MISS. Tag the result with cache_hit so callers
    // / tests can observe the path honestly.
    json cache_study = study;
    cache_study.erase("job_id");
    const std::string input_hash =
        chudware::sim::cache::hash_fea_study(
            chudware::sim::cache::Kind::FeaStatic, cache_study);
    if (!finer && !tightened) {
        auto hit = chudware::sim::cache::lookup(chudware::sim::cache::Kind::FeaStatic, input_hash);
        // A hit whose promised .vtu evidence file no longer exists re-solves: the
        // file IS the request, so echoing a path the filesystem lost would be a lie.
        if (hit.hit && !detail::vtu_evidence_missing(study)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_static: cancelled"}};
            json out = hit.result;
            out["cache_hit"] = true;
            out["cache_reason"] = "hit";
            out["input_hash"] = input_hash;
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_static: cancelled"}};
            report_progress("cache.hit", out.value("n_elems", std::size_t{0}));
            return out;
        }
    }
    // Per-study structured phase record (prof/phases.h): "mesh" / "setup" / "solve" here,
    // plus the solver-internal "solve.<label>" phases from fea_static_solve's FeaProf marks.
    // Surfaced via the prof_phases RPC (engine_profile action="phases").
    chudware::prof::phases::StudyScope _study("fea_static");
    // CHUDWARE_FEA_PROFILE=1 -> coarse mesh-vs-solve wall-clock split on stderr (the per-solve
    // phase breakdown is emitted by fea_static_solve under the same env var). Flushed so it
    // survives an abort() on a too-fine mesh.
    const char* pe = std::getenv("CHUDWARE_FEA_PROFILE");
    const bool fprof = pe && pe[0] && pe[0] != '0';
    const auto t_start = std::chrono::steady_clock::now();

    std::vector<double> points;
    std::vector<int> tets;
    int nodes_per_elem = 4;
    std::string mesh_type_used, mesh_note;
    std::optional<MeshAdvisor> mesh_advisor;
    detail::MeshQualityFacts mesh_quality;
    std::string err;
    {
        report_progress("mesh.begin", 0);
        chudware::prof::phases::PhaseScope _p("mesh");
        if (!resolve_mesh(study, points, tets, nodes_per_elem, mesh_type_used,
                          mesh_note, mesh_advisor, mesh_quality, err,
                          fea_static_uses_iccg(), finer)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_static: cancelled"}};
            return json{{"ok", false}, {"error", err},
                        {"provenance", {{"governor", mesh_quality.governor}}}};
        }
    }
    report_progress("setup", tets.size() / static_cast<std::size_t>(nodes_per_elem));
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_static: cancelled"}};
    if (fprof) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t_start).count();
        std::fprintf(stderr, "[fea] %-22s %10.2f ms  (%zu nodes, %zu elems, order %d)\n",
                     "MESH (resolve_mesh)", ms, points.size() / 3,
                     tets.size() / static_cast<size_t>(nodes_per_elem), nodes_per_elem);
        std::fflush(stderr);
    }

    const int n_nodes = static_cast<int>(points.size() / 3);
    const int n_dof = n_nodes * 3;


    const json material = study.value("material", json::object());
    const double E_mpa = scalar_material["E_mpa"].get<double>();
    const double nu = scalar_material["nu"].get<double>();
    const double yield_mpa = yield_for_solve(scalar_material);
    chudware::sim::FeaMaterials element_materials;
    std::vector<uint16_t> body_material;
    json material_packet = material_input;
    auto node_body_index = [&](int node) { return body_index_of(mesh_quality, node); };
    auto node_material_id = [&](int node) -> uint16_t {
        const size_t b = node_body_index(node);
        return b < body_material.size() ? body_material[b] : 0;
    };
    if (per_body_material)
        if (const std::string bad = assign_body_materials(
                material_input, mesh_quality, tets, nodes_per_elem, element_materials,
                body_material, material_packet);
            !bad.empty())
            return json{{"ok", false}, {"error", "fea_static: " + bad}};
    if (directions && nodes_per_elem != 10)
        return json{{"ok", false}, {"error", "fea_static: a material that is stiffer in some directions needs quadratic elements (mesh_order 2)"}};
    if (directions && !per_body_material) {
        std::string bad;
        element_materials.materials = {solver_material(material_input, bad)};
        element_materials.elem_material.assign(tets.size() / static_cast<std::size_t>(nodes_per_elem), 0);
    }
    auto pair_modulus = [&](int a, int b) {
        return per_body_material
            ? std::min(element_materials.materials[node_material_id(a)].E_mpa,
                       element_materials.materials[node_material_id(b)].E_mpa)
            : E_mpa;
    };
    // Elastic-plastic law (validated at the study gate above). An absent or
    // explicitly disabled `plasticity` block leaves this default-constructed, and the
    // solve is the linear-elastic one it has always been.
    chudware::sim::FeaPlasticity plasticity;
    if (material.contains("plasticity") && material["plasticity"].is_object()) {
        const json& pl = material["plasticity"];
        plasticity.enabled = pl.value("enabled", true);
        plasticity.yield_mpa = pl.value("yield_mpa", yield_mpa);
        plasticity.hardening_mpa = pl.value("hardening_mpa", 0.0);
        plasticity.max_increments = pl.value("max_increments", 10);
        plasticity.tol = pl.value("tol", 1e-3);
        plasticity.only_collapse = finer != nullptr;
    }
    const bool plastic_enabled = plasticity.enabled;

    std::vector<std::string> notes;
    if (!mesh_note.empty()) notes.push_back("mesh: " + mesh_note);

    const auto t_setup0 = std::chrono::steady_clock::now();  // BC/load resolution phase
    // ── A selection that spans the contact interface (sim/fea_selection.h) ────
    // The check needs each selector's OWN node set, which the union in
    // `fixed_nodes` and the in-place force deposition below both destroy. Keeping
    // them is only worth it when the study DECLARED contact: an oracle-style study
    // carries hundreds of single-node loads, and none of them can span an
    // interface that was never declared.
    const bool contact_declared = study.contains("contact") &&
                                  study["contact"].is_object() &&
                                  study["contact"].value("enabled", true);
    // Label + resolved nodes per load selector, in study order. Only populated
    // while `contact_declared`.
    std::vector<std::pair<std::string, std::vector<int>>> load_selections;
    const auto loose_at =
        loose_selections(study, mesh_quality.loose_tets, points, tets, nodes_per_elem);
    if (!loose_at.refusal.empty())
        return json{{"ok", false}, {"error", "fea_static: " + loose_at.refusal}};

    // ── Force vector (replicate run_static's load loop EXACTLY) ──────────────
    std::vector<double> nodal_forces;
    PressureReport pressure_report;
    if (json failure = resolve_mechanical_loads(
            study, points, tets, nodes_per_elem, nodal_forces, notes,
            contact_declared ? &load_selections : nullptr, &pressure_report); !failure.is_null())
        return failure;
    json body_load;
    if (const std::string bad = deposit_body_loads(
            study, points, tets, nodes_per_elem,
            [&](std::size_t e) {
                return element_materials.materials.empty()
                    ? fea_density(scalar_material) : element_materials.materials[element_materials.elem_material[e]].density_g_cm3;
            },
            nodal_forces, body_load, &pressure_report.arms);
        !bad.empty())
        return json{{"ok", false}, {"error", "fea_static: " + bad}};
    HeatLoad heat;
    std::vector<std::string> heat_warnings;
    if (has_heat_load(study)) {
        std::string bad = study.contains("bolts") && !study["bolts"].empty()
            ? "a temperature with bolts is not supported: how far the bolts themselves expand is not modelled" : "";
        if (bad.empty())
            bad = deposit_heat(study, points, tets, nodes_per_elem, job.token(), element_materials,
                               {E_mpa, nu, yield_mpa, 0.0, fea_expansion(scalar_material)}, heat, element_materials.held_heat_mpa,
                               nodal_forces, heat_warnings);
        if (job.cancelled()) return json{{"ok", false}, {"error", "fea_static: cancelled"}};
        if (!bad.empty()) return json{{"ok", false}, {"error", "fea_static: " + bad}};
    }

    // ── Fixtures -> fixed nodes (union, sorted unique) ───────────────────────
    std::vector<int> fixed_nodes;
    // Which fixture a fixed node came from, kept only so a diagnostic can NAME the
    // fixture nearest an excluded stress peak (one entry per fixed node).
    std::unordered_map<int, std::size_t> fixture_of_node;
    std::vector<std::string> fixture_labels;
    // Each fixture's OWN resolved nodes, in study order — the union above cannot
    // answer "did THIS selector span the interface" (first fixture wins a shared
    // node). Only populated while `contact_declared`.
    std::vector<std::vector<int>> fixture_selections;
    std::vector<std::vector<int>> held_by;  // the nodes of each fixture
    std::vector<SoftSupport> soft_supports;  // fixtures with `stiffness_n_mm`
    // A fixture with `dofs` (a subset of [0,1,2]) is a roller / symmetry-plane
    // support: only those world axes are held, as flat DOF indices node*3 + axis.
    std::vector<int> roller_dofs;
    std::vector<int> roller_nodes;
    if (study.contains("fixtures") && study["fixtures"].is_array()) {
        std::unordered_set<int> seen;
        for (const auto& fx : study["fixtures"]) {
            const double tol = fx.value("tol_mm", 1.0);
            const std::size_t ordinal = fixture_labels.size();
            const std::string label = selector_label(fx, ordinal);
            fixture_labels.push_back(label);
            std::array<bool, 3> held;
            if (const std::string bad = held_axes(fx, held); !bad.empty())
                return json{{"ok", false}, {"error", "fea_static: fixture " + label + bad}};
            std::vector<int> node_ids =
                boundary_faceset_membership(fx, points, tets, nodes_per_elem);
            const bool rolls = !(held[0] && held[1] && held[2]);
            // Rollers have a check of their own, once the touching points are known.
            const bool soft = fx.contains("stiffness_n_mm");
            if (contact_declared) fixture_selections.push_back(rolls || soft ? std::vector<int>{} : node_ids);
            if (node_ids.empty())
                return json{{"ok", false},
                            {"error", "fea_static: fixture faces resolved to 0 mesh nodes "
                                      "(tol=" +
                                          std::to_string(tol) + " mm)"}};
            held_by.push_back(node_ids);
            if (soft) {
                soft_supports.push_back({static_cast<int>(ordinal), node_ids, {}});
                roller_nodes.insert(roller_nodes.end(), node_ids.begin(), node_ids.end());
                if (const std::string bad = soft_stiffness(fx, held, soft_supports.back().k); !bad.empty())
                    return json{{"ok", false}, {"error", "fea_static: fixture " + label + bad}};
                continue;
            }
            if (rolls) {
                for (int nid : node_ids) {
                    roller_nodes.push_back(nid);
                    for (int d = 0; d < 3; ++d)
                        if (held[d]) roller_dofs.push_back(nid * 3 + d);
                }
                continue;
            }
            for (int nid : node_ids)
                if (seen.insert(nid).second) {
                    fixed_nodes.push_back(nid);
                    fixture_of_node.emplace(nid, ordinal);
                }
        }
    }
    if (afloat) {
        roller_dofs = six_dofs(points, tets);
        for (const int d : roller_dofs) roller_nodes.push_back(d / 3);
    }
    std::sort(fixed_nodes.begin(), fixed_nodes.end());
    std::sort(roller_dofs.begin(), roller_dofs.end());
    const std::vector<int> all_roller_dofs = afloat ? std::vector<int>{} : roller_dofs;
    if (!roller_dofs.empty() || !soft_supports.empty()) {
        // A DOF a full fixture already holds needs no second constraint.
        std::vector<int> kept;
        kept.reserve(roller_dofs.size());
        for (int d : roller_dofs)
            if (!std::binary_search(fixed_nodes.begin(), fixed_nodes.end(), d / 3))
                kept.push_back(d);
        std::sort(kept.begin(), kept.end());
        kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
        roller_dofs = std::move(kept);
        std::sort(roller_nodes.begin(), roller_nodes.end());
        roller_nodes.erase(std::unique(roller_nodes.begin(), roller_nodes.end()),
                           roller_nodes.end());
        // Rollers can leave the part free to slide or spin (three parallel planes, a
        // single plane): refuse that before a singular solve, naming the free modes.
        const std::size_t n_pts = points.size() / 3;
        std::vector<std::uint8_t> held(n_pts * 3, 0), used(n_pts, 0);
        for (int nid : tets) used[static_cast<std::size_t>(nid)] = 1;
        for (int nid : fixed_nodes)
            for (int d = 0; d < 3; ++d) held[static_cast<std::size_t>(nid) * 3 + d] = 1;
        for (int d : roller_dofs) held[static_cast<std::size_t>(d)] = 1;
        for (const SoftSupport& support : soft_supports)
            for (int nid : support.nodes)
                for (std::size_t d = 0; d < 3; ++d)
                    if (support.k[d] > 0.0) held[static_cast<std::size_t>(nid) * 3 + d] = 1;
        if (const int rank = rigid_body_rank_points(points, used, held); rank < 6)
            return json{{"ok", false},
                        {"error", "fea_static: the fixtures leave " +
                                      std::to_string(6 - rank) +
                                      " of 6 rigid-body modes free: the roller / symmetry "
                                      "supports (dofs) let the part slide or rotate without "
                                      "strain. Hold more axes, add a symmetry plane, or fix "
                                      "a face"}};
    }
    const SupportGround ground = ground_supports(soft_supports, points, tets, nodes_per_elem);
    if (!ground.error.empty()) return json{{"ok", false}, {"error", "fea_static: " + ground.error}};
    if (fixed_nodes.empty() && roller_dofs.empty() && soft_supports.empty() && study.contains("fixtures") &&
        study["fixtures"].is_array() && !study["fixtures"].empty()) {
        // Fixtures were REQUESTED but none matched a mesh node — solving would be
        // unconstrained garbage (or singular). Say exactly what happened.
        return json{{"ok", false},
                    {"error", "fea_static: the fixture faces resolved to 0 mesh nodes — "
                              "the mesh does not sample those faces (tessellated assembly "
                              "mesh vs analytic face test). This is a solver-side matching "
                              "bug; report the model."},
                    {"notes", notes}};
    }

    // ── Component connectivity vs fixtures: the MECHANISM gate ───────────────
    // An imported assembly meshes as disconnected components, and so does a
    // compound of two solids. Never infer physical contact from proximity alone:
    // only a positive study bond_gap_mm (or the legacy environment override)
    // requests the bonded-contact idealization.
    //
    // Whatever the ties, a component that reaches NO fixture is free to translate
    // and rotate: the stiffness matrix is singular in those six directions and any
    // number the solver prints for it is arbitrary. Live (a tube-frame spine tube,
    // O60 x 5.16 mm wall, tet10 at h = 16 mm): max displacement 9.6e6 mm at an
    // equilibrium error of 0.00042% — the residual is tiny precisely BECAUSE the
    // mechanism carries no load, so equilibrium can never catch this. Only
    // connectivity can, and it is checked before the solve rather than explained
    // afterwards.
    // ── study.contact: real unilateral contact, with or without friction ─────
    // {"enabled":true, "max_gap_mm":0.5, "max_iterations":100, "penalty_scale":1.0,
    //  "interface_size_mm":0.35, "friction":0.15, "friction_pairs":[[1,2,0.3]]}
    // A global bond gap conflicts with global contact; explicit body interfaces
    // instead choose the physical law independently for each body pair.
    bool contact_enabled = false;
    const bool interfaces_enabled = study.contains("interfaces") && !study["interfaces"].is_null();
    ContactCandidateOptions contact_opts;
    FeaContactOptions contact_solver_opts;
    double contact_interface_size = 0.0;
    ContactFrictionInput contact_friction;
    ContactResolution contact_resolution;
    if (study.contains("contact") && !study["contact"].is_null()) {
        const json& c = study["contact"];
        if (!c.is_object())
            return json{{"ok", false},
                        {"error", "fea_static: study.contact must be an object like "
                                  "{\"enabled\":true,\"max_gap_mm\":0.5}"}};
        contact_enabled = c.value("enabled", true);
        if (contact_enabled) {
            if (study.contains("bond_gap_mm") && !interfaces_enabled)
                return json{
                    {"ok", false},
                    {"error", "fea_static: study.contact and study.bond_gap_mm are "
                              "mutually exclusive — a bonded tie carries tension across "
                              "the interface and a contact pair cannot. Pick one: "
                              "bond_gap_mm for a welded/glued joint, contact for a "
                              "seated or slip-fit one."}};
            auto number = [&](const char* key, double fallback, double lo,
                              double hi) -> double {
                if (!c.contains(key) || c[key].is_null()) return fallback;
                if (!c[key].is_number()) return std::numeric_limits<double>::quiet_NaN();
                const double v = c[key].get<double>();
                if (!std::isfinite(v) || v < lo || v > hi)
                    return std::numeric_limits<double>::quiet_NaN();
                return v;
            };
            contact_opts.max_gap_mm = number("max_gap_mm", 0.5, 1e-6, 1e4);
            contact_opts.penalty_scale = number("penalty_scale", 1.0,
                std::numeric_limits<double>::min(), std::numeric_limits<double>::max());
            const double iters = number("max_iterations", 100.0, 1.0, 500.0);
            if (!std::isfinite(contact_opts.max_gap_mm) ||
                !std::isfinite(contact_opts.penalty_scale) || !std::isfinite(iters) || std::floor(iters) != iters)
                return json{
                    {"ok", false},
                    {"error", "fea_static: study.contact needs finite max_gap_mm > 0 "
                              "(mm), penalty_scale > 0, and max_iterations in 1..500"}};
            contact_solver_opts.max_iterations = static_cast<int>(iters);
            std::string friction_error;
            if (!contact_friction_input(study, contact_friction, friction_error))
                return json{{"ok", false}, {"error", friction_error}};
            if (contact_friction.any() && plastic_enabled)
                return json{{"ok", false},
                            {"error", "fea_static: contact.friction cannot be combined with "
                                      "material.plasticity yet. Remove one of them."}};
            if (contact_friction.any() && study.contains("bolt_friction"))
                return json{{"ok", false},
                            {"error", "fea_static: give the friction of a bolted joint once: contact.friction "
                                      "(solved, faces may slide) or bolt_friction (faces grip, checked "
                                      "afterwards), not both"}};
            // A setting this solve does not read is named in the result, so nobody takes the
            // answer for one that used it.
            for (const auto& item : c.items()) {
                static const std::set<std::string> kRead = {
                    "enabled", "max_gap_mm", "penalty_scale", "max_iterations", "closed_fit",
                    "closed_fit_gap_mm", "interface_size_mm", "friction", "friction_pairs"};
                if (kRead.count(item.key()) || item.value().is_null()) continue;
                const bool friction = item.key().find("friction") != std::string::npos ||
                                      item.key() == "mu";
                notes.push_back("study.contact." + item.key() + " was NOT used" +
                                (friction ? ": the friction coefficient is contact.friction"
                                          : ": this solve has no such setting"));
            }
            if (c.contains("closed_fit") && !c["closed_fit"].is_boolean())
                return json{{"ok", false}, {"error", "fea_static: contact.closed_fit must be boolean"}};
            // A closing limit on its own asks for closing: older studies stored only that.
            contact_opts.closed_fit = c.value("closed_fit", c.contains("closed_fit_gap_mm"));
            contact_opts.closed_fit_gap_mm = number("closed_fit_gap_mm", -1.0, 0.0, 1e4);
            if (!std::isfinite(contact_opts.closed_fit_gap_mm))
                return json{{"ok", false}, {"error", "fea_static: contact.closed_fit_gap_mm must be finite and non-negative"}};
            // interface_size_mm is a MESH contract, applied back in resolve_mesh
            // (local refinement on the candidate faces). It is validated here so
            // a malformed value refuses the study instead of being ignored by a
            // pass that only ever asks for more resolution.
            contact_interface_size = number("interface_size_mm", 0.0, 1e-4, 1e4);
            if (!std::isfinite(contact_interface_size))
                return json{
                    {"ok", false},
                    {"error", "fea_static: study.contact.interface_size_mm must be a "
                              "finite element size in mm (0.0001..10000) — it refines "
                              "the contact faces locally so the clearance is resolved "
                              "without meshing the whole part that fine"}};
        }
    }
    std::string interface_error;
    if (!contact_interface_policy(study, contact_enabled, contact_opts, interface_error))
        return json{{"ok", false}, {"error", interface_error}};
    if (!mesh_quality.bodies.empty())
        contact_opts.node_body_ordinal = [&](int node) {
            const auto index = node_body_index(node);
            return index < mesh_quality.bodies.size() &&
                           !mesh_quality.bodies[index].source_ordinals.empty()
                       ? mesh_quality.bodies[index].source_ordinals.front() : 0;
        };
    json interface_packet{{"bonded", json::array()}, {"contact", json::array()},
                          {"unmatched", json::array()}};
    ContactCandidateSet contact_set;
    std::string never_touch;  // declared contact pairs without faces near each other
    std::vector<std::string> contact_doubts;  // go to the warnings of the result
    std::vector<int> held_by_contact_only;
    std::vector<BondSpring> bond_springs;
    std::size_t bond_ties = 0;  // each is one or more bond_springs
    FeaWelds welds(weld_specs, points, tets, nodes_per_elem);
    if (!welds.error().empty())
        return json{{"ok", false}, {"error", "fea_static: " + welds.error()}, {"notes", notes}};
    if (!weld_specs.empty()) contact_opts.welded = [&](const double* p) { return welds.ties(p); };
    {
        const int n_nodes_i = static_cast<int>(points.size() / 3);
        std::vector<int> comp(static_cast<size_t>(n_nodes_i));
        for (int i = 0; i < n_nodes_i; ++i) comp[static_cast<size_t>(i)] = i;
        std::function<int(int)> find = [&](int x) {
            while (comp[static_cast<size_t>(x)] != x) {
                comp[static_cast<size_t>(x)] =
                    comp[static_cast<size_t>(comp[static_cast<size_t>(x)])];
                x = comp[static_cast<size_t>(x)];
            }
            return x;
        };
        auto unite = [&](int a, int b) {
            a = find(a); b = find(b);
            if (a != b) comp[static_cast<size_t>(std::max(a, b))] = std::min(a, b);
        };
        const int npe_i = nodes_per_elem;
        const int n_el = static_cast<int>(tets.size()) / npe_i;
        for (int e = 0; e < n_el; ++e)
            for (int k = 1; k < npe_i; ++k)
                unite(tets[static_cast<size_t>(e) * npe_i],
                      tets[static_cast<size_t>(e) * npe_i + k]);
        // ── Nodes no element references are not components of the DOMAIN ────
        // The mesher's hanging-fragment dissolve deliberately leaves such nodes
        // behind: node numbering must stay 1:1 with the polymesh mesh the
        // adaptive route refines through, so only the element list shrinks.
        // fea_static eliminates them exactly (their rows are identically zero,
        // nothing couples them) and still REFUSES a load applied to one. So
        // counting them here would refuse every repaired mesh as a mechanism —
        // one dissolved tet10 orphans up to ten nodes, i.e. up to ten
        // "connected component(s) with no fixture", on a mesh that is one solid
        // body. Bond and contact springs cannot rescue such a node: both are
        // built from the MESH's own boundary faces, so every endpoint is an
        // element node by construction.
        std::vector<char> referenced(static_cast<size_t>(n_nodes_i), 0);
        for (int nid : tets)
            if (nid >= 0 && nid < n_nodes_i)
                referenced[static_cast<size_t>(nid)] = 1;
        int unreferenced_nodes = 0;
        for (int i = 0; i < n_nodes_i; ++i)
            if (!referenced[static_cast<size_t>(i)]) ++unreferenced_nodes;
        std::unordered_set<int> roots;
        for (int i = 0; i < n_nodes_i; ++i)
            if (referenced[static_cast<size_t>(i)]) roots.insert(find(i));
        // The authoritative count for the result: this union-find covers every
        // element stride the solver accepts (hex8 included), where the mesh-level
        // metric from fill_quality is tet-only.
        mesh_quality.connected_components = static_cast<int>(roots.size());
        if (unreferenced_nodes > 0)
            notes.push_back(
                std::to_string(unreferenced_nodes) +
                " node(s) reference no element (left behind by mesh repair, which "
                "preserves node numbering); they are not counted as mesh components "
                "and the solver eliminates their zero rows");
        const bool separate_parts = roots.size() > 1;
        if (!weld_specs.empty() && !separate_parts && contact_enabled) {
            contact_enabled = false;
            notes.push_back("the welded parts are one solid, so nothing can open or slide between "
                            "them; the welds mark where the metal is softened");
        }
        if (!weld_specs.empty() && separate_parts && !contact_enabled && !interfaces_enabled)
            return json{{"ok", false},
                        {"error", "fea_static: the welds join separate parts, so the study needs "
                                  "contact between them ({\"contact\":{\"max_gap_mm\":0.5}})"},
                        {"notes", notes}};
        if (contact_enabled || interfaces_enabled) {
            // Real contact on the meshed bodies: surface nodes of DIFFERENT components
            // that face each other across at most max_gap_mm, normals taken from the
            // MESH's own boundary faces (fea_contact.cpp), each pair remembering its
            // initial signed gap. No pair is a tie: the solver decides per pair whether
            // it is touching.
            if (roots.size() < 2 && !interfaces_enabled)
                return json{
                    {"ok", false},
                    {"error", "fea_static: study.contact needs at least two disconnected "
                              "mesh components (two bodies). This mesh is one connected "
                              "solid, so there is no interface to open or close — run the "
                              "ordinary static study."},
                    {"notes", notes}};
            // ── The clearance a fit has is a CAD fact, so measure it on the CAD ──
            // The pairing stays a mesh question; the GAP does not. Flat facets cut
            // the corners of a round fit: at 3 mm elements a 0.300 mm clearance reads
            // 0.089 mm (fea_contact.h ContactGapProbe). The probe outlives the candidate
            // build below and nothing else reads it.
            std::unique_ptr<ContactGapProbe> gap_probe;
            if (const std::string geometry = study.value("step_path", std::string());
                !geometry.empty()) {
                // Search reach: the declared clearance twice over, plus one mesh
                // cell, so a boundary node left off its own true surface by the
                // fill's snap residual still finds the faces it sits between.
                double h_sum = 0.0;
                int h_n = 0;
                const int n_elems = static_cast<int>(tets.size()) / nodes_per_elem;
                const int h_step = std::max(1, n_elems / 1000);
                for (int e = 0; e < n_elems; e += h_step) {
                    const int a = tets[static_cast<size_t>(e) * nodes_per_elem];
                    const int b = tets[static_cast<size_t>(e) * nodes_per_elem + 1];
                    const double dx = points[static_cast<size_t>(a) * 3] -
                                      points[static_cast<size_t>(b) * 3];
                    const double dy = points[static_cast<size_t>(a) * 3 + 1] -
                                      points[static_cast<size_t>(b) * 3 + 1];
                    const double dz = points[static_cast<size_t>(a) * 3 + 2] -
                                      points[static_cast<size_t>(b) * 3 + 2];
                    h_sum += std::sqrt(dx * dx + dy * dy + dz * dz);
                    ++h_n;
                }
                const double h_mesh = (h_n > 0 && h_sum > 0.0) ? h_sum / h_n : 1.0;
                std::string probe_note;
                gap_probe = detail::make_cad_gap_probe(
                    geometry, 2.0 * contact_opts.max_gap_mm + h_mesh, probe_note, [&](int node) {
                        const auto index = node_body_index(node);
                        return index < mesh_quality.bodies.size() &&
                                       mesh_quality.bodies[index].source_ordinals.size() == 1
                                   ? mesh_quality.bodies[index].source_ordinals.front() : 0;
                    });
                if (!probe_note.empty()) notes.push_back("contact: " + probe_note);
                contact_opts.gap_probe = gap_probe.get();
            }
            if (per_body_material) contact_opts.pair_modulus = pair_modulus;
            contact_set = fea_contact_candidates(points, tets, nodes_per_elem, E_mpa,
                                                 contact_opts);
            if (!all_roller_dofs.empty() && contact_set.error.empty()) {
                // Rollers may run through a joint, as a symmetry plane does. Holding both of its faces
                // in the direction they press would carry the load past the joint.
                const auto rolls = [&](int node, std::size_t axis) {
                    return std::binary_search(all_roller_dofs.begin(), all_roller_dofs.end(),
                                              node * 3 + static_cast<int>(axis));
                };
                int across = 0;
                std::array<int, 2> bodies{};
                for (const ContactSpring& s : contact_set.springs)
                    for (std::size_t axis = 0; axis < 3; ++axis)
                        if (std::abs(s.normal[axis]) > 0.5 && rolls(s.a, axis) && rolls(s.b, axis)) {
                            ++across;
                            const auto body = [&](int node) {
                                return contact_opts.node_body_ordinal
                                           ? contact_opts.node_body_ordinal(node)
                                           : contact_set.component[static_cast<std::size_t>(node)] + 1;
                            };
                            bodies = {std::min(body(s.a), body(s.b)), std::max(body(s.a), body(s.b))};
                        }
                if (across > 0)
                    return json{{"ok", false},
                                {"error", "fea_static: a roller or symmetry fixture (dofs) holds both faces where "
                                          "body " + std::to_string(bodies[0]) + " and body " +
                                              std::to_string(bodies[1]) + " touch, in the direction they press "
                                              "on each other (" + std::to_string(across) + " points). The load would "
                                              "go into the fixture and not through the joint. Put it on a face that "
                                              "does not touch the other body."},
                                {"notes", notes}};
                contact_opts.roller_dofs = all_roller_dofs;
            contact_set = fea_contact_candidates(points, tets, nodes_per_elem, E_mpa, contact_opts);
            }
            contact_opts.gap_probe = nullptr;  // consumed; nothing below reads it
            if (contact_set.gap_beyond_max_pairs > 0)
                notes.push_back(
                    std::to_string(contact_set.gap_beyond_max_pairs) +
                    " candidate pair(s) the mesh facets placed within max_gap_mm are "
                    "further apart than that on the CAD faces and were dropped");
            if (contact_set.gap_fallback_nodes > 0)
                notes.push_back(
                    std::to_string(contact_set.gap_fallback_nodes) +
                    " interface node(s) had no CAD face to measure against (repaired "
                    "or dissolved mesh region); their pairs kept the facet gap");
            if (!contact_set.error.empty())
                return json{{"ok", false},
                            {"error", "fea_static: " + contact_set.error},
                            {"notes", notes}};
            auto body_ordinal = [&](int node) {
                return contact_opts.node_body_ordinal ? contact_opts.node_body_ordinal(node)
                    : contact_set.component[static_cast<size_t>(node)] + 1;
            };
            auto describe_interfaces = [&](const char* kind, const auto& springs,
                                           const std::vector<std::array<int, 2>>& declared) {
                struct Facts { int pairs = 0; double area = 0; };
                std::map<std::array<int, 2>, Facts> facts;
                for (const auto& s : springs) {
                    const int a = body_ordinal(s.a), b = body_ordinal(s.b);
                    auto& f = facts[{std::min(a, b), std::max(a, b)}];
                    ++f.pairs;
                    f.area += s.area_mm2;
                }
                for (const auto& [pair, f] : facts)
                    interface_packet[kind].push_back(json{{"a", pair[0]}, {"b", pair[1]},
                        {"pairs", f.pairs}, {"area_mm2", round_nd(f.area, 6)}});
                // Bodies that the mesher joined into one carry the number of the first.
                const auto carried_by = [&](int ordinal) {
                    for (const auto& body : mesh_quality.bodies)
                        if (std::find(body.source_ordinals.begin(), body.source_ordinals.end(), ordinal) != body.source_ordinals.end())
                            return body.source_ordinals.front();
                    return ordinal;
                };
                std::set<std::array<int, 2>> seen;
                std::string missing;
                for (auto pair : declared) {
                    std::sort(pair.begin(), pair.end());
                    const int a = carried_by(pair[0]), b = carried_by(pair[1]);
                    if (a == b || facts.count({std::min(a, b), std::max(a, b)}) || !seen.insert(pair).second) continue;
                    interface_packet["unmatched"].push_back(json{{"a", pair[0]},
                        {"b", pair[1]}, {"type", kind}});
                    missing += (missing.empty() ? "" : ", ") + std::to_string(pair[0]) + " and " + std::to_string(pair[1]);
                }
                return missing;
            };
            const std::string not_bonded = describe_interfaces("bonded", contact_set.bonded, contact_opts.bonded_pairs);
            never_touch = describe_interfaces("contact", contact_set.springs, contact_opts.contact_pairs);
            if (!not_bonded.empty())
                return json{{"ok", false},
                            {"error", "fea_static: interfaces.bonded names bodies " + not_bonded +
                                          ", but no faces of theirs lie close enough to bond. Check the body numbers, "
                                          "and set bond_gap_mm or contact.max_gap_mm above the gap between them."},
                            {"contact", {{"enabled", true}, {"interfaces", interface_packet}}},
                            {"notes", notes}};
            for (ContactSpring& s : contact_set.springs)
                s.friction = contact_friction.between(body_ordinal(s.a), body_ordinal(s.b));
            for (const auto& [pair, coefficient] : contact_friction.pairs) {
                const bool touches = std::any_of(
                    contact_set.springs.begin(), contact_set.springs.end(), [&, p = pair](const ContactSpring& s) {
                        const int a = body_ordinal(s.a), b = body_ordinal(s.b);
                        return std::min(a, b) == p[0] && std::max(a, b) == p[1];
                    });
                if (!touches)
                    return json{{"ok", false},
                                {"error", "fea_static: contact.friction_pairs names bodies " +
                                              std::to_string(pair[0]) + " and " + std::to_string(pair[1]) +
                                              ", but no contact joins them. Check the body numbers and "
                                              "contact.max_gap_mm."},
                                {"contact", {{"enabled", true}, {"interfaces", interface_packet}}},
                                {"notes", notes}};
            }
            bond_ties = contact_set.bonded.size();
            bond_springs = contact_set.bond_springs;
            if (const std::string bad = welds.joined(contact_set, separate_parts); !bad.empty())
                return json{{"ok", false}, {"error", "fea_static: " + bad}, {"notes", notes}};
            if (contact_set.springs.empty() && !interfaces_enabled && weld_specs.empty())
                return json{
                    {"ok", false},
                    {"error", "fea_static: no contact pair was found within max_gap_mm = " +
                                  std::to_string(contact_opts.max_gap_mm) +
                                  " mm — the " + std::to_string(roots.size()) +
                                  " bodies in this mesh never come that close, or their "
                                  "facing surfaces are not opposed. Measure the real "
                                  "clearance and raise max_gap_mm to just above it."},
                    {"notes", notes}};
            contact_enabled = !contact_set.springs.empty();
            if (contact_enabled && directions)
                return json{{"ok", false}, {"error", std::string("fea_static: contact cannot be used here yet: ") + kOneSolid}, {"notes", notes}};
            if (contact_enabled) {
            // ── A selection must not SPAN the interface (sim/fea_selection.h) ──
            // Decided the moment both halves are known — the resolved BC nodes and
            // the candidate set that says which bodies are in contact — and BEFORE
            // the resolution guard, because this is an ill-posed STUDY and not an
            // under-resolved mesh: refining the interface of a study whose fixture
            // holds both sides of it just buys a finer non-answer.
            for (std::size_t i = 0; i < fixture_selections.size(); ++i) {
                // fixture_labels is pushed before fixture_selections in the same
                // iteration, so the two are 1:1 — read once and use one value.
                const std::string& label = fixture_labels[i];
                const SelectionSpan span = selection_spans_contact(
                    "fixture", label, fixture_selections[i], contact_set);
                if (!span.spans) continue;
                return json{
                    {"ok", false},
                    {"error", "fea_static: " + span.message},
                    {"selection_spans_contact",
                     json{{"kind", "fixture"},
                          {"selector", label},
                          {"bodies", json::array({span.body_a, span.body_b})},
                          {"nodes_captured",
                           json::array({span.captured_a, span.captured_b})},
                          {"body_nodes",
                           json::array({span.body_a_nodes, span.body_b_nodes})},
                          {"median_gap_mm", round_nd(contact_set.median_gap0_mm, 6)},
                          {"min_gap_mm", round_nd(contact_set.min_gap0_mm, 6)}}},
                    {"notes", notes}};
            }
            for (const auto& sel : load_selections) {
                const SelectionSpan span = selection_spans_contact(
                    "load", sel.first, sel.second, contact_set);
                if (!span.spans) continue;
                return json{
                    {"ok", false},
                    {"error", "fea_static: " + span.message},
                    {"selection_spans_contact",
                     json{{"kind", "load"},
                          {"selector", sel.first},
                          {"bodies", json::array({span.body_a, span.body_b})},
                          {"nodes_captured",
                           json::array({span.captured_a, span.captured_b})},
                          {"body_nodes",
                           json::array({span.body_a_nodes, span.body_b_nodes})},
                          {"median_gap_mm", round_nd(contact_set.median_gap0_mm, 6)},
                          {"min_gap_mm", round_nd(contact_set.min_gap0_mm, 6)}}},
                    {"notes", notes}};
            }
            // The active set STARTS at the pairs this mesh cannot tell from touching
            // (fea_contact.h kSeatFractionH); the loop seats the rest as the bodies
            // deform. Handing the solver every candidate instead made the seated
            // population run-to-run mesh luck on a nominally-touching fit.
            contact_solver_opts.seat_tolerance_mm = contact_set.seat_limit_mm;
            contact_solver_opts.interface_h_mm = contact_set.interface_h_mm;
            // Is this mesh even capable of describing the interface? The a-priori
            // clause (fea_contact.h ContactResolution) is decided here, BEFORE the
            // active-set solve: a solve cannot rescue an interface the mesh cannot
            // represent, and it would return a "converged" answer with a 0.0%
            // equilibrium error to dress up the artefact. The refusal carries the
            // discretization facts, which are the whole evidence for it.
            contact_resolution = fea_contact_resolution(contact_set);
            {
                char text[448];
                if (criterion_is(contact_resolution.criterion, kCriterionPatchArea))
                    std::snprintf(
                        text, sizeof(text),
                        "contact interface element size %.4g mm on a %.4g mm^2 "
                        "candidate patch (the faces TOUCH — no clearance to resolve, "
                        "so resolution is judged as %.0f elements across the patch, "
                        "i.e. %.4g mm or finer); %d of %d candidate pair(s) seat "
                        "within the %.4g mm seat limit",
                        contact_resolution.h_interface_mm,
                        contact_resolution.candidate_area_mm2, kContactMinPatchElems,
                        contact_resolution.max_h_interface_mm,
                        contact_resolution.seatable_pairs,
                        contact_resolution.candidate_pairs,
                        contact_resolution.seat_limit_mm);
                else
                    std::snprintf(
                        text, sizeof(text),
                        "contact interface element size %.4g mm against a %.4g mm "
                        "closest approach on the %s (ratio %.1f; the mesh facets read "
                        "%.4g mm); %d of %d candidate pair(s) seat within the %.4g mm "
                        "seat limit",
                        contact_resolution.h_interface_mm, contact_resolution.gap_mm,
                        contact_resolution.gap_analytic ? "CAD faces" : "mesh facets",
                        contact_resolution.ratio, contact_resolution.gap_facet_mm,
                        contact_resolution.seatable_pairs,
                        contact_resolution.candidate_pairs,
                        contact_resolution.seat_limit_mm);
                notes.push_back(text);
            }
            if (contact_resolution.closed_fit_pairs > 0)
                notes.push_back(std::string("closed_fit: ") + kClosedFitNote);
            if (contact_set.initial_penetration_max_mm > 0.0) {
                char pen[608];
                std::snprintf(
                    pen, sizeof(pen),
                    "contact: candidate pairs sit up to %.4g mm INSIDE each other, "
                    "measured on the %s — %s. It is CLAMPED to a touching gap, so no "
                    "k*penetration preload enters the solve (unclamped it was 56 kN "
                    "through 11 pairs on the case that found this, reported as "
                    "3.0e6 MPa of contact pressure for a 1500 N load)",
                    contact_set.initial_penetration_max_mm,
                    contact_resolution.gap_analytic ? "CAD faces" : "mesh facets",
                    contact_resolution.gap_analytic
                        ? "so the two solids really do interfere, which is a "
                          "modelling defect no contact idealization can absorb"
                        : "which on a curved or nominally-touching fit is the "
                          "discretization's own surface error, not a press fit");
                notes.push_back(pen);
                if (contact_resolution.gap_analytic && contact_set.initial_penetration_max_mm > 1e-3) {
                    std::snprintf(pen, sizeof(pen),
                                  "parts_overlap: two parts overlap by up to %.3g mm in the CAD. The study takes them as just "
                                  "touching, so the pressure of a press fit is missing from the result. Move the parts apart, "
                                  "or check a press fit by hand.",
                                  contact_set.initial_penetration_max_mm);
                    contact_doubts.push_back(pen);
                }
            }
            // Welds carry the load, so what is left of the faces between them may be coarse. Other parts that only
            // touch have no weld to carry it.
            if (!contact_resolution.resolved && !weld_specs.empty()) {
                contact_resolution.resolved = true;
                const std::vector<int> beads = welds.under_beads();
                const std::unordered_set<int> under(beads.begin(), beads.end());
                std::unordered_set<int> touching, welded;
                for (const ContactSpring& s : contact_set.springs) {
                    touching.insert(s.group);
                    if (under.count(s.a) || under.count(s.b)) welded.insert(s.group);
                }
                if (touching.size() > welded.size())
                    contact_doubts.push_back("contact_coarse: the elements are too large for the contact between parts that no weld "
                                             "joins, so the force and pressure there can be far off. Set Element size at contact "
                                             "(contact.interface_size_mm) to a smaller value.");
            }
            if (!contact_resolution.resolved)
                return json{
                    {"ok", false},
                    {"error", "fea_static: " + contact_resolution.reason},
                    {"contact",
                     json{{"enabled", true},
                          {"max_gap_mm", contact_opts.max_gap_mm},
                          {"penalty_scale", contact_opts.penalty_scale},
                          {"max_iterations", contact_solver_opts.max_iterations},
                          {"interfaces", interface_packet},
                          {"interface_size_mm", contact_interface_size},
                          {"candidate_pairs",
                           static_cast<int>(contact_set.springs.size())},
                          {"candidate_area_mm2",
                           round_nd(contact_set.candidate_area_mm2, 6)},
                          {"contact_pressure_reliable", false},
                          {"resolution", contact_resolution_json(contact_resolution)}}},
                    {"notes", notes}};
            notes.push_back(
                "unilateral contact: " + std::to_string(contact_set.springs.size()) +
                " candidate pair(s) across " +
                std::to_string(contact_set.group_components.size()) +
                " body pair(s) (gap <= " + std::to_string(contact_opts.max_gap_mm) +
                " mm), " + (contact_friction.any() ? "sticking and sliding points found with the friction law"
                                                   : "frictionless normal penalty, active set solved per iteration"));
            if (std::getenv("CHUDWARE_FEA_BOND_GAP_MM"))
                notes.push_back(
                    "CHUDWARE_FEA_BOND_GAP_MM is set but IGNORED: this study requested "
                    "contact, which cannot carry the tension a bonded tie would");
            }
        } else if (roots.size() > 1) {
            double gap_mm = 0.0;
            if (study.contains("bond_gap_mm")) {
                if (!study["bond_gap_mm"].is_number() ||
                    !std::isfinite(study["bond_gap_mm"].get<double>()) ||
                    study["bond_gap_mm"].get<double>() < 0.0)
                    return json{{"ok", false},
                                {"error", "fea_static: bond_gap_mm must be a finite "
                                          "non-negative number"}};
                gap_mm = study["bond_gap_mm"].get<double>();
            } else if (const char* env = std::getenv("CHUDWARE_FEA_BOND_GAP_MM")) {
                char* end = nullptr;
                const double parsed = std::strtod(env, &end);
                if (end == env || *end != '\0' || !std::isfinite(parsed) || parsed < 0.0)
                    return json{{"ok", false},
                                {"error", "fea_static: CHUDWARE_FEA_BOND_GAP_MM must be "
                                          "a finite non-negative number"}};
                gap_mm = parsed;
            }
            if (gap_mm > 0.0) {
                // Faces that lie over each other are glued over those faces.
                ContactCandidateOptions over_faces;
                over_faces.max_gap_mm = gap_mm;
                over_faces.default_interface = InterfaceKind::Bonded;
                over_faces.roller_dofs = all_roller_dofs;
                if (per_body_material) over_faces.pair_modulus = pair_modulus;
                ContactCandidateSet glued = fea_contact_candidates(points, tets, nodes_per_elem, E_mpa, over_faces);
                if (!glued.error.empty())
                    return json{{"ok", false}, {"error", "fea_static: " + glued.error}, {"notes", notes}};
                bond_springs = std::move(glued.bond_springs);
                const auto parts_of = [&](int a, int b) {
                    const int ra = find(a), rb = find(b);
                    return std::pair<int, int>{std::min(ra, rb), std::max(ra, rb)};
                };
                std::set<std::pair<int, int>> joined;
                for (const GluedPiece& s : glued.bonded) joined.insert(parts_of(s.a, s.b));
                // Parts that only meet along an edge or at a corner are tied from node to node.
                // Characteristic element length for the tie stiffness scale: mean first-edge
                // length over a sample of elements (corner 0 -> corner 1).
                double h_sum = 0.0;
                int h_n = 0;
                const int h_step = std::max(1, n_el / 1000);
                for (int e = 0; e < n_el; e += h_step) {
                    const int a = tets[static_cast<size_t>(e) * npe_i];
                    const int b = tets[static_cast<size_t>(e) * npe_i + 1];
                    const double ddx = points[a * 3] - points[b * 3];
                    const double ddy = points[a * 3 + 1] - points[b * 3 + 1];
                    const double ddz = points[a * 3 + 2] - points[b * 3 + 2];
                    h_sum += std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
                    ++h_n;
                }
                const double char_len =
                    (h_n > 0 && h_sum > 0.0) ? (h_sum / h_n) : 1.0;
                // Spatial hash (cell = gap): each node ties to its nearest node in every
                // other component within the requested gap; pairs are deduplicated.
                const double cell = gap_mm;
                auto cell_key = [&](double x, double y, double z) {
                    const long long ix = static_cast<long long>(std::floor(x / cell));
                    const long long iy = static_cast<long long>(std::floor(y / cell));
                    const long long iz = static_cast<long long>(std::floor(z / cell));
                    return (ix * 73856093LL) ^ (iy * 19349663LL) ^
                           (iz * 83492791LL);
                };
                std::unordered_map<long long, std::vector<int>> grid;
                grid.reserve(static_cast<size_t>(n_nodes_i));
                for (int i = 0; i < n_nodes_i; ++i)
                    grid[cell_key(points[i * 3], points[i * 3 + 1],
                                  points[i * 3 + 2])]
                        .push_back(i);
                std::set<std::pair<int, int>> tied;
                const BondTies ties(points, tets, nodes_per_elem);
                for (int i = 0; i < n_nodes_i; ++i) {
                    const int ci = find(i);
                    const double xi = points[i * 3], yi = points[i * 3 + 1],
                                 zi = points[i * 3 + 2];
                    std::unordered_map<int, std::pair<double, int>> best_per_root;
                    for (int ox = -1; ox <= 1; ++ox)
                        for (int oy = -1; oy <= 1; ++oy)
                            for (int oz = -1; oz <= 1; ++oz) {
                                const auto it = grid.find(cell_key(
                                    xi + ox * cell, yi + oy * cell, zi + oz * cell));
                                if (it == grid.end()) continue;
                                for (int j : it->second) {
                                    const int cj = find(j);
                                    if (cj == ci || joined.count(parts_of(i, j)) != 0) continue;
                                    const double dx2 = points[j * 3] - xi;
                                    const double dy2 = points[j * 3 + 1] - yi;
                                    const double dz2 = points[j * 3 + 2] - zi;
                                    const double d2 =
                                        dx2 * dx2 + dy2 * dy2 + dz2 * dz2;
                                    if (d2 > gap_mm * gap_mm) continue;
                                    auto bit = best_per_root.find(cj);
                                    if (bit == best_per_root.end() ||
                                        d2 < bit->second.first)
                                        best_per_root[cj] = {d2, j};
                                }
                            }
                    for (const auto& kv : best_per_root) {
                        const int best = kv.second.second;
                        if (tied.emplace(std::min(i, best), std::max(i, best)).second)
                            ties.add(i, best, pair_modulus(i, best) * char_len, bond_springs);
                    }
                }
                bond_ties = glued.bonded.size() + tied.size();
                notes.push_back(
                    "assembly mesh has " + std::to_string(roots.size()) +
                    " disconnected component(s): " +
                    std::to_string(bond_ties) +
                    " explicit bonded gap tie(s) added (gap <= " +
                    std::to_string(gap_mm) + " mm)");
            } else {
                notes.push_back(
                    "assembly mesh has " + std::to_string(roots.size()) +
                    " disconnected component(s); no bonded contact was requested");
            }
        }

        // Every component must have an explicit stiffness path to a fixture. The gap
        // ties above are the only contact idealization this study requested; never
        // invent longer bridges or ground a floating part, because both change the
        // model while presenting the result as a physical solve.
        std::vector<int> super(comp);
        std::function<int(int)> sfind = [&](int x) {
            while (super[static_cast<size_t>(x)] != x) {
                super[static_cast<size_t>(x)] =
                    super[static_cast<size_t>(super[static_cast<size_t>(x)])];
                x = super[static_cast<size_t>(x)];
            }
            return x;
        };
        for (const BondSpring& s : bond_springs) {
            const int a = sfind(s.a), b = sfind(s.b);
            if (a != b)
                super[static_cast<size_t>(std::max(a, b))] = std::min(a, b);
        }
        // A component held ONLY by contact candidates is REACHABLE for this gate — the
        // active-set solve is what decides whether those pairs are touching, and it
        // refuses on its own if they all separate. But such a component is held by an
        // idealization the reader must see, so it is named in the packet.
        {
            std::unordered_set<int> bond_anchored;
            for (int nid : fixed_nodes) bond_anchored.insert(sfind(nid));
            std::vector<int> pre_contact_root(static_cast<size_t>(n_nodes_i));
            for (int i = 0; i < n_nodes_i; ++i) pre_contact_root[static_cast<size_t>(i)] = sfind(i);
            // Rollers and symmetry planes can hold a body alone, if they stop every shift and turn.
            std::set<int> on_rollers;
            for (int nid : roller_nodes) on_rollers.insert(sfind(nid));
            for (int root : on_rollers) {
                std::vector<std::uint8_t> own(points.size() / 3, 0), stops(points.size(), 0);
                for (std::size_t i = 0; i < own.size(); ++i)
                    own[i] = referenced[i] && pre_contact_root[i] == root;
                for (int d : roller_dofs)
                    if (own[static_cast<std::size_t>(d / 3)]) stops[static_cast<std::size_t>(d)] = 1;
                for (const BondSpring& s : ground.springs)
                    for (std::size_t d = 0; d < 3 && own[static_cast<std::size_t>(s.a)]; ++d)
                        if (s.k[4 * d] > 0.0) stops[3 * static_cast<std::size_t>(s.a) + d] = 1;
                if (rigid_body_rank_points(points, own, stops) == 6) bond_anchored.insert(root);
            }
            for (const ContactSpring& s : contact_set.springs) {
                const int a = sfind(s.a), b = sfind(s.b);
                if (a != b)
                    super[static_cast<size_t>(std::max(a, b))] = std::min(a, b);
            }
            if (!contact_set.springs.empty()) {
                std::unordered_set<int> now_anchored;
                for (int nid : fixed_nodes) now_anchored.insert(sfind(nid));
                for (int nid : roller_nodes) now_anchored.insert(sfind(nid));
                std::set<int> only;
                for (int i = 0; i < n_nodes_i; ++i) {
                    const int comp_id = i < static_cast<int>(contact_set.component.size())
                                            ? contact_set.component[static_cast<size_t>(i)]
                                            : -1;
                    if (comp_id < 0) continue;
                    if (bond_anchored.count(pre_contact_root[static_cast<size_t>(i)])) continue;
                    if (now_anchored.count(sfind(i))) only.insert(comp_id);
                }
                held_by_contact_only.assign(only.begin(), only.end());
            }
        }
        std::unordered_set<int> anchored;
        for (int nid : fixed_nodes) anchored.insert(sfind(nid));
        // Roller nodes anchor too: the rigid-body rank check above already refused a
        // set of rollers that leaves the part free.
        for (int nid : roller_nodes) anchored.insert(sfind(nid));
        // Same `referenced` mask as the component count above: a node no element
        // references is eliminated by fea_static (zero rows, never a rigid mode),
        // so it is not a floating component either.
        std::unordered_set<int> floating;
        for (int i = 0; i < n_nodes_i; ++i) {
            if (!referenced[static_cast<size_t>(i)]) continue;
            const int root = sfind(i);
            if (!anchored.count(root)) floating.insert(root);
        }
        mesh_quality.unfixed_components = static_cast<int>(floating.size());
        if (!floating.empty()) {
            // ── Name the island, don't just count it ───────────────────────
            // "3 connected component(s) with no fixture" told a reader nothing
            // they could act on: not WHICH body floated, and not whether it was
            // 1 mm from the structure (a missing weld / an undeclared contact)
            // or 200 mm away (the wrong bodies were isolated). Both are
            // knowable here — the mesher records which STEP solid ordinals went
            // into each meshed body (mesher.h MeshOut::Body), and the distance
            // to the nearest FIXTURED body is a min over nodes. This runs only
            // on the refusal path, so the O(n) sweep costs nothing that matters.
            struct Island {
                std::vector<int> ordinals;
                int nodes = 0;
                double gap_mm = std::numeric_limits<double>::infinity();
                std::vector<int> nearest_ordinals;
            };
            std::unordered_map<int, Island> islands;
            islands.reserve(floating.size());
            const auto body_ordinals_of = [&](int node) {
                for (const auto& body : mesh_quality.bodies)
                    if (node >= body.node_begin && node < body.node_end)
                        return body.source_ordinals;
                return std::vector<int>{};
            };
            std::vector<int> island_nodes;
            for (int i = 0; i < n_nodes_i; ++i) {
                if (!referenced[static_cast<size_t>(i)]) continue;
                const int root = sfind(i);
                if (!floating.count(root)) continue;
                Island& island = islands[root];
                if (island.ordinals.empty()) island.ordinals = body_ordinals_of(i);
                ++island.nodes;
                island_nodes.push_back(i);
            }
            // One pass over the anchored nodes against every island node: the
            // islands are what is small here (they are why the study is being
            // refused), so this is |anchored| x |island nodes| with no build-up.
            for (int j = 0; j < n_nodes_i; ++j) {
                if (!referenced[static_cast<size_t>(j)]) continue;
                const int root = sfind(j);
                if (floating.count(root)) continue; // another island, not a fixture
                const double jx = points[static_cast<size_t>(j) * 3];
                const double jy = points[static_cast<size_t>(j) * 3 + 1];
                const double jz = points[static_cast<size_t>(j) * 3 + 2];
                for (int i : island_nodes) {
                    const double dx = points[static_cast<size_t>(i) * 3] - jx;
                    const double dy = points[static_cast<size_t>(i) * 3 + 1] - jy;
                    const double dz = points[static_cast<size_t>(i) * 3 + 2] - jz;
                    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    Island& island = islands[sfind(i)];
                    if (d < island.gap_mm) {
                        island.gap_mm = d;
                        island.nearest_ordinals = body_ordinals_of(j);
                    }
                }
            }
            const auto ordinal_text = [](const std::vector<int>& ordinals) {
                if (ordinals.empty()) return std::string("unattributed");
                std::string text;
                for (std::size_t k = 0; k < ordinals.size(); ++k) {
                    if (k) text += "+";
                    text += std::to_string(ordinals[k]);
                }
                return text;
            };
            std::string message =
                "fea_static: mesh has " + std::to_string(floating.size()) +
                " connected component(s) with no fixture: rigid-body motion";
            json island_json = json::array();
            int shown = 0;
            for (const auto& entry : islands) {
                const Island& island = entry.second;
                json record{{"body_ordinals", island.ordinals},
                            {"nodes", island.nodes}};
                if (std::isfinite(island.gap_mm)) {
                    record["gap_to_nearest_fixed_body_mm"] =
                        round_nd(island.gap_mm, 6);
                    record["nearest_fixed_body_ordinals"] =
                        island.nearest_ordinals;
                }
                island_json.push_back(std::move(record));
                if (shown++ >= 4) continue; // the text names the first five
                message += shown == 1 ? ". Island(s): " : "; ";
                message += "body " + ordinal_text(island.ordinals) + " (" +
                           std::to_string(island.nodes) + " node(s))";
                if (std::isfinite(island.gap_mm)) {
                    char gap[160];
                    std::snprintf(gap, sizeof(gap),
                                  " sits %.4g mm from the nearest fixtured body "
                                  "(body %s)",
                                  island.gap_mm,
                                  ordinal_text(island.nearest_ordinals).c_str());
                    message += gap;
                }
            }
            message +=
                ". Remedies, in order: weld/union the bodies in CAD if that gap "
                "is not real (solids that share a face within 1e-3 mm are fused for "
                "meshing automatically, solids that touch along a line are not), declare the interface with `contact` "
                "(max_gap_mm above the gap) or `bond_gap_mm`, fixture the island, "
                "or re-isolate the study without it";
            if (!bond_springs.empty())
                message += ". " + std::to_string(bond_ties) +
                           " explicit bonded gap tie(s) were added and still did not "
                           "reach a fixtured component; raise bond_gap_mm only when that "
                           "contact is physically intended";
            if (!contact_set.springs.empty())
                message += ". " + std::to_string(contact_set.springs.size()) +
                           " contact candidate pair(s) were found and still did not "
                           "reach a fixtured component; raise contact.max_gap_mm only "
                           "when that interface really is that close";
            json failure{
                {"ok", false},
                {"error", message},
                {"unfixed_islands", std::move(island_json)},
                {"mesh_quality",
                 detail::mesh_quality_json(
                     mesh_quality, points.size() / 3,
                     tets.size() / static_cast<std::size_t>(nodes_per_elem),
                     nodes_per_elem)},
                {"notes", notes}};
            if (contact_enabled || interfaces_enabled)
                failure["contact"] = json{{"enabled", contact_enabled},
                    {"interfaces", interface_packet},
                    {"penalty_scale", contact_opts.penalty_scale},
                    {"max_iterations", contact_solver_opts.max_iterations}};
            return failure;
        }
    }
    const auto material_at = [&](int node) {
        json m = scalar_material;
        if (const size_t body = node_body_index(node); per_body_material && body < mesh_quality.bodies.size()) {
            const std::string key = std::to_string(mesh_quality.bodies[body].source_ordinals.front());
            const json& entries = material_input["per_body"];
            m = entries.contains(key) ? entries[key] : material_input["default"];
        }
        mechanical::CalcMaterial out;
        if (m.contains("name") && m["name"].is_string()) out.name = m["name"].get<std::string>();
        out.E = m["E_mpa"].get<double>();
        out.nu = m["nu"].get<double>();
        out.yield = out.ultimate = yield_for_solve(m);
        return out;
    };
    std::vector<FeaBolt> bolts;
    int coarse_seats = 0;           // bolts under whose heads an element is about as wide as the ring that presses
    double widest_seat_mm = 0.0, seat_size_mm = std::numeric_limits<double>::infinity();
    if (!bolt_specs.empty() && !contact_enabled)
        return json{{"ok", false},
                    {"error", "fea_static: the bolted parts do not touch, so there is nothing to clamp"},
                    {"notes", notes}};
    for (const BoltSpec& spec : bolt_specs) {
        double size = 0.0;  // of the elements under the head or the nut, the larger one: the edge of an equal-sided triangle as large
        const auto face_weights = [&](const std::unordered_set<int>& nodes, const BoltSeat* seat) {
            std::vector<double> w(points.size() / 3, 0.0), nw(points.size(), 0.0);
            std::string fold;
            double covered = 0.0, weighted = 0.0;
            if (seat)
                visit_selected_boundary_faces<false>(points, tets, nodes_per_elem, nodes, fold,
                                                     [&](const BoundaryFacet& f) {
                                                         const double before = std::accumulate(f.nodes.begin(), f.nodes.begin() + f.node_count, 0.0, [&](double sum, int i) { return sum + w[static_cast<std::size_t>(i)]; });
                                                         add_covered_area(points, f, *seat, w);
                                                         const double after = std::accumulate(f.nodes.begin(), f.nodes.begin() + f.node_count, 0.0, [&](double sum, int i) { return sum + w[static_cast<std::size_t>(i)]; });
                                                         covered += after - before;
                                                         weighted += (after - before) * std::sqrt(f.area_mm2 / (0.25 * std::sqrt(3.0)));
                                                     });
            else
                accumulate_face_weights(points, tets, nodes_per_elem, nodes, w, nw, fold);
            if (covered > 0.0) size = std::max(size, weighted / covered);
            return w;
        };
        std::string error;
        bolts.emplace_back();
        if (!seat_bolt(spec, points, face_weights, chudware::sim::seat_nodes_in_matrix(bolt_specs.size(), tightened != nullptr),
                       bolts.back(), error))
            return json{{"ok", false}, {"error", "fea_static: " + error}, {"notes", notes}};
        if (1.5 * size > spec.seat_radius) {
            ++coarse_seats;
            widest_seat_mm = std::max(widest_seat_mm, size);
            seat_size_mm = std::min(seat_size_mm, 0.5 * spec.seat_radius);
        }
        const Eigen::Vector3d along =
            (Eigen::Vector3d::Map(spec.head.data()) - Eigen::Vector3d::Map(spec.nut.data())).normalized();
        for (int node : bolts.back().seat_nodes)
            for (int d = 0; d < 3; ++d)
                if (std::abs(along[d]) < 0.5 &&
                    std::binary_search(all_roller_dofs.begin(), all_roller_dofs.end(), node * 3 + d))
                    return json{{"ok", false},
                                {"error", "fea_static: bolt " + std::to_string(bolts.size()) + " lies on a symmetry "
                                          "plane or roller, so only a piece of it is in the model while its whole "
                                          "clamp force would act. Cut the part between the bolts, or model it whole."},
                                {"notes", notes}};
        // The study has no ultimate strength, but a material from the library has one there.
        std::map<size_t, double> of_body;
        for (int node : bolts.back().seat_nodes) {
            const auto [ratio, is_new] = of_body.try_emplace(node_body_index(node), 1.0);
            if (!is_new) continue;
            const mechanical::CalcMaterial used = material_at(node);
            try {
                const mechanical::CalcMaterial known = mechanical::calc_material(used.name);
                if (std::abs(known.yield - used.yield) < 0.01 * used.yield)
                    ratio->second = std::max(1.0, known.ultimate / known.yield);
            } catch (const mechanical::MechError&) {
            }
        }
        bolts.back().ultimate_over_yield =
            std::min_element(of_body.begin(), of_body.end(),
                             [](const auto& a, const auto& b) { return a.second < b.second; })->second;
    }
    if (!weld_specs.empty())
        welds.soften(material_at, FeaMaterial{E_mpa, nu, yield_mpa, fea_density(scalar_material)}, element_materials);
    if (contact_enabled && bolts.empty() && !contact_friction.any() && !held_by_contact_only.empty()) {
        std::vector<std::array<double, 3>> component_loads(contact_set.n_components);
        std::vector<bool> bonded_component(contact_set.n_components, false);
        for (std::size_t node = 0; node < contact_set.component.size(); ++node) {
            const int component = contact_set.component[node];
            if (component < 0) continue;
            for (int axis = 0; axis < 3; ++axis)
                component_loads[component][axis] += nodal_forces[node * 3 + axis];
        }
        for (const auto& bond : bond_springs) {
            const int a = contact_set.component[bond.a], b = contact_set.component[bond.b];
            if (a >= 0) bonded_component[a] = true;
            if (b >= 0) bonded_component[b] = true;
        }
        for (int d : roller_dofs)  // the roller takes this part of the load
            if (const int component = contact_set.component[static_cast<std::size_t>(d / 3)]; component >= 0)
                component_loads[component][static_cast<std::size_t>(d % 3)] = 0.0;
        for (int component : held_by_contact_only) {
            // A floating bonded cluster must be tested as a whole, not as each
            // constituent solid. Leave that case to the existing full solve.
            if (bonded_component[component]) continue;
            const auto cone = fea_contact_support_cone(
                contact_set, component, component_loads[component]);
            if (!cone.excludes_load) continue;
            json pair = json::array();
            if (cone.group >= 0) {
                for (const auto& spring : contact_set.springs) {
                    if (spring.group != cone.group) continue;
                    const int a = contact_opts.node_body_ordinal
                        ? contact_opts.node_body_ordinal(spring.a)
                        : contact_set.component[spring.a] + 1;
                    const int b = contact_opts.node_body_ordinal
                        ? contact_opts.node_body_ordinal(spring.b)
                        : contact_set.component[spring.b] + 1;
                    pair = json::array({std::min(a, b), std::max(a, b)});
                    break;
                }
            }
            const char axis = "XYZ"[cone.separating_axis];
            char evidence[416];
            std::snprintf(evidence, sizeof(evidence),
                "cannot carry the applied resultant: all admissible contact normals "
                "share sign in %c (supported arc %.1f degrees, load direction "
                "[%+.3g,%+.3g,%+.3g]); no equilibrium without friction or an opposing "
                "bearing surface. Refining the clearance cannot supply the missing reaction",
                axis, cone.supported_arc_deg, cone.load_direction[0],
                cone.load_direction[1], cone.load_direction[2]);
            std::string reason = "contact pair " + pair.dump() + " " + evidence;
            if (std::abs(cone.load_direction[cone.separating_axis]) > 0.99)
                reason = "contact separated: " + reason;
            contact_resolution.resolved = false;
            contact_resolution.pressure_reliable = false;
            contact_resolution.reason = reason;
            contact_resolution.required_interface_size_mm = 0.0;
            json provenance = detail::provenance_json("chudware/fea_contact_preflight");
            provenance["governor"] = mesh_quality.governor;
            return json{
                {"ok", false}, {"error", reason},
                {"elapsed_s", std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - t_start).count()},
                {"n_elems", tets.size() / static_cast<std::size_t>(nodes_per_elem)},
                {"n_nodes", points.size() / 3},
                {"provenance", provenance},
                {"mesh_quality", detail::mesh_quality_json(mesh_quality, points.size() / 3,
                    tets.size() / static_cast<std::size_t>(nodes_per_elem), nodes_per_elem)},
                {"contact", {
                    {"enabled", true}, {"interfaces", interface_packet},
                    {"contact_pressure_reliable", false},
                    {"resolution", contact_resolution_json(contact_resolution)},
                    {"load_path_refusal", {
                        {"criterion", "normal_cone_excludes_load"}, {"bodies", pair},
                        {"axis", std::string(1, axis)}, {"supported_arc_deg", cone.supported_arc_deg},
                        {"normal_range", {{"min", cone.normal_min}, {"max", cone.normal_max}}},
                        {"load_direction", cone.load_direction},
                        {"normal_population", "candidate_superset_of_active"},
                        {"normal_source", contact_set.support_normal_analytic_pairs ==
                            static_cast<int>(contact_set.springs.size()) ? "cad_closest_points" :
                            contact_set.support_normal_analytic_pairs > 0 ? "cad_and_mesh" : "mesh_facets"}
                    }}
                }}
            };
        }
    }
    // ── A hanging FRAGMENT is a REFUSAL, in the same class as an unfixtured
    // component. `lonely_nodes_remaining` counts the nodes of element fragments —
    // elements glued to each other face-to-face — that touch the rest of their own
    // body at two corners or fewer: such a fragment rotates about that node or edge
    // at zero strain energy, so the stiffness is singular while every connectivity
    // check passes (the fragment does reach a fixture, through the one node it hangs
    // from). It is deliberately NOT the raw count of nodes used by a single element
    // (`single_element_nodes`) — a tet apex nobody else uses is fully constrained by
    // its own element, and 45 of the 51 such tips on the measured wheel mesh were
    // ordinary. That mesh: condition number 4e33 and a solve that returned a
    // plausible-looking 0.032 mm with a zero equilibrium residual. The mesher
    // dissolves these (mesh_quality.hanging_elems_dropped); anything left here is
    // not solvable, and a warning would only be as good as someone reading it.
    if (mesh_quality.lonely_nodes_remaining > 0) {
        // Say which mesh the caller has to act on from what they SENT, not from
        // whether the mesher happened to repair anything: a geometry mesh that
        // needed no repair also reports zero drops, and calling it "inline" pointed
        // the caller at arrays they never supplied.
        const bool inline_mesh = study.contains("points") &&
                                 study["points"].is_array() &&
                                 study.contains("tets") && study["tets"].is_array();
        std::string message =
            "fea_static: mesh has " +
            std::to_string(mesh_quality.lonely_nodes_remaining) +
            " node(s) on element fragment(s) that touch the rest of the body at two "
            "corners or fewer: such a fragment can rotate about that node or edge at "
            "zero strain energy, so the stiffness matrix is singular and any "
            "displacement or FoS from it is meaningless — including one that looks "
            "plausible and reports a zero equilibrium residual.";
        message += inline_mesh
                       ? " This is an inline mesh, which is never edited here: remove "
                         "the hanging elements from points/tets, or mesh from geometry "
                         "and let the mesher dissolve them."
                       : " The mesher dissolved " +
                             std::to_string(mesh_quality.hanging_elems_dropped) +
                             " hanging element(s) and these survived, which points at "
                             "the geometry rather than the size: repair the sliver "
                             "feature, or re-mesh with a size band that does not have "
                             "to straddle it.";
        return json{
            {"ok", false},
            {"error", message},
            {"mesh_quality",
             detail::mesh_quality_json(
                 mesh_quality, points.size() / 3,
                 tets.size() / static_cast<std::size_t>(nodes_per_elem),
                 nodes_per_elem)},
            {"notes", notes}};
    }
    // Governor admission: refuse a solve that would blow past the host's memory
    // budget with a clear, actionable error instead of OOM-crashing the process
    // (the GUI/MCP already render {"ok":false,"error"} gracefully).
    // Direct modes are admitted on the calibrated direct-factor RSS model, or, when that
    // solid-calibrated model refuses, on this mesh's own symbolic factorization (thin
    // walls fill far less than a solid of the same element count). When the
    // direct factorization does not fit, the study falls back to ICCG, whose storage
    // grows linearly with the mesh rather than with its fill; it is refused only when
    // even that bound is over budget, naming a mesh size that would fit.
    // ICCG is admitted inside the kernel, before pattern allocation and again on
    // measured free-DOF/nnz storage, not against a direct fill extrapolation.
    std::optional<chudware::sim::FeaIterativeSolverScope> iterative_fallback;
    bool iterative_first = false;         // where it is the quicker one, with the direct solver behind it
    std::string fallback_failure_advice;  // appended when the ICCG fallback fails
    std::string memory_note;  // published with the solve's progress and in solver_notes
    const auto joined_nodes = [&] {  // by a glued face, a contact or a bolt
        std::vector<std::array<int, 2>> out;
        out.reserve(bond_springs.size() + contact_set.springs.size());
        for (const auto& s : bond_springs) out.push_back({s.a, s.b});
        if (contact_enabled)
            for (const auto& s : contact_set.springs) append_couplings(s, out);
        for (const FeaBolt& b : bolts)
            for (std::size_t i = 0; i < b.in_matrix().nodes.size(); ++i)
                for (std::size_t j = i + 1; j < b.in_matrix().nodes.size(); ++j) out.push_back({b.in_matrix().nodes[i], b.in_matrix().nodes[j]});
        return out;
    };
    {
        std::string why;
        const size_t n_elems_est = tets.size() / static_cast<size_t>(nodes_per_elem);
        // The direct solve's best estimate: the element-count model, replaced by this
        // mesh's own factorization size once that has been analyzed.
        uint64_t direct_estimate =
            chudware::governor::fea_peak_bytes(n_elems_est, nodes_per_elem, 3);
        // The element-count model knows no contact and no bolts, which join nodes of both parts: two bolted plates of
        // 65,742 elements took 7.3 GB where it says 2.4. It admits them only with plenty to spare.
        const bool joined = contact_enabled || !bolts.empty();
        bool direct_fits = fea_static_uses_iccg() ||
                           (chudware::governor::admit_fea(n_elems_est, nodes_per_elem, 3,
                                                          "static FEA solve", why) &&
                            (!joined || chudware::governor::admit(6 * direct_estimate, "static FEA solve", why)));
        std::vector<std::array<int, 2>> coupled;
        if (!direct_fits) {
            // The element-count model carries a solid's 3-D fill. Before refusing or
            // switching solver, size the factor this mesh's graph actually fills: a thin
            // plate of the same element count needs a fraction of it.
            // Bond ties and contact candidates couple nodes no element does; they are
            // part of the graph the solver factors and can double its fill.
            coupled = joined_nodes();
            // The frequencies of a bolted joint follow on the same mesh and need more than its tightening.
            const uint64_t storage = tightened ? fea_modal_storage_bytes(tets, nodes_per_elem, points.size() / 3, 10, coupled)
                                               : fea_direct_storage_bytes(tets, nodes_per_elem, points.size() / 3, coupled);
            if (storage > 0) {
                const uint64_t resident = chudware::governor::process_rss_bytes();
                const uint64_t peak =
                    storage > UINT64_MAX - resident ? UINT64_MAX : storage + resident;
                if (!mesh_quality.governor.is_object()) mesh_quality.governor = json::object();
                mesh_quality.governor["symbolic_estimate_gb"] =
                    static_cast<double>(peak) / 1073741824.0;
                direct_estimate = joined ? peak : std::min(direct_estimate, peak);
                if (fprof) std::fprintf(stderr, "[fea] memory forecast %.2f GB with %.2f GB in use\n", peak / 1073741824.0, resident / 1073741824.0);
                std::string symbolic_why;
                if (chudware::governor::admit(peak, "static FEA solve (direct, symbolic)",
                                              symbolic_why)) {
                    direct_fits = true;
                    mesh_quality.governor["admitted_on"] = "symbolic_factor";
                    notes.push_back(
                        "memory: admitted on this mesh's symbolic factorization (" +
                        std::to_string(static_cast<long long>(peak / 1048576ull)) +
                        " MiB) rather than the solid-calibrated element-count estimate (" +
                        std::to_string(static_cast<long long>(
                            chudware::governor::fea_peak_bytes(n_elems_est, nodes_per_elem, 3) /
                            1048576ull)) +
                        " MiB)");
                } else {
                    char buf[160];
                    std::snprintf(buf, sizeof buf,
                                  " Sized on this mesh's own factorization, the direct solve "
                                  "still needs an estimated %.1f GB.",
                                  static_cast<double>(peak) / 1073741824.0);
                    if (joined) why = symbolic_why;  // six times the element-count model is no estimate
                    else why += buf;
                }
            }
        }
        if (!direct_fits) {
            if (!mesh_quality.governor.is_object()) mesh_quality.governor = json::object();
            auto refuse = [&](const std::string& error) {
                mesh_quality.governor["reason"] = "memory_admission";
                return json{{"ok", false}, {"error", error},
                            {"provenance", {{"governor", mesh_quality.governor}}}};
            };
            if (plastic_enabled)
                return refuse(why + " The iterative solver that would fit cannot carry "
                                    "plasticity, so this elastic-plastic study needs the "
                                    "direct factorization.");
            const uint64_t n_nodes_est = points.size() / 3;
            // This mesh's own adjacency; a thin wall's nodes have fewer neighbours
            // than a solid's (the 2 mm bracket: 25.6 per tet10 node, not 32).
            uint64_t node_pairs = fea_node_pairs(tets, nodes_per_elem, n_nodes_est);
            if (node_pairs == 0)  // malformed or unallocatable: a solid's adjacency
                node_pairs = n_nodes_est * (nodes_per_elem == 10 ? 16 : 13);
            uint64_t storage = fea_iccg_storage_bytes(n_nodes_est, n_elems_est, node_pairs);
            const uint64_t resident = chudware::governor::process_rss_bytes();
            // The kernel factors the corner nodes of ten-node elements where that fits. Otherwise,
            // and for other elements, it takes groups of nodes, which the bound above covers.
            if (nodes_per_elem == 10)
                if (const uint64_t with_corners =
                        fea_two_level_storage_bytes(tets, n_nodes_est, node_pairs, coupled);
                    with_corners > 0) {
                    std::string ignored;
                    const bool corners = with_corners <= UINT64_MAX - resident &&
                                         chudware::governor::admit(with_corners + resident,
                                                                   "static FEA solve (two-level)", ignored);
                    storage = corners ? with_corners : std::min(storage, with_corners);
                }
            const uint64_t iterative_peak =
                storage > UINT64_MAX - resident ? UINT64_MAX : storage + resident;
            mesh_quality.governor["iterative_estimate_gb"] =
                static_cast<double>(iterative_peak) / 1073741824.0;
            std::string iterative_why;
            if (!chudware::governor::admit(iterative_peak, "static FEA solve (iterative)",
                                           iterative_why)) {
                const double budget =
                    static_cast<double>(chudware::governor::budget_bytes());
                const double room = budget - static_cast<double>(resident);
                double size_mm = study.value("target_size_mm", 0.0);
                if (!(size_mm > 0.0)) size_mm = mesh_quality.edge_typical_mm;
                std::string advice;
                if (room > 0.0 && size_mm > 0.0) {
                    // The finer of the two sizes that fit: ICCG's storage goes with
                    // the node count, the direct factor with the calibrated element
                    // limit. Counts go as size^-3 on solids but only size^-2 on thin
                    // walls, whose thickness keeps its layers; size^-2 fits both.
                    double coarser =
                        1.1 * size_mm * std::sqrt(static_cast<double>(storage) / room);
                    const uint64_t direct_limit = chudware::governor::fea_element_limit(
                        chudware::governor::budget_bytes(), nodes_per_elem, 3);
                    if (direct_limit > 0)
                        coarser = std::min(
                            coarser, 1.1 * size_mm *
                                         std::sqrt(static_cast<double>(n_elems_est) /
                                                   static_cast<double>(direct_limit)));
                    char buf[160];
                    std::snprintf(buf, sizeof buf,
                                  " A mesh size of about %.2g mm (now %.2g mm) should fit.",
                                  coarser, size_mm);
                    advice = buf;
                    mesh_quality.governor["suggested_mesh_size_mm"] = coarser;
                }
                return refuse(why + " Neither does the solver that needs less: " +
                              iterative_why + "." + advice);
            }
            iterative_fallback.emplace();
            mesh_quality.governor["solver_fallback"] = "iccg";
            {
                // An iterative solver cannot promise convergence; if it fails, say why it was used
                // and which mesh the direct solver would take instead (counts taken
                // as size^-2, which also holds for thin walls).
                fallback_failure_advice =
                    " An iterative solver was used because the direct factorization needs more "
                    "memory than the budget allows.";
                memory_note =
                    "This computer is short of memory for the usual solver on this mesh, so the study "
                    "uses one that needs less. The result is just as accurate.";
                double size_mm = study.value("target_size_mm", 0.0);
                if (!(size_mm > 0.0)) size_mm = mesh_quality.edge_typical_mm;
                const uint64_t direct_limit = chudware::governor::fea_element_limit(
                    chudware::governor::budget_bytes(), nodes_per_elem, 3);
                if (direct_limit > 0 && size_mm > 0.0) {
                    const double coarser =
                        1.1 * size_mm * std::sqrt(static_cast<double>(n_elems_est) /
                                                  static_cast<double>(direct_limit));
                    char buf[160];
                    std::snprintf(buf, sizeof buf,
                                  " A mesh size of about %.2g mm (now %.2g mm) fits the "
                                  "direct solver.", coarser, size_mm);
                    fallback_failure_advice += buf;
                }
            }
            notes.push_back(memory_note);
            notes.push_back("solver: iterative instead of the direct factorization, which "
                            "needs an estimated " +
                            std::to_string(static_cast<long long>(std::llround(
                                static_cast<double>(direct_estimate) / 1048576.0))) +
                            " MiB against a " +
                            std::to_string(static_cast<long long>(
                                chudware::governor::budget_bytes() / 1048576ull)) +
                            " MiB memory budget; the iterative solver needs at most " +
                            std::to_string(static_cast<long long>(iterative_peak /
                                                                  1048576ull)) +
                            " MiB");
        }
    }

    // Contact factors its matrix again in every round. Two plates with three bolts, 163,180 nodes, took 153 s and 15.9 GB so,
    // and 46 s and 2.0 GB with the iterative solver, with the same results. At 24,552 nodes the two are equally quick.
    // Friction asks for many solutions with one matrix, which a factor gives almost for nothing.
    // A part on its own needs one factor. In a solid one that is still the slower way: a bar of 292,826 nodes took 152 s and
    // 22.8 GB so, and 37 s and 2.4 GB with the iterative solver. In a thin sheet the factor stays small and wins, 18 s to 26 s.
    // Nodes per element tell the two apart: 1.4 in a solid, 2 in a sheet one element thick. They break even near 1.7.
    constexpr double kSolid = 1.7;
    const bool solid = static_cast<double>(points.size() / 3) < kSolid * static_cast<double>(tets.size() / 10);
    if ((contact_enabled || !bolts.empty() || solid) && !iterative_fallback && !plastic_enabled && !contact_friction.any() && nodes_per_elem == 10 &&
        points.size() / 3 >= 40000 && !std::getenv("CHUDWARE_FEA_SOLVER")) {
        const uint64_t n_nodes_est = points.size() / 3;
        const uint64_t storage =
            fea_two_level_storage_bytes(tets, n_nodes_est, fea_node_pairs(tets, nodes_per_elem, n_nodes_est), joined_nodes());
        std::string ignored;
        iterative_first = storage > 0 && chudware::governor::admit(storage + chudware::governor::process_rss_bytes(),
                                                                   "static FEA solve (two-level)", ignored);
    }

    const auto t_solve0 = std::chrono::steady_clock::now();
    if (!memory_note.empty() && progress_enabled()) {
        json slow = progress_detail::event("solve", tets.size() / static_cast<std::size_t>(nodes_per_elem));
        slow["note"] = memory_note;
        progress_detail::emit(slow);
    } else {
        report_progress("solve", tets.size() / static_cast<std::size_t>(nodes_per_elem));
    }
    chudware::prof::phases::add("setup", std::chrono::duration<double, std::milli>(
                                          t_solve0 - t_setup0).count());
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_static: cancelled"}};
    // ── study.export_system_path: the resolved system, verbatim (V&V hook) ───
    // Everything an independent solver needs to rebuild THIS system node-for-node,
    // written immediately before the solve so it can never describe a different one.
    // Lengths mm, forces N, modulus MPa, spring stiffness N/mm. fixed_nodes is a flat
    // node-index list because that is the solver's only Dirichlet form: each entry pins
    // all three translational DOFs to zero. A write failure fails the RUN — a V&V export
    // that silently did not happen is worse than no export.
    const std::vector<double>& solved_points = ground.points(points);
    const std::vector<int> solved_fixed = ground.fixed(fixed_nodes);
    const std::vector<double> solved_forces = ground.extended(nodal_forces, 3);
    const std::vector<BondSpring> solved_springs = ground.with(bond_springs);
    if (!export_system_path.empty()) {
        const std::string& path = export_system_path;
        const int n_nodes_out = static_cast<int>(solved_points.size() / 3);
        json dump;
        dump["nodes_per_elem"] = nodes_per_elem;
        dump["E_mpa"] = E_mpa;
        dump["nu"] = nu;
        dump["material"] = material_packet;
        if (!element_materials.materials.empty()) dump["material_id"] = element_materials.elem_material;
        json pts = json::array();
        json forces = json::array();
        for (int i = 0; i < n_nodes_out; ++i) {
            pts.push_back(json::array({solved_points[static_cast<size_t>(i) * 3],
                                       solved_points[static_cast<size_t>(i) * 3 + 1],
                                       solved_points[static_cast<size_t>(i) * 3 + 2]}));
            forces.push_back(json::array({solved_forces[static_cast<size_t>(i) * 3],
                                          solved_forces[static_cast<size_t>(i) * 3 + 1],
                                          solved_forces[static_cast<size_t>(i) * 3 + 2]}));
        }
        dump["points"] = std::move(pts);
        dump["nodal_forces"] = std::move(forces);
        json elems = json::array();
        for (size_t e = 0; e + nodes_per_elem <= tets.size();
             e += static_cast<size_t>(nodes_per_elem)) {
            json row = json::array();
            for (int j = 0; j < nodes_per_elem; ++j) row.push_back(tets[e + j]);
            elems.push_back(std::move(row));
        }
        dump["elems"] = std::move(elems);
        dump["fixed_nodes"] = solved_fixed;
        if (!roller_dofs.empty()) dump["roller_dofs"] = roller_dofs;
        json bonds = json::array();
        for (const BondSpring& s : solved_springs)
            bonds.push_back(json{{"a", s.a}, {"b", s.b}, {"k", s.same_every_way() ? json(s.k[0]) : json(s.k)}});
        dump["bond_springs"] = std::move(bonds);
        json contacts = json::array();
        for (const ContactSpring& s : contact_set.springs)
            contacts.push_back(json{{"a", s.a},
                                    {"b", s.b},
                                    {"k", s.k},
                                    {"gap0_mm", s.gap0_mm},
                                    {"normal", s.normal},
                                    {"area_mm2", s.area_mm2},
                                    {"group", s.group},
                                    {"opening", s.opening}});
        dump["contact_springs"] = std::move(contacts);
        if (!bolts.empty()) dump["bolts"] = study["bolts"];
        std::error_code ec;
        const auto fs_path = std::filesystem::u8path(path);
        if (fs_path.has_parent_path())
            std::filesystem::create_directories(fs_path.parent_path(), ec);
        std::ofstream out_file(fs_path, std::ios::binary | std::ios::trunc);
        if (!out_file) {
            return json{{"ok", false},
                        {"error", "fea_static: could not open export_system_path for "
                                  "writing: " + path},
                        {"notes", notes}};
        }
        out_file << dump.dump();
        out_file.flush();
        if (!out_file) {
            return json{{"ok", false},
                        {"error", "fea_static: failed while writing "
                                  "export_system_path: " + path},
                        {"notes", notes}};
        }
        notes.push_back("resolved system exported to " + path +
                        " (mm / N / MPa; fixed_nodes pins all 3 DOFs per entry, "
                        "roller_dofs pins one DOF node*3+axis)");
    }
    if (!weld_specs.empty()) contact_solver_opts.weld_nodes = welds.under_beads();
    if (study.contains("stress_change_from")) {
        bool fits = study["stress_change_from"].is_array() && !plastic_enabled && contact_enabled;
        for (const json& from : study["stress_change_from"]) {
            contact_solver_opts.change_from.push_back(json_doubles(from));
            fits = fits && contact_solver_opts.change_from.back().size() == points.size();
        }
        if (!fits)
            return json{{"ok", false},
                        {"error", "fea_static: stress_change_from needs a list with the displacement of other loads "
                                  "on this mesh, in an elastic study with contact"}};
        for (std::vector<double>& from : contact_solver_opts.change_from) from = ground.extended(std::move(from), 3);
    }
    contact_solver_opts.stress_rate = contact_enabled && !plastic_enabled;
    const std::vector<int>& weld_nodes = contact_solver_opts.weld_nodes;
    const char* masked_reduction = weld_nodes.empty() ? "node_averaged_excluding_fixture_ring2"
                                                      : "node_averaged_excluding_fixture_ring2_and_weld_bead";
    FeaContactReport contact_report, tightened_report;
    json bolt_report;
    chudware::sim::FeaPlasticReport plastic_report;
    // The stress is that of the part as it stands unloaded. One that is pressed hard gives way sideways first, and the stress does not show it.
    const SteadyLoad pressed{solved_forces,   pressure_report.facets,        pressure_report.arms, Eigen::Vector3d::Zero(),
                             element_materials.held_heat_mpa, study.value("reverses", false)};
    contact_solver_opts.pressed = &pressed;
    // Three routes, ONE kernel: the plastic one subsumes contact (its active-set loop
    // runs inside each load increment), so an elastic-plastic contact study is a
    // single call and not a contact solve with a material pass bolted on.
    const auto solve = [&]() -> FeaStaticResult {
        return plastic_enabled
            ? fea_static_solve_plastic(
                  solved_points, tets, E_mpa, nu, yield_mpa, solved_fixed, solved_forces,
                  nodes_per_elem, solved_springs,
                  contact_enabled ? contact_set.springs
                                  : std::vector<chudware::sim::ContactSpring>{},
                  contact_solver_opts, plasticity, contact_report, plastic_report,
                  job.token(), element_materials, roller_dofs)
            : !bolts.empty()
            ? solve_bolted(solved_points, tets, E_mpa, nu, yield_mpa, solved_fixed, solved_forces,
                           nodes_per_elem, solved_springs, contact_set.springs,
                           contact_solver_opts, bolt_specs, bolts, bolt_friction,
                           tightened_report, contact_report, bolt_report, job.token(),
                           element_materials, roller_dofs, tightened ? &tightened->joint : nullptr)
            : (contact_enabled
                   ? fea_static_solve_contact(solved_points, tets, E_mpa, nu, yield_mpa,
                                              solved_fixed, solved_forces, nodes_per_elem,
                                              solved_springs, contact_set.springs,
                                              contact_solver_opts, contact_report,
                                              job.token(), element_materials, {}, roller_dofs)
                   : fea_static_solve(solved_points, tets, E_mpa, nu, yield_mpa, solved_fixed,
                                      solved_forces, nodes_per_elem, solved_springs,
                                      job.token(), element_materials, roller_dofs, &pressed));
    };
    FeaStaticResult r;
    if (iterative_first) {
        const chudware::sim::FeaIterativeSolverScope quicker(500);  // it takes 15 to 40 steps as a rule
        r = solve();
    }
    if (!iterative_first || (!r.ok && !job.cancelled())) {
        contact_report = tightened_report = FeaContactReport{};
        bolt_report = json();
        r = solve();
    }
    ground.take_off(r.displacement, 3);
    for (std::vector<double>* values : {&r.disp_magnitude, &r.von_mises, &r.factor_of_safety, &r.stress_scatter, &r.principal1, &r.principal3,
                                        &r.max_shear, &r.stress_xx, &r.stress_yy, &r.stress_zz, &r.stress_xy, &r.stress_yz, &r.stress_xz})
        ground.take_off(*values, 1);
    for (std::vector<double>& values : r.von_mises_change) ground.take_off(values, 1);
    for (auto* stress : {&r.stress_rate, &r.stress_rate_start, &r.bolt_squeeze})
        for (std::vector<double>& values : *stress) ground.take_off(values, 1);
    ground.take_off(r.summary_node, 1);
    if (r.large_stress) {
        ground.take_off(r.large_stress->von_mises, 1), ground.take_off(r.large_stress->factor_of_safety, 1);
        for (std::vector<double>& values : r.large_stress->stress) ground.take_off(values, 1);
    }
    if (r.ok) r.n_nodes = static_cast<int>(points.size() / 3), r.n_dof = 3 * r.n_nodes;
    if (tightened) {
        if (!r.ok || !contact_report.converged)
            return json{{"ok", false}, {"error", !r.error.empty() ? r.error : "fea_static: the contact between the bolted parts did not settle"}};
        tightened->bonds = std::move(bond_springs);
        tightened->pairs = std::move(contact_set);
        tightened->points = std::move(points);
        tightened->tets = std::move(tets);
        tightened->nodes_per_elem = nodes_per_elem;
        tightened->mesh_type_used = std::move(mesh_type_used);
        tightened->mesh_note = std::move(mesh_note);
        tightened->mesh_advisor = std::move(mesh_advisor);
        tightened->mesh_quality = std::move(mesh_quality);
        tightened->bolts = std::move(bolt_report);
        tightened->displacement = std::move(r.displacement);
        tightened->squeeze = std::move(r.bolt_squeeze);
        return json{{"ok", true}};
    }
    // How much too high the mesh can put the collapse load, in percent.
    double collapse_error = kCoarseCollapse;
    if (finer) {
        if (!(plastic_report.collapse_factor > 0.0)) return json{{"ok", false}, {"error", r.error}};
        if (plastic_report.collapse_factor > 1.0) return json{{"ok", true}, {"collapse_factor", plastic_report.collapse_factor}};
    } else if (plastic_report.collapse_factor > 0.0 && !plastic_report.flow_work.empty()) {
        // The load at which a mesh collapses lies above that of the part, most of all where a thin wall bends.
        // So it is found once more on finer elements in the metal that flows, and the lower one counts.
        const FlowZone zone = flow_zone(points, tets, plastic_report.flow_work);
        const double wanted = zone.wall_mm / kFlowParts;
        MeshLocalRefine more;
        more.points = zone.points;
        more.size_mm = std::max(wanted, std::cbrt(zone.volume_mm3 * kFlowNodes / kFlowBudget));
        more.band_mm = zone.size_mm;
        more.label = "metal that flows";
        if (0.8 * zone.size_mm <= wanted) {
            collapse_error = kFineCollapse;
        } else if (more.size_mm < 0.8 * zone.size_mm && study.contains("step_path") && !(contact_interface_size_mm(study) > 0.0)) {
            json again = study;
            for (const char* file : {"vtu_path", "export_system_path"}) again.erase(file);
            const json found = fea_run_static_impl(again, job.token(), &more);
            if (job.cancelled()) return json{{"ok", false}, {"error", "fea_static: cancelled"}};
            const json factor = found.contains("collapse_factor") ? found["collapse_factor"]
                              : found.contains("plasticity") ? found["plasticity"]["collapse_factor"] : json();
            if (factor.is_number()) {
                // What is left was less than this on every part measured (docs/simulation/SOLVER_VERIFICATION.md).
                const double lower = std::min(plastic_report.collapse_factor, factor.get<double>());
                collapse_error = std::max(100.0 * (plastic_report.collapse_factor / lower - 1.0),
                                          more.size_mm <= 1.25 * wanted ? kLeastCollapse : kSecondCollapse);
                plastic_report.collapse_factor = lower;
                if (factor.get<double>() <= 1.0) {
                    json refusal = found;
                    refusal["plasticity"]["collapse_mesh_error_percent"] = round_nd(collapse_error, 1);
                    return refusal;
                }
            }
        }
    }
    if (r.iterative.iteration_limit > 0) {
        // Keep the mesh-count evidence, but never label a direct-factor
        // extrapolation as the memory estimate governing this iterative solve.
        if (!mesh_quality.governor.is_object()) mesh_quality.governor = json::object();
        mesh_quality.governor["direct_reference_estimate_gb"] =
            mesh_quality.governor.value("estimate_gb", json(nullptr));
        mesh_quality.governor["estimate_gb"] =
            r.iterative.maximum_projected_peak_bytes / 1073741824.0;
        mesh_quality.governor["solve_memory_model"] =
            "inspected_sparse_storage_bound_not_measured_peak";
        mesh_quality.governor["solve_admission_stage"] = r.iterative.admission_stage;
    }
    auto solver_provenance = [&]() {
        json provenance = detail::provenance_json(r.solver.c_str());
        provenance["governor"] = mesh_quality.governor;
        if (r.iterative.iteration_limit > 0)
            provenance["linear_solver"] = fea_iterative_report_json(r);
        return provenance;
    };
    // How one interface stands against sliding.
    struct FrictionState {
        std::string state;
        json safety_factor;  // null: no side load, or the shape of the faces stops it
    };
    const auto friction_state = [](const FeaContactGroup& g) {
        FrictionState out;
        // Every point can creep a little, each its own way, while the faces hold as a whole.
        const bool as_one = g.sliding_share >= 0.999 || !(g.friction_limit_n > 0.0);
        out.state = g.active_pairs == 0 ? "open" : as_one ? "slides"
                  : g.sliding_pairs > 0 ? "partly slides" : "sticks";
        if (g.active_pairs > 0 && g.sliding_share > 1e-3)
            out.safety_factor = round_nd(1.0 / g.sliding_share, 4);
        return out;
    };
    const auto contact_body = [&](int node) {
        return contact_opts.node_body_ordinal ? contact_opts.node_body_ordinal(node)
                                              : contact_set.component[static_cast<size_t>(node)] + 1;
    };
    const std::string friction_history =
        bolts.empty() ? "The whole load goes on once, every part of it growing together from zero."
                      : "The bolts are tightened first. The whole load then goes on once, every part "
                        "of it growing together.";
    // The bodies on both sides of a contact group, by STEP solid ordinal.
    const auto group_bodies = [&](int group) {
        for (const ContactSpring& s : contact_set.springs)
            if (s.group == group) return std::array<int, 2>{contact_body(s.a), contact_body(s.b)};
        return std::array<int, 2>{0, 0};
    };
    // The contact block is EVIDENCE, so it rides on the refusal too: a reader has to be
    // able to see how many pairs there were and how far the active set got.
    //
    // The active set is also what settles whether a PRESSURE was measured or
    // invented: `contact_area_mm2` is the summed tributary area of the pairs that
    // actually carried load, `mean_contact_pressure_mpa` is the resultant over it,
    // and `contact_pressure_reliable` is false whenever that patch is too small a
    // sample of the interface to be one (fea_contact.h ContactResolution). A single
    // active pair produces a "pressure" of force/one node area — 13,543 MPa on the
    // live keyway that motivated this — and no other field in the packet says so.
    double few_points_error = -1.0;  // share of the movement; set when only the movement stands
    auto contact_json = [&]() {
        double total_force = 0.0;
        double total_area = 0.0;
        for (const FeaContactGroup& g : contact_report.groups) {
            total_force += g.contact_force_n;
            total_area += g.contact_area_mm2;
        }
        json body = {{"enabled", contact_enabled},
                     {"max_gap_mm", contact_opts.max_gap_mm},
                     {"interfaces", interface_packet},
                     {"penalty_scale", contact_opts.penalty_scale},
                     {"penalty_material_rule", "softer_body_E"},
                     {"interface_size_mm", contact_interface_size},
                     {"penalty_stiffness_n_per_mm", nullptr},  // every point has its own
                     {"max_iterations", contact_solver_opts.max_iterations},
                     {"candidate_pairs", contact_report.candidate_pairs},
                     {"active_pairs", contact_report.active_pairs},
                     {"contact_iterations", contact_report.contact_iterations},
                     {"active_set",
                      json{{"iterations", contact_report.contact_iterations},
                           {"cycles_broken", contact_report.cycles_broken},
                           {"hysteresis",
                            json{{"tol_g", contact_report.hysteresis_tol_g_mm},
                                 {"tol_f", contact_report.hysteresis_tol_f_n}}}}},
                     {"converged", contact_report.converged},
                     {"tangential_stabilization", contact_report.tangential_stabilization},
                     {"tangential_force_fraction",
                      round_nd(contact_report.tangential_force_fraction, 6)},
                     {"candidate_area_mm2", round_nd(contact_set.candidate_area_mm2, 6)},
                     {"contact_area_mm2", round_nd(total_area, 6)},
                     {"mean_contact_pressure_mpa",
                      round_nd(total_area > 0.0 ? total_force / total_area : 0.0, 4)},
                     {"contact_pressure_reliable", contact_resolution.pressure_reliable},
                     {"resolution", contact_resolution_json(contact_resolution)},
                     {"held_by_contact_only", held_by_contact_only},
                     {"free_motion_mm", round_nd(contact_report.free_motion_mm, 6)},
                     {"contact_carries_load", contact_resolution.contact_carries_load},
                     // The load path, as three numbers a reader can check: what was
                     // applied to the bodies this interface is the only support for,
                     // what crossed it, and their quotient. `note` is empty exactly
                     // when the interface IS the load path.
                     {"load_path",
                      json{{"applied_n", round_nd(contact_resolution.applied_load_n, 4)},
                           {"carried_n", round_nd(contact_resolution.carried_load_n, 4)},
                           {"fraction", round_nd(contact_resolution.load_fraction, 6)},
                           {"unsupported_fraction",
                            round_nd(contact_resolution.unsupported.total, 6)},
                           {"unsupported_along_load",
                            round_nd(contact_resolution.unsupported.along_load, 6)},
                           {"note", contact_resolution.load_path_note}}},
                     {"pairs", json::array()}};
        body["penalty_stiffness_range_n_per_mm"] = json::array();
        body["penalty_stiffness_range_n_per_mm3"] = json::array();
        if (!contact_set.springs.empty()) {
            std::vector<double> each, per_area;
            for (const auto& s : contact_set.springs) {
                each.push_back(s.k);
                per_area.push_back(s.k / s.area_mm2);
            }
            const auto range = [](const std::vector<double>& v) {
                const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
                return json::array({*lo, *hi});
            };
            body["penalty_stiffness_range_n_per_mm"] = range(each);
            body["penalty_stiffness_range_n_per_mm3"] = range(per_area);
        }
        for (const FeaContactGroup& g : contact_report.groups) {
            const std::array<int, 2> comps =
                g.group >= 0 && g.group < static_cast<int>(contact_set.group_components.size())
                    ? contact_set.group_components[static_cast<size_t>(g.group)]
                    : std::array<int, 2>{-1, -1};
            body["pairs"].push_back(
                json{{"bodies", comps},
                     {"candidate_pairs", g.candidate_pairs},
                     {"active_pairs", g.active_pairs},
                     {"contact_force_n", round_nd(g.contact_force_n, 4)},
                     {"force_vector_n",
                      json::array({round_nd(g.force_n[0], 4), round_nd(g.force_n[1], 4),
                                   round_nd(g.force_n[2], 4)})},
                     {"contact_area_mm2", round_nd(g.contact_area_mm2, 6)},
                     {"mean_contact_pressure_mpa",
                      round_nd(g.contact_area_mm2 > 0.0
                                   ? g.contact_force_n / g.contact_area_mm2
                                   : 0.0,
                               4)},
                     {"max_contact_pressure_mpa", round_nd(g.max_contact_pressure_mpa, 4)},
                     {"peak_pressure_loss", round_nd(g.peak_pressure_loss, 4)},
                     {"max_penetration_mm", round_nd(g.max_penetration_mm, 6)}});
            if (contact_report.friction.empty()) continue;
            const std::array<int, 2> bodies = group_bodies(g.group);
            const FrictionState state = friction_state(g);
            const auto& f = g.friction_force_n;
            body["pairs"].back()["friction"] = {
                {"bodies", bodies},
                {"coefficient", contact_friction.between(bodies[0], bodies[1])},
                {"state", state.state},
                {"force_n", round_nd(std::hypot(f[0], f[1], f[2]), 4)},
                {"force_vector_n", {round_nd(f[0], 4), round_nd(f[1], 4), round_nd(f[2], 4)}},
                {"limit_n", round_nd(g.friction_limit_n, 4)},
                {"used", g.sliding_share < 0.0 ? json(nullptr) : json(round_nd(g.sliding_share, 6))},
                {"slip_safety_factor", state.safety_factor},
                {"sticking_pairs", g.sticking_pairs},
                {"sliding_pairs", g.sliding_pairs},
                {"max_slip_mm", round_nd(g.max_slip_mm, 6)}};
        }
        if (contact_friction.any()) {
            json pairs = json::array();
            for (const auto& [pair, coefficient] : contact_friction.pairs)
                pairs.push_back({pair[0], pair[1], coefficient});
            body["friction"] = {
                {"coefficient", contact_friction.all},
                {"pairs", pairs},
                {"unbalanced_n", contact_report.friction_unbalanced_n},
                {"unbalanced_allowed_n", contact_report.friction_allowed_n},
                {"load_history", friction_history}};
        }
        if (few_points_error >= 0.0) {
            body["resolution"]["mode"] = "movement_only";
            body["movement_error_percent"] = round_nd(100.0 * few_points_error, 2);
            for (const char* key : {"mean_contact_pressure_mpa", "contact_area_mm2"}) body[key] = nullptr;
            for (json& pair : body["pairs"])
                for (const char* key : {"mean_contact_pressure_mpa", "max_contact_pressure_mpa",
                                        "peak_pressure_loss", "contact_area_mm2"})
                    pair[key] = nullptr;
        }
        return body;
    };
    if (contact_enabled) {
        double total_force = 0.0, carried = 0.0;
        double total_area = 0.0;
        // Push and friction together.
        const auto crosses = [](const FeaContactGroup& g) {
            const auto& f = g.friction_force_n;
            return std::hypot(g.contact_force_n, std::hypot(f[0], f[1], f[2]));
        };
        for (const FeaContactGroup& g : contact_report.groups) {
            total_force += g.contact_force_n;
            carried += crosses(g);
            total_area += g.contact_area_mm2;
        }
        fea_contact_resolution_after_solve(contact_resolution,
                                           contact_report.active_nodes, total_force,
                                           total_area);
        // ── Is this contact the LOAD PATH, or just a parallel spring? ──────────
        // A resolved, well-seated patch can still answer nothing. The live keyway
        // isolate fixtured BOTH sides of a 0.35 mm radial clearance (one face set
        // with a cylinder filter reached across it onto the mating bore), so six
        // active pairs carried 9.9 N of a 1500 N applied load and the packet
        // called that a contact pressure. The resultant to compare against is the
        // one applied to the components held ONLY by contact — the bodies whose
        // entire stiffness path to a fixture is this interface.
        const std::unordered_set<int> held(held_by_contact_only.begin(),
                                           held_by_contact_only.end());
        std::array<double, 3> applied{0.0, 0.0, 0.0};
        const size_t n_comp = contact_set.component.size();
        for (size_t i = 0; i * 3 + 2 < nodal_forces.size(); ++i) {
            const int comp_id = i < n_comp ? contact_set.component[i] : -1;
            if (comp_id < 0 || held.find(comp_id) == held.end()) continue;
            for (size_t d = 0; d < 3; ++d) applied[d] += nodal_forces[i * 3 + d];
        }
        const double applied_n = std::sqrt(applied[0] * applied[0] +
                                           applied[1] * applied[1] +
                                           applied[2] * applied[2]);
        if (!weld_specs.empty()) contact_resolution.resolved = true;
        if (bolts.empty() && (weld_specs.empty() || !held.empty())) {
            // What the contact normals leave unbalanced on each contact-held part, as a share of
            // the force that part carries, so parts can neither cancel nor hide each other.
            // Bodies bonded together are one part. A roller carries what it holds, so a part on
            // rollers is judged in the directions that stay free.
            std::vector<int> part(static_cast<size_t>(contact_set.n_components));
            std::iota(part.begin(), part.end(), 0);
            const auto part_of = [&](int component) {
                while (part[static_cast<size_t>(component)] != component)
                    component = part[static_cast<size_t>(component)];
                return component;
            };
            const auto component_at = [&](int node) {
                return contact_set.component[static_cast<size_t>(node)];
            };
            for (const BondSpring& s : bond_springs)
                part[static_cast<size_t>(part_of(component_at(s.a)))] = part_of(component_at(s.b));
            std::map<int, std::array<bool, 3>> on_roller;
            for (int d : roller_dofs) on_roller[part_of(component_at(d / 3))][static_cast<size_t>(d % 3)] = true;
            struct Forces {
                std::array<double, 3> left{}, load{};
                double loads = 0.0, pushes = 0.0;  // magnitudes, so opposed forces do not cancel
            };
            std::map<int, Forces> parts;
            double loads = 0.0;
            double between_parts = 0.0;  // welded or bonded faces press on each other too
            for (size_t i = 0; i < n_comp && i * 3 + 2 < nodal_forces.size(); ++i) {
                if (held.count(contact_set.component[i]) == 0) continue;
                Forces& f = parts[part_of(contact_set.component[i])];
                for (size_t d = 0; d < 3; ++d) {
                    f.left[d] += nodal_forces[i * 3 + d];
                    f.load[d] += nodal_forces[i * 3 + d];
                }
                const double force = std::hypot(nodal_forces[i * 3], nodal_forces[i * 3 + 1],
                                                nodal_forces[i * 3 + 2]);
                f.loads += force;
                loads += force;
            }
            for (const FeaContactGroup& g : contact_report.groups) {
                const auto& pair = contact_set.group_components.at(static_cast<size_t>(g.group));
                const std::array<int, 2> sides{part_of(pair[0]), part_of(pair[1])};
                if (sides[0] == sides[1]) continue;  // inside one part: no support
                between_parts += crosses(g);
                for (size_t side = 0; side < 2; ++side) {
                    if (held.count(pair[side]) == 0) continue;
                    Forces& f = parts[sides[side]];
                    for (size_t d = 0; d < 3; ++d) {
                        const double on_b = g.force_n[d] + g.friction_force_n[d];
                        f.left[d] += side == 0 ? -on_b : on_b;
                    }
                    f.pushes += g.contact_force_n;
                }
            }
            for (const auto& [id, axes] : on_roller)
                if (const auto it = parts.find(id); it != parts.end())
                    for (size_t d = 0; d < 3; ++d)
                        if (axes[d]) it->second.left[d] = it->second.load[d] = 0.0;
            ContactUnsupported unsupported;
            for (const auto& [id, f] : parts) {
                // A part between two others carries the force one passes to the other.
                const double carried = std::max(f.loads, 0.5 * f.pushes);
                if (!(loads > kLoadPathMinAppliedN) || carried < kMinJudgedShare * loads)
                    continue;
                unsupported.total = std::max(
                    unsupported.total, std::hypot(f.left[0], f.left[1], f.left[2]) / carried);
                const double net = std::hypot(f.load[0], f.load[1], f.load[2]);
                if (net > kLoadPathMinAppliedN)
                    unsupported.along_load = std::max(
                        unsupported.along_load,
                        std::abs(f.left[0] * f.load[0] + f.left[1] * f.load[1] +
                                 f.left[2] * f.load[2]) / net / carried);
            }
            fea_contact_resolution_load_path(
                contact_resolution, applied_n, between_parts, !held_by_contact_only.empty(),
                unsupported);
        } else {  // bolts or welds share the load, so there is no fraction to judge
            contact_resolution.applied_load_n = applied_n;
            contact_resolution.carried_load_n = carried;
            contact_resolution.contact_carries_load = carried > 0.0;
        }
        if (!contact_resolution.load_path_note.empty())
            notes.push_back("contact load path: " + contact_resolution.load_path_note);
    }
    std::vector<std::string> friction_warnings;
    if (r.ok && !contact_report.friction.empty()) {
        notes.push_back("friction: " + friction_history);
        for (const FeaContactGroup& g : contact_report.groups) {
            if (g.active_pairs == 0) continue;
            const std::array<int, 2> bodies = group_bodies(g.group);
            const std::string faces = "the faces between body " + std::to_string(bodies[0]) + " and body " +
                                      std::to_string(bodies[1]);
            const FrictionState state = friction_state(g);
            const double coefficient = contact_friction.between(bodies[0], bodies[1]);
            if (coefficient > 0.0) {
                const auto& f = g.friction_force_n;
                char text[320], spare[48] = "";
                if (!state.safety_factor.is_null())
                    std::snprintf(spare, sizeof spare, ", slip safety factor %.3g", state.safety_factor.get<double>());
                std::snprintf(text, sizeof text,
                              "friction: %s (coefficient %.3g): %s, %.4g N of friction where %.4g N is the limit%s",
                              faces.c_str(), coefficient, state.state.c_str(), std::hypot(f[0], f[1], f[2]),
                              g.friction_limit_n, spare);
                notes.push_back(text);
            }
            if (state.state == "slides" && coefficient > 0.0)
                friction_warnings.push_back("contact_slides: " + faces + " slide. All their friction is used up "
                                            "and other supports hold the rest of the load.");
            else if (g.sliding_share > 0.8)
                friction_warnings.push_back(
                    "contact_near_sliding: " + faces + " use " +
                    std::to_string(static_cast<int>(100.0 * g.sliding_share)) +
                    " % of their friction. Real friction can differ from the coefficient given by more than "
                    "what is left.");
            if (g.max_slip_mm > contact_set.interface_h_mm)
                friction_warnings.push_back(
                    "contact_slip_large: " + faces + " slide " + std::to_string(g.max_slip_mm) +
                    " mm, more than one element. This solve does not move the contact along with the parts, so "
                    "treat its stresses there as rough.");
        }
    }
    // The plastic block is EVIDENCE on the same terms the contact block is: a
    // collapse refusal is only actionable WITH the load fraction it reached and how
    // far the material got, so it rides on the refusal too.
    const bool stays_known = plastic_report.permanent_disp_mm >= 0.0;
    auto plasticity_json = [&]() {
        return json{
            {"enabled", true},
            {"yield_mpa", per_body_material ? json() : json(round_nd(plasticity.yield_mpa, 4))},
            {"hardening_mpa", round_nd(plasticity.hardening_mpa, 4)},
            {"tol", plasticity.tol},
            {"requested_increments", plasticity.max_increments},
            {"increments", plastic_report.increments},
            {"newton_iterations_total", plastic_report.newton_iterations_total},
            {"converged", plastic_report.converged},
            {"load_fraction", round_nd(plastic_report.load_fraction, 6)},
            {"collapse_factor", plastic_report.collapse_factor > 0.0
                                    ? json(round_nd(plastic_report.collapse_factor, 4)) : json()},
            {"collapse_mesh_error_percent", plastic_report.collapse_factor > 0.0
                                                ? json(round_nd(collapse_error, 1)) : json()},
            {"max_equivalent_plastic_strain",
             round_nd(plastic_report.max_equivalent_plastic_strain, 8)},
            {"plastic_volume_mm3", round_nd(plastic_report.plastic_volume_mm3, 6)},
            {"plastic_fraction", round_nd(plastic_report.plastic_fraction, 6)},
            {"yielded_nodes", plastic_report.yielded_nodes},
            {"permanent_disp_mm", stays_known ? json(plastic_report.permanent_disp_mm) : json()},
            {"unloads_elastically", stays_known ? json(plastic_report.unloads_elastically) : json()}};
    };
    chudware::prof::phases::add("solve", std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - t_solve0).count());
    report_progress("solve.complete", tets.size() / static_cast<std::size_t>(nodes_per_elem));
    if (fprof) {
        const auto now = std::chrono::steady_clock::now();
        std::fprintf(stderr, "[fea] %-22s %10.2f ms\n[fea] %-22s %10.2f ms\n",
                     "SOLVE (fea_static_solve)",
                     std::chrono::duration<double, std::milli>(now - t_solve0).count(),
                     "TOTAL (mesh+solve)",
                     std::chrono::duration<double, std::milli>(now - t_start).count());
        std::fflush(stderr);
    }
    if (!r.ok) {
        std::string msg = r.error;
        if (!contact_report.loose_parts.empty()) {
            std::set<int> loose;
            for (int node : contact_report.loose_parts) loose.insert(contact_body(node));
            for (std::size_t named = 0; named != loose.size();) {  // and what is glued or welded to it
                named = loose.size();
                for (const BondSpring& s : bond_springs) {
                    const int a = contact_body(s.a), b = contact_body(s.b);
                    if (loose.count(a) || loose.count(b)) loose.insert({a, b});
                }
            }
            msg += loose.size() == 1 ? " Not held: body" : " Not held: bodies";
            for (int body : loose) msg += (body == *loose.begin() ? " " : ", ") + std::to_string(body);
            msg += " (counted in the order of the model's solids).";
        }
        if (iterative_fallback) msg += fallback_failure_advice;
        if (!bond_springs.empty() && msg.find("singular") != std::string::npos)
            msg += " — the assembly mesh has disconnected part clusters and " +
                   std::to_string(bond_ties) +
                   " explicit bonded gap ties were added, but a loaded part may still not "
                   "reach any fixtured part. Increase bond_gap_mm only when the larger "
                   "bonded-contact region is physically intended.";
        if (contact_enabled)
            msg += " Contact controls: penalty_scale=" + json(contact_opts.penalty_scale).dump() +
                   ", max_iterations=" + std::to_string(contact_solver_opts.max_iterations) + ".";
        json fail{{"ok", false}, {"error", msg}, {"notes", notes}};
        if (contact_enabled || interfaces_enabled) fail["contact"] = contact_json();
        if (plastic_enabled) fail["plasticity"] = plasticity_json();
        fail["provenance"] = solver_provenance();
        return fail;
    }
    // A non-converged active set is not a contact solution: the displacements belong to
    // whichever set the loop happened to stop on, so the stresses are not the ones the
    // touching state implies. Report the evidence, refuse the verdict.
    if (contact_enabled && !contact_report.converged) {
        json fail{
            {"ok", false},
            {"error", plastic_enabled
                          ? std::string(
                                "fea_static: the contact active set did not settle "
                                "inside a load increment, so no state is the solution. "
                                "Reduce contact.penalty_scale (a very stiff penalty "
                                "makes pairs chatter across the gap), resolve the "
                                "interface (contact.interface_size_mm), or raise "
                                "material.plasticity.max_increments so each increment "
                                "moves the seat less. Ran with contact.penalty_scale=") +
                                json(contact_opts.penalty_scale).dump() +
                                ", contact.max_iterations=" +
                                std::to_string(contact_solver_opts.max_iterations) + "."
                          : "fea_static: the contact active set did not settle in " +
                                std::to_string(contact_report.contact_iterations) +
                                " iteration(s) (contact.max_iterations=" +
                                std::to_string(contact_solver_opts.max_iterations) + ") — pairs kept opening and closing, so no "
                                "state is the solution. Raise contact.max_iterations, "
                                "or reduce contact.penalty_scale (ran with " +
                                json(contact_opts.penalty_scale).dump() +
                                "; a very stiff penalty makes pairs chatter across the gap)."},
            {"contact", contact_json()},
            {"notes", notes}};
        if (plastic_enabled) fail["plasticity"] = plasticity_json();
        fail["provenance"] = solver_provenance();
        return fail;
    }
    // The load crossed the interface through too few pairs to be a contact patch:
    // a converged, equilibrium-clean, plausible-looking point load. This clause is
    // the one the live keyway needed — 1 active pair of 848 carrying 2902 N — and
    // it can only be checked here, after the active set is known.
    // Where the parts touch can still set how far the held one moves. Then the movement stands, and
    // nothing else that depends on the points themselves. Not between flat facets that stand for a round
    // face: a pin of facets wedges itself in its bore by turning.
    if (contact_enabled && contact_resolution.few_points && !plastic_enabled && bolts.empty() &&
        weld_specs.empty() && !contact_friction.any() && contact_resolution.contact_carries_load &&
        contact_resolution.gap_analytic && contact_resolution.gap_fallback_nodes == 0 &&
        held_by_contact_only.size() == 1 && no_yield.empty()) {
        double softest = E_mpa;
        std::array<double, 2> yields{yield_mpa, yield_mpa};
        if (per_body_material) {
            const auto& used = element_materials.materials;
            softest = std::min_element(used.begin(), used.end(), [](const auto& a, const auto& b) {
                          return a.E_mpa < b.E_mpa;
                      })->E_mpa;
            const auto [low, high] = std::minmax_element(used.begin(), used.end(), [](const auto& a, const auto& b) {
                return a.yield_mpa < b.yield_mpa;
            });
            yields = {low->yield_mpa, high->yield_mpa};
        }
        const double off = fea_contact_point_error_mm(contact_set, held_by_contact_only[0], points,
                                                      r.displacement, softest, nu, yields);
        if (off <= kMaxPointError * r.max_disp_mm) few_points_error = off / r.max_disp_mm;
    }
    // Inside a load cycle every contact begins at a few points (fea_fatigue.cpp).
    const bool begins = contact_resolution.few_points && study.value("inside_cycle", false);
    if (contact_enabled && !contact_resolution.resolved && few_points_error < 0.0 && !begins) {
        std::string why = contact_resolution.reason;
        // An open joint often still touches at an edge. Then smaller elements are no remedy, tighter bolts are.
        if (contact_resolution.few_points && !bolt_report.is_null())
            for (const json& bolt : bolt_report["bolts"])
                if (bolt["clamp_kept"].is_number() && bolt["clamp_kept"].get<double>() < 0.05) {
                    why = "the joint opens at " + bolt["name"].get<std::string>() + " under this load, and the parts still touch at a few "
                          "points only. Raise the preload, or use larger or more bolts. (" + why + ")";
                    break;
                }
        json fail{{"ok", false},
                  {"error", "fea_static: " + why},
                  {"contact", contact_json()},
                  {"notes", notes}};
        if (!bolt_report.is_null()) fail["bolts"] = bolt_report;
        if (plastic_enabled) fail["plasticity"] = plasticity_json();
        fail["provenance"] = solver_provenance();
        return fail;
    }
    if (nodes_per_elem == 10) notes.push_back("second-order (tet10) elements");
    if (nodes_per_elem == 4)
        notes.push_back(
            "Linear tetrahedra (tet4) have constant element stress and bend too stiffly. "
            "Refining helps slowly; solve with quadratic elements (tet10) instead.");
    if (nodes_per_elem == 4 && nu >= 0.45)
        notes.push_back(
            "Linear tetrahedra lock in nearly incompressible material (Poisson ratio 0.45 "
            "or more): the part reads far too stiff. Solve with mesh_order 2 (tet10).");
    // Which factorization actually ran, and whether this solve queued behind another
    // one — both come from the kernel, so a packet never has to be guessed at from
    // build flags or wall time.
    if (!r.solver.empty()) notes.push_back("solver: " + r.solver);
    if (r.solve_wait_ms > 0.0)
        notes.push_back("resources: this solve waited " +
                        std::to_string(static_cast<long long>(r.solve_wait_ms)) +
                        " ms for the host's solve slot (another heavy solve held it)");
    // A conditioning verdict outranks everything else in the note list: the numbers
    // below it may be meaningless. It goes in FIRST so a reader cannot scroll past it.
    if (!r.conditioning_warning.empty())
        notes.insert(notes.begin(), "CONDITIONING WARNING: " + r.conditioning_warning);
    const auto fixture_name = [&](int node) {
        const auto owner = fixture_of_node.find(node);
        return owner != fixture_of_node.end() && owner->second < fixture_labels.size()
                   ? "fixture " + fixture_labels[owner->second] : std::string("an ideal fixed constraint");
    };
    // Leaving out the rows beside a fixed face also leaves out the real peak of a cantilever or a
    // clamped plate, so the stress there is read from the field outside them and counts. Yielding
    // levels the stress at a clamp out, and a line through elastic material no longer leads to it.
    double masked_peak = r.max_von_mises_mpa, masked_fos = r.min_fos;
    const auto unjudged = [&](std::size_t node) { return !r.unjudged.empty() && r.unjudged[node]; };
    std::vector<int> clamped = fixed_nodes;  // of the parts that one safety factor can judge
    clamped.erase(std::remove_if(clamped.begin(), clamped.end(), [&](int node) { return unjudged(static_cast<std::size_t>(node)); }), clamped.end());
    if (!r.unjudged.empty())
        notes.push_back("The peak stress, the hot spots and the safety factor leave out the bodies whose material is stiffer in some "
                        "directions. Their stresses are in `directional`, each against its own strength.");
    FixedFaceStress at_fixture;
    std::vector<double> held_force(points.size(), 0.0);
    for (std::size_t i = 0; i < r.held_dofs.size(); ++i)
        if (const auto dof = static_cast<std::size_t>(r.held_dofs[i]); dof < held_force.size()) held_force[dof] += r.held_force[i];
    const auto read_at_fixture = [&](const std::array<const std::vector<double>*, 6>& stress, const std::vector<double>& held) {
        return fixed_face_stress(
            points, tets, clamped, stress, [&](int node) {
                return per_body_material ? element_materials.materials[node_material_id(node)].yield_mpa : yield_mpa;
            }, held,
            has_heat_load(study) ? std::function<double(int)>() : [&](int node) {
                return per_body_material ? element_materials.materials[node_material_id(node)].nu : nu;
            });
    };
    if (nodes_per_elem == 10 && !plastic_enabled && r.summary_excluded_nodes > 0)
        at_fixture = read_at_fixture({&r.stress_xx, &r.stress_yy, &r.stress_zz, &r.stress_xy, &r.stress_yz, &r.stress_xz}, held_force);
    // The highest stress of the whole part lies in those rows, but not on the face: then it is no error of the clamp
    // but a hole, a notch or a dip of the part, and it counts.
    int beside_clamp = stressed_beside_clamp(tets, r.von_mises, clamped, r.summary_node, at_fixture);
    if (beside_clamp >= 0 && beside_clamp == r.max_von_mises_raw_node &&
        counts_beside_clamp(r.max_von_mises_raw_mpa, at_fixture.astray ? r.max_von_mises_raw_mpa : at_fixture.von_mises_mpa, masked_peak)) {
        const auto node = static_cast<std::size_t>(beside_clamp);
        r.summary_node[node] = 1;
        --r.summary_excluded_nodes;
        masked_peak = r.von_mises[node];
        if (!per_body_material) masked_fos = std::min(masked_fos, r.factor_of_safety[node]);
        for (std::size_t e = 0; per_body_material && e < r.element_factor_of_safety.size(); ++e)
            if (std::find(&tets[10 * e], &tets[10 * e] + 10, beside_clamp) != &tets[10 * e] + 10)
                masked_fos = std::min(masked_fos, r.element_factor_of_safety[e]);
        r.max_principal_mpa = std::max(r.max_principal_mpa, r.principal1[node]);
        r.min_principal_mpa = std::min(r.min_principal_mpa, r.principal3[node]);
        r.max_shear_mpa = std::max(r.max_shear_mpa, r.max_shear[node]);
        beside_clamp = -1;
    }
    const bool highest_at_clamp = r.max_von_mises_raw_node >= 0 && !r.summary_node.empty() &&
                                  !r.summary_node[static_cast<std::size_t>(r.max_von_mises_raw_node)];
    const auto settle_at_fixture = [&](FixedFaceStress& face, double highest, double lowest_fos, bool at_clamp) {
        // Yielding levels the stress out, and no curve leads above the yield strength.
        const double curve = plastic_enabled ? 1.0 : face.curve, straight = face.von_mises_mpa;
        face.von_mises_mpa = believed_at_face(straight, highest, at_clamp, face.too_coarse, curve);
        if (lowest_fos > 0.0)
            face.min_fos = 1.0 / believed_at_face(1.0 / face.min_fos, 1.0 / lowest_fos, at_clamp, face.too_coarse, face.min_fos < 15.0 ? curve : 1.0);
        face.curve = straight > 0.0 ? std::max(1.0, face.von_mises_mpa / straight) : 1.0;  // as far as it counts
        if (face.forces_mpa > face.von_mises_mpa) {
            face.von_mises_mpa = face.forces_mpa;
            face.node = face.forces_node;
            face.curve = 1.0;
            face.from.clear();
        }
        face.min_fos = std::min(face.min_fos, face.forces_min_fos);
    };
    settle_at_fixture(at_fixture, r.max_von_mises_raw_mpa, r.min_fos_raw, highest_at_clamp);
    const bool peak_at_fixture = at_fixture.von_mises_mpa > masked_peak;
    r.max_von_mises_mpa = std::max(masked_peak, at_fixture.von_mises_mpa);
    r.min_fos = std::min(masked_fos, at_fixture.min_fos);
    // The same of the part that moves far, as it then really is.
    double large_peak = 0.0, large_fos = 15.0;
    FixedFaceStress large_face;
    if (r.large_stress) {
        const auto& real = *r.large_stress;
        double highest = 0.0, lowest = 15.0;
        std::size_t highest_node = 0;
        for (std::size_t i = 0; i < real.von_mises.size(); ++i) {
            if (unjudged(i)) continue;
            if (real.von_mises[i] > highest) highest = real.von_mises[i], highest_node = i;
            lowest = std::min(lowest, real.factor_of_safety[i]);
            if (r.summary_node[i]) large_peak = std::max(large_peak, real.von_mises[i]), large_fos = std::min(large_fos, real.factor_of_safety[i]);
        }
        if (nodes_per_elem == 10 && r.summary_excluded_nodes > 0) {
            std::vector<double> held = held_force;
            for (std::size_t d = 0; d < held.size(); ++d) held[d] += r.large->held_force_n[d];
            const auto& s = real.stress;
            FixedFaceStress face = read_at_fixture({&s[0], &s[1], &s[2], &s[3], &s[4], &s[5]}, held);
            const int beside = stressed_beside_clamp(tets, real.von_mises, clamped, r.summary_node, face);
            if (beside >= 0 && static_cast<std::size_t>(beside) == highest_node && counts_beside_clamp(highest, face.astray ? highest : face.von_mises_mpa, large_peak))
                large_peak = highest, large_fos = std::min(large_fos, real.factor_of_safety[highest_node]);
            settle_at_fixture(face, highest, lowest, !r.summary_node[highest_node]);
            large_peak = std::max(large_peak, face.von_mises_mpa), large_fos = std::min(large_fos, face.min_fos);
            large_face = std::move(face);
        }
    }
    const std::array<double, 3> fixture_at =
        at_fixture.node < 0 ? std::array<double, 3>{}
                            : std::array<double, 3>{points[3 * static_cast<std::size_t>(at_fixture.node)],
                                                    points[3 * static_cast<std::size_t>(at_fixture.node) + 1],
                                                    points[3 * static_cast<std::size_t>(at_fixture.node) + 2]};
    if (peak_at_fixture)
        notes.push_back("peak: the highest stress is at " + fixture_name(at_fixture.node) + ", about " +
                        mechanical::fmt(at_fixture.von_mises_mpa) +
                        " MPa. It is read from the field just outside the two rows of elements beside the fixed "
                        "face, because an ideal clamp makes the stress in them follow the mesh. Away from fixed "
                        "faces the peak is " + mechanical::fmt(masked_peak) + " MPa");
    // The note a reader sees first has to carry the two numbers, not just the
    // policy: a note saying "excludes the fixture rings" did not stop a released
    // packet from quoting the masked peak as the peak AT the fixture holes.
    if (!fixed_nodes.empty())
        notes.push_back(
            "von Mises/FoS summary excludes the " +
            std::to_string(r.summary_excluded_nodes) + " of " +
            std::to_string(r.n_nodes) +
            " nodes inside the two element rings adjacent to ideal fixed "
            "constraints" + (weld_nodes.empty() ? "" : " and under weld beads") +
            " (summary.max_von_mises_reduction = " + masked_reduction + "): peak outside them " +
            std::to_string(masked_peak) + " MPa, unmasked nodal peak " +
            std::to_string(r.max_von_mises_raw_mpa) +
            " MPa (summary.max_von_mises_raw_mpa). The full nodal field and the "
            "summary_node mask that selects it ride in the result and in any .vtu");
    const PartMovement movement = part_movement(points, r.displacement);
    if (movement.not_held()) {
        json refused = movement.refusal("fea_static");
        refused["provenance"] = detail::provenance_json("chudware/fea_static");
        if (contact_enabled || interfaces_enabled) refused["contact"] = contact_json();
        return refused;
    }
    const std::optional<double> buckles_at = r.buckles_at;
    // Yielding and buckling together bring a part down sooner than either alone. Rankine's rule for that: 1 / both = 1 / buckling + 1 / collapse.
    const double brought_down = buckles_at && plastic_report.collapse_factor > 0.0 ? 1.0 / (1.0 / *buckles_at + 1.0 / plastic_report.collapse_factor) : 0.0;
    const bool buckled = buckles_at && (*buckles_at <= 1.0 || (brought_down > 0.0 && brought_down <= 1.0 && plastic_report.collapse_factor > 1.0));
    // Up to a tenth of the buckling load the part bends about as if the load did not press on it sideways, or a fifteenth where the metal may
    // yield (EN 1993-1-1, 5.2.1).
    const double kFarFromBuckling = plastic_enabled ? 15.0 : 10.0;
    const bool moves_far = chudware::sim::counts(r.large, buckles_at), yields = plastic_report.plastic_fraction > 0.0;
    const bool stretches = moves_far && !yields;  // the figures are those of metal that does not yield
    constexpr const char* kBuckles = "Not valid: the part buckles under this load";
    const bool gives_factor = !movement.no_margin() && !buckled && loose_at.no_verdict.empty() && no_yield.empty() &&
                              nodes_per_elem != 4;
    // Where no line behind a fixed face could be read, nobody can tell how much of the stress in
    // the left-out rows is real. Say so with both numbers and the place.
    std::string excluded_peak_warning;
    if (!fixed_nodes.empty() && r.max_von_mises_mpa > 0.0 &&
        r.max_von_mises_raw_node >= 0 &&
        r.max_von_mises_raw_mpa > 1.05 * r.max_von_mises_mpa) {
        const std::size_t peak = static_cast<std::size_t>(r.max_von_mises_raw_node);
        int nearest = -1;
        const bool read_there = clamp_was_read(points, clamped, at_fixture.read, peak, mesh_quality.edge_typical_mm, nearest);
        const bool under_bead = std::find(weld_nodes.begin(), weld_nodes.end(), r.max_von_mises_raw_node) != weld_nodes.end();
        char at[96] = {0};
        std::snprintf(at, sizeof(at), "(%.4g, %.4g, %.4g) mm",
                      points[3 * peak], points[3 * peak + 1], points[3 * peak + 2]);
        if (under_bead)
            excluded_peak_warning =
                "weld_peak_excluded: the mesh shows " + mechanical::fmt(r.max_von_mises_raw_mpa) + " MPa at " + at +
                ", under a weld bead. The bead is not in the mesh, so that number grows as the mesh gets finer. The "
                "peak stress of " + mechanical::fmt(r.max_von_mises_mpa) + " MPa and the safety factor leave that "
                "strip out. The weld there is judged by the force it carries.";
        else if (!read_there)
            excluded_peak_warning =
                "peak excluded near fixtures: the mesh shows " + mechanical::fmt(r.max_von_mises_raw_mpa) +
                " MPa beside " + fixture_name(nearest) + " at " + at + ", and the reported peak of " +
                mechanical::fmt(r.max_von_mises_mpa) +
                " MPa leaves that out. The part is too thin behind that face to tell how much of it is real and "
                "how much the rigid clamp's own error. To be safe, judge that spot by "
                "summary.max_von_mises_raw_mpa" +
                (gives_factor ? " and summary.min_fos_raw (" + mechanical::fmt(r.min_fos_raw) + ")" : std::string());
        else if (beside_clamp >= 0 && r.von_mises[static_cast<std::size_t>(beside_clamp)] > 1.05 * r.max_von_mises_mpa) {
            const double* spot = &points[3 * static_cast<std::size_t>(beside_clamp)];
            std::snprintf(at, sizeof(at), "(%.4g, %.4g, %.4g) mm", spot[0], spot[1], spot[2]);
            excluded_peak_warning =
                "peak excluded near fixtures: the mesh shows " +
                mechanical::fmt(r.von_mises[static_cast<std::size_t>(beside_clamp)]) + " MPa at " + at + ", close to " +
                fixture_name(nearest) + " but not on it. The reported peak of " + mechanical::fmt(r.max_von_mises_mpa) +
                " MPa leaves that out, because so close to a rigid clamp the mesh cannot tell a real stress from the "
                "clamp's own error. If the part has a hole, a notch or a dip there, judge it by that number.";
        }
        if (!excluded_peak_warning.empty()) notes.push_back(excluded_peak_warning);
    }
    // Post-processing (failure criteria + result packaging) — dtor fires at function exit,
    // BEFORE _study's (declared earlier), so the phase lands inside this study.
    chudware::prof::phases::PhaseScope _post("post");

    // ── Additive failure-criterion summary (Tresca / Rankine) ────────────────
    // Computed from the per-node principal stresses the solver already produced;
    // does NOT touch the existing summary keys.
    //   tresca_i        = p1_i - p3_i           (max-shear-stress equivalent)
    //   abs_principal_i = max(|p1_i|, |p3_i|)   (max-normal-stress / Rankine)
    double max_tresca = 0.0, max_abs_principal = 0.0;
    {
        const size_t nn = std::min(r.principal1.size(), r.principal3.size());
        for (size_t i = 0; i < nn; ++i) {
            if (unjudged(i)) continue;
            const double tr = r.principal1[i] - r.principal3[i];
            const double ap =
                std::max(std::abs(r.principal1[i]), std::abs(r.principal3[i]));
            if (tr > max_tresca) max_tresca = tr;
            if (ap > max_abs_principal) max_abs_principal = ap;
        }
    }
    auto clamp_fos = [](double yld, double denom) -> double {
        if (yld <= 0.0) return 15.0;  // no yield strength -> leave at max FoS
        double f = yld / std::max(denom, 1e-9);
        if (f < 0.0) f = 0.0;
        if (f > 15.0) f = 15.0;
        return f;
    };
    double min_fos_tresca = clamp_fos(yield_mpa, max_tresca);
    double min_fos_rankine = clamp_fos(yield_mpa, max_abs_principal);
    if (!element_materials.materials.empty()) {
        std::vector<double> node_yield(r.principal1.size(), std::numeric_limits<double>::infinity());
        for (size_t c = 0; c < tets.size(); ++c) {
            double& y = node_yield[static_cast<size_t>(tets[c])];
            y = std::min(y, element_materials.materials[element_materials.elem_material[c / nodes_per_elem]].yield_mpa);
        }
        min_fos_tresca = min_fos_rankine = 15.0;
        for (size_t i = 0; i < r.principal1.size(); ++i) {
            if (unjudged(i)) continue;
            const double own_yield = node_yield[i];
            min_fos_tresca = std::min(min_fos_tresca, clamp_fos(own_yield, r.principal1[i] - r.principal3[i]));
            min_fos_rankine = std::min(min_fos_rankine,
                clamp_fos(own_yield, std::max(std::abs(r.principal1[i]), std::abs(r.principal3[i]))));
        }
    }

    json out = {{"ok", true},
                {"displacement", r.displacement},
                {"disp_magnitude", r.disp_magnitude},
                {"von_mises", r.von_mises},
                // Additive stress fields (do not affect existing keys / parity).
                {"principal1", r.principal1},
                {"principal3", r.principal3},
                {"max_shear", r.max_shear},
                {"stress_xx", r.stress_xx},
                {"stress_yy", r.stress_yy},
                {"stress_zz", r.stress_zz},
                {"stress_xy", r.stress_xy},
                {"stress_yz", r.stress_yz},
                {"stress_xz", r.stress_xz},
                // The per-node 1/0 selector the summary reduction used, shipped
                // beside the field it selects (and written into the .vtu) so the
                // reported peak is reproducible from the arrays in this reply.
                {"summary_node", r.summary_node},
                {"n_dof", r.n_dof},
                {"n_nodes", r.n_nodes},
                {"n_elems", r.n_elems},
                {"mesh_type_used", mesh_type_used},
                {"summary",
                 {{"max_von_mises_mpa", round_nd(r.max_von_mises_mpa, 4)},
                  {"max_von_mises_masked_mpa", round_nd(masked_peak, 4)},
                  {"min_fos_masked", round_nd(masked_fos, 4)},
                  {"max_disp_mm", round_nd(r.max_disp_mm, 6)},
                  {"min_fos", round_nd(r.min_fos, 4)},
                  {"max_principal_mpa", round_nd(r.max_principal_mpa, 4)},
                  {"min_principal_mpa", round_nd(r.min_principal_mpa, 4)},
                  {"max_shear_mpa", round_nd(r.max_shear_mpa, 4)},
                  // Additive failure-criterion summary (does not alter existing keys).
                  {"min_fos_tresca", round_nd(min_fos_tresca, 4)},
                  {"min_fos_rankine", round_nd(min_fos_rankine, 4)},
                  {"max_tresca_mpa", round_nd(max_tresca, 4)},
                  {"max_abs_principal_mpa", round_nd(max_abs_principal, 4)},
                  // ── What these scalars are a reduction of ──
                  // The *_masked twins and the principal/shear extrema are taken over the
                  // nodes OUTSIDE two element rings of an ideal fixed constraint (a clamp
                  // singularity is mesh-dependent, not a material-comparable design
                  // value). max_von_mises_mpa and min_fos also count the stress at the
                  // fixed face, read from outside those rings. That is a decision, and a
                  // reader holding the nodal field — or the .vtu — sees a higher
                  // peak with no way to know why, so the decision is stated, the
                  // unmasked reduction is reported beside it, and the per-key lists
                  // say exactly which scalars in THIS object share the mask (the
                  // Tresca/Rankine pair is unmasked, and sits right next to the
                  // masked von Mises number).
                  {"max_von_mises_reduction",
                   r.summary_excluded_nodes == 0 ? std::string("node_averaged")
                   : peak_at_fixture             ? std::string(masked_reduction) + "_plus_fixed_face"
                                                 : std::string(masked_reduction)},
                  {"max_von_mises_raw_mpa", round_nd(r.max_von_mises_raw_mpa, 4)},
                  {"min_fos_raw", round_nd(r.min_fos_raw, 4)},
                  {"summary_nodes_total", r.n_nodes},
                  {"summary_nodes_excluded", r.summary_excluded_nodes},
                  {"reduction_masked_keys",
                   json::array({"max_von_mises_mpa", "min_fos", "max_principal_mpa",
                                "min_principal_mpa", "max_shear_mpa"})},
                  {"reduction_unmasked_keys",
                   json::array({"max_disp_mm", "max_von_mises_raw_mpa", "min_fos_raw",
                                "max_tresca_mpa", "max_abs_principal_mpa",
                                "min_fos_tresca", "min_fos_rankine"})}}},
                {"solver_notes", notes}};
    if (peak_at_fixture) out["summary"]["fixed_face_at_mm"] = fixture_at;
    // Bounded spatially separated nodal peaks, including the fixture ring. These are
    // mesh-dependent samples, not independent stress-concentration classifications.
    if (r.von_mises.size() == static_cast<size_t>(n_nodes) &&
        points.size() == static_cast<size_t>(3 * n_nodes)) {
        json spots = json::array();
        std::vector<int> selected;
        const double radius = std::max(0.0, mesh_quality.char_len_mm);
        std::vector<double> finite_stresses;
        finite_stresses.reserve(r.von_mises.size());
        for (std::size_t i = 0; i < r.von_mises.size(); ++i)
            if (const double value = r.von_mises[i]; std::isfinite(value) && value >= 0.0 && !unjudged(i)) finite_stresses.push_back(value);
        double median = 0.0;
        if (!finite_stresses.empty()) {
            const size_t mid = finite_stresses.size() / 2;
            std::nth_element(finite_stresses.begin(), finite_stresses.begin() + mid,
                             finite_stresses.end());
            median = finite_stresses[mid];
            if (finite_stresses.size() % 2 == 0)
                median = (median + *std::max_element(finite_stresses.begin(),
                                                      finite_stresses.begin() + mid)) / 2.0;
            out["median_von_mises_mpa"] = median;
        }
        for (int rank = 0; rank < 10; ++rank) {
            int best = -1;
            for (int i = 0; i < n_nodes; ++i) {
                if (!std::isfinite(r.von_mises[i]) || r.von_mises[i] < 0.0 || unjudged(static_cast<std::size_t>(i))) continue;
                bool clustered = false;
                for (int j : selected) {
                    double d2 = 0.0;
                    for (int c = 0; c < 3; ++c) {
                        const double d = points[3 * i + c] - points[3 * j + c];
                        d2 += d * d;
                    }
                    if (d2 <= radius * radius) { clustered = true; break; }
                }
                if (!clustered && (best < 0 || r.von_mises[i] > r.von_mises[best])) best = i;
            }
            if (best < 0) break;
            selected.push_back(best);
            json spot = {{"id", "node-" + std::to_string(best)}, {"node", best},
                         {"location_mm", {points[3 * best], points[3 * best + 1],
                                          points[3 * best + 2]}},
                         {"von_mises_mpa", r.von_mises[best]}};
            if (median > 0.0) spot["stress_to_median_ratio"] = r.von_mises[best] / median;
            if (static_cast<size_t>(best) < r.factor_of_safety.size() &&
                std::isfinite(r.factor_of_safety[best]))
                spot["factor_of_safety"] = r.factor_of_safety[best];
            if (static_cast<size_t>(best) < r.summary_node.size())
                spot["included_in_summary"] = r.summary_node[best] != 0;
            spots.push_back(std::move(spot));
        }
        out["hot_spots"] = std::move(spots);
        out["hot_spot_cluster_radius_mm"] = radius;
        if (r.factor_of_safety.size() == static_cast<size_t>(n_nodes)) {
            selected.clear();
            json low = json::array();
            for (int rank = 0; rank < 10; ++rank) {
                int best = -1;
                for (int i = 0; i < n_nodes; ++i) {
                    if (!std::isfinite(r.factor_of_safety[i]) || r.factor_of_safety[i] < 0.0 ||
                        !std::isfinite(r.von_mises[i]) || unjudged(static_cast<std::size_t>(i)))
                        continue;
                    bool clustered = false;
                    for (int j : selected) {
                        double d2 = 0.0;
                        for (int c = 0; c < 3; ++c) {
                            const double d = points[3 * i + c] - points[3 * j + c];
                            d2 += d * d;
                        }
                        if (d2 <= radius * radius) { clustered = true; break; }
                    }
                    if (!clustered && (best < 0 || r.factor_of_safety[i] < r.factor_of_safety[best]))
                        best = i;
                }
                if (best < 0) break;
                selected.push_back(best);
                low.push_back({{"id", "node-" + std::to_string(best)}, {"node", best},
                               {"location_mm", {points[3 * best], points[3 * best + 1],
                                                points[3 * best + 2]}},
                               {"factor_of_safety", r.factor_of_safety[best]},
                               {"von_mises_mpa", r.von_mises[best]}});
            }
            out["low_fos_regions"] = std::move(low);
        }
    }
    if (mesh_advisor) out["advisor"] = detail::mesh_advisor_json(*mesh_advisor);
    // Contact rides BESIDE summary/reactions/mesh_quality, like every other evidence
    // block: the equilibrium check and the contact resultants have to be read together.
    if (contact_enabled || interfaces_enabled) out["contact"] = contact_json();
    if (!r.von_mises_change.empty()) out["von_mises_change"] = r.von_mises_change;
    if (study.value("stress_rate", false) && !r.stress_rate[0].empty()) out["stress_rate"] = r.stress_rate;
    if (study.value("stress_rate", false) && !r.bolt_squeeze[0].empty()) out["bolt_squeeze"] = r.bolt_squeeze;
    if (const auto beside = chudware::sim::clamp_shares(tets, r.von_mises, clamped, r.summary_node, at_fixture); !beside.nodes.empty())
        out["clamp_shares"] = {{"nodes", beside.nodes}, {"shares", beside.shares}};
    if (r.large_stress && study.value("real_stress", false)) {  // the same fields of the part as it really stands
        json& real = out["real_stress"];
        real["von_mises"] = r.large_stress->von_mises;
        const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz", "stress_xy", "stress_yz", "stress_xz"};
        for (std::size_t k = 0; k < 6; ++k) real[parts[k]] = r.large_stress->stress[k];
        if (const auto beside = chudware::sim::clamp_shares(tets, r.large_stress->von_mises, clamped, r.summary_node, large_face); !beside.nodes.empty())
            real["clamp_shares"] = {{"nodes", beside.nodes}, {"shares", beside.shares}};
    }
    if (!bolt_report.is_null()) out["bolts"] = bolt_report;
    if (!weld_specs.empty())
        out["welds"] = welds.report(r, contact_set, element_materials, yield_mpa, fixed_nodes);
    if (study.value("return_mesh", false))
        out["mesh"] = {{"points", points}, {"tets", tets}, {"nodes_per_elem", nodes_per_elem}};
    if (!weld_specs.empty() && nodes_per_elem == 10 && study.value("weld_sites", false))
        out["weld_sites"] = welds.sites(r, contact_set);
    if (contact_enabled && contact_resolution.closed_fit_pairs > 0)
        out["summary"]["contact_resolution_note"] = kClosedFitNote;
    for (const std::string& text : contact_doubts) {
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    std::vector<std::uint8_t> at_contact_edge;  // nodes beside a sharp edge that presses
    double contact_edge_share = 0.0, contact_edge_off = 0.0;
    std::vector<std::uint8_t> marked_nodes;  // SummaryExtreme::marked
    if (contact_enabled) {
        // A part that bites at sharp edges has a stress there that rises with every refinement. Say
        // so, and give the peak a fixed distance away from those edges.
        double pushed = 0.0, on_edges = 0.0, area = 0.0, edge_area = 0.0;
        std::vector<int> bites;
        std::vector<char> pressed(r.von_mises.size());  // nodes of the element faces in those places
        std::vector<std::pair<std::size_t, double>> pushes;  // pairs that press, and how hard
        for (size_t p = 0; p < contact_set.springs.size(); ++p) {
            const ContactSpring& s = contact_set.springs[p];
            area += s.area_mm2;
            if (contact_set.edge_node[p] >= 0) edge_area += s.area_mm2;
            double gap = s.gap0_mm;
            const auto move = [&](int node, double weight) {
                for (size_t c = 0; c < 3; ++c)
                    gap += weight * s.normal[c] * r.displacement[static_cast<size_t>(node) * 3 + c];
            };
            if (s.opening.empty()) { move(s.b, 1.0); move(s.a, -1.0); }
            for (const auto& [node, weight] : s.opening) move(node, weight);
            if (gap >= 0.0) continue;
            pushed -= s.k * gap;
            pushes.emplace_back(p, -s.k * gap);
            const bool edge = contact_set.edge_node[p] >= 0;
            if (few_points_error >= 0.0) bites.push_back(s.a);
            if (edge) {
                on_edges -= s.k * gap;
                bites.push_back(contact_set.edge_node[p]);
            }
            if (edge || few_points_error >= 0.0)
                for (const auto& [node, weight] : s.opening) pressed[static_cast<size_t>(node)] = 1;
        }
        std::sort(bites.begin(), bites.end());
        bites.erase(std::unique(bites.begin(), bites.end()), bites.end());
        if (contact_report.tipping_unchecked) {
            if (!out.contains("warnings") || !out["warnings"].is_array())
                out["warnings"] = json::array();
            out["warnings"].push_back(
                "tipping_unchecked: the contact is too large for the check that its pushes can "
                "balance the load. Check by hand that no part tips over or slides away");
        }
        const double shown = out["summary"].value("max_disp_mm", 0.0);
        if (contact_report.free_motion_mm > 0.05 * shown && contact_report.free_motion_mm > 1e-4) {
            char text[500];
            std::snprintf(text, sizeof(text),
                "free_motion: a part can still slide or turn where it touches, and nothing in this "
                "study says how far. %.3g mm of such motion was left out of the movement shown. The "
                "stresses don't depend on it. Fix or bolt the part if it must not move%s",
                contact_report.free_motion_mm,
                r.buckles_without_sliding ? ". The buckling check takes it as not sliding" : "");
            if (!out.contains("warnings") || !out["warnings"].is_array())
                out["warnings"] = json::array();
            out["warnings"].push_back(text);
        }
        const double fraction = pushed > 0.0 ? on_edges / pushed : 0.0;
        out["contact"]["edge_force_fraction"] = round_nd(fraction, 4);
        // Half the force is enough where the edges are a small part of the contact; on a flat pad
        // with a coarse mesh they are most of it.
        bool bitten = few_points_error >= 0.0 || fraction > kEdgeBiteFraction || (fraction > 0.5 && fraction * area > 2.0 * edge_area);
        // Tight bolts press the parts together so hard that an edge the load bends a part over holds a small share of the whole. There the
        // share of the force within three elements of it tells. It only matters where the stress is near the peak.
        if (!bitten && !bolts.empty() && contact_set.interface_h_mm > 0.0) {
            const double reach = 3.0 * contact_set.interface_h_mm;   // not "near": a macro in the Windows headers
            std::vector<int> there;
            std::vector<char> under(r.von_mises.size());
            for (const auto& [p, push] : pushes) {
                const ContactSpring& s = contact_set.springs[p];
                if (contact_set.edge_node[p] < 0 || !s.at) continue;
                double all = 0.0, on_edge = 0.0;
                for (const auto& [q, other] : pushes) {
                    const ContactSpring& o = contact_set.springs[q];
                    if (o.group != s.group || !o.at ||
                        std::hypot((*o.at)[0] - (*s.at)[0], (*o.at)[1] - (*s.at)[1], (*o.at)[2] - (*s.at)[2]) > reach) continue;
                    all += other;
                    if (contact_set.edge_node[q] >= 0) on_edge += other;
                }
                if (on_edge <= kEdgeBiteFraction * all) continue;
                there.push_back(contact_set.edge_node[p]);
                for (const auto& [node, weight] : s.opening) under[static_cast<std::size_t>(node)] = 1;
            }
            const chudware::sim::LoadState state = chudware::sim::load_state_of(r);
            double peak = 0.0, at_edges = 0.0;
            for (std::size_t i = 0; i < under.size(); ++i)
                if (r.summary_node[i]) peak = std::max(peak, state.judged(i));
            for (std::size_t i = 0; i < under.size(); ++i)
                if (under[i] && r.summary_node[i]) at_edges = std::max(at_edges, state.judged(i));
            if (at_edges >= 0.9 * peak && peak > 0.0) {
                std::sort(there.begin(), there.end());
                there.erase(std::unique(there.begin(), there.end()), there.end());
                bites = std::move(there);
                pressed = std::move(under);
                bitten = true;
            }
        }
        if (bitten) {
            // Averaging to the nodes spreads that stress over every element that touches such an edge.
            std::vector<std::uint8_t> beside(r.von_mises.size());
            const auto stride = static_cast<size_t>(nodes_per_elem);
            for (size_t t = 0; t + stride <= tets.size(); t += stride) {
                const int* const e = &tets[t];
                const bool touches =
                    std::any_of(e, e + stride, [&](int n) { return std::binary_search(bites.begin(), bites.end(), n); }) ||
                    std::count_if(e, e + 4, [&](int n) { return pressed[static_cast<size_t>(n)] != 0; }) > 2;
                if (touches)
                    for (size_t j = 0; j < stride; ++j) beside[static_cast<size_t>(e[j])] = 1;
            }
            const double least = 0.1 * std::sqrt(contact_set.candidate_area_mm2);
            double peak = at_fixture.node >= 0 ? at_fixture.von_mises_mpa : 0.0, away = least;
            for (size_t i = 0; i < beside.size(); ++i) {
                double off = std::numeric_limits<double>::infinity();
                for (const int n : bites) {
                    double square = 0.0;
                    for (size_t c = 0; c < 3; ++c) {
                        const double d = points[i * 3 + c] - points[static_cast<size_t>(n) * 3 + c];
                        square += d * d;
                    }
                    off = std::min(off, square);
                }
                off = std::sqrt(off);
                if (off < least) beside[i] = 1;
                if (beside[i]) away = std::max(away, off);
                else if (r.summary_node[i]) peak = std::max(peak, r.von_mises[i]);
            }
            out["summary"]["max_von_mises_away_from_contact_edges_mpa"] = round_nd(peak, 4);
            if (few_points_error >= 0.0) {
                out["summary"]["peak_stress_converges"] = false;
                char text[640];
                std::snprintf(text, sizeof(text),
                    "contact_few_points: the parts touch at only %d points of the mesh. The forces hold, "
                    "and the largest movement is good to about %.0f %%. There is no contact pressure and no "
                    "safety factor, and the peak stress at those points is not a real figure. %.3g mm away "
                    "from them the peak is %.4g MPa. For the pressure, set Element size at contact "
                    "(contact.interface_size_mm) to about %.2g mm",
                    contact_resolution.active_nodes, std::max(1.0, std::ceil(100.0 * few_points_error)),
                    away, peak, contact_resolution.required_interface_size_mm);
                if (!out.contains("warnings") || !out["warnings"].is_array())
                    out["warnings"] = json::array();
                out["warnings"].push_back(text);
            } else {  // marked below, with the other places
                at_contact_edge = std::move(beside);
                contact_edge_share = fraction;
                contact_edge_off = away;
            }
        } else if (nodes_per_elem == 10) {  // linear elements are a draft and give no figure to settle
            constexpr double kSettled = 0.05;
            const double size = contact_interface_size > 0.0 ? contact_interface_size : contact_set.interface_h_mm;
            // A weld holds its parts at a line, and the mesh alone decides how hard they press beside it.
            const std::unordered_set<int> under_bead(weld_nodes.begin(), weld_nodes.end());
            std::unordered_set<int> welded;
            for (const ContactSpring& s : contact_set.springs)
                if (under_bead.count(s.a) || under_bead.count(s.b)) welded.insert(s.group);
            for (const FeaContactGroup& g : contact_report.groups) {
                if (welded.count(g.group)) continue;
                if (g.peak_pressure_loss <= kSettled || g.contact_force_n < 0.01 * pushed) continue;
                const std::array<int, 2> bodies = group_bodies(g.group);
                char text[480];
                std::snprintf(text, sizeof(text),
                    "contact_pressure_coarse: the peak contact pressure between body %d and body %d can "
                    "read about %.0f %% low, because the elements are large for this contact. Set Element size at "
                    "contact (contact.interface_size_mm) to about %.2g mm and compare. If it keeps rising, it sits "
                    "on an edge and has no fixed value",
                    bodies[0], bodies[1], 100.0 * g.peak_pressure_loss,
                    size * std::sqrt(kSettled / g.peak_pressure_loss));
                if (!out.contains("warnings") || !out["warnings"].is_array())
                    out["warnings"] = json::array();
                out["warnings"].push_back(text);
            }
        }
    }
    if (coarse_seats > 0 && nodes_per_elem == 10 && !study.contains("bolt_seat_elements")) {
        char text[400];
        std::snprintf(text, sizeof text,
                      "bolt_seats_coarse: under the heads of %d of %zu bolts the elements are %.2g mm wide, about as wide as the ring that presses. "
                      "The stress and the contact pressure beside those bolts can read about 10 %% low, and the result does not show it. Use "
                      "elements of %.2g mm or smaller there",
                      coarse_seats, bolts.size(), widest_seat_mm, seat_size_mm);
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    // Plasticity rides beside them for the same reason: summary.max_von_mises_mpa is
    // still the stress, but with the law on it is CAPPED at the flow stress
    // (yield + hardening_mpa * max_equivalent_plastic_strain), and a reader comparing
    // it against an elastic run needs the plastic state to know why it moved.
    if (plastic_enabled) {
        out["plasticity"] = plasticity_json();
        if (static_cast<int>(r.equivalent_plastic_strain.size()) == r.n_nodes)
            out["equivalent_plastic_strain"] = r.equivalent_plastic_strain;
        if (stays_known) out["permanent_displacement"] = r.permanent_displacement;
    }
    out["mesh_quality"] = detail::mesh_quality_json(
        mesh_quality, static_cast<std::size_t>(r.n_nodes),
        static_cast<std::size_t>(r.n_elems), nodes_per_elem);
    detail::warn_mesh_shape(out, mesh_quality);
    if (!mesh_quality.loose_tets.empty() || !mesh_quality.inner_edges.empty() || !at_contact_edge.empty() ||
        !r.bolt_squeeze[0].empty()) {
        const auto n = static_cast<std::size_t>(r.n_nodes);
        std::vector<double> tresca(n), rankine(n), fos(n, 15.0), fos_tresca(n), fos_rankine(n);
        const auto yield_at = [&](std::size_t i) {
            return per_body_material ? element_materials.materials[node_material_id(static_cast<int>(i))].yield_mpa
                                     : yield_mpa;
        };
        std::vector<double> von_mises = r.von_mises;  // of what is judged
        for (std::size_t i = 0; i < n; ++i) {
            if (unjudged(i)) {
                von_mises[i] = tresca[i] = rankine[i] = 0.0;
                fos_tresca[i] = fos_rankine[i] = 15.0;
                continue;
            }
            const double own_yield = yield_at(i);
            tresca[i] = r.principal1[i] - r.principal3[i];
            rankine[i] = std::max(std::abs(r.principal1[i]), std::abs(r.principal3[i]));
            fos_tresca[i] = clamp_fos(own_yield, tresca[i]);
            fos_rankine[i] = clamp_fos(own_yield, rankine[i]);
        }
        if (r.factor_of_safety.size() == n) {
            fos = r.factor_of_safety;
        } else {
            for (std::size_t k = 0; k < tets.size(); ++k) {
                double& at = fos[static_cast<std::size_t>(tets[k])];
                at = std::min(at, r.element_factor_of_safety[k / static_cast<std::size_t>(nodes_per_elem)]);
            }
        }
        const auto zone = chudware::sim::loose_zone(mesh_quality.loose_tets, tets, nodes_per_elem, n);
        const auto corner = chudware::sim::inner_corner_zone(
            mesh_quality.inner_edges, points, tets, nodes_per_elem, r.von_mises);
        for (const char* list : {"hot_spots", "low_fos_regions"})
            if (out.contains(list))
                for (json& spot : out[list]) {
                    const auto node = spot["node"].get<std::size_t>();
                    if (!zone.empty() && zone[node]) spot["on_loose_element"] = true;
                    if (!corner.edge.empty() && corner.edge[node] >= 0) spot["at_inner_corner"] = true;
                    if (!at_contact_edge.empty() && at_contact_edge[node]) spot["at_contact_edge"] = true;
                }
        // Where a bolt squeezes the part, each value also without that squeeze.
        std::vector<std::uint8_t> squeezed;
        std::map<std::string, std::vector<double>> eased;
        if (!r.bolt_squeeze[0].empty()) {
            const chudware::sim::LoadState state = chudware::sim::load_state_of(r);
            squeezed.assign(n, 0);
            for (const char* key : {"max_von_mises_mpa", "max_principal_mpa", "min_principal_mpa", "max_shear_mpa",
                                    "max_tresca_mpa", "max_abs_principal_mpa", "min_fos", "min_fos_tresca",
                                    "min_fos_rankine"})
                eased[key].resize(n);  // read only at squeezed nodes
            for (std::size_t i = 0; i < n; ++i) {
                const double von_mises = state.judged(i);
                if (!(von_mises < r.von_mises[i])) continue;
                squeezed[i] = 1;
                const Eigen::Vector3d p =
                    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d>(
                        state.at(i) + chudware::sim::matrix_at(state.squeeze, i), Eigen::EigenvaluesOnly).eigenvalues();
                const double apart = p(2) - p(0), largest = std::max(std::abs(p(0)), std::abs(p(2)));
                eased["max_von_mises_mpa"][i] = von_mises;
                eased["max_principal_mpa"][i] = p(2);
                eased["min_principal_mpa"][i] = p(0);
                eased["max_shear_mpa"][i] = 0.5 * apart;
                eased["max_tresca_mpa"][i] = apart;
                eased["max_abs_principal_mpa"][i] = largest;
                eased["min_fos"][i] = clamp_fos(yield_at(i), von_mises);
                eased["min_fos_tresca"][i] = clamp_fos(yield_at(i), apart);
                eased["min_fos_rankine"][i] = clamp_fos(yield_at(i), largest);
            }
            eased["max_von_mises_raw_mpa"] = eased["max_von_mises_mpa"];
            eased["min_fos_raw"] = eased["min_fos"];
        }
        marked_nodes.resize(n);
        for (std::size_t i = 0; i < n; ++i)
            marked_nodes[i] = (!zone.empty() && zone[i] ? 1 : 0) |
                              (!corner.edge.empty() && corner.edge[i] >= 0 ? kInnerCorner : 0) |
                              (!at_contact_edge.empty() && at_contact_edge[i] ? 4 : 0) |
                              (!squeezed.empty() && squeezed[i] ? kBoltSqueeze : 0);
        const auto* counted = &r.summary_node;
        std::vector<chudware::sim::SummaryExtreme> extremes = {
            {"max_von_mises_mpa", &r.von_mises, true, counted},
            {"max_disp_mm", &r.disp_magnitude},
            {"max_principal_mpa", &r.principal1, true, counted},
            {"min_principal_mpa", &r.principal3, false, counted},
            {"max_shear_mpa", &r.max_shear, true, counted},
            {"max_von_mises_raw_mpa", &von_mises},
            {"max_tresca_mpa", &tresca},
            {"max_abs_principal_mpa", &rankine}};
        if (gives_factor)
            extremes.insert(extremes.end(), {{"min_fos", &fos, false, counted},
                                             {"min_fos_raw", &fos, false},
                                             {"min_fos_tresca", &fos_tresca, false},
                                             {"min_fos_rankine", &fos_rankine, false}});
        for (chudware::sim::SummaryExtreme& x : extremes)
            if (std::string(x.key) != "max_disp_mm") x.marked = &marked_nodes;
        if (at_fixture.node >= 0)
            for (chudware::sim::SummaryExtreme& x : extremes) {
                const std::string key = x.key;
                if (key != "max_von_mises_mpa" && key != "min_fos") continue;
                x.beside = key == "min_fos" ? at_fixture.min_fos : at_fixture.von_mises_mpa;
                x.beside_at = fixture_at;
            }
        for (chudware::sim::SummaryExtreme& x : extremes) {
            const auto field = eased.find(x.key);
            if (field == eased.end()) continue;
            for (std::size_t i = 0; i < n; ++i) {
                if (marked_nodes[i] != kBoltSqueeze || (x.only && !(*x.only)[i])) continue;
                const double value = field->second[i];
                if (std::isfinite(x.beside) && !(x.largest ? value > x.beside : value < x.beside)) continue;
                x.beside = value;
                x.beside_at = {points[3 * i], points[3 * i + 1], points[3 * i + 2]};
            }
        }
        detail::warn_loose_elements(out, mesh_quality, points, tets, nodes_per_elem,
                                    loose_at.warnings, extremes);
        // Past yield the stress stays at the material's own limit in such a corner. The plastic
        // strain is what then has none.
        const auto& strain = r.equivalent_plastic_strain;
        const auto most = std::max_element(strain.begin(), strain.end());
        std::string corner_text;
        if (most == strain.end() || !(*most > 0.0))
            corner_text = chudware::sim::mark_inner_corner(out["summary"], corner,
                                                           mesh_quality.inner_edges, points, extremes);
        else if (!corner.edge.empty() && corner.edge[static_cast<std::size_t>(most - strain.begin())] >= 0)
            corner_text =
                "inner_corner_peak: the largest plastic strain lies at a sharp inner corner, where it "
                "keeps rising with every finer mesh. A real corner has a radius: add it to the part "
                "to judge the strain there.";
        std::string edge_text;
        if (!at_contact_edge.empty()) {
            const bool yields = most != strain.end() && *most > 0.0;
            const bool most_there = yields && at_contact_edge[static_cast<std::size_t>(most - strain.begin())];
            edge_text = report_contact_edges(out["summary"], at_contact_edge, contact_edge_share, contact_edge_off,
                                             points, extremes, yields, most_there);
        }
        if (!squeezed.empty()) {  // no warning: the bolts have their own check
            std::vector<chudware::sim::SummaryExtreme> stresses;
            for (const chudware::sim::SummaryExtreme& x : extremes)
                if (std::string(x.key) != "max_disp_mm") stresses.push_back(x);
            chudware::sim::mark_extremes(
                out["summary"], "bolt_squeeze", squeezed, points, stresses, [](const std::string& spot) {
                    return "Lies between the head and nut of a bolt, near " + spot +
                           ". The pressure under the head judges how hard the bolt may squeeze the part there.";
                });
        }
        for (std::string& text : {std::ref(corner_text), std::ref(edge_text)}) {
            if (text.empty()) continue;
            if (!out.contains("warnings") || !out["warnings"].is_array())
                out["warnings"] = json::array();
            out["warnings"].push_back(text);
        }
    }
    // How far the mesh can throw the peak stress off. Not with yielding, which levels the stress out and with it the scatter.
    if (nodes_per_elem == 10 && !plastic_enabled && r.stress_scatter.size() == r.von_mises.size()) {
        const chudware::sim::LoadState state = chudware::sim::load_state_of(r);
        const auto counts = [&](std::size_t i) { return r.summary_node[i] && (marked_nodes.empty() || !(marked_nodes[i] & ~kBoltSqueeze)); };
        const auto judged = [&](std::size_t i) { return state.judged(i); };
        // Where the squeeze of a bolt is set aside, its share of the scatter is too.
        const auto scatter = [&](std::size_t i) { return r.stress_scatter[i] * (r.von_mises[i] > 0.0 ? std::min(1.0, state.judged(i) / r.von_mises[i]) : 1.0); };
        double peak = 0.0;
        for (std::size_t i = 0; i < r.von_mises.size(); ++i)
            if (counts(i)) peak = std::max(peak, judged(i));
        const bool read_at_face = at_fixture.node >= 0 && at_fixture.von_mises_mpa > peak;
        const double error = chudware::sim::peak_error_percent(
            points, counts, judged, scatter,
            {at_fixture.node < 0 ? 0.0 : at_fixture.von_mises_mpa, at_fixture.from, at_fixture.curve,
             at_fixture.node == at_fixture.forces_node && at_fixture.curve == 1.0 ? at_fixture.forces_error_percent : 0.0});
        // The safety factor that decides: a marked one is judged by the rest of the part.
        double decides = gives_factor ? r.min_fos : 0.0;
        for (const char* name : chudware::sim::kMarkBlocks)
            if (const auto block = out["summary"].find(name); block != out["summary"].end())
                if (const json rest = block->value("elsewhere", json::object()); rest.contains("min_fos") && rest["min_fos"].is_number())
                    decides = rest["min_fos"].get<double>();
        std::vector<std::string> texts;
        if (read_at_face && at_fixture.too_coarse) {
            out["summary"]["peak_stress_mesh_error_percent"] = nullptr;
            texts.push_back("peak_stress_coarse: the peak stress is at a fixed face where the elements are larger than "
                            "the part is thick, so it can be far off. Use smaller elements, at most half the thickness");
        } else if (read_at_face && !at_fixture.from.empty() && pressed_by_bolt(Eigen::Vector3d::Map(at_fixture.nearer.data()), bolt_specs)) {
            out["summary"]["peak_stress_mesh_error_percent"] = nullptr;
            texts.push_back("clamp_beside_bolt: the highest stress is at a fixed face so close to a bolt that the clamp and the squeeze of the "
                            "bolt act on the same metal. On other meshes it came out a third higher or lower, so the safety factor is not "
                            "reliable. Fix the part farther from the bolt, by at least the thickness of the clamped parts, or add the part that "
                            "holds it there");
        } else if (std::isfinite(error)) {
            out["summary"]["peak_stress_mesh_error_percent"] = round_nd(error, 2);
            if (error > 10.0)
                texts.push_back("peak_stress_coarse: the mesh can throw the peak stress and the safety factor off by more "
                                "than 10 %, because the stress differs a lot between neighboring elements there. Use "
                                "smaller elements and compare");
            if (decides >= 1.0 && decides < 1.0 + error / 100.0)
                texts.push_back("margin_within_mesh_error: the safety factor is above 1 by less than the mesh can throw it "
                                "off, so the part may yield. Use smaller elements before you rely on it");
        }
        for (const std::string& text : texts) {
            if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
            out["warnings"].push_back(text);
        }
    }
    if (out["mesh_quality"].contains("underresolved_wall")) {
        out["summary"]["underresolved_wall"] = out["mesh_quality"]["underresolved_wall"];
        out["summary"]["resolution_caveat"] =
            "Underresolved wall: stress and factor of safety do not establish bending safety; "
            "refine through the measured minimum wall before release.";
    }
    if (!body_load.is_null()) out["body_load"] = body_load;
    if (has_heat_load(study)) {
        out["temperature_load"] = heat.report;
        out["temperature"] = heat.temperature_c;
        if (!fixed_nodes.empty())
            heat_warnings.push_back(kHeldHeatWarning);
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        for (const std::string& text : heat_warnings) out["warnings"].push_back(text);
    }
    out["reactions"] = json{{"applied_force_n", r.applied_force_n},
                            {"reaction_force_n", r.reaction_force_n},
                            {"applied_moment_nmm", r.applied_moment_nmm},
                            {"reaction_moment_nmm", r.reaction_moment_nmm},
                            {"equilibrium_error_pct",
                             round_nd(r.equilibrium_error_pct, 6)},
                            {"moment_error_pct", round_nd(r.moment_error_pct, 6)}};
    if (!held_by.empty()) {
        auto places = chudware::sim::held_places(points, tets, nodes_per_elem, held_by);
        chudware::sim::add_ground(places, ground);
        out["reactions"]["supports"] = chudware::sim::supports_at_rest(
            places, chudware::sim::held_loads(ground.points(points), places, r.held_dofs,
                                              Eigen::Map<const Eigen::VectorXd>(r.held_force.data(), static_cast<Eigen::Index>(r.held_force.size()))));
        if (stretches && ground.nodes.empty()) {
            Eigen::VectorXd more(static_cast<Eigen::Index>(r.held_dofs.size()));
            for (size_t i = 0; i < r.held_dofs.size(); ++i) more[static_cast<Eigen::Index>(i)] = r.large->held_force_n[static_cast<size_t>(r.held_dofs[i])];
            const Eigen::MatrixXd each = chudware::sim::held_loads(points, places, r.held_dofs, more);
            for (size_t p = 0; p < places.size(); ++p) {
                json& force = out["reactions"]["supports"][p]["stretch_force_n"] = json::array();
                for (int axis = 0; axis < 3; ++axis) force.push_back(round_nd(each(6 * static_cast<Eigen::Index>(p) + axis, 0), 3));
            }
        }
    }
    if (r.moment_error_pct > 5.0) {
        char text[320];
        std::snprintf(text, sizeof text,
                      "reactions.moment_error_pct is %.1f: the supports do not carry the "
                      "applied moment, although the forces balance. A joint between bodies "
                      "is losing it, so stress and deflection from bending or twisting are "
                      "wrong here. Refine the mesh at the contacting faces and solve again.",
                      r.moment_error_pct);
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    {
        // provenance.solver names the route AND the factorization that produced it.
        const std::string solver_route =
            r.solver.empty() ? std::string("chudware/fea_static")
                             : "chudware/fea_static [" + r.solver + "]";
        out["provenance"] = detail::provenance_json(solver_route.c_str());
        out["provenance"]["governor"] = mesh_quality.governor;
        if (r.iterative.iteration_limit > 0)
            out["provenance"]["linear_solver"] = fea_iterative_report_json(r);
        out["provenance"]["material_mode"] = per_body_material ? "per_body" : "single";
        out["material"] = material_packet;
        out["material"]["interface_stiffness_rule"] = "softer_body_E";
        out["material_id"] = !element_materials.materials.empty()
            ? json(element_materials.elem_material)
            : json(std::vector<uint16_t>(static_cast<size_t>(r.n_elems), 0));
        // The yield strength the solve used for each material_id.
        json yields = json::array();
        for (const auto& m : element_materials.materials) yields.push_back(m.stiffness_mpa ? json() : json(m.yield_mpa));
        if (yields.empty()) yields.push_back(yield_mpa);
        if (no_yield.empty()) out["material_yield_mpa"] = std::move(yields);
        out["element_von_mises"] = r.element_von_mises;
        out["factor_of_safety"] = r.factor_of_safety;
        out["element_factor_of_safety"] = r.element_factor_of_safety;
        if (per_body_material) {
            json summaries = json::object();
            std::vector<double> peaks(mesh_quality.bodies.size(), 0.0);
            std::vector<double> safety(mesh_quality.bodies.size(), 15.0);
            std::vector<size_t> peak_element(mesh_quality.bodies.size(), 0);
            for (size_t e = 0; e < r.element_von_mises.size(); ++e) {
                bool selected = false;
                for (int j = 0; j < nodes_per_elem; ++j)
                    if (r.summary_node[tets[e * nodes_per_elem + j]] > 0) { selected = true; break; }
                if (!selected) continue;
                const size_t b = node_body_index(tets[e * nodes_per_elem]);
                if (r.element_von_mises[e] > peaks[b]) peak_element[b] = e;
                peaks[b] = std::max(peaks[b], r.element_von_mises[e]);
                safety[b] = std::min(safety[b], r.element_factor_of_safety[e]);
            }
            for (size_t b = 0; b < mesh_quality.bodies.size(); ++b)
                for (int ordinal : mesh_quality.bodies[b].source_ordinals)
                    if (const int id = body_material[b]; !element_materials.materials[static_cast<std::size_t>(id)].stiffness_mpa)
                        summaries[std::to_string(ordinal)] = {{"max_von_mises_mpa", peaks[b]}, {"min_fos", safety[b]}};
            const auto zone = chudware::sim::loose_zone(
                mesh_quality.loose_tets, tets, nodes_per_elem, static_cast<size_t>(r.n_nodes));
            for (size_t b = 0; b < mesh_quality.bodies.size() && !zone.empty(); ++b) {
                const int* corner = &tets[peak_element[b] * nodes_per_elem];
                if (std::all_of(corner, corner + 4, [&](int n) { return zone[n] != 0; }))
                    for (int ordinal : mesh_quality.bodies[b].source_ordinals)
                        summaries[std::to_string(ordinal)]["note"] =
                            "Lies on or beside a loose element of the mesh and may be false.";
            }
            out["material"]["body_summary"] = std::move(summaries);
        }
    }

    // ── Result plausibility: is this displacement even a small strain? ───────
    // Between one and ten times the part's own size the fields stay, because a real large
    // deflection is worth diagnosing, but no safety factor can be read from them
    // (sim/part_movement.h). The convergence ladder does not count such a leg.
    out["plausibility"] = movement.evidence();
    if (contact_resolution.unsupported.total > kWarnUnsupported.total ||
        contact_resolution.unsupported.along_load > kWarnUnsupported.along_load) {
        if (!movement.no_margin()) out["plausibility"]["flag"] = "suspect";
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back("contact_unheld: " + contact_resolution.load_path_note);
    }
    if (!never_touch.empty())
        friction_warnings.push_back("contact_pair_apart: interfaces.contact names bodies " + never_touch +
                                    ", but no faces of theirs lie within max_gap_mm, so they pass on no load and could move "
                                    "through each other. Check the body numbers, or raise contact.max_gap_mm.");
    for (const std::string& text : friction_warnings) {
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    std::vector<chudware::sim::DirectionalBody> facings;
    if (nodes_per_elem == 10) facings = sandwich_facings(material_input, mesh_quality, points, tets);
    if (directions || !facings.empty()) {
        std::vector<std::string> texts;
        auto bodies = directional_bodies(material_input, mesh_quality, points.size() / 3);
        if (std::string text = without_strengths(bodies, "directional"); !text.empty()) texts.push_back(std::move(text));
        std::move(facings.begin(), facings.end(), std::back_inserter(bodies));
        out["directional"] = chudware::sim::loaded_directions(std::move(bodies), points, tets, fixed_nodes, element_materials, r.displacement, texts);
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        for (std::string& text : texts) out["warnings"].push_back(std::move(text));
        // Beside min_fos, which knows nothing of these bodies. Null where one of them has no strength.
        json& block = out["directional"];
        if (directions) out["summary"]["fos_by_direction"] = true;  // no yield strength to draw a factor from
        for (const auto& [key, from] : {std::pair{"directional_fos", "fos"}, {"directional_fos_raw", "fos_raw"}})
            out["summary"][key] = block.value("all_judged", false) ? block[from] : json();
        if (const std::string why = !loose_at.no_verdict.empty() ? loose_at.no_verdict
                                    : movement.no_margin() ? "Not valid: the part moves more than its own size"
                                    : buckled ? kBuckles : ""; !why.empty()) {
            for (const char* key : {"directional_fos", "directional_fos_raw"}) out["summary"][key] = nullptr;
            for (const char* key : {"fos", "fos_raw", "governed_by", "all_judged"}) block.erase(key);
            for (json& row : block["stresses"]) row.erase("fos");
            block["verdict"] = "not_valid";
            block["headline"] = why + ".";
        }
    }
    if (!no_yield.empty()) withhold_safety_factor(out, no_yield);
    if (few_points_error >= 0.0)
        withhold_safety_factor(out, "Not valid: the parts touch at too few points of the mesh");
    if (!loose_at.no_verdict.empty()) withhold_safety_factor(out, loose_at.no_verdict);
    if (buckles_at) out["summary"]["buckling_load_factor"] = *buckles_at < 100.0 ? json(round_nd(*buckles_at, 3)) : json();
    if (r.buckles_reversed) out["summary"]["buckling_load_factor_reversed"] = *r.buckles_reversed < 100.0 ? json(round_nd(*r.buckles_reversed, 3)) : json();
    if (buckles_at && *buckles_at < kFarFromBuckling && !movement.no_margin()) {
        char text[640];
        if (plastic_enabled) {
            if (buckled) withhold_safety_factor(out, kBuckles);
            char both[200] = "";
            if (brought_down > 0.0)
                std::snprintf(both, sizeof both, "By Rankine's rule yielding and buckling together bring it down at about %.3g times this load. ", brought_down);
            std::snprintf(text, sizeof text,
                          "%s: the part buckles at %.3g times this load if its metal does not yield, and sooner if it does. %s%sJudge it by design_load_factor and "
                          "yield_load_factor of a buckling study%s.",
                          buckled ? "buckles_under_this_load" : "near_buckling", *buckles_at, both,
                          buckled ? "So no safety factor is given. Make it stiffer or shorter, or hold it in more places. " : "",
                          contact_enabled ? " of the parts joined to one solid" : "");
        } else if (buckled) {
            withhold_safety_factor(out, kBuckles);
            std::snprintf(text, sizeof text,
                          "buckles_under_this_load: the part gives way sideways at %.3g times this load%s. The stress and movement are those of a "
                          "part that stays straight, so no safety factor is given. Make it stiffer or shorter, or hold it in more places. A buckling "
                          "study%s shows how it gives way.",
                          *buckles_at, r.buckles_before_touching ? ", before it gets help from what it touches later" : "",
                          contact_enabled ? " of the parts joined to one solid" : "");
        } else {
            // A load beside the axis of a column bends it sec(pi/2 sqrt(x)) times as much, x = 1 / factor: at most (1 + 0.273 x) / (1 - x).
            const double percent = 127.3 / (*buckles_at - 1.0);
            char more[48] = "several times larger", bends[120] = "";
            if (percent < 200.0) std::snprintf(more, sizeof more, "up to about %.0f %% larger", percent);
            // The other warning says how far a part bends that stretches.
            if (!stretches) std::snprintf(bends, sizeof bends, "Where the load bends the part, the bending is %s than shown. ", more);
            std::snprintf(text, sizeof text,
                          "near_buckling: a perfect part buckles at %.3g times this load%s, and a real one sooner. The safety factor does not count that. "
                          "%sJudge it by design_load_factor and yield_load_factor "
                          "of a buckling study%s.",
                          *buckles_at, contact_enabled ? " with its faces touching as they do now" : "", bends,
                          contact_enabled ? " of the parts joined to one solid" : "");
        }
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    if (const auto& alone = r.buckles_without_friction) {
        out["summary"]["buckling_load_factor_without_friction"] = *alone < 100.0 ? json(round_nd(*alone, 3)) : json();
        if (*alone < kFarFromBuckling && !(buckles_at && *alone > 0.9 * *buckles_at) && !movement.no_margin()) {
            if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
            char text[480];
            std::snprintf(text, sizeof text,
                          "held_by_friction: friction alone keeps the part from giving way sideways. Should it slide where it touches, it buckles at "
                          "%.3g times this load%s. Friction stops that only while the part stands almost straight, and less friction allows less lean. "
                          "Hold it against sliding, or judge it by this lower factor.",
                          *alone, *alone <= 1.0 ? ", so this load brings it down" : "");
            out["warnings"].push_back(text);
        }
    }
    if (movement.no_margin()) {
        withhold_safety_factor(out, "Not valid: the part moves more than its own size");
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(
            "displacement_implausible: max displacement " + std::to_string(r.max_disp_mm) +
            " mm is " + std::to_string(movement.ratio) +
            "x the model bounding-box diagonal (" + std::to_string(movement.diagonal_mm) +
            " mm). The solve assumes small movements, so no safety factor is given and the "
            "stress and movement are for finding the cause only. The usual causes are a load far "
            "too large, wrong material units, a thin wall meshed one element thick, or a region "
            "held by too few fixture nodes. Refine (h <= wall thickness), check "
            "mesh_quality.thin_wall_ratio, and confirm the fixture faces resolved.");
    }
    if (stretches) {
        const double share = r.large->share;
        out["summary"]["max_disp_large_movement_mm"] = round_nd(share * r.max_disp_mm, 6);
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        char text[960], stress[320] = "";
        if (r.large_stress) {
            json& summary = out["summary"];
            summary["max_von_mises_large_movement_mpa"] = round_nd(large_peak, 4);
            bool lowers = false;
            if (const json shown = summary.value("min_fos", json()); shown.is_number()) {
                summary["min_fos_large_movement"] = round_nd(large_fos, 4);
                lowers = large_fos < shown.get<double>();
                if (lowers) summary["min_fos"] = summary["min_fos_large_movement"];
            }
            std::snprintf(stress, sizeof stress, " Its highest von Mises stress is then about %.3g MPa, where the other figures have %.3g MPa.%s", large_peak,
                          r.max_von_mises_mpa, lowers ? " min_fos counts the higher one." : "");
        }
        if (std::abs(share - 1.0) <= 0.02)
            std::snprintf(text, sizeof text,
                          "large_movement: the part stretches as it moves. That hardly changes how far it goes, but where the supports hold it from moving inwards "
                          "they are pulled as well: reactions.supports gives that as stretch_force_n.%s%s",
                          stress, bolts.empty() ? "" : " The friction that the bolted faces need counts that pull.");
        else std::snprintf(text, sizeof text,
                      "large_movement: the part moves so far that it carries the load in another way than the solve assumes. With that counted it moves about "
                      "%.3g mm, %.2g times the %.3g mm shown.%s%s%s",
                      share * r.max_disp_mm, share, r.max_disp_mm,
                      r.large_stress ? stress
                      : share > 1.0  ? " Its stress is higher than shown too."
                                     : " Its stress is lower than shown too, except that a part that only begins to stretch can have a few percent more.",
                      share > 1.0 ? "" : " Where the supports hold it from moving inwards they are pulled as well: reactions.supports gives that as stretch_force_n.",
                      bolts.empty() ? "" : " The friction that the bolted faces need counts that pull.");
        out["warnings"].push_back(text);
    } else if (moves_far && !movement.no_margin()) {
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back("large_movement: the part moves so far that it carries the load in another way than the solve assumes, and parts of it yield besides. "
                                  "How far it really moves is not known. Where the supports hold it from moving inwards they are pulled as well, and the result "
                                  "does not show that pull. Use a stiffer part, or check it with a large-movement calculation");
    } else if (r.large_unknown && !movement.no_margin()) {
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back("large_movement: a part comes to rest on another one under the load, and whether it also stretches could not be worked out. If it is thin "
                                  "and its supports hold it from moving inwards, they can be pulled harder than shown. Use a stiffer part, or check it with a "
                                  "large-movement calculation");
    } else if (movement.large() && !movement.no_margin()) {
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        char text[400];
        std::snprintf(text, sizeof text,
                      "large_movement: the part moves %.0f %% of its own size. The solve balances the "
                      "forces on the part before it moves, which reads a slender bar about 1 %% off at "
                      "10 %% and 20 %% off at 50 %%. A part in compression can be weaker than shown. "
                      "Use a stiffer part, or check it with a large-movement calculation",
                      100.0 * movement.ratio);
        out["warnings"].push_back(text);
    }
    if (!pressure_report.patches.empty()) {
        out["mesh_quality"]["pressure_area"] = std::move(pressure_report.patches);
        for (const auto& warning : pressure_report.warnings)
            out["warnings"].push_back(warning);
    }
    // Same text as the solver note, but in `warnings` too: an analyst reading a packet
    // scans warnings, and the whole failure mode here was a disclosure nobody read.
    if (!excluded_peak_warning.empty()) {
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(excluded_peak_warning);
    }
    if (plastic_report.max_equivalent_plastic_strain > 0.0) {
        char text[760], stays[200] = "", collapse[320];
        if (plastic_report.collapse_factor > 0.0)
            std::snprintf(collapse, sizeof collapse, "It collapses at %.3g times this load. The mesh can put that up to "
                          "%.1f %% too high, and buckling is left out. The factor of safety does not show it",
                          plastic_report.collapse_factor, collapse_error);
        else if (plasticity.hardening_mpa > 0.0)
            std::snprintf(collapse, sizeof collapse, "With a hardening modulus there is no load at which it "
                          "collapses. Set that to 0 to get one. The factor of safety does not show it");
        else if (nodes_per_elem != 10)
            std::snprintf(collapse, sizeof collapse, "On these elements a yielding part can seem to carry half as much "
                          "again as it does. Quadratic ones give the load at which it collapses. The factor of "
                          "safety does not show that");
        else
            std::snprintf(collapse, sizeof collapse, "The load at which it collapses was not found, and the "
                          "factor of safety does not show it");
        if (stays_known)
            std::snprintf(stays, sizeof stays, "It stays deformed by %s %.3g mm once the load is gone%s. ",
                          plastic_report.unloads_elastically ? "up to" : "roughly",
                          plastic_report.permanent_disp_mm,
                          plastic_report.unloads_elastically
                              ? "" : " (an estimate, because the metal yields again as the load comes off)");
        std::snprintf(text, sizeof text,
                      "yielded: %s%.3g %% of it yields. %s%s, because the stress "
                      "in yielded metal hardly exceeds the yield strength.", buckled ? "" : "the part carries this load, but ",
                      100.0 * plastic_report.plastic_fraction, stays, collapse);
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    std::vector<std::string> plastic_doubts;
    if (plastic_enabled && plastic_report.max_equivalent_plastic_strain == 0.0 && r.min_fos < 1.0)
        plastic_doubts.push_back("yielding_missed: the stress at the surface passes the yield strength, but not at the points "
                                 "inside the elements where yielding is followed, so the part is shown as elastic. Use "
                                 "smaller elements there");
    if (plastic_enabled && plasticity.tol > 0.01) {
        char text[240];
        std::snprintf(text, sizeof text, "loose_tolerance: the stress may leave up to %.3g %% of the load unbalanced, because "
                      "plasticity tol is %.3g. Leave it out (0.001) before you rely on the numbers",
                      100.0 * plasticity.tol, plasticity.tol);
        plastic_doubts.push_back(text);
    }
    for (const std::string& doubt : plastic_doubts) {
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(doubt);
    }
    if (plastic_report.collapse_factor > 1.0 && plastic_report.collapse_factor < 1.0 + collapse_error / 100.0) {
        char text[256];
        std::snprintf(text, sizeof text,
                      "collapse_within_mesh_error: the part collapses at %.3f times this load, and the mesh can put that up "
                      "to %.1f %% too high, so it may not carry the load. Use smaller elements before you rely on it",
                      plastic_report.collapse_factor, collapse_error);
        if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
        out["warnings"].push_back(text);
    }
    // ── Is the plastic strain still a SMALL strain? ──────────────────────────
    // The law is small-strain J2 on an undeformed mesh: strains add, the geometry
    // never updates, and no area reduction is accounted for. Past a few percent of
    // plastic strain that stops being an approximation and starts being the wrong
    // problem — a bearing edge at 20 % plastic strain has visibly changed shape, so
    // the patch the solve spread the load over is not the patch the part has. 5 % is
    // the conventional line, and it is stated where an analyst scanning a packet
    // cannot miss it rather than left implicit in the plasticity block.
    if (plastic_enabled && plastic_report.max_equivalent_plastic_strain > 0.05) {
        if (!out.contains("warnings") || !out["warnings"].is_array())
            out["warnings"] = json::array();
        out["warnings"].push_back(
            "plastic_strain_beyond_small_strain: peak equivalent plastic strain " +
            std::to_string(plastic_report.max_equivalent_plastic_strain) +
            " (" + std::to_string(100.0 *
                                  plastic_report.max_equivalent_plastic_strain) +
            " %) exceeds the 5 % small-strain validity limit of this formulation. The "
            "mesh is never updated and no area reduction is modelled, so the stress "
            "and the contact patch are both optimistic at this strain. Treat the "
            "result as a redistribution study, not a strength number: reduce the load, "
            "or take the geometry to a large-deformation solver. plasticity."
            "plastic_fraction (" +
            std::to_string(plastic_report.plastic_fraction) +
            ") says how much of the part is involved.");
    }
    if (nodes_per_elem == 4) mark_linear_draft(out);
    if (!r.stress_rate[0].empty() && few_points_error < 0.0 && !study.contains("stress_rate")) {
        std::vector<double> share(static_cast<std::size_t>(n_nodes));
        for (std::size_t i = 0; i < share.size(); ++i) {
            const double strength =
                per_body_material ? element_materials.materials[node_material_id(static_cast<int>(i))].yield_mpa : yield_mpa;
            share[i] = 1.0 / (strength > 0.0 ? strength : 1.0);
        }
        report_higher_before(study, job.token(), r, share, marked_nodes, out);
    }
    {
        std::string vtu_path, vtu_error;
        if (!detail::write_result_vtu(study, points, tets, nodes_per_elem, out,
                                      vtu_path, vtu_error))
            return json{{"ok", false},
                        {"error", "fea_static: " + vtu_error},
                        {"solver_notes", notes}};
        if (!vtu_path.empty()) out["vtu_path"] = vtu_path;
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_static: cancelled"}};
    if (!finer) chudware::sim::cache::store(chudware::sim::cache::Kind::FeaStatic, input_hash, out);
    out["cache_hit"] = false;
    out["cache_reason"] = "miss";
    out["input_hash"] = input_hash;
    return out;
}

// Beside sharp inner corners elements of one size miss much of the strain (mesher.cpp, refine_inner_corners). The whole part then
// reads too stiff: it moves too little, the stress near such corners reads low, the frequencies and the buckling load read high.
static bool lacks_finer_corners(const json& study) {
    return study.is_object() && study.contains("step_path") && !study.contains("inner_corner_ratio");
}
void take_finer_corners(json& study) {
    if (lacks_finer_corners(study)) study["inner_corner_ratio"] = 4.0;
}
static json with_finer_corners(json study) {
    take_finer_corners(study);
    return study;
}

nlohmann::json fea_run_static(const nlohmann::json& study) {
    if (lacks_finer_corners(study)) return fea_run_static(with_finer_corners(study));
    try {
        return fea_run_static_impl(study, {});
    } catch (const nlohmann::json::exception& e) {
        return json{{"ok", false},
                    {"error", std::string("fea_static: invalid study JSON: ") +
                                  e.what()}};
    }
}

namespace detail {
nlohmann::json fea_run_static_with_cancel_token(
    const nlohmann::json& study, const SimCancelToken& token) {
    if (lacks_finer_corners(study)) return fea_run_static_with_cancel_token(with_finer_corners(study), token);
    try {
        return fea_run_static_impl(study, token);
    } catch (const nlohmann::json::exception& e) {
        return json{{"ok", false},
                    {"error", std::string("fea_static: invalid study JSON: ") +
                                  e.what()}};
    }
}
}  // namespace detail

// ── Plasticity is a STATIC law and belongs to no other physics ──────────────────
// A modal solve linearizes about an unstressed state and its eigenvalues are the
// elastic ones; a thermal solve has no stress at all; and buckling is an EIGENVALUE
// problem whose critical multiplier is defined only for a linear pre-buckling
// response. Accepting material.plasticity on any of them and silently ignoring it
// would report an elastic answer under a plastic label, which is the exact failure
// mode this guards against: a number that looks like the material's and is not.
static bool plasticity_requested(const nlohmann::json& study) {
    if (!study.is_object() || !study.contains("material") ||
        !study["material"].is_object())
        return false;
    const json& m = study["material"];
    if (!m.contains("plasticity") || !m["plasticity"].is_object()) return false;
    return m["plasticity"].value("enabled", true);
}

// For each mode of `of`, the frequency in `in` of the same motion; 0 where there is none, and for motions as a whole.
// `weighed` takes mode shapes to columns of length one that count each place by its mass.
template <typename Weighed>
static std::vector<double> same_motion_hz(const FeaModalResult& of, const FeaModalResult& in, const Weighed& weighed) {
    const Eigen::MatrixXd alike = (weighed(of).transpose() * weighed(in)).cwiseAbs2();
    std::vector<double> out(static_cast<std::size_t>(of.n_modes), 0.0);
    for (int m = of.n_rigid_modes; m < of.n_modes; ++m) {
        int best = in.n_rigid_modes;
        for (int k = best; k < in.n_modes; ++k)
            if (alike(m, k) > alike(m, best)) best = k;
        if (best >= in.n_modes) continue;
        // Of two modes at one frequency any mixture is a mode, so together they count as one.
        double share = 0.0, square = 0.0;
        for (int k = in.n_rigid_modes; k < in.n_modes; ++k) {
            const double hz = in.freqs_hz[static_cast<std::size_t>(k)];
            if (std::abs(hz / in.freqs_hz[static_cast<std::size_t>(best)] - 1.0) > 0.01) continue;
            share += alike(m, k);
            square += alike(m, k) * hz * hz;
        }
        if (share > 0.5) out[static_cast<std::size_t>(m)] = std::sqrt(square / share);
    }
    return out;
}

nlohmann::json fea_run_modal(const nlohmann::json& study, int n_modes) {
    if (lacks_finer_corners(study)) return fea_run_modal(with_finer_corners(study), n_modes);
    try {
        SimJobScope job(study);
    if (!study.is_object())
        return json{{"ok", false}, {"error", "fea_modal: study must be an object"}};
    if (plasticity_requested(study))
        return json{{"ok", false},
                    {"error", "fea_modal: material.plasticity is not applicable to a "
                              "modal study. A modal solve linearizes about an "
                              "unstressed state, so its eigenvalues are the ELASTIC "
                              "ones however the material yields under load — the "
                              "plastic law would be silently ignored, and an elastic "
                              "answer under a plastic label is worse than a refusal. "
                              "Run the elastic-plastic study with sim_run_static, and "
                              "the modal study with the elastic material."}};
    if (!has_mesh_source(study))
        return json{{"ok", false},
                    {"error", "fea_modal: a non-empty STEP path or inline mesh is required"}};
    if (n_modes <= 0)
        return json{{"ok", false},
                    {"error", "fea_modal: n_modes must be positive"}};
    const json material_input = study.value("material", json::object());
    const bool per_body_material = material_input.is_object() && material_input.contains("per_body");
    if (per_body_material)
        if (const std::string bad = per_body_input_error(material_input); !bad.empty())
            return json{{"ok", false}, {"error", "fea_modal: " + bad}};
    const json material = !per_body_material ? material_input
        : material_input.contains("default") ? material_input["default"]
                                             : material_input["per_body"].begin().value();
    auto modal_material = [](const json& m) {
        return (is_directional(m) || valid_fea_material(m)) && fea_density(m) > 0.0;
    };
    bool materials_ok = modal_material(material), directions = is_directional(material);
    if (per_body_material)
        for (const auto& m : material_input["per_body"]) directions = directions || is_directional(m);
    if (per_body_material)
        for (const auto& m : material_input["per_body"]) materials_ok = materials_ok && modal_material(m);
    if (!materials_ok)
        return json{{"ok", false},
                    {"error", "fea_modal: material requires numeric E_mpa, nu, and "
                              "density_g_cm3, finite and physically valid"}};
    if (const auto why = materials::isotropic_refusal(material); !why.empty())
        return json{{"ok", false}, {"error", "fea_modal: " + why}};
    std::string bad_material;
    const FeaMaterial scalar_material = solver_material(material, bad_material);
    if (!bad_material.empty()) return json{{"ok", false}, {"error", "fea_modal: " + bad_material}};
    for (const char* key : {"bolts", "welds", "temperature"})
        if (directions && study.contains(key) && !study[key].empty())
            return json{{"ok", false}, {"error", std::string("fea_modal: ") + key + " cannot be combined with a material that is stiffer in "
                                                 "some directions yet. Bond the parts instead, or leave the heat out."}};
    ContactCandidateOptions tie_opts;
    tie_opts.default_interface = InterfaceKind::Free;
    if (std::string bad; !contact_interface_policy(study, false, tie_opts, bad))
        return json{{"ok", false},
                    {"error", "fea_modal" + bad.substr(std::strlen("fea_static"))}};
    const bool bolted = study.contains("bolts") && !study["bolts"].empty();
    if (!bolted && (tie_opts.default_interface == InterfaceKind::Contact || !tie_opts.contact_pairs.empty()))
        return json{{"ok", false},
                    {"error", "fea_modal: interfaces can only be bonded or free. A contact that "
                              "opens and closes has no natural frequency; bond the pairs that "
                              "stay pressed together, or give the bolts that press them."}};
    if (!bolted && study.contains("contact") && !study["contact"].is_null())
        return json{{"ok", false}, {"error", "fea_modal: contact needs the bolts that keep the parts pressed together"}};
    std::vector<WeldSpec> weld_specs;
    if (study.contains("welds") && !study["welds"].empty())
        if (std::string bad; !parse_welds(study["welds"], weld_specs, bad)) return json{{"ok", false}, {"error", "fea_modal: " + bad}};
    const bool welded = !weld_specs.empty();
    if (welded && !bolted && (!study.contains("interfaces") || study["interfaces"].is_null())) {
        json apart = study;  // else the mesher joins touching solids over their whole faces
        apart["interfaces"] = {{"default", "free"}};
        return fea_run_modal(apart, n_modes);
    }
    if (study.contains("fixtures") && !study["fixtures"].is_array())
        return json{{"ok", false},
                    {"error", "fea_modal: fixtures must be an array"}};
    std::optional<chudware::sim::BaseMotion> base_motion;
    if (const std::string bad = chudware::sim::read_base_motion(study, base_motion); !bad.empty())
        return json{{"ok", false}, {"error", "fea_modal: " + bad}};
    if (base_motion && base_motion->by_force)
        if (json failure = validate_mechanical_load_list(study["base_motion"]["force"], "fea_modal: base_motion.force"); !failure.is_null()) return failure;
    if (welded && base_motion) {
        const auto has_yield = [](const json& m) { return m.contains("yield_mpa") && m["yield_mpa"].is_number() && m["yield_mpa"].get<double>() > 0.0; };
        bool known = has_yield(material);
        if (per_body_material)
            for (const auto& m : material_input["per_body"]) known = known && has_yield(m);
        if (!known) return json{{"ok", false}, {"error", "fea_modal: welds are judged by the yield strength of the parts. Give yield_mpa for each material."}};
    }
    double up_to_hz = 0.0;  // "input": as far as the shaking needs it
    if (study.contains("up_to_hz") && !study["up_to_hz"].is_null()) {
        const json& given = study["up_to_hz"];
        if (given.is_number()) up_to_hz = given.get<double>();
        else if (given == "input" && base_motion) up_to_hz = base_motion->modes_to_hz();
        if (!(up_to_hz > 0.0) || !std::isfinite(up_to_hz))
            return json{{"ok", false}, {"error", "fea_modal: up_to_hz must be a frequency above 0 Hz, or \"input\" with base_motion"}};
    }
    double mass_percent = 0.0;
    if (study.contains("mass_percent") && !study["mass_percent"].is_null()) {
        mass_percent = study["mass_percent"].is_number() ? study["mass_percent"].get<double>() : 0.0;
        if (!(mass_percent > 0.0 && mass_percent < 100.0))
            return json{{"ok", false}, {"error", "fea_modal: mass_percent must be above 0 and below 100"}};
        if (!study.contains("fixtures") || study["fixtures"].empty())
            return json{{"ok", false}, {"error", "fea_modal: mass_percent is the share of the part that moves when its supports shake, so it needs fixtures"}};
    }
    // The steady load that the part vibrates under. It changes how stiff the part is (P13).
    BodyLoads body_loads;
    if (const std::string bad = read_body_loads(study, body_loads); !bad.empty())
        return json{{"ok", false}, {"error", "fea_modal: " + bad}};
    // Seen from a part that turns, only what turns with it is steady.
    const Eigen::Vector3d spin = body_loads.rpm * 2.0 * std::acos(-1.0) / 60.0 * body_loads.axis;
    const bool turns = !spin.isZero(0.0);
    const char* unsteady =
        !body_loads.alpha.isZero(0.0) ? "rotation must have a steady speed here. Leave alpha_rad_s2 out."
        : turns && body_loads.gravity_g.cross(body_loads.axis).norm() > 1e-6 * body_loads.gravity_g.norm()
            ? "weight across the axis of rotation comes from another side all the time as the part turns, so it is not a "
              "steady load. Leave gravity_g out, or point it along the axis."
        : turns && mass_percent > 0.0 ? "the modes of a part that turns carry no fixed share of its mass. Leave mass_percent out, or the rotation."
        : turns && base_motion ? "the supports of a part that turns cannot be shaken in this study." : nullptr;
    if (unsteady) return json{{"ok", false}, {"error", std::string("fea_modal: ") + unsteady}};
    const bool has_loads = study.contains("loads") && !study["loads"].is_null() &&
                           !(study["loads"].is_array() && study["loads"].empty());
    const bool heated = has_heat_load(study), loaded = has_loads || body_loads.any() || heated;
    if (has_loads)
        if (json failure = validate_mechanical_load_list(study["loads"], "fea_modal"); !failure.is_null())
            return failure;
    if (loaded && (!study.contains("fixtures") || study["fixtures"].empty()))
        return json{{"ok", false},
                    {"error", "fea_modal: a part that carries a load needs fixtures that hold it"}};
    if (study.contains("fixtures")) {
        for (size_t i = 0; i < study["fixtures"].size(); ++i) {
            const auto& fixture = study["fixtures"][i];
            if (!fixture.is_object())
                return json{{"ok", false},
                            {"error", "fea_modal: fixture " + std::to_string(i + 1) +
                                          " must be an object"}};
            std::string faceset_error;
            if (!validate_faceset_input(fixture, faceset_error))
                return json{{"ok", false},
                            {"error", "fea_modal: fixture " +
                                          std::to_string(i + 1) + ": " +
                                          faceset_error}};
            if (fixture.contains("tol_mm") &&
                !fixture["tol_mm"].is_number())
                return json{{"ok", false},
                            {"error", "fea_modal: fixture " + std::to_string(i + 1) +
                                          " has non-numeric tol_mm"}};
            const double tol = fixture.value("tol_mm", 1.0);
            if (!std::isfinite(tol) || !(tol > 0.0))
                return json{{"ok", false},
                            {"error", "fea_modal: fixture " + std::to_string(i + 1) +
                                          " has invalid tol_mm"}};
        }
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
    // Cache key folds n_modes into the study inputs so a different mode count is a MISS.
    json modal_key = study.is_object() ? study : json::object();
    modal_key["n_modes"] = n_modes;
    modal_key.erase("job_id");
    const std::string input_hash =
        chudware::sim::cache::hash_fea_study(chudware::sim::cache::Kind::FeaModal, modal_key);
    {
        auto hit = chudware::sim::cache::lookup(chudware::sim::cache::Kind::FeaModal, input_hash);
        // See fea_run_static: a promised .vtu that no longer exists is a miss.
        if (hit.hit && !detail::vtu_evidence_missing(study)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
            json out = hit.result;
            out["cache_hit"] = true;
            out["cache_reason"] = "hit";
            out["input_hash"] = input_hash;
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
            return out;
        }
    }
    chudware::prof::phases::StudyScope _study("fea_modal");  // per-phase record (prof/phases.h)
    std::vector<double> points;
    std::vector<int> tets;
    int nodes_per_elem = 4;
    std::string mesh_type_used, mesh_note;
    std::optional<MeshAdvisor> mesh_advisor;
    detail::MeshQualityFacts mesh_quality;
    std::string err;
    std::vector<std::string> notes;
    // STEP modal meshes default to tet10 for bending accuracy. Inline meshes keep
    // their declared nodes_per_elem; mesh_order must never reinterpret caller-owned
    // connectivity.
    json modal_study = study;
    const bool has_step = study.contains("step_path") &&
                          study["step_path"].is_string() &&
                          !study["step_path"].get<std::string>().empty();
    if (has_step) modal_study["mesh_order"] = study.value("mesh_order", 2);
    TightenedParts tight;
    // Why the frequencies do not fit in memory on this mesh, empty when they do. Twice the calibrated peak of a static solve
    // is quick to tell and enough for a solid block. A thin part of as many elements needs a fraction of it, so where that
    // does not fit, the graph of this mesh is asked. The quick number knows no bolts, which join both parts under their heads
    // and need up to three times as much.
    const bool forced = std::getenv("CHUDWARE_MODAL_SOLVER") && std::string(std::getenv("CHUDWARE_MODAL_SOLVER")) == "block";
    bool little_memory = forced;
    const auto short_of_memory = [&](const std::vector<int>& elements, int per_elem, double edge_mm, const auto& coupled) {
        std::string why;
        if (forced) return why;
        little_memory = false;
        if (chudware::governor::admit((tight.joint.springs.empty() ? 2 : 6) *
                                          chudware::governor::fea_peak_bytes(elements.size() / static_cast<size_t>(per_elem), per_elem, 3),
                                      "modal FEA solve", why))
            return std::string();
        const uint64_t nodes = static_cast<uint64_t>(*std::max_element(elements.begin(), elements.end())) + 1;
        const std::vector<std::array<int, 2>> joined = coupled();
        const int modes = up_to_hz > 0.0 || mass_percent > 0.0 ? std::max(n_modes, chudware::sim::fea_most_modes(static_cast<int>(3 * nodes))) : n_modes;
        const uint64_t storage = chudware::sim::fea_modal_storage_bytes(
            elements, per_elem, nodes, modes,
            joined, body_loads.rpm != 0.0);
        const uint64_t resident = chudware::governor::process_rss_bytes();
        if (storage == 0 || storage > UINT64_MAX - resident) return why;
        if (chudware::governor::admit(storage + resident, "modal FEA solve", why)) return std::string();
        // Without the factor the modes cannot be counted, so that is the second choice.
        if (body_loads.rpm == 0.0 && per_elem == 10)
            if (const uint64_t search = chudware::sim::fea_modal_search_storage_bytes(elements, nodes, modes, joined);
                search > 0 && search <= UINT64_MAX - resident) {
                std::string ignored;
                if (chudware::governor::admit(search + resident, "modal FEA solve (without a factor)", ignored)) {
                    little_memory = true;
                    return std::string();
                }
            }
        double size_mm = study.value("target_size_mm", 0.0);
        if (!(size_mm > 0.0)) size_mm = edge_mm;
        if (size_mm > 0.0) {
            const double room = std::max(1.0, static_cast<double>(chudware::governor::budget_bytes()) - static_cast<double>(resident));
            char text[160];
            std::snprintf(text, sizeof text, " A mesh size of about %.2g mm (now %.2g mm) should fit.",
                          1.1 * size_mm * std::sqrt(static_cast<double>(storage) / room), size_mm);
            why += text;
        }
        return why;
    };
    if (bolted && has_step) {  // tightening the bolts takes minutes, so what cannot fit is refused before
        if (const auto mesh = mesh_of_study(modal_study, mesh_options_from_study(modal_study), err); mesh && !mesh->tets.empty())
            if (const std::string why = short_of_memory(mesh->tets, mesh->nodes_per_elem, mesh->edge_typical_mm,
                                                        [] { return std::vector<std::array<int, 2>>(); }); !why.empty())
                return json{{"ok", false}, {"error", why}};
        err.clear();
    }
    if (bolted) {
        for (const char* key : {"job_id", "base_motion", "up_to_hz", "vtu_path", "export_system_path"}) modal_study.erase(key);
        if (!loaded) modal_study.erase("masses");
        const json done = fea_run_static_impl(modal_study, job.token(), nullptr, &tight);
        if (job.cancelled()) return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
        if (!done.value("ok", false)) {
            std::string why = done.value("error", std::string("the bolts could not be tightened"));
            if (why.rfind("fea_static: ", 0) == 0) why.erase(0, 12);
            json refused = done;
            refused["error"] = "fea_modal: " + why;
            return refused;
        }
        points = std::move(tight.points);
        tets = std::move(tight.tets);
        nodes_per_elem = tight.nodes_per_elem;
        mesh_type_used = std::move(tight.mesh_type_used);
        mesh_note = std::move(tight.mesh_note);
        mesh_advisor = std::move(tight.mesh_advisor);
        mesh_quality = std::move(tight.mesh_quality);
    } else {
        chudware::prof::phases::PhaseScope _p("mesh");
        if (!resolve_mesh(modal_study, points, tets, nodes_per_elem,
                          mesh_type_used, mesh_note, mesh_advisor, mesh_quality, err)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
            return json{{"ok", false}, {"error", err}};
        }
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
    notes.push_back(nodes_per_elem == 10 ? "modal uses 2nd-order (tet10) elements"
                                         : "modal uses 1st-order (tet4) elements");
    if (loaded && nodes_per_elem != 10)
        return json{{"ok", false},
                    {"error", "fea_modal: the frequencies of a loaded part need quadratic elements (mesh_order 2)"}};
    if (!mesh_note.empty()) notes.push_back("mesh: " + mesh_note);

    const double E_mpa = scalar_material.E_mpa, nu = scalar_material.nu, density_g_cm3 = scalar_material.density_g_cm3;
    FeaMaterials element_materials;
    if (!per_body_material && directions) {
        element_materials.materials = {scalar_material};
        element_materials.elem_material.assign(tets.size() / static_cast<std::size_t>(nodes_per_elem), 0);
    }
    std::vector<uint16_t> body_material;
    json material_packet = material_input;
    if (per_body_material)
        if (const std::string bad = assign_body_materials(
                material_input, mesh_quality, tets, nodes_per_elem, element_materials,
                body_material, material_packet);
            !bad.empty())
            return json{{"ok", false}, {"error", "fea_modal: " + bad}};

    const auto loose_at =
        loose_selections(study, mesh_quality.loose_tets, points, tets, nodes_per_elem);
    if (!loose_at.refusal.empty())
        return json{{"ok", false}, {"error", "fea_modal: " + loose_at.refusal}};

    const Supports supports =
        resolve_supports(study.contains("fixtures") ? study["fixtures"] : json(), points, tets, nodes_per_elem,
                         !loaded && (!base_motion || base_motion->by_force));
    if (!supports.error.empty()) return json{{"ok", false}, {"error", "fea_modal: " + supports.error}};
    const std::vector<int>& fixed_nodes = supports.fixed_nodes;

    std::vector<FeaAttachedMass> attached;
    if (const std::string bad = read_attached_masses(study, points, tets, nodes_per_elem, attached); !bad.empty())
        return json{{"ok", false}, {"error", "fea_modal: " + bad}};

    std::optional<SteadyLoad> steady_load;
    PressureReport pressure;
    json body_load;
    HeatLoad heat;
    std::vector<std::string> heat_warnings;
    std::array<double, 3> steady_force{};
    if (loaded) {
        std::vector<double> forces;
        if (json failure = deposit_mechanical_load_list(has_loads ? study["loads"] : json(), points, tets, nodes_per_elem,
                                                        forces, notes, nullptr, "fea_modal", &pressure);
            !failure.is_null())
            return failure;
        if (const std::string bad = deposit_body_loads(
                study, points, tets, nodes_per_elem,
                [&](std::size_t e) {
                    return element_materials.materials.empty()
                        ? density_g_cm3 : element_materials.materials[element_materials.elem_material[e]].density_g_cm3;
                },
                forces, body_load, &pressure.arms);
            !bad.empty())
            return json{{"ok", false}, {"error", "fea_modal: " + bad}};
        for (std::size_t i = 0; i < forces.size(); ++i) steady_force[i % 3] += forces[i];
        std::vector<double> held_mpa;
        if (heated) {
            const std::string bad = deposit_heat(study, points, tets, nodes_per_elem, job.token(), element_materials,
                                                 {E_mpa, nu, 0.0, density_g_cm3, fea_expansion(material)}, heat, held_mpa, forces,
                                                 heat_warnings);
            if (job.cancelled()) return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
            if (!bad.empty()) return json{{"ok", false}, {"error", "fea_modal: " + bad}};
            if (!fixed_nodes.empty()) heat_warnings.push_back(kHeldHeatWarning);
        }
        steady_load = SteadyLoad{std::move(forces), std::move(pressure.facets), std::move(pressure.arms), spin, std::move(held_mpa)};
        if (turns) {
            char text[256];
            std::snprintf(text, sizeof text,
                          "the frequencies are those that the turning part feels, and its supports and loads turn with it; what "
                          "stands still outside shakes it at %.4g Hz and at multiples of that", body_loads.rpm / 60.0);
            notes.push_back(text);
        }
    }

    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
    std::vector<BondSpring> ties = std::move(tight.bonds);
    json bonded = json::array();
    ContactCandidateSet joints = std::move(tight.pairs);
    FeaWelds welds(weld_specs, points, tets, nodes_per_elem);
    if (!welds.error().empty()) return json{{"ok", false}, {"error", "fea_modal: " + welds.error()}};
    if (welded) tie_opts.welded = [&](const double* p) { return welds.ties(p); };
    const bool declared = study.contains("interfaces") && !study["interfaces"].is_null();
    if (!bolted && declared) {
        auto ordinal_of = [&](int node) {
            const size_t body = body_index_of(mesh_quality, node);
            return body < mesh_quality.bodies.size() &&
                           !mesh_quality.bodies[body].source_ordinals.empty()
                       ? mesh_quality.bodies[body].source_ordinals.front() : 0;
        };
        if (!mesh_quality.bodies.empty()) tie_opts.node_body_ordinal = ordinal_of;
        if (per_body_material)
            tie_opts.pair_modulus = [&](int a, int b) {
                auto modulus = [&](int node) {
                    const size_t body = body_index_of(mesh_quality, node);
                    return element_materials.materials[
                        body < body_material.size() ? body_material[body] : 0].E_mpa;
                };
                return std::min(modulus(a), modulus(b));
            };
        ContactCandidateSet found =
            fea_contact_candidates(points, tets, nodes_per_elem, E_mpa, tie_opts);
        if (!found.error.empty())
            return json{{"ok", false}, {"error", "fea_modal: " + found.error}};
        if (const std::string bad = welds.joined(found, found.n_components > 1); !bad.empty()) return json{{"ok", false}, {"error", "fea_modal: " + bad}};
        ties = std::move(found.bond_springs);
        std::map<std::array<int, 2>, int> pairs;
        std::vector<int> group(static_cast<size_t>(found.n_components));
        std::iota(group.begin(), group.end(), 0);
        auto root = [&](int c) {
            while (group[static_cast<size_t>(c)] != c) c = group[static_cast<size_t>(c)];
            return c;
        };
        auto name = [&](int node) {
            return mesh_quality.bodies.empty() ? found.component[static_cast<size_t>(node)] + 1
                                               : ordinal_of(node);
        };
        for (const GluedPiece& tie : found.bonded) {
            const int a = name(tie.a), b = name(tie.b);
            ++pairs[{std::min(a, b), std::max(a, b)}];
            group[static_cast<size_t>(root(found.component[static_cast<size_t>(tie.a)]))] =
                root(found.component[static_cast<size_t>(tie.b)]);
        }
        for (const auto& [pair, count] : pairs)
            bonded.push_back({{"a", pair[0]}, {"b", pair[1]}, {"pairs", count}});
        // A body joined to nothing held swings freely, and its 0 Hz modes would push the
        // real ones off the list.
        if (!supports.none()) {
            std::set<int> held, loose;
            const auto hold = [&](int node) {
                if (const int c = found.component[static_cast<size_t>(node)]; c >= 0) held.insert(root(c));
            };
            for (const std::vector<int>& nodes : supports.fixtures)
                for (int node : nodes) hold(node);
            for (size_t node = 0; node < found.component.size(); ++node)
                if (const int c = found.component[node]; c >= 0 && !held.count(root(c)))
                    loose.insert(name(static_cast<int>(node)));
            if (!loose.empty())
                return json{{"ok", false},
                            {"error", "fea_modal: body ordinals " + json(loose).dump() +
                                          " are not joined to anything that is held. Bodies "
                                          "bond where their faces are within " +
                                          std::to_string(tie_opts.max_gap_mm) +
                                          " mm; close the gap or hold them too." +
                                          (welded ? " In a study with welds, parts that only touch are not joined: weld or bond them too." : "")},
                            {"unjoined_bodies", loose},
                            {"interfaces", {{"bonded", bonded}}}};
        }
        if (found.n_components > 1)
            notes.push_back("bonded joints: " + std::to_string(bonded.size()) + " body pair(s), " +
                            std::to_string(found.bonded.size()) + " tie(s)");
        joints = std::move(found);
    }
    if (welded) {
        const bool separate = joints.n_components > 1;
        if (bolted) welds.joined(joints, separate);  // a weld that joins nothing was refused as they were tightened
        double length = 0.0;
        for (const WeldSpec& weld : weld_specs) length += weld.at.back();
        char text[256];
        if (separate)
            std::snprintf(text, sizeof text, "the parts are joined along %zu weld(s), %.4g mm in all; beside them they neither hold nor press on each other%s",
                          weld_specs.size(), length, bolted ? ", except where the bolts press them together"
                          : study["interfaces"].value("default", std::string("free")) == "bonded" || study["interfaces"].contains("bonded") ? ", except where interfaces bond them" : "");
        else
            std::snprintf(text, sizeof text, "the welded parts are one solid, so the welds do not change the frequencies");
        notes.push_back(text);
    }

    json response_at = json::array();  // the place on the part nearest to each one asked for
    for (const Eigen::Vector3d& at : base_motion ? base_motion->response_at : std::vector<Eigen::Vector3d>{}) {
        const auto place = chudware::sim::place_on_part(points, tets, nodes_per_elem, at);
        if (!(place.away_mm <= 2.0 * mesh_quality.edge_typical_mm)) {
            char text[200];
            std::snprintf(text, sizeof text, "fea_modal: the place [%.4g, %.4g, %.4g] mm in base_motion.response_at is %.3g mm away from the part",
                          at.x(), at.y(), at.z(), place.away_mm);
            return json{{"ok", false}, {"error", text}};
        }
        response_at.push_back({{"node", place.node}, {"at_mm", {place.at.x(), place.at.y(), place.at.z()}}, {"weights", place.weights}});
    }

    std::vector<double> swinging_force;
    if (base_motion && base_motion->by_force)
        if (json failure = deposit_mechanical_load_list(study["base_motion"]["force"], points, tets, nodes_per_elem, swinging_force, notes, nullptr,
                                                        "fea_modal: base_motion.force");
            !failure.is_null())
            return failure;

    const SupportGround ground = ground_supports(supports.soft, points, tets, nodes_per_elem);
    if (!ground.error.empty()) return json{{"ok", false}, {"error", "fea_modal: " + ground.error}};
    // Every solve goes through here, so that what stands behind the supports stays out of the result.
    const auto solve_modes = [&](int modes, const std::optional<Eigen::Vector3d>& direction, double to_hz, const std::vector<RowSpring>& joint,
                                 double percent, const std::vector<Eigen::Vector3d>& more, bool only_shapes) {
        chudware::prof::phases::PhaseScope _p("solve");
        std::optional<SteadyLoad> load = steady_load;
        if (load) load->nodal_forces = ground.extended(std::move(load->nodal_forces), 3);
        FeaModalResult found = fea_modal_solve(ground.points(points), tets, E_mpa, nu, density_g_cm3, ground.fixed(fixed_nodes), modes,
                                               nodes_per_elem, job.token(), attached, element_materials, ground.with(ties), direction, load,
                                               supports.roller_dofs, to_hz, joint, percent, more, only_shapes,
                                               only_shapes || swinging_force.empty() ? std::vector<double>{} : ground.extended(swinging_force, 3), little_memory);
        for (std::vector<double>* shape : {&found.mode_shapes, &found.quarter_shapes, &found.steady_shape, &found.load_displacement, &found.load_stands})
            ground.take_off(*shape, 3);
        for (std::vector<double>& shape : found.more_steady_shapes) ground.take_off(shape, 3);
        found.n_nodes = static_cast<int>(points.size() / 3), found.n_dof = 3 * found.n_nodes;
        return found;
    };

    if (const std::string why = short_of_memory(tets, nodes_per_elem, mesh_quality.edge_typical_mm, [&] {
            std::vector<std::array<int, 2>> coupled;
            const auto together = [&](const std::vector<int>& nodes) {
                for (std::size_t i = 1; i < nodes.size(); ++i)
                    for (std::size_t j = 0; j < i; ++j)
                        if (nodes[i] != nodes[j]) coupled.push_back({nodes[i], nodes[j]});
            };
            for (const BondSpring& tie : ties) coupled.push_back({tie.a, tie.b});
            std::vector<int> before;
            for (const RowSpring& joint : tight.joint.springs) {
                std::vector<int> nodes;
                for (const auto& [dof, weight] : joint.row) nodes.push_back(dof / 3);
                std::sort(nodes.begin(), nodes.end());
                nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
                if (nodes != before) together(nodes);  // the six springs of a bolt join the same nodes
                before = std::move(nodes);
            }
            return coupled;
        }); !why.empty())
        return json{{"ok", false}, {"error", why}};

    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
    FeaModalResult r = solve_modes(n_modes, base_motion && !base_motion->by_force ? std::optional(base_motion->direction) : std::nullopt, up_to_hz,
                                   tight.joint.springs, mass_percent,
                                   base_motion ? base_motion->more_directions : std::vector<Eigen::Vector3d>{}, false);
    if (!r.ok) return json{{"ok", false}, {"error", r.error}};
    PartMovement movement;
    if (loaded) {
        movement = part_movement(points, r.load_displacement);
        if (movement.no_margin()) {
            json refused = movement.refusal("fea_modal");
            if (!movement.not_held()) {
                refused["code"] = "movement_too_large";
                refused["error"] = "fea_modal: no frequencies can be given. Under the load the part would move " +
                                   movement.times() + " times its own size, and the method assumes small movements.";
            }
            return refused;
        }
    }

    json out = {{"ok", true},
                {"freqs_hz", r.freqs_hz},
                {"mode_shapes", r.mode_shapes},
                {"mesh_error_percent", json::array()},
                {"n_modes", r.n_modes},
                {"n_nodes", r.n_nodes},
                {"n_dof", r.n_dof},
                {"mesh_type_used", mesh_type_used},
                {"solver_notes", notes}};
    const auto warn = [&](std::string text) {
        if (!out.contains("warnings")) out["warnings"] = json::array();
        out["warnings"].push_back(std::move(text));
    };
    if (supports.mirror) warn(kMirrorWarning);
    out["all_modes_counted"] = r.all_counted;
    out["n_rigid_modes"] = r.n_rigid_modes;
    if (r.searched_twice)
        warn("modes_not_counted: this mesh is too large for the memory here to prove by a count that no mode is missing. A second search "
             "from other starting shapes found none.");
    else if (!r.all_counted)
        warn("modes_not_counted: rounding is too large on this model to prove that no mode is missing up to the last one. Compare "
             "with a run that asks for more modes.");
    if (up_to_hz > 0.0) {
        out["up_to_hz"] = up_to_hz;
        if (r.modes_below >= 0) out["modes_below"] = r.modes_below;
        char text[300];
        if (r.modes_below < 0) {
            std::snprintf(text, sizeof text, "modes_not_reached: the modes below %.5g Hz could not be counted, so the lowest %d are given. "
                          "Ask for n_modes instead, until the last one is above it.", up_to_hz, r.n_modes);
            warn(text);
        } else if (r.freqs_hz.back() < up_to_hz && r.modes_below > r.n_modes) {
            std::snprintf(text, sizeof text, "modes_not_reached: %d modes lie below %.5g Hz, more than can be given at once. These are the "
                          "lowest %d, up to %.5g Hz.", r.modes_below, up_to_hz, r.n_modes, r.freqs_hz.back());
            warn(text);
        }
    }
    if (welded && joints.n_components > 1) {
        std::string modes, named;
        double most = 0.0, bead = 0.0;
        for (int m = 0; m < static_cast<int>(r.modal_mass.size()); ++m) {
            const double hz = r.freqs_hz[static_cast<std::size_t>(m)];
            const double energy = 0.5 * std::pow(2.0 * std::acos(-1.0) * hz, 2) * 1e-6 * r.modal_mass[static_cast<std::size_t>(m)];  // N mm
            if (!(energy > 0.0)) continue;
            const auto from = r.mode_shapes.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(m) * points.size());
            const std::vector<double> share = welds.hinge_energy({from, from + static_cast<std::ptrdiff_t>(points.size())}, joints, E_mpa);
            const double hinged = std::accumulate(share.begin(), share.end(), 0.0) / energy;
            if (!(hinged > 0.3)) continue;
            modes += (modes.empty() ? "" : ", ") + std::to_string(m + 1);
            if (!(hinged > most)) continue;
            const WeldSpec& weld = weld_specs[static_cast<std::size_t>(std::max_element(share.begin(), share.end()) - share.begin())];
            most = hinged, named = weld.name, bead = weld.size;
        }
        // Measured against drawn beads: 18 % low to 29 % high with elements up to the size of the bead.
        const bool coarse = mesh_quality.edge_typical_mm > 1.1 * bead;
        if (!modes.empty())
            warn("weld_hinge: in mode(s) " + modes + " the parts turn about a weld as on a hinge, most about " + named + ". How stiff it is "
                 "depends on the bead itself, which is not in the model, so these frequencies " +
                 (coarse ? "can read more than twice too high on elements larger than the bead. Weld both sides, draw the bead as part of the solid, "
                           "or use elements no larger than the bead, which leaves up to 30 %."
                         : "can be off by up to 30 %. Weld both sides, or draw the bead as part of the solid."));
    }
    if (supports.left_free > 0)
        warn("free_to_move: the supports let the part slide or turn in " + std::to_string(supports.left_free) + " way(s). These come "
             "first, at 0 Hz. Hold it in more directions if it cannot do that.");
    if (r.n_rigid_modes > 6)
        warn("loose_bodies: the model falls into " + std::to_string(r.n_rigid_modes / 6) + " pieces that nothing joins. Each moves by "
             "itself at 0 Hz, six times. Join them with interfaces if they are one part.");
    {
        json& mass = out["effective_mass"] = {{"mass_g", r.mass_g}, {"center_mm", r.mass_center},
                                              {"inertia_g_mm2", {r.rigid_mass[3], r.rigid_mass[4], r.rigid_mass[5]}}};
        // Of a part that nothing holds the rigid motions carry everything, and of one that turns the modes have no such share.
        if (!turns && !supports.none()) {
            std::array<double, 6> sum{}, held{};
            json rows = json::array();
            for (int m = 0; m < r.n_modes; ++m) {
                json row = json::array();
                for (std::size_t c = 0; c < 6; ++c) {
                    const double part = r.movable_mass[c] > 1e-9 * r.rigid_mass[c]
                        ? 100.0 * r.effective_mass[static_cast<std::size_t>(m) * 6 + c] / r.movable_mass[c] : 0.0;
                    sum[c] += part;
                    row.push_back(round_nd(part, 3));
                }
                rows.push_back(std::move(row));
            }
            for (std::size_t c = 0; c < 6; ++c) {
                sum[c] = round_nd(sum[c], 3);
                held[c] = round_nd(100.0 * std::max(0.0, 1.0 - r.movable_mass[c] / r.rigid_mass[c]), 3);
            }
            mass["percent"] = std::move(rows);
            mass["sum_percent"] = sum;
            if (mass_percent > 0.0) out["mass_percent"] = mass_percent;
            if (mass_percent > 0.0 && !r.mass_reached) {
                char text[300];
                std::snprintf(text, sizeof text, "mass_not_reached: %d modes are the most that can be given at once. They move %.3g, %.3g and "
                              "%.3g %% of the part along X, Y and Z, not %.4g %%.", r.n_modes, sum[0], sum[1], sum[2], mass_percent);
                warn(text);
            }
            mass["at_supports_percent"] = held;
        }
    }
    if (turns) out["quarter_shapes"] = r.quarter_shapes;
    else out["participation"] = r.participation;
    if (loaded) {
        out["steady_load"] = {{"force_n", steady_force}, {"max_disp_mm", movement.largest_mm}};
        if (turns) out["steady_load"]["rpm"] = body_loads.rpm;
        if (std::abs(r.stretched_share - 1.0) > 0.02) {
            const double real = r.stretched_share * movement.largest_mm;
            out["steady_load"]["max_disp_large_movement_mm"] = real;
            char text[500];
            std::snprintf(text, sizeof text,
                          "large_movement: the load changes the shape and the stress of the part so far that it gets stiffer or softer. It moves about %.3g mm, "
                          "%.2g times the %.3g mm of the linear result. The frequencies count that. Where the supports hold it from moving inwards they are pulled as well: a static study gives "
                          "that pull", real, r.stretched_share, movement.largest_mm);
            warn(text);
        }
        out["plausibility"] = movement.evidence();
        if (!body_load.is_null()) out["body_load"] = body_load;
        if (heated) out["temperature_load"] = heat.report;
        for (std::string& text : heat_warnings) warn(std::move(text));
        for (std::string& text : pressure.warnings) warn(std::move(text));
        if (movement.large()) {
            char text[256];
            std::snprintf(text, sizeof text,
                          "large_movement: under the load the part moves %.0f %% of its own size. The frequencies are "
                          "those of the part in its original shape, so they can be off by as much.",
                          100.0 * movement.ratio);
            warn(text);
        }
        if (!r.fixed_direction_hz.empty() && std::abs(r.fixed_direction_hz[0] - r.freqs_hz[0]) > 0.02 * r.freqs_hz[0]) {
            char text[400];
            const double other = r.fixed_direction_hz[0];
            std::snprintf(text, sizeof text,
                          "pressure_direction: the pressure is taken to turn with the surface, as that of a fluid does. If "
                          "a solid presses there and keeps its direction, %s%.4g Hz instead of %.4g Hz.",
                          other > 0.0 ? "the first frequency is about " : "the part buckles, or its first frequency is about ",
                          other, r.freqs_hz[0]);
            warn(text);
        }
    }
    if (per_body_material) out["material"] = material_packet;
    if (bolted) {
        const TightJoint& joint = tight.joint;
        out["bolts"] = std::move(tight.bolts);
        out["joint"] = {{"pressed_area_mm2", round_nd(joint.pressed_mm2, 3)}, {"touching_area_mm2", round_nd(joint.touching_mm2, 3)}};
        constexpr int kMostJoined = 40;  // it takes as long again
        if (!base_motion && !turns && r.n_modes <= kMostJoined) {
            const FeaModalResult joined = solve_modes(r.n_modes + 3, std::nullopt, 0.0, joined_all_over(joint), 0.0, {}, true);
            if (job.cancelled()) return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
            if (joined.ok) {
                std::vector<double> root(points.size() / 3, 0.0);  // of the mass at each node
                for (std::size_t e = 0; e * static_cast<std::size_t>(nodes_per_elem) < tets.size(); ++e) {
                    const int* node = &tets[e * static_cast<std::size_t>(nodes_per_elem)];
                    const Eigen::Vector3d o = RemotePoint::node(points, node[0]);
                    const double volume = std::abs((RemotePoint::node(points, node[1]) - o).cross(RemotePoint::node(points, node[2]) - o)
                                                       .dot(RemotePoint::node(points, node[3]) - o)) / 6.0;
                    const double density = element_materials.materials.empty() ? density_g_cm3
                        : element_materials.materials[element_materials.elem_material[e]].density_g_cm3;
                    for (int i = 0; i < nodes_per_elem; ++i) root[static_cast<std::size_t>(node[i])] += volume * density * 1e-3 / nodes_per_elem;
                }
                for (double& mass : root) mass = std::sqrt(mass);
                const auto weighed = [&](const FeaModalResult& modes) {
                    const Eigen::Index nodes = 3 * static_cast<Eigen::Index>(root.size());
                    const Eigen::Map<const Eigen::MatrixXd> shapes(modes.mode_shapes.data(), nodes, modes.n_modes);
                    Eigen::MatrixXd out = Eigen::MatrixXd::Zero(nodes + 6 * static_cast<Eigen::Index>(attached.size()), modes.n_modes);
                    for (Eigen::Index i = 0; i < nodes; ++i) out.row(i) = root[static_cast<std::size_t>(i / 3)] * shapes.row(i);
                    for (std::size_t m = 0; m < attached.size(); ++m)
                        for (std::size_t i = 0; i < attached[m].tie.nodes.size(); ++i) {
                            const Eigen::Index at = nodes + 6 * static_cast<Eigen::Index>(m);
                            const auto moved = shapes.middleRows<3>(3 * attached[m].tie.nodes[i]);
                            out.middleRows<3>(at) += std::sqrt(attached[m].mass_g) * attached[m].tie.follow(points, i, attached[m].at) * moved;
                            out.middleRows<3>(at + 3) += attached[m].inertia.cwiseSqrt().asDiagonal() * attached[m].tie.turns(points, i) * moved;
                        }
                    out.colwise().normalize();
                    return out;
                };
                const std::vector<double> stiff = same_motion_hz(r, joined, weighed);
                json row = json::array();
                std::string between;
                for (std::size_t m = 0; m < stiff.size(); ++m) {
                    row.push_back(stiff[m] > 0.0 ? json(stiff[m]) : json());
                    const bool gone = stiff[m] == 0.0 && static_cast<int>(m) >= r.n_rigid_modes;  // only the loose joint lets it swing so
                    const double high = gone ? joined.freqs_hz.back() : stiff[m];
                    if (!(high > 1.03 * r.freqs_hz[m])) continue;
                    char text[96];
                    std::snprintf(text, sizeof text, "%smode %zu between %.4g and %s%.4g Hz", between.empty() ? "" : ", ", m + 1, r.freqs_hz[m],
                                  gone ? "above " : "", high);
                    between += text;
                }
                out["joint"]["joined_hz"] = std::move(row);
                if (!between.empty())
                    warn("joint_matters: " + between + ". The first is with flat faces, which the bolts press together only around them, "
                         "the second with the faces joined all over. Real faces lie between. Measure it, or design for both.");
            } else out["solver_notes"].push_back("the frequencies with the joint joined all over were not found: " + joined.error);
        }
        for (const json& text : out["bolts"].value("warnings", json::array())) warn("bolts: " + text.get<std::string>());
    } else if (study.contains("interfaces") && !study["interfaces"].is_null()) {
        out["interfaces"] = {{"bonded", bonded}};
    }
    if (mesh_advisor) out["advisor"] = detail::mesh_advisor_json(*mesh_advisor);
    out["mesh_quality"] = detail::mesh_quality_json(
        mesh_quality, points.size() / 3,
        tets.size() / static_cast<std::size_t>(nodes_per_elem), nodes_per_elem);
    detail::warn_mesh_shape(out, mesh_quality);
    detail::warn_loose_elements(out, mesh_quality, points, tets, nodes_per_elem, loose_at.warnings);
    std::string too_coarse;
    if (nodes_per_elem == 4)
        too_coarse = "mesh_too_coarse: linear elements read frequencies too high, on thin parts by more than "
                     "double. Set Element order to Quadratic and solve again.";
    for (std::size_t m = 0; m < r.mesh_error.size(); ++m) {
        const double error = r.mesh_error[m];
        out["mesh_error_percent"].push_back(std::isfinite(error) ? json(round_nd(100.0 * error, 2)) : json());
        if (!too_coarse.empty() || !(error > 0.03)) continue;
        char text[320];
        std::snprintf(text, sizeof text,
                      "mesh_too_coarse: on this mesh mode %zu, %.4g Hz, reads about %.0f%% too high, perhaps "
                      "more, and higher modes can be further off. Use smaller elements before you rely on them.",
                      m + 1, r.freqs_hz[m], 100.0 * error);
        too_coarse = text;
    }
    if (!too_coarse.empty()) {
        if (!out.contains("warnings")) out["warnings"] = json::array();
        out["warnings"].push_back(too_coarse);
    }
    if (base_motion) {
        chudware::prof::phases::PhaseScope _p("post");
        out["steady_shape"] = r.steady_shape;
        std::vector<double> factors = r.participation;
        if (base_motion->by_force) {
            std::array<double, 3> force_n{};
            for (std::size_t i = 0; i < swinging_force.size(); ++i) force_n[i % 3] += swinging_force[i];
            out["swinging_force_n"] = force_n;
            out["force_participation"] = r.force_participation;
            for (std::size_t m = 0; m < r.force_participation.size(); ++m)
                Eigen::Vector3d::Map(&factors[3 * m]) = r.force_participation[m] * Eigen::Vector3d::UnitX();
        }
        if (!r.more_steady_shapes.empty()) out["more_steady_shapes"] = r.more_steady_shapes;
        const auto material_at = [&](int node) -> const json& {
            if (!per_body_material) return material;
            const std::size_t body = body_index_of(mesh_quality, node);
            const std::string key = body < mesh_quality.bodies.size() && !mesh_quality.bodies[body].source_ordinals.empty()
                                        ? std::to_string(mesh_quality.bodies[body].source_ordinals.front()) : "";
            const json& own = material_input["per_body"];
            return own.contains(key) ? own[key] : material_input.contains("default") ? material_input["default"] : material;
        };
        const auto strength = [&](int node, const char* name) {
            const json& m = material_at(node);
            return m.contains(name) && m[name].is_number() ? m[name].get<double>() : 0.0;
        };
        std::vector<chudware::sim::NodeStrength> strengths(loose_at.no_verdict.empty() ? points.size() / 3 : 0);
        std::vector<std::uint8_t> unjudged;  // one number says nothing about a material that is stronger in some directions
        std::vector<chudware::sim::DirectionalBody> directional;
        if (directions) {
            unjudged.resize(points.size() / 3);
            for (std::size_t i = 0; i < unjudged.size(); ++i) unjudged[i] = is_directional(material_at(static_cast<int>(i)));
            if (std::all_of(unjudged.begin(), unjudged.end(), [](std::uint8_t u) { return u; })) unjudged.clear();
            directional = directional_bodies(material_input, mesh_quality, points.size() / 3);
            if (const std::string text = without_strengths(directional, "shaking.*.directional"); !text.empty()) warn(text);
        }
        for (auto& facing : sandwich_facings(material_input, mesh_quality, points, tets)) directional.push_back(std::move(facing));
        for (std::size_t i = 0; i < strengths.size(); ++i) {
            const int node = static_cast<int>(i);
            strengths[i] = {strength(node, "yield_mpa"), strength(node, "endurance_mpa"), strength(node, "ultimate_mpa")};
            if (!unjudged.empty() && unjudged[i]) strengths[i] = {1e30, 1e30, 1e31};  // yields and cracks never
        }
        chudware::sim::HeldWhileShaken held;
        held.places = chudware::sim::held_places(points, tets, nodes_per_elem, supports.fixtures);
        chudware::sim::add_ground(held.places, ground);
        if (loaded) held.steady = chudware::sim::held_loads(ground.points(points), held.places, r.held_dofs, r.held_load);
        std::vector<chudware::sim::ShakenAlong> axes;
        for (std::size_t i = 0; i <= r.more_steady_shapes.size(); ++i) {
            const bool more = i > 0;
            if (more && r.held_force.cols() > 0) r.held_force.col(0) = r.more_held_force.col(static_cast<Eigen::Index>(i) - 1);
            held.terms = chudware::sim::held_loads(ground.points(points), held.places, r.held_dofs, r.held_force);
            axes.push_back({more ? base_motion->more_directions[i - 1] : base_motion->direction,
                            {points, tets, E_mpa, nu, element_materials, fixed_nodes, r.freqs_hz, r.mode_shapes, factors,
                             more ? r.more_steady_shapes[i - 1] : r.steady_shape, {}, mesh_quality.edge_typical_mm,
                             bolted ? &tight.displacement : !r.load_stands.empty() ? &r.load_stands : loaded ? &r.load_displacement : nullptr,
                             heated ? &steady_load->held_heat_mpa : nullptr, bolted ? &tight.squeeze : nullptr},
                            held, std::nullopt});
            if (r.held_force.cols() > 0) axes.back().part.held_steady = r.held_force.col(0);
        }
        for (chudware::sim::ShakenAlong& at : axes) {
            at.part.unjudged = unjudged;
            at.part.held_dofs = &r.held_dofs;
            at.part.held_force = &r.held_force;
            if (loaded && !bolted) at.part.held_load = &r.held_load;
            at.part.stands_far = !bolted && !r.load_stands.empty();
            if (!directional.empty()) at.directional = chudware::sim::directions_while_shaken(directional, at.part);
        }
        if (welded) {
            // Welding leaves the metal beside each line weaker, not softer, so this comes after the solve.
            FeaMaterials softened = element_materials;
            welds.soften([&](int node) {
                             mechanical::CalcMaterial m;
                             m.name = material_at(node).value("name", std::string());
                             m.E = material_at(node)["E_mpa"].get<double>(), m.nu = material_at(node)["nu"].get<double>();
                             m.yield = m.ultimate = strength(node, "yield_mpa");
                             return m;
                         },
                         FeaMaterial{E_mpa, nu, strength(tets[0], "yield_mpa"), density_g_cm3}, softened);
            for (std::size_t k = 0; k < tets.size() && !softened.materials.empty() && !strengths.empty(); ++k) {
                double& yield = strengths[static_cast<std::size_t>(tets[k])].yield_mpa;
                yield = std::min(yield, softened.materials[softened.elem_material[k / static_cast<std::size_t>(nodes_per_elem)]].yield_mpa);
            }
            for (chudware::sim::ShakenAlong& at : axes) {
                at.part.unjudged.assign(points.size() / 3, 0);
                for (const int node : welds.under_beads()) at.part.unjudged[static_cast<std::size_t>(node)] = 1;
                at.welds = chudware::sim::welds_while_shaken(welds.spots(joints), at.part);
            }
        }
        std::vector<std::string> texts;
        out["shaking"] = chudware::sim::shaking_report(
            std::move(axes), *base_motion, strengths, mesh_quality.loose_tets, mesh_quality.inner_edges, job.token(), texts,
            bolted ? &tight.joint : nullptr);
        if (!response_at.empty()) out["shaking"]["response_at"] = std::move(response_at);
        if (!loose_at.no_verdict.empty()) out["shaking"]["no_safety_factor"] = loose_at.no_verdict;
        if (bolted && (out["shaking"].contains("sine") || out["shaking"].contains("random"))) {
            json& open = out["bolts"]["not_checked"];  // the shaking says how long the threads last
            open.erase(std::remove(open.begin(), open.end(), json("repeated loads")), open.end());
        }
        for (const std::string& text : texts) {
            if (!out.contains("warnings")) out["warnings"] = json::array();
            out["warnings"].push_back(text);
        }
    }
    out["provenance"] = detail::provenance_json("chudware/fea_modal");
    {
        std::string vtu_path, vtu_error;
        if (!detail::write_result_vtu(study, points, tets, nodes_per_elem, out,
                                      vtu_path, vtu_error))
            return json{{"ok", false},
                        {"error", "fea_modal: " + vtu_error},
                        {"solver_notes", notes}};
        if (!vtu_path.empty()) out["vtu_path"] = vtu_path;
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_modal: cancelled"}};
    chudware::sim::cache::store(chudware::sim::cache::Kind::FeaModal, input_hash, out);
    out["cache_hit"] = false;
    out["cache_reason"] = "miss";
    out["input_hash"] = input_hash;
    return out;
    } catch (const nlohmann::json::exception& e) {
        return json{{"ok", false},
                    {"error", std::string("fea_modal: invalid study JSON: ") +
                                  e.what()}};
    }
}

nlohmann::json fea_run_buckling(const nlohmann::json& study, int n_modes,
                               double max_load_factor) {
    if (lacks_finer_corners(study)) return fea_run_buckling(with_finer_corners(study), n_modes, max_load_factor);
    json out{{"ok", false},
             {"solver", "engine"},
             {"modes", json::array()},
             {"critical_load_factor", nullptr},
             {"critical_load_n", nullptr},
             {"mesh_quality", nullptr},
             {"max_load_factor", max_load_factor},
             {"provenance", detail::provenance_json("engine")}};
    out["provenance"]["analysis"] = "linear_buckling";
    const auto fail = [&](const std::string& error) {
        out["ok"] = false;
        out["error"] = error;
        out["reason"] = error;
        return std::move(out);
    };
    try {
        SimJobScope job(study);
        if (!study.is_object())
            return fail("fea_buckling: study must be an object");
        if (!has_mesh_source(study))
            return fail("fea_buckling: a non-empty STEP path or inline mesh is required");
        if (n_modes <= 0 || n_modes > 100)
            return fail("fea_buckling: n_modes must be between 1 and 100");
        if (!std::isfinite(max_load_factor) || !(max_load_factor > 0.0) ||
            !std::isfinite(1.0/max_load_factor))
            return fail("fea_buckling: max_load_factor must be finite and positive");
        const json material = study.value("material", json::object());
        if (!material.is_object() || !material.contains("E_mpa") ||
            !material["E_mpa"].is_number() || !material.contains("nu") ||
            !material["nu"].is_number())
            return fail("fea_buckling: material requires numeric E_mpa and nu");
        if (const auto why = materials::isotropic_refusal(material); !why.empty())
            return fail("fea_buckling: " + why);
        const double E_mpa = material["E_mpa"].get<double>();
        const double nu = material["nu"].get<double>();
        if (!std::isfinite(E_mpa) || !(E_mpa > 0.0) || !std::isfinite(nu) ||
            !(nu > -1.0 && nu < 0.5))
            return fail("fea_buckling: material E and Poisson ratio must be finite "
                        "and physically valid");
        if (material.contains("plasticity") && !material["plasticity"].is_null()) {
            if (!material["plasticity"].is_object())
                return fail("fea_buckling: material.plasticity must be an object");
            if (plasticity_requested(study))
                return fail("fea_buckling: material.plasticity is not applicable to "
                            "linear buckling; the reference stress must be elastic");
        }
        if (declares_body_interfaces(study) ||
            (study.contains("bond_gap_mm") && study["bond_gap_mm"] != 0.0))
            return fail("fea_buckling: contact and bonded-gap interfaces are not "
                        "supported by the linear buckling eigenproblem");
        if (study.contains("adapt") && !study["adapt"].is_null())
            return fail("fea_buckling: adaptive static refinement is not a buckling study");
        if (study.contains("rotation") && !study["rotation"].is_null())
            return fail("fea_buckling: rotation is a load of static studies only");
        if (json failure = validate_mechanical_boundary_conditions(study);
            !failure.is_null())
            return fail(failure["error"].get<std::string>());
        if (job.cancelled()) return fail("fea_buckling: cancelled");

        chudware::prof::phases::StudyScope study_scope("fea_buckling");
        std::vector<double> points;
        std::vector<int> tets;
        int nodes_per_elem = 4;
        std::string mesh_type_used, mesh_note, error;
        std::optional<MeshAdvisor> mesh_advisor;
        detail::MeshQualityFacts mesh_quality;
        json mesh_study = study;
        if (study.contains("step_path") && study["step_path"].is_string() &&
            !study["step_path"].get<std::string>().empty())
            mesh_study["mesh_order"] = study.value("mesh_order", 2);
        {
            chudware::prof::phases::PhaseScope phase("mesh");
            if (!resolve_mesh(mesh_study, points, tets, nodes_per_elem,
                              mesh_type_used, mesh_note, mesh_advisor, mesh_quality, error))
                return fail(job.cancelled() ? "fea_buckling: cancelled" : error);
        }
        if (nodes_per_elem != 10)
            return fail("fea_buckling: linear elements read far too stiff, so a buckling load "
                        "from them is not safe to use. Solve with quadratic elements "
                        "(mesh_order 2).");
        if (points.size() % 3 != 0 ||
            points.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            tets.size() % static_cast<std::size_t>(nodes_per_elem) != 0 ||
            !std::all_of(points.begin(), points.end(),
                         [](double value) { return std::isfinite(value); }))
            return fail("fea_buckling: mesh coordinates/connectivity are malformed");
        if (std::any_of(tets.begin(), tets.end(), [&](int node) {
                return node < 0 || static_cast<std::size_t>(node) >= points.size() / 3;
            }))
            return fail("fea_buckling: element node index is outside the mesh");
        const std::size_t n_nodes = points.size() / 3;
        const std::size_t n_elems = tets.size() / static_cast<std::size_t>(nodes_per_elem);
        out["mesh_quality"] =
            detail::mesh_quality_json(mesh_quality, n_nodes, n_elems, nodes_per_elem);
        detail::warn_mesh_shape(out, mesh_quality);
        out["mesh_type_used"] = mesh_type_used;
        out["n_elems"] = n_elems;
        if (mesh_advisor) out["advisor"] = detail::mesh_advisor_json(*mesh_advisor);
        if (job.cancelled()) return fail("fea_buckling: cancelled");
        // K, reference-stress geometric stiffness, and the eigensolver workspace
        // have the same two-matrix admission scale as the modal route.
        if (!chudware::governor::admit(
                2 * chudware::governor::fea_peak_bytes(n_elems, nodes_per_elem, 3),
                "buckling FEA solve", error))
            return fail(error);

        const auto loose_at =
            loose_selections(study, mesh_quality.loose_tets, points, tets, nodes_per_elem);
        if (!loose_at.refusal.empty()) return fail("fea_buckling: " + loose_at.refusal);
        detail::warn_loose_elements(out, mesh_quality, points, tets, nodes_per_elem,
                                    loose_at.warnings);

        std::vector<std::string> notes;
        if (!mesh_note.empty()) notes.push_back("mesh: " + mesh_note);
        Supports supports;
        std::vector<double> nodal_forces;
        PressureReport pressure;
        {
            chudware::prof::phases::PhaseScope phase("setup");
            supports = resolve_supports(study["fixtures"], points, tets, nodes_per_elem);
            if (!supports.error.empty()) return fail("fea_buckling: " + supports.error);
            if (json failure = resolve_mechanical_loads(
                    study, points, tets, nodes_per_elem, nodal_forces, notes, nullptr, &pressure);
                !failure.is_null())
                return fail(failure["error"].get<std::string>());
            json body_load;
            if (const std::string bad = deposit_body_loads(
                    study, points, tets, nodes_per_elem, [&](std::size_t) { return fea_density(material); },
                    nodal_forces, body_load, &pressure.arms);
                !bad.empty())
                return fail("fea_buckling: " + bad);
            if (!body_load.is_null()) out["body_load"] = body_load;
        }
        const auto warn = [&](std::string text) {
            if (!out.contains("warnings") || !out["warnings"].is_array()) out["warnings"] = json::array();
            out["warnings"].push_back(std::move(text));
        };
        for (std::string& text : pressure.warnings) warn(std::move(text));
        if (supports.mirror) warn(kMirrorWarning);
        std::array<long double, 3> resultant{};
        long double force_scale = 0.0L;
        for (std::size_t i = 0; i < nodal_forces.size(); ++i) {
            resultant[i % 3] += nodal_forces[i];
            force_scale += std::fabs(nodal_forces[i]);
        }
        const double reference_load_n = static_cast<double>(
            std::sqrt(resultant[0] * resultant[0] + resultant[1] * resultant[1] +
                      resultant[2] * resultant[2]));
        if (!std::isfinite(reference_load_n))
            return fail("fea_buckling: reference applied resultant is not finite");
        out["reference_load_n"] = reference_load_n;
        out["reference_resultant_n"] = json::array(
            {static_cast<double>(resultant[0]), static_cast<double>(resultant[1]),
             static_cast<double>(resultant[2])});
        // Loads that balance each other, like the pressure round a tube, have no force that
        // describes them: what is left of their sum is the unevenness of the mesh.
        const bool heated = has_heat_load(study), only_heat = heated && !(force_scale > 0.0L);
        const bool balanced = only_heat || reference_load_n < 0.01 * static_cast<double>(force_scale);
        HeatLoad heat;
        std::vector<double> held_mpa;
        if (heated) {
            std::vector<std::string> heat_warnings;
            const std::string bad = deposit_heat(study, points, tets, nodes_per_elem, job.token(), {},
                                                 {E_mpa, nu, 0.0, 0.0, fea_expansion(material)}, heat, held_mpa, nodal_forces,
                                                 heat_warnings);
            if (job.cancelled()) return fail("fea_buckling: cancelled");
            if (!bad.empty()) return fail("fea_buckling: " + bad);
            if (!supports.fixed_nodes.empty()) heat_warnings.push_back(kHeldHeatWarning);
            for (std::string& text : heat_warnings) warn(std::move(text));
            out["temperature_load"] = heat.report;
            notes.push_back(only_heat ? "Only heat loads the part. The load factor multiplies how far its temperature is from "
                                        "reference_c."
                                      : "The load factor multiplies the loads and the heat together: how far the temperature is "
                                        "from reference_c grows with the loads.");
        }
        if (balanced && !only_heat)
            notes.push_back("The loads balance each other, so no single force describes them. Multiply each "
                            "load by the load factor.");
        out["solver_notes"] = notes;
        if (!heated && !(force_scale > 0.0L)) return fail("fea_buckling: the reference load is zero");
        if (job.cancelled()) return fail("fea_buckling: cancelled");
        const SupportGround ground = ground_supports(supports.soft, points, tets, nodes_per_elem);
        if (!ground.error.empty()) return fail("fea_buckling: " + ground.error);
        const SteadyLoad load{ground.extended(nodal_forces, 3), pressure.facets, pressure.arms, Eigen::Vector3d::Zero(), held_mpa};
        const auto solve = [&](int modes, const FeaBucklingResult* earlier) {
            chudware::prof::phases::PhaseScope phase("solve");
            FeaBucklingResult found = fea_buckling_solve(
                ground.points(points), tets, E_mpa, nu, ground.fixed(supports.fixed_nodes), load, modes, nodes_per_elem, max_load_factor,
                job.token(), supports.roller_dofs, ground.springs, earlier);
            if (!found.ok) return found;
            ground.take_off(found.mode_shapes, 3);
            ground.take_off(found.reference_displacement, 3);
            ground.take_off(found.reference_von_mises, 1);
            ground.take_off(found.summary_node, 1);
            found.n_nodes = static_cast<int>(n_nodes), found.n_dof = 3 * found.n_nodes;
            return found;
        };
        FeaBucklingResult result = solve(n_modes, nullptr);
        if (!result.ok) return fail(result.error);
        // The reference load may be any size, so judge the movement at the critical load.
        PartMovement movement = part_movement(points, result.reference_displacement);
        movement.largest_mm *= result.load_factors.front();
        movement.ratio *= result.load_factors.front();
        if (movement.no_margin()) {
            // The load factor is the only number of this study, so without it there is no result.
            json refused = movement.refusal("fea_buckling");
            if (!movement.not_held()) {
                refused["code"] = "movement_too_large";
                refused["error"] = "fea_buckling: no load factor can be given. At the critical load "
                                   "the part would already move " + movement.times() +
                                   " times its own size, and the method assumes small movements.";
            }
            refused["reason"] = refused["error"];
            refused["provenance"] = out["provenance"];
            return refused;
        }
        out["plausibility"] = movement.evidence();

        const std::size_t mode_size = n_nodes * 3;
        const double critical_load_n = result.load_factors.front() * reference_load_n;
        if (!std::isfinite(critical_load_n))
            return fail("fea_buckling: critical resultant magnitude overflows");
        const std::vector<double> ground_displacement = ground.extended(result.reference_displacement, 3);
        const auto loaded_part = [&] {  // made where it is needed, because its factor takes as much memory as the one of a solve
            return std::make_unique<LoadedPart>(ground.points(points), tets, E_mpa, nu, ground.fixed(supports.fixed_nodes), load, ground_displacement,
                                                result.pressure_turns, nodes_per_elem, job.token(), supports.roller_dofs, ground.springs);
        };
        // The factors hold only while the part stays elastic, and a stocky part yields first. As in a
        // static study, the stress is read clear of fixtures, loose elements and sharp inner corners.
        const auto loose =
            chudware::sim::loose_zone(mesh_quality.loose_tets, tets, nodes_per_elem, n_nodes);
        const auto corner = chudware::sim::inner_corner_zone(
            mesh_quality.inner_edges, points, tets, nodes_per_elem, result.reference_von_mises);
        const auto counts = [&](std::size_t i) { return result.summary_node[i] && (loose.empty() || !loose[i]) && (corner.edge.empty() || corner.edge[i] < 0); };
        double stress = 0.0;
        for (std::size_t i = 0; i < n_nodes; ++i)
            if (counts(i)) stress = std::max(stress, result.reference_von_mises[i]);
        out["reference_max_von_mises_mpa"] = stress;
        out["yield_load_factor"] = nullptr;
        const double yield_mpa = material.contains("yield_mpa") && material["yield_mpa"].is_number()
                                     ? material["yield_mpa"].get<double>() : 0.0;
        if (yield_mpa > 0.0 && stress > 0.0 && loose_at.no_verdict.empty()) {
            double yields_at = yield_mpa / stress;
            // Bending grows faster than the load that stands beside the axis of a slender part. So the stress is that of the part as it
            // stands bent under the load, up to a little below the load at which it buckles.
            if (const double top = std::min(yields_at, 0.95 * result.load_factors.front()); nodes_per_elem == 10) {
                chudware::prof::phases::PhaseScope phase("solve");
                const auto loaded = loaded_part();
                FeaMaterials heated_part;
                heated_part.held_heat_mpa = held_mpa;
                const auto peak = [&](const std::vector<double>& moved) {
                    const auto at = fea_nodal_stress(points, tets, E_mpa, nu, heated_part, moved.data());
                    double most = 0.0;
                    for (std::size_t i = 0; i < at.size(); ++i)
                        if (counts(i)) most = std::max(most, von_mises_of(at[i]));
                    return most;
                };
                const double straight = peak(result.reference_displacement);
                // The stress at `factor` times the load over the yield stress. Above 1 also when the part buckles below.
                const auto reaches = [&](double factor) {
                    std::vector<double> moved = loaded->movement(factor);
                    if (moved.empty()) return std::numeric_limits<double>::infinity();
                    ground.take_off(moved, 3);
                    return factor * stress / yield_mpa * peak(moved) / straight;
                };
                if (double high = top, above = straight > 0.0 ? reaches(top) - 1.0 : 0.0; above > 0.005) {
                    // The stress rises ever faster, so the straight line between two loads meets the yield stress too low, and halves help where
                    // the part buckles in between.
                    double low = 0.0, below = -1.0;
                    while (high - low > 4e-3 * high) {
                        const double line = std::isfinite(above) ? low + (high - low) * below / (below - above) : 0.5 * (low + high);
                        const double at = std::clamp(line + 1e-3 * high, low + 1e-3 * high, high - 1e-3 * high), over = reaches(at) - 1.0;
                        if (over < 0.0) low = at, below = over, above *= 0.5;
                        else high = at, above = over;
                        if (std::abs(over) < 2e-3) { low = high = at; break; }
                    }
                    yields_at = 0.5 * (low + high);
                }
            }
            out["yield_load_factor"] = yields_at;
        }
        // The factors are those of a perfect elastic part. This is the one to judge a real part by.
        out["design_load_factor"] = nullptr;
        if (loose_at.no_verdict.empty()) {
            const double first = result.load_factors.front();
            const CurvedWalls walls(points, tets, nodes_per_elem, nu, result.reference_displacement, held_mpa, E_mpa);
            const double yields_at = out["yield_load_factor"].is_number() ? out["yield_load_factor"].get<double>() : 0.0;
            double design = std::numeric_limits<double>::infinity();
            std::optional<CurvedWall> worst;
            int worst_mode = 0;
            const auto judge = [&](int m) {
                const double* shape = &result.mode_shapes[static_cast<std::size_t>(m) * mode_size];
                const auto wall = walls.dented_by(shape);
                double carries = result.load_factors[static_cast<std::size_t>(m)] * (wall ? wall->factor : 1.0);
                if (yields_at > 0.0)  // of every shape: a higher one may bend the part where it yields sooner
                    carries = buckling_with_yielding(carries, yield_mpa,
                                                     strained_points(points, tets, nodes_per_elem, E_mpa, nu, result.reference_displacement, held_mpa, shape));
                if (carries < design) design = carries, worst = wall, worst_mode = m + 1;
            };
            // A dent of a thin curved wall can lie above the shapes that were asked for and still give way first. So the search goes on
            // until every higher shape would carry more even with the lowest share that a wall of this part can get. Where that bound is
            // nearly met it becomes the result: a dome has hundreds of shapes at almost the same load, and each of them carries at least that.
            // One shape takes about as long to find as sixteen, so the search widens in two steps.
            constexpr int kSearchedNext = 16, kMostSearched = 40;
            constexpr double kNearly = 0.97, kNearlyAtLast = 0.9;
            const double least = walls.least_factor();
            int judged = 0;
            bool all = false;
            for (int searched = n_modes;;) {
                for (; judged < result.n_modes; ++judged) judge(judged);
                all = result.n_modes < searched || result.load_factors.back() * least >= (searched < kMostSearched ? kNearly : kNearlyAtLast) * design;  // fewer than asked for: there are no more
                if (all && result.n_modes >= searched) design = std::min(design, result.load_factors.back() * least);
                if (all || searched >= kMostSearched) break;
                searched = searched < kSearchedNext && !result.crowded ? kSearchedNext : kMostSearched;
                FeaBucklingResult more = solve(searched, &result);
                if (job.cancelled()) return fail("fea_buckling: cancelled");
                if (!more.ok || more.n_modes < judged) break;
                result = std::move(more);
            }
            if (!all) {
                char text[320];
                std::snprintf(text, sizeof text,
                              "wall_dents_not_all_judged: only the lowest %d shapes were looked at, up to %.3g times the load. A dent of a thin curved "
                              "wall above them could still give way first, at down to %.3g times the load.",
                              result.n_modes, result.load_factors.back(), result.load_factors.back() * least);
                warn(text);
            }
            if (const int kept = std::max(n_modes, worst_mode); kept < result.n_modes) {
                result.n_modes = kept;
                result.load_factors.resize(static_cast<std::size_t>(kept));
                result.mode_shapes.resize(static_cast<std::size_t>(kept) * mode_size);
            }
            // The shapes are those of an elastic part. Where its metal softens, it can give way in one that is not among them: a stocky limb
            // yields beside a slender one that buckles first.
            if (yields_at > 0.0 && design > 0.5 * yields_at) {
                chudware::prof::phases::PhaseScope phase("solve");
                const double softened = loaded_part()->gives_way_at(yield_mpa, design);
                if (job.cancelled()) return fail("fea_buckling: cancelled");
                if (softened < design) design = softened, worst.reset();
            }
            if (worst)
                out["curved_wall"] = json{{"mode", worst_mode}, {"radius_mm", round_nd(worst->radius_mm, 2)}, {"thickness_mm", round_nd(worst->thickness_mm, 3)},
                                          {"factor", round_nd(worst->factor, 3)}, {"rule", worst->rule}, {"at_mm", worst->at}};
            out["design_load_factor"] = design;
            char text[640];
            if (worst) {
                std::snprintf(text, sizeof text,
                              "thin_curved_wall: the wall that buckles near (%.4g, %.4g, %.4g) is %.3g mm thick and curved to a radius of "
                              "%.4g mm. Real walls like that are never perfectly round and buckle sooner: in tests at down to "
                              "%.2f times the calculated load (%s). Judge the part by %.3g times the load.",
                              worst->at[0], worst->at[1], worst->at[2], worst->thickness_mm, worst->radius_mm, worst->factor,
                              worst->rule.c_str(), design);
                warn(text);
            }
            if (yields_at > 0.0 && yields_at < first) {
                std::snprintf(text, sizeof text,
                              "yields_before_buckling: the part begins to yield at %.3g times the load, before it buckles at %.3g times. A "
                              "buckling factor holds only for a part that stays elastic. With yielding counted, a real part buckles at "
                              "about %.3g times the load. Check its strength with a static study too.",
                              yields_at, first, design);
                warn(text);
            } else if (yields_at > 0.0 && !worst && design < 0.98 * first) {
                std::snprintf(text, sizeof text,
                              "yielding_lowers_buckling: the part buckles at %.3g times the load and yields at %.3g times. So close "
                              "together each lowers the other. Judge the part by %.3g times the load.",
                              first, yields_at, design);
                warn(text);
            }
        }
        // A directional SHAPE measure, not modal effective mass: each axis gets
        // its share of sum_i ||phi_i||^2, independent of eigenvector sign/scale.
        json modes = json::array();
        for (int m = 0; m < result.n_modes; ++m) {
            std::array<double, 3> energy{};
            const std::size_t base = static_cast<std::size_t>(m) * mode_size;
            for (std::size_t i = 0; i < mode_size; ++i) {
                const double value = result.mode_shapes[base + i];
                energy[i % 3] += value * value;
            }
            const double total = energy[0] + energy[1] + energy[2];
            modes.push_back(
                json{{"load_factor", result.load_factors[static_cast<std::size_t>(m)]},
                     {"participation", json{{"x", energy[0] / total},
                                             {"y", energy[1] / total},
                                             {"z", energy[2] / total}}}});
        }
        out["modes"] = std::move(modes);
        out["critical_load_factor"] = result.load_factors.front();
        // On thin walls a coarse mesh can read a quarter too high, which is the unsafe side.
        out["mesh_error_percent"] = round_nd(100.0 * result.mesh_error, 2);
        if (!(result.mesh_error <= 0.03)) {
            char text[320];
            std::snprintf(text, sizeof text,
                          "mesh_too_coarse: on this mesh the buckling load reads about %.0f%% too high, "
                          "perhaps more. Use smaller elements, or leave the element size to Chudware, "
                          "before you rely on it.",
                          100.0 * result.mesh_error);
            warn(text);
        }
        if (!loose_at.no_verdict.empty()) out["fos_note"] = loose_at.no_verdict;
        if (!balanced) out["critical_load_n"] = critical_load_n;
        if (only_heat) {
            const double cold = heat.report["reference_c"], factor = result.load_factors.front();
            for (const char* end : {"min_c", "max_c"})
                out["critical_temperature"][end] = cold + factor * (heat.report[end].get<double>() - cold);
            if (out["design_load_factor"].is_number())
                for (const char* end : {"min_c", "max_c"})
                    out["design_temperature"][end] = cold + out["design_load_factor"].get<double>() * (heat.report[end].get<double>() - cold);
        }
        if (!pressure.facets.empty()) {
            out["pressure_direction"] = result.pressure_turns ? "turns_with_surface" : "fixed";
            const double mpa = pressure.facets.front().mpa;
            const bool only = !out.contains("body_load") && std::all_of(study["loads"].begin(), study["loads"].end(), [&](const json& load) {
                return load.value("type", "") == "pressure" && load.value("magnitude", 0.0) == mpa;
            });
            if (only) {
                out["reference_pressure_mpa"] = mpa;
                out["critical_pressure_mpa"] = mpa * result.load_factors.front();
            }
        }
        out["load_factors"] = std::move(result.load_factors);
        out["mode_shapes"] = std::move(result.mode_shapes);
        out["n_modes"] = result.n_modes;
        out["n_nodes"] = result.n_nodes;
        out["n_dof"] = result.n_dof;
        out["participation_measure"] = "sum_node_axis_shape_squared / sum_node_shape_squared";
        std::string vtu_path;
        if (!detail::write_result_vtu(study, points, tets, nodes_per_elem, out,
                                     vtu_path, error))
            return fail("fea_buckling: " + error);
        if (!vtu_path.empty()) out["vtu_path"] = vtu_path;
        if (job.cancelled()) return fail("fea_buckling: cancelled");
        out["ok"] = true;
        return out;
    } catch (const std::exception& e) {
        return fail(std::string("fea_buckling: ") + e.what());
    }
}

namespace {

// Resolve a faceset object ({points,tol_mm[,face_normal,perp_tol_mm]}) to mesh node indices,
// completing tet10 mid-side nodes so surface loads/BCs land on the nodes that carry the
// consistent weights (identical treatment to fea_run_static's load loop). Returns sorted
// unique node ids; empty when the faceset resolves to nothing.
std::vector<int> resolve_face_nodes(const json& faces, const std::vector<double>& points,
                                    const std::vector<int>& tets, int nodes_per_elem,
                                    const FacesetFacetGroups& prepared_groups = {}) {
    const auto owned_groups = prepared_groups.empty()
                                  ? compound_faceset_groups(faces, points) : FacesetFacetGroups{};
    const auto& groups = prepared_groups.empty() ? owned_groups : prepared_groups;
    std::vector<int> ids =
        boundary_faceset_membership(faces, points, tets, nodes_per_elem, groups);
    if (ids.empty()) return ids;
    std::unordered_set<int> node_set(ids.begin(), ids.end());
    add_midside_face_nodes(tets, nodes_per_elem, node_set, groups);
    ids.assign(node_set.begin(), node_set.end());
    std::sort(ids.begin(), ids.end());
    return ids;
}

}  // namespace

// ── Prepared-problem seams (fea_prepare.h) ──────────────────────────────────────
// Thin wrappers over the SAME resolution the study routes above run: resolve_mesh,
// boundary_faceset_membership / resolve_face_nodes, visit_selected_boundary_faces and
// deposit_mechanical_load_list. Nothing here re-derives a face rule or a load rule.
namespace {

bool prepare_refuse(std::string& error, std::string message) {
    error = std::move(message);
    return false;
}

// Inline arrays are validated BEFORE resolve_mesh: its quality probe indexes points
// through tets, so an out-of-range index must never reach it.
bool validate_inline_mesh_arrays(const json& study, const std::string& ctx,
                                 std::string& error) {
    const json& points = study["points"];
    const json& tets = study["tets"];
    if (points.size() % 3 != 0)
        return prepare_refuse(error, ctx + ": inline points must be a flat n*3 array of "
                                           "mm coordinates");
    for (const auto& x : points)
        if (!x.is_number() || !std::isfinite(x.get<double>()))
            return prepare_refuse(error, ctx + ": inline points must be finite numbers");
    if (study.contains("nodes_per_elem") && !study["nodes_per_elem"].is_number_integer())
        return prepare_refuse(error, ctx + ": inline nodes_per_elem must be an integer");
    const int npe = study.value("nodes_per_elem", 4);
    if (npe != 4 && npe != 8 && npe != 10)
        return prepare_refuse(error, ctx + ": inline nodes_per_elem must be 4 (tet4), "
                                           "10 (tet10) or 8 (hex8), got " +
                                           std::to_string(npe));
    if (tets.size() % static_cast<std::size_t>(npe) != 0)
        return prepare_refuse(error, ctx + ": inline tets length " +
                                         std::to_string(tets.size()) +
                                         " is not a multiple of nodes_per_elem " +
                                         std::to_string(npe));
    const long long n_nodes = static_cast<long long>(points.size() / 3);
    for (const auto& id : tets)
        if (!id.is_number_integer() || id.get<long long>() < 0 ||
            id.get<long long>() >= n_nodes)
            return prepare_refuse(error, ctx + ": inline tets must hold 0-based integer "
                                               "node indices below " +
                                               std::to_string(n_nodes));
    return true;
}

// Rank of the six rigid-body modes (3 translations, 3 rotations about the centroid
// of the referenced nodes, coordinates scaled by the bounding-box diagonal)
// restricted to the fixed DOFs: 6 means no rigid motion survives the constraints.
// Pivoted elimination of the 6x6 Gram matrix with a trace-relative tolerance, so a
// collinear or single-point support (an exact zero rotation) reads rank-deficient.
int rigid_body_rank(const PreparedMesh& mesh, const std::vector<std::uint8_t>& fixed_dof) {
    return rigid_body_rank_points(mesh.points, mesh.referenced, fixed_dof);
}

}  // namespace

std::shared_ptr<const PreparedMesh> prepare_fea_mesh(const json& study, std::string& error,
                                                     const PrepareMeshOptions& options) {
    error.clear();
    const std::string& ctx = options.context;
    try {
        if (!study.is_object()) {
            error = ctx + ": study must be an object";
            return nullptr;
        }
        if (!has_mesh_source(study)) {
            error = ctx + ": study needs a step_path or inline points/tets";
            return nullptr;
        }
        if (declares_body_interfaces(study) ||
            (study.contains("bond_gap_mm") && study["bond_gap_mm"] != 0.0)) {
            error = ctx + ": contact, interfaces and bond_gap_mm are not supported — a "
                          "prepared problem is one conforming continuum and cannot couple "
                          "separate bodies; remove the block, or analyse one (fused) body";
            return nullptr;
        }
        const bool has_step = study.contains("step_path") && study["step_path"].is_string() &&
                              !study["step_path"].get<std::string>().empty();
        if (!has_step && !validate_inline_mesh_arrays(study, ctx, error)) return nullptr;

        report_progress("mesh.begin", 0);
        auto prepared = std::make_shared<PreparedMesh>();
        PreparedMesh& mesh = *prepared;
        std::string note, mesh_error;
        std::optional<MeshAdvisor> advisor;
        detail::MeshQualityFacts quality;
        if (!resolve_mesh(study, mesh.points, mesh.tets, mesh.nodes_per_elem,
                          mesh.mesh_type_used, note, advisor, quality, mesh_error,
                          options.iterative_solver)) {
            error = ctx + ": " + mesh_error;
            return nullptr;
        }
        const int npe = mesh.nodes_per_elem;
        if ((npe != 4 && npe != 8 && npe != 10) || mesh.points.empty() ||
            mesh.points.size() % 3 != 0 || mesh.tets.empty() ||
            mesh.tets.size() % static_cast<std::size_t>(npe) != 0) {
            error = ctx + ": resolved mesh is malformed (" +
                    std::to_string(mesh.points.size()) + " coordinates, " +
                    std::to_string(mesh.tets.size()) + " connectivity entries, " +
                    std::to_string(npe) + " nodes per element)";
            return nullptr;
        }
        for (double x : mesh.points)
            if (!std::isfinite(x)) {
                error = ctx + ": resolved mesh has non-finite coordinates";
                return nullptr;
            }
        const int n_nodes = static_cast<int>(mesh.n_nodes());
        for (int id : mesh.tets)
            if (id < 0 || id >= n_nodes) {
                error = ctx + ": resolved mesh references node " + std::to_string(id) +
                        " outside 0.." + std::to_string(n_nodes - 1);
                return nullptr;
            }

        // Components over the elements, ignoring nodes no element references (the
        // same rule as fea_run_static's mechanism gate: repair keeps numbering).
        std::vector<int> parent(static_cast<std::size_t>(n_nodes));
        for (int i = 0; i < n_nodes; ++i) parent[static_cast<std::size_t>(i)] = i;
        auto find = [&](int x) {
            while (parent[static_cast<std::size_t>(x)] != x) {
                parent[static_cast<std::size_t>(x)] =
                    parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(x)])];
                x = parent[static_cast<std::size_t>(x)];
            }
            return x;
        };
        const std::size_t stride = static_cast<std::size_t>(npe);
        for (std::size_t base = 0; base < mesh.tets.size(); base += stride) {
            for (std::size_t k = 1; k < stride; ++k) {
                const int a = find(mesh.tets[base]);
                const int b = find(mesh.tets[base + k]);
                if (a != b) parent[static_cast<std::size_t>(std::max(a, b))] = std::min(a, b);
            }
        }
        mesh.referenced.assign(static_cast<std::size_t>(n_nodes), 0);
        for (int id : mesh.tets) mesh.referenced[static_cast<std::size_t>(id)] = 1;
        int components = 0;
        for (int i = 0; i < n_nodes; ++i) {
            if (!mesh.referenced[static_cast<std::size_t>(i)]) {
                ++mesh.unreferenced_nodes;
                continue;
            }
            if (find(i) == i) ++components;
        }
        if (components != 1) {
            std::string bodies_text;
            if (!quality.bodies.empty()) {
                std::map<int, std::set<int>> ordinals_by_component;
                for (const auto& body : quality.bodies)
                    for (int i = std::max(0, body.node_begin);
                         i < std::min(body.node_end, n_nodes); ++i)
                        if (mesh.referenced[static_cast<std::size_t>(i)])
                            ordinals_by_component[find(i)].insert(
                                body.source_ordinals.begin(), body.source_ordinals.end());
                bodies_text = " (STEP solid ordinals per component:";
                for (const auto& [root, ordinals] : ordinals_by_component)
                    bodies_text += " " + json(ordinals).dump();
                bodies_text += ")";
            }
            error = ctx + ": the mesh is " + std::to_string(components) +
                    " disconnected components" + bodies_text +
                    "; a prepared problem is one conforming continuum and nothing here "
                    "couples separate bodies (no contact or bonded interfaces). Merge the "
                    "bodies into one solid, or isolate the body to analyse";
            return nullptr;
        }
        if (quality.lonely_nodes_remaining > 0) {
            error = ctx + ": the mesh has " +
                    std::to_string(quality.lonely_nodes_remaining) +
                    " node(s) on element fragment(s) that touch the rest of the body at "
                    "two corners or fewer; such a fragment moves at zero strain energy, so "
                    "the stiffness matrix is singular. " +
                    (has_step ? "Repair the sliver feature or re-mesh with another size"
                              : "Remove the hanging elements from the inline mesh");
            return nullptr;
        }

        mesh.connected_components = components;
        quality.connected_components = components;
        mesh.mesh_quality = detail::mesh_quality_json(quality, mesh.n_nodes(), mesh.n_elems(),
                                                      npe);
        mesh.governor = std::move(quality.governor);
        mesh.advisor = advisor ? detail::mesh_advisor_json(*advisor) : json(nullptr);
        mesh.bodies = std::move(quality.bodies);
        if (!note.empty()) mesh.notes.push_back("mesh: " + note);
        if (mesh.unreferenced_nodes > 0)
            mesh.notes.push_back(
                std::to_string(mesh.unreferenced_nodes) +
                " node(s) reference no element (left behind by mesh repair, which "
                "preserves node numbering); they carry no stiffness and are eliminated");
        report_progress("setup", mesh.n_elems());
        return prepared;
    } catch (const json::exception& e) {
        error = ctx + ": invalid study: " + e.what();
    } catch (const std::exception& e) {
        error = ctx + ": mesh preparation failed: " + e.what();
    }
    return nullptr;
}

bool resolve_boundary_selection(const json& faceset, const PreparedMesh& mesh,
                                const std::string& label, BoundarySelection& out,
                                std::string& error) {
    out = BoundarySelection{};
    out.label = label;
    error.clear();
    try {
        std::string faceset_error;
        if (!validate_faceset_input(faceset, faceset_error))
            return prepare_refuse(error, label + ": " + faceset_error);
        const auto groups = compound_faceset_groups(faceset, mesh.points);
        out.nodes = resolve_face_nodes(faceset, mesh.points, mesh.tets, mesh.nodes_per_elem,
                                       groups);
        if (out.nodes.empty())
            return prepare_refuse(
                error, label + ": faces resolved to 0 exterior mesh nodes (tol=" +
                           std::to_string(faceset.value("tol_mm", 1.0)) + " mm)");
        out.node_area_mm2.assign(out.nodes.size(), 0.0);
        const std::unordered_set<int> node_set(out.nodes.begin(), out.nodes.end());
        std::string fold_detail;
        bool consistent = true;
        const double area = visit_selected_boundary_faces<true>(
            mesh.points, mesh.tets, mesh.nodes_per_elem, node_set, fold_detail,
            [&](const BoundaryFacet& facet) {
                out.facets.push_back(facet);
                for (int i = 0; i < facet.node_count; ++i) {
                    const int node = facet.nodes[static_cast<std::size_t>(i)];
                    const auto it =
                        std::lower_bound(out.nodes.begin(), out.nodes.end(), node);
                    if (it == out.nodes.end() || *it != node) {
                        consistent = false;
                        continue;
                    }
                    out.node_area_mm2[static_cast<std::size_t>(it - out.nodes.begin())] +=
                        facet.weights[i];
                }
            }, groups);
        if (!std::isfinite(area))
            return prepare_refuse(error, label + ": invalid or folded quadratic boundary "
                                                 "face" + fold_detail);
        if (!consistent)
            return prepare_refuse(error, label + ": a selected boundary facet carries a "
                                                 "node outside the resolved selection");
        out.area_mm2 = area;
        return true;
    } catch (const json::exception& e) {
        return prepare_refuse(error, label + ": invalid faceset: " + e.what());
    }
}

bool resolve_mechanical_fixtures(const json& fixtures, const PreparedMesh& mesh,
                                 MechanicalFixtureSet& out, std::string& error,
                                 const std::string& context) {
    out = MechanicalFixtureSet{};
    error.clear();
    try {
        if (json failure = validate_mechanical_fixture_list(fixtures, context);
            !failure.is_null())
            return prepare_refuse(error, failure["error"].get<std::string>());
        const std::size_t n = mesh.n_nodes();
        out.fixed_dof.assign(n * 3, 0);
        for (std::size_t i = 0; i < fixtures.size(); ++i) {
            const json& fixture = fixtures[i];
            const std::string label = selector_label(fixture, i);
            std::array<bool, 3> fixed;
            if (const std::string bad = held_axes(fixture, fixed); !bad.empty())
                return prepare_refuse(error, context + ": fixture " + label + bad);
            ResolvedSelection selection;
            selection.label = label;
            selection.nodes = boundary_faceset_membership(fixture, mesh.points, mesh.tets,
                                                          mesh.nodes_per_elem);
            if (selection.nodes.empty())
                return prepare_refuse(
                    error, context + ": fixture " + label +
                               " resolved to 0 mesh nodes (tol=" +
                               std::to_string(fixture.value("tol_mm", 1.0)) + " mm)");
            for (int node : selection.nodes)
                for (int d = 0; d < 3; ++d)
                    if (fixed[d])
                        out.fixed_dof[static_cast<std::size_t>(node) * 3 +
                                      static_cast<std::size_t>(d)] = 1;
            out.selections.push_back(std::move(selection));
        }
        for (std::size_t node = 0; node < n; ++node) {
            const int count = out.fixed_dof[node * 3] + out.fixed_dof[node * 3 + 1] +
                              out.fixed_dof[node * 3 + 2];
            if (count == 0) continue;
            out.fixed_dof_count += static_cast<std::size_t>(count);
            out.constrained_nodes.push_back(static_cast<int>(node));
            if (count == 3) out.fixed_nodes.push_back(static_cast<int>(node));
        }
        if (const int rank = rigid_body_rank(mesh, out.fixed_dof); rank < 6)
            return prepare_refuse(
                error, context + ": the fixtures leave " + std::to_string(6 - rank) +
                           " of 6 rigid-body modes free (" +
                           std::to_string(out.fixed_dof_count) + " fixed DOFs on " +
                           std::to_string(out.constrained_nodes.size()) +
                           " nodes): the part can move without strain, so the stiffness "
                           "matrix is singular. Fix more DOFs, or faces that are not a "
                           "single point or line");
        return true;
    } catch (const json::exception& e) {
        return prepare_refuse(error, context + ": invalid fixtures: " + e.what());
    }
}

bool resolve_mechanical_load_case(const json& loads, const PreparedMesh& mesh,
                                  MechanicalLoadVector& out, std::string& error,
                                  const std::string& context) {
    out = MechanicalLoadVector{};
    error.clear();
    try {
        if (json failure = validate_mechanical_load_list(loads, context); !failure.is_null())
            return prepare_refuse(error, failure["error"].get<std::string>());
        std::vector<std::pair<std::string, std::vector<int>>> selections;
        if (json failure = deposit_mechanical_load_list(
                loads, mesh.points, mesh.tets, mesh.nodes_per_elem, out.forces, out.notes,
                &selections, context);
            !failure.is_null()) {
            out = MechanicalLoadVector{};
            return prepare_refuse(error, failure["error"].get<std::string>());
        }
        out.selections.reserve(selections.size());
        for (auto& [label, nodes] : selections)
            out.selections.push_back(ResolvedSelection{std::move(label), std::move(nodes)});
        for (std::size_t i = 0; i < out.forces.size(); ++i)
            out.resultant_n[i % 3] += out.forces[i];
        return true;
    } catch (const json::exception& e) {
        out = MechanicalLoadVector{};
        return prepare_refuse(error, context + ": invalid loads: " + e.what());
    }
}

namespace {

// Parse a per-load time schedule. Accepts the duty-cycle shorthand
// {duty, period_s} — the direct mapping for an aicad.powerprofile/1 rail — or the general
// piecewise form {points:[[t_s,scale],...], period_s?}. An absent/empty schedule = always
// on. Returns false + err on a malformed schedule.
bool parse_thermal_schedule(const nlohmann::json& js, chudware::sim::ThermalSchedule& out,
                            std::string& err) {
    using nlohmann::json;
    if (js.is_null()) return true;  // no schedule = constant
    if (!js.is_object()) {
        err = "schedule must be an object";
        return false;
    }
    if (js.contains("duty")) {
        if (!js["duty"].is_number() ||
            (js.contains("period_s") && !js["period_s"].is_number())) {
            err = "schedule duty and period_s must be numeric";
            return false;
        }
        const double d = js["duty"].get<double>();
        const double p = js.value("period_s", 0.0);
        if (!std::isfinite(d) || !(d >= 0.0 && d <= 1.0)) {
            err = "schedule duty must be finite and in [0,1]";
            return false;
        }
        if (!std::isfinite(p) || p < 0.0) {
            err = "schedule period_s must be finite and non-negative";
            return false;
        }
        if (d >= 1.0) return true;
        if (d <= 0.0) {
            out.times = {0.0};
            out.scales = {0.0};
            return true;
        }
        if (!(p > 0.0)) {
            err = "duty schedule needs period_s > 0";
            return false;
        }
        out.times = {0.0, d * p};
        out.scales = {1.0, 0.0};
        out.period = p;
        return true;
    }
    if (js.contains("points") && js["points"].is_array()) {
        if (js["points"].empty()) {
            err = "schedule points must not be empty";
            return false;
        }
        double previous = -1.0;
        for (const auto& pt : js["points"]) {
            if (!pt.is_array() || pt.size() != 2 || !pt[0].is_number() ||
                !pt[1].is_number()) {
                err = "schedule points must be numeric [t_s, scale] pairs";
                return false;
            }
            const double time = pt[0].get<double>();
            const double scale = pt[1].get<double>();
            if (!std::isfinite(time) || time < 0.0 || time <= previous ||
                !std::isfinite(scale)) {
                err = "schedule times must be finite, non-negative, and strictly "
                      "increasing; scales must be finite";
                return false;
            }
            out.times.push_back(time);
            out.scales.push_back(scale);
            previous = time;
        }
        if (out.times.front() != 0.0) {
            err = "schedule points must start at t_s = 0";
            return false;
        }
        if (js.contains("period_s") && !js["period_s"].is_number()) {
            err = "schedule period_s must be numeric";
            return false;
        }
        out.period = js.value("period_s", 0.0);
        if (!std::isfinite(out.period) || out.period < 0.0 ||
            (out.period > 0.0 && out.times.back() >= out.period)) {
            err = "schedule period_s must be finite, non-negative, and greater than "
                  "the last scheduled time";
            return false;
        }
        return true;
    }
    err = "schedule needs {duty, period_s} or {points:[[t,scale],...]}";
    return false;
}

}  // namespace

nlohmann::json fea_run_thermal(const nlohmann::json& study) { return fea_run_thermal_impl(study, {}); }

static nlohmann::json fea_run_thermal_impl(const nlohmann::json& study, const SimCancelToken& inherited_token) {
    try {
        SimJobScope job(study, inherited_token);
    if (!study.is_object())
        return json{{"ok", false}, {"error", "fea_thermal: study must be an object"}};
    if (!has_mesh_source(study))
        return json{{"ok", false},
                    {"error", "fea_thermal: a non-empty STEP path or inline mesh is "
                              "required"}};
    if (study.contains("material") && !study["material"].is_object())
        return json{{"ok", false},
                    {"error", "fea_thermal: material must be an object"}};
    if (plasticity_requested(study))
        return json{{"ok", false},
                    {"error", "fea_thermal: material.plasticity is not applicable to a "
                              "thermal study — a conduction solve has no stress for a "
                              "yield surface to bound. For the stress from heat, give this "
                              "study to a static one as temperature.heat; plasticity "
                              "belongs there."}};
    const json material_input = study.value("material", json::object());
    const json* conductivity =
        material_input.contains("k_w_mk") ? &material_input["k_w_mk"]
                                          : (study.contains("k_w_mk")
                                                 ? &study["k_w_mk"]
                                                 : nullptr);
    if (!conductivity || !conductivity->is_number())
        return json{{"ok", false},
                    {"error", "fea_thermal: material.k_w_mk must be numeric"}};
    const double k_input = conductivity->get<double>();
    if (!std::isfinite(k_input) || !(k_input > 0.0))
        return json{{"ok", false},
                    {"error", "fea_thermal: conductivity must be finite and positive"}};
    if (study.contains("fixtures") && !study["fixtures"].is_array())
        return json{{"ok", false},
                    {"error", "fea_thermal: fixtures must be an array"}};
    if (study.contains("loads") && !study["loads"].is_array())
        return json{{"ok", false},
                    {"error", "fea_thermal: loads must be an array"}};
    if (study.contains("transient") && !study["transient"].is_object())
        return json{{"ok", false},
                    {"error", "fea_thermal: transient must be an object"}};
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
    json cache_study = study;
    cache_study.erase("job_id");
    const std::string input_hash =
        chudware::sim::cache::hash_fea_study(
            chudware::sim::cache::Kind::FeaThermal, cache_study);
    {
        auto hit = chudware::sim::cache::lookup(chudware::sim::cache::Kind::FeaThermal, input_hash);
        // See fea_run_static: a promised .vtu that no longer exists is a miss.
        if (hit.hit && !detail::vtu_evidence_missing(study)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
            json out = hit.result;
            out["cache_hit"] = true;
            out["cache_reason"] = "hit";
            out["input_hash"] = input_hash;
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
            return out;
        }
    }
    chudware::prof::phases::StudyScope _study("fea_thermal");  // per-phase record (prof/phases.h)
    std::vector<double> points;
    std::vector<int> tets;
    int nodes_per_elem = 4;
    std::string mesh_type_used, mesh_note;
    std::optional<MeshAdvisor> mesh_advisor;
    detail::MeshQualityFacts mesh_quality;
    std::string err;
    {
        chudware::prof::phases::PhaseScope _p("mesh");
        if (!resolve_mesh(study, points, tets, nodes_per_elem, mesh_type_used,
                          mesh_note, mesh_advisor, mesh_quality, err)) {
            if (job.cancelled())
                return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
            return json{{"ok", false}, {"error", err}};
        }
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};

    std::vector<std::string> notes;
    if (!mesh_note.empty()) notes.push_back("mesh: " + mesh_note);
    if (nodes_per_elem == 10) notes.push_back("second-order (tet10) elements");

    // Governor admission (scalar field: 1 DOF/node).
    {
        std::string why;
        const size_t ne = tets.size() / static_cast<size_t>(nodes_per_elem);
        if (!chudware::governor::admit_fea(ne, nodes_per_elem, 1, "thermal FEA solve",
                                           why))
            return json{{"ok", false}, {"error", why}};
    }

    // Conductivity enters in W/(m·K) and is converted exactly once to
    // W/(mm·K) for the millimetre mesh.
    const json& material = material_input;
    const double k_w_mk = k_input;
    const double k_cond = k_w_mk / 1000.0;

    const auto loose_at =
        loose_selections(study, mesh_quality.loose_tets, points, tets, nodes_per_elem);
    if (!loose_at.refusal.empty())
        return json{{"ok", false}, {"error", "fea_thermal: " + loose_at.refusal}};

    // ── Dirichlet fixed-temperature faces ──────────────────────────────────
    std::vector<int> fixed_nodes;
    std::vector<double> fixed_temps;
    std::unordered_map<int, double> fixed_values;
    if (study.contains("fixtures")) {
        for (size_t i = 0; i < study["fixtures"].size(); ++i) {
            const auto& fx = study["fixtures"][i];
            if (!fx.is_object() || !fx.contains("temp_c") ||
                !fx["temp_c"].is_number())
                return json{{"ok", false},
                            {"error", "fea_thermal: fixture " +
                                          std::to_string(i + 1) +
                                          " requires numeric temp_c"}};
            std::string faceset_error;
            if (!validate_faceset_input(fx, faceset_error))
                return json{{"ok", false},
                            {"error", "fea_thermal: fixture " +
                                          std::to_string(i + 1) + ": " +
                                          faceset_error}};
            if (fx.contains("tol_mm") && !fx["tol_mm"].is_number())
                return json{{"ok", false},
                            {"error", "fea_thermal: fixture " +
                                          std::to_string(i + 1) +
                                          " has non-numeric tol_mm"}};
            const double t_c = fx["temp_c"].get<double>();
            const double tol = fx.value("tol_mm", 1.0);
            if (!std::isfinite(t_c) || !std::isfinite(tol) || !(tol > 0.0))
                return json{{"ok", false},
                            {"error", "fea_thermal: fixture " + std::to_string(i + 1) +
                                          " has non-finite temperature or invalid tol_mm"}};
            std::vector<int> ids =
                resolve_face_nodes(fx, points, tets, nodes_per_elem);
            if (ids.empty())
                return json{{"ok", false},
                            {"error", "fea_thermal: fixture " + std::to_string(i + 1) +
                                          " resolved to 0 mesh nodes"}};
            for (int nid : ids) {
                const auto [it, inserted] = fixed_values.emplace(nid, t_c);
                if (!inserted && it->second != t_c)
                    return json{{"ok", false},
                                {"error", "fea_thermal: conflicting fixed temperatures "
                                          "were assigned to mesh node " +
                                              std::to_string(nid)}};
                if (inserted) {
                    fixed_nodes.push_back(nid);
                    fixed_temps.push_back(t_c);
                }
            }
        }
    }

    // ── Loads: heat flux + convection film ─────────────────────────────────
    std::vector<chudware::sim::ThermalConvection> convections;
    std::vector<chudware::sim::ThermalFluxLoad> flux_loads;
    struct FluxFaceLog {
        size_t n_nodes;
        double q_wm2;
        bool scheduled;
        double area_scale;
    };
    std::vector<FluxFaceLog> flux_log;
    std::vector<double> convection_scale;
    // Loaded-area check (#78). A flux or film acts on the mesh boundary the face selection
    // covers, and that boundary can be smaller than the CAD faces (a fill that thins fins,
    // facets the selection misses): the same h then removes less heat and the part reads
    // hot. When the faceset carries its CAD area (doc_face_points cad_area_mm2), compare
    // and rescale the load so q*A and h*A match the CAD faces, and refuse a mesh that
    // covers too little of the face for a rescale to stand in for the geometry.
    constexpr double kAreaTolerance = 0.02;
    constexpr double kAreaCoverageMin = 0.25;
    constexpr double kAreaCoverageMax = 2.0;
    // Beyond a 1.25x rescale the mesh no longer has the face's shape (#78's mirror-plane
    // fin came out at 48.8%): the total still matches, but the local field near that face
    // does not, so the warning says so instead of reading as a routine correction.
    constexpr double kAreaRescaleReliableMax = 1.25;
    json area_checks = json::array();
    json load_warnings = json::array();
    json unreliable_warnings = json::array();
    const bool transient =
        study.contains("transient") && study["transient"].is_object();
    bool flux_excitation = false;
    if (study.contains("loads")) {
        for (size_t i = 0; i < study["loads"].size(); ++i) {
            const auto& load = study["loads"][i];
            if (!load.is_object() || !load.contains("faces") ||
                !load["faces"].is_object())
                return json{{"ok", false},
                            {"error", "fea_thermal: load " + std::to_string(i + 1) +
                                          " requires a faces object"}};
            std::string faceset_error;
            if (!validate_faceset_input(load["faces"], faceset_error))
                return json{{"ok", false},
                            {"error", "fea_thermal: load " +
                                          std::to_string(i + 1) + ": " +
                                          faceset_error}};
            if (load["faces"].contains("tol_mm") &&
                !load["faces"]["tol_mm"].is_number())
                return json{{"ok", false},
                            {"error", "fea_thermal: load " + std::to_string(i + 1) +
                                          " has non-numeric tol_mm"}};
            const json& faces = load["faces"];
            const double tol = faces.value("tol_mm", 1.0);
            if (!std::isfinite(tol) || !(tol > 0.0))
                return json{{"ok", false},
                            {"error", "fea_thermal: load " + std::to_string(i + 1) +
                                          " has invalid tol_mm"}};
            const auto groups = compound_faceset_groups(faces, points);
            std::vector<int> ids =
                resolve_face_nodes(faces, points, tets, nodes_per_elem, groups);
            if (ids.empty())
                return json{{"ok", false},
                            {"error", "fea_thermal: load " + std::to_string(i + 1) +
                                          " resolved to 0 mesh nodes"}};
            std::vector<std::size_t> exterior_face_ids;
            if (!groups.empty()) {
                const std::unordered_set<int> node_set(ids.begin(), ids.end());
                std::string fold_detail;
                const double area = visit_selected_boundary_faces<false>(
                    points, tets, nodes_per_elem, node_set, fold_detail,
                    [&](const BoundaryFacet& facet) {
                        exterior_face_ids.push_back(static_cast<std::size_t>(facet.element) * 4 +
                                                    static_cast<std::size_t>(facet.face));
                    }, groups);
                if (!std::isfinite(area))
                    return json{{"ok", false},
                                {"error", "fea_thermal: invalid or folded compound boundary" +
                                              fold_detail}};
                if (exterior_face_ids.empty())
                    return json{{"ok", false},
                                {"error", "fea_thermal: compound load " + std::to_string(i + 1) +
                                              " selects no complete exterior mesh face"}};
            }
            if (!load.contains("type") || !load["type"].is_string())
                return json{{"ok", false},
                            {"error", "fea_thermal: load " + std::to_string(i + 1) +
                                          " requires a string type"}};
            const std::string type = load.value("type", std::string());
            double area_scale = 1.0;
            if (type == "flux" || type == "convection") {
                const double cad_area = faceset_cad_area(faces);
                if (cad_area > 0.0) {
                    const double mesh_area = chudware::sim::thermal_boundary_area(
                        points, tets, nodes_per_elem, ids, exterior_face_ids);
                    const std::string selector =
                        faces.contains("selector") && faces["selector"].is_string()
                            ? " (" + faces["selector"].get<std::string>() + ")"
                            : std::string();
                    const std::string label = "load " + std::to_string(i + 1) + selector;
                    if (!std::isfinite(mesh_area) || !(mesh_area > 0.0))
                        return json{{"ok", false},
                                    {"error", "fea_thermal: " + label +
                                                  " has no valid exterior mesh area"}};
                    const double coverage = mesh_area / cad_area;
                    char pct[64];
                    std::snprintf(pct, sizeof(pct), "%.1f%%", 100.0 * coverage);
                    if (coverage < kAreaCoverageMin || coverage > kAreaCoverageMax)
                        return json{
                            {"ok", false},
                            {"error",
                             "fea_thermal: the mesh boundary under " + label + " is " +
                                 pct + " of its CAD face area (" +
                                 std::to_string(mesh_area) + " of " +
                                 std::to_string(cad_area) +
                                 " mm^2), so this mesh cannot represent the loaded face. "
                                 "Use a smaller mesh_size_mm (or a higher mesh_fineness) so "
                                 "the face is meshed, or check the face query"}};
                    bool reliable = true;
                    if (std::abs(coverage - 1.0) > kAreaTolerance) {
                        area_scale = 1.0 / coverage;
                        char scale[32];
                        std::snprintf(scale, sizeof(scale), "%.3f", area_scale);
                        reliable = area_scale <= kAreaRescaleReliableMax &&
                                   area_scale >= 1.0 / kAreaRescaleReliableMax;
                        if (reliable)
                            load_warnings.push_back(
                                "Load " + std::to_string(i + 1) + selector +
                                ": the mesh covers " + std::string(pct, std::strlen(pct) - 1) +
                                " % of the CAD face, so the " +
                                (type == "flux" ? "heat flow" : "heat transfer coefficient") +
                                " was scaled by " + scale + " to keep the total. A smaller "
                                "element size follows the face more closely.");
                        else
                            unreliable_warnings.push_back(
                                "Temperatures near " + label + " are not reliable: the mesh covers " +
                                std::string(pct, std::strlen(pct) - 1) +
                                " % of the CAD face, so it has the wrong shape there. The " +
                                (type == "flux" ? "heat flow" : "heat transfer coefficient") +
                                " was scaled by " + scale + " to keep the total. Run again with "
                                "a smaller element size.");
                    }
                    area_checks.push_back({{"load", i},
                                           {"type", type},
                                           {"cad_area_mm2", round_nd(cad_area, 4)},
                                           {"mesh_area_mm2", round_nd(mesh_area, 4)},
                                           {"coverage", round_nd(coverage, 4)},
                                           {"load_scale", round_nd(area_scale, 6)},
                                           {"reliable", reliable}});
                }
            }
            if (type == "flux") {
                if (!load.contains("magnitude") ||
                    !load["magnitude"].is_number())
                    return json{{"ok", false},
                                {"error", "fea_thermal: flux load " +
                                              std::to_string(i + 1) +
                                              " requires a finite non-zero magnitude"}};
                const double q_wm2 = load["magnitude"].get<double>();
                if (!std::isfinite(q_wm2) || q_wm2 == 0.0)
                    return json{{"ok", false},
                                {"error", "fea_thermal: flux load " +
                                              std::to_string(i + 1) +
                                              " requires a finite non-zero magnitude"}};
                chudware::sim::ThermalFluxLoad fl;
                fl.exterior_face_ids = std::move(exterior_face_ids);
                fl.nodes = ids;
                fl.q = q_wm2 * area_scale / 1.0e6;
                std::string serr;
                if (!parse_thermal_schedule(load.value("schedule", json()),
                                            fl.schedule, serr))
                    return json{{"ok", false},
                                {"error", "thermal load schedule: " + serr}};
                bool schedule_active = fl.schedule.times.empty();
                for (double scale : fl.schedule.scales)
                    if (scale != 0.0) schedule_active = true;
                flux_excitation =
                    flux_excitation || !transient || schedule_active;
                flux_log.push_back(
                    {ids.size(), q_wm2, load.contains("schedule"), area_scale});
                flux_loads.push_back(std::move(fl));
                if (!transient && load.contains("schedule"))
                    notes.push_back(
                        "Flux schedule ignored in a steady-state study");
            } else if (type == "convection") {
                if (!load.contains("h") || !load["h"].is_number() ||
                    !load.contains("t_amb_c") ||
                    !load["t_amb_c"].is_number())
                    return json{{"ok", false},
                                {"error", "fea_thermal: convection load " +
                                              std::to_string(i + 1) +
                                              " requires numeric h and t_amb_c"}};
                const double h = load["h"].get<double>();
                const double ambient = load["t_amb_c"].get<double>();
                if (!std::isfinite(h) || !(h > 0.0) ||
                    !std::isfinite(ambient))
                    return json{{"ok", false},
                                {"error", "fea_thermal: convection h must be finite "
                                          "and positive and ambient temperature must "
                                          "be finite"}};
                chudware::sim::ThermalConvection cv;
                cv.nodes = std::move(ids);
                cv.h = h * area_scale / 1.0e6;
                cv.t_amb = ambient;
                cv.exterior_face_ids = std::move(exterior_face_ids);
                convections.push_back(std::move(cv));
                convection_scale.push_back(area_scale);
            } else {
                return json{{"ok", false},
                            {"error", "fea_thermal: unsupported load type '" + type +
                                          "'"}};
            }
        }
    }
    if (fixed_nodes.empty() && convections.empty() &&
        !(transient && flux_excitation))
        return json{{"ok", false},
                    {"error", "fea_thermal: the steady thermal system would be singular "
                              "without a temperature datum; provide a fixed-temperature "
                              "or convection boundary. A transient study may instead use "
                              "an active non-zero heat flux"}};
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
    // mesh_quality.load_area carries every loaded-area comparison; a rescaled load is
    // also a top-level warning, because the reply's numbers depend on it.
    auto attach_area_checks = [&](json& out) {
        if (!area_checks.empty()) out["mesh_quality"]["load_area"] = area_checks;
        if (!load_warnings.empty() || !unreliable_warnings.empty()) {
            if (!out.contains("warnings") || !out["warnings"].is_array())
                out["warnings"] = json::array();
            // Faces the mesh cannot represent lead the list, ahead of any other warning.
            json merged = unreliable_warnings;
            for (const auto& w : out["warnings"]) merged.push_back(w);
            for (const auto& w : load_warnings) merged.push_back(w);
            out["warnings"] = std::move(merged);
            if (!unreliable_warnings.empty())
                out["mesh_quality"]["load_area_unreliable"] = unreliable_warnings.size();
        }
    };
    // ── Transient branch; the steady branch follows below. ─────────────────────────────
    if (transient) {
        const json& tr = study["transient"];
        const json* cp_node =
            material.contains("cp_j_kgk") ? &material["cp_j_kgk"]
                                          : (study.contains("cp_j_kgk")
                                                 ? &study["cp_j_kgk"]
                                                 : nullptr);
        if (!cp_node || !cp_node->is_number())
            return json{{"ok", false},
                        {"error", "transient thermal needs numeric "
                                  "material.cp_j_kgk"}};
        if ((material.contains("rho_kg_m3") &&
             !material["rho_kg_m3"].is_number()) ||
            (material.contains("density_g_cm3") &&
             !material["density_g_cm3"].is_number()))
            return json{{"ok", false},
                        {"error", "transient thermal density must be numeric"}};
        const double cp = cp_node->get<double>();
        double rho_kg_m3 = 0.0;
        if (material.contains("rho_kg_m3") &&
            material["rho_kg_m3"].is_number())
            rho_kg_m3 = material["rho_kg_m3"].get<double>();
        else if (material.contains("density_g_cm3") &&
                 material["density_g_cm3"].is_number())
            rho_kg_m3 = material["density_g_cm3"].get<double>() * 1000.0;
        if (!std::isfinite(cp) || !(cp > 0.0) ||
            !std::isfinite(rho_kg_m3) || !(rho_kg_m3 > 0.0))
            return json{{"ok", false},
                        {"error", "transient thermal needs finite positive heat "
                                  "capacity and density"}};
        if (!tr.contains("t_end_s") || !tr["t_end_s"].is_number() ||
            (tr.contains("dt_s") && !tr["dt_s"].is_number()) ||
            (tr.contains("t_init_c") && !tr["t_init_c"].is_number()))
            return json{{"ok", false},
                        {"error", "transient thermal times and initial temperature "
                                  "must be numeric"}};
        if (tr.contains("capacitance") && !tr["capacitance"].is_string())
            return json{{"ok", false},
                        {"error", "transient capacitance must be a string"}};
        const std::string capacitance =
            tr.value("capacitance", std::string(nodes_per_elem == 10 ? "consistent" : "lumped"));
        if (capacitance != "lumped" && capacitance != "consistent")
            return json{{"ok", false},
                        {"error", "transient capacitance must be 'lumped' or "
                                  "'consistent'"}};
        chudware::sim::ThermalTransientOptions opts;
        opts.rho_cp = rho_kg_m3 * cp / 1.0e9;
        opts.t_end = tr["t_end_s"].get<double>();
        opts.dt = tr.value("dt_s", 0.0);
        opts.t_init = tr.value("t_init_c", 20.0);
        opts.lumped = capacitance == "lumped";
        if (!std::isfinite(opts.t_end) || !(opts.t_end > 0.0) ||
            !std::isfinite(opts.dt) || opts.dt < 0.0 ||
            !std::isfinite(opts.t_init))
            return json{{"ok", false},
                        {"error", "transient thermal requires finite t_end_s > 0, "
                                  "dt_s >= 0, and finite t_init_c"}};
        if (tr.contains("frame_times_s")) {
            if (!tr["frame_times_s"].is_array())
                return json{{"ok", false},
                            {"error", "transient frame_times_s must be an array"}};
            for (const auto& t : tr["frame_times_s"]) {
                if (!t.is_number() || !std::isfinite(t.get<double>()))
                    return json{{"ok", false},
                                {"error", "transient frame times must be finite "
                                          "numbers"}};
                opts.frame_times.push_back(t.get<double>());
            }
        }
        // Evenly spaced states for the result plot's animation, when the study names no times of its
        // own. Fewer on a large mesh, so the result still fits the solve cache.
        int plot_frames = 0;
        if (tr.contains("plot_frames")) {
            if (!tr["plot_frames"].is_number_integer() || tr["plot_frames"] < 0 ||
                tr["plot_frames"] > 200)
                return json{{"ok", false},
                            {"error", "transient plot_frames must be a whole number from 0 to 200"}};
            const int fits = static_cast<int>(1000000 / std::max<std::size_t>(1, points.size() / 3));
            if (opts.frame_times.empty() && tr["plot_frames"] > 0)
                plot_frames = std::min(tr["plot_frames"].get<int>(), std::max(4, fits));
        }
        for (int i = 0; plot_frames > 0 && i <= plot_frames; ++i)
            opts.frame_times.push_back(i == plot_frames ? opts.t_end : opts.t_end * i / plot_frames);
        // Spells of steady heat, on average over each step. A step longer than a spell hides its peak.
        struct Spell {
            double seconds, q;
            bool repeats;
        };
        std::vector<Spell> spells;
        for (const auto& fl : flux_loads) {
            const auto& s = fl.schedule;
            for (std::size_t i = 0; i < s.times.size(); ++i) {
                const double end = i + 1 < s.times.size() ? s.times[i + 1] : s.period > 0.0 ? s.period : opts.t_end;
                const double seconds = std::min(end, opts.t_end) - s.times[i];
                if (seconds > 0.0 && s.scales[i] * fl.q != 0.0) spells.push_back({seconds, std::abs(s.scales[i] * fl.q), s.period > 0.0});
            }
        }
        if (opts.dt == 0.0) {
            // Ten steps in the shortest spell, up to 2000 in all, or fewer on a large mesh.
            double steps = 200.0;
            for (const Spell& spell : spells) steps = std::max(steps, 10.0 * opts.t_end / spell.seconds);
            const double most = std::clamp(4e7 / std::max(1.0, static_cast<double>(points.size() / 3)), 200.0, 2000.0);
            steps = std::ceil(std::min(steps, most));
            opts.dt = opts.t_end / steps;
            notes.push_back("transient dt_s not given — defaulted to t_end_s/" + std::to_string(static_cast<int>(steps)));
        }
        bool excitation = flux_excitation;
        for (double temp : fixed_temps)
            excitation = excitation || temp != opts.t_init;
        for (const auto& cv : convections)
            excitation = excitation || cv.t_amb != opts.t_init;
        if (!excitation)
            return json{{"ok", false},
                        {"error", "fea_thermal: transient study has no non-zero "
                                  "thermal excitation relative to t_init_c"}};
        if (job.cancelled())
            return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
        {
            // The first layer of elements cannot follow heat that has not yet got through it.
            double seconds = opts.t_end;
            for (const Spell& spell : spells)
                if (!spell.repeats) seconds = std::min(seconds, spell.seconds);
            const double depth = 2.0 * std::sqrt(k_cond / opts.rho_cp * seconds);
            const auto element = [&](const std::vector<int>& nodes) {
                const std::unordered_set<int> on(nodes.begin(), nodes.end());
                double sum = 0.0;
                std::size_t edges = 0;
                for (std::size_t e = 0; e < tets.size(); e += static_cast<std::size_t>(nodes_per_elem))
                    for (int i = 0; i < 4; ++i)
                        for (int j = i + 1; j < 4; ++j) {
                            const int a = tets[e + i], b = tets[e + j];
                            if (!on.count(a) || !on.count(b)) continue;
                            sum += std::hypot(points[3 * a] - points[3 * b], points[3 * a + 1] - points[3 * b + 1],
                                              points[3 * a + 2] - points[3 * b + 2]);
                            ++edges;
                        }
                return edges ? sum / static_cast<double>(edges) : 0.0;
            };
            double size = element(fixed_nodes);
            for (const auto& fl : flux_loads) size = std::max(size, element(fl.nodes));
            for (const auto& cv : convections)
                if (const double edge = element(cv.nodes); cv.h * edge > 0.1 * k_cond) size = std::max(size, edge);
            if (depth < size) {
                char text[400];
                std::snprintf(text, sizeof text,
                              "heat_layer_thin: in %.3g s heat gets only about %.2g mm into the part, less than the size of one "
                              "element there (%.2g mm). Temperatures near the heated or cooled faces can be about 10 %% off. "
                              "Use smaller elements.",
                              seconds, depth, size);
                load_warnings.push_back(text);
            }
        }
        chudware::sim::ThermalTransientResult r = [&] {
            chudware::prof::phases::PhaseScope _p("solve.transient");
            return chudware::sim::fea_thermal_transient(
                points, tets, k_cond, fixed_nodes, fixed_temps, flux_loads,
                convections, opts, nodes_per_elem, job.token());
        }();
        if (!r.ok) return json{{"ok", false}, {"error", r.error}, {"solver_notes", notes}};
        if (!fixed_nodes.empty() || !convections.empty()) {
            // Heat that dies away as exp(-t / T) is off by at most 0.27 / n of its start after n steps of backward
            // Euler, whatever T is: the largest difference between (1 + x / n)^-n and exp(-x).
            double first = opts.t_end;
            if (plot_frames == 0)
                for (double t : opts.frame_times)
                    if (t > 0.0) first = std::min(first, t);
            const double steps = std::max(1.0, first / opts.dt), off = 0.27 / steps;
            if (off > 0.02) {
                char text[300];
                std::snprintf(text, sizeof text,
                              "few_time_steps: the temperatures at %.3g s come after only about %.0f time step(s) and can be off by "
                              "up to about %.0f %% of the temperature change. Use a time step of %.2g s or less.",
                              first, steps, 100.0 * off, first / 14.0);
                load_warnings.push_back(text);
            }
        }
        {
            // A face heated for t seconds warms by 2 q sqrt(t / (pi k rho c)) while the heat stays near it. Backward
            // Euler with n steps gives 1 - 1/(8n) of that, and a step longer than the spell spreads the heat out.
            double missing = 0.0, seconds = 0.0;
            for (const Spell& spell : spells) {
                const double rise = 2.0 * spell.q * std::sqrt(spell.seconds / (3.14159265358979 * k_cond * opts.rho_cp));
                const double n = spell.seconds / opts.dt;
                const double lost = rise * (n < 1.0 ? 1.0 - 0.886 * std::sqrt(n) : 0.114 / n);
                if (lost > missing) missing = lost, seconds = spell.seconds;
            }
            if (missing > 0.02 * (r.max_temp - r.min_temp)) {
                char text[300];
                std::snprintf(text, sizeof text,
                              "pulse_between_steps: a time step of %.3g s cannot follow a heat pulse of %.3g s. The peak at the "
                              "heated face can be about %.2g °C higher. Use a time step of %.2g s or less.",
                              opts.dt, seconds, missing, seconds / 10.0);
                load_warnings.push_back(text);
            }
        }

        json frames = json::array(), plotted = json::array();
        // Plot states keep a millionth of the run's temperature range, far below one colour step.
        const double step = std::pow(10.0, std::ceil(std::log10(
            std::max(r.max_temp - r.min_temp, 1e-9))) - 6.0);
        for (const auto& fr : r.frames) {
            if (plot_frames > 0) {
                std::vector<double> shown = fr.temperature;
                for (double& t : shown) t = step < 1.0 ? std::round(t / step) / std::round(1.0 / step)
                                                       : std::round(t / step) * step;
                const auto [low, high] = std::minmax_element(fr.temperature.begin(), fr.temperature.end());
                plotted.push_back({{"t_s", fr.time}, {"min_temp_c", *low}, {"max_temp_c", *high},
                                   {"temperature", std::move(shown)}});
            }
            if (plot_frames == 0 || &fr == &r.frames.back())
                frames.push_back({{"t_s", round_nd(fr.time, 6)}, {"temperature", fr.temperature}});
        }
        json flux_summary = json::array();
        for (const auto& fl : flux_log)
            flux_summary.push_back({{"type", "flux"}, {"q_w_m2", fl.q_wm2},
                                    {"n_nodes", fl.n_nodes}, {"scheduled", fl.scheduled},
                                    {"area_scale", fl.area_scale}});
        for (size_t c = 0; c < convections.size(); ++c)
            flux_summary.push_back({{"type", "convection"},
                                    {"h_w_m2k", convections[c].h * 1.0e6 / convection_scale[c]},
                                    {"t_amb_c", convections[c].t_amb},
                                    {"n_nodes", convections[c].nodes.size()},
                                    {"area_scale", convection_scale[c]}});
        json out = {{"ok", true},
                    {"transient", true},
                    {"frames", frames},
                    {"temperature", r.frames.back().temperature},  // final field (steady-compat)
                    {"envelope_max", r.envelope_max},
                    {"n_nodes", r.n_nodes},
                    {"n_dof", r.n_dof},
                    {"n_elems", r.n_elems},
                    {"n_steps", r.n_steps},
                    {"mesh_type_used", mesh_type_used},
                    {"summary",
                     {{"max_temp_c", round_nd(r.max_temp, 4)},
                      {"max_temp_time_s", round_nd(r.max_temp_time, 6)},
                      {"min_temp_c", round_nd(r.min_temp, 4)},
                      {"final_max_temp_c",
                       round_nd(*std::max_element(r.frames.back().temperature.begin(),
                                                  r.frames.back().temperature.end()), 4)}}},
                    {"flux_summary", flux_summary},
                    {"solver_notes", notes}};
        if (!plotted.empty()) out["plot_frames"] = std::move(plotted);
        if (mesh_advisor) out["advisor"] = detail::mesh_advisor_json(*mesh_advisor);
        out["mesh_quality"] = detail::mesh_quality_json(
            mesh_quality, static_cast<std::size_t>(r.n_nodes),
            static_cast<std::size_t>(r.n_elems), nodes_per_elem);
        detail::warn_mesh_shape(out, mesh_quality, true);
        detail::warn_loose_elements(out, mesh_quality, points, tets, nodes_per_elem,
                                    loose_at.warnings,
                                    {{"max_temp_c", &r.envelope_max},
                                     {"min_temp_c", &r.envelope_min, false},
                                     {"final_max_temp_c", &r.frames.back().temperature}});
        attach_area_checks(out);
        out["provenance"] = detail::provenance_json("chudware/fea_thermal");
        {
            // The .vtu carries the FINAL temperature field (the "temperature" key
            // above) and every saved state as "temperature@<seconds>".
            std::string vtu_path, vtu_error;
            if (!detail::write_result_vtu(study, points, tets, nodes_per_elem, out,
                                          vtu_path, vtu_error))
                return json{{"ok", false},
                            {"error", "fea_thermal: " + vtu_error},
                            {"solver_notes", notes}};
            if (!vtu_path.empty()) out["vtu_path"] = vtu_path;
        }
        if (job.cancelled())
            return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
        chudware::sim::cache::store(chudware::sim::cache::Kind::FeaThermal, input_hash, out);
        out["cache_hit"] = false;
        out["cache_reason"] = "miss";
        out["input_hash"] = input_hash;
        return out;
    }

    bool excitation = flux_excitation;
    double boundary_min = std::numeric_limits<double>::infinity();
    double boundary_max = -std::numeric_limits<double>::infinity();
    for (double temp : fixed_temps) {
        boundary_min = std::min(boundary_min, temp);
        boundary_max = std::max(boundary_max, temp);
    }
    for (const auto& cv : convections) {
        boundary_min = std::min(boundary_min, cv.t_amb);
        boundary_max = std::max(boundary_max, cv.t_amb);
    }
    excitation = excitation || boundary_max > boundary_min;
    if (!excitation)
        return json{{"ok", false},
                    {"error", "fea_thermal: steady study has no non-zero thermal "
                              "excitation"}};
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
    chudware::sim::ThermalResult r = [&] {
        chudware::prof::phases::PhaseScope _p("solve");
        return chudware::sim::fea_thermal_solve(
            points, tets, k_cond, fixed_nodes, fixed_temps, flux_loads,
            convections, nodes_per_elem, job.token());
    }();
    if (!r.ok) return json{{"ok", false}, {"error", r.error}, {"solver_notes", notes}};

    // ── Per-face flux summary (advisory): report the applied flux/convection per BC. ─────
    json flux_summary = json::array();
    for (const auto& fl : flux_log)
        flux_summary.push_back({{"type", "flux"}, {"q_w_m2", fl.q_wm2}, {"n_nodes", fl.n_nodes},
                                {"area_scale", fl.area_scale}});
    for (size_t c = 0; c < convections.size(); ++c)
        flux_summary.push_back({{"type", "convection"},
                                {"h_w_m2k", convections[c].h * 1.0e6 / convection_scale[c]},
                                {"t_amb_c", convections[c].t_amb},
                                {"n_nodes", convections[c].nodes.size()},
                                {"area_scale", convection_scale[c]}});

    json out = {{"ok", true},
                {"temperature", r.temperature},
                {"n_nodes", r.n_nodes},
                {"n_dof", r.n_dof},
                {"n_elems", r.n_elems},
                {"mesh_type_used", mesh_type_used},
                {"summary",
                 {{"max_temp_c", round_nd(r.max_temp, 4)}, {"min_temp_c", round_nd(r.min_temp, 4)}}},
                {"flux_summary", flux_summary},
                {"solver_notes", notes}};
    out["temperature_max_c"] = r.max_temp;
    out["temperature_min_c"] = r.min_temp;
    out["flux_max_w_m2"] = 1.0e6 * thermal_flux_max(
        points, tets, r.temperature, k_cond, nodes_per_elem);
    if (mesh_advisor) out["advisor"] = detail::mesh_advisor_json(*mesh_advisor);
    out["mesh_quality"] = detail::mesh_quality_json(
        mesh_quality, static_cast<std::size_t>(r.n_nodes),
        static_cast<std::size_t>(r.n_elems), nodes_per_elem);
    detail::warn_mesh_shape(out, mesh_quality, true);
    detail::warn_loose_elements(out, mesh_quality, points, tets, nodes_per_elem,
                                loose_at.warnings,
                                {{"max_temp_c", &r.temperature}, {"min_temp_c", &r.temperature, false}});
    attach_area_checks(out);
    out["provenance"] = detail::provenance_json("chudware/fea_thermal");
    out["provenance"]["solver"] = "engine";
    {
        std::string vtu_path, vtu_error;
        if (!detail::write_result_vtu(study, points, tets, nodes_per_elem, out,
                                      vtu_path, vtu_error))
            return json{{"ok", false},
                        {"error", "fea_thermal: " + vtu_error},
                        {"solver_notes", notes}};
        if (!vtu_path.empty()) out["vtu_path"] = vtu_path;
    }
    if (job.cancelled())
        return json{{"ok", false}, {"error", "fea_thermal: cancelled"}};
    chudware::sim::cache::store(chudware::sim::cache::Kind::FeaThermal, input_hash, out);
    out["cache_hit"] = false;
    out["cache_reason"] = "miss";
    out["input_hash"] = input_hash;
    return out;
    } catch (const nlohmann::json::exception& e) {
        return json{{"ok", false},
                    {"error", std::string("fea_thermal: invalid study JSON: ") +
                                  e.what()}};
    }
}

// Memoize mesh_step by STEP contents plus every MeshOptions field. Cache hits
// return an immutable resident mesh without copying its point/connectivity
// arrays. Residency is also bounded by a byte budget derived from the resource
// governor (not only entry count): fine assembly meshes are MBs each and a
// fixed kCap of 8 can still OOM a low-end box.
namespace {
size_t mesh_out_bytes(const MeshOut &mesh) {
  // Count the allocated buffers. Meshing can remove many elements without
  // shrinking the underlying vectors.
  size_t bytes = sizeof(mesh) + mesh.points.capacity() * sizeof(double) +
      mesh.tets.capacity() * sizeof(int) + mesh.aspect_hist.capacity() * sizeof(int) +
      mesh.governor_probes.capacity() * sizeof(MeshGovernorProbe) +
      mesh.governor_skipped_probes.capacity() * sizeof(MeshGovernorSkippedProbe) +
      mesh.bodies.capacity() * sizeof(MeshOut::Body) +
      mesh.inner_edges.capacity() * sizeof(InnerEdge) +
      mesh.mesh_type_used.capacity() + mesh.size_band_reason.capacity() +
      mesh.governor_reason.capacity() + mesh.note.capacity() + mesh.error.capacity();
  for (const auto &body : mesh.bodies)
    bytes += body.source_ordinals.capacity() * sizeof(int);
  for (const auto &edge : mesh.inner_edges)
    bytes += edge.points.capacity() * sizeof(edge.points[0]);
  for (const auto &probe : mesh.governor_skipped_probes)
    bytes += probe.reason.capacity();
  if (mesh.advisor)
    bytes += mesh.advisor->mesher.capacity() + mesh.advisor->model_revision.capacity() +
             mesh.advisor->note.capacity();
  return bytes;
}
uint64_t mesh_cache_budget_bytes() {
  if (chudware::governor::low_memory_now())
    return 0;
  const uint64_t host = chudware::governor::budget_bytes();
  if (host == UINT64_MAX)
    return 512ull * 1024ull * 1024ull; // 512 MiB when governor off
  // A fixed minimum can consume most of a small container's memory allowance.
  return host / 8;
}
} // namespace

// Process-wide whole-STEP mesh-cache counters.
namespace mesh_cache_detail {

inline uint64_t fnv1a(const void *p, size_t n,
                      uint64_t h = 1469598103934665603ull) {
  const auto *b = static_cast<const unsigned char *>(p);
  for (size_t i = 0; i < n; ++i) {
    h ^= b[i];
    h *= 1099511628211ull;
  }
  return h;
}
inline uint64_t mesh_opts_key(const MeshOptions &options, uint64_t hash) {
  hash = fnv1a(&options.fineness, sizeof options.fineness, hash);
  hash = fnv1a(&options.order, sizeof options.order, hash);
  hash = fnv1a(&options.target_size_mm, sizeof options.target_size_mm, hash);
  hash = fnv1a(&options.min_size_mm, sizeof options.min_size_mm, hash);
  hash = fnv1a(&options.max_size_mm, sizeof options.max_size_mm, hash);
  hash = fnv1a(&options.learned_advisor, sizeof options.learned_advisor, hash);
  hash = fnv1a(&options.advisor_max_dof, sizeof options.advisor_max_dof, hash);
  hash = fnv1a(&options.iterative_solver, sizeof options.iterative_solver, hash);
  hash = fnv1a(&options.inner_corner_ratio, sizeof options.inner_corner_ratio, hash);
  // Whether the study declared its interfaces changes the MESH itself
  // (overlapping solids fused into one body versus kept separate), so it is
  // part of the key: serving the fused mesh to a contact study would hand it a
  // single component and no interface at all.
  hash =
      fnv1a(&options.declared_interfaces, sizeof options.declared_interfaces, hash);
  hash = fnv1a(&options.glued, sizeof options.glued, hash);
  for (const auto* pairs : {&options.glued_pairs, &options.unglued_pairs}) {
    const std::size_t count = pairs->size();
    hash = fnv1a(&count, sizeof count, hash);
    for (const auto& pair : *pairs) hash = fnv1a(pair.data(), sizeof pair, hash);
  }
  for (const auto& probe : options.governor_probes) {
    hash = fnv1a(&probe.h, sizeof probe.h, hash);
    hash = fnv1a(&probe.elems, sizeof probe.elems, hash);
    hash = fnv1a(&probe.rss_gb, sizeof probe.rss_gb, hash);
    hash = fnv1a(&probe.elapsed_s, sizeof probe.elapsed_s, hash);
    hash = fnv1a(&probe.predicted_elems, sizeof probe.predicted_elems, hash);
    hash = fnv1a(&probe.exponent, sizeof probe.exponent, hash);
    hash = fnv1a(probe.phase, std::strlen(probe.phase), hash);
  }
  // The local refinement contract is part of the mesh, so it is part of the
  // key: the same STEP at the same fineness with a refined contact interface is
  // a DIFFERENT mesh, and serving the coarse one from cache would hand back
  // exactly the unresolved interface the request exists to avoid. The seed
  // POINTS are hashed too — they are where the refinement went.
  hash = fnv1a(&options.local_refine.size_mm, sizeof options.local_refine.size_mm,
               hash);
  hash = fnv1a(&options.local_refine.band_mm, sizeof options.local_refine.band_mm,
               hash);
  hash = fnv1a(&options.local_refine.max_depth_mm,
               sizeof options.local_refine.max_depth_mm, hash);
  hash = fnv1a(&options.local_refine.rim_size_mm, sizeof options.local_refine.rim_size_mm, hash);
  if (!options.local_refine.rim_points.empty())
    hash = fnv1a(options.local_refine.rim_points.data(), options.local_refine.rim_points.size() * sizeof(double), hash);
  if (!options.local_refine.points.empty())
    hash = fnv1a(options.local_refine.points.data(),
                 options.local_refine.points.size() * sizeof(double), hash);
  return hash;
}
struct MeshCacheCounters {
  std::mutex mtx;
  MeshCacheStats s;
};
inline MeshCacheCounters &mesh_cache_counters() {
  static MeshCacheCounters c;
  return c;
}
} // namespace mesh_cache_detail
using mesh_cache_detail::fnv1a;
using mesh_cache_detail::mesh_cache_counters;
using mesh_cache_detail::mesh_opts_key;

MeshCacheStats mesh_cache_stats() {
  auto &c = mesh_cache_counters();
  std::lock_guard<std::mutex> lk(c.mtx);
  return c.s;
}

void mesh_cache_reset_stats() {
  auto &c = mesh_cache_counters();
  std::lock_guard<std::mutex> lk(c.mtx);
  // Resetting counters does not release the live meshes.
  c.s.hits = c.s.misses = c.s.generations = 0;
}

void mesh_cache_note_generation() {
  auto &c = mesh_cache_counters();
  std::lock_guard<std::mutex> lk(c.mtx);
  ++c.s.generations;
}

void mesh_cache_set_resident(uint64_t bytes, uint64_t budget) {
  auto &c = mesh_cache_counters();
  std::lock_guard<std::mutex> lk(c.mtx);
  c.s.resident_bytes = bytes;
  c.s.budget_bytes = budget;
}

std::shared_ptr<const MeshOut> mesh_step_cached(const std::string &step_path,
                                                const MeshOptions &options) {
  std::string option_error;
  if (!validate_mesh_options(options, option_error)) {
    MeshOut invalid;
    invalid.nodes_per_elem = options.order == 2 ? 10 : 4;
    invalid.error = option_error;
    return std::make_shared<const MeshOut>(std::move(invalid));
  }
  // Keep the content key independent of the file name. Hash in blocks and
  // drop the buffer before entering the mesher, even on a failed read.
  const auto content = [&]() -> std::optional<uint64_t> {
    std::ifstream f(std::filesystem::u8path(step_path), std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::streamsize left = f.tellg();
    if (left <= 0 || !f.seekg(0)) return {};
    std::vector<char> block(static_cast<size_t>(std::min<std::streamsize>(left, 128 * 1024)));
    uint64_t hash = fnv1a(nullptr, 0);
    while (left > 0) {
      const auto n = std::min<std::streamsize>(left, block.size());
      if (!f.read(block.data(), n)) return {};
      hash = fnv1a(block.data(), static_cast<size_t>(n), hash);
      left -= n;
    }
    return hash;
  }();
  if (!content) return std::make_shared<const MeshOut>(mesh_step(step_path, options));
  const uint64_t key = mesh_opts_key(options, *content);

  struct Entry {
    uint64_t key, bytes;
    std::shared_ptr<const MeshOut> mesh;
  };
  static std::mutex mtx;
  static std::list<Entry> lru; // most recent first
  static uint64_t resident = 0;
  static constexpr size_t kCap = 16;
  auto lookup = [&]() -> std::shared_ptr<const MeshOut> {
    for (auto it = lru.begin(); it != lru.end(); ++it) {
      if (it->key != key) continue;
      lru.splice(lru.begin(), lru, it);
      return it->mesh;
    }
    return {};
  };
  auto trim = [](uint64_t budget) {
    while (resident > budget || lru.size() > kCap) {
      resident -= lru.back().bytes;
      lru.pop_back();
    }
  };
  {
    const auto budget = mesh_cache_budget_bytes();
    std::lock_guard<std::mutex> lk(mtx);
    auto hit = lookup();
    trim(budget); // the governor can lower its limit between calls
    auto &c = mesh_cache_counters();
    std::lock_guard<std::mutex> ck(c.mtx);
    c.s.resident_bytes = resident;
    c.s.budget_bytes = budget;
    if (hit) {
      ++c.s.hits;
      return hit;
    }
    ++c.s.misses;
  }

  // Mesh outside the lock. A simultaneous fill may already have installed
  // this key. Do not evict other studies for a duplicate or oversized result.
  auto m = std::make_shared<const MeshOut>(mesh_step(step_path, options));
  if (!m->ok) return m;
  const uint64_t need = mesh_out_bytes(*m);
  const uint64_t budget = mesh_cache_budget_bytes();
  std::lock_guard<std::mutex> lk(mtx);
  if (auto hit = lookup()) {
    m = std::move(hit);
  } else if (need <= budget) {
    lru.push_front({key, need, m});
    resident += need;
  }
  trim(budget);
  mesh_cache_set_resident(resident, budget);
  return m;
}

}  // namespace chudware::sim
