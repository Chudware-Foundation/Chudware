#pragma once

#include "doc/session_internal.h"

#include <cctype>
#include <cstdlib>
#include <unordered_set>

#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility push(hidden)
#endif
namespace chudware::doc::session_detail {

// ----------------------------------------------------------------- id allocation
// Monotonic per-family counters seeded from the document's existing ids (mirrors
// engine/doc/ops.py::_IdGen — never reuse a freed id).
struct IdGen {
    std::map<std::string, int> hi;  // prefix -> highest seen

    explicit IdGen(const json& doc) {
        scan(doc);
    }
    void note(const std::string& id) {
        // id = <prefix letters><digits>; record the max number per prefix.
        std::size_t i = 0;
        while (i < id.size() && !std::isdigit((unsigned char)id[i])) ++i;
        if (i == 0 || i == id.size()) return;
        std::string prefix = id.substr(0, i);
        int n = std::atoi(id.c_str() + i);
        if (n > hi[prefix]) hi[prefix] = n;
    }
    void scan(const json& doc) {
        if (doc.contains("features") && doc["features"].is_array()) {
            for (const json& f : doc["features"]) {
                if (f.contains("id") && f["id"].is_string()) note(f["id"].get<std::string>());
                // sketch entities/constraints live under params.
                const json* params = f.contains("params") ? &f["params"] : nullptr;
                if (params && params->is_object()) {
                    // external_refs mint x<N> ids (associative Convert Entities).
                    for (const char* key : {"entities", "constraints", "external_refs"}) {
                        if (params->contains(key) && (*params)[key].is_array())
                            for (const json& e : (*params)[key])
                                if (e.contains("id") && e["id"].is_string())
                                    note(e["id"].get<std::string>());
                    }
                }
            }
        }
        // Assembly id families (mirrors ops.py::_scan_max): components mint k<N>, mates m<N>.
        // Without seeding these, a fresh apply_ops batch restarts the counter at 0 and a
        // second asm_insert_component re-mints 'k1' -> "duplicate 'k1'" validation failure.
        for (const char* fam : {"components", "mates"}) {
            if (doc.contains(fam) && doc[fam].is_array())
                for (const json& it : doc[fam])
                    if (it.is_object() && it.contains("id") && it["id"].is_string())
                        note(it["id"].get<std::string>());
        }
    }
    std::string next(const std::string& prefix) {
        int n = ++hi[prefix];
        return prefix + std::to_string(n);
    }
};

struct FaceAppearanceChange {
    std::string body;
    json appearance;
    std::vector<json> faces;
};

void patch(json& target, const json& patchobj);
json& require_sketch_feature(json& doc, const json& op, const json& id_map);
std::string appearance_face_sid(const json& face);
FaceAppearanceChange parse_face_appearance_change(const json& doc, const json& op);
void apply_one(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map,
               json* conversion_reports = nullptr, json* op_reports = nullptr,
               bool reject_unknown = false);

extern thread_local Session* apply_session;
extern thread_local const std::string* apply_interactive_stop;
void unwrap_value_scalars(json& j);
std::vector<json> expand_sketch_entity(json ent, IdGen& gen, json& relations);
std::string handle_base(const std::string& h);
bool apply_sketch_op(const std::string& k, json& doc, const json& op, std::size_t idx,
                     IdGen& gen, json& id_map, json* op_reports);

chudware::geom::SketchPlane resolve_sketch_plane_doc(const json& doc, const json& feat,
                                                  const CompileResult* pre);
// Scope auto-coincidence to the entities touched by a batch. Empty means a full scan.
std::unordered_set<std::string> touched_entity_ids(const json& ops, const json& id_map);
// Add auto-coincident constraints to the working copy before compilation.
void maybe_auto_constrain(json& working, const std::vector<std::string>& sketch_fids,
                          IdGen& gen,
                          const std::unordered_set<std::string>& touched_eids = {});
chudware::geom::SketchPlane cached_external_sketch_plane(
    const json& doc, const json& feature, const CompileResult& compiled,
    ExternalProjectionCache& context);
json project_external_refs(const json& doc, const chudware::geom::SketchPlane& plane,
                           const json& refs, const CompileResult* pre,
                           bool strict = false, ExternalProjectionCache* context = nullptr);
// Associative Convert Entities — re-resolve + re-project every sketch's
// params.external_refs against the current model state (defined near
// project_external_refs; called from apply_ops_locked / doc_rebuild).
// `cache` (optional) is the owning session's incremental-rebuild CompileCache: the
// refresh compiles the doc it is HANDED (the session's live tree or apply_ops' working
// tree of the same doc), and the cache is content-addressed by the env/config/feature
// hash chain (document.cpp), so a diverged tree simply misses — never served stale.
// `quality` must match the owning session's display tier: it seeds the cache's hash
// chain, so a mismatched pre-compile would miss the prefix checkpoints every time.
// `through` (a feature id) limits the refresh to the sketches up to it, resolved against the
// history through it: sketches after it keep their refs untouched until the history is rebuilt.
void refresh_sketch_external_refs(json& doc, CompileCache* cache,
                                  ::geom::DisplayQuality quality,
                                  ExternalProjectionCache* context,
                                  const std::string& through = std::string());
// sketch3d counterpart (external model references — vertex targets, doc_schema §3B):
// re-resolve every sketch3d feature's params.external_refs vertex selectors against
// the current model, writing back last_point + stale so compile_document's sketch3d
// branch can inject them as fixed ground points (see build_sketch3d). v1 resolves
// against the FINAL compiled body/bodies (same convention refresh_sketch_external_refs
// uses for face/edge selectors) rather than the body-as-of-that-feature — a documented
// v1 simplification. `cache` as above.
void refresh_sketch3d_external_refs(json& doc, CompileCache* cache = nullptr,
                                    ::geom::DisplayQuality quality =
                                        ::geom::DisplayQuality::Fine);

}  // namespace chudware::doc::session_detail
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
