// Combined FEA run entry — C++ port of the GLUE in engine/sim/worker.py's
// _sim_run_static / _sim_run_modal on top of engine/sim/fea_static.py and
// engine/sim/fea_modal.py.
//
// The mesher (sim/mesher.h, P50) and the solvers (sim/fea_static.h,
// sim/fea_modal.h) are already parity-proven. This layer stitches them
// together for the host sim worker: it takes the study dict the host sends
// (a STEP path or an inline mesh + material + fixtures + force/pressure
// loads), resolves point-cloud facesets to mesh nodes and integrates the
// surface loads over the selected boundary faces. Point and edge force picks
// split the load equally. The solver returns the result JSON the host expects.
//
// This header is intentionally mesher-backend-FREE (the mesher.cpp it calls
// confines nglib.h to its own TU), so it stays includable in any link config.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include "sim/sim_cancel.h"
#include "sim/fea_contact.h"

namespace chudware::sim {

struct MeshOut;
struct MeshOptions;
// One study-option parser shared by the solve and its cached display mesh.
MeshOptions mesh_options_from_study(const nlohmann::json& study);
// The mesh that a study of a STEP part is solved on, finer where its bolts and contact faces ask for it. Whoever draws a
// result uses this one: another mesh has other nodes. Null with a reason in `error`.
std::shared_ptr<const MeshOut> mesh_of_study(const nlohmann::json& study, const MeshOptions& options, std::string& error);
// Solves a study with bolts on finer seats (finer_seats). Where memory refuses that, it takes larger elements there, then
// none of their own, and warns. `study` keeps the choice (`bolt_seat_elements`), so mesh_of_study still gives its mesh.
nlohmann::json solve_with_seats_that_fit(nlohmann::json& study,
                                         const std::function<nlohmann::json(const nlohmann::json&)>& solve);
// Lets the bolts of a static study have more nodes, where the solver that needs little memory can take it. In `study` too.
void allow_more_seat_nodes(nlohmann::json& study);
// Asks for smaller elements beside sharp inner corners, unless the study says how small. The static, vibration and buckling
// studies do it themselves. Who draws their result does it first, so that mesh_of_study gives the same mesh.
void take_finer_corners(nlohmann::json& study);
// 2 (quadratic) unless the study asks for linear elements.
int mesh_order_of(const nlohmann::json& study);
// Shared mesh-only and solved-study governor evidence (RSS is pre-assembly).
nlohmann::json mesh_governor_json(const MeshOut& mesh, int dof_per_node = 3);

// Resolve mesh nodes within tol_mm of ANY faceset sample point — a direct port
// of engine/sim/fea_static.py:_nodes_in_faceset. points is n*3 flat, sample is
// k*3 flat. Returns SORTED UNIQUE node indices (ascending; node i = the i-th
// (x,y,z) triple). An empty sample yields an empty result.
// When face_normal is non-null, uses split-tolerance mode: the perpendicular component
// of (node - sample) must be <= perp_tol_mm (tight: rejects off-plane nodes), and the
// in-plane component must be <= tol_mm (large: covers entire face). This prevents
// bleed to opposite faces of thin plates. Set face_normal=nullptr for legacy behavior.
std::vector<int> nodes_in_faceset(const std::vector<double>& points,
                                  const std::vector<double>& sample, double tol_mm,
                                  const double* face_normal = nullptr,
                                  double perp_tol_mm = 0.0);

// Analytic surface descriptor for CURVED facesets (the C2 fix — the curved analogue of
// face_normal/perp_tol above). doc_face_points emits it for quadric faces as
//   surface: {type:"cylinder"|"cone"|"sphere"|"torus", origin:[x,y,z], axis:[x,y,z],
//             radius | semi_angle_rad | major_radius+minor_radius}
// so node membership uses an EXACT distance-to-surface test (tight, perp_tol_mm) plus
// the outline of the face (cylinder_trim or trim), or proximity to the sample cloud
// (tol_mm) where the faceset carries neither, instead of
// relying on sparse CAD-triangulation samples with a small Euclidean tol — which missed
// most mesh nodes on e.g. a long cylinder barrel (triangulation only puts vertices where
// curvature demands; along a cylinder axis that is the two end rings).
struct FacesetSurface {
    enum Kind { kNone, kCylinder, kCone, kSphere, kTorus };
    Kind kind = kNone;
    double origin[3] = {0, 0, 0};  // axis point (cyl/torus), center (sphere), apex (cone)
    double axis[3] = {0, 0, 1};    // unit axis direction (cyl/cone/torus; unused for sphere)
    double r1 = 0.0;               // radius (cyl/sphere), major radius (torus)
    double r2 = 0.0;               // minor radius (torus)
    double semi_angle = 0.0;       // half-angle, radians (cone)
    // A cylinder trimmed to an axial interval and an angular sector, including
    // a complete turn. A zero-length interval means use the sample cloud.
    double axial_min = 0.0, axial_max = 0.0;
    double mid_radial[3] = {};
    double min_cos = -1.0;
};

// Parse faceset["surface"] into `out`. Returns true when a valid descriptor is present.
bool faceset_surface(const nlohmann::json& fs, FacesetSurface& out);

// Is the outline in faceset["surface"]["trim"] well formed?
bool faceset_trim_valid(const nlohmann::json& fs);

// Unsigned distance from point p to the (infinite/untrimmed) analytic surface.
double faceset_surface_distance(const FacesetSurface& s, const double* p);

// nodes_in_faceset with an analytic surface test: a node is kept iff
//   faceset_surface_distance(surface, node) <= perp_tol_mm   (ON the surface)
//   AND inside the cylinder trim, or within tol_mm of a sample for other faces.
std::vector<int> nodes_in_faceset_surface(const std::vector<double>& points,
                                          const std::vector<double>& sample, double tol_mm,
                                          const FacesetSurface& surface, double perp_tol_mm);

// Combined static run. `study` carries:
//   step_path (string) -> Polyhedral-FEA mesh
//   OR points[n*3] + tets[m*K] inline
//   fineness (0..1), mesh_order (1=tet4, 2=tet10)
//   material: {E_mpa, nu, yield_mpa, density_g_cm3}
//   fixtures: [faceset]
//   loads:    [{faces:faceset, type:"force"|"pressure",
//               vector:[x,y,z]|null, magnitude:<float>|null}]
// A faceset is a terminal {points:[[x,y,z]...], tol_mm, normal?, surface?, outward?}
// (outward: 1 where the part's outside lies along the normal, away from the axis or centre
// of a curved surface, or -1; it keeps the far side of a thin wall out)
// or {facesets:[terminal,...]} with at least one child, no nesting and no parent
// points/tol_mm/normal/surface. Nodes and facets are deduplicated; one force is
// distributed over the union once. A facet must belong wholly to one child.
// Returns {ok, displacement, disp_magnitude, von_mises, summary_node, n_dof,
//          summary:{max_von_mises_mpa,max_disp_mm,min_fos,...}, solver_notes}.
// Summary scalars are rounded to match the oracle (vm .4, disp .6, fos .4).
//
// summary.max_von_mises_masked_mpa is a MASKED reduction: stress at an ideal fixed
// constraint is a discretization singularity, so nodes within two element rings
// of a fixed node do not feed it (nor min_fos_masked / the principal+shear extrema).
// max_von_mises_mpa and min_fos also count the stress at the fixed face, read from the
// field outside those rings (fixed_face_stress.h). On coarse elements that is above every node.
// The mask is data, not a footnote — `summary_node` is the per-node 1/0 array
// that reduction used, `summary.max_von_mises_reduction` names the reduction
// ("node_averaged_excluding_fixture_ring2", with "_plus_fixed_face" when the fixed
// face governs, or "node_averaged" when nothing was excluded), `summary.max_von_mises_raw_mpa` / `min_fos_raw` are the same
// reduction with no mask, and `summary.reduction_masked_keys` /
// `reduction_unmasked_keys` say which scalars in that object share the mask
// (Tresca/Rankine are unmasked). So
//   max{von_mises[i] : summary_node[i]} == summary.max_von_mises_masked_mpa
//   max{von_mises[i]}                   == summary.max_von_mises_raw_mpa
// hold for the reply and for the .vtu, which carries both arrays.
// Never throws: a bad mesh / unsolvable model returns {ok:false, error}.
nlohmann::json fea_run_static(const nlohmann::json& study);

namespace detail {
// Reuse an enclosing study's cancellation token without replacing its job-id
// registration. This keeps composite studies (fatigue -> static) continuously
// cancellable while the static wrapper runs.
nlohmann::json fea_run_static_with_cancel_token(
    const nlohmann::json& study, const SimCancelToken& token);

// Write the optional `vtu_path` evidence file for a finished study. `result` is the
// study result JSON: point data is taken from whichever of displacement (3-vec, mm),
// von_mises (MPa), summary_node (the 1/0 summary-reduction mask), temperature (°C)
// and mode_shapes (flat n_modes*n*3) it carries, so static, adaptive, modal and
// thermal runs all produce the same kind of file. Shipping von_mises WITH its mask
// is what makes the file agree with the packet by construction rather than by
// coincidence — masked max == summary.max_von_mises_masked_mpa, unmasked max ==
// summary.max_von_mises_raw_mpa.
// Returns true when the study asked for no file OR the file was written (path_out set);
// false with `error` when the request is malformed or the write failed. Never throws.
bool write_result_vtu(const nlohmann::json& study, const std::vector<double>& points,
                      const std::vector<int>& tets, int nodes_per_elem,
                      const nlohmann::json& result, std::string& path_out,
                      std::string& error);

// True when the study requests a `vtu_path` whose file is absent. A cached result may
// echo a path the filesystem no longer keeps; the evidence file IS the request, so the
// solve routes treat that as a cache miss instead of promising a missing file.
bool vtu_evidence_missing(const nlohmann::json& study);

// ── The CAD-face gap oracle a contact study measures its clearance with ────────
// Loads `geometry_path` (STEP or BREP — the same file the mesher meshed), explodes
// it into solids, and answers ContactGapProbe with the SIGNED distance between the analytic
// faces of the two bodies at a point, along the push. That is the clearance a fit actually
// has; the gap between the flat facets differs from it by a good part of the fit on a
// curved interface (fea_contact.h ContactGapProbe).
//
// `reach_mm` bounds the search: a face further than this from a point is not
// consulted, and a point with no face inside it is reported as unmeasurable so the
// caller can fall back to the facet value and count it.
//
// `solid_of_node` names a mesh node's solid, counted from 1 in file order; 0 or no function
// leaves it to the nearest one.
//
// Returns nullptr when the file cannot be read or carries fewer than two solids —
// there is no "other body" then — with `note` saying which. Never throws.
std::unique_ptr<ContactGapProbe> make_cad_gap_probe(const std::string& geometry_path,
                                                    double reach_mm, std::string& note,
                                                    std::function<int(int)> solid_of_node = {});
}  // namespace detail

// Combined modal run. `study` carries the same mesh + material + fixtures
// fields (loads are ignored — modal is fixtures-only). Returns
// {ok, freqs_hz, mode_shapes, n_modes, n_nodes, n_dof}. Never throws.
nlohmann::json fea_run_modal(const nlohmann::json& study, int n_modes);

// Combined steady-state THERMAL (heat conduction) run. `study` carries the same
// mesh (step_path | inline points/tets) + material fields, plus thermal BCs:
//   material.k_w_mk (float) -> conductivity W/(m·K); default from the study or a fallback
//   fixtures: [{points,tol_mm, temp_c:<float>}]        Dirichlet fixed-temperature faces
//   loads:    [{faces:{points,tol_mm}, type:"flux",       magnitude:<W/m^2>}   heat flux
//              {faces:{points,tol_mm}, type:"convection",  h:<W/m^2K>, t_amb_c:<°C>}]
// The mesh length unit is mm, so the glue converts W/(m·K)→W/(mm·K), W/m^2→W/mm^2,
// W/(m^2·K)→W/(mm^2·K) before calling the kernel (fea_thermal_solve). Returns
//   {ok, temperature[n], n_nodes, n_dof, n_elems, mesh_type_used,
//    summary:{max_temp_c, min_temp_c}, flux_summary:[...per convection/flux face...],
//    solver_notes}.
//
// TRANSIENT: when the study carries a "transient" object the run integrates
// C dT/dt + K T = f(t) (backward Euler; see fea_thermal.h) instead of the steady solve:
//   material: adds cp_j_kgk (specific heat, J/(kg·K)) + density_g_cm3 | rho_kg_m3
//   transient: {t_end_s, dt_s, t_init_c (default 20), frame_times_s:[...],
//               capacitance:"lumped"|"consistent" (default lumped),
//               plot_frames:<0..200, default 0>}: evenly spaced states for the result plot's
//               animation, used when frame_times_s is absent
//   loads: each "flux" load may add a time schedule (dimensionless multiplier on q):
//       schedule: {duty:<0..1>, period_s:<s>}                    duty-cycle shorthand
//       schedule: {points:[[t_s,scale],...], period_s:<s,opt>}   piecewise sample-and-hold
//     This is the consumption shape for aicad.powerprofile/1 per-rail duty profiles:
//     rail duty d over period p -> {duty:d, period_s:p}; a residency timeline
//     maps to points verbatim. Multiple flux loads keep INDEPENDENT schedules.
// Returns {ok, transient:true, frames:[{t_s, temperature[n]}], envelope_max[n],
//          n_steps, summary:{max_temp_c (peak over the run), max_temp_time_s,
//          min_temp_c, final_max_temp_c}, flux_summary, solver_notes}, and with plot_frames also
// plot_frames:[{t_s, min_temp_c, max_temp_c, temperature[n]}], from t_s = 0. The steady path
// (no "transient" key) is unchanged bit-for-bit.
// Never throws: a bad mesh / singular model returns {ok:false, error}.
nlohmann::json fea_run_thermal(const nlohmann::json& study);

// Combined linear buckling on the static study's real mesh, elastic material,
// fixtures and reference force/pressure loads. STEP defaults to tet10.
// Returns modes[{load_factor,participation:{x,y,z}}], critical_load_factor,
// critical_load_n (= factor * magnitude of the reference applied resultant, null when the loads
// balance each other), critical_pressure_mpa when one pressure is the only load, pressure_direction,
// mesh_error_percent (how much too high the first factor reads because of the mesh, an estimate),
// full max-component-normalized mode_shapes, mesh_quality and engine provenance.
// Participation is the axis share of squared nodal shape, not effective mass.
// study.vtu_path writes mode_1, mode_2, ... 3-vector point fields.
// No compressive reference stress/positive buckling factor -> {ok:false,error,reason}.
nlohmann::json fea_run_buckling(const nlohmann::json& study, int n_modes = 4,
                               double max_load_factor = 1e4);

}  // namespace chudware::sim
