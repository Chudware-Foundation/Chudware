#pragma once

// Private state shared by the session implementation. The RPC interface is in session.h.
#include "doc/session.h"
#include "doc/assembly.h"
#include "doc/byte_budget.h"
#include "doc/document.h"
#include "doc/formats.h"
#include "doc/geometry_text.h"
#include "doc/past_meshes.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/stepplus.h"
#include "geom/plane.h"
#include "geom/self_check.h"
#include "geom/tessellate.h"
#include "sketch/sketch.h"

#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <NCollection_DataMap.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility push(hidden)
#endif
namespace chudware::doc::session_detail {

using nlohmann::json;

// ----------------------------------------------------------------- session store
// C18 active-sketch interaction state — C++ port of session.py::_SketchState. One
// sketch is "entered" at a time; sketch_enter populates it, solve/drag warm-start
// across it, sketch_exit clears it. Warm solve state is only reused when its
// recorded document revision still matches the current revision.
struct SketchState {
    std::string sketch_fid;
    std::uint64_t session_id = 0;           // identity of transient editor state, not a lock
    long state_revision = -1;               // document revision used by the last solve/drag
    std::optional<chudware::sketch::SolveState> solve_state;  // warm start (nullopt == cold)
    json last_entities = json::object();   // id -> solved coord dict (entity_map form)
    json last_statuses = json::object();   // id -> "under"|"full"|"over"
    std::string last_overall_status;       // "under"|"full"|"over"
    std::vector<double> plane_frame;       // 16 floats, row-major

    // Drag-path solve cache (PERF): the built sketch System + variable layout reused
    // across the mouse-move frames of ONE drag (doc_sketch_drag). Valid only while
    // drag_ctx_revision == the session revision it was built at — every applied op
    // batch (and undo/redo) bumps the revision monotonically, so a stale revision
    // means "rebuild". No extra locking: drag/commit/apply all run under DocLock.
    std::shared_ptr<chudware::sketch::DragContext> drag_ctx;
    long drag_ctx_revision = -1;
};

// The stack owns any spill file. Paths are created by the engine and
// never inferred from keys or values in a user's document.
struct HistoryFile {
    std::filesystem::path path;
    std::size_t size = 0;
    ~HistoryFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct HistoryEntry {
    JsonSnapshot snapshot;
    std::unique_ptr<HistoryFile> file;
};

// Integrity evidence is numeric only; provenance and graph policy are rebuilt each call.
// Compiled TShapes are immutable (see geom/booleans.cpp). Owning these handles prevents
// allocator address reuse while an identity is cached; no BRep is copied/serialized.
struct IntegrityWorldSolidKey {
    TopoDS_Shape shape;
    std::array<double, 12> placement;

    bool operator<(const IntegrityWorldSolidKey& other) const {
        const auto* a = shape.TShape().get();
        const auto* b = other.shape.TShape().get();
        if (a != b) return std::less<const TopoDS_TShape*>{}(a, b);
        if (shape.Orientation() != other.shape.Orientation())
            return shape.Orientation() < other.shape.Orientation();
        return placement < other.placement;
    }
};

struct IntegritySolidMetrics {
    Bnd_Box box;
    double volume = 0.0;
    gp_Pnt centroid;
};

struct IntegrityPairMetrics {
    double distance = 0.0;
    double overlap = 0.0;
    bool approximate = false;  // the overlap was measured along lines
};

struct IntegrityMemo {
    // Hard entry caps bound numeric evidence and retained shape roots. Crossing
    // either cap drops memoization, never solids, candidate pairs, or exact work.
    static constexpr std::size_t max_solids = 16384;
    static constexpr std::size_t max_pairs = 262144;
    std::map<IntegrityWorldSolidKey, std::size_t> indices;
    std::vector<IntegritySolidMetrics> solids;
    std::map<std::pair<std::size_t, std::size_t>, IntegrityPairMetrics> pairs;
};

// The faces of one placed body as measure_resolve_ref compares them with a reference.
struct MeasuredFaces {
    std::vector<TopoInfo> infos;                     // describe_faces order
    std::map<std::string, std::vector<int>> by_sid;  // ordinals, ascending
};

struct MeasuredFacesCache {
    static constexpr std::size_t max_faces = 65536;  // of all bodies together
    std::map<IntegrityWorldSolidKey, MeasuredFaces> bodies;
    std::size_t faces = 0;
    // What a reply says about a measured plane besides the measurement.
    struct Reply {
        json position;  // anchor, polyline
        json selector;
    };
    static constexpr std::size_t max_replies = 64;
    std::map<IntegrityWorldSolidKey, Reply> replies;
};

// Derived data for one solve. Never pin an old B-rep or cache material, density,
// component metadata or the combined mass of a particular selection.
struct Measurements {
    struct Solid {
        GProp_GProps volume;
        bool watertight;
    };
    std::weak_ptr<const CompileResult> part;
    std::weak_ptr<const AssemblyResult> assembly;
    std::map<std::size_t, Solid> solids;  // ordinal after exploding compounds
    json bounds;
    std::vector<Bnd_Box> assembly_body_bounds;  // solved placement, before explode
    int field_index = 0;
    std::optional<aicm::AicmBody> field_mesh;
    QueryCache queries;
    PickCache picks;
    MeasuredFacesCache measured_faces;
    BoreEnds bore_ends;
    // (local shape, its source, "face"|"edge") -> topo id -> the feature of the component's own
    // part that made it, "" when it has none. Finding out looks up the component's file and
    // compiles its part, so the placed copies of one part share the answer. The source is the
    // body's mesh_key, or its index when it has none.
    std::map<std::tuple<const TopoDS_TShape*, std::string, std::string>, std::map<int, std::string>>
        component_owners;
    bool has_thickness = false;
};

// Reuse an already published assembly display while its geometry and view are unchanged.
// Bytes remain owned by the handoff cache, not duplicated in every document session.
struct AssemblyDisplay {
    std::weak_ptr<AssemblyResult> source;
    long revision = -1;
    ::geom::DisplayQuality quality = ::geom::default_display_quality();
    bool exploded = false;
    double factor = 0.0, spacing = 1.0;
    std::string path;
    json bodies;
};

// What the last display wrote for one component. A rigidly placed component keeps its
// local mesh (written once as a prototype and placed per instance); any other keeps the
// byte range of its world-space chunks in asm_display.path, reused while it is unchanged.
struct AssemblyDisplayChunk {
    // The pinned result owns the shape, materials and nested source keys.
    std::size_t body_index;
    gp_Trsf world;
    ::geom::DisplayQuality quality;
    std::size_t offset = 0;
    std::size_t size = 0;
    std::shared_ptr<const aicm::AicmBody> local_mesh;
};

// Retained handles keep TShape identities alive; IsEqual also checks world placement
// and orientation. Topology descriptors and per-plane projections are derived lazily.
struct ExternalProjectionCache {
    std::vector<TopoDS_Shape> shapes;
    json owner_map;
    TopoDS_Shape body;
    std::optional<double> diag;
    std::optional<std::vector<TopoInfo>> faces, edges, vertices;
    TopTools_IndexedMapOfShape edge_map, vertex_map;
    std::map<std::string, json> projections;
    std::map<std::string, std::pair<json, chudware::geom::SketchPlane>> planes;
};

struct InterferenceMemo;  // session_motion.cpp

struct Session {
    // Per-doc mutex. Locked by DocLock::acquire / require_session; never
    // touched while holding g_registry_mtx (pin-then-lock). Non-copyable/non-movable
    // because of the mutex — sessions live behind shared_ptr in g_sessions.
    std::mutex mtx;
    // Only background refreshes and close take this gate. A close can wait
    // for a live result handoff without waiting on an ordinary document edit.
    std::mutex refresh_mtx;
    // Last committed summary stays readable while a long operation owns mtx.
    // Never acquire mtx while holding summary_mtx.
    std::mutex summary_mtx;
    json summary_snapshot;
    void refresh_summary();
    // The summary for a caller that looks at every open document: current, unless an operation
    // owns mtx. The look owns mtx for a moment, and close waits for that on peek_mtx instead of
    // reporting an operation in flight. Never acquire mtx for longer while holding peek_mtx.
    std::mutex peek_mtx;
    json peek_summary(bool& busy);

    std::string doc_id;
    // True only for sessions registered in g_sessions. Scratch/temp sessions
    // (dry-run clones that copy live doc_id) leave this false so ~Session must
    // NEVER wipe the live doc's undo journal.
    bool owns_journal = false;
    json doc;
    long revision = 0;
    long metadata_revision = 0;  // metadata changes do not advance geometry revision
    std::vector<HistoryEntry> undo_stack;  // JSON snapshots (newest at back)
    std::vector<HistoryEntry> redo_stack;
    bool dirty = false;
    std::string path;                                  // current .step+ path (or empty)
    // Copy of `path` guarded by g_path_index_mtx, not `mtx`: open-by-path lookups must
    // not wait for a busy document (a large assembly rebuilding for minutes) just to
    // read where it lives. Write both through set_session_path().
    std::string path_index;
    NativeFileStamp file_stamp;  // last file version opened or published by this session
    // Only freshly minted, never persisted parts can prove there are no unknown
    // persisted consumers of their feature IDs. Embedded/opened parts cannot.
    bool history_private_origin = false;
    // Hash of document.json as read, which may differ from the session after a
    // cold build corrects a legacy fillet. Cache-only writeback must still target
    // those original authored bytes; an explicit save writes the corrected tree.
    std::string source_doc_hash;
    std::optional<json> unverified_source_doc;
    std::string unverified_materialized_hash;
    bool unverified_source_was_dirty = false;
    // Last committed path-backed source published for assembly consumers.
    std::optional<std::string> observed_source_path;
    std::string observed_source_input_path;
    std::string published_source_path;
    long published_source_revision = -1;
    std::shared_ptr<const AssemblyLiveSource> published_source;
    // The compile result published_source->part was copied from (capture_assembly_source).
    std::shared_ptr<const CompileResult> published_part_origin;
    // Recovery-only source snapshots fill gaps until a live source or newer disk
    // version supersedes them; they never enter the global live-source index.
    std::shared_ptr<const AssemblyLiveSources> recovery_sources;
    bool recovery_sources_verified = false;
    // Detached native imports retain source provenance, never a save destination.
    std::string native_source_path;
    // Revisions are monotonic, including undo/revert. Only the three study mutation
    // RPCs increment this counter, so revision > study_revisions means design authoring
    // (or an explicit history operation), not a scratch simulation alone.
    long study_revisions = 0;
    // Project folder that doc_new received (absolute, normalized; empty if unknown). An
    // unsaved assembly resolves relative component sources against it
    // (component_source_base), never against the hostd process cwd.
    std::string project_dir;
    std::string cache_trust = "verified";
    bool cache_verification_pending = false;
    std::string scad_cache_identity;
    json cache_verification = json::object();
    json cache_warnings = json::array();
    json cached_assembly_response;
    std::map<std::string, std::string> extra_entries;  // unknown .step+ entries (verbatim)
    LargeMembers large_entries;  // what persist_build_state leaves beside them, during a save
    // One decoded scan is retained per session for cheap paged mesh reads. The
    // compressed payloads remain in extra_entries, including those needed by undo.
    std::string mesh_ref_cached_sha;
    std::shared_ptr<const MeshData> mesh_ref_cached;
    std::unordered_map<std::string, json> mesh_ref_stats_cache;
    // A scan-only transaction cannot change any assembly component geometry.
    long mesh_ref_only_revision = -1;
    std::map<std::string, JsonSnapshot> checkpoints;  // PM-cancel snapshots: id -> doc JSON
    std::optional<SketchState> active_sketch;          // C18 sketch-edit lifecycle

    // Read-only compile cache (PERF). `compiled` holds the last compile of `doc`, valid only
    // while compiled_rev == revision. Every geometry-changing op bumps revision (or starts a
    // fresh session), and all reads run serialized under the doc lock, so a stale result can
    // never be served. Interactive read paths — viewport picking, "fillet a whole face" edge
    // expansion, owner-map refresh — reuse this instead of recompiling the entire feature tree
    // on every click (measured ~190 ms/click on a modest part before this cache).
    std::shared_ptr<CompileResult> compiled;
    // Display only: a complete earlier solve retained when the current history fails.
    // Exact geometry consumers must use `compiled`, never this stale snapshot.
    std::shared_ptr<const CompileResult> last_good_display;
    json last_good_body_metadata;  // saved swatches belong to the saved mesh, not the failed tree
    long compiled_rev = -1;
    // True when `compiled` was hydrated on open from the display cache of a file without
    // build checkpoints (cache.json + cache.brep + cache.aicm): shapes, statuses, owner map,
    // datums and mesh are exact, but the compile-only side channels (tool_recs,
    // weld_members, sheet_metal_flat) were never persisted. Readers of those channels go
    // through ensure_compiled_full, which compiles once instead of reading empty data.
    bool compiled_partial = false;
    // Interactive sketch editing (doc_apply_ops `sketch_session_id`): the history is compiled
    // only up to the sketch being edited, so an edit costs the sketch rather than every feature
    // after it. That result is a rolled-back view, not the build of the current revision:
    // `compiled` stays stale until the history after the sketch is rebuilt (doc_sketch_exit or
    // any other read), and only the session's own sketch queries read it
    // (sketch_session_compiled). Valid only while sketch_prefix_rev == revision.
    std::shared_ptr<const CompileResult> sketch_prefix;
    std::string sketch_prefix_fid;
    long sketch_prefix_rev = -1;
    // Sampling many faces must not re-describe the entire shape for every selector.
    // Retain only the last shape; revision and exact identity protect rebuilt,
    // transformed, and assembly geometry even when a view rebuild keeps the revision.
    TopoDS_Shape face_info_shape;
    long face_info_revision = -1;
    std::vector<TopoInfo> face_infos;
    double face_info_diag = 0.0;
    // Previous integrity call only, under the same DocLock as compilation. Failed
    // or incomplete calls leave no memo; only valid solids and complete distance +
    // non-destructive Common evidence can be published.
    std::unique_ptr<IntegrityMemo> integrity_memo;
    // Finished self-intersection checks, by solid in its own frame: the parts of an assembly
    // that are the same solid share one, and an edit leaves those of the solids it keeps.
    NCollection_DataMap<TopoDS_Shape, ::geom::SelfCheckResult, TopTools_ShapeMapHasher>
        self_checks;
    std::unique_ptr<Measurements> measurements;
    // Allow the viewer to finish opening recent scalar overlays asynchronously.
    struct FieldPublication {
        std::string key;
        std::size_t bytes = 0;
    };
    std::array<FieldPublication, 4> fields;

    // Incremental-rebuild prefix cache (see CompileCache in document.h). Complements
    // `compiled` above: `compiled` short-circuits WHOLE compiles on an unchanged
    // revision, while this cache makes the compiles that DO run start from the deepest
    // unchanged feature checkpoint instead of feature 1 — editing feature k of N
    // recompiles k..N only. Content-addressed (env+config+feature hashes), so undo/
    // redo/config switches can never be served stale geometry. Accessed only under
    // the per-doc mutex (DocLock).
    std::shared_ptr<chudware::doc::CompileCache> compile_cache = chudware::doc::make_compile_cache();
    // The compile_cache whose checkpoints were rebuilt or verified here. A failed feature makes
    // the session "unverified", but the checkpoints before it stay good for the next edit; a
    // cache put in its place (read from a file) does not match and is not trusted.
    std::weak_ptr<chudware::doc::CompileCache> rebuilt_cache;
    ExternalProjectionCache external_projection_cache;
    // Reuse the previous file's verified cache.ckpt while the document hash
    // and cache stamp are unchanged. Retain its digest, not the full history.
    SavedBuildMember ckpt_memo;
    json ckpt_memo_report;
    uint64_t ckpt_memo_stamp = 0;
    std::string ckpt_memo_doc_hash;
    // doc_save(cache=...): which rebuild caches this part's file carries ("full", "result",
    // "none"). Kept so a later save or build-state write-back does not add them back.
    std::string save_cache_policy = "full";
    // Only the exact live part solve that wrote the file can reuse its two
    // geometry exports. The fingerprints do not pin geometry or exported text.
    std::weak_ptr<const CompileResult> saved_shapes_source;
    SavedBuildMember saved_step;
    SavedBuildMember saved_brep;
    std::string saved_step_bodies;  // assembly: assembly_step_bodies() when saved_step was written

    // C20 — assembly state. asm_result is the last assembly compile; asm_warm seeds the
    // next mate solve; explode_active/explode_factor drive tessellation-time offsets.
    std::shared_ptr<AssemblyResult> asm_result;        // nullptr until first assembly rebuild
    json asm_sources;  // recursive source fingerprints belonging to asm_result / saved display
    std::shared_ptr<const AssemblyLiveSources> asm_source_versions;
    AssemblyDisplay asm_display;
    std::map<std::string, AssemblyDisplayChunk> asm_display_chunks;
    // Pins the result represented by those byte ranges. A reset of display.source
    // explicitly invalidates them even if the same handoff URI is republished.
    std::shared_ptr<AssemblyResult> asm_display_chunks_source;
    chudware::mate::WarmMap asm_warm;
    std::shared_ptr<InterferenceMemo> interference_memo;  // pairs of the last checks
    bool explode_active = false;
    double explode_factor = 1.0;
    double explode_spacing = 1.0;
    // Agent renders (doc_render_png / _view / _contact_sheet / doc_view_metrics) show the full
    // explode view while set; independent of the app's explode toggle above.
    bool render_explode = false;
    // Automatic explode plan for explode_plan_source; recomputed only when the assembly result
    // or the spacing changes. Unused while the doc carries authored explode steps.
    std::weak_ptr<AssemblyResult> explode_plan_source;
    double explode_plan_spacing = 1.0;
    ExplodePlan explode_plan;

    // Display tessellation tier for THIS document's AICM meshes (geom::DisplayQuality).
    // Defaults from CHUDWARE_DISPLAY_QUALITY / Fine so headless renders and the GUI agree.
    // doc_set_display_quality changes it, drops the compile + per-body mesh caches and
    // re-tessellates; it is a VIEW setting, so it never touches `doc` or the revision.
    ::geom::DisplayQuality display_quality = ::geom::default_display_quality();
    // A dry run's scratch copy: only its report is read, so its bodies are not meshed.
    bool report_only = false;
    // Set on a scratch copy, which reads the shapes of the session it was made from.
    std::optional<UnlockedShapeUse> borrowed_shapes;

    bool is_assembly() const {
        return doc.is_object() && doc.value("schema", std::string()) == "aicad.asm/1";
    }

    bool measurements_current() const {
        return measurements && ((compiled && measurements->part.lock() == compiled) ||
                                (asm_result && measurements->assembly.lock() == asm_result));
    }

    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;
};

inline constexpr std::size_t kUndoLimit = 100;

// The build-state members a .step+ carries beside document.json (contracts/stepplus.md §9).
inline constexpr const char* kBuildStateCaches[] = {"cache.json", "cache.aicm", "cache.brep",
                                                   "cache.ckpt", "cache.provenance"};

inline constexpr const char* kMeshRefPrefix = "mesh_references/";

// RAII per-doc (or multi-doc) lock. Lazy: the first require_session / acquire
// call locks the target doc; further docs are multi-locked in doc_id order.
// SEH recovery: force_release_doc_lock drops every mutex this thread holds.
class DocLock {
public:
    struct Held {
        std::string id;
        std::shared_ptr<Session> pin;
    };

    DocLock();
    // Eager single-doc acquire (optional; require_session also works).
    explicit DocLock(const std::string& doc_id) : DocLock() { acquire(doc_id); }

    ~DocLock();
    DocLock(const DocLock&) = delete;
    DocLock& operator=(const DocLock&) = delete;

    // Always take the gate first. std::lock may reverse the order on contention
    // and briefly make a queued refresh look like a foreground edit to close.
    Session* acquire_refresh(const std::string& id);

    // Lock `doc_id` (no-op if already held). Multi-doc: unlocks + relocks all
    // held ids in sorted order so the lock order invariant holds.
    Session& acquire(const std::string& doc_id);

    Session* find_held(const std::string& doc_id);

    void defer_refresh(const std::string& id, json response);

    void defer_source_change(std::string path);

    // Crash recovery: unlock every session mutex this DocLock owns.
    void force_release();

    bool holds_any() const { return !held_.empty(); }
    void append_ids(std::vector<std::string>& ids) const;
    DocLock* previous() const { return prev_; }

private:
    void lock_one(const std::shared_ptr<Session>& pin);
    void release_all();
    void mark_owner();
    void clear_owner_if_idle();

    std::vector<Held> held_;
    std::unique_lock<std::mutex> refresh_gate_;
    std::vector<std::pair<std::string, json>> refreshes_;
    std::vector<std::string> source_changes_;
    DocLock* prev_ = nullptr;
    unsigned long long wait_ns_ = 0;
    std::chrono::steady_clock::time_point hold_t0_;
    const char* method_ = nullptr;
};

// Session store, undo journal and document lifetime
extern std::mutex g_cache_refresh_mtx;
extern std::function<void(const std::string&, const json&)> g_cache_refresh_sink;
void cache_response_fields(Session& s, json& response);
void wipe_undo_journal(const std::string& doc_id);
std::string materialize_history_entry(const HistoryEntry& entry);
bool spill_history_entry(const std::string& doc_id, HistoryEntry& entry);
extern std::mutex g_registry_mtx;
extern std::map<std::string, std::shared_ptr<Session>> g_sessions;
extern std::atomic<std::uint64_t> g_cache_verification_active;
std::string canonical_source_path(const std::string& path);
std::shared_ptr<const AssemblyLiveSources> assembly_sources_for_session(
        const Session& s, std::shared_ptr<const AssemblyLiveSources> current = {});
void update_assembly_dependencies(const Session& s, const json& sources,
                                  const std::string& base_dir);
void remove_assembly_dependencies(const std::string& id);
std::shared_ptr<Session> pin_session(const std::string& doc_id);
extern thread_local DocLock* t_current_doc_lock;
extern std::atomic<unsigned long long> g_ckpt_seq;
// The id of a newly opened document, made from its name.
std::string new_doc_id(const json& document, const std::string& path = {});
Session& require_session(const std::string& doc_id);
json blank_part(const std::string& doc_id, const std::string& name);
std::string unique_doc_name(const std::string& requested);
json mesh_ref_entries(const Session& s);
const MeshData& mesh_ref_payload(Session& s, const json& ref);
json mesh_ref_add_locked(Session& s, const json& args);
bool doc_close_with_path_lock(const std::string& doc_id, long expected_revision = -1,
                              long expected_metadata_revision = -1);
// Caller holds the registry mutex.
bool history_registered_consumer_locked(const std::string& source_id);
int dep_notify_unlocked(const std::string& source_doc_id, long new_revision);

// Feature edits and shared references
void resolve_placeholders_deep(json& v, const json& id_map);
json* find_feature(json& doc, const std::string& id);
void bind_assembly_reference_frames(json& doc);
const json* find_feature_c(const json& doc, const std::string& id);

// Compilation, history and transactional updates
json env_from_doc(const json& doc);
bool inc_rebuild_enabled();
bool has_scad_feature(const json& doc);
bool apply_fillet_results(json& doc, const std::vector<FeatureStatus>& statuses,
                          bool& literal_changed, std::string& error);
bool has_fillet_result_work(const json& doc, const CompileResult& r);
CompileResult compile_session(Session& s, bool restoring_cache = false);
const CompileResult& ensure_compiled(Session& s);
const CompileResult& ensure_compiled_full(Session& s);
std::size_t history_position(const json& doc, const std::string& fid);
const CompileResult& sketch_session_compiled(Session& s, const std::string& sketch_fid);
const CompileResult& displayed_compiled(Session& s);
json warm_and_respond(Session& s, CompileResult r, const json& id_map, bool with_tess,
                      bool restoring_cache = false, bool with_exact = true,
                      bool with_tree = true);
std::string retain_recent_publications(const std::string& doc_id, long revision,
                                       std::string uri);
std::string publish_doc_aicm(const std::string& doc_id, long revision,
                             std::shared_ptr<const std::vector<uint8_t>> bytes);
std::string publish_doc_aicm(const std::string& doc_id, long revision,
                             const uint8_t* data, std::size_t size);
void fill_exact_bounds(const std::vector<TopoDS_Shape>& shapes,
                       std::vector<Bnd_Box>& boxes, int body_id = 0);
// Whether a reply already ran BRepCheck on this body of `r` and found it valid.
bool checked_valid(const CompileResult& r, const TopoDS_Shape& shape);
const json& exact_geometry_stats(const CompileResult& r,
                                 std::initializer_list<const CompileResult*> earlier = {});
json ops_response(Session& s, const CompileResult& r, const json& id_map, bool with_tess,
                  const CompileResult* display_result = nullptr, bool with_exact = true,
                  bool with_tree = true);
// Refuses a part with `bytes` of geometry text when no file could hold it, before anyone works on it.
void require_savable_geometry(std::size_t bytes);
// The document as the caller of this thread's request wants it in the reply (doc_reply_geometry_text).
json reply_tree(const json& doc);
void push_undo_document(Session& s, const json& pre_edit_doc);
void push_undo(Session& s);
const JsonSnapshot* newest_snapshot(const Session& s);
std::string config_active_name(const json& doc);
json rollback_suffix(const json& doc);
std::string rollback_save_warning(const json& rollback);
void report_auto_rollback(json& response, json auto_rollback);
json apply_ops_locked(Session& s, long base_revision, const json& input_ops, bool coalesce,
                      bool with_tess = true, bool reject_unknown = false,
                      std::uint64_t sketch_session = 0, bool with_exact = true,
                      const std::string& preview_through = std::string(), bool with_tree = true,
                      json* spent_ops = nullptr);
Session& new_part_session_locked(const std::string& name);
bool is_mesh_ref_member(const std::string& name);
void prune_mesh_ref_payloads(Session& s);

// Assembly updates and display
std::string component_source_base(const Session& s);
json rebase_assembly_fingerprints(json sources, const std::string& old_base,
                                  const std::string& new_base, bool persisted);
void drop_build_entries(Session& s) noexcept;
void discard_assembly_replay(Session& s);
void rebuild_assembly(Session& s);
void ensure_assembly_current(Session& s, bool force = false);
bool component_is_mated(const json& doc, const std::string& cid);
bool component_is_fixed(const json& doc, const std::string& cid);
json transport_carried_poses(Session& s, const json& after, const json& ops);
void invalidate_warm_for_authored_poses(Session& s, const json& doc_after, const json& ops);
ExplodePlan session_explode_plan(Session& s, bool* automatic = nullptr);
// Filtered views and the full display must mesh nested children at the same deflections.
std::shared_ptr<const aicm::AicmBody> assembly_local_mesh(
    const AsmBodyOut& body, ::geom::DisplayQuality quality);
std::pair<std::string, json> write_aicm_assembly(Session& s,
                                                 std::string* blob_out = nullptr);
int angle_drive_dof(const json& doc);
json ops_response_assembly(Session& s, const json& id_map, bool with_tess = true,
                           std::string* aicm_blob_out = nullptr, bool with_tree = true);

// Import, export and persistence
void seed_cached_scratch(Session& scratch, const Session& live);
std::vector<TopoDS_Shape> gather_export_shapes(Session& s, json* components = nullptr,
                                                bool refresh = true,
                                                std::vector<std::string>* body_names = nullptr);
json write_back_build_state(Session& s, const std::string& path,
                            const NativeFileStamp& stamp, const std::string& source_hash,
                            const std::string& miss_reason, int features_executed,
                            bool checks_only = false);
void schedule_cache_verification(Session& live);

// View rendering and thickness studies
void release_thickness_studies(const std::string& doc_id);
void release_placed_meshes(const std::string& doc_id);

}  // namespace chudware::doc::session_detail
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
