#pragma once

// Private to the feature compiler. The document API and snapshots exposed to
// callers remain in document.h.
#include "doc/build_watch.h"
#include "doc/document.h"
#include "geom/dress.h"
#include "geom/exact_volume.h"
#include "geom/plane.h"
#include "geom/sheetmetal.h"
#include "sketch/sketch3d.h"

#include <Eigen/Core>
#include <NCollection_DataMap.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Wire.hxx>
#include <TopTools_MapOfShape.hxx>
#include <gp_Pnt.hxx>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility push(hidden)
#endif
namespace geom { class OpHistoryScope; }

namespace chudware::doc::document_detail {

using nlohmann::json;
using EnvMap = std::map<std::string, double>;

inline constexpr double TWO_PI = 6.28318530717958647692;
inline constexpr double PI = 3.14159265358979323846;

// Degrees -> radians. The circular_pattern angle is in DEGREES (SolidWorks +
// pattern.py convention), so its per-step rotation is converted here before the
// kernel's rotate_copy (which, like revolve_face, takes radians).
inline double radians(double deg) { return deg * PI / 180.0; }

// -------------------------------------------------------------------- result kinds
// A sketch result: the planar faces solved for the sketch, plus the plane they live
// on (downstream extrude/revolve default their direction to the plane normal).
struct SketchResult {
    std::vector<TopoDS_Face> faces;
    chudware::geom::SketchPlane plane;
    nlohmann::json entities;  // solved entities (for a sweep path / rib trace wire)
};

// A solid-body result.
struct SolidResult {
    TopoDS_Shape shape;
};

// A datum-plane result: a SketchPlane a later sketch can be built on (e.g. an
// offset plane for a loft section). Never tessellates; not a body. Also carries a
// `csys` flag so a csys datum (which is geometrically a Plane) round-trips its kind.
struct PlaneResult {
    chudware::geom::SketchPlane plane;
    bool is_csys = false;
};

// A datum-axis result: (point on axis, unit direction). Consumed by a downstream
// revolve / circular_pattern. Port of engine/doc/features/datum.py compile_axis.
struct AxisResult {
    Eigen::Vector3d point;
    Eigen::Vector3d dir;  // unit
};

// A datum-point result: a 3-D world point. Consumed by three_point / two_points /
// parallel_point datums. Port of engine/doc/features/datum.py compile_point.
struct PointResult {
    Eigen::Vector3d pt;
};

// A curve result: a reference WIRE (a helix / spiral) in a LOCAL frame plus the base
// plane it is lifted through. Consumed by a downstream sweep as its path (mirrors the
// _sketch_regions path contract). Never a body. Port of curves.py.
struct CurveResult {
    TopoDS_Wire wire;                 // local-frame curve
    chudware::geom::SketchPlane base;    // lift frame
};

// A 3D free-space sketch result: the solved entities chained into WORLD-space
// wires (open or closed). Never a body; consumed by a downstream sweep as its
// spine/path or guide curve (and by a future loft-guides pass). `wires` is
// deterministically ordered (wire 0 = the chain containing the earliest-authored
// entity — see geom::wires_from_sketch3d).
struct Sketch3DResult {
    std::vector<TopoDS_Wire> wires;
    nlohmann::json entities;  // solved entities (id -> param dict)
};

using FeatureResult = std::variant<SketchResult, SolidResult, PlaneResult, AxisResult,
                                   PointResult, CurveResult, Sketch3DResult>;

// Shared feature-result slot. Checkpoints share unchanged entries via
// shared_ptr so capture_ckpt is O(entries) pointer traffic, not O(N²) value-copies
// of SketchResult json / shape vectors. Mutable (non-const) so sanitize_solid can
// heal an inverted solid in place before the result is frozen into a checkpoint.
using FeatureResultPtr = std::shared_ptr<FeatureResult>;

// Map wrapper: operator[] assignment always allocates a FRESH shared_ptr so a
// later put never mutates a FeatureResult still shared with a prior checkpoint.
// find/at/count match std::map so existing access sites only need to dereference
// the shared_ptr (it->second / *results.at(id)).
class FeatureResultMap {
public:
    using map_t = std::map<std::string, FeatureResultPtr>;
    using iterator = map_t::iterator;
    using const_iterator = map_t::const_iterator;

    struct Slot {
        FeatureResultPtr& ref;
        template <typename T>
        Slot& operator=(T&& v) {
            ref = std::make_shared<FeatureResult>(FeatureResult(std::forward<T>(v)));
            return *this;
        }
    };

    Slot operator[](const std::string& id) { return Slot{m_[id]}; }
    Slot operator[](std::string&& id) { return Slot{m_[std::move(id)]}; }
    // Install an existing frozen slot (persisted-cache restore shares one decoded result
    // across every checkpoint that held it, exactly as live checkpoints do).
    void put_shared(const std::string& id, FeatureResultPtr p) { m_[id] = std::move(p); }

    iterator find(const std::string& id) { return m_.find(id); }
    const_iterator find(const std::string& id) const { return m_.find(id); }
    iterator end() { return m_.end(); }
    const_iterator end() const { return m_.end(); }
    iterator begin() { return m_.begin(); }
    const_iterator begin() const { return m_.begin(); }
    std::size_t count(const std::string& id) const { return m_.count(id); }
    FeatureResultPtr& at(const std::string& id) { return m_.at(id); }
    const FeatureResultPtr& at(const std::string& id) const { return m_.at(id); }
    void erase(const std::string& id) { m_.erase(id); }
    void clear() { m_.clear(); }
    std::size_t size() const { return m_.size(); }

private:
    map_t m_;
};

// Import-cache key: FNV-1a of the embedded_brep blob. Keying by the
// multi-MB blob string itself forced every checkpoint map node to carry a full
// copy of the key; a 64-bit hash is enough for content-addressing within one
// compile (identical blobs → identical shapes).
using ImportCache = std::map<uint64_t, std::vector<TopoDS_Shape>>;

struct SheetBase {
    double thickness;
    double k_factor;
    double default_bend_radius;
};

// Closure alone cannot detect a blend whose trimmed faces overlap or collapse.
// Match eval_solid_health's non-destructive, per-solid self-intersection policy, but run
// it only for an actual dress result, before consuming the preceding body.
//
// A check that runs out of time fails the feature, so the limit is only a stop for a check
// that never ends: one 52-feature part rebuilds in 9 s on an idle machine and in 48 s on a
// busy one, and a 20 s limit failed its fillet by how busy the machine was.
inline constexpr std::chrono::seconds kDressValidityBudget{180};

// The same check of a swept solid only adds a warning, so there it may give up early.
inline constexpr std::chrono::seconds kSweepValidityBudget{20};

// Exact signed volumes measured during one compile. The same body is measured as one
// feature's result and again as the next one's target, by the material guards, the
// inverted-solid check and the cut warnings; the integral walks every face each time.
class VolumeMemo {
public:
    // Volumes of bodies, and what they are made of.
    struct Known {
        NCollection_DataMap<TopoDS_Shape, double> bodies;
        ::geom::VolumeParts parts;
        // Those of the compiles before, for an undo: as long as the history holds the body.
        NCollection_DataMap<TopoDS_Shape, double> past;
    };

    // `prior`: what an earlier compile kept (CompileCache::volumes), or null.
    explicit VolumeMemo(const Known* prior = nullptr) : prior_(prior) {}

    double mass(const TopoDS_Shape& shape);
    // The volume if this memo or an earlier compile measured `shape`, else null; never integrates.
    const double* known(const TopoDS_Shape& shape) const;
    double mass_or_zero(const TopoDS_Shape& shape);

    // Everything this compile measured or looked up, for the next compile to start from.
    Known take();

private:
    // Bodies by geometry, location and orientation; holding the shape keeps the key valid.
    Known known_;
    const Known* prior_;
};

// A picked fillet built at another radius than asked for. The document takes that radius as its
// own and compiles again, which asks for this result.
struct CorrectedFillet {
    TopoDS_Shape body;
    std::vector<TopoDS_Edge> edges;
    ::geom::FilletResult result;
};

// The lifetime of this state is exactly one compile_document call, including
// any restored prefix. Each feature updates the same maps and status record.
// It owns its inputs, because an abandoned build outlives that call (build_watch.h).
class DocumentCompiler {
public:
    // `stopped`: features this build must not run, with the error each gets instead. The key
    // "*" stands for every feature.
    DocumentCompiler(const json& document, const json& environment,
                     std::shared_ptr<CompileCache> cache, std::map<std::string, std::string> stopped);
    // Reads the inputs against the cache. Returns the previous result when nothing changed.
    std::optional<CompileResult> prepare(::geom::DisplayQuality quality, bool with_display,
                                         bool with_owners);
    CompileResult compile(::geom::DisplayQuality quality, bool with_display, bool with_owners);
    bool with_mesh = true;  // false: see compile_document

    // The features as built (active configuration applied), and how many the rollback bar keeps.
    const json& effective_features() const { return *features_; }

    std::map<std::string, std::string> stopped;
    std::shared_ptr<BuildWatch> watch;    // set by prepare
    std::optional<CompileResult> built;   // what compile returned, on the build's thread

private:
    const json doc;
    const json env_json;
    const std::shared_ptr<CompileCache> cache;
    const json* features_ = nullptr;
    json configured_features_;
    std::size_t active_features = 0;
    std::vector<uint64_t> chain;
    CompileResult result;
    const EnvMap env;

    // The shared rebuild context: per-feature results keyed by id, plus the set of
    // solids consumed by a later feature (they no longer survive as standalone bodies).
    // FeatureResultMap = shared_ptr slots so checkpoints share unchanged entries.
    FeatureResultMap results;
    std::set<std::string> consumed;
    // Lineage of an in-place transform: when a `copy:false` transform CONSUMES a source body
    // and produces a moved replacement, record source-id -> new-id here. A LATER transform that
    // targets the same originating id then composes on the current descendant instead of
    // re-reading the (still-in-results) original and spawning a duplicate body (Issue 4: "a
    // second transform on an already-moved body duplicates it"). Only in-place transforms add
    // links; a copy:true transform leaves the source live (instancing) and adds no link.
    std::map<std::string, std::string> superseded_by;
    // Surviving solid ids in first-produced order, so the final body_id assignment
    // (1..N) and AICM body order are deterministic across rebuilds.
    std::vector<std::string> solid_order;

    // Body KIND per feature id ("solid" default; "surface" for open sheet bodies the
    // surf_* compilers produce). The surviving-bodies loop reads this to report AREA +
    // face/edge counts (surfaces) vs VOLUME (solids), the surfacing parity-gate signal.
    std::map<std::string, std::string> body_kinds;

    // The body each MODIFYING feature derived from (fillet/shell/boolean/... -> its
    // input solid id). Empty/absent for a CREATING feature (extrude boss/revolve/
    // sweep/loft/primitive build a fresh body). Drives the owner-map topology diff.
    std::map<std::string, std::string> source_of;
    // Body id -> the feature that first left it non-manifold ("f114 (Name)"), carried along
    // source_of. A fuse into such a body gains no volume, so a "boss added no material" there
    // names the feature that broke the body rather than blaming each later boss. Not
    // checkpointed: an incremental compile that starts past the culprit says the generic thing.
    std::map<std::string, std::string> nonmanifold_since;

    // The TOOL BODY + boolean OP each patternable feature contributed (the C++
    // analogue of the oracle's ctx.tool_bodies / feature_ops — engine/doc/compiler.py).
    // A pattern/mirror REPLICATES the SEED feature's tool body re-applying its op, so a
    // patterned CUT subtracts N times (N holes) and a patterned boss fuses N times —
    // exactly like SolidWorks, and matching engine/doc/features/pattern.py. Without this
    // a pattern that fused copies of the post-cut SOLID would give a totally wrong body.
    // tool body is stored at its instance-0 pose (the cut tool / boss prism / drilled
    // tool union); a pattern/mirror records its WHOLE result (op "add") so nesting works.
    std::map<std::string, TopoDS_Shape> tool_body_of;
    std::map<std::string, std::string> feature_op_of;  // "add" | "cut"

    // Feature DISPLAY names seen so far (Bug K9): a duplicate name in one doc is
    // confusing (the tree shows two "Boss-Extrude1"). We don't hard-error (it would
    // break existing flows) — instead the SECOND+ occurrence carries a status.warning.
    std::set<std::string> seen_names;

    // Bends are reported in document order. Follow the input body through
    // intervening cuts and dress features to find the sheet it belongs to.
    std::map<std::string, SheetBase> sheet_bases;
    std::vector<::geom::BendRecord> bend_records;

    // Per-compile cache of deserialized embedded-BREP imports, keyed by FNV-1a of the
    // blob — not the multi-MB blob string itself. An assembly that imports
    // the same part N times (e.g. 4 identical wheels) carries N byte-identical blobs;
    // deserializing once and SHARING the resulting TShape across all N imports means
    // the later transform/tessellate/mass-prop steps operate on shared geometry and
    // dedup automatically. The shapes are only ever read or rigidly relocated
    // downstream (never mutated in place), so sharing is safe.
    ImportCache import_cache;
    // A volume belongs to its shape, so any earlier compile can supply it.
    VolumeMemo volumes;
    // From the previous compile, and for the next one.
    const std::vector<CorrectedFillet> known_fillets;
    std::vector<CorrectedFillet> corrected_fillets;
    TopTools_MapOfShape valid_bodies;  // known to pass BRepCheck, see geom::unify_same_domain
    NCollection_DataMap<TopoDS_Shape, TopoDS_Shape> valid_given;  // see CompileResult::valid_given

    struct BodyTargets {
        std::vector<std::string> ids;
        TopoDS_Shape shape;
    };
    std::vector<std::string> left_apart;  // bodies this feature touches but `body` left out
    // Coplanar flat faces of one body, picked as an extrude profile.
    struct PlanarProfile {
        std::string body;
        std::vector<TopoDS_Face> faces;
        Eigen::Vector3d normal;  // away from the body
    };
    using SeedTool = std::pair<TopoDS_Shape, std::string>;

    // What the previous compile's search built with this radius on these edges.
    std::optional<::geom::FilletResult> known_fillet(const TopoDS_Shape& body,
                                                     const std::vector<TopoDS_Edge>& edges,
                                                     double radius) const;
    void record_tool(const std::string& fid, const char* role, const TopoDS_Shape& shp);
    std::map<std::string, SheetBase>::iterator sheet_base(const std::string& body,
            std::set<std::string>* history = nullptr);
    std::string current_solid_id();
    static std::string solid_mode(const json& feat, const char* fallback);
    std::string named_body(const json& feat);
    BodyTargets solid_targets(const TopoDS_Shape& tool, const std::string& mode, const json& feat);
    // Single solids of positive volume, as the `outward` of geom::fuse_unify asks for.
    bool outward_solids(const TopoDS_Shape& a, const TopoDS_Shape& b);
    std::string body_ref(const json& feat);
    std::pair<std::string, std::string> live_owner_of(const std::string& gone, bool infer_merge = true);
    std::vector<SeedTool> seed_tool_ops(const json& feat, const char* what);
    void apply_pattern(const std::string& id, const char* what, const std::vector<SeedTool>& seeds,
                       const std::string& tgt_id,
                       const std::function<std::vector<TopoDS_Shape>(const TopoDS_Shape&)>& copies_of);
    std::vector<TopoDS_Face> surf_profile_faces(const json& feat);
    std::string live_surface_id(const json& sel, const char* slot);
    Eigen::Vector3d src_face_normal(const TopoDS_Face& f);
    Eigen::Vector3d resolve_point(const json& ref, const char* slot);
    std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> resolve_axis_ref(const json& ref);
    std::pair<Eigen::Vector3d, Eigen::Vector3d> sketch_line(const json& ref, const SketchResult& sk,
                                                            const char* what);
    std::pair<Eigen::Vector3d, Eigen::Vector3d> turning_axis(const json& feat, const char* what);
    std::optional<chudware::geom::SketchPlane> resolve_plane_ref(const json& ref);
    static bool is_datum_ref(const json& ref);
    const TopoDS_Shape& last_body_shape(const char* what);
    TopoDS_Face resolve_face_sel(const json& sel, const char* slot);
    std::string face_body_id(const json& sel, const std::string& slot);
    PlanarProfile resolve_planar_profile(const json& profile);
    TopoDS_Edge resolve_edge_on(const TopoDS_Shape& body, const json& sel, const char* slot,
                                bool require_single);
    TopoDS_Edge resolve_edge_sel(const json& sel, const char* slot);
    static bool edge_ref(const json& ref);
    static json on_owner_body(const json& ref, const std::string& owner);
    TopoDS_Wire sweep_wire(const json& ref, const char* slot, const gp_Pnt& center);
    TopoDS_Wire surf_sketch_wire(const json& ref, const char* slot, TopoDS_Face* support = nullptr);
    void validate_selector_refs(const json& sel, const char* slot);
    static std::pair<Eigen::Vector3d, Eigen::Vector3d> edge_line_dir(const TopoDS_Edge& edge,
            const char* slot);
    static std::pair<Eigen::Vector3d, Eigen::Vector3d> face_axis(const TopoDS_Face& face,
            const char* slot);
    static std::pair<Eigen::Vector3d, Eigen::Vector3d> curve_point_tangent(const TopoDS_Edge& edge,
            std::optional<double> fraction, std::optional<double> param,
            std::optional<Eigen::Vector3d> near_pt, const char* slot);
    static std::pair<Eigen::Vector3d, Eigen::Vector3d> surface_point_normal(const TopoDS_Face& face,
            const Eigen::Vector3d& near_pt, const char* slot);
    static Eigen::Vector3d shape_shape_point(const TopoDS_Shape& a, const TopoDS_Shape& b,
                                             const char* slot, const char* what);
    chudware::geom::SketchPlane face_plane(const TopoDS_Face& face, const char* slot);
    chudware::geom::SketchPlane plane_of(const json& ref, const char* slot);
    Eigen::Vector3d vertex_point(const json& ref, const char* slot);

    void build_scad(const json& raw, const std::string& id, FeatureStatus& st);
    void build_sketch(const json& feat, const std::string& id, FeatureStatus& st);
    void build_sketch3d(const json& feat, const std::string& id, FeatureStatus& st);
    void build_plane(const json& feat, const std::string& id, FeatureStatus& st);
    void build_axis(const json& feat, const std::string& id, FeatureStatus& st);
    void build_point(const json& feat, const std::string& id, FeatureStatus& st);
    void build_csys(const json& feat, const std::string& id, FeatureStatus& st);
    void build_helix(const json& feat, const std::string& id, FeatureStatus& st);

    void build_loft(const json& feat, const std::string& id, FeatureStatus& st);
    void build_primitive(const json& feat, const std::string& id, const std::string& type,
                         FeatureStatus& st);
    void build_import(const json& feat, const json& raw, const std::string& id, FeatureStatus& st);
    void build_split(const json& feat, const std::string& id, FeatureStatus& st);
    void build_extrude(const json& feat, const std::string& id, FeatureStatus& st, const json& features,
                       std::size_t _fi);
    void build_revolve(const json& feat, const std::string& id, FeatureStatus& st);
    void build_sweep(const json& feat, const std::string& id, FeatureStatus& st);
    void build_rib(const json& feat, const std::string& id, FeatureStatus& st);
    void build_boolean(const json& feat, const std::string& id, FeatureStatus& st);

    void build_fillet_or_chamfer(const json& feat, const std::string& id, const std::string& type,
                                 FeatureStatus& st, const ::geom::OpHistoryScope& history);
    void build_linear_pattern(const json& feat, const std::string& id, FeatureStatus& st);
    void build_circular_pattern(const json& feat, const std::string& id, FeatureStatus& st);
    void build_mirror(const json& feat, const std::string& id, const std::string& type,
                      FeatureStatus& st);
    void build_transform(const json& feat, const std::string& id, const std::string& type,
                         FeatureStatus& st);
    void build_hole(const json& feat, const std::string& id, const std::string& type,
                    FeatureStatus& st);
    void build_bolt_circle(const json& feat, const std::string& id, const std::string& type,
                           FeatureStatus& st);
    void build_shell(const json& feat, const std::string& id, FeatureStatus& st);
    void build_draft(const json& feat, const std::string& id, FeatureStatus& st);
    void build_thread(const json& feat, const std::string& id, FeatureStatus& st);
    void build_text(const json& feat, const std::string& id, FeatureStatus& st);

    void build_refine(const json& feat, const std::string& id, FeatureStatus& st, const json& features,
                      std::size_t _fi, std::size_t n_features, std::size_t active_features);
    void build_heal(const json& feat, const std::string& id, const std::string& type,
                    FeatureStatus& st);

    void build_sm_base_flange(const json& feat, const std::string& id, FeatureStatus& st);
    void build_edge_flange_or_hem(const json& feat, const std::string& id, const std::string& type,
                                  FeatureStatus& st);
    void build_sm_flat_pattern(const std::string& id, FeatureStatus& st);
    void build_weld_member(const json& feat, const std::string& id, FeatureStatus& st);
    void build_weld_end(const json& feat, const std::string& id, const std::string& type,
                        FeatureStatus& st);
    void build_surf_planar(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_extrude(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_revolve(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_sweep(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_loft(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_ruled(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_offset(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surface_patch(const json& feat, const std::string& id, const std::string& type,
                             FeatureStatus& st);
    void build_surf_knit(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_delete_face(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_untrim(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_trim(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_replace_face(const json& feat, const std::string& id, FeatureStatus& st);
    void build_surf_thicken(const json& feat, const std::string& id, FeatureStatus& st);
};

inline uint64_t cc_fnv1a_byte(uint64_t h, char c) {
    return (h ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
}
uint64_t cc_fnv1a(const std::string& s, uint64_t seed = 1469598103934665603ULL);
std::string json_key_list(const json& o);
json normalize_feature(const json& raw);

TopoDS_Wire start_closed_path_at(const TopoDS_Wire& wire, const gp_Pnt& p, double tol);
double num_or_expr(const json& v, const EnvMap& env);
void resolve_near_exprs(json& value, const EnvMap& env);
std::optional<Eigen::Vector3d> opt_vec3(const json& feat, const char* key);
std::optional<Eigen::Vector3d> opt_vec3(const json& feat, const char* key, const EnvMap& env);
Eigen::Vector3d req_vec3(const json& feat, const char* key);
chudware::geom::SketchPlane plane_from_name(const std::string& name);
const TopoDS_Shape& require_solid(const FeatureResultMap& results, const std::string& ref_id,
                                  const char* slot);
const SketchResult& require_sketch(const FeatureResultMap& results, const std::string& ref_id,
                                   const char* slot);
std::string str_field(const json& feat, const char* key, const std::string& dflt);
std::string req_str(const json& feat, const char* key);
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> axis_from_datum(const json& ref);
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> axis_from_explicit(const json& ref);
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> plane_pt_normal_from_datum( const json& ref);
std::string selector_owner_id(const json& sel);
std::string profile_sketch_id(const json& profile);
bool picks_model_face(const json& ref);
std::vector<TopoDS_Face> resolve_profile_faces(const FeatureResultMap& results, const json& feat);

void require_cut_removed_material(const std::string& what, double before_mm3, double after_mm3);
int count_non_manifold_edges(const TopoDS_Shape& shape);
void warn_cut_line_contact(FeatureStatus& st, const std::string& what, const TopoDS_Shape& before,
                           const TopoDS_Shape& after);
void warn_crossing_profile(FeatureStatus& st, const std::vector<TopoDS_Face>& faces,
                           const std::string& sketch);
double metric_hole_diameter(const std::string& designation, bool tapped);
std::optional<Eigen::Vector3d> parse_signed_axis(const json& j);
std::string dress_geometry_rejection(const TopoDS_Shape& shape, bool* timed_out = nullptr,
                                     bool brep_checked = false, const TopoDS_Shape* source = nullptr);

std::vector<std::string> heal_brep_issues(const TopoDS_Shape& shape);
double heal_volume(const TopoDS_Shape& shape);
TopoDS_Shape drop_sliver_voids(const TopoDS_Shape& shape, int& removed, double& removed_mm3);

}  // namespace chudware::doc::document_detail
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
