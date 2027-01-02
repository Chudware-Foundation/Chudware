// Document model implementation — see document.h for the design rationale (the
// simplified id-ref model vs. Python selectors, and the never-raise contract).
//
// The rebuild is a single linear pass over the feature list. Each feature reads
// its inputs from a results map keyed by feature id, compiles via the geom kernel,
// and stores its own result back under its id. Two result KINDS are tracked:
//   - SKETCH : a std::vector<TopoDS_Face> + the SketchPlane it was solved on
//              (so extrude/revolve can default the prism direction to the plane
//              normal). A sketch is NOT a body — it never tessellates on its own.
//   - SOLID  : a TopoDS_Shape body, the unit booleans/dress/extrude consume & make.
// A `consumed` set records solids that were merged/subtracted/replaced by a later
// feature (boolean inputs, the fillet/chamfer source) — those drop out of the
// surviving-body set, exactly as a SolidWorks feature tree shows only the current
// state of the solid.
//
// Every per-feature compile is wrapped in try/catch so an OCCT throw degrades to an
// error status, never a crash — the compile_document never-raises contract.

#include "doc/geometry_text.h"
#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/picks.h"
#include "doc/scad.h"
#include "doc/selectors.h"
#include "doc/op_error.h"
#include "doc/foreign_shapes.h"
#include "doc/mesh_ahead.h"
#include "doc/past_meshes.h"
#include "doc/stepplus.h"
#include "geom/aicm.h"
#include "geom/booleans.h"
#include "geom/cut_builder.h"
#include "geom/dress.h"
#include "geom/op_history.h"
#include "geom/profile3d.h"
#include "geom/surfacing.h"
#include "geom/tessellate.h"
#include "geom/transform.h"
#include "materials/materials.h"
#include "util/byte_pieces.h"
#include "util/thread_pool.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepGProp.hxx>
#include <BRepTools_History.hxx>
#include <BRep_Tool.hxx>
#include <BinTools_ShapeSet.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GCPnts_TangentialDeflection.hxx>
#include <GProp_GProps.hxx>
#include <Geom_Curve.hxx>
#include <Geom_Surface.hxx>
#include <OSD_Parallel.hxx>
#include <ShapeFix_Solid.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <istream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace document_detail;

namespace {

// Per-solid face/edge owner tables: sid -> (topo_index -> owning feature id).
// Folded into CompileCkpt so incremental rebuilds don't re-diff the whole history.
// Once attributed, a solid's table is immutable. Each subsequent checkpoint
// references it instead of copying every face and edge in the history.
// A plate with 900 holes has 900 of them with up to 3,600 rows: a row is a pointer to the one
// copy of each id, which stays for good.
class TopologyOwners {
public:
    TopologyOwners() = default;
    // The owner of index i + 1 is ids[i].
    explicit TopologyOwners(const std::vector<std::string>& ids) {
        static std::mutex& mutex = *new std::mutex;  // also used while the process exits
        static auto& known = *new std::unordered_set<std::string>;
        owners_.reserve(ids.size());
        std::lock_guard<std::mutex> lock(mutex);
        for (const std::string& id : ids)
            owners_.push_back(!owners_.empty() && *owners_.back() == id ? owners_.back()
                                                                        : &*known.insert(id).first);
    }
    int size() const { return static_cast<int>(owners_.size()); }
    const std::string& operator[](int index) const { return *owners_[static_cast<std::size_t>(index - 1)]; }
    bool operator==(const TopologyOwners& other) const { return owners_ == other.owners_; }
    std::map<int, std::string> by_index() const {
        std::map<int, std::string> out;
        for (int i = 1; i <= size(); ++i) out.emplace_hint(out.end(), i, (*this)[i]);
        return out;
    }

private:
    std::vector<const std::string*> owners_;
};
using OwnerTopoMap = std::map<std::string, std::shared_ptr<const TopologyOwners>>;

// Checkpoints keep sorted, immutable blocks. A new or changed feature
// normally rewrites just one small block. Keep old boundaries so an insert
// near the start does not shift all later blocks, and split full blocks.
template<class T>
struct CheckpointTable {
    using Row = std::pair<std::string, T>;
    using Block = std::vector<std::shared_ptr<const Row>>;
    static constexpr bool keys_only = std::is_same_v<T, std::monostate>;
    static constexpr std::size_t kRows = 32;
    std::vector<std::shared_ptr<const Block>> blocks;

    template<class Range, class Key, class Value>
    void capture(const Range& entries, const CheckpointTable& previous, Key key_of, Value value_of) {
        auto next = entries.begin();
        const auto end = entries.end();
        if (next == end) return;
        blocks.reserve(previous.blocks.size() + 1);
        auto append = [&](std::size_t count, const Block& source) {
            auto row = source.begin();
            const std::string* prior = blocks.empty() ? nullptr : &blocks.back()->back()->first;
            while (count) {
                const std::size_t n = count <= kRows ? count : std::min(kRows, count / 2);
                auto block = std::make_shared<Block>();
                block->reserve(n);
                for (std::size_t i = 0; i < n; ++i, ++next) {
                    const auto& key = key_of(*next);
                    if (prior && *prior >= key)
                        throw std::runtime_error("cache.ckpt: unordered or duplicate table key");
                    const auto& value = value_of(*next);
                    while (row != source.end() && (*row)->first < key) ++row;
                    if (row != source.end() && (*row)->first == key && (*row)->second == value)
                        block->push_back(*row++);
                    else
                        block->push_back(std::make_shared<const Row>(key, value));
                    prior = &block->back()->first;
                }
                blocks.push_back(std::move(block));
                count -= n;
            }
        };
        for (const auto& old : previous.blocks) {
            if (next == end) break;
            auto scan = next;
            auto unchanged = [&] {
                for (const auto& row : *old) {
                    if (scan == end || key_of(*scan) != row->first ||
                        !(value_of(*scan) == row->second))
                        return false;
                    ++scan;
                }
                return true;
            };
            // Append into the last partial block. A full block can stand
            // alone when all new keys follow it.
            const bool last = old == previous.blocks.back();
            if (unchanged() && (!last || scan == end || old->size() == kRows)) {
                blocks.push_back(old);
                next = scan;
            } else {
                if (last) {
                    append(static_cast<std::size_t>(std::distance(next, end)), *old);
                    return;
                }
                std::size_t count = 0;
                for (auto it = next; it != end && key_of(*it) <= old->back()->first; ++it)
                    ++count;
                append(count, *old);
            }
        }
        append(static_cast<std::size_t>(std::distance(next, end)), {});
    }

    template<class Map>
    void capture(const Map& live, const CheckpointTable& previous) {
        if constexpr (keys_only) {
            capture(live, previous, [](const auto& key) -> const auto& { return key; },
                                    [](const auto&) { return std::monostate{}; });
        } else {
            capture(live, previous, [](const auto& e) -> const auto& { return e.first; },
                                    [](const auto& e) -> const auto& { return e.second; });
        }
    }

    template<class Visit>
    void for_each(Visit visit) const {
        for (const auto& block : blocks)
            for (const auto& row : *block) visit(row->first, row->second);
    }

    const T* find(const std::string& id) const {
        auto b = std::lower_bound(blocks.begin(), blocks.end(), id,
            [](const auto& block, const auto& key) { return block->back()->first < key; });
        if (b == blocks.end()) return nullptr;
        auto it = std::lower_bound((*b)->begin(), (*b)->end(), id,
            [](const auto& row, const auto& key) { return row->first < key; });
        return it != (*b)->end() && (*it)->first == id ? &(*it)->second : nullptr;
    }

    auto restore() const {
        std::conditional_t<keys_only, std::set<std::string>, std::map<std::string, T>> out;
        for_each([&](const std::string& key, const T& value) {
            if constexpr (keys_only) out.emplace_hint(out.end(), key);
            else out.emplace_hint(out.end(), key, value);
        });
        return out;
    }
};

using CheckpointSet = CheckpointTable<std::monostate>;

// The same for a list that mostly grows at its end: equal leading blocks are shared.
template<class T>
class CheckpointList {
public:
    void capture(const std::vector<T>& live, const CheckpointList& previous) {
        size_ = live.size();
        blocks_.reserve(size_ / kRows + 1);
        for (std::size_t at = 0; at < size_; at += kRows) {
            const auto first = live.begin() + static_cast<std::ptrdiff_t>(at);
            const auto last = live.begin() + static_cast<std::ptrdiff_t>(std::min(at + kRows, size_));
            const std::size_t b = at / kRows;
            if (b < previous.blocks_.size() && std::equal(first, last, previous.blocks_[b]->begin(),
                                                          previous.blocks_[b]->end()))
                blocks_.push_back(previous.blocks_[b]);
            else
                blocks_.push_back(std::make_shared<const std::vector<T>>(first, last));
        }
    }
    std::size_t size() const { return size_; }
    const T& operator[](std::size_t i) const { return (*blocks_[i / kRows])[i % kRows]; }
    const T& back() const { return blocks_.back()->back(); }
    const auto& blocks() const { return blocks_; }
    std::vector<T> restore() const {
        std::vector<T> out;
        out.reserve(size_);
        for (const auto& block : blocks_) out.insert(out.end(), block->begin(), block->end());
        return out;
    }

private:
    static constexpr std::size_t kRows = 32;
    std::vector<std::shared_ptr<const std::vector<T>>> blocks_;
    std::size_t size_ = 0;
};

// ------------------------------------------------ incremental-rebuild prefix cache
// One checkpoint = the compiler's complete loop-carried state after feature i ran.
// Results and owner maps are captured by comparing entries in order, sharing
// whole unchanged blocks. A restored prefix still owns every referenced value.
// If compile_document grows a NEW piece of loop-carried state, it MUST be added here
// and to the capture/restore sites below — that invariant is what keeps a restored
// prefix bit-identical to re-executing it.
struct CompileCkpt {
    CheckpointTable<FeatureResultPtr> results;
    CheckpointSet consumed;
    CheckpointTable<std::string> superseded_by;
    CheckpointList<std::string> solid_order;
    CheckpointTable<std::string> body_kinds;
    CheckpointTable<std::string> source_of;
    CheckpointTable<TopoDS_Shape> tool_body_of;
    CheckpointTable<std::string> feature_op_of;
    CheckpointSet seen_names;
    std::map<std::string, SheetBase> sheet_bases;
    std::vector<::geom::BendRecord> bend_records;
    ImportCache import_cache;
    // Per-status shared_ptr so appending status N does not re-copy statuses 0..N-1
    // into every subsequent checkpoint.
    CheckpointList<std::shared_ptr<const FeatureStatus>> statuses;
    CheckpointList<std::shared_ptr<const ToolRec>> tool_recs;
    nlohmann::json weld_members;
    nlohmann::json sheet_metal_flat;
    // Incremental owner maps — face/edge attribution per solid id.
    CheckpointTable<std::shared_ptr<const TopologyOwners>> face_owners;
    CheckpointTable<std::shared_ptr<const TopologyOwners>> edge_owners;
    // Non-chained hash of the feature JSON that produced this checkpoint. Independent
    // reuse after a changed prefix compares against this instead of the chain seed,
    // which cascades when an earlier feature edits.
    uint64_t feature_content_hash = 0;
    // Content address: the chain hash of the state this checkpoint holds (chain[i]) and
    // of the state before its last feature (chain[i-1]). The chain folds every earlier
    // input, so a hash match alone proves the checkpoint reusable.
    uint64_t chain_hash = 0, parent_hash = 0;
};

const CompileCkpt& previous_or_empty(const std::shared_ptr<const CompileCkpt>& previous) {
    static const CompileCkpt empty;
    return previous ? *previous : empty;
}

// A sketch constraint's `placement` only positions its dimension label on screen; no
// compile reads it. True when the sketch's constraints (params or flat) carry one.
static bool placed_sketch_constraints(const json& feature) {
    if (!feature.is_object() || feature.value("type", std::string()) != "sketch") return false;
    const auto params = feature.find("params");
    const json& owner = params != feature.end() && params->is_object() ? *params : feature;
    const auto constraints = owner.find("constraints");
    if (constraints == owner.end() || !constraints->is_array()) return false;
    return std::any_of(constraints->begin(), constraints->end(),
                       [](const json& c) { return c.is_object() && c.contains("placement"); });
}

// cc_fnv1a of value.dump() without building the text, which can be a hundred megabytes for an
// imported mesh.
static uint64_t cc_hash_json(const json& value, uint64_t seed) {
    if (geometry_text_holder(value)) {
        DocumentJsonWriter([&seed](const char* text, std::size_t size) {
            uint64_t at = seed;
            for (std::size_t i = 0; i < size; ++i) at = cc_fnv1a_byte(at, text[i]);
            seed = at;
        }).feature(value, 0);
        return seed;
    }
    struct Hash : std::streambuf {
        uint64_t at;
        explicit Hash(uint64_t from) : at(from) {}
        std::streamsize xsputn(const char* text, std::streamsize size) override {
            for (std::streamsize i = 0; i < size; ++i) at = cc_fnv1a_byte(at, text[i]);
            return size;
        }
        int_type overflow(int_type c) override {
            if (!traits_type::eq_int_type(c, traits_type::eof()))
                at = cc_fnv1a_byte(at, traits_type::to_char_type(c));
            return traits_type::not_eof(c);
        }
    } hash(seed);
    std::ostream out(&hash);
    out << value;
    return hash.at;
}

// `fillet_effective` is persisted derived output, not a feature input, and a sketch
// dimension's label `placement` is presentation. Use the same canonical hash for both
// prefix and suffix dependencies, so neither can invalidate geometry checkpoints; a
// feature without them hashes byte-for-byte as before, keeping saved caches valid.
uint64_t cc_hash_feature(const json& feature, uint64_t seed) {
    if (placed_sketch_constraints(feature)) {
        json input = feature;
        const auto params = input.find("params");
        json& owner = params != input.end() && params->is_object() ? *params : input;
        for (json& c : owner["constraints"])
            if (c.is_object()) c.erase("placement");
        return cc_hash_json(input, seed);
    }
    auto data = feature.is_object() ? feature.find("data") : feature.end();
    if (feature.is_object() && feature.value("type", std::string()) == "fillet" &&
        data != feature.end() && data->is_object() &&
        (data->empty() || data->contains("fillet_effective"))) {
        json input = feature;
        input["data"].erase("fillet_effective");
        if (input["data"].empty()) input.erase("data");
        return cc_hash_json(input, seed);
    }
    return cc_hash_json(feature, seed);
}

// Above this many features we skip checkpointing (memory guard; a doc this deep is
// far outside every real workload — the cache degrades to the old full rebuild).
constexpr std::size_t kCompileCacheMaxFeatures = 1024;

// The compile-input chain (see CompileCache): h0 folds env, active configuration,
// display tier and compile mode; h[i+1] folds feature i's json into h[i]. Shared by
// compile_document and the persisted-cache codec so both key checkpoints identically.
std::vector<uint64_t> cc_chain(const json& doc, const json& features, const json& env_json,
                               const std::string& active_configuration,
                               ::geom::DisplayQuality quality, bool with_display,
                               bool with_owners) {
    const std::size_t n = features.is_array() ? features.size() : 0;
    std::vector<uint64_t> chain;
    chain.reserve(n + 1);
    uint64_t h = cc_fnv1a(env_json.is_object() && !env_json.empty() ? env_json.dump()
                                                                    : std::string());
    h = cc_fnv1a(active_configuration, h);
    // Display quality bakes into the AICM this result carries, so it belongs in the
    // chain seed: switching quality is a cache MISS (full and prefix) and re-meshes.
    h = cc_fnv1a(::geom::display_quality_name(quality), h);
    h = cc_fnv1a(with_display ? "display" : "component_geometry", h);
    // A display compile attributes owners anyway, so asking for the per-shape owner maps
    // too changes no checkpoint state: keep the display key and reuse saved checkpoints.
    if (with_owners && !with_display) h = cc_fnv1a("owners", h);
    chain.push_back(h);
    std::optional<std::string> scad_identity;
    // Only refine depends on later topology references and document-level finishes.
    // Keep the old keys byte-for-byte for documents without refine, so their saved
    // checkpoints still restore. A suffix edit invalidates refine and its successors.
    const bool has_refine = std::any_of(features.begin(), features.end(), [](const json& f) {
        return f.is_object() && f.value("type", std::string()) == "refine";
    });
    std::vector<uint64_t> suffix;
    uint64_t refine_doc_key = 0;
    if (has_refine) {
        suffix.resize(n + 1, 1469598103934665603ULL);
        for (std::size_t i = n; i > 0; --i)
            suffix[i - 1] = cc_hash_feature(features[i - 1], suffix[i]);
        refine_doc_key = 1469598103934665603ULL;
        for (auto it = doc.begin(); it != doc.end(); ++it) {
            if (it.key() == "features" || it.key() == "mesh_references") continue;
            refine_doc_key = cc_fnv1a(it.key(), refine_doc_key);
            refine_doc_key = cc_fnv1a(it.value().dump(), refine_doc_key);
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const json& feature = features[i];
        uint64_t next = cc_hash_feature(feature, chain.back());
        if (features[i].is_object() && features[i].value("type", std::string()) == "scad" &&
            !features[i].value("suppressed", false)) {
            if (!scad_identity) scad_identity = scad::cache_identity();
            next = cc_fnv1a(*scad_identity, next);
        }
        if (feature.is_object() && feature.value("type", std::string()) == "refine") {
            next = cc_fnv1a(std::to_string(suffix[i + 1]), next);
            next = cc_fnv1a(std::to_string(refine_doc_key), next);
        }
        chain.push_back(next);
    }
    return chain;
}

// Full-result key: the chain tail folded with the doc's body + face appearances (they
// bake into the post-loop AICM colors only), and the physical materials whose default look
// bakes there too (apply_doc_appearance).
uint64_t cc_full_key(const json& doc, uint64_t chain_tail) {
    uint64_t key = cc_fnv1a(
        doc.contains("appearances") ? doc["appearances"].dump() : std::string(),
        cc_fnv1a(doc.contains("face_appearances") ? doc["face_appearances"].dump() : std::string(),
                 chain_tail));
    if (doc.contains("rollback_after") && !doc["rollback_after"].is_null())
        key = cc_fnv1a(doc["rollback_after"].dump(), key);
    for (const char* field : {"material", "body_materials"})
        if (doc.contains(field) && !doc[field].is_null())
            key = cc_fnv1a(std::string(field) + doc[field].dump(), key);
    return key;
}

std::atomic<uint64_t> g_cc_stamp{0};
uint64_t cc_next_stamp() { return g_cc_stamp.fetch_add(1, std::memory_order_relaxed) + 1; }

// Process-wide cache accounting for the profiler (all docs, since engine start).
static std::atomic<uint64_t> g_cc_compiles{0};
static std::atomic<uint64_t> g_cc_full_hits{0};
static std::atomic<uint64_t> g_cc_features_reused{0};
static std::atomic<uint64_t> g_cc_features_executed{0};
static std::atomic<uint64_t> g_cc_bodies_reused{0};    // tessellation+stats served from body cache
static std::atomic<uint64_t> g_cc_bodies_tessellated{0};
static std::atomic<uint64_t> g_cc_volume_integrals{0};  // exact volumes VolumeMemo had to measure
}  // namespace

namespace document_detail {

// FNV-1a over a string, chainable through `seed` (h[i+1] = fnv(feature_json, h[i])).
uint64_t cc_fnv1a(const std::string& s, uint64_t seed) {
    uint64_t h = seed;
    for (char c : s) h = cc_fnv1a_byte(h, c);
    return h;
}

double VolumeMemo::mass(const TopoDS_Shape& shape) {
    if (const double* known = known_.bodies.Seek(shape)) return *known;
    if (const double* earlier = prior_ ? prior_->bodies.Seek(shape) : nullptr) {
        known_.bodies.Bind(shape, *earlier);
        known_.parts.keep(shape, prior_->parts);  // a later compile may change this body
        return *earlier;
    }
    if (const double* past = known(shape)) {
        known_.bodies.Bind(shape, *past);
        return *past;
    }
    const double volume =
        ::geom::exact_volume(shape, &known_.parts, prior_ ? &prior_->parts : nullptr);
    g_cc_volume_integrals.fetch_add(1, std::memory_order_relaxed);
    known_.bodies.Bind(shape, volume);
    return volume;
}

const double* VolumeMemo::known(const TopoDS_Shape& shape) const {
    const double* volume = known_.bodies.Seek(shape);
    if (!volume && prior_) volume = prior_->bodies.Seek(shape);
    if (!volume && prior_) volume = prior_->past.Seek(shape);
    return volume;
}

VolumeMemo::Known VolumeMemo::take() {
    if (prior_)
        for (const auto* measured : {&prior_->bodies, &prior_->past})
            for (NCollection_DataMap<TopoDS_Shape, double>::Iterator it(*measured); it.More(); it.Next())
                if (it.Key().TShape()->GetRefCount() > 1 && !known_.bodies.IsBound(it.Key()))
                    known_.past.Bind(it.Key(), it.Value());
    return std::move(known_);
}

// heal_volume's contract: 0.0 for a null shape or a failed integral.
double VolumeMemo::mass_or_zero(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return 0.0;
    try {
        return mass(shape);
    } catch (const Standard_Failure&) {
        return 0.0;
    }
}

}  // namespace document_detail

// A fully-tessellated body + its mass/area stats, cached across compiles so an
// UNCHANGED surviving body (same TShape) skips BRepMesh + extraction + the
// VolumeProperties/area Gauss integrations + AICM-body build on the next compile.
// Geometry-only (mesh + stats depend solely on the TShape + appearance), so this is
// bit-identical to recomputing. body_id is re-stamped to the current ordinal on reuse.
struct CachedBody {
    aicm::AicmBody body;  // body_id is a placeholder; the reuse site re-stamps it
    BodyInfo info;        // name is re-stamped to the reusing feature's id
    TopoDS_Shape shape;   // keeps the TShape of the pointer key alive, so it is never reused
    // A restored checkpoint can reuse its already-encoded AICM directly. The
    // slices refer to last_result's immutable bytes, not a second 100 MB mesh.
    std::shared_ptr<const CompileResult> encoded;
    std::size_t begin = 0, body_end = 0, name_end = 0, appearance = 0, end = 0;
};

struct CompileCache {
    // chain[0] = env+config seed; chain[i+1] = chain[i] folded with feature i's json.
    std::vector<uint64_t> chain;
    // snaps[i] = state after the first i features (snaps[0] stays null — empty state).
    // Entries are shared_ptr so an unchanged prefix is carried forward across compiles
    // without copying.
    std::vector<std::shared_ptr<const CompileCkpt>> snaps;
    // Full-compile fast path: the last CompileResult + its key (chain tail folded with
    // the doc's appearances, which only affect post-loop tessellation colors).
    std::shared_ptr<const CompileResult> last_result;
    uint64_t full_key = 0;
    // Per-body tessellation+stats cache. Key = (TShape*, is_surface, appearance hash).
    // Only identity-location, forward-oriented bodies are cached. Entries are
    // replaced with the surviving bodies after each compile.
    std::map<std::tuple<const void*, bool, uint64_t>,
             std::shared_ptr<const CachedBody>> body_cache;
    // The body_cache keys a truncated compile added. The next truncated compile drops the
    // ones it does not reuse, so editing behind the rollback bar cannot pile up meshes.
    std::set<std::tuple<const void*, bool, uint64_t>> preview_bodies;
    // Process-unique contents stamp (compile_cache_stamp): renewed on every commit and
    // restore, copied with the struct, so an encoding of unchanged contents is reusable.
    uint64_t stamp = 0;
    // Checkpoints of recently left history branches (a previous parameter value, the
    // suffix past a rolled-back preview), addressed by chain hash. snaps[i] always
    // belongs to chain[i]; these are found only by hash, so going back to a recent
    // state (Cancel, undo, retyping an earlier value) restores instead of rebuilding.
    // Bounded by count, oldest dropped first; memory only, never persisted.
    std::unordered_map<uint64_t, std::shared_ptr<const CompileCkpt>> branch_snaps;
    std::deque<uint64_t> branch_order;
    // Exact volumes the last compile measured or looked up, of bodies and their parts. The
    // next compile's boolean guards start from them: an appended feature's target is the
    // previous compile's result, already measured, and its own result shares most faces
    // with it. Memory only, never persisted.
    document_detail::VolumeMemo::Known volumes;
    // The fillets whose radius the last compile corrected. Memory only, never persisted.
    std::vector<document_detail::CorrectedFillet> corrected_fillets;
    PastMeshes past_meshes;
};

namespace {
// One alternate history's worth of states: enough to return to the last value of an
// edited feature without a second full copy of a long history per edit.
std::size_t cc_branch_capacity(std::size_t n_features) {
    return std::clamp<std::size_t>(n_features, 16, 256);
}
}  // namespace

std::shared_ptr<CompileCache> make_compile_cache() { return std::make_shared<CompileCache>(); }

std::shared_ptr<CompileCache> copy_compile_cache(const CompileCache& source) {
    return std::make_shared<CompileCache>(source);
}

nlohmann::json compile_cache_stats() {
    return {{"compiles", g_cc_compiles.load(std::memory_order_relaxed)},
            {"full_hits", g_cc_full_hits.load(std::memory_order_relaxed)},
            {"features_reused", g_cc_features_reused.load(std::memory_order_relaxed)},
            {"features_executed", g_cc_features_executed.load(std::memory_order_relaxed)},
            {"bodies_reused", g_cc_bodies_reused.load(std::memory_order_relaxed)},
            {"bodies_tessellated", g_cc_bodies_tessellated.load(std::memory_order_relaxed)},
            {"volume_integrals", g_cc_volume_integrals.load(std::memory_order_relaxed)}};
}

namespace {
// -------------------------------------------------------------------- env parsing
// Flatten the env json object into name -> double. Non-numeric entries are skipped
// (forward-tolerant); a non-object env yields an empty map.
EnvMap parse_env(const json& env) {
    EnvMap m;
    if (!env.is_object()) return m;
    for (auto it = env.begin(); it != env.end(); ++it) {
        if (it.value().is_number()) m[it.key()] = it.value().get<double>();
    }
    return m;
}
}  // namespace

namespace document_detail {

// A canonical extrude/revolve `profile` ref is a SEL_LIST of region selectors
// {"kind":"region","sketch":fid, "index"?, "centroid"?, "hint_index"?}
// (contracts/feature_params.md). The simplified id-ref model also accepts a bare
// sketch feature-id string. We PRESERVE the full selector payload (index/centroid)
// so resolve_profile_faces can pick specific regions; only the sketch id is
// extracted when the profile is a bare string or a selector without any region
// targeting fields. An extrude also takes flat model faces, which pass through as-is.
json canonical_profile_to_id(const json& profile) {
    if (profile.is_string()) return profile;  // already simplified
    // List of region selectors — keep the list (or a single selector object) so
    // index / centroid survive into the feature compiler. A bare sketch-id list
    // collapses to that string.
    if (profile.is_array()) {
        if (profile.empty()) return profile;
        // All entries strings -> first id (simplified multi-id not used).
        bool all_str = true;
        for (const json& s : profile)
            if (!s.is_string()) { all_str = false; break; }
        if (all_str) return profile.front();
        // Single region/object selector -> keep the object (or the whole list if >1
        // so multi-region picks can union their faces).
        if (profile.size() == 1 && profile.front().is_object()) return profile.front();
        return profile;  // multi-selector list, preserve as-is
    }
    if (profile.is_object() && profile.contains("sketch") && profile["sketch"].is_string())
        return profile;  // keep object (may carry index/centroid)
    return profile;  // leave as-is -> the profile resolver will raise a clear error
}

// Comma-joined list of an object's keys, for teaching error messages ("Got params: a, b, c")
// so a model that omitted/misnamed a required key can see what it DID send and self-correct.
std::string json_key_list(const json& o) {
    if (!o.is_object() || o.empty()) return "(none)";
    std::string s;
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (!s.empty()) s += ", ";
        s += it.key();
    }
    return s;
}

// SCHEMA CONVERGENCE: accept BOTH the host's
// canonical feature shape — {id, type, params:{...}, refs:{slot:<sel|datum>}} per
// contracts/doc_schema.md — and the simplified flat shape the early C++ tests use.
// We normalize to the flat shape the per-feature compilers already read: params
// and refs are merged to top level, and the two structural divergences are
// translated (plane datum "plane.top" -> "top"; region-selector profile list ->
// sketch id). A feature already in the flat shape (no params/refs) passes through
// unchanged, so the existing tests stay byte-identical. This lets the parity
// dashboard + the host feed REAL canonical trees into the ported subset.
json normalize_feature(const json& raw) {
    json f = json::object();
    const std::string type = raw.value("type", std::string());
    // 1. Copy top-level scalar/other keys (the flat shape & metadata like id/type).
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        if (it.key() == "params" || it.key() == "refs") continue;
        if (it.key() == "embedded_brep" && type == "import") continue;
        f[it.key()] = it.value();
    }
    // 2. Merge canonical params -> top level. A param named "type" (the sm_hem
    // sub-type "closed"/"open"/"teardrop") would clobber the feature's own "type"
    // key — remap it to "hem_type" so the feature type survives the flatten.
    if (raw.contains("params") && raw["params"].is_object()) {
        for (auto it = raw["params"].begin(); it != raw["params"].end(); ++it) {
            if (it.key() == "type" || it.key() == "id") {
                f["hem_type"] = it.value();
                continue;
            }
            if (it.key() == "embedded_brep" && type == "import") continue;  // build_import's
            f[it.key()] = it.value();
        }
    }
    // 3. Merge / translate canonical refs -> top level.
    if (raw.contains("refs") && raw["refs"].is_object()) {
        const json& r = raw["refs"];
        for (auto it = r.begin(); it != r.end(); ++it) {
            const std::string& slot = it.key();
            const json& val = it.value();
            if (slot == "profile") {
                f["profile"] = canonical_profile_to_id(val);
            } else if (slot == "axis") {
                // revolve / circular_pattern axis: a reserved datum, OR an explicit
                // axis spec (a direction vector the model handed us under an invented
                // wrapper) -> axis_pt/axis_dir. Both revolve and circular_pattern read
                // axis_pt/axis_dir, so this one conversion serves both.
                auto ax = axis_from_datum(val);
                if (!ax) ax = axis_from_explicit(val);
                if (ax) {
                    f["axis_pt"] = {ax->first.x(), ax->first.y(), ax->first.z()};
                    f["axis_dir"] = {ax->second.x(), ax->second.y(), ax->second.z()};
                } else {
                    f["axis"] = val;  // leave for a clearer error / future selector port
                }
            } else if (slot == "dir1" || slot == "dir2") {
                // linear_pattern direction: a reserved axis datum OR an explicit axis
                // vector -> a unit vec3 (the compiler reads dir1/dir2 via req_vec3).
                auto ax = axis_from_datum(val);
                if (!ax) ax = axis_from_explicit(val);
                if (ax)
                    f[slot] = {ax->second.x(), ax->second.y(), ax->second.z()};
                else
                    f[slot] = val;
            } else if (slot == "targets") {
                if (val.is_array() && !val.empty()) f["a"] = selector_owner_id(val.front());
                if (val.is_array())
                    for (std::size_t i = 1; i < val.size(); ++i)
                        f["more_targets"].push_back(selector_owner_id(val[i]));
            } else if (slot == "tools") {
                if (val.is_array() && !val.empty()) f["b"] = selector_owner_id(val.front());
                if (val.is_array())
                    for (std::size_t i = 1; i < val.size(); ++i)
                        f["more_tools"].push_back(selector_owner_id(val[i]));
            } else if (slot == "features") {
                // pattern/mirror replicate a LIST of feature ids. Accept BOTH a list
                // and a bare id string (Bug N4 — symmetric with how `profile` accepts
                // either shape). By this point the session has already rewritten any
                // same-batch "$<index>" placeholder to its "fN" id, so this only needs
                // to map the (already-resolved) reference onto `seed` (the first) and,
                // for more than one, `seeds` (all of them).
                if (val.is_array() && !val.empty()) f["seed"] = selector_owner_id(val.front());
                else if (val.is_string()) f["seed"] = val;
                if (val.is_array() && val.size() > 1) {
                    f["seeds"] = json::array();
                    for (const json& item : val) f["seeds"].push_back(selector_owner_id(item));
                }
            } else if (slot == "plane") {
                if (type == "sketch" && val.is_string()) {
                    // sketch plane datum "plane.top" -> the plane NAME "top".
                    std::string p = val.get<std::string>();
                    if (p.rfind("plane.", 0) == 0) p = p.substr(6);
                    f["plane"] = p;
                } else if (auto pn = plane_pt_normal_from_datum(val)) {
                    // mirror/draft about a reserved datum plane -> point + normal.
                    f["plane_point"] = {pn->first.x(), pn->first.y(), pn->first.z()};
                    f["plane_normal"] = {pn->second.x(), pn->second.y(), pn->second.z()};
                } else {
                    f["plane"] = val;  // a face-selector object passes through
                }
            } else if (slot == "neutral") {
                // draft neutral plane: a reserved datum -> point+normal; a face
                // selector passes through for the branch to resolve.
                if (auto pn = plane_pt_normal_from_datum(val)) {
                    f["plane_point"] = {pn->first.x(), pn->first.y(), pn->first.z()};
                    f["plane_normal"] = {pn->second.x(), pn->second.y(), pn->second.z()};
                } else {
                    f["neutral"] = val;
                }
            } else if (slot == "pull") {
                auto ax = axis_from_datum(val);
                if (!ax) ax = axis_from_explicit(val);
                if (ax)
                    f["pull_dir"] = {ax->second.x(), ax->second.y(), ax->second.z()};
                else
                    f["pull"] = val;
            } else if (slot == "body") {
                // transform/fillet/chamfer/shell/hole `body` target. A canonical
                // selector is {"kind":"body","owner_feature":"fN"}; extract the
                // owning feature id so body_ref() (which only accepts a STRING)
                // targets the named body. Without this the selector object fell
                // through unparsed and body_ref() silently defaulted to the
                // current/last body — the assembly `transform body:"fN"`
                // mistargeting bug (every batched per-body move landed on the
                // last-imported body). A bare id string passes through unchanged.
                std::string bid = selector_owner_id(val);
                f["body"] = bid.empty() ? val : json(bid);
            } else if (slot == "face" || slot == "edges" || slot == "remove" ||
                       slot == "faces" || slot == "sections" || slot == "edge") {
                f[slot] = val;  // selector(-list) refs pass through to their branch
            } else {
                f[slot] = val;  // a/b/seed/... pass through
            }
        }
    }
    // 4. Param vocabulary translation: the canonical boolean op names map to the
    // kernel's fuse/cut/common; chamfer's canonical "length" is the C++ "distance".
    if (type == "boolean" && f.contains("op") && f["op"].is_string()) {
        const std::string op = f["op"].get<std::string>();
        if (op == "combine") f["op"] = "fuse";
        else if (op == "subtract") f["op"] = "cut";
        else if (op == "intersect") f["op"] = "common";
    }
    if (type == "chamfer" && f.contains("length") && !f.contains("distance"))
        f["distance"] = f["length"];
    // hole: the canonical explicit [u,v] list is refs.points; the C++ hole branch
    // reads "positions" (refs.positions in the canonical schema is a vertex-selector
    // list, a different thing — not yet ported).
    if (type == "hole" && f.contains("points") && !f.contains("positions"))
        f["positions"] = f["points"];
    // hole / bolt_circle bore-diameter SYNONYMS: small local models routinely name the bore
    // something other than the canonical "diameter" (dia/d/bore...). Accept the unambiguous
    // synonyms so a valid op isn't rejected over a key name; a truly-absent size still becomes a
    // loud teaching error at compile (we never invent a diameter here — no silent wrong geometry).
    if ((type == "hole" || type == "bolt_circle") &&
        (!f.contains("diameter") || f["diameter"].is_null())) {
        for (const char* k : {"dia", "d", "bore_diameter", "bore_dia", "hole_diameter",
                              "hole_dia", "bore"})
            if (f.contains(k) && !f[k].is_null()) { f["diameter"] = f[k]; break; }
        // A radius synonym -> diameter (×2). Number only (an expr string is left for the branch).
        if (!f.contains("diameter"))
            for (const char* k : {"radius", "r", "bore_radius"})
                if (f.contains(k) && f[k].is_number()) {
                    f["diameter"] = f[k].get<double>() * 2.0;
                    break;
                }
        // Fastener-standard sizing: a model may spec the bore by thread size ("standard":"M3")
        // instead of a number — the natural way to ask for a clearance/tap hole. Resolve it from
        // the metric table (clearance by default; tap-drill when the hole is tapped). A `tap` field
        // value (e.g. "M3") both names the size AND marks it tapped.
        if (!f.contains("diameter")) {
            std::string desig;
            bool tapped = (f.value("style", std::string()) == "tap");
            for (const char* k : {"standard", "thread", "screw", "fastener", "bolt", "tap", "size"}) {
                if (f.contains(k) && f[k].is_string() && !f[k].get<std::string>().empty()) {
                    desig = f[k].get<std::string>();
                    if (std::string(k) == "tap") tapped = true;
                    break;
                }
            }
            double d = metric_hole_diameter(desig, tapped);
            if (d > 0.0) f["diameter"] = d;
        }
    }
    return f;
}

}  // namespace document_detail

::geom::FilletValidationResult validate_fillet_solid(const TopoDS_Shape& shape,
                                                    const TopoDS_Shape& source) {
    if (!::geom::is_watertight(shape))
        return {::geom::FilletValidationStatus::rejected, "result is not a closed solid"};
    bool timed_out = false;
    // fillet_edges calls this only on a result that already passed BRepCheck_Analyzer.
    std::string reason = dress_geometry_rejection(shape, &timed_out, true, &source);
    if (timed_out)
        return {::geom::FilletValidationStatus::timed_out, std::move(reason)};
    if (!reason.empty())
        return {::geom::FilletValidationStatus::rejected, std::move(reason)};
    return {};
}

// ----------------------------------------------------------------- compile_document
// --------------------------------------------------------------------------- configurations
// Pick the active configuration: {name, config-or-null}. A config-less doc compiles as
// the implicit "Default" (null config). Otherwise active_configuration selects by name;
// a missing/unknown pointer falls back to the FIRST config (SolidWorks always has one
// active). Mirrors compiler.py::resolve_active_config.
std::pair<std::string, const json*> resolve_active_config(const json& doc) {
    static const char* kDefault = "Default";
    if (!doc.contains("configurations") || !doc["configurations"].is_array() ||
        doc["configurations"].empty())
        return {kDefault, nullptr};
    const json& configs = doc["configurations"];
    std::string active = doc.value("active_configuration", std::string());
    if (!active.empty()) {
        for (const json& c : configs)
            if (c.is_object() && c.value("name", std::string()) == active) return {active, &c};
    }
    const json& first = configs[0];
    std::string name = first.is_object() ? first.value("name", std::string()) : std::string();
    return {name.empty() ? kDefault : name, first.is_object() ? &first : nullptr};
}

// Overlay the active config onto `features` and return a NEW effective list: per
// feature, suppressed |= config.suppressions[fid] and params[key] replaced by
// config.param_overrides["fid.key"]. config==null returns features unchanged.
// Mirrors compiler.py::_config_effective_features.
json config_effective_features(const json& features, const json* config) {
    if (!config) return features;
    const json overrides = config->contains("param_overrides") && (*config)["param_overrides"].is_object()
                               ? (*config)["param_overrides"] : json::object();
    const json suppressions = config->contains("suppressions") && (*config)["suppressions"].is_object()
                                  ? (*config)["suppressions"] : json::object();
    if (overrides.empty() && suppressions.empty()) return features;

    // Bucket overrides by feature id: {fid: {param_key: value}}.
    std::map<std::string, json> by_fid;
    for (auto it = overrides.begin(); it != overrides.end(); ++it) {
        const std::string& key = it.key();
        auto dot = key.find('.');
        if (dot == std::string::npos) continue;
        by_fid[key.substr(0, dot)][key.substr(dot + 1)] = it.value();
    }
    json out = json::array();
    for (const json& feat : features) {
        if (!feat.is_object()) { out.push_back(feat); continue; }
        const std::string fid = feat.value("id", std::string());
        auto pit = by_fid.find(fid);
        const bool has_param = pit != by_fid.end();
        const bool has_sup = suppressions.contains(fid);
        if (!has_param && !has_sup) { out.push_back(feat); continue; }
        json ef = feat;
        if (has_sup)
            ef["suppressed"] = feat.value("suppressed", false) || suppressions[fid].get<bool>();
        if (has_param) {
            json params = feat.contains("params") && feat["params"].is_object() ? feat["params"]
                                                                                : json::object();
            for (auto it = pit->second.begin(); it != pit->second.end(); ++it)
                params[it.key()] = it.value();
            ef["params"] = params;
        }
        out.push_back(ef);
    }
    return out;
}

bool apply_material_appearance(const std::string& key, float color[3], float& metallic,
                               float& roughness) {
    if (key.empty()) return false;
    // One registry lookup per key per process: every compile asks once per body.
    static std::mutex mu;
    static std::map<std::string, json> looks;
    json look;
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = looks.find(key);
        if (it == looks.end())
            it = looks.emplace(key, ::chudware::materials::appearance(key)).first;
        look = it->second;
    }
    if (!look.is_object() || !look.contains("color") || !look["color"].is_array() ||
        look["color"].size() != 3)
        return false;
    auto c01 = [](double x) { return (float)(x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x)); };
    for (int i = 0; i < 3; ++i)
        if (look["color"][i].is_number()) color[i] = c01(look["color"][i].get<double>());
    if (look.contains("metallic") && look["metallic"].is_number())
        metallic = c01(look["metallic"].get<double>());
    if (look.contains("roughness") && look["roughness"].is_number())
        roughness = c01(look["roughness"].get<double>());
    return true;
}

void apply_doc_appearance(const json& doc, uint32_t body_num,
                          float color[3], float& metallic, float& roughness) {
    if (doc.value("schema", std::string()) != "aicad.asm/1") {
        // The body's physical material sets its default look. The template placeholder
        // (alu_6061 marked default, nobody chose it) keeps the neutral default instead.
        const std::string id = "b" + std::to_string(body_num);
        const bool overridden = doc.contains("body_materials") &&
                                doc["body_materials"].is_object() &&
                                doc["body_materials"].contains(id);
        const bool placeholder = !overridden && doc.contains("material") &&
                                 doc["material"].is_object() &&
                                 doc["material"].value("default", false);
        if (!placeholder)
            apply_material_appearance(doc_body_material_key(doc, body_num), color, metallic,
                                      roughness);
    }
    if (!doc.contains("appearances") || !doc["appearances"].is_object()) return;
    const json& ap = doc["appearances"];
    const std::string key = "b" + std::to_string(body_num);
    if (!ap.contains(key)) return;
    const json& v = ap.at(key);
    auto c01 = [](double x) { return (float)(x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x)); };
    auto read_rgb = [&](const json& a) {
        if (a.is_array() && a.size() >= 3 && a[0].is_number())
            for (int i = 0; i < 3; ++i) color[i] = c01(a[i].get<double>());
    };
    if (v.is_array()) {
        read_rgb(v);  // bare [r,g,b]
    } else if (v.is_object()) {
        if (v.contains("color")) read_rgb(v.at("color"));
        if (v.contains("metallic") && v.at("metallic").is_number())
            metallic = c01(v.at("metallic").get<double>());
        if (v.contains("roughness") && v.at("roughness").is_number())
            roughness = c01(v.at("roughness").get<double>());
    }
}

std::string doc_body_material_key(const json& doc, uint32_t body_num) {
    auto key_of = [](const json& m) {
        return m.is_object() && m.contains("key") && m.at("key").is_string()
                   ? m.at("key").get<std::string>() : std::string();
    };
    if (doc.contains("body_materials") && doc.at("body_materials").is_object()) {
        const json& bm = doc.at("body_materials");
        const std::string id = "b" + std::to_string(body_num);
        if (bm.contains(id)) {
            const std::string k = key_of(bm.at(id));
            if (!k.empty()) return k;
        }
    }
    return doc.contains("material") ? key_of(doc.at("material")) : std::string();
}

FaceSidInventory face_sid_inventory(const TopoDS_Shape& shape) {
    FaceSidInventory inventory;
    const auto descriptors = describe_faces(shape);
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    size_t ordinal = 0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next(), ++ordinal) {
        // describe_faces enumerates occurrences, while AICM enumerates unique topology.
        const uint32_t id = static_cast<uint32_t>(faces.FindIndex(ex.Current()));
        json selector = make_selector(descriptors.at(ordinal));
        selector.erase("hint_index");
        selector.erase("owner_feature");
        // Derived readback (cylinder/cone axis point, torus surface); persisted finish
        // fingerprints predate it, so keeping it out leaves every saved face_appearances
        // record matching exactly as before.
        for (const char* key : {"axis_point", "major_radius", "minor_radius", "torus_axis",
                                "torus_center"})
            selector.erase(key);
        auto& candidates = inventory[selector.at("sid").get<std::string>()];
        if (std::none_of(candidates.begin(), candidates.end(),
                         [id](const auto& candidate) { return candidate.first == id; }))
            candidates.emplace_back(id, std::move(selector));
    }
    return inventory;
}

void apply_doc_face_appearances(const json& doc, uint32_t body_num,
                                const TopoDS_Shape& shape, aicm::AicmBody& body) {
    body.appearance_regions.clear();
    const auto all = doc.find("face_appearances");
    const std::string key = "b" + std::to_string(body_num);
    if (all == doc.end() || !all->is_object() || !all->contains(key)) return;
    const auto& records = all->at(key);
    if (!records.is_object() || records.empty()) return;
    const auto inventory = face_sid_inventory(shape);
    std::map<uint32_t, const json*> overrides;
    for (auto it = records.begin(); it != records.end(); ++it) {
        const auto& record = it.value();
        if (!record.is_object() || !record.contains("selector") ||
            !record["selector"].is_object() || !record.contains("appearance")) continue;
        const auto match = inventory.find(record["selector"].value("sid", std::string()));
        uint32_t face_id = 0;
        size_t matches = 0;
        if (match != inventory.end()) {
            for (const auto& candidate : match->second)
                if (record["selector"] == candidate.second) { face_id = candidate.first; ++matches; }
        } else {
            // A sid written by another build (older Windows and macOS builds hashed with
            // their own std::hash): the rest of the fingerprint must still match one face.
            json wanted = record["selector"];
            wanted.erase("sid");
            for (const auto& [sid, candidates] : inventory)
                for (const auto& candidate : candidates) {
                    json have = candidate.second;
                    have.erase("sid");
                    if (wanted == have) { face_id = candidate.first; ++matches; }
                }
        }
        if (matches == 1) overrides.emplace(face_id, &record["appearance"]);
    }
    if (overrides.empty()) return;
    // Full coverage keeps the existing range consumers simple and preserves the
    // body's default finish on unselected faces (including nested assembly sources).
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    for (uint32_t id = 1; id <= static_cast<uint32_t>(faces.Extent()); ++id) {
        aicm::AppearanceRegion region;
        region.first_face = id;
        region.face_count = 1;
        std::copy(body.color, body.color + 3, region.color);
        region.metallic = body.metallic;
        region.roughness = body.roughness;
        const auto override = overrides.find(id);
        if (override != overrides.end()) {
            const auto& ap = *override->second;
            const auto& color = ap.is_array() ? ap : ap.at("color");
            for (int k = 0; k < 3; ++k) region.color[k] = color.at(k).get<float>();
            if (ap.is_object()) {
                region.metallic = ap.value("metallic", region.metallic);
                region.roughness = ap.value("roughness", region.roughness);
            }
        }
        if (!body.appearance_regions.empty()) {
            auto& previous = body.appearance_regions.back();
            if (std::equal(previous.color, previous.color + 3, region.color) &&
                previous.metallic == region.metallic && previous.roughness == region.roughness) {
                ++previous.face_count;
                continue;
            }
        }
        body.appearance_regions.push_back(region);
    }
}

namespace {

// The style key is shared by live tessellation and restored AICM bodies.
uint64_t cc_body_style(const json& doc, uint32_t body_num, ::geom::DisplayQuality quality,
                       const float color[3], float metal, float rough) {
    uint64_t h = 1469598103934665603ULL;
    const float vals[5] = {color[0], color[1], color[2], metal, rough};
    for (float f : vals) {
        uint32_t bits;
        std::memcpy(&bits, &f, sizeof(bits));
        h = (h ^ bits) * 1099511628211ULL;
    }
    h = (h ^ static_cast<uint64_t>(quality)) * 1099511628211ULL;
    const auto faces = doc.find("face_appearances");
    const std::string key = "b" + std::to_string(body_num);
    return cc_fnv1a(faces != doc.end() && faces->contains(key)
                        ? faces->at(key).dump() : std::string(), h);
}

uint32_t cc_u32(const std::vector<uint8_t>& data, std::size_t at) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= uint32_t(data[at + i]) << (8 * i);
    return value;
}

uint64_t cc_u64(const std::vector<uint8_t>& data, std::size_t at) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= uint64_t(data[at + i]) << (8 * i);
    return value;
}

void cc_put_le(std::vector<uint8_t>& out, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

// The full result already owns the display mesh. Index its body chunks against
// the checkpoint TShapes rather than remeshing after edits or reopen. Reject
// unfamiliar/malformed packets without replacing the existing body cache.
void cc_index_body_cache(CompileCache& cache, const json& doc, ::geom::DisplayQuality quality) {
    const auto& full = cache.last_result;
    if (!full || full->shapes.size() != full->bodies_info.size()) return;
    const auto& data = full->aicm;
    if (data.size() < 12 || std::memcmp(data.data(), "AICM", 4) != 0 || cc_u32(data, 4) != 1)
        return;
    std::size_t pos = 12;
    uint32_t chunks = 0;
    std::vector<std::shared_ptr<CachedBody>> restored;
    restored.reserve(full->shapes.size());
    auto chunk = [&](const char* tag, std::size_t& start, std::size_t& end) {
        if (pos > data.size() || data.size() - pos < 12 ||
            std::memcmp(data.data() + pos, tag, 4) != 0) return false;
        const uint64_t n = cc_u64(data, pos + 4);
        if (n > data.size() - pos - 12) return false;
        start = pos;
        end = pos + 12 + static_cast<std::size_t>(n);
        pos = end;
        ++chunks;
        return true;
    };
    for (std::size_t i = 0; i < full->shapes.size(); ++i) {
        auto body = std::make_shared<CachedBody>();
        body->encoded = full;
        if (!chunk("BODY", body->begin, body->body_end) ||
            body->body_end - body->begin < 18 ||
            cc_u32(data, body->begin + 12) != i + 1) return;
        const std::size_t name_len = data[body->begin + 16] |
                                     (std::size_t(data[body->begin + 17]) << 8);
        body->name_end = body->begin + 18 + name_len;
        if (body->name_end > body->body_end || body->body_end - body->name_end < 28) return;
        const std::string& name = full->bodies_info[i].name;
        if (name_len != std::min<std::size_t>(name.size(), 0xffff) ||
            std::memcmp(data.data() + body->begin + 18, name.data(), name_len) != 0) return;
        std::size_t start, end;
        if (!chunk("FACE", start, end) || !chunk("EDGE", start, end) ||
            !chunk("VERT", start, end)) return;
        body->appearance = pos;
        if (data.size() - pos >= 4 && std::memcmp(data.data() + pos, "APRG", 4) == 0) {
            if (!chunk("APRG", start, end) || end - start < 20 ||
                cc_u32(data, start + 12) != i + 1) return;
        }
        body->end = pos;
        body->info = full->bodies_info[i];
        restored.push_back(std::move(body));
    }
    if (pos != data.size() || chunks != cc_u32(data, 8)) return;
    decltype(cache.body_cache) indexed;
    for (std::size_t i = 0; i < restored.size(); ++i) {
        const TopoDS_Shape& shape = full->shapes[i];
        if (shape.IsNull() || !shape.Location().IsIdentity() ||
            shape.Orientation() != TopAbs_FORWARD) continue;
        restored[i]->shape = shape;
        const uint32_t number = static_cast<uint32_t>(i + 1);
        float color[3] = {0.71f, 0.76f, 0.82f}, metal = 0.0f, rough = 0.5f;
        apply_doc_appearance(doc, number, color, metal, rough);
        indexed.emplace(
            std::make_tuple(static_cast<const void*>(shape.TShape().get()),
                            restored[i]->info.kind == "surface",
                            cc_body_style(doc, number, quality, color, metal, rough)),
            restored[i]);
    }
    cache.body_cache = std::move(indexed);
    cache.preview_bodies.clear();
}

// Write mixed live and restored bodies, copying cached wire-format chunks directly.
// Only the body ordinal/name and APRG ordinal can change when a body moves in order.
::aicm::CowVec<uint8_t> cc_write_bodies(
    const std::vector<aicm::AicmBody>& bodies,
    const std::vector<std::shared_ptr<const CachedBody>>& encoded) {
    // A datum or sketch edit often leaves every displayed body untouched. Only
    // reuse a complete packet if it is still in its original order, including
    // the body names and any per-body appearance chunks.
    const auto* previous = !encoded.empty() && encoded.front() ? encoded.front()->encoded.get() : nullptr;
    if (previous && previous->bodies_info.size() == bodies.size()) {
        std::size_t pos = 12;
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const auto& c = encoded[i];
            if (!c || c->encoded.get() != previous || c->begin != pos ||
                bodies[i].body_id != i + 1 || bodies[i].name != c->info.name) break;
            pos = c->end;
        }
        if (pos == previous->aicm.size()) return previous->aicm;
    }
    std::size_t bytes = 12;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& b = bodies[i];
        const std::size_t name_size = std::min<std::size_t>(b.name.size(), 0xffff);
        if (encoded[i]) {
            bytes += encoded[i]->end - encoded[i]->begin -
                     (encoded[i]->name_end - encoded[i]->begin - 18) + name_size;
        } else {
            bytes += aicm::body_chunk_bytes(b);
        }
    }
    std::vector<uint8_t> out;
    out.reserve(bytes);
    out.insert(out.end(), {'A', 'I', 'C', 'M'});
    cc_put_le(out, 1, 4);
    cc_put_le(out, 0, 4);
    uint32_t chunks = 0;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& b = bodies[i];
        if (!encoded[i]) {
            chunks += aicm::append_body_chunks(out, b);
            continue;
        }
        const CachedBody& c = *encoded[i];
        const auto& source = c.encoded->aicm;
        const std::size_t name_size = std::min<std::size_t>(b.name.size(), 0xffff);
        const std::size_t old_name_size = c.name_end - c.begin - 18;
        out.insert(out.end(), source.begin() + c.begin, source.begin() + c.begin + 4);
        cc_put_le(out, c.body_end - c.begin - 12 - old_name_size + name_size, 8);
        cc_put_le(out, b.body_id, 4);
        cc_put_le(out, name_size, 2);
        out.insert(out.end(), b.name.begin(), b.name.begin() + name_size);
        out.insert(out.end(), source.begin() + c.name_end, source.begin() + c.appearance);
        chunks += 4;
        if (c.appearance != c.end) {
            out.insert(out.end(), source.begin() + c.appearance, source.begin() + c.appearance + 12);
            cc_put_le(out, b.body_id, 4);
            out.insert(out.end(), source.begin() + c.appearance + 16, source.begin() + c.end);
            ++chunks;
        }
    }
    for (unsigned i = 0; i < 4; ++i) out[8 + i] = static_cast<uint8_t>(chunks >> (8 * i));
    return ::aicm::CowVec<uint8_t>(std::move(out));
}

}  // namespace

namespace {
// Steps that hung or crashed. Building one again would only cost the same time or crash again,
// so a build that reaches it with the same history gets the recorded error at once.
struct StoppedStep {
    std::string feature_id;
    std::size_t history = 0;
    std::string error;
};
std::mutex g_stopped_steps_mtx;
std::vector<StoppedStep> g_stopped_steps;

// Everything the feature at `index` is built from: the environment and the features up to it.
std::size_t history_hash(const json& env, const json& features, std::size_t index) {
    const auto add = [](std::size_t hash, const json& part) {
        return hash * 1099511628211ull ^
               std::hash<std::string>{}(part.dump(-1, ' ', false, json::error_handler_t::replace));
    };
    std::size_t hash = add(0, env);
    for (std::size_t i = 0; i <= index && i < features.size(); ++i) hash = add(hash, features[i]);
    return hash;
}

std::optional<std::size_t> feature_index(const json& features, const std::string& id) {
    if (id.empty() || !features.is_array()) return std::nullopt;
    for (std::size_t i = 0; i < features.size(); ++i)
        if (features[i].is_object() && features[i].value("id", std::string()) == id) return i;
    return std::nullopt;
}

std::map<std::string, std::string> known_stopped_steps(const json& env, const json& features) {
    std::map<std::string, std::string> found;
    std::lock_guard<std::mutex> lock(g_stopped_steps_mtx);
    for (const StoppedStep& step : g_stopped_steps)
        if (const auto index = feature_index(features, step.feature_id))
            if (history_hash(env, features, *index) == step.history)
                found.emplace(step.feature_id, step.error);
    return found;
}

// The caller's cache, lent to a build. An abandoned build keeps the loan (it only reads it),
// so the caller gets a copy; otherwise the contents come back as they are.
struct CacheLoan {
    CompileCache* const home;
    const std::shared_ptr<CompileCache> lent;
    enum class Return { Whole, Copy, Nothing } back = Return::Whole;
    explicit CacheLoan(CompileCache* cache)
        : home(cache), lent(cache ? std::make_shared<CompileCache>(std::move(*cache)) : nullptr) {}
    ~CacheLoan() {
        if (!home) return;
        try {
            if (back == Return::Whole) *home = std::move(*lent);
            else if (back == Return::Copy) *home = CompileCache(*lent);
            else *home = CompileCache();
        } catch (...) {
            // Without memory for the copy the next build starts cold.
        }
    }
    CacheLoan(const CacheLoan&) = delete;
    CacheLoan& operator=(const CacheLoan&) = delete;
};
}  // namespace

CompileResult compile_document(const json& doc, const json& env_json, CompileCache* cache,
                               ::geom::DisplayQuality quality, bool with_display,
                               bool with_owners, bool with_mesh) {
    // Every pass that has to be given up fails one more feature, so this ends.
    std::map<std::string, std::string> stopped;
    for (int timeouts = 0;;) {
        CacheLoan loan(cache);
        const auto compiler =
            std::make_shared<DocumentCompiler>(doc, env_json, loan.lent, stopped);
        compiler->with_mesh = with_mesh;
        if (auto unchanged = compiler->prepare(quality, with_display, with_owners))
            return std::move(*unchanged);
        const json& features = compiler->effective_features();
        for (auto& known : known_stopped_steps(env_json, features))
            compiler->stopped.insert(std::move(known));

        const auto stop = run_watched(compiler->watch, [=] {
            compiler->built.emplace(compiler->compile(quality, with_display, with_owners));
        });
        if (!stop) return std::move(*compiler->built);

        loan.back = stop->reason != BuildStop::Reason::Crashed ? CacheLoan::Return::Copy
                    : stop->publishing                         ? CacheLoan::Return::Nothing
                                                               : CacheLoan::Return::Whole;
        if (stop->reason == BuildStop::Reason::Requested && !stopped.count("*")) {
            stopped.emplace("*", stop->message);
            continue;
        }
        const auto index = feature_index(features, stop->feature_id);
        if (!index || stopped.count(stop->feature_id) || stopped.count("*"))
            throw OpError("build_stopped", "the rebuild could not be completed: " + stop->message);
        stopped.emplace(stop->feature_id, stop->message);
        {
            std::lock_guard<std::mutex> lock(g_stopped_steps_mtx);
            if (g_stopped_steps.size() >= 256) g_stopped_steps.erase(g_stopped_steps.begin());
            g_stopped_steps.push_back({stop->feature_id,
                                       history_hash(env_json, features, *index), stop->message});
        }
        if (stop->reason == BuildStop::Reason::TimedOut && ++timeouts == 2)
            stopped.emplace("*", "not built, because two earlier steps did not finish");
    }
}

DocumentCompiler::DocumentCompiler(const json& document, const json& environment,
                                   std::shared_ptr<CompileCache> lent,
                                   std::map<std::string, std::string> stopped_features)
    : stopped(std::move(stopped_features)), doc(document), env_json(environment),
      cache(std::move(lent)), env(parse_env(environment)),
      volumes(cache ? &cache->volumes : nullptr),
      known_fillets(cache ? cache->corrected_fillets : std::vector<CorrectedFillet>()) {}

std::optional<CompileResult> DocumentCompiler::prepare(::geom::DisplayQuality quality,
                                                       bool with_display, bool with_owners) {
    // Configuration overlay: compile the ACTIVE config's effective features (param
    // overrides + suppression). A config-less doc returns the base list unchanged.
    const auto base = doc.find("features");
    const bool has_features = base != doc.end() && base->is_array();
    auto [active_cfg_name, active_cfg] = resolve_active_config(doc);
    result.active_configuration = active_cfg_name;
    const auto overlays = [&](const char* kind) {
        const auto it = active_cfg->find(kind);
        return it != active_cfg->end() && it->is_object() && !it->empty();
    };
    if (has_features && (!active_cfg || !(overlays("param_overrides") || overlays("suppressions")))) {
        features_ = &*base;
    } else {
        configured_features_ = has_features ? config_effective_features(*base, active_cfg)
                                            : json::array();
        features_ = &configured_features_;
    }
    const json& features = *features_;

    // ------------------------------------------ incremental-rebuild cache probe
    // Hash compile inputs into a prefix chain (including refine's suffix dependency).
    // An identical chain and appearance returns the whole previous result; otherwise
    // compile restores the deepest matching prefix. Eligible downstream features are
    // checked separately against their cached inputs before their loop iteration.
    const std::size_t n_features = features.size();
    active_features = n_features;
    if (doc.contains("rollback_after") && doc["rollback_after"].is_string()) {
        const std::string bar = doc["rollback_after"].get<std::string>();
        if (bar == "start") active_features = 0;
        else for (std::size_t i = 0; i < n_features; ++i) {
            if (features[i].is_object() && features[i].value("id", std::string()) == bar) {
                active_features = i + 1;
                break;
            }
        }
    }
    g_cc_compiles.fetch_add(1, std::memory_order_relaxed);
    if (cache && n_features > 0 && n_features <= kCompileCacheMaxFeatures) {
        chain = cc_chain(doc, features, env_json, result.active_configuration, quality,
                         with_display, with_owners);
        // (a) FULL match — same env/config/features and same appearances (they bake into
        // the post-loop AICM colors) -> serve the whole previous result.
        const uint64_t full_key = cc_full_key(doc, chain.back());
        if (cache->last_result && cache->full_key == full_key &&
            cache->chain == chain &&
            (!with_owners ||
             cache->last_result->shape_face_owners.size() == cache->last_result->shapes.size())) {
            CompileResult out = *cache->last_result;
            for (FeatureStatus& fst : out.statuses)
                fst.reused = !fst.rolled_back;
            out.features_reused = static_cast<int>(active_features);
            out.features_executed = 0;
            g_cc_full_hits.fetch_add(1, std::memory_order_relaxed);
            g_cc_features_reused.fetch_add(active_features, std::memory_order_relaxed);
            return out;
        }
    }
    watch = std::make_shared<BuildWatch>(doc.value("name", std::string()), active_features);
    return std::nullopt;
}

CompileResult DocumentCompiler::compile(::geom::DisplayQuality quality,
                                         bool with_display, bool with_owners) {
    // Face/edge ownership is tracked for the host owner_map (display) or for a component
    // owner lookup (with_owners); a plain geometry-only component compile skips it.
    const bool attribute_owners = with_display || with_owners;
    const MeasureOnce measure_once;
    const ::geom::CutMemory cut_memory;

    // --- post-compile solid sanity (Bug N2) -------------------------------------
    // A deep feature tree could silently commit a B-rep with INVERTED shell
    // orientation: VolumeProperties returns a NEGATIVE mass, mass/CoM/inertia all
    // come out wrong, yet every feature reported ok:true with no geometry-check
    // issue. A committed solid must NEVER have negative volume. After a feature
    // produces/updates a solid we validate it here:
    //   1. measure the signed volume.
    //   2. if >= 0 (and finite) it is fine — return unchanged.
    //   3. if NEGATIVE, try to HEAL the orientation:
    //        a. ShapeFix_Solid (re-orients shells so the solid encloses a positive
    //           volume — the kosher fix), then
    //        b. as a fallback, Reversed() (flip the whole solid's orientation),
    //      re-measuring after each. The first that yields a positive volume wins
    //      and REPLACES the stored shape (with a status.warning recording the heal).
    //   4. if neither heals it, FAIL the feature LOUDLY (caught by the per-feature
    //      try/catch -> error status). Never silently commit the corrupt solid.
    // Returns true on a healed solid (so the caller can flag a warning); false when
    // the solid was already valid. Throws when the solid is invalid AND unhealable.
    auto sanitize_solid = [&](const std::string& sid, const std::string& fname) -> bool {
        auto rit = results.find(sid);
        if (rit == results.end() || !std::holds_alternative<SolidResult>(*rit->second))
            return false;
        // SURFACE (open sheet) bodies have no meaningful enclosed volume — the signed
        // value VolumeProperties returns for an open shell is not an inversion signal.
        // Skip them; only closed SOLID bodies are validated for negative volume.
        auto kit = body_kinds.find(sid);
        if (kit != body_kinds.end() && kit->second == "surface") return false;
        TopoDS_Shape& shape = std::get<SolidResult>(*rit->second).shape;
        if (shape.IsNull()) return false;

        auto signed_vol = [&](const TopoDS_Shape& s) { return volumes.mass(s); };
        const double v0 = signed_vol(shape);
        // A finite, non-negative volume is healthy. (A zero-volume body is its own
        // problem handled by the producing branch; we only police NEGATIVE here.)
        if (std::isfinite(v0) && v0 >= 0.0) return false;

        // --- try to heal an inverted solid back to a positive volume ---
        // Candidate 1: ShapeFix_Solid (proper shell re-orientation).
        try {
            if (shape.ShapeType() == TopAbs_SOLID) {
                ShapeFix_Solid sfx(TopoDS::Solid(shape));
                sfx.Perform();
                TopoDS_Shape fixed = sfx.Solid();
                if (!fixed.IsNull()) {
                    double v = signed_vol(fixed);
                    if (std::isfinite(v) && v > 0.0) { shape = fixed; return true; }
                }
            }
        } catch (...) { /* fall through to the orientation flip */ }
        // Candidate 2: flip the whole solid's orientation (Reversed). This directly
        // un-inverts a solid whose shells are inside-out.
        try {
            TopoDS_Shape rev = shape.Reversed();
            if (!rev.IsNull()) {
                double v = signed_vol(rev);
                if (std::isfinite(v) && v > 0.0) { shape = rev; return true; }
            }
        } catch (...) { /* unhealable -> error below */ }

        // Unhealable: refuse to commit a negative-volume solid.
        throw std::runtime_error(
            "feature " + (fname.empty() ? sid : fname) +
            " produced an inverted/invalid solid (negative volume " +
            std::to_string(v0) + " mm^3) — refusing to commit a corrupt B-rep");
    };

    // Incremental owner maps — rebuilt only for solids produced by executed
    // features; restored from the checkpoint for the reused prefix.
    OwnerTopoMap face_owners, edge_owners;
    // Status chain as shared_ptrs so capture_ckpt does not re-copy prior statuses.
    std::vector<std::shared_ptr<const FeatureStatus>> status_ptrs;

    const json empty = json::array();
    const json& features = *features_;
    const std::size_t n_features = features.size();
    const bool use_cache = !chain.empty();
    BuildWatch& progress = *watch;
    std::size_t start_at = 0;
    // Content-addressed checkpoint lookup over the current history and its branch pool.
    std::unordered_map<uint64_t, std::shared_ptr<const CompileCkpt>> snap_by_hash;
    if (use_cache) {
        for (const auto& snap : cache->snaps)
            if (snap && snap->chain_hash) snap_by_hash.emplace(snap->chain_hash, snap);
        for (const auto& [hash, snap] : cache->branch_snaps) snap_by_hash.emplace(hash, snap);
    }
    auto find_snap = [&](uint64_t hash) -> std::shared_ptr<const CompileCkpt> {
        auto it = snap_by_hash.find(hash);
        return it == snap_by_hash.end() ? nullptr : it->second;
    };
    std::shared_ptr<const CompileCkpt> known_snap;
    std::unordered_set<const void*> cached_shapes;  // the bodies taken over from the cache
    const auto keep_cached = [&](const FeatureResultPtr& value) {
        const auto* solid = value ? std::get_if<SolidResult>(value.get()) : nullptr;
        if (solid && !solid->shape.IsNull()) cached_shapes.insert(solid->shape.TShape().get());
    };
    if (use_cache) {
        // (b) PREFIX match — the deepest i whose state chain[i] has a checkpoint, on the
        // current history or a recently left branch. The chain hash folds every earlier
        // input, so one equality proves the whole prefix.
        std::size_t match = 0;
        for (std::size_t i = std::min(chain.size() - 1, active_features); i > 0; --i) {
            if ((known_snap = find_snap(chain[i]))) {
                match = i;
                break;
            }
        }
        if (match > 0) {
            const CompileCkpt& ck = *known_snap;
            results.clear();
            ck.results.for_each([&](const auto& key, const auto& value) {
                results.put_shared(key, value);
                keep_cached(value);
            });
            consumed = ck.consumed.restore();
            superseded_by = ck.superseded_by.restore();
            solid_order = ck.solid_order.restore();
            body_kinds = ck.body_kinds.restore();
            source_of = ck.source_of.restore();
            tool_body_of = ck.tool_body_of.restore();
            feature_op_of = ck.feature_op_of.restore();
            seen_names = ck.seen_names.restore();
            sheet_bases = ck.sheet_bases;
            bend_records = ck.bend_records;
            import_cache = ck.import_cache;
            face_owners = ck.face_owners.restore();
            edge_owners = ck.edge_owners.restore();
            status_ptrs = ck.statuses.restore();
            result.statuses.clear();
            result.statuses.reserve(status_ptrs.size());
            for (const auto& sp : status_ptrs) {
                FeatureStatus fst = *sp;
                fst.reused = true;
                result.statuses.push_back(std::move(fst));
            }
            result.tool_recs.clear();
            result.tool_recs.reserve(ck.tool_recs.size());
            for (const auto& tool : ck.tool_recs.restore()) result.tool_recs.push_back(*tool);
            result.weld_members = ck.weld_members;
            result.sheet_metal_flat = ck.sheet_metal_flat;
            start_at = match;
            // The features still to run get the bodies as they left them, mesh and all.
            std::vector<TopoDS_Shape> live;
            for (const std::string& sid : solid_order)
                if (!consumed.count(sid)) live.push_back(std::get<SolidResult>(*results.at(sid)).shape);
            cache->past_meshes.bring_back(live);
        }
    }
    // Checkpoints for THIS compile: the reused prefix is carried forward by pointer;
    // each executed feature appends its own snapshot at the end of its iteration.
    // A truncated compile (rollback_after / compile_through) must also KEEP suffix
    // snaps past the bar: interactive sketch sessions otherwise wipe every
    // independent downstream checkpoint, and sketch_exit rebuilds them cold.
    std::vector<std::shared_ptr<const CompileCkpt>> new_snaps;
    if (use_cache) {
        const std::size_t snap_slots = n_features + 1;
        new_snaps.resize(snap_slots);
        for (std::size_t i = 1; i <= start_at && i < chain.size(); ++i)
            new_snaps[i] = find_snap(chain[i]);
        // A truncated compile keeps every known state of the unchanged suffix, so a
        // roll-forward restores it instead of rebuilding it.
        if (active_features < n_features)
            for (std::size_t i = active_features + 1; i <= n_features && i < chain.size(); ++i)
                new_snaps[i] = find_snap(chain[i]);
    }
    // Feature order for "the earliest feature wins" when several source faces merge into one
    // (UnifySameDomain). A split piece "<fid>#k" ranks as its feature.
    std::unordered_map<std::string, std::size_t> feature_rank;
    for (std::size_t i = 0; i < n_features; ++i)
        if (features[i].is_object())
            feature_rank.emplace(features[i].value("id", std::string()), i);
    auto owner_before = [&](const std::string& a, const std::string& b) {
        auto rank = [&](const std::string& o) {
            auto it = feature_rank.find(o.substr(0, o.find('#')));
            return it == feature_rank.end() ? n_features : it->second;
        };
        const std::size_t ra = rank(a), rb = rank(b);
        return ra != rb ? ra < rb : a < b;
    };
    // Attribute one topology kind of solid `sid` against its source solid. A source face/edge
    // passes its owner to every image it has in the new solid: itself when untouched, or what
    // the feature's recorded op histories (booleans, UnifySameDomain, fillet/chamfer) say it
    // was Modified into. Anything not reached is GENERATED by this feature (blend faces, boss
    // walls, cut walls) and owned by `sid`. When no recorded history reaches the new solid at
    // all (an op without a history hook, or a post-pass that rebuilt every TShape) the fallback
    // is underlying-geometry identity: same Geom_Surface/Geom_Curve handle at the same location.
    auto attribute = [&](const TopTools_IndexedMapOfShape& src_map,
                         const TopTools_IndexedMapOfShape& new_map,
                         const TopologyOwners* src_owners, const std::string& src,
                         const std::string& sid, TopAbs_ShapeEnum kind,
                         const std::vector<Handle(BRepTools_History)>& histories) {
        std::vector<std::string> best(static_cast<std::size_t>(new_map.Extent()) + 1);
        auto offer = [&](int j, const std::string& owner) {
            std::string& cur = best[static_cast<std::size_t>(j)];
            if (cur.empty() || owner_before(owner, cur)) cur = owner;
        };
        auto owner_of = [&](int pi) -> const std::string& {
            return src_owners && pi <= src_owners->size() ? (*src_owners)[pi] : src;
        };
        bool traced = false;
        for (int pi = 1; pi <= src_map.Extent(); ++pi) {
            TopTools_ListOfShape images;
            ::geom::op_history_images(src_map.FindKey(pi), histories, images);
            for (TopTools_ListIteratorOfListOfShape it(images); it.More(); it.Next())
                if (const int j = new_map.FindIndex(it.Value()); j > 0) {
                    offer(j, owner_of(pi));
                    traced = true;
                }
        }
        if (histories.empty() || !traced) {
            // Geometry-identity fallback keyed by (Geom handle, location).
            auto geom_key = [kind](const TopoDS_Shape& s, TopLoc_Location& loc) -> const void* {
                if (kind == TopAbs_FACE) {
                    Handle(Geom_Surface) g = BRep_Tool::Surface(TopoDS::Face(s), loc);
                    return g.get();
                }
                const TopoDS_Edge& e = TopoDS::Edge(s);
                if (BRep_Tool::Degenerated(e)) return nullptr;
                double f = 0.0, l = 0.0;
                Handle(Geom_Curve) g = BRep_Tool::Curve(e, loc, f, l);
                return g.get();
            };
            std::multimap<const void*, std::pair<TopLoc_Location, int>> by_geom;
            for (int pi = 1; pi <= src_map.Extent(); ++pi) {
                TopLoc_Location loc;
                if (const void* g = geom_key(src_map.FindKey(pi), loc))
                    by_geom.emplace(g, std::make_pair(loc, pi));
            }
            for (int j = 1; j <= new_map.Extent(); ++j) {
                if (!best[static_cast<std::size_t>(j)].empty()) continue;
                TopLoc_Location loc;
                const void* g = geom_key(new_map.FindKey(j), loc);
                if (!g) continue;
                auto [lo, hi] = by_geom.equal_range(g);
                for (auto it = lo; it != hi; ++it)
                    if (it->second.first.IsEqual(loc)) offer(j, owner_of(it->second.second));
            }
        }
        best.erase(best.begin());
        for (std::string& o : best)
            if (o.empty()) o = sid;
        return std::make_shared<const TopologyOwners>(best);
    };
    // Owner attribution for one solid id against source_of[sid]. Idempotent —
    // re-running for a re-executed solid overwrites face_owners[sid]/edge_owners[sid]. The
    // checkpoint carries only the resulting maps; histories never outlive their feature.
    auto update_owners_for = [&](const std::string& sid,
                                 const std::vector<Handle(BRepTools_History)>& histories) {
        auto rit = results.find(sid);
        if (rit == results.end() || !std::holds_alternative<SolidResult>(*rit->second))
            return;
        const TopoDS_Shape& shape = std::get<SolidResult>(*rit->second).shape;
        if (shape.IsNull()) return;
        TopTools_IndexedMapOfShape fm, em;
        TopExp::MapShapes(shape, TopAbs_FACE, fm);
        TopExp::MapShapes(shape, TopAbs_EDGE, em);
        const std::string src = source_of.count(sid) ? source_of[sid] : std::string();
        const bool has_src = !src.empty() && results.count(src) &&
                             std::holds_alternative<SolidResult>(*results.at(src)) &&
                             !std::get<SolidResult>(*results.at(src)).shape.IsNull();
        TopTools_IndexedMapOfShape sfm, sem;
        if (has_src) {
            const TopoDS_Shape& ss = std::get<SolidResult>(*results.at(src)).shape;
            TopExp::MapShapes(ss, TopAbs_FACE, sfm);
            TopExp::MapShapes(ss, TopAbs_EDGE, sem);
        }
        auto owners_of = [&](const OwnerTopoMap& m) -> const TopologyOwners* {
            auto it = m.find(src);
            return it == m.end() ? nullptr : it->second.get();
        };
        auto fo = attribute(sfm, fm, owners_of(face_owners), src, sid, TopAbs_FACE, histories);
        auto eo = attribute(sem, em, owners_of(edge_owners), src, sid, TopAbs_EDGE, histories);
        face_owners[sid] = std::move(fo);
        edge_owners[sid] = std::move(eo);
    };

    auto capture_ckpt = [&](std::size_t after_idx) {
        if (!use_cache) return;
        auto ck = std::make_shared<CompileCkpt>();
        const auto& prev = previous_or_empty(new_snaps[after_idx - 1]);
        ck->results.capture(results, prev.results);
        ck->consumed.capture(consumed, prev.consumed);
        ck->superseded_by.capture(superseded_by, prev.superseded_by);
        ck->solid_order.capture(solid_order, prev.solid_order);
        ck->body_kinds.capture(body_kinds, prev.body_kinds);
        ck->source_of.capture(source_of, prev.source_of);
        ck->tool_body_of.capture(tool_body_of, prev.tool_body_of);
        ck->feature_op_of.capture(feature_op_of, prev.feature_op_of);
        ck->seen_names.capture(seen_names, prev.seen_names);
        ck->sheet_bases = sheet_bases;
        ck->bend_records = bend_records;
        ck->import_cache = import_cache;
        ck->statuses.capture(status_ptrs, prev.statuses);
        // Transforms can move an earlier tool in place. Only share slots that
        // still have the same identity, operation, location and orientation.
        std::vector<std::shared_ptr<const ToolRec>> tool_recs;
        tool_recs.reserve(result.tool_recs.size());
        for (const auto& tr : result.tool_recs) {
            const auto i = tool_recs.size();
            const auto* old = i < prev.tool_recs.size() ? prev.tool_recs[i].get() : nullptr;
            if (old && old->feature_id == tr.feature_id && old->role == tr.role && old->tool == tr.tool)
                tool_recs.push_back(prev.tool_recs[i]);
            else
                tool_recs.push_back(std::make_shared<const ToolRec>(tr));
        }
        ck->tool_recs.capture(tool_recs, prev.tool_recs);
        ck->weld_members = result.weld_members;
        ck->sheet_metal_flat = result.sheet_metal_flat;
        ck->face_owners.capture(face_owners, prev.face_owners);
        ck->edge_owners.capture(edge_owners, prev.edge_owners);
        if (after_idx > 0 && after_idx - 1 < n_features)
            ck->feature_content_hash = cc_hash_feature(features[after_idx - 1], 0);
        if (after_idx < chain.size()) {
            ck->chain_hash = chain[after_idx];
            ck->parent_hash = chain[after_idx - 1];
        }
        new_snaps[after_idx] = std::move(ck);
    };
    // A changed prefix does not imply that every later feature depends on it.
    // Index the old checkpoints by feature id, but replay only features whose
    // complete inputs and side effects are known: sketches/planes, mode=new
    // solids (sweep/extrude/revolve/loft/primitives). The chain seed must still
    // match (environment, configuration, quality and compile mode).
    // Index known states by their last feature id: the current history first, then
    // recently left branches (the suffix past a rolled-back preview of an earlier edit).
    std::unordered_map<std::string, const CompileCkpt*> old_feature_index;
    if (use_cache && !cache->chain.empty() && chain.front() == cache->chain.front()) {
        auto index = [&](const std::shared_ptr<const CompileCkpt>& snap) {
            if (!snap || !snap->statuses.size()) return;
            old_feature_index.emplace(snap->statuses.back()->id, snap.get());
        };
        for (std::size_t i = 1; i < cache->snaps.size(); ++i) index(cache->snaps[i]);
        for (auto it = cache->branch_order.rbegin(); it != cache->branch_order.rend(); ++it) {
            auto snap = cache->branch_snaps.find(*it);
            if (snap != cache->branch_snaps.end()) index(snap->second);
        }
    }
    result.features_reused = static_cast<int>(start_at);
    result.features_executed = 0;

    auto reuse_independent = [&](const json& raw, const json& feat,
                                 const std::string& id, const std::string& type) {
        auto ix = old_feature_index.find(id);
        if (ix == old_feature_index.end() || results.count(id)) return false;
        const CompileCkpt& after = *ix->second;
        const std::size_t i = after.statuses.size() - 1;
        std::shared_ptr<const CompileCkpt> before_snap;
        if (i > 0) {
            before_snap = find_snap(after.parent_hash);
            if (!before_snap || before_snap->statuses.size() != i) return false;
        }
        const CompileCkpt* before = before_snap.get();
        // Prefer the snap's own content hash (survives a changed prefix). Fall back
        // to the chained hash for checkpoints restored from older cache.ckpt blobs.
        const uint64_t content = cc_hash_feature(raw, 0);
        const bool content_ok = after.feature_content_hash != 0
            ? after.feature_content_hash == content
            : cc_hash_feature(raw, after.parent_hash) == after.chain_hash;
        if (!content_ok || !after.statuses.back()->ok || after.statuses.back()->rolled_back)
            return false;
        const auto* saved_row = after.results.find(id);
        if (!saved_row || !*saved_row) return false;
        const FeatureResultPtr& saved = *saved_row;
        const std::string fname = raw.value("name", id);
        auto same_input = [&](const std::string& input) {
            if (input.empty() || !before) return false;
            auto old = before->results.find(input);
            auto now = results.find(input);
            return old && now != results.end() && *old == now->second;
        };
        const auto* tool = after.tool_body_of.find(id);
        const auto* op = after.feature_op_of.find(id);
        const std::size_t tools_before = before ? before->tool_recs.size() : 0;
        auto standalone_solid = [&]() {
            return std::holds_alternative<SolidResult>(*saved) &&
                   !after.source_of.find(id) &&
                   after.tool_recs.size() == tools_before + 1 &&
                   after.tool_recs.back()->feature_id == id;
        };
        bool eligible = false;
        bool restore_solid = false;
        if (type == "sketch3d") {
            eligible = std::holds_alternative<Sketch3DResult>(*saved);
        } else if (type == "plane" && feat.value("method", std::string("offset")) == "point_normal") {
            // Only literal origins; datum/vertex selectors depend on upstream geometry.
            auto origin = feat.find("origin");
            eligible = origin != feat.end() && origin->is_array() && origin->size() >= 3 &&
                       (*origin)[0].is_number() && (*origin)[1].is_number() &&
                       (*origin)[2].is_number() && std::holds_alternative<PlaneResult>(*saved);
        } else if (type == "sketch") {
            auto plane = feat.find("plane");
            eligible = plane != feat.end() && plane->is_string() &&
                       same_input(plane->get<std::string>()) &&
                       std::holds_alternative<SketchResult>(*saved);
        } else if (type == "sweep" && solid_mode(feat, "boss") == "new") {
            // An edge can now resolve against a different live descendant even if
            // the picked ancestor is unchanged. Resolve it again on prefix edits.
            auto same_wire = [&](const json& ref) {
                return !edge_ref(ref) && same_input(selector_owner_id(ref));
            };
            auto path = feat.find("path");
            auto profile = feat.find("profile");
            eligible = before && path != feat.end() && profile != feat.end() &&
                       same_wire(*path) &&
                       same_input(profile_sketch_id(*profile)) &&
                       standalone_solid() && tool && op;
            auto guides = feat.find("guides");
            if (eligible && guides != feat.end() && guides->is_array())
                for (const json& guide : *guides)
                    if (!same_wire(guide)) eligible = false;
            restore_solid = eligible;
        } else if ((type == "extrude" || type == "revolve") && solid_mode(feat, "new") == "new") {
            auto profile = feat.find("profile");
            // A picked face can change with a later feature even when its original owner
            // is unchanged. Only reuse sketch profiles.
            eligible = before && profile != feat.end() && !picks_model_face(*profile) &&
                       same_input(profile_sketch_id(*profile)) &&
                       standalone_solid() && tool && op;
            // A model edge can move with any earlier feature, so it is resolved again.
            if (eligible && type == "revolve" && feat.contains("axis"))
                eligible = !edge_ref(feat["axis"]) && same_input(selector_owner_id(feat["axis"]));
            restore_solid = eligible;
        } else if (type == "loft" && solid_mode(feat, "new") == "new") {
            auto sections = feat.find("sections");
            eligible = before && sections != feat.end() && sections->is_array() &&
                       sections->size() >= 2 && standalone_solid() &&
                       tool && op;
            if (eligible) {
                for (const json& section : *sections) {
                    // A face can be modified by a later cut even when its
                    // original owner is unchanged. Only reuse sketch sections.
                    if ((section.is_object() && section.value("kind", std::string()) != "region") ||
                        !same_input(selector_owner_id(section))) {
                        eligible = false;
                        break;
                    }
                }
            }
            restore_solid = eligible;
        } else if ((type == "box" || type == "cylinder" || type == "sphere" ||
                    type == "cone" || type == "torus") &&
                   solid_mode(feat, "boss") == "new") {
            // Standalone primitives have no upstream geometry inputs.
            eligible = standalone_solid();
            restore_solid = eligible;
        }
        if (!eligible) return false;
        FeatureStatus reused = *after.statuses.back();
        const bool was_duplicate = !fname.empty() && before && before->seen_names.find(fname);
        const bool is_duplicate = !fname.empty() && seen_names.count(fname);
        if (was_duplicate != is_duplicate) {
            const std::string note = "duplicate feature name '" + fname + "' in this document";
            if (was_duplicate) {
                const std::string suffix = "; " + note;
                if (reused.warning == note) reused.warning.clear();
                else if (reused.warning.size() >= suffix.size() &&
                         reused.warning.compare(reused.warning.size() - suffix.size(),
                                                suffix.size(), suffix) == 0)
                    reused.warning.erase(reused.warning.size() - suffix.size());
                else
                    return false;  // Do not guess at an unfamiliar cached warning.
            } else {
                reused.warning = reused.warning.empty() ? note : reused.warning + "; " + note;
            }
        }

        results.put_shared(id, saved);
        keep_cached(saved);
        if (!fname.empty()) seen_names.insert(fname);
        if (restore_solid) {
            cache->past_meshes.bring_back({std::get<SolidResult>(*saved).shape});
            solid_order.push_back(id);
            if (tool) tool_body_of[id] = *tool;
            if (op) feature_op_of[id] = *op;
            result.tool_recs.push_back(*after.tool_recs.back());
            if (const auto* fo = after.face_owners.find(id)) face_owners[id] = *fo;
            if (const auto* eo = after.edge_owners.find(id)) edge_owners[id] = *eo;
        }
        if (was_duplicate != is_duplicate) {
            reused.reused = false;
            status_ptrs.push_back(std::make_shared<const FeatureStatus>(reused));
        } else {
            status_ptrs.push_back(after.statuses.back());
        }
        reused.reused = true;
        result.statuses.push_back(std::move(reused));
        return true;
    };

    const auto _loop_t0 = std::chrono::steady_clock::now();
    for (std::size_t _fi = start_at; _fi < active_features; ++_fi) {
        const json& raw = features[_fi];
        // Accept the host's canonical {params,refs} shape OR the simplified flat
        // shape, normalizing to flat so the compilers below read either (see
        // normalize_feature above / contracts/doc_schema.md schema convergence).
        json feat = normalize_feature(raw);
        const std::string id = feat.value("id", std::string("?"));
        const std::string type = feat.value("type", std::string(""));
        progress.feature(_fi + 1, id, type, feat.value("name", std::string()));

        if (!raw.value("suppressed", false) && !feat.value("suppressed", false) &&
            reuse_independent(raw, feat, id, type)) {
            ++result.features_reused;
            capture_ckpt(_fi + 1);
            continue;
        }
        ++result.features_executed;

        FeatureStatus st;
        st.id = id;
        st.type = type;
        // Per-feature rebuild timing (surfaced in ops_response.feature_status[].ms). Cheap:
        // one steady_clock read per feature — feature compiles are milliseconds-scale.
        const auto _feat_t0 = std::chrono::steady_clock::now();

        // A SUPPRESSED feature contributes no geometry but is OK (mirrors the Python
        // compiler: status ok, no body, topology unchanged). Skip it cleanly.
        if (raw.value("suppressed", false) || feat.value("suppressed", false)) {
            st.ok = true;
            status_ptrs.push_back(std::make_shared<const FeatureStatus>(st));
            result.statuses.push_back(std::move(st));
            capture_ckpt(_fi + 1);
            continue;
        }

        // Solid ids already committed before this feature ran — anything pushed past
        // this mark is a body THIS feature produced, validated post-compile (Bug N2).
        const std::size_t solids_before = solid_order.size();
        const std::size_t tool_recs_before = result.tool_recs.size();  // cut warnings below
        // ALIVE (surviving, not-yet-consumed) solids before this feature ran. Used by the
        // systemic "no silent vanish / null body / emptied document" backstop below (Bug
        // B6 class): a modifying feature (fillet/chamfer/sweep/cut/...) that CONSUMES the
        // only body but produces nothing must never silently leave the document empty.
        std::size_t alive_before = 0;
        for (const std::string& s : solid_order)
            if (!consumed.count(s)) ++alive_before;
        // Snapshot the CONSUMED set so the systemic backstop can ROLL IT BACK before it
        // throws. The per-branch guards all throw BEFORE they mutate `consumed`/
        // `solid_order`, so an erroring feature leaves the prior body intact. The backstop
        // runs AFTER the branch already committed (it is a last-resort net for a degenerate
        // result a branch's own guard missed), so a bare throw there would have ORPHANED
        // the body this feature consumed — restoring `consumed` keeps the prior body alive
        // in the surviving-bodies tessellation (the feature simply fails, geometry intact).
        const std::set<std::string> consumed_snapshot = consumed;
        left_apart.clear();
        const bool fillet_had_result = type == "fillet" && results.count(id) != 0;
        // Record the op histories of THIS feature's geom ops (owner attribution below).
        const ::geom::OpHistoryScope op_histories(attribute_owners);
        // Collects the refs this feature re-binds by geometry match (reported just below the
        // per-feature try/catch). Declared here so every resolve() inside the compile is seen.
        chudware::doc::RebindScope rebind_notes;

        // Per-feature compile wrapped so an OCCT/eval throw becomes an error status,
        // never a crash (compile_document never-raises contract).
        try {
            for (const char* key : {id.c_str(), "*"})
                if (const auto stop = stopped.find(key); stop != stopped.end())
                    throw std::runtime_error(stop->second);
            progress.fault_for_testing();
            resolve_near_exprs(feat, env);
            if (type == "scad") {
                build_scad(raw, id, st);
            } else if (type == "sketch") {
                build_sketch(feat, id, st);
            } else if (type == "sketch3d") {
                build_sketch3d(feat, id, st);
            } else if (type == "plane") {
                build_plane(feat, id, st);
            } else if (type == "axis") {
                build_axis(feat, id, st);
            } else if (type == "point") {
                build_point(feat, id, st);
            } else if (type == "csys") {
                build_csys(feat, id, st);
            } else if (type == "helix") {
                build_helix(feat, id, st);
            } else if (type == "loft") {
                build_loft(feat, id, st);
            } else if (type == "box" || type == "cylinder" || type == "sphere" ||
                       type == "cone" || type == "torus") {
                build_primitive(feat, id, type, st);
            } else if (type == "import") {
                build_import(feat, raw, id, st);
            } else if (type == "split") {
                build_split(feat, id, st);
            } else if (type == "extrude") {
                build_extrude(feat, id, st, features, _fi);
            } else if (type == "revolve") {
                build_revolve(feat, id, st);
            } else if (type == "sweep") {
                build_sweep(feat, id, st);
            } else if (type == "rib") {
                build_rib(feat, id, st);
            } else if (type == "boolean") {
                build_boolean(feat, id, st);
            } else if (type == "fillet" || type == "chamfer") {
                build_fillet_or_chamfer(feat, id, type, st, op_histories);
            } else if (type == "linear_pattern") {
                build_linear_pattern(feat, id, st);
            } else if (type == "circular_pattern") {
                build_circular_pattern(feat, id, st);
            } else if (type == "mirror") {
                build_mirror(feat, id, type, st);
            } else if (type == "transform") {
                build_transform(feat, id, type, st);
            } else if (type == "refine") {
                build_refine(feat, id, st, features, _fi, n_features, active_features);
            } else if (type == "heal") {
                build_heal(feat, id, type, st);
            } else if (type == "hole") {
                build_hole(feat, id, type, st);
            } else if (type == "bolt_circle") {
                build_bolt_circle(feat, id, type, st);
            } else if (type == "shell") {
                build_shell(feat, id, st);
            } else if (type == "draft") {
                build_draft(feat, id, st);
            } else if (type == "sm_base_flange") {
                build_sm_base_flange(feat, id, st);
            } else if (type == "sm_edge_flange" || type == "sm_hem" ||
                       type == "sm_jog") {
                build_edge_flange_or_hem(feat, id, type, st);
            } else if (type == "sm_flat_pattern") {
                build_sm_flat_pattern(id, st);
            } else if (type == "weld_member") {
                build_weld_member(feat, id, st);
            } else if (type == "weld_end_cap" || type == "weld_gusset") {
                build_weld_end(feat, id, type, st);
            } else if (type == "surf_planar") {
                build_surf_planar(feat, id, st);
            } else if (type == "surf_extrude") {
                build_surf_extrude(feat, id, st);
            } else if (type == "surf_revolve") {
                build_surf_revolve(feat, id, st);
            } else if (type == "surf_sweep") {
                build_surf_sweep(feat, id, st);
            } else if (type == "surf_loft") {
                build_surf_loft(feat, id, st);
            } else if (type == "surf_ruled") {
                build_surf_ruled(feat, id, st);
            } else if (type == "surf_offset") {
                build_surf_offset(feat, id, st);
            } else if (type == "surf_fill" || type == "surf_boundary") {
                build_surface_patch(feat, id, type, st);
            } else if (type == "surf_knit") {
                build_surf_knit(feat, id, st);
            } else if (type == "surf_delete_face") {
                build_surf_delete_face(feat, id, st);
            } else if (type == "surf_untrim") {
                build_surf_untrim(feat, id, st);
            } else if (type == "surf_trim") {
                build_surf_trim(feat, id, st);
            } else if (type == "surf_replace_face") {
                build_surf_replace_face(feat, id, st);
            } else if (type == "surf_thicken") {
                build_surf_thicken(feat, id, st);
            } else if (type == "thread") {
                build_thread(feat, id, st);
            } else if (type == "text") {
                build_text(feat, id, st);
            } else {
                // Forward-tolerant: an unknown feature type errors but the rebuild
                // continues (mirrors the Python's "no compiler for type" path).
                throw std::runtime_error("no compiler for feature type '" + type + "'");
            }

            // Bug N2 — no committed solid may have negative volume. Validate (and, if
            // possible, heal) every solid body THIS feature produced. An unhealable
            // inverted solid throws here -> the per-feature catch turns it into a loud
            // error status instead of silently committing a corrupt B-rep.
            for (std::size_t k = solids_before; k < solid_order.size(); ++k) {
                const std::string& nsid = solid_order[k];
                if (consumed.count(nsid)) continue;  // already superseded in this iteration
                if (sanitize_solid(nsid, raw.value("name", id)))
                    st.warning = st.warning.empty()
                        ? std::string("healed an inverted solid (shell orientation fixed)")
                        : (st.warning + "; healed an inverted solid (shell orientation fixed)");
            }

            // -- SYSTEMIC BACKSTOP (Bug B6 class): no feature may VANISH or silently
            // empty the document. The per-branch guards above each catch their own
            // degenerate case (fillet open-shell S2, sweep zero-volume N-9, buried boss,
            // ...), but a NEW branch (or an OCCT quirk a branch's guard missed) could
            // still (a) commit a NULL / face-less B-rep, or (b) consume the only body and
            // leave the document with ZERO solids. This final, branch-independent check
            // turns BOTH into a LOUD error status (caught just below) instead of a silent
            // "document has no bodies" surfacing later in eval_mass / eval_check. It is
            // deliberately TRIGGERED ONLY by a null/empty RESULT or a was-non-empty ->
            // now-empty transition (never a blanket volume/shape rule) so it cannot reject
            // a valid feature (e.g. a legitimate concave-edge fillet that grows volume).
            {
                // On a violation, RESTORE the pre-feature topology bookkeeping
                // (`consumed` set + `solid_order` length) so the prior body stays alive in
                // the surviving-bodies tessellation, THEN throw -> the per-feature catch
                // records a loud error status. Without this restore the failing feature
                // would orphan the body it had already consumed.
                auto fail_backstop = [&](const std::string& msg) {
                    consumed = consumed_snapshot;
                    if (solid_order.size() > solids_before)
                        solid_order.resize(solids_before);
                    throw std::runtime_error(msg);
                };
                // (a) Any SOLID this feature produced (and did not itself supersede) must
                //     be a real, non-empty B-rep. A null shape or a zero-face shell is a
                //     degenerate commit — fail loudly rather than ship an empty body that
                //     later reads as "no bodies".
                for (std::size_t k = solids_before; k < solid_order.size(); ++k) {
                    const std::string& nsid = solid_order[k];
                    if (consumed.count(nsid)) continue;
                    auto rit = results.find(nsid);
                    if (rit == results.end() ||
                        !std::holds_alternative<SolidResult>(*rit->second))
                        continue;
                    const TopoDS_Shape& sh = std::get<SolidResult>(*rit->second).shape;
                    // An import may legitimately carry reference curves/points (a STEP's
                    // construction wires, a DXF of open lines): face-less but not empty.
                    const bool imported_reference =
                        type == "import" && !sh.IsNull() &&
                        (TopExp_Explorer(sh, TopAbs_EDGE).More() ||
                         TopExp_Explorer(sh, TopAbs_VERTEX).More());
                    if (sh.IsNull() || (::geom::shape_face_count(sh) == 0 && !imported_reference))
                        fail_backstop(
                            type + " produced an empty/degenerate body (no geometry) — "
                            "refusing to commit a null result that would leave the "
                            "document with a vanished body");
                }
                // (b) A feature that left the document with ZERO alive solids when there
                //     was at least one before has dissolved the part. Prior features'
                //     consumptions are already reflected in alive_before (a body a PRIOR
                //     feature consumed is not counted alive), so the only way alive can
                //     drop to zero here is THIS feature consuming the last alive body
                //     without producing a surviving replacement (features only ever ADD to
                //     the consumed set). This is the was-non-empty -> now-empty trigger;
                //     it never fires on a doc that was already empty, nor on a feature that
                //     produced a valid new body.
                std::size_t alive_after = 0;
                for (const std::string& s : solid_order)
                    if (!consumed.count(s)) ++alive_after;
                if (alive_before > 0 && alive_after == 0)
                    fail_backstop(
                        type + " emptied the document — it removed the last body without "
                        "producing a valid replacement (a dress/sweep/cut must never leave "
                        "zero bodies). Check the feature's size/placement.");
            }
        } catch (const std::exception& ex) {
            st.ok = false;
            st.error = ex.what();
        } catch (...) {
            st.ok = false;
            st.error = "unknown error during feature compile";
        }
        if (!st.ok && type == "fillet") {
            // Even a late sanitation/backstop failure must leave the preceding
            // body available to subsequent features and must not publish a
            // successful-result report for discarded geometry.
            consumed = consumed_snapshot;
            if (solid_order.size() > solids_before) solid_order.resize(solids_before);
            if (!fillet_had_result) {
                results.erase(id);
                source_of.erase(id);
            }
            st.data = nullptr;
            st.warning.clear();
        }

        if (st.ok && !left_apart.empty()) {
            std::string names;
            for (const std::string& other : left_apart)
                names += (names.empty() ? "'" : ", '") + other + "'";
            const std::string note = "joined body '" + (source_of.count(id) ? source_of[id] : "") +
                "' only, as params.body asks; it also touches " + names + ", which stays a "
                "separate body (drop `body` to join every body it touches)";
            st.warning = st.warning.empty() ? note : st.warning + "; " + note;
        }

        // Cut outcome warnings (contracts/feature_params.md "Cut targets and cut warnings").
        // A cut subtracts from ONE body. Say when it split that body, barely touched it, or
        // its tool ran through another live body it left whole: each was a silent wrong-body
        // cut in the HERC rover runs (5 chain plates became 10 solids; holes meant for the
        // frame landed in the last-built hinge barrel). Best effort: never fails the feature.
        if (st.ok && source_of.count(id) && results.count(id) &&
            std::holds_alternative<SolidResult>(*results.at(id))) {
            try {
                std::vector<TopoDS_Shape> cut_tools;
                for (std::size_t k = tool_recs_before; k < result.tool_recs.size(); ++k)
                    if (result.tool_recs[k].feature_id == id &&
                        result.tool_recs[k].role == "cut" && !result.tool_recs[k].tool.IsNull())
                        cut_tools.push_back(result.tool_recs[k].tool);
                const std::string tgt = source_of.at(id);
                auto tit = results.find(tgt);
                if (!cut_tools.empty() && tit != results.end() &&
                    std::holds_alternative<SolidResult>(*tit->second)) {
                    const TopoDS_Shape& before = std::get<SolidResult>(*tit->second).shape;
                    const TopoDS_Shape& after = std::get<SolidResult>(*results.at(id)).shape;
                    std::vector<std::string> notes;
                    auto n_solids = [](const TopoDS_Shape& s) {
                        int n = 0;
                        for (TopExp_Explorer e(s, TopAbs_SOLID); e.More(); e.Next()) ++n;
                        return n;
                    };
                    const int nb = n_solids(before), na = n_solids(after);
                    if (na > nb)
                        notes.push_back("cut split body '" + tgt + "' into " +
                                        std::to_string(na) + " separate solids (was " +
                                        std::to_string(nb) + ") — check it was meant to "
                                        "divide that body");
                    // "Barely": against the smaller of body and tool, so a small hole in a
                    // large plate is not flagged, but a tool that only grazes the body is.
                    const double vb = volumes.mass_or_zero(before);
                    const double va = volumes.mass_or_zero(after);
                    double vt = 0.0;
                    for (const TopoDS_Shape& t : cut_tools) vt += volumes.mass_or_zero(t);
                    if (vb > 0.0 && vt > 0.0 && vb - va < 1e-4 * std::min(vb, vt)) {
                        std::ostringstream os;
                        os.precision(4);
                        os << "cut removed only " << (vb - va) << " mm^3 (<0.01%) of body '"
                           << tgt << "' — the tool barely touches it";
                        notes.push_back(os.str());
                    }
                    // Other live bodies the tool passes through (newest first, at most 3
                    // bbox candidates and 6 booleans, so a many-body part stays cheap).
                    Bnd_Box tool_box;
                    for (const TopoDS_Shape& t : cut_tools) BRepBndLib::Add(t, tool_box);
                    std::vector<std::string> through;
                    int candidates = 0, booleans = 0;
                    // A `boolean` names its own targets and tools (keep_tools leaves the
                    // tool body live, overlapping its own tool by construction).
                    for (auto it = solid_order.rbegin();
                         type != "boolean" && it != solid_order.rend() && candidates < 3; ++it) {
                        const std::string& sid = *it;
                        if (sid == id || consumed.count(sid) || !results.count(sid) ||
                            !std::holds_alternative<SolidResult>(*results.at(sid)))
                            continue;
                        const TopoDS_Shape& other = std::get<SolidResult>(*results.at(sid)).shape;
                        Bnd_Box ob;
                        BRepBndLib::Add(other, ob);
                        if (ob.IsVoid() || tool_box.IsOut(ob)) continue;
                        ++candidates;
                        const double ov_tol = 1e-6 * std::max(1.0, volumes.mass_or_zero(other));
                        for (const TopoDS_Shape& t : cut_tools) {
                            if (booleans >= 6) break;
                            Bnd_Box tb;
                            BRepBndLib::Add(t, tb);
                            if (tb.IsOut(ob)) continue;
                            ++booleans;
                            if (heal_volume(::geom::common(other, t)) > ov_tol) {
                                through.push_back(sid);
                                break;
                            }
                        }
                    }
                    if (!through.empty()) {
                        std::string names;
                        for (const std::string& s : through)
                            names += (names.empty() ? "'" : ", '") + s + "'";
                        notes.push_back("the cut tool also passes through live body " + names +
                                        ", which it did NOT cut: a cut subtracts from one body "
                                        "(here '" + tgt + "'); set params.body to choose it, "
                                        "or add one cut per body");
                    }
                    for (const std::string& n : notes)
                        st.warning = st.warning.empty() ? n : (st.warning + "; " + n);
                }
            } catch (...) {
                // A diagnostic boolean that throws leaves the feature's result untouched.
            }
        }

        // Sliver voids (see drop_sliver_voids) come out of the feature that made them, before
        // a later boolean trips over them.
        if (st.ok && results.count(id) && std::holds_alternative<SolidResult>(*results.at(id))) {
            int slivers = 0;
            double sliver_mm3 = 0.0;
            const TopoDS_Shape& shape = std::get<SolidResult>(*results.at(id)).shape;
            const TopoDS_Shape cleaned = drop_sliver_voids(shape, slivers, sliver_mm3);
            if (slivers > 0) {
                SolidResult replaced = std::get<SolidResult>(*results.at(id));
                replaced.shape = cleaned;
                results[id] = std::move(replaced);
                char vol[32];
                std::snprintf(vol, sizeof vol, "%.2g", sliver_mm3);
                const std::string w = type + " left " + std::to_string(slivers) +
                    " sliver void(s) inside the body (" + vol + " mm^3 in all); removed, as "
                    "later booleans fail on them";
                st.warning = st.warning.empty() ? w : st.warning + "; " + w;
            }
        }

        // NON-MANIFOLD EDGES from any solid feature (holes, patterns, bosses, sweeps, …; the
        // primitive/extrude/revolve cuts already say it via warn_cut_line_contact). Two
        // exactly tangent bores or two boxes meeting on one edge leave an edge shared by four
        // faces: a valid B-rep that STEP keeps, but no mesh export (STL/3MF/OBJ/…) can write
        // it as a closed surface, so say it on the feature that made it.
        if (st.ok && results.count(id) && std::holds_alternative<SolidResult>(*results.at(id))) {
            int before = 0;
            const auto src = source_of.find(id);
            if (src != source_of.end()) {
                auto it = results.find(src->second);
                if (it != results.end() && std::holds_alternative<SolidResult>(*it->second))
                    before = count_non_manifold_edges(std::get<SolidResult>(*it->second).shape);
            }
            const int after = count_non_manifold_edges(std::get<SolidResult>(*results.at(id)).shape);
            const int added = after - before;
            if (after > 0) {
                const auto inherited = src == source_of.end()
                                           ? nonmanifold_since.end()
                                           : nonmanifold_since.find(src->second);
                if (inherited != nonmanifold_since.end())
                    nonmanifold_since[id] = inherited->second;
                else if (added > 0) {
                    const std::string name = feat.value("name", std::string());
                    nonmanifold_since[id] = name.empty() ? id : id + " (" + name + ")";
                }
            }
            if (added > 0 && st.warning.find("non-manifold") == std::string::npos) {
                const std::string w = type + " leaves " + std::to_string(added) +
                    " non-manifold edge(s): material meets itself along a line with zero "
                    "thickness (e.g. exactly tangent bores, or solids touching on one edge). "
                    "STL/3MF/OBJ export refuses this body. Overlap or separate the touching "
                    "geometry by ~0.05 mm.";
                st.warning = st.warning.empty() ? w : st.warning + "; " + w;
            }
        }

        if (st.ok && rebind_notes.other_edge()) {
            const char* const w =
                "Uses the edges at the places where they were picked. Versions before 0.4.0 could "
                "use another edge on the same line here: if this part was made with one, check the "
                "shape. Picking the edges again clears this note.";
            st.warning = st.warning.empty() ? w : st.warning + "; " + w;
        }

        // References that re-bound by geometry match instead of reproducing the element they
        // were created on (selectors.h RebindScope). Name them, so an upstream edit that moved
        // a face cannot silently retarget this feature's refs.
        if (st.ok) {
            const auto notes = rebind_notes.take();
            const std::string rebinds = chudware::doc::format_rebind_notes(notes);
            if (!rebinds.empty()) {
                st.warning = st.warning.empty() ? rebinds : (st.warning + "; " + rebinds);
                if (st.data.is_null()) st.data = json::object();
                if (st.data.is_object()) {
                    json records = json::array();
                    for (const auto& note : notes)
                        records.push_back({
                            {"feature", id}, {"ref", note.ref}, {"kind", note.kind},
                            {"owner", note.owner ? json(*note.owner) : json(nullptr)},
                            {"best_score", note.best_score},
                            {"margin", std::isfinite(note.margin) ? json(note.margin) : json(nullptr)},
                            {"moved_distance_mm", note.moved_mm},
                            {"owner_fallback", note.owner_fallback}});
                    st.data["reference_rebinds"] = std::move(records);
                }
            }
        }

        // DUPLICATE-NAME warning (Bug K9): a second feature with the same display name is
        // accepted (no hard error — that would break existing flows), but flagged so the
        // user/host can disambiguate the tree. Only a feature that compiled is tracked;
        // an existing feature-specific warning is preserved (the name note is appended).
        if (st.ok) {
            const std::string fname = raw.value("name", id);
            if (!fname.empty()) {
                if (!seen_names.insert(fname).second) {
                    const std::string note =
                        "duplicate feature name '" + fname + "' in this document";
                    st.warning = st.warning.empty() ? note : (st.warning + "; " + note);
                }
            }
        }

        st.ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - _feat_t0).count();
        const bool feature_ok = st.ok;
        status_ptrs.push_back(std::make_shared<const FeatureStatus>(st));
        result.statuses.push_back(std::move(st));
        // Attribute owners only for solids THIS feature produced (the
        // reused prefix already carries face_owners/edge_owners from its checkpoint).
        // A plain geometry-only component compilation never consumes picking ownership.
        if (attribute_owners && feature_ok) {
            for (std::size_t k = solids_before; k < solid_order.size(); ++k)
                update_owners_for(solid_order[k], op_histories.histories());
        }
        // Never checkpoint after a failure in the status chain: restoring such a
        // snap would replay the recorded failure over a later repair of that feature.
        const bool clean_prefix = feature_ok && std::all_of(
            status_ptrs.begin(), status_ptrs.end(),
            [](const std::shared_ptr<const FeatureStatus>& s) { return s && s->ok; });
        if (clean_prefix) capture_ckpt(_fi + 1);
        else if (use_cache && _fi + 1 < new_snaps.size()) new_snaps[_fi + 1].reset();
    }
    progress.meshing(0, {});  // no feature is at work from here
    g_cc_features_reused.fetch_add(result.features_reused, std::memory_order_relaxed);
    g_cc_features_executed.fetch_add(result.features_executed, std::memory_order_relaxed);
    for (std::size_t i = active_features; i < n_features; ++i) {
        FeatureStatus st;
        st.id = features[i].value("id", std::string("?"));
        st.type = features[i].value("type", std::string());
        st.ok = true;
        st.rolled_back = true;
        result.statuses.push_back(std::move(st));
    }

    result.loop_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - _loop_t0).count();

    // -------------------------------------------------- tessellate surviving bodies
    // Surviving = solid results whose id was never consumed by a later feature, in
    // first-produced order. body_id runs 1..N; the feature id is the body name.
    const auto _tess_t0 = std::chrono::steady_clock::now();
    ::geom::tess_timing_reset();
    std::vector<aicm::AicmBody> bodies;
    std::vector<std::shared_ptr<const CachedBody>> encoded_bodies;
    bool has_encoded_body = false;
    const float color[3] = {0.71f, 0.76f, 0.82f};  // default dielectric grey
    uint32_t body_num = 1;
    // Per-TShape stats cache: volume/area/face-count/edge-count are geometry-only (location-
    // invariant), so instanced bodies that SHARE a TShape (e.g. the 4 wheels) compute the
    // mass props ONCE. Keyed by (TShape*, is_surface) so a surface vs solid use of the same
    // geometry never crosses wires. (Tessellation dedups for free — BRepMesh is incremental,
    // so meshing the second instance finds the shared faces already triangulated and skips.)
    std::map<std::pair<const void*, bool>, std::tuple<double, double, int, int>> body_stats_cache;
    // Cross-compile per-body cache (see CachedBody/CompileCache). `use_cache` already
    // gates the whole incremental machinery; CHUDWARE_TESS_CACHE=0 disables just this layer
    // for A/B. new_body_cache holds the bodies THIS compile produced/reused (replaces the
    // old set wholesale so a discarded body's mesh is freed).
    static const bool tess_cache_on = []() {
        const char* v = std::getenv("CHUDWARE_TESS_CACHE");
        return !(v && v[0] == '0' && v[1] == '\0');
    }();
    // With owners, with_display only chose which saved checkpoints match.
    if (with_owners) with_display = false;
    CompileCache* bc = (use_cache && tess_cache_on && with_display) ? cache.get() : nullptr;
    std::map<std::tuple<const void*, bool, uint64_t>,
             std::shared_ptr<const CachedBody>> new_body_cache;
    // with_owners: per-shape owner maps, index-aligned with result.shapes.
    auto note_shape_owners = [&](const std::string& sid) {
        if (!with_owners) return;
        auto fo = face_owners.find(sid);
        auto eo = edge_owners.find(sid);
        result.shape_face_owners.push_back(fo == face_owners.end() ? std::map<int, std::string>{}
                                                                   : fo->second->by_index());
        result.shape_edge_owners.push_back(eo == edge_owners.end() ? std::map<int, std::string>{}
                                                                   : eo->second->by_index());
    };
    // A build that is given up leaves its workers behind, and the next one starts from the same
    // cache. So they get only bodies that are not in it, and never mesh what that build meshes.
    std::vector<MeshAhead::Body> to_mesh;
    if (with_display && with_mesh)
        for (const std::string& sid : solid_order) {
            if (consumed.count(sid)) continue;
            const TopoDS_Shape& shape = std::get<SolidResult>(*results.at(sid)).shape;
            if (!shape.IsNull())
                to_mesh.push_back({shape, !cached_shapes.count(shape.TShape().get())});
        }
    if (use_cache) {
        std::vector<TopoDS_Shape> bodies;
        for (const MeshAhead::Body& body : to_mesh) bodies.push_back(body.shape);
        cache->past_meshes.bring_back(bodies);
    }
    MeshAhead ahead(to_mesh, quality);
    std::size_t next_to_mesh = 0;
    for (const std::string& sid : solid_order) {
        if (consumed.count(sid)) continue;
        const TopoDS_Shape& shape = std::get<SolidResult>(*results.at(sid)).shape;
        if (shape.IsNull()) continue;
        progress.meshing(body_num, sid);
        const std::size_t at = next_to_mesh++;
        try {
            if (!with_display) {
                // Components need the same per-body Fine triangulation as the
                // editable part, but never consume this part's display packet.
                // An owner lookup reads exact geometry only.
                if (!with_owners) {
                    const auto defl = ::geom::display_deflections(quality, shape);
                    ::geom::mesh_body(shape, defl.lin, defl.ang);
                }
                result.shapes.push_back(shape);
                note_shape_owners(sid);
                ++body_num;
                continue;
            }
            // Per-body appearance (C26 colour + C32-A material) baked into the AICM so the host
            // render + doc_render_png reflect a set_appearance op. Default dielectric grey unless
            // doc["appearances"]["b<body_num>"] overrides.
            float bcolor[3] = {color[0], color[1], color[2]};
            float bmetal = 0.0f, brough = 0.5f;
            apply_doc_appearance(doc, body_num, bcolor, bmetal, brough);

            auto kit = body_kinds.find(sid);
            const std::string kind = (kit != body_kinds.end()) ? kit->second : std::string("solid");
            const bool is_surface = (kind == "surface");

            // Cacheable iff we have a cache AND the body sits at an identity top-level
            // location with forward orientation (the part-compile norm) — so its extracted
            // mesh (which bakes per-face locations) is a pure function of the TShape.
            const bool cacheable = bc != nullptr && shape.Location().IsIdentity() &&
                                   shape.Orientation() == TopAbs_FORWARD;
            std::tuple<const void*, bool, uint64_t> ck;
            if (cacheable)
                ck = std::make_tuple(static_cast<const void*>(shape.TShape().get()),
                                     is_surface,
                                     cc_body_style(doc, body_num, quality, bcolor, bmetal, brough));

            std::shared_ptr<const CachedBody> hit;
            if (cacheable) {
                auto it = bc->body_cache.find(ck);
                if (it != bc->body_cache.end()) hit = it->second;
            }

            if (hit) {
                // Reuse: COW mesh buffers — assignment shares pos/nrm/idx;
                // only body_id/name are re-stamped (cheap scalars/string).
                aicm::AicmBody b = hit->body;
                b.body_id = body_num;
                b.name = sid;
                bodies.push_back(std::move(b));
                encoded_bodies.push_back(hit->encoded ? hit : nullptr);
                has_encoded_body = has_encoded_body || static_cast<bool>(hit->encoded);
                result.shapes.push_back(shape);
                note_shape_owners(sid);
                BodyInfo bi = hit->info;
                bi.name = sid;
                result.volume += bi.volume;
                result.bodies_info.push_back(bi);
                new_body_cache.emplace(ck, hit);
                g_cc_bodies_reused.fetch_add(1, std::memory_order_relaxed);
                ++body_num;
                continue;
            }

            if (!with_mesh) {
                aicm::AicmBody b;  // named for the owner map
                b.body_id = body_num++;
                b.name = sid;
                bodies.push_back(std::move(b));
                encoded_bodies.push_back(nullptr);
                result.shapes.push_back(shape);
                note_shape_owners(sid);
                BodyInfo bi;
                bi.name = sid;
                bi.kind = kind;
                result.bodies_info.push_back(std::move(bi));
                continue;
            }

            // Fresh tessellate + stats.
            // Display-quality tier (`quality`, default Fine) picks BOTH BRepMesh
            // tolerances: lin = clamp(bbox_diag * rel, floor, ceil) mm and ang in
            // radians (see geom::display_deflections for the per-tier numbers). This
            // replaced a hardcoded lin=auto / ang=0.35 rad, which faceted imported
            // real B-rep visibly — a 2.6 m frame meshed at a 1.0 mm chord with ~18
            // segments per circle. The tier is folded into the body-cache key above,
            // so re-compiling at a new quality re-meshes instead of reusing.
            g_cc_bodies_tessellated.fetch_add(1, std::memory_order_relaxed);
            std::optional<aicm::AicmBody> made = ahead.take(at);
            if (!made) {
                const ::geom::DisplayDeflections defl =
                    ::geom::display_deflections(quality, shape);
                made = ::geom::tessellate_body(shape, body_num, sid, bcolor, defl.lin, defl.ang);
            }
            aicm::AicmBody& b = *made;
            b.body_id = body_num;
            b.name = sid;
            std::copy(std::begin(bcolor), std::end(bcolor), b.color);
            b.metallic = bmetal;
            b.roughness = brough;
            apply_doc_face_appearances(doc, body_num, shape, b);
            result.shapes.push_back(shape);  // AICM order: shapes[i] <-> body ordinal i+1
            note_shape_owners(sid);
            ++body_num;
            // Per-body stats: SURFACE bodies report meaningful AREA + face/edge counts
            // (volume reported as 0, matching the oracle — VolumeProperties on an OPEN
            // shell yields a meaningless signed value); SOLID bodies report VOLUME. The
            // surfacing gate reads these (tools/cpp_surf_parity.py). Additive — existing
            // solid fixtures are unaffected (default kind "solid" -> volume accumulates).
            BodyInfo bi;
            bi.name = sid;
            bi.kind = kind;
            double vol = 0.0, area = 0.0;
            int nf = 0, ne = 0;
            const auto bkey = std::make_pair(
                static_cast<const void*>(shape.TShape().get()), is_surface);
            auto bsit = body_stats_cache.find(bkey);
            if (bsit != body_stats_cache.end()) {
                std::tie(vol, area, nf, ne) = bsit->second;  // shared geometry — reuse
            } else {
                // Both only read the shape, so they run side by side.
                std::exception_ptr stat_error[2];
                OSD_Parallel::For(0, 2, [&](int which) {
                    try {
                        if (which == 0) {
                            if (is_surface) return;
                            // From the mesh tessellate_body wrote just above. For display and
                            // stats only; mass eval uses the exact VolumeProperties.
                            vol = ::geom::shape_volume(shape);
                            // OCCT's mesher can leave nodes it never wrote in a face's
                            // triangulation (BRepMesh_BaseMeshAlgo::collectTriangles), and a
                            // finger-boss palm then reported -nan and 5.7e139 mm^3. A volume
                            // the bounding box cannot hold is recomputed from the geometry.
                            Bnd_Box box;  // from the geometry: the mesh is what is in doubt
                            BRepBndLib::Add(shape, box, /*useTriangulation=*/Standard_False);
                            double x0, y0, z0, x1, y1, z1;
                            const double cap = box.IsVoid() ? 0.0 : (box.Get(x0, y0, z0, x1, y1, z1),
                                                                    (x1 - x0) * (y1 - y0) * (z1 - z0));
                            if (!std::isfinite(vol) || std::abs(vol) > cap) {
                                GProp_GProps exact;
                                BRepGProp::VolumeProperties(shape, exact);
                                vol = exact.Mass();
                            }
                        } else {
                            area = ::geom::shape_area(shape);
                        }
                    } catch (...) {
                        stat_error[which] = std::current_exception();
                    }
                }, is_surface || chudware::pool::in_forked_child());
                for (const std::exception_ptr& e : stat_error)
                    if (e) std::rethrow_exception(e);
                nf = ::geom::shape_face_count(shape);
                ne = ::geom::shape_edge_count(shape);
                body_stats_cache.emplace(bkey, std::make_tuple(vol, area, nf, ne));
            }
            result.volume += vol;  // only solids contribute to the total volume signal
            bi.volume = vol;
            bi.area = area;
            bi.n_faces = nf;
            bi.n_edges = ne;
            if (cacheable) {
                auto cbdy = std::make_shared<CachedBody>();
                cbdy->body = b;  // copy the just-tessellated mesh before it is moved out
                cbdy->info = bi;
                cbdy->shape = shape;
                new_body_cache.emplace(ck, std::move(cbdy));
            }
            bodies.push_back(std::move(b));
            encoded_bodies.push_back(nullptr);
            result.bodies_info.push_back(std::move(bi));
        } catch (...) {
            // A tessellation failure must not crash the rebuild; skip this body.
        }
    }
    progress.publishing();
    // A build that was told to stop says nothing about the document.
    const bool publish = use_cache && !stopped.count("*");
    for (const TopoDS_Shape& shape : result.shapes) {
        if (shape.IsNull()) continue;
        if (const double* v = volumes.known(shape)) result.known_volumes.Bind(shape, *v);
        if (valid_bodies.Contains(shape)) result.valid_given.Bind(shape, TopoDS_Shape());
        else if (const TopoDS_Shape* base = valid_given.Seek(shape)) result.valid_given.Bind(shape, *base);
    }
    if (bc && publish) {
        // Truncated compiles (rollback_after / compile_through) only tessellate the
        // active prefix. Merge those bodies into the prior cache so independent
        // downstream meshes survive for the next full rebuild; a full compile still
        // replaces wholesale so discarded bodies free their meshes.
        if (active_features < n_features) {
            for (const auto& key : bc->preview_bodies)
                if (!new_body_cache.count(key)) bc->body_cache.erase(key);
            std::set<std::tuple<const void*, bool, uint64_t>> preview;
            for (auto& kv : new_body_cache) {
                if (bc->preview_bodies.count(kv.first) || !bc->body_cache.count(kv.first))
                    preview.insert(kv.first);
                bc->body_cache.insert_or_assign(kv.first, std::move(kv.second));
            }
            bc->preview_bodies = std::move(preview);
        } else {
            bc->body_cache = std::move(new_body_cache);
            bc->preview_bodies.clear();
        }
    }

    result.body_count = static_cast<int>(with_display ? bodies.size() : result.shapes.size());
    const auto _write_t0 = std::chrono::steady_clock::now();
    if (with_display && with_mesh) {
        if (has_encoded_body) result.aicm = cc_write_bodies(bodies, encoded_bodies);
        else result.aicm = aicm::write_aicm(bodies);
    }
    result.tess_write_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - _write_t0).count();
    result.tess_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - _tess_t0).count();
    {
        const ::geom::TessTiming tt = ::geom::tess_timing_read();
        result.tess_mesh_ms = tt.mesh_ms;
        result.tess_extract_ms = tt.extract_ms;
    }
    const auto _owner_t0 = std::chrono::steady_clock::now();

    // -------------------------------------------------- owner map (host picking)
    // face_owners / edge_owners are maintained incrementally and restored
    // from CompileCkpt for the reused prefix — this phase only INVERTS them into the
    // host-facing {fid:{bodies,faces,edges}} map for surviving AICM bodies. On a
    // pure-prefix edit owner_ms collapses to this cheap inversion.
    if (with_display) {
        json om = json::object();
        auto ensure = [&](const std::string& fid) -> json& {
            if (!om.contains(fid))
                om[fid] = {{"bodies", json::array()}, {"faces", json::array()}, {"edges", json::array()}};
            return om[fid];
        };
        for (const aicm::AicmBody& b : bodies) {  // ordinal = b.body_id (AICM order)
            const std::string& sid = b.name;
            std::set<std::string> body_owners;
            auto fo_it = face_owners.find(sid);
            if (fo_it != face_owners.end()) {
                const TopologyOwners& owners = *fo_it->second;
                for (int i = 1; i <= owners.size(); ++i) {
                    ensure(owners[i])["faces"].push_back({b.body_id, i});
                    body_owners.insert(owners[i]);
                }
            }
            auto eo_it = edge_owners.find(sid);
            if (eo_it != edge_owners.end()) {
                const TopologyOwners& owners = *eo_it->second;
                for (int i = 1; i <= owners.size(); ++i)
                    ensure(owners[i])["edges"].push_back({b.body_id, i});
            }
            for (const std::string& fid : body_owners)
                ensure(fid)["bodies"].push_back(b.body_id);
        }
        result.owner_map = std::move(om);
    }
    result.owner_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - _owner_t0).count();

    // --- displayable reference geometry (datum axis/plane/point/csys) -----------
    // Datums build no body, so they never reach the AICM. Surface each resolved datum's geometry
    // (keyed by feature, in tree order) so the host can draw it as a reference overlay. A feature
    // that errored has no entry in `results`, so it is simply skipped (no datum drawn).
    for (const json& raw : with_display && features.is_array() ? features : empty) {
        if (!raw.is_object()) continue;
        const std::string id = raw.value("id", std::string());
        if (id.empty()) continue;
        auto rit = results.find(id);
        if (rit == results.end()) continue;
        json d;
        if (std::holds_alternative<AxisResult>(*rit->second)) {
            const AxisResult& a = std::get<AxisResult>(*rit->second);
            d = {{"kind", "axis"},
                 {"point", {a.point.x(), a.point.y(), a.point.z()}},
                 {"dir",   {a.dir.x(),   a.dir.y(),   a.dir.z()}}};
        } else if (std::holds_alternative<PlaneResult>(*rit->second)) {
            const PlaneResult& p = std::get<PlaneResult>(*rit->second);
            const chudware::geom::SketchPlane& pl = p.plane;
            d = {{"kind", p.is_csys ? "csys" : "plane"},
                 {"origin", {pl.origin.x(), pl.origin.y(), pl.origin.z()}},
                 {"x_dir",  {pl.uAxis.x(),  pl.uAxis.y(),  pl.uAxis.z()}},
                 {"y_dir",  {pl.vAxis.x(),  pl.vAxis.y(),  pl.vAxis.z()}},
                 {"normal", {pl.normal.x(), pl.normal.y(), pl.normal.z()}}};
        } else if (std::holds_alternative<PointResult>(*rit->second)) {
            const PointResult& pt = std::get<PointResult>(*rit->second);
            d = {{"kind", "point"}, {"point", {pt.pt.x(), pt.pt.y(), pt.pt.z()}}};
        } else if (std::holds_alternative<CurveResult>(*rit->second)) {
            // A curve feature (helix / spiral / spline) builds no body, so ship it
            // out-of-band like a datum: lift its local wire into world space and
            // sample it into a polyline the host can draw AND pick as a sweep path.
            const CurveResult& cr = std::get<CurveResult>(*rit->second);
            if (cr.wire.IsNull()) continue;
            const chudware::geom::SketchPlane& b = cr.base;
            gp_Trsf lift;
            lift.SetValues(
                b.uAxis.x(), b.vAxis.x(), b.normal.x(), b.origin.x(),
                b.uAxis.y(), b.vAxis.y(), b.normal.y(), b.origin.y(),
                b.uAxis.z(), b.vAxis.z(), b.normal.z(), b.origin.z());
            TopoDS_Shape lifted = BRepBuilderAPI_Transform(cr.wire, lift, true).Shape();
            json pts = json::array();
            for (TopExp_Explorer ex(lifted, TopAbs_EDGE); ex.More(); ex.Next()) {
                try {
                    BRepAdaptor_Curve crv(TopoDS::Edge(ex.Current()));
                    GCPnts_TangentialDeflection disc(crv, 0.05, 0.05);
                    for (int ni = 1; ni <= disc.NbPoints(); ++ni) {
                        gp_Pnt p = disc.Value(ni);
                        pts.push_back({p.X(), p.Y(), p.Z()});
                    }
                } catch (const Standard_Failure&) {}
            }
            if (pts.empty()) continue;
            d = {{"kind", "curve"}, {"points", std::move(pts)}};
        } else {
            continue;  // sketch / solid results are not reference datums
        }
        d["id"] = id;
        d["name"] = raw.value("name", id);
        result.datums.push_back(std::move(d));
    }

    // Compiled bend frames are historical construction records, not proof that
    // subsequent cuts or transformations left those surfaces unchanged.
    result.sheet_metal_bends = std::move(bend_records);

    // ok iff every feature compiled cleanly.
    result.ok = true;
    for (const FeatureStatus& s : result.statuses)
        if (!s.ok) { result.ok = false; break; }

    // Commit this compile's chain, checkpoints and full result. Stored statuses
    // are scrubbed of `reused` so a later compile marks its own cache hits.
    // Truncated compiles must not publish their rolled-back mesh as last_result
    // or reindex body_cache from it — that is what made sketch_exit rebuild cold.
    if (publish) {
        const bool truncated = active_features < n_features;
        if (truncated) {
            // Never publish a rolled-back mesh as the full-doc last_result.
            cache->last_result.reset();
            cache->full_key = 0;
        } else if (result.ok && !with_owners) {
            auto stored = std::make_shared<CompileResult>(result);
            for (FeatureStatus& fst : stored->statuses) fst.reused = false;
            stored->features_reused = 0;
            stored->features_executed = static_cast<int>(active_features);
            cache->full_key = cc_full_key(doc, chain.back());
            cache->last_result = std::move(stored);
        } else {
            // A failed full compile must not become a full-hit source for a later
            // repair of the same tree shape. An owner lookup has no mesh to serve.
            cache->last_result.reset();
            cache->full_key = 0;
        }
        // States this compile left behind move to the branch pool; states it kept or
        // restored leave it. The pool then drops its oldest entries past capacity.
        // Branches of another environment, configuration or tier are not revisited.
        if (!cache->chain.empty() && cache->chain.front() != chain.front()) {
            cache->branch_snaps.clear();
            cache->branch_order.clear();
        }
        std::unordered_set<uint64_t> kept;
        for (const auto& snap : new_snaps)
            if (snap && snap->chain_hash) kept.insert(snap->chain_hash);
        for (const auto& snap : cache->snaps) {
            if (!snap || !snap->chain_hash || kept.count(snap->chain_hash)) continue;
            if (cache->branch_snaps.emplace(snap->chain_hash, snap).second)
                cache->branch_order.push_back(snap->chain_hash);
        }
        for (uint64_t hash : kept) cache->branch_snaps.erase(hash);
        const std::size_t capacity = cc_branch_capacity(n_features);
        while (!cache->branch_order.empty() &&
               (cache->branch_snaps.size() > capacity ||
                !cache->branch_snaps.count(cache->branch_order.front()))) {
            cache->branch_snaps.erase(cache->branch_order.front());
            cache->branch_order.pop_front();
        }
        if (cache->branch_order.size() > 2 * capacity) {
            std::deque<uint64_t> live;
            std::unordered_set<uint64_t> seen;
            for (auto it = cache->branch_order.rbegin(); it != cache->branch_order.rend(); ++it)
                if (cache->branch_snaps.count(*it) && seen.insert(*it).second) live.push_front(*it);
            cache->branch_order = std::move(live);
        }
        cache->chain = std::move(chain);
        cache->snaps = std::move(new_snaps);
        cache->volumes = volumes.take();
        cache->corrected_fillets = std::move(corrected_fillets);
        if (!truncated && bc && with_mesh) {
            // Rebase slices on this result so a few surviving bodies do not pin
            // an older, much larger AICM packet.
            try { cc_index_body_cache(*cache, doc, quality); }
            catch (...) { /* Keep the already-built per-body cache. */ }
        }
        cache->stamp = cc_next_stamp();
    }

    return std::move(result);
}

// ----------------------------------------------------------------- resolve_pick
// Overload over an ALREADY-compiled document — lets a caller that holds a cached CompileResult
// (e.g. an open session) resolve a pick without recompiling the whole feature tree per click.
nlohmann::json resolve_pick(const CompileResult& r, int body_id,
                            const std::string& kind, int topo_id, PickCache* cache) {
    if (body_id < 1 || body_id > static_cast<int>(r.shapes.size()))
        return json(nullptr);
    const TopoDS_Shape& shape = r.shapes[body_id - 1];
    if (kind == "body") {
        // The host passes the clicked face/edge/vertex index. A whole-body reference
        // needs the surviving solid id (including a split suffix), not that face's creator.
        if (r.bodies_info.size() != r.shapes.size() || shape.IsNull()) return nullptr;
        const std::string& id = r.bodies_info[body_id - 1].name;
        if (id.empty()) return nullptr;
        return json{{"kind", "body"}, {"owner_feature", id}, {"hint_index", body_id - 1}};
    }

    // Owner = the feature that owns (body_id, topo_id) of this kind, from the map.
    std::optional<std::string> owner;
    const char* arrkey = (kind == "face") ? "faces" : (kind == "edge") ? "edges" : nullptr;
    if (arrkey && r.owner_map.is_object()) {
        for (auto it = r.owner_map.begin(); it != r.owner_map.end() && !owner; ++it) {
            const json& rec = it.value();
            if (!rec.contains(arrkey) || !rec[arrkey].is_array()) continue;
            for (const json& pr : rec[arrkey])
                if (pr.is_array() && pr.size() == 2 &&
                    pr[0].get<int>() == body_id && pr[1].get<int>() == topo_id) {
                    owner = it.key();
                    break;
                }
        }
    }
    return chudware::doc::make_pick_selector(shape, kind, topo_id, owner, cache);
}

void resolve_near_exprs(json& query, const json& env) {
    document_detail::resolve_near_exprs(query, parse_env(env));
}

nlohmann::json resolve_pick(const json& doc, const json& env, int body_id,
                            const std::string& kind, int topo_id) {
    return resolve_pick(compile_document(doc, env), body_id, kind, topo_id);
}

// All UNIQUE edge topo_ids (tessellator/host edge ids) bordering face `face_topo_id` of body
// `body_id`. Powers SolidWorks "select a face to fillet all its edges": the host expands a face
// pick into individual edge selectors. Empty on a bad body/face id. Overload over an
// already-compiled document so a caller with a cached CompileResult skips the recompile.
std::vector<int> face_edges(const CompileResult& r, int body_id, int face_topo_id) {
    std::vector<int> out;
    if (body_id < 1 || body_id > static_cast<int>(r.shapes.size())) return out;
    const TopoDS_Shape& shape = r.shapes[body_id - 1];
    TopTools_IndexedMapOfShape face_map, edge_map;
    TopExp::MapShapes(shape, TopAbs_FACE, face_map);
    TopExp::MapShapes(shape, TopAbs_EDGE, edge_map);   // same unique order as the tessellator
    if (face_topo_id < 1 || face_topo_id > face_map.Extent()) return out;
    TopoDS_Face face = TopoDS::Face(face_map.FindKey(face_topo_id));
    TopTools_IndexedMapOfShape fe;
    TopExp::MapShapes(face, TopAbs_EDGE, fe);
    for (int i = 1; i <= fe.Extent(); ++i) {
        int idx = edge_map.FindIndex(fe.FindKey(i));   // -> the host's edge topo_id
        if (idx >= 1) out.push_back(idx);
    }
    return out;
}

std::vector<int> face_edges(const json& doc, const json& env, int body_id, int face_topo_id) {
    return face_edges(compile_document(doc, env), body_id, face_topo_id);
}

// ============================================================ persisted build state
// The `.step+` `cache.ckpt` codec (contracts/stepplus.md §4). Layout: the 8-byte magic
// "AICCKPT1" + one CBOR document. Every shape referenced by any persisted checkpoint or
// the full result is written into ONE BinTools shape set (no
// triangulation — restored triangulation sends BRepMesh into runaway refinement, see
// brep_cache_encode), so TShape/geometry/location sharing between checkpoints, results
// and tool bodies is reproduced exactly: TopExp ordinals, the owner maps keyed by them,
// and the geometry-identity owner fallback of the NEXT executed feature all behave as
// they would against the live checkpoint. Shared slots (feature results, statuses, owner
// maps, tool records, JSON side channels, ids) are pooled and referenced by index.
namespace {

constexpr char kCkptMagic[] = "AICCKPT1";
constexpr std::size_t kCkptMagicLen = 8;
constexpr int kCkptFormat = 1;

// A checkpoint contains the entire feature prefix. Keeping all the decoded
// arrays at once costs much more than the encoded file. Write the same CBOR
// map with "snaps" last, after the pools it references, so one row at a time
// can be encoded and restored. Older readers accept either map order.
// The rows of a block that checkpoints share are encoded once (CkptWriter::snap).
void ckpt_head(std::string& out, unsigned char type, std::size_t count) {
    // CBOR uses the same encoding for unsigned indices and definite lengths
    // apart from the major type. Most pool slots fit in one or two payload bytes.
    if (count < 24) {
        out.push_back(static_cast<char>(type | count));
        return;
    }
    if (count <= 65535) {
        out.push_back(static_cast<char>(type | (count <= 255 ? 24 : 25)));
        if (count > 255) out.push_back(static_cast<char>(count >> 8));
        out.push_back(static_cast<char>(count & 255));
        return;
    }
    const auto start = out.size();
    json::to_cbor(count, out);
    out[start] = static_cast<char>(type | static_cast<unsigned char>(out[start]));
}

// Earlier writers sorted map keys, putting "snaps" before the string and
// status tables. Walk over those bytes without building a second feature
// history, then return to the array once its lookup tables are available.
struct SkipSnapshot final : json::json_sax_t {
    bool null() override { return true; }
    bool boolean(bool) override { return true; }
    bool number_integer(number_integer_t) override { return true; }
    bool number_unsigned(number_unsigned_t) override { return true; }
    bool number_float(number_float_t, const string_t&) override { return true; }
    bool string(string_t&) override { return true; }
    bool binary(binary_t&) override { return true; }
    bool start_object(std::size_t) override { return true; }
    bool key(string_t&) override { return true; }
    bool end_object() override { return true; }
    bool start_array(std::size_t) override { return true; }
    bool end_array() override { return true; }
    bool parse_error(std::size_t, const string_t&, const json::exception&) override { return false; }
};

// Index columns encode either a list of pool slots or a list of pairs.
// A thousand features can repeat millions of these pairs. Build just one
// contiguous vector per column, without a JSON allocation per pair.
using IndexEntry = std::array<int, 2>;
using IndexColumn = std::vector<IndexEntry>;
constexpr const char* kCkptPairs[] = {"r", "sb", "bk", "src", "tb", "op", "fo", "eo"};
constexpr const char* kCkptLists[] = {"c", "sn", "so", "st", "tr"};

int index_width(const std::string& key) {
    for (const char* name : kCkptPairs) if (key == name) return 2;
    for (const char* name : kCkptLists) if (key == name) return 1;
    return 0;
}

struct SnapshotRow {
    json fields = json::object();
    std::map<std::string, IndexColumn> indices;

    static IndexColumn column(const json& table, int width) {
        auto index = [](const json& id) {
            if (!id.is_number_integer() || (id.is_number_unsigned()
                    ? id.get<uint64_t>() > std::numeric_limits<int>::max()
                    : id.get<int64_t>() < -1 || id.get<int64_t>() > std::numeric_limits<int>::max()))
                throw std::runtime_error("cache.ckpt: invalid index");
            return id.get<int>();
        };
        if (!table.is_array()) throw std::runtime_error("cache.ckpt: invalid index table");
        IndexColumn column;
        column.reserve(table.size());
        for (const auto& entry : table) {
            if (width == 1) column.push_back({index(entry), 0});
            else if (entry.is_array() && entry.size() == 2)
                column.push_back({index(entry.at(0)), index(entry.at(1))});
            else throw std::runtime_error("cache.ckpt: invalid index pair");
        }
        return column;
    }

    // Compatibility path for noncanonical container encodings.
    static SnapshotRow from_json(json fields) {
        SnapshotRow row;
        for (auto it = fields.begin(); it != fields.end(); ++it) {
            const int width = index_width(it.key());
            if (!width) continue;
            row.indices[it.key()] = column(*it, width);
            *it = nullptr;
        }
        row.fields = std::move(fields);
        return row;
    }
};

// Only the fixed-width integer lists use this visitor. Unknown and structured
// fields (including bend and import records) still use the regular decoder.
struct IndexReader final : json::json_sax_t {
    IndexReader(IndexColumn& dst, int columns) : rows(dst), width(columns) {}
    IndexColumn& rows;
    int width, depth = 0, field = 0;
    bool start_array(std::size_t size) override {
        if (depth == 0) {
            rows.reserve(std::min<std::size_t>(size, kCompileCacheMaxFeatures));
        } else if (depth != 1 || width != 2 ||
                   (size != 2 && size != std::size_t(-1))) {
            return false;
        }
        ++depth;
        field = 0;
        return true;
    }
    bool end_array() override {
        if (depth == 2 && field != 2) return false;
        return --depth >= 0;
    }
    bool number_integer(number_integer_t n) override {
        if (depth != width || n < -1 || n > std::numeric_limits<int>::max()) return false;
        if (width == 1) rows.push_back({static_cast<int>(n), 0});
        else {
            if (field == 2) return false;
            if (!field) rows.emplace_back();
            rows.back()[field++] = static_cast<int>(n);
        }
        return true;
    }
    bool number_unsigned(number_unsigned_t n) override {
        return n <= std::numeric_limits<int>::max() && number_integer(static_cast<int>(n));
    }
    bool null() override { return false; }
    bool boolean(bool) override { return false; }
    bool number_float(number_float_t, const string_t&) override { return false; }
    bool string(string_t&) override { return false; }
    bool binary(binary_t&) override { return false; }
    bool start_object(std::size_t) override { return false; }
    bool key(string_t&) override { return false; }
    bool end_object() override { return false; }
    bool parse_error(std::size_t, const string_t&, const json::exception&) override { return false; }
};

class CkptInput final : private std::streambuf {
public:
    explicit CkptInput(const std::string& blob) : input_(this) {
        // Read-only get area. The caller owns the bytes for the entire decode.
        char* data = const_cast<char*>(blob.data());
        setg(data, data + kCkptMagicLen, data + blob.size());
    }

    json header() {
        // Frame the outer map and the snapshot array emitted by our writers.
        // Let the regular decoder handle other encodings.
        if (sgetc() < 0xa0 || sgetc() >= 0xb8) return json::from_cbor(input_);
        json root = json::object();
        for (int pairs = sbumpc() - 0xa0; pairs > 0; --pairs) {
            const auto key = json::from_cbor(input_, false).get<std::string>();
            if (root.contains(key)) throw std::runtime_error("cache.ckpt: duplicate key");
            if (key == "snaps" && sgetc() >= 0x80 && sgetc() <= 0x99) {
                remaining_ = length(0x80);
                if (remaining_ > kCompileCacheMaxFeatures)
                    throw std::runtime_error("cache.ckpt: too many checkpoints");
                if (pairs > 1) {
                    SkipSnapshot skip;
                    rows_begin_ = gptr();
                    for (std::size_t i = 0; i < remaining_; ++i)
                        if (!json::sax_parse(input_, &skip, json::input_format_t::cbor, false))
                            throw std::runtime_error("cache.ckpt: invalid checkpoint");
                    rows_end_ = gptr();
                }
                root[key] = json::array();
            } else if (key == "brep" && sgetc() >= 0x40 && sgetc() <= 0x5a) {
                // Most of the file, and read from where it is.
                const std::size_t size = length(0x40);
                if (size > static_cast<std::size_t>(egptr() - gptr()))
                    throw std::runtime_error("cache.ckpt: truncated shapes");
                brep_ = {gptr(), size};
                setg(eback(), gptr() + size, egptr());
                root[key] = nullptr;
            } else if (key == "owners" && sgetc() >= 0x80 && sgetc() <= 0x9a) {
                for (std::size_t n = length(0x80); n > 0; --n) {
                    IndexReader rows(owners_.emplace_back(), 2);
                    if (!json::sax_parse(input_, &rows, json::input_format_t::cbor, false) ||
                        rows.depth)
                        throw std::runtime_error("cache.ckpt: invalid owner table");
                }
                root[key] = nullptr;
            } else {
                root[key] = json::from_cbor(input_, false);
            }
        }
        return root;
    }

    // The shape table, and the owner tables. Other encodings than our writers' are in `root`.
    std::string_view brep(const json& root) const {
        const json& bytes = root.at("brep");
        if (brep_.data()) return brep_;
        const auto& binary = bytes.get_binary();
        return {reinterpret_cast<const char*>(binary.data()), binary.size()};
    }
    std::vector<IndexColumn>& owners(const json& root) {
        const json& tables = root.at("owners");
        if (!tables.is_null())
            for (const json& table : tables)
                owners_.push_back(SnapshotRow::column(table, 2));
        return owners_;
    }

    SnapshotRow read_row() {
        if (sgetc() < 0xa0 || sgetc() >= 0xb8)
            return SnapshotRow::from_json(json::from_cbor(input_, false));
        SnapshotRow row;
        for (int pairs = sbumpc() - 0xa0; pairs > 0; --pairs) {
            const auto key = json::from_cbor(input_, false).get<std::string>();
            if (row.fields.contains(key) || row.indices.count(key))
                throw std::runtime_error("cache.ckpt: duplicate snapshot key");
            if (const int width = index_width(key)) {
                IndexReader reader(row.indices[key], width);
                if (!json::sax_parse(input_, &reader, json::input_format_t::cbor, false) || reader.depth)
                    throw std::runtime_error("cache.ckpt: invalid index table");
            } else {
                row.fields[key] = json::from_cbor(input_, false);
            }
        }
        return row;
    }

    template<class Restore>
    void snapshots(json& root, const Restore& restore) {
        for (json& row : root.at("snaps")) {
            restore(SnapshotRow::from_json(std::move(row)));
            row = nullptr;
        }
        if (rows_begin_) {
            if (sgetc() != traits_type::eof()) throw std::runtime_error("cache.ckpt: trailing data");
            setg(eback(), rows_begin_, rows_end_);
        }
        for (std::size_t i = 0; i < remaining_; ++i)
            restore(read_row());
        if (sgetc() != traits_type::eof()) throw std::runtime_error("cache.ckpt: trailing data");
    }

private:
    // The length after a CBOR head of this major type.
    std::size_t length(int type) {
        const int head = sbumpc() - type;
        if (head < 24) return static_cast<std::size_t>(head);
        std::size_t n = 0;
        for (int i = 0; i < 1 << (head - 24); ++i) {
            const int byte = sbumpc();
            if (byte < 0) throw std::runtime_error("cache.ckpt: truncated length");
            n = n * 256 + static_cast<std::size_t>(byte);
        }
        return n;
    }

    std::istream input_;
    std::string_view brep_;
    std::vector<IndexColumn> owners_;
    char* rows_begin_ = nullptr;
    char* rows_end_ = nullptr;
    std::size_t remaining_ = 0;
};

uint64_t ckpt_bytes_hash(const unsigned char* p, std::size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

json ckpt_plane(const chudware::geom::SketchPlane& p) {
    return json::array({p.origin.x(), p.origin.y(), p.origin.z(),
                        p.uAxis.x(), p.uAxis.y(), p.uAxis.z(),
                        p.vAxis.x(), p.vAxis.y(), p.vAxis.z(),
                        p.normal.x(), p.normal.y(), p.normal.z()});
}

Eigen::Vector3d ckpt_vec(const json& j, std::size_t k) {
    return Eigen::Vector3d(j.at(k).get<double>(), j.at(k + 1).get<double>(),
                           j.at(k + 2).get<double>());
}

chudware::geom::SketchPlane ckpt_plane_from(const json& j) {
    chudware::geom::SketchPlane p;
    p.origin = ckpt_vec(j, 0);
    p.uAxis = ckpt_vec(j, 3);
    p.vAxis = ckpt_vec(j, 6);
    p.normal = ckpt_vec(j, 9);
    return p;
}

json ckpt_vec_json(const Eigen::Vector3d& v) { return json::array({v.x(), v.y(), v.z()}); }

json ckpt_status(const FeatureStatus& st) {
    return json::array({st.id, st.type, st.ok, st.error, st.warning, st.ms, st.data,
                        st.rolled_back});
}

FeatureStatus ckpt_status_from(const json& j) {
    FeatureStatus st;
    st.id = j.at(0).get<std::string>();
    st.type = j.at(1).get<std::string>();
    st.ok = j.at(2).get<bool>();
    st.error = j.at(3).get<std::string>();
    st.warning = j.at(4).get<std::string>();
    st.ms = j.at(5).get<double>();
    st.data = j.at(6);
    st.rolled_back = j.size() > 7 && j.at(7).get<bool>();
    return st;
}

// Encoder state for one cache.ckpt payload.
class CkptWriter {
public:
    int shape(const TopoDS_Shape& s) {
        if (s.IsNull()) return -1;
        auto& bucket = shape_index_[{static_cast<const void*>(s.TShape().get()),
                                     static_cast<int>(s.Orientation())}];
        for (const auto& [loc, idx] : bucket)
            if (loc.IsEqual(s.Location())) return idx;
        const int idx = static_cast<int>(shapes_.size());
        shapes_.push_back(s);
        bucket.emplace_back(s.Location(), idx);
        return idx;
    }
    int str(const std::string& s) {
        auto [it, fresh] = string_index_.emplace(s, static_cast<int>(strings_.size()));
        if (fresh) strings_.push_back(s);
        return it->second;
    }
    int blob(const json& j) {
        auto [it, fresh] = blob_index_.emplace(j.dump(), static_cast<int>(blobs_.size()));
        if (fresh) blobs_.push_back(j);
        return it->second;
    }
    int status(const std::shared_ptr<const FeatureStatus>& st) {
        auto [it, fresh] = status_index_.emplace(st.get(), static_cast<int>(statuses_.size()));
        if (fresh) statuses_.push_back(ckpt_status(*st));
        return it->second;
    }
    int tool_rec(const ToolRec& tr) {
        const auto key = std::make_tuple(str(tr.feature_id), str(tr.role), shape(tr.tool));
        auto [it, fresh] = tool_index_.emplace(key, static_cast<int>(tool_recs_.size()));
        if (fresh)
            tool_recs_.push_back(json::array({std::get<0>(key), std::get<1>(key), std::get<2>(key)}));
        return it->second;
    }
    int owners(const TopologyOwners& m) {
        if (auto known = owner_slots_.find(&m); known != owner_slots_.end()) return known->second;
        uint64_t h = 1469598103934665603ULL;
        for (int i = 1; i <= m.size(); ++i) h = cc_fnv1a(m[i], cc_fnv1a(std::to_string(i), h));
        auto& bucket = owner_index_[h];
        for (int idx : bucket)
            if (*owner_reps_[static_cast<std::size_t>(idx)] == m) {
                owner_slots_.emplace(&m, idx);
                return idx;
            }
        const int idx = static_cast<int>(owner_reps_.size());
        owner_slots_.emplace(&m, idx);
        owner_reps_.push_back(&m);
        bucket.push_back(idx);
        // Encoded right away: as json, the tables of a plate with 900 holes took 150 MB. Most
        // stretches of a table are also in the one before the last edit.
        constexpr int kStretch = 64;
        std::string rows;
        ckpt_head(rows, 0x80, static_cast<uint64_t>(m.size()));
        owner_pool_.append(store_.keep(rows));
        for (int i = 1; i <= m.size();) {
            rows.clear();
            for (const int end = std::min(m.size(), i + kStretch - 1); i <= end; ++i) {
                ckpt_head(rows, 0x80, 2);
                ckpt_head(rows, 0x00, static_cast<uint64_t>(i));
                ckpt_head(rows, 0x00, static_cast<uint64_t>(str(m[i])));
            }
            auto known = owner_rows_.find(rows);
            if (known == owner_rows_.end()) known = owner_rows_.insert(store_.keep(rows)).first;
            owner_pool_.append(*known);
        }
        return idx;
    }
    int result(const FeatureResultPtr& r) {
        auto [it, fresh] = result_index_.emplace(r.get(), static_cast<int>(results_.size()));
        if (!fresh) return it->second;
        results_.push_back(nullptr);  // reserve the slot before nested interning
        json enc;
        std::visit([&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, SketchResult>) {
                json faces = json::array();
                for (const TopoDS_Face& f : v.faces) faces.push_back(shape(f));
                enc = {{"k", 0}, {"faces", std::move(faces)}, {"plane", ckpt_plane(v.plane)},
                       {"entities", v.entities}};
            } else if constexpr (std::is_same_v<T, SolidResult>) {
                enc = {{"k", 1}, {"shape", shape(v.shape)}};
            } else if constexpr (std::is_same_v<T, PlaneResult>) {
                enc = {{"k", 2}, {"plane", ckpt_plane(v.plane)}, {"csys", v.is_csys}};
            } else if constexpr (std::is_same_v<T, AxisResult>) {
                enc = {{"k", 3}, {"p", ckpt_vec_json(v.point)}, {"d", ckpt_vec_json(v.dir)}};
            } else if constexpr (std::is_same_v<T, PointResult>) {
                enc = {{"k", 4}, {"p", ckpt_vec_json(v.pt)}};
            } else if constexpr (std::is_same_v<T, CurveResult>) {
                enc = {{"k", 5}, {"wire", shape(v.wire)}, {"plane", ckpt_plane(v.base)}};
            } else {
                static_assert(std::is_same_v<T, Sketch3DResult>);
                json wires = json::array();
                for (const TopoDS_Wire& w : v.wires) wires.push_back(shape(w));
                enc = {{"k", 6}, {"wires", std::move(wires)}, {"entities", v.entities}};
            }
        }, *r);
        results_[static_cast<std::size_t>(it->second)] = std::move(enc);
        return it->second;
    }

    json bends(const std::vector<::geom::BendRecord>& records) {
        json rows = json::array();
        for (const auto& b : records)
            rows.push_back(json::array({b.angle, b.radius, b.thickness, b.bend_allowance,
                                        b.wall_length, b.position, ckpt_vec_json(b.p_start),
                                        ckpt_vec_json(b.p_end), ckpt_vec_json(b.e_dir),
                                        ckpt_vec_json(b.length_dir), ckpt_vec_json(b.fold_dir),
                                        b.parent_index, str(b.feature_id)}));
        return rows;
    }

    // Append the row of one checkpoint.
    void snap(std::size_t index, const CompileCkpt& ck) {
        struct Column { std::size_t size = 0; std::vector<std::string_view> blocks; };
        std::map<std::string, Column> columns;
        auto index_to = [](std::string& out, int n) {
            if (n < 0) json::to_cbor(n, out);
            else ckpt_head(out, 0, static_cast<std::size_t>(n));
        };
        // Consecutive checkpoints share most of their blocks. What a block refers to keeps its
        // slot, so its rows have the same bytes in every checkpoint.
        auto column = [&](const char* key, const auto& blocks, auto write_row) {
            Column& out = columns[key];
            out.blocks.reserve(blocks.size());
            for (const auto& block : blocks) {
                out.size += block->size();
                auto [known, fresh] = block_rows_.try_emplace(block.get());
                if (fresh) {
                    std::string rows;
                    for (const auto& row : *block) write_row(rows, row);
                    known->second = store_.keep(rows);
                }
                out.blocks.push_back(known->second);
            }
        };
        auto table = [&](const char* key, const auto& source, auto value) {
            column(key, source.blocks, [&](std::string& out, const auto& row) {
                out.push_back(static_cast<char>(0x82));
                index_to(out, str(row->first));
                index_to(out, value(row->second));
            });
        };
        auto names = [&](const char* key, const CheckpointSet& source) {
            column(key, source.blocks,
                   [&](std::string& out, const auto& row) { index_to(out, str(row->first)); });
        };
        auto list = [&](const char* key, const auto& source, auto slot) {
            column(key, source.blocks(),
                   [&](std::string& out, const auto& item) { index_to(out, slot(item)); });
        };
        auto string_id = [&](const std::string& value) { return str(value); };
        auto owner_id = [&](const auto& value) { return owners(*value); };
        table("r", ck.results, [&](const auto& v) { return v ? result(v) : -1; });
        table("tb", ck.tool_body_of, [&](const auto& v) { return shape(v); });
        json sheets = json::array();
        for (const auto& [id, base] : ck.sheet_bases)
            sheets.push_back(json::array({str(id), base.thickness, base.k_factor, base.default_bend_radius}));
        json imports = json::array();
        for (const auto& [h, shapes] : ck.import_cache) {
            json idx = json::array();
            for (const TopoDS_Shape& s : shapes) idx.push_back(shape(s));
            imports.push_back(json::array({h, std::move(idx)}));
        }
        list("st", ck.statuses, [&](const auto& st) { return status(st); });
        list("so", ck.solid_order, string_id);
        list("tr", ck.tool_recs, [&](const auto& tr) { return tool_rec(*tr); });
        names("c", ck.consumed);
        table("sb", ck.superseded_by, string_id);
        table("bk", ck.body_kinds, string_id);
        table("src", ck.source_of, string_id);
        table("op", ck.feature_op_of, string_id);
        names("sn", ck.seen_names);
        json fields = {{"i", index},
                       {"sh", std::move(sheets)},
                       {"br", bends(ck.bend_records)},
                       {"ic", std::move(imports)},
                       {"wm", blob(ck.weld_members)},
                       {"sm", blob(ck.sheet_metal_flat)}};
        table("fo", ck.face_owners, owner_id);
        table("eo", ck.edge_owners, owner_id);
        // The same keys and integers as json::to_cbor of the whole row.
        for (const auto& entry : columns) fields[entry.first] = nullptr;
        std::string text;
        ckpt_head(text, 0xa0, fields.size());
        for (auto it = fields.begin(); it != fields.end(); ++it) {
            json::to_cbor(it.key(), text);
            const auto found = columns.find(it.key());
            if (found == columns.end()) {
                json::to_cbor(*it, text);
                continue;
            }
            ckpt_head(text, 0x80, found->second.size);
            snaps_.append(store_.keep(text));
            text.clear();
            for (const std::string_view rows : found->second.blocks) snaps_.append(rows);
        }
        snaps_.append(store_.keep(text));
    }
    std::size_t snaps_size() const { return snaps_.size; }

    json full(const CompileResult& r, uint64_t full_key) {
        json sts = json::array();
        for (const FeatureStatus& st : r.statuses) sts.push_back(ckpt_status(st));
        json infos = json::array();
        for (const BodyInfo& b : r.bodies_info)
            infos.push_back(json::array({b.name, b.kind, b.volume, b.area, b.n_faces, b.n_edges}));
        json shapes = json::array();
        for (const TopoDS_Shape& s : r.shapes) shapes.push_back(shape(s));
        json trs = json::array();
        for (const ToolRec& tr : r.tool_recs) trs.push_back(tool_rec(tr));
        return {{"full_key", full_key},
                {"statuses", std::move(sts)},
                {"body_count", r.body_count},
                {"volume", r.volume},
                {"bodies_info", std::move(infos)},
                {"owner_map", r.owner_map},
                {"shapes", std::move(shapes)},
                {"tool_recs", std::move(trs)},
                {"wm", blob(r.weld_members)},
                {"sm", blob(r.sheet_metal_flat)},
                {"br", bends(r.sheet_metal_bends)},
                {"datums", r.datums},
                {"ok", r.ok},
                {"active_configuration", r.active_configuration},
                {"timing", json::array({r.loop_ms, r.tess_ms, r.owner_ms, r.tess_mesh_ms,
                                        r.tess_extract_ms, r.tess_write_ms})},
                {"aicm_size", static_cast<uint64_t>(r.aicm.size())},
                {"aicm_hash", ckpt_bytes_hash(r.aicm.data(), r.aicm.size())}};
    }

    // Empty when it does not fit in `budget` bytes.
    util::BytePieces finish(json root, std::size_t snaps, std::size_t budget) {
        // One set, then one reference per table entry (BinTools::Write's own layout,
        // repeated): never wraps the live shapes in a compound, which would freeze them.
        util::PieceList brep;
        {
            BinTools_ShapeSet set;
            set.SetWithTriangles(Standard_False);
            set.SetWithNormals(Standard_False);
            set.SetFormatNb(BinTools_FormatVersion_VERSION_3);
            for (const TopoDS_Shape& s : shapes_) set.Add(s);
            util::PieceWriter buffer(store_, brep);
            std::ostream os(&buffer);
            set.Write(os);
            for (const TopoDS_Shape& s : shapes_) set.Write(s, os);
            if (!os.flush()) throw std::runtime_error("cache.ckpt: shape serialization failed");
        }
        root["nshapes"] = shapes_.size();
        root["brep"] = nullptr;  // Emit the byte string directly in key order.
        root["strings"] = strings_;
        root["blobs"] = std::move(blobs_);
        root["statuses"] = std::move(statuses_);
        root["tool_recs"] = std::move(tool_recs_);
        root["owners"] = nullptr;  // as above
        root["results"] = std::move(results_);
        root["snaps"] = nullptr;  // as above, and last
        std::string text(kCkptMagic, kCkptMagicLen);
        ckpt_head(text, 0xa0, root.size());
        const auto add = [&](const util::PieceList& kept) {
            store_.append(store_.keep(text));
            store_.append(kept);
            text.clear();
        };
        for (auto it = root.begin(); it != root.end(); ++it) {
            if (it.key() == "snaps") continue;
            json::to_cbor(it.key(), text);
            if (it.key() == "brep") {
                ckpt_head(text, 0x40, brep.size);
                add(brep);
            } else if (it.key() == "owners") {
                ckpt_head(text, 0x80, owner_reps_.size());
                add(owner_pool_);
            } else {
                json::to_cbor(it.value(), text);
            }
        }
        json::to_cbor("snaps", text);
        ckpt_head(text, 0x80, snaps);
        add(snaps_);
        if (store_.size() > budget) return {};
        return std::move(store_);
    }

private:
    std::map<std::pair<const void*, int>, std::vector<std::pair<TopLoc_Location, int>>> shape_index_;
    std::vector<TopoDS_Shape> shapes_;
    std::unordered_map<std::string, int> string_index_;
    std::vector<std::string> strings_;
    std::unordered_map<std::string, int> blob_index_;
    json blobs_ = json::array();
    std::unordered_map<const FeatureStatus*, int> status_index_;
    json statuses_ = json::array();
    std::map<std::tuple<int, int, int>, int> tool_index_;
    json tool_recs_ = json::array();
    std::unordered_map<uint64_t, std::vector<int>> owner_index_;
    std::unordered_map<const TopologyOwners*, int> owner_slots_;
    std::vector<const TopologyOwners*> owner_reps_;
    std::unordered_set<std::string_view> owner_rows_;
    util::PieceList owner_pool_;  // CBOR, as the next two
    std::unordered_map<const void*, std::string_view> block_rows_;
    util::PieceList snaps_;
    util::BytePieces store_;
    std::unordered_map<const FeatureResult*, int> result_index_;
    json results_ = json::array();
};

// Decoder pools for one cache.ckpt payload. Any malformed field throws; the public
// entry point turns every throw into a `decode_error` cache miss.
class CkptReader {
public:
    CkptReader(const json& root, CkptInput& input, bool verified) : root_(root) {
        shapes_ = read_checkpoint_shapes(input.brep(root), root.at("nshapes").get<std::size_t>(),
                                         verified);
        strings_ = root.at("strings").get<std::vector<std::string>>();
        for (const json& j : root.at("blobs")) blobs_.push_back(j);
        for (const json& j : root.at("statuses"))
            statuses_.push_back(std::make_shared<const FeatureStatus>(ckpt_status_from(j)));
        // Old pattern diagnostic tools included their seed. Preserve the saved
        // geometry and checkpoints, but mark those records as unusable for overlap
        // diagnostics rather than reporting the seed's self-intersection as real.
        std::set<std::string> patterns;
        if (!root.value("pattern_copy_tools", false)) {
            for (const auto& st : statuses_)
                if (st->type == "linear_pattern" || st->type == "circular_pattern")
                    patterns.insert(st->id);
        }
        for (const json& j : root.at("tool_recs")) {
            ToolRec tr{str(j.at(0)), str(j.at(1)), shape(j.at(2))};
            if (patterns.count(tr.feature_id) && (tr.role == "add" || tr.role == "cut"))
                tr.role = "legacy_pattern_" + tr.role;
            tool_recs_.push_back(std::make_shared<const ToolRec>(std::move(tr)));
        }
        for (IndexColumn& rows : input.owners(root)) {
            std::vector<std::string> ids;
            ids.reserve(rows.size());
            for (const IndexEntry& row : rows) {
                ids.push_back(strings_.at(row[1]));
                if (row[0] < 0 || static_cast<std::size_t>(row[0]) != ids.size())
                    throw std::runtime_error("cache.ckpt: owner table is not in order");
            }
            owners_.push_back(std::make_shared<const TopologyOwners>(ids));
            rows = {};
        }
        results_.resize(root.at("results").size());
    }

    TopoDS_Shape shape(const json& j) const {
        const long long i = j.get<long long>();
        if (i < 0) return TopoDS_Shape();
        return shapes_.at(static_cast<std::size_t>(i));
    }
    // The tables beside the shapes say what each one is; the kernel's casts do not check.
    TopoDS_Shape shape(const json& j, TopAbs_ShapeEnum kind) const {
        TopoDS_Shape s = shape(j);
        if (s.IsNull() || s.ShapeType() != kind)
            throw std::runtime_error("cache.ckpt: a shape of another kind");
        return s;
    }
    const std::string& str(const json& j) const { return strings_.at(j.get<std::size_t>()); }
    const json& blob(const json& j) const { return blobs_.at(j.get<std::size_t>()); }
    const auto& tool_rec(const json& j) const { return tool_recs_.at(j.get<std::size_t>()); }

    FeatureResultPtr result(int i) {
        if (i < 0) return nullptr;
        FeatureResultPtr& slot = results_.at(static_cast<std::size_t>(i));
        if (slot) return slot;
        const json& e = root_.at("results").at(static_cast<std::size_t>(i));
        switch (e.at("k").get<int>()) {
            case 0: {
                SketchResult v;
                for (const json& f : e.at("faces")) v.faces.push_back(TopoDS::Face(shape(f, TopAbs_FACE)));
                v.plane = ckpt_plane_from(e.at("plane"));
                v.entities = e.at("entities");
                slot = std::make_shared<FeatureResult>(std::move(v));
                break;
            }
            case 1: slot = std::make_shared<FeatureResult>(SolidResult{shape(e.at("shape"))}); break;
            case 2:
                slot = std::make_shared<FeatureResult>(
                    PlaneResult{ckpt_plane_from(e.at("plane")), e.at("csys").get<bool>()});
                break;
            case 3:
                slot = std::make_shared<FeatureResult>(
                    AxisResult{ckpt_vec(e.at("p"), 0), ckpt_vec(e.at("d"), 0)});
                break;
            case 4: slot = std::make_shared<FeatureResult>(PointResult{ckpt_vec(e.at("p"), 0)}); break;
            case 5: {
                const json& w = e.at("wire");
                slot = std::make_shared<FeatureResult>(
                    CurveResult{w.get<long long>() < 0 ? TopoDS_Wire()
                                                       : TopoDS::Wire(shape(w, TopAbs_WIRE)),
                                ckpt_plane_from(e.at("plane"))});
                break;
            }
            case 6: {
                Sketch3DResult v;
                for (const json& w : e.at("wires")) v.wires.push_back(TopoDS::Wire(shape(w, TopAbs_WIRE)));
                v.entities = e.at("entities");
                slot = std::make_shared<FeatureResult>(std::move(v));
                break;
            }
            default: throw std::runtime_error("cache.ckpt: unknown result kind");
        }
        return slot;
    }

    std::vector<::geom::BendRecord> bends(const json& rows) const {
        std::vector<::geom::BendRecord> records;
        records.reserve(rows.size());
        for (const json& b : rows) {
            ::geom::BendRecord r;
            r.angle = b.at(0).get<double>();
            r.radius = b.at(1).get<double>();
            r.thickness = b.at(2).get<double>();
            r.bend_allowance = b.at(3).get<double>();
            r.wall_length = b.at(4).get<double>();
            r.position = b.at(5).get<std::string>();
            r.p_start = ckpt_vec(b.at(6), 0);
            r.p_end = ckpt_vec(b.at(7), 0);
            r.e_dir = ckpt_vec(b.at(8), 0);
            r.length_dir = ckpt_vec(b.at(9), 0);
            r.fold_dir = ckpt_vec(b.at(10), 0);
            r.parent_index = b.at(11).get<int>();
            r.feature_id = str(b.at(12));
            records.push_back(std::move(r));
        }
        return records;
    }

    std::shared_ptr<const CompileCkpt> snap(const SnapshotRow& row, uint64_t chain_hash,
                                            uint64_t parent_hash, const CompileCkpt& prev) {
        auto ck = std::make_shared<CompileCkpt>();
        ck->chain_hash = chain_hash;
        ck->parent_hash = parent_hash;
        const auto& e = row.fields;
        const auto& columns = row.indices;
        auto key = [&](const IndexEntry& kv) -> const auto& { return strings_.at(kv[0]); };
        auto value = [&](const IndexEntry& kv) -> const auto& { return strings_.at(kv[1]); };
        auto owners = [&](const IndexEntry& kv) -> const auto& { return owners_.at(kv[1]); };
        auto no_value = [](const IndexEntry&) { return std::monostate{}; };
        ck->results.capture(columns.at("r"), prev.results, key,
                            [&](const IndexEntry& kv) { return result(kv[1]); });
        ck->consumed.capture(columns.at("c"), prev.consumed, key, no_value);
        ck->superseded_by.capture(columns.at("sb"), prev.superseded_by, key, value);
        std::vector<std::string> order;
        order.reserve(columns.at("so").size());
        for (const auto& s : columns.at("so")) order.push_back(key(s));
        ck->solid_order.capture(order, prev.solid_order);
        ck->body_kinds.capture(columns.at("bk"), prev.body_kinds, key, value);
        ck->source_of.capture(columns.at("src"), prev.source_of, key, value);
        ck->tool_body_of.capture(columns.at("tb"), prev.tool_body_of, key,
                                 [&](const IndexEntry& kv) { return shape(kv[1]); });
        ck->feature_op_of.capture(columns.at("op"), prev.feature_op_of, key, value);
        ck->seen_names.capture(columns.at("sn"), prev.seen_names, key, no_value);
        for (const json& sh : e.at("sh"))
            ck->sheet_bases.emplace(str(sh.at(0)), SheetBase{sh.at(1).get<double>(),
                sh.at(2).get<double>(), sh.at(3).get<double>()});
        ck->bend_records = bends(e.at("br"));
        for (const json& kv : e.at("ic")) {
            std::vector<TopoDS_Shape> shapes;
            for (const json& s : kv.at(1)) shapes.push_back(shape(s));
            ck->import_cache.emplace(kv.at(0).get<uint64_t>(), std::move(shapes));
        }
        std::vector<std::shared_ptr<const FeatureStatus>> statuses;
        statuses.reserve(columns.at("st").size());
        for (const auto& s : columns.at("st")) statuses.push_back(statuses_.at(s[0]));
        ck->statuses.capture(statuses, prev.statuses);
        std::vector<std::shared_ptr<const ToolRec>> tools;
        tools.reserve(columns.at("tr").size());
        for (const auto& t : columns.at("tr")) tools.push_back(tool_recs_.at(t[0]));
        ck->tool_recs.capture(tools, prev.tool_recs);
        ck->weld_members = blob(e.at("wm"));
        ck->sheet_metal_flat = blob(e.at("sm"));
        ck->face_owners.capture(columns.at("fo"), prev.face_owners, key, owners);
        ck->edge_owners.capture(columns.at("eo"), prev.edge_owners, key, owners);
        return ck;
    }

    std::shared_ptr<const CompileResult> full(const json& e, ::aicm::CowVec<uint8_t> aicm) const {
        auto r = std::make_shared<CompileResult>();
        for (const json& s : e.at("statuses")) r->statuses.push_back(ckpt_status_from(s));
        r->aicm = std::move(aicm);
        r->body_count = e.at("body_count").get<int>();
        r->volume = e.at("volume").get<double>();
        for (const json& b : e.at("bodies_info"))
            r->bodies_info.push_back(BodyInfo{b.at(0).get<std::string>(), b.at(1).get<std::string>(),
                                              b.at(2).get<double>(), b.at(3).get<double>(),
                                              b.at(4).get<int>(), b.at(5).get<int>()});
        r->owner_map = e.at("owner_map");
        for (const json& s : e.at("shapes")) r->shapes.push_back(shape(s));
        for (const json& t : e.at("tool_recs")) r->tool_recs.push_back(*tool_rec(t));
        r->weld_members = blob(e.at("wm"));
        r->sheet_metal_flat = blob(e.at("sm"));
        r->sheet_metal_bends = bends(e.at("br"));
        r->datums = e.at("datums");
        r->ok = e.at("ok").get<bool>();
        r->active_configuration = e.at("active_configuration").get<std::string>();
        const json& t = e.at("timing");
        r->loop_ms = t.at(0).get<double>();
        r->tess_ms = t.at(1).get<double>();
        r->owner_ms = t.at(2).get<double>();
        r->tess_mesh_ms = t.at(3).get<double>();
        r->tess_extract_ms = t.at(4).get<double>();
        r->tess_write_ms = t.at(5).get<double>();
        r->features_reused = 0;
        r->features_executed = static_cast<int>(std::count_if(
            r->statuses.begin(), r->statuses.end(),
            [](const FeatureStatus& st) { return !st.rolled_back; }));
        return r;
    }

private:
    const json& root_;
    std::vector<TopoDS_Shape> shapes_;
    std::vector<std::string> strings_;
    std::vector<json> blobs_;
    std::vector<std::shared_ptr<const FeatureStatus>> statuses_;
    std::vector<std::shared_ptr<const ToolRec>> tool_recs_;
    std::vector<std::shared_ptr<const TopologyOwners>> owners_;
    std::vector<FeatureResultPtr> results_;
};

// The compile inputs of the session-display lane for `doc` (what compile_session hashes).
struct CkptInputs {
    json features;
    std::string active_configuration;
};

CkptInputs ckpt_inputs(const json& doc) {
    // Checkpoint encoding can finish on a background thread at process exit.
    static const json& empty = *new const json(json::array());
    const json& base = doc.contains("features") && doc.at("features").is_array()
                           ? doc.at("features") : empty;
    auto [cfg_name, cfg] = resolve_active_config(doc);
    return {config_effective_features(base, cfg), cfg_name};
}

}  // namespace

void compile_cache_leave_meshes(CompileCache& cache, const std::vector<TopoDS_Shape>& shown,
                                std::size_t budget) {
    // An unchanged document gets the last result back as it is.
    std::vector<TopoDS_Shape> all = shown;
    if (cache.last_result)
        all.insert(all.end(), cache.last_result->shapes.begin(), cache.last_result->shapes.end());
    cache.past_meshes.leave(all, budget);
}

std::shared_ptr<const CompileResult> compile_cache_full_result(const CompileCache& cache) {
    return cache.last_result;
}

uint64_t compile_cache_stamp(const CompileCache& cache) { return cache.stamp; }

std::size_t compile_cache_body_count(const CompileCache& cache) { return cache.body_cache.size(); }

FeatureInput compile_feature_input(const json& doc, const json& env, const CompileCache* cache,
                                   ::geom::DisplayQuality quality, const std::string& feature_id) {
    FeatureInput out;
    try {
        const CkptInputs in = ckpt_inputs(doc);
        std::size_t index = in.features.size();
        for (std::size_t i = 0; i < in.features.size(); ++i)
            if (in.features[i].is_object() &&
                in.features[i].value("id", std::string()) == feature_id) { index = i; break; }
        if (index == in.features.size()) {
            out.error = "feature '" + feature_id + "' is not in the active configuration's history";
            return out;
        }
        const std::string previous = index > 0 && in.features[index - 1].is_object()
            ? in.features[index - 1].value("id", std::string()) : std::string();
        if (previous.empty()) {
            out.error = "feature '" + feature_id + "' has no earlier feature, so no input body";
            return out;
        }
        // The solid it targets: an explicit `body` ref, else the running top solid (body_ref()).
        std::string wanted;
        const json feat = normalize_feature(in.features[index]);
        if (feat.contains("body")) {
            wanted = selector_owner_id(feat["body"]);
            if (wanted.empty()) {
                out.error = "the body ref of '" + feature_id + "' does not name a feature id";
                return out;
            }
        }
        // Fast path: the checkpoint after the first `index` features IS the input state. The
        // chain hash folds every earlier feature, so one equality proves the whole prefix.
        if (cache && index < cache->snaps.size() && cache->snaps[index]) {
            const std::vector<uint64_t> chain = cc_chain(doc, in.features, env,
                in.active_configuration, quality, true, false);
            if (index < chain.size() && index < cache->chain.size() &&
                chain[index] == cache->chain[index]) {
                const CompileCkpt& ck = *cache->snaps[index];
                std::string id = wanted;
                for (std::size_t i = ck.solid_order.size(); id.empty() && i-- > 0;)
                    if (!ck.consumed.find(ck.solid_order[i])) id = ck.solid_order[i];
                const auto* found = id.empty() ? nullptr : ck.results.find(id);
                if (found && *found && std::holds_alternative<SolidResult>(**found)) {
                    const TopoDS_Shape& shape = std::get<SolidResult>(**found).shape;
                    if (!shape.IsNull()) {
                        out.body = shape;
                        out.body_id = id;
                        out.from_checkpoint = true;
                        return out;
                    }
                }
            }
        }
        json prefix = doc;
        prefix["rollback_after"] = previous;
        std::shared_ptr<CompileCache> scratch = cache ? copy_compile_cache(*cache)
                                                      : make_compile_cache();
        const CompileResult pre = compile_document(prefix, env, scratch.get(), quality);
        const bool rolled_back = std::any_of(pre.statuses.begin(), pre.statuses.end(),
            [&](const FeatureStatus& st) { return st.id == feature_id && st.rolled_back; });
        if (!rolled_back) {
            out.error = "could not roll the history back to just before '" + feature_id + "'";
            return out;
        }
        std::size_t chosen = pre.shapes.size();
        if (wanted.empty()) {
            if (!pre.shapes.empty()) chosen = pre.shapes.size() - 1;
        } else {
            for (std::size_t i = 0; i < pre.shapes.size() && i < pre.bodies_info.size(); ++i)
                if (pre.bodies_info[i].name == wanted) { chosen = i; break; }
        }
        if (chosen >= pre.shapes.size() || pre.shapes[chosen].IsNull()) {
            out.error = "no input body for '" + feature_id + "' before it" +
                        (wanted.empty() ? std::string() : " (body '" + wanted + "' not found)");
            return out;
        }
        out.body = pre.shapes[chosen];
        out.body_id = chosen < pre.bodies_info.size() ? pre.bodies_info[chosen].name : wanted;
    } catch (const std::exception& e) {
        out.body = TopoDS_Shape();
        out.error = std::string("input body unavailable: ") + e.what();
    }
    return out;
}

util::BytePieces compile_cache_encode(const CompileCache& cache, const json& doc, const json& env,
                                      ::geom::DisplayQuality quality, const std::string& engine_key,
                                      const std::string& doc_hash, std::size_t budget_bytes,
                                      json& report) {
    report = {{"written", false}, {"bytes", 0}, {"checkpoints_total", 0},
              {"checkpoints_written", 0}, {"checkpoints_dropped", 0}, {"full_result", false}};
    const CkptInputs in = ckpt_inputs(doc);
    const std::size_t n = in.features.size();
    if (n == 0) {
        report["reason"] = "no_features";
        return {};
    }
    if (n > kCompileCacheMaxFeatures) {
        report["reason"] = "too_many_features";
        return {};
    }
    const std::vector<uint64_t> chain =
        cc_chain(doc, in.features, env, in.active_configuration, quality, true, false);
    // Deepest index whose chain still matches the cached compile: only those checkpoints
    // describe THIS document (the cache holds the last compile, which doc_save just ran).
    std::size_t m = 0;
    bool any = false;
    for (std::size_t i = 0; i < std::min(chain.size(), cache.chain.size()); ++i) {
        if (chain[i] != cache.chain[i]) break;
        m = i;
        any = true;
    }
    if (!any) {
        report["reason"] = "not_built_this_session";
        return {};
    }
    // Checkpoints only after an unbroken run of successful features: a feature that
    // failed is re-attempted on reopen instead of replaying its recorded failure.
    std::size_t ok_prefix = m;
    for (std::size_t i = m; i >= 1; --i) {
        if (i < cache.snaps.size() && cache.snaps[i]) {
            const auto& sts = cache.snaps[i]->statuses;
            for (std::size_t k = 0; k < sts.size() && k < ok_prefix; ++k)
                if (!sts[k]->ok) { ok_prefix = k; break; }
            break;
        }
    }
    std::vector<std::size_t> keep;
    for (std::size_t i = 1; i <= ok_prefix && i < cache.snaps.size(); ++i)
        if (cache.snaps[i]) keep.push_back(i);
    const std::size_t total = keep.size();
    bool full = m == n && cache.last_result && cache.last_result->ok &&
                cache.full_key == cc_full_key(doc, chain.back());
    std::string reason;
    if (ok_prefix < m) {
        reason = "feature_failed";
        report["omitted_after_failure"] = m - ok_prefix;
    } else if (m < n) {
        reason = "partial_build";
    }
    if (keep.empty() && !full) {
        report["reason"] = reason.empty() ? "no_checkpoints" : reason;
        return {};
    }
    report["checkpoints_total"] = total;
    for (;;) {
        CkptWriter w;
        json root = {{"format", kCkptFormat},
                     {"engine", engine_key},
                     {"pattern_copy_tools", true},
                     {"doc_hash", doc_hash},
                     {"quality", ::geom::display_quality_name(quality)},
                     {"chain", std::vector<uint64_t>(cache.chain.begin(),
                                                     cache.chain.begin() + static_cast<std::ptrdiff_t>(m + 1))}};
        for (std::size_t i : keep) {
            w.snap(i, *cache.snaps[i]);
            if (w.snaps_size() > budget_bytes) break;
        }
        util::BytePieces out;
        if (w.snaps_size() <= budget_bytes) {
            root["full"] = full ? w.full(*cache.last_result, cache.full_key) : json(nullptr);
            out = w.finish(std::move(root), keep.size(), budget_bytes);
        }
        if (!out.empty()) {
            report["written"] = true;
            report["bytes"] = out.size();
            report["checkpoints_written"] = keep.size();
            report["checkpoints_dropped"] = total - keep.size();
            report["full_result"] = full;
            if (!reason.empty()) report["reason"] = reason;
            return out;
        }
        // Over the container budget: drop the OLDEST half of the kept checkpoints (the
        // deepest ones serve the common tail edit), then the full result.
        reason = "budget";
        if (!keep.empty()) {
            keep.erase(keep.begin(), keep.begin() + static_cast<std::ptrdiff_t>((keep.size() + 1) / 2));
            continue;
        }
        if (full) {
            full = false;
            continue;
        }
        report["checkpoints_dropped"] = total;
        report["reason"] = reason;
        return {};
    }
}

std::shared_ptr<CompileCache> compile_cache_decode(const std::string& blob, const json& doc,
                                                   const json& env, ::geom::DisplayQuality quality,
                                                   const std::string& engine_key,
                                                   const ::aicm::CowVec<uint8_t>* aicm,
                                                   json& report,
                                                   bool verified) {
    report = {{"restored", false}, {"checkpoints", 0}, {"matched_features", 0},
              {"full_result", false}};
    try {
        if (blob.size() < kCkptMagicLen || blob.compare(0, kCkptMagicLen, kCkptMagic) != 0) {
            report["reason"] = "decode_error";
            return nullptr;
        }
        CkptInput input(blob);
        json root = input.header();
        if (root.at("format").get<int>() != kCkptFormat) {
            report["reason"] = "decode_error";
            return nullptr;
        }
        if (!stepplus_cache_engine_matches(root.at("engine").get<std::string>(), engine_key)) {
            report["reason"] = "engine_key";
            return nullptr;
        }
        ::geom::DisplayQuality saved_quality = quality;
        if (!::geom::display_quality_parse(root.at("quality").get<std::string>(), saved_quality)) {
            report["reason"] = "decode_error";
            return nullptr;
        }
        const CkptInputs in = ckpt_inputs(doc);
        const std::size_t n = in.features.size();
        if (n == 0 || n > kCompileCacheMaxFeatures) {
            report["reason"] = "chain_mismatch";
            return nullptr;
        }
        const auto stored = root.at("chain").get<std::vector<uint64_t>>();
        const std::vector<uint64_t> saved_chain =
            cc_chain(doc, in.features, env, in.active_configuration, saved_quality, true, false);
        std::size_t m = 0;
        bool any = false;
        for (std::size_t i = 0; i < std::min(stored.size(), saved_chain.size()); ++i) {
            if (stored[i] != saved_chain[i]) break;
            m = i;
            any = true;
        }
        if (!any) {
            report["reason"] = "chain_mismatch";
            return nullptr;
        }
        // Re-key the matching prefix to the session's display tier: checkpoints carry exact
        // B-rep only, so a different tier simply re-meshes the surviving bodies.
        std::vector<uint64_t> chain = saved_quality == quality
            ? saved_chain
            : cc_chain(doc, in.features, env, in.active_configuration, quality, true, false);
        chain.resize(m + 1);

        CkptReader rd(root, input, verified);
        auto cache = std::make_shared<CompileCache>();
        cache->snaps.resize(m + 1);
        std::size_t restored = 0;
        input.snapshots(root, [&](const SnapshotRow& row) {
            const std::size_t i = row.fields.at("i").get<std::size_t>();
            if (i == 0 || i > m) return;
            if (cache->snaps[i]) throw std::runtime_error("cache.ckpt: duplicate checkpoint");
            cache->snaps[i] = rd.snap(row, chain[i], chain[i - 1],
                                      previous_or_empty(cache->snaps[i - 1]));
            ++restored;
        });
        cache->chain = std::move(chain);
        report["matched_features"] = m;
        report["features"] = n;
        report["checkpoints"] = restored;

        const json& full = root.at("full");
        std::string why_not_full;
        if (full.is_null()) why_not_full = "not_saved";
        else if (m != n) why_not_full = "chain_mismatch";
        else if (saved_quality != quality) why_not_full = "display_quality";
        else if (full.at("full_key").get<uint64_t>() != cc_full_key(doc, cache->chain.back()))
            why_not_full = "appearance_changed";
        else if (!aicm || aicm->size() != full.at("aicm_size").get<uint64_t>() ||
                 ckpt_bytes_hash(aicm->data(), aicm->size()) != full.at("aicm_hash").get<uint64_t>())
            why_not_full = "mesh_mismatch";
        if (why_not_full.empty()) {
            cache->last_result = rd.full(full, *aicm);
            cache->full_key = full.at("full_key").get<uint64_t>();
            // Body indexing is an optional acceleration; an unusable packet must
            // not discard otherwise valid geometry and feature checkpoints.
            try { cc_index_body_cache(*cache, doc, quality); }
            catch (...) { cache->body_cache.clear(); }
            report["full_result"] = true;
        } else {
            report["full_result_reason"] = why_not_full;
        }
        if (restored == 0 && !cache->last_result) {
            report["reason"] = m < n ? "chain_mismatch" : why_not_full;
            return nullptr;
        }
        if (m < n) report["reason"] = "chain_mismatch";  // partial: only the matching prefix
        cache->stamp = cc_next_stamp();
        report["restored"] = true;
        return cache;
    } catch (const std::exception& e) {
        report = {{"restored", false}, {"checkpoints", 0}, {"matched_features", 0},
                  {"full_result", false}, {"reason", "decode_error"}, {"detail", e.what()}};
        return nullptr;
    } catch (...) {
        report = {{"restored", false}, {"checkpoints", 0}, {"matched_features", 0},
                  {"full_result", false}, {"reason", "decode_error"}};
        return nullptr;
    }
}

void tessellate_solved_bodies(const json& doc, CompileResult& r, ::geom::DisplayQuality quality,
                              bool tessellate) {
    if (r.bodies_info.size() != r.shapes.size())
        throw std::runtime_error("tessellate_solved_bodies: one body record per shape required");
    const auto t0 = std::chrono::steady_clock::now();
    if (tessellate) ::geom::tess_timing_reset();
    std::vector<aicm::AicmBody> bodies;
    const float color[3] = {0.71f, 0.76f, 0.82f};  // default dielectric grey (as compile)
    r.volume = 0.0;
    for (std::size_t i = 0; i < r.shapes.size(); ++i) {
        const TopoDS_Shape& shape = r.shapes[i];
        BodyInfo& bi = r.bodies_info[i];
        const bool is_surface = bi.kind == "surface";
        const uint32_t body_num = static_cast<uint32_t>(i + 1);
        if (tessellate) {
            float bcolor[3] = {color[0], color[1], color[2]};
            float bmetal = 0.0f, brough = 0.5f;
            apply_doc_appearance(doc, body_num, bcolor, bmetal, brough);
            const ::geom::DisplayDeflections defl = ::geom::display_deflections(quality, shape);
            aicm::AicmBody b = ::geom::tessellate_body(shape, body_num, bi.name, bcolor,
                                                       defl.lin, defl.ang, bmetal, brough);
            apply_doc_face_appearances(doc, body_num, shape, b);
            bodies.push_back(std::move(b));
        }
        double vol = 0.0;
        if (!is_surface && tessellate) {
            vol = ::geom::shape_volume(shape);
        } else if (!is_surface) {
            GProp_GProps gp;
            BRepGProp::VolumeProperties(shape, gp);
            vol = gp.Mass();
        }
        bi.volume = vol;
        bi.area = ::geom::shape_area(shape);
        bi.n_faces = ::geom::shape_face_count(shape);
        bi.n_edges = ::geom::shape_edge_count(shape);
        r.volume += vol;
    }
    r.body_count = static_cast<int>(r.shapes.size());
    if (!tessellate) return;
    const auto tw = std::chrono::steady_clock::now();
    r.aicm = aicm::write_aicm(bodies);
    const auto t1 = std::chrono::steady_clock::now();
    r.tess_write_ms = std::chrono::duration<double, std::milli>(t1 - tw).count();
    r.tess_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const ::geom::TessTiming tt = ::geom::tess_timing_read();
    r.tess_mesh_ms = tt.mesh_ms;
    r.tess_extract_ms = tt.extract_ms;
}

// --------------------------------------------------------------- push-pull (Instant3D)
// Port of engine/doc/instant3d.py plan_edit + helpers. NEVER mutates the doc.
namespace {

constexpr double kPpMinDim = 0.1;        // smallest length/depth/radius a drag may leave (mm)
constexpr double kPpParallelTol = 0.966;  // |cos| >= this (~15deg) counts a normal as axis-aligned

std::optional<double> pp_dim_value(const json& feat, const std::string& key) {
    if (!feat.contains("params") || !feat["params"].is_object()) return std::nullopt;
    const json& p = feat["params"];
    auto it = p.find(key);
    if (it == p.end()) return std::nullopt;
    const json* val = it->is_object() ? (it->contains("value") ? &(*it)["value"] : nullptr) : &*it;
    if (!val || val->is_boolean() || !val->is_number()) return std::nullopt;
    return val->get<double>();
}

bool pp_has_expr(const json& feat, const std::string& key) {
    if (!feat.contains("params") || !feat["params"].is_object()) return false;
    auto it = feat["params"].find(key);
    if (it == feat["params"].end() || !it->is_object()) return false;
    auto e = it->find("expr");
    return e != it->end() && e->is_string() && !e->get<std::string>().empty();
}

std::string pp_axis_label(const std::optional<Eigen::Vector3d>& axis) {
    if (!axis) return "";
    Eigen::Vector3d a = *axis;
    double n = a.norm();
    if (n > 1e-12) a /= n;
    const std::pair<const char*, Eigen::Vector3d> bases[] = {
        {"x", {1, 0, 0}}, {"y", {0, 1, 0}}, {"z", {0, 0, 1}}};
    for (const auto& [lbl, base] : bases)
        if (std::abs(a.dot(base)) >= kPpParallelTol) return lbl;
    return "";
}

const json* pp_feature_by_id(const json& doc, const std::string& fid) {
    if (!doc.contains("features") || !doc["features"].is_array()) return nullptr;
    for (const json& f : doc["features"])
        if (f.is_object() && f.value("id", std::string()) == fid) return &f;
    return nullptr;
}

// The extrude direction (= owning sketch's plane normal) for a blind extrude, or
// nullopt when it can't be resolved cheaply (a datum-plane sketch) — in which case
// the caller skips the cap/side-wall test, exactly as the Python _extrude_axis does.
std::optional<Eigen::Vector3d> pp_extrude_axis(const json& doc, const json& feat) {
    if (!feat.contains("refs") || !feat["refs"].is_object()) return std::nullopt;
    const json& refs = feat["refs"];
    if (!refs.contains("profile") || !refs["profile"].is_array()) return std::nullopt;
    std::string sketch_fid;
    for (const json& p : refs["profile"])
        if (p.is_object() && p.value("kind", std::string()) == "region" &&
            p.contains("sketch") && p["sketch"].is_string()) {
            sketch_fid = p["sketch"].get<std::string>();
            break;
        }
    if (sketch_fid.empty()) return std::nullopt;
    const json* sfeat = pp_feature_by_id(doc, sketch_fid);
    if (!sfeat) return std::nullopt;
    std::string pref = "top";
    if (sfeat->contains("refs") && (*sfeat)["refs"].is_object() &&
        (*sfeat)["refs"].value("plane", json()).is_string())
        pref = (*sfeat)["refs"]["plane"].get<std::string>();
    else if (sfeat->contains("params") && (*sfeat)["params"].is_object() &&
             (*sfeat)["params"].value("plane", json()).is_string())
        pref = (*sfeat)["params"]["plane"].get<std::string>();
    if (pref.rfind("plane.", 0) == 0) pref = pref.substr(6);
    if (pref != "top" && pref != "front" && pref != "right") return std::nullopt;
    return plane_from_name(pref).normal;
}

// Fill new_value/clamped for a length-style param (instant3d.py _length_plan); sets
// draggable=false+reason when the param is expr-driven.
void pp_length_plan(PushPullPlan& plan, const json& feat, const std::string& key, double old,
                    double distance, const std::string& axis_lbl) {
    if (pp_has_expr(feat, key)) {
        plan.draggable = false;
        plan.reason = "param '" + key + "' is equation-driven (expr) — edit the equation instead";
        return;
    }
    double nv = old + distance;
    bool clamped = false;
    if (nv < kPpMinDim) { nv = kPpMinDim; clamped = true; }
    plan.draggable = true;
    plan.param = key;
    plan.old_value = old;
    plan.new_value = nv;
    plan.clamped = clamped;
    plan.axis = axis_lbl;
    plan.has_axis = !axis_lbl.empty();
}

void pp_set_not_draggable(PushPullPlan& plan, const std::string& reason) {
    plan.draggable = false;
    plan.reason = reason;
}

// plan_edit dispatch on the face surface + feature type -> the single drivable param.
void pp_plan_edit(const json& doc, const json& feat, const TopoInfo& info, double distance,
                  PushPullPlan& plan) {
    const std::string& ftype = plan.ftype;
    const std::string surf = info.surf.value_or("");

    if (surf == "plane") {
        // An offset/midplane datum's planar face moves with its offset param.
        if (ftype == "plane" && pp_dim_value(feat, "offset").has_value()) {
            const std::string key = "offset";
            if (pp_has_expr(feat, key)) {
                pp_set_not_draggable(plan, "param 'offset' is equation-driven (expr)");
                return;
            }
            double old = *pp_dim_value(feat, key);
            plan.draggable = true;
            plan.param = key;
            plan.old_value = old;
            plan.new_value = old + distance;  // offset is unclamped (can go negative)
            plan.clamped = false;
            plan.axis = "normal";
            plan.has_axis = true;
            return;
        }
        // _plan_for_planar
        std::string axis_lbl = pp_axis_label(info.axis);
        if (ftype == "box") {
            if (axis_lbl.empty()) {
                pp_set_not_draggable(plan, "box face normal is not aligned to a principal axis");
                return;
            }
            const std::string key = axis_lbl == "x" ? "length" : axis_lbl == "y" ? "width" : "height";
            double old = pp_dim_value(feat, key).value_or(20.0);
            pp_length_plan(plan, feat, key, old, distance, axis_lbl);
            return;
        }
        if (ftype == "cylinder" || ftype == "cone") {
            double old = pp_dim_value(feat, "height").value_or(20.0);
            pp_length_plan(plan, feat, "height", old, distance, axis_lbl.empty() ? "axial" : axis_lbl);
            return;
        }
        if (ftype == "extrude") {
            const json& p = feat.contains("params") && feat["params"].is_object() ? feat["params"]
                                                                                  : json::object();
            std::string end = p.is_object() ? p.value("end", std::string("blind")) : "blind";
            if (end != "blind") {
                pp_set_not_draggable(
                    plan, "extrude end condition '" + end + "' has no single blind-depth param to drag");
                return;
            }
            std::optional<Eigen::Vector3d> ext_axis = pp_extrude_axis(doc, feat);
            if (ext_axis && info.axis) {
                Eigen::Vector3d a = *info.axis;
                double n = a.norm();
                if (n > 1e-12) a /= n;
                if (std::abs(a.dot(*ext_axis)) < kPpParallelTol) {
                    pp_set_not_draggable(plan,
                        "dragged face is a side wall of the extrude (normal perpendicular to the "
                        "extrude axis), not a depth cap");
                    return;
                }
            }
            double old = pp_dim_value(feat, "depth").value_or(10.0);
            pp_length_plan(plan, feat, "depth", old, distance, axis_lbl.empty() ? "n" : axis_lbl);
            return;
        }
        pp_set_not_draggable(plan, "planar face of feature type '" + ftype + "' is not push-pull drivable");
        return;
    }
    if (surf == "cylinder") {
        if (ftype == "cylinder") {
            const std::string key = "radius";
            if (pp_has_expr(feat, key)) {
                pp_set_not_draggable(plan, "param 'radius' is equation-driven (expr)");
                return;
            }
            double old = pp_dim_value(feat, key).value_or(10.0);
            double nv = old + distance;
            bool clamped = false;
            if (nv < kPpMinDim) { nv = kPpMinDim; clamped = true; }
            plan.draggable = true;
            plan.param = key;
            plan.old_value = old;
            plan.new_value = nv;
            plan.clamped = clamped;
            plan.axis = "radial";
            plan.has_axis = true;
            return;
        }
        if (ftype == "hole") {
            const json& p = feat.contains("params") && feat["params"].is_object() ? feat["params"]
                                                                                  : json::object();
            std::string standard = p.is_object() && p.contains("standard") && p["standard"].is_string()
                                       ? p["standard"].get<std::string>() : "custom";
            if (standard != "custom") {
                pp_set_not_draggable(plan,
                    "hole bore is driven by standard '" + standard + "', not a free diameter");
                return;
            }
            const std::string key = "diameter";
            if (pp_has_expr(feat, key)) {
                pp_set_not_draggable(plan, "param 'diameter' is equation-driven (expr)");
                return;
            }
            double old = pp_dim_value(feat, key).value_or(3.4);
            double nv = old + 2.0 * distance;  // radial change doubles the diameter
            bool clamped = false;
            if (nv < kPpMinDim) { nv = kPpMinDim; clamped = true; }
            plan.draggable = true;
            plan.param = key;
            plan.old_value = old;
            plan.new_value = nv;
            plan.clamped = clamped;
            plan.axis = "radial";
            plan.has_axis = true;
            return;
        }
        pp_set_not_draggable(plan, "cylindrical face of feature type '" + ftype + "' is not push-pull drivable");
        return;
    }
    if (ftype == "revolve") {
        pp_set_not_draggable(plan, "revolve is angle-driven; dragging a revolved face is not a push-pull");
        return;
    }
    pp_set_not_draggable(plan, "face surface '" + surf + "' of feature '" + ftype +
                                   "' maps to no single push-pull param");
}

}  // namespace

PushPullPlan plan_push_pull(const json& doc, const json& env, int body_id, int topo_id,
                            double distance) {
    PushPullPlan plan;
    if (doc.is_object() && doc.value("schema", std::string()) == "aicad.asm/1")
        throw OpError("invalid_op", "doc_push_pull: not supported on assemblies", {{"reason", "assembly"}});

    CompileResult r = compile_document(doc, env);
    const int nbodies = static_cast<int>(r.shapes.size());
    if (body_id < 1 || body_id > nbodies)
        throw OpError("invalid_op",
                      "body_id " + std::to_string(body_id) + " out of range (1.." +
                          std::to_string(nbodies) + ")",
                      {{"reason", "bad body_id"}});
    const TopoDS_Shape& shape = r.shapes[body_id - 1];
    std::vector<TopoInfo> infos = describe_faces(shape);
    const int nfaces = static_cast<int>(infos.size());
    if (topo_id < 1 || topo_id > nfaces)
        throw OpError("invalid_op",
                      "topo_id " + std::to_string(topo_id) + " out of range (1.." +
                          std::to_string(nfaces) + ") for faces",
                      {{"reason", "bad topo_id"}});
    const TopoInfo& info = infos[topo_id - 1];

    // Owner = the feature owning (body_id, topo_id) per the owner map (same scan as
    // resolve_pick; FACE describe order == MapShapes order, so topo_id aligns).
    std::optional<std::string> owner;
    if (r.owner_map.is_object()) {
        for (auto it = r.owner_map.begin(); it != r.owner_map.end() && !owner; ++it) {
            const json& rec = it.value();
            if (!rec.contains("faces") || !rec["faces"].is_array()) continue;
            for (const json& pr : rec["faces"])
                if (pr.is_array() && pr.size() == 2 && pr[0].get<int>() == body_id &&
                    pr[1].get<int>() == topo_id) {
                    owner = it.key();
                    break;
                }
        }
    }
    if (!owner) {
        pp_set_not_draggable(plan, "picked face has no owning feature in the owner map");
        return plan;
    }
    plan.owner_fid = *owner;
    const json* feat = pp_feature_by_id(doc, *owner);
    if (!feat) {
        pp_set_not_draggable(plan, "owner feature '" + *owner + "' not found in the document");
        return plan;
    }
    plan.ftype = feat->value("type", std::string());
    pp_plan_edit(doc, *feat, info, distance, plan);
    return plan;
}

}  // namespace chudware::doc
