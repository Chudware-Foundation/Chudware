// Assembly updates and display. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_analysis_internal.h"

#include "doc/asm_disk_cache.h"
#include "doc/drawing_session.h"
#include "geom/aicm.h"
#include "geom/dress.h"
#include "mate/mate.h"
#include "util/aicm_handoff.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <Bnd_Box.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace {
thread_local std::map<std::string, long>* t_checked_once = nullptr;
}
AssemblyCheckedOnce::AssemblyCheckedOnce() : previous_(t_checked_once) { t_checked_once = &checked_; }
AssemblyCheckedOnce::~AssemblyCheckedOnce() { t_checked_once = previous_; }
std::map<std::string, long>* AssemblyCheckedOnce::current() { return t_checked_once; }

namespace session_detail {

namespace {
// Local-frame assembly meshes, shared by every open assembly (see write_aicm_assembly).
struct AsmTessEntry {
    TopoDS_Shape shape;  // pins the TShape while the pointer key lives (ABA)
    std::shared_future<std::shared_ptr<const aicm::AicmBody>> body;
    std::uint64_t last_used;
    bool in_flight;
};
// WHY: lookup-or-install-placeholder happens under ONE s_asm_tess_mtx acquisition
// (no unlock/relock gap) so two threads racing the SAME uncached TShape key
// can never both miss and both pay for a duplicate tessellate_body pass — the loser
// waits on the winner's shared_future instead of redoing the (expensive) mesh work.
// Keyed by (TShape, display quality): the same component meshed at a different
// display tier is a DIFFERENT mesh, so quality is part of the key rather than a
// reason to flush the cache.
using AsmTessKey = std::pair<const void*, int>;
std::mutex s_asm_tess_mtx;
std::map<AsmTessKey, AsmTessEntry> s_asm_tess_cache;
std::uint64_t s_asm_tess_clock = 0;  // protected by s_asm_tess_mtx

// Caller holds s_asm_tess_mtx. Never discard a placeholder while another
// thread may be waiting for its shared future. Displayed assemblies pin
// their own local meshes independently of this bounded shared LRU.
void trim_asm_tess_cache(std::size_t budget = idle_component_cache_budget()) {
    constexpr std::size_t kAsmTessCacheLimit = 128;
    for (auto it = s_asm_tess_cache.begin(); it != s_asm_tess_cache.end();) {
        if (it->second.in_flight) { ++it; continue; }
        const void* tshape = it->first.first;
        const auto first = s_asm_tess_cache.lower_bound({tshape, std::numeric_limits<int>::min()});
        const auto last = s_asm_tess_cache.upper_bound({tshape, std::numeric_limits<int>::max()});
        const auto pins = std::distance(first, last);
        if (it->second.shape.TShape()->GetRefCount() <= pins)
            it = s_asm_tess_cache.erase(it);
        else
            ++it;
    }
    for (;;) {
        std::size_t idle_bytes = 0;  // meshes no displayed assembly holds
        auto oldest = s_asm_tess_cache.end(), oldest_idle = s_asm_tess_cache.end();
        for (auto it = s_asm_tess_cache.begin(); it != s_asm_tess_cache.end(); ++it) {
            if (it->second.in_flight) continue;
            auto older = [&](auto than) {
                return than == s_asm_tess_cache.end() ||
                       it->second.last_used < than->second.last_used;
            };
            if (older(oldest)) oldest = it;
            const auto& mesh = it->second.body.get();
            if (mesh.use_count() != 1) continue;
            idle_bytes += mesh_buffer_bytes(*mesh);
            if (older(oldest_idle)) oldest_idle = it;
        }
        if (s_asm_tess_cache.size() > kAsmTessCacheLimit && oldest != s_asm_tess_cache.end())
            s_asm_tess_cache.erase(oldest);
        else if (idle_bytes > budget && oldest_idle != s_asm_tess_cache.end())
            s_asm_tess_cache.erase(oldest_idle);
        else
            return;
    }
}
}  // namespace

// ----------------------------------------------------------------- assembly rebuild
// The folder a relative component `source.path` is relative to. A document with a file
// uses that file's folder (the saved convention, contracts/doc_ops.md). An unsaved
// document uses the project folder doc_new received. Never the process cwd: hostd's cwd
// has no relation to the user's project (2026-10-10: `parts/redesign/claw_base.step+`,
// copied from a saved assembly into a new one, opened as $HOME/parts/...).
// Empty when the document has neither; compile_assembly then refuses relative sources.
std::string component_source_base(const Session& s) {
    if (!s.path.empty())
        return native_policy::path_utf8(std::filesystem::absolute(std::filesystem::u8path(s.path))
                                           .parent_path().lexically_normal());
    return s.project_dir;
}

// Preserve the identities actually used by a compile when saving into a new
// directory; reading fresh disk fingerprints could certify a concurrent edit.
json rebase_assembly_fingerprints(json sources, const std::string& old_base,
                                  const std::string& new_base, bool persisted) {
    if (!sources.is_array()) return sources;
    const auto old_root = old_base.empty() ? std::filesystem::path()
        : std::filesystem::absolute(std::filesystem::u8path(old_base)).lexically_normal();
    const auto root = new_base.empty() ? std::filesystem::path()
        : std::filesystem::absolute(std::filesystem::u8path(new_base)).lexically_normal();
    for (auto& row : sources) {
        if (persisted) row.erase("live_unsaved");
        const std::string path = row.value("path", std::string());
        if (path.empty()) continue;
        const auto absolute = std::filesystem::absolute(
            old_root / std::filesystem::u8path(path)).lexically_normal();
        row["path"] = asm_fingerprint_path(absolute, root);
    }
    return sources;
}

// Does the stored 16-float row-major `transform` equal the solved one within `eps`? The
// solver judges its positional (mm) and direction (dimensionless) residual rows against
// the same threshold, so every entry is compared against it. A missing or malformed
// stored transform never matches: writing one is a document change.
static bool solved_pose_matches(const json& stored, const std::vector<double>& solved,
                                double eps) {
    if (!stored.is_array() || stored.size() != 16 || solved.size() != 16) return false;
    for (std::size_t i = 0; i < 16; ++i) {
        if (!stored[i].is_number()) return false;
        if (std::abs(stored[i].get<double>() - solved[i]) > eps) return false;
    }
    return true;
}

// Did this compile place different component geometry than the result it replaces?
// Component loads are cached per source stamp with one stable compound TShape, so an
// unchanged source yields the identical TShape. No prior result means nobody has been
// served geometry this compile could contradict.
static bool assembly_geometry_changed(const AssemblyResult* prior, const AssemblyResult& next) {
    if (!prior) return false;
    if (prior->bodies.size() != next.bodies.size()) return true;
    for (std::size_t i = 0; i < next.bodies.size(); ++i) {
        const AsmBodyOut& a = prior->bodies[i];
        const AsmBodyOut& b = next.bodies[i];
        if (a.component_id != b.component_id || a.name != b.name ||
            !a.shape_local.IsPartner(b.shape_local) || a.color != b.color ||
            a.metallic != b.metallic || a.roughness != b.roughness ||
            a.body_material_keys != b.body_material_keys ||
            a.appearance_regions.size() != b.appearance_regions.size()) return true;
        for (std::size_t j = 0; j < a.appearance_regions.size(); ++j) {
            const auto& x = a.appearance_regions[j];
            const auto& y = b.appearance_regions[j];
            if (x.first_face != y.first_face || x.face_count != y.face_count ||
                !std::equal(std::begin(x.color), std::end(x.color), std::begin(y.color)) ||
                x.metallic != y.metallic || x.roughness != y.roughness) return true;
        }
    }
    return false;
}

// Also used during stack unwinding. Erase by iterator so cleanup never
// allocates temporary string keys, even when a save ran out of memory.
void drop_build_entries(Session& s) noexcept {
    s.large_entries.clear();
    for (auto it = s.extra_entries.begin(); it != s.extra_entries.end();) {
        const auto last = std::end(kBuildStateCaches);
        if (it->first == "geometry.step" ||
            std::find(std::begin(kBuildStateCaches), last, it->first) != last)
            it = s.extra_entries.erase(it);
        else
            ++it;
    }
}

// Once live geometry replaces a replayed display, the next save builds
// its own cache. Retaining the old archive would keep a full, stale mesh
// per open assembly even after its publication has been retired.
void discard_assembly_replay(Session& s) {
    s.cached_assembly_response = json();
    drop_build_entries(s);
}

// Solve mates, persist solved transforms, and cache the assembly result.
void rebuild_assembly(Session& s) {
    AssemblySourceScope source_scope(assembly_sources_for_session(s));
    const std::string base_dir = component_source_base(s);
    json sources = asm_live_component_fingerprints(s.doc, base_dir);
    std::optional<chudware::mate::WarmMap> warm;
    if (!s.asm_warm.empty()) warm = s.asm_warm;
    bind_assembly_reference_frames(s.doc);
    AssemblyResult ares = compile_assembly(s.doc, base_dir, warm);
    // Persist solved transforms back into the document (matched by component id).
    if (s.doc.contains("components") && s.doc["components"].is_array())
        for (json& comp : s.doc["components"]) {
            const std::string cid = comp.value("id", std::string());
            auto it = ares.transforms.find(cid);
            if (it != ares.transforms.end()) comp["transform"] = it->second;
        }
    s.asm_warm = ares.warm;
    s.asm_result = std::make_shared<AssemblyResult>(std::move(ares));
    s.asm_sources = std::move(sources);
    s.asm_source_versions = AssemblySourceScope::current();
    update_assembly_dependencies(s, s.asm_sources, base_dir);
    discard_assembly_replay(s);
    // A source can change after this compile froze its snapshots but before
    // its dependency paths were registered (notably on first open). After
    // registration, close that race by queueing another pass if needed.
    if (s.owns_journal && t_current_doc_lock &&
        t_current_doc_lock->find_held(s.doc_id) == &s) {
        const auto latest = assembly_sources_for_session(s, assembly_live_sources());
        if (latest != AssemblySourceScope::current()) {
            AssemblySourceScope latest_scope(latest);
            if (!asm_live_fingerprints_match(s.doc, base_dir, s.asm_sources))
                for (const auto& row : s.asm_sources) {
                    auto path = std::filesystem::u8path(row.value("path", std::string()));
                    if (path.empty()) continue;
                    if (path.is_relative()) path = std::filesystem::u8path(base_dir) / path;
                    t_current_doc_lock->defer_source_change(canonical_source_path(native_policy::path_utf8(path)));
                }
        }
    }
}

void ensure_assembly_current(Session& s, bool force) {
    std::map<std::string, long>* const checked = AssemblyCheckedOnce::current();
    if (checked && !force && s.asm_result) {
        const auto it = checked->find(s.doc_id);
        if (it != checked->end() && it->second == s.revision) return;
    }
    AssemblySourceScope source_scope(assembly_sources_for_session(s));
    const bool sources_match =
        asm_live_fingerprints_match(s.doc, component_source_base(s), s.asm_sources);
    if (!force && s.asm_result && sources_match) {
        if (checked) (*checked)[s.doc_id] = s.revision;
        return;
    }

    const auto prior = s.asm_result;
    const bool had_cached_display = !s.cached_assembly_response.empty();
    const json before = s.doc;
    rebuild_assembly(s);

    // Loading an unchanged persisted display, or compiling for the first time,
    // is hydration, not a new edit.
    if (!prior && (!had_cached_display || sources_match)) return;
    const double eps = std::max(s.asm_result->tolerance, 1e-9);
    bool moved = false;
    if (before.contains("components") && before["components"].is_array()) {
        for (const json& comp : before["components"]) {
            auto it = s.asm_result->transforms.find(comp.value("id", std::string()));
            if (it == s.asm_result->transforms.end()) continue;
            const auto stored = comp.find("transform");
            if (stored == comp.end() || !solved_pose_matches(*stored, it->second, eps)) {
                moved = true;
                break;
            }
        }
    }
    // Do not turn solver roundoff into an authored change on a no-op refresh.
    if (!moved && before.contains("components") && s.doc.contains("components")) {
        for (json& comp : s.doc["components"])
            for (const json& old : before["components"])
                if (old.value("id", std::string()) == comp.value("id", std::string())) {
                    if (old.contains("transform")) comp["transform"] = old["transform"];
                    else comp.erase("transform");
                    break;
                }
    }
    const bool changed = moved || s.doc != before ||
        (!sources_match && assembly_geometry_changed(prior.get(), *s.asm_result)) ||
        (!prior && had_cached_display && !sources_match);
    if (!changed) return;
    push_undo_document(s, before);
    ++s.revision;
    s.dirty = true;

    // Some refresh-producing reads return no revision at all. Queue a full
    // snapshot for the daemon after the document lock is released.
    if (t_current_doc_lock && t_current_doc_lock->find_held(s.doc_id) == &s) {
        bool has_sink;
        { std::lock_guard<std::mutex> lock(g_cache_refresh_mtx); has_sink = bool(g_cache_refresh_sink); }
        if (has_sink) {
            json response = ops_response_assembly(s, json::object(), true, nullptr);
            response["_refresh_kind"] = "assembly_source_refresh";
            t_current_doc_lock->defer_refresh(s.doc_id, std::move(response));
        }
    }
}

// Is `cid` bound by any mate the solve will actually see? Mirrors compile_assembly's
// enumeration: non-suppressed mates only, and only the first two refs (the solver reads
// no more than two per mate).
bool component_is_mated(const json& doc, const std::string& cid) {
    if (!doc.contains("mates") || !doc["mates"].is_array()) return false;
    for (const json& mate : doc["mates"]) {
        if (!mate.is_object() || mate.value("suppressed", false)) continue;
        if (!mate.contains("refs") || !mate["refs"].is_array()) continue;
        const json& refs = mate["refs"];
        for (std::size_t i = 0; i < refs.size() && i < 2; ++i)
            if (refs[i].is_object() && refs[i].value("component", std::string()) == cid)
                return true;
    }
    return false;
}

bool component_is_fixed(const json& doc, const std::string& cid) {
    if (!doc.contains("components") || !doc["components"].is_array()) return false;
    for (const json& c : doc["components"])
        if (c.is_object() && c.value("id", std::string()) == cid) return c.value("fixed", false);
    return false;
}

// A grounded component's authored motion carries each floating mate island attached
// only to it. Transport the WARM POSES, not constraints: a wheel keeps its free spin
// and axial station while its hub steers, and the solver still checks every mate.
// Islands spanning multiple anchors are linkages, not rigidly carried children.
json transport_carried_poses(Session& s, const json& after, const json& ops) {
    json carried = json::object();
    if (!s.is_assembly() || s.asm_warm.empty()) return carried;
    std::map<std::string, Eigen::Matrix4d> anchors;
    auto matrix = [](const json& c) {
        Eigen::Matrix4d m = Eigen::Matrix4d::Identity();
        if (c.contains("transform") && c["transform"].is_array() &&
            c["transform"].size() == 16)
            for (int r = 0; r < 4; ++r)
                for (int k = 0; k < 4; ++k) m(r, k) = c["transform"][r * 4 + k];
        return m;
    };
    for (const json& op : ops) {
        if (op.value("op", std::string()) != "asm_edit_component" ||
            !op.contains("transform")) continue;
        const std::string id = op.value("id", std::string());
        if (!component_is_fixed(after, id)) continue;
        for (const json& old : s.doc["components"])
            if (old.value("id", std::string()) == id)
                for (const json& now : after["components"])
                    if (now.value("id", std::string()) == id)
                        anchors[id] = matrix(now) * matrix(old).inverse();
    }
    if (anchors.empty()) return carried;
    std::map<std::string, std::set<std::string>> graph;
    for (const json& m : after.value("mates", json::array())) {
        if (m.value("suppressed", false)) continue;
        std::vector<std::string> refs;
        for (const json& ref : m.value("refs", json::array()))
            refs.push_back(ref.value("component", std::string()));
        for (const auto& a : refs)
            for (const auto& b : refs)
                if (a != b) graph[a].insert(b);
    }
    std::set<std::string> seen;
    for (const json& c : after["components"]) {
        const std::string id = c.value("id", std::string());
        if (c.value("suppressed", false) || c.value("fixed", false) || seen.count(id))
            continue;
        std::vector<std::string> island{id};
        std::set<std::string> boundary;
        seen.insert(id);
        for (size_t i = 0; i < island.size(); ++i)
            for (const auto& other : graph[island[i]]) {
                if (component_is_fixed(after, other)) boundary.insert(other);
                else if (seen.insert(other).second) island.push_back(other);
            }
        if (boundary.size() != 1 || !anchors.count(*boundary.begin())) continue;
        const auto& owner = *boundary.begin();
        const Eigen::Matrix4d& delta = anchors.at(owner);
        for (const auto& child : island) {
            auto it = s.asm_warm.find(child);
            if (it == s.asm_warm.end()) continue;
            auto& [t, w] = it->second;
            t = delta.topLeftCorner<3, 3>() * t + delta.topRightCorner<3, 1>();
            w = chudware::mate::mat_to_rotvec(
                delta.topLeftCorner<3, 3>() * chudware::mate::rodrigues(w));
            carried[child] = owner;
        }
    }
    return carried;
}

// An `asm_edit_component` that writes `transform` (or promotes the component to `fixed`)
// AUTHORS the pose. Free unmated components read their seed from the document
// after invalidation; fixed components always use their authored transform.
//
// The erase is deliberately NARROW: only a component whose pose it actually owns —
// `fixed`, or referenced by no non-suppressed mate. A mated, unfixed component KEEPS its
// warm seed: its transform is only a solver seed, and re-seeding the mate solve from an
// authored (off-solution) pose is not a no-op in practice — it lands the Newton iteration
// in a different, tilted minimum instead of snapping back to the previous solution. The
// authored edit is therefore an engine-level no-op there, which matches the tool layer
// (Python refuses it with `component_is_mated`).
//
// `doc_after` is the post-batch candidate document, so `fixed` and mate membership are
// read as the imminent rebuild will see them (a mate added in this same batch counts).
void invalidate_warm_for_authored_poses(Session& s, const json& doc_after, const json& ops) {
    if (s.asm_warm.empty() || !ops.is_array()) return;
    for (const json& op : ops) {
        if (!op.is_object() || op.value("op", std::string()) != "asm_edit_component") continue;
        const bool authored = (op.contains("transform") && !op["transform"].is_null()) ||
                              (op.contains("fixed") && op["fixed"] == true);
        if (!authored) continue;
        const std::string kid = op.value("id", std::string());
        if (kid.empty()) continue;
        const bool fixed = (op.contains("fixed") && op["fixed"] == true) ||
                           component_is_fixed(doc_after, kid);
        if (!fixed && component_is_mated(doc_after, kid)) continue;  // solver owns the pose
        s.asm_warm.erase(kid);
    }
}

static bool assembly_display_chunk_matches(const Session& s, const AssemblyDisplayChunk& cached,
                                           const AsmBodyOut& body, const gp_Trsf& world) {
    const AsmBodyOut& old = s.asm_display_chunks_source->bodies.at(cached.body_index);
    if (cached.quality != s.display_quality || old.body_id != body.body_id ||
        old.name != body.name || !old.shape_local.IsEqual(body.shape_local) ||
        old.color != body.color || old.metallic != body.metallic ||
        old.roughness != body.roughness ||
        old.appearance_regions.size() != body.appearance_regions.size()) return false;
    for (int row = 1; row <= 3; ++row)
        for (int col = 1; col <= 4; ++col)
            if (cached.world.Value(row, col) != world.Value(row, col)) return false;
    for (std::size_t i = 0; i < body.appearance_regions.size(); ++i) {
        const auto& a = old.appearance_regions[i];
        const auto& b = body.appearance_regions[i];
        if (a.first_face != b.first_face || a.face_count != b.face_count ||
            !std::equal(std::begin(a.color), std::end(a.color), std::begin(b.color)) ||
            a.metallic != b.metallic || a.roughness != b.roughness) return false;
    }
    return true;
}

// How this assembly comes apart: the doc's authored steps when it has any, else the
// automatic plan (cached per assembly result: it depends only on the solved geometry).
ExplodePlan session_explode_plan(Session& s, bool* automatic) {
    const auto steps = s.doc.find("explode");
    const bool authored = steps != s.doc.end() && steps->is_array() && !steps->empty();
    if (automatic) *automatic = !authored;
    if (authored) return authored_explode_plan(s.doc);
    if (!s.asm_result) return {};
    if (s.explode_plan_source.lock() != s.asm_result || s.explode_plan_spacing != s.explode_spacing) {
        s.explode_plan = auto_explode_plan(*s.asm_result, s.explode_spacing, [&](const AsmBodyOut& body) {
            return assembly_local_mesh(body, s.display_quality);
        });
        s.explode_plan_source = s.asm_result;
        s.explode_plan_spacing = s.explode_spacing;
    }
    return s.explode_plan;
}

// The explode offsets the display applies right now (empty while collapsed).
static std::map<std::string, Eigen::Vector3d> session_explode_offsets(Session& s) {
    if (!s.explode_active || s.explode_factor <= 0.0) return {};
    return session_explode_plan(s).offsets(s.explode_factor);
}

// A mate solve can replace the result object without moving any component.
// Reuse the whole packet only when every chunk would be copied unchanged,
// in the same order. An exploded view also depends on its computed offsets.
static bool assembly_display_matches(const Session& s) {
    const auto& display = s.asm_display;
    if (!s.asm_result || display.revision != s.revision || display.quality != s.display_quality ||
        display.exploded != s.explode_active ||
        (s.explode_active && (display.factor != s.explode_factor || display.spacing != s.explode_spacing)))
        return false;
    const auto previous = display.source.lock();
    if (previous == s.asm_result) return true;
    const auto& bodies = s.asm_result->bodies;
    if (!previous || s.explode_active || previous != s.asm_display_chunks_source ||
        previous->bodies.size() != bodies.size() || bodies.size() != s.asm_display_chunks.size())
        return false;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& body = bodies[i];
        if (body.component_id != previous->bodies[i].component_id) return false;
        const auto chunk = s.asm_display_chunks.find(body.component_id);
        if (chunk == s.asm_display_chunks.end()) return false;
        const auto world = placed_world_trsf(body, std::nullopt) *
                           body.shape_local.Location().Transformation();
        if (!assembly_display_chunk_matches(s, chunk->second, body, world)) return false;
    }
    return true;
}

// A mesh of `shape` at identity: the shared single-flight memory entry for its TShape,
// else the persistent store under `mesh_key` (a content identity; "" skips it), else
// `build()`, which fills both. Safe to call from several threads at once.
static std::shared_ptr<const aicm::AicmBody> mesh_cached(
    const TopoDS_Shape& shape, ::geom::DisplayQuality quality, const std::string& mesh_key,
    const std::function<aicm::AicmBody()>& build) {
    const int qkey = static_cast<int>(quality);
    const AsmTessKey key{shape.TShape().get(), qkey};
    std::shared_future<std::shared_ptr<const aicm::AicmBody>> fut;
    std::shared_ptr<std::promise<std::shared_ptr<const aicm::AicmBody>>> mine;
    {
        std::lock_guard<std::mutex> lk(s_asm_tess_mtx);
        auto it = s_asm_tess_cache.find(key);
        if (it != s_asm_tess_cache.end()) {
            fut = it->second.body;
            it->second.last_used = ++s_asm_tess_clock;
        } else {
            mine = std::make_shared<std::promise<std::shared_ptr<const aicm::AicmBody>>>();
            fut = mine->get_future().share();
            s_asm_tess_cache.emplace(key, AsmTessEntry{
                shape, fut, ++s_asm_tess_clock, true});
            trim_asm_tess_cache();
        }
    }
    if (mine) {
        try {
            const std::string disk_key = mesh_key.empty() ? std::string()
                : mesh_key + "|quality=" + std::to_string(qkey) + "|orientation=" +
                      std::to_string(static_cast<int>(shape.Orientation()));
            std::shared_ptr<const aicm::AicmBody> mesh;
            {
                std::string stored;
                aicm::AicmBody decoded;
                if (!disk_key.empty() && asm_disk_cache::get("mesh", disk_key, stored) &&
                    asm_disk_cache::decode_body(stored, decoded))
                    mesh = std::make_shared<const aicm::AicmBody>(std::move(decoded));
            }
            if (!mesh) {
                mesh = std::make_shared<const aicm::AicmBody>(build());
                if (!disk_key.empty())
                    asm_disk_cache::put("mesh", disk_key, asm_disk_cache::encode_body(*mesh));
            }
            mine->set_value(std::move(mesh));
            {
                std::lock_guard<std::mutex> lk(s_asm_tess_mtx);
                auto it = s_asm_tess_cache.find(key);
                if (it != s_asm_tess_cache.end()) it->second.in_flight = false;
                trim_asm_tess_cache();
            }
        } catch (...) {
            mine->set_exception(std::current_exception());
            // A failed tessellation is not cached; the next caller retries.
            std::lock_guard<std::mutex> lk(s_asm_tess_mtx);
            s_asm_tess_cache.erase(key);
            trim_asm_tess_cache();
        }
    }
    return fut.get();  // rethrows for every waiter
}

// Tessellate at identity so every placement can reuse the mesh. Component bodies come
// from the process-wide load cache, shared with every open assembly (each meshing at
// its own display quality on its own threads) and with anything that reads them; mesh
// a copy (mesh kept, so faces already meshed as requested are not redone) instead of
// rewriting their triangulation and edge polygons in place.
static aicm::AicmBody tessellate_local(const TopoDS_Shape& shape, const float color[3],
                                        ::geom::DisplayQuality quality) {
    const TopoDS_Shape local_shape = BRepBuilderAPI_Copy(
        shape.Located(TopLoc_Location()), Standard_False, Standard_True).Shape();
    const ::geom::DisplayDeflections d =
        ::geom::display_deflections(quality, local_shape);
    return ::geom::tessellate_body(local_shape, 0, std::string(), color, d.lin, d.ang);
}

static std::shared_ptr<const aicm::AicmBody> mesh_leaf(
    const TopoDS_Shape& shape, const std::string& key, const float color[3],
    ::geom::DisplayQuality quality) {
    return mesh_cached(shape, quality, key, [&] { return tessellate_local(shape, color, quality); });
}

// A nested sub-assembly's compound children, when each has its own content identity
// and a rigid placement: those are meshed (and cached) one body at a time, so editing
// one part re-meshes that part, not the whole sub-assembly.
static std::vector<TopoDS_Shape> mesh_children(const AsmBodyOut& body) {
    std::vector<TopoDS_Shape> children;
    if (body.body_mesh_keys.size() < 2 || body.shape_local.ShapeType() != TopAbs_COMPOUND)
        return children;
    for (TopoDS_Iterator it(body.shape_local); it.More(); it.Next()) {
        const gp_Trsf t = it.Value().Location().Transformation();
        if (std::abs(t.ScaleFactor() - 1.0) >= 1e-12 || t.IsNegative()) return decltype(children){};
        children.push_back(it.Value());
    }
    if (children.size() != body.body_mesh_keys.size()) children.clear();
    return children;
}

// One component's mesh at identity.
std::shared_ptr<const aicm::AicmBody> assembly_local_mesh(
    const AsmBodyOut& body, ::geom::DisplayQuality quality) {
    const float color[3] = {body.color[0], body.color[1], body.color[2]};
    const std::vector<TopoDS_Shape> children = mesh_children(body);
    if (children.empty())
        return mesh_leaf(body.shape_local, body.mesh_key, color, quality);
    // Concatenating per-body meshes reproduces tessellate_body's face/edge/vertex
    // numbering exactly when no placed sub-shape is shared between bodies (the
    // compound's index maps are then the bodies' maps in order). Shared topology
    // shows as fewer compound faces/edges/vertices: mesh the compound whole then.
    return mesh_cached(body.shape_local, quality, std::string(), [&]() -> aicm::AicmBody {
        aicm::AicmBody out;
        std::copy(color, color + 3, out.color);
        for (std::size_t i = 0; i < children.size(); ++i) {
            const TopoDS_Shape& child = children[i];
            aicm::AicmBody part = *mesh_leaf(child, body.body_mesh_keys[i], color, quality);
            const gp_Trsf t = child.Location().Transformation();
            if (t.Form() != gp_Identity) ::geom::transform_body_rigid(part, t);
            const auto face_base = static_cast<uint32_t>(out.faces.size());
            const auto edge_base = static_cast<uint32_t>(out.edges.size());
            const auto vert_base = static_cast<uint32_t>(out.verts.size());
            const uint32_t tri_base = out.n_tris(), node_base = out.n_verts();
            const uint32_t pt_base = out.total_edge_pts();
            out.pos.insert_end(part.pos.cbegin(), part.pos.cend());
            out.nrm.insert_end(part.nrm.cbegin(), part.nrm.cend());
            out.edge_pts.insert_end(part.edge_pts.cbegin(), part.edge_pts.cend());
            std::vector<uint32_t> idx(part.idx.cbegin(), part.idx.cend());
            for (uint32_t& v : idx) v += node_base;
            out.idx.insert_end(idx.begin(), idx.end());
            std::vector<aicm::FaceRec> faces(part.faces.cbegin(), part.faces.cend());
            for (aicm::FaceRec& f : faces) { f.face_id += face_base; f.first_tri += tri_base; }
            out.faces.insert_end(faces.begin(), faces.end());
            std::vector<aicm::EdgeRec> edges(part.edges.cbegin(), part.edges.cend());
            for (aicm::EdgeRec& e : edges) { e.edge_id += edge_base; e.first_pt += pt_base; }
            out.edges.insert_end(edges.begin(), edges.end());
            std::vector<aicm::VertRec> verts(part.verts.cbegin(), part.verts.cend());
            for (aicm::VertRec& v : verts) v.vertex_id += vert_base;
            out.verts.insert_end(verts.begin(), verts.end());
        }
        TopTools_IndexedMapOfShape faces, edges, verts;
        TopExp::MapShapes(body.shape_local, TopAbs_FACE, faces);
        TopExp::MapShapes(body.shape_local, TopAbs_EDGE, edges);
        TopExp::MapShapes(body.shape_local, TopAbs_VERTEX, verts);
        if (static_cast<std::size_t>(faces.Extent()) != out.faces.size() ||
            static_cast<std::size_t>(edges.Extent()) != out.edges.size() ||
            static_cast<std::size_t>(verts.Extent()) != out.verts.size())
            return tessellate_local(body.shape_local, color, quality);
        return out;
    });
}

// Write the assembly's AICM: each distinct component mesh once, in its own frame, as a
// prototype, and one instance record per rigidly placed component (world placement +
// optional explode offset; contracts/mesh_format.md §6). A scaled or mirrored component is
// tessellated in place as an ordinary body. Returns (path, bodies-meta).
// `blob_out` (optional) receives the raw AICM bytes so doc_save can persist them as the
// assembly's cache.aicm without re-tessellating.
std::pair<std::string, json> write_aicm_assembly(Session& s,
                                                 std::string* blob_out) {
    auto& display = s.asm_display;
    if (assembly_display_matches(s)) {
        chudware::aicm_handoff::Mapping mapped;
        std::string error;
        if (chudware::aicm_handoff::map(display.path, mapped, error)) {
            if (blob_out) blob_out->assign(reinterpret_cast<const char*>(mapped.data), mapped.size);
            if (display.source.lock() != s.asm_result) {
                display.source = s.asm_result;
                s.asm_display_chunks_source = s.asm_result;
            }
            return {display.path, display.bodies};
        }
    }
    json bodies_meta = json::array();
    // Borrow unchanged world-space chunks from the preceding display.
    // Keep their mapping and the newly encoded buffers until publication
    // finishes. Only a save needs an additional contiguous archive entry.
    chudware::aicm_handoff::Mapping previous;
    std::array<uint8_t, 12> header{'A', 'I', 'C', 'M', 1};
    std::vector<chudware::aicm_handoff::ByteRange> ranges{{header.data(), header.size()}};
    std::vector<std::vector<uint8_t>> encoded;
    std::size_t packet_size = header.size();
    auto append = [&](const uint8_t* data, std::size_t size) {
        if (size > std::numeric_limits<std::size_t>::max() - packet_size)
            throw OpError("io_error", "assembly AICM is too large");
        ranges.push_back({data, size});
        packet_size += size;
    };
    std::uint32_t chunk_count = 0;
    auto count_chunks = [&](std::uint32_t n) {
        if (chunk_count > std::numeric_limits<std::uint32_t>::max() - n)
            throw OpError("io_error", "too many assembly AICM chunks");
        chunk_count += n;
    };
    // Prototype id of each local mesh already written to the packet.
    std::map<const aicm::AicmBody*, std::uint32_t> prototypes;
    std::map<std::string, AssemblyDisplayChunk> next_chunks;
    const std::map<std::string, Eigen::Vector3d> offsets = session_explode_offsets(s);
    const AssemblyResult* ares = s.asm_result.get();
    if (ares) {
        // Mesh the components this pass cannot replay side by side. BRepMesh already spreads
        // one body's faces over threads, but a cold assembly is dominated by a few heavy
        // parts meshed one after another (HERC rover front half: two wheel corners were 60%
        // of a 29 s insert). A nested sub-assembly contributes its bodies as work units and
        // is then only concatenated. BRepMesh stores triangulations on the shared face
        // TShapes, so units that share any face (a part placed directly and inside a nested
        // sub-assembly, or in two of them) are meshed by one worker, in turn. Failures are
        // left to the serial pass below, which retries and reports them exactly as before.
        const auto reusable_mesh = [&](const AssemblyDisplayChunk& cached, const AsmBodyOut& body) {
            if (!cached.local_mesh || cached.quality != s.display_quality) return false;
            const auto& old = s.asm_display_chunks_source->bodies.at(cached.body_index).shape_local;
            return old.IsPartner(body.shape_local) && old.Orientation() == body.shape_local.Orientation();
        };
        std::map<const AsmBodyOut*, std::shared_ptr<const aicm::AicmBody>> prefetched;
        {
            struct Unit {
                TopoDS_Shape shape;
                const std::string* mesh_key;  // a nested body's identity; null: `body` itself
                const AsmBodyOut* body;
            };
            std::vector<Unit> units;
            std::vector<const AsmBodyOut*> assembled;
            std::set<const void*> queued;
            for (const AsmBodyOut& body : ares->bodies) {
                std::optional<Eigen::Vector3d> off;
                auto oit = offsets.find(body.component_id);
                if (oit != offsets.end()) off = oit->second;
                const gp_Trsf t = placed_world_trsf(body, off) *
                                  body.shape_local.Location().Transformation();
                if (std::abs(t.ScaleFactor() - 1.0) >= 1e-12 || t.IsNegative()) continue;
                const auto cached = s.asm_display_chunks.find(body.component_id);
                if (cached != s.asm_display_chunks.end() &&
                    reusable_mesh(cached->second, body))
                    continue;
                if (!queued.insert(body.shape_local.TShape().get()).second) continue;
                const std::vector<TopoDS_Shape> children = mesh_children(body);
                if (children.empty()) {
                    units.push_back({body.shape_local, nullptr, &body});
                    continue;
                }
                assembled.push_back(&body);
                for (std::size_t i = 0; i < children.size(); ++i)
                    if (queued.insert(children[i].TShape().get()).second)
                        units.push_back({children[i], &body.body_mesh_keys[i], &body});
            }
            if (units.size() > 1) {
                std::vector<std::size_t> parent(units.size());
                for (std::size_t i = 0; i < parent.size(); ++i) parent[i] = i;
                auto find = [&](std::size_t i) {
                    while (parent[i] != i) i = parent[i] = parent[parent[i]];
                    return i;
                };
                std::unordered_map<const void*, std::size_t> face_owner;
                for (std::size_t u = 0; u < units.size(); ++u) {
                    TopTools_IndexedMapOfShape faces;
                    TopExp::MapShapes(units[u].shape, TopAbs_FACE, faces);
                    for (int f = 1; f <= faces.Extent(); ++f) {
                        auto [it, fresh] = face_owner.emplace(faces(f).TShape().get(), u);
                        if (!fresh) parent[find(u)] = find(it->second);
                    }
                }
                std::map<std::size_t, std::vector<std::size_t>> by_root;
                for (std::size_t u = 0; u < units.size(); ++u) by_root[find(u)].push_back(u);
                std::vector<std::vector<std::size_t>> groups;
                for (auto& entry : by_root) groups.push_back(std::move(entry.second));
                std::vector<std::shared_ptr<const aicm::AicmBody>> meshes(units.size());
                const float neutral[3] = {0.62f, 0.70f, 0.82f};
                chudware::pool::shared().parallel_for(static_cast<int>(groups.size()), [&](int g) {
                    for (std::size_t u : groups[g]) {
                        try {
                            const Unit& unit = units[u];
                            meshes[u] = unit.mesh_key
                                ? mesh_leaf(unit.shape, *unit.mesh_key, neutral, s.display_quality)
                                : assembly_local_mesh(*unit.body, s.display_quality);
                        } catch (...) {
                            // The serial pass retries this body and reports the failure.
                        }
                    }
                }, chudware::governor::solver_threads());
                for (std::size_t u = 0; u < units.size(); ++u)
                    if (meshes[u] && !units[u].mesh_key)
                        prefetched.emplace(units[u].body, std::move(meshes[u]));
            }
            // Concatenate each nested sub-assembly from its now-cached bodies, on this thread.
            for (const AsmBodyOut* body : assembled) {
                try {
                    prefetched.emplace(body, assembly_local_mesh(*body, s.display_quality));
                } catch (...) {
                    // The serial pass retries this body and reports the failure.
                }
            }
        }
        // Explode, a changed display quality, or a full replacement can
        // invalidate every chunk. Open the old packet only on the first hit.
        bool can_map = !display.path.empty() && s.asm_display_chunks_source &&
                       display.source.lock() == s.asm_display_chunks_source;
        ranges.reserve(2 * ares->bodies.size() + 1);
        encoded.reserve(2 * ares->bodies.size());
        for (std::size_t i = 0; i < ares->bodies.size(); ++i) {
            const AsmBodyOut& body = ares->bodies[i];
            std::optional<Eigen::Vector3d> off;
            auto oit = offsets.find(body.component_id);
            if (oit != offsets.end()) off = oit->second;
            float color[3] = {body.color[0], body.color[1], body.color[2]};
            // Cached tessellation has identity location; nested source placements
            // live on shape_local and must be restored before the outer placement.
            const gp_Trsf t = placed_world_trsf(body, off) *
                              body.shape_local.Location().Transformation();
            bodies_meta.push_back({{"body_id", body.body_id}, {"name", body.name},
                                   {"color", {body.color[0], body.color[1], body.color[2]}},
                                   {"component", body.component_id},
                                   {"owner_key", body.component_id},
                                   {"metallic", body.metallic}, {"roughness", body.roughness}});
            const std::size_t start = packet_size;
            const auto cached = s.asm_display_chunks.find(body.component_id);
            const bool rigid = std::abs(t.ScaleFactor() - 1.0) < 1e-12 && !t.IsNegative();
            if (rigid) {
                std::shared_ptr<const aicm::AicmBody> local_mesh;
                if (cached != s.asm_display_chunks.end() &&
                    reusable_mesh(cached->second, body))
                    local_mesh = cached->second.local_mesh;
                if (!local_mesh) {
                    const auto pre = prefetched.find(&body);
                    local_mesh = pre != prefetched.end() ? pre->second
                                                         : assembly_local_mesh(body, s.display_quality);
                }
                const auto proto = prototypes.emplace(
                    local_mesh.get(), static_cast<std::uint32_t>(prototypes.size() + 1));
                if (proto.second) {
                    count_chunks(1);
                    const auto& bytes =
                        encoded.emplace_back(aicm::prototype_chunk(proto.first->second, *local_mesh));
                    append(bytes.data(), bytes.size());
                }
                double m[12];
                for (int row = 0; row < 3; ++row)
                    for (int col = 0; col < 4; ++col) m[row * 4 + col] = t.Value(row + 1, col + 1);
                count_chunks(body.appearance_regions.empty() ? 1u : 2u);
                const auto& instance = encoded.emplace_back(aicm::instance_chunk(
                    static_cast<uint32_t>(body.body_id), body.name, color, body.metallic,
                    body.roughness, proto.first->second, m));
                append(instance.data(), instance.size());
                if (!body.appearance_regions.empty()) {
                    const auto& regions = encoded.emplace_back(aicm::appearance_chunk(
                        static_cast<uint32_t>(body.body_id), body.appearance_regions));
                    append(regions.data(), regions.size());
                }
                next_chunks.emplace(body.component_id, AssemblyDisplayChunk{
                    i, t, s.display_quality, 0, 0, std::move(local_mesh)});
                continue;
            }
            count_chunks(body.appearance_regions.empty() ? 4u : 5u);
            if ((can_map || previous.data) && cached != s.asm_display_chunks.end() &&
                cached->second.size &&
                assembly_display_chunk_matches(s, cached->second, body, t)) {
                if (can_map) {
                    can_map = false;
                    std::string map_error;
                    chudware::aicm_handoff::map(display.path, previous, map_error);
                }
                const auto& part = cached->second;
                if (previous.data && part.offset <= previous.size && part.size <= previous.size - part.offset) {
                    append(previous.data + part.offset, part.size);
                    next_chunks.emplace(body.component_id, AssemblyDisplayChunk{
                        i, t, s.display_quality, start, part.size, nullptr});
                    continue;
                }
            }
            TopoDS_Shape world = placed_world_shape(body, off);
            const ::geom::DisplayDeflections d =
                ::geom::display_deflections(s.display_quality, world);
            aicm::AicmBody bt = ::geom::tessellate_body(
                world, static_cast<uint32_t>(body.body_id), body.name, color, d.lin, d.ang,
                body.metallic, body.roughness);
            bt.appearance_regions = body.appearance_regions;
            auto& bytes = encoded.emplace_back();
            bytes.reserve(aicm::body_chunk_bytes(bt));
            aicm::append_body_chunks(bytes, bt);
            append(bytes.data(), bytes.size());
            next_chunks.emplace(body.component_id, AssemblyDisplayChunk{
                i, t, s.display_quality, start, bytes.size(), nullptr});
        }
    }
    for (int i = 0; i < 4; ++i)
        header[8 + i] = static_cast<uint8_t>((chunk_count >> (8 * i)) & 0xff);
    if (blob_out) {
        blob_out->clear();
        blob_out->reserve(packet_size);
        for (const auto& range : ranges)
            blob_out->append(reinterpret_cast<const char*>(range.data), range.size);
    }
    const auto key = chudware::aicm_handoff::key_for(s.doc_id, s.revision);
    const auto path = retain_recent_publications(s.doc_id, s.revision,
        chudware::aicm_handoff::publish_ranges(key, ranges, chudware::governor::budget_bytes() / 8));
    if (!path.empty() && s.asm_result) {
        display = {s.asm_result, s.revision, s.display_quality, s.explode_active,
                   s.explode_factor, s.explode_spacing, path, bodies_meta};
        s.asm_display_chunks = std::move(next_chunks);
        s.asm_display_chunks_source = s.asm_result;
    }
    return {path, bodies_meta};
}

// A line-carrying angle is a revolute joint whose scalar fixes its drive pose.
// Report mechanism mobility separately from the remaining solved-pose freedom.
int angle_drive_dof(const json& doc) {
    int count = 0;
    const auto mates = doc.find("mates");
    if (mates == doc.end() || !mates->is_array()) return count;
    for (const json& mate : *mates) {
        if (mate.value("suppressed", false) || mate.value("type", "") != "angle") continue;
        const auto value = mate.find("value");
        if (value != mate.end() && value->is_object() && value->contains("axis_point") &&
            (value->contains("axis") || value->contains("reference_axis"))) ++count;
    }
    return count;
}

// The assembly ops-response (port of the assembly branch of session.py::_ops_response).
json ops_response_assembly(Session& s, const json& id_map, bool with_tess,
                           std::string* aicm_blob_out, bool with_tree) {
    const AssemblyResult* ares = s.asm_result.get();
    if (ares && !native_policy::recomputing_cache) {
        for (const auto& cs : ares->component_status)
            if (cs.build_state.is_object() &&
                cs.build_state.value("cache_trust", std::string()) == "unverified") {
                s.cache_trust = "unverified";
                break;
            }
    }

    json feature_status = json::array();
    json components = json::array();
    json mates = json::array();
    int dof = 0;
    bool over_defined = false;
    bool converged = true;
    bool complete = true;
    double max_residual = 0.0;
    double tolerance = 0.0;
    std::string worst_mate;
    std::string dof_summary;
    if (ares) {
        for (const AsmComponentStatus& cs : ares->component_status) {
            json row = {{"id", cs.id}, {"ok", cs.ok}, {"ms", cs.ms},
                        {"error", cs.error ? json(*cs.error) : json(nullptr)},
                        {"dangling_refs", cs.dangling_refs}};
            feature_status.push_back(row);
            components.push_back(row);
        }
        for (const FeatureStatus& status : ares->feature_status)
            feature_status.push_back({{"id", status.id}, {"ok", status.ok},
                                      {"ms", status.ms},
                                      {"error", status.ok ? json(nullptr) : json(status.error)},
                                      {"warning", status.warning.empty() ? json(nullptr) : json(status.warning)},
                                      {"dangling_refs", json::array()}});
        for (const AsmMateStatus& ms : ares->mate_status) {
            json row = {{"id", ms.id}, {"type", ms.type}, {"status", ms.status},
                        {"dangling_refs", ms.dangling_refs},
                        {"residual", ms.residual}, {"reason", ms.reason}};
            if (!ms.reference_drift.empty()) row["reference_drift"] = ms.reference_drift;
            if (ms.needs_review) row["needs_review"] = true;
            if (ms.on_failed_component) row["on_failed_component"] = true;
            mates.push_back(std::move(row));
        }
        dof = ares->dof;
        over_defined = ares->over_defined;
        converged = ares->converged;
        complete = ares->complete;
        max_residual = ares->max_residual;
        tolerance = ares->tolerance;
        worst_mate = ares->worst_mate;
        dof_summary = ares->dof_summary;
    }

    json active_sketch_status = nullptr;  // assemblies have no active sketch
    json rebuild = {
        {"feature_status", feature_status},
        {"doc_status", {{"active_sketch", active_sketch_status},
                        {"mates", over_defined ? "over" : (converged ? "ok" : "unsolved")},
                        {"active_configuration", config_active_name(s.doc)}}},
        {"components", components},
        {"mates", mates},
        {"dof", dof},
        {"over_defined", over_defined},
        // The mate solve's own verdict, so a caller never has to infer a failed solve
        // from the poses: `converged` plus the mate that owns the worst residual and
        // the size-scaled threshold it was judged against (see mate::solve_mates).
        {"converged", converged},
        {"max_residual", max_residual},
        {"worst_mate", worst_mate},
        {"tolerance", tolerance},
        {"dof_summary", dof_summary},
        // Separate from `converged`: false while a component or feature failed to
        // rebuild or a mate did not resolve (see `components` and `mates`).
        {"complete", complete},
    };
    if (const int drives = angle_drive_dof(s.doc); drives > 0) {
        rebuild["residual_dof"] = dof;
        rebuild["dof"] = dof + drives;
    }
    json response{
        {"revision", s.revision},
        {"metadata_revision", s.metadata_revision},
        {"id_map", id_map},
        {"rebuild", rebuild},
        {"owner_map", json::object()},
    };
    if (with_tree) response["tree"] = reply_tree(s.doc);  // large with many mates
    cache_response_fields(s, response);
    if (with_tess) {
        auto [aicm_path, bodies_meta] = write_aicm_assembly(s, aicm_blob_out);
        const bool publication_failed = aicm_path.empty() && !bodies_meta.empty();
        response["tess"] = {{"bodies", std::move(bodies_meta)}};
        if (publication_failed) {
            response["tess"]["mesh_error"] = "aicm_publication_failed";
            response["mesh_error"] = "aicm_publication_failed";
        } else {
            response["tess"]["aicm_path"] = std::move(aicm_path);
        }
    }
    if (s.cache_trust == "unverified" && s.owns_journal &&
        !native_policy::recomputing_cache &&
        asm_fingerprints_match(s.doc, component_source_base(s), s.asm_sources)) {
        schedule_cache_verification(s);
        cache_response_fields(s, response);
    }
    return response;
}

}  // namespace session_detail

// ============================================================ C20 assembly RPCs
// doc_solve_mates: re-solve the assembly mates (optionally with a drag soft-target) and
// return the ops-response (port of session.py::solve_mates). A solve that CHANGES the
// document — moves a component beyond the solver's own convergence threshold, binds new
// reference frames, or places different component geometry — persists the solved
// transforms and bumps the revision (one undoable step). A solve that lands everything
// where it already is is not an edit: revision, dirty and the undo stack stay put and
// only the verdict is returned. Live 2026-09-24: describe_assembly re-solved a user's
// clean, already-solved assembly and dirtied it (revision 0->1) with nothing moved.
// doc_set_explode_state toggles the explode view and re-tessellates without a revision bump.

// Analyse the current solved assembly without explicitly committing the analysis pose.
// Source refresh follows the normal assembly-read semantics, including dependency updates.
json doc_eval_assembly_dof(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.is_assembly())
        throw OpError("invalid_op", "eval_assembly_dof requires an assembly");
    ensure_assembly_current(s);
    if (!s.asm_result || !s.asm_result->converged || !s.asm_result->complete)
        return {{"ok", false}, {"code", "assembly_not_converged"},
                {"error", "Resolve failed components and mates before evaluating free motion."}};
    const AssemblyResult& ar = *s.asm_result;
    json components = json::array();
    for (const json& c : s.doc.value("components", json::array())) {
        if (c.value("suppressed", false)) continue;
        const std::string id = c.value("id", std::string());
        if (!ar.transforms.count(id))
            return {{"ok", false}, {"code", "component_not_evaluated"},
                    {"error", "A component has no solved placement."}, {"component", id}};
        components.push_back(c);
    }
    if (components.empty())
        return {{"ok", false}, {"code", "nothing_evaluated"},
                {"error", "The assembly has no unsuppressed components."}};
    chudware::mate::ResolvedGeometry geometry;
    for (const auto& [mid, refs] : ar.mate_geometry)
        for (const AsmMateRefGeom& ref : refs)
            geometry[{mid, ref.ref_index}] = ref.geom;
    const auto result = chudware::mate::solve_mates(
        components, s.doc.value("mates", json::array()), geometry, ar.warm,
        std::nullopt, 1e-9, 80, std::nullopt, true);
    if (!result.converged || result.dof != ar.dof)
        return {{"ok", false}, {"code", "dof_analysis_inconsistent"},
                {"error", "The cached assembly and the null-space solve disagree; rebuild and resolve mates."}};
    int cursor = params.value("cursor", 0);
    int limit = params.value("limit", 100);
    if (cursor < 0 || limit < 1 || limit > 500)
        throw OpError("invalid_op", "cursor must be nonnegative and limit must be between 1 and 500");
    json full = chudware::mate::free_motion_to_json(result);
    json page = json::array();
    const int size = static_cast<int>(full["components"].size());
    for (int i = cursor; i < size && i - cursor < limit; ++i)
        page.push_back(full["components"][i]);
    const int next = cursor >= size ? size : cursor + std::min(limit, size - cursor);
    // Groups may be larger than a page; component and mate lists are capped explicitly.
    json groups = json::array();
    for (auto& group : full["groups"]) {
        if (groups.size() >= 100) break;
        for (const char* key : {"components", "mates"}) {
            auto& values = group[key];
            if (values.size() > 100) {
                values.erase(values.begin() + 100, values.end());
                group[std::string(key) + "_truncated"] = true;
            }
        }
        groups.push_back(std::move(group));
    }
    return {{"ok", true}, {"converged", true}, {"dof", result.dof},
            {"over_defined", result.over_defined}, {"components", std::move(page)},
            {"groups", std::move(groups)}, {"groups_truncated", full["groups"].size() > 100},
            {"truncated", next < size}, {"next_cursor", next < size ? json(next) : json(nullptr)},
            {"basis", "first-order accepted-mate Jacobian null space at solved pose"},
            {"confidence", "numerical"}, {"assumptions", json::array({
                "Per-component freedoms can be coupled and are not additive.",
                "Pattern-generated instances are not independent mate-solver components."})}};
}

json doc_asm_source_status(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.is_assembly())
        return {{"ok", true}, {"status", "not_assembly"}, {"matches", nullptr}};
    AssemblySourceScope source_scope(assembly_sources_for_session(s));
    const std::string base = component_source_base(s);
    json current = asm_live_component_fingerprints(s.doc, base);
    const bool built = s.asm_result || !s.cached_assembly_response.empty();
    // Derive the verdict and the rows from one consistent filesystem snapshot.
    const json empty = json::array(), missing = nullptr;
    const json& cached = s.asm_sources.is_array() ? s.asm_sources : empty;
    bool matches = built && s.asm_sources.is_array() && current.size() == cached.size();
    json rows = json::array();
    std::vector<std::string> components;
    if (s.doc.contains("components") && s.doc["components"].is_array())
        for (const auto& c : s.doc["components"])
            if (!c.value("suppressed", false))
                components.push_back(c.value("id", std::string()));
    const auto sources = AssemblySourceScope::current();
    AssemblyLiveSources by_path;
    const size_t count = std::max(current.size(), built ? cached.size() : size_t(0));
    for (size_t i = 0; i < count; ++i) {
        const json& now = i < current.size() ? current[i] : missing;
        const json& old = built && i < cached.size() ? cached[i] : missing;
        const bool same = asm_fingerprint_rows_same(now, old);
        matches = matches && same;
        json row = {{"path", now.is_object() ? now.value("path", std::string())
                                               : old.value("path", std::string())},
                    {"current", now}, {"cached", old},
                    {"changed", built ? json(!same) : json(nullptr)},
                    {"open", false}, {"dirty", false}};
        if (i < components.size()) row["component"] = components[i];
        const auto& path = row["path"].get_ref<const std::string&>();
        if (!path.empty() && sources && !sources->empty()) {
            auto [it, fresh] = by_path.try_emplace(path);
            if (fresh) {
                const auto full = std::filesystem::u8path(base) / std::filesystem::u8path(path);
                const auto source = sources->find(canonical_source_path(native_policy::path_utf8(full)));
                if (source != sources->end()) it->second = source->second;
            }
            if (it->second) {
                row["open"] = true;
                row["dirty"] = it->second->unsaved;
                row["doc_id"] = it->second->source_doc_id;
            }
        }
        rows.push_back(std::move(row));
    }
    return {{"ok", true}, {"status", !built ? "not_built" : matches ? "current" : "stale"},
            {"matches", built ? json(matches) : json(nullptr)}, {"current", std::move(current)},
            {"cached", built ? json(cached) : json(nullptr)}, {"sources", std::move(rows)}};
}

json doc_solve_mates(const std::string& doc_id, const json& drag, long expect_revision) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.is_assembly())
        throw OpError("invalid_op", "doc_solve_mates: document is not an assembly",
                      {{"reason", "not an assembly"}});
    ensure_assembly_current(s);
    if (expect_revision >= 0 && expect_revision != s.revision)
        throw OpError("stale_revision",
                      "expect_revision " + std::to_string(expect_revision) +
                          " != current " + std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    const std::string base_dir = component_source_base(s);
    const json before = s.doc;  // the undo entry, iff this solve changes the document
    AssemblySourceScope source_scope;
    json sources = asm_live_component_fingerprints(s.doc, base_dir);

    std::optional<chudware::mate::WarmMap> warm;
    if (!s.asm_warm.empty()) warm = s.asm_warm;
    std::optional<chudware::mate::Drag> drag_opt;
    if (drag.is_object() && drag.contains("component") && drag["component"].is_string()) {
        // session.py::_compile_assembly_drag: first a plain compile to warm + load, then
        // a second solve with the drag target seeded from that warm result. compile_assembly
        // accepts a drag arg directly here, threading it to the solver in one pass.
        chudware::mate::Drag d;
        d.component = drag["component"].get<std::string>();
        if (drag.contains("target") && drag["target"].is_array() && drag["target"].size() == 3)
            d.target = Eigen::Vector3d(drag["target"][0].get<double>(),
                                       drag["target"][1].get<double>(),
                                       drag["target"][2].get<double>());
        drag_opt = d;
    }
    bind_assembly_reference_frames(s.doc);
    AssemblyResult ares = compile_assembly(s.doc, base_dir, warm, drag_opt);
    const double pose_eps = std::max(ares.tolerance, 1e-9);
    bool moved = false;
    if (s.doc.contains("components") && s.doc["components"].is_array())
        for (const json& comp : s.doc["components"]) {
            auto it = ares.transforms.find(comp.value("id", std::string()));
            if (it == ares.transforms.end()) continue;
            const auto stored = comp.find("transform");
            if (stored == comp.end() || !solved_pose_matches(*stored, it->second, pose_eps)) {
                moved = true;
                break;
            }
        }
    if (moved)
        for (json& comp : s.doc["components"]) {
            auto it = ares.transforms.find(comp.value("id", std::string()));
            if (it != ares.transforms.end()) comp["transform"] = it->second;
        }
    // Refs accepted on a small fingerprint drift store the current fingerprint, so the
    // drift is measured from the face as it is now, not as it was when the mate was made.
    if (!ares.refreshed_selectors.empty() && s.doc.contains("mates") && s.doc["mates"].is_array())
        for (json& mate : s.doc["mates"]) {
            const auto it = ares.refreshed_selectors.find(mate.value("id", std::string()));
            if (it == ares.refreshed_selectors.end() || !mate.contains("refs") ||
                !mate["refs"].is_array()) continue;
            for (const auto& [index, selector] : it->second)
                if (index >= 0 && static_cast<std::size_t>(index) < mate["refs"].size() &&
                    mate["refs"][index].is_object())
                    mate["refs"][index]["selector"] = selector;
        }
    const bool changed =
        moved || s.doc != before || assembly_geometry_changed(s.asm_result.get(), ares);
    s.asm_warm = ares.warm;
    s.asm_result = std::make_shared<AssemblyResult>(std::move(ares));
    s.asm_sources = std::move(sources);
    update_assembly_dependencies(s, s.asm_sources, base_dir);
    discard_assembly_replay(s);
    if (changed) {
        push_undo_document(s, before);
        s.revision += 1;
        s.dirty = true;
    }
    return ops_response_assembly(s, json::object());
}

static json explode_path_json(const std::vector<ExplodeLeg>& legs) {
    json path = json::array();
    for (const ExplodeLeg& leg : legs)
        path.push_back({{"stage", leg.stage}, {"vector", {leg.vector.x(), leg.vector.y(), leg.vector.z()}}});
    return path;
}

json doc_set_render_explode(const std::string& doc_id, std::optional<bool> on) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.is_assembly())
        throw OpError("invalid_op", "doc_set_render_explode: document is not an assembly",
                      {{"reason", "not an assembly"}});
    ensure_assembly_current(s);
    bool automatic = false;
    const ExplodePlan plan = session_explode_plan(s, &automatic);
    if (on) s.render_explode = *on;
    json moving = json::array();
    for (const auto& [id, legs] : plan.parts) {
        const Eigen::Vector3d v = plan.offset(id, 1.0);
        if (v.norm() > 1e-9)
            moving.push_back({{"component", id}, {"vector", {v.x(), v.y(), v.z()}},
                              {"path", explode_path_json(legs)}});
    }
    return {{"ok", true}, {"render_explode", s.render_explode}, {"automatic", automatic},
            {"stages", plan.stages}, {"stuck", plan.stuck}, {"tight", plan.tight},
            {"components", std::move(moving)}};
}

json doc_set_explode_state(const std::string& doc_id, bool active, double factor,
                           std::optional<double> spacing) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.is_assembly())
        throw OpError("invalid_op", "doc_set_explode_state: document is not an assembly",
                      {{"reason", "not an assembly"}});
    s.explode_active = active;
    s.explode_factor = std::max(0.0, std::min(1.0, factor));
    if (spacing) s.explode_spacing = std::clamp(*spacing, 0.1, 10.0);
    ensure_assembly_current(s);
    json response = ops_response_assembly(s, json::object());  // view-only: no revision bump
    // The way out of every moving component plus its collapsed box center, so a client can
    // animate the explode on the GPU between factor commits and draw explode lines without
    // another round trip; the collapsed and fully exploded boxes let it frame the motion
    // before it starts.
    bool automatic = false;
    const ExplodePlan plan = session_explode_plan(s, &automatic);
    const auto vectors = plan.offsets(1.0);
    struct Row { json body_ids = json::array(); Bnd_Box box; };
    std::map<std::string, Row> rows;
    Bnd_Box collapsed, exploded;
    if (s.asm_result)
        for (const AsmBodyOut& body : s.asm_result->bodies) {
            Bnd_Box box;
            BRepBndLib::Add(placed_world_shape(body), box, /*useTriangulation=*/true);
            if (box.IsVoid()) continue;
            collapsed.Add(box);
            const auto v = vectors.find(body.component_id);
            if (v == vectors.end()) { exploded.Add(box); continue; }
            Row& row = rows[body.component_id];
            row.body_ids.push_back(body.body_id);
            row.box.Add(box);
            gp_Trsf shift;
            shift.SetTranslation(gp_Vec(v->second.x(), v->second.y(), v->second.z()));
            exploded.Add(box.Transformed(shift));
        }
    auto box_json = [](const Bnd_Box& b) -> json {
        if (b.IsVoid()) return nullptr;
        double xa, ya, za, xb, yb, zb;
        b.Get(xa, ya, za, xb, yb, zb);
        return {{"min", {xa, ya, za}}, {"max", {xb, yb, zb}}};
    };
    exploded.Add(collapsed);
    json components = json::array();
    for (auto& [id, row] : rows) {
        const Eigen::Vector3d& v = vectors.at(id);
        double xa, ya, za, xb, yb, zb;
        row.box.Get(xa, ya, za, xb, yb, zb);
        components.push_back({{"component", id}, {"body_ids", std::move(row.body_ids)},
                              {"vector", {v.x(), v.y(), v.z()}},
                              {"path", explode_path_json(plan.parts.at(id))}, {"parent", plan.parents.at(id)},
                              {"center", {0.5 * (xa + xb), 0.5 * (ya + yb), 0.5 * (za + zb)}}});
    }
    response["explode"] = {{"active", s.explode_active}, {"factor", s.explode_factor},
                           {"automatic", automatic}, {"spacing", s.explode_spacing},
                           {"stages", plan.stages}, {"stuck", plan.stuck}, {"tight", plan.tight},
                           {"components", std::move(components)},
                           {"bounds", {{"collapsed", box_json(collapsed)},
                                       {"exploded", box_json(exploded)}}}};
    return response;
}

// World-placed component bodies for interference / BOM (port of session.py::
// asm_world_bodies / asm_component_bodies). Returned as JSON metadata + a temp STEP
// export per body is overkill; instead we surface per-body world bbox + name, which is
// what the parity harness compares and what eval_interference's assembly branch consumes.
json doc_asm_world_bodies(const std::string& doc_id, bool explode, bool include_mate_axes) {
    DocLock lk;
    Session& s = require_session(doc_id);
    // Match gather_export_shapes / STEP traversal: one body can contain several solids.
    int next_source_ordinal = 1;
    const auto source_ordinals = [&next_source_ordinal](const TopoDS_Shape& shape) {
        json ordinals = json::array();
        for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next())
            ordinals.push_back(next_source_ordinal++);
        return ordinals;
    };
    // The display mesh may not exist yet, and its deflection pads BRepBndLib::Add.
    // Use the same solid bounds as doc_bbox. Exploding is a display-only translation.
    const auto box_json = [](const Bnd_Box& box, Eigen::Vector3d offset) -> json {
        if (box.IsVoid()) return nullptr;
        double xa, ya, za, xb, yb, zb;
        box.Get(xa, ya, za, xb, yb, zb);
        return {{"min", {xa + offset.x(), ya + offset.y(), za + offset.z()}},
                {"max", {xb + offset.x(), yb + offset.y(), zb + offset.z()}},
                {"size", {xb - xa, yb - ya, zb - za}}};
    };
    json out = json::array();
    if (!s.is_assembly()) {
        const CompileResult& r = ensure_compiled(s);
        const auto& boxes = body_bounds_for_solve(s, r.shapes);
        for (std::size_t i = 0; i < r.shapes.size(); ++i) {
            const TopoDS_Shape& world = r.shapes[i];
            if (world.IsNull()) continue;
            const std::string nm =
                i < r.bodies_info.size() ? r.bodies_info[i].name : ("Body" + std::to_string(i + 1));
            out.push_back({{"body_id", i + 1}, {"name", nm}, {"component", nm},
                           {"bbox", box_json(boxes[i], Eigen::Vector3d::Zero())},
                           {"source_ordinals", source_ordinals(world)}});
        }
        return json{{"bodies", out}, {"multibody_part", true}};
    }
    ensure_assembly_current(s);
    std::map<std::string, Eigen::Vector3d> offsets;
    if (explode) offsets = session_explode_offsets(s);
    if (s.asm_result) {
        std::vector<TopoDS_Shape> shapes;
        shapes.reserve(s.asm_result->bodies.size());
        for (const AsmBodyOut& body : s.asm_result->bodies)
            shapes.push_back(placed_world_shape(body));
        const auto& boxes = body_bounds_for_solve(s, shapes);
        for (std::size_t i = 0; i < shapes.size(); ++i) {
            const auto& body = s.asm_result->bodies[i];
            Eigen::Vector3d offset = Eigen::Vector3d::Zero();
            auto it = offsets.find(body.component_id);
            if (it != offsets.end() && it->second.cwiseAbs().maxCoeff() > 1e-9)
                offset = it->second;
            out.push_back({{"body_id", body.body_id}, {"name", body.name},
                           {"component", body.component_id}, {"bbox", box_json(boxes[i], offset)},
                           {"source_ordinals", source_ordinals(shapes[i])}});
            // Pattern instances carry sparse viewport IDs. Queries index the placed list.
            if (body.body_id != static_cast<int>(i + 1)) out.back()["query_body_id"] = i + 1;
        }
    }
    json result = {{"bodies", std::move(out)}};
    if (include_mate_axes) {
        json axes = json::object();
        if (s.asm_result)
            for (const auto& [id, refs] : s.asm_result->mate_geometry) {
                json rows = json::array();
                for (const AsmMateRefGeom& ref : refs) {
                    if (ref.geom.kind != "axis") continue;
                    const auto& p = ref.geom.point;
                    const auto& d = ref.geom.direction;
                    rows.push_back({{"ref_index", ref.ref_index}, {"component", ref.component},
                                    {"point", {p.x(), p.y(), p.z()}},
                                    {"direction", {d.x(), d.y(), d.z()}}});
                }
                if (!rows.empty()) axes[id] = std::move(rows);
            }
        result["mate_axes"] = std::move(axes);
    }
    return result;
}

json doc_asm_bom_components(const std::string& doc_id) {
    // Non-throwing: a missing / part / closed source returns an empty array so drawing_bom
    // degrades to an empty BOM rather than crashing (mirrors the oracle's try/except).
    DocLock lk;
    if (!pin_session(doc_id)) return json::array();
    Session& s = lk.acquire(doc_id);
    if (!s.is_assembly()) return json::array();
    ensure_assembly_current(s);
    if (!s.asm_result) return json::array();
    // Count component-pattern instances seeded from each real component ("<seed>#<k>").
    std::map<std::string, int> instance_counts;
    for (const AsmBodyOut& b : s.asm_result->bodies) {
        auto h = b.component_id.find('#');
        if (h != std::string::npos) instance_counts[b.component_id.substr(0, h)] += 1;
    }
    // Source path per real component id from doc["components"].
    std::map<std::string, std::string> src_by_id;
    if (s.doc.contains("components") && s.doc["components"].is_array())
        for (const json& c : s.doc["components"]) {
            std::string path = (c.contains("source") && c["source"].is_object())
                                   ? c["source"].value("path", std::string())
                                   : std::string();
            src_by_id[c.value("id", std::string())] = path;
        }
    json out = json::array();
    for (const AsmBodyOut& b : s.asm_result->bodies) {
        if (b.component_id.find('#') != std::string::npos) continue;  // pattern instance
        auto ic = instance_counts.find(b.component_id);
        auto sp = src_by_id.find(b.component_id);
        out.push_back({{"component", b.component_id},
                       {"name", b.name},
                       {"source", sp == src_by_id.end() ? std::string() : sp->second},
                       {"quantity", 1 + (ic == instance_counts.end() ? 0 : ic->second)}});
    }
    return out;
}

bool trim_idle_caches(std::chrono::seconds keep) {
    bool open = drawings_open();
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        open = open || !g_sessions.empty();
    }
    bool unused = false;
    {
        using Clock = std::chrono::steady_clock;
        static std::mutex mu;
        static std::optional<Clock::time_point> since;  // when the last document was closed
        std::lock_guard<std::mutex> lock(mu);
        if (open) since.reset();
        else if (!since) since = Clock::now();
        unused = since && Clock::now() - *since >= keep;
    }
    const std::size_t budget = unused ? 0 : idle_component_cache_budget();
    if (unused) drop_component_copies();
    // Components first: a mesh goes once nothing else holds its shape.
    trim_component_caches(budget);
    std::lock_guard<std::mutex> lock(s_asm_tess_mtx);
    trim_asm_tess_cache(budget);
    return unused;
}

}  // namespace chudware::doc
