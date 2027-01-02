// Stateful 2D DrawingSession — see drawing_session.h. Port of the stateful half of
// engine/doc/drawing.py over the EXISTING HLR projection (doc/drawing.cpp).

#include "doc/drawing_session.h"

#include "doc/native_policy.h"
#include "util/platform_paths.h"
#include "util/portable_ref.h"
#include "util/readable_id.h"
#include <algorithm>
#include <limits>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <Bnd_Box.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax3.hxx>
#include <gp_Circ.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include "doc/annot_draw.h"  // compile_annotation / compile_hatch (shared primitives)
#include "doc/assembly.h"  // compile_assembly / placed_world_shape (multi-body / asm sourcing)
#include "doc/document.h"
#include "doc/drawing.h"
#include "doc/past_meshes.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/session.h"  // OpError
#include "doc/stepplus.h"
#include "util/expr.h"

using nlohmann::json;

namespace chudware::doc {

namespace {

#ifndef CHUDWARE_PI
#define CHUDWARE_PI 3.14159265358979323846
#endif

constexpr const char* kSchemaDrawing = "aicad.drawing/1";

// ISO 216 + ANSI Y14.1 sheet sizes in mm (drawing.py SHEET_DIMS_MM), landscape (w >= h).
// A trailing "P" selects the portrait orientation of the same paper ("A4P" = 210 x 297).
std::array<double, 2> sheet_dims(const std::string& size) {
    static const std::map<std::string, std::array<double, 2>> dims = {
        {"A4", {297.0, 210.0}},  {"A3", {420.0, 297.0}},  {"A2", {594.0, 420.0}},
        {"A1", {841.0, 594.0}},  {"A0", {1189.0, 841.0}}, {"A", {279.4, 215.9}},
        {"B", {431.8, 279.4}},   {"C", {558.8, 431.8}},   {"D", {863.6, 558.8}},
        {"E", {1117.6, 863.6}},
    };
    auto it = dims.find(size);
    if (it != dims.end()) return it->second;
    if (size.size() >= 2 && size.back() == 'P') {
        auto base = dims.find(size.substr(0, size.size() - 1));
        if (base != dims.end()) return {base->second[1], base->second[0]};
    }
    return {0.0, 0.0};
}

// Canonical sheet key: "a4 portrait" / "A4-Portrait" / "a4p" -> "A4P"; "A3 landscape" -> "A3".
std::string canon_sheet_size(const std::string& raw) {
    std::string s;
    for (char ch : raw)
        if (!std::isspace(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_')
            s.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    auto strip = [&](const char* suffix, const char* repl) {
        const std::string suf = suffix;
        if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0)
            s = s.substr(0, s.size() - suf.size()) + repl;
    };
    strip("PORTRAIT", "P");
    strip("LANDSCAPE", "");
    return s;
}

// ----------------------------------------------------------------- standard drawing scales
// The preferred drawing scales (ISO 5455 / ASME Y14.1), descending. A drawing is laid out at
// ONE of these so the title-block "SCALE" reads conventionally (e.g. 2:1, 1:1, 1:50) instead of
// an arbitrary fraction. Used by D5 auto-scale: pick the LARGEST standard scale whose scaled
// part footprint still fits the available view area (so the part fills the sheet without
// overflowing). Range spans 100:1 (tiny parts) down to 1:1000 (very large parts).
const std::vector<double>& standard_scales() {
    static const std::vector<double> k = {
        100.0, 50.0, 20.0, 10.0, 5.0, 2.0, 1.0,
        1.0 / 2, 1.0 / 5, 1.0 / 10, 1.0 / 20, 1.0 / 50,
        1.0 / 100, 1.0 / 200, 1.0 / 500, 1.0 / 1000,
    };
    return k;
}

// Snap an ideal (continuous) scale DOWN to the nearest standard scale that does not exceed it,
// so the scaled part is guaranteed to still fit the area `ideal` was sized for (we never round a
// scale UP past what fits). Clamped to the table's extremes.
double snap_scale_down(double ideal) {
    const auto& tbl = standard_scales();
    if (ideal >= tbl.front()) return tbl.front();
    for (double s : tbl)
        if (s <= ideal + 1e-12) return s;  // first (largest) standard scale <= ideal
    return tbl.back();
}

// Human "N:1" / "1:N" scale text for the title block (matches the SCALE field convention).
std::string scale_text(double scale) {
    char buf[48];
    if (scale >= 1.0) {
        double n = scale;
        if (std::fabs(n - std::round(n)) < 1e-6) std::snprintf(buf, sizeof(buf), "%d:1", (int)std::round(n));
        else std::snprintf(buf, sizeof(buf), "%.3g:1", n);
    } else {
        double inv = 1.0 / scale;
        if (std::fabs(inv - std::round(inv)) < 1e-6) std::snprintf(buf, sizeof(buf), "1:%d", (int)std::round(inv));
        else std::snprintf(buf, sizeof(buf), "1:%.3g", inv);
    }
    return std::string(buf);
}

struct ComponentShape {
    std::string id;
    std::string name;
    std::string source;
    TopoDS_Shape shape;
};
struct ComponentViewCache {
    long source_revision = -1;
    std::string orientation;
    double scale = 0.0;
    json local_components;
};


// ----------------------------------------------------------------- session store
struct DrawingSession {
    std::string doc_id;
    std::string source_ref_id;  // LIVE source DocSession id ("doc-...") — empty = inline
    json doc;             // the aicad.drawing/1 document
    json source_doc;      // the source part tree (initial snapshot / inline fallback)
    json source_env;      // equation env for the source compile
    std::string source_path;  // a closed source's file, for the link in the drawing's own file
    std::string source_base;  // folder of a closed assembly's relative component paths
    long revision = 0;
    long source_revision = 0;
    long saved_revision = -1, saved_source_revision = -1;
    // Per-view HLR is expensive: only Auto Balloon fills this cache. Geometry is
    // stored relative to the view origin so moving the view never invalidates it.
    std::map<std::string, ComponentViewCache> component_views;
    std::string standalone_path;
    std::map<std::string, std::string> standalone_extra;
    std::string source_state = "live";
    bool source_missing = false;
    bool owns_source = false;
    // Restored with its source part and not used by any client since: closing the part
    // closes it too (reopening the part restores it again).
    bool restored_with_source = false;
    bool client_used = false;
    json cached_views;
    // Compiled source bodies keyed by the source revision. A drawing_get, an arrange or a
    // title-block edit re-uses them, so only a source edit pays for them again.
    mutable std::string shapes_key;
    mutable std::vector<TopoDS_Shape> shapes_cache;
    // Edges of the bodies in shapes_cache as selectors see them, measured when first asked for.
    struct BodyEdges {
        std::vector<TopoInfo> edges;
        double diagonal = 0.0;
    };
    mutable std::map<int, BodyEdges> body_edges;
    mutable std::string topology_key;  // the shapes_key topology_cache was indexed for
    mutable std::vector<SourceTopology> topology_cache;
    // orientation -> its lines for the source state lines_key. The layout pass and a scale
    // change draw them again without another hidden-line removal.
    mutable std::string lines_key;
    mutable std::map<std::string, std::shared_ptr<const ViewLines>> lines_cache;
    // The cut bodies and lines of the sections, by plane, for the same source state.
    mutable std::map<std::string, std::shared_ptr<const SectionCut>> cuts_cache;
    // "edges" or "faces" -> {body, index} -> owning feature, for the bodies in shapes_cache
    mutable std::map<std::string, std::map<std::pair<int, int>, std::string>> source_owners;
    // An assembly's bodies in shapes_cache: "component:<id>" -> {body, its placement}
    mutable std::map<std::string, std::pair<int, gp_Trsf>> component_places;
};

// Section results, and orthographic/pictorial ones at the view origin, keyed by the source state
// (DrawingSession::shapes_key) and orientation/scale/hidden. Shared by every drawing of that
// source: a part's drawings mostly repeat the same views, and hidden-line removal of each
// one takes seconds on a filleted part, so a part with six drawings projected each view
// two or three times on open.
std::mutex g_projection_mtx;
// Packed: a view of a large assembly is a hundred megabytes as JSON, where a point alone takes a hundred bytes.
struct PackedView {
    std::array<std::vector<double>, 2> points;       // of the visible and the hidden lines
    std::array<std::vector<std::uint32_t>, 2> ends;  // how many points each line has
    std::vector<std::uint8_t> rest;                  // CBOR
    std::uint64_t used = 0;                          // when it was last asked for
    std::size_t bytes() const {
        std::size_t n = sizeof(*this) + rest.capacity();
        for (int k : {0, 1})
            n += points[k].capacity() * sizeof(double) + ends[k].capacity() * sizeof(std::uint32_t);
        return n;
    }
};
std::map<std::string, std::shared_ptr<PackedView>> g_projection_cache;
constexpr std::size_t kProjectionCacheBytes = std::size_t{128} << 20;

std::mutex g_mtx;
// Owner-tracking for crash recovery (see force_release_drawing_lock / drawing_session.h).
// Mirrors the identical pattern in core/doc/session.cpp (DocLock / force_release_doc_lock).
// g_mtx_held is true only while a DrawingLock is alive; g_mtx_owner is meaningful only
// when held. Together they let the SEH dispatch boundary detect and drop an orphaned lock
// after a Windows structured exception (access violation) without running C++ destructors.
std::atomic<bool> g_mtx_held{false};
std::thread::id g_mtx_owner;  // guarded by g_mtx (only read/written while held)

// RAII lock for the drawing-session store. Mirrors DocLock in session.cpp exactly.
class DrawingLock {
public:
    DrawingLock() {
        g_mtx.lock();
        g_mtx_owner = std::this_thread::get_id();
        g_mtx_held.store(true, std::memory_order_release);
    }
    ~DrawingLock() {
        g_mtx_held.store(false, std::memory_order_release);
        g_mtx.unlock();
    }
    DrawingLock(const DrawingLock&) = delete;
    DrawingLock& operator=(const DrawingLock&) = delete;

private:
    UnlockedShapeUse shapes_;  // the bodies of the source document
};

std::map<std::string, DrawingSession> g_drawings;
std::atomic<unsigned long long> g_seq{1};

std::string new_drawing_id(const std::string& name) { return util::readable_id("dwg", name); }

// Drawing sessions are outside the document registry, so their source links must
// be registered explicitly. A provisional link is installed before fetching the
// source and removed on any failed creation.
class DrawingDependency {
public:
    explicit DrawingDependency(std::string id) : id_(std::move(id)) {}
    ~DrawingDependency() {
        if (active_) {
            try { doc_dep_unregister(id_, "drawing"); } catch (...) {}
        }
    }
    void register_source(const std::string& source_id, long revision) {
        if (source_id.empty()) return;
        active_ = true;
        doc_dep_register(source_id, id_, "drawing", revision);
    }
    void reset() {
        if (active_) {
            doc_dep_unregister(id_, "drawing");
            active_ = false;
        }
    }
    void release() { active_ = false; }
    DrawingDependency(const DrawingDependency&) = delete;
    DrawingDependency& operator=(const DrawingDependency&) = delete;

private:
    std::string id_;
    bool active_ = false;
};

// Keep a separate link alive across the gap between releasing DrawingLock and
// publishing the embedded source. A concurrent close or source replacement can
// remove the drawing's link, but cannot release this in-flight save's link.
class DrawingSourceSave {
public:
    explicit DrawingSourceSave(const std::string& drawing_id)
        : dependency_(drawing_id + ":save:" + std::to_string(g_seq.fetch_add(1))) {}
    ~DrawingSourceSave() {
        if (persisted_) {
            try {
                doc_mark_history_published(source_id_);
            } catch (...) {
                // If publication itself fails, retain the link rather than permit
                // cleanup of IDs already written to the archive.
                dependency_.release();
            }
        }
    }
    void protect(const std::string& source_id, long revision) {
        source_id_ = source_id;
        dependency_.register_source(source_id_, revision);
    }
    void source_written() { persisted_ = !source_id_.empty(); }
    void publish() {
        if (persisted_) {
            doc_mark_history_published(source_id_);
            persisted_ = false;
        }
    }

private:
    DrawingDependency dependency_;
    std::string source_id_;
    bool persisted_ = false;
};

class DrawingOnFailure {
public:
    explicit DrawingOnFailure(const std::string& id) : id_(id) {}
    ~DrawingOnFailure() {
        if (active_) {
            try { drawing_close(id_); } catch (...) {}
        }
    }
    void release() { active_ = false; }
    DrawingOnFailure(const DrawingOnFailure&) = delete;
    DrawingOnFailure& operator=(const DrawingOnFailure&) = delete;

private:
    const std::string& id_;
    bool active_ = true;
};

class EmbeddedSourceOnFailure {
public:
    EmbeddedSourceOnFailure(const std::string& id, bool active) : id_(id), active_(active) {}
    ~EmbeddedSourceOnFailure() {
        if (active_) {
            try { doc_close(id_); } catch (...) {}
        }
    }
    void release() { active_ = false; }
    EmbeddedSourceOnFailure(const EmbeddedSourceOnFailure&) = delete;
    EmbeddedSourceOnFailure& operator=(const EmbeddedSourceOnFailure&) = delete;

private:
    const std::string& id_;
    bool active_;
};

DrawingSession& require_session(const std::string& doc_id) {
    auto it = g_drawings.find(doc_id);
    if (it == g_drawings.end())
        throw OpError("unknown_doc", "no open drawing '" + doc_id + "'", {{"doc_id", doc_id}});
    return it->second;
}

json blank_drawing(const std::string& name, const std::string& source_doc_id) {
    return json{
        {"schema", kSchemaDrawing},
        {"id", std::string("drawing-") + std::to_string(g_seq.fetch_add(1))},
        {"name", name},
        {"units", {{"system", "MMGS"}}},
        {"source", source_doc_id},
        {"active_sheet", "s1"},
        {"sheets", json::array({json{{"id", "s1"}, {"name", "Sheet 1"}, {"size", "A3"},
                                      {"views", json::array()}, {"tables", json::array()}}})},
    };
}

// Forget the projections of a source ("doc-a:") or of one state of it, apart from those of the
// state `keep`.
void forget_projections(const std::string& prefix, const std::string& keep = {}) {
    std::lock_guard<std::mutex> lock(g_projection_mtx);
    for (auto it = g_projection_cache.lower_bound(prefix);
         it != g_projection_cache.end() && it->first.compare(0, prefix.size(), prefix) == 0;)
        if (!keep.empty() && it->first.compare(0, keep.size(), keep) == 0) ++it;
        else it = g_projection_cache.erase(it);
}

// ----------------------------------------------------------------- source geometry
// Compile the source tree into its surviving solid bodies (drawing.py _source_shapes).
// When the drawing references a LIVE source session (source_ref_id), re-pull that
// session's CURRENT tree on every fetch so the drawing stays associative to the part
// the user is editing — exactly like the Python oracle pulling the open source session.
// If that session is gone (closed), fall back to the last good inline snapshot. With no
// ref id, recompile the fixed inline tree (the stateless probe / parity path).
//
// EVERY body of the source goes into the SAME returned vector so each projected view
// receives the WHOLE part in the shared world frame — project_view HLR-adds all of them,
// so front/top/iso each show the complete model exactly like the 3D viewport (D10). A
// multi-body PART naturally yields all its surviving solids from compile_document; an
// ASSEMBLY source (schema aicad.asm/1) is NOT a feature tree — compile_document would
// ignore its components and project nothing — so it is resolved through compile_assembly
// and each component world-placed (placed_world_shape), the same geometry the viewport
// tessellates. Component-load failures degrade gracefully (fewer bodies), never throw.
std::vector<TopoDS_Shape> source_shapes(const DrawingSession& s,
                                       std::vector<ComponentShape>* components = nullptr) {
    json tree = s.source_doc;
    json env = s.source_env;
    long rev = s.source_revision;
    std::string ref = "inline";
    std::string component_base = s.source_base;  // folder for relative component sources
    if (!s.source_ref_id.empty()) {
        json live = doc_live_source(s.source_ref_id);
        if (live.is_object() && live.contains("tree")) {
            tree = live["tree"];
            env = live.value("env", json::object());
            rev = live.value("revision", 0L);
            ref = s.source_ref_id;
            component_base.clear();
            if (live.contains("component_source_base") &&
                live["component_source_base"].is_string())
                component_base = live["component_source_base"].get<std::string>();
        }
    }
    const std::string state = ":" + std::to_string(rev) + ":" +
                              std::to_string(std::hash<std::string>{}(tree.dump() + env.dump()));
    // A source that closed as the drawing last saw it: its bodies and lines still hold.
    if (ref == "inline" && !s.source_ref_id.empty() && s.source_ref_id + state == s.shapes_key)
        ref = s.source_ref_id;
    const std::string key = ref + state;
    if (!components && key == s.shapes_key) return s.shapes_cache;
    std::vector<TopoDS_Shape> out;
    std::map<std::string, std::pair<int, gp_Trsf>> places;
    json owners = json::object();
    // Assembly source: resolve + mate-solve its components and return every world-placed
    // body so all of them superimpose in each view (one combined projection per orientation).
    if (tree.is_object() && tree.value("schema", std::string()) == "aicad.asm/1") {
        try {
            AssemblyResult ares = compile_assembly(tree, component_base);
            out.reserve(ares.bodies.size());
            std::map<std::string, std::string> sources;
            if (components) {
                components->clear();
                components->reserve(ares.bodies.size());
                for (const json& c : tree.value("components", json::array()))
                    sources[c.value("id", std::string())] =
                        c.value("source", json::object()).value("path", std::string());
            }
            for (const AsmBodyOut& b : ares.bodies) {
                TopoDS_Shape world = placed_world_shape(b);
                if (world.IsNull()) continue;
                out.push_back(world);
                if (!b.component_id.empty()) {
                    const int body = static_cast<int>(out.size());
                    json& owner = owners["component:" + b.component_id];
                    places["component:" + b.component_id] = {body, placed_world_trsf(b)};
                    if (!owner.contains("edges")) owner["edges"] = json::array();
                    if (!owner.contains("faces")) owner["faces"] = json::array();
                    TopTools_IndexedMapOfShape edges;
                    TopExp::MapShapes(world, TopAbs_EDGE, edges);
                    for (int edge = 1; edge <= edges.Extent(); ++edge)
                        owner["edges"].push_back(json::array({body, edge}));
                    int face = 0;
                    for (TopExp_Explorer exp(world, TopAbs_FACE); exp.More(); exp.Next())
                        owner["faces"].push_back(json::array({body, ++face}));
                }
                if (components) {
                    const std::string seed = b.component_id.substr(0, b.component_id.find('#'));
                    components->push_back({b.component_id, b.name, sources[seed], world});
                }
            }
        } catch (...) { /* unresolved source projects as an empty view */ }
    } else if (ref != "inline" && doc_live_part_shapes(ref, rev, out, owners)) {
        // The open part's own build (restored from its .step+ cache or already compiled).
    } else {
        CompileResult res = compile_document(tree, env.is_null() ? json::object() : env);
        if (!res.ok) {
            json failed = json::array();
            for (const auto& status : res.statuses)
                if (!status.ok) failed.push_back({{"id", status.id}, {"error", status.error}});
            throw OpError("rebuild_failed", "drawing source history did not rebuild",
                          {{"reason", "feature_failed"}, {"failed_features", std::move(failed)}});
        }
        out = std::move(res.shapes);
        owners = std::move(res.owner_map);
    }
    s.component_places = std::move(places);
    s.source_owners.clear();
    s.body_edges.clear();
    if (owners.is_object())
        for (const auto& [feature, owned] : owners.items())
            for (const char* kind : {"edges", "faces"})
                if (const auto entries = owned.find(kind); entries != owned.end())
                    for (const json& entry : *entries)
                        if (entry.is_array() && entry.size() == 2)
                            s.source_owners[kind].emplace(
                                std::pair{entry[0].get<int>(), entry[1].get<int>()}, feature);
    s.shapes_key = key;
    s.shapes_cache = out;
    // No drawing of this source asks for its older states again.
    if (ref != "inline") forget_projections(ref + ":", key + "|");
    return out;
}

// Model identity of every edge and face of the bodies source_shapes last returned, indexed
// once per source state.
const std::vector<SourceTopology>& source_topology(const DrawingSession& s) {
    if (s.topology_key != s.shapes_key) {
        s.topology_cache = index_source_topology(s.shapes_cache);
        s.topology_key = s.shapes_key;
    }
    return s.topology_cache;
}

// ----------------------------------------------------------------- view helpers
// All (sheet&, view&) pairs in document order. Returns pointers into doc.
std::vector<json*> all_views(json& doc) {
    std::vector<json*> out;
    if (doc.contains("sheets") && doc["sheets"].is_array())
        for (json& sh : doc["sheets"])
            if (sh.contains("views") && sh["views"].is_array())
                for (json& v : sh["views"]) out.push_back(&v);
    return out;
}

json* find_view(json& doc, const std::string& view_id) {
    for (json* v : all_views(doc))
        if (v->value("id", std::string()) == view_id) return v;
    return nullptr;
}

const json* find_view_c(const json& doc, const std::string& view_id) {
    if (doc.contains("sheets") && doc["sheets"].is_array())
        for (const json& sh : doc["sheets"])
            if (sh.contains("views") && sh["views"].is_array())
                for (const json& v : sh["views"])
                    if (v.value("id", std::string()) == view_id) return &v;
    return nullptr;
}

json& find_sheet(json& doc, const std::string& sheet_id) {
    if (!doc.contains("sheets") || !doc["sheets"].is_array() || doc["sheets"].empty())
        throw OpError("invalid_op", "drawing has no sheets", {{"reason", "no sheet"}});
    json& sheets = doc["sheets"];
    std::string wanted = sheet_id;
    if (wanted.empty()) wanted = doc.value("active_sheet", std::string());
    if (wanted.empty()) return sheets[0];
    for (json& sh : sheets)
        if (sh.value("id", std::string()) == wanted) return sh;
    throw OpError("invalid_op", "no sheet '" + wanted + "'", {{"reason", "unknown sheet"}});
}

std::string next_view_id(json& doc) {
    int hi = 0;
    for (json* v : all_views(doc)) {
        std::string vid = v->value("id", std::string());
        if (vid.size() >= 2 && vid[0] == 'v') {
            bool digits = true;
            for (std::size_t i = 1; i < vid.size(); ++i)
                if (!std::isdigit((unsigned char)vid[i])) { digits = false; break; }
            if (digits) hi = std::max(hi, std::atoi(vid.c_str() + 1));
        }
    }
    return "v" + std::to_string(hi + 1);
}
std::string next_sheet_id(const json& doc) {
    int hi = 0;
    for (const json& sh : doc.value("sheets", json::array())) {
        const std::string id = sh.value("id", std::string());
        if (id.size() < 2 || id[0] != 's') continue;
        bool digits = true;
        for (std::size_t i = 1; i < id.size(); ++i)
            if (!std::isdigit(static_cast<unsigned char>(id[i]))) { digits = false; break; }
        if (digits) hi = std::max(hi, std::atoi(id.c_str() + 1));
    }
    return "s" + std::to_string(hi + 1);
}

std::string next_table_id(const json& doc) {
    int hi = 0;
    for (const json& sh : doc.value("sheets", json::array()))
        for (const json& table : sh.value("tables", json::array())) {
            const std::string id = table.value("id", std::string());
            if (id.size() < 2 || id[0] != 't') continue;
            bool digits = true;
            for (std::size_t i = 1; i < id.size(); ++i)
                if (!std::isdigit(static_cast<unsigned char>(id[i]))) { digits = false; break; }
            if (digits) hi = std::max(hi, std::atoi(id.c_str() + 1));
        }
    return "t" + std::to_string(hi + 1);
}


std::string next_label(json& doc) {
    std::set<char> used;
    for (json* v : all_views(doc)) {
        if (v->contains("label") && (*v)["label"].is_string()) {
            std::string lab = (*v)["label"].get<std::string>();
            if (lab.size() == 1 && std::isalpha((unsigned char)lab[0]))
                used.insert((char)std::toupper((unsigned char)lab[0]));
        }
    }
    for (char c = 'A'; c <= 'Z'; ++c)
        if (!used.count(c)) return std::string(1, c);
    return "A";
}

std::string next_ann_id(const json& view) {
    int hi = 0;
    if (view.contains("annotations") && view["annotations"].is_array())
        for (const json& a : view["annotations"]) {
            std::string aid = a.value("id", std::string());
            if (aid.size() >= 2 && aid[0] == 'a') {
                bool digits = true;
                for (std::size_t i = 1; i < aid.size(); ++i)
                    if (!std::isdigit((unsigned char)aid[i])) { digits = false; break; }
                if (digits) hi = std::max(hi, std::atoi(aid.c_str() + 1));
            }
        }
    return "a" + std::to_string(hi + 1);
}

std::array<double, 2> get_pos(const json& v, std::array<double, 2> dflt = {0.0, 0.0}) {
    if (v.is_array() && v.size() >= 2 && v[0].is_number() && v[1].is_number())
        return {v[0].get<double>(), v[1].get<double>()};
    return dflt;
}

bool is_xy(const json& p) {
    return p.is_array() && p.size() == 2 && p[0].is_number() && p[1].is_number() &&
           !p[0].is_boolean() && !p[1].is_boolean();
}

std::string doc_units(const json& doc) {
    if (doc.contains("units") && doc["units"].is_object()) {
        std::string u = doc["units"].value("system", std::string());
        if (u == "MMGS" || u == "IPS") return u;
    }
    return "MMGS";
}

// The array under `key`, in place: json::value() would copy it, geometry and all.
const json& items(const json& object, const char* key) {
    static const json kNone = json::array();
    const auto it = object.find(key);
    return it == object.end() ? kNone : *it;
}

// ----------------------------------------------------------------- _shift_to_position
// Translate a cached (origin-centered) projection to a sheet position. Mirrors
// drawing.py::_shift_to_position (cheap; no re-HLR).
void shift_to_position(json& out, std::array<double, 2> pos) {
    double dx = pos[0], dy = pos[1];
    if (dx == 0.0 && dy == 0.0) return;
    auto shift_pls = [&](json& pls) {
        if (!pls.is_array()) return;
        for (json& pl : pls)
            for (json& p : pl) {
                p[0] = p[0].get<double>() + dx;
                p[1] = p[1].get<double>() + dy;
            }
    };
    if (out.contains("visible")) shift_pls(out["visible"]);
    if (out.contains("hidden")) shift_pls(out["hidden"]);
    if (out.contains("section_faces")) shift_pls(out["section_faces"]);
    if (out.contains("arcs") && out["arcs"].is_array())
        for (json& arc : out["arcs"]) {
            arc["center"][0] = arc["center"][0].get<double>() + dx;
            arc["center"][1] = arc["center"][1].get<double>() + dy;
        }
    if (out.contains("bbox") && out["bbox"].is_array() && out["bbox"].size() == 4) {
        out["bbox"][0] = out["bbox"][0].get<double>() + dx;
        out["bbox"][1] = out["bbox"][1].get<double>() + dy;
        out["bbox"][2] = out["bbox"][2].get<double>() + dx;
        out["bbox"][3] = out["bbox"][3].get<double>() + dy;
    }
}

// ----------------------------------------------------------- section cut-plane resolve
// orientation -> (view_dir, screen_x, screen_y) unit vectors: the line of sight (eye -> model)
// and the sheet +x/+y model axes of contracts/doc_schema.md §8 — exactly the frame
// drawing.cpp's projector draws in (sheet +y = screen_x x view_dir).
using Vec3 = std::array<double, 3>;
Vec3 v_norm(Vec3 v) {
    double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n < 1e-30) n = 1.0;
    return {v[0] / n, v[1] / n, v[2] / n};
}
Vec3 v_cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
double v_dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void orient_frame(const std::string& orientation, Vec3& d, Vec3& sx, Vec3& sy) {
    Vec3 view_dir, screen_x;
    if (orientation == "iso") {
        view_dir = v_norm({-1, -1, -1});
        screen_x = v_norm(v_cross(view_dir, {0, 0, 1}));
    } else if (orientation == "front") { view_dir = {0, 1, 0}; screen_x = {1, 0, 0}; }
    else if (orientation == "back")   { view_dir = {0, -1, 0}; screen_x = {-1, 0, 0}; }
    else if (orientation == "top")    { view_dir = {0, 0, -1}; screen_x = {1, 0, 0}; }
    else if (orientation == "bottom") { view_dir = {0, 0, 1};  screen_x = {1, 0, 0}; }
    else if (orientation == "right")  { view_dir = {-1, 0, 0}; screen_x = {0, 1, 0}; }
    else if (orientation == "left")   { view_dir = {1, 0, 0};  screen_x = {0, -1, 0}; }
    else
        throw OpError("invalid_op", "unknown orientation '" + orientation + "'",
                      {{"reason", "bad orientation"}});
    d = v_norm(view_dir);
    sx = v_norm(screen_x);
    sy = v_norm(v_cross(sx, d));
}

// Resolve a section view's cut plane -> world {normal, point} json for project_section.
// Mirrors drawing.py::_resolve_section_plane (explicit-plane OR cut_line-in-parent form).
json resolve_section_plane(const json& view, const json& parent_view) {
    // Custom-section controls carried on the view -> the resolved world plane.
    auto attach_mode = [&](json plane) -> json {
        if (view.contains("mode") && view["mode"].is_string()) plane["mode"] = view["mode"];
        if (view.contains("depth") && view["depth"].is_number()) plane["depth"] = view["depth"];
        if (view.contains("reverse") && view["reverse"].is_boolean())
            plane["reverse"] = view["reverse"];
        if (view.contains("offset") && view["offset"].is_number() &&
            plane.contains("normal") && plane.contains("point") &&
            plane["normal"].is_array() && plane["normal"].size() == 3 &&
            plane["point"].is_array() && plane["point"].size() == 3) {
            Vec3 n = v_norm({plane["normal"][0].get<double>(),
                             plane["normal"][1].get<double>(),
                             plane["normal"][2].get<double>()});
            const double offset = view["offset"].get<double>();
            for (int i = 0; i < 3; ++i)
                plane["point"][i] = plane["point"][i].get<double>() + n[i] * offset;
            plane["offset"] = offset;
        }
        if (view.contains("hatch_style") && view["hatch_style"].is_object())
            plane["hatch_style"] = view["hatch_style"];
        if (view.contains("hatch_styles") && view["hatch_styles"].is_array())
            plane["hatch_styles"] = view["hatch_styles"];
        return plane;
    };
    if (view.contains("plane") && view["plane"].is_object() &&
        view["plane"].contains("normal") && view["plane"].contains("point")) {
        // Explicit world plane — pass through (project_section validates further).
        return attach_mode(view["plane"]);
    }
    const json& cut_line = view.contains("cut_line") ? view["cut_line"] : json(nullptr);
    // A straight cut may contain redundant collinear points. A genuinely jogged/offset
    // cut crosses multiple planes and is not representable by project_section's single
    // BRep cut plane, so reject it instead of silently projecting the dominant endpoint plane.
    if (!(cut_line.is_array() && cut_line.size() >= 2 && is_xy(cut_line[0]) &&
          is_xy(cut_line[cut_line.size() - 1])))
        throw OpError("invalid_op",
                      "section needs a world 'plane' {normal, point} or a 2D 'cut_line' "
                      "[[x,y],[x,y],...]",
                      {{"reason", "no plane"}});
    if (cut_line.size() > 2) {
        const double ax = cut_line[0][0].get<double>();
        const double ay = cut_line[0][1].get<double>();
        const double bx = cut_line[cut_line.size() - 1][0].get<double>();
        const double by = cut_line[cut_line.size() - 1][1].get<double>();
        const double dx = bx - ax, dy = by - ay;
        const double len = std::hypot(dx, dy);
        if (len < 1e-9)
            throw OpError("invalid_op", "section cut_line endpoints coincide",
                          {{"reason", "degenerate"}});
        for (std::size_t i = 1; i + 1 < cut_line.size(); ++i) {
            if (!is_xy(cut_line[i]))
                throw OpError("invalid_op", "section cut_line points must be [x,y]",
                              {{"reason", "bad cut_line"}});
            const double cross = std::fabs((cut_line[i][0].get<double>() - ax) * dy -
                                           (cut_line[i][1].get<double>() - ay) * dx);
            if (cross > 1e-6 * len)
                throw OpError(
                    "unsupported_offset_section",
                    "multi-plane offset section cut lines are not supported; supply one "
                    "straight cut line or an explicit world plane",
                    {{"reason", "multi_plane_cut_line"}, {"cut_line", cut_line}});
        }
    }
    std::string p_orient = parent_view.value("orientation", std::string("front"));
    double p_scale = parent_view.value("scale", 1.0);
    if (p_scale == 0.0) p_scale = 1.0;
    std::array<double, 2> p_pos = get_pos(parent_view.value("position", json::array({0.0, 0.0})));
    Vec3 d, sx_p, sy_p;
    orient_frame(p_orient, d, sx_p, sy_p);
    auto unproj = [&](const json& q) -> Vec3 {
        double u = (q[0].get<double>() - p_pos[0]) / p_scale;
        double v = (q[1].get<double>() - p_pos[1]) / p_scale;
        return {sx_p[0] * u + sy_p[0] * v, sx_p[1] * u + sy_p[1] * v, sx_p[2] * u + sy_p[2] * v};
    };
    Vec3 a = unproj(cut_line[0]);
    Vec3 b = unproj(cut_line[cut_line.size() - 1]);
    Vec3 line = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    if (std::sqrt(v_dot(line, line)) < 1e-9)
        throw OpError("invalid_op", "section cut_line endpoints coincide", {{"reason", "degenerate"}});
    line = v_norm(line);
    // The section's eye looks along the cut-line arrows, which point to the sheet-LEFT of the
    // a->b direction (host drawing_panel endArrow). Sheet-left of `line` is line x d, and the
    // eye sits on the removed (+normal) side looking along -normal, so normal = d x line.
    Vec3 plane_normal = v_cross(d, line);
    if (std::sqrt(v_dot(plane_normal, plane_normal)) < 1e-9)
        throw OpError("invalid_op", "section cut line is parallel to the view direction",
                      {{"reason", "degenerate"}});
    plane_normal = v_norm(plane_normal);
    // Anchor the plane at the cut-line MIDPOINT, not endpoint `a`. Both endpoints lie on the
    // cut plane, so this leaves the section plane unchanged — but it matters for a HALF section
    // (D11): the half division half-space starts at `point`, so anchoring at an endpoint (which
    // can sit at or beyond the part's extent along the cut direction) made the division cover the
    // whole part and degenerate the half section into a full one. The midpoint bisects the part.
    Vec3 mid = {(a[0] + b[0]) * 0.5, (a[1] + b[1]) * 0.5, (a[2] + b[2]) * 0.5};
    json plane = {{"normal", json::array({plane_normal[0], plane_normal[1], plane_normal[2]})},
                  {"point", json::array({mid[0], mid[1], mid[2]})}};
    // For a half section, keep the unsectioned half along the cut-line direction in world.
    plane["half_axis"] = json::array({line[0], line[1], line[2]});
    return attach_mode(plane);
}

// ----------------------------------------------------------------- projection cache
std::string projection_key(const DrawingSession& s, const std::string& orient, double scale,
                           bool show_hidden) {
    char view_key[160];
    std::snprintf(view_key, sizeof(view_key), "|%s|%.12g|%d", orient.c_str(), scale,
                  show_hidden ? 1 : 0);
    return s.shapes_key + view_key;
}

bool projection_cached(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_projection_mtx);
    return g_projection_cache.count(key) > 0;
}

constexpr std::array<const char*, 2> kLineLayers = {"visible", "hidden"};

PackedView pack_view(json& view) {
    PackedView out;
    std::array<json, 2> layers;
    for (int k : {0, 1}) {
        layers[k].swap(view[kLineLayers[k]]);
        std::size_t count = 0;
        for (const json& line : layers[k]) count += line.size();
        out.points[k].reserve(2 * count);
        out.ends[k].reserve(layers[k].size());
        for (const json& line : layers[k]) {
            out.ends[k].push_back(static_cast<std::uint32_t>(line.size()));
            for (const json& p : line)
                for (const json& v : p) out.points[k].push_back(v.get<double>());
        }
    }
    out.rest = json::to_cbor(view);
    out.rest.shrink_to_fit();
    for (int k : {0, 1}) layers[k].swap(view[kLineLayers[k]]);
    return out;
}

json unpack_view(const PackedView& packed) {
    json view = json::from_cbor(packed.rest);
    for (int k : {0, 1}) {
        json::array_t lines;
        lines.reserve(packed.ends[k].size());
        const double* at = packed.points[k].data();
        for (const std::uint32_t count : packed.ends[k]) {
            json::array_t line;
            line.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i, at += 2) {
                json::array_t point;
                point.reserve(2);
                point.emplace_back(at[0]);
                point.emplace_back(at[1]);
                line.emplace_back(std::move(point));
            }
            lines.emplace_back(std::move(line));
        }
        view[kLineLayers[k]] = std::move(lines);
    }
    return view;
}

// The cached projection for `key`, else what `project` returns, kept unless it failed. A
// section whose plane passes between the bodies reports that too, but has its lines.
template <class Project>
json cached_projection(const std::string& key, Project project) {
    static std::uint64_t clock = 0;
    std::shared_ptr<PackedView> kept;
    {
        std::lock_guard<std::mutex> lock(g_projection_mtx);
        auto hit = g_projection_cache.find(key);
        if (hit != g_projection_cache.end()) {
            kept = hit->second;
            kept->used = ++clock;
        }
    }
    if (kept) return unpack_view(*kept);
    json proj = project();
    const json err = proj.value("error", json());
    if (err.is_null() || (err.is_string() && err.get<std::string>().empty()) ||
        !proj.at("visible").empty()) {
        kept = std::make_shared<PackedView>(pack_view(proj));
        std::lock_guard<std::mutex> lock(g_projection_mtx);
        kept->used = ++clock;
        g_projection_cache[key] = std::move(kept);
        std::size_t total = 0;
        for (const auto& [name, view] : g_projection_cache) total += view->bytes();
        while (total > kProjectionCacheBytes && g_projection_cache.size() > 1) {
            const auto oldest = std::min_element(
                g_projection_cache.begin(), g_projection_cache.end(),
                [](const auto& a, const auto& b) { return a.second->used < b.second->used; });
            total -= oldest->second->bytes();
            g_projection_cache.erase(oldest);
        }
    }
    return proj;
}

// Forget the lines and cuts of an older source state.
void drop_old_lines(const DrawingSession& s) {
    if (s.lines_key == s.shapes_key) return;
    s.lines_cache.clear();
    s.cuts_cache.clear();
    s.lines_key = s.shapes_key;
}

// Work out the lines of these orientations together, unless the session has them.
void find_lines(const DrawingSession& s, const std::set<std::string>& orientations,
                const std::vector<TopoDS_Shape>& src_shapes) {
    drop_old_lines(s);
    std::vector<std::string> missing;
    for (const std::string& orient : orientations)
        if (!s.lines_cache.count(orient)) missing.push_back(orient);
    if (missing.empty() || src_shapes.empty()) return;
    auto lines = hide_lines(src_shapes, missing);
    for (std::size_t i = 0; i < missing.size(); ++i) s.lines_cache[missing[i]] = lines[i];
}

// What a section's cut bodies and lines depend on: its plane, not the hatch drawn over them.
std::string cut_key(json plane) {
    plane.erase("hatch_style");
    plane.erase("hatch_styles");
    return plane.dump();
}

// The cut_key of a stored section under `parent`; empty when its cut line gives no plane.
std::string section_cut_key(const json& section, const json& parent) {
    try {
        return cut_key(resolve_section_plane(section, parent));
    } catch (const OpError&) {
        return {};
    }
}

// ----------------------------------------------------------------- _project_one
// Project a single view. Dispatches on the view "type": section cuts + projects;
// detail clips the parent's projected geometry; ortho/iso go through project_view.
// (drawing.py::_project_one.) `src_shapes` is what source_shapes(s) returned; every line's
// provenance carries the model sids of source_topology(s).
json project_one(DrawingSession& s, const json& view,
                 const std::vector<TopoDS_Shape>& src_shapes) {
    std::string vtype = view.value("type", std::string());
    double scale = view.value("scale", 1.0);
    bool show_hidden = view.value("show_hidden", true);
    std::array<double, 2> pos = get_pos(view.value("position", json::array({0.0, 0.0})));
    std::string vid = view.value("id", std::string("v?"));

    // D3-followup: a DERIVED view (section/detail) re-projection that FAILS must NOT throw out
    // of drawing_get — drawing_get re-projects EVERY view on each fetch, so one bad derived view
    // (e.g. a section whose cut line went degenerate after the parent moved/rescaled, or a detail
    // whose parent now errors) would abort the whole sheet and make review_drawing report "not a
    // drawing document". Instead, contain the failure per view: record an `error` field + empty
    // geometry (the SAME shape project_view/project_detail already use for contained failures, and
    // the same shape the `!parent` detail fallback below uses), so the rest of the sheet renders.
    auto derived_error = [&](const std::string& orient, const std::string& msg) -> json {
        return json{{"view_id", vid}, {"scale", scale}, {"orientation", orient},
                    {"visible", json::array()}, {"hidden", json::array()},
                    {"visible_src", json::array()}, {"hidden_src", json::array()},
                    {"section_faces", json::array()}, {"arcs", json::array()},
                    {"bbox", json(nullptr)}, {"ms", 0.0}, {"error", msg}};
    };
    json proj;
    if (vtype == "section") {
        const json* parent = view.contains("parent") && view["parent"].is_string()
                                 ? find_view_c(s.doc, view["parent"].get<std::string>())
                                 : nullptr;
        try {
            json plane = resolve_section_plane(view, parent ? *parent : json::object());
            // Every sheet read projects its sections again: cut and hide them once.
            const std::string key = s.shapes_key + "|section|" + plane.dump() +
                                    json::array({scale, pos, show_hidden}).dump();
            proj = cached_projection(key, [&] {
                drop_old_lines(s);
                const std::string kept = cut_key(plane);
                if (s.cuts_cache.size() >= 8 && !s.cuts_cache.count(kept)) s.cuts_cache.clear();
                return project_section(src_shapes, plane, scale, pos, show_hidden, vid,
                                       &source_topology(s), &s.cuts_cache[kept]);
            });
        } catch (const OpError& e) {
            proj = derived_error("section", e.what());
        } catch (const std::exception& e) {
            proj = derived_error("section", std::string("section projection failed: ") + e.what());
        }
    } else if (vtype == "detail") {
        const json* parent = view.contains("parent") && view["parent"].is_string()
                                 ? find_view_c(s.doc, view["parent"].get<std::string>())
                                 : nullptr;
        std::array<double, 2> center = get_pos(view.value("center", json::array({0.0, 0.0})));
        double radius = view.value("radius", 0.0);
        if (!parent) {
            proj = {{"view_id", vid}, {"scale", scale}, {"orientation", "detail"},
                    {"visible", json::array()}, {"hidden", json::array()},
                    {"visible_src", json::array()}, {"hidden_src", json::array()},
                    {"bbox", json(nullptr)}, {"ms", 0.0},
                    {"error", "detail view has no resolvable parent"}};
        } else {
            try {
                json parent_geom = project_one(s, *parent, src_shapes);
                proj = project_detail(parent_geom, center, radius, scale, pos, vid);
            } catch (const OpError& e) {
                proj = derived_error("detail", e.what());
            } catch (const std::exception& e) {
                proj = derived_error("detail", std::string("detail projection failed: ") + e.what());
            }
        }
    } else {
        std::string orient = view.value("orientation", std::string("front"));
        // Project at origin then translate (mirrors the cache+_shift_to_position path).
        proj = cached_projection(projection_key(s, orient, scale, show_hidden), [&] {
            find_lines(s, {orient}, src_shapes);
            return project_view(src_shapes, orient, scale, {0.0, 0.0}, show_hidden, vid,
                                &source_topology(s), s.lines_cache[orient].get());
        });
        shift_to_position(proj, pos);
        Vec3 d, sx, sy;
        orient_frame(orient, d, sx, sy);
        proj["sheet_axes"] = {sx, sy};
    }

    json out = std::move(proj);
    // Where the model's origin lands on the sheet. A detail view brings its parent's.
    if (vtype != "detail") out["sheet_origin"] = pos;
    out["view_id"] = view.value("id", json(nullptr));
    out["type"] = vtype.empty() ? json(nullptr) : json(vtype);
    out["position"] = json::array({pos[0], pos[1]});
    out["show_hidden"] = show_hidden;
    if (!out.contains("arcs")) out["arcs"] = json::array();
    if (vtype == "section") {
        out["parent"] = view.value("parent", json(nullptr));
        if (view.contains("cut_line")) out["cut_line"] = view["cut_line"];
        if (view.contains("plane")) out["plane"] = view["plane"];
        for (const char* key : {"mode", "depth", "reverse", "offset",
                                "hatch_style", "hatch_styles"})
            if (view.contains(key)) out[key] = view[key];
    } else if (vtype == "detail") {
        out["parent"] = view.value("parent", json(nullptr));
        std::array<double, 2> center = get_pos(view.value("center", json::array({0.0, 0.0})));
        out["center"] = json::array({center[0], center[1]});
        out["radius"] = view.value("radius", 0.0);
    }
    out["annotations"] = view.contains("annotations") && view["annotations"].is_array()
                             ? view["annotations"]
                             : json::array();
    if (view.contains("label")) out["label"] = view["label"];
    if (view.contains("caption")) out["caption"] = view["caption"];
    return out;
}

// The reply that carries one projected view, which an initializer list would copy.
json view_reply(const json& view_id, long revision, json geom) {
    json out = {{"view_id", view_id}, {"revision", revision}};
    out["view"] = std::move(geom);
    return out;
}

// ----------------------------------------------------------------- parent markers
// Decorate parent views with section_lines / detail_circles (drawing.py
// _attach_parent_markers). Mutates views_out in place.
void attach_parent_markers(json& views_out) {
    std::map<std::string, json*> by_id;
    for (json& g : views_out) by_id[g.value("view_id", std::string())] = &g;
    for (json& g : views_out) {
        std::string t = g.value("type", std::string());
        if (t == "section" && g.contains("cut_line") && !g["cut_line"].is_null()) {
            auto it = by_id.find(g.value("parent", std::string()));
            if (it != by_id.end())
                (*it->second)["section_lines"].push_back(
                    json{{"label", g.value("label", json(nullptr))},
                         {"view_id", g.value("view_id", json(nullptr))},
                         {"reverse", g.value("reverse", false)},
                         {"line", g["cut_line"]}});
        } else if (t == "detail") {
            auto it = by_id.find(g.value("parent", std::string()));
            if (it != by_id.end() && g.contains("center"))
                (*it->second)["detail_circles"].push_back(
                    json{{"label", g.value("label", json(nullptr))},
                         {"view_id", g.value("view_id", json(nullptr))},
                         {"center", g["center"]}, {"radius", g.value("radius", 0.0)}});
        }
    }
}

// ----------------------------------------------------------------- annotation math
std::string format_dim_value(double value, const std::string& units, const std::string& kind) {
    char buf[64];
    if (kind == "angular_dim") {
        std::snprintf(buf, sizeof(buf), "%.4g\xC2\xB0", value);  // U+00B0 degree
        return std::string(buf);
    }
    std::string body;
    if (units == "IPS") {
        std::snprintf(buf, sizeof(buf), "%.4g in", value / 25.4);
        body = buf;
    } else {
        std::snprintf(buf, sizeof(buf), "%.4g", value);
        body = buf;
    }
    if (kind == "radial_dim") return "R" + body;
    if (kind == "diameter_dim") return "\xE2\x8C\x80" + body;  // U+2300 diameter sign
    return body;
}

// Format a length (model mm) in the drawing's display units, no unit word. `prec` < 0
// uses %.4g (significant-figures, the default look); >= 0 uses fixed decimals.
std::string fmt_len(double mm, bool ips, int prec) {
    double v = ips ? mm / 25.4 : mm;
    char buf[64];
    if (prec >= 0) std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
    else std::snprintf(buf, sizeof(buf), "%.4g", v);
    return std::string(buf);
}

// Compose the on-sheet display string for a dimension annotation from its canonical
// model `value` + optional detailing fields (count / prefix / suffix / precision /
// tolerance). A drawing is a fixed-unit deliverable, so units follow the drawing's own
// units.system. Non-dimension kinds (notes / center marks / center lines) never reach
// here. Tolerance styles: symmetric "x ±t", deviation "x +tu / -tl", limit "hi / lo",
// basic "[x]".
std::string compose_disp(const json& ann, const std::string& units) {
    std::string kind = ann.value("kind", std::string());
    if (kind.empty()) kind = ann.value("type", std::string());
    bool ips = (units == "IPS");
    bool angular = (kind == "angular_dim");
    double value = ann.value("value", 0.0);
    int prec = -1;
    if (ann.contains("precision") && ann["precision"].is_number_integer())
        prec = ann["precision"].get<int>();
    int tprec = prec >= 0 ? prec : 2;
    std::string pre = ann.value("prefix", std::string());
    std::string suf = ann.value("suffix", std::string());
    int count = ann.value("count", 0);
    std::string tt = ann.value("tol_type", std::string("none"));
    double tu = ann.value("tol_upper", 0.0), tl = ann.value("tol_lower", 0.0);

    // Standard STACKED hole callout (ASME Y14.5): a hole_callout that carries a hole_type
    // (counterbore/countersink/tapped) renders the conventional one-line stacked form
    //   counterbore: "N× ⌀d ⌴ ⌀D ↧ h"   countersink: "N× ⌀d ⌵ ⌀D × A°"
    //   tapped:      "N× <thread> ↧ depth"   simple/blind: "N× ⌀d [↧ depth]"
    // (⌀ U+2300, ⌴ U+2334, ⌵ U+2335, ↧ U+21A7, × U+00D7, ° U+00B0). The `count` multiplier
    // collapses identical holes to a single leader; an explicit `text_override` still wins
    // upstream. This is the localization for D4's counterbore/countersink formatting.
    {
        std::string ht = ann.value("hole_type", std::string());
        if (kind == "hole_callout" && !ht.empty() && ht != "simple") {
            const std::string DIA = "\xE2\x8C\x80";    // U+2300
            const std::string CBORE = "\xE2\x8C\xB4";  // U+2334
            const std::string CSK = "\xE2\x8C\xB5";    // U+2335
            const std::string DEPTH = "\xE2\x86\xA7";  // U+21A7
            const std::string TIMES = "\xC3\x97";      // U+00D7
            const std::string DEG = "\xC2\xB0";        // U+00B0
            double d = value;  // pilot/minor diameter (model mm)
            double D = (ht == "countersink" || ht == "csk")
                           ? ann.value("csk_dia", 0.0) : ann.value("cbore_dia", 0.0);
            double h = ann.value("cbore_depth", 0.0);
            double ang = ann.value("csk_angle", 0.0);
            double depth = ann.value("depth", 0.0);
            std::string thread = ann.value("thread", std::string());
            std::string out;
            if (ht == "tapped") {
                out = (!thread.empty() ? thread : DIA + fmt_len(d, ips, prec));
                if (depth > 1e-9) out += " " + DEPTH + " " + fmt_len(depth, ips, prec);
            } else if (ht == "counterbore" || ht == "cbore") {
                out = DIA + fmt_len(d, ips, prec) + " " + CBORE + " " + DIA + fmt_len(D, ips, prec);
                if (h > 1e-9) out += " " + DEPTH + " " + fmt_len(h, ips, prec);
            } else if (ht == "countersink" || ht == "csk") {
                out = DIA + fmt_len(d, ips, prec) + " " + CSK + " " + DIA + fmt_len(D, ips, prec);
                if (ang > 1e-9) {  // angle is degrees, never unit-converted
                    char ab[32];
                    if (prec >= 0) std::snprintf(ab, sizeof(ab), "%.*f", prec, ang);
                    else std::snprintf(ab, sizeof(ab), "%.4g", ang);
                    out += " " + TIMES + " " + std::string(ab) + DEG;
                }
            } else {
                out = DIA + fmt_len(d, ips, prec);
                if (depth > 1e-9) out += " " + DEPTH + " " + fmt_len(depth, ips, prec);
            }
            out = pre + out + suf;
            if (count > 1) out = std::to_string(count) + TIMES + " " + out;
            return out;
        }
    }

    std::string sym;  // leading symbol
    if (kind == "radial_dim") sym = "R";
    else if (kind == "diameter_dim" || kind == "hole_callout") sym = "\xE2\x8C\x80";  // U+2300

    std::string core;
    if (angular) {
        char buf[64];
        if (prec >= 0) std::snprintf(buf, sizeof(buf), "%.*f", prec, value);
        else std::snprintf(buf, sizeof(buf), "%.4g", value);
        core = std::string(buf) + "\xC2\xB0";  // U+00B0
    } else if (tt == "limit") {
        core = fmt_len(value + tu, ips, tprec) + " / " + fmt_len(value - tl, ips, tprec);
    } else {
        core = fmt_len(value, ips, prec);
        if (tt == "symmetric")
            core += " \xC2\xB1" + fmt_len(tu, ips, tprec);  // U+00B1 plus-minus
        else if (tt == "deviation")
            core += " +" + fmt_len(tu, ips, tprec) + " / -" + fmt_len(tl, ips, tprec);
    }

    std::string body = sym + core;
    if (ips && !angular) body += " in";
    if (kind == "hole_callout" && ann.value("hole_type", std::string()) == "simple") {
        double depth = ann.value("depth", 0.0);
        if (depth > 1e-9) body += " \xE2\x86\xA7 " + fmt_len(depth, ips, prec);
    }
    body = pre + body + suf;
    if (count > 1) body = std::to_string(count) + "\xC3\x97 " + body;  // U+00D7 multiply
    if (tt == "basic" && !angular) body = "[" + body + "]";
    return body;
}

double round6(double v) { return std::round(v * 1e6) / 1e6; }


// The arc in geom["arcs"] whose ring lies nearest `point` (drawing.py::_nearest_arc).
// `min_r` skips degenerate near-zero-radius projected circles: a chamfered / counterbored /
// multi-step hole projects SEVERAL concentric circles, and the silhouette of a chamfer cone or a
// tiny relief can land an almost-zero-radius "circle" at the hole axis. When the pick sits at the
// hole centre, nearest_arc's metric |dist-r| reduces to r, so that spurious ~0 ring would WIN and
// the callout diameter would read 0 (D-B2). A small positive `min_r` (sheet mm) excludes those so
// the real bore is chosen; pass 0 to keep the historical any-radius behaviour.
const json* nearest_arc(const json& geom, const json& point, int want_closed /*-1 any,0,1*/,
                        double min_r = 0.0) {
    if (!geom.contains("arcs") || !geom["arcs"].is_array()) return nullptr;
    double px = point[0].get<double>(), py = point[1].get<double>();
    const json* best = nullptr;
    double best_d = 0.0;
    for (const json& arc : geom["arcs"]) {
        bool closed = arc.value("closed", false);
        if (want_closed == 1 && !closed) continue;
        if (want_closed == 0 && closed) continue;
        double cx = arc["center"][0].get<double>(), cy = arc["center"][1].get<double>();
        double r = arc.value("radius", 0.0);
        if (r < min_r) continue;  // skip degenerate / spurious near-zero-radius circles
        double d = std::fabs(std::hypot(px - cx, py - cy) - r);
        if (!best || d < best_d - 1e-9 ||
            (std::fabs(d - best_d) <= 1e-9 && arc.value("layer", std::string()) == "visible" &&
             best->value("layer", std::string()) != "visible")) {
            best_d = d;
            best = &arc;
        }
    }
    return best;
}

std::array<double, 2> line_dir(const json& a, const json& b) {
    double dx = b[0].get<double>() - a[0].get<double>();
    double dy = b[1].get<double>() - a[1].get<double>();
    double n = std::hypot(dx, dy);
    if (n < 1e-9)
        throw OpError("invalid_op", "angular dim line endpoints coincide",
                      {{"reason", "degenerate line"}});
    return {dx / n, dy / n};
}

double angle_between_lines(const json& a, const json& b, const json& c, const json& d) {
    auto u = line_dir(a, b);
    auto v = line_dir(c, d);
    double dot = std::max(-1.0, std::min(1.0, u[0] * v[0] + u[1] * v[1]));
    return std::acos(dot) * 180.0 / CHUDWARE_PI;
}

json line_intersection(const json& a, const json& b, const json& c, const json& d) {
    double x1 = a[0].get<double>(), y1 = a[1].get<double>();
    double x2 = b[0].get<double>(), y2 = b[1].get<double>();
    double x3 = c[0].get<double>(), y3 = c[1].get<double>();
    double x4 = d[0].get<double>(), y4 = d[1].get<double>();
    double den = (x1 - x2) * (y3 - y4) - (y1 - y2) * (x3 - x4);
    if (std::fabs(den) < 1e-12) return json(nullptr);
    double t = ((x1 - x3) * (y3 - y4) - (y1 - y3) * (x3 - x4)) / den;
    return json::array({x1 + t * (x2 - x1), y1 + t * (y2 - y1)});
}

// Dimensions remember the source feature and geometric selector, not a transient SID or a
// TopExp ordinal alone. A deleted owner or an ambiguous selector is deliberately left stale.
std::string drawing_topology_owner(const DrawingSession& s, const char* kind, int body, int index) {
    const auto owned = s.source_owners.find(kind);
    if (owned == s.source_owners.end()) return {};
    const auto hit = owned->second.find({body, index});
    return hit == owned->second.end() ? std::string() : hit->second;
}
std::string drawing_edge_owner(const DrawingSession& s, int body, int edge) {
    return drawing_topology_owner(s, "edges", body, edge);
}

// An anchor on an assembly component also keeps where the component was, because its selector
// describes the edge or face there.
json drawing_placed_anchor(const DrawingSession& s, json anchor, const std::string& owner) {
    const auto place = s.component_places.find(owner);
    if (place == s.component_places.end()) return anchor;
    json rows = json::array();
    for (int row = 1; row <= 3; ++row)
        for (int col = 1; col <= 4; ++col) rows.push_back(place->second.second.Value(row, col));
    anchor["placement"] = std::move(rows);
    return anchor;
}

// The anchor with its selector carried along to where its component is now.
json drawing_moved_anchor(const DrawingSession& s, json anchor) {
    const json was = anchor.is_object() ? anchor.value("placement", json()) : json();
    if (!was.is_array() || was.size() != 12) return anchor;
    json& selector = anchor[anchor.contains("section_face") ? "section_face" : "selector"];
    if (!selector.is_object()) return anchor;
    const auto place = s.component_places.find(selector.value("owner_feature", std::string()));
    if (place == s.component_places.end()) return anchor;
    anchor["body"] = place->second.first;
    gp_Trsf before;
    before.SetValues(was[0], was[1], was[2], was[3], was[4], was[5], was[6], was[7], was[8], was[9],
                     was[10], was[11]);
    const gp_Trsf move = place->second.second * before.Inverted();
    for (const char* key : {"centroid", "axis_point"})
        if (json& v = selector[key]; v.is_array() && v.size() == 3) {
            gp_Pnt p(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
            p.Transform(move);
            v = {p.X(), p.Y(), p.Z()};
        }
    for (json* v : {&selector["axis"], &selector["normal"], &anchor["edge_direction"]})
        if (v->is_array() && v->size() == 3) {
            gp_Vec d((*v)[0].get<double>(), (*v)[1].get<double>(), (*v)[2].get<double>());
            if (d.Magnitude() < 1e-9) continue;
            d.Transform(move);
            d.Normalize();
            *v = {d.X(), d.Y(), d.Z()};
        }
    if (anchor["edge_direction"].is_null()) anchor.erase("edge_direction");
    anchor.erase("placement");
    return anchor;
}


// A section view's cut-plane line is anchored to the source face the plane cut through: the
// face selector re-resolves after a model edit, and the line is found again by its "section"
// provenance (see drawing_section_line).
json drawing_section_anchor(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                            const json& src) {
    const int body = src.value("body", 0), face = src.value("face_id", 0);
    if (body < 1 || body > static_cast<int>(shapes.size()) || face < 1) return nullptr;
    const std::string owner = drawing_topology_owner(s, "faces", body, face);
    if (owner.empty()) return nullptr;
    json selector = make_pick_selector(shapes[body - 1], "face", face, owner);
    if (!selector.is_object()) return nullptr;
    return drawing_placed_anchor(
        s, {{"body", body}, {"section_face", selector}, {"provenance", src}}, owner);
}

json drawing_edge_anchor(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                         const json& src) {
    if (!src.is_object()) return nullptr;
    if (src.value("kind", std::string()) == "section") return drawing_section_anchor(s, shapes, src);
    if (src.value("kind", std::string()) != "edge") return nullptr;
    const int body = src.value("body", 0), edge = src.value("edge_id", 0);
    if (body < 1 || body > static_cast<int>(shapes.size()) || edge < 1) return nullptr;
    const std::string owner = drawing_edge_owner(s, body, edge);
    if (owner.empty()) return nullptr;
    json selector = make_pick_selector(shapes[body - 1], "edge", edge, owner);
    if (!selector.is_object()) return nullptr;
    return drawing_placed_anchor(
        s, {{"body", body}, {"selector", selector}, {"provenance", src}}, owner);
}
json drawing_face_anchor(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                         const std::string& sid) {
    json found;
    for (std::size_t body = 0; body < shapes.size(); ++body) {
        for (TopoInfo info : describe_faces(shapes[body])) {
            if (selector_sid(info) != sid || !info.surf || *info.surf != "plane") continue;
            const std::string owner = drawing_topology_owner(s, "faces",
                                                             static_cast<int>(body) + 1, info.index + 1);
            if (owner.empty() || !found.is_null()) return nullptr;
            info.owner = owner;
            found = drawing_placed_anchor(
                s, {{"body", body + 1}, {"selector", make_selector(info)}}, owner);
        }
    }
    return found;
}

// The source face a section anchor names, re-resolved among its owner feature's faces.
bool resolve_drawing_section_face(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                                  const json& anchor, int& body, int& face) {
    if (!anchor.is_object() || !anchor.contains("section_face") ||
        !anchor["section_face"].is_object()) return false;
    body = anchor.value("body", 0);
    const json& selector = anchor["section_face"];
    const std::string owner = selector.value("owner_feature", std::string());
    if (owner.empty() || body < 1 || body > static_cast<int>(shapes.size())) return false;
    std::vector<TopoInfo> candidates;
    for (TopoInfo info : describe_faces(shapes[body - 1])) {
        if (drawing_topology_owner(s, "faces", body, info.index + 1) != owner) continue;
        if (selector.contains("surf") && selector["surf"].is_string() &&
            (!info.surf || *info.surf != selector["surf"].get<std::string>())) continue;
        info.owner = owner;
        candidates.push_back(std::move(info));
    }
    const ResolveResult match = resolve(selector, candidates, bbox_diag(shapes[body - 1]));
    if (!match.index) return false;
    face = *match.index + 1;
    return true;
}

bool resolve_drawing_face(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                          const json& anchor, TopoInfo& result_info) {
    if (!anchor.is_object() || !anchor.contains("selector") || !anchor["selector"].is_object())
        return false;
    const int body = anchor.value("body", 0);
    const json& selector = anchor["selector"];
    const std::string owner = selector.value("owner_feature", std::string());
    if (owner.empty() || body < 1 || body > static_cast<int>(shapes.size())) return false;
    std::vector<TopoInfo> candidates;
    for (TopoInfo info : describe_faces(shapes[body - 1])) {
        if (!info.surf || *info.surf != "plane" ||
            drawing_topology_owner(s, "faces", body, info.index + 1) != owner) continue;
        info.owner = owner;
        candidates.push_back(std::move(info));
    }
    const ResolveResult match = resolve(selector, candidates, bbox_diag(shapes[body - 1]));
    if (!match.index) return false;
    for (const auto& candidate : candidates)
        if (candidate.index == *match.index) { result_info = candidate; return true; }
    return false;
}


// A point of the model on the sheet of a view, whether anything covers it or not.
std::optional<std::array<double, 2>> drawing_sheet_point(const json& geom, const Eigen::Vector3d& p) {
    if (!geom.contains("sheet_axes") || !is_xy(geom.value("sheet_origin", json())))
        return std::nullopt;
    std::array<double, 2> out;
    for (std::size_t i = 0; i < 2; ++i) {
        const Vec3 axis = geom["sheet_axes"][i].get<Vec3>();
        out[i] = geom["sheet_origin"][i].get<double>() +
                 geom.value("scale", 1.0) * v_dot(axis, {p.x(), p.y(), p.z()});
    }
    return out;
}

// A whole straight model edge on the sheet, from end to end, including what is covered.
struct SheetLine {
    std::array<double, 2> from, to;
    double length() const { return std::hypot(to[0] - from[0], to[1] - from[1]); }
    // How far along the line (sheet mm) the foot of a point lies.
    double along(double x, double y) const {
        return ((x - from[0]) * (to[0] - from[0]) + (y - from[1]) * (to[1] - from[1])) / length();
    }
    double off(double x, double y) const {
        return std::fabs((x - from[0]) * (to[1] - from[1]) - (y - from[1]) * (to[0] - from[0])) /
               length();
    }
};

std::optional<SheetLine> drawing_sheet_line(const json& geom, const Eigen::Vector3d& a,
                                            const Eigen::Vector3d& b) {
    const auto from = drawing_sheet_point(geom, a), to = drawing_sheet_point(geom, b);
    if (!from || !to) return std::nullopt;
    const SheetLine line{*from, *to};
    if (line.length() < 1e-6) return std::nullopt;
    return line;
}

std::optional<Eigen::Vector3d> drawing_vector(const json& v) {
    if (!v.is_array() || v.size() != 3) return std::nullopt;
    return Eigen::Vector3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

// `edge_id` as drawing provenance counts it: 1-based in the body's map of edges.
TopoDS_Edge drawing_model_edge(const std::vector<TopoDS_Shape>& shapes, int body, int edge_id) {
    if (body < 1 || body > static_cast<int>(shapes.size())) return {};
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shapes[body - 1], TopAbs_EDGE, edges);
    if (edge_id < 1 || edge_id > edges.Extent()) return {};
    return TopoDS::Edge(edges(edge_id));
}

// Which way along its edge an anchor counts, as a direction of the model: that holds in every
// view, while turning one from front to back swaps left and right on the sheet. A straight edge
// has its selector's axis. A curve seen edge-on, like the rim of a round part from the side,
// draws as a straight line too, and keeps the direction it was drawn in.
std::optional<Eigen::Vector3d> drawing_edge_way(const json& geom, const json& anchor) {
    if (anchor["selector"].value("surf", json()) == "line")
        return drawing_vector(anchor["selector"].value("axis", json()));
    if (anchor.contains("edge_direction")) return drawing_vector(anchor["edge_direction"]);
    if (!geom.contains("sheet_axes") || !is_xy(anchor.value("line_vector", json()))) return std::nullopt;
    Eigen::Vector3d way(0.0, 0.0, 0.0);
    for (std::size_t i = 0; i < 2; ++i)
        way += anchor["line_vector"][i].get<double>() * *drawing_vector(geom["sheet_axes"][i]);
    if (way.norm() < 1e-9) return std::nullopt;
    return way.normalized();
}

// The edge an anchor resolved to, from end to end.
std::optional<SheetLine> drawing_whole_line(const json& geom, const std::vector<TopoDS_Shape>& shapes,
                                            const json& anchor, int body, int edge_id) {
    const TopoDS_Edge edge = drawing_model_edge(shapes, body, edge_id);
    const auto way = drawing_edge_way(geom, anchor);
    if (edge.IsNull() || !way || !geom.contains("sheet_axes")) return std::nullopt;
    const BRepAdaptor_Curve curve(edge);
    const gp_Pnt a = curve.Value(curve.FirstParameter()), b = curve.Value(curve.LastParameter());
    Eigen::Vector3d from(a.X(), a.Y(), a.Z()), to(b.X(), b.Y(), b.Z());
    if (curve.GetType() == GeomAbs_Line) {
        const double same_way = (to - from).normalized().dot(*way);
        if (!(std::fabs(same_way) > 0.1)) return std::nullopt;  // turned too far to tell its ends apart
        if (same_way < 0.0) std::swap(from, to);
        return drawing_sheet_line(geom, from, to);
    }
    // How far a curve reaches along that direction, provided it still draws as a line there.
    const Eigen::Vector3d sight =
        drawing_vector(geom["sheet_axes"][0])->cross(*drawing_vector(geom["sheet_axes"][1]));
    if (std::fabs(sight.dot(*way)) > 1e-6) return std::nullopt;
    gp_Trsf turn;
    turn.SetTransformation(gp_Ax3(gp_Pnt(0, 0, 0), gp_Dir(sight.x(), sight.y(), sight.z()),
                                  gp_Dir(way->x(), way->y(), way->z())));
    Bnd_Box box;
    BRepBndLib::AddOptimal(edge.Moved(TopLoc_Location(turn)), box, false, false);
    if (box.IsVoid()) return std::nullopt;
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    if (y1 - y0 > 1e-4) return std::nullopt;
    const double x = from.dot(*way);
    return drawing_sheet_line(geom, from + (x0 - x) * *way, from + (x1 - x) * *way);
}

// Sheet mm within which a point lies at the end of a line.
constexpr double kLineEnd = 1e-3;

// Use only straight, visible model edges for sheet-point picks. Free-floating points and
// ambiguous projected geometry remain explicit unassociated dimensions.
// A section's cut-plane line can lie on top of a model edge's projection; the model edge wins
// that tie. `reach` is how far (sheet mm) the point may lie off the line.
json drawing_point_anchor(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                          const json& geom, const json& point,
                          const std::string& source_sid = {}, double reach = 0.05) {
    if (!is_xy(point) || !geom.contains("visible") || !geom.contains("visible_src")) return nullptr;
    const json& lines = geom["visible"];
    const json& sources = geom["visible_src"];
    if (!lines.is_array() || !sources.is_array()) return nullptr;
    const double px = point[0].get<double>(), py = point[1].get<double>();
    double best = reach;
    json anchor;
    for (std::size_t i = 0; i < lines.size() && i < sources.size(); ++i) {
        if (!source_sid.empty() &&
            (!sources[i].is_object() || sources[i].value("sid", std::string()) != source_sid))
            continue;
        const json& line = lines[i];
        if (!line.is_array() || line.size() != 2 || !is_xy(line[0]) || !is_xy(line[1])) continue;
        const double x = line[0][0].get<double>(), y = line[0][1].get<double>();
        const double dx = line[1][0].get<double>() - x, dy = line[1][1].get<double>() - y;
        const double length2 = dx * dx + dy * dy;
        if (length2 < 1e-12) continue;
        const double t = std::clamp(((px - x) * dx + (py - y) * dy) / length2, 0.0, 1.0);
        const double distance = std::hypot(px - x - t * dx, py - y - t * dy);
        if (distance > best) continue;
        json candidate = drawing_edge_anchor(s, shapes, sources[i]);
        if (candidate.is_null()) continue;
        if (!anchor.is_null() && std::fabs(distance - best) < 1e-7 &&
            candidate["provenance"] != anchor["provenance"]) {
            const bool cut = candidate.contains("section_face");
            if (cut != anchor.contains("section_face")) {
                if (cut) continue;  // keep the model edge already found
            } else {
                return nullptr;
            }
        }
        best = distance;
        // Versions before 0.4.0 read only these two, and measure along the visible piece.
        candidate["fraction"] = t;
        candidate["line_vector"] = json::array({dx, dy});
        if (candidate.contains("selector")) {
            const auto whole = drawing_whole_line(geom, shapes, candidate, candidate["body"].get<int>(),
                                                  sources[i].value("edge_id", 0));
            if (whole && candidate["selector"].value("surf", json()) != "line") {
                const Eigen::Vector3d way = *drawing_edge_way(geom, candidate);
                candidate["edge_direction"] = {way.x(), way.y(), way.z()};
            }
            if (whole) {
                const double at = whole->along(x + t * dx, y + t * dy), length = whole->length();
                const double run = std::sqrt(length2);
                const bool piece_end = t * run < kLineEnd || (1.0 - t) * run < kLineEnd;
                if (piece_end && at > kLineEnd && at < length - kLineEnd)
                    // Where something covers the edge, or cuts it: the piece's first or last end.
                    candidate["visible_end"] = whole->along(x + 0.5 * dx, y + 0.5 * dy) > at ? 0 : 1;
                else
                    candidate["edge_fraction"] = std::clamp(at / length, 0.0, 1.0);
            }
        }
        anchor = std::move(candidate);
    }
    return anchor;
}

const DrawingSession::BodyEdges& drawing_body_edges(const DrawingSession& s,
                                                    const std::vector<TopoDS_Shape>& shapes, int body) {
    if (const auto known = s.body_edges.find(body); known != s.body_edges.end()) return known->second;
    const TopoDS_Shape& shape = shapes[static_cast<std::size_t>(body) - 1];
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    DrawingSession::BodyEdges measured;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const std::string owner = drawing_edge_owner(s, body, i);
        if (owner.empty()) continue;
        measured.edges.push_back(edge_info(TopoDS::Edge(edges(i)), i - 1));
        measured.edges.back().owner = owner;
    }
    measured.diagonal = bbox_diag(shape);
    return s.body_edges.emplace(body, std::move(measured)).first->second;
}

bool resolve_drawing_edge(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                          const json& anchor, int& body_id, int& edge_id) {
    if (!anchor.is_object() || !anchor.contains("selector") ||
        !anchor["selector"].is_object()) return false;
    const json& selector = anchor["selector"];
    const std::string owner = selector.value("owner_feature", std::string());
    body_id = anchor.value("body", 0);
    if (owner.empty() || body_id < 1 || body_id > static_cast<int>(shapes.size())) return false;
    const DrawingSession::BodyEdges& body = drawing_body_edges(s, shapes, body_id);
    const std::string surf = selector.contains("surf") && selector["surf"].is_string()
                                 ? selector["surf"].get<std::string>() : std::string();
    std::vector<TopoInfo> candidates;
    for (const TopoInfo& info : body.edges)
        if (info.owner == owner && (surf.empty() || info.surf == surf)) candidates.push_back(info);
    const ResolveResult result = resolve(selector, candidates, body.diagonal);
    if (result.index) {
        edge_id = *result.index + 1;
        return true;
    }
    // A changed radius changes circumference but not a circular edge's centre.
    // Accept that case only when one edge of the original owner retains the recorded centre;
    // never fall back to an arbitrary same-kind edge. Concentric rims of one owner (a
    // mirrored boss and the pilot hole through it) share that centre: then the rim whose
    // radius is clearly nearest the recorded one is taken, or none.
    if (!selector.contains("centroid") || !selector["centroid"].is_array() ||
        selector["centroid"].size() != 3) return false;
    const auto& center = selector["centroid"];
    const Eigen::Vector3d old_center(center[0].get<double>(), center[1].get<double>(),
                                     center[2].get<double>());
    std::vector<const TopoInfo*> concentric;
    for (const auto& candidate : candidates)
        if ((candidate.centroid - old_center).norm() < 1e-4) concentric.push_back(&candidate);
    if (concentric.empty()) return false;
    if (concentric.size() > 1) {
        const double old_radius = selector.value("radius", 0.0);
        if (!(old_radius > 0.0)) return false;
        const auto gap = [&](const TopoInfo* info) {
            return info->radius ? std::fabs(*info->radius - old_radius)
                                : std::numeric_limits<double>::infinity();
        };
        std::sort(concentric.begin(), concentric.end(),
                  [&](const TopoInfo* a, const TopoInfo* b) { return gap(a) < gap(b); });
        if (!(gap(concentric[1]) > 2.0 * gap(concentric[0]) + 1e-6)) return false;
    }
    edge_id = concentric.front()->index + 1;
    return true;
}

const json* drawing_anchor_line(const json& geom, int body, int edge) {
    if (!geom.contains("visible") || !geom.contains("visible_src")) return nullptr;
    const json& lines = geom["visible"];
    const json& sources = geom["visible_src"];
    if (!lines.is_array() || !sources.is_array()) return nullptr;
    const json* found = nullptr;
    for (std::size_t i = 0; i < lines.size() && i < sources.size(); ++i) {
        const json& src = sources[i];
        if (!src.is_object() || src.value("kind", std::string()) != "edge" ||
            src.value("body", 0) != body || src.value("edge_id", 0) != edge) continue;
        if (!lines[i].is_array() || lines[i].size() != 2 ||
            !is_xy(lines[i][0]) || !is_xy(lines[i][1]) || found) return nullptr;
        found = &lines[i];
    }
    return found;
}

double point_segment_distance(const json& p, const json& line) {
    const double x = line[0][0].get<double>(), y = line[0][1].get<double>();
    const double dx = line[1][0].get<double>() - x, dy = line[1][1].get<double>() - y;
    const double px = p[0].get<double>() - x, py = p[1].get<double>() - y;
    const double length2 = dx * dx + dy * dy;
    const double t = length2 < 1e-12 ? 0.0 : std::clamp((px * dx + py * dy) / length2, 0.0, 1.0);
    return std::hypot(px - t * dx, py - t * dy);
}

// The straight visible cut-plane line a section anchor's face produces in this view. A plane
// can cut one face more than once (both walls of a tube); then the line nearest the anchor's
// previous sheet point is taken, but only when it is clearly nearer than every other one.
const json* drawing_section_line(const json& geom, int body, int face, const json& previous) {
    if (!geom.contains("visible") || !geom.contains("visible_src")) return nullptr;
    const json& lines = geom["visible"];
    const json& sources = geom["visible_src"];
    if (!lines.is_array() || !sources.is_array()) return nullptr;
    std::vector<const json*> found;
    for (std::size_t i = 0; i < lines.size() && i < sources.size(); ++i) {
        const json& src = sources[i];
        if (!src.is_object() || src.value("kind", std::string()) != "section" ||
            src.value("body", 0) != body || src.value("face_id", 0) != face) continue;
        if (!lines[i].is_array() || lines[i].size() != 2 ||
            !is_xy(lines[i][0]) || !is_xy(lines[i][1])) continue;
        found.push_back(&lines[i]);
    }
    if (found.size() == 1) return found.front();
    if (found.empty() || !is_xy(previous)) return nullptr;
    std::sort(found.begin(), found.end(), [&](const json* a, const json* b) {
        return point_segment_distance(previous, *a) < point_segment_distance(previous, *b);
    });
    const double nearest = point_segment_distance(previous, *found[0]);
    const double next = point_segment_distance(previous, *found[1]);
    return next > 2.0 * nearest + 1e-6 ? found.front() : nullptr;
}

// Fills in where along its whole edge an anchor saved before 0.4.0 lay. Those recorded only how
// far along the visible piece; the edge as it was then, and the point drawn on it, tell the rest.
// False when the two do not fit together. `now` is the edge as it is today.
bool read_older_anchor(const json& geom, json& anchor, const json& drawn, const TopoDS_Edge& edge,
                       const SheetLine& now) {
    const json& old = anchor["selector"];
    const auto middle = drawing_vector(old.value("centroid", json()));
    const auto way = drawing_edge_way(geom, anchor);
    const json measure = old.value("area_or_len", json()), radius = old.value("radius", json());
    if (!is_xy(drawn) || !middle || !way || !measure.is_number()) return false;
    const double length = measure.get<double>();
    std::optional<SheetLine> whole;
    const TopoInfo info = edge_info(edge, 0);
    if ((info.centroid - *middle).norm() < 1e-5 && info.measure && std::fabs(*info.measure - length) < 1e-5) {
        whole = now;
    } else {
        double half = 0.0;
        if (old.value("surf", json()) == "line") half = 0.5 * length;
        else if (radius.is_number() &&
                 std::fabs(length - 2.0 * CHUDWARE_PI * radius.get<double>()) < 1e-4) half = radius.get<double>();
        else return false;  // nothing says how far that curve reached
        whole = drawing_sheet_line(geom, *middle - half * *way, *middle + half * *way);
    }
    const double run = std::hypot(anchor["line_vector"][0].get<double>(),
                                  anchor["line_vector"][1].get<double>());
    if (!whole || run < 1e-6) return false;
    // A leader could be placed 0.5 off its line, and the view enlarged since.
    const double reach = 0.6 * std::max(1.0, whole->length() / run);
    const double x = drawn[0].get<double>(), y = drawn[1].get<double>(), t = anchor.value("fraction", 0.0);
    const double at = whole->along(x, y);
    if (whole->off(x, y) > reach || at < -reach || at > whole->length() + reach) return false;
    if ((t * run < kLineEnd || (1.0 - t) * run < kLineEnd) && at > kLineEnd &&
        at < whole->length() - kLineEnd) {
        const double same_way = (whole->to[0] - whole->from[0]) * anchor["line_vector"][0].get<double>() +
                                (whole->to[1] - whole->from[1]) * anchor["line_vector"][1].get<double>();
        anchor["visible_end"] = (t < 0.5) == (same_way > 0.0) ? 0 : 1;
        anchor["was_at"] = at / whole->length();
    } else {
        anchor["edge_fraction"] = std::clamp(at / whole->length(), 0.0, 1.0);
    }
    return true;
}

// Whether a view shows any of an edge. A section or a detail can have cut it away.
bool drawing_shows_edge(const json& geom, int body, int edge) {
    for (const char* layer : {"visible_src", "hidden_src"})
        for (const json& src : geom.value(layer, json::array()))
            if (src.is_object() && src.value("kind", std::string()) == "edge" &&
                src.value("body", 0) == body && src.value("edge_id", 0) == edge) return true;
    return false;
}

bool drawing_cuts_model(const json& geom) {
    const std::string type = geom.value("type", json()).is_string() ? geom["type"] : json("");
    return type == "section" || type == "detail";
}

// `previous` is where the point was drawn when the annotation was made.
bool resolve_drawing_point(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                           const json& geom, json anchor, json& point,
                           const json& previous = json()) {
    if (!anchor.is_object() || !is_xy(anchor.value("line_vector", json()))) return false;
    anchor = drawing_moved_anchor(s, std::move(anchor));
    int body = 0, edge = 0;
    if (anchor.contains("section_face")) {
        if (!resolve_drawing_section_face(s, shapes, anchor, body, edge)) return false;
        const json* line = drawing_section_line(geom, body, edge, previous);
        if (!line) return false;
        const double dx = anchor["line_vector"][0].get<double>(), dy = anchor["line_vector"][1].get<double>();
        const double t = anchor.value("fraction", 0.0);
        const double lx = (*line)[1][0].get<double>() - (*line)[0][0].get<double>();
        const double ly = (*line)[1][1].get<double>() - (*line)[0][1].get<double>();
        // Projectors can reverse a polyline's endpoints. Without a stable endpoint
        // correspondence, retaining its old interpolation fraction would guess.
        if (lx * dx + ly * dy <= 1e-10) return false;
        point = json::array({(*line)[0][0].get<double>() + t * lx, (*line)[0][1].get<double>() + t * ly});
        return true;
    }
    if (!resolve_drawing_edge(s, shapes, anchor, body, edge)) return false;
    if (drawing_cuts_model(geom) && !drawing_shows_edge(geom, body, edge)) return false;
    const auto whole = drawing_whole_line(geom, shapes, anchor, body, edge);
    if (!whole) return false;
    if (!anchor.contains("edge_fraction") && !anchor.contains("visible_end") &&
        !read_older_anchor(geom, anchor, previous, drawing_model_edge(shapes, body, edge), *whole))
        return false;
    double at = 0.0;
    if (anchor.contains("visible_end")) {
        // Where something covers or cuts the edge: only the drawn piece knows that.
        const json* line = drawing_anchor_line(geom, body, edge);
        if (!line) return false;
        double from = whole->along((*line)[0][0].get<double>(), (*line)[0][1].get<double>());
        double to = whole->along((*line)[1][0].get<double>(), (*line)[1][1].get<double>());
        if (from > to) std::swap(from, to);
        const bool last = anchor["visible_end"] == 1;
        const double end = last ? to : from;
        if (end < kLineEnd || end > whole->length() - kLineEnd) return false;  // nothing does any more
        at = end / whole->length();
        // An older anchor names its end by the sheet, which a view turned since has mirrored.
        if (anchor.contains("was_at")) {
            const double was = anchor["was_at"].get<double>() * whole->length();
            if (std::fabs(was - end) > std::fabs(was - (last ? from : to))) return false;
        }
    } else {
        at = anchor["edge_fraction"].get<double>();
    }
    point = json::array({whole->from[0] + at * (whole->to[0] - whole->from[0]),
                         whole->from[1] + at * (whole->to[1] - whole->from[1])});
    return true;
}

void move_annotation_label(json& ann, const json& before, const json& after) {
    if (!is_xy(before) || !is_xy(after) || !is_xy(ann.value("pos", json()))) return;
    ann["pos"] = json::array({ann["pos"][0].get<double>() + after[0].get<double>() - before[0].get<double>(),
                              ann["pos"][1].get<double>() + after[1].get<double>() - before[1].get<double>()});
}

// The circle a model edge makes on the sheet when seen along its axis, covered or not.
json drawing_whole_circle(const json& geom, const TopoDS_Edge& edge) {
    if (edge.IsNull() || !geom.contains("sheet_axes")) return nullptr;
    const BRepAdaptor_Curve curve(edge);
    if (curve.GetType() != GeomAbs_Circle) return nullptr;
    const gp_Circ circle = curve.Circle();
    const gp_Dir axis = circle.Axis().Direction();
    for (const json& across : geom["sheet_axes"])
        if (std::fabs(v_dot(across.get<Vec3>(), {axis.X(), axis.Y(), axis.Z()})) > 1e-9) return nullptr;
    const gp_Pnt c = circle.Location();
    const auto centre = drawing_sheet_point(geom, {c.X(), c.Y(), c.Z()});
    if (!centre) return nullptr;
    const double span = std::fabs(curve.LastParameter() - curve.FirstParameter());
    return json{{"center", *centre}, {"radius", circle.Radius() * geom.value("scale", 1.0)},
                {"closed", std::fabs(span - 2.0 * CHUDWARE_PI) < 1e-6}};
}

// Whether two places in a view are one in the model, whatever the view's scale. The holes of two bolted parts can be a few ten-thousandths of a mm apart.
bool drawing_same_place(const json& geom, double ax, double ay, double bx, double by) {
    return std::hypot(ax - bx, ay - by) < 0.01 * std::fabs(geom.value("scale", 1.0));
}

bool drawing_same_size(const json& geom, double ar, double br) {
    return std::fabs(ar - br) < 1e-4 * std::fabs(geom.value("scale", 1.0));
}

// The full circles of sheet radius `radius` in a view, one for each place. A through hole's two
// rims share one centre and count once, while a pattern of N holes counts N. A circle that
// something covers in part counts too. `covered`: those in the model that the view does not show.
int count_view_holes(const json& geom, const std::vector<TopoDS_Shape>& shapes, double radius,
                     int* covered = nullptr) {
    std::vector<std::array<double, 2>> centers;
    const auto add = [&](const json& circle) {
        if (!drawing_same_size(geom, circle.value("radius", 0.0), radius)) return;
        const double x = circle["center"][0].get<double>(), y = circle["center"][1].get<double>();
        if (std::none_of(centers.begin(), centers.end(), [&](const std::array<double, 2>& c) {
                return drawing_same_place(geom, c[0], c[1], x, y); }))
            centers.push_back({x, y});
    };
    const bool cuts = drawing_cuts_model(geom);
    for (const json& arc : items(geom, "arcs")) {
        if (arc.value("closed", false)) { add(arc); continue; }
        const json src = arc.value("src", json());
        if (cuts || !drawing_same_size(geom, arc.value("radius", 0.0), radius) || !src.is_object() ||
            src.value("kind", std::string()) != "edge") continue;
        const json whole = drawing_whole_circle(
            geom, drawing_model_edge(shapes, src.value("body", 0), src.value("edge_id", 0)));
        if (whole.is_object() && whole["closed"] == true) add(whole);
    }
    const std::size_t shown = centers.size();
    if (covered) {
        for (const TopoDS_Shape& shape : shapes) {
            TopTools_IndexedMapOfShape edges;
            TopExp::MapShapes(shape, TopAbs_EDGE, edges);
            for (int i = 1; i <= edges.Extent(); ++i) {
                const json whole = drawing_whole_circle(geom, TopoDS::Edge(edges(i)));
                if (whole.is_object() && whole["closed"] == true) add(whole);
            }
        }
        *covered = static_cast<int>(centers.size() - shown);
    }
    return static_cast<int>(shown);
}

// The circle an annotation measures. When both the size and the depth of a hole changed, its
// recorded edge no longer matches; the owner's circles at the same place still identify it, as
// long as they agree on one radius.
json drawing_measured_circle(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                             const json& geom, const json& ann) {
    const json anchor = drawing_moved_anchor(
        s, ann.value("model_anchors", json::object()).value("arc", json()));
    if (!geom.contains("arcs") || !geom["arcs"].is_array()) return nullptr;
    int body = 0, edge = 0;
    const json* hit = nullptr;
    if (anchor.is_object() && anchor.contains("section_face")) {
        // A circle the section plane cut out of a source face (a bore cut across its axis).
        int face = 0;
        if (!resolve_drawing_section_face(s, shapes, anchor, body, face)) return nullptr;
        const json previous = ann.value("center", json());
        double best = 0.0, runner_up = -1.0;
        for (const json& arc : geom["arcs"]) {
            const json src = arc.value("src", json());
            if (!src.is_object() || src.value("kind", std::string()) != "section" ||
                src.value("body", 0) != body || src.value("face_id", 0) != face ||
                !is_xy(arc.value("center", json()))) continue;
            const double d = is_xy(previous)
                ? std::hypot(arc["center"][0].get<double>() - previous[0].get<double>(),
                             arc["center"][1].get<double>() - previous[1].get<double>())
                : 0.0;
            if (!hit || d < best) {
                runner_up = hit ? best : runner_up;
                best = d;
                hit = &arc;
            } else if (runner_up < 0.0 || d < runner_up) {
                runner_up = d;
            }
        }
        if (hit && runner_up >= 0.0 && !(runner_up > 2.0 * best + 1e-6)) return nullptr;
        return hit ? *hit : json(nullptr);
    }
    if (resolve_drawing_edge(s, shapes, anchor, body, edge)) {
        if (drawing_cuts_model(geom) && !drawing_shows_edge(geom, body, edge)) return nullptr;
        return drawing_whole_circle(geom, drawing_model_edge(shapes, body, edge));
    }
    std::string owner = ann.value("feature_ref", std::string());
    if (anchor.is_object() && anchor.contains("selector"))
        owner = anchor["selector"].value("owner_feature", std::string());
    const json center = ann.value("center", json());
    if (owner.empty() || !is_xy(center)) return nullptr;
    for (const json& arc : geom["arcs"]) {
        const json src = arc.value("src", json());
        if (!arc.value("closed", false) || !src.is_object() || !is_xy(arc.value("center", json())) ||
            std::hypot(arc["center"][0].get<double>() - center[0].get<double>(),
                       arc["center"][1].get<double>() - center[1].get<double>()) > 1e-3 ||
            drawing_edge_owner(s, src.value("body", 0), src.value("edge_id", 0)) != owner) continue;
        if (hit && std::fabs(hit->value("radius", 0.0) - arc.value("radius", 0.0)) > 1e-6) return nullptr;
        if (!hit) hit = &arc;
    }
    return hit ? *hit : json(nullptr);
}

void refresh_hole_callout_fields(const DrawingSession& s, json& ann);
json drawing_chamfer_values(const DrawingSession& s, const std::string& feature);
std::string compose_chamfer(const json& ann, const std::string& units);

// Annotations whose only model contact is a leader arrow at `a`: notes and GD&T symbols.
bool leader_annotation(const std::string& kind) {
    return kind == "note" || kind == "gdt_frame" || kind == "datum_feature" ||
           kind == "datum_target" || kind == "surface_finish" || kind == "weld_symbol" ||
           kind == "balloon";
}

// What a leader arrow at `point` touches: a straight visible model line (or section cut line),
// else the ring of a projected circle. Null when it touches no model geometry.
json drawing_leader_anchor(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                           const json& geom, const json& point) {
    if (!is_xy(point)) return nullptr;
    // A leader is drawn by hand-eye placement, so it may sit a little off the line it points at.
    constexpr double kLeaderReach = 0.5;
    json line = drawing_point_anchor(s, shapes, geom, point, {}, kLeaderReach);
    if (!line.is_null()) return json{{"line", line}};
    const json* arc = nearest_arc(geom, point, -1);
    if (!arc || !arc->contains("src") || !is_xy(arc->value("center", json()))) return nullptr;
    const double cx = (*arc)["center"][0].get<double>(), cy = (*arc)["center"][1].get<double>();
    const double px = point[0].get<double>(), py = point[1].get<double>();
    const double r = arc->value("radius", 0.0);
    if (!(r > 1e-9) || std::fabs(std::hypot(px - cx, py - cy) - r) > kLeaderReach) return nullptr;
    json edge = drawing_edge_anchor(s, shapes, (*arc)["src"]);
    if (edge.is_null()) return nullptr;
    return json{{"arc", edge}, {"center", (*arc)["center"]},
                {"angle", std::atan2(py - cy, px - cx)}};
}

// Moves a leader annotation's arrow (and its text with it) to where its anchor's model geometry
// is now. One whose geometry cannot be found again is marked stale, like a dimension: its arrow
// would point at the wrong thing.
void refresh_leader_annotation(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                               const json& geom, json& ann) {
    const json anchors = ann.value("model_anchors", json());
    if (!anchors.is_object() || !anchors.contains("leader") || !is_xy(ann.value("a", json())))
        return;
    const json& leader = anchors["leader"];
    ann["stale"] = true;
    ann["stale_reason"] = "the model edge its arrow points at cannot be re-resolved";
    json point;
    if (leader.contains("line")) {
        if (!resolve_drawing_point(s, shapes, geom, leader["line"], point, ann["a"])) return;
    } else if (leader.contains("arc")) {
        const json circle_ann = {{"model_anchors", {{"arc", leader["arc"]}}},
                                 {"center", leader.value("center", json())}};
        const json arc = drawing_measured_circle(s, shapes, geom, circle_ann);
        if (arc.is_null()) return;
        const double r = arc.value("radius", 0.0), angle = leader.value("angle", 0.0);
        point = json::array({arc["center"][0].get<double>() + r * std::cos(angle),
                             arc["center"][1].get<double>() + r * std::sin(angle)});
    } else {
        return;
    }
    move_annotation_label(ann, ann["a"], point);
    ann["a"] = point;
    ann.erase("stale");
    ann.erase("stale_reason");
}

// Whether the width and height of a view's picture are sizes of the part. Those of a detail are
// its circle's, and a view that looks at an angle foreshortens.
bool drawing_shows_overall_size(const json& geom) {
    if (geom.value("orientation", json()) == "detail") return false;
    if (geom.value("orientation", json()) == "section" || !geom.contains("sheet_axes")) return true;
    for (const json& axis : geom["sheet_axes"]) {
        double most = 0.0;
        for (const json& part : axis) most = std::max(most, std::fabs(part.get<double>()));
        if (most < 1.0 - 1e-9) return false;
    }
    return true;
}

// Whether something in a view fixes where `point` lies along `way` (sheet mm): a line's end, a
// circle's centre, or a line that crosses that direction.
bool drawing_point_held(const json& geom, const json& point, double way_x, double way_y) {
    constexpr double kOn = 0.05;
    if (!is_xy(point)) return false;
    const double px = point[0].get<double>(), py = point[1].get<double>();
    const double way = std::hypot(way_x, way_y);
    if (way < 1e-9) return false;
    const auto near_to = [&](const json& q) {
        return is_xy(q) && std::hypot(q[0].get<double>() - px, q[1].get<double>() - py) <= kOn;
    };
    static const json none = json::array();
    for (const json& arc : geom.contains("arcs") ? geom["arcs"] : none)
        if (near_to(arc.value("center", json()))) return true;
    for (const char* layer : {"visible", "hidden"})
        for (const json& line : geom.contains(layer) ? geom[layer] : none) {
            if (!line.is_array() || line.size() < 2) continue;
            if (near_to(line.front()) || near_to(line.back())) return true;
            for (std::size_t i = 1; i < line.size(); ++i) {
                const double x = line[i - 1][0].get<double>(), y = line[i - 1][1].get<double>();
                const double dx = line[i][0].get<double>() - x, dy = line[i][1].get<double>() - y;
                const double length = std::hypot(dx, dy);
                if (length < 1e-9 || std::fabs(dx * way_y - dy * way_x) < 0.05 * length * way) continue;
                const double t = std::clamp(((px - x) * dx + (py - y) * dy) / (length * length), 0.0, 1.0);
                if (std::hypot(px - x - t * dx, py - y - t * dy) <= kOn) return true;
            }
        }
    return false;
}

// The same for all points a length, angle or ordinate dimension measures between.
bool drawing_dimension_held(const json& geom, const json& ann, const std::string& kind) {
    const json a = ann.value("a", json());
    if (kind == "ordinate_dim") {
        const bool x = ann.value("axis", std::string("x")) == "x";
        return drawing_point_held(geom, a, x, !x) &&
               drawing_point_held(geom, ann.value("origin", json()), x, !x);
    }
    const json b = ann.value("b", json());
    if (!is_xy(a) || !is_xy(b)) return false;
    double dx = b[0].get<double>() - a[0].get<double>(), dy = b[1].get<double>() - a[1].get<double>();
    if (kind == "linear_dim") (std::fabs(dx) >= std::fabs(dy) ? dy : dx) = 0.0;
    if (!drawing_point_held(geom, a, dx, dy) || !drawing_point_held(geom, b, dx, dy)) return false;
    const json other = ann.value("line2", json());
    if (kind != "angular_dim") return true;
    if (!other.is_array() || other.size() != 2 || !is_xy(other[0]) || !is_xy(other[1])) return false;
    dx = other[1][0].get<double>() - other[0][0].get<double>();
    dy = other[1][1].get<double>() - other[0][1].get<double>();
    return drawing_point_held(geom, other[0], dx, dy) && drawing_point_held(geom, other[1], dx, dy);
}

// Whether a view has the circle an annotation without model anchors measures.
bool drawing_circle_held(const json& geom, const std::vector<TopoDS_Shape>& shapes, const json& ann) {
    const json centre = ann.value("center", json());
    if (!is_xy(centre)) return false;
    const auto same = [&](const json& circle) {
        const json c = circle.value("center", json());
        return is_xy(c) && std::fabs(circle.value("radius", 0.0) - ann.value("radius", 0.0)) < 1e-3 &&
               std::hypot(c[0].get<double>() - centre[0].get<double>(),
                          c[1].get<double>() - centre[1].get<double>()) < 1e-3;
    };
    for (const json& arc : items(geom, "arcs"))
        if (same(arc)) return true;
    for (const TopoDS_Shape& shape : shapes) {  // something may cover it
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(shape, TopAbs_EDGE, edges);
        for (int i = 1; i <= edges.Extent(); ++i) {
            const json circle = drawing_whole_circle(geom, TopoDS::Edge(edges(i)));
            if (circle.is_object() && same(circle)) return true;
        }
    }
    return false;
}

// Three or more equal holes around one centre: their pitch circle {center, radius}, else null.
json drawing_pitch_circle(const std::vector<json>& holes) {
    if (holes.size() < 3) return nullptr;
    double x = 0.0, y = 0.0;
    for (const json& hole : holes) {
        x += hole["center"][0].get<double>() / holes.size();
        y += hole["center"][1].get<double>() / holes.size();
    }
    const auto away = [&](const json& hole) {
        return std::hypot(hole["center"][0].get<double>() - x, hole["center"][1].get<double>() - y);
    };
    const double radius = away(holes.front());
    for (const json& hole : holes)
        if (radius < 1e-3 || std::fabs(away(hole) - radius) > 0.002 * radius + 1e-4 ||
            std::fabs(hole.value("radius", 0.0) - holes.front().value("radius", 0.0)) > 1e-4)
            return nullptr;
    return json{{"center", {x, y}}, {"radius", radius}};
}

// The holes in a view, one of each concentric set, whose pitch circle an annotation shows.
std::vector<json> drawing_pitch_holes(const json& geom, const json& ann) {
    std::vector<json> holes;
    const json centre = ann.value("center", json());
    if (!is_xy(centre)) return holes;
    const double cx = centre[0].get<double>(), cy = centre[1].get<double>(), r = ann.value("radius", 0.0);
    std::map<long long, std::vector<json>> by_size;
    for (const json& arc : items(geom, "arcs")) {
        if (!arc.value("closed", false)) continue;
        const double x = arc["center"][0].get<double>(), y = arc["center"][1].get<double>();
        if (std::fabs(std::hypot(x - cx, y - cy) - r) > 0.002 * r + 1e-3) continue;
        std::vector<json>& equal = by_size[std::llround(arc.value("radius", 0.0) * 1e3)];
        if (std::none_of(equal.begin(), equal.end(), [&](const json& hole) {
                return drawing_same_place(geom, hole["center"][0].get<double>(),
                                          hole["center"][1].get<double>(), x, y); }))
            equal.push_back(arc);
    }
    for (const auto& [size, equal] : by_size) {
        const json circle = drawing_pitch_circle(equal);
        if (circle.is_null() || equal.size() <= holes.size() ||
            std::fabs(circle["radius"].get<double>() - r) > 1e-3 ||
            std::hypot(circle["center"][0].get<double>() - cx,
                       circle["center"][1].get<double>() - cy) > 1e-3) continue;
        holes = equal;
    }
    return holes;
}

// The pitch circle of the holes an annotation was made for, where they are now.
json drawing_moved_pitch_circle(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                                const json& geom, const json& anchors) {
    std::vector<json> holes;
    for (const json& anchor : anchors) {
        const json hole = drawing_measured_circle(s, shapes, geom, {{"model_anchors", {{"arc", anchor}}}});
        if (hole.is_null()) return nullptr;
        holes.push_back(hole);
    }
    return drawing_pitch_circle(holes);
}

// Where those lines or centres put the point now; false when one is gone or they part ways.
bool resolve_ordinate_point(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                            const json& geom, const json& anchors, bool along_x, json& point) {
    if (!anchors.is_array() || anchors.empty()) return false;
    const json previous = point;
    json found;
    for (const json& anchor : anchors) {
        json at;
        if (anchor.contains("line")) {
            if (!resolve_drawing_point(s, shapes, geom, anchor["line"], at, previous)) return false;
        } else {
            const json circle = drawing_measured_circle(
                s, shapes, geom, {{"model_anchors", {{"arc", anchor.value("arc", json())}}},
                                  {"center", anchor.value("center", json())}});
            if (circle.is_null()) return false;
            at = circle["center"];
        }
        const std::size_t axis = along_x ? 0 : 1;
        if (!found.is_null() && std::fabs(found[axis].get<double>() - at[axis].get<double>()) > 1e-3)
            return false;
        if (found.is_null()) found = at;
    }
    point = found;
    return true;
}

// What an ordinate dimension's point lies on: the lines that end there or cross the measured
// direction, else the circles centred there. Edges can share a place in a view, so all that put
// the point at the same coordinate are kept, and must agree on it later.
json drawing_ordinate_anchors(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                              const json& geom, const json& point, bool along_x) {
    constexpr double kReach = 0.05;
    const double px = point[0].get<double>(), py = point[1].get<double>();
    // A pick can be a little off several edges: those nearest to it along the measured direction.
    const auto agreeing = [&](const json& candidates) {
        json kept = json::array();
        std::vector<std::pair<double, json>> placed;
        const std::size_t axis = along_x ? 0 : 1;
        double nearest = kReach + 1e-9;
        for (const json& candidate : candidates) {
            json at = point;
            if (!resolve_ordinate_point(s, shapes, geom, json::array({candidate}), along_x, at)) continue;
            placed.emplace_back(at[axis].get<double>() - point[axis].get<double>(), candidate);
            if (std::fabs(placed.back().first) < std::fabs(nearest)) nearest = placed.back().first;
        }
        for (const auto& [off, candidate] : placed)
            if (std::fabs(off - nearest) < 5e-4) kept.push_back(candidate);
        return kept;
    };
    json crossing = json::array(), others = json::array();
    static const json none = json::array();
    const json& sources = geom.contains("visible_src") ? geom["visible_src"] : none;
    const json& lines = geom.contains("visible") ? geom["visible"] : none;
    std::set<std::string> tried;
    for (std::size_t i = 0; i < lines.size() && i < sources.size(); ++i) {
        const json& line = lines[i];
        if (line.size() != 2 || !sources[i].is_object()) continue;
        const double x = line[0][0].get<double>(), y = line[0][1].get<double>();
        const double dx = line[1][0].get<double>() - x, dy = line[1][1].get<double>() - y;
        const double length = std::hypot(dx, dy);
        if (length < 1e-6) continue;
        const double t = std::clamp(((px - x) * dx + (py - y) * dy) / (length * length), 0.0, 1.0);
        if (std::hypot(px - x - t * dx, py - y - t * dy) > kReach) continue;
        const std::string sid = sources[i].value("sid", std::string());
        if (sid.empty() || !tried.insert(sid).second) continue;
        json anchor = drawing_point_anchor(s, shapes, geom, point, sid);
        if (anchor.is_null()) continue;
        (std::fabs(along_x ? dy : dx) > 0.05 * length ? crossing : others)
            .push_back({{"line", std::move(anchor)}});
    }
    crossing = agreeing(crossing);
    if (!crossing.empty()) return crossing;
    json centres = json::array();
    for (const json& arc : geom.contains("arcs") ? geom["arcs"] : none) {
        const json c = arc.value("center", json());
        if (!is_xy(c) || std::hypot(c[0].get<double>() - px, c[1].get<double>() - py) > kReach) continue;
        json anchor = drawing_edge_anchor(s, shapes, arc.value("src", json()));
        if (!anchor.is_null()) centres.push_back({{"arc", std::move(anchor)}, {"center", c}});
    }
    centres = agreeing(centres);
    return centres.empty() ? agreeing(others) : centres;
}

// Marks a dimension that has no model anchors once what it was drawn on is no longer there.
// One that never lay on anything, like a size typed on the paper, stays as it is.
void check_unanchored_dimension(const std::vector<TopoDS_Shape>& shapes, const json& geom, json& ann,
                                const std::string& kind) {
    bool lost = false;
    if (kind == "radial_dim" || kind == "diameter_dim" || kind == "hole_callout")
        lost = !drawing_circle_held(geom, shapes, ann) && drawing_pitch_holes(geom, ann).empty();
    else if (ann.value("held", kind == "ordinate_dim"))
        lost = !drawing_dimension_held(geom, ann, kind);
    ann["lost"] = lost;
    if (!lost && kind == "hole_callout") return;
    ann["stale"] = true;
    ann["stale_reason"] = lost ? "the model no longer has what it was measured on"
                               : "dimension has no resolvable model anchors";
}

// The "4x" of an automatic diameter follows the holes of that size in its view. False when the
// annotation had to be marked: something covers holes it counted, or it dates from before 0.4.0
// and its number, which someone may have typed, is no longer the view's.
bool refresh_automatic_count(json& ann, const json& geom, const std::vector<TopoDS_Shape>& shapes,
                             double radius) {
    const bool follows = ann.value("count_auto", false);
    if (!follows && (ann.contains("count_auto") || !ann.value("auto", false))) return true;
    int covered = 0;
    const int count = count_view_holes(geom, shapes, radius, &covered);
    const int before = std::max(1, ann.value("count", 0));
    if (follows && (count >= before || covered == 0)) {
        ann["count"] = count > 1 ? count : 0;
        return true;
    }
    if (!follows) {
        int whole = 0;  // before 0.4.0 a circle covered in part was not counted
        for (const json& arc : items(geom, "arcs"))
            if (arc.value("closed", false) && std::fabs(arc.value("radius", 0.0) - radius) < 1e-4) ++whole;
        if (before == count || (before < count && whole < 2 * count) || before == count + covered) return true;
    }
    ann["stale"] = true;
    ann["lost"] = true;
    ann["stale_reason"] = covered > 0 ? "something covers holes this dimension counted"
                                      : "the view no longer has that many holes of this size";
    return false;
}

void refresh_drawing_annotation(const DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                                const json& geom, json& ann, const std::string& units) {
    const std::string kind = ann.value("kind", ann.value("type", std::string()));
    if (leader_annotation(kind)) {
        refresh_leader_annotation(s, shapes, geom, ann);
        return;
    }
    const bool linear = kind == "linear_dim" || kind == "aligned_dim";
    const bool angular = kind == "angular_dim";
    const bool hole = kind == "hole_callout";
    const bool radial = kind == "radial_dim" || kind == "diameter_dim" || hole;
    if (kind == "chamfer") {
        const json values = drawing_chamfer_values(s, ann.value("feature_ref", std::string()));
        json point;
        if (!ann.contains("model_anchors") || !ann["model_anchors"].contains("a") ||
            !resolve_drawing_point(s, shapes, geom, ann["model_anchors"]["a"], point,
                                   ann.value("a", json()))) {
            ann["stale"] = true;
            ann["stale_reason"] = "chamfer model edge cannot be re-resolved";
            return;
        }
        move_annotation_label(ann, ann.value("a", json()), point);
        ann["a"] = point;
        ann["length"] = values["length"];
        ann["angle"] = values["angle"];
        ann["overridden"] = !ann.value("text_override", std::string()).empty();
        if (!ann["overridden"].get<bool>()) ann["text"] = compose_chamfer(ann, units);
        ann["stale"] = false;
        ann.erase("stale_reason");
        return;
    }
    const bool ordinate = kind == "ordinate_dim";
    const bool overall = kind == "linear_dim" && ann.value("auto", false);
    if (kind == "pitch_circle" && ann.contains("pitch_holes")) {
        const json circle = drawing_moved_pitch_circle(s, shapes, geom, ann["pitch_holes"]);
        if (circle.is_null()) return;  // its diameter dimension is marked
        ann["a"] = ann["center"] = circle["center"];
        ann["radius"] = circle["radius"];
        return;
    }
    if (!linear && !angular && !radial && !ordinate) return;
    ann["overridden"] = !ann.value("text_override", std::string()).empty();
    if (!overall && !ann.contains("pitch_holes") && !ann.contains("feature_ref") &&
        (!ann.contains("model_anchors") || !ann["model_anchors"].is_object())) {
        // Also a hole note on a body without feature history.
        check_unanchored_dimension(shapes, geom, ann, kind);
        return;
    }
    const json anchors = ann.value("model_anchors", json::object());
    double value = 0.0;
    const double scale = geom.value("scale", 1.0);
    if (!(scale > 0.0)) { ann["stale"] = true; return; }
    if (radial) {
        const bool pitch = ann.contains("pitch_holes");
        const json arc = pitch ? drawing_moved_pitch_circle(s, shapes, geom, ann["pitch_holes"])
                               : drawing_measured_circle(s, shapes, geom, ann);
        if (arc.is_null()) {
            ann["stale"] = true;
            ann["lost"] = pitch;
            ann["stale_reason"] = pitch ? "its holes no longer lie on one circle"
                                        : "model arc cannot be re-resolved";
            return;
        }
        const json previous_center = ann.value("center", json());
        const json previous_a = ann.value("a", json());
        const double previous_radius = ann.value("radius", 0.0);
        const double radius = arc.value("radius", 0.0);
        const json center = arc["center"];
        if (is_xy(previous_center) && is_xy(previous_a) && previous_radius > 1e-9) {
            const double ratio = radius / previous_radius;
            ann["a"] = json::array({
                center[0].get<double>() +
                    (previous_a[0].get<double>() - previous_center[0].get<double>()) * ratio,
                center[1].get<double>() +
                    (previous_a[1].get<double>() - previous_center[1].get<double>()) * ratio});
        }
        move_annotation_label(ann, previous_center, center);
        ann["center"] = center;
        ann["b"] = center;
        ann["radius"] = radius;
        ann["model_radius"] = radius / scale;
        value = radius / scale * (kind == "radial_dim" ? 1.0 : 2.0);
        if (hole) {
            if (ann.value("count_auto", false)) {
                int covered = 0;
                const int count = count_view_holes(geom, shapes, radius, &covered);
                if (count < ann.value("count", 0) && covered > 0) {
                    ann["stale"] = true;
                    ann["stale_reason"] = "something covers holes this callout counted";
                    return;
                }
                ann["count"] = count > 1 ? count : 0;
            }
            refresh_hole_callout_fields(s, ann);
        } else if (!pitch && !refresh_automatic_count(ann, geom, shapes, radius)) {
            return;
        }
    } else if (ordinate) {
        const bool along_x = ann.value("axis", std::string("x")) == "x";
        json origin = ann.value("origin", json()), a = ann.value("a", json());
        if (!resolve_ordinate_point(s, shapes, geom, anchors.value("origin", json()), along_x, origin) ||
            !resolve_ordinate_point(s, shapes, geom, anchors.value("a", json()), along_x, a)) {
            ann["stale"] = true;
            ann["stale_reason"] = "model point cannot be re-resolved";
            return;
        }
        move_annotation_label(ann, ann["a"], a);
        ann["origin"] = origin;
        ann["a"] = a;
        value = (a[along_x ? 0 : 1].get<double>() - origin[along_x ? 0 : 1].get<double>()) / scale;
        if (std::fabs(value) < 1e-6) value = 0.0;  // not "-0"
    } else {
        json a, b, c, d;
        const json line2 = ann.value("line2", json());
        const auto previous_on_line2 = [&](std::size_t i) {
            return line2.is_array() && line2.size() == 2 ? line2[i] : json();
        };
        bool ok = false;
        const bool true_size = !overall || drawing_shows_overall_size(geom);
        if (overall) {
            // The view's overall width or height, whatever shape its outline has.
            const json box = geom.value("bbox", json());
            if (true_size && box.is_array() && box.size() == 4 && is_xy(ann.value("a", json())) &&
                is_xy(ann.value("b", json()))) {
                ok = true;
                const bool width = std::fabs(ann["b"][0].get<double>() - ann["a"][0].get<double>()) >=
                                   std::fabs(ann["b"][1].get<double>() - ann["a"][1].get<double>());
                a = json::array({box[0], box[1]});
                b = width ? json::array({box[2], box[1]}) : json::array({box[0], box[3]});
            }
        } else {
            ok = anchors.contains("a") && anchors.contains("b") &&
                 resolve_drawing_point(s, shapes, geom, anchors["a"], a, ann.value("a", json())) &&
                 resolve_drawing_point(s, shapes, geom, anchors["b"], b, ann.value("b", json()));
        }
        if (angular)
            ok = ok && anchors.contains("c") && anchors.contains("d") &&
                 resolve_drawing_point(s, shapes, geom, anchors["c"], c, previous_on_line2(0)) &&
                 resolve_drawing_point(s, shapes, geom, anchors["d"], d, previous_on_line2(1));
        if (!ok) {
            ann["stale"] = true;
            ann["lost"] = overall;
            ann["stale_reason"] = !true_size ? "this view does not show the part's overall size"
                                  : overall  ? "the view has no bodies to measure"
                                             : "model point cannot be re-resolved";
            return;
        }
        if (is_xy(ann.value("a", json())) && is_xy(ann.value("b", json()))) {
            const json old_mid = json::array({
                (ann["a"][0].get<double>() + ann["b"][0].get<double>()) * 0.5,
                (ann["a"][1].get<double>() + ann["b"][1].get<double>()) * 0.5});
            const json new_mid = json::array({
                (a[0].get<double>() + b[0].get<double>()) * 0.5,
                (a[1].get<double>() + b[1].get<double>()) * 0.5});
            move_annotation_label(ann, old_mid, new_mid);
        }
        ann["a"] = a;
        ann["b"] = b;
        if (angular) {
            value = angle_between_lines(a, b, c, d);
            ann["line2"] = json::array({c, d});
            ann["vertex"] = line_intersection(a, b, c, d);
        } else {
            const double dx = b[0].get<double>() - a[0].get<double>();
            const double dy = b[1].get<double>() - a[1].get<double>();
            value = (kind == "linear_dim" ? std::max(std::fabs(dx), std::fabs(dy))
                                          : std::hypot(dx, dy)) / scale;
        }
    }
    if (ann.contains("model_faces")) {
        const json& faces = ann["model_faces"];
        TopoInfo first, second;
        if (!faces.is_array() || faces.size() != 2 ||
            !resolve_drawing_face(s, shapes, drawing_moved_anchor(s, faces[0]), first) ||
            !resolve_drawing_face(s, shapes, drawing_moved_anchor(s, faces[1]), second) ||
            !first.axis || !second.axis ||
            std::fabs(first.axis->normalized().dot(second.axis->normalized())) < 1.0 - 1e-6) {
            ann["stale"] = true;
            ann["stale_reason"] = "model faces cannot be re-resolved as parallel planes";
            return;
        }
        const double model_distance = std::fabs((second.centroid - first.centroid)
                                                    .dot(first.axis->normalized()));
        if (std::fabs(value - model_distance) > 1e-4) {
            ann["stale"] = true;
            ann["stale_reason"] = "view no longer measures the model face distance";
            return;
        }
        value = model_distance;
    }
    ann["value"] = round6(value);
    if (!ann["overridden"].get<bool>()) ann["text"] = compose_disp(ann, units);
    ann["stale"] = false;
    ann.erase("lost");
    ann.erase("stale_reason");
}

std::string drawing_shared_line_sid(const json& geom, const json& a, const json& b) {
    if (!is_xy(a) || !is_xy(b) || !geom.contains("visible") || !geom.contains("visible_src") ||
        !geom["visible"].is_array() || !geom["visible_src"].is_array()) return {};
    const json& lines = geom["visible"];
    const json& sources = geom["visible_src"];
    json chosen;
    for (std::size_t i = 0; i < lines.size() && i < sources.size(); ++i) {
        const json& line = lines[i];
        const json& src = sources[i];
        if (!line.is_array() || line.size() != 2 || !is_xy(line[0]) || !is_xy(line[1]) ||
            !src.is_object() || !src.contains("sid") || !src["sid"].is_string()) continue;
        const double x = line[0][0].get<double>(), y = line[0][1].get<double>();
        const double dx = line[1][0].get<double>() - x, dy = line[1][1].get<double>() - y;
        const double len2 = dx * dx + dy * dy;
        if (len2 < 1e-12) continue;
        const auto on_segment = [&](const json& p) {
            const double px = p[0].get<double>() - x, py = p[1].get<double>() - y;
            const double t = std::clamp((px * dx + py * dy) / len2, 0.0, 1.0);
            return std::hypot(px - t * dx, py - t * dy) <= 0.05;
        };
        if (!on_segment(a) || !on_segment(b)) continue;
        if (!chosen.is_null() && chosen != src) return {};
        chosen = src;
    }
    return chosen.is_object() ? chosen.value("sid", std::string()) : std::string();
}


// `shapes` are the drawing's bodies and `geom` the projection of the view `ann` belongs to.
void attach_drawing_anchors(DrawingSession& s, const std::vector<TopoDS_Shape>& shapes,
                            const json& geom, json& ann, const json& refs = json()) {
    const std::string kind = ann.value("kind", ann.value("type", std::string()));
    const bool linear = kind == "linear_dim" || kind == "aligned_dim";
    const bool angular = kind == "angular_dim";
    const bool radial = kind == "radial_dim" || kind == "diameter_dim";
    const bool leader = leader_annotation(kind);
    const bool ordinate = kind == "ordinate_dim";
    const bool automatic = ann.value("auto", false);
    const bool pitch = automatic && (kind == "diameter_dim" || kind == "pitch_circle");
    if (!linear && !angular && !radial && !leader && !ordinate && !pitch) return;
    if (automatic && linear) return;  // an overall size, taken from the view each time
    if (leader && !is_xy(ann.value("a", json()))) return;
    // An anchor that does not lead back to the point now would only mark a right annotation.
    const auto leads_back = [&](const json& anchors) {
        json trial = ann;
        trial["model_anchors"] = anchors;
        refresh_drawing_annotation(s, shapes, geom, trial, doc_units(s.doc));
        if (trial.value("stale", false)) return false;
        for (const char* key : {"a", "b", "origin"})
            if (!radial && is_xy(trial.value(key, json())) && is_xy(ann.value(key, json())))
                for (std::size_t i = 0; i < 2; ++i)
                    if (std::fabs(trial[key][i].get<double>() - ann[key][i].get<double>()) > 0.1) return false;
        return true;
    };
    if (leader) {
        json anchor = drawing_leader_anchor(s, shapes, geom, ann["a"]);
        if (anchor.is_null()) return;
        json anchors{{"leader", std::move(anchor)}};
        if (leads_back(anchors)) ann["model_anchors"] = std::move(anchors);
        return;
    }
    if (pitch && !drawing_circle_held(geom, shapes, ann)) {
        json holes = json::array();
        for (const json& hole : drawing_pitch_holes(geom, ann))
            holes.push_back(drawing_edge_anchor(s, shapes, hole.value("src", json())));
        if (!holes.empty() && std::none_of(holes.begin(), holes.end(),
                                           [](const json& hole) { return hole.is_null(); }))
            ann["pitch_holes"] = std::move(holes);
    }
    if (kind == "pitch_circle") return;
    json anchors = json::object();
    if (ann.contains("pitch_holes")) {
        ann["stale"] = false;
        return;
    }
    if (ordinate) {
        const bool along_x = ann.value("axis", std::string("x")) == "x";
        for (const char* key : {"origin", "a"}) {
            json found = drawing_ordinate_anchors(s, shapes, geom, ann[key], along_x);
            anchors[key] = found.empty() ? json(nullptr) : std::move(found);
        }
    } else if (radial) {
        const json* arc = nullptr;
        if (ann.value("auto", false) && is_xy(ann.value("center", json())) &&
            geom.contains("arcs") && geom["arcs"].is_array()) {
            for (const json& candidate : geom["arcs"]) {
                if (!is_xy(candidate.value("center", json()))) continue;
                const double dx = candidate["center"][0].get<double>() - ann["center"][0].get<double>();
                const double dy = candidate["center"][1].get<double>() - ann["center"][1].get<double>();
                if (std::hypot(dx, dy) < 1e-4 &&
                    std::fabs(candidate.value("radius", 0.0) - ann.value("radius", 0.0)) < 1e-4) {
                    if (!arc || (candidate.value("layer", std::string()) == "visible" &&
                                 arc->value("layer", std::string()) != "visible"))
                        arc = &candidate;
                }
            }
        } else {
            arc = nearest_arc(geom, ann["a"], kind == "diameter_dim" ? 1 : -1);
        }
        if (arc && arc->contains("src")) {
            bool ambiguous = false;
            for (const json& candidate : geom["arcs"]) {
                if (&candidate == arc || !candidate.contains("src") ||
                    candidate["src"] == (*arc)["src"] ||
                    candidate.value("layer", std::string()) != arc->value("layer", std::string()) ||
                    !is_xy(candidate.value("center", json()))) continue;
                if (std::hypot(candidate["center"][0].get<double>() - (*arc)["center"][0].get<double>(),
                               candidate["center"][1].get<double>() - (*arc)["center"][1].get<double>()) < 1e-4 &&
                    std::fabs(candidate.value("radius", 0.0) - arc->value("radius", 0.0)) < 1e-4) {
                    ambiguous = true;
                    break;
                }
            }
            anchors["arc"] = ambiguous ? json(nullptr) : drawing_edge_anchor(s, shapes, (*arc)["src"]);
        }
    } else {
        const auto sid = [&](const char* key) {
            return refs.is_object() ? refs.value(key, std::string()) : std::string();
        };
        std::string a_sid = sid("a"), b_sid = sid("b");
        if (a_sid.empty() && b_sid.empty())
            a_sid = b_sid = drawing_shared_line_sid(geom, ann["a"], ann["b"]);
        anchors["a"] = drawing_point_anchor(s, shapes, geom, ann["a"], a_sid);
        anchors["b"] = drawing_point_anchor(s, shapes, geom, ann["b"], b_sid);
        if (angular && ann.contains("line2") && ann["line2"].is_array() && ann["line2"].size() == 2) {
            std::string c_sid = sid("c"), d_sid = sid("d");
            if (c_sid.empty() && d_sid.empty())
                c_sid = d_sid = drawing_shared_line_sid(geom, ann["line2"][0], ann["line2"][1]);
            anchors["c"] = drawing_point_anchor(s, shapes, geom, ann["line2"][0], c_sid);
            anchors["d"] = drawing_point_anchor(s, shapes, geom, ann["line2"][1], d_sid);
        }
    }
    bool complete = !anchors.empty();
    for (const json& anchor : anchors) if (anchor.is_null()) complete = false;
    complete = complete && leads_back(anchors);
    if (complete) ann["model_anchors"] = std::move(anchors);
    else if (!radial) ann["held"] = drawing_dimension_held(geom, ann, kind);
    ann["stale"] = !complete;
    if (!complete) ann["stale_reason"] = "dimension has no resolvable model anchors";
    ann["overridden"] = !ann.value("text_override", std::string()).empty();
    if (refs.is_object() && refs.contains("faces")) {
        const json& faces = refs["faces"];
        if (!linear || !faces.is_array() || faces.size() != 2 ||
            !faces[0].is_string() || !faces[1].is_string())
            throw OpError("invalid_op", "face distance requires two planar face SIDs");
        const json first = drawing_face_anchor(s, shapes, faces[0].get<std::string>());
        const json second = drawing_face_anchor(s, shapes, faces[1].get<std::string>());
        if (first.is_null() || second.is_null() || !complete)
            throw OpError("invalid_op", "face distance needs unique, visible model anchors");
        ann["model_faces"] = json::array({first, second});
        refresh_drawing_annotation(s, shapes, geom, ann, doc_units(s.doc));
        if (ann.value("stale", true))
            throw OpError("invalid_op", ann.value("stale_reason", std::string("invalid face distance")));
    }
}

void attach_drawing_anchors(DrawingSession& s, const json& view, json& ann, const json& refs = json()) {
    const auto shapes = source_shapes(s);
    attach_drawing_anchors(s, shapes, project_one(s, view, shapes), ann, refs);
}

json live_source_tree(const DrawingSession& s) {
    if (!s.source_ref_id.empty()) {
        json live = doc_live_source(s.source_ref_id);
        if (live.is_object() && live.contains("tree")) return live["tree"];
    }
    return s.source_doc;
}

json bom_rows_locked(const DrawingSession& s) {
    const std::string src_id = s.source_ref_id;
    json comps = src_id.empty() ? json::array() : doc_asm_bom_components(src_id);
    if (src_id.empty() && live_source_tree(s).value("schema", std::string()) == "aicad.asm/1") {
        std::vector<ComponentShape> bodies;
        source_shapes(s, &bodies);
        std::map<std::string, int> counts;
        for (const auto& body : bodies)
            ++counts[body.id.substr(0, body.id.find('#'))];
        for (const auto& body : bodies) {
            if (body.id.find('#') != std::string::npos) continue;
            comps.push_back({{"component", body.id}, {"name", body.name},
                             {"source", body.source}, {"quantity", counts[body.id]}});
        }
    }
    if (!comps.is_array() || comps.empty()) return json::array();
    std::vector<std::string> order;
    std::map<std::string, json> groups;
    for (const json& c : comps) {
        std::string name = c.value("name", std::string());
        if (name.empty()) name = c.value("component", std::string("Part"));
        std::string source = c.value("source", std::string());
        std::string key = !source.empty() ? source : ("name:" + name);
        if (!groups.count(key)) {
            groups[key] = json{{"name", name}, {"source", source}, {"quantity", 0}};
            order.push_back(key);
        }
        groups[key]["quantity"] =
            groups[key]["quantity"].get<int>() + c.value("quantity", 1);
    }
    json rows = json::array();
    int item = 1;
    for (const std::string& key : order) {
        const json& g = groups[key];
        rows.push_back({{"item", item++}, {"name", g["name"]},
                        {"quantity", g["quantity"]}, {"source", g["source"]}});
    }
    return rows;
}

double scalar_number(const json& v, double fallback = 0.0) {
    if (v.is_number()) return v.get<double>();
    if (v.is_object() && v.contains("value") && v["value"].is_number())
        return v["value"].get<double>();
    return fallback;
}

std::string scalar_text(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_float()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", v.get<double>());
        return buf;
    }
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_object() && v.contains("value")) return scalar_text(v["value"]);
    return "";
}
std::string compose_chamfer(const json& ann, const std::string& units) {
    const json& length = ann.value("length", json(nullptr));
    const json& angle = ann.value("angle", json(nullptr));
    const int precision = ann.contains("precision") && ann["precision"].is_number_integer()
                              ? ann["precision"].get<int>() : -1;
    const std::string distance = length.is_number()
                                     ? fmt_len(length.get<double>(), units == "IPS", precision)
                                     : scalar_text(length);
    std::string text = distance + " \xC3\x97 " + scalar_text(angle) + "\xC2\xB0";
    if (ann.value("count", 0) > 1)
        text = std::to_string(ann.value("count", 0)) + "X " + text;
    return ann.value("prefix", std::string()) + text +
           ann.value("suffix", std::string());
}


// Resolve authored chamfer dimensions against the same equation environment used by the model.
json drawing_chamfer_values(const DrawingSession& s, const std::string& feature) {
    if (feature.empty())
        throw OpError("invalid_op", "chamfer dimension requires a chamfer feature id or name");
    const json tree = live_source_tree(s);
    const json features = tree.value("features", json::array());
    json hit;
    for (const json& f : features) {
        if (!f.is_object()) continue;
        if (f.value("id", std::string()) == feature) { hit = f; break; }
        if (f.value("name", std::string()) == feature) {
            if (!hit.is_null())
                throw OpError("invalid_op", "chamfer feature name is ambiguous; use its id");
            hit = f;
        }
    }
    if (hit.is_null() || hit.value("type", std::string()) != "chamfer" ||
        hit.value("suppressed", false))
        throw OpError("invalid_op", "chamfer feature is missing, suppressed, or not a chamfer");
    const json p = hit.value("params", json::object());
    const std::string subtype = p.value("type", std::string("symmetric"));
    if (subtype != "symmetric" && subtype != "distance_angle")
        throw OpError("invalid_op", "a length/angle callout requires a symmetric or distance-angle chamfer");
    json env = s.source_env;
    if (!s.source_ref_id.empty()) {
        const json live = doc_live_source(s.source_ref_id);
        if (live.is_object()) env = live.value("env", json::object());
    }
    std::map<std::string, double> variables;
    if (env.is_object())
        for (auto it = env.begin(); it != env.end(); ++it)
            if (it.value().is_number()) variables[it.key()] = it.value().get<double>();
    auto number = [&](const char* key) {
        const json v = p.value(key, json());
        if (v.is_string()) return chudware::util::evaluate(v.get<std::string>(), variables);
        if (v.is_object() && v.value("expr", json()).is_string() &&
            !v["expr"].get<std::string>().empty())
            return chudware::util::evaluate(v["expr"].get<std::string>(), variables);
        return scalar_number(v);
    };
    double length = number("distance");
    if (!(length > 0)) length = number("length");
    const double angle = subtype == "distance_angle" ? number("angle") : 45.0;
    if (!(length > 0) || !(angle > 0 && angle < 90))
        throw OpError("invalid_op", "chamfer feature has no valid length and angle");
    return json{{"feature_ref", hit.value("id", std::string())},
                {"length", length}, {"angle", angle}};
}

// Re-read what a hole note says about its Hole feature (the diameter is measured from the view).
// Fields the feature does not state keep what the note was given.
void refresh_hole_callout_fields(const DrawingSession& s, json& ann) {
    const std::string ref = ann.value("feature_ref", std::string());
    if (ref.empty()) return;
    for (const json& f : live_source_tree(s).value("features", json::array())) {
        if (!f.is_object() || f.value("id", std::string()) != ref ||
            f.value("type", std::string()) != "hole") continue;
        const json p = f.value("params", json::object());
        auto word = [&](std::initializer_list<const char*> keys) {
            for (const char* key : keys)
                if (p.contains(key) && p[key].is_string() && !p[key].get<std::string>().empty())
                    return p[key].get<std::string>();
            return std::string();
        };
        const std::string style = word({"style", "hole_style", "hole_type"});
        const std::string type = style == "tap" || style == "tapped" ? "tapped"
            : style == "cbore" || style == "counterbore" ? "counterbore"
            : style == "csink" || style == "csk" || style == "countersink" ? "countersink" : "simple";
        ann["hole_type"] = type;
        const std::pair<const char*, std::vector<const char*>> fields[] = {
            {"depth", {"depth"}},
            {"cbore_dia", {"cbore_dia", "cbore_d", "counterbore_diameter"}},
            {"cbore_depth", {"cbore_depth", "counterbore_depth"}},
            {"csk_dia", {"csk_dia", "csink_d", "countersink_diameter"}},
            {"csk_angle", {"csk_angle", "csink_angle", "countersink_angle"}}};
        for (const auto& [field, keys] : fields)
            for (const char* key : keys)
                if (p.contains(key) && scalar_number(p[key]) > 0.0) {
                    ann[field] = scalar_number(p[key]);
                    break;
                }
        if (type == "tapped") {
            const std::string thread = word({"thread", "tap", "thread_size", "standard"});
            if (!thread.empty() && thread != "custom") ann["thread"] = thread;
        }
        for (const char* key : {"positions", "world_points"})
            if (p.contains(key) && p[key].is_array() && !p[key].empty()) {
                ann["count"] = p[key].size() > 1 ? static_cast<int>(p[key].size()) : 0;
                break;
            }
        const std::string end = word({"end", "end_condition"});
        const bool thru = end == "through" || end == "through_all" || end == "thru";
        const std::string suffix = ann.value("suffix", std::string());
        const std::string mark = " THRU";
        const bool says_thru = suffix.compare(0, mark.size(), mark) == 0;
        if (thru && type == "simple") ann.erase("depth");
        if (thru && !says_thru) ann["suffix"] = mark + suffix;
        else if (!thru && says_thru && !end.empty()) ann["suffix"] = suffix.substr(mark.size());
        return;
    }
}

void collect_hole_features(const json& node, json& rows) {
    if (node.is_array()) {
        for (const json& child : node) collect_hole_features(child, rows);
        return;
    }
    if (!node.is_object()) return;
    if (node.value("type", std::string()) == "hole") {
        const json& p = node.contains("params") && node["params"].is_object()
                            ? node["params"] : node;
        std::string style = p.value("style", std::string("simple"));
        std::string thread;
        for (const char* key : {"thread", "tap", "standard", "size"})
            if (p.contains(key) && p[key].is_string() && !p[key].get<std::string>().empty()) {
                thread = p[key].get<std::string>();
                break;
            }
        const bool tapped = style == "tap" || style == "tapped" ||
                            p.contains("tap") || p.value("tapped", false);
        int count = 1;
        for (const char* key : {"positions", "world_points"})
            if (p.contains(key) && p[key].is_array() && !p[key].empty()) {
                count = static_cast<int>(p[key].size());
                break;
            }
        double dia = 0.0;
        for (const char* key : {"diameter", "dia", "d", "hole_diameter"})
            if (p.contains(key)) {
                dia = scalar_number(p[key]);
                if (dia > 0.0) break;
            }
        double depth = p.contains("depth") ? scalar_number(p["depth"]) : 0.0;
        std::string description;
        if (tapped && !thread.empty()) description = thread + " TAPPED";
        else {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "DIA %.6g %s", dia,
                          style == "cbore" ? "CBORE" :
                          (style == "csink" || style == "countersink") ? "CSK" : "HOLE");
            description = buf;
        }
        if (p.value("end", std::string()) == "through_all") description += " THRU";
        rows.push_back({{"item", static_cast<int>(rows.size()) + 1},
                        {"feature", node.value("name", node.value("id", std::string("Hole")))},
                        {"quantity", count}, {"description", description},
                        {"diameter", dia}, {"depth", depth}, {"thread", thread},
                        {"hole_type", tapped ? "tapped" : style}});
    }
    for (auto it = node.begin(); it != node.end(); ++it)
        if (it.key() != "params") collect_hole_features(it.value(), rows);
}

json hole_rows_locked(const DrawingSession& s) {
    json rows = json::array();
    collect_hole_features(live_source_tree(s), rows);
    if (!rows.empty()) return rows;
    for (const json& sh : s.doc.value("sheets", json::array()))
        for (const json& view : sh.value("views", json::array()))
            for (const json& ann : view.value("annotations", json::array()))
                if (ann.value("kind", ann.value("type", std::string())) == "hole_callout")
                    rows.push_back({{"item", static_cast<int>(rows.size()) + 1},
                                    {"feature", ann.value("id", std::string("Hole"))},
                                    {"quantity", ann.value("count", 1)},
                                    {"description", ann.value("text", std::string())},
                                    {"diameter", ann.value("value", 0.0)},
                                    {"depth", ann.value("depth", 0.0)},
                                    {"thread", ann.value("thread", std::string())},
                                    {"hole_type", ann.value("hole_type", std::string("simple"))}});
    return rows;
}

json default_table_columns(const std::string& kind) {
    auto col = [](const char* key, const char* title, double width) {
        return json{{"key", key}, {"title", title}, {"width", width}};
    };
    if (kind == "bom")
        return json::array({col("item", "ITEM", 14), col("name", "PART", 70),
                            col("quantity", "QTY", 14), col("source", "SOURCE", 82)});
    if (kind == "holes")
        return json::array({col("item", "ID", 12), col("quantity", "QTY", 14),
                            col("description", "HOLE / THREAD", 64),
                            col("depth", "DEPTH", 22)});
    if (kind == "revision")
        return json::array({col("rev", "REV", 14), col("date", "DATE", 28),
                            col("description", "DESCRIPTION", 65),
                            col("approved_by", "APPROVED", 30)});
    if (kind == "cutlist")
        return json::array({col("item", "ITEM", 14), col("description", "MEMBER", 50),
                            col("quantity", "QTY", 14), col("length", "LENGTH", 24),
                            col("material", "MATERIAL", 36)});
    return json::array({col("note", "GENERAL NOTES", 125)});
}

json resolved_table(const DrawingSession& s, const json& stored) {
    json table = stored;
    const std::string kind = table.value("kind", std::string());
    if (!table.contains("columns") || !table["columns"].is_array() || table["columns"].empty())
        table["columns"] = default_table_columns(kind);
    if (kind == "bom") {
        if (!table.contains("rows") || !table["rows"].is_array() || table["rows"].empty()) {
            // A sheet shows a component's file NAME; the absolute path (drawing_bom keeps
            // it) is machine-specific and runs far past the SOURCE column.
            json rows = bom_rows_locked(s);
            for (json& row : rows) {
                if (!row.is_object() || !row.contains("source") || !row["source"].is_string())
                    continue;
                const std::string src = row["source"].get<std::string>();
                const std::size_t cut = src.find_last_of("/\\");
                if (cut != std::string::npos) row["source"] = src.substr(cut + 1);
            }
            table["rows"] = rows;
        }
    } else if (kind == "holes") {
        if (!table.contains("rows") || !table["rows"].is_array() || table["rows"].empty())
            table["rows"] = hole_rows_locked(s);
    } else if (!table.contains("rows") || !table["rows"].is_array()) {
        table["rows"] = json::array();
    }
    return table;
}

// A notes table's single column is headed with the same words as the table title
// (GENERAL NOTES): draw that heading once, as the title, not again as a column header.
bool table_shows_column_header(const json& table) {
    if (!table.contains("columns") || !table["columns"].is_array()) return true;
    const json& cols = table["columns"];
    const std::string title = table.value("title", std::string());
    if (cols.size() != 1 || title.empty() || !cols[0].is_object()) return true;
    const std::string head = cols[0].value("title", cols[0].value("key", std::string()));
    auto upper = [](std::string t) {
        for (char& c : t) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return t;
    };
    return upper(head) != upper(title);
}

json compile_table_draw(const json& table) {
    const json columns = table.value("columns", json::array());
    const json rows = table.value("rows", json::array());
    std::array<double, 2> anchor = get_pos(table.value("anchor", json::array({25.0, 282.0})));
    const double row_h = table.value("row_height", 6.0);
    double total_w = 0.0;
    for (const json& c : columns) total_w += std::max(8.0, c.value("width", 30.0));
    const std::string title = table.value("title", std::string());
    const int title_rows = title.empty() ? 0 : 1;
    const int header_rows = table_shows_column_header(table) ? 1 : 0;
    const int nrows = header_rows + title_rows + static_cast<int>(rows.size());
    const double bottom = anchor[1] - nrows * row_h;
    json segs = json::array();
    json texts = json::array();
    auto line = [&](double x0, double y0, double x1, double y1) {
        segs.push_back(json::array({json::array({x0, y0}), json::array({x1, y1})}));
    };
    for (int r = 0; r <= nrows; ++r)
        line(anchor[0], anchor[1] - r * row_h, anchor[0] + total_w,
             anchor[1] - r * row_h);
    double x = anchor[0];
    line(x, bottom, x, anchor[1]);
    for (const json& c : columns) {
        x += std::max(8.0, c.value("width", 30.0));
        line(x, bottom, x, anchor[1] - title_rows * row_h);
    }
    if (!title.empty())
        texts.push_back({{"pos", json::array({anchor[0] + 2.0, anchor[1] - row_h + 1.5})},
                         {"text", title}, {"h", 3.0}});
    const double header_y = anchor[1] - (title_rows + 1) * row_h + 1.5;
    x = anchor[0];
    if (header_rows)
        for (const json& c : columns) {
            texts.push_back({{"pos", json::array({x + 1.5, header_y})},
                             {"text", c.value("title", c.value("key", std::string()))},
                             {"h", 2.7}});
            x += std::max(8.0, c.value("width", 30.0));
        }
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const json& row = rows[r];
        const double y =
            anchor[1] - (title_rows + header_rows + 1 + static_cast<int>(r)) * row_h + 1.5;
        x = anchor[0];
        for (std::size_t ci = 0; ci < columns.size(); ++ci) {
            const json& c = columns[ci];
            std::string value;
            if (row.is_object()) {
                const std::string key = c.value("key", std::string());
                if (!key.empty() && row.contains(key)) value = scalar_text(row[key]);
            } else if (row.is_array() && ci < row.size()) value = scalar_text(row[ci]);
            else if (ci == 0) value = scalar_text(row);
            if (!value.empty()) {
                const double room = std::max(8.0, c.value("width", 30.0)) - 3.0;
                double h = 2.6;
                const double tw = annot_text_width(value, h);
                if (tw > room) h = std::max(1.8, h * room / tw);
                while (value.size() > 2 && annot_text_width(value, h) > room) {
                    std::size_t cut = value.size() - 1;
                    while (cut > 0 && ((unsigned char)value[cut] & 0xC0) == 0x80) --cut;
                    value = value.substr(0, cut);
                    if (annot_text_width(value + "..", h) <= room) {
                        value += "..";
                        break;
                    }
                }
                texts.push_back({{"pos", json::array({x + 1.5, y})},
                                 {"text", value}, {"h", h}});
            }
            x += std::max(8.0, c.value("width", 30.0));
        }
    }
    return json{{"segments", segs}, {"dashed", json::array()}, {"tris", json::array()},
                {"arcs", json::array()}, {"texts", texts}};
}

// Component-to-view mapping is computed against the same complete HLR projection.
// Associate each visible assembly component with its own projected outline. An
// individual HLR alone also exposes edges hidden by OTHER components: only keep an
// anchor when a point on that outline survives in the combined view's visible edges.
bool on_visible_edge(const json& visible, double x, double y) {
    for (const json& poly : visible) {
        if (!poly.is_array()) continue;
        for (std::size_t i = 1; i < poly.size(); ++i) {
            if (!is_xy(poly[i - 1]) || !is_xy(poly[i])) continue;
            const double ax = poly[i - 1][0].get<double>(), ay = poly[i - 1][1].get<double>();
            const double dx = poly[i][0].get<double>() - ax;
            const double dy = poly[i][1].get<double>() - ay;
            const double len2 = dx * dx + dy * dy;
            if (len2 < 1e-12) continue;
            const double t = std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0, 1.0);
            if (std::hypot(x - ax - t * dx, y - ay - t * dy) < 0.05) return true;
        }
    }
    return false;
}

// The first component of each part (by source, or by name without one) that shows a visible
// line in `view`: a balloon needs one copy of a part, and projecting every copy is slow.
json projected_components(const json& view, const json& combined,
                          const std::vector<ComponentShape>& components) {
    json result = json::array();
    const std::string kind = view.value("type", std::string());
    if (kind == "section" || kind == "detail" || !combined.contains("visible")) return result;
    const auto pos = get_pos(view.value("position", json::array({0.0, 0.0})));
    const std::string orientation = view.value("orientation", std::string("front"));
    const double scale = view.value("scale", 1.0);
    std::set<std::pair<std::string, std::string>> found;
    for (const auto& component : components) {
        const std::pair<std::string, std::string> part{
            component.source, component.source.empty() ? component.name : std::string()};
        if (found.count(part)) continue;
        json projection = project_view({component.shape}, orientation, scale, pos, false,
                                       view.value("id", std::string()));
        const json& bbox = projection.value("bbox", json(nullptr));
        if (!bbox.is_array() || bbox.size() != 4) continue;
        json anchor;
        for (const json& poly : items(projection, "visible")) {
            if (!poly.is_array()) continue;
            for (std::size_t i = 1; i < poly.size() && anchor.is_null(); ++i) {
                if (!is_xy(poly[i - 1]) || !is_xy(poly[i])) continue;
                const double ax = poly[i - 1][0].get<double>(), ay = poly[i - 1][1].get<double>();
                const double bx = poly[i][0].get<double>(), by = poly[i][1].get<double>();
                for (double t : {0.5, 0.25, 0.75}) {
                    const double x = ax + (bx - ax) * t, y = ay + (by - ay) * t;
                    if (on_visible_edge(combined["visible"], x, y)) {
                        anchor = json::array({x, y});
                        break;
                    }
                }
            }
            if (!anchor.is_null()) break;
        }
        if (anchor.is_null()) continue;
        found.insert(part);
        result.push_back({{"component", component.id}, {"name", component.name},
                          {"source", component.source}, {"bbox", bbox},
                          {"anchor", anchor}});
    }
    return result;
}

json drawing_get_locked_unsafe(const std::string& doc_id,
                               std::vector<ComponentShape>* components = nullptr) {
    DrawingSession& s = require_session(doc_id);
    if (s.source_missing) {
        json frozen = s.cached_views.is_object() ? s.cached_views : json::object();
        frozen["doc_id"] = doc_id;
        frozen["revision"] = s.revision;
        frozen["source_doc_id"] = json(nullptr);
        frozen["source_revision"] = s.source_revision;
        frozen["tree"] = s.doc;
        frozen["active_sheet_id"] =
            s.doc.value("active_sheet", std::string("s1"));
        frozen["source_state"] = s.source_state;
        frozen["source_missing"] = true;
        frozen["views_stale"] = true;
        frozen["warning"] = s.source_state == "closed"
                                ? "source closed — views frozen from last projection"
                                : "source missing — views frozen from last projection";
        if (!frozen.contains("sheets") || !frozen["sheets"].is_array())
            frozen["sheets"] = json::array();
        // Geometry stays frozen, but non-geometric drawing data remains editable:
        // overlay current title blocks and annotations onto the cached projection.
        const std::string units = doc_units(s.doc);
        const int sheet_count = static_cast<int>(frozen["sheets"].size());
        int sheet_index = 0;
        for (json& cached_sheet : frozen["sheets"]) {
            ++sheet_index;
            const std::string sheet_id =
                cached_sheet.value("id", std::string());
            const json* stored_sheet = nullptr;
            if (s.doc.contains("sheets") && s.doc["sheets"].is_array())
                for (const json& candidate : s.doc["sheets"])
                    if (candidate.value("id", std::string()) == sheet_id) {
                        stored_sheet = &candidate;
                        break;
                    }
            if (!stored_sheet) continue;
            cached_sheet["name"] = stored_sheet->value("name", json(nullptr));
            cached_sheet["size"] = stored_sheet->value("size", json(nullptr));
            const auto paper = sheet_dims(stored_sheet->value("size", std::string()));
            if (paper[0] > 0.0) cached_sheet["size_mm"] = json::array({paper[0], paper[1]});
            cached_sheet["title_block"] =
                stored_sheet->value("title_block", json::object());
            cached_sheet["frame"] =
                compile_sheet_frame(cached_sheet, units, sheet_index, sheet_count);
            if (!cached_sheet.contains("views") || !cached_sheet["views"].is_array()) {
                cached_sheet.erase("text_clearance");
                continue;
            }
            for (json& cached_view : cached_sheet["views"]) {
                const std::string view_id =
                    cached_view.value("view_id", std::string());
                const json* stored_view = nullptr;
                if (stored_sheet->contains("views") &&
                    (*stored_sheet)["views"].is_array())
                    for (const json& candidate : (*stored_sheet)["views"])
                        if (candidate.value("id", std::string()) == view_id) {
                            stored_view = &candidate;
                            break;
                        }
                if (!stored_view) continue;
                cached_view["annotations"] =
                    stored_view->value("annotations", json::array());
                for (json& annotation : cached_view["annotations"])
                    if (annotation.is_object()) {
                        const std::string kind = annotation.value("kind", annotation.value("type", std::string()));
                        if (kind == "linear_dim" || kind == "aligned_dim" || kind == "radial_dim" ||
                            kind == "diameter_dim" || kind == "angular_dim" || kind == "chamfer" ||
                            (kind == "hole_callout" && annotation.contains("model_anchors"))) {
                            annotation["stale"] = true;
                            annotation["stale_reason"] = "source model is unavailable";
                        }
                        annotation["draw"] = compile_annotation(annotation, units);
                    }
            }
            place_model_leaders(cached_sheet["views"], units);
            cached_sheet["text_clearance"] = sheet_text_clearance(cached_sheet);
        }
        return frozen;
    }
    auto shapes = source_shapes(s, components);
    std::set<std::string> orientations;
    for (const json* v : all_views(s.doc)) {
        const std::string type = v->value("type", std::string());
        const std::string orient = v->value("orientation", std::string("front"));
        if (type != "section" && type != "detail" &&
            !projection_cached(projection_key(s, orient, v->value("scale", 1.0),
                                              v->value("show_hidden", true))))
            orientations.insert(orient);
    }
    find_lines(s, orientations, shapes);
    json sheets_out = json::array();
    double total_ms = 0.0;
    const int sheet_count =
        s.doc.contains("sheets") && s.doc["sheets"].is_array() ? (int)s.doc["sheets"].size() : 0;
    int sheet_index = 0;
    if (s.doc.contains("sheets") && s.doc["sheets"].is_array())
        for (const json& sh : s.doc["sheets"]) {
            ++sheet_index;
            json views_out = json::array();
            if (sh.contains("views") && sh["views"].is_array())
                for (const json& v : sh["views"]) {
                    json geom = project_one(s, v, shapes);
                    total_ms += geom.value("ms", 0.0);
                    views_out.push_back(std::move(geom));
                }
            attach_parent_markers(views_out);
            // Compile every annotation into shared draw primitives (one source of truth
            // for the host renderer + DXF/PDF export + PNG raster), and pre-compute the
            // section-face hatch engine-side so exports/PNG hatch too.
            std::string units = doc_units(s.doc);
            for (json& g : views_out) {
                if (g.contains("annotations") && g["annotations"].is_array())
                    for (json& an : g["annotations"])
                        if (an.is_object()) {
                            try { refresh_drawing_annotation(s, shapes, g, an, units); }
                            catch (const std::exception& e) {
                                an["stale"] = true;
                                an["stale_reason"] = e.what();
                            }
                            an["draw"] = compile_annotation(an, units);
                        }
                g["draw"] = compile_view_decorations(g);
                if (g.contains("section_faces") && g["section_faces"].is_array()) {
                    json hatch = json::array();
                    if (g.contains("section_bodies") && g["section_bodies"].is_array()) {
                        for (const json& body : g["section_bodies"]) {
                            const json style = body.value("hatch_style", json::object());
                            for (const json& poly : body.value("faces", json::array())) {
                                json hr = compile_hatch(poly, style);
                                if (hr.contains("segments"))
                                    for (const json& segment : hr["segments"])
                                        hatch.push_back(segment);
                            }
                        }
                    } else {
                        for (const json& poly : g["section_faces"]) {
                            json hr = compile_hatch(poly, 3.0, 45.0);
                            if (hr.contains("segments"))
                                for (const json& segment : hr["segments"]) hatch.push_back(segment);
                        }
                    }
                    g["hatch"] = hatch;
                }
            }
            std::array<double, 2> sz = sheet_dims(sh.value("size", std::string()));
            json sh_out = {{"id", sh.value("id", json(nullptr))},
                           {"name", sh.value("name", json(nullptr))},
                           {"size", sh.value("size", json(nullptr))},
                           {"size_mm", json::array({sz[0], sz[1]})},
                           {"title_block", sh.value("title_block", json::object())}};
            sh_out["frame"] = compile_sheet_frame(sh_out, units, sheet_index, sheet_count);
            json tables_out = json::array();
            json overlay_annotations = json::array();
            for (const json& stored : sh.value("tables", json::array())) {
                json table = resolved_table(s, stored);
                table["draw"] = compile_table_draw(table);
                tables_out.push_back(table);
                overlay_annotations.push_back(
                    json{{"id", table.value("id", std::string())},
                         {"type", "table"}, {"kind", table.value("kind", std::string())},
                         {"draw", table["draw"]}});
            }
            if (!overlay_annotations.empty())
                views_out.push_back(
                    json{{"view_id", "__tables_" + sh.value("id", std::string())},
                         {"type", "table_overlay"}, {"orientation", "sheet"},
                         {"visible", json::array()}, {"hidden", json::array()},
                         {"annotations", overlay_annotations}, {"bbox", json(nullptr)}});
            sh_out["tables"] = tables_out;
            place_model_leaders(views_out, units);
            sh_out["views"] = std::move(views_out);
            sh_out["text_clearance"] = sheet_text_clearance(sh_out);
            sheets_out.push_back(std::move(sh_out));
        }
    json out = {
        {"doc_id", doc_id}, {"revision", s.revision},
        {"source_doc_id", s.source_ref_id.empty() ? s.doc_id : s.source_ref_id},
        {"source_revision", s.source_revision}, {"tree", s.doc},
        {"active_sheet_id", s.doc.value("active_sheet", std::string("s1"))},
        {"source_state", s.source_state},
        {"source_missing", false},
        {"views_stale", false},
        {"total_hlr_ms", round6(total_ms)},
    };
    out["sheets"] = std::move(sheets_out);
    return out;
}

}  // namespace

// ----------------------------------------------------------------- public API

json drawing_new(const json& source_doc, const json& env, const std::string& name,
                 const std::string& source_doc_id) {
    DrawingLock lk;
    // Unnamed: after its part, "dwg-camera-eye" for "doc-camera-eye".
    const std::string id_name = !name.empty() ? name
        : source_doc_id.rfind("doc-", 0) == 0 ? source_doc_id.substr(4)
        : source_doc.is_object() && source_doc.contains("name") && source_doc["name"].is_string()
            ? source_doc["name"].get<std::string>() : source_doc_id;
    const std::string doc_id = new_drawing_id(id_name);
    DrawingDependency dependency(doc_id);
    dependency.register_source(source_doc_id, -1);
    // LIVE source: snapshot the open session's current tree+env now (for the name + a
    // fallback if it later closes) and remember the id for the associative re-pull.
    json src = source_doc;
    json src_env = env.is_null() ? json::object() : env;
    long src_rev = 0;
    if (!source_doc_id.empty()) {
        json live = doc_live_source(source_doc_id);
        if (live.is_object() && live.contains("tree")) {
            src = live["tree"];
            src_env = live.value("env", json::object());
            src_rev = live.value("revision", 0L);
            dependency.register_source(source_doc_id, src_rev);
        } else {
            // The source may already have closed; no live consumer exists.
            dependency.reset();
        }
    }
    std::string src_name;
    if (src.is_object() && src.contains("name") && src["name"].is_string())
        src_name = src["name"].get<std::string>();
    if (src_name.empty()) src_name = "Part";
    std::string nm = name.empty() ? (src_name + " - Drawing") : name;
    DrawingSession s;
    s.doc_id = doc_id;
    s.source_ref_id = source_doc_id;
    s.source_doc = src;
    s.source_env = src_env;
    // The drawing's "source" field records the part it projects (the live ref id when
    // present, else its own id for the inline probe — matches drawing.py's source ref).
    s.doc = blank_drawing(nm, source_doc_id.empty() ? doc_id : source_doc_id);
    s.doc["units"]["system"] = doc_units(src);
    s.revision = 0;
    s.source_revision = src_rev;
    json response = {{"doc_id", s.doc_id}, {"drawing", s.doc}};
    g_drawings.emplace(doc_id, std::move(s));
    dependency.release();
    return response;
}

json drawing_set_source(const std::string& doc_id, const json& source_doc, const json& env) {
    std::string owned_source;
    json response;
    {
        DrawingLock lk;
        DrawingSession& s = require_session(doc_id);
        if (s.owns_source) owned_source = s.source_ref_id;
        // An explicit inline source replaces any live ref (the caller now owns the tree).
        s.source_doc = source_doc;
        s.source_env = env.is_null() ? json::object() : env;
        s.doc["source"] = doc_id;
        s.source_ref_id.clear();
        s.source_path.clear();
        s.source_base.clear();
        s.owns_source = false;
        s.source_missing = false;
        s.source_state = "live";
        s.cached_views = json();
        s.component_views.clear();
        s.source_revision += 1;
        doc_dep_unregister(doc_id, "drawing");
        response = {{"doc_id", doc_id}, {"revision", s.revision},
                    {"source_revision", s.source_revision}};
    }
    if (!owned_source.empty()) {
        try { (void)doc_close(owned_source); } catch (const std::exception&) {}
    }
    return response;
}
json drawing_add_sheet(const std::string& doc_id, const std::string& size,
                       const std::string& name) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    const std::string paper = size.empty() ? "A3" : canon_sheet_size(size);
    if (sheet_dims(paper)[0] <= 0.0)
        throw OpError("invalid_op", "unknown sheet size '" + paper + "'",
                      {{"reason", "bad size"}});
    const std::string id = next_sheet_id(s.doc);
    const std::string sheet_name =
        name.empty() ? ("Sheet " + id.substr(1)) : name;
    json sheet = {{"id", id}, {"name", sheet_name}, {"size", paper},
                  {"views", json::array()}, {"tables", json::array()}};
    s.doc["sheets"].push_back(sheet);
    s.doc["active_sheet"] = id;
    ++s.revision;
    return json{{"doc_id", doc_id}, {"sheet_id", id}, {"sheet", sheet},
                {"active_sheet_id", id}, {"revision", s.revision}};
}

json drawing_list_sheets(const std::string& doc_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json sheets = json::array();
    for (const json& sh : s.doc.value("sheets", json::array()))
        sheets.push_back({{"id", sh.value("id", json(nullptr))},
                          {"name", sh.value("name", json(nullptr))},
                          {"size", sh.value("size", json(nullptr))},
                          {"view_count", sh.value("views", json::array()).size()},
                          {"table_count", sh.value("tables", json::array()).size()}});
    return json{{"doc_id", doc_id}, {"sheets", sheets},
                {"active_sheet_id", s.doc.value("active_sheet", std::string("s1"))},
                {"revision", s.revision}};
}

json drawing_set_active_sheet(const std::string& doc_id, const std::string& sheet_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    const std::string id = sheet.value("id", std::string());
    s.doc["active_sheet"] = id;
    ++s.revision;
    return json{{"doc_id", doc_id}, {"sheet_id", id}, {"sheet", sheet},
                {"active_sheet_id", id}, {"revision", s.revision}};
}


json drawing_add_view(const std::string& doc_id, const std::string& type,
                      const std::string& orientation, const std::string& sheet_id,
                      const json& scale, const json& position, const json& show_hidden) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    if (type != "base" && type != "projected" && type != "iso")
        throw OpError("invalid_op", "view type '" + type + "' must be base|projected|iso",
                      {{"reason", "bad type"}});
    std::string orient = (type == "iso") ? "iso" : orientation;
    json view = {
        {"id", next_view_id(s.doc)},
        {"type", type},
        {"orientation", orient},
        {"scale", scale.is_number() ? scale.get<double>() : 1.0},
        {"position", is_xy(position) ? json::array({position[0].get<double>(), position[1].get<double>()})
                                     : json::array({0.0, 0.0})},
        {"show_hidden", show_hidden.is_boolean() ? show_hidden.get<bool>() : true},
    };
    auto shapes = source_shapes(s);
    sheet["views"].push_back(view);
    s.revision += 1;
    json geom = project_one(s, view, shapes);
    return view_reply(view["id"], s.revision, std::move(geom));
}

json drawing_add_section(const std::string& doc_id, const std::string& parent_view_id,
                         const json& plane, const json& cut_line, const json& label,
                         const json& scale, const json& position, const std::string& sheet_id,
                         const json& show_hidden, const json& opts) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    json* parent = find_view(s.doc, parent_view_id);
    if (!parent)
        throw OpError("invalid_op", "section parent view '" + parent_view_id + "' not found",
                      {{"reason", "unknown parent"}});
    if ((plane.is_null() || !plane.is_object()) && (cut_line.is_null() || !cut_line.is_array()))
        throw OpError("invalid_op",
                      "section needs a world 'plane' {normal, point} or a 2D 'cut_line'",
                      {{"reason", "no plane"}});
    std::string lab = (label.is_string() && !label.get<std::string>().empty())
                          ? label.get<std::string>()
                          : next_label(s.doc);
    double p_scale = parent->value("scale", 1.0);
    std::array<double, 2> p_pos = get_pos(parent->value("position", json::array({0.0, 0.0})));
    // Default placement: to the RIGHT of the parent — but never off the sheet. If +120 mm would
    // push the section past the right margin (e.g. the parent already sits in the right-most grid
    // column), drop it BELOW the parent instead, both clamped to the drawable area. Without this a
    // right-most auto-section landed at x>sheet_w and rendered as a clipped sliver off the edge.
    double def_x = p_pos[0] + 120.0, def_y = p_pos[1];
    {
        std::array<double, 2> ssz = sheet_dims("A3");
        const json& smm = sheet.value("size_mm", json(nullptr));
        if (smm.is_array() && smm.size() == 2 && smm[0].is_number() && smm[0].get<double>() > 0.0)
            ssz = {smm[0].get<double>(), smm[1].get<double>()};
        const double smarg = 20.0;
        const double bottom_safe = std::min(ssz[1] - smarg, smarg + 55.0);
        if (def_x > ssz[0] - smarg) {  // overflows right edge -> place below the parent
            def_x = std::min(std::max(p_pos[0], smarg), ssz[0] - smarg);
            def_y = std::max(bottom_safe, p_pos[1] - 110.0);
        }
    }
    json view = {
        {"id", next_view_id(s.doc)},
        {"type", "section"},
        {"orientation", "section"},
        {"parent", parent_view_id},
        {"label", lab},
        {"scale", scale.is_number() ? scale.get<double>() : (p_scale != 0.0 ? p_scale : 1.0)},
        {"position", is_xy(position)
                         ? json::array({position[0].get<double>(), position[1].get<double>()})
                         : json::array({def_x, def_y})},
        {"show_hidden", show_hidden.is_boolean() ? show_hidden.get<bool>() : false},
    };
    if (plane.is_object()) view["plane"] = plane;
    if (cut_line.is_array() && cut_line.size() >= 2) {
        json cl = json::array();
        for (const auto& q : cut_line) {
            if (!is_xy(q))
                throw OpError("invalid_op", "section cut_line points must be [x,y]",
                              {{"reason", "bad cut_line"}});
            cl.push_back(json::array({q[0].get<double>(), q[1].get<double>()}));
        }
        // Validate now, before mutating the sheet. project_one will revalidate restored docs.
        if (cl.size() > 2) {
            const double ax = cl[0][0].get<double>(), ay = cl[0][1].get<double>();
            const double bx = cl.back()[0].get<double>(), by = cl.back()[1].get<double>();
            const double dx = bx - ax, dy = by - ay, len = std::hypot(dx, dy);
            if (len < 1e-9)
                throw OpError("invalid_op", "section cut_line endpoints coincide",
                              {{"reason", "degenerate"}});
            for (std::size_t i = 1; i + 1 < cl.size(); ++i)
                if (std::fabs((cl[i][0].get<double>() - ax) * dy -
                              (cl[i][1].get<double>() - ay) * dx) > 1e-6 * len)
                    throw OpError(
                        "unsupported_offset_section",
                        "multi-plane offset section cut lines are not supported; supply one "
                        "straight cut line or an explicit world plane",
                        {{"reason", "multi_plane_cut_line"}, {"cut_line", cl}});
        }
        view["cut_line"] = cl;
    }
    // Custom-section controls (optional, default a full straight section).
    if (opts.is_object()) {
        std::string mode = opts.value("mode", std::string());
        if (mode == "full" || mode == "half") view["mode"] = mode;
        if (opts.contains("depth") && opts["depth"].is_number() && opts["depth"].get<double>() > 0.0)
            view["depth"] = opts["depth"].get<double>();
        if (opts.contains("offset") && opts["offset"].is_number())
            view["offset"] = opts["offset"].get<double>();
        if (opts.contains("reverse") && opts["reverse"].is_boolean())
            view["reverse"] = opts["reverse"].get<bool>();
        if (opts.contains("hatch_style") && opts["hatch_style"].is_object())
            view["hatch_style"] = opts["hatch_style"];
        if (opts.contains("hatch_styles") && opts["hatch_styles"].is_array())
            view["hatch_styles"] = opts["hatch_styles"];
    }
    auto shapes = source_shapes(s);
    sheet["views"].push_back(view);
    s.revision += 1;
    json geom = project_one(s, view, shapes);
    return view_reply(view["id"], s.revision, std::move(geom));
}

json drawing_add_detail(const std::string& doc_id, const std::string& parent_view_id,
                        const json& center, double radius, const json& scale, const json& label,
                        const json& position, const std::string& sheet_id, const json& show_hidden) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    json* parent = find_view(s.doc, parent_view_id);
    if (!parent)
        throw OpError("invalid_op", "detail parent view '" + parent_view_id + "' not found",
                      {{"reason", "unknown parent"}});
    if (!is_xy(center))
        throw OpError("invalid_op", "detail center must be [x,y] (parent sheet mm)",
                      {{"reason", "bad center"}});
    if (radius <= 0.0)
        throw OpError("invalid_op", "detail radius must be a positive number",
                      {{"reason", "bad radius"}});
    std::string lab = (label.is_string() && !label.get<std::string>().empty())
                          ? label.get<std::string>()
                          : next_label(s.doc);
    double p_scale = parent->value("scale", 1.0);
    if (p_scale == 0.0) p_scale = 1.0;
    std::array<double, 2> p_pos = get_pos(parent->value("position", json::array({0.0, 0.0})));
    json view = {
        {"id", next_view_id(s.doc)},
        {"type", "detail"},
        {"orientation", "detail"},
        {"parent", parent_view_id},
        {"label", lab},
        {"center", json::array({center[0].get<double>(), center[1].get<double>()})},
        {"radius", radius},
        {"scale", scale.is_number() ? scale.get<double>() : p_scale * 2.0},
        {"position", is_xy(position)
                         ? json::array({position[0].get<double>(), position[1].get<double>()})
                         : json::array({p_pos[0] + 150.0, p_pos[1]})},
        {"show_hidden", show_hidden.is_boolean() ? show_hidden.get<bool>() : false},
    };
    auto shapes = source_shapes(s);
    sheet["views"].push_back(view);
    s.revision += 1;
    json geom = project_one(s, view, shapes);
    return view_reply(view["id"], s.revision, std::move(geom));
}

json drawing_remove_view(const std::string& doc_id, const std::string& view_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    bool removed = false;
    if (s.doc.contains("sheets") && s.doc["sheets"].is_array())
        for (json& sh : s.doc["sheets"]) {
            if (!sh.contains("views") || !sh["views"].is_array()) continue;
            json kept = json::array();
            for (const json& v : sh["views"]) {
                if (v.value("id", std::string()) == view_id) removed = true;
                else kept.push_back(v);
            }
            sh["views"] = kept;
        }
    if (!removed)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    s.component_views.erase(view_id);
    s.revision += 1;
    return json{{"removed", true}, {"revision", s.revision}};
}

// Annotation anchors and derived-view picks are stored in absolute sheet mm. Move them
// through the same model-space origin as the projected geometry, never through a
// translation alone (which leaves dimensions detached after a scale change).
void remap_sheet_point(json& point, const std::array<double, 2>& before,
                       const std::array<double, 2>& after, double ratio,
                       const std::array<double, 4>& axes) {
    if (!is_xy(point)) return;
    const double u = (point[0].get<double>() - before[0]) * ratio;
    const double v = (point[1].get<double>() - before[1]) * ratio;
    point[0] = after[0] + axes[0] * u + axes[1] * v;
    point[1] = after[1] + axes[2] * u + axes[3] * v;
}

// Text height does not follow the view scale, so a label keeps its gap to the feature in paper
// mm: pre-divide the gap by the ratio the remap is about to apply.
void keep_label_gap(json& ann, double ratio) {
    if (!is_xy(ann.value("pos", json()))) return;
    const double px = ann["pos"][0].get<double>(), py = ann["pos"][1].get<double>();
    if (is_xy(ann.value("center", json())) && ann.value("radius", 0.0) > 1e-9) {
        // Diameter / radius leaders: the gap beyond the outermost concentric circle.
        const double cx = ann["center"][0].get<double>(), cy = ann["center"][1].get<double>();
        const double dist = std::hypot(px - cx, py - cy);
        const double rim = std::max(ann.value("radius", 0.0), ann.value("rim", 0.0));
        if (dist <= rim) return;
        const double k = (rim + (dist - rim) / ratio) / dist;
        ann["pos"] = json::array({cx + (px - cx) * k, cy + (py - cy) * k});
        return;
    }
    const std::string type = ann.value("type", std::string());
    if ((type != "linear_dim" && type != "aligned_dim") || !is_xy(ann.value("a", json())) ||
        !is_xy(ann.value("b", json())))
        return;
    // Linear dimensions: the dimension line's offset across the measured direction.
    const double ax = ann["a"][0].get<double>(), ay = ann["a"][1].get<double>();
    const double bx = ann["b"][0].get<double>(), by = ann["b"][1].get<double>();
    double nx = ay - by, ny = bx - ax;
    if (type == "linear_dim") {
        const bool horizontal = std::fabs(bx - ax) >= std::fabs(by - ay);
        nx = horizontal ? 0.0 : 1.0;
        ny = horizontal ? 1.0 : 0.0;
    }
    const double l = std::hypot(nx, ny);
    if (l < 1e-9) return;
    nx /= l;
    ny /= l;
    // Measured from the nearer pick, so a dimension on a stepped feature clears both of them.
    const double off_a = (px - ax) * nx + (py - ay) * ny, off_b = (px - bx) * nx + (py - by) * ny;
    const double off = std::fabs(off_a) < std::fabs(off_b) ? off_a : off_b;
    const double shift = off / ratio - off;
    ann["pos"] = json::array({px + nx * shift, py + ny * shift});
}

void remap_annotation(json& ann, const std::array<double, 2>& before,
                      const std::array<double, 2>& after, double ratio,
                      const std::array<double, 4>& axes) {
    if (!ann.is_object()) return;
    if (ratio != 1.0) keep_label_gap(ann, ratio);
    for (const char* key : {"a", "b", "c", "d", "pos", "center", "vertex", "origin"})
        if (ann.contains(key)) remap_sheet_point(ann[key], before, after, ratio, axes);
    for (const char* key : {"line2", "points"})
        if (ann.contains(key) && ann[key].is_array())
            for (json& point : ann[key])
                remap_sheet_point(point, before, after, ratio, axes);
    for (const char* key : {"radius", "rim"})
        if (ann.contains(key) && ann[key].is_number())
            ann[key] = ann[key].get<double>() * ratio;
}

// Apply a scale / position / orientation / hidden-line change to one stored view and carry
// its annotations and its derived views' cut lines / detail circles along (no re-projection).
void apply_view_transform(DrawingSession& s, const std::string& view_id, json* view,
                          const json& scale, const json& position, const json& orientation,
                          const json& show_hidden) {
    const json old_view = *view;
    const double old_scale = view->value("scale", 1.0);
    const std::array<double, 2> old_pos =
        get_pos(view->value("position", json::array({0.0, 0.0})));
    const std::string old_orient = view->value("orientation", std::string());
    if (scale.is_number()) {
        if (!std::isfinite(scale.get<double>()) || scale.get<double>() <= 0.0)
            throw OpError("invalid_op", "scale must be positive", {{"reason", "bad scale"}});
        (*view)["scale"] = scale.get<double>();
    }
    if (is_xy(position))
        (*view)["position"] = json::array({position[0].get<double>(), position[1].get<double>()});
    if (orientation.is_string() && view->value("type", std::string()) != "iso")
        (*view)["orientation"] = orientation.get<std::string>();
    if (show_hidden.is_boolean()) (*view)["show_hidden"] = show_hidden.get<bool>();
    const double new_scale = view->value("scale", 1.0);
    const std::array<double, 2> new_pos =
        get_pos(view->value("position", json::array({0.0, 0.0})));
    std::array<double, 4> axes{1.0, 0.0, 0.0, 1.0};
    const std::string new_orient = view->value("orientation", std::string());
    if (old_orient != new_orient &&
        (view->value("type", std::string()) == "base" ||
         view->value("type", std::string()) == "projected")) {
        Vec3 old_d, old_x, old_y, new_d, new_x, new_y;
        orient_frame(old_orient, old_d, old_x, old_y);
        orient_frame(new_orient, new_d, new_x, new_y);
        // Only opposite/same-plane views admit a lossless sheet-plane remap.
        // Orthogonal changes discard depth: sheet anchors cannot reconstruct 3D picks.
        if (std::fabs(v_dot(old_d, new_d)) > 1.0 - 1e-9)
            axes = {v_dot(new_x, old_x), v_dot(new_x, old_y),
                    v_dot(new_y, old_x), v_dot(new_y, old_y)};
    }
    if (old_scale > 0.0 &&
        (old_scale != new_scale || old_pos != new_pos ||
         axes != std::array<double, 4>{1.0, 0.0, 0.0, 1.0})) {
        const double ratio = new_scale / old_scale;
        if (view->contains("annotations") && (*view)["annotations"].is_array())
            for (json& ann : (*view)["annotations"])
                remap_annotation(ann, old_pos, new_pos, ratio, axes);
        // A cut line moves along with the view, so its plane stays where it is in the model but
        // comes back with another rounding error. Hand the cut made there on to that plane.
        std::set<std::string> old_keys;
        std::map<std::string, std::shared_ptr<const SectionCut>> kept;
        for (json* child : all_views(s.doc)) {
            if (child->value("parent", std::string()) != view_id) continue;
            if (child->value("type", std::string()) == "section" &&
                child->contains("cut_line") && (*child)["cut_line"].is_array()) {
                const auto cut = s.cuts_cache.find(section_cut_key(*child, old_view));
                for (json& point : (*child)["cut_line"])
                    remap_sheet_point(point, old_pos, new_pos, ratio, axes);
                const std::string key = section_cut_key(*child, *view);
                if (cut != s.cuts_cache.end() && old_orient == new_orient && !key.empty()) {
                    old_keys.insert(cut->first);
                    kept[key] = cut->second;
                }
            }
            if (child->value("type", std::string()) == "detail") {
                if (child->contains("center"))
                    remap_sheet_point((*child)["center"], old_pos, new_pos, ratio, axes);
                if (child->contains("radius") && (*child)["radius"].is_number())
                    (*child)["radius"] = (*child)["radius"].get<double>() * ratio;
            }
        }
        for (const std::string& key : old_keys) s.cuts_cache.erase(key);
        for (auto& [key, cut] : kept) s.cuts_cache[key] = std::move(cut);
    }
}

json drawing_set_view(const std::string& doc_id, const std::string& view_id, const json& scale,
                      const json& position, const json& orientation, const json& show_hidden) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    auto shapes = source_shapes(s);
    apply_view_transform(s, view_id, view, scale, position, orientation, show_hidden);
    s.revision += 1;
    json geom = project_one(s, *view, shapes);
    if (geom.contains("annotations") && geom["annotations"].is_array())
        for (json& ann : geom["annotations"])
            if (ann.is_object()) {
                try { refresh_drawing_annotation(s, shapes, geom, ann, doc_units(s.doc)); }
                catch (const std::exception& e) {
                    ann["stale"] = true;
                    ann["stale_reason"] = e.what();
                }
                ann["draw"] = compile_annotation(ann, doc_units(s.doc));
            }
    return view_reply(view_id, s.revision, std::move(geom));
}

namespace {
// Build one extended (SW-parity) annotation (drawing.py::_build_ext_annotation).
json build_ext_annotation(DrawingSession& s, const json& view, const std::string& kind,
                          const json& a, const json& b, const json& c, const json& d,
                          const json& pos, const json& text, const std::string& units,
                          double scale) {
    double ax = a[0].get<double>(), ay = a[1].get<double>();
    std::string base_id = next_ann_id(view);

    if (kind == "radial_dim" || kind == "diameter_dim" || kind == "center_mark") {
        auto shapes = source_shapes(s);
        json geom = project_one(s, view, shapes);
        int want_closed = (kind == "diameter_dim") ? 1 : -1;
        const json* arc = nearest_arc(geom, a, want_closed);
        if (!arc) {
            std::string what = (kind == "diameter_dim") ? "full circle" : "circular arc";
            throw OpError("invalid_op", kind + ": no projected " + what + " near pick in this view",
                          {{"reason", "no arc"}});
        }
        double cx = (*arc)["center"][0].get<double>(), cy = (*arc)["center"][1].get<double>();
        double r_sheet = arc->value("radius", 0.0);
        double r_model = r_sheet / scale;
        double value = 0.0;
        if (kind == "radial_dim") value = r_model;
        else if (kind == "diameter_dim") value = 2.0 * r_model;
        json ppos = is_xy(pos) ? json::array({pos[0].get<double>(), pos[1].get<double>()})
                               : json::array({cx + r_sheet + 8.0, cy + r_sheet + 8.0});
        return json{
            {"id", base_id}, {"type", "note"}, {"kind", kind},
            {"a", json::array({ax, ay})}, {"b", json::array({cx, cy})},
            {"center", json::array({cx, cy})}, {"radius", round6(r_sheet)},
            {"model_radius", round6(r_model)}, {"closed", arc->value("closed", false)},
            {"pos", ppos}, {"value", round6(value)},
            {"text", (text.is_string() && !text.get<std::string>().empty())
                         ? text.get<std::string>()
                         : format_dim_value(value, units, kind)},
        };
    }

    if (kind == "angular_dim") {
        if (!is_xy(b) || !is_xy(c) || !is_xy(d))
            throw OpError("invalid_op", "angular_dim needs four sheet points a,b,c,d",
                          {{"reason", "bad points"}});
        double value = angle_between_lines(a, b, c, d);
        json vtx = line_intersection(a, b, c, d);
        if (vtx.is_null())
            vtx = json::array({(ax + c[0].get<double>()) / 2.0, (ay + c[1].get<double>()) / 2.0});
        json ppos = is_xy(pos) ? json::array({pos[0].get<double>(), pos[1].get<double>()})
                               : json::array({vtx[0].get<double>() + 12.0, vtx[1].get<double>() + 12.0});
        return json{
            {"id", base_id}, {"type", "note"}, {"kind", "angular_dim"},
            {"a", json::array({ax, ay})},
            {"b", json::array({b[0].get<double>(), b[1].get<double>()})},
            {"line2", json::array({json::array({c[0].get<double>(), c[1].get<double>()}),
                                   json::array({d[0].get<double>(), d[1].get<double>()})})},
            {"vertex", json::array({vtx[0].get<double>(), vtx[1].get<double>()})},
            {"pos", ppos}, {"value", round6(value)},
            {"text", (text.is_string() && !text.get<std::string>().empty())
                         ? text.get<std::string>()
                         : format_dim_value(value, units, "angular_dim")},
        };
    }

    // center_line — a construction line between two picked endpoints.
    if (!is_xy(b))
        throw OpError("invalid_op", "center_line needs two sheet points a,b",
                      {{"reason", "bad points"}});
    double bx = b[0].get<double>(), by = b[1].get<double>();
    json ppos = is_xy(pos) ? json::array({pos[0].get<double>(), pos[1].get<double>()})
                           : json::array({(ax + bx) / 2.0, (ay + by) / 2.0});
    return json{
        {"id", base_id}, {"type", "note"}, {"kind", "center_line"},
        {"a", json::array({ax, ay})}, {"b", json::array({bx, by})},
        {"pos", ppos}, {"value", 0.0}, {"text", text.is_string() ? text.get<std::string>() : ""},
    };
}
}  // namespace

json drawing_add_dim(const std::string& doc_id, const std::string& view_id, const std::string& type,
                     const json& a, const json& b_in, const json& c, const json& d, const json& pos,
                     const json& text, const json& source_refs) {
    static const std::set<std::string> kAnn = {"linear_dim", "aligned_dim", "note"};
    static const std::set<std::string> kExt = {"radial_dim", "diameter_dim", "angular_dim",
                                               "center_mark", "center_line"};
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    if (!kAnn.count(type) && !kExt.count(type))
        throw OpError("invalid_op", "annotation type '" + type + "' not recognized",
                      {{"reason", "bad type"}});
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    if (!is_xy(a))
        throw OpError("invalid_op", "dimension point a must be [x,y] sheet mm",
                      {{"reason", "bad points"}});

    std::string units = doc_units(s.doc);
    double scale = view->value("scale", 1.0);
    if (scale == 0.0) scale = 1.0;

    if (kExt.count(type)) {
        json ann = build_ext_annotation(s, *view, type, a, b_in, c, d, pos, text, units, scale);
        if (text.is_string() && !text.get<std::string>().empty())
            ann["text_override"] = text;
        attach_drawing_anchors(s, *view, ann, source_refs);
        (*view)["annotations"].push_back(ann);
        s.revision += 1;
        return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
    }

    json b = b_in;
    if (type == "note" && !is_xy(b)) b = a;
    if (!is_xy(b))
        throw OpError("invalid_op", "dimension endpoints a,b must each be [x,y] sheet mm",
                      {{"reason", "bad points"}});

    double ax = a[0].get<double>(), ay = a[1].get<double>();
    double bx = b[0].get<double>(), by = b[1].get<double>();
    // A linear / aligned dimension between coincident endpoints would measure 0 — reject it
    // up front rather than emit a meaningless "0" dimension (D9). (A `note` legitimately uses
    // a == b as a single leader-anchor for free text, so it is exempt.)
    if (type != "note" && std::hypot(bx - ax, by - ay) < 1e-6)
        throw OpError("invalid_op",
                      "dimension: endpoints are coincident (zero-length dimension)",
                      {{"reason", "coincident endpoints"}});
    double sheet_dist;
    if (type == "linear_dim") sheet_dist = std::max(std::fabs(bx - ax), std::fabs(by - ay));
    else if (type == "aligned_dim") sheet_dist = std::hypot(bx - ax, by - ay);
    else sheet_dist = 0.0;
    double value = sheet_dist / scale;

    json ppos;
    if (!is_xy(pos)) {
        double mx = (ax + bx) / 2.0, my = (ay + by) / 2.0;
        double dx = bx - ax, dy = by - ay;
        double n = std::hypot(dx, dy);
        if (n == 0.0) n = 1.0;
        ppos = json::array({mx - dy / n * 10.0, my + dx / n * 10.0});
    } else {
        ppos = json::array({pos[0].get<double>(), pos[1].get<double>()});
    }

    json ann = {
        {"id", next_ann_id(*view)}, {"type", type},
        {"a", json::array({ax, ay})}, {"b", json::array({bx, by})}, {"pos", ppos},
        {"value", round6(value)},
        {"text", (text.is_string() && !text.get<std::string>().empty())
                     ? text.get<std::string>()
                     : format_dim_value(value, units, type)},
    };
    if (text.is_string() && !text.get<std::string>().empty())
        ann["text_override"] = text;
    attach_drawing_anchors(s, *view, ann, source_refs);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}
json drawing_add_chamfer_dimension(const std::string& doc_id,
                                   const std::string& view_id,
                                   const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'",
                      {{"reason", "unknown view"}});
    const json a = spec.contains("a") ? spec["a"] : json();
    if (!is_xy(a))
        throw OpError("invalid_op", "chamfer dimension needs feature anchor a [x,y]",
                      {{"reason", "bad points"}});
    json pos = spec.contains("pos") ? spec["pos"] : json();
    if (!is_xy(pos))
        pos = json::array({a[0].get<double>() + 18.0, a[1].get<double>() + 12.0});
    json ann = {{"id", next_ann_id(*view)}, {"type", "note"},
                {"kind", "chamfer"},
                {"a", json::array({a[0].get<double>(), a[1].get<double>()})},
                {"pos", json::array({pos[0].get<double>(), pos[1].get<double>()})}};
    const auto shapes = source_shapes(s);
    const json geom = project_one(s, *view, shapes);
    json anchor = drawing_point_anchor(s, shapes, geom, a,
                                       spec.value("edge_sid", std::string()));
    if (anchor.is_null())
        throw OpError("invalid_op", "chamfer anchor must identify one visible model edge");
    std::string feature = spec.value("feature_ref", std::string());
    if (feature.empty()) feature = anchor["selector"].value("owner_feature", std::string());
    const json model = drawing_chamfer_values(s, feature);
    for (const auto& pair : {std::pair<const char*, const char*>{"length", "length"},
                             {"distance", "length"}, {"angle", "angle"}, {"angle_deg", "angle"}}) {
        if (spec.contains(pair.first) &&
            (!spec[pair.first].is_number() ||
             std::fabs(spec[pair.first].get<double>() - model[pair.second].get<double>()) > 1e-6))
            throw OpError("invalid_op", std::string("chamfer ") + pair.first +
                          " disagrees with the model feature");
    }
    if (anchor["selector"].value("owner_feature", std::string()) !=
        model["feature_ref"].get<std::string>())
        throw OpError("invalid_op", "chamfer anchor must lie on a visible edge of the selected feature");
    ann["feature_ref"] = model["feature_ref"];
    ann["length"] = model["length"];
    ann["angle"] = model["angle"];
    ann["model_anchors"] = {{"a", anchor}};
    ann["stale"] = false;
    ann["overridden"] = spec.contains("text") && spec["text"].is_string() &&
                         !spec["text"].get<std::string>().empty();
    for (const char* key : {"count", "precision", "prefix", "suffix"})
        if (spec.contains(key)) ann[key] = spec[key];
    if (spec.contains("text") && spec["text"].is_string() &&
        !spec["text"].get<std::string>().empty()) {
        ann["text"] = spec["text"];
        ann["text_override"] = spec["text"];
    } else {
        ann["text"] = compose_chamfer(ann, doc_units(s.doc));
    }
    (*view)["annotations"].push_back(ann);
    ++s.revision;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_ordinate_dimensions(const std::string& doc_id,
                                     const std::string& view_id,
                                     const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'",
                      {{"reason", "unknown view"}});
    const json origin = spec.contains("origin") ? spec["origin"] : json();
    if (!is_xy(origin))
        throw OpError("invalid_op", "ordinate dimensions need origin [x,y]",
                      {{"reason", "bad origin"}});
    const std::string axis = spec.value("axis", std::string("x"));
    if (axis != "x" && axis != "y")
        throw OpError("invalid_op", "ordinate axis must be x|y",
                      {{"reason", "bad axis"}});
    json points = spec.contains("points") && spec["points"].is_array()
                      ? spec["points"] : json::array();
    if (points.empty() && spec.contains("a")) points.push_back(spec["a"]);
    if (points.empty())
        throw OpError("invalid_op", "ordinate dimensions need points[] or a",
                      {{"reason", "no points"}});
    double scale = view->value("scale", 1.0);
    if (scale == 0.0) scale = 1.0;
    const std::string units = doc_units(s.doc);
    const auto shapes = source_shapes(s);
    const json geom = project_one(s, *view, shapes);
    json annotations = json::array();
    for (std::size_t i = 0; i < points.size(); ++i) {
        const json& entry = points[i];
        const json point = entry.is_object() && entry.contains("point")
                               ? entry["point"] : entry;
        if (!is_xy(point))
            throw OpError("invalid_op", "ordinate point must be [x,y]",
                          {{"reason", "bad points"}, {"index", i}});
        double value = (point[axis == "x" ? 0 : 1].get<double>() -
                        origin[axis == "x" ? 0 : 1].get<double>()) / scale;
        if (entry.is_object() && entry.contains("value") && entry["value"].is_number())
            value = entry["value"].get<double>();
        json pos = spec.contains("pos") ? spec["pos"] : json();
        if (entry.is_object() && entry.contains("pos")) pos = entry["pos"];
        if (!is_xy(pos))
            pos = axis == "x"
                      ? json::array({point[0].get<double>(),
                                     origin[1].get<double>() + 15.0})
                      : json::array({origin[0].get<double>() + 15.0,
                                     point[1].get<double>()});
        json ann = {{"id", next_ann_id(*view)}, {"type", "note"},
                    {"kind", "ordinate_dim"}, {"origin", origin},
                    {"a", json::array({point[0].get<double>(), point[1].get<double>()})},
                    {"axis", axis}, {"value", round6(value)}, {"pos", pos}};
        if (entry.is_object() && entry.contains("text")) ann["text"] = entry["text"];
        else if (spec.contains("text") && points.size() == 1) ann["text"] = spec["text"];
        else ann["text"] = format_dim_value(value, units, "linear_dim");
        if (ann.contains("text") &&
            ((entry.is_object() && entry.contains("text")) ||
             (spec.contains("text") && points.size() == 1)) &&
            ann["text"].is_string())
            ann["text_override"] = ann["text"];
        else if (entry.is_object() && entry.contains("value") && entry["value"].is_number())
            ann["text_override"] = ann["text"];  // a number given instead of the measured one
        attach_drawing_anchors(s, shapes, geom, ann);
        (*view)["annotations"].push_back(ann);
        annotations.push_back(ann);
    }
    ++s.revision;
    return json{{"annotations", annotations},
                {"drawing", drawing_get_locked_unsafe(doc_id)}};
}


json drawing_remove_annotation(const std::string& doc_id, const std::string& view_id,
                               const std::string& ann_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    json kept = json::array();
    bool found = false;
    if (view->contains("annotations") && (*view)["annotations"].is_array())
        for (const json& an : (*view)["annotations"]) {
            if (an.value("id", std::string()) == ann_id) found = true;
            else kept.push_back(an);
        }
    if (!found)
        throw OpError("invalid_op", "no annotation '" + ann_id + "' on view '" + view_id + "'",
                      {{"reason", "unknown annotation"}});
    (*view)["annotations"] = kept;
    s.revision += 1;
    return json{{"removed", true}, {"view_id", view_id}, {"ann_id", ann_id}, {"revision", s.revision}};
}

void leave_out_lines(json& reply) {
    const auto strip = [](json& view) {
        if (!view.is_object()) return;
        for (const std::string layer : {"visible", "hidden"}) {
            const auto lines = view.find(layer);
            if (lines == view.end()) continue;
            view[layer + "_count"] = lines->size();
            view.erase(layer);
            view.erase(layer + "_src");
        }
    };
    if (!reply.is_object()) return;
    if (const auto view = reply.find("view"); view != reply.end()) strip(*view);
    if (const auto drawing = reply.find("drawing"); drawing != reply.end()) leave_out_lines(*drawing);
    if (const auto sheets = reply.find("sheets"); sheets != reply.end() && sheets->is_array())
        for (json& sheet : *sheets)
            if (sheet.is_object() && sheet.contains("views"))
                for (json& view : sheet["views"]) strip(view);
}

json drawing_get(const std::string& doc_id) {
    DrawingLock lk;
    return drawing_get_locked_unsafe(doc_id);
}

json drawing_bom(const std::string& doc_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json rows = bom_rows_locked(s);
    const std::string src_id = s.source_ref_id.empty() ? doc_id : s.source_ref_id;
    json out = {{"rows", rows}, {"is_assembly", !rows.empty()},
                {"source_doc_id", src_id}};
    if (rows.empty())
        out["note"] = s.source_ref_id.empty() ? "inline-source drawing has no BOM"
                                               : "part drawings have no BOM";
    return out;
}

json drawing_auto_balloon(const std::string& doc_id, const std::string& view_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json live = s.source_ref_id.empty() ? json() : doc_live_source(s.source_ref_id);
    const json& tree = live.is_object() && live.contains("tree") ? live["tree"] : s.source_doc;
    if (!tree.is_object() || tree.value("schema", std::string()) != "aicad.asm/1")
        throw OpError("invalid_op", "auto balloon requires an assembly drawing",
                      {{"reason", "not_assembly"}});
    if (s.source_missing)
        throw OpError("invalid_op", "auto balloon requires an available assembly source",
                      {{"reason", "source_missing"}});
    const json rows = bom_rows_locked(s);
    if (rows.empty())
        throw OpError("invalid_op", "auto balloon: assembly has no BOM components",
                      {{"reason", "empty_bom"}});
    if (!view_id.empty() && !find_view(s.doc, view_id))
        throw OpError("invalid_op", "no view '" + view_id + "'",
                      {{"reason", "unknown view"}});

    const long source_revision = live.is_object()
                                     ? live.value("revision", s.source_revision)
                                     : s.source_revision;
    auto supported = [](const json& v) {
        const std::string type = v.value("type", std::string());
        return type == "base" || type == "projected" || type == "iso";
    };
    auto cache_matches = [&](const json& v) {
        const auto it = s.component_views.find(v.value("id", std::string()));
        return it != s.component_views.end() &&
               it->second.source_revision == source_revision &&
               it->second.orientation == v.value("orientation", std::string("front")) &&
               it->second.scale == v.value("scale", 1.0);
    };
    auto coverage = [&](const json& components) {
        std::size_t count = 0;
        for (const json& row : rows) {
            const std::string source = row.value("source", std::string());
            const std::string name = row.value("name", std::string());
            for (const json& c : components)
                if ((!source.empty() && c.value("source", std::string()) == source) ||
                    (source.empty() && c.value("source", std::string()).empty() &&
                     c.value("name", std::string()) == name)) {
                    ++count;
                    break;
                }
        }
        return count;
    };
    // The first view that shows every item gets all the balloons: the views after it are not
    // looked at, here or below.
    bool need_shapes = false;
    for (const json* v : all_views(s.doc)) {
        const std::string id = v->value("id", std::string());
        if (!supported(*v) || (!view_id.empty() && id != view_id)) continue;
        need_shapes = !cache_matches(*v);
        if (need_shapes || coverage(s.component_views.at(id).local_components) == rows.size()) break;
    }

    // The ordinary drawing fetch projects only the combined assembly. Only a cache
    // miss on THIS command asks for the placed component bodies and their own HLR.
    std::vector<ComponentShape> shapes;
    json full = drawing_get_locked_unsafe(doc_id, need_shapes ? &shapes : nullptr);
    struct Candidate { const json* view; json components; std::size_t coverage; };
    std::vector<Candidate> candidates;
    bool complete = false;
    for (const json& sheet : full["sheets"])
        for (const json& projected : sheet["views"]) {
            if (complete) break;
            const std::string id = projected.value("view_id", std::string());
            if (!view_id.empty() && id != view_id) continue;
            const json* stored = find_view_c(s.doc, id);
            if (!stored || !supported(*stored)) continue;
            const auto pos = get_pos(stored->value("position", json::array({0.0, 0.0})));
            if (!cache_matches(*stored)) {
                json local = projected_components(*stored, projected, shapes);
                for (json& c : local)
                    for (int axis = 0; axis < 2; ++axis) {
                        c["anchor"][axis] = c["anchor"][axis].get<double>() - pos[axis];
                        c["bbox"][axis] = c["bbox"][axis].get<double>() - pos[axis];
                        c["bbox"][axis + 2] = c["bbox"][axis + 2].get<double>() - pos[axis];
                    }
                s.component_views[id] = {source_revision,
                                         stored->value("orientation", std::string("front")),
                                         stored->value("scale", 1.0), std::move(local)};
            }
            json components = s.component_views.at(id).local_components;
            for (json& c : components)
                for (int axis = 0; axis < 2; ++axis) {
                    c["anchor"][axis] = c["anchor"][axis].get<double>() + pos[axis];
                    c["bbox"][axis] = c["bbox"][axis].get<double>() + pos[axis];
                    c["bbox"][axis + 2] = c["bbox"][axis + 2].get<double>() + pos[axis];
                }
            const std::size_t shown = coverage(components);
            candidates.push_back({&projected, std::move(components), shown});
            complete = shown == rows.size();
        }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& lhs, const Candidate& rhs) {
        return lhs.coverage > rhs.coverage;
    });
    struct Choice {
        std::string view;
        std::string component;
        std::string source;
        json anchor;
        json component_bounds;
        json view_bounds;
        int item;
    };
    std::vector<Choice> choices;
    for (const json& row : rows) {
        const std::string source = row.value("source", std::string());
        const std::string name = row.value("name", std::string());
        bool found = false;
        for (const Candidate& candidate : candidates) {
            for (const json& c : candidate.components) {
                if ((!source.empty() && c.value("source", std::string()) != source) ||
                    (source.empty() && (c.value("source", std::string()) != "" ||
                                        c.value("name", std::string()) != name)))
                    continue;
                choices.push_back({candidate.view->at("view_id").get<std::string>(),
                                   c.value("component", std::string()), source, c["anchor"],
                                   c["bbox"], candidate.view->at("bbox"),
                                   row.at("item").get<int>()});
                found = true;
                break;
            }
            if (found) break;
        }
        if (!found)
            throw OpError("invalid_op",
                          "auto balloon: no visible component for BOM item " +
                              std::to_string(row.at("item").get<int>()),
                          {{"reason", "component_not_visible"}, {"item", row.at("item")}});
    }

    // Idempotent regeneration affects only our own annotations, never manually placed
    // balloons. All edits happen under one drawing lock and one revision increment.
    for (json* view : all_views(s.doc)) {
        json kept = json::array();
        for (const json& ann : view->value("annotations", json::array()))
            if (!(ann.value("kind", std::string()) == "balloon" &&
                  ann.value("auto", false)))
                kept.push_back(ann);
        (*view)["annotations"] = std::move(kept);
    }
    std::map<std::string, int> column;
    json used_views = json::array();
    json placements = json::array();
    for (const Choice& choice : choices) {
        json& view = *find_view(s.doc, choice.view);
        const int index = column[choice.view]++;
        if (index == 0) used_views.push_back(choice.view);
        const double x = choice.view_bounds[2].get<double>() + 18.0;
        const double y = choice.view_bounds[3].get<double>() - 6.0 - 12.0 * index;
        json ann = {
            {"id", next_ann_id(view)}, {"type", "note"}, {"kind", "balloon"},
            {"a", choice.anchor}, {"pos", json::array({x, y})},
            {"value", static_cast<double>(choice.item)}, {"item", choice.item},
            {"text", std::to_string(choice.item)}, {"auto", true},
        };
        attach_drawing_anchors(s, view, ann);
        view["annotations"].push_back(std::move(ann));
        placements.push_back({{"item", choice.item}, {"view_id", choice.view},
                              {"component", choice.component}, {"source", choice.source},
                              {"anchor", choice.anchor}, {"bbox", choice.component_bounds}});
    }
    ++s.revision;
    full["revision"] = s.revision;
    full["tree"] = s.doc;
    for (json& sheet : full["sheets"])
        for (json& projected : sheet["views"]) {
            const json* stored = find_view_c(s.doc, projected.value("view_id", std::string()));
            if (!stored) continue;
            projected["annotations"] = stored->value("annotations", json::array());
            for (json& ann : projected["annotations"])
                ann["draw"] = compile_annotation(ann, doc_units(s.doc));
        }
    return json{{"added", choices.size()}, {"view_ids", used_views},
                {"placements", std::move(placements)}, {"drawing", std::move(full)}};
}

bool dirty_drawing_count(std::uint64_t& count) {
    std::unique_lock<std::mutex> lock(g_mtx, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    for (const auto& [id, session] : g_drawings)
        if (session.revision != session.saved_revision ||
            session.source_revision != session.saved_source_revision) ++count;
    return true;
}

bool drawings_open() {
    std::unique_lock<std::mutex> lock(g_mtx, std::try_to_lock);
    return !lock.owns_lock() || !g_drawings.empty();
}

void drawings_saved(const DrawingSaveRevisions& revisions) {
    DrawingLock lock;
    for (const auto& [id, revision] : revisions) {
        const auto found = g_drawings.find(id);
        if (found == g_drawings.end()) continue;
        auto& session = found->second;
        // An edit racing the source save remains dirty, not falsely certified.
        if (session.revision != revision.first || session.source_revision != revision.second) continue;
        session.saved_revision = revision.first;
        session.saved_source_revision = revision.second;
    }
}

std::map<std::string, std::string> drawings_for_source(
    const std::string& source_doc_id, DrawingSaveRevisions& revisions) {
    DrawingLock lk;
    std::map<std::string, std::string> out;
    for (const auto& [id, s] : g_drawings)
        if (s.source_ref_id == source_doc_id) {
            out["drawings/" + id + ".json"] = s.doc.dump();
            revisions[id] = {s.revision, s.source_revision};
        }
    return out;
}
// doc_close calls this only AFTER dropping both its registry and per-doc locks.
// The drawing lock must never be nested under either: drawing_get takes it before
// doc_live_source acquires those locks, and the opposite order would deadlock.
void drawing_note_client_use(const std::string& doc_id) {
    DrawingLock lk;
    const auto it = g_drawings.find(doc_id);
    if (it != g_drawings.end()) it->second.client_used = true;
}

void drawings_source_closed(const std::string& source_doc_id, const json& source_doc,
                            const json& source_env, long source_revision,
                            const std::string& source_path, const std::string& source_base) {
    DrawingLock lk;
    for (auto it = g_drawings.begin(); it != g_drawings.end();) {
        auto& [id, s] = *it;
        if (s.source_ref_id != source_doc_id) {
            ++it;
            continue;
        }
        doc_dep_unregister(id, "drawing");
        // Restored with the part and never opened by a client: it closes with the part.
        // Kept, each open/close of a part with embedded drawings left one more session
        // holding a frozen copy of the part tree and freshly projected views (hostd grew
        // ~14 MB per cycle of 25 parts). Reopening the part restores it again.
        if (s.restored_with_source && !s.client_used) {
            it = g_drawings.erase(it);
            continue;
        }
        s.source_doc = source_doc;
        s.source_env = source_env;
        s.source_revision = source_revision;
        s.source_path = source_path;
        s.source_base = source_base;
        // Registration can observe the source already removed while this callback
        // is waiting for DrawingLock. Still capture and project its final tree.
        s.source_missing = false;
        // The registry no longer exposes the source. Project its final captured tree
        // once, then freeze it as the existing stale-view path does for a missing file. A
        // drawing that already shows that state keeps its bodies and lines (source_shapes).
        try {
            s.cached_views = drawing_get_locked_unsafe(id);
        } catch (...) {
            // Even an unprojectable final tree must be identified as stale, not silently
            // served from the drawing's creation-time snapshot.
            s.cached_views = json::object();
        }
        s.source_state = "closed";
        s.source_missing = true;
        ++s.revision;
        // What only another projection would use. An edit works these out again.
        s.lines_key.clear();
        s.lines_cache.clear();
        s.cuts_cache.clear();
        s.topology_key.clear();
        s.topology_cache = {};
        s.body_edges.clear();
        forget_projections(s.shapes_key + "|");
        ++it;
    }
    forget_projections(source_doc_id + ":");  // an id is never given out again
}


json register_restored_drawing(const json& drawing_doc, const std::string& source_doc_id,
                               bool with_source) {
    DrawingLock lk;
    if (!drawing_doc.is_object() ||
        drawing_doc.value("schema", std::string()) != kSchemaDrawing)
        throw OpError("invalid_op",
                      std::string("register_restored_drawing: not a ") + kSchemaDrawing +
                          " document",
                      {{"reason", "bad schema"}});
    const std::string doc_id = new_drawing_id(
        drawing_doc.contains("name") && drawing_doc["name"].is_string()
            ? drawing_doc["name"].get<std::string>() : std::string("drawing"));
    DrawingDependency dependency(doc_id);
    dependency.register_source(source_doc_id, -1);
    json live;
    if (!source_doc_id.empty()) {
        live = doc_live_source(source_doc_id);
        if (live.is_object() && live.contains("tree"))
            dependency.register_source(source_doc_id, live.value("revision", 0L));
        else
            dependency.reset();
    }
    DrawingSession s;
    s.doc_id = doc_id;
    s.source_ref_id = source_doc_id;  // re-point the live source to the reopened part
    s.doc = drawing_doc;
    if (!s.doc.contains("source") || !s.doc["source"].is_object())
        s.doc["source"] = source_doc_id;  // legacy embedded drawings store a string ref
    if (!s.doc.contains("active_sheet") || !s.doc["active_sheet"].is_string()) {
        const json& sheets = s.doc.value("sheets", json::array());
        s.doc["active_sheet"] = !sheets.empty() ? sheets[0].value("id", std::string("s1"))
                                                : "s1";
    }
    if (s.doc.contains("sheets") && s.doc["sheets"].is_array())
        for (json& sheet : s.doc["sheets"]) {
            if (!sheet.contains("tables") || !sheet["tables"].is_array())
                sheet["tables"] = json::array();
            if (!sheet.contains("name") || !sheet["name"].is_string())
                sheet["name"] = sheet.value("id", std::string("Sheet"));
        }
    s.source_doc = live.is_object() && live.contains("tree") ? live["tree"] : json::object();
    s.source_env = live.is_object() ? live.value("env", json::object()) : json::object();
    s.revision = 0;
    s.source_revision = live.is_object() ? live.value("revision", 0L) : 0;
    if (!source_doc_id.empty() && !(live.is_object() && live.contains("tree"))) {
        s.source_state = "closed";
        s.source_missing = true;
    }
    s.saved_revision = s.revision;
    s.saved_source_revision = s.source_revision;
    s.restored_with_source = with_source;
    json response = {{"doc_id", doc_id},
                     {"name", s.doc.value("name", std::string("Drawing"))},
                     {"source_doc_id", source_doc_id}};
    g_drawings.emplace(doc_id, std::move(s));
    dependency.release();
    return response;
}

// A drawing file's link to its model, portable across machines and OSes
// (contracts/doc_ops.md §45). A model without a file has none.
static json drawing_source_ref(const std::string& schema, const std::string& source_path,
                               const std::string& drawing_path) {
    json source_ref = {{"kind", "embedded"}, {"source_doc_schema", schema}};
    if (source_path.empty()) return source_ref;
    namespace fs = std::filesystem;
    const auto model = chudware::platform::onDiskSpelling(
        fs::absolute(fs::u8path(source_path)).lexically_normal());
    const auto folder = chudware::platform::onDiskSpelling(
        fs::absolute(fs::u8path(drawing_path)).parent_path().lexically_normal());
    source_ref["step_plus_rel_path"] = chudware::util::portableRef(model, folder);
    const auto root = chudware::util::findProjectRoot(folder);
    if (const auto in_project = chudware::util::projectRef(model, root); !in_project.empty()) {
        source_ref["project_path"] = in_project;
        source_ref["project_root"] = chudware::util::projectClimb(folder, root);
    }
    return source_ref;
}

json drawing_save_standalone(const std::string& drawing_id, const std::string& path) {
    if (path.empty())
        throw OpError("io_error", "drawing_save_standalone: path is required",
                      {{"reason", "missing path"}});

    // Declared outside the drawing-lock scope so publication (including on
    // exception after the archive write) never holds the drawing lock.
    DrawingSourceSave publication(drawing_id);
    json response;
    {
        DrawingLock lk;
        DrawingSession& s = require_session(drawing_id);
        std::map<std::string, std::string> extra = s.standalone_extra;
        json source, source_env, source_ref;
        bool staged_ref = false, staged_source = false;
        bool archive_written = false;

        if (!s.source_missing) {
            source = s.source_doc;
            json live;
            if (!s.source_ref_id.empty()) {
                publication.protect(s.source_ref_id, s.source_revision);
                live = doc_live_source(s.source_ref_id);
                if (live.is_object() && live.contains("tree")) source = live["tree"];
            }
            const std::string schema =
                source.is_object() ? source.value("schema", std::string()) : std::string();
            if (schema != "aicad.part/1" && schema != "aicad.asm/1")
                throw OpError("invalid_op",
                              "drawing_save_standalone: drawing has no serializable part/assembly source",
                              {{"drawing_id", drawing_id}, {"source_schema", schema}});

            source_ref = drawing_source_ref(
                schema, live.is_object() && live.contains("path") && live["path"].is_string()
                            ? live["path"].get<std::string>() : std::string(), path);
            source_env = live.is_object() ? live.value("env", json::object()) : s.source_env;
            extra["source/document.json"] = editable_document_json(source);
            // Stage the captured tree for projection. Restore the prior drawing
            // state if serialization or the archive write fails.
            s.source_doc.swap(source);
            s.source_env.swap(source_env);
            staged_source = true;
        } else {
            extra.erase("source/document.json");
            // First saved after its model closed: without the link it could never find it again.
            if (!s.source_path.empty())
                source_ref = drawing_source_ref(s.source_doc.value("schema", std::string()),
                                                s.source_path, path);
        }
        if (!source_ref.is_null()) {
            s.doc.at("source").swap(source_ref);
            staged_ref = true;
        }

        try {
            // Cache the complete assembled sheets, not just the stored view definitions.
            std::string& views = extra["cache/views.json"];
            views = drawing_get_locked_unsafe(drawing_id).dump();
            const bool views_left_out = views.size() > kMaxEditableEntryBytes;
            if (views_left_out && s.source_missing)
                throw OpError("io_error", "drawing_save_standalone: not saved, because the views take more than "
                                          "64 MB and could not be read again. Open the model of the drawing first.",
                              json::object());
            if (views_left_out) extra.erase("cache/views.json");
            const std::string written =
                editable_container_save(s.doc, path, extra, "aicad.draw+/1", "drawing", ".draw+");
            archive_written = true;
            if (!s.source_missing) publication.source_written();
            s.standalone_path = written;
            s.standalone_extra = std::move(extra);
            s.saved_revision = s.revision;
            s.saved_source_revision = s.source_revision;
            response = {{"drawing_id", drawing_id}, {"doc_id", drawing_id},
                        {"path", written}, {"source_state", s.source_state},
                        {"saved_revision", s.saved_revision}};
            if (views_left_out)
                response["warning"] = "the views are too large to keep in the file; opening it draws them "
                                      "again, which needs the model and its parts";
        } catch (...) {
            if (staged_ref && !archive_written) s.doc.at("source").swap(source_ref);
            if (staged_source && !archive_written) {
                s.source_doc.swap(source);
                s.source_env.swap(source_env);
            }
            throw;
        }
    }
    publication.publish();
    return response;
}

json drawing_open_standalone(const std::string& path) {
    StepPlusDoc loaded =
        editable_container_open(path, "aicad.draw+/", ".draw+");
    if (!loaded.doc.is_object() ||
        loaded.doc.value("schema", std::string()) != kSchemaDrawing)
        throw OpError("unsupported",
                      "drawing_open_standalone: expected an aicad.drawing/1 document",
                      {{"schema", loaded.doc.is_object()
                                      ? loaded.doc.value("schema", std::string())
                                      : std::string()},
                       {"reason", "unsupported document kind"}});

    const json source_ref =
        loaded.doc.contains("source") && loaded.doc["source"].is_object()
            ? loaded.doc["source"] : json::object();
    std::string source_path;
    if (source_ref.contains("step_plus_rel_path") &&
        source_ref["step_plus_rel_path"].is_string()) {
        // Any OS's spelling, a moved project (contracts/doc_ops.md §45).
        namespace fs = std::filesystem;
        const auto folder = fs::absolute(fs::u8path(path)).parent_path().lexically_normal();
        const auto climb = source_ref.find("project_root");
        const auto found = chudware::util::resolveStoredRef(
            source_ref["step_plus_rel_path"].get<std::string>(), folder,
            source_ref.value("project_path", std::string()),
            chudware::util::projectRootFor(
                climb != source_ref.end() && climb->is_string()
                    ? &climb->get_ref<const std::string&>() : nullptr, folder));
        source_path = chudware::doc::native_policy::path_utf8(found.path);
    }

    std::string source_doc_id;
    std::string source_state = "missing";
    if (!source_path.empty())
        source_doc_id = doc_find_open_by_path(source_path);
    if (!source_doc_id.empty()) {
        source_state = "live";
    } else {
        auto embedded = loaded.extra.find("source/document.json");
        if (embedded != loaded.extra.end()) {
            try {
                json source_doc = json::parse(embedded->second);
                // Its parts lie beside its own file, or beside the drawing when that is gone.
                namespace fs = std::filesystem;
                std::error_code ec;
                const bool there = !source_path.empty() && fs::exists(fs::u8path(source_path), ec);
                const auto folder = fs::absolute(fs::u8path(there ? source_path : path)).parent_path();
                json opened = doc_open_embedded(
                    source_doc, native_policy::path_utf8(folder.lexically_normal()));
                source_doc_id = opened.value("doc_id", std::string());
                if (!source_doc_id.empty()) source_state = "embedded_opened";
            } catch (const std::exception&) {
                source_doc_id.clear();
            }
        }
        if (source_doc_id.empty() && !source_path.empty() &&
            std::filesystem::exists(source_path)) {
            try {
                json opened = doc_open(source_path, false);
                source_doc_id = opened.value("doc_id", std::string());
                if (!source_doc_id.empty()) source_state = "live";
            } catch (const std::exception&) {
                source_doc_id.clear();
            }
        }
    }
    EmbeddedSourceOnFailure embedded_source(source_doc_id, source_state == "embedded_opened");

    json restored = register_restored_drawing(loaded.doc, source_doc_id);
    const std::string drawing_id = restored.value("doc_id", std::string());
    DrawingOnFailure drawing_cleanup(drawing_id);
    {
        DrawingLock lk;
        DrawingSession& s = require_session(drawing_id);
        s.standalone_path = path;
        s.standalone_extra = std::move(loaded.extra);
        // A source can close after lookup or registration; do not resurrect it.
        if (s.source_state != "closed") {
            s.source_state = source_state;
            s.source_missing = source_doc_id.empty();
        }
        source_state = s.source_state;
        auto cached = s.standalone_extra.find("cache/views.json");
        // Do not replace a final source-close projection with an older file cache.
        if (cached != s.standalone_extra.end() &&
            (s.source_state != "closed" || !s.cached_views.is_object() || s.cached_views.empty())) {
            try {
                s.cached_views = json::parse(cached->second);
            } catch (const std::exception&) {
                s.cached_views = json::object();
            }
        }
        s.owns_source = source_state == "embedded_opened" && !s.source_missing;
    }
    json response = {{"drawing_id", drawing_id},
                     {"doc_id", drawing_id},
                     {"name", restored.value("name", std::string("Drawing"))},
                     {"source_doc_id", source_doc_id.empty() ? json(nullptr)
                                                              : json(source_doc_id)},
                     {"source_state", source_state},
                     {"path", path}};
    drawing_cleanup.release();
    embedded_source.release();
    return response;
}

// ----------------------------------------------------------- detailing (W17 overhaul)
// The numeric dimension kinds whose on-sheet text is composed from value + detailing
// fields (vs. notes / center marks / center lines, whose text is literal).
static bool is_numeric_dim(const std::string& type, const std::string& kind) {
    const std::string& dk = kind.empty() ? type : kind;
    return dk == "linear_dim" || dk == "aligned_dim" || dk == "radial_dim" ||
           dk == "diameter_dim" || dk == "angular_dim" || dk == "hole_callout" ||
           dk == "ordinate_dim";
}

json drawing_set_units(const std::string& doc_id, const std::string& system) {
    if (system != "MMGS" && system != "IPS")
        throw OpError("invalid_op", "drawing units must be MMGS|IPS",
                      {{"reason", "bad units"}, {"system", system}});
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    if (doc_units(s.doc) != system) {
        s.doc["units"]["system"] = system;
        for (json* view : all_views(s.doc)) {
            if (!view->contains("annotations") || !(*view)["annotations"].is_array())
                continue;
            for (json& ann : (*view)["annotations"]) {
                if (!ann.is_object()) continue;
                const std::string kind = ann.value("kind", std::string());
                const std::string override = ann.value("text_override", std::string());
                if (!override.empty()) continue;
                if (is_numeric_dim(ann.value("type", std::string()), kind))
                    ann["text"] = compose_disp(ann, system);
                else if (kind == "chamfer")
                    ann["text"] = compose_chamfer(ann, system);
            }
        }
        ++s.revision;
    }
    return json{{"doc_id", doc_id}, {"system", system},
                {"revision", s.revision}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_set_annotation(const std::string& doc_id, const std::string& view_id,
                            const std::string& ann_id, const json& patch) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    json* ann = nullptr;
    if (view->contains("annotations") && (*view)["annotations"].is_array())
        for (json& a : (*view)["annotations"])
            if (a.value("id", std::string()) == ann_id) { ann = &a; break; }
    if (!ann)
        throw OpError("invalid_op", "no annotation '" + ann_id + "' on view '" + view_id + "'",
                      {{"reason", "unknown annotation"}});

    if (!patch.is_object() || patch.empty())
        throw OpError("invalid_op", "annotation patch must be a nonempty object",
                      {{"reason", "invalid annotation patch"}});
    // Validate the entire patch before changing the annotation. In particular null is not
    // a numeric clear: silently ignoring it while applying other fields is not atomic.
    for (auto it = patch.begin(); it != patch.end(); ++it) {
        const std::string& k = it.key();
        const json& v = it.value();
        const bool valid =
            ((k == "tol_type" || k == "prefix" || k == "suffix" || k == "text") &&
             v.is_string()) ||
            (k == "critical" && v.is_boolean()) ||
            ((k == "tol_upper" || k == "tol_lower" || k == "value") && v.is_number()) ||
            ((k == "precision" || k == "count") && v.is_number_integer()) ||
            (k == "pos" && is_xy(v));
        if (!valid)
            throw OpError("invalid_op", "invalid annotation patch field '" + k +
                          "' or value; null clearing is unsupported",
                          {{"reason", "invalid annotation patch"}, {"field", k}});
    }

    json updated = *ann;
    if (patch.contains("pos")) updated.erase("auto_leader");
    if (patch.contains("count")) updated["count_auto"] = false;
    json fields_set = json::array();
    for (auto it = patch.begin(); it != patch.end(); ++it) {
        const std::string& k = it.key();
        const json& v = it.value();
        if (k == "text") updated["text_override"] = v;
        else updated[k] = v;
        fields_set.push_back(k);
    }

    std::string units = doc_units(s.doc);
    std::string ov = updated.value("text_override", std::string());
    std::string type = updated.value("type", std::string());
    std::string kind = updated.value("kind", std::string());
    // Moving a free note to resolve a conflict must not leave a leader running
    // back through the old label. Preserve the anchors of actual leadered notes.
    if (type == "note" && patch.contains("pos") && ann->contains("pos") &&
        ann->contains("a") && (*ann)["a"] == (*ann)["pos"] &&
        !ann->contains("model_anchors")) {
        updated["a"] = updated["pos"];
        if (ann->contains("b") && (*ann)["b"] == (*ann)["pos"])
            updated["b"] = updated["pos"];
    }
    if (is_numeric_dim(type, kind) || kind == "chamfer") {
        updated["overridden"] = !ov.empty();
        updated["text"] = !ov.empty() ? ov :
            (kind == "chamfer" ? compose_chamfer(updated, units) : compose_disp(updated, units));
    } else if (patch.contains("text")) {
        updated["text"] = ov;
    }
    *ann = std::move(updated);
    s.revision += 1;
    return json{{"annotation", *ann}, {"fields_set", fields_set},
                {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_callout(const std::string& doc_id, const std::string& view_id,
                         const std::string& kind, const json& a, const json& opts) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    std::string units = doc_units(s.doc);
    double scale = view->value("scale", 1.0);
    if (scale == 0.0) scale = 1.0;
    const json& o = opts.is_object() ? opts : json::object();

    if (kind == "hole") {
        if (!is_xy(a))
            throw OpError("invalid_op", "hole callout needs a pick point a [x,y]",
                          {{"reason", "bad point"}});
        auto shapes = source_shapes(s);
        json geom = project_one(s, *view, shapes);
        // D-B2: a counterbore / chamfered / multi-step hole projects several concentric circles,
        // including a possible spurious near-zero-radius ring at the axis (chamfer-cone silhouette
        // / relief). Exclude rings under ~0.05 sheet mm so the real bore is picked, not the ~0 one
        // that made the callout read "⌀0". Fall back to the unfiltered pick only if that leaves
        // nothing (a genuinely tiny hole), so a legitimate small circle is never lost.
        const json* arc = nearest_arc(geom, a, 1, 0.05);  // closed circle, skip degenerate rings
        if (!arc) arc = nearest_arc(geom, a, 1);
        if (!arc)
            throw OpError("invalid_op", "hole callout: no projected circle near pick in this view",
                          {{"reason", "no circle"}});
        double cx = (*arc)["center"][0].get<double>(), cy = (*arc)["center"][1].get<double>();
        double r_sheet = arc->value("radius", 0.0);
        double r_model = r_sheet / scale;
        if (r_model <= 1e-6)
            return json{{"suppressed", true}, {"reason", "could not measure a positive hole diameter"}};
        if (o.contains("diameter") &&
            (!o["diameter"].is_number() ||
             std::fabs(o["diameter"].get<double>() - 2.0 * r_model) > 1e-4))
            throw OpError("invalid_op", "hole callout diameter disagrees with the projected model circle",
                          {{"measured_diameter", 2.0 * r_model}, {"requested_diameter", o["diameter"]}});
        // Count same-diameter holes in this view -> "n× ⌀d" (SW hole-callout convention).
        int count = count_view_holes(geom, shapes, r_sheet);
        if (o.contains("count")) {
            if (!o["count"].is_number_integer() || o["count"].get<int>() < 1)
                throw OpError("invalid_op", "hole callout count must be a positive integer");
            count = o["count"].get<int>();
        }
        json pos = is_xy(o.value("pos", json(nullptr)))
                       ? json::array({o["pos"][0].get<double>(), o["pos"][1].get<double>()})
                       : json::array({cx + r_sheet + 14.0, cy + r_sheet + 14.0});
        json ann = {
            {"id", next_ann_id(*view)}, {"type", "note"}, {"kind", "hole_callout"},
            {"a", json::array({a[0].get<double>(), a[1].get<double>()})},
            {"b", json::array({cx, cy})}, {"center", json::array({cx, cy})},
            {"radius", round6(r_sheet)}, {"model_radius", round6(r_model)}, {"closed", true},
            {"value", round6(2.0 * r_model)}, {"count", count > 1 ? count : 0}, {"pos", pos},
        };
        if (!o.contains("count")) ann["count_auto"] = true;
        const json anchor = drawing_edge_anchor(s, shapes, arc->value("src", json()));
        if (!anchor.is_null()) ann["model_anchors"] = json{{"arc", anchor}};
        if (o.contains("suffix") && o["suffix"].is_string()) ann["suffix"] = o["suffix"];
        if (o.contains("prefix") && o["prefix"].is_string()) ann["prefix"] = o["prefix"];
        // Optional hole-feature attributes (from the source model) drive the STANDARD stacked
        // callout (counterbore/countersink/tapped) in compose_disp — see its hole_type branch
        // (D4). Absent -> a plain "N× ⌀d" callout as before.
        if (o.contains("hole_type") && o["hole_type"].is_string())
            ann["hole_type"] = o["hole_type"];
        if (o.contains("feature_ref") && o["feature_ref"].is_string())
            ann["feature_ref"] = o["feature_ref"];
        if (o.contains("thread") && o["thread"].is_string()) ann["thread"] = o["thread"];
        for (const char* k : {"cbore_dia", "cbore_depth", "csk_dia", "csk_angle", "depth"})
            if (o.contains(k) && o[k].is_number()) ann[k] = o[k].get<double>();
        ann["text"] = compose_disp(ann, units);
        (*view)["annotations"].push_back(ann);
        s.revision += 1;
        return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
    }

    if (kind == "balloon") {
        int item = o.value("item", 0);
        json anchor = is_xy(a) ? json::array({a[0].get<double>(), a[1].get<double>()}) : json(nullptr);
        json pos = is_xy(o.value("pos", json(nullptr)))
                       ? json::array({o["pos"][0].get<double>(), o["pos"][1].get<double>()})
                       : (is_xy(a) ? json::array({a[0].get<double>() + 14.0, a[1].get<double>() + 14.0})
                                   : json::array({0.0, 0.0}));
        std::string txt = o.contains("text") && o["text"].is_string() && !o["text"].get<std::string>().empty()
                              ? o["text"].get<std::string>()
                              : (item > 0 ? std::to_string(item) : "");
        json ann = {
            {"id", next_ann_id(*view)}, {"type", "note"}, {"kind", "balloon"},
            {"a", anchor.is_null() ? pos : anchor}, {"pos", pos},
            {"value", (double)item}, {"item", item}, {"text", txt},
        };
        attach_drawing_anchors(s, *view, ann);
        (*view)["annotations"].push_back(ann);
        s.revision += 1;
        return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
    }

    throw OpError("invalid_op", "callout kind must be hole|balloon", {{"reason", "bad kind"}});
}

// ----------------------------------------------------------- GD&T (ASME Y14.5)
namespace {
// The 14 geometric-characteristic symbols accepted in a feature control frame.
bool valid_gdt_symbol(const std::string& s) {
    static const std::set<std::string> k = {
        "straightness", "flatness",     "circularity",  "cylindricity",
        "profile_line", "profile_surface", "perpendicularity", "angularity",
        "parallelism",  "position",     "concentricity", "symmetry",
        "circular_runout", "total_runout"};
    return k.count(s) > 0;
}
// Short ASCII tag for a symbol — used for the human/AI/export fallback `text`.
std::string gdt_symbol_tag(const std::string& s) {
    static const std::map<std::string, std::string> t = {
        {"straightness", "STR"}, {"flatness", "FLAT"}, {"circularity", "CIRC"},
        {"cylindricity", "CYL"}, {"profile_line", "PROF-L"}, {"profile_surface", "PROF-S"},
        {"perpendicularity", "PERP"}, {"angularity", "ANG"}, {"parallelism", "PARA"},
        {"position", "POS"}, {"concentricity", "CONC"}, {"symmetry", "SYM"},
        {"circular_runout", "RUNOUT"}, {"total_runout", "T-RUNOUT"}};
    auto it = t.find(s);
    return it == t.end() ? s : it->second;
}
std::string mod_tag(const std::string& m) {
    if (m == "mmc") return "(M)";
    if (m == "lmc") return "(L)";
    if (m == "projected") return "(P)";
    if (m == "free") return "(F)";
    if (m == "tangent") return "(T)";
    return "";
}
// Build the readable fallback text for a feature control frame (the primitives carry the
// real symbology; this is for export ASCII / BOM / AI vision context).
std::string compose_gdt_text(const json& ann) {
    std::string out = gdt_symbol_tag(ann.value("symbol", std::string("position")));
    out += " ";
    if (ann.value("tol_diameter", false)) out += "DIA ";
    if (ann.contains("tol_value")) {
        if (ann["tol_value"].is_string()) out += ann["tol_value"].get<std::string>();
        else if (ann["tol_value"].is_number()) {
            char b[48];
            std::snprintf(b, sizeof(b), "%.4g", ann["tol_value"].get<double>());
            out += b;
        }
    }
    out += mod_tag(ann.value("tol_modifier", std::string("none")));
    if (ann.contains("datums") && ann["datums"].is_array())
        for (const auto& dd : ann["datums"])
            if (dd.is_object() && !dd.value("ref", std::string()).empty())
                out += " " + dd.value("ref", std::string()) + mod_tag(dd.value("modifier", std::string("none")));
    return out;
}
}  // namespace

json drawing_add_gdt(const std::string& doc_id, const std::string& view_id, const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    const json& sp = spec.is_object() ? spec : json::object();
    std::string symbol = sp.value("symbol", std::string("position"));
    if (!valid_gdt_symbol(symbol))
        throw OpError("invalid_op",
                      "gdt symbol '" + symbol +
                          "' must be one of the 14 Y14.5 characteristics "
                          "(position, flatness, perpendicularity, profile_surface, ...)",
                      {{"reason", "bad symbol"}});
    json ann = {
        {"id", next_ann_id(*view)}, {"type", "gdt"}, {"kind", "gdt_frame"},
        {"symbol", symbol},
        {"tol_diameter", sp.value("tol_diameter", false)},
        {"tol_modifier", sp.value("tol_modifier", std::string("none"))},
        {"datums", sp.contains("datums") && sp["datums"].is_array() ? sp["datums"] : json::array()},
    };
    if (sp.contains("tol_value")) ann["tol_value"] = sp["tol_value"];
    if (sp.contains("row2") && sp["row2"].is_object()) ann["row2"] = sp["row2"];
    if (is_xy(sp.value("a", json(nullptr))))
        ann["a"] = json::array({sp["a"][0].get<double>(), sp["a"][1].get<double>()});
    if (is_xy(sp.value("pos", json(nullptr))))
        ann["pos"] = json::array({sp["pos"][0].get<double>(), sp["pos"][1].get<double>()});
    else if (ann.contains("a"))
        ann["pos"] = json::array({ann["a"][0].get<double>() + 16.0, ann["a"][1].get<double>() + 12.0});
    else
        ann["pos"] = json::array({20.0, 20.0});
    ann["text"] = compose_gdt_text(ann);
    attach_drawing_anchors(s, *view, ann);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_datum(const std::string& doc_id, const std::string& view_id, const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    const json& sp = spec.is_object() ? spec : json::object();
    std::string label = sp.value("label", std::string());
    if (label.empty()) label = "A";
    json ann = {{"id", next_ann_id(*view)}, {"type", "gdt"}, {"kind", "datum_feature"},
                {"label", label}, {"text", "DATUM " + label}};
    if (is_xy(sp.value("a", json(nullptr))))
        ann["a"] = json::array({sp["a"][0].get<double>(), sp["a"][1].get<double>()});
    if (is_xy(sp.value("pos", json(nullptr))))
        ann["pos"] = json::array({sp["pos"][0].get<double>(), sp["pos"][1].get<double>()});
    else if (ann.contains("a"))
        ann["pos"] = json::array({ann["a"][0].get<double>(), ann["a"][1].get<double>() - 12.0});
    else
        ann["pos"] = json::array({20.0, 20.0});
    attach_drawing_anchors(s, *view, ann);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_datum_target(const std::string& doc_id, const std::string& view_id,
                              const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    const json& sp = spec.is_object() ? spec : json::object();
    std::string label = sp.value("label", std::string("A1"));
    std::string ttype = sp.value("target_type", std::string("point"));
    json ann = {{"id", next_ann_id(*view)}, {"type", "gdt"}, {"kind", "datum_target"},
                {"label", label}, {"target_type", ttype}, {"text", "TGT " + label}};
    if (sp.contains("size") && sp["size"].is_string()) ann["size"] = sp["size"];
    if (is_xy(sp.value("a", json(nullptr))))
        ann["a"] = json::array({sp["a"][0].get<double>(), sp["a"][1].get<double>()});
    if (is_xy(sp.value("pos", json(nullptr))))
        ann["pos"] = json::array({sp["pos"][0].get<double>(), sp["pos"][1].get<double>()});
    else if (ann.contains("a"))
        ann["pos"] = json::array({ann["a"][0].get<double>() + 12.0, ann["a"][1].get<double>() + 12.0});
    else
        ann["pos"] = json::array({20.0, 20.0});
    attach_drawing_anchors(s, *view, ann);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_surface_finish(const std::string& doc_id, const std::string& view_id,
                                const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    const json& sp = spec.is_object() ? spec : json::object();
    std::string machining = sp.value("machining", std::string("any"));  // any|required|prohibited
    json ann = {{"id", next_ann_id(*view)}, {"type", "gdt"}, {"kind", "surface_finish"},
                {"machining", machining}, {"all_around", sp.value("all_around", false)}};
    std::string val = sp.value("value", std::string());
    if (val.empty() && sp.contains("ra") && sp["ra"].is_number()) {
        char b[32];
        std::snprintf(b, sizeof(b), "%.3g", sp["ra"].get<double>());
        val = b;
    }
    if (!val.empty()) ann["value"] = val;
    if (sp.contains("lay") && sp["lay"].is_string()) ann["lay"] = sp["lay"];
    ann["text"] = std::string("RA ") + (val.empty() ? "" : val);
    if (is_xy(sp.value("a", json(nullptr))))
        ann["a"] = json::array({sp["a"][0].get<double>(), sp["a"][1].get<double>()});
    if (is_xy(sp.value("pos", json(nullptr))))
        ann["pos"] = json::array({sp["pos"][0].get<double>(), sp["pos"][1].get<double>()});
    else if (ann.contains("a"))
        ann["pos"] = json::array({ann["a"][0].get<double>() + 8.0, ann["a"][1].get<double>() + 8.0});
    else
        ann["pos"] = json::array({20.0, 20.0});
    attach_drawing_anchors(s, *view, ann);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

json drawing_add_weld(const std::string& doc_id, const std::string& view_id, const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    const json& sp = spec.is_object() ? spec : json::object();
    std::string wtype = sp.value("weld_type", std::string("fillet"));
    json ann = {{"id", next_ann_id(*view)}, {"type", "gdt"}, {"kind", "weld_symbol"},
                {"weld_type", wtype}, {"other_side", sp.value("other_side", false)},
                {"all_around", sp.value("all_around", false)}};
    if (sp.contains("size") &&
        (sp["size"].is_string() || sp["size"].is_number()))
        ann["size"] = scalar_text(sp["size"]);
    for (const char* key : {"pitch", "contour", "finish", "field_weld",
                            "tail_text", "full_penetration"})
        if (sp.contains(key) && (sp[key].is_string() || sp[key].is_number() ||
                                 sp[key].is_boolean()))
            ann[key] = sp[key];
    if (sp.contains("intermittent_length") &&
        (sp["intermittent_length"].is_string() ||
         sp["intermittent_length"].is_number())) {
        ann["intermittent_length"] = sp["intermittent_length"];
        ann["length"] = sp["intermittent_length"];
    } else if (sp.contains("length") &&
               (sp["length"].is_string() || sp["length"].is_number())) {
        ann["length"] = sp["length"];
        ann["intermittent_length"] = sp["length"];
    }
    ann["text"] = std::string("WELD ") + wtype + " " +
                  ann.value("size", std::string());
    if (is_xy(sp.value("a", json(nullptr))))
        ann["a"] = json::array({sp["a"][0].get<double>(), sp["a"][1].get<double>()});
    if (is_xy(sp.value("pos", json(nullptr))))
        ann["pos"] = json::array({sp["pos"][0].get<double>(), sp["pos"][1].get<double>()});
    else if (ann.contains("a"))
        ann["pos"] = json::array({ann["a"][0].get<double>() + 16.0, ann["a"][1].get<double>()});
    else
        ann["pos"] = json::array({20.0, 20.0});
    attach_drawing_anchors(s, *view, ann);
    (*view)["annotations"].push_back(ann);
    s.revision += 1;
    return json{{"annotation", ann}, {"drawing", drawing_get_locked_unsafe(doc_id)}};
}

namespace {
// ----------------------------------------------------------- professional auto-dimensioning
// Shared state of one auto-dimension pass across the views of a sheet: which model axes
// already carry an overall dimension and which diameter groups are already called out, so
// a feature is dimensioned ONCE on the sheet (ISO 129-1: no redundant dimensions).
struct DimLedger {
    std::array<bool, 3> axes{false, false, false};
    std::set<std::string> diameters;  // "d|count" keys in model mm
};

int dominant_axis(const Vec3& v) {
    int best = 0;
    for (int i = 1; i < 3; ++i)
        if (std::fabs(v[i]) > std::fabs(v[best])) best = i;
    return best;
}

bool bbox4(const json& g, std::array<double, 4>& bb) {
    const json& b = g.value("bbox", json(nullptr));
    if (!(b.is_array() && b.size() == 4 && b[0].is_number())) return false;
    bb = {b[0].get<double>(), b[1].get<double>(), b[2].get<double>(), b[3].get<double>()};
    return bb[2] > bb[0] - 1e-9 && bb[3] > bb[1] - 1e-9;
}

struct Circ { double cx, cy, r; };

// Distinct closed circles of a projected view (coincident rims collapsed, slivers dropped).
std::vector<Circ> view_circles(const json& geom) {
    std::vector<Circ> out;
    for (const json& ar : items(geom, "arcs")) {
        if (!ar.value("closed", false) || !ar.contains("center")) continue;
        const double cx = ar["center"][0].get<double>(), cy = ar["center"][1].get<double>();
        const double r = ar.value("radius", 0.0);
        // D-B2: skip degenerate near-zero rings (chamfer-cone silhouettes) — never "⌀0".
        if (r < 0.05) continue;
        bool dup = false;
        for (const Circ& c : out)
            if (drawing_same_place(geom, c.cx, c.cy, cx, cy) && drawing_same_size(geom, c.r, r)) {
                dup = true;
                break;
            }
        if (!dup) out.push_back({cx, cy, r});
    }
    return out;
}

// {width, height} of a view spanned by a circle concentric with its outline (a round part
// seen along its axis): those extents are stated by the ⌀, not by linear dimensions.
std::array<bool, 2> round_outline(const json& geom) {
    std::array<bool, 2> out{false, false};
    std::array<double, 4> bb{};
    if (!bbox4(geom, bb)) return out;
    const double w = bb[2] - bb[0], h = bb[3] - bb[1];
    const double mx = (bb[0] + bb[2]) * 0.5, my = (bb[1] + bb[3]) * 0.5;
    const double tol = 0.004 * std::max(w, h) + 0.02;
    for (const Circ& c : view_circles(geom)) {
        if (std::fabs(2 * c.r - w) < tol && std::fabs(c.cx - mx) < tol) out[0] = true;
        if (std::fabs(2 * c.r - h) < tol && std::fabs(c.cy - my) < tol) out[1] = true;
    }
    return out;
}

// A world cylinder axis segment (holes, bosses, shafts) for centre lines in side views.
struct AxisSeg { Vec3 p0, p1; double r; };

std::vector<AxisSeg> cylinder_axes(const std::vector<TopoDS_Shape>& shapes) {
    std::vector<AxisSeg> out;
    for (const TopoDS_Shape& sh : shapes) {
        if (sh.IsNull()) continue;
        for (TopExp_Explorer ex(sh, TopAbs_FACE); ex.More(); ex.Next()) {
            try {
                BRepAdaptor_Surface surf(TopoDS::Face(ex.Current()));
                if (surf.GetType() != GeomAbs_Cylinder) continue;
                // Fillets / partial rounds (< 3/8 of a turn) carry no centre line.
                if (surf.LastUParameter() - surf.FirstUParameter() < CHUDWARE_PI * 0.75) continue;
                const gp_Cylinder cyl = surf.Cylinder();
                const gp_Pnt o = cyl.Axis().Location();
                const gp_Dir z = cyl.Axis().Direction();
                const double v0 = surf.FirstVParameter(), v1 = surf.LastVParameter();
                if (!std::isfinite(v0) || !std::isfinite(v1) || v1 - v0 < 1e-6) continue;
                out.push_back({{o.X() + z.X() * v0, o.Y() + z.Y() * v0, o.Z() + z.Z() * v0},
                               {o.X() + z.X() * v1, o.Y() + z.Y() * v1, o.Z() + z.Z() * v1},
                               cyl.Radius()});
            } catch (const Standard_Failure&) {
            }
        }
    }
    return out;
}

json new_ann(json& view, const char* type, const char* kind) {
    json ann = {{"id", next_ann_id(view)}, {"type", type}, {"auto", true}};
    if (kind) ann["kind"] = kind;
    return ann;
}

// How far past the view's bbox a section cutting line on this view reaches below it (dy) and
// to its left (dx), as drawn: build_view_decorations carries a cut that stops within 7 mm of
// the outline out to 7 mm. 0 when no cut leaves the view on that side.
std::array<double, 2> section_cut_overhang(const std::vector<json>& cuts, const std::array<double, 4>& bb) {
    constexpr double kDrawnClear = 7.0;  // build_view_decorations' CLEAR
    std::array<double, 2> over{0.0, 0.0};
    for (const json& cut : cuts) {
        if (!cut.is_array() || cut.size() < 2) continue;
        const json& a = cut.front();
        const json& b = cut.back();
        if (!a.is_array() || !b.is_array() || a.size() < 2 || b.size() < 2 || !a[0].is_number() ||
            !a[1].is_number() || !b[0].is_number() || !b[1].is_number())
            continue;
        const double ax = a[0].get<double>(), ay = a[1].get<double>();
        const double bx = b[0].get<double>(), by = b[1].get<double>();
        const bool vertical = std::fabs(bx - ax) < std::fabs(by - ay);
        // A vertical cut inside the width reaches the width dimension below the view; a
        // horizontal cut inside the height reaches the height dimension on its left.
        if (vertical && std::max(ax, bx) >= bb[0] && std::min(ax, bx) <= bb[2]) {
            const double reach = bb[1] - std::min(ay, by);
            if (reach > -1e-3) over[1] = std::max(over[1], std::max(reach, kDrawnClear));
        } else if (!vertical && std::max(ay, by) >= bb[1] && std::min(ay, by) <= bb[3]) {
            const double reach = bb[0] - std::min(ax, bx);
            if (reach > -1e-3) over[0] = std::max(over[0], std::max(reach, kDrawnClear));
        }
    }
    return over;
}

// Auto-dimension one stored view from its projected geometry. `ledger` (sheet-level pass)
// suppresses dimensions another view already carries, lets a round outline's diameter stand
// in for the overall width/height, and adds centre marks + bolt circles; nullptr = the
// single-view Model Items command (envelope + diameters only). `axes` (may be null) adds
// centre lines for cylinder axes lying in the view plane. `envelope_only` skips circles.
int add_model_items(json& view, const json& geom, const std::string& units, DimLedger* ledger,
                    const std::vector<AxisSeg>* axes, bool envelope_only = false,
                    const std::vector<json>& section_cuts = {}) {
    double scale = view.value("scale", 1.0);
    if (scale == 0.0) scale = 1.0;
    if (!view.contains("annotations") || !view["annotations"].is_array())
        view["annotations"] = json::array();
    int added = 0;
    const std::string orient = view.value("orientation", std::string());
    Vec3 d{0, 1, 0}, sx{1, 0, 0}, sy{0, 0, 1};
    bool framed = false;
    try {
        orient_frame(orient, d, sx, sy);
        framed = true;
    } catch (const OpError&) {
    }
    const std::array<double, 2> pos = get_pos(view.value("position", json::array({0.0, 0.0})));
    const int ax_h = dominant_axis(sx), ax_v = dominant_axis(sy);

    std::array<double, 4> bb{};
    const bool has_bb = bbox4(geom, bb);
    const bool overall = has_bb && drawing_shows_overall_size(geom);
    const std::vector<Circ> circles = envelope_only ? std::vector<Circ>{} : view_circles(geom);

    // Round outline: a circle concentric with the view whose diameter spans the bbox stands in
    // for that overall dimension (the ⌀ callout says it once, a linear dim would repeat it).
    bool round_w = false, round_h = false;
    if (ledger && !envelope_only) {
        const auto r = round_outline(geom);
        round_w = r[0];
        round_h = r[1];
        if (round_w) ledger->axes[ax_h] = true;
        if (round_h) ledger->axes[ax_v] = true;
    }

    // Overall envelope: width below the view, height to its left (10 mm off the outline). A
    // section cutting line leaving the view on that side would run through the value, so the
    // dimension then sits clear beyond the cut's end and its arrows.
    if (overall) {
        const double minx = bb[0], miny = bb[1], maxx = bb[2], maxy = bb[3];
        const std::array<double, 2> cut_over = section_cut_overhang(section_cuts, bb);
        constexpr double kPastCut = 6.0;  // value (gap + cap height) plus a 1.5 mm margin
        const double off_w = cut_over[1] > 0.0 ? std::max(10.0, cut_over[1] + kPastCut) : 10.0;
        const double off_h = cut_over[0] > 0.0 ? std::max(10.0, cut_over[0] + kPastCut) : 10.0;
        const double w = maxx - minx, h = maxy - miny;
        const bool want_w = w > 1e-6 && !round_w && (!ledger || !framed || !ledger->axes[ax_h]);
        const bool want_h = h > 1e-6 && !round_h && (!ledger || !framed || !ledger->axes[ax_v]);
        if (want_w) {
            json ann = new_ann(view, "linear_dim", nullptr);
            ann["a"] = json::array({minx, miny});
            ann["b"] = json::array({maxx, miny});
            ann["pos"] = json::array({(minx + maxx) / 2.0, miny - off_w});
            ann["value"] = round6(w / scale);
            ann["text"] = compose_disp(ann, units);
            view["annotations"].push_back(ann);
            ++added;
            if (ledger) ledger->axes[ax_h] = true;
        }
        if (want_h) {
            json ann = new_ann(view, "linear_dim", nullptr);
            ann["a"] = json::array({minx, miny});
            ann["b"] = json::array({minx, maxy});
            ann["pos"] = json::array({minx - off_h, (miny + maxy) / 2.0});
            ann["value"] = round6(h / scale);
            ann["text"] = compose_disp(ann, units);
            view["annotations"].push_back(ann);
            ++added;
            if (ledger) ledger->axes[ax_v] = true;
        }
    }

    // Centres of the view's circles (largest radius per centre) — leaders fan out around them.
    struct Centre { double cx, cy, rmax; std::vector<double> used_angles; };
    std::vector<Centre> centres;
    auto centre_idx = [&](double cx, double cy) -> int {
        for (size_t i = 0; i < centres.size(); ++i)
            if (drawing_same_place(geom, centres[i].cx, centres[i].cy, cx, cy)) return (int)i;
        return -1;
    };
    for (const Circ& c : circles) {
        const int hit = centre_idx(c.cx, c.cy);
        if (hit >= 0) centres[hit].rmax = std::max(centres[hit].rmax, c.r);
        else centres.push_back({c.cx, c.cy, c.r, {}});
    }
    if (ledger) {
        for (const Centre& c : centres) {
            json ann = new_ann(view, "note", "center_mark");
            ann["center"] = json::array({c.cx, c.cy});
            ann["a"] = json::array({c.cx, c.cy});
            ann["radius"] = round6(c.rmax);
            ann["value"] = 0.0;
            ann["text"] = "";
            view["annotations"].push_back(ann);
        }
    }

    // ONE diameter callout per DISTINCT diameter — identical holes collapse to a single
    // "N× ⌀d" callout (D4). Grouped by radius in first-seen order.
    struct DiaGroup { std::vector<Circ> members; double r; };
    std::vector<DiaGroup> groups;
    for (const Circ& c : circles) {
        bool merged = false;
        for (DiaGroup& g : groups)
            if (drawing_same_size(geom, g.r, c.r)) {
                g.members.push_back(c);
                merged = true;
                break;
            }
        if (!merged) groups.push_back({{c}, c.r});
    }
    // D-B4: leader directions fan out around each centre so concentric callouts never stack.
    static const double kAngles[] = {45, 135, 25, 155, 65, 115, -35, -145, 5, 175};
    auto place_leader = [&](double cx, double cy, double reach) -> json {
        const int ci = centre_idx(cx, cy);
        double ang = 45.0;
        for (double cand : kAngles) {
            bool taken = false;
            if (ci >= 0)
                for (double u : centres[ci].used_angles)
                    if (std::fabs(u - cand) < 1.0) taken = true;
            if (!taken) { ang = cand; break; }
        }
        if (ci >= 0) centres[ci].used_angles.push_back(ang);
        const double rad = ang * CHUDWARE_PI / 180.0;
        const double dist = reach + 7.0;
        return json::array({cx + dist * std::cos(rad), cy + dist * std::sin(rad)});
    };
    // A label half over the view's outline is crossed by it: slide the leader's knee out along
    // its own direction until the value (drawn level from the knee, as compile_leader_dim
    // lays it out) clears the view's bbox. Labels wholly inside or outside stay put.
    auto clear_of_outline = [&](json& a) {
        if (!has_bb) return;
        const double cx = a["center"][0].get<double>(), cy = a["center"][1].get<double>();
        double px = a["pos"][0].get<double>(), py = a["pos"][1].get<double>();
        const double dl = std::hypot(px - cx, py - cy);
        if (dl < 1e-9) return;
        const double ux = (px - cx) / dl, uy = (py - cy) / dl;
        const double tw = annot_text_width(a.value("text", std::string()), 3.5);
        constexpr double kLanding = 5.0;   // SHOULDER + the 1 mm text gap
        constexpr double kHalfH = 2.25;    // half the 3.5 mm text height + 0.5 mm
        constexpr double kClear = 1.5;
        auto label = [&](double x, double y) {
            const bool right = x >= cx;
            const double x0 = right ? x + kLanding : x - kLanding - tw;
            return std::array<double, 4>{x0, y - kHalfH, x0 + tw, y + kHalfH};
        };
        auto inside = [&](const std::array<double, 4>& l) {
            return l[0] >= bb[0] && l[1] >= bb[1] && l[2] <= bb[2] && l[3] <= bb[3];
        };
        auto clear = [&](const std::array<double, 4>& l) {
            return l[2] <= bb[0] - kClear || l[0] >= bb[2] + kClear || l[3] <= bb[1] - kClear ||
                   l[1] >= bb[3] + kClear;
        };
        const std::array<double, 4> l0 = label(px, py);
        if (inside(l0) || clear(l0)) return;
        for (int step = 0; step < 400 && !clear(label(px, py)); ++step) {
            px += 0.5 * ux;
            py += 0.5 * uy;
        }
        a["pos"] = json::array({px, py});
    };
    for (const DiaGroup& g : groups) {
        const int count = (int)g.members.size();
        char key[64];
        std::snprintf(key, sizeof(key), "%.4f|%d", 2.0 * g.r / scale, count);
        if (ledger && !ledger->diameters.insert(key).second) continue;
        // Anchor a pattern's leader on its upper-right-most hole.
        Circ anchor = g.members.front();
        for (const Circ& m : g.members)
            if (m.cx + m.cy > anchor.cx + anchor.cy) anchor = m;
        const int ci = centre_idx(anchor.cx, anchor.cy);
        const double reach = ci >= 0 ? centres[ci].rmax : anchor.r;
        json ann = new_ann(view, "note", "diameter_dim");
        ann["auto_leader"] = true;
        ann["a"] = json::array({anchor.cx, anchor.cy});
        ann["b"] = json::array({anchor.cx, anchor.cy});
        ann["center"] = json::array({anchor.cx, anchor.cy});
        ann["radius"] = round6(anchor.r);
        if (reach > anchor.r) ann["rim"] = round6(reach);
        ann["model_radius"] = round6(anchor.r / scale);
        ann["closed"] = true;
        ann["value"] = round6(2.0 * anchor.r / scale);
        ann["count"] = count > 1 ? count : 0;
        ann["count_auto"] = true;
        ann["pos"] = place_leader(anchor.cx, anchor.cy, reach);
        ann["text"] = compose_disp(ann, units);
        clear_of_outline(ann);
        view["annotations"].push_back(ann);
        ++added;

        // Bolt circle: >= 3 equal holes equidistant from a common centre -> a chain pitch
        // circle through the hole centres plus its diameter.
        if (ledger && count >= 3) {
            double px = 0, py = 0;
            for (const Circ& m : g.members) { px += m.cx; py += m.cy; }
            px /= count;
            py /= count;
            const double R = std::hypot(g.members[0].cx - px, g.members[0].cy - py);
            bool equal = R > 1e-3;
            for (const Circ& m : g.members)
                if (std::fabs(std::hypot(m.cx - px, m.cy - py) - R) > 0.002 * R + 1e-4)
                    equal = false;
            char pkey[64];
            std::snprintf(pkey, sizeof(pkey), "pcd|%.4f", 2.0 * R / scale);
            if (equal && ledger->diameters.insert(pkey).second) {
                json pc = new_ann(view, "note", "pitch_circle");
                pc["center"] = json::array({px, py});
                pc["a"] = json::array({px, py});
                pc["radius"] = round6(R);
                pc["value"] = 0.0;
                pc["text"] = "";
                view["annotations"].push_back(pc);
                if (centre_idx(px, py) < 0) centres.push_back({px, py, R, {}});
                const int pci = centre_idx(px, py);
                json pd = new_ann(view, "note", "diameter_dim");
                pd["auto_leader"] = true;
                pd["a"] = json::array({px + R, py});
                pd["b"] = json::array({px, py});
                pd["center"] = json::array({px, py});
                pd["radius"] = round6(R);
                if (centres[pci].rmax > R) pd["rim"] = round6(centres[pci].rmax);
                pd["model_radius"] = round6(R / scale);
                pd["closed"] = true;
                pd["value"] = round6(2.0 * R / scale);
                pd["count"] = 0;
                pd["pos"] = place_leader(px, py, std::max(R, centres[pci].rmax));
                pd["text"] = compose_disp(pd, units);
                clear_of_outline(pd);
                view["annotations"].push_back(pd);
                ++added;
            }
        }
    }

    // Centre lines on cylinder axes lying in the view plane (holes and bosses seen side-on).
    if (axes && framed && orient != "iso") {
        struct Line { double nx, ny, off, t0, t1; };
        std::vector<Line> lines;
        auto same_line = [](const Line& A, const Line& B) {
            return std::fabs(A.nx - B.nx) < 1e-6 && std::fabs(A.ny - B.ny) < 1e-6 &&
                   std::fabs(A.off - B.off) < 0.05 && B.t0 <= A.t1 + 0.5 && B.t1 >= A.t0 - 0.5;
        };
        for (const AxisSeg& a : *axes) {
            const Vec3 dir = v_norm({a.p1[0] - a.p0[0], a.p1[1] - a.p0[1], a.p1[2] - a.p0[2]});
            if (std::fabs(v_dot(dir, d)) > 1e-6) continue;  // not side-on in this view
            if (a.r * scale < 0.4) continue;
            const double x0 = v_dot(a.p0, sx) * scale + pos[0], y0 = v_dot(a.p0, sy) * scale + pos[1];
            const double x1 = v_dot(a.p1, sx) * scale + pos[0], y1 = v_dot(a.p1, sy) * scale + pos[1];
            double ux = x1 - x0, uy = y1 - y0;
            const double l = std::hypot(ux, uy);
            if (l < 1.0) continue;
            ux /= l;
            uy /= l;
            if (ux < -1e-9 || (std::fabs(ux) <= 1e-9 && uy < 0)) { ux = -ux; uy = -uy; }
            const double nx = -uy, ny = ux;
            double t0 = x0 * ux + y0 * uy, t1 = x1 * ux + y1 * uy;
            if (t0 > t1) std::swap(t0, t1);
            Line cand{nx, ny, x0 * nx + y0 * ny, t0, t1};
            bool merged = false;
            for (Line& L : lines)
                if (same_line(L, cand)) {
                    L.t0 = std::min(L.t0, cand.t0);
                    L.t1 = std::max(L.t1, cand.t1);
                    merged = true;
                    break;
                }
            if (!merged) lines.push_back(cand);
        }
        // Intervals widened by later segments may now overlap — merge to a fixed point.
        for (size_t i = 0; i < lines.size(); ++i)
            for (size_t j = i + 1; j < lines.size();) {
                if (same_line(lines[i], lines[j])) {
                    lines[i].t0 = std::min(lines[i].t0, lines[j].t0);
                    lines[i].t1 = std::max(lines[i].t1, lines[j].t1);
                    lines.erase(lines.begin() + (long)j);
                    j = i + 1;
                } else {
                    ++j;
                }
            }
        std::sort(lines.begin(), lines.end(),
                  [](const Line& a, const Line& b) { return a.t1 - a.t0 > b.t1 - b.t0; });
        if (lines.size() > 40) lines.resize(40);
        for (const Line& L : lines) {
            const double ux = L.ny, uy = -L.nx;
            const double bx = L.nx * L.off, by = L.ny * L.off;
            json ann = new_ann(view, "note", "center_line");
            ann["a"] = json::array({bx + ux * L.t0, by + uy * L.t0});
            ann["b"] = json::array({bx + ux * L.t1, by + uy * L.t1});
            ann["pos"] = json::array({bx + ux * (L.t0 + L.t1) * 0.5, by + uy * (L.t0 + L.t1) * 0.5});
            ann["value"] = 0.0;
            ann["text"] = "";
            view["annotations"].push_back(ann);
        }
    }
    return added;
}
}  // namespace

json drawing_model_items(const std::string& doc_id, const std::string& view_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json* view = find_view(s.doc, view_id);
    if (!view)
        throw OpError("invalid_op", "no view '" + view_id + "'", {{"reason", "unknown view"}});
    std::string units = doc_units(s.doc);
    auto shapes = source_shapes(s);
    json geom = project_one(s, *view, shapes);
    const int added = add_model_items(*view, geom, units, nullptr, nullptr);
    for (json& ann : (*view)["annotations"])
        if (ann.is_object() && ann.value("auto", false) && !ann.contains("model_anchors"))
            attach_drawing_anchors(s, shapes, geom, ann);
    s.revision += 1;
    json out = drawing_get_locked_unsafe(doc_id);
    out["added"] = added;
    out["view_id"] = view_id;
    return out;
}

namespace {
// ----------------------------------------------------------- professional auto layout
// Standard-view lattice (col, row; row 0 at the top). Third-angle (ASME): top above front,
// right to its right. First-angle (ISO E): top below front, right view to its left.
bool standard_slot(const std::string& orient, bool first_angle, int& col, int& row) {
    struct S { const char* name; int col, row; };
    static const S third[] = {{"front", 1, 1}, {"top", 1, 0}, {"bottom", 1, 2},
                              {"left", 0, 1},  {"right", 2, 1}, {"back", 3, 1}};
    static const S first[] = {{"front", 1, 1}, {"top", 1, 2}, {"bottom", 1, 0},
                              {"left", 2, 1},  {"right", 0, 1}, {"back", 3, 1}};
    for (const S& s : first_angle ? first : third)
        if (orient == s.name) { col = s.col; row = s.row; return true; }
    return false;
}

bool is_first_angle(const std::string& projection) {
    std::string p;
    for (char c : projection) p.push_back((char)std::tolower((unsigned char)c));
    return p.find("first") != std::string::npos || p.find("1st") != std::string::npos;
}

// Re-lay every view of one sheet: ONE standard scale for the whole sheet (largest that fits the
// drawing area left free by the title block and tables), views on the projection lattice with
// shared centre lines (top/front share x, front/right share y), derived views (sections,
// details) in a column of their own, everything centred in the free area with room for the
// dimensions between views. Annotations and derived cuts move with their views. Returns the
// chosen {scale, projection}. Caller holds the lock.
json arrange_sheet_locked(DrawingSession& s, const std::string& doc_id, const std::string& sheet_id,
                          const std::string& projection_in, double fixed_scale) {
    json& sheet = find_sheet(s.doc, sheet_id);
    const std::string sid = sheet.value("id", std::string());
    json tb = sheet.contains("title_block") && sheet["title_block"].is_object()
                  ? sheet["title_block"] : json::object();
    std::string projection = projection_in;
    if (projection.empty()) projection = tb.value("projection", std::string("third"));
    const bool first_angle = is_first_angle(projection);
    projection = first_angle ? "first" : "third";

    const json full = drawing_get_locked_unsafe(doc_id);
    std::map<std::string, const json*> geom_by_id;
    for (const json& sh : items(full, "sheets"))
        if (sh.value("id", std::string()) == sid)
            for (const json& g : items(sh, "views"))
                geom_by_id[g.value("view_id", std::string())] = &g;

    struct Item {
        std::string vid;
        std::string type;
        std::string parent;
        double old_scale = 1.0, ratio = 1.0;
        std::array<double, 2> old_pos{};
        std::array<double, 4> mb{};  // bbox about the view origin at scale 1
        bool has_bb = false;
        int col = 0, row = 0;
        bool placed = false;
    };
    std::vector<Item> items;
    std::map<std::string, double> scale_of;
    for (json& v : sheet["views"]) {
        Item it;
        it.vid = v.value("id", std::string());
        it.type = v.value("type", std::string());
        it.parent = v.value("parent", std::string());
        it.old_scale = v.value("scale", 1.0);
        if (!(it.old_scale > 0.0)) it.old_scale = 1.0;
        it.old_pos = get_pos(v.value("position", json::array({0.0, 0.0})));
        scale_of[it.vid] = it.old_scale;
        auto g = geom_by_id.find(it.vid);
        std::array<double, 4> bb{};
        if (g != geom_by_id.end() && bbox4(*g->second, bb)) {
            it.has_bb = true;
            it.mb = {(bb[0] - it.old_pos[0]) / it.old_scale, (bb[1] - it.old_pos[1]) / it.old_scale,
                     (bb[2] - it.old_pos[0]) / it.old_scale, (bb[3] - it.old_pos[1]) / it.old_scale};
        }
        items.push_back(it);
    }
    if (items.empty())
        return json{{"scale", fixed_scale > 0.0 ? fixed_scale : 1.0}, {"projection", projection}};
    for (Item& it : items) {
        if ((it.type == "section" || it.type == "detail") && scale_of.count(it.parent))
            it.ratio = it.old_scale / scale_of[it.parent];
    }

    // Lattice slots: standard orthographic views first, then the pictorial view in the
    // top-right corner, then derived views in their own column beside their parent's row.
    std::set<std::pair<int, int>> used;
    for (Item& it : items) {
        if (it.type != "base" && it.type != "projected") continue;
        const json* v = find_view_c(s.doc, it.vid);
        int c = 0, r = 0;
        if (!v || !standard_slot(v->value("orientation", std::string()), first_angle, c, r)) continue;
        while (used.count({c, r})) ++c;
        it.col = c; it.row = r; it.placed = true;
        used.insert({c, r});
    }
    int max_col = -1, min_row = 99;
    for (auto& u : used) { max_col = std::max(max_col, u.first); min_row = std::min(min_row, u.second); }
    if (used.empty()) { max_col = 0; min_row = 0; }
    for (Item& it : items) {
        if (it.placed || (it.type == "section" || it.type == "detail")) continue;
        int c = std::max(max_col, 1), r = min_row;
        if (!used.count({max_col + 1, r}) && used.count({c, r})) c = max_col + 1;
        while (used.count({c, r})) ++c;
        it.col = c; it.row = r; it.placed = true;
        used.insert({c, r});
    }
    for (auto& u : used) max_col = std::max(max_col, u.first);
    for (Item& it : items) {
        if (it.placed) continue;
        int r = 1;
        for (const Item& p : items)
            if (p.vid == it.parent && p.placed) r = p.row;
        int c = max_col + 1;
        while (used.count({c, r})) ++r;
        it.col = c; it.row = r; it.placed = true;
        used.insert({c, r});
    }

    // Free drawing area: the frame minus the title-block band and any placed tables.
    const std::array<double, 2> paper = sheet_dims(sheet.value("size", std::string("A3")));
    const auto inner = sheet_frame_inner(paper[0], paper[1]);
    const auto tbr = sheet_title_block_rect(paper[0], paper[1]);
    double ax0 = inner[0] + 4.0, ax1 = inner[2] - 4.0;
    double ay0 = tbr[3] + 4.0, ay1 = inner[3] - 4.0;
    for (const json& stored : sheet.value("tables", json::array())) {
        const json table = resolved_table(s, stored);
        const std::array<double, 2> anc = get_pos(table.value("anchor", json::array({25.0, 282.0})));
        double tw = 0.0;
        for (const json& c : table.value("columns", json::array()))
            tw += std::max(8.0, c.value("width", 30.0));
        const double th = table.value("row_height", 6.0) *
                          ((table_shows_column_header(table) ? 1 : 0) +
                           (table.value("title", std::string()).empty() ? 0 : 1) +
                           (double)table.value("rows", json::array()).size());
        const bool overlaps_y = anc[1] - th < ay1 && anc[1] > ay0;
        if (!overlaps_y) continue;
        if (anc[0] > (ax0 + ax1) * 0.5) ax1 = std::min(ax1, anc[0] - 5.0);
        else ax0 = std::max(ax0, anc[0] + tw + 5.0);
    }
    const double gap = 26.0;  // room for dimensions + captions between views
    const double pad_l = 22.0, pad_r = 6.0, pad_b = 20.0, pad_t = 6.0;

    // One lattice solve. With `float_pictorial` the iso view does not size the lattice; it is
    // placed afterwards in the largest free corner (the top-right cell in third angle), at the
    // sheet scale or one standard step smaller — so a tall pictorial never shrinks the views
    // that carry the dimensions.
    struct Solved {
        double scale = 1.0;
        std::map<int, int> col_ix, row_ix;
        std::vector<double> col_c, row_c;
        std::map<std::string, std::array<double, 3>> floating;  // vid -> {cx, cy, scale}
        bool ok = true;
    };
    auto solve = [&](bool float_pictorial) -> Solved {
        Solved r;
        auto floats = [&](const Item& it) { return float_pictorial && it.type == "iso"; };
        std::set<std::pair<int, int>> occ;
        for (const Item& it : items)
            if (!floats(it)) occ.insert({it.col, it.row});
        if (occ.empty()) {
            r.ok = false;
            return r;
        }
        for (auto& u : occ) { r.col_ix[u.first] = 0; r.row_ix[u.second] = 0; }
        { int i = 0; for (auto& c : r.col_ix) c.second = i++; }
        { int i = 0; for (auto& rr : r.row_ix) rr.second = i++; }
        std::vector<double> colm(r.col_ix.size(), 0.0), rowm(r.row_ix.size(), 0.0);
        for (const Item& it : items) {
            if (!it.has_bb || floats(it)) continue;
            const int ci = r.col_ix[it.col], ri = r.row_ix[it.row];
            colm[ci] = std::max(colm[ci], (it.mb[2] - it.mb[0]) * it.ratio);
            rowm[ri] = std::max(rowm[ri], (it.mb[3] - it.mb[1]) * it.ratio);
        }
        double sum_w = 0, sum_h = 0;
        for (double w : colm) sum_w += w;
        for (double h : rowm) sum_h += h;
        const double fixed_w = pad_l + pad_r + gap * (double)(colm.size() - 1);
        const double fixed_h = pad_b + pad_t + gap * (double)(rowm.size() - 1);
        double sc = fixed_scale;
        if (!(sc > 0.0)) {
            double fit = 1e30;
            if (sum_w > 1e-9) fit = std::min(fit, (ax1 - ax0 - fixed_w) / sum_w);
            if (sum_h > 1e-9) fit = std::min(fit, (ay1 - ay0 - fixed_h) / sum_h);
            sc = fit < 1e29 && fit > 0.0 ? snap_scale_down(fit)
                                         : (fit >= 1e29 ? 1.0 : standard_scales().back());
        }
        r.scale = sc;
        // Cell centres: columns left to right, rows top to bottom, arrangement centred.
        const double used_w = sum_w * sc + fixed_w - pad_l - pad_r;
        const double used_h = sum_h * sc + fixed_h - pad_b - pad_t;
        double x = ax0 + pad_l + std::max(0.0, (ax1 - ax0 - pad_l - pad_r - used_w) * 0.5);
        std::vector<double> col_l(colm.size()), row_t(rowm.size());
        r.col_c.resize(colm.size());
        r.row_c.resize(rowm.size());
        for (size_t i = 0; i < colm.size(); ++i) {
            col_l[i] = x;
            r.col_c[i] = x + colm[i] * sc * 0.5;
            x += colm[i] * sc + gap;
        }
        double y = ay1 - pad_t - std::max(0.0, (ay1 - ay0 - pad_t - pad_b - used_h) * 0.5);
        for (size_t i = 0; i < rowm.size(); ++i) {
            row_t[i] = y;
            r.row_c[i] = y - rowm[i] * sc * 0.5;
            y -= rowm[i] * sc + gap;
        }
        if (!float_pictorial) return r;
        // Free corner beside the top row: right of its last occupied cell, above row 2.
        const int top_row = r.row_ix.begin()->first;
        int last_col = -1;
        for (auto& u : occ)
            if (u.second == top_row) last_col = std::max(last_col, r.col_ix[u.first]);
        const double fx0 = last_col + 1 < (int)colm.size()
                               ? col_l[last_col + 1]
                               : col_l[last_col] + colm[last_col] * sc + gap;
        const double fy0 = rowm.size() > 1 ? row_t[1] + gap * 0.5 : ay0 + pad_b;
        const double fx1 = ax1 - pad_r, fy1 = ay1 - pad_t;
        for (const Item& it : items) {
            if (!floats(it)) continue;
            if (!it.has_bb) continue;
            const double w = it.mb[2] - it.mb[0], h = it.mb[3] - it.mb[1];
            double isc = sc;
            if (w * isc > fx1 - fx0 || h * isc > fy1 - fy0)
                isc = snap_scale_down(std::min((fx1 - fx0) / std::max(w, 1e-9),
                                               (fy1 - fy0) / std::max(h, 1e-9)));
            if (isc < sc * 0.45 || fx1 - fx0 < 15.0 || fy1 - fy0 < 15.0) {
                r.ok = false;
                return r;
            }
            r.floating[it.vid] = {(fx0 + fx1) * 0.5, (fy0 + fy1) * 0.5, isc};
        }
        return r;
    };
    Solved sol = solve(true);
    if (!sol.ok) sol = solve(false);
    const double scale = sol.scale;

    // Compute every target first (detail ratios read the parents' old scales), then apply.
    struct Target { std::string vid; double scale; std::array<double, 2> pos; bool move; };
    std::vector<Target> targets;
    for (const Item& it : items) {
        double ns = scale * it.ratio;
        double cx = 0, cy = 0;
        auto fl = sol.floating.find(it.vid);
        if (fl != sol.floating.end()) {
            ns = fl->second[2];
            cx = fl->second[0];
            cy = fl->second[1];
        } else if (it.has_bb) {
            cx = sol.col_c[sol.col_ix[it.col]];
            cy = sol.row_c[sol.row_ix[it.row]];
        }
        Target t{it.vid, ns, it.old_pos, false};
        if (it.has_bb) {
            const double mcx = (it.mb[0] + it.mb[2]) * 0.5, mcy = (it.mb[1] + it.mb[3]) * 0.5;
            t.pos = {cx - mcx * ns, cy - mcy * ns};
            t.move = true;
        }
        targets.push_back(t);
        // A pictorial drawn at its own scale says so under the view.
        if (json* v = find_view(s.doc, it.vid); v && it.type == "iso") {
            if (std::fabs(ns - scale) > 1e-12) (*v)["caption"] = "SCALE " + scale_text(ns);
            else v->erase("caption");
        }
    }
    for (const Target& t : targets) {
        json* v = find_view(s.doc, t.vid);
        if (!v) continue;
        apply_view_transform(s, t.vid, v, json(t.scale),
                             t.move ? json::array({t.pos[0], t.pos[1]}) : json(nullptr),
                             json(nullptr), json(nullptr));
    }
    json& sheet_after = find_sheet(s.doc, sid);
    if (!sheet_after.contains("title_block") || !sheet_after["title_block"].is_object())
        sheet_after["title_block"] = json::object();
    sheet_after["title_block"]["scale"] = scale_text(scale);
    sheet_after["title_block"]["projection"] = projection;
    s.revision += 1;
    return json{{"scale", scale}, {"scale_text", scale_text(scale)}, {"projection", projection}};
}

// Sheet-level auto-dimensioning: each model extent and each diameter group once, round
// outlines by their ⌀, centre marks / bolt circles / axis centre lines. Assemblies get the
// overall envelope only (their parts are identified by balloons + the BOM).
int auto_dimension_locked(DrawingSession& s, const std::string& doc_id, const std::string& sheet_id,
                          bool assembly) {
    json& sheet = find_sheet(s.doc, sheet_id);
    const std::string sid = sheet.value("id", std::string());
    const json full = drawing_get_locked_unsafe(doc_id);
    std::map<std::string, const json*> geom_by_id;
    for (const json& sh : items(full, "sheets"))
        if (sh.value("id", std::string()) == sid)
            for (const json& g : items(sh, "views"))
                geom_by_id[g.value("view_id", std::string())] = &g;
    const auto shapes = source_shapes(s);
    std::vector<AxisSeg> axes;
    if (!assembly) axes = cylinder_axes(shapes);
    const std::string units = doc_units(s.doc);
    static const char* kPriority[] = {"front", "top", "right", "left", "bottom", "back"};
    DimLedger ledger;
    int added = 0;
    json& sheet_ref = find_sheet(s.doc, sid);
    // Pre-pass: a round outline in ANY view claims its axes for the ⌀ before any view gets a
    // linear overall dimension along them.
    if (!assembly)
        for (json& v : sheet_ref["views"]) {
            const std::string type = v.value("type", std::string());
            if (type != "base" && type != "projected") continue;
            auto g = geom_by_id.find(v.value("id", std::string()));
            if (g == geom_by_id.end()) continue;
            Vec3 d, sx, sy;
            try { orient_frame(v.value("orientation", std::string()), d, sx, sy); }
            catch (const OpError&) { continue; }
            const auto r = round_outline(*g->second);
            if (r[0]) ledger.axes[dominant_axis(sx)] = true;
            if (r[1]) ledger.axes[dominant_axis(sy)] = true;
        }
    for (const char* orient : kPriority)
        for (json& v : sheet_ref["views"]) {
            const std::string type = v.value("type", std::string());
            if ((type != "base" && type != "projected") ||
                v.value("orientation", std::string()) != orient)
                continue;
            auto g = geom_by_id.find(v.value("id", std::string()));
            if (g == geom_by_id.end()) continue;
            std::vector<json> cuts;
            for (const json& sec : sheet_ref["views"])
                if (sec.value("type", std::string()) == "section" &&
                    sec.value("parent", std::string()) == v.value("id", std::string()) &&
                    sec.contains("cut_line"))
                    cuts.push_back(sec["cut_line"]);
            added += add_model_items(v, *g->second, units, &ledger, assembly ? nullptr : &axes,
                                     assembly, cuts);
            for (json& ann : v["annotations"])
                if (ann.is_object() && ann.value("auto", false) && !ann.contains("model_anchors"))
                    attach_drawing_anchors(s, shapes, *g->second, ann);
        }
    s.revision += 1;
    return added;
}

// Fills in the title block of a sheet. Caller holds the lock.
json set_titleblock_locked(DrawingSession& s, const std::string& sheet_id, const json& fields) {
    json& sheet = find_sheet(s.doc, sheet_id);
    json tb = sheet.contains("title_block") && sheet["title_block"].is_object()
                  ? sheet["title_block"]
                  : json::object();
    if (fields.is_object())
        for (auto it = fields.begin(); it != fields.end(); ++it)
            if (it->is_string() || it->is_number() || it->is_boolean()) tb[it.key()] = it.value();
    sheet["title_block"] = tb;
    s.revision += 1;
    return json{{"sheet_id", sheet.value("id", json(nullptr))}, {"title_block", tb}};
}

// Changes the paper of a sheet. Caller holds the lock.
json set_sheet_locked(DrawingSession& s, const std::string& sheet_id, const std::string& size) {
    json& sheet = find_sheet(s.doc, sheet_id);
    const std::string paper = canon_sheet_size(size);
    if (sheet_dims(paper)[0] <= 0.0)
        throw OpError("invalid_op", "unknown sheet size '" + size + "'", {{"reason", "bad size"}});
    sheet["size"] = paper;
    s.revision += 1;
    return json{{"sheet_id", sheet.value("id", json(nullptr))}, {"size", paper}};
}
}  // namespace

json drawing_arrange(const std::string& doc_id, const std::string& sheet_id,
                     const std::string& projection, const nlohmann::json& scale) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    if (scale.is_number() && !(scale.get<double>() > 0.0 && std::isfinite(scale.get<double>())))
        throw OpError("invalid_op", "scale must be positive", {{"reason", "bad scale"}});
    json r = arrange_sheet_locked(s, doc_id, sheet_id, projection,
                                  scale.is_number() ? scale.get<double>() : 0.0);
    r["doc_id"] = doc_id;
    r["drawing"] = drawing_get_locked_unsafe(doc_id);
    return r;
}

json drawing_set_titleblock(const std::string& doc_id, const std::string& sheet_id,
                            const json& fields) {
    DrawingLock lk;
    json r = set_titleblock_locked(require_session(doc_id), sheet_id, fields);
    r["doc_id"] = doc_id;
    r["drawing"] = drawing_get_locked_unsafe(doc_id);
    return r;
}

json drawing_set_sheet(const std::string& doc_id, const std::string& sheet_id,
                       const std::string& size) {
    DrawingLock lk;
    json r = set_sheet_locked(require_session(doc_id), sheet_id, size);
    r["doc_id"] = doc_id;
    r["drawing"] = drawing_get_locked_unsafe(doc_id);
    return r;
}
json drawing_add_table(const std::string& doc_id, const std::string& sheet_id,
                       const std::string& kind, const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    if (kind != "bom" && kind != "revision" && kind != "holes" &&
        kind != "notes" && kind != "cutlist")
        throw OpError("invalid_op",
                      "table kind '" + kind +
                          "' must be bom|revision|holes|notes|cutlist",
                      {{"reason", "bad table kind"}, {"kind", kind}});
    const json& cfg = spec.is_object() ? spec : json::object();
    const std::array<double, 2> mm = sheet_dims(sheet.value("size", std::string("A3")));
    json anchor = cfg.contains("anchor") ? cfg["anchor"] :
                  cfg.contains("position") ? cfg["position"] :
                  json::array({sheet_frame_inner(mm[0], mm[1])[0] + 5.0,
                               sheet_frame_inner(mm[0], mm[1])[3] - 5.0});
    if (!is_xy(anchor))
        throw OpError("invalid_op", "table position must be [x,y] sheet mm",
                      {{"reason", "bad position"}});
    static const std::map<std::string, std::string> titles = {
        {"bom", "BILL OF MATERIALS"}, {"revision", "REVISION HISTORY"},
        {"holes", "HOLE TABLE"}, {"notes", "GENERAL NOTES"},
        {"cutlist", "WELD CUT LIST"}};
    json table = {{"id", next_table_id(s.doc)}, {"kind", kind},
                  {"title", cfg.value("title", titles.at(kind))},
                  {"anchor", json::array({anchor[0].get<double>(), anchor[1].get<double>()})},
                  {"columns", cfg.contains("columns") ? cfg["columns"]
                                                       : default_table_columns(kind)},
                  {"rows", cfg.contains("rows") && cfg["rows"].is_array()
                               ? cfg["rows"] : json::array()},
                  {"row_height", cfg.value("row_height", 6.0)}};
    if (!sheet.contains("tables") || !sheet["tables"].is_array())
        sheet["tables"] = json::array();
    sheet["tables"].push_back(table);
    ++s.revision;
    json resolved = resolved_table(s, table);
    resolved["draw"] = compile_table_draw(resolved);
    return json{{"doc_id", doc_id}, {"sheet_id", sheet.value("id", json(nullptr))},
                {"table_id", table["id"]}, {"table", resolved},
                {"revision", s.revision}};
}


namespace {
// The stored table with this id on any sheet, and that sheet's id; nullptr when none.
json* find_table(json& doc, const std::string& table_id, std::string* sheet_id) {
    if (!doc.contains("sheets") || !doc["sheets"].is_array()) return nullptr;
    for (json& sh : doc["sheets"]) {
        if (!sh.contains("tables") || !sh["tables"].is_array()) continue;
        for (json& table : sh["tables"])
            if (table.value("id", std::string()) == table_id) {
                if (sheet_id) *sheet_id = sh.value("id", std::string());
                return &table;
            }
    }
    return nullptr;
}

[[noreturn]] void throw_unknown_table(const std::string& table_id) {
    throw OpError("invalid_op", "no table '" + table_id + "' in this drawing",
                  {{"reason", "unknown table"}, {"table_id", table_id}});
}
}  // namespace

json drawing_remove_table(const std::string& doc_id, const std::string& table_id) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    std::string sheet_id;
    if (!find_table(s.doc, table_id, &sheet_id)) throw_unknown_table(table_id);
    json& sheet = find_sheet(s.doc, sheet_id);
    json kept = json::array();
    for (const json& table : sheet["tables"])
        if (table.value("id", std::string()) != table_id) kept.push_back(table);
    sheet["tables"] = kept;
    ++s.revision;
    return json{{"doc_id", doc_id}, {"sheet_id", sheet_id}, {"table_id", table_id},
                {"removed", true}, {"revision", s.revision}};
}

json drawing_set_table(const std::string& doc_id, const std::string& table_id,
                       const json& spec) {
    DrawingLock lk;
    DrawingSession& s = require_session(doc_id);
    std::string sheet_id;
    json* stored = find_table(s.doc, table_id, &sheet_id);
    if (!stored) throw_unknown_table(table_id);
    const json& cfg = spec.is_object() ? spec : json::object();
    json next = *stored;
    const json* anchor = cfg.contains("anchor") ? &cfg["anchor"]
                         : cfg.contains("position") ? &cfg["position"] : nullptr;
    if (anchor) {
        if (!is_xy(*anchor))
            throw OpError("invalid_op", "table position must be [x,y] sheet mm",
                          {{"reason", "bad position"}});
        next["anchor"] = json::array({(*anchor)[0].get<double>(), (*anchor)[1].get<double>()});
    }
    if (cfg.contains("title")) {
        if (!cfg["title"].is_string())
            throw OpError("invalid_op", "table title must be a string",
                          {{"reason", "bad title"}});
        next["title"] = cfg["title"];
    }
    if (cfg.contains("rows")) {
        if (!cfg["rows"].is_array())
            throw OpError("invalid_op", "table rows must be a list", {{"reason", "bad rows"}});
        next["rows"] = cfg["rows"];
    }
    if (cfg.contains("columns")) {
        if (!cfg["columns"].is_array())
            throw OpError("invalid_op", "table columns must be a list",
                          {{"reason", "bad columns"}});
        next["columns"] = cfg["columns"];
    }
    if (cfg.contains("row_height")) {
        if (!cfg["row_height"].is_number() || !(cfg["row_height"].get<double>() > 0.0))
            throw OpError("invalid_op", "table row_height must be a positive number",
                          {{"reason", "bad row_height"}});
        next["row_height"] = cfg["row_height"];
    }
    *stored = next;
    ++s.revision;
    json resolved = resolved_table(s, next);
    resolved["draw"] = compile_table_draw(resolved);
    return json{{"doc_id", doc_id}, {"sheet_id", sheet_id}, {"table_id", table_id},
                {"table", resolved}, {"revision", s.revision}};
}

json drawing_make(const std::string& source_doc_id, const json& spec) {
    // Orchestrates the public single-step RPCs (each takes g_mtx itself) — so we must NOT hold
    // the lock here. This is the copilot's high-level entry: one compact spec -> a full drawing.
    const json& s = spec.is_object() ? spec : json::object();
    const AssemblyCheckedOnce one_source_check;
    std::string name = s.value("name", std::string());
    json created = drawing_new(json::object(), json::object(), name, source_doc_id);
    std::string doc_id = created.value("doc_id", std::string());
    if (doc_id.empty())
        throw OpError("invalid_op", "drawing_make: could not create drawing",
                      {{"reason", "no doc_id"}});
    DrawingOnFailure drawing_cleanup(doc_id);
    json warnings = json::array();
    int sections_added = 0;
    int auto_dimensions_added = 0;

    if (s.contains("sheet") && s["sheet"].is_string())
        try {
            DrawingLock lk;
            set_sheet_locked(require_session(doc_id), "s1", s["sheet"].get<std::string>());
        } catch (const OpError&) { /* bad size -> keep default A3 */ }
    const std::string projection =
        is_first_angle(s.value("projection", std::string("third"))) ? "first" : "third";

    std::vector<std::string> views;
    if (s.contains("views") && s["views"].is_array())
        for (const auto& v : s["views"])
            if (v.is_string()) views.push_back(v.get<std::string>());
    if (views.empty()) views = {"front", "top", "right", "iso"};

    bool assembly = false;
    bool general_arrangement = false;  // many bodies: no hidden lines, envelope dims only
    double provisional = 1.0;          // first projection scale, from the bounding box
    {
        DrawingLock lk;
        DrawingSession& ds = require_session(doc_id);
        assembly = !bom_rows_locked(ds).empty();
        const auto shapes = source_shapes(ds);
        general_arrangement = assembly || shapes.size() > 4;
        // Hidden-line removal is discretised in sheet mm, so projecting a 5 m model at 1:1
        // costs orders of magnitude more than at its real scale. Estimate the layout's scale
        // from the bounding box (front + right across, top + front down) so the first
        // projection is usually already the final one and the layout pass re-uses it.
        Bnd_Box box;
        for (const TopoDS_Shape& sh : shapes)
            if (!sh.IsNull()) BRepBndLib::Add(sh, box);
        if (!box.IsVoid()) {
            double x0, y0, z0, x1, y1, z1;
            box.Get(x0, y0, z0, x1, y1, z1);
            const double dx = x1 - x0, dy = y1 - y0, dz = z1 - z0;
            const std::string size =
                find_sheet(ds.doc, "s1").value("size", std::string("A3"));
            const auto paper = sheet_dims(size);
            const auto inner = sheet_frame_inner(paper[0], paper[1]);
            const auto tbr = sheet_title_block_rect(paper[0], paper[1]);
            const double aw = inner[2] - inner[0] - 8.0 - 28.0 - 26.0;
            const double ah = inner[3] - tbr[3] - 8.0 - 26.0 - 26.0;
            const double sw = dx + std::max(dy, 0.9 * (dx + dy) * 0.7071);
            const double sh = dy + dz;
            if (sw > 1e-9 && sh > 1e-9 && aw > 0.0 && ah > 0.0)
                provisional = snap_scale_down(std::min(aw / sw, ah / sh));
        }
    }
    if (s.contains("scale") && s["scale"].is_number() && s["scale"].get<double>() > 0.0)
        provisional = s["scale"].get<double>();

    // Create every view at the provisional scale (the layout pass picks the real scale and
    // positions). The first orthographic view is the base; the pictorial view carries no
    // hidden lines, and neither do the views of a many-body general arrangement (thousands
    // of dashes of other bodies' edges hide the information instead of adding it).
    static const std::set<std::string> kOrtho = {"front", "top", "right", "bottom", "left", "back"};
    {
        DrawingLock lk;
        DrawingSession& ds = require_session(doc_id);
        const auto shapes = source_shapes(ds);
        std::set<std::string> orientations;
        for (const std::string& vn : views)
            if ((vn == "iso" || kOrtho.count(vn)) &&
                !projection_cached(projection_key(ds, vn, provisional,
                                                  vn != "iso" && !general_arrangement)))
                orientations.insert(vn);
        find_lines(ds, orientations, shapes);
    }
    bool used_base = false;
    for (const std::string& vn : views) {
        const bool iso = vn == "iso";
        if (!iso && !kOrtho.count(vn)) continue;  // unknown view name -> skip (never throw)
        std::string type = iso ? "iso" : (used_base ? "projected" : "base");
        if (!iso) used_base = true;
        try {
            drawing_add_view(doc_id, type, vn, "s1", provisional, json::array({0.0, 0.0}),
                             (iso || general_arrangement) ? json(false) : json(nullptr));
        } catch (const OpError&) { /* skip a view that fails to project */ }
    }
    // Assemblies: the parts list sits on the title block (ISO 7573), so the layout avoids it.
    if (assembly) {
        try {
            const json listed = drawing_bom(doc_id);
            const std::size_t n = listed.value("rows", json::array()).size();
            json probe = drawing_list_sheets(doc_id);
            std::string size = "A3";
            for (const json& sh : probe.value("sheets", json::array()))
                if (sh.value("id", std::string()) == "s1") size = sh.value("size", std::string("A3"));
            const auto paper = sheet_dims(size);
            const auto tbr = sheet_title_block_rect(paper[0], paper[1]);
            // Title row + column header + one row per item, 6 mm each.
            const double top = tbr[3] + 6.0 * (double)(n + 2) + 0.5;
            drawing_add_table(doc_id, "s1", "bom",
                              json{{"anchor", json::array({tbr[0], top})}});
        } catch (const OpError&) {}
    }

    // An explicit numeric spec scale fixes the sheet scale; otherwise the layout fits one.
    const json fixed_scale = s.contains("scale") && s["scale"].is_number() &&
                                     s["scale"].get<double>() > 0.0
                                 ? s["scale"] : json(nullptr);
    auto arrange = [&]() {
        try {
            DrawingLock lk;
            arrange_sheet_locked(require_session(doc_id), doc_id, "s1", projection,
                                 fixed_scale.is_number() ? fixed_scale.get<double>() : 0.0);
        } catch (const OpError&) {}
    };
    arrange();

    // Auto-sections: each spec entry cuts a parent view through its centre along an axis, so an
    // LLM can request a section WITHOUT knowing sheet-mm coordinates. Entry:
    //   {"parent":"front"|<view_id>, "axis":"vertical"|"horizontal", "mode":"full"|"half",
    //    "reverse":bool, "label":"A"}
    if (s.contains("sections") && s["sections"].is_array() && !s["sections"].empty()) {
        json full = drawing_get(doc_id);
        auto find_parent = [&](const std::string& want, json& bbox, std::string& vid) -> bool {
            for (const auto& sh : items(full, "sheets"))
                for (const auto& v : items(sh, "views")) {
                    const std::string t = v.value("type", std::string());
                    if (t != "base" && t != "projected") continue;
                    std::string id = v.value("view_id", v.value("id", std::string()));
                    if (want == id || want == v.value("orientation", std::string())) {
                        const json& bb = v.value("bbox", json(nullptr));
                        if (bb.is_array() && bb.size() == 4 && bb[0].is_number()) {
                            bbox = bb;
                            vid = id;
                            return true;
                        }
                    }
                }
            return false;
        };
        bool any = false;
        for (const auto& sec : s["sections"]) {
            if (!sec.is_object()) { warnings.push_back("section request is not an object"); continue; }
            std::string parent = sec.value("parent", std::string("front"));
            std::string axis = sec.value("axis", std::string("vertical"));
            json bbox;
            std::string vid;
            if (!find_parent(parent, bbox, vid)) {
                warnings.push_back("section parent '" + parent + "' has no projected geometry");
                continue;
            }
            double x0 = bbox[0].get<double>(), y0 = bbox[1].get<double>();
            double x1 = bbox[2].get<double>(), y1 = bbox[3].get<double>();
            double cx = (x0 + x1) / 2.0, cy = (y0 + y1) / 2.0;
            double pad = 0.08 * std::max(x1 - x0, y1 - y0) + 4.0;
            json cut = (axis == "horizontal")
                           ? json::array({json::array({x0 - pad, cy}), json::array({x1 + pad, cy})})
                           : json::array({json::array({cx, y0 - pad}), json::array({cx, y1 + pad})});
            json opts = {{"mode", sec.value("mode", std::string("full"))},
                         {"reverse", sec.value("reverse", false)}};
            try {
                const json created_section = drawing_add_section(
                    doc_id, vid, json(nullptr), cut,
                    sec.contains("label") ? sec["label"] : json(nullptr),
                    json(nullptr), json(nullptr), "s1", json(false), opts);
                const json section_view = created_section.value("view", json::object());
                const json error = section_view.value("error", json());
                if (error.is_string() && !error.get<std::string>().empty()) {
                    drawing_remove_view(doc_id, created_section.value("view_id", std::string()));
                    warnings.push_back("section projection failed: " + error.get<std::string>());
                } else {
                    ++sections_added;
                    any = true;
                }
            } catch (const OpError& error) {
                warnings.push_back(std::string("section failed: ") + error.what());
            }
        }
        if (any) arrange();
    }

    const bool model_items = s.value("model_items", true);
    const bool hole_callouts = s.value("hole_callouts", false);
    if (model_items) {
        DrawingLock lk;
        DrawingSession& ds = require_session(doc_id);
        try {
            auto_dimensions_added = auto_dimension_locked(ds, doc_id, "s1", general_arrangement);
            if (auto_dimensions_added == 0)
                warnings.push_back("auto-dimensioning created no dimensions");
        } catch (const OpError& error) {
            // A failed pass can have already placed annotations on earlier views.
            auto_dimensions_added = 0;
            for (const json& sheet : ds.doc.value("sheets", json::array()))
                for (const json& view : sheet.value("views", json::array()))
                    for (const json& ann : view.value("annotations", json::array()))
                        if (ann.is_object() && ann.value("auto", false)) ++auto_dimensions_added;
            warnings.push_back(std::string("auto-dimensioning failed: ") + error.what());
        }
    }
    if (assembly)
        try { drawing_auto_balloon(doc_id); } catch (const OpError&) {}

    if (hole_callouts && !general_arrangement) {
        // ONE "N× ⌀d" callout per DISTINCT hole diameter on the sheet (D4). D-B1: diameters
        // the sheet-level model items already called out (in ANY view) are never repeated.
        json full = drawing_get(doc_id);
        std::vector<double> done;  // model diameters already called out
        for (const auto& sh : items(full, "sheets"))
            for (const auto& v : items(sh, "views"))
                for (const auto& an : items(v, "annotations")) {
                    const std::string k = an.value("kind", an.value("type", std::string()));
                    if (k == "diameter_dim" || k == "hole_callout")
                        done.push_back(an.value("value", 0.0));
                }
        for (const auto& sh : items(full, "sheets"))
            for (const auto& v : items(sh, "views")) {
                std::string vid = v.value("view_id", v.value("id", std::string()));
                const std::string t = v.value("type", std::string());
                if (vid.empty() || (t != "base" && t != "projected")) continue;
                double vscale = v.value("scale", 1.0);
                if (!(vscale > 0.0)) vscale = 1.0;
                for (const Circ& c : view_circles(v)) {
                    const double dia = 2.0 * c.r / vscale;
                    bool dup = false;
                    for (double dd : done)
                        if (std::fabs(dd - dia) < 1e-3) { dup = true; break; }
                    if (dup) continue;
                    done.push_back(dia);
                    try {
                        drawing_add_callout(doc_id, vid, "hole", json::array({c.cx, c.cy}),
                                            json::object());
                    } catch (const OpError&) {}
                }
            }
    }

    // Title block: the caller's fields over sensible defaults — part name, material from the
    // source, today's date, units, the projection method. SCALE always reflects the layout's
    // real view scale (set by the arrange pass); an explicit caller scale still wins.
    json title = (s.contains("title") && s["title"].is_object()) ? s["title"] : json::object();
    {
        DrawingLock lk;
        DrawingSession& ds = require_session(doc_id);
        const json src = live_source_tree(ds);
        if (!title.contains("title") && src.is_object() && src.contains("name") &&
            src["name"].is_string())
            title["title"] = src["name"];
        if (!title.contains("material") && src.is_object() && src.contains("material")) {
            const json& m = src["material"];
            std::string mat = m.is_string() ? m.get<std::string>()
                              : m.is_object() ? m.value("name", m.value("key", std::string()))
                                              : std::string();
            if (!mat.empty()) title["material"] = mat;
        }
    }
    if (!title.contains("date")) {
        std::time_t now = std::time(nullptr);
        std::tm tmv{};
#ifdef _WIN32
        gmtime_s(&tmv, &now);
#else
        gmtime_r(&now, &tmv);
#endif
        char buf[16];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tmv);
        title["date"] = buf;
    }
    title["projection"] = projection;
    if (title.contains("scale") && !(title["scale"].is_string() &&
                                     !title["scale"].get<std::string>().empty()))
        title.erase("scale");
    try {
        DrawingLock lk;
        set_titleblock_locked(require_session(doc_id), "s1", title);
    } catch (const OpError&) {}

    json response = {{"doc_id", doc_id},
                     {"auto_dimensions_added", auto_dimensions_added},
                     {"sections_added", sections_added}, {"warnings", warnings}};
    response["drawing"] = drawing_get(doc_id);
    drawing_cleanup.release();
    return response;
}

bool drawing_close(const std::string& doc_id) {
    std::string owned_source;
    {
        DrawingLock lk;
        auto it = g_drawings.find(doc_id);
        if (it == g_drawings.end()) return false;
        if (it->second.owns_source) owned_source = it->second.source_ref_id;
        // An open source keeps its projections for its other drawings, and forgets them itself.
        const bool source_open = !it->second.source_ref_id.empty() && !it->second.source_missing;
        const std::string state = it->second.shapes_key;
        g_drawings.erase(it);
        if (!source_open && !state.empty() &&
            std::none_of(g_drawings.begin(), g_drawings.end(),
                         [&](const auto& d) { return d.second.shapes_key == state; }))
            forget_projections(state + "|");
        doc_dep_unregister(doc_id, "drawing");
    }
    if (!owned_source.empty()) {
        try {
            (void)doc_close(owned_source);
        } catch (const std::exception&) {
            // The drawing is already closed; a busy source remains a normal live session.
        }
    }
    return true;
}

json drawing_list() {
    DrawingLock lk;
    json out = json::array();
    for (const auto& [id, s] : g_drawings) {
        const json& sheets = s.doc.value("sheets", json::array());
        out.push_back(json{
            {"doc_id", id},
            {"name", s.doc.value("name", std::string("Drawing"))},
            {"source_doc_id", s.source_ref_id},
            {"source_state", s.source_state},
            {"standalone_path", s.standalone_path},
            {"sheet_count", sheets.is_array() ? sheets.size() : 0},
            {"revision", s.revision},
            {"dirty", s.revision != s.saved_revision ||
                          s.source_revision != s.saved_source_revision}});
    }
    return json{{"drawings", out}};
}

// ----------------------------------------------------------------- crash recovery
// Drop an orphaned g_mtx lock left held by THIS thread after a Windows structured
// exception (access violation) unwound past a DrawingLock without running its C++
// destructor under /EHsc. Mirrors force_release_doc_lock in core/doc/session.cpp —
// same pattern, same safety contract, same idempotency guarantee.
// Called from the libchudware C dispatch boundary's __except filter alongside
// force_release_doc_lock so ANY hardware fault releases ALL orphaned registry locks.
bool force_release_drawing_lock() {
    if (!g_mtx_held.load(std::memory_order_acquire)) return false;
    if (g_mtx_owner != std::this_thread::get_id()) return false;
    g_mtx_held.store(false, std::memory_order_release);
    g_mtx.unlock();
    return true;
}

}  // namespace chudware::doc
