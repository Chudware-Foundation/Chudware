// Assembly compile + mate-solve + tessellation — see assembly.h.
//
// Mirrors engine/doc/assembly.py: load each non-suppressed component (.step+ container
// -> compile_document; bare STEP/IGES/BREP/mesh -> import_bodies), resolve each mate
// ref's selector into a local-frame MateGeom, solve the mates over the shared numeric
// core, and emit one placed AsmBodyOut per loaded component.

#include "doc/assembly.h"

#define _USE_MATH_DEFINES
#include "doc/asm_disk_cache.h"
#include "util/portable_ref.h"
#include "util/thread_pool.h"
#include "util/sha256.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <vector>
#include <tuple>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include <TopLoc_Location.hxx>
#include <Standard_Failure.hxx>

#include <BRep_Builder.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <Bnd_Box.hxx>
#include <BRepBndLib.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <TopExp_Explorer.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Circ.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>
#include <gp_Pln.hxx>
#include <gp_Trsf.hxx>
#include <gp_Pnt.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS_Iterator.hxx>

#include "doc/build_watch.h"
#include "doc/byte_budget.h"
#include "doc/document.h"
#include "doc/formats.h"
#include "doc/selectors.h"
#include "doc/foreign_shapes.h"
#include "doc/stepplus.h"
#include "doc/op_error.h"
#include "util/expr.h"
#include "util/hardware_fault.h"
#include "util/resource_governor.h"
#include "util/sha256.h"

namespace chudware::doc {

using nlohmann::json;

namespace {
thread_local std::shared_ptr<const AssemblyLiveSources> t_assembly_sources;
}

AssemblySourceScope::AssemblySourceScope() : previous_(t_assembly_sources) {
    if (!t_assembly_sources) t_assembly_sources = assembly_live_sources();
}
AssemblySourceScope::AssemblySourceScope(std::shared_ptr<const AssemblyLiveSources> sources)
    : previous_(t_assembly_sources) {
    t_assembly_sources = std::move(sources);
}
AssemblySourceScope::~AssemblySourceScope() { t_assembly_sources = std::move(previous_); }
std::shared_ptr<const AssemblyLiveSources> AssemblySourceScope::current() {
    return t_assembly_sources;
}

std::size_t idle_component_cache_budget() {
    // Three caches draw on this (component loads, parsed sources, assembly meshes),
    // so together they keep at most 384 MiB of idle components: a sixteenth of the
    // memory budget each, from 32 to 128 MiB. A share of the budget alone let them
    // hold 2-3 GB on a 32 GB machine; under memory pressure they keep nothing idle.
    constexpr std::uint64_t kMiB = 1024 * 1024;
    if (governor::low_memory_now()) return 0;
    const std::uint64_t host = governor::budget_bytes();
    if (host == std::numeric_limits<std::uint64_t>::max()) return 128 * kMiB;
    return static_cast<std::size_t>(std::clamp<std::uint64_t>(host / 16, 32 * kMiB, 128 * kMiB));
}

static std::shared_ptr<const AssemblyLiveSource> current_assembly_source(const std::string& path) {
    if (!t_assembly_sources) return assembly_live_source(path);
    const auto found = t_assembly_sources->find(path);
    return found == t_assembly_sources->end() ? nullptr : found->second;
}

namespace {

const std::vector<double> kIdent16 = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

// ---------------------------------------------------------------- component cache
// Cached load of a component source file: local-frame bodies + a topology description
// (faces/edges/verts described once, parallel to the kernel sub-shape lists).
struct LoadedComponent {
    std::vector<TopoDS_Shape> bodies;             // LOCAL frame
    TopoDS_Shape compound;                        // compound_of(bodies), built ONCE — a stable
                                                  // TShape so downstream per-shape caches
                                                  // (assembly tess cache) hit across rebuilds
    mutable std::once_flag faces_once, edges_once, verts_once;
    mutable std::vector<TopoInfo> faces;          // populated only for mate resolution
    mutable std::vector<TopoInfo> edges;
    mutable std::vector<TopoInfo> verts;
    mutable std::vector<TopoDS_Shape> face_shapes;
    mutable std::vector<TopoDS_Shape> edge_shapes;
    mutable std::vector<TopoDS_Shape> vertex_shapes;
    json owner_map;                              // source part's persisted/live pick provenance
    std::string source_path;
    std::shared_ptr<const json> source_document;
    std::vector<std::shared_ptr<const void>> descendant_pins;
    mutable std::once_flag source_signature_once;
    mutable std::string source_context_hash;
    mutable std::vector<std::string> source_feature_hashes;
    std::vector<aicm::AppearanceRegion> appearance_regions;  // compound face IDs, not bodies
    std::vector<std::string> body_material_keys;  // per body; "" = no material assigned
    std::string error;                          // incomplete source; surviving geometry retained
    nlohmann::json build_state;                 // write-back report when compiled from features
    // component_cache_key of a complete, trusted load ("" otherwise): a content identity
    // that persists across processes (asm_disk_cache keys).
    std::string content_key;
    // Nested sub-assembly only: each body's own content identity (its component's
    // mesh_key), aligned with bodies, so a display pass can mesh and cache per body.
    std::vector<std::string> body_mesh_keys;
    std::size_t bytes = 0;                       // rough size, for the idle-cache budget
};

// Keyed by resolved path + exact file identity (+ current descendants for native files).
// Shared futures single-flight top-level loads; recursive loads never wait on an
// unfinished future, since its owner may itself be waiting on this branch.
std::mutex g_cache_mtx;
struct LoadCacheEntry {
    std::string path;
    std::shared_future<std::shared_ptr<const LoadedComponent>> body;
    std::uint64_t inserted_at;
    std::uint64_t last_used;
};
std::map<std::string, LoadCacheEntry> g_load_cache;
std::uint64_t g_load_cache_clock = 0;  // protected by g_cache_mtx
constexpr std::size_t kComponentCacheLimit = 128;

// Native document hashes preserve geometry identity across saves, but a file
// rewrite can independently invalidate its persisted build state. Track the last
// disk version actually loaded, and inspect changed versions once.
struct ComponentDiskState {
    std::string loaded_stamp;
    std::string checked_stamp;
    std::string checked_doc_hash;
    bool checked_valid = false;
};
std::map<std::string, ComponentDiskState> g_component_disk_states;  // g_cache_mtx

// The future owns one reference. Active assembly results retain the same load
// so their unchanged components must not be evicted and reread on a rebuild.
bool load_cache_removable(const LoadCacheEntry& entry) {
    if (entry.body.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return false;
    try { return entry.body.get().use_count() == 1; }
    catch (...) { return true; }
}

// Of a removable (so settled) entry.
std::size_t load_cache_bytes(const LoadCacheEntry& entry) {
    try { return entry.body.get()->bytes; }
    catch (...) { return 0; }
}

// Caller holds g_cache_mtx. Drop the least recently used idle loads past the count or
// byte limit. Dropping a nested assembly can make its children idle, hence the rescan.
void trim_idle_loads(std::size_t budget) {
    for (;;) {
        std::size_t idle_bytes = 0;
        auto oldest = g_load_cache.end();
        for (auto it = g_load_cache.begin(); it != g_load_cache.end(); ++it) {
            if (!load_cache_removable(it->second)) continue;
            idle_bytes += load_cache_bytes(it->second);
            if (oldest == g_load_cache.end() || it->second.last_used < oldest->second.last_used)
                oldest = it;
        }
        if (oldest == g_load_cache.end() ||
            (g_load_cache.size() <= kComponentCacheLimit && idle_bytes <= budget))
            return;
        g_load_cache.erase(oldest);
    }
}

// Caller holds g_cache_mtx. Keep pending single-flight loads until their
// promises settle, even if a newer file stamp has replaced their path.
void trim_load_cache(const std::string& path) {
    // Retain one previous source revision for identity-based mate recovery.
    // Pending and live-result-pinned loads are exempt from the idle LRU limit.
    std::uint64_t newest = 0, previous = 0;
    for (const auto& item : g_load_cache) {
        if (item.second.path != path) continue;
        const auto age = item.second.inserted_at;
        if (age > newest) { previous = newest; newest = age; }
        else if (age > previous) previous = age;
    }
    for (auto it = g_load_cache.begin(); it != g_load_cache.end();) {
        if (it->second.path == path && it->second.inserted_at != newest &&
            it->second.inserted_at != previous &&
            load_cache_removable(it->second))
            it = g_load_cache.erase(it);
        else
            ++it;
    }
    trim_idle_loads(idle_component_cache_budget());
    if (g_component_disk_states.size() > 2 * kComponentCacheLimit) {
        for (auto it = g_component_disk_states.begin(); it != g_component_disk_states.end();) {
            const bool retained = std::any_of(g_load_cache.begin(), g_load_cache.end(),
                [&](const auto& cached) { return cached.second.path == it->first; });
            if (retained) ++it;
            else it = g_component_disk_states.erase(it);
        }
    }
}

// A stored reference read the same on every OS (contracts/doc_ops.md §45): either
// separator, another OS's absolute path, a letter-case change, a moved project.
std::string resolve_source_path(const std::string& path, const std::string& base_dir) {
    if (native_policy::rooted()) return native_policy::resolve_reference(path, base_dir);
    const auto p = std::filesystem::u8path(path);
    std::error_code ec;
    const auto ref = chudware::util::parseStoredRef(path);
    if (ref.kind == chudware::util::StoredRef::Kind::Relative && base_dir.empty())
        return native_policy::path_utf8(std::filesystem::absolute(p, ec));
    const auto base = std::filesystem::u8path(base_dir);
    const auto found = chudware::util::resolveStoredRef(path, base);
    if (found.found || !found.path.empty()) return native_policy::path_utf8(found.path);
    if (chudware::util::networkRefRefused(path, base)) return path;  // callers do not open it
    return native_policy::path_utf8(p.is_absolute() ? p : (base / p).lexically_normal());
}

// The project folder an assembly's `project_path` references are relative to
// (contracts/doc_ops.md §45).
std::filesystem::path assembly_project_root(const json& doc, const std::string& base_dir) {
    if (base_dir.empty() || native_policy::rooted()) return {};
    const auto it = doc.find("project_root");
    const std::string* climb = it != doc.end() && it->is_string()
                                   ? &it->get_ref<const std::string&>() : nullptr;
    return chudware::util::projectRootFor(climb, std::filesystem::u8path(base_dir));
}

std::string canonical_component_path(const std::string& path);

// The path a component is loaded from. When its stored `source.path` names no file on
// this computer but its `project_path` does, that file; otherwise the stored text, which
// resolve_source_path reads. A missing file that is open and unsaved in this session
// stays as stored, so the live document is used.
std::string component_load_path(const json& comp, const std::string& base_dir,
                                const std::filesystem::path& project_root) {
    if (!comp.contains("source") || !comp["source"].is_object()) return {};
    const json& source = comp["source"];
    const std::string path = source.value("path", std::string());
    const std::string project_path = source.value("project_path", std::string());
    if (path.empty() || project_path.empty() || project_root.empty() || native_policy::rooted())
        return path;
    const auto base = std::filesystem::u8path(base_dir);
    const auto direct = chudware::util::resolveStoredRef(path, base);
    if (direct.found && std::string(direct.how) != "moved") return path;
    if (!direct.path.empty() && current_assembly_source(canonical_component_path(
                                    native_policy::path_utf8(direct.path))))
        return path;
    const auto projected = chudware::util::resolveStoredRef(path, base, project_path, project_root);
    return projected.found ? native_policy::path_utf8(projected.path) : path;
}

std::string absolute_source_path(const std::string& path, const std::string& base_dir) {
    const auto source = std::filesystem::u8path(resolve_source_path(path, base_dir));
    return native_policy::path_utf8(std::filesystem::absolute(source));
}

std::string canonical_component_path(const std::string& path) {
    return native_policy::path_utf8(std::filesystem::weakly_canonical(std::filesystem::u8path(path)));
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

// Equation env for compiling an embedded .step+ part doc (mirror session.cpp env_from_doc).
json env_from_doc(const json& doc) {
    json env = json::object();
    if (doc.contains("equations") && doc["equations"].is_object() &&
        doc["equations"].contains("globals") && doc["equations"]["globals"].is_array()) {
        std::map<std::string, double> acc;
        for (const json& g : doc["equations"]["globals"]) {
            const std::string name = g.value("name", std::string());
            const std::string expr = g.value("expr", std::string());
            if (name.empty()) continue;
            try {
                double v = chudware::util::evaluate(expr, acc);
                acc[name] = v;
                env[name] = v;
            } catch (...) { /* skip a bad global */ }
        }
    }
    return env;
}

// Embedded imports are self-contained. Legacy imports read source_path directly
// (relative to the process directory, matching compile_document, not the container).
std::vector<std::string> external_import_paths(const json& doc) {
    std::vector<std::string> paths;
    if (!doc.contains("features") || !doc["features"].is_array()) return paths;
    const json* features = &doc["features"];
    const auto* config = resolve_active_config(doc).second;
    json configured;
    if (config && ((config->contains("param_overrides") && !(*config)["param_overrides"].empty()) ||
                   (config->contains("suppressions") && !(*config)["suppressions"].empty()))) {
        configured = config_effective_features(*features, config);
        features = &configured;
    }
    for (const auto& feature : *features) {
        if (!feature.is_object() || !feature.contains("type") || feature["type"] != "import")
            continue;
        const auto& params = feature.contains("params") && feature["params"].is_object()
                                 ? feature["params"] : feature;
        if ((feature.contains("suppressed") && feature["suppressed"] == true) ||
            (params.contains("suppressed") && params["suppressed"] == true)) continue;
        const auto field = [&](const char* key) -> const json* {
            auto it = params.find(key);
            if (it != params.end()) return &*it;
            it = feature.find(key);
            return it == feature.end() ? nullptr : &*it;
        };
        const auto* embedded = field("embedded_brep");
        if (embedded && embedded->is_string() &&
            !embedded->get_ref<const std::string&>().empty()) continue;
        const auto* path = field("source_path");
        if (path && path->is_string() && !path->get_ref<const std::string&>().empty())
            paths.push_back(path->get_ref<const std::string&>());
    }
    return paths;
}

// The recursion stack crosses synchronous nested assembly loads. Check it before
// consulting shared cache entries, including entries completed by a different root.
thread_local std::vector<std::string> loading_paths;

void append_load_error(std::string& error, const std::string& detail) {
    if (!error.empty()) error += "; ";
    error += detail;
}

// A nested sub-assembly's solved state for asm_disk_cache: its placed bodies as ONE
// compound (BinTools keeps repeated parts shared) plus each body's appearance regions and
// material key: everything load_bodies returns for a complete nested load.
std::string encode_nested_bodies(const std::vector<TopoDS_Shape>& bodies,
                                 const std::vector<std::vector<aicm::AppearanceRegion>>& appearances,
                                 const std::vector<std::string>& material_keys,
                                 const std::vector<std::string>& mesh_keys) {
    TopoDS_Compound compound;
    BRep_Builder builder;
    builder.MakeCompound(compound);
    for (const TopoDS_Shape& body : bodies) builder.Add(compound, body);
    std::string out = "NST1";
    auto put_u64 = [&out](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    };
    const std::string brep = brep_cache_encode({compound});
    put_u64(brep.size());
    out += brep;
    put_u64(bodies.size());
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& regions = appearances[i];
        put_u64(regions.size());
        if (!regions.empty())
            out.append(reinterpret_cast<const char*>(regions.data()),
                       regions.size() * sizeof(aicm::AppearanceRegion));
        put_u64(material_keys[i].size());
        out += material_keys[i];
        put_u64(mesh_keys[i].size());
        out += mesh_keys[i];
    }
    return out;
}

bool decode_nested_bodies(const std::string& in, std::vector<TopoDS_Shape>& bodies,
                          std::vector<std::vector<aicm::AppearanceRegion>>& appearances,
                          std::vector<std::string>& material_keys,
                          std::vector<std::string>& mesh_keys) {
    std::size_t pos = 4;
    auto get_u64 = [&](std::uint64_t& v) {
        if (pos > in.size() || in.size() - pos < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i)
            v |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[pos + i])) << (8 * i);
        pos += 8;
        return true;
    };
    std::uint64_t brep_len = 0, count = 0;
    if (in.size() < 4 || in.compare(0, 4, "NST1") != 0 || !get_u64(brep_len) ||
        brep_len > in.size() - pos) return false;
    std::vector<TopoDS_Shape> decoded;
    try {
        decoded = brep_cache_decode(in.substr(pos, static_cast<std::size_t>(brep_len)));
    } catch (...) {
        return false;
    }
    pos += static_cast<std::size_t>(brep_len);
    if (decoded.size() != 1 || decoded[0].ShapeType() != TopAbs_COMPOUND) return false;
    std::vector<TopoDS_Shape> out_bodies;
    for (TopoDS_Iterator it(decoded[0]); it.More(); it.Next()) out_bodies.push_back(it.Value());
    if (!get_u64(count) || count != out_bodies.size() || out_bodies.empty()) return false;
    std::vector<std::vector<aicm::AppearanceRegion>> out_appearances(out_bodies.size());
    std::vector<std::string> out_keys(out_bodies.size()), out_mesh_keys(out_bodies.size());
    auto get_string = [&](std::string& value) {
        std::uint64_t len = 0;
        if (!get_u64(len) || len > in.size() - pos) return false;
        value = in.substr(pos, static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);
        return true;
    };
    for (std::size_t i = 0; i < out_bodies.size(); ++i) {
        std::uint64_t regions = 0;
        if (!get_u64(regions) || regions > (in.size() - pos) / sizeof(aicm::AppearanceRegion))
            return false;
        out_appearances[i].resize(static_cast<std::size_t>(regions));
        if (regions)
            std::memcpy(out_appearances[i].data(), in.data() + pos,
                        out_appearances[i].size() * sizeof(aicm::AppearanceRegion));
        pos += out_appearances[i].size() * sizeof(aicm::AppearanceRegion);
        if (!get_string(out_keys[i]) || !get_string(out_mesh_keys[i])) return false;
    }
    if (pos != in.size()) return false;
    bodies = std::move(out_bodies);
    appearances = std::move(out_appearances);
    material_keys = std::move(out_keys);
    mesh_keys = std::move(out_mesh_keys);
    return true;
}

// Load local-frame solids for a component file (port of assembly.py::_load_bodies).
// `cache_key` is the load's component_cache_key: a nested sub-assembly's solved bodies
// persist under it (asm_disk_cache "nested"), so a later process skips the recursive
// load and mate solve while no descendant changed.
std::vector<TopoDS_Shape> load_bodies(
    const std::string& abspath, const std::string& cache_key,
    std::vector<std::vector<aicm::AppearanceRegion>>& appearances,
    std::vector<std::string>& material_keys, std::vector<std::string>& mesh_keys,
    bool& identified, std::string& error, json& build_state,
    json& owner_map, const std::shared_ptr<const AssemblyLiveSource>& live,
    std::vector<std::shared_ptr<const void>>& descendant_pins) {
    const std::string canonical = canonical_component_path(abspath);
    if (std::find(loading_paths.begin(), loading_paths.end(), canonical) != loading_paths.end())
        throw OpError("import_failed", "cyclic component reference: " + canonical,
                      {{"path", canonical}});
    loading_paths.push_back(canonical);
    struct PopPath { ~PopPath() { loading_paths.pop_back(); } } pop_path;
    const std::string low = lower(abspath);
    if (ends_with(low, ".step+") || ends_with(low, ".stepplus")) {
        // Live source snapshots are already compiled and must never write build
        // state into the older file. Disk-only loads retain the existing fast path.
        const NativeFileStamp stamp = live ? NativeFileStamp{} : stepplus_file_stamp(abspath);
        StepPlusDoc loaded;
        if (!live) loaded = stepplus_open_component(abspath);
        const json& source_doc = live ? *live->document : loaded.doc;
        if (source_doc.value("schema", std::string()) == "aicad.asm/1") {
            // A live (open, possibly unsaved) assembly is compiled from its session state;
            // a verification rebuild must not trust any stored result.
            const bool persist = !live && !cache_key.empty();
            if (persist && !native_policy::recomputing_cache) {
                std::string payload;
                std::vector<TopoDS_Shape> bodies;
                if (asm_disk_cache::get("nested", cache_key, payload) &&
                    decode_nested_bodies(payload, bodies, appearances, material_keys, mesh_keys))
                    return bodies;
                appearances.clear();
                material_keys.clear();
                mesh_keys.clear();
            }
            AssemblyResult ar = compile_assembly(
                source_doc, native_policy::path_utf8(std::filesystem::u8path(abspath).parent_path()));
            descendant_pins = std::move(ar.component_cache_pins);
            for (const AsmComponentStatus& st : ar.component_status) {
                if (!st.ok)
                    append_load_error(error, "component '" + st.id + "' in '" + abspath +
                                                "': " + st.error.value_or("no geometry"));
                // A nested assembly has no separate cached body of its own here.
                // Any descendant using an unverified body makes this body's
                // derived geometry unverified, at every level of nesting.
                if (st.build_state.is_object() &&
                    st.build_state.value("cache_trust", std::string()) == "unverified")
                    build_state = {{"cache_trust", "unverified"}};
            }
            for (const FeatureStatus& st : ar.feature_status)
                if (!st.ok)
                    append_load_error(error, "feature '" + st.id + "' in '" + abspath +
                                                "': " + st.error);
            for (const AsmMateStatus& st : ar.mate_status)
                if (st.status == "unresolved" || st.status == "conflicting" ||
                    st.status == "unsatisfied") {
                    std::string detail = "mate '" + st.id + "' in '" + abspath +
                                         "' is " + st.status;
                    if (!st.reason.empty()) detail += ": " + st.reason;
                    for (const auto& ref : st.dangling_refs) detail += " " + ref;
                    append_load_error(error, detail);
                }
            if (!ar.converged)
                append_load_error(error, "assembly '" + abspath +
                                            "' did not converge; retained placements are provisional");
            std::vector<TopoDS_Shape> bodies;
            for (const AsmBodyOut& body : ar.bodies) {
                // A descendant without a content identity (an unverified saved body, a
                // failed or changing load) leaves this solve without one too.
                if (body.mesh_key.empty()) identified = false;
                TopoDS_Shape world = placed_world_shape(body);
                TopExp_Explorer solids(world, TopAbs_SOLID);
                if (world.IsNull() || !solids.More()) {
                    append_load_error(error, "component '" + body.name + "' in '" + abspath +
                                                "' produced no solids");
                    if (world.IsNull()) continue;
                }
                appearances.push_back(body.appearance_regions);
                // A nested component is one body here: it keeps a material only when every
                // body inside it shares one.
                std::string key = body.body_material_keys.empty()
                                      ? std::string() : body.body_material_keys.front();
                for (const std::string& k : body.body_material_keys)
                    if (k != key) key.clear();
                material_keys.push_back(key);
                // A placement outside the rigid tolerance (a mirror, or a solved rotation a
                // rounding away from orthonormal) copies the shape: that copy is identified
                // by its source and the exact transform baked into it.
                std::string mesh_key = body.mesh_key;
                if (!mesh_key.empty() && world.TShape() != body.shape_local.TShape()) {
                    const gp_Trsf baked = placed_world_trsf(body) *
                                          body.shape_local.Location().Transformation();
                    mesh_key += "|transformed";
                    for (int r = 1; r <= 3; ++r)
                        for (int c = 1; c <= 4; ++c) {
                            char exact[40];
                            std::snprintf(exact, sizeof(exact), ":%a", baked.Value(r, c));
                            mesh_key += exact;
                        }
                }
                mesh_keys.push_back(std::move(mesh_key));
                bodies.push_back(std::move(world));
            }
            if (bodies.empty())
                throw OpError("import_failed", error.empty()
                                  ? "assembly '" + abspath + "' produced no solids" : error,
                              {{"path", abspath}});
            // Only a complete solve of identified, trusted descendants is persisted.
            if (persist && identified && error.empty() &&
                !(build_state.is_object() &&
                  build_state.value("cache_trust", std::string()) == "unverified"))
                asm_disk_cache::put("nested", cache_key,
                                    encode_nested_bodies(bodies, appearances, material_keys,
                                                         mesh_keys));
            return bodies;
        }
        auto resolve_appearances = [&](const std::vector<TopoDS_Shape>& bodies) {
            appearances.clear();
            appearances.reserve(bodies.size());
            material_keys.clear();
            uint32_t ordinal = 0;
            for (const auto& shape : bodies) {
                material_keys.push_back(doc_body_material_key(source_doc, ordinal + 1));
                TopTools_IndexedMapOfShape faces;
                TopExp::MapShapes(shape, TopAbs_FACE, faces);
                aicm::AppearanceRegion appearance;
                appearance.first_face = 1;
                appearance.face_count = static_cast<uint32_t>(faces.Extent());
                apply_doc_appearance(source_doc, ++ordinal, appearance.color,
                                     appearance.metallic, appearance.roughness);
                aicm::AicmBody styled;
                std::copy(appearance.color, appearance.color + 3, styled.color);
                styled.metallic = appearance.metallic;
                styled.roughness = appearance.roughness;
                apply_doc_face_appearances(source_doc, ordinal, shape, styled);
                if (styled.appearance_regions.empty()) appearances.push_back({appearance});
                else appearances.push_back(std::move(styled.appearance_regions));
            }
        };
        if (live && live->part) {
            if (live->unverified) build_state = {{"cache_trust", "unverified"}};
            for (const FeatureStatus& st : live->part->statuses)
                if (!st.ok)
                    append_load_error(error, "feature '" + st.id + "' in '" + abspath +
                                                "' failed to rebuild: " + st.error);
            if (!live->part->ok)
                throw OpError("import_failed", error.empty()
                                  ? "component '" + abspath + "' failed to rebuild" : error,
                              {{"path", abspath}, {"reason", "feature_failed"}});
            if (live->part->shapes.empty())
                throw OpError("import_failed", error.empty()
                                  ? "component '" + abspath + "' produced no bodies" : error,
                              {{"path", abspath}});
            owner_map = live->part->owner_map;
            resolve_appearances(live->part->shapes);
            return live->part->shapes;
        }
        // Solved-bodies fast path: a part saved after a fully-ok rebuild embeds its compiled
        // bodies as cache.brep (BREP + triangulation) with a `solved` flag in the cache.json
        // header. When the engine key + doc hash still match, those bodies ARE the exact
        // compile_document output — load them directly and skip the rebuild AND the re-mesh.
        // Any mismatch/corruption falls through to the full compile.
        const bool self_contained = external_import_paths(source_doc).empty();
        if (!live && self_contained) {
            const bool verified = stepplus_cache_verified(source_doc, loaded.extra, true);
            auto cj = loaded.extra.find("cache.json");
            auto cb = loaded.extra.find("cache.brep");
            if (cj != loaded.extra.end() && cb != loaded.extra.end() &&
                (verified || !native_policy::recomputing_cache)) {
                try {
                    json header = json::parse(cj->second);
                    if (stepplus_cache_engine_matches(header.value("engine", std::string())) &&
                        header.value("doc_hash", std::string()) ==
                            stepplus_doc_hash(source_doc) &&
                        header.value("solved", false)) {
                        std::vector<TopoDS_Shape> bodies = read_saved_bodies(cb->second, verified);
                        if (!bodies.empty()) {
                            if (header.contains("response") && header["response"].is_object())
                                owner_map = header["response"].value("owner_map", json::object());
                            build_state = {{"cache_trust", verified ? "verified" : "unverified"}};
                            resolve_appearances(bodies);
                            return bodies;
                        }
                    }
                } catch (...) { /* stale/corrupt cache -> full compile below */ }
            }
        }
        // A self-contained part compiles like a part session and saves the build into its
        // file (stepplus.md §17): the saved state was stale, and every later load would pay
        // this rebuild again. Legacy file-backed imports never serve from saved state.
        // A live or recovered revision (an unsaved edit of this part) reuses the file's saved
        // checkpoints for its unchanged feature prefix instead of re-running every feature.
        const auto seeded = !live || !self_contained ? nullptr
            : component_saved_checkpoints(abspath, source_doc, ::geom::DisplayQuality::Fine);
        CompileResult r = !live && self_contained
            ? compile_component_with_build_state(abspath, source_doc, stamp, build_state)
            : seeded ? compile_document(source_doc, env_from_doc(source_doc), seeded.get(),
                                        ::geom::DisplayQuality::Fine)
                     : compile_document(source_doc, env_from_doc(source_doc), nullptr,
                                        ::geom::DisplayQuality::Fine, false);
        for (const FeatureStatus& st : r.statuses)
            if (!st.ok)
                append_load_error(error, "feature '" + st.id + "' in '" + abspath +
                                            "' failed to rebuild: " + st.error);
        if (!r.ok)
            throw OpError("import_failed", error.empty()
                              ? "component '" + abspath + "' failed to rebuild" : error,
                          {{"path", abspath}, {"reason", "feature_failed"}});
        if (r.shapes.empty())
            throw OpError("import_failed", error.empty()
                              ? "component '" + abspath + "' produced no bodies" : error,
                          {{"path", abspath}});
        owner_map = r.owner_map;
        resolve_appearances(r.shapes);
        return r.shapes;
    }
    // bare neutral formats (step/iges/brep/stl/obj/ply/gltf/glb)
    std::string fmt = detect_format(abspath);
    std::vector<std::pair<std::string, TopoDS_Shape>> pairs = import_bodies(abspath, fmt);
    std::vector<TopoDS_Shape> bodies;
    for (auto& kv : pairs)
        if (!kv.second.IsNull()) bodies.push_back(kv.second);
    if (bodies.empty())
        throw OpError("import_failed", "component '" + abspath + "' produced no solid bodies",
                      {{"path", abspath}});
    material_keys.assign(bodies.size(), std::string());
    return bodies;
}

TopoDS_Shape compound_of(const std::vector<TopoDS_Shape>& bodies);  // defined below

// Build the stable local compound and its appearance-face identity map. Analytic
// descriptions are deferred until a mate selector needs them.
std::shared_ptr<LoadedComponent> describe_component(
    std::vector<TopoDS_Shape> bodies,
    const std::vector<std::vector<aicm::AppearanceRegion>>& appearances,
    std::vector<std::string> material_keys, std::vector<std::string> mesh_keys,
    std::string error, json build_state,
    json owner_map, std::shared_ptr<const json> source_document, std::string source_path,
    std::vector<std::shared_ptr<const void>> descendant_pins) {
    auto result = std::make_shared<LoadedComponent>();
    LoadedComponent& lc = *result;
    lc.bodies = std::move(bodies);
    lc.body_material_keys = std::move(material_keys);
    lc.body_material_keys.resize(lc.bodies.size());
    // Per-body meshing applies only to a true compound with every body identified.
    if (lc.bodies.size() > 1 && mesh_keys.size() == lc.bodies.size() &&
        std::none_of(mesh_keys.begin(), mesh_keys.end(),
                     [](const std::string& k) { return k.empty(); }))
        lc.body_mesh_keys = std::move(mesh_keys);
    lc.error = std::move(error);
    lc.build_state = std::move(build_state);
    lc.owner_map = std::move(owner_map);
    lc.source_document = std::move(source_document);
    lc.source_path = std::move(source_path);
    lc.descendant_pins = std::move(descendant_pins);
    lc.compound = compound_of(lc.bodies);
    // Use the tessellator's unique face map, not explorer counts: shared topology must
    // retain exactly the same IDs whether a component is styled, repeated or nested.
    TopTools_IndexedMapOfShape compound_faces;
    TopExp::MapShapes(lc.compound, TopAbs_FACE, compound_faces);
    uint32_t assigned_faces = 0;
    for (size_t bi = 0; bi < lc.bodies.size(); ++bi) {
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(lc.bodies[bi], TopAbs_FACE, faces);
        size_t region_index = 0;
        for (int fi = 1; fi <= faces.Extent(); ++fi) {
            const uint32_t compound_id =
                static_cast<uint32_t>(compound_faces.FindIndex(faces.FindKey(fi)));
            if (compound_id <= assigned_faces) continue;  // already-owned shared face
            aicm::AppearanceRegion appearance;
            if (bi < appearances.size()) {
                const auto& regions = appearances[bi];
                while (region_index < regions.size() &&
                       regions[region_index].first_face + regions[region_index].face_count <=
                           static_cast<uint32_t>(fi))
                    ++region_index;
                if (region_index < regions.size() &&
                    regions[region_index].first_face <= static_cast<uint32_t>(fi))
                    appearance = regions[region_index];
            }
            appearance.first_face = compound_id;
            appearance.face_count = 1;
            if (!lc.appearance_regions.empty()) {
                auto& previous = lc.appearance_regions.back();
                if (previous.first_face + previous.face_count == compound_id &&
                    std::equal(std::begin(previous.color), std::end(previous.color),
                               std::begin(appearance.color)) &&
                    previous.metallic == appearance.metallic &&
                    previous.roughness == appearance.roughness) {
                    ++previous.face_count;
                    assigned_faces = compound_id;
                    continue;
                }
            }
            lc.appearance_regions.push_back(appearance);
            assigned_faces = compound_id;
        }
    }
    // Surface, edges, curves and mesh of a typical face; a mesh file can hold far more in
    // one face, so its file size counts too.
    constexpr std::size_t kBytesPerFace = 16 * 1024;
    lc.bytes = static_cast<std::size_t>(compound_faces.Extent()) * kBytesPerFace;
    std::error_code ec;
    const auto file_bytes = std::filesystem::file_size(std::filesystem::u8path(lc.source_path), ec);
    if (!ec) lc.bytes += static_cast<std::size_t>(file_bytes);
    if (lc.source_document) lc.bytes += json_bytes(*lc.source_document);
    return result;
}

// The pick owner map uses unique topology IDs, while the mate describers enumerate
// with TopExp_Explorer. Join through the actual shape, never through ordinal order.
void attach_component_owners(const LoadedComponent& lc, const TopoDS_Shape& body,
                             std::size_t body_index, TopAbs_ShapeEnum type,
                             std::vector<TopoInfo>& infos) {
    if (!lc.owner_map.is_object()) return;
    TopTools_IndexedMapOfShape unique;
    TopExp::MapShapes(body, type, unique);
    const char* key = type == TopAbs_FACE ? "faces" : "edges";
    std::map<int, std::string> owners;
    for (auto it = lc.owner_map.begin(); it != lc.owner_map.end(); ++it) {
        const auto rows = it.value().find(key);
        if (rows == it.value().end() || !rows->is_array()) continue;
        for (const auto& row : *rows)
            if (row.is_array() && row.size() == 2 && row[0].is_number_integer() &&
                row[1].is_number_integer() && row[0].get<int>() == static_cast<int>(body_index + 1))
                owners[row[1].get<int>()] = it.key();
    }
    std::size_t i = 0;
    for (TopExp_Explorer ex(body, type); ex.More() && i < infos.size(); ex.Next(), ++i) {
        const auto found = owners.find(unique.FindIndex(ex.Current()));
        if (found != owners.end()) infos[i].owner = found->second;
    }
}
// Analytic face/edge/vertex descriptions are expensive and have no display use.
// Repeated components share this once-only work only when a mate actually needs it.
void ensure_component_topology(const LoadedComponent& lc, const std::string& kind) {
    // A face mate never needs edge/vertex descriptions. Keep each kind once-only
    // independently so later edits can request additional kinds without rebuilding.
    if (kind == "face") std::call_once(lc.faces_once, [&] {
        // call_once permits retry after an exception: discard partial descriptions.
        lc.faces.clear(); lc.face_shapes.clear();
        int index = 0;
        for (std::size_t bi = 0; bi < lc.bodies.size(); ++bi) {
            const auto& bo = lc.bodies[bi];
            auto faces = describe_faces(bo);
            attach_component_owners(lc, bo, bi, TopAbs_FACE, faces);
            for (auto& info : faces) { info.index = index; info.hint_index = index; ++index; }
            for (TopExp_Explorer ex(bo, TopAbs_FACE); ex.More(); ex.Next())
                lc.face_shapes.push_back(ex.Current());
            lc.faces.insert(lc.faces.end(), faces.begin(), faces.end());
        }
    });
    if (kind == "edge") std::call_once(lc.edges_once, [&] {
        lc.edges.clear(); lc.edge_shapes.clear();
        int index = 0;
        for (std::size_t bi = 0; bi < lc.bodies.size(); ++bi) {
            const auto& bo = lc.bodies[bi];
            auto edges = describe_edges(bo);
            attach_component_owners(lc, bo, bi, TopAbs_EDGE, edges);
            for (auto& info : edges) { info.index = index; info.hint_index = index; ++index; }
            for (TopExp_Explorer ex(bo, TopAbs_EDGE); ex.More(); ex.Next())
                lc.edge_shapes.push_back(ex.Current());
            lc.edges.insert(lc.edges.end(), edges.begin(), edges.end());
        }
    });
    if (kind == "vertex") std::call_once(lc.verts_once, [&] {
        lc.verts.clear(); lc.vertex_shapes.clear();
        int index = 0;
        for (const TopoDS_Shape& bo : lc.bodies) {
            auto verts = describe_vertices(bo);
            for (auto& info : verts) { info.index = index; info.hint_index = index; ++index; }
            for (TopExp_Explorer ex(bo, TopAbs_VERTEX); ex.More(); ex.Next())
                lc.vertex_shapes.push_back(ex.Current());
            lc.verts.insert(lc.verts.end(), verts.begin(), verts.end());
        }
    });
}

std::string component_file_stamp(long long mtime, unsigned long long bytes) {
    return std::to_string(mtime) + ":" + std::to_string(bytes);
}

std::string component_file_stamp(const std::string& abspath) {
    std::error_code ec;
    const auto file = std::filesystem::u8path(abspath);
    const auto time = std::filesystem::last_write_time(file, ec);
    // Explicit widths: file_time_type's rep and uintmax_t are `long long`/`unsigned long long`
    // on libc++ but not always the exact types std::to_string overloads on (ambiguous there).
    const long long mtime = ec ? 0 : static_cast<long long>(time.time_since_epoch().count());
    const auto bytes = std::filesystem::file_size(file, ec);
    return component_file_stamp(mtime, ec ? 0ULL : static_cast<unsigned long long>(bytes));
}

// Cache only the parsed source, never a traversal result: every fingerprint request
// still stats every descendant, so edits below an unchanged assembly invalidate it.
struct ComponentDocument {
    std::string stamp;
    std::shared_ptr<const json> doc;
    std::uint64_t last_used;
    std::size_t bytes;
};
std::map<std::string, ComponentDocument> g_component_documents;  // g_cache_mtx

// Caller holds g_cache_mtx.
void trim_component_documents(std::size_t budget) {
    for (;;) {
        std::size_t idle_bytes = 0;
        auto oldest = g_component_documents.end();
        for (auto it = g_component_documents.begin(); it != g_component_documents.end(); ++it) {
            // A live loaded component uses this parsed source for identity
            // and topology. Keep it warm while that component is pinned.
            if (it->second.doc.use_count() != 1) continue;
            idle_bytes += it->second.bytes;
            if (oldest == g_component_documents.end() ||
                it->second.last_used < oldest->second.last_used)
                oldest = it;
        }
        if (oldest == g_component_documents.end() ||
            (g_component_documents.size() <= kComponentCacheLimit && idle_bytes <= budget))
            return;
        g_component_documents.erase(oldest);
    }
}

// `stamp` is the file's current component_file_stamp.
std::shared_ptr<const json> component_document(const std::string& path, const std::string& stamp) {
    auto& cache = g_component_documents;
    static std::uint64_t clock = 0;  // protected by g_cache_mtx
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.stamp == stamp) {
            it->second.last_used = ++clock;
            return it->second.doc;
        }
    }
    auto doc = std::make_shared<const json>(stepplus_read_document(path));
    const std::size_t bytes = json_bytes(*doc);
    if (component_file_stamp(path) == stamp) {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        cache[path] = {stamp, doc, ++clock, bytes};  // replaces the superseded stamp
        trim_component_documents(idle_component_cache_budget());
    }
    return doc;
}

std::shared_ptr<const json> component_document(const std::string& path) {
    return component_document(path, component_file_stamp(path));
}

// stepplus_doc_hash of a component's document, memoized per file stamp: fingerprints
// carry it so a rewrite that keeps the document (a build-state refresh) still matches.
// `stamp` is the one component_document read `doc` under.
std::string component_document_hash(const std::string& path, const json& doc, const std::string& stamp) {
    struct Entry { std::string stamp, hash; std::uint64_t last_used; };
    static std::map<std::string, Entry> cache;  // protected by g_cache_mtx
    static std::uint64_t clock = 0;             // protected by g_cache_mtx
    // Entries are a few hundred bytes. Every fingerprint pass visits all components in
    // turn, so a limit below one assembly's file count would rehash documents each pass.
    constexpr std::size_t kHashLimit = 8192;
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.stamp == stamp) {
            it->second.last_used = ++clock;
            return it->second.hash;
        }
    }
    std::string hash = stepplus_doc_hash(doc);
    if (component_file_stamp(path) == stamp) {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        cache[path] = {stamp, hash, ++clock};
        if (cache.size() > kHashLimit)
            cache.erase(std::min_element(cache.begin(), cache.end(),
                [](const auto& a, const auto& b) {
                    return a.second.last_used < b.second.last_used;
                }));
    }
    return hash;
}

// An unchanged document hash permits geometry reuse, but cannot prove that a
// rewritten cache header/BREP/provenance is still usable. Only inspect versions
// changed since a load (or first observed through a live snapshot); memoize the
// verdict per stamp and never hold g_cache_mtx across archive I/O.
std::string invalid_component_cache_stamp(const std::string& path, const std::string& doc_hash) {
    const std::string stamp = component_file_stamp(path);
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        auto it = g_component_disk_states.find(path);
        if (it == g_component_disk_states.end() || it->second.loaded_stamp == stamp) return {};
        if (it->second.checked_stamp == stamp && it->second.checked_doc_hash == doc_hash)
            return it->second.checked_valid ? std::string() : stamp;
    }
    bool valid = false;
    try {
        const StepPlusDoc loaded = stepplus_open_component(path);
        const bool same_doc = stepplus_doc_hash(loaded.doc) == doc_hash;
        // Nested assemblies never consume their own cached BREP: their live/disk
        // document and all descendants are compiled recursively.
        if (same_doc && loaded.doc.value("schema", std::string()) == "aicad.asm/1") {
            valid = true;
        } else if (same_doc && loaded.extra.count("cache.brep")) {
            const auto header = loaded.extra.find("cache.json");
            if (header != loaded.extra.end()) {
                const json cache = json::parse(header->second);
                valid = stepplus_cache_engine_matches(cache.value("engine", std::string())) &&
                        cache.value("doc_hash", std::string()) == doc_hash &&
                        cache.value("solved", false) &&
                        stepplus_cache_verified(loaded.doc, loaded.extra, true);
            }
        }
    } catch (...) {
        // A changed unreadable or untrusted build state must take the normal load path.
    }
    const std::string after = component_file_stamp(path);
    if (after != stamp) return after;
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        auto it = g_component_disk_states.find(path);
        if (it != g_component_disk_states.end()) {
            it->second.checked_stamp = stamp;
            it->second.checked_doc_hash = doc_hash;
            it->second.checked_valid = valid;
            if (valid) it->second.loaded_stamp = stamp;
        }
    }
    return valid ? std::string() : stamp;
}

void note_component_load(const std::string& path, const std::string& disk_stamp,
                         bool live, bool unverified) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    auto it = g_component_disk_states.try_emplace(path).first;
    if (!live) {
        // An unverified read cannot certify that an older cached body for the
        // same authored document represents this disk version.
        it->second.loaded_stamp = unverified ? std::string() : disk_stamp;
        it->second.checked_stamp.clear();
        it->second.checked_doc_hash.clear();
        it->second.checked_valid = false;
    }
    // A live or unverified load has no trusted disk stamp. The next disk-only
    // consumer validates its saved state before reusing an older geometry.
}

// `stamp_bound` (optional) is set when the key names the exact disk version whose saved
// build state failed verification (":invalid-cache:<stamp>").
std::string component_cache_key(
    const std::string& abspath, const std::shared_ptr<const AssemblyLiveSource>& live,
    bool* stamp_bound = nullptr) {
    const std::string low = lower(abspath);
    std::string key = abspath;
    if (native_policy::recomputing_cache) key += ":verified-rebuild";
    if (ends_with(low, ".step+") || ends_with(low, ".stepplus")) {
        const std::string doc_stamp = live ? std::string() : component_file_stamp(abspath);
        const auto doc = live ? live->document : component_document(abspath, doc_stamp);
        const std::string doc_hash = live ? live->doc_hash : component_document_hash(abspath, *doc, doc_stamp);
        key += ":doc:" + doc_hash;
        if (live && live->unverified && live->part) key += ":unverified-live";
        const bool is_assembly = doc->value("schema", std::string()) == "aicad.asm/1";
        if (!live && !is_assembly) {
            const std::string invalid = invalid_component_cache_stamp(abspath, doc_hash);
            if (!invalid.empty()) {
                key += ":invalid-cache:" + invalid;
                if (stamp_bound) *stamp_bound = true;
            }
        }
        if (is_assembly ||
            !external_import_paths(*doc).empty()) {
            json sources = asm_live_component_fingerprints(
                *doc, native_policy::path_utf8(std::filesystem::u8path(abspath).parent_path()));
            // A native document's hash is its identity across a save/build-state
            // rewrite. Keep non-native file stamps and all descendant identities.
            // Repeated rows (instances of one file with one document hash) share
            // one verdict within this key.
            std::map<std::pair<std::string, std::string>, std::string> invalid_stamps;
            for (auto& row : sources) {
                row.erase("live_unsaved");
                if (row.contains("doc_hash")) {
                    const auto full = (std::filesystem::u8path(abspath).parent_path() /
                        std::filesystem::u8path(row.at("path").get<std::string>())).lexically_normal();
                    const auto child_path = native_policy::path_utf8(std::filesystem::absolute(full));
                    auto [verdict, fresh] = invalid_stamps.try_emplace(
                        std::make_pair(child_path, row.at("doc_hash").dump()));
                    if (fresh) {
                        try {
                            const std::string child_hash = row.at("doc_hash").get<std::string>();
                            const std::string canonical = canonical_component_path(child_path);
                            const auto child_live = native_policy::recomputing_cache
                                                        ? nullptr : current_assembly_source(canonical);
                            if (!child_live)
                                verdict->second = invalid_component_cache_stamp(child_path, child_hash);
                        } catch (...) {
                            verdict->second = component_file_stamp(child_path);
                        }
                    }
                    if (!verdict->second.empty()) row["invalid_cache_stamp"] = verdict->second;
                    row.erase("size");
                    row.erase("mtime");
                }
            }
            key += ":" + sources.dump();
        }
    } else {
        key += ":" + component_file_stamp(abspath);
    }
    return key;
}

std::shared_ptr<const LoadedComponent> load_component(const std::string& path,
                                                     const std::string& base_dir) {
    // A relative desktop source needs a document/project base. In a rooted cell
    // the configured workspace supplies that base without consulting process cwd.
    const bool rooted = native_policy::rooted();
    if (std::filesystem::u8path(path).is_relative() && base_dir.empty() && !rooted)
        throw OpError("component_source_unresolved",
                      "component source '" + path + "' is a relative path. The assembly has "
                      "no file and no project folder to resolve it. Give an absolute path, "
                      "or save the assembly first.",
                      {{"path", path}, {"reason", "no base folder"}});
    // Preserve the caller's directory when resolving a symlinked assembly's
    // relative children. Canonical identity is only for cycle detection.
    const std::string resolved = resolve_source_path(path, base_dir);
    if (!rooted && chudware::util::networkRefRefused(resolved, std::filesystem::u8path(base_dir)))
        throw OpError("component_source_refused", chudware::util::networkRefMessage(path),
                      {{"path", path}, {"reason", "network path"}});
    const std::string abspath = absolute_source_path(path, base_dir);
    const std::string canonical = canonical_component_path(abspath);
    const auto live = native_policy::recomputing_cache ? nullptr : current_assembly_source(canonical);
    if (!live && !std::filesystem::exists(std::filesystem::u8path(abspath))) {
        std::string message = "component source file does not exist: " + abspath + ".";
        if (std::filesystem::u8path(path).is_relative())
            message += " The stored path '" + path + "' is relative to the base folder '" +
                       base_dir + "'.";
        message += " Give the absolute path of an existing file.";
        throw OpError("component_source_missing", message,
                      {{"path", path}, {"resolved", abspath},
                       {"base", base_dir.empty() ? json(nullptr) : json(base_dir)}});
    }
    if (std::find(loading_paths.begin(), loading_paths.end(), canonical) != loading_paths.end())
        throw OpError("import_failed", "cyclic component reference: " + canonical,
                      {{"path", canonical}});
    const std::string key = component_cache_key(abspath, live);
    std::shared_future<std::shared_ptr<const LoadedComponent>> fut;
    std::shared_ptr<std::promise<std::shared_ptr<const LoadedComponent>>> mine;
    std::uint64_t mine_age = 0;
    {
        std::lock_guard<std::mutex> lk(g_cache_mtx);
        auto it = g_load_cache.find(key);
        if (it != g_load_cache.end()) {
            fut = it->second.body;
            it->second.last_used = ++g_load_cache_clock;
        } else {
            mine = std::make_shared<std::promise<std::shared_ptr<const LoadedComponent>>>();
            fut = mine->get_future().share();
            mine_age = ++g_load_cache_clock;
            g_load_cache.emplace(key, LoadCacheEntry{abspath, fut, mine_age, mine_age});
            trim_load_cache(abspath);
        }
    }
    auto load = [&] {
        std::vector<std::vector<aicm::AppearanceRegion>> appearances;
        std::vector<std::string> material_keys, mesh_keys;
        bool identified = true;
        std::string error;
        json build_state;
        json owner_map;
        std::vector<std::shared_ptr<const void>> descendant_pins;
        const std::string low = lower(abspath);
        const bool native = ends_with(low, ".step+") || ends_with(low, ".stepplus");
        const std::string disk_stamp = native && !live ? component_file_stamp(abspath) : std::string();
        const auto source_document = native ? (live ? live->document : component_document(abspath))
                                            : std::shared_ptr<const json>{};
        auto bodies = load_bodies(abspath, key, appearances, material_keys, mesh_keys,
                                  identified, error, build_state, owner_map, live,
                                  descendant_pins);
        if (native) {
            const bool unverified = build_state.is_object() &&
                build_state.value("cache_trust", std::string()) == "unverified";
            note_component_load(abspath, disk_stamp, bool(live), unverified);
        }
        auto lc = describe_component(std::move(bodies), appearances, std::move(material_keys),
                                     std::move(mesh_keys), std::move(error),
                                     std::move(build_state), std::move(owner_map), source_document, abspath, std::move(descendant_pins));
        const bool unverified = lc->build_state.is_object() &&
            lc->build_state.value("cache_trust", std::string()) == "unverified";
        if (identified && lc->error.empty() && !unverified) lc->content_key = key;
        return lc;
    };
    // A→B and B→A can be owned by different prefetch workers. An unfinished
    // recursive hit must load locally (the path stack reports the eventual cycle),
    // not wait. Finished values, including leaf parts, are safe to share everywhere.
    if (!mine && !loading_paths.empty() &&
        fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return load();
    if (mine) {
        try {
            auto lc = load();
            const auto current = native_policy::recomputing_cache
                                     ? nullptr : current_assembly_source(canonical);
            // Unverified bodies may be displayed immediately, but cannot survive a
            // verification rebuild in the shared cache: a corrected cache.brep can
            // retain the same authored document hash and would otherwise keep the
            // old body (or a nested assembly containing it) alive under this key.
            // A key bound to the failing file version is the exception: the repairing
            // write-back gives the file a new stamp, so a new key. Until then every
            // assembly rebuild would reread this part, and re-mesh its new topology.
            const bool unverified = lc->build_state.is_object() &&
                lc->build_state.value("cache_trust", std::string()) == "unverified";
            bool stamp_bound = false;
            // A part's failed features are kept too, see retry_failed_components.
            const bool failed_part = !live && lc->source_document &&
                lc->source_document->value("schema", std::string()) == "aicad.part/1";
            const bool cacheable = (lc->error.empty() || failed_part) &&
                                   component_cache_key(abspath, current, &stamp_bound) == key &&
                                   (!unverified || stamp_bound);
            // The source moved on during the load: these bodies have no settled identity.
            if (!cacheable) lc->content_key.clear();
            mine->set_value(lc);
            std::lock_guard<std::mutex> lk(g_cache_mtx);
            if (!cacheable) {
                auto it = g_load_cache.find(key);
                if (it != g_load_cache.end() && it->second.inserted_at == mine_age)
                    g_load_cache.erase(it);
            }
            trim_load_cache(abspath);
        } catch (...) {
            // See retry_failed_components.
            bool failed_part = false;
            try { throw; }
            catch (const OpError& failure) {
                failed_part = !live && failure.detail.is_object() &&
                    failure.detail.value("reason", std::string()) == "feature_failed";
            } catch (...) {}
            mine->set_exception(std::current_exception());
            std::lock_guard<std::mutex> lk(g_cache_mtx);
            auto it = g_load_cache.find(key);
            if (!failed_part && it != g_load_cache.end() && it->second.inserted_at == mine_age)
                g_load_cache.erase(it);
            trim_load_cache(abspath);
        }
    }
    return fut.get();
}

}  // namespace

void trim_component_caches(std::size_t budget) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    trim_idle_loads(budget);
    trim_component_documents(budget);
}

void retry_failed_components() {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    for (auto it = g_load_cache.begin(); it != g_load_cache.end();) {
        const auto& body = it->second.body;
        bool failed = false;
        if (body.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try { failed = !body.get()->error.empty(); }
            catch (...) { failed = true; }
        }
        it = failed ? g_load_cache.erase(it) : std::next(it);
    }
}

namespace {

// ---------------------------------------------------------------- mate-ref geometry
double bbox_diag(const std::vector<TopoDS_Shape>& bodies) {
    if (bodies.empty()) return 100.0;
    Bnd_Box box;
    for (const TopoDS_Shape& b : bodies) BRepBndLib::Add(b, box);
    if (box.IsVoid()) return 100.0;
    double xmin, ymin, zmin, xmax, ymax, zmax;
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
    double d = std::sqrt((xmax - xmin) * (xmax - xmin) + (ymax - ymin) * (ymax - ymin) +
                         (zmax - zmin) * (zmax - zmin));
    return std::max(d, 1e-3);
}

// Portable typed JSON signature shared with the MCP mate author. Stream the
// canonical bytes instead of copying an entire feature history per selector.
void mate_digest_u64(chudware::util::Sha256& hash, std::uint64_t value) {
    std::uint8_t bytes[8];
    for (int i = 0; i < 8; ++i) bytes[i] = static_cast<std::uint8_t>(value >> (56 - 8 * i));
    hash.update(bytes, sizeof(bytes));
}

void mate_digest_tag(chudware::util::Sha256& hash, char tag) {
    hash.update(reinterpret_cast<const std::uint8_t*>(&tag), 1);
}

void mate_digest_string(chudware::util::Sha256& hash, const std::string& value) {
    mate_digest_tag(hash, 's');
    mate_digest_u64(hash, value.size());
    hash.update(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

void mate_digest_value(chudware::util::Sha256& hash, const json& value) {
    if (value.is_null()) { mate_digest_tag(hash, 'n'); return; }
    if (value.is_boolean()) { mate_digest_tag(hash, value.get<bool>() ? 't' : 'f'); return; }
    if (value.is_string()) { mate_digest_string(hash, value.get_ref<const std::string&>()); return; }
    if (value.is_number_unsigned()) {
        mate_digest_tag(hash, 'i');
        mate_digest_u64(hash, value.get<std::uint64_t>());
        return;
    }
    if (value.is_number_integer()) {
        mate_digest_tag(hash, 'i');
        mate_digest_u64(hash, static_cast<std::uint64_t>(value.get<std::int64_t>()));
        return;
    }
    if (value.is_number_float()) {
        mate_digest_tag(hash, 'd');
        const double number = value.get<double>();
        std::uint64_t bits;
        std::memcpy(&bits, &number, sizeof(bits));
        mate_digest_u64(hash, bits);
        return;
    }
    if (value.is_array()) {
        mate_digest_tag(hash, 'a');
        mate_digest_u64(hash, value.size());
        for (const auto& item : value) mate_digest_value(hash, item);
        return;
    }
    mate_digest_tag(hash, 'o');
    mate_digest_u64(hash, value.size());
    for (auto it = value.begin(); it != value.end(); ++it) {
        mate_digest_string(hash, it.key());
        mate_digest_value(hash, it.value());
    }
}

std::string mate_signature(const json& value) {
    chudware::util::Sha256 hash;
    mate_digest_value(hash, value);
    return hash.finish_hex();
}

std::string mate_context_signature(const json& doc) {
    chudware::util::Sha256 hash;
    mate_digest_tag(hash, 'o');
    mate_digest_u64(hash, doc.size() - doc.count("id") - doc.count("features"));
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        if (it.key() == "id" || it.key() == "features") continue;
        mate_digest_string(hash, it.key());
        mate_digest_value(hash, it.value());
    }
    return hash.finish_hex();
}

bool mate_source_provenance(const json& selector, const LoadedComponent& lc) {
    const auto state = selector.find("_mate_source_state");
    // Older files have only the unchanged-fingerprint check below.
    if (state == selector.end()) return true;
    if (!state->is_object() || !lc.source_document ||
        lc.source_document->value("schema", std::string()) != "aicad.part/1" ||
        !state->contains("context") || !(*state)["context"].is_string() ||
        !state->contains("features") || !(*state)["features"].is_array() ||
        !lc.source_document->contains("features") ||
        !(*lc.source_document)["features"].is_array()) return false;
    std::call_once(lc.source_signature_once, [&] {
        lc.source_context_hash = mate_context_signature(*lc.source_document);
        for (const auto& feature : (*lc.source_document)["features"])
            lc.source_feature_hashes.push_back(mate_signature(feature));
    });
    const json& prior = (*state)["features"];
    const json& current = lc.source_document->at("features");
    if (lc.source_context_hash != (*state)["context"].get<std::string>() ||
        !current.is_array() || prior.size() > lc.source_feature_hashes.size()) return false;
    for (std::size_t i = 0; i < prior.size(); ++i)
        if (!prior[i].is_string() || prior[i].get<std::string>() != lc.source_feature_hashes[i])
            return false;
    // Only appended independent primitive bodies can be proven not to modify
    // the old feature history. Anything else requires explicit re-selection.
    for (std::size_t i = prior.size(); i < current.size(); ++i) {
        const json& feature = current[i];
        if (!feature.is_object()) return false;
        const auto params = feature.find("params");
        if (params == feature.end() || !params->is_object() ||
            params->value("mode", std::string()) != "new") return false;
        const std::string type = feature.value("type", std::string());
        if (type != "box" && type != "cylinder" && type != "sphere" &&
            type != "cone" && type != "torus") return false;
    }
    return true;
}

// A scored nearest face is not topology provenance. For mates accept only a
// unique unchanged fingerprint, additionally requiring the feature owner when
// both snapshots have one. Changed/split faces are candidates, not remaps.
std::optional<int> unchanged_mate_ref(const json& selector,
                                      const std::vector<TopoInfo>& infos,
                                      const std::vector<TopoDS_Shape>& shapes,
                                      std::string* failure = nullptr) {
    if (!selector.contains("centroid") || !selector["centroid"].is_array() ||
        selector["centroid"].size() != 3) {
        if (failure) *failure = "stored fingerprint has no three-coordinate centroid";
        return std::nullopt;
    }
    const auto& c = selector["centroid"];
    if (!c[0].is_number() || !c[1].is_number() || !c[2].is_number()) {
        if (failure) *failure = "stored fingerprint centroid contains a non-numeric coordinate";
        return std::nullopt;
    }
    const Eigen::Vector3d centroid(c[0].get<double>(), c[1].get<double>(), c[2].get<double>());
    const auto same_direction = [&](const char* key, const std::optional<Eigen::Vector3d>& dir,
                                    bool signed_direction) {
        const auto it = selector.find(key);
        if (it == selector.end() || it->is_null()) return true;
        if (!dir || !it->is_array() || it->size() != 3 ||
            !(*it)[0].is_number() || !(*it)[1].is_number() || !(*it)[2].is_number())
            return false;
        Eigen::Vector3d v((*it)[0].get<double>(), (*it)[1].get<double>(), (*it)[2].get<double>());
        if (v.norm() < 1e-12 || dir->norm() < 1e-12) return false;
        const double dot = v.normalized().dot(dir->normalized());
        return (signed_direction ? dot : std::abs(dot)) > 1.0 - 1e-8;
    };
    std::optional<int> match;
    int best_stage = -1;
    bool best_same_sid = false;
    auto rejected = [&](const TopoInfo& info, int stage, const char* check) {
        if (!failure) return;
        const auto sid = selector.find("sid");
        const bool same_sid = sid != selector.end() && sid->is_string() &&
                              make_selector(info)["sid"] == *sid;
        if (best_stage < 0 || (same_sid && !best_same_sid) ||
            (same_sid == best_same_sid && stage > best_stage)) {
            best_stage = stage;
            best_same_sid = same_sid;
            *failure = std::string(same_sid ? "candidate with stored SID failed " :
                                             "fingerprint candidate failed ") + check;
        }
    };
    for (std::size_t i = 0; i < infos.size(); ++i) {
        const TopoInfo& info = infos[i];
        // Nearly every subshape fails here. A caller that asks why gets the checks in order.
        if (!failure && (info.centroid - centroid).norm() > 2e-5) continue;
        if (selector.contains("surf") && selector["surf"].is_string() &&
            (!info.surf || *info.surf != selector["surf"].get<std::string>())) {
            rejected(info, 0, "surface type"); continue;
        }
        if (selector.contains("owner_feature") && selector["owner_feature"].is_string() &&
            info.owner && *info.owner != selector["owner_feature"].get<std::string>()) {
            rejected(info, 1, "owner feature"); continue;
        }
        if ((info.centroid - centroid).norm() > 2e-5) {
            rejected(info, 2, "centroid"); continue;
        }
        if (selector.contains("area_or_len") && selector["area_or_len"].is_number()) {
            const double saved = selector["area_or_len"].get<double>();
            if (!info.measure || std::abs(saved - *info.measure) > 2e-6 + 1e-9 * std::abs(saved)) {
                rejected(info, 3, "area or length"); continue;
            }
        }
        if (selector.contains("radius") && selector["radius"].is_number() &&
            (!info.radius || std::abs(selector["radius"].get<double>() - *info.radius) > 2e-6)) {
            rejected(info, 4, "radius"); continue;
        }
        if (!same_direction("axis", info.axis, false)) {
            rejected(info, 5, "axis"); continue;
        }
        if (!same_direction("normal", info.rep_dir, true)) {
            rejected(info, 6, "normal"); continue;
        }
        if (match) {
            // Edges and vertices can be visited once per incident face.
            if (i < shapes.size() && static_cast<std::size_t>(*match) < shapes.size() &&
                shapes[i].IsSame(shapes[*match])) continue;
            if (failure) *failure = "fingerprint matches multiple distinct subshapes";
            return std::nullopt;
        }
        match = static_cast<int>(i);
    }
    if (!match && failure && best_stage < 0) *failure = "component has no candidate subshapes";
    return match;
}

// When a source history changed, a complete, exactly matching serialized
// geometry fingerprint plus the same SID is sufficient correspondence. Owner
// and enumeration hints are deliberately excluded: either can change on a
// rebuild without changing the referenced subshape.
std::optional<int> same_sid_mate_ref(const json& selector,
                                     const std::vector<TopoInfo>& infos,
                                     const std::vector<TopoDS_Shape>& shapes,
                                     std::string& failure) {
    const auto sid = selector.find("sid");
    if (sid == selector.end() || !sid->is_string() || sid->get_ref<const std::string&>().empty()) {
        failure = "stored selector has no SID for the unchanged-geometry check";
        return std::nullopt;
    }
    static constexpr const char* fields[] = {
        "kind", "surf", "centroid", "axis", "area_or_len", "normal",
        "concavity", "radius", "axis_point"
    };
    static constexpr const char* torus_fields[] = {
        "major_radius", "minor_radius", "torus_axis", "torus_center"
    };
    for (const char* field : fields) {
        if (!selector.contains(field)) {
            failure = std::string("stored geometric fingerprint is missing '") + field + "'";
            return std::nullopt;
        }
    }
    const auto& c = selector["centroid"];
    if (!c.is_array() || c.size() != 3 || !c[0].is_number() ||
        !c[1].is_number() || !c[2].is_number()) {
        failure = "stored geometric fingerprint has an invalid 'centroid'";
        return std::nullopt;
    }
    const Eigen::Vector3d centroid(c[0].get<double>(), c[1].get<double>(), c[2].get<double>());
    auto mismatch = [&](const json& current) -> const char* {
        for (const char* field : fields)
            if (!current.contains(field) || current[field] != selector[field]) return field;
        for (const char* field : torus_fields)
            if (selector.contains(field) != current.contains(field) ||
                (selector.contains(field) && selector[field] != current[field])) return field;
        return nullptr;
    };
    std::optional<int> match;
    for (std::size_t i = 0; i < infos.size(); ++i) {
        // make_selector rounds each centroid coordinate to 1e-6.
        if ((infos[i].centroid - centroid).norm() > 2e-6) continue;
        const json current = make_selector(infos[i]);
        if (current["sid"] != *sid || mismatch(current)) continue;
        if (match) {
            if (i < shapes.size() && static_cast<std::size_t>(*match) < shapes.size() &&
                shapes[i].IsSame(shapes[*match])) continue;
            failure = "the SID and geometric fingerprint match multiple distinct subshapes";
            return std::nullopt;
        }
        match = static_cast<int>(i);
    }
    if (match) return match;

    // Diagnose the actual stored SID, even if its centroid failed the fast
    // prefilter. This is only needed on the unresolved path.
    for (const TopoInfo& info : infos) {
        const json current = make_selector(info);
        if (current["sid"] != *sid) continue;
        if (const char* field = mismatch(current)) {
            failure = std::string("SID matches, but geometric fingerprint '") + field + "' differs";
            return std::nullopt;
        }
    }
    failure = "no current subshape has the stored SID '" + sid->get<std::string>() + "'";
    return std::nullopt;
}

// The largest relative area change a same-SID planar or cylindrical face may show
// and still be accepted as the referenced face. A blend or chamfer on an adjacent
// edge trims the face boundary by a few percent; anything larger needs review.
constexpr double kMateDriftFraction = 0.10;

// A same-SID face whose fingerprint drifted. The SID hashes only the 0.1 mm centroid
// bin, surface type, radius and bore/boss sense, so on its own it does not prove
// correspondence. Accept the drift only when that SID names exactly one distinct
// current face, the geometry the mate reads from it is unchanged (the plane, or the
// cylinder axis line and radius), and its area moved by at most kMateDriftFraction.
// A same-SID face that fails these tests sets `review`; it is never remapped.
// Anything else (a missing or shared SID, edges, other surfaces) returns nullopt
// with `review` empty and keeps the exact rules above.
std::optional<int> drifted_sid_mate_ref(const json& selector,
                                        const std::vector<TopoInfo>& infos,
                                        const std::vector<TopoDS_Shape>& shapes,
                                        std::string& review, json& drift) {
    const auto sid = selector.find("sid");
    if (selector.value("kind", std::string()) != "face" || sid == selector.end() ||
        !sid->is_string() || sid->get_ref<const std::string&>().empty())
        return std::nullopt;
    std::optional<int> match;
    for (std::size_t i = 0; i < infos.size(); ++i) {
        if (selector_sid(infos[i]) != sid->get_ref<const std::string&>()) continue;
        if (match) {
            if (i < shapes.size() && static_cast<std::size_t>(*match) < shapes.size() &&
                shapes[i].IsSame(shapes[*match])) continue;
            return std::nullopt;
        }
        match = static_cast<int>(i);
    }
    if (!match) return std::nullopt;
    const TopoInfo& info = infos[*match];
    const std::string surf = info.surf.value_or(std::string());
    if ((surf != "plane" && surf != "cylinder") ||
        selector.value("surf", std::string()) != surf || !info.measure)
        return std::nullopt;
    auto stored_vec = [&](const char* key) -> std::optional<Eigen::Vector3d> {
        const auto it = selector.find(key);
        if (it == selector.end() || !it->is_array() || it->size() != 3 ||
            !(*it)[0].is_number() || !(*it)[1].is_number() || !(*it)[2].is_number())
            return std::nullopt;
        return Eigen::Vector3d((*it)[0].get<double>(), (*it)[1].get<double>(),
                               (*it)[2].get<double>());
    };
    const auto centroid = stored_vec("centroid");
    const auto saved = selector.find("area_or_len");
    if (!centroid || saved == selector.end() || !saved->is_number()) return std::nullopt;
    const std::string label = "SID '" + sid->get<std::string>() + "' still names one " + surf +
                              " face, but its ";
    // Stored vectors are rounded to 1e-6 per coordinate.
    constexpr double kPosTol = 2e-6;
    auto same_dir = [](const Eigen::Vector3d& a, const Eigen::Vector3d& b, bool signed_dir) {
        if (a.norm() < 1e-12 || b.norm() < 1e-12) return false;
        const double dot = a.normalized().dot(b.normalized());
        return (signed_dir ? dot : std::abs(dot)) > 1.0 - 1e-8;
    };
    if (surf == "plane") {
        const auto normal = stored_vec("normal");
        if (!normal || !info.rep_dir) return std::nullopt;
        if (!same_dir(*normal, *info.rep_dir, true)) {
            review = label + "normal turned";
            return std::nullopt;
        }
        const double offset = normal->normalized().dot(info.centroid - *centroid);
        if (std::abs(offset) > kPosTol) {
            review = label + "plane moved " + std::to_string(offset) + " mm along its normal";
            return std::nullopt;
        }
    } else {
        const auto axis = stored_vec("axis");
        const auto point = stored_vec("axis_point");
        const auto radius = selector.find("radius");
        if (!axis || !point || radius == selector.end() || !radius->is_number() ||
            !info.axis || !info.axis_point || !info.radius) return std::nullopt;
        if (std::abs(radius->get<double>() - *info.radius) > kPosTol) {
            review = label + "radius changed " + std::to_string(radius->get<double>()) +
                     " -> " + std::to_string(*info.radius) + " mm";
            return std::nullopt;
        }
        const Eigen::Vector3d d = axis->normalized();
        const Eigen::Vector3d off = *info.axis_point - *point;
        if (!same_dir(*axis, *info.axis, false) || (off - d * off.dot(d)).norm() > kPosTol) {
            review = label + "axis line moved";
            return std::nullopt;
        }
    }
    const double before = saved->get<double>();
    const double now = *info.measure;
    const double relative = std::abs(now - before) / std::max(std::abs(before), 1e-9);
    if (relative > kMateDriftFraction) {
        char text[160];
        std::snprintf(text, sizeof(text), "area changed %.6g -> %.6g mm2 (%+.1f%%), more than "
                      "the %.0f%% a nearby blend or chamfer explains", before, now,
                      100.0 * (now - before) / std::max(std::abs(before), 1e-9),
                      100.0 * kMateDriftFraction);
        review = label + text;
        return std::nullopt;
    }
    drift = {{"sid", *sid}, {"surf", surf},
             {"area_or_len", {{"stored", before}, {"current", now}}},
             {"relative_change", relative},
             {"centroid_shift_mm", (info.centroid - *centroid).norm()}};
    return match;
}

// `selector` with its geometric fingerprint replaced by the current face's, so the
// next resolve matches it exactly. The source-history signature is renewed with it.
json refreshed_mate_selector(const json& selector, const TopoInfo& info,
                             const LoadedComponent& lc) {
    json out = selector;
    json current = make_selector(info);
    for (auto it = current.begin(); it != current.end(); ++it) {
        if (it.key() == "owner_feature" && it->is_null()) continue;
        out[it.key()] = it.value();
    }
    for (const char* key : {"major_radius", "minor_radius", "torus_axis", "torus_center"})
        if (!current.contains(key)) out.erase(key);
    if (out.contains("_mate_source_state")) {
        const json* source = lc.source_document.get();
        if (source && source->value("schema", std::string()) == "aicad.part/1" &&
            source->contains("features") && (*source)["features"].is_array()) {
            json features = json::array();
            for (const auto& feature : (*source)["features"])
                features.push_back(mate_signature(feature));
            out["_mate_source_state"] = {{"context", mate_context_signature(*source)},
                                         {"features", std::move(features)}};
        } else {
            out.erase("_mate_source_state");
        }
    }
    return out;
}

// An incremental rebuild may retain the very same OCCT subshape even when an
// unrelated earlier feature changed. Compare against the verified prior source
// snapshot rather than inferring identity from a nearest geometric score.
bool mate_preserved_subshape(const json& selector, const LoadedComponent& lc,
                             const TopoDS_Shape& current) {
    using Future = std::shared_future<std::shared_ptr<const LoadedComponent>>;
    std::vector<Future> prior;
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        for (const auto& entry : g_load_cache)
            if (entry.second.path == lc.source_path &&
                entry.second.body.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                prior.push_back(entry.second.body);
    }
    const std::string kind = selector.value("kind", std::string());
    for (const auto& future : prior) {
        std::shared_ptr<const LoadedComponent> old;
        try { old = future.get(); } catch (...) { continue; }
        if (!old || old.get() == &lc || !mate_source_provenance(selector, *old)) continue;
        ensure_component_topology(*old, kind);
        const auto* infos = kind == "face" ? &old->faces
            : kind == "edge" ? &old->edges : kind == "vertex" ? &old->verts : nullptr;
        const auto* shapes = kind == "face" ? &old->face_shapes
            : kind == "edge" ? &old->edge_shapes : kind == "vertex" ? &old->vertex_shapes : nullptr;
        if (!infos || !shapes) continue;
        const auto match = unchanged_mate_ref(selector, *infos, *shapes);
        if (match && current.IsSame((*shapes)[*match])) return true;
    }
    return false;
}

std::string mate_ref_candidates(const json& selector, const LoadedComponent& lc) {
    const std::string kind = selector.value("kind", std::string());
    ensure_component_topology(lc, kind);
    const std::vector<TopoInfo>* infos = kind == "face" ? &lc.faces
        : kind == "edge" ? &lc.edges : kind == "vertex" ? &lc.verts : nullptr;
    const std::vector<TopoDS_Shape>* shapes = kind == "face" ? &lc.face_shapes
        : kind == "edge" ? &lc.edge_shapes : kind == "vertex" ? &lc.vertex_shapes : nullptr;
    if (!infos || !shapes) return {};
    json candidates = json::array();
    std::vector<std::size_t> unique;
    for (std::size_t i = 0; i < infos->size(); ++i) {
        const auto& info = (*infos)[i];
        if (selector.contains("surf") && selector["surf"].is_string() &&
            (!info.surf || *info.surf != selector["surf"].get<std::string>())) continue;
        bool duplicate = false;
        for (std::size_t j : unique)
            if ((*shapes)[i].IsSame((*shapes)[j])) { duplicate = true; break; }
        if (duplicate) continue;
        unique.push_back(i);
    }
    if (selector.contains("centroid") && selector["centroid"].is_array() &&
        selector["centroid"].size() == 3 &&
        std::all_of(selector["centroid"].begin(), selector["centroid"].end(),
                    [](const json& v) { return v.is_number(); })) {
        const auto& c = selector["centroid"];
        const Eigen::Vector3d saved(c[0].get<double>(), c[1].get<double>(), c[2].get<double>());
        std::stable_sort(unique.begin(), unique.end(), [&](std::size_t a, std::size_t b) {
            return ((*infos)[a].centroid - saved).squaredNorm() <
                   ((*infos)[b].centroid - saved).squaredNorm();
        });
    }
    for (std::size_t i = 0; i < std::min<std::size_t>(8, unique.size()); ++i)
        candidates.push_back(make_selector((*infos)[unique[i]]));
    return " Source-component local-frame candidates (not automatically remapped; " +
           std::to_string(unique.size()) + " total, up to 8 shown): " + candidates.dump();
}

// Resolve a selector against a component's LOCAL geometry into a MateGeom (port of
// assembly.py::_selector_to_mategeom). Returns false (out-param unset) on a dangle.
// A ref accepted on drift sets `drift` (see drifted_sid_mate_ref) and `refreshed`.
// A same-SID face changed past a drift fails with a reason starting "needs review: ".
bool selector_to_mategeom(const json& selector, const LoadedComponent& lc,
                          chudware::mate::MateGeom& out, std::string& failure,
                          json* drift = nullptr, json* refreshed = nullptr) {
    auto fail = [&](const std::string& why) {
        failure = why;
        return false;
    };
    const std::string kind = selector.value("kind", std::string());
    ensure_component_topology(lc, kind);
    const auto* infos = kind == "face" ? &lc.faces
        : kind == "edge" ? &lc.edges : kind == "vertex" ? &lc.verts : nullptr;
    const auto* shapes = kind == "face" ? &lc.face_shapes
        : kind == "edge" ? &lc.edge_shapes : kind == "vertex" ? &lc.vertex_shapes : nullptr;
    if (!infos || !shapes) return fail("selector kind is not face, edge, or vertex");
    auto matched = unchanged_mate_ref(selector, *infos, *shapes);
    if (!matched || !mate_source_provenance(selector, lc)) {
        std::string sid_failure;
        const auto exact = same_sid_mate_ref(selector, *infos, *shapes, sid_failure);
        std::string review;
        json drifted;
        std::optional<int> drift_match;
        if (!exact && !matched)
            drift_match = drifted_sid_mate_ref(selector, *infos, *shapes, review, drifted);
        if (exact) {
            matched = exact;
        } else if (drift_match) {
            matched = drift_match;
            if (drift) *drift = std::move(drifted);
            if (refreshed) *refreshed = refreshed_mate_selector(selector, (*infos)[*drift_match], lc);
        } else if (!review.empty()) {
            return fail("needs review: " + review);
        } else if (!matched || !mate_preserved_subshape(selector, lc, (*shapes)[*matched])) {
            if (!matched) {
                std::string fingerprint_failure;
                unchanged_mate_ref(selector, *infos, *shapes, &fingerprint_failure);
                return fail(fingerprint_failure + "; " + sid_failure);
            }
            return fail("source history provenance changed and the previous OCCT subshape "
                        "was not preserved; " + sid_failure);
        }
    }

    if (kind == "face") {
        const TopoInfo& info = lc.faces[*matched];
        const TopoDS_Shape& fs = lc.face_shapes[*matched];
        const std::string surf = info.surf ? *info.surf : std::string();
        if (surf == "plane") {
            if (!info.axis) return fail("matched plane has no normal");
            out.kind = "plane";
            out.point = info.centroid;
            out.normal = *info.axis;
            return true;
        }
        if (surf == "cylinder" || surf == "cone") {
            try {
                BRepAdaptor_Surface ad(TopoDS::Face(fs));
                gp_Ax1 axis;
                double radius;
                if (surf == "cylinder" && ad.GetType() == GeomAbs_Cylinder) {
                    const gp_Cylinder cylinder = ad.Cylinder();
                    axis = cylinder.Axis();
                    radius = cylinder.Radius();
                } else if (surf == "cone" && ad.GetType() == GeomAbs_Cone) {
                    const gp_Cone cone = ad.Cone();
                    axis = cone.Axis();
                    radius = cone.RefRadius();
                } else {
                    return fail("matched cylindrical/conical face has a different OCCT surface type");
                }
                const gp_Pnt& origin = axis.Location();
                const gp_Dir& direction = axis.Direction();
                const Eigen::Vector3d p(origin.X(), origin.Y(), origin.Z());
                const Eigen::Vector3d d(direction.X(), direction.Y(), direction.Z());
                out.kind = "axis";
                // Trimming displaces the area centroid radially away from the bore.
                // Retain its axial station (for hinge/distance mates), not that offset.
                out.point = p + d * (info.centroid - p).dot(d);
                out.direction = d;
                out.radius = radius;
                return true;
            } catch (const Standard_Failure& e) {
                return fail(std::string("failed to extract cylindrical/conical mate geometry: ") +
                            (e.GetMessageString() ? e.GetMessageString() : "OCCT failure"));
            }
        }
        if (surf == "sphere") {
            try {
                BRepAdaptor_Surface ad(TopoDS::Face(fs));
                if (ad.GetType() != GeomAbs_Sphere)
                    return fail("matched spherical face has a different OCCT surface type");
                const gp_Sphere sphere = ad.Sphere();
                const gp_Pnt& center = sphere.Location();
                out.kind = "sphere";
                out.point = Eigen::Vector3d(center.X(), center.Y(), center.Z());
                out.radius = sphere.Radius();
                return true;
            } catch (const Standard_Failure& e) {
                return fail(std::string("failed to extract spherical mate geometry: ") +
                            (e.GetMessageString() ? e.GetMessageString() : "OCCT failure"));
            }
        }
        // other surfaces: a plane at the centroid with its best normal.
        out.kind = "plane";
        out.point = info.centroid;
        out.normal = info.axis ? *info.axis : Eigen::Vector3d(0, 0, 1);
        return true;
    }

    if (kind == "edge") {
        const TopoInfo& info = lc.edges[*matched];
        const TopoDS_Shape& es = lc.edge_shapes[*matched];
        if (info.surf && *info.surf == "circle") {
            try {
                BRepAdaptor_Curve ad(TopoDS::Edge(es));
                if (ad.GetType() != GeomAbs_Circle)
                    return fail("matched circular edge has a different OCCT curve type");
                const gp_Circ circle = ad.Circle();
                const gp_Pnt& center = circle.Location();
                const gp_Dir& direction = circle.Axis().Direction();
                out.kind = "axis";
                out.point = Eigen::Vector3d(center.X(), center.Y(), center.Z());
                out.direction = Eigen::Vector3d(direction.X(), direction.Y(), direction.Z());
                out.radius = circle.Radius();
                return true;
            } catch (const Standard_Failure& e) {
                return fail(std::string("failed to extract circular mate geometry: ") +
                            (e.GetMessageString() ? e.GetMessageString() : "OCCT failure"));
            }
        }
        out.kind = "axis";
        out.point = info.centroid;
        out.direction = info.axis ? *info.axis : Eigen::Vector3d(0, 0, 1);
        out.radius = 0.0;
        return true;
    }

    if (kind == "vertex") {
        const TopoInfo& info = lc.verts[*matched];
        out.kind = "point";
        out.point = info.centroid;
        return true;
    }
    return fail("selector kind is not face, edge, or vertex");
}


TopoDS_Shape compound_of(const std::vector<TopoDS_Shape>& bodies) {
    if (bodies.size() == 1) return bodies[0];
    TopoDS_Compound comp;
    BRep_Builder bb;
    bb.MakeCompound(comp);
    for (const TopoDS_Shape& b : bodies) bb.Add(comp, b);
    return comp;
}

gp_Trsf trsf_from_xform16(const std::vector<double>& m) {
    gp_Trsf t;
    if (m.size() == 16) {
        t.SetValues(m[0], m[1], m[2], m[3],
                    m[4], m[5], m[6], m[7],
                    m[8], m[9], m[10], m[11]);
    }
    return t;
}

// ---------------------------------------------------------------- component patterns
//
// Assembly component patterns (asm_linear_pattern / asm_circular_pattern) replicate one or more
// SEED components (already placed by the mate solve) along a direction (linear) or about an axis
// (circular), in the assembly WORLD frame. Each instance is a clone of the seed's local shape with
// an extra world-frame placement PRE-multiplied onto the seed's solved transform. (Port of
// assembly.py::_compile_component_patterns.)
//
// Instances are NOT components: no entry in doc["components"], no part in the mate solve, excluded
// from interference / BOM. They carry synthetic body_id / component_id values that cannot collide
// with real component ordinals (body_id >= kPatternBodyBase; component_id = "<seed>#<k>").

constexpr int kPatternBodyBase = 1000000;

// Read a feature param that is a {value, expr} dim or a bare number; fall back to default.
double feat_dim(const json& params, const std::string& key, double def) {
    if (!params.is_object() || !params.contains(key)) return def;
    const json& v = params[key];
    if (v.is_object()) {
        if (v.contains("value") && v["value"].is_number()) return v["value"].get<double>();
        return def;
    }
    if (v.is_number()) return v.get<double>();
    return def;
}

// Resolve a direction/axis ref to a unit WORLD vector (datum/world-axis strings, v1).
// Returns false on an unsupported / degenerate ref.
bool world_axis_from_ref(const json& ref, Eigen::Vector3d& out) {
    Eigen::Vector3d v(0, 0, 0);
    if (ref.is_array() && ref.size() == 3 && ref[0].is_number() && ref[1].is_number() &&
        ref[2].is_number()) {
        v = Eigen::Vector3d(ref[0].get<double>(), ref[1].get<double>(), ref[2].get<double>());
    } else if (ref.is_string()) {
        std::string s = lower(ref.get<std::string>());
        // trim
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        if (s == "axis.x" || s == "x") v = Eigen::Vector3d(1, 0, 0);
        else if (s == "axis.y" || s == "y") v = Eigen::Vector3d(0, 1, 0);
        else if (s == "axis.z" || s == "z") v = Eigen::Vector3d(0, 0, 1);
        // Datum-plane normals, signed as SketchPlane::front/top/right (front=XZ→-Y,
        // top=XY→+Z, right=YZ→+X) — the same normals part patterns, sketches and mates use.
        else if (s == "plane.front" || s == "front") v = Eigen::Vector3d(0, -1, 0);
        else if (s == "plane.top" || s == "top") v = Eigen::Vector3d(0, 0, 1);
        else if (s == "plane.right" || s == "right") v = Eigen::Vector3d(1, 0, 0);
        else return false;
    } else {
        return false;
    }
    double n = v.norm();
    if (n < 1e-9) return false;
    out = v / n;
    return true;
}

// 4x4 (row-major) <-> Eigen::Matrix4d helpers.
Eigen::Matrix4d mat_from_xform16(const std::vector<double>& m) {
    Eigen::Matrix4d M = Eigen::Matrix4d::Identity();
    if (m.size() == 16)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) M(i, j) = m[i * 4 + j];
    return M;
}

std::vector<double> xform16_from_mat(const Eigen::Matrix4d& M) {
    std::vector<double> out(16);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = M(i, j);
    return out;
}

Eigen::Matrix4d translate16(const Eigen::Vector3d& vec) {
    Eigen::Matrix4d M = Eigen::Matrix4d::Identity();
    M(0, 3) = vec[0];
    M(1, 3) = vec[1];
    M(2, 3) = vec[2];
    return M;
}

// 4x4 matrix rotating by angle_deg about the WORLD line (axis_pt, axis_dir) — Rodrigues.
Eigen::Matrix4d rotation16_about_axis(const Eigen::Vector3d& axis_pt,
                                      const Eigen::Vector3d& axis_dir, double angle_deg) {
    double an = axis_dir.norm();
    Eigen::Vector3d a = an > 1e-12 ? (axis_dir / an) : Eigen::Vector3d(0, 0, 1);
    double th = angle_deg * 3.14159265358979323846 / 180.0;
    double c = std::cos(th), s = std::sin(th);
    double x = a[0], y = a[1], z = a[2];
    Eigen::Matrix3d Rm;
    Rm << c + x * x * (1 - c),     x * y * (1 - c) - z * s, x * z * (1 - c) + y * s,
          y * x * (1 - c) + z * s, c + y * y * (1 - c),     y * z * (1 - c) - x * s,
          z * x * (1 - c) - y * s, z * y * (1 - c) + x * s, c + z * z * (1 - c);
    Eigen::Matrix4d M = Eigen::Matrix4d::Identity();
    M.block<3, 3>(0, 0) = Rm;
    M.block<3, 1>(0, 3) = axis_pt - Rm * axis_pt;
    return M;
}

// Expand asm_linear_pattern / asm_circular_pattern features into synthetic instance bodies.
// `placed` is the solved component bodies; returns ONLY the new instance bodies.
// Failures are reported per authored feature without discarding surviving instances.
std::vector<AsmBodyOut> compile_component_patterns(
    const json& doc, const std::vector<AsmBodyOut>& placed,
    std::vector<FeatureStatus>& statuses) {
    std::map<std::string, const AsmBodyOut*> by_cid;
    for (const AsmBodyOut& b : placed) by_cid[b.component_id] = &b;

    std::vector<AsmBodyOut> instances;
    if (!doc.contains("features") || !doc["features"].is_array()) return instances;
    int body_id = kPatternBodyBase;

    for (const json& feat : doc["features"]) {
        if (!feat.is_object() || feat.value("suppressed", false)) continue;
        const std::string ftype = feat.value("type", std::string());
        if (ftype != "asm_linear_pattern" && ftype != "asm_circular_pattern") continue;
        FeatureStatus status;
        status.id = feat.value("id", std::string());
        status.type = ftype;
        try {
        const json refs = feat.contains("refs") && feat["refs"].is_object() ? feat["refs"]
                                                                            : json::object();
        const json params = feat.contains("params") && feat["params"].is_object() ? feat["params"]
                                                                                  : json::object();
        std::vector<std::string> seed_cids;
        if (refs.contains("components") && refs["components"].is_array())
            for (const json& c : refs["components"]) {
                if (!c.is_string()) {
                    append_load_error(status.error, "pattern seed component is not an id");
                    continue;
                }
                const std::string cid = c.get<std::string>();
                if (by_cid.count(cid)) seed_cids.push_back(cid);
                else append_load_error(status.error, "pattern seed component '" + cid +
                                                         "' has no loaded geometry");
            }
        if (seed_cids.empty())
            throw OpError("invalid_ref", "pattern has no loaded seed components");

        // Build the additional instance transforms (k = 1..count-1; instance 0 = the seed).
        std::vector<Eigen::Matrix4d> offsets;
        if (ftype == "asm_linear_pattern") {
            int count1 = std::max(1, static_cast<int>(std::lround(feat_dim(params, "count1", 2))));
            double spacing1 = feat_dim(params, "spacing1", 10.0);
            Eigen::Vector3d d1;
            if (!world_axis_from_ref(refs.contains("dir1") ? refs["dir1"] : json(nullptr), d1))
                throw OpError("invalid_ref", "pattern direction dir1 is unresolved");
            for (int k = 1; k < count1; ++k) offsets.push_back(translate16(d1 * (spacing1 * k)));
        } else {  // asm_circular_pattern
            int count = std::max(1, static_cast<int>(std::lround(feat_dim(params, "count", 4))));
            double angle_total = feat_dim(params, "angle", 360.0);
            bool equal = params.value("equal_spacing", true);
            Eigen::Vector3d ax;
            if (!world_axis_from_ref(refs.contains("axis") ? refs["axis"] : json(nullptr), ax))
                throw OpError("invalid_ref", "pattern axis is unresolved");
            double step = equal ? (angle_total / count) : angle_total;
            for (int k = 1; k < count; ++k)
                offsets.push_back(rotation16_about_axis(Eigen::Vector3d::Zero(), ax, step * k));
        }

        for (const std::string& seed_cid : seed_cids) {
            const AsmBodyOut* seed = by_cid[seed_cid];
            Eigen::Matrix4d seed_mat = mat_from_xform16(seed->transform);
            int k = 0;
            for (const Eigen::Matrix4d& off : offsets) {
                ++k;
                Eigen::Matrix4d inst_mat = off * seed_mat;
                AsmBodyOut inst = *seed;
                inst.body_id = body_id++;
                inst.component_id = seed_cid + "#" + std::to_string(k);
                inst.name = seed->name + "#" + std::to_string(k);
                inst.transform = xform16_from_mat(inst_mat);
                for (auto& appearance : inst.appearance_regions)
                    apply_doc_appearance(doc, static_cast<uint32_t>(inst.body_id),
                                         appearance.color, appearance.metallic, appearance.roughness);
                if (!inst.appearance_regions.empty()) {
                    const auto& appearance = inst.appearance_regions.front();
                    std::copy(std::begin(appearance.color), std::end(appearance.color),
                              inst.color.begin());
                    inst.metallic = appearance.metallic;
                    inst.roughness = appearance.roughness;
                }
                instances.push_back(std::move(inst));
            }
        }
        } catch (const Standard_Failure& exc) {
            append_load_error(status.error, exc.GetMessageString()
                                               ? exc.GetMessageString() : "pattern kernel failure");
        } catch (const std::exception& exc) {
            append_load_error(status.error, exc.what());
        } catch (...) {
            append_load_error(status.error, "unknown pattern build failure");
        }
        status.ok = status.error.empty();
        statuses.push_back(std::move(status));
    }
    return instances;
}

// Why mate ref `i` did not resolve, named by index and component. Mirrors the wording of
// core/mate/mate.cpp unresolved_ref_reason, which names only refs[0] and refs[1]: an extra
// ref (index >= 2) that dangles made the mate unresolved with no reason (generic "mate
// references could not be resolved").
std::string dangling_ref_reason(const json& ref, int i, bool component_loaded) {
    const std::string at = "refs[" + std::to_string(i) + "]";
    const std::string cid = ref.is_object() && ref.contains("component") &&
                                    ref["component"].is_string()
        ? ref["component"].get<std::string>() : std::string();
    if (cid.empty()) return at + " names no component";
    if (!component_loaded)
        return at + " component '" + cid + "' is not in the solve. The component is "
               "missing, suppressed, or its source did not load";
    const json sel = ref.contains("selector") ? ref["selector"] : json(nullptr);
    if (!sel.is_object()) return at + " on component '" + cid + "' has no selector object";
    const std::string kind = sel.contains("kind") && sel["kind"].is_string()
        ? sel["kind"].get<std::string>() : std::string();
    const std::string sid = sel.contains("sid") && sel["sid"].is_string()
        ? sel["sid"].get<std::string>() : std::string();
    if (kind != "face" && kind != "edge" && kind != "vertex")
        return at + " on component '" + cid + "' has selector kind '" + kind +
               "'. A mate ref needs a face, edge or vertex selector";
    return at + " " + kind + (sid.empty() ? "" : " '" + sid + "'") +
           " did not resolve on component '" + cid +
           "'. The stored reference changed or its correspondence is ambiguous. "
           "Inspect the source-frame candidates and recreate it with asm_mate and the "
           "intended {component, query}; candidates are not automatic substitutions.";
}

}  // namespace

AssemblyResult compile_assembly(const json& doc, const std::string& base_dir,
                                const std::optional<chudware::mate::WarmMap>& warm,
                                const std::optional<chudware::mate::Drag>& drag,
                                double solve_tol) {
    AssemblySourceScope source_scope;
    AssemblyResult res;

    // non-suppressed components, in tree order
    std::vector<json> components;
    const auto project_root = assembly_project_root(doc, base_dir);
    if (doc.contains("components") && doc["components"].is_array())
        for (const json& c : doc["components"])
            if (!c.value("suppressed", false)) {
                components.push_back(c);
                const std::string load_path = component_load_path(c, base_dir, project_root);
                if (!load_path.empty() && load_path != c["source"].value("path", std::string()))
                    components.back()["source"]["path"] = load_path;
            }
    // Mates can hold long selectors: read them in place.
    static const json kNone, kEmpty = json::array();
    const json& mates = doc.contains("mates") && doc["mates"].is_array() ? doc["mates"] : kEmpty;

    std::map<std::string, std::set<std::string>> mate_components;
    for (const auto& mate : mates) {
        if (mate.value("suppressed", false) || !mate.contains("refs") || !mate["refs"].is_array())
            continue;
        for (const auto& ref : mate["refs"])
            if (ref.is_object() && ref.contains("selector") && ref["selector"].is_object())
                mate_components[ref.value("component", std::string())].insert(
                    ref["selector"].value("kind", std::string()));
    }
    // --- load every component -------------------------------------------
    // Prefetch pass: components are independent, so uncached loads (compile or cache.brep
    // decode, both CPU-bound) run in bounded top-level worker threads. Repeated
    // source paths share both successful loads and failures within this compilation.
    // Kill-switch: CHUDWARE_ASM_PARALLEL_LOAD=0.
    std::map<std::string, std::shared_ptr<const LoadedComponent>> prefetched;
    std::map<std::string, std::exception_ptr> prefetch_errors;
    {
        const char* env = std::getenv("CHUDWARE_ASM_PARALLEL_LOAD");
        const bool par = loading_paths.empty() && !(env && env[0] == '0');
        if (par && components.size() > 1) {
            std::vector<std::string> paths;
            std::set<std::string> unique_paths;
            std::map<std::string, std::set<std::string>> mate_paths;
            for (const json& comp : components) {
                const std::string p = comp.contains("source") && comp["source"].is_object()
                                          ? comp["source"].value("path", std::string())
                                          : std::string();
                if (!p.empty() && unique_paths.insert(p).second) paths.push_back(p);
                const auto needed = mate_components.find(comp.value("id", std::string()));
                if (needed != mate_components.end())
                    mate_paths[p].insert(needed->second.begin(), needed->second.end());
            }
            std::vector<std::shared_ptr<const LoadedComponent>> pins(paths.size());
            std::vector<std::exception_ptr> errors(paths.size());
            const std::size_t n_workers = std::min<std::size_t>(paths.size(), governor::solver_threads());
            std::atomic<std::size_t> next{0};
            const bool recomputing_cache = native_policy::recomputing_cache;
            const auto source_snapshots = AssemblySourceScope::current();
            const auto owners = build_owners();
            auto load_paths = [&](bool helper) {
                std::optional<BuildOwnerScope> owner_scope;
                if (helper) owner_scope.emplace(owners);
                AssemblySourceScope source_scope(source_snapshots);
                std::optional<native_policy::CacheRecomputeScope> verification_scope;
                if (recomputing_cache) verification_scope.emplace();
                for (std::size_t i = next.fetch_add(1); i < paths.size(); i = next.fetch_add(1)) {
                    try {
                        util::guarded([&] {
                            auto component = load_component(paths[i], base_dir);
                            const auto needed = mate_paths.find(paths[i]);
                            if (needed != mate_paths.end())
                                for (const auto& kind : needed->second)
                                    ensure_component_topology(*component, kind);
                            pins[i] = std::move(component);
                        });
                    } catch (...) { errors[i] = std::current_exception(); }
                }
            };
            std::vector<std::thread> pool;
            try {
                for (std::size_t w = 1; w < n_workers; ++w) pool.emplace_back(load_paths, true);
            } catch (...) {
                // A thread or memory limit can stop a partial launch. The caller
                // drains the same queue, then joins every worker that did start.
            }
            load_paths(false);
            for (std::thread& t : pool) t.join();
            for (std::size_t i = 0; i < paths.size(); ++i) {
                if (pins[i]) prefetched.emplace(paths[i], std::move(pins[i]));
                else if (errors[i]) prefetch_errors.emplace(paths[i], errors[i]);
            }
        }
    }
    std::map<std::string, std::shared_ptr<const LoadedComponent>> loaded;
    for (const json& comp : components) {
        const std::string cid = comp.value("id", std::string());
        AsmComponentStatus st;
        st.id = cid;
        try {
            const std::string path = comp.contains("source") && comp["source"].is_object()
                                         ? comp["source"].value("path", std::string())
                                         : std::string();
            if (path.empty())
                throw OpError("import_failed", "component '" + cid + "' has no source.path",
                              {{"component", cid}});
            auto failure = prefetch_errors.find(path);
            if (failure != prefetch_errors.end()) std::rethrow_exception(failure->second);
            auto ready = prefetched.find(path);
            if (ready == prefetched.end())
                ready = prefetched.emplace(path, load_component(path, base_dir)).first;
            const auto needed = mate_components.find(cid);
            if (needed != mate_components.end())
                for (const auto& kind : needed->second)
                    ensure_component_topology(*ready->second, kind);
            loaded[cid] = ready->second;
            st.ok = loaded[cid]->error.empty();
            if (!st.ok) st.error = loaded[cid]->error;
            st.build_state = loaded[cid]->build_state;
        } catch (const std::exception& exc) {
            st.ok = false;
            st.error = std::string(exc.what());
        }
        st.ms = 0.0;
        res.component_status.push_back(std::move(st));
    }
    res.component_cache_pins.reserve(prefetched.size());
    for (const auto& entry : prefetched) res.component_cache_pins.push_back(entry.second);

    // --- resolve mate refs to local-frame MateGeom ----------------------
    chudware::mate::ResolvedGeometry resolved_geometry;
    std::map<std::string, std::vector<std::string>> dangling;  // mate_id -> refs[i] strings
    // mate_id -> (ref index, named reason) for each dangling ref
    std::map<std::string, std::vector<std::pair<int, std::string>>> dangling_why;
    std::map<std::string, json> mate_drift;  // mate_id -> reference_drift rows
    std::set<std::string> needs_review;
    for (const json& mate : mates) {
        if (mate.value("suppressed", false)) continue;
        const std::string mid = mate.value("id", std::string());
        const json& refs = mate.contains("refs") && mate["refs"].is_array() ? mate["refs"] : kEmpty;
        for (int i = 0; i < static_cast<int>(refs.size()); ++i) {
            const json& ref = refs[i];
            const std::string cid = ref.is_object() ? ref.value("component", std::string())
                                                    : std::string();
            auto lit = loaded.find(cid);
            const json& sel_obj = ref.is_object() && ref.contains("selector") ? ref["selector"] : kNone;
            // A lock holds two components in the relative pose they already have and never
            // reads the picked geometry, so an edit that removes the picked face or edge
            // must not release it.
            const bool component_only = i < 2 && mate.value("type", std::string()) == "lock";
            if (component_only && lit != loaded.end() && !sel_obj.is_object()) {
                resolved_geometry[{mid, i}] = chudware::mate::MateGeom{};
                continue;
            }
            if (lit == loaded.end() || !sel_obj.is_object()) {
                dangling[mid].push_back("refs[" + std::to_string(i) + "]");
                dangling_why[mid].emplace_back(i, dangling_ref_reason(ref, i, lit != loaded.end()));
                continue;
            }
            chudware::mate::MateGeom geom;
            std::string failure;
            json drift, refreshed;
            if (!selector_to_mategeom(sel_obj, *lit->second, geom, failure, &drift, &refreshed)) {
                if (component_only) {
                    resolved_geometry[{mid, i}] = chudware::mate::MateGeom{};
                    continue;
                }
                dangling[mid].push_back("refs[" + std::to_string(i) + "]");
                static const std::string kReview = "needs review: ";
                if (failure.compare(0, kReview.size(), kReview) == 0) {
                    needs_review.insert(mid);
                    dangling_why[mid].emplace_back(
                        i, "refs[" + std::to_string(i) + "] on component '" + cid +
                               "' " + failure + ". Check it is still the intended face, "
                               "then re-issue the ref with asm_edit_mate.");
                    continue;
                }
                dangling_why[mid].emplace_back(i, dangling_ref_reason(ref, i, true) +
                                                   " Failed check: " + failure + "." +
                                                   mate_ref_candidates(sel_obj, *lit->second));
                continue;
            }
            if (drift.is_object()) {
                drift["ref"] = i;
                drift["component"] = cid;
                mate_drift[mid].push_back(std::move(drift));
                res.refreshed_selectors[mid][i] = std::move(refreshed);
            }
            resolved_geometry[{mid, i}] = geom;
            res.mate_geometry[mid].push_back(AsmMateRefGeom{i, cid, geom});
        }
    }

    // --- solve mates ----------------------------------------------------
    json solve_components = json::array();
    for (const json& c : components) {
        const std::string cid = c.value("id", std::string());
        if (!loaded.count(cid)) continue;
        json tf = (c.contains("transform") && !c["transform"].is_null()) ? c["transform"]
                                                                        : json(kIdent16);
        solve_components.push_back({{"id", cid}, {"transform", tf},
                                    {"fixed", c.value("fixed", false)}, {"suppressed", false}});
    }
    chudware::mate::MateSolveResult solve_res =
        chudware::mate::solve_mates(solve_components, mates, resolved_geometry, warm, drag, solve_tol);

    // --- build placed bodies --------------------------------------------
    int ordinal = 0;
    for (const json& comp : components) {
        ++ordinal;  // 1-based, counts ALL non-suppressed components (matches Python enumerate)
        const std::string cid = comp.value("id", std::string());
        auto lit = loaded.find(cid);
        if (lit == loaded.end()) continue;
        std::vector<double> xform;
        auto tit = solve_res.transforms.find(cid);
        if (tit != solve_res.transforms.end()) xform = tit->second;
        else if (comp.contains("transform") && comp["transform"].is_array())
            xform = comp["transform"].get<std::vector<double>>();
        else xform = kIdent16;
        res.transforms[cid] = xform;

        AsmBodyOut body;
        body.body_id = ordinal;
        body.component_id = cid;
        body.name = comp.contains("name") && comp["name"].is_string() && !comp["name"].get<std::string>().empty()
                        ? comp["name"].get<std::string>() : cid;
        body.shape_local = lit->second->compound;
        body.transform = xform;
        body.appearance_regions = lit->second->appearance_regions;
        body.body_material_keys = lit->second->body_material_keys;
        // A component material (set_material id:<component>, doc_ops §40) replaces whatever its
        // source carries for every body: the stand-in for a plain STEP / mesh that has none,
        // or a deliberate assembly-level identity. Its default look comes with it.
        const std::string override_key =
            comp.contains("material") && comp["material"].is_object() &&
                    comp["material"].contains("key") && comp["material"]["key"].is_string()
                ? comp["material"]["key"].get<std::string>() : std::string();
        if (!override_key.empty()) {
            std::fill(body.body_material_keys.begin(), body.body_material_keys.end(), override_key);
            for (auto& appearance : body.appearance_regions)
                apply_material_appearance(override_key, appearance.color, appearance.metallic,
                                          appearance.roughness);
        }
        body.mesh_key = lit->second->content_key;
        body.body_mesh_keys = lit->second->body_mesh_keys;
        for (auto& appearance : body.appearance_regions)
            apply_doc_appearance(doc, static_cast<uint32_t>(ordinal), appearance.color,
                                 appearance.metallic, appearance.roughness);
        if (!body.appearance_regions.empty()) {
            const auto& appearance = body.appearance_regions.front();
            std::copy(std::begin(appearance.color), std::end(appearance.color), body.color.begin());
            body.metallic = appearance.metallic;
            body.roughness = appearance.roughness;
        }
        res.bodies.push_back(std::move(body));
    }

    // --- component patterns ---------------------------------------------
    // Expand asm_linear_pattern / asm_circular_pattern into synthetic instance bodies (NOT
    // components: excluded from the mate solve + interference/BOM). Keep surviving
    // instances and report failed authored features through their own status channel.
    std::vector<AsmBodyOut> instances =
        compile_component_patterns(doc, res.bodies, res.feature_status);
    for (AsmBodyOut& inst : instances) res.bodies.push_back(std::move(inst));

    // mate status (merge dangling + the per-mate residual report)
    std::map<std::string, double> mate_residual;
    for (const chudware::mate::MateResidual& r : solve_res.residuals)
        mate_residual[r.mate_id] = r.max_abs;
    for (const chudware::mate::MateStatus& m : solve_res.mate_status) {
        AsmMateStatus st;
        st.id = m.mate_id;
        st.type = m.type;
        st.status = m.status;
        st.reason = m.reason;
        auto rit = mate_residual.find(m.mate_id);
        if (rit != mate_residual.end()) st.residual = rit->second;
        if (auto drift = mate_drift.find(m.mate_id); drift != mate_drift.end())
            st.reference_drift = drift->second;
        st.needs_review = needs_review.count(m.mate_id) > 0;
        auto dit = dangling.find(m.mate_id);
        if (dit != dangling.end()) {
            // Prefer source-frame candidate diagnostics over the solver's generic reason.
            st.reason.clear();
            for (const auto& entry : dangling_why[m.mate_id])
                st.reason += (st.reason.empty() ? "" : "; ") + entry.second;
            st.status = "unresolved";
            st.dangling_refs = dit->second;
        }
        res.mate_status.push_back(std::move(st));
    }

    res.dof = solve_res.dof;
    res.over_defined = solve_res.over_defined;
    std::set<std::string> failed_components;
    for (const AsmComponentStatus& cs : res.component_status)
        if (!cs.ok) failed_components.insert(cs.id);
    if (!failed_components.empty())
        for (AsmMateStatus& st : res.mate_status) {
            if (st.status != "unresolved") continue;
            for (const json& mate : mates) {
                if (!mate.is_object() || mate.value("id", std::string()) != st.id ||
                    !mate.contains("refs") || !mate["refs"].is_array())
                    continue;
                for (const json& ref : mate["refs"])
                    if (ref.is_object() &&
                        failed_components.count(ref.value("component", std::string())))
                        st.on_failed_component = true;
            }
        }
    // The mate solver's own `converged` also fails on an unresolved mate; judge those
    // here, so one unresolved only through a failed component does not count.
    res.converged = solve_res.solved &&
        std::none_of(res.mate_status.begin(), res.mate_status.end(),
                     [](const AsmMateStatus& st) {
                         return st.status == "conflicting" || st.status == "unsatisfied" ||
                                (st.status == "unresolved" && !st.on_failed_component);
                     });
    res.complete =
        std::all_of(res.component_status.begin(), res.component_status.end(),
                    [](const AsmComponentStatus& st) { return st.ok; }) &&
        std::all_of(res.feature_status.begin(), res.feature_status.end(),
                    [](const FeatureStatus& st) { return st.ok; }) &&
        std::none_of(res.mate_status.begin(), res.mate_status.end(),
                     [](const AsmMateStatus& st) { return st.status == "unresolved"; });
    res.max_residual = solve_res.residuals.empty() ? solve_res.max_residual
                                                   : solve_res.residuals.front().max_abs;
    res.tolerance = solve_res.tolerance;
    res.worst_mate = solve_res.worst_mate;
    res.dof_summary = solve_res.summary;
    res.warm = solve_res.params;
    return res;
}

// SHA-256 of a non-native source file's bytes, memoized per (path, size, mtime) so a
// fingerprint pass reads each unchanged STEP/STL source once per process. "" on error.
static std::string file_content_sha256(const std::filesystem::path& file, uint64_t size,
                                       long long mtime) {
    static std::mutex mu;
    static std::map<std::tuple<std::string, uint64_t, long long>, std::string> memo;
    const auto key = std::make_tuple(native_policy::path_utf8(file), size, mtime);
    {
        std::lock_guard<std::mutex> lk(mu);
        if (const auto it = memo.find(key); it != memo.end()) return it->second;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    util::Sha256 hash;
    std::vector<char> buf(1 << 20);
    uint64_t read = 0;
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = static_cast<std::size_t>(in.gcount());
        hash.update(reinterpret_cast<const uint8_t*>(buf.data()), n);
        read += n;
    }
    if (in.bad() || read != size) return {};
    std::string digest = hash.finish_hex();
    std::lock_guard<std::mutex> lk(mu);
    if (memo.size() > 4096) memo.clear();
    memo.emplace(key, digest);
    return digest;
}

// The spelling a dependency row stores: relative to the assembly's folder, with POSIX
// separators, whenever the two share a folder ("parts/a.step+", "../parts/a.step+"), so a
// saved assembly's dependency list still matches after the project folder is copied to
// another machine or OS. Only a source on another drive, or one whose sole common
// ancestor is the filesystem root, keeps its absolute path.
std::string asm_fingerprint_path(const std::filesystem::path& absolute,
                                 const std::filesystem::path& root) {
    if (root.empty()) return native_policy::path_utf8(absolute);
    const auto local = absolute.lexically_relative(root);
    if (local.empty() || *local.begin() == ".") return native_policy::path_utf8(absolute);
    std::size_t up = 0, depth = 0;
    for (const auto& part : local) if (part == "..") ++up;
    for (const auto& part : root.relative_path()) if (!part.empty()) ++depth;
    return up < depth ? native_policy::generic_path_utf8(local) : native_policy::path_utf8(absolute);
}

// What the file system says about one component source.
struct SourceFile {
    json row = {{"path", ""}, {"size", 0}, {"mtime", 0}};
    std::string path, folder;  // native UTF-8; empty without a readable file reference
    std::string identity;      // canonical path of a native document
    std::string stamp;         // its component_file_stamp
};

static SourceFile inspect_source(const std::string& source_path, const std::filesystem::path& root) {
    SourceFile out;
    // Keep the empty row for a component without a readable file source; compilation will
    // report the component failure while retaining other components' geometry.
    if (source_path.empty() || chudware::util::networkRefRefused(source_path, root)) return out;
    const auto absolute = std::filesystem::absolute(std::filesystem::u8path(source_path)).lexically_normal();
    const std::string stored = asm_fingerprint_path(absolute, root);
    out.path = native_policy::path_utf8(absolute);
    out.folder = native_policy::path_utf8(absolute.parent_path());
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(absolute, ec);
    const uint64_t size = ec ? 0 : static_cast<uint64_t>(bytes);
    const auto time = std::filesystem::last_write_time(absolute, ec);
    const long long mtime = ec ? 0 : static_cast<long long>(time.time_since_epoch().count());
    out.row = {{"path", stored}, {"size", size}, {"mtime", mtime}};
    const std::string low = lower(stored);
    if (ends_with(low, ".step+") || ends_with(low, ".stepplus")) {
        const auto canonical = std::filesystem::weakly_canonical(absolute, ec);
        out.identity = ec ? out.path : native_policy::path_utf8(canonical);
        out.stamp = component_file_stamp(mtime, size);
    } else if (size > 0) {
        const std::string digest = file_content_sha256(absolute, size, mtime);
        if (!digest.empty()) out.row["sha256"] = digest;
    }
    return out;
}

static json component_fingerprints(const json& doc, const std::string& base_dir, bool use_live) {
    json fp = json::array();
    const auto root = base_dir.empty() ? std::filesystem::path()
        : std::filesystem::absolute(std::filesystem::u8path(base_dir)).lexically_normal();
    // Instances of one source file share its stat and document identity. Both memos
    // live for this call only: every call still observes the files on disk afresh.
    std::map<std::string, SourceFile> files;
    std::map<std::string, const SourceFile*> by_stored;
    auto append_path = [&](const std::string& source_path, SourceFile* inspected = nullptr) {
        auto [file, fresh] = files.try_emplace(source_path);
        if (fresh) file->second = inspected ? std::move(*inspected) : inspect_source(source_path, root);
        by_stored.emplace(file->second.row["path"].get_ref<const std::string&>(), &file->second);
        fp.push_back(file->second.row);
    };
    auto append_components = [&](const json& assembly, const std::string& directory) {
        const auto components = assembly.find("components");
        if (components != assembly.end() && components->is_array() && !components->empty()) {
            // Finding the project folder looks for its markers in every parent folder, and a
            // part has no components to resolve against it.
            const auto project_root = assembly_project_root(assembly, directory);
            // Resolving a moved relative source may probe several folders. Components with
            // the same reference share that, and different files are looked up together: an
            // assembly of hundreds of parts otherwise waits for the disk once per part.
            struct Source {
                const json* component;
                std::string path;
                SourceFile file;
                std::exception_ptr error;
            };
            std::vector<Source> sources;
            std::map<std::pair<std::string, std::string>, std::size_t> known;
            std::vector<std::size_t> used;
            for (const json& c : *components) {
                if (c.value("suppressed", false)) continue;
                std::pair<std::string, std::string> key;
                const auto source = c.find("source");
                if (source != c.end() && source->is_object())
                    key = {source->value("path", std::string()), source->value("project_path", std::string())};
                const auto [at, fresh] = known.try_emplace(std::move(key), sources.size());
                if (fresh) sources.push_back({&c, {}, {}, nullptr});
                used.push_back(at->second);
            }
            const auto open_documents = AssemblySourceScope::current();
            const auto inspect = [&](int i) {
                Source& source = sources[i];
                try {
                    AssemblySourceScope scope(open_documents);
                    source.path = component_load_path(*source.component, directory, project_root);
                    if (!source.path.empty()) source.path = resolve_source_path(source.path, directory);
                    source.file = inspect_source(source.path, root);
                } catch (...) { source.error = std::current_exception(); }
            };
            const int count = static_cast<int>(sources.size());
            pool::shared().parallel_for(count, inspect, 1 + count / 8);
            for (const std::size_t i : used) {
                if (sources[i].error) std::rethrow_exception(sources[i].error);
                append_path(sources[i].path, &sources[i].file);
            }
        }
        for (const auto& path : external_import_paths(assembly))
            append_path(resolve_source_path(path, {}));
    };
    append_components(doc, base_dir);
    // Keep the original direct-component rows first, then append descendant rows in
    // breadth-first order. A child assembly's own mtime cannot fingerprint its sources.
    // A file symlink can open the same JSON in different relative-source directories.
    // Visit each canonical file + canonical parent context once; directory aliases
    // collapse, but distinct adjacent part files remain independent dependencies.
    std::set<std::pair<std::string, std::string>> visited;
    std::map<std::string, std::string> canonical_folders;
    // Per resolved path: the identity columns its first row received. A repeated path
    // has the same canonical file + parent context, so it is never a first visit.
    struct Identity { bool read = false; json doc_hash; bool live_unsaved = false; };
    std::map<std::string, Identity> identities;
    for (size_t i = 0; i < fp.size(); ++i) {
        const auto& stored = fp[i].at("path").get_ref<const std::string&>();
        if (stored.empty()) continue;
        auto [known, fresh] = identities.try_emplace(stored);
        if (!fresh) {
            if (known->second.read) fp[i]["doc_hash"] = known->second.doc_hash;
            if (known->second.live_unsaved) fp[i]["live_unsaved"] = true;
            continue;
        }
        const SourceFile& file = *by_stored.at(stored);
        const std::string& identity = file.identity;
        if (identity.empty()) continue;
        auto [folder, new_folder] = canonical_folders.try_emplace(file.folder);
        if (new_folder) {
            std::error_code ec;
            const auto canonical = std::filesystem::weakly_canonical(std::filesystem::u8path(file.folder), ec);
            folder->second = ec ? file.folder : native_policy::path_utf8(canonical);
        }
        const bool first_visit = visited.emplace(identity, folder->second).second;
        try {
            const auto live = use_live && !native_policy::recomputing_cache
                                  ? current_assembly_source(identity) : nullptr;
            const auto child = live ? live->document : component_document(identity, file.stamp);
            fp[i]["doc_hash"] = live ? live->doc_hash : component_document_hash(identity, *child, file.stamp);
            known->second.read = true;
            known->second.doc_hash = fp[i]["doc_hash"];
            if (live && live->unsaved) fp[i]["live_unsaved"] = known->second.live_unsaved = true;
            if (first_visit)
                append_components(*child, file.folder);
        } catch (...) {
            // Missing/unreadable sources retain their direct row (including zero size/mtime).
            // Compilation reports their component error; fingerprinting never hides them.
        }
    }
    return fp;
}

json asm_component_fingerprints(const json& doc, const std::string& base_dir) {
    return component_fingerprints(doc, base_dir, false);
}

json asm_live_component_fingerprints(const json& doc, const std::string& base_dir) {
    return component_fingerprints(doc, base_dir, true);
}

bool asm_fingerprint_rows_same(const json& now, const json& saved) {
    if (!now.is_object() || !saved.is_object()) return false;
    const auto same = [&](const char* key) {
        static const json missing;
        const auto a = now.find(key), b = saved.find(key);
        return (a == now.end() ? missing : *a) == (b == saved.end() ? missing : *b);
    };
    if (!same("path")) return false;
    const auto now_hash = now.find("doc_hash");
    const auto saved_hash = saved.find("doc_hash");
    if (now_hash != now.end() && saved_hash != saved.end()) return *now_hash == *saved_hash;
    // Older disk fingerprints may lack hashes. They cannot certify a live
    // unsaved source, even if the unchanged disk stamp happens to match.
    if (now.value("live_unsaved", false) || saved.value("live_unsaved", false)) return false;
    if (!same("size")) return false;
    const auto now_sha = now.find("sha256");
    const auto saved_sha = saved.find("sha256");
    if (now_sha != now.end() && saved_sha != saved.end()) return *now_sha == *saved_sha;
    return same("mtime");
}

static bool fingerprints_match(const json& now, const json& fp) {
    if (!fp.is_array() || now.size() != fp.size()) return false;
    for (std::size_t i = 0; i < now.size(); ++i)
        if (!asm_fingerprint_rows_same(now[i], fp[i])) return false;
    return true;
}

bool asm_fingerprints_match(const json& doc, const std::string& base_dir, const json& fp) {
    try {
        return fingerprints_match(asm_component_fingerprints(doc, base_dir), fp);
    } catch (...) {
        return false;
    }
}

bool asm_live_fingerprints_match(const json& doc, const std::string& base_dir, const json& fp) {
    try {
        return fingerprints_match(asm_live_component_fingerprints(doc, base_dir), fp);
    } catch (...) {
        return false;
    }
}

ExplodePlan authored_explode_plan(const json& doc) {
    ExplodePlan plan;
    if (!doc.contains("explode") || !doc["explode"].is_array()) return plan;
    for (const json& step : doc["explode"]) {
        Eigen::Vector3d vec(0, 0, 0);
        if (step.contains("vector") && step["vector"].is_array() && step["vector"].size() == 3)
            vec = Eigen::Vector3d(step["vector"][0].get<double>(), step["vector"][1].get<double>(),
                                  step["vector"][2].get<double>());
        const double n = vec.norm();
        if (n > 1e-9) vec *= step.value("distance", 0.0) / n;
        const int stage = std::clamp(step.value("stage", 0), 0, 9999);
        plan.stages = std::max(plan.stages, stage + 1);
        plan.parts[step.value("component", std::string())].push_back({stage, vec});
    }
    plan.parents = explode_parents(plan.parts);
    return plan;
}

namespace {
// The directions a part's faces suggest: axes of its round faces, normals of its flat faces
// that no world axis already covers. Local frame, one per distinct line or plane.
std::vector<ExplodeGuide> explode_guides(const TopoDS_Shape& shape) {
    constexpr std::size_t kLimit = 256;
    std::vector<ExplodeGuide> out;
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    for (int i = 1; i <= faces.Extent() && out.size() < kLimit; ++i) {
        const TopoDS_Face face = TopoDS::Face(faces(i));
        ExplodeGuide g;
        gp_Pnt p;
        gp_Dir d;
        try {
            const BRepAdaptor_Surface surf(face, Standard_False);
            switch (surf.GetType()) {
                case GeomAbs_Cylinder:
                    p = surf.Cylinder().Location();
                    d = surf.Cylinder().Axis().Direction();
                    g.radius = surf.Cylinder().Radius();
                    break;
                case GeomAbs_Cone:
                    p = surf.Cone().Location();
                    d = surf.Cone().Axis().Direction();
                    g.radius = std::max(surf.Cone().RefRadius(), 1e-3);
                    break;
                case GeomAbs_Torus:
                    p = surf.Torus().Location();
                    d = surf.Torus().Axis().Direction();
                    g.radius = surf.Torus().MajorRadius();
                    break;
                case GeomAbs_Plane:
                    p = surf.Plane().Location();
                    d = surf.Plane().Axis().Direction();
                    if (!surf.Plane().Direct()) d.Reverse();
                    if (face.Orientation() == TopAbs_REVERSED) d.Reverse();
                    break;
                default: continue;
            }
        } catch (const Standard_Failure&) {
            continue;
        }
        g.point = Eigen::Vector3d(p.X(), p.Y(), p.Z());
        g.direction = Eigen::Vector3d(d.X(), d.Y(), d.Z());
        const bool known = std::any_of(out.begin(), out.end(), [&](const ExplodeGuide& o) {
            const double c = o.direction.dot(g.direction);
            const Eigen::Vector3d between = g.point - o.point;
            return g.radius > 0.0 ? std::abs(o.radius - g.radius) < 1e-6 && std::abs(c) > 1.0 - 1e-9 &&
                                        between.cross(o.direction).norm() < 1e-6
                                  : o.radius <= 0.0 && c > 1.0 - 1e-9 && std::abs(between.dot(o.direction)) < 1e-6;
        });
        if (!known) out.push_back(g);
    }
    return out;
}
}  // namespace

ExplodePlan auto_explode_plan(
    const AssemblyResult& r, double spacing,
    const std::function<std::shared_ptr<const aicm::AicmBody>(const AsmBodyOut&)>& mesh) {
    std::vector<ExplodeInput> parts;
    std::map<std::string, std::size_t> index;
    std::map<const void*, std::vector<ExplodeGuide>> guides;
    for (const AsmBodyOut& body : r.bodies) {
        if (body.shape_local.IsNull()) continue;
        std::shared_ptr<const aicm::AicmBody> local;
        try {
            local = mesh(body);
        } catch (...) {  // a body that cannot be meshed is not on screen either
        }
        if (!local || local->idx.empty()) continue;
        const auto [it, added] = index.emplace(body.component_id, parts.size());
        if (added) {
            parts.emplace_back();
            parts.back().id = body.component_id;
        }
        ExplodeInput& part = parts[it->second];
        const gp_Trsf t = placed_world_trsf(body);
        ExplodePiece piece;
        piece.pos = local->pos.shared();
        piece.idx = local->idx.shared();
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col < 3; ++col) piece.linear(row, col) = t.Value(row + 1, col + 1);
            piece.origin[row] = t.Value(row + 1, 4);
        }
        // Two placements of one part share its topology.
        const void* source = body.shape_local.TShape().get();
        part.kind += std::to_string(reinterpret_cast<std::uintptr_t>(source)) + ";";
        const auto found = guides.find(source);
        const auto& own = found != guides.end()
            ? found->second : guides.emplace(source, explode_guides(body.shape_local)).first->second;
        const double scale = std::abs(t.ScaleFactor());
        for (ExplodeGuide g : own) {
            g.point = piece.linear * g.point + piece.origin;
            g.direction = (piece.linear * g.direction).normalized();
            g.radius *= scale;
            if (g.radius > 0.0 || g.direction.cwiseAbs().maxCoeff() < 1.0 - 1e-6) part.guides.push_back(g);
        }
        part.pieces.push_back(std::move(piece));
    }
    // Axes the mates name, wherever a face does not already say so.
    for (const auto& [mate_id, refs] : r.mate_geometry) {
        (void)mate_id;
        std::vector<std::pair<std::size_t, ExplodeGuide>> pair;
        for (const AsmMateRefGeom& ref : refs) {
            const auto part = index.find(ref.component);
            const auto at = r.transforms.find(ref.component);
            if (ref.geom.kind != "axis" || part == index.end() || at == r.transforms.end() ||
                at->second.size() != 16)
                continue;
            const auto& m = at->second;
            const auto turn = [&](const Eigen::Vector3d& v, double w) {
                return Eigen::Vector3d(m[0] * v.x() + m[1] * v.y() + m[2] * v.z() + w * m[3],
                                       m[4] * v.x() + m[5] * v.y() + m[6] * v.z() + w * m[7],
                                       m[8] * v.x() + m[9] * v.y() + m[10] * v.z() + w * m[11]);
            };
            ExplodeGuide g;
            g.point = turn(ref.geom.point, 1.0);
            g.direction = turn(ref.geom.direction, 0.0);
            if (g.direction.norm() < 1e-9) continue;
            g.direction.normalize();
            g.radius = 1.0;
            pair.emplace_back(part->second, g);
        }
        if (pair.size() == 2)
            for (const auto& [part, g] : pair) parts[part].guides.push_back(g);
    }
    return plan_explode(parts, spacing, [](int n, const std::function<void(int)>& body) {
        pool::shared().parallel_for(n, body);
    });
}

gp_Trsf placed_world_trsf(const AsmBodyOut& body,
                          const std::optional<Eigen::Vector3d>& explode_offset) {
    gp_Trsf t = trsf_from_xform16(body.transform);
    if (explode_offset && explode_offset->cwiseAbs().maxCoeff() > 1e-9) {
        gp_Trsf shift;
        shift.SetTranslation(
            gp_Vec((*explode_offset)[0], (*explode_offset)[1], (*explode_offset)[2]));
        t = shift * t;  // Pos(off) * shape (explode applied in world)
    }
    return t;
}

namespace {
// Copies of parts at placements that are not quite rigid (a transform typed with six decimals
// scales the part a little). A new copy per call was a new shape: nothing remembered about the
// last one, from its mesh to its checked pairs, could be used again.
struct ScaledCopy {
    TopoDS_Shape source, copy;
    gp_Trsf placement;
    std::uint64_t used = 0;
};
constexpr std::size_t kScaledCopyLimit = 128;
std::mutex g_scaled_mtx;
std::vector<ScaledCopy> g_scaled_copies;
std::uint64_t g_scaled_clock = 0;  // protected by g_scaled_mtx

ScaledCopy* find_scaled_copy(const TopoDS_Shape& source, const gp_Trsf& t) {  // under g_scaled_mtx
    for (ScaledCopy& known : g_scaled_copies) {
        bool same = known.source.IsEqual(source);
        for (int row = 1; same && row <= 3; ++row)
            for (int col = 1; same && col <= 4; ++col)
                same = known.placement.Value(row, col) == t.Value(row, col);
        if (same) return &known;
    }
    return nullptr;
}

TopoDS_Shape scaled_copy(const TopoDS_Shape& source, const gp_Trsf& t) {
    {
        std::lock_guard<std::mutex> lock(g_scaled_mtx);
        if (ScaledCopy* known = find_scaled_copy(source, t)) {
            known->used = ++g_scaled_clock;
            return known->copy;
        }
    }
    const TopoDS_Shape copy = BRepBuilderAPI_Transform(source, t, true).Shape();
    std::lock_guard<std::mutex> lock(g_scaled_mtx);
    if (ScaledCopy* known = find_scaled_copy(source, t)) return known->copy;
    // A source nobody else holds belongs to a closed or changed part.
    g_scaled_copies.erase(std::remove_if(g_scaled_copies.begin(), g_scaled_copies.end(),
        [](const ScaledCopy& c) { return c.source.TShape()->GetRefCount() == 1; }),
        g_scaled_copies.end());
    if (g_scaled_copies.size() >= kScaledCopyLimit)
        g_scaled_copies.erase(std::min_element(
            g_scaled_copies.begin(), g_scaled_copies.end(),
            [](const ScaledCopy& a, const ScaledCopy& b) { return a.used < b.used; }));
    g_scaled_copies.push_back({source, copy, t, ++g_scaled_clock});
    return copy;
}
}  // namespace

TopoDS_Shape placed_world_shape(const AsmBodyOut& body,
                                const std::optional<Eigen::Vector3d>& explode_offset) {
    gp_Trsf t = placed_world_trsf(body, explode_offset);
    // Rigid placement via TopLoc_Location — NO geometry copy. BRepBuilderAPI_Transform with
    // copy=true minted fresh TShapes for every placement, so OCCT's per-face triangulation
    // cache could never hit and the whole assembly re-meshed on every open/re-solve/explode
    // (measured 50%+ of assembly-open time in BRepMesh). Mate transforms are rigid, so a
    // Moved() location is exact; anything non-rigid (scale/mirror) keeps the copying path.
    if (std::abs(t.ScaleFactor() - 1.0) < 1e-12 && !t.IsNegative())
        return body.shape_local.Moved(TopLoc_Location(t));
    // An explode offset changes with every step of the slider: not worth keeping.
    if (explode_offset) return BRepBuilderAPI_Transform(body.shape_local, t, true).Shape();
    return scaled_copy(body.shape_local, t);
}

namespace {
// A native part component compiled WITH owner attribution, for assembly pick resolution.
// The normal component load path is geometry-only (and may come straight from cache.brep),
// so it never carries owners; compile the same live or disk document lazily on the
// first pick, keyed by the same recursive source identity as the geometry.
struct ComponentOwners {
    std::vector<TopoDS_Shape> shapes;
    std::vector<std::map<int, std::string>> faces, edges;
    // Answers already found for one local shape, by topology ID: the placed copies of a
    // component share it, and tracing an element measures it twice.
    struct Answers {
        TopoDS_Shape shape;
        std::map<int, std::string> owner;
    };
    mutable std::mutex answers_mtx;
    mutable Answers face_answers, edge_answers;
};
// Room for the distinct parts of a large assembly: queries visit every part in turn, so one
// part too many made each of them compile again on the next query.
constexpr std::size_t kOwnerCacheLimit = 128;
std::mutex g_owner_mtx;
std::map<std::string, std::pair<std::uint64_t, std::shared_ptr<const ComponentOwners>>>
    g_owner_cache;
std::uint64_t g_owner_clock = 0;  // protected by g_owner_mtx

std::shared_ptr<const ComponentOwners> component_owners(const std::string& abspath) {
    const std::string canonical = canonical_component_path(abspath);
    const auto live = native_policy::recomputing_cache ? nullptr : current_assembly_source(canonical);
    const std::string key = component_cache_key(abspath, live);
    {
        std::lock_guard<std::mutex> lock(g_owner_mtx);
        auto it = g_owner_cache.find(key);
        if (it != g_owner_cache.end()) {
            it->second.first = ++g_owner_clock;
            return it->second.second;
        }
    }
    const auto doc = live ? live->document : component_document(abspath);
    if (doc->value("schema", std::string()) == "aicad.asm/1") return nullptr;
    const json env = env_from_doc(*doc);
    // Seed from the part's saved build checkpoints (they carry the owner maps), as opening
    // the part does. A cold compile re-runs every feature, including the fillet
    // self-intersection checks, and held the assembly's pick for a minute.
    const auto seeded = component_saved_checkpoints(abspath, *doc, ::geom::DisplayQuality::Fine);
    CompileResult r = seeded
        ? compile_document(*doc, env, seeded.get(), ::geom::DisplayQuality::Fine,
                           /*with_display=*/true, /*with_owners=*/true)
        : compile_document(*doc, env, nullptr, ::geom::DisplayQuality::Fine, false,
                           /*with_owners=*/true);
    if (r.shape_face_owners.size() != r.shapes.size() ||
        r.shape_edge_owners.size() != r.shapes.size())
        return nullptr;
    auto owners = std::make_shared<ComponentOwners>();
    owners->shapes = std::move(r.shapes);
    owners->faces = std::move(r.shape_face_owners);
    owners->edges = std::move(r.shape_edge_owners);
    std::lock_guard<std::mutex> lock(g_owner_mtx);
    g_owner_cache[key] = {++g_owner_clock, owners};
    while (g_owner_cache.size() > kOwnerCacheLimit) {
        auto oldest = std::min_element(g_owner_cache.begin(), g_owner_cache.end(),
            [](const auto& a, const auto& b) { return a.second.first < b.second.first; });
        g_owner_cache.erase(oldest);
    }
    return owners;
}

// Area (face) / length (edge) + centroid: enough to confirm two shapes are the same
// face/edge of the same compiled part without trusting index order alone.
struct TopoProbe {
    double measure = 0.0;
    gp_Pnt centroid;
};
TopoProbe topo_probe(const TopoDS_Shape& s, bool face) {
    GProp_GProps g;
    if (face) BRepGProp::SurfaceProperties(s, g);
    else BRepGProp::LinearProperties(s, g);
    return {g.Mass(), g.CentreOfMass()};
}
bool same_probe(const TopoProbe& a, const TopoProbe& b, double diag) {
    return std::abs(a.measure - b.measure) <= 1e-6 * std::max(1.0, std::abs(a.measure)) &&
           a.centroid.Distance(b.centroid) <= 1e-6 * std::max(1.0, diag);
}
}  // namespace

void drop_component_copies() {
    {
        std::lock_guard<std::mutex> lock(g_owner_mtx);
        g_owner_cache.clear();
    }
    std::lock_guard<std::mutex> lock(g_scaled_mtx);
    g_scaled_copies.clear();
}

std::shared_ptr<CompileCache> component_saved_checkpoints(const std::string& abspath,
                                                          const json& doc,
                                                          ::geom::DisplayQuality quality) {
    try {
        const StepPlusDoc file = stepplus_open(abspath);
        const auto ck = file.extra.find("cache.ckpt");
        if (ck == file.extra.end() || !stepplus_cache_verified(file.doc, file.extra))
            return nullptr;
        json report;
        return compile_cache_decode(ck->second, doc, env_from_doc(doc), quality,
                                    stepplus_cache_engine_key(), nullptr, report,
                                    /*verified=*/true);
    } catch (...) {
        return nullptr;  // unreadable cache: the caller compiles cold
    }
}

std::vector<std::string> component_pick_owners(const json& asm_doc, const std::string& base_dir,
    const AsmBodyOut& body, const std::string& kind, std::vector<int> topo_ids) {
    std::vector<std::string> out(topo_ids.size());
    if ((kind != "face" && kind != "edge") || body.shape_local.IsNull() || topo_ids.empty())
        return out;
    const bool face = kind == "face";
    const TopAbs_ShapeEnum te = face ? TopAbs_FACE : TopAbs_EDGE;
    // A pattern instance "<cid>#k" is a placed copy of its seed component.
    const std::string cid = body.component_id.substr(0, body.component_id.find('#'));
    std::string path;
    if (asm_doc.contains("components") && asm_doc["components"].is_array())
        for (const json& c : asm_doc["components"])
            if (c.is_object() && c.value("id", std::string()) == cid)
                path = component_load_path(c, base_dir, assembly_project_root(asm_doc, base_dir));
    if (path.empty()) return out;
    if (!native_policy::rooted() && chudware::util::networkRefRefused(
                                        resolve_source_path(path, base_dir),
                                        std::filesystem::u8path(base_dir)))
        return out;
    try {
        const std::string abspath = absolute_source_path(path, base_dir);
        const std::string low = lower(abspath);
        if (!ends_with(low, ".step+") && !ends_with(low, ".stepplus")) return out;
        const auto owners = component_owners(abspath);
        if (!owners || owners->shapes.empty()) return out;
        const std::vector<int> asked = topo_ids;
        auto& answers = face ? owners->face_answers : owners->edge_answers;
        bool open = false;
        {
            std::lock_guard<std::mutex> lock(owners->answers_mtx);
            const bool same = answers.shape.IsEqual(body.shape_local);
            for (std::size_t i = 0; i < topo_ids.size(); ++i) {
                const auto known = answers.owner.find(topo_ids[i]);
                if (same && known != answers.owner.end()) {
                    out[i] = known->second;
                    topo_ids[i] = 0;
                } else {
                    open = true;
                }
            }
        }
        if (!open) return out;

        TopTools_IndexedMapOfShape picked_map;
        TopExp::MapShapes(body.shape_local, te, picked_map);
        // shape_local is compound_of(the component's bodies): the body itself for one body,
        // else a compound whose children are the bodies in compile order.
        std::vector<TopoDS_Shape> bodies;
        if (owners->shapes.size() == 1) {
            bodies.push_back(body.shape_local);
        } else {
            for (TopoDS_Iterator it(body.shape_local); it.More(); it.Next())
                bodies.push_back(it.Value());
        }
        if (bodies.size() != owners->shapes.size()) return out;
        for (std::size_t bi = 0; bi < bodies.size(); ++bi) {
            TopTools_IndexedMapOfShape local, compiled;
            if (bodies.size() > 1) TopExp::MapShapes(bodies[bi], te, local);
            const auto& om = (face ? owners->faces : owners->edges)[bi];
            std::vector<std::optional<TopoProbe>> probes;
            double diag = 0.0;
            // Compare in the component's local coordinates. A differently ordered
            // saved B-rep may require a search, so probe compiled geometry lazily.
            auto matches = [&](int j, const TopoProbe& want) {
                if (!probes[j]) probes[j] = topo_probe(compiled.FindKey(j), face);
                return same_probe(want, *probes[j], diag);
            };
            for (std::size_t i = 0; i < topo_ids.size(); ++i) {
                const int id = topo_ids[i];
                if (id < 1 || id > picked_map.Extent()) continue;
                const TopoDS_Shape& picked = picked_map.FindKey(id);
                const int li = bodies.size() == 1 ? id : local.FindIndex(picked);
                if (li == 0) continue;
                topo_ids[i] = 0;  // first containing body, even when no owner is known
                if (om.empty()) continue;
                if (probes.empty()) {
                    TopExp::MapShapes(owners->shapes[bi], te, compiled);
                    diag = bbox_diag({owners->shapes[bi]});
                    probes.resize(compiled.Extent() + 1);
                }
                try {
                    const TopoProbe want = topo_probe(picked, face);
                    int match = 0;
                    if (li <= compiled.Extent() && matches(li, want)) {
                        match = li;
                    } else {
                        // Index order disagreed. Accept only a unique geometric match.
                        for (int j = 1; j <= compiled.Extent(); ++j) {
                            if (!matches(j, want)) continue;
                            if (match != 0) { match = 0; break; }
                            match = j;
                        }
                    }
                    if (match == 0) continue;
                    const auto it = om.find(match);
                    if (it != om.end())
                        out[i] = it->second.substr(0, it->second.find('#'));  // split piece
                } catch (...) {
                    // An unmeasurable pick must not discard the remaining owners.
                }
            }
        }
        std::lock_guard<std::mutex> lock(owners->answers_mtx);
        if (!answers.shape.IsEqual(body.shape_local)) answers = {body.shape_local, {}};
        for (std::size_t i = 0; i < asked.size(); ++i) answers.owner.emplace(asked[i], out[i]);
    } catch (...) {
        // An unreadable or uncompilable component has no owner to report.
    }
    return out;
}

}  // namespace chudware::doc
