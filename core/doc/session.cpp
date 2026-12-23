// Session storage, locking, undo journals and document lifetime. Public entry
// points are declared in session.h. Edits run against a working copy in
// session_rebuild.cpp and commit only after the entire batch succeeds.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_ops_internal.h"
#include "doc/session_tasks.h"

#include "doc/drawing_session.h"
#include "doc/request_cancel.h"
#include "geom/dress.h"
#include "sim/sim_cancel.h"
#include "util/aicm_handoff.h"
#include "util/expr.h"
#include "util/sha256.h"

#include <BRepBuilderAPI_Copy.hxx>
#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>
#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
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
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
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

namespace session_detail {

Session::~Session() {
    // Clean shutdown / last shared_ptr drop: free any spilled undo journal.
    // Scratch/temp sessions (owns_journal=false) must not touch the live dir.
    if (!owns_journal) return;
    undo_stack.clear();
    redo_stack.clear();
    wipe_undo_journal(doc_id);
}

std::mutex g_cache_refresh_mtx;
std::function<void(const std::string&, const json&)> g_cache_refresh_sink;

void cache_response_fields(Session& s, json& response) {
    response["cache_trust"] = s.cache_trust;
    response["cache_verification_pending"] = s.cache_verification_pending;
    if (!s.cache_verification.empty()) response["cache_verification"] = s.cache_verification;
    if (!s.cache_warnings.empty()) response["warnings"] = s.cache_warnings;
}

// Only the untouched template can be discarded with an empty tab. Selecting
// the same alloy explicitly replaces the material and clears the marker.
static const json& template_material() {
    static const json material{{"key", "alu_6061"}, {"default", true}};
    return material;
}

// Called with mtx held (or before registry publication). Build outside the
// snapshot mutex: readers only wait for the final, small summary swap.
void Session::refresh_summary() {
    // Drop the previous solve's analysis buffers as soon as an edit completes,
    // even if there is never another measurement on this document.
    if (measurements && !measurements_current()) {
        if (measurements->has_thickness) release_thickness_studies(doc_id);
        measurements.reset();
    }
    const bool isAsm = is_assembly();
    const auto count = [&](const char* key) {
        return doc.is_object() && doc.contains(key) && doc[key].is_array()
                   ? static_cast<int>(doc[key].size()) : 0;
    };
    const int feature_count = count("features");
    const int component_count = count("components");
    const int mesh_reference_count = count("mesh_references");
    const std::string& name = doc.is_object() && doc.contains("name") && doc["name"].is_string()
                                  ? doc["name"].get_ref<const std::string&>() : doc_id;
    {
        std::lock_guard<std::mutex> summary(summary_mtx);
        // Unchanged reads do not allocate or rescan the authored document.
        const json* previous_stamp = summary_snapshot.is_object() &&
                                     summary_snapshot.contains("file_stamp")
                                         ? &summary_snapshot["file_stamp"] : nullptr;
        const bool stamp_matches = previous_stamp && (file_stamp.valid
            ? previous_stamp->is_object() && (*previous_stamp)["size"] == file_stamp.size &&
              (*previous_stamp)["mtime_ns"] == file_stamp.mtime_ns &&
              (*previous_stamp)["ino"] == file_stamp.ino
            : previous_stamp->is_null());
        if (summary_snapshot.is_object() &&
            summary_snapshot["revision"] == revision &&
            summary_snapshot["metadata_revision"] == metadata_revision &&
            summary_snapshot["dirty"] == dirty && stamp_matches &&
            summary_snapshot["name"] == name &&
            summary_snapshot["kind"] == (isAsm ? "assembly" : "part") &&
            (path.empty() ? summary_snapshot["path"].is_null() : summary_snapshot["path"] == path) &&
            (native_source_path.empty() ? summary_snapshot["native_source_path"].is_null()
                                       : summary_snapshot["native_source_path"] == native_source_path) &&
            summary_snapshot["feature_count"] == feature_count &&
            summary_snapshot["component_count"] == component_count &&
            summary_snapshot.value("mesh_reference_count", 0) == mesh_reference_count)
            return;
    }
    bool empty = metadata_revision == 0 && feature_count == 0 && mesh_reference_count == 0 &&
                 (!isAsm || (component_count == 0 && count("mates") == 0));
    if (empty && doc.is_object()) {
        // Ignore identity and defaults, but preserve all authored fields, including
        // studies, equations, metadata and forward-compatible unknown content.
        for (auto it = doc.begin(); it != doc.end(); ++it) {
            const auto& key = it.key();
            const json& value = it.value();
            if (key == "schema" || key == "id" || key == "name") continue;
            if (key == "units" && value.is_object() && value.size() == 1 &&
                value.contains("system") && value["system"] == "MMGS") continue;
            if (key == "material" && !isAsm && value == template_material()) continue;
            if (key == "equations" && value.is_object() && value.size() == 1 &&
                value.contains("globals") && value["globals"].is_array() &&
                value["globals"].empty()) continue;
            if (value.is_null() || ((value.is_array() || value.is_object() || value.is_string()) &&
                                    value.empty())) continue;
            empty = false;
            break;
        }
    }
    const json stamp_json = file_stamp.valid
        ? json{{"size", file_stamp.size}, {"mtime_ns", file_stamp.mtime_ns}, {"ino", file_stamp.ino}}
        : json(nullptr);
    json reproducible_from = json::array();
    if (path.empty() && !native_source_path.empty() && revision == 0 && !dirty) {
        reproducible_from.push_back(native_source_path);
    } else if (!isAsm && path.empty() && native_source_path.empty() &&
               feature_count > 0 && mesh_reference_count == 0 && revision <= feature_count) {
        for (const json& f : doc["features"]) {
            if (!f.is_object() || f.value("type", std::string()) != "import") {
                reproducible_from.clear();
                break;
            }
            const json& p = f.contains("params") && f["params"].is_object() ? f["params"] : f;
            const std::string src = p.contains("source_path") && p["source_path"].is_string()
                                        ? p["source_path"].get<std::string>() : std::string();
            if (src.empty() || !std::filesystem::u8path(src).is_absolute()) {
                reproducible_from.clear();
                break;
            }
            reproducible_from.push_back(src);
        }
    }
    json next = {
        {"doc_id", doc_id}, {"name", name}, {"kind", isAsm ? "assembly" : "part"},
        {"path", path.empty() ? json(nullptr) : json(path)},
        {"file_stamp", stamp_json},
        {"native_source_path", native_source_path.empty() ? json(nullptr) : json(native_source_path)},
        {"native_source_edited", !native_source_path.empty() && revision > study_revisions},
        {"revision", revision}, {"metadata_revision", metadata_revision},
        {"dirty", dirty}, {"feature_count", feature_count},
        {"component_count", component_count}, {"mesh_reference_count", mesh_reference_count},
        {"empty", empty},
        {"reproducible_from", std::move(reproducible_from)},
    };
    std::lock_guard<std::mutex> summary(summary_mtx);
    summary_snapshot.swap(next);
}

constexpr std::size_t kCheckpointLimit = 32;  // PM-cancel snapshots

// ---- Undo disk journal (P2 multi-user / long sessions) -----------------------
// Path: <stateDir>/hostd_undo/<instance-key>/<doc_id>/<seq>.json
// Ephemeral spill only: there is no persistent undo-stack index and it is not
// crash recovery. Entries are deleted when their live session closes.
// stateDir mirrors services/ipc/ipc_discovery stateDir() without linking it
// (libchudware must not pull the hostd IPC layer).
static std::string undo_state_dir() {
    if (const char* x = std::getenv("XDG_DATA_HOME"); x && *x)
        return std::string(x) + "/Chudware";
    if (const char* h = std::getenv("HOME"); h && *h)
        return std::string(h) + "/.local/share/Chudware";
#ifdef _WIN32
    if (const char* a = std::getenv("APPDATA"); a && *a)
        return std::string(a) + "\\Chudware";
#endif
    return "Chudware";
}

static std::string undo_instance_key() {
    if (const char* k = std::getenv("CHUDWARE_INSTANCE_KEY"); k && *k) return k;
    // Per-process fallback so two daemons without CHUDWARE_INSTANCE_KEY never share
    // hostd_undo/ (doc ids are sequential and would collide across processes).
    // The real instance key is fnv1a(hostd realpath) — libchudware cannot see that
    // path, so isolate by pid instead.
#ifdef _WIN32
    return "inproc-" + std::to_string(static_cast<unsigned long>(::GetCurrentProcessId()));
#else
    return "inproc-" + std::to_string(static_cast<long>(::getpid()));
#endif
}

static std::filesystem::path undo_journal_dir(const std::string& doc_id) {
    return std::filesystem::path(undo_state_dir()) / "hostd_undo" / undo_instance_key() /
           doc_id;
}

void wipe_undo_journal(const std::string& doc_id) {
    if (doc_id.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(undo_journal_dir(doc_id), ec);
}

// Monotonic spill sequence per process (file names only need uniqueness).
static std::atomic<std::uint64_t> g_undo_spill_seq{1};

std::string materialize_history_entry(const HistoryEntry& entry) {
    if (!entry.file) return entry.snapshot.text();
    const auto& file = *entry.file;
    std::ifstream in(file.path, std::ios::binary | std::ios::ate);
    if (in && in.tellg() == static_cast<std::streamoff>(file.size)) {
        std::string text(file.size, '\0');
        in.seekg(0);
        if (in.read(text.data(), static_cast<std::streamsize>(text.size()))) return text;
    }
    throw OpError("io_error", "history entry lost (undo journal unreadable)",
                  {{"reason", "stub materialize failed"}, {"path", file.path.string()}});
}

bool spill_history_entry(const std::string& doc_id, HistoryEntry& entry) {
    if (entry.file) return true;
    if (doc_id.empty()) return false;
    std::error_code ec;
    const auto dir = undo_journal_dir(doc_id);
    std::filesystem::create_directories(dir, ec);
    if (ec) return false;
    const auto seq = g_undo_spill_seq.fetch_add(1, std::memory_order_relaxed);
    auto file = std::make_unique<HistoryFile>();
    file->path = dir / (std::to_string(seq) + ".json");
    file->size = entry.snapshot.size();
    std::ofstream out(file->path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    entry.snapshot.write(out);
    out.close();
    if (!out) return false;  // Keep the original snapshot on a short write or failed flush.
    entry.file = std::move(file);
    entry.snapshot = {};
    return true;
}

// =============================================================================
// Per-doc engine locking
// =============================================================================
//
// Lock order (MUST be respected to avoid deadlock):
//   1. Session mutexes, ordered by doc_id ascending (never hold A then wait for
//      B if A > B lexicographically — upgrade path unlocks + relocks sorted).
//   2. g_registry_mtx — protects g_sessions map + g_dep_registry. Taken only
//      briefly to pin shared_ptr<Session> or mutate the map; NEVER held while
//      waiting on a session mutex (pin-then-lock pattern).
//
// Cross-doc ops (refresh_derived, resolve_source_session): either already hold
// both docs via DocLock multi-acquire, or snapshot the source under a brief
// source-doc lock. dep_notify only touches g_dep_registry under the registry
// lock (no session data).
//
// DocLock is lazy: construction registers the RAII owner on this thread;
// require_session(doc_id) acquires that doc's mutex on first touch. Two docs
// edit concurrently without cross-blocking.

// Registry: map of live sessions. Sessions are heap-allocated so pins stay
// valid after erase (in-flight DocLocks hold shared_ptr until unlock).
std::mutex g_registry_mtx;
std::map<std::string, std::shared_ptr<Session>> g_sessions;
std::atomic<std::uint64_t> g_cache_verification_active{0};

// Keep a joinable record of every document background task, including work
// spawned by a verification. Embedders drain it before static destruction.
BackgroundTaskRegistry& background_task_registry() {
    static auto& registry = *new BackgroundTaskRegistry;
    return registry;
}

void drain_tracked_background_tasks() {
    auto& registry = background_task_registry();
    for (;;) {
        std::vector<std::shared_future<void>> batch;
        {
            std::lock_guard<std::mutex> lock(registry.mutex);
            if (registry.futures.empty()) return;
            batch.swap(registry.futures);
        }
        for (auto& future : batch) future.wait();
        // A task can enqueue descendants; collect them on the next pass.
    }
}

namespace {
// Assembly source snapshots and the reverse dependency index never hold a
// document lock while looking up another document. Immutable compiled payloads
// stay alive through shared_ptrs while an assembly is rebuilding.
struct LiveSourceEntry {
    std::shared_ptr<const AssemblyLiveSource> source;
    std::uint64_t sequence = 0;
};
std::mutex g_assembly_sources_mtx;
std::map<std::string, std::map<std::string, LiveSourceEntry>> g_assembly_sources;
std::shared_ptr<const AssemblyLiveSources> g_assembly_source_snapshot;
std::map<std::string, std::set<std::string>> g_assembly_dependents;
std::map<std::string, std::set<std::string>> g_assembly_dependencies;
std::uint64_t g_assembly_source_sequence = 0;
}  // namespace

std::string canonical_source_path(const std::string& path) {
    if (path.empty()) return {};
    std::error_code ec;
    auto absolute = std::filesystem::absolute(std::filesystem::u8path(path), ec);
    if (ec) absolute = std::filesystem::u8path(path).lexically_normal();
    auto canonical = std::filesystem::weakly_canonical(absolute, ec);
    return native_policy::path_utf8(ec ? absolute.lexically_normal() : canonical);
}

static json source_file_stamp(const NativeFileStamp& stamp) {
    if (!stamp.valid) return nullptr;
    return {{"size", stamp.size}, {"mtime_ns", stamp.mtime_ns},
            {"ino", stamp.ino}, {"device", stamp.device}};
}

std::shared_ptr<const AssemblyLiveSources> assembly_sources_for_session(
        const Session& s, std::shared_ptr<const AssemblyLiveSources> current) {
    if (!current) current = AssemblySourceScope::current();
    if (!current) current = assembly_live_sources();
    if (!s.recovery_sources || s.recovery_sources->empty()) return current;
    auto merged = std::make_shared<AssemblyLiveSources>();
    for (const auto& [path, source] : *s.recovery_sources) {
        // A later disk replacement wins over the captured source; an unchanged
        // base file is older than the unsaved revision captured in recovery.
        if (source_file_stamp(stepplus_file_stamp(path)) == source->base_file_stamp)
            (*merged)[path] = source;
    }
    for (const auto& [path, source] : *current) (*merged)[path] = source;
    return merged;
}

static std::shared_ptr<const AssemblyLiveSource> find_assembly_live_source(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
    const auto found = g_assembly_sources.find(path);
    if (found == g_assembly_sources.end()) return {};
    const LiveSourceEntry* latest = nullptr;
    for (const auto& [id, entry] : found->second)
        if (!latest || entry.sequence > latest->sequence) latest = &entry;
    return latest ? latest->source : nullptr;
}

static void erase_assembly_source_locked(const std::string& path, const std::string& id) {
    auto found = g_assembly_sources.find(path);
    if (found == g_assembly_sources.end()) return;
    if (found->second.erase(id)) g_assembly_source_snapshot.reset();
    if (found->second.empty()) g_assembly_sources.erase(found);
}

// What an open part publishes to assemblies: its bodies on their own topology (curves,
// surfaces and mesh shared). Assemblies read and mesh these under their own locks only,
// while this session keeps meshing and checking its bodies in place under its lock
// (exact_geometry_stats' BRepCheck, fit and field sampling at 0.1 mm); BRepMesh rewrites
// each edge's polygon list in place, so shared TShapes raced and faulted. Null when a body
// cannot be copied: the assembly then compiles the published document itself.
static std::shared_ptr<const CompileResult> assembly_part_snapshot(const CompileResult& r) {
    auto out = std::make_shared<CompileResult>();
    out->ok = r.ok;
    out->statuses = r.statuses;
    out->owner_map = r.owner_map;
    out->shapes.reserve(r.shapes.size());
    try {
        for (const TopoDS_Shape& shape : r.shapes)
            out->shapes.push_back(shape.IsNull() ? shape
                : BRepBuilderAPI_Copy(shape, Standard_False, Standard_True).Shape());
    } catch (const Standard_Failure&) {
        return nullptr;
    }
    return out;
}

// Caller owns s.mtx. Capture only a changed committed revision or save/path
// transition, and defer any dependent work until every document lock is released.
static void capture_assembly_source(Session& s, std::vector<std::string>& changed_paths) {
    if (!s.owns_journal) return;
    if (!s.observed_source_path || s.observed_source_input_path != s.path) {
        std::string path = canonical_source_path(s.path);
        if (s.observed_source_path && *s.observed_source_path != path) {
            if (!s.observed_source_path->empty()) changed_paths.push_back(*s.observed_source_path);
            if (!path.empty()) changed_paths.push_back(path);
        }
        s.observed_source_path = std::move(path);
        s.observed_source_input_path = s.path;
    }
    const std::string& path = *s.observed_source_path;

    if (!s.published_source_path.empty() && s.published_source_path != path) {
        std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
        erase_assembly_source_locked(s.published_source_path, s.doc_id);
        changed_paths.push_back(s.published_source_path);
        s.published_source_path.clear();
        s.published_source.reset();
        s.published_part_origin.reset();
        s.published_source_revision = -1;
    }
    if (s.mesh_ref_only_revision == s.revision && s.dirty) {
        s.published_source_revision = s.revision;
        return;
    }
    if (!s.dirty) {
        if (!s.published_source_path.empty()) {
            const AssemblyLiveSource* previous = s.published_source.get();
            bool changed = !previous || previous->unverified || !s.file_stamp.valid ||
                           !(stepplus_file_stamp(s.path) == s.file_stamp) ||
                           previous->doc_hash != s.source_doc_hash;
            {
                std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
                erase_assembly_source_locked(s.published_source_path, s.doc_id);
                const auto remaining = g_assembly_sources.find(s.published_source_path);
                if (remaining != g_assembly_sources.end()) {
                    const LiveSourceEntry* latest = nullptr;
                    for (const auto& [id, entry] : remaining->second)
                        if (!latest || entry.sequence > latest->sequence) latest = &entry;
                    changed = !previous || !latest || !latest->source || previous->unverified ||
                              latest->source->unverified ||
                              latest->source->doc_hash != previous->doc_hash;
                }
            }
            // Saving the exact live revision changes its backing identity, not its
            // geometry. A second refresh here races close and needlessly rebuilds
            // dependents; genuinely different disk/live content still propagates.
            if (changed) changed_paths.push_back(s.published_source_path);
            s.published_source_path.clear();
            s.published_source.reset();
            s.published_part_origin.reset();
            s.published_source_revision = -1;
        }
        return;
    }
    if (path.empty()) return;
    // A rolled-back view (PM preview_through, interactive sketch stop) is not this
    // revision's build. Publishing its document made every dependent assembly compile
    // the complete part itself for each preview; keep the last complete publication
    // until a complete compile of this revision exists.
    if (s.sketch_prefix && s.sketch_prefix_rev == s.revision &&
        !(s.compiled && s.compiled_rev == s.revision)) return;
    if (s.published_source && s.published_source_revision == s.revision &&
        s.published_source->unsaved == s.dirty &&
        s.published_source->unverified == (s.cache_trust == "unverified")) return;

    const std::string hash = stepplus_doc_hash(s.doc);
    const bool content_changed = !s.published_source || s.published_source->doc_hash != hash;
    auto snapshot = std::make_shared<AssemblyLiveSource>();
    snapshot->doc_hash = hash;
    snapshot->source_doc_id = s.doc_id;
    snapshot->revision = s.revision;
    snapshot->base_file_stamp = source_file_stamp(s.file_stamp);
    snapshot->unsaved = s.dirty;
    snapshot->unverified = s.cache_trust == "unverified";
    // This revision's bodies, copied once per compile result.
    std::shared_ptr<const CompileResult> part;
    const bool compiled_now = !s.is_assembly() && s.compiled && s.compiled_rev == s.revision;
    if (compiled_now) {
        part = s.published_source && s.published_source->part &&
               s.published_part_origin == s.compiled
            ? s.published_source->part : assembly_part_snapshot(*s.compiled);
    }
    if (!content_changed) {
        snapshot->document = s.published_source->document;
        snapshot->part = part ? part : s.published_source->part;
    } else {
        snapshot->document = std::make_shared<const json>(s.doc);
        snapshot->part = part;
    }
    if (part) s.published_part_origin = s.compiled;
    {
        std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
        auto& entry = g_assembly_sources[path][s.doc_id];
        if (content_changed || !entry.source) entry.sequence = ++g_assembly_source_sequence;
        entry.source = snapshot;
        g_assembly_source_snapshot.reset();
    }
    s.published_source = std::move(snapshot);
    s.published_source_path = path;
    s.published_source_revision = s.revision;
    if (content_changed) changed_paths.push_back(path);
}

void update_assembly_dependencies(const Session& s, const json& sources,
                                  const std::string& base_dir) {
    if (!s.owns_journal) return;
    std::set<std::string> paths, rows;
    if (sources.is_array()) for (const auto& row : sources) {
        const std::string path = row.value("path", std::string());
        // Repeated instances of one source canonicalise once.
        if (path.empty() || !rows.insert(path).second) continue;
        auto full = std::filesystem::u8path(path);
        if (full.is_relative()) full = std::filesystem::u8path(base_dir) / full;
        paths.insert(canonical_source_path(native_policy::path_utf8(full)));
    }
    std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
    auto& previous = g_assembly_dependencies[s.doc_id];
    for (const auto& path : previous) {
        auto found = g_assembly_dependents.find(path);
        if (found == g_assembly_dependents.end()) continue;
        found->second.erase(s.doc_id);
        if (found->second.empty()) g_assembly_dependents.erase(found);
    }
    for (const auto& path : paths) g_assembly_dependents[path].insert(s.doc_id);
    previous = std::move(paths);
}

void remove_assembly_dependencies(const std::string& id) {
    std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
    const auto found = g_assembly_dependencies.find(id);
    if (found == g_assembly_dependencies.end()) return;
    for (const auto& path : found->second) {
        auto dependent = g_assembly_dependents.find(path);
        if (dependent == g_assembly_dependents.end()) continue;
        dependent->second.erase(id);
        if (dependent->second.empty()) g_assembly_dependents.erase(dependent);
    }
    g_assembly_dependencies.erase(found);
}

static void flush_assembly_source_changes(std::vector<std::string> paths);

namespace {
// --- Contention meters (attributed to per-doc acquires) -----------------------
struct ContentionMeters {
    std::atomic<unsigned long long> acquisitions{0};
    std::atomic<unsigned long long> contended{0};       // acquires that had to wait (>threshold)
    std::atomic<unsigned long long> total_wait_ns{0};
    std::atomic<unsigned long long> max_wait_ns{0};
    std::atomic<unsigned long long> total_hold_ns{0};
    std::atomic<unsigned long long> max_hold_ns{0};
    std::atomic<long long> waiters{0};                  // threads currently blocked on acquire
    std::atomic<long long> max_waiters{0};              // peak simultaneous contenders
};
ContentionMeters g_cont;
std::chrono::steady_clock::time_point g_cont_since = std::chrono::steady_clock::now();
constexpr unsigned long long kContendedWaitNs = 20'000;  // >20µs waited => genuinely contended

thread_local const char* t_cur_method = nullptr;
struct MethodContention { unsigned long long count{0}, wait_ns{0}, hold_ns{0}, max_wait_ns{0}; };
std::mutex g_cont_map_mtx;
std::map<std::string, MethodContention> g_cont_map;

inline void atomic_max(std::atomic<unsigned long long>& a, unsigned long long v) {
    unsigned long long cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

// Pin a live session under the registry lock (does NOT lock the session).
std::shared_ptr<Session> pin_session_unlocked(const std::string& doc_id) {
    auto it = g_sessions.find(doc_id);
    if (it == g_sessions.end()) return nullptr;
    return it->second;
}
}  // namespace

std::shared_ptr<Session> pin_session(const std::string& doc_id) {
    std::lock_guard<std::mutex> reg(g_registry_mtx);
    return pin_session_unlocked(doc_id);
}

thread_local DocLock* t_current_doc_lock = nullptr;
// True while THIS thread owns one or more session mutexes (force_release probe).
// Per thread: session mutexes are per document, so many threads hold them at once, and
// a process-wide owner was written concurrently and lost whichever holder came first.
static thread_local bool t_mtx_held = false;

DocLock::DocLock() {
    prev_ = t_current_doc_lock;
    t_current_doc_lock = this;
    method_ = t_cur_method;
    hold_t0_ = std::chrono::steady_clock::now();
}

DocLock::~DocLock() {
    release_all();
    t_current_doc_lock = prev_;
    if (prev_ && prev_->holds_any()) {
        for (auto& path : source_changes_) prev_->defer_source_change(std::move(path));
        for (auto& refresh : refreshes_)
            prev_->defer_refresh(refresh.first, std::move(refresh.second));
    } else {
        try { flush_assembly_source_changes(std::move(source_changes_)); }
        catch (const std::exception& e) {
            std::fprintf(stderr, "assembly source propagation failed: %s\n", e.what());
        } catch (...) {
            std::fprintf(stderr, "assembly source propagation failed\n");
        }
        if (!refreshes_.empty()) {
            std::function<void(const std::string&, const json&)> sink;
            { std::lock_guard<std::mutex> lock(g_cache_refresh_mtx); sink = g_cache_refresh_sink; }
            if (sink) {
                for (const auto& refresh : refreshes_) {
                    try { sink(refresh.first, refresh.second); }
                    catch (const std::exception& e) {
                        std::fprintf(stderr, "assembly refresh publication failed: %s\n", e.what());
                    }
                }
            }
        }
    }
    // Meter the whole RAII scope as one acquisition (RPC granularity).
    const unsigned long long hold_ns =
        (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - hold_t0_).count();
    g_cont.acquisitions.fetch_add(1, std::memory_order_relaxed);
    g_cont.total_wait_ns.fetch_add(wait_ns_, std::memory_order_relaxed);
    g_cont.total_hold_ns.fetch_add(hold_ns, std::memory_order_relaxed);
    atomic_max(g_cont.max_wait_ns, wait_ns_);
    atomic_max(g_cont.max_hold_ns, hold_ns);
    if (wait_ns_ > kContendedWaitNs)
        g_cont.contended.fetch_add(1, std::memory_order_relaxed);
    if (method_) {
        std::lock_guard<std::mutex> lk(g_cont_map_mtx);
        MethodContention& mc = g_cont_map[method_];
        mc.count += 1;
        mc.wait_ns += wait_ns_;
        mc.hold_ns += hold_ns;
        if (wait_ns_ > mc.max_wait_ns) mc.max_wait_ns = wait_ns_;
    }
}

Session* DocLock::acquire_refresh(const std::string& id) {
    auto pin = pin_session(id);
    if (!pin) return nullptr;
    std::unique_lock<std::mutex> gate(pin->refresh_mtx);
    std::unique_lock<std::mutex> doc(pin->mtx, std::defer_lock);
    while (!doc.try_lock()) {
        // Let close observe the busy foreground operation immediately.
        gate.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        gate.lock();
    }
    // Close may have won after the pin. Never republish a removed source
    // or re-register dependencies for a session that no longer exists.
    if (pin_session(id) != pin) return nullptr;
    held_.push_back(Held{id, pin});
    doc.release();  // release_all owns the session lock from here
    refresh_gate_ = std::move(gate);
    mark_owner();
    return pin.get();
}

Session& DocLock::acquire(const std::string& doc_id) {
    for (auto& h : held_)
        if (h.id == doc_id) return *h.pin;
    std::shared_ptr<Session> pin = pin_session(doc_id);
    if (!pin)
        throw OpError("unknown_doc", "no such document: " + doc_id,
                      {{"doc_id", doc_id}});

    if (held_.empty()) {
        lock_one(pin);
        held_.push_back(Held{doc_id, std::move(pin)});
        mark_owner();
        return *held_.back().pin;
    }

    // Upgrade to multi-doc: unlock everything, sort, relock.
    std::vector<Held> next = held_;
    next.push_back(Held{doc_id, std::move(pin)});
    std::sort(next.begin(), next.end(),
              [](const Held& a, const Held& b) { return a.id < b.id; });
    // Drop current locks (still pinned via shared_ptr).
    for (auto& h : held_) {
        h.pin->refresh_summary();
        h.pin->mtx.unlock();
    }
    held_.clear();
    for (auto& h : next) lock_one(h.pin);
    held_ = std::move(next);
    mark_owner();
    for (auto& h : held_)
        if (h.id == doc_id) return *h.pin;
    return *held_.front().pin;  // unreachable
}

Session* DocLock::find_held(const std::string& doc_id) {
    for (auto& h : held_)
        if (h.id == doc_id) return h.pin.get();
    return nullptr;
}

void DocLock::defer_refresh(const std::string& id, json response) {
    refreshes_.emplace_back(id, std::move(response));
}

void DocLock::defer_source_change(std::string path) {
    if (!path.empty()) source_changes_.push_back(std::move(path));
}

void DocLock::force_release() {
    for (auto& h : held_) {
        try {
            h.pin->mtx.unlock();
        } catch (...) {
        }
    }
    if (refresh_gate_.owns_lock()) refresh_gate_.unlock();
    held_.clear();
    clear_owner_if_idle();
}

void DocLock::lock_one(const std::shared_ptr<Session>& pin) {
    const auto w0 = std::chrono::steady_clock::now();
    const long long q = g_cont.waiters.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        long long mw = g_cont.max_waiters.load(std::memory_order_relaxed);
        while (q > mw && !g_cont.max_waiters.compare_exchange_weak(
                             mw, q, std::memory_order_relaxed)) {
        }
    }
    bool cancelled = false;
    auto& cancel = request_cancel;
    if (!cancel.check || cancel.committed) {
        pin->mtx.lock();
    } else {
        for (;;) {
            if (cancel.check(cancel.user)) {
                cancelled = true;
                break;
            }
            if (pin->mtx.try_lock()) {
                if (cancel.check(cancel.user)) {
                    pin->mtx.unlock();
                    cancelled = true;
                } else {
                    cancel.committed = true;
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
    g_cont.waiters.fetch_sub(1, std::memory_order_relaxed);
    const auto w1 = std::chrono::steady_clock::now();
    wait_ns_ += (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
                    w1 - w0)
                    .count();
    if (cancelled)
        throw OpError("abandoned", "client disconnected while waiting for document");
}

void DocLock::release_all() {
    for (auto& h : held_) {
        try { capture_assembly_source(*h.pin, source_changes_); }
        catch (const std::exception& e) {
            std::fprintf(stderr, "assembly source snapshot failed: %s\n", e.what());
        } catch (...) {
            std::fprintf(stderr, "assembly source snapshot failed\n");
        }
        h.pin->refresh_summary();
        h.pin->mtx.unlock();
    }
    // A refresh sink can call back into hostd's registry, which may
    // already be closing this document. Never wait on it with the gate.
    if (refresh_gate_.owns_lock()) refresh_gate_.unlock();
    held_.clear();
    clear_owner_if_idle();
}

void DocLock::clear_owner_if_idle() {
    // Only clear the flag if no nested DocLock on this thread holds locks.
    if (prev_ && prev_->holds_any()) return;
    if (!held_.empty()) return;
    t_mtx_held = false;
}

void DocLock::mark_owner() { t_mtx_held = true; }

static std::atomic<unsigned long long> g_doc_seq{1};
std::atomic<unsigned long long> g_ckpt_seq{1};
static std::atomic<unsigned long long> g_study_seq{1};

static std::string new_checkpoint_id() {
    // Opaque, unique-per-process id (Python uses a uuid4 prefix; the value is only
    // ever round-tripped back through doc_revert, so any unique token is faithful).
    unsigned long long n = g_ckpt_seq.fetch_add(1);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "ckpt-%010llx", n);
    return std::string(buf);
}

std::string new_doc_id() {
    unsigned long long n = g_doc_seq.fetch_add(1);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "doc-cpp%08llx", n);
    return std::string(buf);
}

static bool has_study_id(const json& studies, const std::string& id) {
    return std::any_of(studies.begin(), studies.end(), [&](const json& entry) {
        return entry.is_object() && entry.contains("id") && entry["id"] == id;
    });
}

static std::string new_study_id(const json& studies) {
    // Loaded files can contain IDs minted by earlier processes. The process-local
    // sequence alone is not authority that a token is unused in this document.
    std::string id;
    do {
        const unsigned long long n = g_study_seq.fetch_add(1);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "study-%08llx", n);
        id = buf;
    } while (has_study_id(studies, id));
    return id;
}

// Acquire (or look up already-held) session under the current thread's DocLock.
// Callers MUST have a DocLock RAII on the stack; the first touch of each doc_id
// locks that session's mutex (multi-doc via sorted upgrade — see DocLock::acquire).
Session& require_session(const std::string& doc_id) {
    if (!t_current_doc_lock)
        throw OpError("internal", "require_session without DocLock", {{"doc_id", doc_id}});
    return t_current_doc_lock->acquire(doc_id);
}

json blank_part(const std::string& doc_id, const std::string& name) {
    return json{
        {"schema", "aicad.part/1"},
        {"id", doc_id},
        {"name", name.empty() ? std::string("Part1") : name},
        {"units", {{"system", "MMGS"}}},
        // Default material: 6061-T6 aluminum. MUST be the canonical engine key `alu_6061`
        // (engine/sim/materials.json + kPhysicalMaterials) — the old `aluminum_6061_t6`
        // resolved NOWHERE, so mass fell back to 7.85 g/cm^3 steel and the FeatureManager
        // showed the raw key instead of "Aluminum 6061-T6".
        {"material", template_material()},
        {"equations", {{"globals", json::array()}}},
        {"features", json::array()},
    };
}

static json blank_assembly(const std::string& doc_id, const std::string& name) {
    return json{
        {"schema", "aicad.asm/1"},
        {"id", doc_id},
        {"name", name.empty() ? std::string("Assembly1") : name},
        {"units", {{"system", "MMGS"}}},
        {"equations", {{"globals", json::array()}}},
        {"components", json::array()},
        {"mates", json::array()},
        {"features", json::array()},
        {"explode", json::array()},
    };
}

// Queue dependent assemblies after the originating DocLock has been released.
// A separate worker per active assembly avoids making either the editing RPC or
// an unrelated assembly wait for a slow rebuild. Repeated changes coalesce into
// one pending pass; a change during a rebuild requests one more pass.
static void flush_assembly_source_changes(std::vector<std::string> paths) {
    std::set<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
        for (const auto& path : paths) {
            const auto found = g_assembly_dependents.find(path);
            if (found != g_assembly_dependents.end())
                ids.insert(found->second.begin(), found->second.end());
        }
    }
    if (ids.empty()) return;

    struct RefreshTasks {
        std::mutex mutex;
        std::map<std::string, bool> pending;
        std::vector<std::shared_future<void>> futures;
        bool stopping = false;

        ~RefreshTasks() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = true;
            }
            // Join before the registry and source index are destroyed. Workers
            // may publish further source changes, but admission is now closed.
            for (auto& future : futures) if (future.valid()) future.wait();
        }

        void run(const std::string& id) {
            for (;;) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    auto found = pending.find(id);
                    if (found == pending.end()) return;
                    if (stopping || !found->second) {
                        pending.erase(found);
                        return;
                    }
                    found->second = false;
                }
                try {
                    // No source or scheduler mutex is held while acquiring a
                    // document. This DocLock also delivers the refresh sink
                    // after unlocking and queues any nested dependents.
                    DocLock lock;
                    Session* s = lock.acquire_refresh(id);
                    if (s && s->is_assembly()) ensure_assembly_current(*s);
                } catch (const OpError& e) {
                    if (e.code != "unknown_doc")
                        std::fprintf(stderr, "assembly source refresh failed: %s\n", e.what());
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "assembly source refresh failed: %s\n", e.what());
                } catch (...) {
                    std::fprintf(stderr, "assembly source refresh failed\n");
                }
            }
        }

        void enqueue(const std::set<std::string>& ids) {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping) return;
            for (auto it = futures.begin(); it != futures.end();) {
                if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                    it = futures.erase(it);
                else ++it;
            }
            // Do not risk a blocking future destructor if growing the vector
            // fails after a worker has already been launched.
            futures.reserve(futures.size() + ids.size());
            for (const auto& id : ids) {
                auto inserted = pending.emplace(id, true);
                if (!inserted.second) {
                    inserted.first->second = true;
                    continue;
                }
                // Keep hostd alive through refresh publication, just as for
                // other background build/verification work.
                g_cache_verification_active.fetch_add(1, std::memory_order_acq_rel);
                try {
                    futures.push_back(tracked_background_task([this, id] {
                        struct Finish {
                            ~Finish() { g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel); }
                        } finish;
                        run(id);
                    }));
                } catch (...) {
                    g_cache_verification_active.fetch_sub(1, std::memory_order_acq_rel);
                    pending.erase(inserted.first);
                    throw;
                }
            }
        }
    };
    static RefreshTasks tasks;
    tasks.enqueue(ids);
}

}  // namespace session_detail

std::shared_ptr<const AssemblyLiveSource> assembly_live_source(const std::string& canonical_path) {
    return find_assembly_live_source(canonical_path);
}

std::shared_ptr<const AssemblyLiveSources> assembly_live_sources() {
    std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
    if (g_assembly_source_snapshot) return g_assembly_source_snapshot;
    auto sources = std::make_shared<AssemblyLiveSources>();
    for (const auto& [path, entries] : g_assembly_sources) {
        const LiveSourceEntry* latest = nullptr;
        for (const auto& [id, entry] : entries)
            if (!latest || entry.sequence > latest->sequence) latest = &entry;
        if (latest) sources->emplace(path, latest->source);
    }
    g_assembly_source_snapshot = sources;
    return sources;
}

// ----------------------------------------------------------------- crash recovery
// Drop orphaned per-doc mutexes left held by THIS thread after a Windows structured
// exception (an access violation) unwound past a DocLock without running its C++
// destructor under /EHsc. Called from the libchudware C dispatch boundary's __except
// filter after such a fault, so the worker thread doesn't EDEADLK on its next call.
//
// SAFETY: unlocks only mutexes tracked by this thread's DocLock chain (t_mtx_held).
// Idempotent: a second call no-ops once the flag is clear.
bool force_release_doc_lock() {
    if (!t_mtx_held) return false;
    bool released = false;
    // Walk the nested DocLock chain and force-release each.
    DocLock* lk = t_current_doc_lock;
    while (lk) {
        DocLock* prev = lk->previous();
        lk->force_release();
        released = true;
        lk = prev;
    }
    t_current_doc_lock = nullptr;  // abandon the orphaned RAII objects
    t_mtx_held = false;
    return released;
}

// Serializes the whole check-then-mint of doc_new. unique_doc_name reads every open
// document's name and new_part_session_locked registers a new one; those are two
// separate visits to g_sessions, so without a lock spanning BOTH, concurrent
// doc_new("Widget") calls each see "Widget" free and each mint. Observed live
// 2026-07-29 (run-42508173312214): the user retried a request whose first worker was
// still inside its 5-minute timeout, both attempts reached the ONE machine-wide
// chudware-hostd, and one requested part became three GUI tabs
// (lexus_f_keychain / ...2 / ...3).
//
// Lock order: this is the OUTERMOST lock in the file. It is taken only at the top of
// doc_new, before g_registry_mtx and before any Session::mtx, and nothing acquires it
// while holding either — so it cannot participate in a cycle.
static std::mutex g_doc_mint_mtx;

// Trim + case-fold, so the resume match below follows the SAME rule the Python side
// uses (_docs_named in services/mcp/cad_common.py): an exact name match wins outright,
// and only if there is none do case-insensitive matches count.
static std::string fold_doc_name(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::string out = s.substr(b, e - b);
    for (char& c : out) c = (char)std::tolower(static_cast<unsigned char>(c));
    return out;
}

// True when `file` lies inside `dir` (both made absolute and normalized; no symlink walk).
static bool path_within(const std::string& file, const std::string& dir) {
    namespace fs = std::filesystem;
    const auto rel = fs::absolute(fs::u8path(file)).lexically_normal().lexically_relative(
        fs::absolute(fs::u8path(dir)).lexically_normal());
    return !rel.empty() && *rel.begin() != "..";
}

// The already-open document `requested` names, or nullopt. MUST be called with
// g_doc_mint_mtx held, which is what makes doc_new's resume-or-mint atomic.
//
// Which one, when several answer to the name, is the ranking services/mcp new_part used
// to apply in Python before this became the engine's job: most features, then highest
// revision, then the last in doc_list order. g_sessions is keyed by doc_id and doc_list
// sorts by doc_id, so iterating the map ascending and letting a tie go to the LATER
// candidate reproduces that ranking. Deterministic — never a coin flip.
//
// A BUILT part is resumed too, not skipped: the reply carries feature_count so the
// caller can tell the agent what it resumed onto. Inheriting a stranger's half-built body
// silently is what produced twelve "boss added no material (it is buried inside the body)"
// failures, so the count must travel.
//
// `project_dir` (optional) scopes the match: a document opened from or saved to a file
// OUTSIDE it belongs to another project and is never resumed. An agent building
// "sixaxis_arm" in a scratch directory resumed the user's Desktop assembly of that name, left open
// in the shared hostd, and added 13 components to it (2026-09-27). Unsaved documents have
// no location and stay resumable.
static std::optional<json> resume_open_doc(const std::string& requested,
                                           const std::string& kind,
                                           const std::string& project_dir) {
    std::vector<std::pair<std::string, std::shared_ptr<Session>>> pins;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        pins.reserve(g_sessions.size());
        for (const auto& kv : g_sessions) pins.emplace_back(kv.first, kv.second);
    }
    std::sort(pins.begin(), pins.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    struct Cand {
        std::string id, name;
        long revision = 0;
        int features = 0;
        bool exact = false;
    };
    const std::string want = fold_doc_name(requested);
    std::vector<Cand> cands;
    const auto matches = [&](const json& summary) {
        if ((summary.at("kind") == "assembly") != (kind == "assembly")) return false;
        const std::string& nm = summary.at("name").get_ref<const std::string&>();
        if (nm != requested && fold_doc_name(nm) != want) return false;
        return project_dir.empty() || summary.at("path").is_null() ||
               path_within(summary.at("path").get_ref<const std::string&>(), project_dir);
    };
    for (const auto& [id, sp] : pins) {
        // Busy unrelated documents must not serialize resume-or-mint. Only a
        // possible name/kind/path match warrants waiting for the live session.
        std::unique_lock<std::mutex> doc(sp->mtx, std::try_to_lock);
        if (doc.owns_lock()) sp->refresh_summary();
        json summary;
        {
            std::lock_guard<std::mutex> snapshot(sp->summary_mtx);
            summary = sp->summary_snapshot;
        }
        if (!matches(summary)) continue;
        if (!doc.owns_lock()) {
            doc.lock();
            sp->refresh_summary();
            {
                std::lock_guard<std::mutex> snapshot(sp->summary_mtx);
                summary = sp->summary_snapshot;
            }
            if (!matches(summary)) continue;  // renamed/saved during the write
        }
        Cand c;
        c.id = id;
        c.name = summary.at("name").get<std::string>();
        c.revision = summary.at("revision").get<long>();
        c.features = summary.at("feature_count").get<int>();
        c.exact = c.name == requested;
        cands.push_back(std::move(c));
    }
    if (cands.empty()) return std::nullopt;
    if (std::any_of(cands.begin(), cands.end(), [](const Cand& c) { return c.exact; }))
        cands.erase(std::remove_if(cands.begin(), cands.end(),
                                   [](const Cand& c) { return !c.exact; }),
                    cands.end());
    const Cand* best = &cands.front();
    for (const Cand& c : cands)
        if (c.features > best->features ||
            (c.features == best->features && c.revision >= best->revision))
            best = &c;
    json resp = {{"ok", true},
                 {"doc_id", best->id},
                 {"name", best->name},
                 {"revision", best->revision},
                 {"feature_count", best->features},
                 {"reused", true}};
    json others = json::array();
    for (const Cand& c : cands)
        if (c.id != best->id) others.push_back(c.id);
    if (!others.empty()) resp["duplicate_doc_ids"] = others;
    return resp;
}

// Auto-unique document names, like real CAD. If `requested` exactly matches an
// already-open document's name, strip any trailing integer to get the base
// ("Part1" -> "Part") and return the first free "<base><N>", continuing past
// the highest existing suffix so repeated doc_new("Part1") yields Part1,
// Part2, Part3, ...  Non-colliding names pass through untouched.
std::string session_detail::unique_doc_name(const std::string& requested) {
    // Pin under the registry lock, then try each session without waiting on
    // another document's long write. Busy sessions retain their reserved names.
    std::vector<std::shared_ptr<Session>> pins;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        pins.reserve(g_sessions.size());
        for (const auto& kv : g_sessions) pins.push_back(kv.second);
    }
    std::set<std::string> names;
    for (const auto& sp : pins) {
        std::unique_lock<std::mutex> doc(sp->mtx, std::try_to_lock);
        if (doc.owns_lock()) sp->refresh_summary();
        std::lock_guard<std::mutex> summary(sp->summary_mtx);
        names.insert(sp->summary_snapshot.at("name").get<std::string>());
    }
    if (names.find(requested) == names.end()) return requested;
    // Split off a trailing integer to get the series base.
    std::size_t cut = requested.size();
    while (cut > 0 && std::isdigit(static_cast<unsigned char>(requested[cut - 1]))) --cut;
    std::string base = requested.substr(0, cut);
    if (base.empty()) base = requested;  // all-digit name: suffix the whole thing
    // Start after the highest existing "<base><N>" so the series stays monotonic.
    long start = 2;
    for (const std::string& n : names) {
        if (n.size() <= base.size() || n.compare(0, base.size(), base) != 0) continue;
        const std::string tail = n.substr(base.size());
        if (tail.empty() || tail.size() > 9 ||
            tail.find_first_not_of("0123456789") != std::string::npos)
            continue;
        const long v = std::stol(tail);
        if (v + 1 > start) start = v + 1;
    }
    for (long i = start;; ++i) {
        std::string cand = base + std::to_string(i);
        if (names.find(cand) == names.end()) return cand;
    }
}

// ----------------------------------------------------------------- public API
json doc_new(const std::string& kind, const std::string& name, bool resume_if_open,
             const std::string& project_dir) {
    const std::string k = kind.empty() ? std::string("part") : kind;
    if (k != "part" && k != "assembly")
        throw OpError("invalid_op", "doc kind must be part|assembly, got '" + k + "'",
                      {{"kind", kind}, {"reason", "bad kind"}});
    if (!project_dir.empty() && !std::filesystem::u8path(project_dir).is_absolute())
        throw OpError("invalid_op",
                      "doc_new: project_dir '" + project_dir + "' is not an absolute path. "
                      "Give the absolute path of the project folder.",
                      {{"project_dir", project_dir}, {"reason", "relative project_dir"}});
    DocLock lk;
    const std::string requested =
        name.empty() ? (k == "assembly" ? std::string("Assembly1") : std::string("Part1")) : name;
    // Everything from here to the registration is ONE atomic step (see g_doc_mint_mtx):
    // resume the same-named document if the caller opted in, otherwise uniquify and mint.
    std::unique_lock<std::mutex> mint(g_doc_mint_mtx);
    if (resume_if_open) {
        if (std::optional<json> resumed = resume_open_doc(requested, k, project_dir))
            return *resumed;
    }
    const std::string resolved = unique_doc_name(requested);
    if (k == "assembly") {
        auto sp = std::make_shared<Session>();
        sp->doc_id = new_doc_id();
        sp->doc = blank_assembly(sp->doc_id, resolved);
        sp->revision = 0;
        if (!project_dir.empty())
            sp->project_dir = native_policy::path_utf8(
                std::filesystem::u8path(project_dir).lexically_normal());
        const std::string id = sp->doc_id;
        sp->refresh_summary();
        {
            std::lock_guard<std::mutex> reg(g_registry_mtx);
            sp->owns_journal = true;
            g_sessions[id] = sp;
        }
        mint.unlock();  // registered under the name: the next mint can no longer collide
        Session& stored = lk.acquire(id);
        rebuild_assembly(stored);
        json resp = ops_response_assembly(stored, json::object());
        resp["doc_id"] = stored.doc_id;
        resp["name"] = resolved;
        return resp;
    }
    Session& stored = new_part_session_locked(resolved);
    // Registered under `resolved`; the compile below touches only this brand-new
    // session, so hold the mint lock no longer than the name reservation needs.
    mint.unlock();
    CompileResult r = compile_session(stored);
    json resp = ops_response(stored, r, json::object(), /*with_tess=*/true);
    resp["doc_id"] = stored.doc_id;
    resp["name"] = resolved;
    return resp;
}

json doc_tree(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly()) {
        AssemblySourceScope source_scope(assembly_sources_for_session(s));
        // A cached persisted display needs no hydration while its sources
        // match, but a queued background refresh must not make this read stale.
        if (s.asm_result || s.cached_assembly_response.empty() ||
            !asm_live_fingerprints_match(s.doc, component_source_base(s), s.asm_sources))
            ensure_assembly_current(s);
        json resp;
        resp["revision"] = s.revision;
        resp["metadata_revision"] = s.metadata_revision;
        resp["tree"] = s.doc;
        resp["owner_map"] = json::object();
        // The folder that relative component source paths resolve against (the file's
        // folder, else the project folder); null when neither exists.
        const std::string base = component_source_base(s);
        resp["component_source_base"] = base.empty() ? json(nullptr) : json(base);
        return resp;
    }
    // No revision bump / no tess, but DO carry the owner_map (host picking) — reuse the cached
    // compile (recomputes only when the doc changed since the last query).
    const CompileResult& r = ensure_compiled(s);
    json resp;
    resp["revision"] = s.revision;
    resp["metadata_revision"] = s.metadata_revision;
    resp["tree"] = s.doc;
    resp["owner_map"] = r.owner_map.is_null() ? json::object() : r.owner_map;
    return resp;
}

json doc_live_source(const std::string& doc_id) {
    // Non-throwing peek at an open session's current tree + env (the associative source
    // for drawings / derived re-pulls). A missing doc returns null so the caller keeps
    // its last good snapshot rather than crashing when the source was closed.
    DocLock lk;
    if (!pin_session(doc_id)) return json(nullptr);
    Session& s = lk.acquire(doc_id);
    if (s.is_assembly()) {
        AssemblySourceScope source_scope(assembly_sources_for_session(s));
        if (s.asm_result || s.cached_assembly_response.empty() ||
            !asm_live_fingerprints_match(s.doc, component_source_base(s), s.asm_sources))
            ensure_assembly_current(s);
    }
    const std::string base = s.is_assembly() ? component_source_base(s) : std::string();
    return json{{"tree", s.doc}, {"env", env_from_doc(s.doc)}, {"revision", s.revision},
                {"path", s.path.empty() ? json(nullptr) : json(s.path)},
                {"component_source_base", base.empty() ? json(nullptr) : json(base)},
                {"schema", s.doc.is_object()
                               ? s.doc.value("schema", std::string())
                               : std::string()}};
}

bool doc_live_part_shapes(const std::string& doc_id, long revision,
                          std::vector<TopoDS_Shape>& shapes, json& owners) {
    DocLock lk;
    if (!pin_session(doc_id)) return false;
    Session& s = lk.acquire(doc_id);
    if (s.is_assembly() || s.revision != revision) return false;
    const CompileResult& r = ensure_compiled(s);
    if (!r.ok || s.revision != revision) return false;
    shapes = r.shapes;
    owners = r.owner_map;
    return true;
}

// Viewport tab-switch activation: identical response shape to doc_rebuild, but served from
// the session's read-cache compile whenever it is valid (`compiled_rev == revision` — every
// mutating op leaves it warm via warm_and_respond, and every mutation bumps the revision, so
// a valid cache is never stale). ops_response republishes the retained AICM blob (shm write,
// no tessellation), so switching the GUI onto a doc the daemon already built — the shared-
// daemon AI-audit case — costs a JSON serialize instead of a full recompile + re-tess.
// Cold/stale cache falls back to the exact doc_rebuild body below.
json doc_activate(const std::string& doc_id, bool with_exact) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly()) {
        AssemblySourceScope source_scope(assembly_sources_for_session(s));
        if (!s.asm_result && !s.cached_assembly_response.empty() &&
            asm_live_fingerprints_match(s.doc, component_source_base(s), s.asm_sources)) {
            json response = s.cached_assembly_response;
            response["metadata_revision"] = s.metadata_revision;
            cache_response_fields(s, response);
            return response;
        }
        ensure_assembly_current(s);
        return ops_response_assembly(s, json::object());
    }
    if (s.compiled && s.compiled_rev == s.revision)
        return ops_response(s, *s.compiled, json::object(), /*with_tess=*/true, nullptr, with_exact);
    CompileCache* cache = inc_rebuild_enabled() ? s.compile_cache.get() : nullptr;
    try {
        refresh_sketch_external_refs(s.doc, cache, s.display_quality, &s.external_projection_cache);
    } catch (...) { /* keep last-good projections */ }
    try {
        refresh_sketch3d_external_refs(s.doc, cache, s.display_quality);
    } catch (...) { /* keep last-good ground points */ }
    CompileResult r = compile_session(s);
    return warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true,
                            /*restoring_cache=*/false, with_exact);
}

// Total display triangles currently attached to `shapes`. BRepMesh writes its
// triangulation into the TShape, so right after a compile/tessellate this is a free
// read of what the viewport will actually draw — no second meshing pass.
static long long attached_triangle_count(const std::vector<TopoDS_Shape>& shapes) {
    long long n = 0;
    for (const TopoDS_Shape& sh : shapes) {
        if (sh.IsNull()) continue;
        for (TopExp_Explorer ex(sh, TopAbs_FACE); ex.More(); ex.Next()) {
            TopLoc_Location loc;
            Handle(Poly_Triangulation) tri =
                BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc);
            if (!tri.IsNull()) n += tri->NbTriangles();
        }
    }
    return n;
}

// Set this document's DISPLAY tessellation tier and re-tessellate (worker_rpc.md §19).
// View-only, exactly like doc_set_explode_state: the feature tree and the revision are
// untouched, nothing becomes dirty and nothing is undoable. The tier is part of the
// compile-cache chain seed and of the per-body AICM cache key (document.cpp), so a tier
// CHANGE drops both caches and the compile below re-meshes every body at the new
// deflections; the current tier keeps them (a warm open must not become a full re-solve).
// Returns {ok, quality, triangles} plus the usual ops-response (so the caller can reload
// the new mesh from tess.aicm_path).
json doc_set_display_quality(const std::string& doc_id, const std::string& quality) {
    DocLock lk;
    Session& s = require_session(doc_id);
    ::geom::DisplayQuality q = ::geom::DisplayQuality::Fine;
    if (!::geom::display_quality_parse(quality, q))
        throw OpError("invalid_op",
                      "doc_set_display_quality: quality must be draft|standard|fine, got '" +
                          quality + "'",
                      {{"quality", quality}, {"reason", "bad quality"}});

    if (s.display_quality != q) {
        s.display_quality = q;
        // Same invalidation a recompute needs: drop the read-only compile result AND the
        // incremental prefix/per-body mesh cache so nothing is served at the old tier.
        s.compiled.reset();
        s.compiled_rev = -1;
        s.compile_cache = chudware::doc::make_compile_cache();
    }

    json resp;
    long long tris = 0;
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        resp = ops_response_assembly(s, json::object());
        std::vector<TopoDS_Shape> shapes;
        if (const AssemblyResult* ares = s.asm_result.get())
            for (const AsmBodyOut& b : ares->bodies) shapes.push_back(b.shape_local);
        tris = attached_triangle_count(shapes);
    } else {
        const CompileResult& r = ensure_compiled(s);
        resp = ops_response(s, r, json::object(), /*with_tess=*/true);
        tris = attached_triangle_count(r.shapes);
    }
    resp["ok"] = true;
    resp["quality"] = ::geom::display_quality_name(q);
    resp["triangles"] = tris;
    return resp;  // view-only: no revision bump, no dirty flag
}

namespace session_detail {

// References are document metadata, never modeling features. Their triangle
// soups are separate, content-addressed native-container members.
constexpr std::size_t kMeshRefMaxBytes = 64u * 1024u * 1024u;
constexpr std::size_t kMeshRefMaxReply = 56u * 1024u * 1024u;
constexpr std::size_t kMeshRefPageTriangles = 10000;

[[noreturn]] static void mesh_ref_error(const std::string& message) {
    throw OpError("invalid_op", "mesh reference: " + message);
}
static void mesh_ref_part(const Session& s) {
    if (!s.doc.is_object() || s.doc.value("schema", std::string()) != "aicad.part/1")
        mesh_ref_error("requires a part document");
}
json mesh_ref_entries(const Session& s) {
    if (!s.doc.contains("mesh_references")) return json::array();
    if (!s.doc["mesh_references"].is_array()) mesh_ref_error("invalid reference list");
    return s.doc["mesh_references"];
}
static std::size_t mesh_ref_find(const json& refs, const std::string& id) {
    if (id.empty()) mesh_ref_error("id is required");
    for (std::size_t i = 0; i < refs.size(); ++i)
        if (refs[i].is_object() && refs[i].value("id", std::string()) == id) return i;
    mesh_ref_error("unknown id '" + id + "'");
}
static double mesh_ref_number(const json& value, const char* name) {
    if (!value.is_number()) mesh_ref_error(std::string(name) + " must be a number");
    const double out = value.get<double>();
    if (!std::isfinite(out)) mesh_ref_error(std::string(name) + " must be finite");
    return out;
}
struct MeshRefTransform {
    double scale = 1.0;
    std::array<std::array<double, 3>, 3> rotation{};
    std::array<double, 3> translation{};
};
static json mesh_ref_identity() {
    return {{"mm_per_unit", 1.0}, {"rotation", {{1.0, 0.0, 0.0},
                                                {0.0, 1.0, 0.0},
                                                {0.0, 0.0, 1.0}}},
            {"translation_mm", {0.0, 0.0, 0.0}}};
}
static MeshRefTransform mesh_ref_transform(const json& value) {
    if (!value.is_object() || !value.contains("mm_per_unit") ||
        !value.contains("rotation") || !value.contains("translation_mm"))
        mesh_ref_error("transform requires mm_per_unit, rotation and translation_mm");
    MeshRefTransform t;
    t.scale = mesh_ref_number(value["mm_per_unit"], "mm_per_unit");
    if (t.scale <= 0.0) mesh_ref_error("mm_per_unit must be positive");
    const auto& r = value["rotation"];
    const auto& p = value["translation_mm"];
    if (!r.is_array() || r.size() != 3 || !p.is_array() || p.size() != 3)
        mesh_ref_error("rotation must be 3x3 and translation_mm must have three elements");
    for (int i = 0; i < 3; ++i) {
        if (!r[i].is_array() || r[i].size() != 3) mesh_ref_error("rotation must be 3x3");
        t.translation[i] = mesh_ref_number(p[i], "translation_mm");
        for (int j = 0; j < 3; ++j)
            t.rotation[i][j] = mesh_ref_number(r[i][j], "rotation");
    }
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            double dot = 0.0;
            for (int k = 0; k < 3; ++k) dot += t.rotation[k][i] * t.rotation[k][j];
            if (!std::isfinite(dot) || std::abs(dot - (i == j ? 1.0 : 0.0)) > 1e-6)
                mesh_ref_error("rotation must be orthonormal");
        }
    const auto& a = t.rotation;
    const double det = a[0][0] * (a[1][1]*a[2][2] - a[1][2]*a[2][1])
                     - a[0][1] * (a[1][0]*a[2][2] - a[1][2]*a[2][0])
                     + a[0][2] * (a[1][0]*a[2][1] - a[1][1]*a[2][0]);
    if (!std::isfinite(det) || std::abs(det - 1.0) > 1e-6)
        mesh_ref_error("rotation must be proper");
    return t;
}
static json mesh_ref_transform_json(const MeshRefTransform& t) {
    return {{"mm_per_unit", t.scale}, {"rotation", t.rotation}, {"translation_mm", t.translation}};
}
static std::array<double, 3> mesh_ref_point(const MeshData& mesh, std::size_t index,
                                     const MeshRefTransform& t) {
    std::array<double, 3> out{};
    for (int i = 0; i < 3; ++i) {
        double coord = 0.0;
        for (int j = 0; j < 3; ++j) coord += t.rotation[i][j] * mesh.verts[index*3+j];
        out[i] = t.scale * coord + t.translation[i];
        if (!std::isfinite(out[i])) mesh_ref_error("transformed coordinates are not finite");
    }
    return out;
}
static json mesh_ref_bbox(const MeshData& mesh, const MeshRefTransform& t) {
    if (!mesh.vertex_count() || !mesh.triangle_count()) mesh_ref_error("mesh has no triangles");
    auto lo = mesh_ref_point(mesh, 0, t);
    auto hi = lo;
    for (std::size_t i = 1; i < mesh.vertex_count(); ++i) {
        const auto p = mesh_ref_point(mesh, i, t);
        for (int j = 0; j < 3; ++j) { lo[j] = std::min(lo[j], p[j]); hi[j] = std::max(hi[j], p[j]); }
    }
    for (int j = 0; j < 3; ++j)
        if (!std::isfinite(hi[j] - lo[j])) mesh_ref_error("transformed bounds are not finite");
    return {{"min", lo}, {"max", hi}, {"size", {hi[0]-lo[0], hi[1]-lo[1], hi[2]-lo[2]}}};
}

static void mesh_ref_put_u32(std::string& out, std::uint32_t n) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((n >> (8*i)) & 255));
}
static void mesh_ref_put_u64(std::string& out, std::uint64_t n) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((n >> (8*i)) & 255));
}
static std::uint64_t mesh_ref_get_uint(const std::string& in, std::size_t& pos, int bytes) {
    if (pos > in.size() || in.size() - pos < static_cast<std::size_t>(bytes))
        mesh_ref_error("truncated embedded mesh");
    std::uint64_t n = 0;
    for (int i = 0; i < bytes; ++i)
        n |= std::uint64_t(static_cast<unsigned char>(in[pos++])) << (8*i);
    return n;
}
static std::string mesh_ref_encode(const MeshData& mesh, std::string& sha) {
    const std::size_t nv = mesh.vertex_count(), nt = mesh.triangle_count();
    if (!nv || !nt || mesh.verts.size() != nv*3 || mesh.tris.size() != nt*3 ||
        nv > std::numeric_limits<std::uint32_t>::max() ||
        nt > std::numeric_limits<std::uint32_t>::max() ||
        nv > (kMeshRefMaxBytes - 16) / 24 ||
        nt > (kMeshRefMaxBytes - 16 - nv*24) / 12)
        mesh_ref_error("mesh is empty or exceeds the embedded mesh byte limit");
    std::string raw;
    raw.reserve(16 + nv*24 + nt*12);
    raw.append("CHMR0001", 8);
    mesh_ref_put_u32(raw, static_cast<std::uint32_t>(nv));
    mesh_ref_put_u32(raw, static_cast<std::uint32_t>(nt));
    for (double value : mesh.verts) {
        if (!std::isfinite(value)) mesh_ref_error("mesh contains non-finite coordinates");
        std::uint64_t bits;
        static_assert(sizeof(bits) == sizeof(value), "binary64 required");
        std::memcpy(&bits, &value, sizeof(bits));
        mesh_ref_put_u64(raw, bits);
    }
    for (std::uint32_t index : mesh.tris) {
        if (index >= nv) mesh_ref_error("mesh contains an out-of-range index");
        mesh_ref_put_u32(raw, index);
    }
    sha = util::sha256_hex(raw);
    mz_ulong compressed_len = mz_compressBound(static_cast<mz_ulong>(raw.size()));
    std::string blob(16 + static_cast<std::size_t>(compressed_len), '\0');
    std::memcpy(blob.data(), "CHMZ0001", 8);
    for (int i = 0; i < 8; ++i)
        blob[8+i] = static_cast<char>((std::uint64_t(raw.size()) >> (8*i)) & 255);
    if (mz_compress2(reinterpret_cast<unsigned char*>(blob.data()+16), &compressed_len,
                     reinterpret_cast<const unsigned char*>(raw.data()),
                     static_cast<mz_ulong>(raw.size()), MZ_BEST_SPEED) != MZ_OK)
        mesh_ref_error("could not compress mesh");
    blob.resize(16 + static_cast<std::size_t>(compressed_len));
    if (blob.size() > kMeshRefMaxBytes) mesh_ref_error("compressed mesh exceeds byte limit");
    return blob;
}
static MeshData mesh_ref_decode(const std::string& blob, const std::string& sha) {
    if (blob.size() < 16 || blob.compare(0, 8, "CHMZ0001") != 0)
        mesh_ref_error("invalid embedded mesh header");
    std::size_t pos = 8;
    const auto raw_size = mesh_ref_get_uint(blob, pos, 8);
    if (raw_size < 16 || raw_size > kMeshRefMaxBytes) mesh_ref_error("embedded mesh exceeds byte limit");
    std::string raw(static_cast<std::size_t>(raw_size), '\0');
    mz_ulong actual = static_cast<mz_ulong>(raw.size());
    if (mz_uncompress(reinterpret_cast<unsigned char*>(raw.data()), &actual,
                      reinterpret_cast<const unsigned char*>(blob.data()+16),
                      static_cast<mz_ulong>(blob.size()-16)) != MZ_OK || actual != raw.size() ||
        util::sha256_hex(raw) != sha || raw.compare(0, 8, "CHMR0001") != 0)
        mesh_ref_error("embedded mesh is corrupt or has the wrong digest");
    pos = 8;
    const std::uint64_t nv = mesh_ref_get_uint(raw, pos, 4);
    const std::uint64_t nt = mesh_ref_get_uint(raw, pos, 4);
    if (!nv || !nt || nv > (raw.size()-16)/24 ||
        nt > (raw.size()-16-nv*24)/12 || 16+nv*24+nt*12 != raw.size())
        mesh_ref_error("invalid embedded mesh counts");
    MeshData mesh;
    mesh.verts.reserve(static_cast<std::size_t>(nv*3));
    mesh.tris.reserve(static_cast<std::size_t>(nt*3));
    for (std::uint64_t i = 0; i < nv*3; ++i) {
        const auto bits = mesh_ref_get_uint(raw, pos, 8);
        double value;
        std::memcpy(&value, &bits, sizeof(value));
        if (!std::isfinite(value)) mesh_ref_error("embedded mesh has non-finite coordinates");
        mesh.verts.push_back(value);
    }
    for (std::uint64_t i = 0; i < nt*3; ++i) {
        const auto index = mesh_ref_get_uint(raw, pos, 4);
        if (index >= nv) mesh_ref_error("embedded mesh index is out of range");
        mesh.tris.push_back(static_cast<std::uint32_t>(index));
    }
    return mesh;
}
const MeshData& mesh_ref_payload(Session& s, const json& ref) {
    const std::string sha = ref.value("sha256", std::string());
    if (sha.size() != 64 || !std::all_of(sha.begin(), sha.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) mesh_ref_error("invalid embedded mesh digest");
    const auto it = s.extra_entries.find(std::string(kMeshRefPrefix) + sha + ".bin");
    if (it == s.extra_entries.end()) mesh_ref_error("embedded mesh is missing");
    if (s.mesh_ref_cached && s.mesh_ref_cached_sha == sha) return *s.mesh_ref_cached;
    auto decoded = std::make_shared<MeshData>(mesh_ref_decode(it->second, sha));
    s.mesh_ref_cached_sha = sha;
    s.mesh_ref_cached = std::move(decoded);
    return *s.mesh_ref_cached;
}
static std::string mesh_ref_stats_key(const json& ref) {
    return ref.at("sha256").get<std::string>() + "|" + ref.at("transform").dump();
}
static void mesh_ref_cache_stats(Session& s, const json& ref, std::size_t triangles, const json& bbox) {
    if (s.mesh_ref_stats_cache.size() >= 1024) s.mesh_ref_stats_cache.clear();
    s.mesh_ref_stats_cache[mesh_ref_stats_key(ref)] = {{"triangles", triangles}, {"bbox_mm", bbox}};
}
static const json& mesh_ref_stats(Session& s, const json& ref) {
    const std::string key = mesh_ref_stats_key(ref);
    auto found = s.mesh_ref_stats_cache.find(key);
    if (found != s.mesh_ref_stats_cache.end()) return found->second;
    const MeshData& mesh = mesh_ref_payload(s, ref);
    const json bbox = mesh_ref_bbox(mesh, mesh_ref_transform(ref.at("transform")));
    mesh_ref_cache_stats(s, ref, mesh.triangle_count(), bbox);
    return s.mesh_ref_stats_cache.at(key);
}
static void mesh_ref_color(const json& value) {
    if (!value.is_array() || value.size() != 3) mesh_ref_error("color must be an RGB array");
    for (const auto& c : value) {
        const double n = mesh_ref_number(c, "color");
        if (n < 0.0 || n > 1.0) mesh_ref_error("color must be in 0..1");
    }
}
static void mesh_ref_opacity(const json& value) {
    const double n = mesh_ref_number(value, "opacity");
    if (n < 0.0 || n > 1.0) mesh_ref_error("opacity must be in 0..1");
}
static std::string mesh_ref_required_id(const json& args) {
    if (!args.is_object() || !args.contains("id") || !args["id"].is_string())
        mesh_ref_error("id is required");
    return args["id"].get<std::string>();
}
static json mesh_ref_commit(Session& s, json refs) {
    push_undo(s);
    s.doc["mesh_references"] = std::move(refs);
    const bool warm = s.compiled && s.compiled_rev == s.revision;
    ++s.revision;
    s.mesh_ref_only_revision = s.revision;
    s.dirty = true;
    if (warm) s.compiled_rev = s.revision;
    json response = warm ? ops_response(s, *s.compiled, json::object(), true)
                         : json{{"revision", s.revision}, {"tree", s.doc}};
    response["doc_id"] = s.doc_id;
    response["ok"] = true;
    return response;
}
static std::uint64_t mesh_ref_nonnegative(const json& value, const char* name) {
    if (!value.is_number_integer()) mesh_ref_error(std::string(name) + " must be an integer");
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    const auto n = value.get<std::int64_t>();
    if (n < 0) mesh_ref_error(std::string(name) + " must be non-negative");
    return static_cast<std::uint64_t>(n);
}
}  // namespace session_detail

// doc_mesh_ref_add on a session the caller's DocLock already holds.
json session_detail::mesh_ref_add_locked(Session& s, const json& args) {
    mesh_ref_part(s);
    if (!args.is_object() || !args.contains("path") || !args["path"].is_string() ||
        args["path"].get_ref<const std::string&>().empty())
        mesh_ref_error("path is required");
    namespace fs = std::filesystem;
    const std::string input = args["path"].get<std::string>();
    const auto* principal = chudware::sim::current_cell_principal();
    const std::string authenticated_actor = principal ? principal->actorKey : std::string();
    std::string project = s.project_dir;
    if (project.empty()) {
        const char* env = std::getenv("CHUDWARE_PROJECT_DIR");
        if (!env || !*env) env = std::getenv("CHUDWARE_FS_ROOT");
        if (env && *env) project = env;
    }
    if (project.empty() && native_policy::rooted()) project = native_policy::setting(false);
    if (project.empty() && !s.path.empty())
        project = native_policy::path_utf8(fs::absolute(fs::u8path(s.path)).parent_path());
    fs::path source;
    try {
        if (native_policy::rooted()) {
            bool actor_source = false;
            const std::string state = native_policy::setting(true);
            const auto candidate = fs::u8path(input).lexically_normal();
            if (!authenticated_actor.empty() && !state.empty() && candidate.is_absolute()) {
                const auto state_root = fs::weakly_canonical(fs::u8path(state));
                const auto actors = state_root / "actors";
                const auto root = actors / util::sha256_hex(authenticated_actor).substr(0, 32);
                const auto relative = candidate.lexically_relative(root);
                if (!relative.empty() && *relative.begin() != "..") {
                    if (fs::is_symlink(fs::symlink_status(actors)) ||
                        fs::is_symlink(fs::symlink_status(root)))
                        mesh_ref_error("actor root symlink traversal refused");
                    auto walked = root;
                    for (const auto& component : relative) {
                        walked /= component;
                        std::error_code ec;
                        const auto status = fs::symlink_status(walked, ec);
                        if (fs::is_symlink(status) ||
                            (ec && ec != std::errc::no_such_file_or_directory))
                            mesh_ref_error("actor source symlink traversal refused");
                    }
                    source = walked;
                    actor_source = true;
                }
            }
            if (!actor_source) {
                const std::string authored = native_policy::authored_reference(input);
                source = fs::u8path(native_policy::resolve_reference(authored));
            }
        } else {
            source = fs::u8path(input);
            if (source.is_relative()) {
                if (project.empty()) mesh_ref_error("relative path requires a project directory");
                source = fs::u8path(project) / source;
            }
        }
        source = fs::weakly_canonical(source);
    } catch (const OpError&) { throw; }
      catch (const std::exception& e) { mesh_ref_error(std::string("source path refused: ") + e.what()); }
    if (!fs::is_regular_file(source)) mesh_ref_error("source is not a regular file");
    const std::string path = native_policy::path_utf8(source);
    const std::string fmt = detect_format(path);
    if (fmt != "ply" && fmt != "stl" && fmt != "obj")
        mesh_ref_error("format must be ply, stl or obj");
    std::string authored = path;
    if (!project.empty()) {
        const auto root = fs::weakly_canonical(fs::u8path(project));
        const auto relative = source.lexically_relative(root);
        if (!relative.empty() && *relative.begin() != "..")
            authored = native_policy::generic_path_utf8(relative);
    }
    const auto t = mesh_ref_transform(args.value("transform", mesh_ref_identity()));
    const json transform = mesh_ref_transform_json(t);
    const json color = args.value("color", json::array({0.45, 0.65, 0.85}));
    const json opacity = args.value("opacity", json(0.4));
    mesh_ref_color(color);
    mesh_ref_opacity(opacity);
    if (args.contains("name") && !args["name"].is_string()) mesh_ref_error("name must be a string");
    if (args.contains("approximate") && !args["approximate"].is_boolean())
        mesh_ref_error("approximate must be boolean");
    json provenance = {{"reveng_session", nullptr}, {"method", nullptr}};
    if (args.contains("provenance") && !args["provenance"].is_null()) {
        if (!args["provenance"].is_object()) mesh_ref_error("provenance must be an object");
        for (const char* key : {"reveng_session", "method"})
            if (args["provenance"].contains(key)) {
                const auto& value = args["provenance"][key];
                if (!value.is_null() && !value.is_string()) mesh_ref_error("invalid provenance");
                provenance[key] = value;
            }
    }
    json refs = mesh_ref_entries(s);
    if (refs.size() >= 1000) mesh_ref_error("reference count limit exceeded");
    std::size_t next = 1;
    std::string id;
    for (;;) {
        id = "mr" + std::to_string(next++);
        bool used = false;
        for (const auto& ref : refs)
            if (ref.is_object() && ref.value("id", std::string()) == id) { used = true; break; }
        if (!used) break;
    }
    MeshData mesh = read_mesh(path, fmt);
    std::string sha;
    std::string blob = mesh_ref_encode(mesh, sha);
    const json bbox = mesh_ref_bbox(mesh, t);
    // Bound the compressed undo payloads separately from the JSON history. A
    // duplicate SHA consumes no additional space. Reclaim only unreachable
    // history before refusing a transaction that would exceed the budget.
    const std::string member = std::string(kMeshRefPrefix) + sha + ".bin";
    auto retained_bytes = [&]() {
        std::size_t total = blob.size();
        for (const auto& [name, data] : s.extra_entries)
            if (is_mesh_ref_member(name) && name != member) total += data.size();
        return total;
    };
    if (retained_bytes() > 192u * 1024u * 1024u) {
        prune_mesh_ref_payloads(s);
        if (retained_bytes() > 192u * 1024u * 1024u)
            mesh_ref_error("embedded mesh history exceeds 192 MiB; clear undo history to reclaim it");
    }
    const auto triangles = mesh.triangle_count();
    json ref = {{"id", id}, {"name", args.value("name", native_policy::path_utf8(source.stem()))},
                {"source_path", authored}, {"sha256", sha}, {"format", fmt},
                {"transform", transform}, {"visible", true}, {"opacity", opacity},
                {"color", color}, {"approximate", args.value("approximate", false)},
                {"provenance", provenance}};
    mesh_ref_cache_stats(s, ref, triangles, bbox);
    refs.push_back(std::move(ref));
    s.extra_entries[member] = std::move(blob);
    s.mesh_ref_cached_sha = sha;
    s.mesh_ref_cached = std::make_shared<MeshData>(std::move(mesh));
    json response = mesh_ref_commit(s, std::move(refs));
    response["id"] = id;
    response["triangles"] = triangles;
    response["bbox_mm"] = bbox;
    return response;
}

json doc_mesh_ref_add(const std::string& doc_id, const json& args) {
    DocLock lk;
    return mesh_ref_add_locked(require_session(doc_id), args);
}

json doc_mesh_ref_list(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    mesh_ref_part(s);
    json refs = mesh_ref_entries(s);
    for (auto& ref : refs) {
        const json& stats = mesh_ref_stats(s, ref);
        ref["triangles"] = stats["triangles"];
        ref["bbox_mm"] = stats["bbox_mm"];
    }
    return {{"ok", true}, {"refs", std::move(refs)}, {"revision", s.revision}};
}

json doc_mesh_ref_update(const std::string& doc_id, const json& args) {
    DocLock lk;
    Session& s = require_session(doc_id);
    mesh_ref_part(s);
    const std::string id = mesh_ref_required_id(args);
    json refs = mesh_ref_entries(s);
    json& ref = refs[mesh_ref_find(refs, id)];
    if (args.contains("name")) {
        if (!args["name"].is_string()) mesh_ref_error("name must be a string");
        ref["name"] = args["name"];
    }
    if (args.contains("visible")) {
        if (!args["visible"].is_boolean()) mesh_ref_error("visible must be boolean");
        ref["visible"] = args["visible"];
    }
    if (args.contains("opacity")) { mesh_ref_opacity(args["opacity"]); ref["opacity"] = args["opacity"]; }
    if (args.contains("color")) { mesh_ref_color(args["color"]); ref["color"] = args["color"]; }
    if (args.contains("transform")) {
        const auto t = mesh_ref_transform(args["transform"]);
        const MeshData& mesh = mesh_ref_payload(s, ref);
        const json bbox = mesh_ref_bbox(mesh, t);
        ref["transform"] = mesh_ref_transform_json(t);
        mesh_ref_cache_stats(s, ref, mesh.triangle_count(), bbox);
    }
    return mesh_ref_commit(s, std::move(refs));
}

json doc_mesh_ref_remove(const std::string& doc_id, const json& args) {
    DocLock lk;
    Session& s = require_session(doc_id);
    mesh_ref_part(s);
    const std::string id = mesh_ref_required_id(args);
    json refs = mesh_ref_entries(s);
    refs.erase(mesh_ref_find(refs, id));
    return mesh_ref_commit(s, std::move(refs));
}

json doc_mesh_ref_mesh(const std::string& doc_id, const json& args) {
    DocLock lk;
    Session& s = require_session(doc_id);
    mesh_ref_part(s);
    if (args.is_object() && args.contains("expected_revision")) {
        const auto expected = mesh_ref_nonnegative(args["expected_revision"], "expected_revision");
        if (expected != static_cast<std::uint64_t>(s.revision))
            throw OpError("stale_revision", "mesh reference revision changed",
                          {{"current_revision", s.revision}});
    }
    const std::string id = mesh_ref_required_id(args);
    const json refs = mesh_ref_entries(s);
    const json& ref = refs[mesh_ref_find(refs, id)];
    const MeshData& mesh = mesh_ref_payload(s, ref);
    const auto t = mesh_ref_transform(ref.at("transform"));
    const std::size_t total = mesh.triangle_count();
    const bool paged = args.contains("offset_tris") || args.contains("max_tris");
    std::size_t offset = 0, count = total;
    if (paged) {
        const auto start = args.contains("offset_tris")
            ? mesh_ref_nonnegative(args["offset_tris"], "offset_tris") : 0;
        const auto max = args.contains("max_tris")
            ? mesh_ref_nonnegative(args["max_tris"], "max_tris") : kMeshRefPageTriangles;
        if (start > total || max == 0 || max > kMeshRefPageTriangles)
            mesh_ref_error("invalid triangle page bounds");
        offset = static_cast<std::size_t>(start);
        count = std::min(static_cast<std::size_t>(max), total-offset);
    } else if (mesh.vertex_count() * 78ull + total * 33ull > kMeshRefMaxReply) {
        mesh_ref_error("mesh exceeds full response limit; request triangle pages");
    }
    std::vector<double> vertices;
    std::vector<std::uint32_t> indices;
    indices.reserve(count*3);
    if (paged) {
        std::unordered_map<std::uint32_t, std::uint32_t> remap;
        remap.reserve(count*3);
        vertices.reserve(count*9);
        for (std::size_t i = offset*3; i < (offset+count)*3; ++i) {
            const auto original = mesh.tris[i];
            const auto inserted = remap.emplace(original, static_cast<std::uint32_t>(remap.size()));
            if (inserted.second) {
                const auto point = mesh_ref_point(mesh, original, t);
                vertices.insert(vertices.end(), point.begin(), point.end());
            }
            indices.push_back(inserted.first->second);
        }
    } else {
        vertices.reserve(mesh.verts.size());
        for (std::size_t i = 0; i < mesh.vertex_count(); ++i) {
            const auto point = mesh_ref_point(mesh, i, t);
            vertices.insert(vertices.end(), point.begin(), point.end());
        }
        indices = mesh.tris;
    }
    return {{"ok", true}, {"vertices_mm", std::move(vertices)}, {"indices", std::move(indices)},
            {"revision", s.revision}, {"total_tris", total}, {"offset_tris", offset},
            {"next_offset_tris", offset+count < total ? json(offset+count) : json(nullptr)}};
}

// ============================================================ simulation studies
// FEA/CFD study setups live as a top-level `studies` array in the document JSON so
// they persist inside the .step+ container automatically (stepplus_save dumps the
// whole doc). The core treats each study as OPAQUE JSON — only the `id` is core-
// assigned — and NEVER rebuilds geometry, so these RPCs are cheap and work for both
// part and assembly docs. The host fills/interprets every other field.

// Linear elements read far too low, so a new result from them is a draft without a safety factor
// (core/sim/fea_run.cpp). Studies saved by earlier versions come back in the same form. A Copilot
// study stores "mesh" beside "results"; the app stores one line of text and the element order.
static json study_as_draft(json study) {
    if (!study.is_object()) return study;
    const auto text = [&](const char* key) {
        return study.contains(key) && study[key].is_string() ? study[key].get<std::string>()
                                                             : std::string();
    };
    const std::string type = text("type");
    const bool stress = type == "static" || type == "fea_static" || type == "fea_adaptive" ||
                        type == "fea_contact";
    const bool life = type == "fatigue" || type == "buckling" || type == "fea_fatigue" ||
                      type == "fea_buckling";
    if (!stress && !life) return study;

    std::string line = text("result_summary");
    if (line.rfind("Run ", 0) == 0) line.clear();  // "Run failed: ...", "Run cancelled"
    // The app writes "results" only to hold the draft text itself.
    const bool from_tool = study.contains("results") && study["results"].is_object() &&
                           study["results"].size() > study["results"].count("draft");
    std::string note;
    if (from_tool && !text("mesh").empty()) {
        if (text("mesh") == "tet4") note = "linear";
    } else if (!line.empty() && !from_tool) {
        const std::string solved = text("result_mesh_type");
        const json order = study.contains("mesh_order") ? study["mesh_order"]
                           : study.contains("order")    ? study["order"] : json();
        if (!solved.empty()) note = solved == "tet4" ? "linear" : "";
        else if (order == 1) note = "linear";
        else if (order != 2 || study.value("learned_advisor", json(false)) == true)
            note = "unknown";  // the mesh advisor may have chosen linear elements
    }
    if (note.empty()) return study;

    json& results = study["results"];
    if (!results.is_object()) results = json::object();
    if (life) results = json::object();
    for (const char* key : {"min_fos", "min_fos_raw", "min_fos_tresca", "min_fos_rankine",
                            "low_fos_regions", "low_fos_note"})
        results.erase(key);
    if (results.contains("hot_spots") && results["hot_spots"].is_array())
        for (auto& spot : results["hot_spots"])
            if (spot.is_object()) spot.erase("factor_of_safety");
    results["draft"] = note == "linear"
        ? "Draft: linear elements read too low. In our tests stress was 34 to 75 % too low and "
          "movement 22 to 73 % too small. Solve with quadratic elements before using these numbers."
        : "Element type not recorded, so these numbers may be far too low. Solve again with "
          "quadratic elements before using them.";
    if (!line.empty()) {
        for (const char* cut : {" \xc2\xb7 min FoS", " | min FoS"})
            line = line.substr(0, line.find(cut));
        study["result_summary"] = life ? "Solve again with quadratic elements." : line;
    }
    return study;
}

static json readable_studies(const Session& s) {
    json out = json::array();
    for (const json& study : s.doc.value("studies", json::array())) out.push_back(study_as_draft(study));
    return out;
}

json doc_sim_study_list(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json resp;
    resp["studies"] = readable_studies(s);
    resp["revision"] = s.revision;
    return resp;  // read-only: no revision bump
}

json doc_sim_study_add(const std::string& doc_id, const json& study) {
    DocLock lk;
    Session& s = require_session(doc_id);
    push_undo(s);
    json entry = study.is_object() ? study : json::object();
    if (!s.doc.contains("studies") || !s.doc["studies"].is_array())
        s.doc["studies"] = json::array();
    std::string id = entry.value("id", std::string());
    if (id.empty() || has_study_id(s.doc["studies"], id)) {
        id = new_study_id(s.doc["studies"]);
        entry["id"] = id;
    }
    s.doc["studies"].push_back(entry);
    s.revision += 1;
    s.study_revisions += 1;
    s.dirty = true;
    json resp;
    resp["studies"] = readable_studies(s);
    resp["revision"] = s.revision;
    resp["study_id"] = id;
    return resp;
}

json doc_sim_study_edit(const std::string& doc_id, const std::string& study_id,
                        const json& study) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json* target = nullptr;
    json* matching = nullptr;
    std::size_t count = 0;
    if (s.doc.contains("studies") && s.doc["studies"].is_array()) {
        for (json& entry : s.doc["studies"]) {
            if (!entry.is_object() || !entry.contains("id") || entry["id"] != study_id)
                continue;
            ++count;
            if (!target) target = &entry;
            if (!matching && study.is_object() && study.contains("type") &&
                study.contains("name") && entry.contains("type") && entry.contains("name") &&
                entry["type"] == study["type"] && entry["name"] == study["name"])
                matching = &entry;
        }
    }
    if (!target)
        throw OpError("invalid_op", "no such study: " + study_id,
                      {{"reason", "unknown study"}, {"study_id", study_id}});
    std::string id = study_id;
    if (count > 1) {
        // Legacy files may already contain colliding IDs. Match the host's stable
        // type+name key, choosing its first occurrence, rather than editing another
        // analysis that happens to precede it. Only the edited entry receives a new ID.
        if (!matching)
            throw OpError("invalid_op", "study id is ambiguous: " + study_id,
                          {{"reason", "ambiguous study id"}, {"study_id", study_id}});
        target = matching;
        id = new_study_id(s.doc["studies"]);
    }
    json replacement = study.is_object() ? study : json::object();
    replacement["id"] = id;
    push_undo(s);
    *target = std::move(replacement);
    s.revision += 1;
    s.study_revisions += 1;
    s.dirty = true;
    json resp;
    resp["studies"] = readable_studies(s);
    resp["revision"] = s.revision;
    resp["study_id"] = id;
    return resp;
}

json doc_sim_study_delete(const std::string& doc_id, const std::string& study_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    bool found = false;
    if (s.doc.contains("studies") && s.doc["studies"].is_array()) {
        json kept = json::array();
        for (const json& el : s.doc["studies"]) {
            if (el.is_object() && el.value("id", std::string()) == study_id) {
                found = true;
                continue;
            }
            kept.push_back(el);
        }
        if (found) {
            push_undo(s);
            s.doc["studies"] = std::move(kept);
        }
    }
    if (!found)
        throw OpError("invalid_op", "no such study: " + study_id,
                      {{"reason", "unknown study"}, {"study_id", study_id}});
    s.revision += 1;
    s.study_revisions += 1;
    s.dirty = true;
    json resp;
    resp["studies"] = readable_studies(s);
    resp["revision"] = s.revision;
    return resp;
}

// The caller holds the PathLocks of the doc's bound file so reuse-open cannot select a
// closing session.
bool session_detail::doc_close_with_path_lock(const std::string& doc_id, long expected_revision,
                              long expected_metadata_revision) {
    // Pin the session WITHOUT erasing it yet — the erase only happens once we know the
    // session isn't mid-operation (see try_lock below).
    std::shared_ptr<Session> pin;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        auto it = g_sessions.find(doc_id);
        if (it == g_sessions.end()) return false;
        pin = it->second;
    }
    // WHY: the old code took a BLOCKING lock on pin->mtx, then unconditionally erased and
    // tore the session down the instant it woke — so a genuinely in-flight op (e.g. a
    // cross-doc dependency resolve via resolve_source_session, invisible to hostd's
    // attach-based reapability check) only DELAYED the close instead of preventing it, and
    // the caller's just-finished work was destroyed anyway. try_lock instead: if the session
    // is busy, doc_close makes NO change (never erases, never tears down) and reports a
    // typed error so the caller can treat this doc as still open.
    std::unique_lock<std::mutex> gate(pin->refresh_mtx);
    std::unique_lock<std::mutex> doc(pin->mtx, std::try_to_lock);
    gate.unlock();
    if (!doc.owns_lock())
        throw OpError("doc_busy", "document " + doc_id + " has an operation in flight",
                      {{"doc_id", doc_id}});
    // A refresh can commit a new revision after hostd checked its recovery
    // snapshot. Let it preserve that revision before attempting removal again.
    if ((expected_revision >= 0 && pin->revision != expected_revision) ||
        (expected_metadata_revision >= 0 && pin->metadata_revision != expected_metadata_revision))
        throw OpError("stale_revision", "document changed before close", {{"doc_id", doc_id}});
    // Capture the final committed source while it is pinned. Never acquire DrawingLock
    // here: drawing_get holds it while acquiring a source DocLock (opposite order).
    json source_tree = pin->doc;
    json source_env = env_from_doc(pin->doc);
    const long source_revision = pin->revision;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        auto it = g_sessions.find(doc_id);
        if (it == g_sessions.end()) return false;  // closed by a racing caller meanwhile
        g_sessions.erase(it);
    }
    const std::string source_path = pin->published_source_path;
    if (!source_path.empty()) {
        std::lock_guard<std::mutex> lock(g_assembly_sources_mtx);
        erase_assembly_source_locked(source_path, doc_id);
    }
    remove_assembly_dependencies(doc_id);
    // Drop any on-disk undo journal stubs for this doc before the session dies.
    pin->undo_stack.clear();
    pin->redo_stack.clear();
    doc.unlock();
    if (!source_path.empty()) {
        if (t_current_doc_lock && t_current_doc_lock->holds_any())
            t_current_doc_lock->defer_source_change(source_path);
        else
            flush_assembly_source_changes({source_path});
    }
    // With neither the doc nor registry lock held, drawings can safely project the
    // final snapshot and flag their views stale before this close returns.
    drawings_source_closed(doc_id, source_tree, source_env, source_revision);
    // Session teardown happens when `pin` goes out of scope below.
    wipe_undo_journal(doc_id);
    // Free AICM shared-memory objects for this doc (all revisions).
    chudware::aicm_handoff::release_doc(doc_id);
    for (const auto& field : pin->fields)
        if (!field.key.empty()) chudware::aicm_handoff::release(field.key);
    release_thickness_studies(doc_id);
    return true;
}

json doc_list() {
    // Pin under registry, then try each doc. A long write on any other document
    // must never stall tool routing; busy docs use their last committed summary.
    std::vector<std::pair<std::string, std::shared_ptr<Session>>> pins;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        pins.reserve(g_sessions.size());
        for (const auto& kv : g_sessions) pins.emplace_back(kv.first, kv.second);
    }
    std::sort(pins.begin(), pins.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    json docs = json::array();
    for (const auto& [id, sp] : pins) {
        if (!sp->owns_journal) continue;  // private reload staging session
        std::unique_lock<std::mutex> doc(sp->mtx, std::try_to_lock);
        if (doc.owns_lock()) sp->refresh_summary();
        json entry;
        {
            std::lock_guard<std::mutex> summary(sp->summary_mtx);
            entry = sp->summary_snapshot;
        }
        if (!doc.owns_lock()) entry["busy"] = true;
        docs.push_back(std::move(entry));
    }
    return json{{"docs", docs}};
}

void with_doc_lock_for_testing(const std::string& doc_id, void (*body)(void*), void* context) {
    DocLock lock(doc_id);
    body(context);
}

json doc_checkpoint(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const std::string cid = new_checkpoint_id();
    const auto* previous = s.checkpoints.empty() ? nullptr : &s.checkpoints.rbegin()->second;
    s.checkpoints.emplace(cid, JsonSnapshot(s.doc.dump(), previous));
    // Cap retained PM-cancel snapshots. Checkpoint ids are zero-padded monotonic
    // hex, so the map's own key order IS mint order — erasing begin() drops the
    // oldest. Bounds the leak from the commit path, which never frees its snapshot.
    while (s.checkpoints.size() > kCheckpointLimit)
        s.checkpoints.erase(s.checkpoints.begin());
    return json{{"checkpoint", cid}, {"revision", s.revision}};
}

json doc_revert(const std::string& doc_id, const std::string& checkpoint_id, long expect_revision) {
    DocLock lk;
    Session& s = require_session(doc_id);
    auto it = s.checkpoints.find(checkpoint_id);
    if (it == s.checkpoints.end())
        throw OpError("invalid_op", "no such checkpoint '" + checkpoint_id + "'",
                      {{"reason", "unknown checkpoint"}, {"checkpoint", checkpoint_id}});
    if (expect_revision >= 0 && expect_revision != s.revision) {
        s.checkpoints.erase(it);
        throw OpError("stale_revision",
                      "expect_revision " + std::to_string(expect_revision) +
                          " != current " + std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    }
    // One undo entry of the pre-revert state (a single undo restores it); clear redo
    // like any edit. Then swap in the snapshot, rebuild, and bump the revision.
    json restored = json::parse(it->second.text());
    push_undo(s);
    s.checkpoints.erase(it);
    s.doc = std::move(restored);
    s.revision += 1;
    s.dirty = true;
    if (s.is_assembly()) {
        s.asm_warm.clear();
        rebuild_assembly(s);
        return ops_response_assembly(s, json::object());
    }
    CompileResult r = compile_session(s);
    return warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true);
}

// doc_set_meta / doc_get_meta — generic opaque document metadata, persisted inside the .step+
// exactly like `studies` (the engine never interprets it). The intake subsystem keeps its
// MeasuredPartProfile / ProcessProfile / CriticalDimensionLedger / FitReport / IntakeState here.
json doc_set_meta(const std::string& doc_id, const std::string& key, const json& value,
                  const std::string& member, const json& preserve) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!s.doc.contains("meta") || !s.doc["meta"].is_object())
        s.doc["meta"] = json::object();
    if (member.empty()) {
        s.doc["meta"][key] = value;
    } else {
        json& map = s.doc["meta"][key];
        if (!map.is_object()) map = json::object();
        auto it = map.find(member);
        if (it != map.end() && it->is_object() && preserve.is_object() && !preserve.empty()) {
            bool matches = true;
            for (auto p = preserve.begin(); p != preserve.end(); ++p) {
                auto existing = it->find(p.key());
                if (existing == it->end() || *existing != p.value()) { matches = false; break; }
            }
            if (matches) return json{{"ok", true}, {"key", key}, {"revision", s.revision},
                                     {"metadata_revision", s.metadata_revision}};
        }
        map[member] = value;
    }
    s.dirty = true;
    ++s.metadata_revision;
    return json{{"ok", true}, {"key", key}, {"revision", s.revision},
                {"metadata_revision", s.metadata_revision}};
}

json doc_get_meta(const std::string& doc_id, const std::string& key) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json v = nullptr;
    if (s.doc.contains("meta") && s.doc["meta"].is_object() && s.doc["meta"].contains(key))
        v = s.doc["meta"][key];
    return json{{"ok", true}, {"key", key}, {"value", v}};
}

json doc_set_name(const std::string& doc_id, const std::string& name) {
    DocLock lk;
    Session& s = require_session(doc_id);
    // Trim whitespace; empty after trim leaves the existing name untouched.
    std::size_t a = name.find_first_not_of(" \t\r\n\f\v");
    if (a != std::string::npos) {
        std::size_t b = name.find_last_not_of(" \t\r\n\f\v");
        std::string trimmed = name.substr(a, b - a + 1);
        if (!trimmed.empty() && (!s.doc.contains("name") || s.doc["name"] != trimmed)) {
            s.doc["name"] = std::move(trimmed);
            s.dirty = true;
            ++s.metadata_revision;
        }
    }
    return json{{"ok", true}, {"name", s.doc.value("name", std::string())},
                {"revision", s.revision}, {"metadata_revision", s.metadata_revision}};
}

// ============================================================================
// Cross-document dependency registry (feat(xdoc))
// ============================================================================
//
// Process-global: lives for the lifetime of the loaded libchudware. Guarded by
// g_registry_mtx.
//
// Schema:
//   g_dep_registry[source_doc_id] = vector<DepEntry>
// where each DepEntry is one (dep_doc_id, kind, linked_revision, stale) tuple.
// Entries survive as long as the process lives (we do NOT auto-prune on session
// close so a CAM job can track staleness even while only the part is open).

namespace session_detail {

namespace {
struct DepEntry {
    std::string dep_doc_id;
    std::string kind;           // "cam" | "sim" | "drawing" | user-defined
    long linked_revision = -1;  // source revision at the time of last register
    bool stale = false;         // true when source has rebuilt past linked_revision
};

// Outer key: source_doc_id. Value: all dependents registered against it.
std::map<std::string, std::vector<DepEntry>> g_dep_registry;
}  // namespace

bool history_registered_consumer_locked(const std::string& source_id) {
    const auto it = g_dep_registry.find(source_id);
    return it != g_dep_registry.end() && !it->second.empty();
}

}  // namespace session_detail

json doc_dep_register(const std::string& source_doc_id,
                      const std::string& dep_doc_id,
                      const std::string& kind,
                      long linked_revision) {
    // Registry-only: g_dep_registry is guarded by g_registry_mtx.
    std::lock_guard<std::mutex> reg(g_registry_mtx);
    auto& entries = g_dep_registry[source_doc_id];
    // Upsert: find existing entry for (dep_doc_id, kind) and update revision.
    for (auto& e : entries) {
        if (e.dep_doc_id == dep_doc_id && e.kind == kind) {
            e.linked_revision = linked_revision;
            e.stale = false;  // fresh link — no longer stale
            return json{{"registered", true}, {"updated", true}};
        }
    }
    entries.push_back(DepEntry{dep_doc_id, kind, linked_revision, false});
    return json{{"registered", true}, {"updated", false}};
}

json doc_dep_query(const std::string& source_doc_id, const std::string& kind_filter) {
    long src_rev = -1;
    if (auto pin = pin_session(source_doc_id)) {
        std::lock_guard<std::mutex> doc(pin->mtx);
        src_rev = pin->revision;
    }

    json deps = json::array();
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        auto it = g_dep_registry.find(source_doc_id);
        if (it != g_dep_registry.end()) {
            for (const auto& e : it->second) {
                if (!kind_filter.empty() && e.kind != kind_filter) continue;
                bool stale = e.stale;
                // Also check live revision if the source is open.
                if (!stale && src_rev >= 0 && e.linked_revision >= 0 &&
                    src_rev > e.linked_revision)
                    stale = true;
                deps.push_back(json{
                    {"dep_doc_id", e.dep_doc_id},
                    {"kind", e.kind},
                    {"linked_revision", e.linked_revision},
                    {"stale", stale},
                });
            }
        }
    }
    return json{{"source_doc_id", source_doc_id},
                {"source_revision", src_rev},
                {"dependents", deps}};
}

// Internal: mark dependents stale. Takes g_registry_mtx. Called from
// warm_and_respond (which holds the source session lock — registry after
// session is allowed; we never take a session mutex under the registry).
int session_detail::dep_notify_unlocked(const std::string& source_doc_id, long new_revision) {
    std::lock_guard<std::mutex> reg(g_registry_mtx);
    int notified = 0;
    auto it = g_dep_registry.find(source_doc_id);
    if (it != g_dep_registry.end()) {
        for (auto& e : it->second) {
            if (e.linked_revision >= 0 && new_revision > e.linked_revision) {
                e.stale = true;
                ++notified;
            }
        }
    }
    return notified;
}

json doc_dep_notify(const std::string& source_doc_id, long new_revision) {
    int notified = dep_notify_unlocked(source_doc_id, new_revision);
    return json{{"notified", notified}, {"source_revision", new_revision}};
}

json doc_dep_unregister(const std::string& dep_doc_id, const std::string& kind) {
    std::lock_guard<std::mutex> reg(g_registry_mtx);
    int removed = 0;
    for (auto it = g_dep_registry.begin(); it != g_dep_registry.end();) {
        auto& vec = it->second;
        auto before = vec.size();
        vec.erase(std::remove_if(vec.begin(), vec.end(),
            [&](const DepEntry& e) {
                return e.dep_doc_id == dep_doc_id &&
                       (kind.empty() || e.kind == kind);
            }), vec.end());
        removed += (int)(before - vec.size());
        it = vec.empty() ? g_dep_registry.erase(it) : std::next(it);
    }
    return json{{"unregistered", removed}};
}

// --- g_mtx contention reporting ----------------------------------------------------
// Stamp the calling thread's current RPC method so DocLock can attribute lock wait/hold to
// the caller. Pass a pointer with process-lifetime stability (the dispatch boundary passes an
// interned/stack std::string's c_str for the call duration; cleared to nullptr after). The
// pointer is only stored + used while the lock is held during THIS call.
void set_current_rpc_method(const char* m) { t_cur_method = m; }

// Snapshot (and optionally reset) the g_mtx contention meters. `%blocked` is aggregate
// thread-time spent waiting on the lock over the window wall-clock — it can exceed 100% when
// several threads block at once, which is exactly the multi-subagent serialization signal.
nlohmann::json contention_report(bool reset) {
    const auto now = std::chrono::steady_clock::now();
    const double window_ms =
        std::chrono::duration<double, std::milli>(now - g_cont_since).count();
    const unsigned long long acq = g_cont.acquisitions.load(std::memory_order_relaxed);
    const unsigned long long contended = g_cont.contended.load(std::memory_order_relaxed);
    const double total_wait_ms = g_cont.total_wait_ns.load(std::memory_order_relaxed) / 1e6;
    const double total_hold_ms = g_cont.total_hold_ns.load(std::memory_order_relaxed) / 1e6;

    nlohmann::json top = nlohmann::json::array();
    {
        std::lock_guard<std::mutex> lk(g_cont_map_mtx);
        std::vector<std::pair<std::string, MethodContention>> rows(g_cont_map.begin(),
                                                                   g_cont_map.end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second.wait_ns > b.second.wait_ns;
        });
        int n = 0;
        for (const auto& [name, mc] : rows) {
            if (n++ >= 20) break;
            top.push_back({{"method", name},
                           {"calls", mc.count},
                           {"total_wait_ms", mc.wait_ns / 1e6},
                           {"total_hold_ms", mc.hold_ns / 1e6},
                           {"max_wait_ms", mc.max_wait_ns / 1e6},
                           {"avg_wait_ms", mc.count ? (mc.wait_ns / 1e6) / mc.count : 0.0}});
        }
    }

    nlohmann::json out = {
        {"ok", true},
        {"window_ms", window_ms},
        {"acquisitions", acq},
        {"contended", contended},
        {"contended_pct", acq ? (100.0 * contended / acq) : 0.0},
        {"total_wait_ms", total_wait_ms},
        {"total_hold_ms", total_hold_ms},
        {"avg_wait_ms", acq ? total_wait_ms / acq : 0.0},
        {"avg_hold_ms", acq ? total_hold_ms / acq : 0.0},
        {"max_wait_ms", g_cont.max_wait_ns.load(std::memory_order_relaxed) / 1e6},
        {"max_hold_ms", g_cont.max_hold_ns.load(std::memory_order_relaxed) / 1e6},
        {"pct_wall_blocked", window_ms > 0 ? (100.0 * total_wait_ms / window_ms) : 0.0},
        {"max_waiters", g_cont.max_waiters.load(std::memory_order_relaxed)},
        {"waiters_now", g_cont.waiters.load(std::memory_order_relaxed)},
        {"top_methods", top},
        // Incremental-rebuild cache effectiveness (process-wide, since engine start):
        // full_hits = whole compiles served from cache; features_reused vs _executed =
        // per-feature skip ratio across every compile (document.h CompileCache).
        {"compile_cache", compile_cache_stats()},
    };

    if (reset) {
        g_cont.acquisitions.store(0, std::memory_order_relaxed);
        g_cont.contended.store(0, std::memory_order_relaxed);
        g_cont.total_wait_ns.store(0, std::memory_order_relaxed);
        g_cont.total_hold_ns.store(0, std::memory_order_relaxed);
        g_cont.max_wait_ns.store(0, std::memory_order_relaxed);
        g_cont.max_hold_ns.store(0, std::memory_order_relaxed);
        g_cont.max_waiters.store(0, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_cont_map_mtx);
        g_cont_map.clear();
        g_cont_since = now;
    }
    return out;
}

}  // namespace chudware::doc
