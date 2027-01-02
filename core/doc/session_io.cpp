// Import, export and persistence. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_tasks.h"

#include "doc/drawing_session.h"
#include "doc/dwg.h"
#include "doc/foreign_shapes.h"
#include "doc/scad.h"
#include "doc/scad_projection.h"
#include "doc/sldprt_native.h"
#include "geom/aicm.h"
#include "geom/booleans.h"
#include "geom/dress.h"
#include "util/aicm_handoff.h"
#include "util/expr.h"
#include "util/platform_paths.h"
#include "util/portable_ref.h"
#include "util/sha256.h"
#include "util/thread_pool.h"

#include <BRepBuilderAPI_Copy.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <ShapeFix_Shape.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace {
// Serializes lookup-or-open, close and path-binding saves of the SAME file, so reuse-open
// can neither miss a session being bound nor select one being closed. Per file, not global:
// one global mutex made a cached open wait out an unrelated part's full rebuild/write-back.
// A file is keyed by its canonical spelling plus, when it exists, its device/inode identity
// (hard-link aliases share that key, matching find_open_by_path_except's fs::equivalent).
// Locks are taken in sorted key order; never nest two PathLocks on one thread.
std::mutex g_path_locks_mtx;
std::map<std::string, std::weak_ptr<std::mutex>> g_path_locks;

class PathLocks {
public:
    explicit PathLocks(std::initializer_list<std::string> paths) {
        std::vector<std::string> keys;
        for (const std::string& path : paths) {
            if (path.empty()) continue;
            namespace fs = std::filesystem;
            std::error_code ec;
            fs::path canon = fs::weakly_canonical(fs::u8path(path), ec);
            if (ec) canon = fs::absolute(fs::u8path(path), ec).lexically_normal();
            keys.push_back("p:" + native_policy::path_utf8(canon));
            const NativeFileStamp stamp = stepplus_file_stamp(path);
            if (stamp.valid)
                keys.push_back("i:" + std::to_string(stamp.device) + ":" +
                               std::to_string(stamp.ino));
        }
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        {
            std::lock_guard<std::mutex> registry(g_path_locks_mtx);
            for (const std::string& key : keys) {
                std::shared_ptr<std::mutex> m = g_path_locks[key].lock();
                if (!m) g_path_locks[key] = m = std::make_shared<std::mutex>();
                held_.emplace_back(key, std::move(m));
            }
        }
        for (auto& entry : held_) entry.second->lock();
    }
    ~PathLocks() {
        for (auto it = held_.rbegin(); it != held_.rend(); ++it) it->second->unlock();
        std::lock_guard<std::mutex> registry(g_path_locks_mtx);
        for (auto& [key, m] : held_) {
            m.reset();
            auto it = g_path_locks.find(key);
            if (it != g_path_locks.end() && it->second.expired()) g_path_locks.erase(it);
        }
    }
    PathLocks(const PathLocks&) = delete;
    PathLocks& operator=(const PathLocks&) = delete;

private:
    std::vector<std::pair<std::string, std::shared_ptr<std::mutex>>> held_;
};

// Leaf lock for Session::path_index; never held while taking another lock.
std::mutex g_path_index_mtx;

void set_session_path(Session& s, std::string path) {
    s.path = path;
    std::lock_guard<std::mutex> index(g_path_index_mtx);
    s.path_index = std::move(path);
}
}  // namespace

// Scratch callers share frozen compilation payloads, never mutable session ownership.
void session_detail::seed_cached_scratch(Session& scratch, const Session& live) {
    scratch.borrowed_shapes.emplace();
    scratch.doc_id = live.doc_id;
    scratch.doc = live.doc;
    scratch.revision = live.revision;
    scratch.path = live.path;
    scratch.history_private_origin = live.history_private_origin;
    scratch.native_source_path = live.native_source_path;
    scratch.source_doc_hash = live.source_doc_hash;
    scratch.unverified_source_doc = live.unverified_source_doc;
    scratch.unverified_materialized_hash = live.unverified_materialized_hash;
    scratch.unverified_source_was_dirty = live.unverified_source_was_dirty;
    scratch.recovery_sources = live.recovery_sources;
    scratch.recovery_sources_verified = live.recovery_sources_verified;
    scratch.asm_source_versions = live.asm_source_versions;
    scratch.cache_trust = live.cache_trust;
    scratch.last_good_body_metadata = live.last_good_body_metadata;
    scratch.last_good_display = live.last_good_display;
    scratch.project_dir = live.project_dir;
    scratch.scad_cache_identity = live.scad_cache_identity;
    scratch.mesh_ref_cached_sha = live.mesh_ref_cached_sha;
    scratch.mesh_ref_cached = live.mesh_ref_cached;
    scratch.display_quality = live.display_quality;
    scratch.active_sketch = live.active_sketch;
    if (scratch.active_sketch) {
        scratch.active_sketch->drag_ctx.reset();
        scratch.active_sketch->drag_ctx_revision = -1;
    }
    scratch.asm_warm = live.asm_warm;
    scratch.compile_cache = copy_compile_cache(*live.compile_cache);
    if (live.rebuilt_cache.lock() == live.compile_cache) scratch.rebuilt_cache = scratch.compile_cache;
    // A current read-cache compile is a frozen payload too: sharing it means a preserve_path
    // snapshot save (hostd autosave) or a dry run never recompiles the live revision.
    if (live.compiled && live.compiled_rev == live.revision) {
        scratch.compiled = live.compiled;
        scratch.compiled_rev = live.compiled_rev;
        scratch.compiled_partial = live.compiled_partial;
    }
    scratch.ckpt_memo = live.ckpt_memo;
    scratch.ckpt_memo_report = live.ckpt_memo_report;
    scratch.ckpt_memo_stamp = live.ckpt_memo_stamp;
    scratch.ckpt_memo_doc_hash = live.ckpt_memo_doc_hash;
    scratch.save_cache_policy = live.save_cache_policy;
}

// The project folder a saved assembly's `project_path` references are relative to.
static std::filesystem::path stored_project_root(const json& doc, const std::filesystem::path& base) {
    const auto it = doc.find("project_root");
    return chudware::util::projectRootFor(
        it != doc.end() && it->is_string() ? &it->get_ref<const std::string&>() : nullptr, base);
}

// The file a component reference names on this computer, read the way every OS writes it
// (contracts/doc_ops.md §45). Not found: the stored path as read here, or empty.
static std::filesystem::path component_target(const json& source, const std::filesystem::path& base,
                                              const std::filesystem::path& project_root) {
    const std::string stored = source["path"].get<std::string>();
    const std::string project_path = source.value("project_path", std::string());
    return chudware::util::resolveStoredRef(stored, base, project_path, project_root).path;
}

static void absolutize_component_paths(json& doc, const std::filesystem::path& base) {
    if (!doc.is_object() || !doc.contains("components")) return;
    const auto project_root = stored_project_root(doc, base);
    for (json& component : doc["components"]) {
        if (!component.contains("source") || !component["source"].is_object()) continue;
        json& source = component["source"];
        if (!source.contains("path") || !source["path"].is_string()) continue;
        if (source["path"].get_ref<const std::string&>().empty()) continue;
        const auto target = component_target(source, base, project_root);
        if (!target.empty()) source["path"] = native_policy::path_utf8(target);
    }
}

// The document's references are interpreted relative to its current location. Rebase
// them for a save-as, and write paths that share a folder with the destination assembly
// as portable '/'-separated relative paths ("parts/a.step+", "../parts/a.step+") so a
// project folder opens on another machine or OS. A reference whose only common ancestor
// is the filesystem root or another drive stays absolute. When the assembly is saved
// inside a project folder (`project_dir`, else the nearest PLM project), the climb to it
// is stored as `project_root` and each component inside it also as `project_path`, so a
// part is found from the project folder after the assembly moves within the project. A
// rooted (workspace) cell refuses "..", so there only the destination's own subtree is
// written relative.
static void rebase_component_paths(json& doc, const std::filesystem::path& old_base,
                                   const std::filesystem::path& target_base,
                                   const std::filesystem::path& project_dir = {}) {
    if (!doc.is_object() || !doc.contains("components")) return;
    const bool rooted = native_policy::rooted();
    auto dest = std::filesystem::absolute(target_base).lexically_normal();
    // Folders get the disk's spelling like the files below: a short name ("RUNNER~1") and
    // the long name of one folder would otherwise look like two unrelated folders.
    if (!rooted) dest = chudware::platform::onDiskSpelling(dest);
    const auto old_root = old_base.empty() || rooted ? std::filesystem::path()
                                                     : stored_project_root(doc, old_base);
    std::filesystem::path new_root;
    if (!rooted) {
        const auto given = project_dir.empty() ? std::filesystem::path()
            : chudware::platform::onDiskSpelling(
                  std::filesystem::absolute(project_dir).lexically_normal());
        new_root = !given.empty() && !chudware::util::projectClimb(dest, given).empty()
                       ? given : chudware::util::findProjectRoot(dest);
    }
    const std::string climb = chudware::util::projectClimb(dest, new_root);
    if (climb.empty()) doc.erase("project_root");
    else doc["project_root"] = climb;
    for (json& component : doc["components"]) {
        if (!component.contains("source") || !component["source"].is_object()) continue;
        json& source = component["source"];
        if (!source.contains("path") || !source["path"].is_string()) continue;
        const std::string stored = source["path"].get<std::string>();
        const auto ref = chudware::util::parseStoredRef(stored);
        const bool relative = ref.kind == chudware::util::StoredRef::Kind::Relative;
        // No base folder (unsaved, no project): keep the stored text, never guess the cwd.
        if (stored.empty() || (relative && old_base.empty())) continue;
        if (rooted) {
            const auto p = std::filesystem::u8path(stored);
            const auto absolute = std::filesystem::absolute(
                p.is_absolute() ? p : old_base / p).lexically_normal();
            const auto rel = absolute.lexically_relative(dest);
            const auto first = rel.begin();
            if (!rel.empty() && first != rel.end() && *first != "." && *first != "..")
                source["path"] = native_policy::generic_path_utf8(rel);
            else
                source["path"] = native_policy::path_utf8(absolute);
            native_policy::resolve_reference(source["path"].get<std::string>(),
                                             native_policy::path_utf8(dest));
            continue;
        }
        // A reference saved on another machine or OS is written back as the file it
        // resolves to here. A missing one keeps the place it names; another OS's absolute
        // path that names no place here keeps its text.
        const auto target = component_target(source, old_base, old_root);
        if (target.empty()) continue;
        // The disk's spelling: Windows found "..\\Parts\\BLOCK.step+" for parts/block.step+.
        const auto absolute = chudware::platform::onDiskSpelling(
            std::filesystem::absolute(target).lexically_normal());
        source["path"] = chudware::util::portableRef(absolute, dest);
        const std::string project_path = chudware::util::projectRef(absolute, new_root);
        if (project_path.empty()) source.erase("project_path");
        else source["project_path"] = project_path;
    }
}

template<class Visit>
static void visit_open_by_path(const std::string& path, const std::string& exclude, Visit&& visit) {
    if (path.empty()) return;
    namespace fs = std::filesystem;
    std::error_code wanted_ec;
    fs::path wanted = fs::weakly_canonical(fs::u8path(path), wanted_ec);
    if (wanted_ec) wanted = fs::u8path(path).lexically_normal();

    std::vector<std::pair<std::string, std::shared_ptr<Session>>> pins;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        pins.reserve(g_sessions.size());
        for (const auto& entry : g_sessions) pins.push_back(entry);
    }
    for (const auto& [id, sp] : pins) {
        if (id == exclude || !sp->owns_journal) continue;
        std::string bound;
        {
            std::lock_guard<std::mutex> index(g_path_index_mtx);
            bound = sp->path_index;
        }
        if (bound.empty()) continue;
        std::error_code equivalent_ec;
        if (fs::equivalent(fs::u8path(bound), fs::u8path(path), equivalent_ec) &&
            !equivalent_ec) {  // inode/file index, including hard links
            if (!visit(id)) return;
            continue;
        }
        std::error_code have_ec;
        fs::path have = fs::weakly_canonical(fs::u8path(bound), have_ec);
        if (have_ec) have = fs::absolute(fs::u8path(bound), have_ec).lexically_normal();
        if (have == wanted && !visit(id)) return;
    }
}

static std::string find_open_by_path_except(const std::string& path, const std::string& exclude) {
    std::string match;
    visit_open_by_path(path, exclude, [&](const std::string& id) {
        match = id;
        return false;
    });
    return match;
}

// The worker holds PathLocks from publication through this handoff. Only
// advance sessions that opened the exact version we just replaced. An edit
// may have landed in memory meanwhile; leave it and its dirty flag alone.
static void acknowledge_cache_writeback(const std::string& path, const NativeFileStamp& before,
                                        const NativeFileStamp& published) {
    visit_open_by_path(path, {}, [&](const std::string& id) {
        DocLock lock;
        Session* live = lock.acquire_refresh(id);
        if (live && live->file_stamp == before) live->file_stamp = published;
        return true;
    });
}

std::string doc_find_open_by_path(const std::string& path) {
    return find_open_by_path_except(path, {});
}

json doc_open_embedded(const json& document, const std::string& folder) {
    const std::string schema =
        document.is_object() ? document.value("schema", std::string()) : std::string();
    if (schema != "aicad.part/1" && schema != "aicad.asm/1")
        throw OpError("unsupported",
                      "doc_open_embedded: expected a part/assembly document (got schema '" +
                          schema + "')",
                      {{"schema", schema}, {"reason", "unsupported document kind"}});

    auto sp = std::make_shared<Session>();
    sp->doc_id = new_doc_id(document);
    sp->doc = document;
    sp->doc["id"] = sp->doc_id;
    sp->project_dir = folder;
    sp->revision = 0;
    sp->dirty = false;
    const std::string sid = sp->doc_id;
    sp->refresh_summary();
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        sp->owns_journal = true;
        g_sessions[sid] = sp;
    }
    return json{{"doc_id", sid},
                {"name", sp->doc.value("name", std::string())},
                {"schema", schema},
                {"embedded", true}};
}

// The doc's bound file, or "" for an unknown/unbound doc (path_index, never `mtx`, so a
// long op on the doc cannot stall this read).
static std::string session_bound_path(const std::string& doc_id) {
    std::shared_ptr<Session> pin;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        auto it = g_sessions.find(doc_id);
        if (it == g_sessions.end()) return {};
        pin = it->second;
    }
    std::lock_guard<std::mutex> index(g_path_index_mtx);
    return pin->path_index;
}

namespace { void wait_for_open_writeback(const std::string& path); }

bool doc_close(const std::string& doc_id, long expected_revision, long expected_metadata_revision) {
    // A save-as can rebind the doc between the read and the lock: retry on the new file.
    for (;;) {
        const std::string bound = session_bound_path(doc_id);
        // An open's build-state write-back finishes first: closing does not race it.
        if (!bound.empty()) wait_for_open_writeback(bound);
        PathLocks paths({bound});
        if (session_bound_path(doc_id) != bound) continue;
        const bool closed = doc_close_with_path_lock(doc_id, expected_revision, expected_metadata_revision);
        if (closed) {
            trim_idle_caches();
        }
        return closed;
    }
}

// Gather the shapes to hand a file writer. Assembly docs resolve their geometry through
// compile_assembly (loaded components + solved mate poses), NOT compile_document — so an
// assembly export must WORLD-PLACE each component body off the cached AssemblyResult.
// Without this branch an assembly compiles to nothing (compile_document sees no features)
// and every export threw "no bodies to export". No explode offset: an export captures the
// assembled configuration, not the exploded view. Parts fall through to compile_document.
// Mirror of tessellate_session_bodies' assembly branch, but yielding exact B-rep shapes.
std::vector<TopoDS_Shape> session_detail::gather_export_shapes(Session& s, json* components,
                                                bool refresh, std::vector<std::string>* body_names) {
    if (components) *components = json::array();
    if (body_names) body_names->clear();
    if (s.is_assembly()) {
        // Recovery snapshots use the captured result and must never initiate a rebuild.
        if (refresh) ensure_assembly_current(s);
        std::vector<TopoDS_Shape> shapes;
        std::unordered_map<std::string, int> solids_by_component;
        std::unordered_map<const TopoDS_TShape*, int> solids_of;  // placed copies of a part
        const AssemblyResult& ar = *s.asm_result;
        shapes.reserve(ar.bodies.size());
        for (const AsmBodyOut& body : ar.bodies) {
            TopoDS_Shape world = placed_world_shape(body, std::nullopt);
            int solids = 0;
            if (!world.IsNull()) {
                const auto [known, fresh] = solids_of.try_emplace(body.shape_local.TShape().get(), 0);
                if (fresh)
                    for (TopExp_Explorer ex(world, TopAbs_SOLID); ex.More(); ex.Next()) ++known->second;
                solids = known->second;
            }
            if (!solids)
                throw OpError("export_failed", "component '" + body.name + "' has no solids",
                              {{"component", body.component_id}});
            solids_by_component[body.component_id] += solids;
            shapes.push_back(std::move(world));
            // Use the actual placed instances, including pattern copies, in export order.
            if (body_names) body_names->push_back(body.name);
        }
        std::unordered_map<std::string, std::string> failures;
        for (const AsmComponentStatus& st : ar.component_status)
            if (!st.ok) failures[st.id] = st.error.value_or("component load failed");
        const auto authored = s.doc.find("components");
        if (authored == s.doc.end()) return shapes;
        for (const json& component : *authored) {
            if (component.value("suppressed", false)) continue;
            const std::string id = component.value("id", std::string());
            const auto failed = failures.find(id);
            const std::string failure = failed == failures.end() ? std::string() : failed->second;
            const int solids = solids_by_component[id];
            if (solids && failure.empty() && !components) continue;
            const std::string name = component.value("name", id);
            const json source = component.value("source", json::object());
            const std::string path = source.value("path", source.value("embedded", std::string()));
            if (!solids || !failure.empty())
                throw OpError("export_failed", "component '" + name + "' at '" + path +
                              "' contributed no complete geometry: " + failure,
                              {{"component", id}, {"name", name}, {"path", path}});
            if (components)
                components->push_back({{"name", name}, {"solids", solids}, {"source", source}});
        }
        return shapes;
    }
    return ensure_compiled(s).shapes;
}

json doc_export_step(const std::string& doc_id, const std::string& path) {
    DocLock lk;
    Session& s = require_session(doc_id);
    std::vector<std::string> names;
    std::vector<TopoDS_Shape> shapes = gather_export_shapes(s, nullptr, true, &names);
    if (shapes.empty())
        throw OpError("export_failed", "document has no solid bodies to export",
                      {{"doc_id", doc_id}});
    // Path resolution: an absolute client/server path is honored verbatim (desktop non-daemon
    // keeps writing under the host appdata cache). Empty OR relative paths get a server-owned
    // temp file under the same chudware_cpp_docs dir aicm_handoff's file fallback uses — required for WASM /
    // daemon hosts where the client would otherwise send a browser-local path hostd can't use.
    // The resolved absolute path is always returned in the response so callers can seed step_path.
    std::string use_path = path;
    {
        const auto p = std::filesystem::u8path(use_path);
        if (use_path.empty() || !p.is_absolute()) {
            std::filesystem::path dir =
                std::filesystem::temp_directory_path() / "chudware_cpp_docs";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            std::string ext = ".step";
            if (!use_path.empty()) {
                std::string e = native_policy::path_utf8(p.extension());
                if (!e.empty()) ext = e;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
            // Keep doc_id filename-safe (ids are already alnum-ish; strip path seps just in case).
            std::string safe = doc_id;
            for (char& c : safe) {
                if (c == '/' || c == '\\' || c == ':' || c == ' ') c = '_';
            }
            use_path =
                native_policy::path_utf8(dir / std::filesystem::u8path(
                    "export_" + safe + "_" + std::to_string(ms) + ext));
        }
    }
    // Format follows the extension: .stl (case-insensitive) -> binary STL, else STEP.
    // export_bodies handles single-body-as-is / multi-body-compound (as_compound) and
    // parent-dir creation, matching bridge.py::export_step.
    std::string suffix = native_policy::path_utf8(std::filesystem::u8path(use_path).extension());
    std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string fmt = (suffix == ".stl") ? "stl" : "step";
    std::string out = export_bodies(shapes, use_path, fmt, {}, {}, names);
    return json{{"path", out}};
}

// The unit an AutoCAD-format export writes when the caller names none: the drawing units of
// the document's first DWG/DXF/SAT import (so a revision goes back in its author's units),
// else millimetres.
static int default_export_units(const Session& s) {
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (const json& f : s.doc["features"]) {
            if (!f.is_object() || f.value("type", std::string()) != "import") continue;
            const json params = f.value("params", json::object());
            if (params.is_object() && params.contains("source_units") &&
                params["source_units"].is_number_integer())
                return params["source_units"].get<int>();
        }
    return 4;
}

// The hash a STEP export records for a saved native document. A part hashes its own tree.
// An assembly also folds in every component source it references, nested assemblies
// included, so editing a component makes the assembly's export stale too. Components are
// hashed as saved on disk; an unreadable one hashes as missing, which is itself a change.
static std::string export_source_hash(const json& doc, const std::string& doc_path,
                                      std::set<std::string>& visiting) {
    const std::string own = stepplus_doc_hash(doc);
    const json components = doc.value("components", json::array());
    if (!components.is_array() || components.empty()) return own;
    const auto base = std::filesystem::u8path(doc_path).parent_path();
    std::set<std::string> sources;
    for (const json& component : components) {
        if (!component.is_object() || !component.contains("source") ||
            !component["source"].is_object())
            continue;
        const std::string path = component["source"].value("path", std::string());
        if (path.empty()) continue;
        try {
            if (native_policy::rooted()) {
                sources.insert(native_policy::resolve_reference(path, native_policy::path_utf8(base)));
            } else {
                const auto p = std::filesystem::u8path(path);
                if (chudware::util::networkRefRefused(path, base)) continue;
                sources.insert(native_policy::path_utf8((p.is_absolute() ? p : base / p).lexically_normal()));
            }
        } catch (...) {
            sources.insert(path);
        }
    }
    std::string composite = own;
    for (const std::string& source : sources) {
        composite += "|" + source + "=";
        if (!visiting.insert(source).second) {
            composite += "cycle";
            continue;
        }
        try {
            composite += export_source_hash(stepplus_read_document(source), source, visiting);
        } catch (...) {
            composite += "missing";
        }
        visiting.erase(source);
    }
    return stepplus_doc_hash(json(composite));
}

static std::string export_source_hash(const json& doc, const std::string& doc_path) {
    std::set<std::string> visiting{doc_path};
    return export_source_hash(doc, doc_path, visiting);
}

// A STEP file Chudware exported from a saved native document whose saved tree (or, for an
// assembly, any component's) has changed since: {source, exported_doc_hash,
// source_doc_hash, message}. Null for a current export, a foreign STEP, or a source that
// no longer exists or cannot be read.
static json stale_step_export(const std::string& step_path) {
    const auto provenance = read_step_provenance(step_path);
    if (!provenance || chudware::util::networkRefRefused(
                           provenance->source, std::filesystem::u8path(step_path).parent_path()))
        return nullptr;
    std::string current;
    try {
        current = export_source_hash(stepplus_read_document(provenance->source),
                                     provenance->source);
    } catch (...) {
        return nullptr;
    }
    if (current == provenance->doc_hash) return nullptr;
    return {{"source", provenance->source},
            {"exported_doc_hash", provenance->doc_hash},
            {"source_doc_hash", current},
            {"message", "This STEP is a stale export: its source " + provenance->source +
                            " has changed since it was written. Open or export the source "
                            "instead; deliverables made from this file carry old geometry."}};
}

// Edges of one solid that bound more than two of its faces (two exactly tangent bores, two
// blocks meeting on one edge): a valid B-rep that STEP keeps, but no mesh can write it as a
// closed surface. Every mesh format refuses it up front through this check, naming the
// features whose faces meet there, so STL is not the only format to notice and the error
// does not point at tessellation face indices. `solids_checked` counts the solids examined.
static json non_manifold_mesh_edges(Session& s, const std::vector<TopoDS_Shape>& shapes,
                                    std::size_t* solids_checked) {
    std::map<std::pair<int, int>, std::string> face_owner;
    bool owners_loaded = s.is_assembly();  // assemblies carry no part owner map
    json found = json::array();
    for (std::size_t b = 0; b < shapes.size(); ++b) {
        if (shapes[b].IsNull()) continue;
        TopTools_IndexedMapOfShape body_faces;
        TopExp::MapShapes(shapes[b], TopAbs_FACE, body_faces);
        for (TopExp_Explorer sx(shapes[b], TopAbs_SOLID); sx.More(); sx.Next()) {
            ++*solids_checked;
            TopTools_IndexedMapOfShape edges;
            TopExp::MapShapes(sx.Current(), TopAbs_EDGE, edges);
            const auto uses = ::geom::edge_boundary_uses(sx.Current(), edges);
            TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
            for (int i = 1; i <= edges.Extent(); ++i) {
                if (uses[static_cast<std::size_t>(i)].boundary <= 2) continue;
                const TopoDS_Edge edge = TopoDS::Edge(edges(i));
                if (BRep_Tool::Degenerated(edge)) continue;
                if (edge_faces.IsEmpty())
                    TopExp::MapShapesAndAncestors(sx.Current(), TopAbs_EDGE, TopAbs_FACE,
                                                  edge_faces);
                if (!owners_loaded) {
                    const json& owner_map = ensure_compiled(s).owner_map;
                    if (owner_map.is_object())
                        for (auto it = owner_map.begin(); it != owner_map.end(); ++it) {
                            const auto rows = it.value().find("faces");
                            if (rows == it.value().end() || !rows->is_array()) continue;
                            for (const json& pr : *rows)
                                if (pr.is_array() && pr.size() == 2 && pr[0].is_number_integer() &&
                                    pr[1].is_number_integer())
                                    face_owner.emplace(std::make_pair(pr[0].get<int>(),
                                                                      pr[1].get<int>()),
                                                       it.key());
                        }
                    owners_loaded = true;
                }
                std::set<std::string> owners;
                if (edge_faces.Contains(edge))
                    for (const TopoDS_Shape& face : edge_faces.FindFromKey(edge)) {
                        const auto owner = face_owner.find(
                            {static_cast<int>(b) + 1, body_faces.FindIndex(face)});
                        if (owner != face_owner.end()) owners.insert(owner->second);
                    }
                json features = json::array();
                for (const std::string& fid : owners) {
                    const json* f = find_feature_c(s.doc, fid);
                    features.push_back({{"id", fid},
                                        {"name", f && f->contains("name") && (*f)["name"].is_string()
                                                     ? (*f)["name"] : json(fid)}});
                }
                const gp_Pnt a = BRep_Tool::Pnt(TopExp::FirstVertex(edge));
                const gp_Pnt z = BRep_Tool::Pnt(TopExp::LastVertex(edge));
                found.push_back({{"body", static_cast<int>(b) + 1},
                                 {"edge_start", json::array({a.X(), a.Y(), a.Z()})},
                                 {"edge_end", json::array({z.X(), z.Y(), z.Z()})},
                                 {"face_uses", uses[static_cast<std::size_t>(i)].boundary},
                                 {"features", std::move(features)}});
            }
        }
    }
    return found;
}

namespace {
struct SolidCheck {
    bool valid = false;
    double volume = 0.0;
};

std::vector<TopoDS_Shape> solids_in(const TopoDS_Shape& shape) {
    std::vector<TopoDS_Shape> out;
    if (!shape.IsNull())
        for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next())
            out.push_back(ex.Current());
    return out;
}

// One result per solid. The solids are independent, so they are checked on the pool, and a
// solid that is only another placement of an earlier one takes its result.
std::vector<SolidCheck> check_solids(const std::vector<TopoDS_Shape>& solids, bool with_volume) {
    std::map<std::pair<const TopoDS_TShape*, TopAbs_Orientation>, std::size_t> first;
    std::vector<std::size_t> same_as(solids.size()), distinct;
    for (std::size_t k = 0; k < solids.size(); ++k) {
        same_as[k] = k;
        const gp_Trsf& at = solids[k].Location().Transformation();
        if (at.ScaleFactor() == 1.0 && !at.IsNegative())
            same_as[k] = first.try_emplace({solids[k].TShape().get(), solids[k].Orientation()}, k)
                             .first->second;
        if (same_as[k] == k) distinct.push_back(k);
    }
    std::vector<SolidCheck> out(solids.size());
    chudware::pool::shared().parallel_for(static_cast<int>(distinct.size()), [&](int n) {
        const std::size_t k = distinct[n];
        out[k].valid = ::geom::brep_valid(solids[k]);
        if (!with_volume) return;
        GProp_GProps props;
        BRepGProp::VolumeProperties(solids[k], props);
        out[k].volume = std::abs(props.Mass());
    });
    for (std::size_t k = 0; k < solids.size(); ++k) out[k] = out[same_as[k]];
    return out;
}
}  // namespace

json doc_export_file(const std::string& doc_id, const std::string& path, const std::string& fmt,
                     double lin_deflection, double ang_deflection, bool relative, bool ascii,
                     const std::string& units) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (path.empty())
        throw OpError("invalid_op", "export_file: 'path' is required", {{"reason", "missing path"}});
    if (fmt.empty())
        throw OpError("invalid_op", "export_file: 'format' is required", {{"reason", "missing format"}});
    const bool acis_fmt = fmt == "dxf" || fmt == "dwg" || fmt == "sat";
    if (!units.empty() && !acis_fmt)
        throw OpError("invalid_op",
                      "export_file: 'units' applies to dxf/dwg/sat only (" + fmt +
                          " is written in millimetres)",
                      {{"format", fmt}, {"units", units}});
    if (fmt == "scad") {
        const json& features = s.doc.value("features", json::array());
        if (s.is_assembly() || features.size() != 1 ||
            features[0].value("type", std::string()) != "scad" ||
            features[0].value("suppressed", false))
            throw OpError("export_failed", "SCAD source export requires exactly one active SCAD feature");
        const json& scad_params = features[0].at("params");
        if (scad_params.contains("native_projection")) {
            const json restored = scad::restore_native(scad_params);
            if (restored.value("ok", false)) {
                const json original_equations = scad_params["native_projection"]["document"]
                    .value("equations", json::object());
                if (s.doc.value("equations", json::object()) != original_equations)
                    throw OpError("export_failed", "managed SCAD equations changed since projection; restore or update the native graph before exporting");
            }
        }
        std::map<std::string, double> env;
        const json globals = env_from_doc(s.doc);
        for (auto it = globals.begin(); it != globals.end(); ++it)
            if (it.value().is_number()) env.emplace(it.key(), it.value().get<double>());
        json result = scad::export_project(scad_params, native_policy::authored_reference(path), env);
        result["format"] = "scad";
        return result;
    }
    json components;
    std::vector<std::string> step_names;
    std::vector<TopoDS_Shape> shapes = gather_export_shapes(
        s, &components, true, fmt == "step" ? &step_names : nullptr);
    if (shapes.empty())
        throw OpError("export_failed", "export_file: document has no bodies to export",
                      {{"doc_id", doc_id}});
    TessOptions tess;
    if (lin_deflection > 0.0) tess.lin_deflection = lin_deflection;
    if (ang_deflection > 0.0) tess.ang_deflection = ang_deflection;
    tess.relative = relative;
    tess.ascii = ascii;
    tess.units = units.empty() ? default_export_units(s) : parse_units(units);
    // Count the ACTUAL solids handed to the writer (Issue 3). A single body can be a COMPOUND
    // of disjoint lumps (a boolean result), so the body count understates how many solids a
    // re-read recovers — which made the round-trip check report a misleading "3/1 solids" for
    // a multi-body export and, on the steering body, reject a perfectly good file. Counting
    // solids here matches what the (per-solid) STEP writer emits and what import_bodies reads
    // back. A body with no solid (an open sheet/shell surface) counts as one unit.
    std::size_t expected_solids = 0;
    for (const TopoDS_Shape& b : shapes) {
        if (b.IsNull()) continue;
        std::size_t n = 0;
        for (TopExp_Explorer ex(b, TopAbs_SOLID); ex.More(); ex.Next()) ++n;
        expected_solids += (n > 0 ? n : 1);
    }
    if (expected_solids == 0) expected_solids = shapes.size();
    // A STEP export of a saved native document records which document revision it came from,
    // so importing it after that source changes reports the file as stale (import_file).
    ExportProvenance provenance;
    if (!s.path.empty() && fmt == "step") {
        std::error_code aec;
        const auto abs = std::filesystem::absolute(std::filesystem::u8path(s.path), aec);
        provenance.source = aec ? s.path : native_policy::path_utf8(abs.lexically_normal());
        provenance.doc_hash = export_source_hash(s.doc, provenance.source);
    }
    const bool mesh_fmt = fmt == "stl" || fmt == "obj" || fmt == "ply" || fmt == "gltf" ||
                          fmt == "glb" || fmt == "3mf";
    std::size_t mesh_solids_checked = 0;
    if (mesh_fmt) {
        const json bad = non_manifold_mesh_edges(s, shapes, &mesh_solids_checked);
        if (!bad.empty()) {
            std::set<std::string> ids;
            std::string names;
            for (const json& row : bad)
                for (const json& f : row.at("features"))
                    if (ids.insert(f.at("id").get<std::string>()).second)
                        names += (names.empty() ? "" : ", ") + f.at("id").get<std::string>() +
                                 " '" + f.at("name").get<std::string>() + "'";
            const json& first = bad.front();
            char where[160];
            std::snprintf(where, sizeof(where), "[%.4g, %.4g, %.4g]-[%.4g, %.4g, %.4g]",
                          first["edge_start"][0].get<double>(), first["edge_start"][1].get<double>(),
                          first["edge_start"][2].get<double>(), first["edge_end"][0].get<double>(),
                          first["edge_end"][1].get<double>(), first["edge_end"][2].get<double>());
            std::string upper = fmt;
            for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            json shown = json::array();
            for (std::size_t k = 0; k < bad.size() && k < 8; ++k) shown.push_back(bad[k]);
            throw OpError("export_failed",
                          upper + " export refused: the body has " + std::to_string(bad.size()) +
                              " non-manifold edge(s), where material meets itself along a line "
                              "with zero thickness (first at " + where + ")" +
                              (names.empty() ? std::string() : ", between features " + names) +
                              ". A mesh cannot be a closed surface there. Overlap or separate "
                              "the touching geometry by ~0.05 mm; STEP keeps the exact B-rep.",
                          {{"format", fmt}, {"non_manifold_edge_count", bad.size()},
                           {"non_manifold_edges", std::move(shown)},
                           {"features", json(std::vector<std::string>(ids.begin(), ids.end()))}});
        }
    }
    std::vector<std::pair<std::string, TopoDS_Shape>> reread;
    std::string out = export_bodies(shapes, path, fmt, tess, provenance, step_names, &reread);

    // Real metadata + a flush check: never report success on a missing/empty (truncated) file.
    std::error_code fec;
    const auto bytes = std::filesystem::file_size(std::filesystem::u8path(out), fec);
    if (fec || bytes == 0)
        throw OpError("export_failed", "export_file: wrote 0 bytes (file missing or truncated)",
                      {{"path", out}, {"format", fmt}});

    json meta{{"path", out}, {"format", fmt}, {"bytes", static_cast<std::uint64_t>(bytes)},
              {"expected_solids", static_cast<int>(expected_solids)}};
    if (acis_fmt) meta["units"] = tess.units;
    if (s.is_assembly()) meta["components"] = std::move(components);
    // Geometry imported from a STEP export whose native source has since changed is old
    // geometry: say so on the deliverable, not only at import time.
    json stale_sources = json::array();
    for (const json& feature : s.doc.value("features", json::array())) {
        if (!feature.is_object() || feature.value("type", std::string()) != "import" ||
            feature.value("suppressed", false))
            continue;
        const json params = feature.value("params", json::object());
        if (!params.is_object() || params.value("format", std::string()) != "step") continue;
        std::string source;
        try {
            source = native_policy::resolve_reference(params.value("source_path", std::string()));
        } catch (...) {
            continue;
        }
        if (chudware::util::networkRefRefused(
                source, std::filesystem::u8path(s.path).parent_path())) continue;
        json stale = stale_step_export(source);
        if (!stale.is_null()) {
            stale["imported_step"] = source;
            stale_sources.push_back(std::move(stale));
        }
    }
    if (!stale_sources.empty()) {
        json warnings = json::array();
        for (const json& stale : stale_sources) warnings.push_back(stale.at("message"));
        meta["warnings"] = std::move(warnings);
        meta["stale_sources"] = std::move(stale_sources);
    }

    // DXF / DWG / SAT carry exact ACIS solids: re-read them with the ACIS reader and require
    // the same solids (count, validity, volume) back, so a writer defect fails here rather
    // than in the recipient's AutoCAD. A DWG's solids are re-read natively; a 2D-only DWG
    // needs LibreDWG dwg2dxf, without which the check is reported as skipped.
    // Solid round-trip: ACIS formats re-read natively; an NX part NX itself wrote is re-read with
    // the native NX reader, which checks NX's own file rather than the STEP it was given.
    if (acis_fmt || fmt == "nx") {
        auto solid_stats = [](const std::vector<TopoDS_Shape>& solids, std::size_t* n,
                              std::size_t* valid, double* volume) {
            *n = solids.size();
            for (const SolidCheck& check : check_solids(solids, /*with_volume=*/true)) {
                *valid += check.valid;
                *volume += check.volume;
            }
        };
        std::size_t want = 0, want_valid = 0;
        double want_volume = 0.0;
        std::vector<TopoDS_Shape> solids;
        for (const TopoDS_Shape& b : shapes)
            for (TopoDS_Shape& solid : solids_in(b)) solids.push_back(std::move(solid));
        solid_stats(solids, &want, &want_valid, &want_volume);
        // Without dwg2dxf a DWG re-read yields its ACIS solids natively (dwg_native.h), so only a
        // solid-free (2D) DWG cannot be re-read here.
        if (fmt == "dwg" && want == 0 && libredwg_tool("dwg2dxf").empty()) {
            meta["validated"] = false;
            meta["validation_skipped"] = "re-reading a 2D-only DWG needs LibreDWG dwg2dxf";
        } else {
            std::size_t got = 0, got_valid = 0;
            double got_volume = 0.0;
            try {
                solids.clear();
                for (const auto& nb : import_bodies(out, fmt))
                    for (TopoDS_Shape& solid : solids_in(nb.second))
                        solids.push_back(std::move(solid));
                solid_stats(solids, &got, &got_valid, &got_volume);
            } catch (const std::exception& e) {
                if (fmt == "nx") {
                    // NX wrote the part; only Chudware's reader of it is missing or failed.
                    meta["validated"] = false;
                    meta["validation_skipped"] = std::string("re-reading the NX part: ") + e.what();
                    return meta;
                }
                throw OpError("export_failed",
                              "export_file: " + out + " failed ACIS round-trip validation: " +
                                  e.what(),
                              {{"path", out}, {"format", fmt}});
            }
            const double tol = 1e-6 * std::max(1.0, want_volume);
            meta["solid_count"] = static_cast<int>(got);
            meta["valid_solids"] = static_cast<int>(got_valid);
            // An already-invalid source solid may stay invalid; never lose validity.
            meta["validated"] = got == want && got_valid >= want_valid &&
                                std::abs(got_volume - want_volume) <= tol;
            if (!meta["validated"].get<bool>())
                throw OpError("export_failed",
                              "export_file: wrote " + out + " but re-reading it recovered " +
                                  std::to_string(got) + "/" + std::to_string(want) + " solids (" +
                                  std::to_string(got_valid) + " valid, volume " +
                                  std::to_string(got_volume) + " vs " + std::to_string(want_volume) +
                                  " mm^3) — " +
                                  (fmt == "nx" ? std::string("NX did not keep every solid")
                                               : std::string("the ACIS data is malformed")),
                              {{"path", out}, {"format", fmt}});
        }
        return meta;
    }

    // Round-trip B-rep formats: re-read with the SAME kernel and confirm the solids survived and
    // are topologically valid BEFORE returning success. This catches the "STEP/IGES won't open"
    // class (truncated/garbled writes, dropped solids) loudly instead of a false ok:true. Mesh
    // formats have no solids to recover, so we report bytes only.
    const std::string f = fmt;
    const bool is_brep_fmt = (f == "step" || f == "stp" || f == "iges" || f == "igs" ||
                              f == "brep" || f == "step+" || f == "stepplus");
    if (is_brep_fmt) {
        try {
            const std::string kernel = f == "stp" ? "step" : f == "igs" ? "iges" : f;
            // Chudware wrote this file a moment ago: no worker needed.
            if (reread.empty())
                reread = kernel == "step" || kernel == "iges" || kernel == "brep"
                    ? read_kernel_bodies(out, kernel) : import_bodies(out, kernel);
            // With solids in the export, compare SOLIDS: the re-read splits non-solid remnants
            // (a drawing profile's faces and construction wires) into several bodies, so a
            // body count would reject a correct file. Without solids, compare bodies.
            std::vector<TopoDS_Shape> solids;
            for (const TopoDS_Shape& b : shapes)
                for (TopoDS_Shape& solid : solids_in(b)) solids.push_back(std::move(solid));
            const std::size_t src_solids = solids.size();
            std::size_t src_valid = 0;
            for (const SolidCheck& check : check_solids(solids, /*with_volume=*/false))
                src_valid += check.valid;
            std::size_t got = 0, valid = 0, tolerance_fixed = 0;
            if (src_solids > 0) {
                solids.clear();
                for (const auto& nb : reread)
                    for (TopoDS_Shape& solid : solids_in(nb.second))
                        solids.push_back(std::move(solid));
                got = solids.size();
                const std::vector<SolidCheck> checks = check_solids(solids, /*with_volume=*/false);
                for (std::size_t k = 0; k < got; ++k) {
                    if (checks[k].valid) {
                        ++valid;
                        continue;
                    }
                    // A BREP file reads back exactly as written, so there is nothing to
                    // repair, and ShapeFix can crash on a face whose outline crosses itself.
                    if (kernel == "brep") continue;
                    // A STEP re-read can fail the strict analyzer only through tolerance
                    // growth on read, which every receiving CAD repairs on import (HERC
                    // rover: check_geometry_health sound, re-read "1/1 solids (0 valid)",
                    // and the agent rebuilt a correct part from scratch). Count it valid
                    // when ShapeFix makes it so, and say that it needed the fix.
                    ShapeFix_Shape fix(solids[k]);
                    fix.Perform();
                    if (BRepCheck_Analyzer(fix.Shape()).IsValid()) {
                        ++valid;
                        ++tolerance_fixed;
                    }
                }
            } else {
                got = reread.size();
                for (const auto& nb : reread)
                    if (!nb.second.IsNull() && BRepCheck_Analyzer(nb.second).IsValid()) ++valid;
            }
            const std::size_t want = src_solids > 0 ? src_solids : expected_solids;
            meta["solid_count"] = static_cast<int>(got);
            meta["valid_solids"] = static_cast<int>(valid);
            // Never fail for validity the source solids did not have (the ACIS branch's rule).
            const std::size_t need_valid = src_solids > 0 ? std::min(src_valid, got) : got;
            meta["validated"] = got == want && valid >= need_valid && got > 0;
            if (tolerance_fixed > 0)
                meta["readback_tolerance_fixed"] = static_cast<int>(tolerance_fixed);
            if (src_solids > 0 && src_valid < src_solids)
                meta["source_invalid_solids"] = static_cast<int>(src_solids - src_valid);
            if (!meta["validated"].get<bool>())
                throw OpError("export_failed",
                              "export_file: wrote " + out + " but re-reading it recovered " +
                                  std::to_string(got) + "/" + std::to_string(want) + " solids (" +
                                  std::to_string(valid) + " valid, " + std::to_string(src_valid) +
                                  " valid in the source) — the file is incomplete or "
                                  "malformed and would not open elsewhere",
                              {{"path", out}, {"format", fmt}});
        } catch (const OpError&) {
            throw;
        } catch (const std::exception& e) {
            throw OpError("export_failed",
                          std::string("export_file: ") + out +
                              " failed round-trip validation (not re-openable): " + e.what(),
                          {{"path", out}, {"format", fmt}});
        }
    } else if (mesh_fmt) {
        // A mesh has no B-rep to re-read. `validated` here means every check in
        // validation_stages passed: each source solid is manifold (above) and, for STL, its
        // serialized facets close up with consistent orientation (formats.cpp).
        const bool checked = mesh_solids_checked > 0;
        const json scope = "per source solid; non-solid geometry is not checked";
        json stages{{"source_solid_manifold_edges",
                     {{"status", checked ? "passed" : "skipped"},
                      {"source_solids_checked", mesh_solids_checked}, {"scope", scope}}}};
        if (f == "stl") {
            stages["serialized_facet_collapse"] = {{"status", "passed"}};
            stages["source_solid_facet_incidence_and_orientation"] = {
                {"status", checked ? "passed" : "skipped"},
                {"source_solids_checked", mesh_solids_checked}, {"scope", scope}};
        }
        stages["brep_round_trip"] = {{"status", "not_applicable"},
                                     {"reason", "a mesh format has no B-rep to re-read"}};
        meta["validation_stages"] = std::move(stages);
        meta["validated"] = checked;
        if (!checked)
            meta["validation_skipped"] = "no source solids to check (open surface geometry)";
    } else {
        meta["validated"] = false;  // no solid-preserving B-rep round trip
        meta["validation_skipped"] = "no read-back check exists for " + fmt;
    }
    return meta;
}

json doc_export_estimate(const std::string& doc_id, double lin_deflection, double ang_deflection,
                         bool relative) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json components;
    std::vector<TopoDS_Shape> shapes = gather_export_shapes(s, &components);
    TessOptions tess;
    if (lin_deflection > 0.0) tess.lin_deflection = lin_deflection;
    if (ang_deflection > 0.0) tess.ang_deflection = ang_deflection;
    tess.relative = relative;
    auto [tris, verts] = estimate_tessellation(shapes, tess);
    return json{{"triangles", tris}, {"vertices", verts}, {"bodies", shapes.size()},
                {"components", std::move(components)}};
}

// True iff `path` has the native .step+ container extension (case-insensitive). Used to
// decide whether to read a native document or import a neutral file.
static bool is_stepplus_path(const std::string& path) {
    std::string ext = native_policy::path_utf8(std::filesystem::u8path(path).extension());
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".step+";
}

// Make `base` unique among the existing feature DISPLAY names in `s` by appending _2, _3, …
// (Issue 10). Importing the same file repeatedly used to add several features all named e.g.
// "HP_Rover_Wheel", which the compiler then flagged with a duplicate-name warning on every
// import. Uniquifying at insert time keeps the tree readable and silences the noise. Caller
// must hold the doc lock (reads s.doc). Empty base is returned as-is.
static std::string unique_feature_name(const Session& s, const std::string& base) {
    if (base.empty()) return base;
    std::set<std::string> used;
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (const json& f : s.doc["features"])
            if (f.is_object() && f.contains("name") && f["name"].is_string())
                used.insert(f["name"].get<std::string>());
    if (!used.count(base)) return base;
    for (int i = 2;; ++i) {
        std::string cand = base + "_" + std::to_string(i);
        if (!used.count(cand)) return cand;
    }
}

namespace {
// A failed import into a NEW session removes it before the caller's DocLock releases it, so an
// empty failed import can never be adopted as an opened document.
struct FailedImportCleanup {
    Session* target;
    bool armed;
    ~FailedImportCleanup() noexcept {
        if (!armed) return;
        try {
            {
                std::lock_guard<std::mutex> reg(g_registry_mtx);
                auto it = g_sessions.find(target->doc_id);
                if (it != g_sessions.end() && it->second.get() == target)
                    g_sessions.erase(it);
            }
            chudware::aicm_handoff::release_doc(target->doc_id);
        } catch (...) {}
    }
};

// The edit that adds an import feature. The params hold the geometry as text, megabytes for a
// mesh, so they are moved: an initializer list would copy them.
json import_ops(const std::string& name, json params) {
    json ops = json::array({json{
        {"op", "add_feature"},
        {"feature", {{"type", "import"}, {"name", name}, {"refs", json::object()}}}}});
    ops[0]["feature"]["params"] = std::move(params);
    return ops;
}

// A tool needs the identities of the features, not the embedded B-rep or the face maps. Trimmed
// before the reply is written as text; the live document stays complete.
void name_features_only(const json& doc, json& reply) {
    json features = json::array();
    static const json none = json::array();
    const auto authored = doc.find("features");
    for (const auto& feature : authored != doc.end() ? *authored : none) {
        json summary = json::object();
        for (const char* key : {"id", "name", "type"})
            if (feature.contains(key)) summary[key] = feature.at(key);
        features.push_back(std::move(summary));
    }
    reply["features"] = std::move(features);
    reply["owner_map_features"] = reply["owner_map"].size();
    reply.erase("owner_map");
}
}  // namespace

json doc_import_file(const std::string& path, const std::string& into, bool as_solid,
                     const std::string& fmt, const json& body_select) {
    const std::string authored_path = native_policy::authored_reference(path);
    chudware::util::allowNetworkShareOf(path);
    // keep_bodies / exclude_bodies ride through onto the import feature's params, where
    // the compiler's body sub-selection filter (DocumentCompiler::build_import) reads
    // them. Copied verbatim (arrays of 1-based ordinals or body-name strings) so a later
    // edit_feature on the same params re-filters on the next recompute — the filter lives
    // in the compiler, not here.
    const bool with_exact = !body_select.is_object() || body_select.value("with_exact", true);
    const auto asked = [&body_select](const char* flag) {
        return body_select.is_object() && body_select.value(flag, false);
    };
    auto apply_body_select = [&body_select](json& params) {
        if (!body_select.is_object()) return;
        for (const char* key : {"keep_bodies", "exclude_bodies"}) {
            auto it = body_select.find(key);
            if (it != body_select.end() && it->is_array()) params[key] = *it;
        }
    };
    // A native .step+ is a DOCUMENT, not a neutral body file: reopen it as a part doc
    // instead of failing on the format sniffer (Bug N-4 — import_part rejected the very
    // extension save_part writes). Route BEFORE taking the lock (doc_open locks g_mtx).
    if (fmt.empty() && is_stepplus_path(path)) {
        if (into.empty())
            return doc_open(path, as_solid, false, false, false, {}, nullptr, {}, with_exact);
        // Import a native .step+ INTO an existing doc for assembly (Issue 2). Native is the
        // recommended save format, yet it used to be the one format you couldn't assemble from
        // (the caller had to re-export every part to plain STEP/BREP first). We open the
        // container as a throwaway doc, bake its compiled solids into an embedded-BREP import
        // feature on `into` (the same representation a STEP import uses — survives source
        // deletion), then discard the temp doc. Routed before the lock: doc_open locks g_mtx.
        json opened = doc_open(path, as_solid);
        const std::string tmp_id = opened.value("doc_id", std::string());
        if (tmp_id.empty())
            throw OpError("import_failed", "import_file: could not open .step+ container",
                          {{"path", path}});
        struct CloseImportedDoc {
            std::string id;
            ~CloseImportedDoc() {
                try { doc_close(id); } catch (...) { }
            }
        } close_imported{tmp_id};
        const std::string stem = native_policy::path_utf8(std::filesystem::u8path(path).stem());
        std::string blob;
        std::size_t n = 0;
        {
            DocLock lk;
            Session& tmp = require_session(tmp_id);
            const auto shapes = gather_export_shapes(tmp);
            TopoDS_Compound comp;
            BRep_Builder bb;
            bb.MakeCompound(comp);
            for (const TopoDS_Shape& shp : shapes)
                if (!shp.IsNull()) { bb.Add(comp, shp); ++n; }
            if (n > 0) blob = shape_to_brep_b64(comp);
        }
        if (n == 0 || blob.empty())
            throw OpError("import_failed", "import_file: .step+ contained no solids to import",
                          {{"path", path}});
        DocLock lk;
        Session& s = require_session(into);
        const std::string fname = unique_feature_name(s, stem);  // Issue 10
        json params = {{"source_path", authored_path}, {"format", "step+"}, {"original_name", stem},
                       {"embedded_bodies", n}};
        params["embedded_brep"] = std::move(blob);
        apply_body_select(params);
        json ops = import_ops(fname, std::move(params));
        json resp = apply_ops_locked(s, -1, ops, /*coalesce=*/false, /*with_tess=*/true,
                                     /*reject_unknown=*/false, /*sketch_session=*/0, with_exact,
                                     /*preview_through=*/{}, !asked("compact_tree"), &ops);
        resp["doc_id"] = s.doc_id;
        if (asked("compact_tree")) name_features_only(s.doc, resp);
        return resp;
    }

    DocLock lk;
    if (path.empty())
        throw OpError("invalid_op", "import_file: 'path' is required", {{"reason", "missing path"}});
    // Resolve the format up front so a bad extension errors before we touch a session.
    std::string f = fmt.empty() ? detect_format(path) : fmt;
    const std::string stem = native_policy::path_utf8(std::filesystem::u8path(path).stem());
    auto quality = ::geom::default_display_quality();
    if (f == "step" && body_select.is_object() && body_select.contains("display_quality")) {
        if (!into.empty() || !body_select["display_quality"].is_string() ||
            !::geom::display_quality_parse(body_select["display_quality"].get<std::string>(), quality))
            throw OpError("invalid_op", "import_file: display_quality requires a new STEP part "
                                        "and draft, standard or fine");
    }
    if (f == "scad") {
        json params = scad::import_project(authored_path);
        Session& target = into.empty()
            ? new_part_session_locked(stem.empty() ? std::string("Imported") : stem)
            : require_session(into);
        // The new session is registered while its document lock is held. If any
        // stage fails, remove it before releasing that lock.
        FailedImportCleanup cleanup{&target, into.empty()};
        const std::string name = unique_feature_name(target, stem.empty() ? "OpenSCAD" : stem);
        json ops = json::array();
        if (params.contains("native_projection")) {
            const json restored = scad::restore_native(params);
            if (restored.value("ok", false)) {
                const json equations = params["native_projection"]["document"]
                    .value("equations", json::object());
                if (!into.empty() && target.doc.value("equations", json::object()) != equations)
                    throw OpError("import_failed", "managed SCAD equations conflict with the target document");
                if (into.empty() && equations.contains("globals") && equations["globals"].is_array())
                    for (const auto& global : equations["globals"])
                        ops.push_back({{"op", "eq_set"}, {"name", global.at("name")},
                                       {"expr", global.at("expr")}});
            }
        }
        ops.push_back(json{{"op", "add_feature"},
            {"feature", {{"type", "scad"}, {"name", name}, {"params", std::move(params)},
                         {"refs", json::object()}}}});
        json resp = apply_ops_locked(target, -1, ops, false, /*with_tess=*/true,
                                     /*reject_unknown=*/false, /*sketch_session=*/0, with_exact);
        if (resp.contains("rejected_tree")) {
            std::string message = "SCAD import failed";
            const json rebuild = resp.value("rebuild", json::object());
            const json statuses = rebuild.value("feature_status", json::array());
            if (statuses.is_array()) for (const auto& status : statuses) {
                if (!status.is_object() || status.value("ok", true) ||
                    !status.contains("error") || !status["error"].is_string()) continue;
                message += ": " + status["error"].get<std::string>();
            }
            throw OpError("import_failed", message,
                          {{"rebuild", rebuild}, {"rejected_tree", resp["rejected_tree"]}});
        }
        resp["doc_id"] = target.doc_id;
        resp["import_fidelity"] = "faceted";
        resp["history_recovered"] = false;
        cleanup.armed = false;
        return resp;
    }

    // SolidWorks / Parasolid / NX: the most exact lane that works here (sldprt_native.h) — the
    // part's own Parasolid body read natively, SolidWorks COM or NX -> STEP, or the saved
    // display tessellation (modern SLDPRT/SLDASM only).
    std::string import_path_ = path;
    bool solidworks_tessellation = false;
    std::optional<SolidWorksSource> sw_source;
    const bool nx_source = f == "nx";
    if (f == "sldprt" || f == "sldasm" || f == "x_t" || f == "x_b" || f == "nx") {
        sw_source = f == "nx" ? resolve_nx_source(path) : resolve_solidworks_source(path, f);
        import_path_ = sw_source->path;
        f = sw_source->format;
        solidworks_tessellation = sw_source->fidelity == "saved_display_tessellation";
    }

    json params = {{"source_path", native_policy::authored_reference(import_path_)},
                   {"format", f}, {"original_name", stem}};
    if (solidworks_tessellation) {
        params["import_fidelity"] = "saved_display_tessellation";
        params["editable_as"] = "baked_brep";
    } else if (sw_source) {
        params["import_fidelity"] = sw_source->fidelity;
    }
    if (as_solid) params["as_solid"] = true;
    apply_body_select(params);
    // BAKE the geometry into the feature at import time so a saved .step+ no longer
    // depends on the source file surviving on disk (Bug N-8). We read the source ONCE
    // here, serialize all imported solids to a lossless BREP blob, and carry it in the
    // feature params. The compiler prefers this embedded geometry; source_path stays as
    // provenance and a rebuild fallback. Fail-soft: if the read throws, we leave the
    // feature path-only (the compiler will then read the source as before).
    std::vector<std::string> import_warnings;
    std::string mesh_reference;  // why the mesh opens as a reference; empty: as a body
    try {
        int source_units = 0;
        auto bodies = import_bodies(import_path_, f, &import_warnings, &source_units);
        // DWG/DXF/SAT drawing units: exports back to those formats default to them, so a
        // revision returns to its author in the unit system they drew in.
        if (source_units > 0) params["source_units"] = source_units;
        TopoDS_Compound comp;
        BRep_Builder bb;
        bb.MakeCompound(comp);
        std::size_t n = 0;
        json embedded_names = json::array();
        for (auto& [bname, shp] : bodies) {
            if (shp.IsNull()) continue;
            bb.Add(comp, shp);
            ++n;
            embedded_names.push_back(bname);
        }
        if (n > 0) {
            std::string blob = shape_to_brep_b64(comp);
            if (!blob.empty()) {
                require_savable_geometry(
                    blob.size() + (into.empty() ? 0 : geometry_text_bytes(require_session(into).doc)));
                params["embedded_brep"] = std::move(blob);
                params["embedded_bodies"] = n;
                params["embedded_body_names"] = std::move(embedded_names);
            }
        }
    } catch (const OpError& e) {
        // A large open mesh (typically a scan) is refused by the sewing limit; STL/OBJ/PLY
        // open as a mesh reference instead of a body. Other failures leave it path-only.
        if (e.code == "mesh_too_large" || e.code == "geometry_too_large") {
            if (f != "stl" && f != "obj" && f != "ply") throw;
            mesh_reference =
                e.code == "geometry_too_large"
                    ? "with a body from it the part would be too large to save. Model against it, or "
                      "import a coarser mesh to get a body."
                : e.detail.value("reason", std::string()) == "memory"
                    ? "a body from it " + e.detail.value("need", std::string()) +
                          ". Model against it, or import a coarser mesh to get a body."
                    : "the mesh is open or not a single closed shell, and meshes over " +
                          std::to_string(kMaxSewnMeshTriangles) +
                          " triangles are not sewn into a body. Model against it, or close and "
                          "simplify it to import a body.";
        }
    } catch (...) {
        // leave path-only; compiler falls back to source_path
    }
    Session* s = nullptr;
    if (!into.empty())
        s = &require_session(into);  // append to an existing C++ session
    else {
        s = &new_part_session_locked(stem.empty() ? std::string("Imported") : stem);
        if (f == "step") s->display_quality = quality;
    }
    if (!mesh_reference.empty()) {
        FailedImportCleanup cleanup{s, into.empty()};
        json resp = mesh_ref_add_locked(*s, {{"path", path}, {"name", stem}});
        cleanup.armed = false;
        resp["import_fidelity"] = "mesh_reference";
        resp["warnings"] = json::array({
            "Opened as a mesh reference (" + std::to_string(resp.value("triangles", 0)) +
            " triangles): " + mesh_reference});
        return resp;
    }

    // Uniquify the feature name against the target doc (Issue 10) so repeated imports of the
    // same file don't all share one name (and trip the duplicate-name warning every time).
    const std::string fname = unique_feature_name(*s, stem.empty() ? std::string("Imported") : stem);
    const json body_names = params.value("embedded_body_names", json::array());
    const bool compact_step = f == "step" && asked("compact_step");
    const bool compact = compact_step || asked("compact_tree");
    json ops = import_ops(fname, std::move(params));
    json resp = apply_ops_locked(*s, -1, ops, /*coalesce=*/false, /*with_tess=*/true,
                                 /*reject_unknown=*/false, /*sketch_session=*/0, with_exact,
                                 /*preview_through=*/{}, !compact, &ops);
    resp["doc_id"] = s->doc_id;
    if (compact) name_features_only(s->doc, resp);
    if (f == "step") {
        if (compact_step) {
            resp["display_quality"] = ::geom::display_quality_name(s->display_quality);
            if (resp.contains("tess") && resp["tess"].contains("bodies")) {
                auto& tess = resp["tess"];
                resp["body_count"] = tess["bodies"].size();
                if (tess["bodies"].size() > 64) {
                    tess["bodies_omitted"] = tess["bodies"].size();
                    tess.erase("bodies");
                }
            }
        }
        json stale = stale_step_export(import_path_);
        if (!stale.is_null()) {
            import_warnings.push_back(stale.at("message").get<std::string>());
            resp["stale_export"] = std::move(stale);
        }
    }
    if (sw_source) {
        for (const std::string& n : sw_source->notes) import_warnings.push_back(n);
        resp["import_fidelity"] = sw_source->fidelity;
        resp["feature_resolved"] = false;
        if (!sw_source->provenance.empty())
            resp[nx_source ? "nx_source" : "solidworks_source"] = sw_source->provenance;
        if (nx_source && f == "nx_assembly")
            resp["component_names"] = body_names;
    }
    if (!import_warnings.empty()) resp["warnings"] = import_warnings;
    if (solidworks_tessellation) {
        resp["import_fidelity"] = "saved_display_tessellation";
        resp["feature_resolved"] = false;
        resp["editable_as"] = "baked_brep";
        resp["component_names"] = body_names;
        resp["warning"] =
            "Imported the SolidWorks saved display tessellation (not the original parametric "
            "feature tree/B-rep). Geometry is baked into this native document and can be edited, "
            "exported, and simulated; use SolidWorks feature resolution or STEP when exact "
            "analytic surfaces are required.";
    }
    return resp;
}

// Slug a string the SAME way engine/vendor_parts.py::slug does: trim whitespace, collapse every
// run of chars outside [A-Za-z0-9_.-] to a single '-', strip leading/trailing '-', lowercase;
// empty -> "part". Used to rebuild the vendor index key `slug(supplier)::slug(part_number)`.
static std::string vendor_slug(const std::string& v) {
    size_t b = v.find_first_not_of(" \t\r\n");
    size_t e = v.find_last_not_of(" \t\r\n");
    std::string s = (b == std::string::npos) ? std::string() : v.substr(b, e - b + 1);
    std::string t;
    bool prev_dash = false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (ok) { t += c; prev_dash = false; }
        else if (!prev_dash) { t += '-'; prev_dash = true; }
    }
    size_t lb = t.find_first_not_of('-');
    size_t le = t.find_last_not_of('-');
    t = (lb == std::string::npos) ? std::string() : t.substr(lb, le - lb + 1);
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return t.empty() ? std::string("part") : t;
}

// Insert a registered supplier/vendor CAD part as an `import` feature (port of
// engine/vendor_parts.py::_vendor_part_insert, which is now removed from the Python worker — the
// doc mutation lives here). The vendor REGISTRY stays in Python (register/list/context write
// %APPDATA%/Chudware/vendor_parts/index.json); this reads that SAME index, resolves the cached CAD
// path + metadata, and applies an import op carrying the vendor_* params verbatim. `into` empty ->
// mint a new part doc. Throws OpError on a missing index / unknown part / missing CAD file.
json doc_vendor_part_insert(const std::string& into, const std::string& supplier,
                            const std::string& part_number, const std::string& name) {
    DocLock lk;
    // %APPDATA%/Chudware/vendor_parts/index.json (mirror of engine/paths.py::appdata_root()).
    // Resolve %APPDATA%/Chudware (Windows) or $XDG_DATA_HOME|~/.local/share /Chudware (POSIX) —
    // mirrors agent/paths.cpp::appdata_root() so the core and host agree on the data dir.
    std::filesystem::path chudware_root;
#ifdef _WIN32
    const char* appdata = std::getenv("APPDATA");
    if (appdata && appdata[0]) {
        chudware_root = std::filesystem::path(appdata) / "Chudware";
    } else {
        const char* home = std::getenv("USERPROFILE");
        chudware_root = std::filesystem::path(home && home[0] ? home : ".") / "AppData" / "Roaming" /
                     "Chudware";
    }
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0])
        chudware_root = std::filesystem::path(xdg) / "Chudware";
    else if (const char* home = std::getenv("HOME"); home && home[0])
        chudware_root = std::filesystem::path(home) / ".local" / "share" / "Chudware";
    else
        chudware_root = std::filesystem::path(".") / "Chudware";
#endif
    const std::filesystem::path index = chudware_root / "vendor_parts" / "index.json";
    if (!std::filesystem::exists(index))
        throw OpError("invalid_op", "vendor_part_insert: no vendor parts registered",
                      {{"reason", "no vendor index"}, {"index", index.string()}});

    json idx;
    try {
        std::ifstream in(index);
        in >> idx;
    } catch (const std::exception& ex) {
        throw OpError("invalid_op",
                      std::string("vendor_part_insert: cannot read index: ") + ex.what(),
                      {{"reason", "bad index"}});
    }
    const std::string key = vendor_slug(supplier) + "::" + vendor_slug(part_number);
    if (!idx.is_object() || !idx.contains(key))
        throw OpError("invalid_op", "vendor part not registered: " + supplier + " " + part_number,
                      {{"reason", "unknown part"}, {"supplier", supplier},
                       {"part_number", part_number}});
    const json& rec = idx[key];
    std::string cad_path = rec.value("cad_path", std::string());
    if (cad_path.empty() || !std::filesystem::exists(cad_path))
        throw OpError("invalid_op",
                      "registered CAD file is missing for " + supplier + " " + part_number,
                      {{"reason", "missing cad file"}, {"cad_path", cad_path}});

    std::string feat_name = !name.empty()
                                ? name
                                : (rec.value("supplier", std::string()) + " " +
                                   rec.value("part_number", std::string()));
    std::string fmt = rec.value("cad_format", std::string());
    // Same SolidWorks / Parasolid lane order as doc_import_file (sldprt_native.h).
    std::string import_path_ = cad_path;
    bool solidworks_tessellation = false;
    if (fmt == "sldprt" || fmt == "sldasm" || fmt == "x_t" || fmt == "x_b" || fmt == "nx") {
        const SolidWorksSource sw =
            fmt == "nx" ? resolve_nx_source(cad_path) : resolve_solidworks_source(cad_path, fmt);
        import_path_ = sw.path;
        fmt = sw.format;
        solidworks_tessellation = sw.fidelity == "saved_display_tessellation";
    }
    const std::string original = rec.value("description", std::string()).empty()
                                     ? feat_name
                                     : rec.value("description", std::string());
    json params = {{"source_path", import_path_},
                   {"format", fmt.empty() ? detect_format(cad_path) : fmt},
                   {"original_name", original},
                   {"vendor_supplier", rec.value("supplier", std::string())},
                   {"vendor_part_number", rec.value("part_number", std::string())},
                   {"vendor_product_url", rec.value("product_url", std::string())}};
    if (solidworks_tessellation) {
        params["import_fidelity"] = "saved_display_tessellation";
        params["editable_as"] = "baked_brep";
    }
    json ops = json::array({json{
        {"op", "add_feature"},
        {"feature",
         {{"type", "import"}, {"name", feat_name}, {"params", params}, {"refs", json::object()}}}}});

    Session* s = nullptr;
    if (!into.empty())
        s = &require_session(into);
    else
        s = &new_part_session_locked(feat_name.empty() ? std::string("Vendor Part") : feat_name);

    json resp = apply_ops_locked(*s, -1, ops, /*coalesce=*/false);
    resp["doc_id"] = s->doc_id;
    resp["vendor_part"] = rec;
    return resp;
}

json mesh_read_raw(const std::string& path, const std::string& fmt) {
    if (path.empty())
        throw OpError("invalid_op", "mesh_read_raw: 'path' is required",
                      {{"reason", "missing path"}});
    if (!std::filesystem::exists(std::filesystem::u8path(path)))
        throw OpError("import_failed", "mesh_read_raw: file not found: " + path, {{"path", path}});
    const std::string f = fmt.empty() ? detect_format(path) : fmt;
    json objects = json::array();
    for (const auto& [name, m] : read_mesh_raw(path, f)) {
        json o;
        o["name"] = name;
        o["verts"] = m.verts;  // 3*N doubles (float32 source widened — exact)
        o["tris"] = m.tris;    // 3*M uint32 (0-based)
        objects.push_back(std::move(o));
    }
    return json{{"objects", std::move(objects)}, {"format", f}};
}

json doc_formats() {
    // Stateless — no session needed (the format matrix is a static registry). Byte-parity
    // with engine/doc/formats.py::list_formats (test_formats_registry pins the oracle dump).
    json formats = json::array();
    for (const FormatInfo& fi : format_registry()) {
        formats.push_back(json{{"fmt", fi.fmt},
                               {"label", fi.label},
                               {"exts", fi.exts},
                               {"lane", fi.lane},
                               {"can_import", fi.can_import},
                               {"can_export", fi.can_export}});
    }
    return json{{"formats", std::move(formats)}};
}

// Bake any import feature that still carries only a source_path reference into a
// self-contained `embedded_brep` blob, so the saved .step+ survives the source file
// being deleted (Bug N-8 insurance — covers parts imported before embedding existed, or
// where the import-time embed fail-softed). Reads the SOURCE file; if it is gone we leave
// the feature as-is (nothing we can do without geometry). Returns the number baked.
static int bake_import_features(json& doc) {
    if (!doc.contains("features") || !doc["features"].is_array()) return 0;
    int baked = 0;
    for (json& feat : doc["features"]) {
        if (!feat.is_object() || feat.value("type", std::string()) != "import") continue;
        // Params may be nested (canonical {params}) or flat — write/read either shape.
        json* dst = (feat.contains("params") && feat["params"].is_object()) ? &feat["params"]
                                                                            : &feat;
        auto has_embed = [&](const json& o) {
            auto it = o.find("embedded_brep");
            return it != o.end() && it->is_string() && !it->get<std::string>().empty();
        };
        if (has_embed(feat) || has_embed(*dst)) continue;  // already self-contained
        auto get_str = [&](const char* k) -> std::string {
            if (dst->contains(k) && (*dst)[k].is_string()) return (*dst)[k].get<std::string>();
            if (feat.contains(k) && feat[k].is_string()) return feat[k].get<std::string>();
            return std::string();
        };
        const std::string src = get_str("source_path");
        if (src.empty() || !std::filesystem::exists(std::filesystem::u8path(src))) continue;
        std::string ifmt = get_str("format");
        try {
            if (ifmt.empty()) ifmt = detect_format(src);
            auto bodies = import_bodies(src, ifmt);
            TopoDS_Compound comp;
            BRep_Builder bb;
            bb.MakeCompound(comp);
            std::size_t n = 0;
            for (auto& [bname, shp] : bodies)
                if (!shp.IsNull()) { bb.Add(comp, shp); ++n; }
            if (n == 0) continue;
            std::string blob = shape_to_brep_b64(comp);
            if (blob.empty()) continue;
            require_savable_geometry(geometry_text_bytes(doc) + blob.size());
            (*dst)["embedded_brep"] = std::move(blob);
            (*dst)["embedded_bodies"] = n;
            ++baked;
        } catch (...) {
            // unreadable source — leave path-only
        }
    }
    return baked;
}

namespace {
// `display_mesh` in cache.json. Builds that wrote none drew extruded spline walls as holes
// (faces without triangles), so their saved mesh is used only if every face has some.
constexpr int kDisplayMesh = 2;

// Whether the chunks in [pos, end) hold a face without triangles, or are malformed.
bool aicm_has_empty_face(std::string_view blob, std::size_t pos, std::size_t end) {
    auto le = [&](std::size_t at, int bytes) -> uint64_t {
        uint64_t v = 0;
        for (int i = 0; i < bytes; ++i)
            v |= static_cast<uint64_t>(static_cast<unsigned char>(blob[at + i])) << (8 * i);
        return v;
    };
    while (end - pos >= 12) {
        const uint64_t len = le(pos + 4, 8);
        const std::size_t payload = pos + 12;
        if (len > end - payload) return true;
        const std::size_t next = payload + static_cast<std::size_t>(len);
        if (blob.compare(pos, 4, "PROT") == 0) {  // a shared part mesh: id, then its own chunks
            if (len < 4 || aicm_has_empty_face(blob, payload + 4, next)) return true;
        } else if (blob.compare(pos, 4, "FACE") == 0) {
            constexpr std::size_t kRow = 13, kTriCount = 8;
            if (len < 4 || le(payload, 4) > (len - 4) / kRow) return true;
            for (std::size_t row = payload + 4, n = le(payload, 4); n > 0; --n, row += kRow)
                if (le(row + kTriCount, 4) == 0) return true;
        }
        pos = next;
    }
    return false;
}

bool saved_mesh_complete(const json& header, std::string_view aicm) {
    return header.value("display_mesh", 1) >= kDisplayMesh ||
           (aicm.size() >= 12 && !aicm_has_empty_face(aicm, 12, aicm.size()));
}
}  // namespace

// What an assembly's geometry.step is made of: each body's content identity and placement.
// Empty when a body has no trustworthy identity.
static std::string assembly_step_bodies(const AssemblyResult& ar) {
    std::string out;
    for (const AsmBodyOut& body : ar.bodies) {
        if (body.mesh_key.empty()) return {};
        out += body.mesh_key;
        out += '\0';
        out.append(reinterpret_cast<const char*>(body.transform.data()),
                   body.transform.size() * sizeof(double));
    }
    return out;
}

// Regenerate derived build state only for a complete solve. A failed part is
// rejected before touching the prior entries; neither an explicit save nor an
// open-time writeback may replace the last recoverable full state with a prefix.
//
// `persisted_doc_hash` keys cache-only writeback to the authored document bytes,
// even if a cold build corrected the in-memory tree. An ordinary save keys to
// the tree it actually writes.
static json persist_build_state(Session& s, const std::string& target, const json& saved_doc,
                                const std::string* persisted_doc_hash,
                                bool refresh_assembly = true, bool recovery_sources = false,
                                const std::string& requested_cache = {},
                                std::string* step_bodies = nullptr) {
    const std::string cache_policy = requested_cache.empty() ? s.save_cache_policy : requested_cache;
    json cache_diag = {{"written", false}, {"entries", json::array()}};
    const bool is_part =
        s.doc.is_object() && s.doc.value("schema", std::string()) == "aicad.part/1";
    if (is_part) {
        const CompileResult& cr = ensure_compiled(s);
        if (!cr.ok || s.cache_trust == "unverified") {
            cache_diag["skipped_reason"] = cr.ok ? "unverified" : "feature_failed";
            json failed = json::array();
            for (const FeatureStatus& st : cr.statuses)
                if (!st.ok) failed.push_back(st.id);
            if (!failed.empty()) cache_diag["failed_features"] = std::move(failed);
            return cache_diag;
        }
    }
    drop_build_entries(s);
    try {
        if (!is_part && s.cache_trust == "unverified") {
            if (s.unverified_source_doc &&
                stepplus_doc_hash(s.doc) == s.unverified_materialized_hash)
                s.doc = *s.unverified_source_doc;
            s.unverified_source_doc.reset();
            s.unverified_materialized_hash.clear();
            s.compile_cache = make_compile_cache();
            s.ckpt_memo = {};
            s.compiled.reset();
            s.compiled_rev = -1;
            s.asm_result.reset();
            s.cached_assembly_response = json();
            native_policy::CacheRecomputeScope scope;
            if (s.is_assembly()) rebuild_assembly(s);
            else ensure_compiled(s);
            s.cache_trust = "verified";
        }
        if (is_part) {
            const CompileResult& cr = ensure_compiled(s);
            json failed = json::array();
            for (const FeatureStatus& st : cr.statuses)
                if (!st.ok) failed.push_back(st.id);
            const std::string doc_hash = persisted_doc_hash ? *persisted_doc_hash
                                                            : stepplus_doc_hash(s.doc);
            const bool same_shapes = s.saved_shapes_source.lock() == s.compiled;
            const bool same_file = (same_shapes || s.ckpt_memo.bytes) && s.file_stamp.valid &&
                                   !s.path.empty() && s.file_stamp == stepplus_file_stamp(s.path);
            std::size_t budget = 0;
            if (cr.ok && failed.empty() && !cr.aicm.empty()) {
                // Solved bodies (exact B-rep, no triangulation): an assembly loads this part
                // as a component, and a reopen without checkpoints hydrates its session,
                // without re-running compile_document. Encoded before the STEP writer, which
                // changes flags of the shapes.
                std::string brep, geometry_step;
                if (same_file && same_shapes) {
                    brep = s.saved_brep.read_matching(s.path, "cache.brep");
                    geometry_step = s.saved_step.read_matching(s.path, "geometry.step");
                }
                if (brep.empty()) brep = brep_cache_encode(cr.shapes);
                // An assembly or an open without it builds the part again, so it must not keep a
                // large import from being saved.
                budget = stepplus_optional_cache_budget(s.doc, s.extra_entries, s.large_entries);
                if (brep.size() <= budget) s.extra_entries["cache.brep"] = std::move(brep);
                else cache_diag["dropped"].push_back({{"entry", "cache.brep"}, {"reason", "budget"},
                                                      {"bytes", brep.size()}, {"budget_bytes", budget}});
                // geometry.step: the AP214 snapshot foreign CAD opens (contracts/stepplus.md
                // §1). The bodies are the ones this fully-ok rebuild just produced. Writing it
                // takes the most memory of a save, so the reply below is made after it.
                if (geometry_step.empty()) geometry_step = stepplus_geometry_step_bytes(cr.shapes);
                if (!cr.shapes.empty() && geometry_step.empty())
                    throw std::runtime_error("failed to serialize complete geometry.step");
                if (!geometry_step.empty()) s.extra_entries["geometry.step"] = std::move(geometry_step);
                // The saved reply keeps `exact` only when this compile already has it: the
                // integration is 0.5-1 s on a large part and a GUI build never asks for it.
                // A warm open that wants it computes it from the hydrated session.
                json cached = ops_response(s, cr, json::object(), /*with_tess=*/true, nullptr,
                                           /*with_exact=*/!cr.exact_stats.is_null(),
                                           /*with_tree=*/false);
                cached["tree"] = without_geometry_text(s.doc);  // document.json has the text
                if (cached.contains("tess") && cached["tess"].is_object()) {
                    cached["tess"].erase("aicm_path");  // machine/temp-specific
                    cached["tess"].erase("mesh_error");
                }
                cached.erase("mesh_error");
                cached["cache_body_names"] = json::array();
                for (const auto& body : cr.bodies_info)
                    cached["cache_body_names"].push_back(body.name);
                // `solved: true` is the crash-safety gate: it is ONLY ever written here, after
                // a fully-ok rebuild, and both writers are atomic (tmp+rename) — a crash mid-
                // rebuild can never persist a half-built cache. Readers treat absence as false.
                json header = {{"engine", stepplus_cache_engine_key()},
                               {"doc_hash", doc_hash},
                               {"solved", true},
                               // cache.aicm is a DISPLAY mesh, so the tier it was meshed at
                               // is part of its validity (contracts/doc_ops.md §7).
                               {"display_quality",
                                ::geom::display_quality_name(s.display_quality)},
                               {"display_mesh", kDisplayMesh},
                               {"response", std::move(cached)}};
                if (has_scad_feature(s.doc)) header["scad_runtime"] = s.scad_cache_identity;
                s.extra_entries["cache.json"] = header.dump();
            } else {
                // Empty documents have no display mesh but can still have checkpoints.
                cache_diag["skipped_reason"] = cr.ok ? "empty_mesh" : "feature_failed";
                if (!failed.empty()) cache_diag["failed_features"] = failed;
            }
            budget = stepplus_optional_cache_budget(s.doc, s.extra_entries, s.large_entries);
            // Build checkpoints (cache.ckpt): the incremental-rebuild state that makes the
            // first edit after reopen execute only the affected tail.
            json ckpt_report;
            if (cache_policy != "full") {
                ckpt_report = {{"written", false}, {"reason", "cache_policy"},
                               {"cache", cache_policy}};
            } else if (!inc_rebuild_enabled()) {
                ckpt_report = {{"written", false}, {"reason", "inc_rebuild_disabled"}};
            } else {
                const uint64_t stamp = compile_cache_stamp(*s.compile_cache);
                util::BytePieces blob;
                if (same_file && s.ckpt_memo.bytes && s.ckpt_memo_stamp == stamp &&
                    s.ckpt_memo_doc_hash == doc_hash && s.ckpt_memo.bytes <= budget)
                    blob = util::BytePieces::of(s.ckpt_memo.read_matching(s.path, "cache.ckpt"));
                if (!blob.empty()) {
                    ckpt_report = s.ckpt_memo_report;
                } else {
                    blob = compile_cache_encode(
                        *s.compile_cache, s.doc, env_from_doc(s.doc), s.display_quality,
                        stepplus_cache_engine_key(), doc_hash, budget, ckpt_report);
                    s.ckpt_memo = {};
                    // Re-encode a trimmed set when a later save has more room.
                    if (!blob.empty() && ckpt_report.value("reason", std::string()) != "budget") {
                        s.ckpt_memo.remember(blob);
                        s.ckpt_memo_report = ckpt_report;
                        s.ckpt_memo_stamp = stamp;
                        s.ckpt_memo_doc_hash = doc_hash;
                    }
                }
                if (!blob.empty()) s.large_entries["cache.ckpt"] = std::move(blob);
            }
            cache_diag["checkpoints"] = std::move(ckpt_report);
            if (cache_policy == "none") {
                cache_diag["skipped_reason"] = "cache_policy";
            } else if (cr.ok && failed.empty() && !cr.aicm.empty()) {
                // Allocate the remaining budget to display only after checkpoint
                // encoding has reserved the solved incremental state.
                budget = stepplus_optional_cache_budget(s.doc, s.extra_entries, s.large_entries);
                if (cr.aicm.size() <= budget) {
                    const auto mesh = cr.aicm.shared();
                    s.large_entries["cache.aicm"] = util::BytePieces::lent(
                        {reinterpret_cast<const char*>(mesh->data()), mesh->size()}, mesh);
                } else {
                    json header = json::parse(s.extra_entries["cache.json"]);
                    header["aicm"] = "budget";
                    s.extra_entries["cache.json"] = header.dump();
                    cache_diag["skipped_reason"] = "budget";
                    cache_diag["dropped"].push_back({{"entry", "cache.aicm"}, {"reason", "budget"},
                                                     {"bytes", cr.aicm.size()}, {"budget_bytes", budget}});
                }
            }
        } else if (s.doc.is_object() && s.doc.value("schema", std::string()) == "aicad.asm/1") {
            // Ordinary saves refresh descendants; snapshots only use their captured solve.
            if (refresh_assembly) ensure_assembly_current(s);
            // Assembly persisted-geometry cache: the solved, tessellated scene + the component
            // fingerprints it was built from. doc_open replays it only when the doc hash,
            // engine key AND every component file (path+size+mtime) are unchanged — display-
            // only, asm_result stays empty until the first interactive op lazily rebuilds.
            const AssemblyResult& ar = *s.asm_result;
            json failed = json::array();
            for (const AsmComponentStatus& cs : ar.component_status)
                if (!cs.ok) failed.push_back(cs.id);
            if (!asm_fingerprints_match(s.doc, component_source_base(s), s.asm_sources) &&
                !(recovery_sources && asm_live_fingerprints_match(
                    s.doc, component_source_base(s), s.asm_sources))) {
                // Live geometry is not the geometry identified by the on-disk
                // sources. Do not put either a solved display or geometry.step
                // beside disk fingerprints that would falsely certify it.
                cache_diag["skipped_reason"] = "live_sources_unsaved";
            } else if (ar.bodies.empty()) {
                cache_diag["skipped_reason"] = "empty_mesh";
            } else if (!failed.empty()) {
                cache_diag["skipped_reason"] = "component_failed";
                cache_diag["failed_components"] = failed;
            } else if (!ar.converged) {
                cache_diag["skipped_reason"] = "not_converged";
            } else if (!ar.complete) {
                cache_diag["skipped_reason"] = "incomplete";
            } else {
                // geometry.step for an assembly is the placed set: each component body in
                // world coordinates, exactly as gather_export_shapes feeds every other
                // writer (an assembly doc has no features of its own). A body placed more
                // than once is written once and placed per occurrence.
                // The key and the bytes describe this one solve: nothing refreshes it here.
                std::string geometry_step, bodies_key = assembly_step_bodies(ar);
                if (!s.saved_step_bodies.empty() && s.file_stamp.valid && !s.path.empty() &&
                    s.saved_step_bodies == bodies_key &&
                    s.file_stamp == stepplus_file_stamp(s.path))
                    geometry_step = s.saved_step.read_matching(s.path, "geometry.step");
                if (geometry_step.empty())
                    geometry_step = stepplus_geometry_step_bytes(
                        gather_export_shapes(s, nullptr, /*refresh=*/false), /*share_placed=*/true);
                if (step_bodies) *step_bodies = std::move(bodies_key);
                if (!geometry_step.empty())
                    s.extra_entries["geometry.step"] = std::move(geometry_step);
                std::string blob;
                json cached = ops_response_assembly(s, json::object(), /*with_tess=*/true, &blob);
                cached["tree"] = saved_doc;
                if (cached.contains("tess") && cached["tess"].is_object()) {
                    cached["tess"].erase("aicm_path");
                    cached["tess"].erase("mesh_error");
                }
                cached.erase("mesh_error");
                // A detached verification rebuild has no save destination. Use the
                // existing source base instead of trying to absolutize an empty path.
                const std::string base_dir = target.empty() ? component_source_base(s)
                    : native_policy::path_utf8(
                        std::filesystem::absolute(std::filesystem::u8path(target)).parent_path());
                json header = {{"engine", stepplus_cache_engine_key()},
                               {"doc_hash", persisted_doc_hash ? *persisted_doc_hash
                                                               : stepplus_doc_hash(saved_doc)},
                               {"solved", true},
                               // 2: cache.aicm places shared part meshes with PROT/INST
                               // (contracts/mesh_format.md §6). An engine that only knows
                               // 1 rebuilds instead of showing a display without them.
                               {"assembly_appearance", 2},
                               {"display_quality",
                                ::geom::display_quality_name(s.display_quality)},
                               {"display_mesh", kDisplayMesh},
                               {"components", rebase_assembly_fingerprints(
                                   s.asm_sources, component_source_base(s), base_dir, true)},
                               {"response", cached}};
                if (recovery_sources && s.extra_entries.count("recovery/assembly_sources.json")) {
                    header["recovery_sources_sha256"] =
                        util::sha256_hex(s.extra_entries.at("recovery/assembly_sources.json"));
                    header["recovery_base"] = base_dir;
                }
                if (!blob.empty()) {
                    s.extra_entries["cache.json"] = header.dump();
                    s.extra_entries["cache.aicm"] = std::move(blob);
                } else {
                    cache_diag["skipped_reason"] = "empty_mesh";
                }
            }
        }
    } catch (const std::exception& e) {
        drop_build_entries(s);
        cache_diag["skipped_reason"] = "error";
        cache_diag["error"] = e.what();
    } catch (...) {
        drop_build_entries(s);
        cache_diag["skipped_reason"] = "error";
        cache_diag["error"] = "unknown error while building the persisted cache";
    }
    return cache_diag;
}

static void refuse_failed_part_save(const CompileResult& cr) {
    json failed = json::array();
    for (const auto& st : cr.statuses)
        if (!st.ok) failed.push_back({{"id", st.id}, {"error", st.error}});
    throw OpError("rebuild_failed", "doc_save: feature history did not rebuild; existing file preserved",
                  {{"reason", "feature_failed"}, {"failed_features", std::move(failed)}});
}

// Saving an unverified display must validate the authored history in isolation.
// A failed solve leaves the live tree, its display, revision, and target archive
// untouched; a successful solve can be used directly by the subsequent writer.
static void require_savable_part(Session& s) {
    if (s.compiled && s.compiled_rev == s.revision && !s.compiled->ok)
        refuse_failed_part_save(*s.compiled);
    if (s.cache_trust != "unverified") {
        const CompileResult& cr = ensure_compiled(s);
        if (!cr.ok) refuse_failed_part_save(cr);
        return;
    }
    Session scratch;
    scratch.doc_id = s.doc_id;
    scratch.doc = s.unverified_source_doc &&
                          stepplus_doc_hash(s.doc) == s.unverified_materialized_hash
                      ? *s.unverified_source_doc : s.doc;
    scratch.revision = s.revision;
    scratch.path = s.path;
    scratch.native_source_path = s.native_source_path;
    scratch.project_dir = s.project_dir;
    scratch.display_quality = s.display_quality;
    {
        native_policy::CacheRecomputeScope scope;
        const CompileResult& cr = ensure_compiled(scratch);
        if (!cr.ok) refuse_failed_part_save(cr);
    }
    s.doc = std::move(scratch.doc);
    s.dirty = s.dirty || scratch.dirty;
    s.compiled = std::move(scratch.compiled);
    s.compiled_rev = s.revision;
    s.compiled_partial = false;
    s.compile_cache = std::move(scratch.compile_cache);
    s.ckpt_memo = {};
    s.last_good_display.reset();
    s.last_good_body_metadata = json();
    s.cache_trust = "verified";
    s.unverified_source_doc.reset();
    s.unverified_materialized_hash.clear();
}

// Bundle the exact live revisions used by the captured assembly solve. The
// signed cache header authenticates this manifest, which in turn hashes each
// embedded B-rep. Other assemblies never see these recovery-only sources.
static json capture_recovery_assembly_sources(Session& snapshot, const std::string& base,
                                               const AssemblyLiveSources& sources) {
    for (auto it = snapshot.extra_entries.begin(); it != snapshot.extra_entries.end();) {
        if (it->first == "recovery/assembly_sources.json" ||
            it->first.rfind("recovery/assembly_sources/", 0) == 0)
            it = snapshot.extra_entries.erase(it);
        else ++it;
    }
    json rows = json::array();
    std::map<std::string, std::string> breps;
    std::size_t brep_bytes = 0;
    std::set<std::string> included;
    if (snapshot.asm_sources.is_array()) for (const auto& fingerprint : snapshot.asm_sources) {
        auto path = std::filesystem::u8path(fingerprint.value("path", std::string()));
        if (path.empty()) continue;
        if (path.is_relative()) path = std::filesystem::u8path(base) / path;
        const std::string canonical = canonical_source_path(native_policy::path_utf8(path));
        auto found = sources.find(canonical);
        if (included.count(canonical)) continue;
        if (found == sources.end() || !found->second || !found->second->document ||
            found->second->doc_hash != fingerprint.value("doc_hash", std::string())) {
            if (fingerprint.value("live_unsaved", false))
                throw OpError("rebuild_failed", "recovery snapshot lost an assembly source revision",
                              {{"path", canonical}, {"doc_hash", fingerprint.value("doc_hash", "")}});
            continue;
        }
        included.insert(canonical);
        const auto& source = *found->second;
        json row = {{"path", canonical}, {"doc_id", source.source_doc_id},
                    {"revision", source.revision}, {"doc_hash", source.doc_hash},
                    {"base_file_stamp", source.base_file_stamp}, {"document", *source.document},
                    {"unverified", source.unverified}};
        if (source.part && source.part->ok && !source.part->shapes.empty()) {
            const std::string member = "recovery/assembly_sources/" + util::sha256_hex(canonical) + ".brep";
            std::string brep = brep_cache_encode(source.part->shapes);
            row["brep"] = member;
            row["brep_sha256"] = util::sha256_hex(brep);
            row["owner_map"] = source.part->owner_map;
            brep_bytes += brep.size();
            breps[member] = std::move(brep);
        }
        rows.push_back(std::move(row));
    }
    if (rows.empty()) return rows;
    const auto write_rows = [&] {
        snapshot.extra_entries["recovery/assembly_sources.json"] =
            json{{"schema", "chudware-assembly-recovery/1"}, {"sources", rows}}.dump();
    };
    write_rows();
    // Built bodies that do not fit are left out: recovery then builds the sources again. The limit of the
    // file does not count geometry.step, which the budget would.
    auto step = snapshot.extra_entries.extract("geometry.step");
    const std::size_t budget = stepplus_optional_cache_budget(snapshot.doc, snapshot.extra_entries);
    if (step) snapshot.extra_entries.insert(std::move(step));
    if (brep_bytes > budget) {
        for (auto& row : rows)
            for (const char* key : {"brep", "brep_sha256", "owner_map"}) row.erase(key);
        write_rows();
        breps.clear();
    }
    snapshot.extra_entries.merge(breps);
    return rows;
}

static std::shared_ptr<const AssemblyLiveSources> restore_recovery_assembly_sources(
        const std::map<std::string, std::string>& entries, bool verified) {
    const auto manifest = entries.find("recovery/assembly_sources.json");
    if (manifest == entries.end()) return {};
    bool authenticated = false;
    auto cache = entries.find("cache.json");
    if (verified && cache != entries.end()) {
        const json header = json::parse(cache->second);
        authenticated = header.value("recovery_sources_sha256", std::string()) ==
                        util::sha256_hex(manifest->second);
        if (!authenticated)
            throw OpError("io_error", "recovery assembly source manifest does not match its cache");
    }
    const json payload = json::parse(manifest->second);
    if (payload.value("schema", std::string()) != "chudware-assembly-recovery/1" ||
        !payload.contains("sources") || !payload["sources"].is_array())
        throw OpError("io_error", "invalid recovery assembly source manifest");
    auto sources = std::make_shared<AssemblyLiveSources>();
    for (const auto& row : payload["sources"]) {
        const std::string path = row.at("path").get<std::string>();
        if (path.empty() || !std::filesystem::u8path(path).is_absolute())
            throw OpError("io_error", "invalid recovery assembly source path");
        if (native_policy::rooted()) native_policy::authored_reference(path);
        auto source = std::make_shared<AssemblyLiveSource>();
        source->document = std::make_shared<const json>(row.at("document"));
        source->doc_hash = row.at("doc_hash").get<std::string>();
        if (source->doc_hash != stepplus_doc_hash(*source->document))
            throw OpError("io_error", "recovery assembly source document hash mismatch");
        source->source_doc_id = row.value("doc_id", std::string());
        source->revision = row.value("revision", -1L);
        source->base_file_stamp = row.value("base_file_stamp", json(nullptr));
        source->unsaved = true;
        source->unverified = !authenticated || row.value("unverified", false);
        if (authenticated && !source->unverified && row.contains("brep")) {
            const auto member = entries.find(row.at("brep").get<std::string>());
            if (member == entries.end() ||
                util::sha256_hex(member->second) != row.at("brep_sha256").get<std::string>())
                throw OpError("io_error", "recovery assembly source build state is missing or corrupt");
            auto part = std::make_shared<CompileResult>();
            part->ok = true;
            part->shapes = brep_cache_decode(member->second);
            part->owner_map = row.value("owner_map", json::object());
            source->part = std::move(part);
        }
        (*sources)[canonical_source_path(path)] = std::move(source);
    }
    return sources;
}

// Capture a committed revision briefly; all geometry encoding and archive I/O
// happens on the private session, without refreshing or rebuilding the live doc.
static json save_recovery_snapshot(const std::string& doc_id, const std::string& path) {
    DrawingSaveRevisions drawing_revisions;
    auto drawing_entries = drawings_for_source(doc_id, drawing_revisions);
    Session snapshot;
    std::shared_ptr<const AssemblyLiveSources> sources;
    std::string target;
    {
        DocLock lock;
        Session& live = require_session(doc_id);
        target = path.empty() ? live.path : path;
        if (target.empty())
            throw OpError("io_error", "doc_save: no path given and document has no current path",
                          {{"reason", "missing path"}});
        seed_cached_scratch(snapshot, live);
        // doc_save holds the path locks on both the current file and target.
        snapshot.file_stamp = live.file_stamp;
        snapshot.saved_shapes_source = live.saved_shapes_source;
        snapshot.saved_step = live.saved_step;
        snapshot.saved_brep = live.saved_brep;
        snapshot.saved_step_bodies = live.saved_step_bodies;
        snapshot.metadata_revision = live.metadata_revision;
        snapshot.asm_result = live.asm_result;
        snapshot.asm_sources = live.asm_sources;
        snapshot.asm_display = live.asm_display;
        sources = live.asm_source_versions ? live.asm_source_versions
                                           : assembly_sources_for_session(live);
        const bool assembly = live.is_assembly();
        const bool keep_assembly_cache = assembly && !live.asm_result;
        std::set<std::string> required_meshes;
        if (!assembly)
            for (const auto& ref : mesh_ref_entries(live))
                required_meshes.insert(std::string(kMeshRefPrefix) +
                                       ref.at("sha256").get<std::string>() + ".bin");
        for (const auto& [name, data] : live.extra_entries) {
            if (name.rfind("drawings/", 0) == 0 ||
                (!assembly && is_mesh_ref_member(name) && !required_meshes.count(name))) continue;
            const bool build_cache = name == "cache.json" || name == "cache.aicm" ||
                                     name == "cache.brep" || name == "cache.ckpt" ||
                                     name == "cache.provenance" || name == "geometry.step";
            if (!build_cache || keep_assembly_cache) snapshot.extra_entries.emplace(name, data);
        }
        // Even an attempted recovery snapshot may publish feature IDs to consumers.
        live.history_private_origin = false;
    }
    AssemblySourceScope source_scope(std::move(sources));
    // The handoff publisher is keyed by doc_id/revision. Never overwrite the live
    // viewport's mesh while serializing a snapshot on another thread.
    snapshot.doc_id = doc_id + "-snapshot-" +
        std::to_string(g_ckpt_seq.fetch_add(1, std::memory_order_relaxed));
    struct ReleaseSnapshot {
        Session& session;
        ~ReleaseSnapshot() {
            chudware::aicm_handoff::release_older_than(session.doc_id, session.revision + 1);
        }
    } release_snapshot{snapshot};

    const bool empty_geometry = !snapshot.is_assembly() &&
        (!snapshot.doc.contains("features") ||
         (snapshot.doc["features"].is_array() && snapshot.doc["features"].empty()));
    const bool current_build = snapshot.compiled && snapshot.compiled_rev == snapshot.revision &&
                               snapshot.compiled->ok && snapshot.cache_trust != "unverified";
    if (!snapshot.is_assembly() && !empty_geometry && !current_build) {
        if (snapshot.compiled && snapshot.compiled_rev == snapshot.revision && !snapshot.compiled->ok)
            refuse_failed_part_save(*snapshot.compiled);
        throw OpError("rebuild_failed",
                      "doc_save: recovery snapshot requires a complete verified build; existing file preserved",
                      {{"reason", "no_verified_build"}});
    }
    for (auto& [name, data] : drawing_entries)
        snapshot.extra_entries[name] = std::move(data);
    bake_import_features(snapshot.doc);
    json saved_doc;  // what an assembly is saved as; a part is saved as it is
    if (snapshot.is_assembly()) saved_doc = snapshot.doc;
    const std::string old_base = snapshot.is_assembly() ? component_source_base(snapshot) : std::string();
    json recovery_source_revisions = json::array();
    // A rooted (hosted cell) snapshot written outside the workspace, in the daemon's private
    // autosave directory, cannot hold workspace references relative to itself: it keeps the
    // authored references, and recovery reopens it bound to the original path, whose folder
    // they are relative to. Its build caches are keyed to the snapshot's folder, so they are
    // not written; recovery solves again.
    const auto target_dir = std::filesystem::absolute(std::filesystem::u8path(target)).parent_path();
    const bool keep_authored_refs = snapshot.is_assembly() && native_policy::rooted() &&
                                    !native_policy::inside_root(native_policy::path_utf8(target_dir));
    if (snapshot.is_assembly()) {
        // Recovery files move between tiers; references must not depend on the
        // transient snapshot directory.
        if (native_policy::rooted()) {
            if (!keep_authored_refs)
                rebase_component_paths(saved_doc, std::filesystem::u8path(old_base), target_dir);
        } else
            absolutize_component_paths(saved_doc, std::filesystem::u8path(old_base));
        const auto captured = AssemblySourceScope::current();
        if (captured) {
            for (const auto& row : capture_recovery_assembly_sources(snapshot, old_base, *captured))
                recovery_source_revisions.push_back({{"path", row["path"]}, {"doc_id", row["doc_id"]},
                    {"revision", row["revision"]}, {"doc_hash", row["doc_hash"]},
                    {"solved", row.contains("brep")}});
        }
    } else {
        for (const auto& ref : mesh_ref_entries(snapshot))
            mesh_ref_payload(snapshot, ref);
    }
    const json& authored = snapshot.is_assembly() ? saved_doc : snapshot.doc;
    require_savable_size(authored);

    json cache_diag = {{"written", false}, {"entries", json::array()}};
    if (empty_geometry && !current_build) {
        cache_diag["skipped_reason"] = "empty_geometry";
    } else if (keep_authored_refs) {
        for (const char* name : kBuildStateCaches) snapshot.extra_entries.erase(name);
        snapshot.extra_entries.erase("geometry.step");
        cache_diag["skipped_reason"] = "outside_workspace";
    } else if (!snapshot.is_assembly() ||
        (snapshot.asm_result && snapshot.cache_trust != "unverified" &&
         asm_live_fingerprints_match(snapshot.doc, old_base, snapshot.asm_sources))) {
        cache_diag = persist_build_state(snapshot, target, saved_doc, nullptr, false,
                                         snapshot.is_assembly());
    } else {
        // A warm-opened assembly may only have a persisted display, not an
        // AssemblyResult. Preserve it only when it still certifies this tree and
        // both the captured live sources and disk sources; never solve for autosave.
        bool reused = false;
        auto header = snapshot.extra_entries.find("cache.json");
        if (snapshot.cache_trust != "unverified" && header != snapshot.extra_entries.end() &&
            snapshot.extra_entries.count("cache.aicm")) {
            try {
                json cached = json::parse(header->second);
                if (cached.value("solved", false) &&
                    cached.contains("response") && cached["response"].is_object() &&
                    stepplus_cache_engine_matches(cached.value("engine", std::string())) &&
                    cached.value("doc_hash", std::string()) == stepplus_doc_hash(snapshot.doc) &&
                    asm_live_fingerprints_match(snapshot.doc, old_base, snapshot.asm_sources)) {
                    cached["doc_hash"] = stepplus_doc_hash(saved_doc);
                    cached["components"] = rebase_assembly_fingerprints(
                        snapshot.asm_sources, old_base,
                        native_policy::path_utf8(std::filesystem::absolute(
                            std::filesystem::u8path(target)).parent_path()), true);
                    const auto manifest = snapshot.extra_entries.find("recovery/assembly_sources.json");
                    if (manifest != snapshot.extra_entries.end()) {
                        cached["recovery_sources_sha256"] = util::sha256_hex(manifest->second);
                        cached["recovery_base"] = native_policy::path_utf8(std::filesystem::absolute(
                            std::filesystem::u8path(target)).parent_path());
                    } else {
                        cached.erase("recovery_sources_sha256");
                        cached.erase("recovery_base");
                    }
                    cached["response"]["tree"] = saved_doc;
                    header->second = cached.dump();
                    reused = true;
                }
            } catch (...) {}
        }
        if (!reused) {
            drop_build_entries(snapshot);
            cache_diag["skipped_reason"] = "no_current_solve";
        }
    }
    if (!recovery_source_revisions.empty())
        cache_diag["source_revisions"] = std::move(recovery_source_revisions);
    if (!snapshot.is_assembly() &&
        (cache_diag.value("skipped_reason", std::string()) == "feature_failed" ||
         cache_diag.value("skipped_reason", std::string()) == "unverified" ||
         cache_diag.value("skipped_reason", std::string()) == "error"))
        throw OpError("rebuild_failed", "doc_save: build state could not be persisted; existing file preserved",
                      {{"cache", cache_diag}});

    std::vector<std::string> dropped;
    std::string out = stepplus_save(authored, target, snapshot.extra_entries, &dropped, nullptr,
                                    nullptr, snapshot.large_entries);
    for (const auto& name : dropped) {
        snapshot.extra_entries.erase(name);
        snapshot.large_entries.erase(name);
        if (!cache_diag.contains("dropped")) cache_diag["dropped"] = json::array();
        cache_diag["dropped"].push_back({{"entry", name}, {"reason", "budget"}});
        if (name == "cache.aicm" && !cache_diag.contains("skipped_reason"))
            cache_diag["skipped_reason"] = "budget";
        if (name == "cache.ckpt" && cache_diag.contains("checkpoints")) {
            cache_diag["checkpoints"]["written"] = false;
            cache_diag["checkpoints"]["reason"] = "budget";
        }
    }
    for (const char* name : kBuildStateCaches) {
        if (!snapshot.extra_entries.count(name) && !snapshot.large_entries.count(name)) continue;
        cache_diag["entries"].push_back(name);
        if (std::string(name) == "cache.json") cache_diag["written"] = true;
    }
    json result = {{"path", out}, {"cache", std::move(cache_diag)}, {"preserve_path", true},
                   {"revision", snapshot.revision}, {"saved_revision", snapshot.revision},
                   {"metadata_revision", snapshot.metadata_revision}};
    const json rollback = rollback_suffix(snapshot.doc);
    if (!rollback.is_null()) {
        result["rollback"] = rollback;
        result["warning"] = rollback_save_warning(rollback);
    }
    return result;
}

json doc_save(const std::string& doc_id, const std::string& path, bool preserve_path, bool force,
              bool overwrite_changed, const json& expected_disk_stamp,
              const std::string& project_dir, const std::string& cache) {
    if (!cache.empty() && cache != "full" && cache != "result" && cache != "none")
        throw OpError("invalid_op",
                      "doc_save: cache must be \"full\", \"result\" or \"none\" (got \"" +
                          cache + "\")",
                      {{"cache", cache}});
    if (!project_dir.empty() && !std::filesystem::u8path(project_dir).is_absolute())
        throw OpError("invalid_op",
                      "doc_save: project_dir '" + project_dir + "' is not an absolute path.",
                      {{"project_dir", project_dir}, {"reason", "relative project_dir"}});
    // Lock both the destination and the doc's current file (a save-as rebinds it away);
    // a concurrent rebind between the read and the lock retries on the new file.
    std::optional<PathLocks> paths;
    for (;;) {
        const std::string bound = session_bound_path(doc_id);
        paths.emplace(std::initializer_list<std::string>{path.empty() ? bound : path, bound});
        if (session_bound_path(doc_id) == bound) break;
        paths.reset();
    }
    std::string target = path;
    if (target.empty()) {
        DocLock lock;
        target = require_session(doc_id).path;
    }
    if (!force && !target.empty()) {
        const std::string other = find_open_by_path_except(target, doc_id);
        if (!other.empty())
            return {{"ok", false}, {"code", "path_bound_to_other_doc"}, {"other_doc_id", other}};
    }
    if (preserve_path) return save_recovery_snapshot(doc_id, target);
    // W12+: embed every open drawing whose live source is this doc as a drawings/<id>.json
    // entry. Gather them BEFORE taking the session lock — drawings_for_source takes the
    // (separate) drawing lock, and a drawing projection takes drawing->session, so doing it
    // under the session lock would invert the lock order. drawings_for_source touches no
    // session state, so it is safe to call lock-free here.
    DrawingSaveRevisions drawing_revisions;
    std::map<std::string, std::string> drawing_entries = drawings_for_source(doc_id, drawing_revisions);
    // Declared before DocLock: drawing->document is the existing lock order.
    // Publication after its destructor cannot invert that order.
    struct SavedDrawings {
        const DrawingSaveRevisions& revisions;
        bool saved = false;
        ~SavedDrawings() {
            if (saved) try { drawings_saved(revisions); } catch (...) {}
        }
    } saved_drawings{drawing_revisions};

    DocLock lk;
    Session& live = require_session(doc_id);
    Session& s = live;
    target = !path.empty() ? path : s.path;
    if (target.empty())
        throw OpError("io_error",
                      "doc_save: no path given and document has no current path",
                      {{"reason", "missing path"}});
    std::error_code identity_error;
    const bool same_path = !s.path.empty() &&
        (canonical_source_path(s.path) == canonical_source_path(target) ||
         std::filesystem::equivalent(std::filesystem::u8path(s.path),
                                     std::filesystem::u8path(target), identity_error));
    NativeFileStamp expected_stamp;
    auto visible_stamp = [](const NativeFileStamp& stamp) -> json {
        return stamp.valid ? json{{"size", stamp.size}, {"mtime_ns", stamp.mtime_ns}, {"ino", stamp.ino}}
                           : json(nullptr);
    };
    if (same_path) {
        expected_stamp = stepplus_file_stamp(target);
        std::error_code exists_error;
        const bool missing = !std::filesystem::exists(std::filesystem::u8path(target), exists_error) &&
                             !exists_error;
        const bool unchanged = missing || (s.file_stamp.valid && expected_stamp == s.file_stamp);
        const json observed = visible_stamp(expected_stamp);
        if (!unchanged && (!overwrite_changed || observed != expected_disk_stamp ||
                           (!expected_stamp.valid && !missing)))
            return {{"ok", false}, {"code", "disk_changed"}, {"doc_id", doc_id},
                    {"path", target}, {"observed_stamp", observed}};
    }
    std::optional<AssemblySourceScope> source_scope;
    if (s.is_assembly()) {
        source_scope.emplace(assembly_sources_for_session(s));
        ensure_assembly_current(s);
    }
    if (!s.is_assembly()) require_savable_part(s);
    // Re-write the live drawing set: drop any stale drawings/*.json carried over from a
    // previous open, then add the current ones (mirrors stepplus.py::save).
    for (auto it = s.extra_entries.begin(); it != s.extra_entries.end();) {
        if (it->first.rfind("drawings/", 0) == 0) it = s.extra_entries.erase(it);
        else ++it;
    }
    for (auto& [name, data] : drawing_entries) s.extra_entries[name] = data;
    const std::string old_source_base = s.is_assembly() ? component_source_base(s) : std::string();

    // Make every imported body self-contained before writing (Bug N-8).
    bake_import_features(s.doc);
    json saved_doc;
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        saved_doc = s.doc;
        const auto old_base = std::filesystem::u8path(component_source_base(s));
        rebase_component_paths(saved_doc, old_base,
                               std::filesystem::absolute(std::filesystem::u8path(target)).parent_path(),
                               std::filesystem::u8path(project_dir.empty() ? s.project_dir
                                                                           : project_dir));
        if (s.recovery_sources && s.asm_source_versions)
            capture_recovery_assembly_sources(s, old_source_base, *s.asm_source_versions);
    }

    // Undo and redo can still reference removed payloads. Exclude those members
    // from this save and the cache budget without destroying the in-session
    // history; restore them even when saving throws.
    struct RetainedMeshHistory {
        Session& session;
        std::map<std::string, std::string> entries;
        ~RetainedMeshHistory() { session.extra_entries.merge(entries); }
    } retained_mesh_history{s, {}};
    if (!s.is_assembly()) {
        std::set<std::string> required;
        for (const auto& ref : mesh_ref_entries(s)) {
            // Refuse to write a non-self-contained or corrupt reference.
            mesh_ref_payload(s, ref);
            required.insert(std::string(kMeshRefPrefix) + ref.at("sha256").get<std::string>() + ".bin");
        }
        for (auto it = s.extra_entries.begin(); it != s.extra_entries.end();) {
            if (is_mesh_ref_member(it->first) && !required.count(it->first)) {
                auto obsolete = it++;
                retained_mesh_history.entries.insert(s.extra_entries.extract(obsolete));
            } else {
                ++it;
            }
        }
    }

    // Generated archive members can be much larger than the live part. Release
    // them even if publication fails or races an external save.
    struct ReleaseBuildEntries {
        Session& session;
        ~ReleaseBuildEntries() { drop_build_entries(session); }
    } release_entries{s};
    require_savable_size(s.is_assembly() ? saved_doc : s.doc);
    std::string step_bodies;
    json cache_diag = persist_build_state(s, target, saved_doc, nullptr, true,
                                          s.is_assembly() && bool(s.recovery_sources), cache,
                                          &step_bodies);
    if (!cache.empty()) s.save_cache_policy = cache;
    if (!s.is_assembly() &&
        (cache_diag.value("skipped_reason", std::string()) == "feature_failed" ||
         cache_diag.value("skipped_reason", std::string()) == "unverified" ||
         cache_diag.value("skipped_reason", std::string()) == "error"))
        throw OpError("rebuild_failed", "doc_save: build state could not be persisted; existing file preserved",
                      {{"cache", cache_diag}});

    SavedBuildMember saved_step, saved_brep;
    const auto step = s.extra_entries.find("geometry.step");
    if (step != s.extra_entries.end()) saved_step.remember(step->second);
    const auto brep = s.extra_entries.find("cache.brep");
    if (brep != s.extra_entries.end()) saved_brep.remember(brep->second);
    std::vector<std::string> dropped;
    NativeFileStamp published_stamp;
    std::string out;
    try {
        out = stepplus_save(s.is_assembly() ? saved_doc : s.doc, target, s.extra_entries,
                            &dropped, &published_stamp, same_path ? &expected_stamp : nullptr,
                            s.large_entries);
    } catch (const OpError& error) {
        if (error.code != "disk_changed") throw;
        return {{"ok", false}, {"code", "disk_changed"}, {"doc_id", doc_id}, {"path", target},
                {"observed_stamp", visible_stamp(stepplus_file_stamp(target))}};
    }
    // Even preserve_path writes a usable .step+ snapshot whose feature IDs may
    // acquire consumers. It is no longer a provably private, never-saved source.
    live.history_private_origin = false;
    s.saved_shapes_source = s.compiled;
    s.saved_step = std::move(saved_step);
    s.saved_brep = std::move(saved_brep);
    s.saved_step_bodies = std::move(step_bodies);
    for (const std::string& name : dropped) {
        s.extra_entries.erase(name);
        s.large_entries.erase(name);
        if (!cache_diag.contains("dropped")) cache_diag["dropped"] = json::array();
        cache_diag["dropped"].push_back({{"entry", name}, {"reason", "budget"}});
        if (name == "cache.aicm" && !cache_diag.contains("skipped_reason"))
            cache_diag["skipped_reason"] = "budget";
        if (name == "cache.ckpt" && cache_diag.contains("checkpoints")) {
            cache_diag["checkpoints"]["written"] = false;
            cache_diag["checkpoints"]["reason"] = "budget";
        }
    }
    if (s.is_assembly() && s.recovery_sources) {
        if (!s.extra_entries.count("recovery/assembly_sources.json")) {
            s.recovery_sources.reset();
            s.recovery_sources_verified = false;
        } else if (s.extra_entries.count("cache.json")) {
            // The just-published header signs the recaptured recovery manifest.
            s.recovery_sources = restore_recovery_assembly_sources(s.extra_entries, true);
            s.recovery_sources_verified = true;
        } else {
            s.recovery_sources_verified = false;
        }
    }
    for (const char* name : kBuildStateCaches) {
        if (!s.extra_entries.count(name) && !s.large_entries.count(name)) continue;
        cache_diag["entries"].push_back(name);
        if (std::string(name) == "cache.json") cache_diag["written"] = true;
    }
    if (s.is_assembly()) s.doc = std::move(saved_doc);
    set_session_path(s, out);
    s.file_stamp = published_stamp;
    s.source_doc_hash = stepplus_doc_hash(s.doc);
    s.unverified_source_doc.reset();
    s.unverified_materialized_hash.clear();
    s.dirty = false;
    if (s.is_assembly()) {
        const std::string new_base = component_source_base(s);
        if (old_source_base != new_base) {
            s.asm_sources = rebase_assembly_fingerprints(
                s.asm_sources, old_source_base, new_base, false);
            update_assembly_dependencies(s, s.asm_sources, new_base);
        }
    }
    json result = {{"path", out}, {"cache", std::move(cache_diag)},
                   {"saved_revision", s.revision}, {"metadata_revision", s.metadata_revision}};
    const json rollback = rollback_suffix(s.doc);
    if (!rollback.is_null()) {
        result["rollback"] = rollback;
        result["warning"] = rollback_save_warning(rollback);
    }
    result["drawing_saved_revisions"] = json::object();
    for (const auto& [id, revisions] : drawing_revisions)
        result["drawing_saved_revisions"][id] = revisions.first;
    saved_drawings.saved = true;
    return result;
}

// Body names (AICM BODY chunks, in body order) of a persisted cache.aicm. A part's body
// name is its surviving solid id — the one piece of compile state a pre-checkpoint display
// cache records nowhere else. False on a malformed blob.
static bool aicm_body_names(std::string_view blob, std::vector<std::string>& out) {
    auto le = [&](std::size_t pos, int bytes) -> uint64_t {
        uint64_t v = 0;
        for (int i = 0; i < bytes; ++i)
            v |= static_cast<uint64_t>(static_cast<unsigned char>(blob[pos + i])) << (8 * i);
        return v;
    };
    if (blob.size() < 12 || blob.compare(0, 4, "AICM") != 0) return false;
    const uint64_t chunks = le(8, 4);
    std::size_t pos = 12;
    for (uint64_t c = 0; c < chunks; ++c) {
        if (blob.size() - pos < 12) return false;
        const uint64_t len = le(pos + 4, 8);
        const std::size_t payload = pos + 12;
        if (len > blob.size() - payload) return false;
        if (blob.compare(pos, 4, "BODY") == 0) {
            if (len < 6) return false;
            const std::size_t name_len = static_cast<std::size_t>(le(payload + 4, 2));
            if (6 + name_len > len) return false;
            out.emplace_back(blob.substr(payload + 6, name_len));
        }
        pos = payload + static_cast<std::size_t>(len);
    }
    return true;
}

static std::string_view mesh_bytes(const ::aicm::CowVec<uint8_t>& mesh) {
    return {reinterpret_cast<const char*>(mesh.data()), mesh.size()};
}

// Rebuild the session's read-cache compile from a display cache written before build
// checkpoints existed (cache.brep bodies + the saved ops-response + cache.aicm body
// names). Shapes, statuses, owner map and datums are exactly the saved compile's; the
// compile-only side channels are absent, so the result is flagged partial. With
// `retessellate` the bodies are re-meshed at the session's display tier (the saved mesh
// was another tier); otherwise the saved mesh is reused. Throws on any malformed input.
static std::shared_ptr<CompileResult> hydrate_from_display_cache(const Session& s,
                                                                 const json& response,
                                                                 const std::string& brep,
                                                                 const ::aicm::CowVec<uint8_t>& aicm,
                                                                 bool retessellate) {
    auto r = std::make_shared<CompileResult>();
    r->shapes = read_saved_bodies(brep, s.cache_trust == "verified");
    std::vector<std::string> names;
    if (!aicm.empty()) {
        if (!aicm_body_names(mesh_bytes(aicm), names) || names.size() != r->shapes.size())
            throw OpError("io_error", "cache.aicm: body names do not match cache.brep");
    } else {
        if (!retessellate || !response.contains("cache_body_names") ||
            !response["cache_body_names"].is_array())
            throw OpError("io_error", "cache.json: missing body names for mesh rebuild");
        names = response["cache_body_names"].get<std::vector<std::string>>();
        if (names.size() != r->shapes.size())
            throw OpError("io_error", "cache.json: body names do not match cache.brep");
    }
    const json& bodies = response.at("tess").at("bodies");
    if (!bodies.is_array() || bodies.size() != r->shapes.size())
        throw OpError("io_error", "cache.json: body list does not match cache.brep");
    for (std::size_t i = 0; i < names.size(); ++i) {
        BodyInfo bi;
        bi.name = names[i];
        bi.kind = bodies[i].value("kind", std::string("solid"));
        r->bodies_info.push_back(std::move(bi));
    }
    std::map<std::string, std::string> types;
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (const json& f : s.doc["features"])
            if (f.is_object()) types[f.value("id", std::string())] = f.value("type", std::string());
    const json& rebuild = response.at("rebuild");
    r->ok = true;
    for (const json& f : rebuild.at("feature_status")) {
        FeatureStatus st;
        st.id = f.at("id").get<std::string>();
        st.type = types[st.id];
        st.ok = f.at("ok").get<bool>();
        st.error = f.value("error", json()).is_string() ? f["error"].get<std::string>() : "";
        st.warning = f.value("warning", json()).is_string() ? f["warning"].get<std::string>() : "";
        st.ms = 0.0;
        st.data = f.value("data", json());
        st.rolled_back = f.value("rolled_back", false);
        st.reused = !st.rolled_back;
        if (st.reused) ++r->features_reused;
        r->ok = r->ok && st.ok;
        r->statuses.push_back(std::move(st));
    }
    if (!r->ok) throw OpError("io_error", "cache.json: solved display contains failed features");
    r->owner_map = response.value("owner_map", json::object());
    r->datums = response.value("datums", json::array());
    r->active_configuration = rebuild.value("doc_status", json::object())
                                  .value("active_configuration", std::string("Default"));
    r->features_executed = 0;
    tessellate_solved_bodies(s.doc, *r, s.display_quality, retessellate);
    if (!retessellate) {
        r->aicm = aicm;
        r->volume = response.value("volume", r->volume);
    }
    return r;
}
// A cache-only writeback keeps the original document.json. Reconstruct just the
// compiler-authorized fillet state before matching checkpoints, without importing
// other fields from the cached response tree.
static bool restore_cached_fillet_state(Session& s, const json& response,
                                        std::optional<json>& original) {
    try {
        const auto& rows = response.at("rebuild").at("feature_status");
        if (!rows.is_array()) return false;
        CompileResult cached;
        cached.ok = true;
        for (const auto& row : rows) {
            FeatureStatus st;
            st.id = row.at("id").get<std::string>();
            st.ok = row.at("ok").get<bool>();
            st.rolled_back = row.value("rolled_back", false);
            st.data = row.value("data", json());
            cached.statuses.push_back(std::move(st));
        }
        if (!has_fillet_result_work(s.doc, cached)) return true;
        json corrected = s.doc;
        bool literals = false;
        std::string error;
        if (!apply_fillet_results(corrected, cached.statuses, literals, error)) return false;
        if (corrected != s.doc) {
            original = s.doc;
            if (s.cache_trust == "unverified") {
                s.unverified_source_doc = s.doc;
                s.unverified_source_was_dirty = s.dirty;
            }
            s.doc = std::move(corrected);
            if (s.unverified_source_doc)
                s.unverified_materialized_hash = stepplus_doc_hash(s.doc);
            if (literals) s.dirty = true;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

static bool solved_part_response(const json& response) {
    try {
        const auto& rebuild = response.at("rebuild");
        if (!rebuild.is_object() || !rebuild.value("ok", true)) return false;
        const auto& statuses = rebuild.at("feature_status");
        if (!statuses.is_array()) return false;
        for (const auto& status : statuses)
            if (!status.is_object() || !status.at("ok").get<bool>()) return false;
        return response.value("geometry_state", std::string("current")) == "current";
    } catch (const std::exception&) {
        return false;
    }
}

// A saved mesh can remain useful as a labelled stale display even when its
// exact B-rep was omitted. This object is never used by geometry consumers.
static std::shared_ptr<CompileResult> saved_display_only(const json& response,
                                                         const ::aicm::CowVec<uint8_t>& aicm) {
    if (!solved_part_response(response))
        throw OpError("io_error", "cache.json: not a complete solved display");
    std::vector<std::string> names;
    const auto& bodies = response.at("tess").at("bodies");
    if (!aicm_body_names(mesh_bytes(aicm), names) || names.empty() ||
        !bodies.is_array() || names.size() != bodies.size())
        throw OpError("io_error", "cache.aicm: body names do not match saved display");
    auto display = std::make_shared<CompileResult>();
    display->ok = true;
    display->body_count = static_cast<int>(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        BodyInfo body;
        body.name = names[i];
        body.kind = bodies[i].value("kind", std::string("solid"));
        display->bodies_info.push_back(std::move(body));
    }
    display->aicm = aicm;
    display->owner_map = response.value("owner_map", json::object());
    display->datums = response.value("datums", json::array());
    display->volume = response.value("volume", 0.0);
    display->active_configuration = response.at("rebuild").value("doc_status", json::object())
                                        .value("active_configuration", std::string("Default"));
    return display;
}

// A part reopened against its persisted caches (contracts/stepplus.md §4).
struct PartCacheOpen {
    json resp;
    bool hit = false;            // display served from cache.json + cache.aicm
    bool warm = false;           // compiled is current and no feature executed during open
    std::string miss_reason;     // absent|engine_key|doc_hash|unsolved|display_quality|mesh_incomplete|budget|decode_error
    json diag = json::object();  // per-entry status, checkpoint restore report, hydration
};

static PartCacheOpen open_part_from_caches(Session& s,
                                           const std::map<std::string, std::string>& skipped,
                                           const ::aicm::CowVec<uint8_t>& mesh, bool with_exact) {
    PartCacheOpen out;
    auto entry = [&](const char* name) -> const std::string* {
        auto it = s.extra_entries.find(name);
        return it == s.extra_entries.end() ? nullptr : &it->second;
    };
    auto missing = [&](const char* name) -> std::string {
        return skipped.count(name) ? "budget" : "absent";
    };
    json entries = json::object();
    for (const char* name : {"cache.json", "cache.aicm", "cache.brep", "cache.ckpt"}) {
        auto sk = skipped.find(name);
        const bool found = std::string(name) == "cache.aicm" ? !mesh.empty() : entry(name) != nullptr;
        entries[name] = sk != skipped.end() ? "skipped:" + sk->second : found ? "present" : "absent";
    }
    out.diag["entries"] = std::move(entries);

    const std::string* cj = entry("cache.json");
    const ::aicm::CowVec<uint8_t>* ca = mesh.empty() ? nullptr : &mesh;
    const std::string* cb = entry("cache.brep");
    const std::string* ck = entry("cache.ckpt");
    const std::string engine = stepplus_cache_engine_key();
    // Hash the loaded authored document before doc_open's session-only id
    // and detached-copy name changes. Part geometry and authored feature inputs
    // are unchanged; validate the cache against those original bytes, not the
    // uniquified display name. Provenance/engine checks remain independent.
    const std::string doc_hash = s.source_doc_hash.empty()
        ? stepplus_doc_hash(s.doc) : s.source_doc_hash;

    // Display-cache verdict, in contract order (contracts/stepplus.md §4).
    json header;
    std::string miss;
    if (!cj) {
        miss = missing("cache.json");
    } else {
        try {
            header = json::parse(*cj);
            if (!header.is_object()) miss = "decode_error";
        } catch (const std::exception&) {
            miss = "decode_error";
        }
    }
    if (miss.empty()) {
        if (!stepplus_cache_engine_matches(header.value("engine", std::string()), engine))
            miss = "engine_key";
        else if (header.value("doc_hash", std::string()) != doc_hash) miss = "doc_hash";
        else if (!header.value("solved", false)) miss = "unsolved";
        else if (!header.contains("response") || !header["response"].is_object() ||
                 !solved_part_response(header["response"]))
            miss = "decode_error";
    }
    if (miss.empty() && has_scad_feature(s.doc)) {
        const std::string current = scad::cache_identity();
        const std::string saved = header.value("scad_runtime", std::string());
        if (!current.empty() && current != saved) miss = "scad_runtime";
        else s.scad_cache_identity = saved;
    }
    std::optional<json> original_before_correction;
    const bool dirty_before_correction = s.dirty;
    if (miss.empty() && !restore_cached_fillet_state(s, header["response"], original_before_correction))
        miss = "decode_error";
    // From here the saved bodies/statuses/owner map describe THIS document; the mesh
    // additionally needs the same display tier and must be present.
    const bool geometry_ok = miss.empty();
    if (miss.empty() && header.value("display_quality", std::string()) !=
                            ::geom::display_quality_name(s.display_quality))
        miss = "display_quality";
    const bool mesh_ok = !ca || !geometry_ok || saved_mesh_complete(header, mesh_bytes(*ca));
    if (miss.empty() && !mesh_ok) miss = "mesh_incomplete";
    if (miss.empty() && !ca)
        miss = header.value("aicm", std::string()) == "budget" ? std::string("budget")
                                                               : missing("cache.aicm");

    // Build checkpoints: content-addressed per feature (compile chain), so they serve even
    // when the display cache cannot (another tier, a tree edited outside Chudware).
    std::shared_ptr<CompileCache> restored;
    bool seed_memo = false;
    uint64_t restored_stamp = 0;
    if (!inc_rebuild_enabled()) {
        out.diag["checkpoints"] = {{"restored", false}, {"reason", "inc_rebuild_disabled"}};
    } else if (!ck) {
        out.diag["checkpoints"] = {{"restored", false}, {"reason", missing("cache.ckpt")}};
    } else {
        json rep;
        restored = compile_cache_decode(*ck, s.doc, env_from_doc(s.doc), s.display_quality,
                                        engine, mesh_ok ? ca : nullptr, rep,
                                        s.cache_trust == "verified");
        if (restored) {
            s.compile_cache = restored;
            // The loaded bytes ARE the encoding of this exact cache: a re-save of the
            // unedited document writes them back without re-serializing.
            restored_stamp = compile_cache_stamp(*restored);
            seed_memo = geometry_ok &&
                        rep.value("matched_features", -1) == rep.value("features", -2) &&
                        (rep.value("full_result", false) ||
                         rep.value("full_result_reason", std::string()) == "not_saved");
        }
        out.diag["checkpoints"] = std::move(rep);
    }

    if (miss.empty()) {
        out.hit = true;
        out.resp = header["response"];
        if (s.cache_trust == "unverified" && header["response"].contains("tess") &&
            header["response"]["tess"].contains("bodies"))
            s.last_good_body_metadata = header["response"]["tess"]["bodies"];
        // Re-materialize cached mesh via aicm-shm (same handoff as live rebuilds).
        // A full checkpoint already validated the size and hash of cache.aicm.
        std::shared_ptr<const CompileResult> full =
            restored ? compile_cache_full_result(*restored) : nullptr;
        std::string ap = publish_doc_aicm(s.doc_id, s.revision, ca->shared());
        if (!ap.empty()) {
            if (!out.resp.contains("tess") || !out.resp["tess"].is_object())
                out.resp["tess"] = json::object();
            out.resp["tess"]["aicm_path"] = ap;
        } else {
            out.resp["tess"].erase("aicm_path");
            out.resp["tess"]["mesh_error"] = "aicm_publication_failed";
            out.resp["mesh_error"] = "aicm_publication_failed";
        }
        out.resp["revision"] = s.revision;  // override the cached (save-time) revision
        out.resp["tree"] = reply_tree(s.doc);
        out.resp["geometry_state"] = "current";
        out.resp["rebuild"]["ok"] = true;
        // Save-time work is not work performed by this warm open.
        json& rebuild = out.resp["rebuild"];
        json& statuses = rebuild["feature_status"];
        if (statuses.is_array()) {
            for (json& status : statuses) {
                status["reused"] = true;
                status["ms"] = 0.0;
            }
            rebuild["doc_status"]["features_reused"] = statuses.size();
        }
        rebuild["doc_status"]["features_executed"] = 0;
        json& phases = rebuild["doc_status"]["phase_ms"];
        if (phases.is_object())
            for (json& phase : phases)
                if (phase.is_number()) phase = 0.0;
        // Warm the session: the first activate/pick/measure/save serves this result.
        if (full && full->ok) {
            auto c = std::make_shared<CompileResult>(*full);
            for (FeatureStatus& st : c->statuses) {
                st.reused = true;
                st.ms = 0.0;
            }
            c->features_reused = static_cast<int>(c->statuses.size());
            c->features_executed = 0;
            c->loop_ms = c->tess_ms = c->tess_mesh_ms = c->tess_extract_ms =
                c->tess_write_ms = c->owner_ms = 0.0;
            s.compiled = std::move(c);
            s.compiled_rev = s.revision;
            s.compiled_partial = false;
            out.warm = true;
            out.diag["hydrated_from"] = "cache.ckpt";
        } else if (cb) {
            try {
                s.compiled = hydrate_from_display_cache(s, header["response"], *cb, *ca,
                                                        /*retessellate=*/false);
                s.compiled_rev = s.revision;
                s.compiled_partial = true;
                out.warm = true;
                out.diag["hydrated_from"] = "cache.brep";
            } catch (const std::exception& e) {
                out.diag["hydrate_error"] = e.what();
            }
        } else {
            out.diag["hydrate_error"] = "cache.brep " + missing("cache.brep");
        }
        if (!s.compiled) {
            try {
                s.last_good_display = saved_display_only(header["response"], *ca);
            } catch (const std::exception& e) {
                out.diag["last_good_error"] = e.what();
            }
        }
        // The saved reply carries `exact` only if the saving build computed it (see
        // persist_build_state); a caller that wants it gets it from the hydrated bodies.
        if (!with_exact) {
            out.resp.erase("exact");
        } else if (!out.resp.contains("exact") && s.compiled && s.compiled->ok) {
            try {
                out.resp["exact"] = exact_geometry_stats(*s.compiled);
            } catch (const std::exception& e) {
                out.diag["exact_error"] = e.what();
            }
        }
        out.diag["features_executed"] = 0;
    } else {
        out.miss_reason = miss;
        bool done = false;
        // The saved mesh is another tier or incomplete: the saved bodies are still this
        // document's exact geometry, so only the display mesh is rebuilt.
        if (geometry_ok && cb && (ca || header["response"].contains("cache_body_names"))) {
            try {
                auto c = hydrate_from_display_cache(s, header["response"], *cb,
                                                    ca ? *ca : ::aicm::CowVec<uint8_t>(),
                                                    /*retessellate=*/true);
                out.resp = ops_response(s, *c, json::object(), /*with_tess=*/true, nullptr,
                                        with_exact);
                s.compiled = std::move(c);
                s.compiled_rev = s.revision;
                s.compiled_partial = true;
                out.warm = true;
                out.diag["hydrated_from"] = "cache.brep";
                out.diag["features_executed"] = 0;
                done = true;
            } catch (const std::exception& e) {
                out.diag["hydrate_error"] = e.what();
            }
        }
        if (!done) {
            CompileResult r = compile_session(s, /*restoring_cache=*/true);
            // Nothing came from the file's checkpoints, so these are all built here.
            if (!out.diag.contains("checkpoints") ||
                !out.diag["checkpoints"].value("restored", false))
                s.rebuilt_cache = s.compile_cache;
            const int executed = r.features_executed;
            if (!r.ok) {
                if (original_before_correction) {
                    s.doc = std::move(*original_before_correction);
                    s.dirty = dirty_before_correction;
                    s.unverified_source_doc.reset();
                    s.unverified_materialized_hash.clear();
                }
                // A complete prior snapshot may be shown only as explicitly stale;
                // it is never supplied to geometry operations on the failed tree.
                if (header.is_object() && header.contains("solved") &&
                    header["solved"].is_boolean() && header["solved"].get<bool>() &&
                    header.contains("response") && solved_part_response(header["response"]) && ca) {
                    try {
                        if (cb) {
                            try {
                                s.last_good_display = hydrate_from_display_cache(
                                    s, header["response"], *cb, *ca, /*retessellate=*/false);
                                out.diag["last_good_from"] = "cache.brep";
                            } catch (const std::exception&) {
                                s.last_good_display = saved_display_only(header["response"], *ca);
                                out.diag["last_good_from"] = "cache.aicm";
                            }
                        } else {
                            s.last_good_display = saved_display_only(header["response"], *ca);
                            out.diag["last_good_from"] = "cache.aicm";
                        }
                        if (s.last_good_display)
                            s.last_good_body_metadata = header["response"]["tess"]["bodies"];
                    } catch (const std::exception& e) {
                        out.diag["last_good_error"] = e.what();
                    }
                }
            }
            const bool succeeded = r.ok;
            out.resp = warm_and_respond(s, std::move(r), json::object(),
                                        /*with_tess=*/true, /*restoring_cache=*/true, with_exact);
            out.warm = succeeded && executed == 0;
            out.diag["features_executed"] = executed;
        }
    }

    // Only while the cache still holds exactly what was restored (an open that compiled —
    // another tier, a partial match — committed new contents under a new stamp).
    if (seed_memo && restored && s.compile_cache == restored &&
        compile_cache_stamp(*s.compile_cache) == restored_stamp) {
        s.ckpt_memo.remember(s.extra_entries.at("cache.ckpt"));
        s.ckpt_memo_report = {{"written", true},
                              {"bytes", s.ckpt_memo.bytes},
                              {"checkpoints_total", out.diag["checkpoints"].value("checkpoints", 0)},
                              {"checkpoints_written", out.diag["checkpoints"].value("checkpoints", 0)},
                              {"checkpoints_dropped", 0},
                              {"full_result", out.diag["checkpoints"].value("full_result", false)},
                              {"reused_from_open", true}};
        s.ckpt_memo_stamp = compile_cache_stamp(*s.compile_cache);
        s.ckpt_memo_doc_hash = doc_hash;
    }
    // doc_save regenerates every cache entry; holding the loaded bytes would only pin a
    // second copy of mesh/B-rep/checkpoints for the session's lifetime.
    for (const char* name : {"cache.json", "cache.aicm", "cache.brep", "cache.ckpt"})
        s.extra_entries.erase(name);
    return out;
}

// Save the build an open just produced into the container it came from — only the derived
// build-state members change (stepplus_write_build_state); the document, its metadata and
// every other member stay byte-identical, so nothing reads the file as edited.
// A partial solve never replaces any persisted member, even if some features
// executed successfully. Complete builds retain the normal warm-open writeback.
// Returns the report doc_open puts in `cache.writeback`.
json session_detail::write_back_build_state(Session& s, const std::string& path,
                            const NativeFileStamp& stamp, const std::string& source_hash,
                            const std::string& miss_reason, int features_executed,
                            bool checks_only) {
    json report = {{"written", false}};
    // Windows refuses to replace a read-only file: say so before serializing the build.
    if (stamp.read_only) {
        report["reason"] = "io_error: file is read-only";
        return report;
    }
    const bool recovery = s.is_assembly() && s.recovery_sources && !s.recovery_sources->empty();
    std::optional<AssemblySourceScope> source_scope;
    if (s.is_assembly()) source_scope.emplace(assembly_sources_for_session(s));
    if (recovery) {
        if (!s.recovery_sources_verified || !s.extra_entries.count("recovery/assembly_sources.json")) {
            report["reason"] = "unverified_recovery_sources";
            return report;
        }
        const auto active = AssemblySourceScope::current();
        const auto base = std::filesystem::u8path(component_source_base(s));
        if (s.asm_sources.is_array()) for (const auto& row : s.asm_sources) {
            auto component = std::filesystem::u8path(row.value("path", std::string()));
            if (component.empty()) continue;
            if (component.is_relative()) component = base / component;
            const auto key = canonical_source_path(native_policy::path_utf8(component));
            const auto live = active->find(key);
            if (live == active->end() || !live->second->unsaved) continue;
            const auto saved = s.recovery_sources->find(key);
            if (saved == s.recovery_sources->end() ||
                saved->second->doc_hash != live->second->doc_hash) {
                report["reason"] = "recovery_sources_changed";
                return report;
            }
        }
    }
    bool display_only = false;
    if (!s.is_assembly()) {
        if (!s.compiled || s.compiled_rev != s.revision || !s.compiled->ok) {
            report["reason"] = "feature_failed";
            return report;
        }
        const bool rebuilt = features_executed > 0;
        display_only = !rebuilt && miss_reason != "display_quality" && miss_reason != "budget";
        if (!rebuilt && !display_only) {
            report["reason"] = "no_rebuild";
            return report;
        }
    } else if (s.asm_result) {
        // Components this rebuild compiled from features saved their own build state.
        json components = json::array();
        for (const AsmComponentStatus& cs : s.asm_result->component_status)
            if (!cs.build_state.is_null())
                components.push_back({{"id", cs.id}, {"build_state", cs.build_state}});
        if (!components.empty()) report["components"] = std::move(components);
    }
    // The refusals above need no serialization; an open reports them before scheduling.
    if (checks_only) return report;
    const std::string doc_hash = source_hash.empty() ? stepplus_doc_hash(s.doc) : source_hash;
    json built = persist_build_state(s, path, s.doc, &doc_hash, true, recovery);
    std::map<std::string, std::string> entries;
    auto take = [&](const char* name) {
        auto it = s.extra_entries.find(name);
        if (it == s.extra_entries.end()) return;
        entries.emplace(name, std::move(it->second));
        s.extra_entries.erase(it);
    };
    for (const char* name : kBuildStateCaches) take(name);
    take("geometry.step");
    if (built.contains("skipped_reason")) report["cache_skipped_reason"] = built["skipped_reason"];
    if (built.contains("checkpoints")) report["checkpoints"] = built["checkpoints"];
    if (!entries.count("cache.json")) {
        report["reason"] = built.value("skipped_reason", std::string("empty_mesh"));
        return report;
    }
    const LargeMembers large = std::move(s.large_entries);
    s.large_entries.clear();
    const BuildStateWriteback wb = stepplus_write_build_state(path, stamp, doc_hash, entries, large);
    if (wb.written) s.file_stamp = wb.stamp;
    report["written"] = wb.written;
    if (!wb.written) report["reason"] = wb.reason;
    report["entries"] = wb.entries;
    if (!wb.dropped.empty()) report["dropped"] = wb.dropped;
    return report;
}

namespace {
// Build-state write-backs scheduled by doc_open, by file. A reopen waits for the file's
// write-back so it reads the saved build instead of rebuilding it a second time.
struct OpenWritebacks {
    std::mutex mutex;
    std::map<std::string, std::shared_future<void>> by_path;
};

OpenWritebacks& open_writebacks() {
    static auto& writebacks = *new OpenWritebacks;
    return writebacks;
}

void wait_for_open_writeback(const std::string& path) {
    std::shared_future<void> pending;
    {
        OpenWritebacks& writebacks = open_writebacks();
        std::lock_guard<std::mutex> lock(writebacks.mutex);
        const auto it = writebacks.by_path.find(path);
        if (it == writebacks.by_path.end()) return;
        pending = it->second;
    }
    pending.wait();
}

// Build-state write-backs of components compiled from their features run in the background,
// once per file stamp. `persist_mutex` serializes the writes; the destructor joins every
// future before the mutexes are released.
struct ComponentWritebacks {
    std::mutex persist_mutex;
    std::mutex mutex;
    std::set<std::string> pending;
    std::vector<std::shared_future<void>> futures;
    ~ComponentWritebacks() {
        for (auto& future : futures) if (future.valid()) future.wait();
    }
};

ComponentWritebacks& component_writebacks() {
    static ComponentWritebacks writebacks;
    return writebacks;
}

// Returns once every component write-back scheduled so far has finished (written or refused).
void wait_for_component_writebacks() {
    ComponentWritebacks& writebacks = component_writebacks();
    std::vector<std::shared_future<void>> scheduled;
    {
        std::lock_guard<std::mutex> lock(writebacks.mutex);
        scheduled = writebacks.futures;
    }
    for (auto& future : scheduled) if (future.valid()) future.wait();
}
}  // namespace

CompileResult compile_component_with_build_state(const std::string& path, const json& doc,
                                                 const NativeFileStamp& stamp,
                                                 json& build_state) {
    // Only a missing/stale component cache reaches this path. Keep its complete
    // build alive for writeback, but return the lightweight assembly inputs now.
    auto part = std::make_shared<Session>();
    part->doc_id = "component-build-" +
        std::to_string(g_ckpt_seq.fetch_add(1, std::memory_order_relaxed));
    part->doc = doc;
    part->path = path;
    part->source_doc_hash = stepplus_doc_hash(doc);
    // The display cache was stale, but its per-feature checkpoints still serve every
    // unchanged feature (an edit made outside Chudware re-runs only what changed).
    if (auto saved = component_saved_checkpoints(path, doc, part->display_quality))
        part->compile_cache = std::move(saved);
    ensure_compiled(*part);
    CompileResult result;
    result.ok = part->compiled->ok;
    result.statuses = part->compiled->statuses;
    result.owner_map = part->compiled->owner_map;
    if (!result.ok) {
        build_state = {{"written", false}, {"reason", "feature_failed"}};
        return result;
    }
    // The assembly gets its own topology. It meshes these bodies at its display quality
    // while the write-back below reads the part's bodies (BRepCheck, BinTools, STEP), and
    // BRepMesh rewrites each edge's polygon-on-triangulation list in place: on shared
    // TShapes that read raced the mesher and faulted. The copy shares the immutable curves
    // and surfaces and keeps the compile's triangulation, so nothing is re-meshed for it.
    if (native_policy::recomputing_cache) {
        // Verify the same component representation used on a subsequent warm open.
        result.shapes = brep_cache_decode(brep_cache_encode(part->compiled->shapes));
    } else {
        result.shapes.reserve(part->compiled->shapes.size());
        for (const TopoDS_Shape& shape : part->compiled->shapes)
            result.shapes.push_back(shape.IsNull() ? shape
                : BRepBuilderAPI_Copy(shape, /*copyGeom=*/Standard_False, /*copyMesh=*/Standard_True).Shape());
    }

    // The caller may own an assembly's document lock (and may itself be a
    // prefetch worker). Serialize and publish in the background, once per file
    // stamp. The writeback still checks stamp and authored hash before rename.
    ComponentWritebacks& tasks = component_writebacks();
    const std::string key = path + "\n" + std::to_string(stamp.size) + ":" +
                            std::to_string(stamp.mtime_ns);
    std::lock_guard<std::mutex> tasks_lock(tasks.mutex);
    for (auto it = tasks.futures.begin(); it != tasks.futures.end();) {
        if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            it = tasks.futures.erase(it);
        else ++it;
    }
    if (tasks.pending.count(key)) {
        build_state = {{"written", false}, {"reason", "already_scheduled"}};
        return result;
    }
    if (tasks.futures.size() == tasks.futures.capacity())
        tasks.futures.reserve(std::max<std::size_t>(1, tasks.futures.capacity() * 2));
    tasks.pending.insert(key);
    g_cache_verification_active.fetch_add(1, std::memory_order_acq_rel);
    try {
        tasks.futures.push_back(tracked_background_task([part, path, stamp, key]() {
            struct Finish {
                ComponentWritebacks& tasks;
                const std::string& key;
                Session& part;
                ~Finish() {
                    chudware::aicm_handoff::release_older_than(part.doc_id, part.revision + 1);
                    { std::lock_guard<std::mutex> lock(tasks.mutex); tasks.pending.erase(key); }
                    g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
                }
            } finish{component_writebacks(), key, *part};
            try {
                PathLocks paths({path});
                json report;
                {
                    std::lock_guard<std::mutex> lock(component_writebacks().persist_mutex);
                    report = write_back_build_state(
                        *part, path, stamp, part->source_doc_hash, std::string(),
                        part->compiled->features_executed);
                }
                if (report.value("written", false))
                    acknowledge_cache_writeback(path, stamp, part->file_stamp);
                else if (const std::string why = report.value("reason", std::string());
                         why != "file_changed" && why != "kept_locally")
                    std::fprintf(stderr, "component build-state writeback failed for %s: %s\n",
                                 path.c_str(), report.dump().c_str());
            } catch (const std::exception& e) {
                std::fprintf(stderr, "component build-state writeback failed for %s: %s\n",
                             path.c_str(), e.what());
            } catch (...) {
                std::fprintf(stderr, "component build-state writeback failed for %s\n", path.c_str());
            }
        }));
    } catch (const std::exception& e) {
        tasks.pending.erase(key);
        g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
        build_state = {{"written", false}, {"reason", "scheduling_failed"}, {"error", e.what()}};
        return result;
    } catch (...) {
        tasks.pending.erase(key);
        g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
        build_state = {{"written", false}, {"reason", "scheduling_failed"}};
        return result;
    }
    build_state = {{"written", false}, {"reason", "scheduled"}};
    return result;
}

void set_cache_refresh_sink(std::function<void(const std::string&, const json&)> sink) {
    std::lock_guard<std::mutex> lock(g_cache_refresh_mtx);
    g_cache_refresh_sink = std::move(sink);
}

bool activity_counts(std::uint64_t& cache_verification, std::uint64_t& dirty_documents) {
    dirty_documents = 0;
    bool complete = true;
    std::unique_lock<std::mutex> registry(g_registry_mtx, std::try_to_lock);
    if (!registry.owns_lock()) complete = false;
    else for (const auto& [id, session] : g_sessions) {
        std::unique_lock<std::mutex> document(session->mtx, std::try_to_lock);
        if (!document.owns_lock()) { complete = false; continue; }
        if (session->dirty) ++dirty_documents;
    }
    cache_verification = g_cache_verification_active.load(std::memory_order_acquire);
    return complete;
}

void drain_background_tasks() {
    drain_tracked_background_tasks();
}

namespace session_detail {
void schedule_cache_verification(Session& live) {
    if (live.cache_verification_pending) return;
    auto scratch = std::make_shared<Session>();
    scratch->doc_id = live.doc_id + "-cache-verification";
    const std::string hash = stepplus_doc_hash(live.doc);
    const bool verify_authored = live.unverified_source_doc &&
                                 hash == live.unverified_materialized_hash;
    scratch->doc = verify_authored ? *live.unverified_source_doc : live.doc;
    scratch->source_doc_hash = verify_authored ? live.source_doc_hash : hash;
    scratch->revision = live.revision;
    scratch->path = live.path;
    scratch->project_dir = live.project_dir;
    scratch->display_quality = live.display_quality;
    const std::string id = live.doc_id;
    const NativeFileStamp stamp = stepplus_file_stamp(live.path);
    const long revision = live.revision;
    auto mesh_digest = [](const std::vector<uint8_t>& mesh) {
        util::Sha256 digest;
        digest.update(mesh.data(), mesh.size());
        return digest.finish_hex();
    };
    std::string previous;
    if (live.compiled && live.compiled->ok) previous = mesh_digest(live.compiled->aicm);
    else if (live.last_good_display) previous = mesh_digest(live.last_good_display->aicm);
    else if (auto it = live.extra_entries.find("cache.aicm"); it != live.extra_entries.end())
        previous = util::sha256_hex(it->second);
    else if (live.asm_result) {
        std::string mesh;
        write_aicm_assembly(live, &mesh);
        previous = util::sha256_hex(mesh);
    }
    // Futures join at shutdown before the document registry is destroyed.
    // Only ready tasks are discarded; admission never waits for a solve.
    struct Tasks {
        std::mutex mutex;
        std::vector<std::shared_future<void>> futures;
        ~Tasks() {
            for (auto& future : futures) if (future.valid()) future.wait();
        }
    };
    static Tasks tasks;
    std::lock_guard<std::mutex> tasks_lock(tasks.mutex);
    for (auto it = tasks.futures.begin(); it != tasks.futures.end();) {
        if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            it = tasks.futures.erase(it);
        else ++it;
    }
    // Reserve before launch, so storing the future cannot throw after the task
    // owns its activity unit. Resubmissions register before the parent releases.
    if (tasks.futures.size() == tasks.futures.capacity())
        tasks.futures.reserve(std::max<std::size_t>(1, tasks.futures.capacity() * 2));
    live.cache_verification_pending = true;
    g_cache_verification_active.fetch_add(1, std::memory_order_acq_rel);
    std::shared_future<void> task;
    try { task = tracked_background_task(
        [scratch, id, hash, verify_authored, stamp, revision, mesh_digest,
         previous = std::move(previous)]() {
        struct ActivityGuard {
            ~ActivityGuard() { g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel); }
        } activity;
        struct ReleaseScratch {
            const std::string& id;
            long revision;
            ~ReleaseScratch() { chudware::aicm_handoff::release_older_than(id, revision + 1); }
        } release_scratch{scratch->doc_id, revision};
        json response;
        try {
            json built;
            {
                native_policy::CacheRecomputeScope scope;
                if (scratch->is_assembly()) rebuild_assembly(*scratch);
                else ensure_compiled(*scratch);
                const std::string* disk_hash = scratch->source_doc_hash.empty()
                    ? nullptr : &scratch->source_doc_hash;
                built = persist_build_state(*scratch, scratch->path, scratch->doc, disk_hash);
            }
            // Components this rebuild compiled from their features save their own build state in
            // the background. The assembly is verified only once those files carry the rebuilt
            // geometry: a reopen reads them, and a foreign cache.brep still in place would serve
            // the unverified body again.
            if (scratch->is_assembly()) wait_for_component_writebacks();
            std::string current;
            if (scratch->compiled) current = mesh_digest(scratch->compiled->aicm);
            else if (auto it = scratch->extra_entries.find("cache.aicm");
                     it != scratch->extra_entries.end())
                current = util::sha256_hex(it->second);
            const bool mismatch = previous != current;
            std::map<std::string, std::string> entries;
            for (const char* name : kBuildStateCaches) {
                auto it = scratch->extra_entries.find(name);
                if (it != scratch->extra_entries.end())
                    entries.emplace(name, std::move(it->second));
            }
            auto geometry = scratch->extra_entries.find("geometry.step");
            if (geometry != scratch->extra_entries.end())
                entries.emplace(geometry->first, std::move(geometry->second));
            bool writeback = false;
            {
                // The scratch rebuild can outlive its tab. Serialize just the
                // live publication with close and drop a late result.
                DocLock lock;
                Session* target = lock.acquire_refresh(id);
                if (!target) return;
                Session& s = *target;
                if (s.revision != revision || stepplus_doc_hash(s.doc) != hash ||
                    s.path != scratch->path || s.display_quality != scratch->display_quality ||
                    s.cache_trust != "unverified") {
                    s.cache_verification_pending = false;
                    if (s.cache_trust == "unverified" &&
                        (!s.is_assembly() || asm_fingerprints_match(
                            s.doc, component_source_base(s), s.asm_sources)))
                        schedule_cache_verification(s);
                    return;
                }
                // A disk-only verification must not replace an assembly whose
                // open descendants changed while the verification was running.
                if (s.is_assembly() && !asm_live_fingerprints_match(
                        s.doc, component_source_base(s), scratch->asm_sources)) {
                    s.cache_verification_pending = false;
                    return;
                }
                if (!s.is_assembly() && scratch->compiled && !scratch->compiled->ok) {
                    if (s.compiled && s.compiled->ok) s.last_good_display = s.compiled;
                    if (verify_authored && s.unverified_source_doc) {
                        s.doc = *s.unverified_source_doc;
                        s.dirty = s.unverified_source_was_dirty;
                    }
                    s.unverified_source_doc.reset();
                    s.unverified_materialized_hash.clear();
                    s.compile_cache = scratch->compile_cache;
                    s.rebuilt_cache = s.compile_cache;
                    s.compiled = scratch->compiled;
                    s.compiled_rev = s.revision;
                    s.compiled_partial = false;
                    s.ckpt_memo = {};
                    s.cache_verification_pending = false;
                    s.cache_trust = "unverified";
                    json failed = json::array();
                    for (const auto& st : s.compiled->statuses)
                        if (!st.ok) failed.push_back({{"id", st.id}, {"error", st.error}});
                    s.cache_verification = {{"completed", false}, {"error", "feature_failed"},
                                            {"failed_features", std::move(failed)}};
                    s.cache_warnings.push_back("cache_verification_failed: feature history did not rebuild");
                    response = ops_response(s, *s.compiled, json::object(), true);
                    response["doc_id"] = id;
                    response["mismatch"] = false;
                    response["warning"] = s.cache_warnings.back();
                    dep_notify_unlocked(id, s.revision);
                } else {
                    if (!s.is_assembly() && verify_authored) {
                        s.doc = scratch->doc;
                        s.dirty = s.dirty || scratch->dirty;
                    }
                    s.last_good_display.reset();
                    s.last_good_body_metadata = json();
                    s.unverified_source_doc.reset();
                    s.unverified_materialized_hash.clear();
                    s.compile_cache = scratch->compile_cache;
                    s.compiled = scratch->compiled;
                    s.compiled_rev = s.compiled ? s.revision : -1;
                    s.compiled_partial = false;
                    s.ckpt_memo = {};
                    s.asm_result = scratch->asm_result;
                    s.asm_sources = std::move(scratch->asm_sources);
                    if (s.is_assembly())
                        update_assembly_dependencies(s, s.asm_sources, component_source_base(s));
                    s.asm_warm = std::move(scratch->asm_warm);
                    s.asm_display.source.reset();
                    s.face_info_shape.Nullify();
                    s.face_infos.clear();
                    s.integrity_memo.reset();
                    if (s.is_assembly()) discard_assembly_replay(s);
                    s.cache_verification_pending = false;
                    // The session now shows this feature-history rebuild whether or not its
                    // build state could be saved (an assembly that does not converge, or has
                    // a failed component, saves none). Left "unverified", every response
                    // scheduled the same verification again, without end.
                    s.cache_trust = "verified";
                    s.cache_verification = {{"mismatch", mismatch}, {"completed", true}};
                    if (mismatch) s.cache_warnings.push_back(
                        "cache_mismatch: unverified cached geometry replaced by feature-history rebuild");
                    writeback = !scratch->path.empty() && entries.count("cache.json");
                    response = s.is_assembly() ? ops_response_assembly(s, json::object())
                        : ops_response(s, *s.compiled, json::object(), true);
                    response["doc_id"] = id;
                    response["mismatch"] = mismatch;
                    response["warning"] = mismatch
                        ? json("cache_mismatch: unverified cached geometry replaced by feature-history rebuild")
                        : json(nullptr);
                    dep_notify_unlocked(id, s.revision);
                }
            }
            if (writeback) {
                const std::string& disk_hash = scratch->source_doc_hash.empty()
                    ? hash : scratch->source_doc_hash;
                PathLocks paths({scratch->path});
                const auto wb = stepplus_write_build_state(scratch->path, stamp, disk_hash,
                                                          entries, scratch->large_entries);
                if (wb.written) acknowledge_cache_writeback(scratch->path, stamp, wb.stamp);
                DocLock lock;
                Session* target = lock.acquire_refresh(id);
                if (!target) return;
                Session& s = *target;
                if (s.revision == revision && s.path == scratch->path &&
                    (s.is_assembly() ? s.asm_result == scratch->asm_result
                                     : s.compiled == scratch->compiled)) {
                    s.cache_verification["writeback"] = {{"written", wb.written}, {"reason", wb.reason}};
                    cache_response_fields(s, response);
                }
            }
        } catch (const std::exception& e) {
            try {
                DocLock lock;
                Session* target = lock.acquire_refresh(id);
                if (!target) return;
                Session& s = *target;
                s.cache_verification_pending = false;
                s.cache_verification = {{"completed", false}, {"error", e.what()}};
                s.cache_warnings.push_back(std::string("cache_verification_failed: ") + e.what());
                cache_response_fields(s, response);
                response["doc_id"] = id;
                response["revision"] = s.revision;
            } catch (...) { return; }
        } catch (...) {
            try {
                DocLock lock;
                Session* target = lock.acquire_refresh(id);
                if (!target) return;
                Session& s = *target;
                s.cache_verification_pending = false;
                s.cache_verification = {{"completed", false}, {"error", "native rebuild failed"}};
                s.cache_warnings.push_back("cache_verification_failed: native rebuild failed");
                cache_response_fields(s, response);
                response["doc_id"] = id;
                response["revision"] = s.revision;
            } catch (...) { return; }
        }
        if (!response.contains("mismatch")) response["mismatch"] = false;
        if (!response.contains("warning"))
            response["warning"] = response.contains("warnings") && !response["warnings"].empty()
                ? response["warnings"].back() : json(nullptr);
        response["_refresh_kind"] = "cache_verification";
        std::function<void(const std::string&, const json&)> sink;
        { std::lock_guard<std::mutex> lock(g_cache_refresh_mtx); sink = g_cache_refresh_sink; }
        if (sink) try { sink(id, response); } catch (...) {}
    }); } catch (...) {
        g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
        live.cache_verification_pending = false;
        throw;
    }
    tasks.futures.push_back(std::move(task));
}
}  // namespace session_detail

static json doc_open_impl(const std::string& path, bool as_solid, bool detach_path, bool recovered,
                          bool reuse_open, bool for_reload,
                          std::optional<::geom::DisplayQuality> display_quality = std::nullopt,
                          const std::string& recovery_original_path = {},
                          const json& recovery_base_stamp = nullptr,
                          bool with_exact = true) {
    // Manual File>Open / File>Import of a NON-native file (.step/.stp/.iges/.brep/.stl/
    // .obj/.ply/.gltf/.glb/.3mf/.3dm/.sldprt/…) is NOT a .step+ container — importing it
    // as a fresh part doc is what the user expects (and is why "open a non-.step+ part"
    // previously did nothing: the zip reader rejected it and nothing fell back). Route it
    // through the import lane, which mints a new part doc with the file's geometry baked in.
    chudware::util::allowNetworkShareOf(path);
    chudware::util::allowNetworkShareOf(recovery_original_path);
    if (!path.empty() && !is_stepplus_path(path))
        return doc_import_file(path, "", as_solid, "", json{{"with_exact", with_exact}});
    wait_for_open_writeback(path);
    // Held for the whole open (rebuild + write-back checks included) but only against this
    // file: opening, closing or saving any other document proceeds in parallel.
    PathLocks paths({path, recovered && detach_path ? recovery_original_path : std::string()});
    if (recovered && detach_path && !recovery_original_path.empty()) {
        if (native_policy::rooted()) native_policy::authored_reference(recovery_original_path);
        const std::string other = find_open_by_path_except(recovery_original_path, {});
        if (!other.empty())
            return {{"ok", false}, {"code", "path_bound_to_other_doc"}, {"other_doc_id", other}};
    }
    if (reuse_open && !detach_path) {
        const std::string existing = find_open_by_path_except(path, {});
        if (!existing.empty()) {
            json response = doc_activate(existing);
            response["doc_id"] = existing;
            response["name"] = response.value("tree", json::object()).value("name", std::string());
            response["reused"] = true;
            return response;
        }
    }

    std::string opened_doc_id;
    struct OpenRollback {
        std::string id;
        bool committed = false;
        ~OpenRollback() { if (!committed && !id.empty()) try { doc_close_with_path_lock(id); } catch (...) {} }
    } rollback;
    std::map<std::string, std::string> drawing_entries;  // restored after the session lock
    json resp;
    struct PendingWriteback {
        std::shared_ptr<Session> snapshot;
        NativeFileStamp stamp;
        std::string source_hash;
        std::string miss_reason;
        int features_executed = 0;
        std::shared_ptr<const AssemblyLiveSources> sources;
    };
    std::unique_ptr<PendingWriteback> pending_writeback;
    {
    DocLock lk;
    // Taken before the read: a write that lands after it makes a later write-back refuse.
    const NativeFileStamp opened_stamp =
        detach_path ? NativeFileStamp{} : stepplus_file_stamp(path);
    std::vector<uint8_t> part_mesh;
    StepPlusDoc loaded = stepplus_open(path, &part_mesh);  // throws OpError on a bad file

    // PART and ASSEMBLY containers both open in the C++ core (parts compile via
    // compile_session, assemblies via rebuild_assembly below — see the is_assembly branch).
    // Any OTHER schema (ecad/drawing/cam) has no doc_open session path, so it is rejected
    // BEFORE a session is created — code "unsupported".
    const std::string schema =
        loaded.doc.is_object() ? loaded.doc.value("schema", std::string()) : std::string();
    if (!schema.empty() && schema != "aicad.part/1" && schema != "aicad.asm/1")
        throw OpError("unsupported",
                      "doc_open: the C++ core handles only part/assembly documents (got schema '" +
                          schema + "')",
                      {{"schema", schema}, {"reason", "unsupported document kind"}});
    const bool cache_verified = stepplus_cache_verified(loaded.doc, loaded.extra, false, &part_mesh);

    auto sp = std::make_shared<Session>();
    if (display_quality) sp->display_quality = *display_quality;
    sp->doc_id = new_doc_id(loaded.doc, path);
    sp->doc = std::move(loaded.doc);
    sp->source_doc_hash = stepplus_doc_hash(sp->doc);
    sp->cache_trust = cache_verified ? "verified" : "unverified";
    // Validate the authored file, before detaching rewrites relative references
    // and gives its copy a unique display name. Those session-local changes do
    // not invalidate the saved assembly display; dependency fingerprints still do.
    // The same authored hash keys a build-state write-back (document.json stays as authored).
    const std::string persisted_assembly_hash =
        sp->is_assembly() && (loaded.extra.count("cache.json") || !detach_path)
            ? stepplus_doc_hash(sp->doc) : std::string();
    sp->revision = 0;
    set_session_path(*sp, detach_path ? std::string() : path);
    sp->file_stamp = opened_stamp;
    if (recovered && detach_path && !recovery_original_path.empty()) {
        set_session_path(*sp, recovery_original_path);
        const NativeFileStamp base = stepplus_file_stamp(recovery_original_path);
        const json actual = base.valid ? json{{"size", base.size}, {"mtime_ns", base.mtime_ns},
                                               {"ino", base.ino}} : json(nullptr);
        sp->file_stamp = base.valid && actual == recovery_base_stamp ? base : NativeFileStamp{};
    }
    // A recovered crash survivor is unsaved work whose artifact the caller deletes next: no
    // reproducible source to point at, and dirty so autosave, the quit prompt and doc-GC
    // keep protecting it until the user saves or discards it.
    if (recovered) sp->dirty = true;
    else if (detach_path) sp->native_source_path =
        native_policy::path_utf8(std::filesystem::absolute(std::filesystem::u8path(path)));
    // Detached imports must retain relative component references without retaining
    // the source's save destination. Resolve against the container, not process cwd.
    if (detach_path && sp->is_assembly()) {
        if (native_policy::rooted())
            sp->project_dir = native_policy::path_utf8(
                std::filesystem::absolute(std::filesystem::u8path(path)).parent_path());
        else absolutize_component_paths(sp->doc,
            std::filesystem::absolute(std::filesystem::u8path(path)).parent_path());
    }
    sp->extra_entries = std::move(loaded.extra);
    if (sp->is_assembly()) {
        sp->recovery_sources = restore_recovery_assembly_sources(sp->extra_entries, cache_verified);
        sp->recovery_sources_verified = cache_verified && bool(sp->recovery_sources);
    }
    // Stamp the document's own id to the new session id (mirrors blank_part).
    if (sp->doc.is_object()) sp->doc["id"] = sp->doc_id;
    // Recovery opens reserve a unique display name before registry publication.
    // Several retired "Part1" docs recover as Part1/Part2/…
    if (detach_path && sp->doc.is_object()) {
        const std::string want = sp->doc.value("name", std::string());
        if (!want.empty()) sp->doc["name"] = unique_doc_name(want);
    }
    const std::string sid = sp->doc_id;
    sp->refresh_summary();
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        sp->owns_journal = !for_reload;
        g_sessions[sid] = sp;
    }
    rollback.id = sid;
    Session& stored = lk.acquire(sid);
    std::optional<AssemblySourceScope> recovery_scope;
    if (stored.is_assembly()) recovery_scope.emplace(assembly_sources_for_session(stored));

    // Cache verdict surfaced on every open (contracts/stepplus.md §4): cache_hit, warm and,
    // on a miss, cache_miss_reason — never a silent full rebuild.
    bool cache_hit = false;
    bool warm = false;
    std::string miss_reason;
    json cache_diag = json::object();
    if (stored.is_assembly()) {
        // Migrate legacy bindings even if a persisted display cache avoids compilation.
        bind_assembly_reference_frames(stored.doc);
        // Assemblies compile via rebuild_assembly / asm_result — NOT compile_document —
        // exactly as doc_new(kind=assembly) does. base_dir is derived from stored.path
        // inside rebuild_assembly, so the components' saved source paths resolve.
        //
        // Persisted-geometry fast path (assembly flavour of the part cache below): if the
        // container carries a solved cache whose engine key + doc hash match AND every
        // component file is byte-for-byte the one the cache was built from (path+size+mtime
        // fingerprints), replay the saved response + mesh without loading a single
        // component. asm_result stays empty — the first interactive op that needs real
        // geometry lazily rebuilds (every consumer already guards with rebuild_assembly).
        auto cj = stored.extra_entries.find("cache.json");
        auto ca = stored.extra_entries.find("cache.aicm");
        auto missing = [&](const char* name) -> std::string {
            return loaded.skipped.count(name) ? "budget" : "absent";
        };
        if (cj == stored.extra_entries.end()) {
            miss_reason = missing("cache.json");
        } else if (ca == stored.extra_entries.end()) {
            miss_reason = missing("cache.aicm");
        } else {
            try {
                json header = json::parse(cj->second);
                const std::string base_dir = native_policy::path_utf8(
                    std::filesystem::u8path(path).parent_path());
                json components = header.value("components", json());
                if (header.contains("recovery_base") && header["recovery_base"].is_string())
                    components = rebase_assembly_fingerprints(
                        std::move(components), header["recovery_base"].get<std::string>(),
                        base_dir, true);
                if (!header.is_object() || !header.contains("response") ||
                    !header["response"].is_object())
                    miss_reason = "decode_error";
                else if (!stepplus_cache_engine_matches(header.value("engine", std::string())) ||
                         (header.value("assembly_appearance", 0) != 1 &&
                          header.value("assembly_appearance", 0) != 2))
                    miss_reason = "engine_key";
                else if (header.value("doc_hash", std::string()) != persisted_assembly_hash)
                    miss_reason = "doc_hash";
                else if (!header.value("solved", false))
                    miss_reason = "unsolved";
                else if (!cache_verified && stored.recovery_sources && !stored.recovery_sources->empty())
                    miss_reason = "unverified_recovery_sources";
                else if (header.value("display_quality", std::string()) !=
                         ::geom::display_quality_name(stored.display_quality))
                    miss_reason = "display_quality";
                else if (!saved_mesh_complete(header, ca->second))
                    miss_reason = "mesh_incomplete";
                else if (!asm_live_fingerprints_match(stored.doc, base_dir, components))
                    miss_reason = "components_changed";
                if (miss_reason.empty()) {
                    resp = header["response"];
                    std::string ap = publish_doc_aicm(stored.doc_id, stored.revision,
                        reinterpret_cast<const uint8_t*>(ca->second.data()), ca->second.size());
                    if (!ap.empty()) {
                        if (!resp.contains("tess") || !resp["tess"].is_object())
                            resp["tess"] = json::object();
                        resp["tess"]["aicm_path"] = ap;
                    } else {
                        resp["tess"].erase("aicm_path");
                        resp["tess"]["mesh_error"] = "aicm_publication_failed";
                        resp["mesh_error"] = "aicm_publication_failed";
                    }
                    resp["revision"] = stored.revision;
                    resp["tree"] = reply_tree(stored.doc);
                    cache_hit = true;
                    warm = true;
                    stored.cached_assembly_response = resp;
                    // Detached desktops resolve component references absolutely. Keep
                    // their saved fingerprints in the same frame for the first activation;
                    // a spurious source refresh would discard the digest being verified.
                    const auto session_base = component_source_base(stored);
                    stored.asm_sources = detach_path && base_dir != session_base
                        ? rebase_assembly_fingerprints(std::move(components), base_dir, session_base, false)
                        : std::move(components);
                    stored.asm_source_versions = AssemblySourceScope::current();
                    update_assembly_dependencies(stored, stored.asm_sources, session_base);
                }
            } catch (...) {
                miss_reason = "decode_error";  // stale/corrupt cache -> full rebuild
            }
        }
        if (!cache_hit) {
            // No saved assembly display was consumed: this response is built
            // synchronously. Component build states can still mark it unverified.
            stored.cache_trust = "verified";
            retry_failed_components();
            rebuild_assembly(stored);
            resp = ops_response_assembly(stored, json::object());
            warm = true;
        }
        for (const auto& [name, why] : loaded.skipped) cache_diag["skipped"][name] = why;
    } else {
        // Warm cold-open via the persisted build state: replay the saved display AND hand
        // the session its compile (checkpoints / solved bodies), so neither the open nor the
        // first activate/pick/measure/save runs the feature tree, and the first edit executes
        // only the edited tail (document.json stays authoritative: every entry is keyed).
        PartCacheOpen po = open_part_from_caches(
            stored, loaded.skipped, ::aicm::CowVec<uint8_t>(std::move(part_mesh)), with_exact);
        resp = std::move(po.resp);
        cache_hit = po.hit;
        warm = po.warm;
        miss_reason = std::move(po.miss_reason);
        cache_diag = std::move(po.diag);
    }  // end part-vs-assembly branch
    // Build-state write-back (contracts/stepplus.md §17): an open that had to rebuild saves
    // that build into the file it came from, so the next open — by any client, in any
    // process — is warm instead of re-resolving the whole tree.
    const bool unverified_cached_state = !cache_verified &&
        (cache_hit || (cache_diag.contains("checkpoints") &&
                      cache_diag["checkpoints"].value("restored", false)));
    if (unverified_cached_state && !for_reload) {
        schedule_cache_verification(stored);
        cache_diag["verification"] = "background";
    }
    if (!cache_hit && !stored.cache_verification_pending && !stored.is_assembly() &&
        stored.compiled && stored.compiled->ok)
        stored.cache_trust = "verified";  // a complete fresh solve, not merely an authenticated prefix
    if (!detach_path && !cache_hit && !stored.cache_verification_pending) {
        pending_writeback = std::make_unique<PendingWriteback>();
        pending_writeback->snapshot = std::make_shared<Session>();
        Session& scratch = *pending_writeback->snapshot;
        seed_cached_scratch(scratch, stored);
        scratch.doc_id = stored.doc_id + "-writeback-" +
            std::to_string(g_ckpt_seq.fetch_add(1, std::memory_order_relaxed));
        scratch.asm_result = stored.asm_result;
        scratch.asm_sources = stored.asm_sources;
        scratch.asm_display = stored.asm_display;
        for (const auto& [name, data] : stored.extra_entries) {
            if (name != "cache.json" && name != "cache.aicm" &&
                name != "cache.brep" && name != "cache.ckpt" &&
                name != "cache.provenance" && name != "geometry.step")
                scratch.extra_entries.emplace(name, data);
        }
        pending_writeback->stamp = opened_stamp;
        pending_writeback->source_hash = stored.is_assembly() ? persisted_assembly_hash
                                                              : stored.source_doc_hash;
        pending_writeback->miss_reason = miss_reason;
        pending_writeback->features_executed = cache_diag.value("features_executed", 0);
        pending_writeback->sources = assembly_live_sources();
    }
    cache_response_fields(stored, resp);
    resp["metadata_revision"] = stored.metadata_revision;
    resp["cache_hit"] = cache_hit;
    resp["warm"] = warm;
    if (!cache_hit) resp["cache_miss_reason"] = miss_reason;
    resp["cache"] = std::move(cache_diag);
    resp["doc_id"] = stored.doc_id;
    resp["display_quality"] = ::geom::display_quality_name(stored.display_quality);
    if (stored.doc.is_object())
        resp["name"] = stored.doc.value("name", std::string());
    opened_doc_id = stored.doc_id;
    // Capture embedded drawings to restore AFTER releasing the session lock (registering
    // a drawing takes the drawing lock; doing it here would invert the lock order).
    for (const auto& [name, data] : stored.extra_entries)
        if (name.rfind("drawings/", 0) == 0) drawing_entries[name] = data;

    // Preserve cache/last-good warnings alongside container and feature diagnostics.
    json warnings = resp.value("warnings", json::array());
    if (!warnings.is_array()) warnings = json::array();
    for (const std::string& w : loaded.warnings) warnings.push_back(w);
    std::vector<std::string> failed;
    if (!stored.is_assembly() && stored.compiled && stored.compiled_rev == stored.revision)
        for (const FeatureStatus& st : stored.compiled->statuses)
            if (!st.ok) failed.push_back(st.id);
    if (!failed.empty()) {
        std::string msg = std::to_string(failed.size()) + " feature(s) failed to rebuild: [";
        for (std::size_t i = 0; i < failed.size(); ++i) {
            if (i) msg += ", ";
            msg += "'" + failed[i] + "'";
        }
        msg += "]";
        warnings.push_back(msg);
    }
    resp["warnings"] = warnings;
    }  // release the session lock before restoring drawings (lock-order safety)

    if (pending_writeback && !for_reload) {
        // Serializing and publishing the build (zip, STEP, flush) is not needed to show the
        // part: the reply goes now and the write runs behind it under this file's path lock,
        // which a save, a reopen or a close of the same file waits for. Its guards are the
        // synchronous ones: the stamp taken before the read and the authored hash.
        std::shared_ptr<PendingWriteback> pending(std::move(pending_writeback));
        json checked;
        {
            AssemblySourceScope source_scope(pending->sources);
            checked = write_back_build_state(*pending->snapshot, path, pending->stamp,
                                             pending->source_hash, pending->miss_reason,
                                             pending->features_executed, /*checks_only=*/true);
        }
        if (checked.contains("reason")) {
            resp["cache"]["writeback"] = std::move(checked);
            chudware::aicm_handoff::release_older_than(pending->snapshot->doc_id,
                                                       pending->snapshot->revision + 1);
        } else {
            g_cache_verification_active.fetch_add(1, std::memory_order_acq_rel);
            try {
                OpenWritebacks& writebacks = open_writebacks();
                std::lock_guard<std::mutex> registry(writebacks.mutex);
                for (auto it = writebacks.by_path.begin(); it != writebacks.by_path.end();) {
                    if (it->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                        it = writebacks.by_path.erase(it);
                    else ++it;
                }
                writebacks.by_path[path] = tracked_background_task([pending, path]() {
                    struct Finish {
                        Session& scratch;
                        ~Finish() {
                            chudware::aicm_handoff::release_older_than(scratch.doc_id, scratch.revision + 1);
                            g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
                        }
                    } finish{*pending->snapshot};
                    try {
                        PathLocks paths({path});
                        AssemblySourceScope source_scope(std::move(pending->sources));
                        const json report = write_back_build_state(
                            *pending->snapshot, path, pending->stamp, pending->source_hash,
                            pending->miss_reason, pending->features_executed);
                        if (report.value("written", false))
                            acknowledge_cache_writeback(path, pending->stamp, pending->snapshot->file_stamp);
                        else if (report.value("reason", std::string()) != "file_changed")
                            std::fprintf(stderr, "build-state writeback failed for %s: %s\n",
                                         path.c_str(), report.dump().c_str());
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "build-state writeback failed for %s: %s\n", path.c_str(), e.what());
                    } catch (...) {
                        std::fprintf(stderr, "build-state writeback failed for %s\n", path.c_str());
                    }
                });
                checked["reason"] = "scheduled";
                resp["cache"]["writeback"] = std::move(checked);
            } catch (const std::exception& e) {
                g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
                resp["cache"]["writeback"] = {{"written", false}, {"reason", "scheduling_failed"},
                                              {"error", e.what()}};
            }
        }
    } else if (pending_writeback) {
        Session& scratch = *pending_writeback->snapshot;
        AssemblySourceScope source_scope(std::move(pending_writeback->sources));
        try {
            resp["cache"]["writeback"] = write_back_build_state(
                scratch, path, pending_writeback->stamp, pending_writeback->source_hash,
                pending_writeback->miss_reason, pending_writeback->features_executed);
            if (scratch.file_stamp.valid) {
                DocLock lock;
                Session& live = require_session(opened_doc_id);
                if (live.path == path && live.file_stamp == pending_writeback->stamp)
                    live.file_stamp = scratch.file_stamp;
            }
        } catch (const std::exception& e) {
            resp["cache"]["writeback"] = {{"written", false}, {"reason", e.what()}};
        }
        chudware::aicm_handoff::release_older_than(scratch.doc_id, scratch.revision + 1);
    }
    if (for_reload) {
        DocLock lock;
        set_session_path(require_session(opened_doc_id), {});
        resp["drawings"] = json::array();
        rollback.committed = true;
        return resp;
    }

    // W12+ — restore any embedded drawings as FRESH drawing sessions re-pointed at this
    // reopened part, so they project against the reopened bodies. Fully contained: a
    // malformed / non-drawing entry is skipped, never breaking the part open. The host
    // reads resp["drawings"] to re-create the Drawing tabs (doc_mirror lastOpenedDrawings).
    json drawings = json::array();
    for (const auto& [name, data] : drawing_entries) {
        try {
            json ddoc = json::parse(data);
            drawings.push_back(register_restored_drawing(ddoc, opened_doc_id, true));
        } catch (const std::exception&) {
            // skip a malformed drawing entry (mirrors stepplus.restore_drawings)
        }
    }
    resp["drawings"] = drawings;
    rollback.committed = true;
    return resp;
}

json doc_open(const std::string& path, bool as_solid, bool detach_path, bool recovered,
              bool reuse_open, const std::string& recovery_original_path,
              const json& recovery_base_stamp, const std::string& display_quality,
              bool with_exact) {
    std::optional<::geom::DisplayQuality> quality;
    if (!display_quality.empty()) {
        ::geom::DisplayQuality q = ::geom::DisplayQuality::Fine;
        if (!::geom::display_quality_parse(display_quality, q))
            throw OpError("invalid_op",
                          "doc_open: display_quality must be draft|standard|fine, got '" +
                              display_quality + "'",
                          {{"display_quality", display_quality}, {"reason", "bad quality"}});
        quality = q;
    }
    return doc_open_impl(path, as_solid, detach_path, recovered, reuse_open, false,
                         quality, recovery_original_path, recovery_base_stamp, with_exact);
}

json doc_reload(const std::string& doc_id, long expected_revision, long expected_metadata_revision) {
    std::string path;
    ::geom::DisplayQuality quality;
    {
        DocLock lock;
        Session& live = require_session(doc_id);
        path = live.path;
        quality = live.display_quality;
    }
    if (path.empty())
        throw OpError("io_error", "doc_reload: document has no bound path", {{"doc_id", doc_id}});

    // Stage with the ordinary cache-aware open path, but do not register its
    // drawings or publish it as an assembly source. Commit only after the file
    // and destination are rechecked under both session locks.
    json response = doc_open_impl(path, false, false, false, false, true, quality);
    const std::string staged_id = response.at("doc_id").get<std::string>();
    struct CloseStage {
        std::string id;
        ~CloseStage() { try { doc_close(id); } catch (...) {} }
    } close_stage{staged_id};

    {
        DocLock lock;
        Session& live = require_session(doc_id);
        Session& staged = require_session(staged_id);
        if ((expected_revision >= 0 && live.revision != expected_revision) ||
            (expected_metadata_revision >= 0 && live.metadata_revision != expected_metadata_revision))
            return {{"ok", false}, {"code", "stale_revision"},
                    {"current_revision", live.revision},
                    {"current_metadata_revision", live.metadata_revision}};
        if (live.path != path || !(stepplus_file_stamp(path) == staged.file_stamp))
            throw OpError("file_changed", "doc_reload: file changed during reload",
                          {{"doc_id", doc_id}, {"path", path}});
        const long revision = live.revision + 1;
        const bool current_compile = staged.compiled && staged.compiled_rev == staged.revision;
        live.undo_stack.clear();
        live.redo_stack.clear();
        live.checkpoints.clear();
        live.active_sketch.reset();
        live.doc = std::move(staged.doc);
        live.doc["id"] = doc_id;
        live.revision = revision;
        ++live.metadata_revision;
        live.dirty = staged.dirty;
        live.file_stamp = staged.file_stamp;
        live.source_doc_hash = std::move(staged.source_doc_hash);
        live.unverified_source_doc = std::move(staged.unverified_source_doc);
        live.unverified_materialized_hash = std::move(staged.unverified_materialized_hash);
        live.unverified_source_was_dirty = staged.unverified_source_was_dirty;
        live.native_source_path.clear();
        live.history_private_origin = false;
        live.cache_trust = std::move(staged.cache_trust);
        live.cache_verification_pending = false;
        live.cache_verification = std::move(staged.cache_verification);
        live.cache_warnings = std::move(staged.cache_warnings);
        live.scad_cache_identity = std::move(staged.scad_cache_identity);
        live.extra_entries = std::move(staged.extra_entries);
        live.recovery_sources = std::move(staged.recovery_sources);
        live.recovery_sources_verified = staged.recovery_sources_verified;
        live.mesh_ref_cached_sha.clear();
        live.mesh_ref_cached.reset();
        live.mesh_ref_stats_cache.clear();
        live.mesh_ref_only_revision = -1;
        live.compiled = std::move(staged.compiled);
        live.compiled_rev = current_compile ? revision : -1;
        live.compiled_partial = staged.compiled_partial;
        live.last_good_display = std::move(staged.last_good_display);
        live.last_good_body_metadata = std::move(staged.last_good_body_metadata);
        live.compile_cache = std::move(staged.compile_cache);
        live.ckpt_memo = std::move(staged.ckpt_memo);
        live.ckpt_memo_report = std::move(staged.ckpt_memo_report);
        live.ckpt_memo_stamp = staged.ckpt_memo_stamp;
        live.ckpt_memo_doc_hash = std::move(staged.ckpt_memo_doc_hash);
        live.external_projection_cache = ExternalProjectionCache{};
        live.face_info_shape.Nullify();
        live.face_infos.clear();
        live.integrity_memo.reset();
        live.asm_result = std::move(staged.asm_result);
        live.asm_sources = std::move(staged.asm_sources);
        live.asm_source_versions = std::move(staged.asm_source_versions);
        live.asm_warm = std::move(staged.asm_warm);
        live.asm_display = AssemblyDisplay{};
        live.asm_display_chunks.clear();
        live.asm_display_chunks_source.reset();
        live.cached_assembly_response = json();
        if (live.is_assembly())
            update_assembly_dependencies(live, live.asm_sources, component_source_base(live));
        else
            remove_assembly_dependencies(doc_id);

        if (response.contains("tess") && response["tess"].is_object() &&
            response["tess"].value("aicm_path", json()).is_string()) {
            const std::string uri = response["tess"]["aicm_path"].get<std::string>();
            if (!uri.empty()) {
                chudware::aicm_handoff::Mapping mapping;
                std::string error, published;
                if (chudware::aicm_handoff::map(uri, mapping, error)) {
                    published = publish_doc_aicm(doc_id, revision, mapping.data, mapping.size);
                    chudware::aicm_handoff::unmap(mapping);
                }
                if (published.empty()) {
                    response["tess"].erase("aicm_path");
                    response["tess"]["mesh_error"] = "aicm_publication_failed";
                    response["mesh_error"] = "aicm_publication_failed";
                } else {
                    response["tess"]["aicm_path"] = published;
                }
            }
        }
        response["doc_id"] = doc_id;
        response["revision"] = revision;
        response["metadata_revision"] = live.metadata_revision;
        response["tree"] = reply_tree(live.doc);
        response["name"] = live.doc.value("name", std::string());
        if (live.is_assembly() && !live.asm_result && response.value("cache_hit", false))
            live.cached_assembly_response = response;
        dep_notify_unlocked(doc_id, revision);
        if (live.cache_trust == "unverified" && response.value("warm", false)) {
            schedule_cache_verification(live);
            cache_response_fields(live, response);
        }
    }
    return response;
}

}  // namespace chudware::doc
