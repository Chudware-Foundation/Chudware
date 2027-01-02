// Compilation, history and transactional updates. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_ops_internal.h"
#include "doc/build_watch.h"

#include "doc/scad.h"
#include "doc/scad_projection.h"
#include "doc/validate.h"
#include "geom/aicm.h"
#include "geom/booleans.h"
#include "geom/exact_volume.h"
#include "geom/optimal_box.h"
#include "util/aicm_handoff.h"
#include "util/expr.h"
#include "util/portable_ref.h"
#include "util/process_isolation.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>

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
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

// ----------------------------------------------------------------- rebuild + response
// Evaluate the document's global equations into an env map (name -> value), in listed order
// (a later global may reference an earlier one). A global that cannot be evaluated (unknown
// name, division by zero, ...) is left out of the env, so each dimension using it fails on
// its own; `problems`, when given, collects {name, expr, error} for each one so a reply can
// name the global instead of leaving the failure to be rediscovered downstream.
static json eval_equation_globals(const json& doc, json* problems) {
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
            } catch (const std::exception& e) {
                if (problems) problems->push_back({{"name", name}, {"expr", expr}, {"error", e.what()}});
            } catch (...) {
                if (problems) problems->push_back({{"name", name}, {"expr", expr}, {"error", "not evaluable"}});
            }
        }
    }
    return env;
}

json env_from_doc(const json& doc) { return eval_equation_globals(doc, nullptr); }

// Compile the session's LIVE part doc, reusing the cached result when the doc is unchanged
// since the last compile. The cache is keyed on `revision`: every geometry-changing op bumps
// it (or starts a fresh session), and all callers hold the doc lock, so the cache is never
// stale. This turns repeated read-only queries on a static doc (clicking faces, expanding a
// face into its edges, refreshing the owner map) from "recompile the whole feature tree each
// time" into a single compile amortized across the whole interaction. Part docs only — the
// assembly path compiles via rebuild_assembly / asm_result, not compile_document.
// Compile the session's live doc THROUGH its incremental-rebuild cache: unchanged
// feature prefixes restore from checkpoints instead of recompiling (document.h
// CompileCache). Every "compile s.doc now" callsite in the session funnels through
// here so the whole RPC surface — edits, undo/redo, rebuilds, exports, measures —
// benefits uniformly. Caller must hold the doc lock (they all do).
// Kill-switch: CHUDWARE_INC_REBUILD=0 forces the old always-full-rebuild path
// (safety valve while the cache is young; also the A/B lever for benchmarks).
// Shared by compile_session and the external-ref refresh compiles (apply_ops_locked /
// doc_rebuild), so ONE env var disables every cached compile path uniformly.
bool inc_rebuild_enabled() {
    static const bool enabled = []() {
        const char* v = std::getenv("CHUDWARE_INC_REBUILD");
        return !(v && v[0] == '0' && v[1] == '\0');
    }();
    return enabled;
}

bool has_scad_feature(const json& doc) {
    if (!doc.contains("features") || !doc["features"].is_array()) return false;
    for (const auto& feature : doc["features"])
        if (feature.is_object() && feature.value("type", std::string()) == "scad" &&
            !feature.value("suppressed", false)) return true;
    return false;
}

// The compiler reports the measured outcome, not mutations to its input. Apply
// only its structured fillet result; expressions remain authored inputs and the
// effective record is derived state, never a source for a later compile.
bool apply_fillet_results(json& doc, const std::vector<FeatureStatus>& statuses,
                          bool& literal_changed, std::string& error) {
    if (!doc.contains("features") || !doc["features"].is_array()) return true;
    std::map<std::string, const FeatureStatus*> by_id;
    for (const auto& st : statuses) by_id[st.id] = &st;

    json* overrides = nullptr;
    if (doc.contains("configurations") && doc["configurations"].is_array() &&
        !doc["configurations"].empty()) {
        auto& configs = doc["configurations"];
        json* selected = nullptr;
        const std::string active = doc.value("active_configuration", std::string());
        if (!active.empty())
            for (auto& config : configs)
                if (config.is_object() && config.value("name", std::string()) == active) {
                    selected = &config;
                    break;
                }
        if (!selected && configs[0].is_object()) selected = &configs[0];
        if (selected && selected->contains("param_overrides") &&
            (*selected)["param_overrides"].is_object())
            overrides = &(*selected)["param_overrides"];
    }

    for (auto& feature : doc["features"]) {
        if (!feature.is_object() || feature.value("type", std::string()) != "fillet") continue;
        const std::string id = feature.value("id", std::string());
        const auto found = by_id.find(id);
        const FeatureStatus* st = found == by_id.end() ? nullptr : found->second;
        // A rolled-back feature was not evaluated; preserve its authored and
        // derived data instead of clearing its last recorded fillet result.
        if (st && st->rolled_back) continue;
        const json* result = nullptr;
        if (st && st->ok && !st->rolled_back && st->data.is_object() &&
            st->data.contains("fillet"))
            result = &st->data["fillet"];
        bool expression_adjusted = false;
        json derived_requested;
        if (result) {
            if (!result->is_object() || !result->contains("requested") ||
                !result->contains("effective") || !result->contains("adjustment") ||
                !(*result)["requested"].is_object() || !(*result)["effective"].is_object() ||
                !(*result)["adjustment"].is_string()) {
                error = "fillet: malformed compiler correction";
                return false;
            }
            derived_requested = (*result)["requested"];
            for (const char* key : {"radius", "radius2"}) {
                const json requested = (*result)["requested"].value(key, json());
                const json effective = (*result)["effective"].value(key, json());
                if (requested.is_null() && effective.is_null() && std::strcmp(key, "radius2") == 0)
                    continue;
                if (!requested.is_number() || !effective.is_number() ||
                    !std::isfinite(requested.get<double>()) ||
                    !std::isfinite(effective.get<double>()) || effective.get<double>() <= 0.0) {
                    error = "fillet: invalid compiler correction";
                    return false;
                }
                json* param = nullptr;
                const std::string override_key = id + "." + key;
                if (overrides && overrides->contains(override_key))
                    param = &(*overrides)[override_key];
                else if (feature.contains("params") && feature["params"].is_object() &&
                         feature["params"].contains(key))
                    param = &feature["params"][key];
                else if (feature.contains(key))
                    param = &feature[key];
                if (!param) {
                    error = "fillet: compiler correction has no authored dimension";
                    return false;
                }
                const bool expression = param->is_string() ||
                    (param->is_object() && param->contains("expr") &&
                     (*param)["expr"].is_string() && !(*param)["expr"].get<std::string>().empty());
                if (expression) {
                    expression_adjusted |= requested.get<double>() != effective.get<double>();
                } else if (param->is_number()) {
                    if (param->get<double>() != effective.get<double>()) {
                        *param = effective;
                        literal_changed = true;
                    }
                } else if (param->is_object() && param->contains("value") &&
                           (*param)["value"].is_number()) {
                    if ((*param)["value"].get<double>() != effective.get<double>()) {
                        (*param)["value"] = effective;
                        literal_changed = true;
                    }
                } else {
                    error = "fillet: compiler correction has an invalid authored dimension";
                    return false;
                }
                if (!expression) derived_requested[key] = effective;
            }
        }
        if (expression_adjusted) {
            if (feature.contains("data") && !feature["data"].is_object()) {
                error = "fillet: feature data is not an object";
                return false;
            }
            if (!feature.contains("data")) feature["data"] = json::object();
            bool lower = false, upper = false;
            for (const char* key : {"radius", "radius2"}) {
                if (derived_requested[key].is_null()) continue;
                const double requested = derived_requested[key].get<double>();
                const double effective = (*result)["effective"][key].get<double>();
                lower |= effective > requested;
                upper |= effective < requested;
            }
            feature["data"]["fillet_effective"] = {
                {"requested", std::move(derived_requested)}, {"effective", (*result)["effective"]},
                {"adjustment", lower && upper ? "both" : lower ? "lower" : upper ? "upper" : "none"}};
        } else if (feature.contains("data") && feature["data"].is_object()) {
            feature["data"].erase("fillet_effective");
        }
    }
    return true;
}

bool has_fillet_result_work(const json& doc, const CompileResult& r) {
    for (const auto& st : r.statuses)
        if (st.ok && st.data.is_object() && st.data.contains("fillet") &&
            st.data["fillet"].is_object() &&
            st.data["fillet"].value("adjustment", std::string()) != "none")
            return true;
    if (doc.contains("features") && doc["features"].is_array())
        for (const auto& feature : doc["features"])
            if (feature.is_object() && feature.value("type", std::string()) == "fillet" &&
                feature.contains("data") && feature["data"].is_object() &&
                feature["data"].contains("fillet_effective"))
                return true;
    return false;
}
// A failed feature history may still contain independently built tool solids. Keep
// its diagnostics and incremental prefix, but never expose those partial results
// as current part geometry to viewport, exports, measurements, or selectors.
static void discard_incomplete_geometry(CompileResult& r) {
    if (r.ok) return;
    r.aicm.clear();
    r.body_count = 0;
    r.volume = 0.0;
    r.bodies_info.clear();
    r.owner_map = json::object();
    r.shapes.clear();
    r.shape_face_owners.clear();
    r.shape_edge_owners.clear();
    r.tool_recs.clear();
    r.weld_members = json::object();
    r.sheet_metal_flat = json::object();
    r.sheet_metal_bends.clear();
    r.datums = json::array();
}

CompileResult compile_session(Session& s, bool restoring_cache) {
    if (restoring_cache) {
        s.rebuilt_cache.reset();
    } else if (!native_policy::recomputing_cache) {
        if (s.cache_trust == "unverified" && s.rebuilt_cache.lock() != s.compile_cache) {
            s.compile_cache = make_compile_cache();
            s.ckpt_memo = {};
        }
        s.rebuilt_cache = s.compile_cache;
    }
    auto compile = [&]() {
        return compile_document(s.doc, env_from_doc(s.doc),
                                inc_rebuild_enabled() ? s.compile_cache.get() : nullptr,
                                s.display_quality, true, false, !s.report_only);
    };
    CompileResult r = compile();
    if (!r.ok) {
        discard_incomplete_geometry(r);
        return r;
    }
    if (!has_fillet_result_work(s.doc, r)) return r;

    const json before = s.doc;
    const bool was_dirty = s.dirty;
    const auto original_statuses = r.statuses;
    // A correction can need several builds before mixed expression/literal
    // endpoints stabilize. Preserve the evidence from every executed search,
    // without counting a reused prefix twice.
    struct FilletEvidence { int probes = 0; double tolerance = 0.0, ms = 0.0; };
    std::map<std::string, FilletEvidence> evidence;
    auto collect_evidence = [&](const CompileResult& pass) {
        for (const auto& st : pass.statuses) {
            if (!st.ok || !st.data.is_object() || !st.data.contains("fillet") ||
                !st.data["fillet"].is_object()) continue;
            const auto& report = st.data["fillet"];
            auto it = evidence.find(st.id);
            if (it != evidence.end() && st.reused) continue;
            auto& total = evidence[st.id];
            total.probes += report.value("probes", 0);
            total.tolerance = std::max(total.tolerance, report.value("tolerance_mm", 0.0));
            total.ms += st.ms;
        }
    };
    collect_evidence(r);
    constexpr int max_passes = 8;
    bool changed = false;
    std::string error;
    for (int pass = 0; pass < max_passes; ++pass) {
        bool literals = false;
        if (!apply_fillet_results(s.doc, r.statuses, literals, error)) break;
        changed |= literals;
        if (!literals) {
            if (changed) s.dirty = true;
            // Report the user's original request for this transaction, but only
            // the effective values of the final, actually compiled geometry.
            for (auto& st : r.statuses) {
                for (const auto& initial : original_statuses) {
                    if (initial.id != st.id || !initial.data.is_object() ||
                        !initial.data.contains("fillet") || !st.data.is_object() ||
                        !st.data.contains("fillet")) continue;
                    auto& final = st.data["fillet"];
                    const auto& first = initial.data["fillet"];
                    const auto measurements = evidence.find(st.id);
                    if (measurements != evidence.end()) {
                        final["probes"] = measurements->second.probes;
                        final["tolerance_mm"] = measurements->second.tolerance;
                        st.ms = measurements->second.ms;
                    }
                    if (first["requested"] == final["requested"]) break;
                    const bool same_effective = first["effective"] == final["effective"];
                    final["requested"] = first["requested"];
                    bool lower = false, upper = false;
                    for (const char* key : {"radius", "radius2"}) {
                        if (final["requested"][key].is_null()) continue;
                        const double request = final["requested"][key].get<double>();
                        const double effective = final["effective"][key].get<double>();
                        lower |= effective > request;
                        upper |= effective < request;
                    }
                    final["adjustment"] = lower && upper ? "both" : lower ? "lower" :
                                          upper ? "upper" : "none";
                    if (same_effective) st.warning = initial.warning;
                    else {
                        st.warning = "fillet adjusted requested radii " +
                            final["requested"].dump() + " to effective radii " +
                            final["effective"].dump() + " mm";
                    }
                    break;
                }
            }
            return r;
        }
        r = compile();
        collect_evidence(r);
        if (!r.ok) break;
        if (pass + 1 == max_passes)
            error = "fillet: corrected literal dimensions did not stabilize";
    }
    s.doc = before;
    s.dirty = was_dirty;
    if (!error.empty()) {
        r.ok = false;
        for (auto& st : r.statuses) {
            if (st.type != "fillet" || !st.ok) continue;
            st.ok = false;
            st.error = error;
            st.data = nullptr;
            break;
        }
    }
    discard_incomplete_geometry(r);
    return r;
}

static void retain_session_compile(Session& s, const CompileResult& r, bool restoring_cache) {
    if (s.ckpt_memo.bytes && s.ckpt_memo_stamp != compile_cache_stamp(*s.compile_cache))
        s.ckpt_memo = {};
    if (!r.ok) {
        if (s.compiled && s.compiled->ok) s.last_good_display = s.compiled;
        s.cache_trust = "unverified";
    } else {
        s.last_good_display.reset();
        if (!restoring_cache) s.last_good_body_metadata = json();
        // A fresh compile_session discarded unverified checkpoints before solving.
        if (!restoring_cache) {
            s.cache_trust = "verified";
            s.unverified_source_doc.reset();
            s.unverified_materialized_hash.clear();
        }
    }
}

// Lets the meshes go of bodies that are no longer shown, past what the last few undo steps need.
static void leave_past_meshes(Session& s) {
    if (s.is_assembly() || UnlockedShapeUse::any() || abandoned_build_running()) return;
    std::vector<TopoDS_Shape> shown;
    const CompileResult* const results[] = {s.compiled.get(), s.last_good_display.get(),
                                            s.sketch_prefix.get()};
    for (const CompileResult* r : results)
        if (r) shown.insert(shown.end(), r->shapes.begin(), r->shapes.end());
    compile_cache_leave_meshes(*s.compile_cache, shown,
                               governor::low_memory_now() ? 0 : kPastMeshBytes);
}

const CompileResult& ensure_compiled(Session& s) {
    const std::string identity = has_scad_feature(s.doc) ? scad::cache_identity() : std::string();
    if (!identity.empty() && !s.scad_cache_identity.empty() && identity != s.scad_cache_identity)
        s.compiled.reset();
    if (!s.compiled || s.compiled_rev != s.revision) {
        auto compiled = std::make_shared<CompileResult>(compile_session(s));
        retain_session_compile(s, *compiled, false);
        s.compiled = std::move(compiled);
        s.compiled_rev = s.revision;
        s.compiled_partial = false;
        s.sketch_prefix.reset();
        if (!identity.empty()) s.scad_cache_identity = identity;
        leave_past_meshes(s);
    }
    return *s.compiled;
}

// ensure_compiled for readers of the compile-only side channels (tool_recs, weld_members,
// sheet_metal_flat): a display-cache hydration (compiled_partial) never carried them.
const CompileResult& ensure_compiled_full(Session& s) {
    if (s.compiled_partial) {
        if (s.compiled && s.compiled->ok) s.last_good_display = s.compiled;
        s.compiled.reset();
    }
    return ensure_compiled(s);
}

// Position of feature `fid` in the authored history; npos when absent.
std::size_t history_position(const json& doc, const std::string& fid) {
    static const json no_features = json::array();
    const json& features = doc.contains("features") ? doc["features"] : no_features;
    if (features.is_array())
        for (std::size_t i = 0; i < features.size(); ++i)
            if (features[i].is_object() && features[i].value("id", std::string()) == fid) return i;
    return std::string::npos;
}

// Compile the history up to and including feature `fid`, leaving the document unchanged. The
// rollback bar exists only while the compile runs, so it is never persisted or captured in an
// undo snapshot; features after `fid` report rolled_back exactly as with a user-placed bar.
static CompileResult compile_through(Session& s, const std::string& fid) {
    const bool had_bar = s.doc.contains("rollback_after");
    json previous_bar;
    if (had_bar) previous_bar = s.doc["rollback_after"];
    s.doc["rollback_after"] = fid;
    struct Restore {
        Session& s;
        bool had_bar;
        json& previous_bar;
        ~Restore() {
            if (had_bar) s.doc["rollback_after"] = previous_bar;
            else s.doc.erase("rollback_after");
        }
    } restore{s, had_bar, previous_bar};
    return compile_session(s);
}

// 3D sketches resolve vertex references against the final model of the complete history
// (refresh_sketch3d_external_refs), which a rolled-back compile cannot supply. 2D sketch
// references resolve against the history up to their own sketch and are refreshed through it.
static bool has_sketch3d_external_references(const json& doc) {
    static const json no_features = json::array();
    const json& features = doc.contains("features") ? doc["features"] : no_features;
    if (!features.is_array()) return false;
    for (const json& f : features) {
        if (!f.is_object() || f.value("suppressed", false) ||
            f.value("type", std::string()) != "sketch3d") continue;
        const json& holder = f.contains("params") && f["params"].is_object() ? f["params"] : f;
        const auto refs = holder.find("external_refs");
        if (refs != holder.end() && refs->is_array() && !refs->empty()) return true;
    }
    return false;
}

// The sketch an interactive reply may stop at, or "" when the complete history must be rebuilt.
// `session` must own the active sketch, features must follow it, and no 3D sketch may need the
// complete model. `ops` (null for undo/redo) may only edit that sketch.
static std::string interactive_sketch_stop(const Session& s, std::uint64_t session, const json* ops) {
    if (!session || s.is_assembly() || !s.active_sketch ||
        s.active_sketch->session_id != session) return {};
    const std::string& fid = s.active_sketch->sketch_fid;
    const std::size_t position = history_position(s.doc, fid);
    if (position == std::string::npos || position + 1 >= s.doc["features"].size() ||
        has_sketch3d_external_references(s.doc))
        return {};
    if (ops)
        for (const json& op : *ops) {
            const std::string kind = op.is_object() ? op.value("op", std::string()) : std::string();
            if (kind.rfind("sketch_", 0) != 0 ||
                !op.contains("sketch") || !op["sketch"].is_string() ||
                op["sketch"].get<std::string>() != fid) return {};
        }
    return fid;
}

// The feature a property-manager preview may stop at, or "" when the complete history must be
// rebuilt: features must follow it, no 3D sketch may need the complete model, and the batch may
// only edit that feature.
static std::string preview_stop(const Session& s, const std::string& fid, const json& ops) {
    if (fid.empty() || s.is_assembly() || !ops.is_array() || ops.empty()) return {};
    const std::size_t position = history_position(s.doc, fid);
    if (position == std::string::npos || position + 1 >= s.doc["features"].size() ||
        has_sketch3d_external_references(s.doc))
        return {};
    for (const json& op : ops)
        if (!op.is_object() || op.value("op", std::string()) != "edit_feature" ||
            !op.contains("id") || !op["id"].is_string() || op["id"].get<std::string>() != fid)
            return {};
    return fid;
}
// The compile the active sketch session's queries read: the rolled-back build while the history
// after the sketch is unbuilt for this revision, otherwise the complete build.
const CompileResult& sketch_session_compiled(Session& s, const std::string& sketch_fid) {
    if (s.sketch_prefix && s.sketch_prefix_rev == s.revision &&
        !(s.compiled && s.compiled_rev == s.revision)) {
        if (history_position(s.doc, sketch_fid) > history_position(s.doc, s.sketch_prefix_fid))
            throw OpError("sketch_rolled_back",
                          "the sketch comes after the one being edited and is not built yet",
                          {{"sketch", sketch_fid}});
        return *s.sketch_prefix;
    }
    return ensure_compiled(s);
}

// The build the viewport is drawing. An interactive sketch session shows its rolled-back
// view (respond_through), so a clicked topo_id indexes THAT build's topology; resolving it
// against the complete history named a different edge/face (often one a later feature
// made) and the sketch_convert that followed, which reads the same rolled-back view,
// rejected the selector as dangling. ensure_compiled would also discard the view.
const CompileResult& displayed_compiled(Session& s) {
    if (s.sketch_prefix && s.sketch_prefix_rev == s.revision &&
        !(s.compiled && s.compiled_rev == s.revision))
        return *s.sketch_prefix;
    return ensure_compiled(s);
}
// Model-history analysis deliberately inspects authored JSON only. It is not a
// topology ownership analysis, a constraint solve, or a geometric certification.
static const json* history_field(const json& feature, const char* key) {
    for (const char* container : {"refs", "params"}) {
        auto c = feature.find(container);
        if (c != feature.end() && c->is_object()) {
            auto v = c->find(key);
            if (v != c->end()) return &*v;
        }
    }
    auto v = feature.find(key);
    return v == feature.end() ? nullptr : &*v;
}

static std::string history_string(const json& feature, const char* key, const std::string& fallback = {}) {
    const json* v = history_field(feature, key);
    return v && v->is_string() ? v->get<std::string>() : fallback;
}

static bool history_bool(const json& feature, const char* key, bool fallback) {
    const json* v = history_field(feature, key);
    return v && v->is_boolean() ? v->get<bool>() : fallback;
}

static bool history_suppressed(const json& feature) {
    return feature.value("suppressed", false) || history_bool(feature, "suppressed", false);
}

static std::optional<double> history_literal(const json* v) {
    if (!v) return std::nullopt;
    if (v->is_number()) return v->get<double>();
    if (v->is_object() && v->contains("value") && (*v)["value"].is_number() &&
        (!v->contains("expr") || (*v)["expr"].is_null())) {
        for (auto it = v->begin(); it != v->end(); ++it)
            if (it.key() != "value" && it.key() != "expr") return std::nullopt;
        return (*v)["value"].get<double>();
    }
    return std::nullopt;
}

static bool history_vec3(const json* v, std::array<double, 3>& out) {
    if (!v || !v->is_array() || v->size() != 3) return false;
    for (int i = 0; i != 3; ++i) {
        const auto n = history_literal(&(*v)[i]);
        if (!n || !std::isfinite(*n)) return false;
        out[i] = *n;
    }
    return true;
}

// Primitive placement accepts numeric vectors, not dimension-value wrappers.
static bool history_primitive_vec3(const json* v, std::array<double, 3>& out) {
    if (!v || !v->is_array() || v->size() < 3) return false;
    for (int i = 0; i != 3; ++i) {
        if (!(*v)[i].is_number()) return false;
        out[i] = (*v)[i].get<double>();
        if (!std::isfinite(out[i])) return false;
    }
    return true;
}

// Match the primitive compiler's signed axis words and vector normalization.
// Invalid or expression-driven directions are not suitable for static grouping.
static std::optional<std::array<double, 3>> history_axis_direction(const json& value) {
    Eigen::Vector3d direction;
    if (value.is_array() && value.size() >= 3 && value[0].is_number() &&
        value[1].is_number() && value[2].is_number()) {
        direction = Eigen::Vector3d(value[0].get<double>(), value[1].get<double>(),
                                    value[2].get<double>());
    } else if (value.is_string()) {
        std::string word;
        for (char c : value.get_ref<const std::string&>()) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (!std::isspace(u)) word += static_cast<char>(std::tolower(u));
        }
        if (word == "x" || word == "+x") direction = Eigen::Vector3d(1, 0, 0);
        else if (word == "-x") direction = Eigen::Vector3d(-1, 0, 0);
        else if (word == "y" || word == "+y") direction = Eigen::Vector3d(0, 1, 0);
        else if (word == "-y") direction = Eigen::Vector3d(0, -1, 0);
        else if (word == "z" || word == "+z" || word == "vertical")
            direction = Eigen::Vector3d(0, 0, 1);
        else if (word == "-z") direction = Eigen::Vector3d(0, 0, -1);
        else return std::nullopt;
    } else return std::nullopt;
    const double length = direction.norm();
    if (!direction.allFinite() || !std::isfinite(length) || !(length > 1e-9))
        return std::nullopt;
    direction.normalize();
    // Signed zero must not distinguish equivalent serialized group keys.
    return std::array<double, 3>{direction.x() == 0 ? 0.0 : direction.x(),
                                 direction.y() == 0 ? 0.0 : direction.y(),
                                 direction.z() == 0 ? 0.0 : direction.z()};
}

static std::optional<std::array<double, 3>> history_primitive_axis(const json& feature) {
    auto param = [&](const char* key) -> const json* {
        auto params = feature.find("params");
        if (params != feature.end() && params->is_object()) {
            auto found = params->find(key);
            if (found != params->end()) return &*found;
        }
        auto found = feature.find(key);
        return found == feature.end() ? nullptr : &*found;
    };
    const json* axis = param("axis");
    const json* axis_dir = param("axis_dir");
    std::optional<std::array<double, 3>> ref_direction;
    auto refs = feature.find("refs");
    if (refs != feature.end() && refs->is_object()) {
        auto ref = refs->find("axis");
        if (ref != refs->end()) {
            std::string datum;
            if (ref->is_string()) datum = ref->get<std::string>();
            else if (ref->is_object() && ref->value("kind", std::string()) == "datum" &&
                     ref->contains("feature") && (*ref)["feature"].is_string())
                datum = (*ref)["feature"].get<std::string>();
            if (datum == "axis.x") ref_direction = std::array<double, 3>{1, 0, 0};
            else if (datum == "axis.y") ref_direction = std::array<double, 3>{0, 1, 0};
            else if (datum == "axis.z") ref_direction = std::array<double, 3>{0, 0, 1};
            else if (ref->is_object() && ref->contains("axis") && (*ref)["axis"].is_array() &&
                     (*ref)["axis"].size() == 3)
                ref_direction = history_axis_direction((*ref)["axis"]);
            // Recognized references become axis_dir in normalize_feature; an
            // unrecognized one replaces axis, even when params supplied an axis.
            if (!ref_direction) axis = &*ref;
        }
        auto ref_axis_dir = refs->find("axis_dir");
        if (ref_axis_dir != refs->end()) {
            axis_dir = &*ref_axis_dir;
            ref_direction.reset();
        } else if (ref_direction) {
            axis_dir = nullptr;
        }
    }
    if (axis && !axis->is_null()) return history_axis_direction(*axis);
    if (axis_dir && !axis_dir->is_null()) return history_axis_direction(*axis_dir);
    if (ref_direction) return ref_direction;
    return std::array<double, 3>{0, 0, 1};
}

static bool history_primitive_cut(const json& feature) {
    const json* mode = history_field(feature, "mode");
    const json* merge = history_field(feature, "merge");
    return mode && mode->is_string() && *mode == "cut" &&
           (!merge || (merge->is_boolean() && merge->get<bool>()));
}

static bool history_has_expression(const json& v) {
    if (v.is_object()) {
        if (v.contains("expr") && !v["expr"].is_null()) return true;
        for (auto it = v.begin(); it != v.end(); ++it)
            if (history_has_expression(it.value())) return true;
    } else if (v.is_array()) {
        for (const auto& item : v)
            if (history_has_expression(item)) return true;
    }
    return false;
}
static bool history_has_metadata(const json& v) {
    if (v.is_object()) {
        // History reports can still run in a background component writeback at
        // process exit. Read-only lookup tables must outlive those workers.
        static const auto& keys = *new const std::unordered_set<std::string>{
            "metadata", "annotations", "attributes", "tags", "derived_from",
            "appearance", "material", "face_appearances"
        };
        for (auto it = v.begin(); it != v.end(); ++it)
            if (keys.count(it.key()) || history_has_metadata(it.value())) return true;
    } else if (v.is_array()) {
        for (const auto& item : v) if (history_has_metadata(item)) return true;
    }
    return false;
}

// Feature IDs are f<digits>, including selector owners followed by #, dots in
// configuration keys, or tokens inside expressions. Matching token boundaries
// avoids treating f1 as a reference in f10. Object keys are scanned too.
using HistoryRefs = std::unordered_map<std::string, std::size_t>;
static void history_scan_string(const std::string& text, HistoryRefs& refs) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[pos]);
        if (!(std::isalnum(c) || c == '_')) { ++pos; continue; }
        const std::size_t start = pos++;
        while (pos < text.size()) {
            const unsigned char ch = static_cast<unsigned char>(text[pos]);
            if (!(std::isalnum(ch) || ch == '_')) break;
            ++pos;
        }
        // Do not allocate a multi-megabyte token for an embedded BREP or image.
        if (pos - start <= 256) {
            auto found = refs.find(text.substr(start, pos - start));
            if (found != refs.end()) ++found->second;
        }
    }
    // Expressions can quote a feature name containing spaces or punctuation.
    for (std::size_t p = 0; p < text.size(); ++p) {
        if (text[p] != '\'' && text[p] != '"') continue;
        const char quote = text[p];
        const std::size_t start = p + 1;
        std::size_t end = start;
        while (end < text.size() && text[end] != quote) {
            if (text[end] == '\\' && end + 1 < text.size()) ++end;
            ++end;
        }
        if (end < text.size() && end - start <= 256) {
            auto found = refs.find(text.substr(start, end - start));
            if (found != refs.end()) ++found->second;
        }
        p = end;
    }
    // Also cover exact non-identifier names/IDs in opaque metadata.
    auto whole = refs.find(text);
    if (whole != refs.end() && (text.empty() ||
        std::any_of(text.begin(), text.end(), [](unsigned char c) {
            return !(std::isalnum(c) || c == '_');
        }))) ++whole->second;
}

static void history_scan_json(const json& v, HistoryRefs& refs) {
    if (v.is_string()) history_scan_string(v.get_ref<const std::string&>(), refs);
    else if (v.is_array()) {
        for (const auto& item : v) history_scan_json(item, refs);
    } else if (v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it) {
            history_scan_string(it.key(), refs);
            history_scan_json(it.value(), refs);
        }
    }
}

static HistoryRefs history_references(const json& doc, const std::unordered_set<std::string>& ids) {
    HistoryRefs refs;
    for (const auto& id : ids) refs.emplace(id, 0);
    if (!doc.is_object()) return refs;
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        if (it.key() != "features") {
            history_scan_string(it.key(), refs);
            history_scan_json(it.value(), refs);
            continue;
        }
        if (!it.value().is_array()) continue;
        for (const auto& f : it.value()) {
            if (!f.is_object()) { history_scan_json(f, refs); continue; }
            for (auto field = f.begin(); field != f.end(); ++field) {
                if (field.key() == "id" || field.key() == "name") continue;
                history_scan_string(field.key(), refs);
                history_scan_json(field.value(), refs);
            }
        }
    }
    return refs;
}

static bool history_mentions_source(const json& v, const std::string& id, const std::string& name) {
    if (v.is_string()) {
        const auto& text = v.get_ref<const std::string&>();
        return (!id.empty() && text.find(id) != std::string::npos) ||
               (!name.empty() && text.find(name) != std::string::npos);
    }
    if (v.is_array()) {
        for (const auto& item : v) if (history_mentions_source(item, id, name)) return true;
    } else if (v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it)
            if ((!id.empty() && it.key().find(id) != std::string::npos) ||
                (!name.empty() && it.key().find(name) != std::string::npos) ||
                history_mentions_source(it.value(), id, name)) return true;
    }
    return false;
}

namespace {
// Nonblocking locks avoid violating DocLock's sorted multi-document order. The
// mutation retains them until commit, and rechecks the registry at the commit
// boundary. A busy document is not evidence of absence of an external consumer.
struct HistoryLiveGuard {
    std::vector<std::shared_ptr<Session>> pins;
    std::vector<std::unique_lock<std::mutex>> locks;
    std::unordered_set<std::string> snapshot;
    std::string blocker;

    explicit HistoryLiveGuard(const Session& source) {
        {
            std::lock_guard<std::mutex> registry(g_registry_mtx);
            for (const auto& [id, pin] : g_sessions) {
                snapshot.insert(id);
                if (id != source.doc_id) pins.push_back(pin);
            }
            if (history_registered_consumer_locked(source.doc_id))
                blocker = "a registered external consumer may depend on this document";
        }
        if (!blocker.empty()) return;
        const std::string name = source.doc.value("name", std::string());
        for (const auto& pin : pins) {
            Session* already = t_current_doc_lock ? t_current_doc_lock->find_held(pin->doc_id) : nullptr;
            if (!already) {
                locks.emplace_back(pin->mtx, std::try_to_lock);
                if (!locks.back().owns_lock()) {
                    blocker = "another open document is busy; its references cannot be checked";
                    return;
                }
            }
            if (history_mentions_source(pin->doc, source.doc_id, name)) {
                blocker = "an open document may refer to this document";
                return;
            }
        }
    }

    bool registry_unchanged_locked() const {
        for (const auto& entry : g_sessions)
            if (!snapshot.count(entry.first)) return false;
        return true;
    }
};
}  // namespace

static bool history_datum(const std::string& type) {
    return type == "plane" || type == "axis" || type == "point" || type == "csys";
}

// No unknown node metadata may disappear as a side effect of cleanup.
static bool history_plain_envelope(const json& f) {
    static const auto& allowed = *new const std::unordered_set<std::string>{
        "id", "type", "name", "suppressed", "params", "refs",
        // Accepted flat forms of datum and transform parameters.
        "method", "base", "second", "points", "target", "origin", "x_dir", "y_dir",
        "point", "normal", "direction", "offset", "flip", "body", "translate",
        "rotate", "angle", "axis", "pivot", "copy", "a", "b", "coordinate",
        "x", "y", "z", "fraction", "t"
    };
    for (auto it = f.begin(); it != f.end(); ++it)
        if (!allowed.count(it.key())) return false;
    return !history_has_expression(f) && !history_has_metadata(f);
}

static bool history_known_datum(const json& f) {
    static const auto& allowed = *new const std::unordered_set<std::string>{
        "method", "base", "second", "points", "target", "origin", "x_dir", "y_dir",
        "point", "normal", "direction", "offset", "flip", "body", "a", "b",
        "coordinate", "x", "y", "z", "angle", "fraction", "t"
    };
    for (auto it = f.begin(); it != f.end(); ++it)
        if (it.key() != "id" && it.key() != "type" && it.key() != "name" &&
            it.key() != "suppressed" && it.key() != "params" && it.key() != "refs" &&
            !allowed.count(it.key())) return false;
    for (const char* container : {"params", "refs"}) {
        if (!f.contains(container)) continue;
        if (!f[container].is_object()) return false;
        for (auto it = f[container].begin(); it != f[container].end(); ++it)
            if (!allowed.count(it.key())) return false;
    }
    for (const char* key : {"offset", "angle", "x", "y", "z", "fraction", "t"}) {
        const json* value = history_field(f, key);
        if (value && !history_literal(value)) return false;
    }
    for (const char* key : {"coordinate", "normal", "direction"}) {
        const json* value = history_field(f, key);
        std::array<double, 3> ignored;
        if (value && value->is_array() && !history_vec3(value, ignored)) return false;
    }
    return true;
}

static bool history_zero_transform(const json& f) {
    if (f.value("type", std::string()) != "transform") return false;
    std::array<double, 3> translation{0, 0, 0};
    if (const json* t = history_field(f, "translate"); t && !history_vec3(t, translation)) return false;
    if (translation[0] != 0 || translation[1] != 0 || translation[2] != 0) return false;
    const json* rotation = history_field(f, "rotate");
    const json* angle = rotation && rotation->is_object() && rotation->contains("angle")
        ? &(*rotation)["angle"] : history_field(f, "angle");
    if (angle) {
        auto value = history_literal(angle);
        if (!value || *value != 0) return false;
    }
    return true;
}

static bool history_simple_transform(const json& f) {
    if (!history_plain_envelope(f) || history_bool(f, "copy", false)) return false;
    static const auto& fields = *new const std::unordered_set<std::string>{
        "id", "type", "name", "suppressed", "params", "refs", "translate",
        "rotate", "angle", "axis", "pivot", "copy", "body"
    };
    for (auto it = f.begin(); it != f.end(); ++it)
        if (!fields.count(it.key())) return false;
    if (f.contains("params") && f["params"].is_object()) {
        static const auto& allowed = *new const std::unordered_set<std::string>{
            "translate", "rotate", "angle", "axis", "pivot", "copy", "body"
        };
        for (auto it = f["params"].begin(); it != f["params"].end(); ++it)
            if (!allowed.count(it.key())) return false;
    } else if (f.contains("params")) return false;
    if (f.contains("refs")) {
        if (!f["refs"].is_object()) return false;
        for (auto it = f["refs"].begin(); it != f["refs"].end(); ++it)
            if (it.key() != "body") return false;
    }
    if (const json* body = history_field(f, "body"); body && !body->is_string()) {
        if (!body->is_object() || body->value("kind", std::string()) != "body" ||
            !body->contains("owner_feature") || !(*body)["owner_feature"].is_string()) return false;
        for (auto it = body->begin(); it != body->end(); ++it)
            if (it.key() != "kind" && it.key() != "owner_feature") return false;
    }
    for (const char* key : {"axis", "pivot"}) {
        std::array<double, 3> ignored;
        if (const json* v = history_field(f, key); v && !history_vec3(v, ignored)) return false;
    }
    if (const json* r = history_field(f, "rotate")) {
        if (r->is_object()) {
            for (auto it = r->begin(); it != r->end(); ++it)
                if (it.key() != "angle" && it.key() != "axis") return false;
            std::array<double, 3> ignored;
            if (r->contains("axis") && !history_vec3(&(*r)["axis"], ignored)) return false;
        } else {
            std::array<double, 3> ignored;
            if (!history_vec3(r, ignored)) return false;
        }
    }
    const json* copy = history_field(f, "copy");
    return !copy || (copy->is_boolean() && !copy->get<bool>());
}

// The immediate following feature must replace the current body under its own
// stable ID, without selecting some other body. Full validation checks the actual
// surviving body IDs and geometry before committing the removal.
static bool history_current_body_successor(const json& f) {
    if (history_field(f, "body")) return false;
    const std::string type = f.value("type", std::string());
    const std::string mode = history_string(f, "mode", type == "extrude" ? "new" : "boss");
    if (type == "box" || type == "cylinder" || type == "cone" || type == "sphere" ||
        type == "torus" || type == "extrude")
        return (mode == "cut" || mode == "boss") && history_bool(f, "merge", true);
    return false;
}

static std::string history_ref_id(const json* ref) {
    if (!ref) return {};
    if (ref->is_string()) return ref->get<std::string>();
    if (ref->is_array()) return ref->empty() ? std::string() : history_ref_id(&(*ref)[0]);
    if (ref->is_object())
        for (const char* key : {"owner_feature", "sketch", "feature", "id"})
            if (ref->contains(key) && (*ref)[key].is_string()) return (*ref)[key].get<std::string>();
    return {};
}

static json history_finding(const std::string& code, const std::string& severity, const json& ids,
                     const std::string& message, const std::string& suggestion, bool fixable,
                     const json& evidence = json::object()) {
    return {{"code", code}, {"severity", severity}, {"feature_ids", ids},
            {"message", message}, {"suggestion", suggestion}, {"auto_fixable", fixable},
            {"evidence", evidence}};
}

struct HistoryAnalysis {
    json report;
    std::unordered_set<std::string> eligible;
};

static HistoryAnalysis analyze_model_history(const Session& s, const json& doc,
                                      const std::string& live_blocker) {
    if (doc.value("schema", std::string()) != "aicad.part/1")
        throw OpError("invalid_op", "model history requires a part document");
    const json empty = json::array();
    const json& raw = doc.contains("features") && doc["features"].is_array() ? doc["features"] : empty;
    const auto [cfg_name, config] = resolve_active_config(doc);
    json configured_features;
    if (config) configured_features = config_effective_features(raw, config);
    const json& active = config ? configured_features : raw;
    std::size_t limit = active.size();
    if (doc.contains("rollback_after") && doc["rollback_after"].is_string()) {
        if (doc["rollback_after"] == "start") limit = 0;
        else for (std::size_t i = 0; i < active.size(); ++i)
            if (active[i].value("id", std::string()) == doc["rollback_after"]) { limit = i + 1; break; }
    }
    const bool has_rollback = doc.contains("rollback_after") && !doc["rollback_after"].is_null();
    const bool has_configs = doc.contains("configurations") && !doc["configurations"].empty();
    const bool public_doc = !s.history_private_origin || !s.path.empty() || !s.native_source_path.empty();
    std::unordered_set<std::string> ids;
    std::unordered_map<std::string, std::size_t> positions;
    bool opaque_history = false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (!raw[i].is_object()) continue;
        const std::string id = raw[i].value("id", std::string());
        const std::string name = raw[i].value("name", std::string());
        if (!name.empty()) ids.insert(name);
        const std::string type = raw[i].value("type", std::string());
        if (type == "script" || type == "scad") opaque_history = true;
        if (!id.empty()) { ids.insert(id); positions[id] = i; }
    }
    const HistoryRefs refs = history_references(doc, ids);
    HistoryRefs active_refs;
    for (const auto& entry : positions) active_refs.emplace(entry.first, 0);
    for (std::size_t i = 0; i < limit; ++i) {
        const json& f = active[i];
        if (!f.is_object() || history_suppressed(f) ||
            f.value("type", std::string()) == "sketch") continue;
        // Only recognized geometry inputs establish that a sketch is used;
        // arbitrary annotations mentioning its ID do not.
        for (const char* slot : {"profile", "profiles", "sections", "path", "guides",
                                  "positions", "positions_sketch", "sketch", "base"})
            if (const json* value = history_field(f, slot)) history_scan_json(*value, active_refs);
    }
    json findings = json::array(), fixes = json::array(), blocked = json::array();
    json limitations = json::array({
        "Static document-history rules only; not a constraint solve, topology proof or geometric/engineering certification.",
        "References in closed or persisted external documents cannot be exhaustively discovered; saved/public document feature IDs are not automatically removed."
    });
    if (has_configs) limitations.push_back("Automatic cleanup is blocked while named configurations exist.");
    if (has_rollback) limitations.push_back("Automatic cleanup is blocked while the rollback bar is active.");
    if (opaque_history) limitations.push_back("Scripted features may contain dependencies not recoverable from static references.");
    if (!live_blocker.empty()) limitations.push_back(live_blocker);
    HistoryAnalysis out;
    json early_dressups = json::array(), pending_dressups = json::array(), later_structural = json::array();
    struct Group { json ids = json::array(); json evidence = json::object(); };
    std::vector<Group> transforms, dimensions, countersinks;
    std::unordered_map<std::string, std::size_t> transform_groups, dimension_groups, countersink_groups;
    std::size_t active_count = 0;
    auto add_group = [](std::vector<Group>& groups, std::unordered_map<std::string, std::size_t>& index,
                        const std::string& key, const json& feature_ids, const json& evidence) {
        auto [it, inserted] = index.emplace(key, groups.size());
        if (inserted) { groups.emplace_back(); groups.back().evidence = evidence; }
        for (const auto& id : feature_ids) groups[it->second].ids.push_back(id);
    };
    auto common_blocker = [&]() -> std::string {
        if (public_doc) return "persisted or public document may have unknown external consumers";
        if (has_configs) return "named configurations may depend on this feature";
        if (has_rollback) return "rollback is active";
        if (opaque_history) return "scripted features may contain unknown dependencies";
        return live_blocker;
    };
    for (std::size_t i = 0; i < active.size(); ++i) {
        const json& f = active[i];
        if (!f.is_object()) continue;
        const std::string id = f.value("id", std::string());
        const std::string type = f.value("type", std::string());
        if (id.empty()) continue;
        const bool enabled = i < limit && !history_suppressed(f);
        if (!enabled) continue;
        ++active_count;
        const std::string name = f.value("name", std::string());
        const bool referenced = (refs.count(id) && refs.at(id) != 0) ||
                                (!name.empty() && refs.count(name) && refs.at(name) != 0);
        if (history_datum(type) || history_zero_transform(f)) {
            const bool datum = history_datum(type);
            std::string reason = common_blocker();
            if (reason.empty() && referenced) reason = "feature is referenced in the document";
            if (reason.empty() && !history_plain_envelope(raw[i]))
                reason = "feature has expressions or metadata that must be preserved";
            if (reason.empty() && !datum && !history_simple_transform(raw[i]))
                reason = "transform is a copy, expression-driven, or has unrecognized parameters";
            if (reason.empty() && datum && !history_known_datum(raw[i]))
                reason = "datum has unrecognized parameters or non-literal dimensions";
            if (reason.empty() && !datum && history_field(raw[i], "body")) {
                const std::string target = history_ref_id(history_field(raw[i], "body"));
                if (i == 0 || target.empty() || active[i - 1].value("id", std::string()) != target ||
                    history_suppressed(active[i - 1]))
                    reason = "explicit target is not the immediately preceding body";
            }
            if (reason.empty() && !datum && doc.contains("face_appearances") &&
                !doc["face_appearances"].empty())
                reason = "face appearances require topology identity that cannot be proven here";
            if (reason.empty() && !datum &&
                (i + 1 >= limit || history_suppressed(active[i + 1]) ||
                 !history_current_body_successor(active[i + 1])))
                reason = "transform may remain an observable final body or change body identity";
            const bool safe = reason.empty();
            if (safe) {
                out.eligible.insert(id);
                fixes.push_back({{"feature_ids", json::array({id})},
                    {"description", datum ? "Remove unreferenced datum" : "Remove literal identity transform"},
                    {"ops", json::array({json{{"op", "simplify_history"}, {"features", json::array({id})}}})}});
            } else blocked.push_back({{"feature_ids", json::array({id})}, {"reason", reason}});
            if (!datum || !referenced) {
                findings.push_back(history_finding(datum ? "unused_datum" : "identity_transform", "warning",
                    json::array({id}), datum ? "Datum has no detected document references." :
                                               "Transform has literal zero translation and rotation.",
                    datum ? "Review whether the datum is needed; remove it only if all consumers are known." :
                            "Review its placement intent and remove it only if body identity is preserved.",
                    safe, {{"blocker", safe ? json(nullptr) : json(reason)}}));
            }
        }
        if (type == "sketch") {
            const json* constraints = history_field(f, "constraints");
            const json* entities = history_field(f, "entities");
            bool only_coincident = constraints && constraints->is_array() && !constraints->empty();
            if (only_coincident) for (const auto& c : *constraints)
                if (!c.is_object() || c.value("type", std::string()) != "coincident")
                    { only_coincident = false; break; }
            const bool actively_used = active_refs.count(id) && active_refs.at(id) != 0;
            if (actively_used && entities && entities->is_array() && !entities->empty() && only_coincident)
                findings.push_back(history_finding("sketch_intent_missing", "warning", json::array({id}),
                    "Used sketch contains only coincident relations, with no authored dimensional or orientation relations.",
                    "Add design-critical dimensions and geometric relations; inspect the sketch before changing constraints.",
                    false, {{"constraint_count", constraints->size()}, {"basis", "static_relations_not_solver_dof"}}));
        }
        if (type == "fillet" || type == "chamfer") pending_dressups.push_back(id);
        else if (!pending_dressups.empty() || !early_dressups.empty()) {
            static const auto& structural = *new const std::unordered_set<std::string>{
                "box", "cylinder", "cone", "sphere", "torus", "extrude", "revolve",
                "sweep", "loft", "boolean", "hole", "rib", "shell", "thread", "split"
            };
            if (structural.count(type)) {
                for (const auto& dressup : pending_dressups) early_dressups.push_back(dressup);
                pending_dressups = json::array();
                later_structural.push_back(id);
            }
        }
        if (type == "boolean") {
            const std::string operation = history_string(f, "op");
            const json* tool_ref = history_field(f, "tools");
            if (!tool_ref) tool_ref = history_field(f, "b");
            const std::string tool = history_ref_id(tool_ref);
            auto tp = positions.find(tool);
            if ((operation == "cut" || operation == "subtract") && tp != positions.end() && tp->second < i) {
                const json& t = active[tp->second];
                const std::string source = history_ref_id(history_field(t, "body"));
                auto ep = positions.find(source);
                if (t.value("type", std::string()) == "transform" && !history_suppressed(t) &&
                    !history_bool(t, "copy", false) && ep != positions.end() && ep->second < tp->second) {
                    const json& e = active[ep->second];
                    const std::string mode = history_string(e, "mode", "new");
                    if (e.value("type", std::string()) == "extrude" && !history_suppressed(e) &&
                        (mode == "new" || (mode == "boss" && !history_bool(e, "merge", true))))
                        findings.push_back(history_finding("transformed_cut_tool", "warning",
                            json::array({source, tool, id}),
                            "A standalone extrude is transformed and then used as a boolean cut tool.",
                            "Consider a sketch on an angled datum and a direct cut, if it preserves the intended geometry.",
                            false));
                }
            }
        }
        if (type == "transform" && !history_has_expression(f) && !history_zero_transform(f)) {
            std::array<double, 3> t{0,0,0}, axis{0,0,1}, pivot{0,0,0};
            const json* tv = history_field(f, "translate");
            const json* pv = history_field(f, "pivot");
            const json* rv = history_field(f, "rotate");
            const json* av = rv && rv->is_object() && rv->contains("angle") ? &(*rv)["angle"] : history_field(f, "angle");
            const json* ax = rv && rv->is_object() ? (rv->contains("axis") ? &(*rv)["axis"] : nullptr)
                                                    : (rv ? rv : history_field(f, "axis"));
            const auto angle = av ? history_literal(av) : std::optional<double>(0);
            if ((!tv || history_vec3(tv,t)) && (!pv || history_vec3(pv,pivot)) &&
                (!ax || history_vec3(ax,axis)) && angle && std::isfinite(*angle)) {
                json key = {{"translation", t}, {"axis", axis}, {"pivot", pivot}, {"angle", *angle}};
                add_group(transforms, transform_groups, key.dump(), json::array({id}), key);
            }
        }
        // Repeated authored sizes suggest shared design variables, never an inferred pattern.
        static const auto& size_keys = *new const std::unordered_map<std::string, std::vector<std::string>>{
            {"cylinder", {"radius", "height"}}, {"cone", {"r1", "r2", "height"}},
            {"hole", {"diameter", "csink_d", "csink_angle"}}, {"fillet", {"radius"}},
            {"chamfer", {"length"}}, {"extrude", {"depth"}}
        };
        auto keys = size_keys.find(type);
        if (keys != size_keys.end()) for (const auto& key : keys->second) {
            const auto value = history_literal(history_field(f, key.c_str()));
            if (!value || !std::isfinite(*value) || *value == 0) continue;
            json evidence = {{"feature_type", type}, {"parameter", key}, {"value", *value}};
            add_group(dimensions, dimension_groups, evidence.dump(), json::array({id}), evidence);
        }
        if (type == "cone" && i > 0) {
            const json& c = active[i - 1];
            const auto radius = history_literal(history_field(c, "radius"));
            const auto bore_height = history_literal(history_field(c, "height"));
            const auto r1 = history_literal(history_field(f, "r1"));
            const auto r2 = history_literal(history_field(f, "r2"));
            const auto height = history_literal(history_field(f, "height"));
            const json* ca = history_field(c, "at"), *fa = history_field(f, "at");
            const json* co = history_field(c, "at_offset"), *fo = history_field(f, "at_offset");
            const json* cc = history_field(c, "centered"), *fc = history_field(f, "centered");
            std::array<double, 3> cp{}, fp{}, coff{}, foff{};
            if (c.value("type", std::string()) == "cylinder" &&
                !c.value("id", std::string()).empty() && !history_suppressed(c) &&
                history_primitive_cut(c) && history_primitive_cut(f) &&
                radius && bore_height && r1 && r2 && height &&
                std::isfinite(*radius) && std::isfinite(*bore_height) &&
                std::isfinite(*r1) && std::isfinite(*r2) && std::isfinite(*height) &&
                *radius > 0 && *bore_height > 0 && *height > 0 &&
                ((*r1 == *radius && *r2 > *radius) || (*r2 == *radius && *r1 > *radius)) &&
                history_primitive_vec3(ca, cp) && history_primitive_vec3(fa, fp) && cp == fp &&
                (!co || history_primitive_vec3(co, coff)) &&
                (!fo || history_primitive_vec3(fo, foff)) && coff == foff &&
                (!cc || cc->is_boolean()) && (!fc || fc->is_boolean()) &&
                history_bool(c, "centered", true) == history_bool(f, "centered", true) &&
                !history_has_expression(c) && !history_has_expression(f)) {
                const auto caxis = history_primitive_axis(c), faxis = history_primitive_axis(f);
                if (!caxis || !faxis || *caxis != *faxis) continue;
                json evidence = {{"bore_radius", *radius}, {"bore_height", *bore_height},
                                 {"outer_radius", std::max(*r1, *r2)}, {"cone_r1", *r1},
                                 {"cone_r2", *r2}, {"cone_height", *height}, {"axis", *caxis},
                                 {"centered", history_bool(c, "centered", true)}};
                add_group(countersinks, countersink_groups, evidence.dump(),
                          json::array({c.value("id", std::string()), id}), evidence);
            }
        }
    }
    if (!later_structural.empty()) {
        for (const auto& id : later_structural) early_dressups.push_back(id);
        findings.push_back(history_finding("dressup_before_structural", "warning", early_dressups,
            "Dress-up features precede later structural operations.",
            "Consider placing suitable fillets and chamfers later; review dependencies rather than automatically reordering.",
            false));
    }
    for (const auto& g : transforms) if (g.ids.size() >= 2)
        findings.push_back(history_finding("repeated_transform", "warning", g.ids,
            "Multiple transforms use the same literal placement.",
            "If these placements share design intent, drive them from shared parameters or a common datum.",
            false, g.evidence));
    for (const auto& g : dimensions) if (g.ids.size() >= 2)
        findings.push_back(history_finding("repeated_dimension", "info", g.ids,
            "Multiple features use the same literal size.",
            "If the dimensions represent the same design intent, use a shared dimension or equation.",
            false, g.evidence));
    for (const auto& g : countersinks) if (g.ids.size() >= 4)
        findings.push_back(history_finding("repeated_countersink", "warning", g.ids,
            "Repeated coincident cylinder/cone cuts resemble countersinks.",
            "Consider semantic countersink hole features and shared sizing; verify each location and geometry.",
            false, g.evidence));
    out.report = {{"ok", true}, {"doc_id", s.doc_id}, {"revision", s.revision}, {"complete", true},
                  {"summary", findings.empty() ? "No history-rule findings." :
                      std::to_string(findings.size()) + " history-rule findings; review design intent."},
                  {"metrics", {{"feature_count", raw.size()}, {"active_feature_count", active_count},
                               {"finding_count", findings.size()}, {"safe_fix_count", fixes.size()},
                               {"active_configuration", cfg_name}}},
                  {"findings", std::move(findings)}, {"safe_fixes", std::move(fixes)},
                  {"blocked_fixes", std::move(blocked)}, {"limitations", std::move(limitations)}};
    return out;
}

static HistoryAnalysis history_preview(const Session& s, const json& doc,
                                std::unique_ptr<HistoryLiveGuard>& guard) {
    HistoryAnalysis analysis = analyze_model_history(s, doc, {});
    if (!analysis.eligible.empty()) {
        if (!guard) guard = std::make_unique<HistoryLiveGuard>(s);
        if (!guard->blocker.empty())
            analysis = analyze_model_history(s, doc, guard->blocker);
    }
    return analysis;
}

// Solid-history deletion is permitted only when a scratch compile preserves the
// surviving body identities and both trustworthy directional material differences.
static void history_validate_solid_cleanup(const Session& s, const json& before, const json& after) {
    const CompileResult old_result = compile_document(before, env_from_doc(before), nullptr, s.display_quality);
    const CompileResult new_result = compile_document(after, env_from_doc(after), nullptr, s.display_quality);
    if (!old_result.ok || !new_result.ok || old_result.shapes.size() != new_result.shapes.size() ||
        old_result.bodies_info.size() != old_result.shapes.size() ||
        new_result.bodies_info.size() != new_result.shapes.size())
        throw OpError("invalid_op", "simplify_history: scratch compilation or body identity validation failed",
                      {{"reason", "candidate_compile_or_body_identity"}});
    for (std::size_t i = 0; i < old_result.shapes.size(); ++i) {
        const auto& a = old_result.shapes[i];
        const auto& b = new_result.shapes[i];
        if (old_result.bodies_info[i].name != new_result.bodies_info[i].name ||
            old_result.bodies_info[i].kind != "solid" || new_result.bodies_info[i].kind != "solid" ||
            a.IsNull() || b.IsNull())
            throw OpError("invalid_op", "simplify_history: surviving body identity or kind changed",
                          {{"reason", "body_identity"}});
        try {
            if (!BRepCheck_Analyzer(a).IsValid() || !BRepCheck_Analyzer(b).IsValid())
                throw OpError("invalid_op", "simplify_history: body validity could not be preserved",
                              {{"reason", "invalid_geometry"}});
            GProp_GProps original_properties, candidate_properties;
            BRepGProp::VolumeProperties(a, original_properties);
            BRepGProp::VolumeProperties(b, candidate_properties);
            const double original_volume = original_properties.Mass();
            const double candidate_volume = candidate_properties.Mass();
            if (!std::isfinite(original_volume) || !std::isfinite(candidate_volume) ||
                !(original_volume > 0) || !(candidate_volume > 0))
                throw OpError("invalid_op", "simplify_history: material comparison was inconclusive",
                              {{"reason", "comparison_degraded"}});
            auto difference = [](const TopoDS_Shape& left, const TopoDS_Shape& right) {
                TopTools_ListOfShape arguments, tools;
                arguments.Append(left);
                tools.Append(right);
                BRepAlgoAPI_Cut cut;
                cut.SetArguments(arguments);
                cut.SetTools(tools);
                cut.SetNonDestructive(Standard_True);
                cut.Build();
                if (!cut.IsDone() || cut.HasErrors() || cut.HasWarnings() ||
                    cut.Shape().IsNull() || !BRepCheck_Analyzer(cut.Shape()).IsValid())
                    throw OpError("invalid_op", "simplify_history: material comparison was inconclusive",
                                  {{"reason", "comparison_degraded"}});
                const TopoDS_Shape& residual = cut.Shape();
                // A valid empty compound is the expected zero difference. Do not
                // let loose topology or oppositely oriented solids cancel out in
                // a single signed-mass sum and masquerade as zero material.
                for (TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX}) {
                    TopTools_IndexedMapOfShape all, in_solids;
                    TopExp::MapShapes(residual, kind, all);
                    for (TopExp_Explorer ex(residual, TopAbs_SOLID); ex.More(); ex.Next())
                        TopExp::MapShapes(ex.Current(), kind, in_solids);
                    if (all.Extent() != in_solids.Extent())
                        throw OpError("invalid_op", "simplify_history: material comparison was inconclusive",
                                      {{"reason", "comparison_degraded"}});
                }
                double volume = 0;
                for (TopExp_Explorer ex(residual, TopAbs_SOLID); ex.More(); ex.Next()) {
                    GProp_GProps properties;
                    BRepGProp::VolumeProperties(ex.Current(), properties);
                    const double part = std::abs(properties.Mass());
                    if (!std::isfinite(part) || !(part > 0))
                        throw OpError("invalid_op", "simplify_history: material comparison was inconclusive",
                                      {{"reason", "comparison_degraded"}});
                    volume += part;
                }
                if (!std::isfinite(volume))
                    throw OpError("invalid_op", "simplify_history: material comparison was inconclusive",
                                  {{"reason", "comparison_degraded"}});
                return volume;
            };
            const double tolerance = std::max(1e-9, original_volume * 1e-10);
            const double missing = difference(a, b);
            const double extra = difference(b, a);
            if (!std::isfinite(missing) || !std::isfinite(extra) || missing > tolerance || extra > tolerance)
                throw OpError("invalid_op", "simplify_history: candidate changes material",
                              {{"reason", "material_change"}, {"missing_mm3", missing}, {"extra_mm3", extra}});
        } catch (const Standard_Failure&) {
            throw OpError("invalid_op", "simplify_history: geometry validation failed",
                          {{"reason", "geometry_validation_failed"}});
        }
    }
}

static void history_apply_cleanup(Session& s, json& working, const json& op, const json& id_map,
                           std::unique_ptr<HistoryLiveGuard>& guard,
                           std::unordered_set<std::string>& removed_tokens) {
    HistoryAnalysis analysis = history_preview(s, working, guard);
    std::unordered_set<std::string> selected;
    if (op.contains("features")) {
        json requested = op["features"];
        resolve_placeholders_deep(requested, id_map);
        if (!requested.is_array())
            throw OpError("invalid_op", "simplify_history: features must be an array of feature IDs");
        for (const auto& item : requested) {
            if (!item.is_string() || !analysis.eligible.count(item.get<std::string>()))
                throw OpError("invalid_op", "simplify_history: requested feature is not eligible",
                              {{"reason", "ineligible_feature"}, {"feature", item},
                               {"blocked_fixes", analysis.report["blocked_fixes"]}});
            selected.insert(item.get<std::string>());
        }
    } else {
        selected = std::move(analysis.eligible);
    }
    if (selected.empty()) return;
    json candidate = working;
    json kept = json::array();
    bool removes_solid_op = false;
    for (const auto& f : working["features"]) {
        const std::string id = f.value("id", std::string());
        if (!selected.count(id)) { kept.push_back(f); continue; }
        removed_tokens.insert(id);
        const std::string name = f.value("name", std::string());
        if (!name.empty()) removed_tokens.insert(name);
        if (f.value("type", std::string()) == "transform") removes_solid_op = true;
    }
    candidate["features"] = std::move(kept);
    if (removes_solid_op) history_validate_solid_cleanup(s, working, candidate);
    working = std::move(candidate);
}

// Build the ops-response AND warm the read-only compile cache from the SAME compile, so the
// first pick right after an open/edit/undo/rebuild reuses it instead of recompiling the whole
// tree (the post-open first-click hitch). `r` is taken by value and MOVED into the cache after
// ops_response reads it — no extra copy of the aicm/shapes. Call this ONLY where `r` was just
// compiled from the CURRENT live s.doc at the CURRENT s.revision (never the apply-batch rollback
// path, where r is the rejected tree and the restored doc's cache is already valid).
json warm_and_respond(Session& s, CompileResult r, const json& id_map, bool with_tess,
                      bool restoring_cache, bool with_exact, bool with_tree) {
    // A rolled-back view was published under this revision; the complete build must not reuse
    // its mesh identity.
    if (s.sketch_prefix && s.sketch_prefix_rev == s.revision) s.revision += 1;
    retain_session_compile(s, r, restoring_cache);
    json resp = ops_response(s, r, id_map, with_tess, nullptr, with_exact, with_tree);
    if (r.ok && has_scad_feature(s.doc)) {
        const std::string identity = scad::cache_identity();
        if (!identity.empty()) s.scad_cache_identity = identity;
    }
    s.compiled = std::make_shared<CompileResult>(std::move(r));
    s.compiled_rev = s.revision;
    s.compiled_partial = false;
    s.sketch_prefix.reset();  // the complete build supersedes any rolled-back view
    leave_past_meshes(s);
    // Cross-doc dependency notify (feat(xdoc)): stamp dependents stale when this doc
    // rebuilds. Called unlocked-variant since DocLock is already held by the caller.
    if (s.owns_journal) dep_notify_unlocked(s.doc_id, s.revision);
    return resp;
}

// Reply for a compile that stopped at an interactive sketch (compile_through). `r` is a
// rolled-back view of the history, so it is not recorded as the build of this revision:
// `compiled` stays stale and every reader outside the sketch session rebuilds the complete
// history. The statistics a complete model has (`exact`) are not computed for the view.
static json respond_through(Session& s, CompileResult r, const std::string& stop, const json& id_map,
                     bool with_tess) {
    retain_session_compile(s, r, false);
    json resp = ops_response(s, r, id_map, with_tess, nullptr, /*with_exact=*/false);
    resp["rebuild"]["doc_status"]["rolled_back_to"] = stop;
    s.sketch_prefix = std::make_shared<const CompileResult>(std::move(r));
    s.sketch_prefix_fid = stop;
    s.sketch_prefix_rev = s.revision;
    leave_past_meshes(s);
    return resp;
}

// Compile the current document and reply (undo/redo): through the session's sketch when
// `stop` names one, else the complete history.
static json compile_and_respond(Session& s, const std::string& stop) {
    if (!stop.empty()) {
        CompileResult r = compile_through(s, stop);
        if (r.ok) return respond_through(s, std::move(r), stop, json::object(), /*with_tess=*/true);
    }
    CompileResult r = compile_session(s);
    return warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true);
}

// Publish a mesh without turning a publication failure into an empty model.
// Callers report mesh_error and omit aicm_path when nonempty geometry failed.
std::string retain_recent_publications(const std::string& doc_id, long revision,
                                       std::string uri) {
    // Drop old revisions so shm objects don't accumulate. Keep a few recent ones:
    // the host's async mesh loader may still be mapping the previous path
    // while this rebuild publishes the next.
    if (!uri.empty() && revision > 3)
        chudware::aicm_handoff::release_older_than(doc_id, revision - 3);
    return uri;
}

std::string publish_doc_aicm(const std::string& doc_id, long revision,
                             std::shared_ptr<const std::vector<uint8_t>> bytes) {
    if (!bytes || bytes->empty()) return {};
    const std::string key = chudware::aicm_handoff::key_for(doc_id, revision);
    std::string uri = chudware::aicm_handoff::publish_shared(
        key, std::move(bytes), chudware::governor::budget_bytes() / 8);
    return retain_recent_publications(doc_id, revision, std::move(uri));
}

std::string publish_doc_aicm(const std::string& doc_id, long revision,
                             const uint8_t* data, std::size_t size) {
    if (!data || !size) return {};
    // An archive member (or another mapping) is alive for the whole
    // publication. A temporary vector would expire on return anyway.
    const auto key = chudware::aicm_handoff::key_for(doc_id, revision);
    return retain_recent_publications(doc_id, revision,
        chudware::aicm_handoff::publish_ranges(key, {{data, size}}, chudware::governor::budget_bytes() / 8));
}

// Bodies are identical when every surviving shape is the same TShape, placement and
// orientation with the same kind; their B-rep statistics cannot differ.
static bool same_bodies(const CompileResult& a, const CompileResult& b) {
    if (a.shapes.size() != b.shapes.size()) return false;
    for (std::size_t i = 0; i < a.shapes.size(); ++i) {
        const std::string kind_a = i < a.bodies_info.size() ? a.bodies_info[i].kind : std::string();
        const std::string kind_b = i < b.bodies_info.size() ? b.bodies_info[i].kind : std::string();
        if (!a.shapes[i].IsEqual(b.shapes[i]) || kind_a != kind_b) return false;
    }
    return true;
}

// Exact (no mesh, no gap) bounds of each shape, computed in parallel. AddOptimal runs a
// particle-swarm search on every swept/revolved/B-spline face that reaches the body's
// extents, ~0.5 s a body on a 44-sweep harness and independent per body, so the bodies are
// spread over the governor's thread budget. The caller merges the boxes in body order, so
// the result is deterministic.
void fill_exact_bounds(const std::vector<TopoDS_Shape>& shapes,
                       std::vector<Bnd_Box>& boxes, int body_id) {
    boxes.resize(shapes.size());
    const std::size_t begin = body_id ? static_cast<std::size_t>(body_id - 1) : 0;
    const std::size_t end = body_id ? begin + 1 : shapes.size();
    std::vector<std::size_t> missing;
    for (std::size_t i = begin; i < end; ++i)
        if (boxes[i].IsVoid() && !shapes[i].IsNull()) missing.push_back(i);
    if (missing.empty()) return;
    chudware::pool::shared().parallel_for(static_cast<int>(missing.size()), [&](int n) {
        const auto i = missing[n];
        try {
            boxes[i] = ::geom::optimal_box(shapes[i], false);
        } catch (const Standard_Failure&) {
            boxes[i] = Bnd_Box();
        }
    }, chudware::governor::solver_threads());
}

bool checked_valid(const CompileResult& r, const TopoDS_Shape& shape) {
    if (r.exact_stats.is_null()) return false;
    const json& bad = r.exact_stats.at("invalid_bodies");
    for (std::size_t i = 0; i < r.shapes.size(); ++i)
        if (r.shapes[i].IsSame(shape))
            return std::find(bad.begin(), bad.end(), static_cast<int>(i)) == bad.end();
    return false;
}

// B-rep-exact stats of a compile's surviving shapes, memoized on the result. `basis` names
// the method so a consumer never mixes it with the triangulated `volume`. Solids contribute
// volume; surface bodies (open shells) only faces and bbox. The bbox is the exact one
// doc_bbox reports (no triangulation, no tolerance gap). An edit that leaves the bodies
// unchanged (a sketch behind the rollback bar, an appearance, a rename) takes the statistics
// from the `earlier` result instead of integrating every face again.
const json& exact_geometry_stats(const CompileResult& r,
                                 std::initializer_list<const CompileResult*> earlier) {
    if (!r.exact_stats.is_null()) return r.exact_stats;
    for (const CompileResult* previous : earlier)
        if (previous && !previous->exact_stats.is_null() && same_bodies(r, *previous)) {
            r.exact_body_bounds = previous->exact_body_bounds;
            return r.exact_stats = previous->exact_stats;
        }
    double volume = 0.0;
    int faces = 0, solids = 0;
    json invalid_bodies = json::array();
    // A body the incremental compile shares with an earlier checked result (same TShape and
    // location) keeps that result's verdict and bounds; only new or changed bodies pay for
    // BRepCheck and the search for their extents.
    struct Checked { const TopoDS_Shape* shape; bool valid; const Bnd_Box* bounds; };
    std::unordered_map<const void*, std::vector<Checked>> checked;
    const auto find_checked = [&](const TopoDS_Shape& shape) -> const Checked* {
        const auto hit = checked.find(shape.TShape().get());
        if (hit != checked.end())
            for (const Checked& c : hit->second)
                if (c.shape->IsSame(shape)) return &c;
        return nullptr;
    };
    for (const CompileResult* previous : earlier) {
        if (!previous || previous->exact_stats.is_null()) continue;
        const auto bad = previous->exact_stats.find("invalid_bodies");
        if (bad == previous->exact_stats.end() || !bad->is_array()) continue;
        for (std::size_t j = 0; j < previous->shapes.size(); ++j) {
            if (previous->shapes[j].IsNull()) continue;
            const bool valid = std::find(bad->begin(), bad->end(), static_cast<int>(j)) == bad->end();
            const Bnd_Box* bounds = j < previous->exact_body_bounds.size()
                                        ? &previous->exact_body_bounds[j] : nullptr;
            checked[previous->shapes[j].TShape().get()].push_back({&previous->shapes[j], valid, bounds});
        }
    }
    // Whether a new body is certainly valid without checking all of it: its feature checked what
    // changed, or only the faces it does not share with an earlier valid body need a check.
    std::vector<const TopoDS_Shape*> valid_earlier;
    NCollection_DataMap<TopoDS_Shape, std::size_t, TopTools_ShapeMapHasher> earlier_faces;
    const auto surely_valid = [&](const TopoDS_Shape& shape) {
        if (const TopoDS_Shape* base = r.valid_given.Seek(shape)) {
            if (base->IsNull()) return true;
            const Checked* known = find_checked(*base);
            if (known && known->valid) return true;
        }
        // A cavity's place in a changed solid is only checked with the whole solid.
        for (TopExp_Explorer solid(shape, TopAbs_SOLID); solid.More(); solid.Next())
            if (solid.Current().NbChildren() != 1) return false;
        if (valid_earlier.empty())
            for (const auto& [tshape, bodies] : checked)
                for (const Checked& c : bodies) {
                    if (!c.valid) continue;
                    for (TopExp_Explorer face(*c.shape, TopAbs_FACE); face.More(); face.Next())
                        earlier_faces.Bind(face.Current(), valid_earlier.size());
                    valid_earlier.push_back(c.shape);
                }
        std::map<std::size_t, int> shared;
        for (TopExp_Explorer face(shape, TopAbs_FACE); face.More(); face.Next())
            if (const std::size_t* body = earlier_faces.Seek(face.Current())) ++shared[*body];
        if (shared.empty()) return false;
        const auto closest = std::max_element(shared.begin(), shared.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; });
        return ::geom::valid_except_shared_faces(shape, *valid_earlier[closest->first]);
    };
    Bnd_Box box;
    r.exact_body_bounds.resize(r.shapes.size());
    for (std::size_t i = 0; i < r.shapes.size(); ++i) {
        if (r.shapes[i].IsNull() || !r.exact_body_bounds[i].IsVoid()) continue;
        const Checked* before = find_checked(r.shapes[i]);
        if (before && before->bounds) r.exact_body_bounds[i] = *before->bounds;
    }
    fill_exact_bounds(r.shapes, r.exact_body_bounds);
    const auto& shape_boxes = r.exact_body_bounds;
    // Topology validity rides the same memoized pass so an op that yields a corrupt body
    // is reported in its reply. Not BRepCheck's parallel mode: it keeps one curve adaptor
    // per edge, whose cache the threads checking the faces on either side overwrite for
    // each other. On a body of swept tubes that corrupted the heap within 1,500 checks.
    // Bodies are checked at the same time instead, each with a check of its own.
    std::vector<char> body_valid(r.shapes.size(), true);
    std::vector<std::size_t> unchecked;
    for (std::size_t i = 0; i < r.shapes.size(); ++i) {
        if (r.shapes[i].IsNull()) continue;
        if (const Checked* before = find_checked(r.shapes[i])) body_valid[i] = before->valid;
        else if (!surely_valid(r.shapes[i])) unchecked.push_back(i);
    }
    const auto check_body = [&](int n) {
        try {
            body_valid[unchecked[n]] = ::geom::brep_valid(r.shapes[unchecked[n]]);
        } catch (const Standard_Failure&) {
            body_valid[unchecked[n]] = false;
        }
    };
    // brep_valid checks the faces of one large body in parallel, but not from a pool thread.
    constexpr std::size_t kManyBodies = 8;
    if (unchecked.size() < kManyBodies || chudware::pool::in_forked_child())
        for (std::size_t n = 0; n < unchecked.size(); ++n) check_body(static_cast<int>(n));
    else
        chudware::pool::shared().parallel_for(static_cast<int>(unchecked.size()), check_body);
    for (std::size_t i = 0; i < r.shapes.size(); ++i) {
        const TopoDS_Shape& shape = r.shapes[i];
        if (shape.IsNull()) continue;
        if (!body_valid[i]) invalid_bodies.push_back(static_cast<int>(i));
        if (!shape_boxes[i].IsVoid()) box.Add(shape_boxes[i]);
        TopTools_IndexedMapOfShape face_map, solid_map;
        TopExp::MapShapes(shape, TopAbs_FACE, face_map);
        TopExp::MapShapes(shape, TopAbs_SOLID, solid_map);
        faces += face_map.Extent();
        solids += solid_map.Extent();
        const bool surface = i < r.bodies_info.size() && r.bodies_info[i].kind == "surface";
        if (surface) continue;
        // Same integral (exact geometry, defaults) as the compile's VolumeMemo.
        if (const double* known = r.known_volumes.Seek(shape)) {
            volume += *known;
            continue;
        }
        try {
            volume += ::geom::exact_volume(shape);
        } catch (const Standard_Failure&) {
            // A body OCCT cannot integrate contributes no volume; its faces still count.
        }
    }
    json bounds = nullptr;
    if (!box.IsVoid()) {
        box.SetGap(0.0);
        Standard_Real x0, y0, z0, x1, y1, z1;
        box.Get(x0, y0, z0, x1, y1, z1);
        bounds = {{"min", {x0, y0, z0}}, {"max", {x1, y1, z1}}, {"size", {x1 - x0, y1 - y0, z1 - z0}}};
    }
    r.exact_stats = {{"basis", "brep_exact"}, {"volume_mm3", volume}, {"bbox", std::move(bounds)},
                     {"face_count", faces}, {"solid_count", solids},
                     {"invalid_bodies", std::move(invalid_bodies)}};
    return r.exact_stats;
}

// Set for each request, so a request that ended in a structured exception leaves nothing behind.
static thread_local bool t_reply_geometry_text = true;

json reply_tree(const json& doc) {
    return t_reply_geometry_text ? doc : without_geometry_text(doc);
}

json ops_response(Session& s, const CompileResult& r, const json& id_map, bool with_tess,
                  const CompileResult* display_result, bool with_exact, bool with_tree) {
    const CompileResult* selected = display_result ? display_result : &r;
    const bool last_good = !selected->ok && s.last_good_display && s.last_good_display->ok;
    if (last_good) selected = s.last_good_display.get();
    const CompileResult& display = *selected;
    json fs = json::array();
    for (const FeatureStatus& st : r.statuses) {
        fs.push_back({{"id", st.id},
                      {"ok", st.ok},
                      {"ms", st.ms},
                      {"reused", st.reused},  // served from the incremental-rebuild cache
                      {"error", st.ok ? json(nullptr) : json(st.error)},
                      {"warning", st.warning.empty() ? json(nullptr) : json(st.warning)},
                      // Structured result record (heal's before/after verdict + volumes);
                      // null for features that measure nothing.
                      {"data", st.data},
                      {"dangling_refs", json::array()},
                      {"rolled_back", st.rolled_back}});
    }
    json resp;
    resp["revision"] = s.revision;
    resp["metadata_revision"] = s.metadata_revision;
    resp["id_map"] = id_map;
    if (with_tree) resp["tree"] = reply_tree(s.doc);
    cache_response_fields(s, resp);
    resp["geometry_state"] = last_good ? "last_good" : display.ok ? "current" : "incomplete";
    if (last_good) {
        if (!resp.contains("warnings") || !resp["warnings"].is_array())
            resp["warnings"] = json::array();
        resp["warnings"].push_back(
            "last_good_geometry: displayed snapshot is stale; the current feature history failed");
    }
    // A global that cannot be evaluated is left out of the solve env (so each dimension using
    // it fails on its own); name it here instead of leaving the cause to be rediscovered.
    json equation_errors = json::array();
    (void)eval_equation_globals(s.doc, &equation_errors);
    if (!equation_errors.empty()) {
        if (!resp.contains("warnings") || !resp["warnings"].is_array())
            resp["warnings"] = json::array();
        for (const json& e : equation_errors)
            resp["warnings"].push_back("equation_unevaluated: global '" + e.at("name").get<std::string>() +
                                       "' = '" + e.at("expr").get<std::string>() + "' was skipped (" +
                                       e.at("error").get<std::string>() +
                                       "); every dimension that uses it fails until it is fixed");
        resp["equation_errors"] = std::move(equation_errors);
    }
    resp["owner_map"] = display.owner_map.is_null() ? json::object() : display.owner_map;
    // Displayable reference geometry (datum axes/planes/points/csys) — empty for docs with no
    // datum features. The host draws these as overlays; without it a created datum is invisible.
    resp["datums"] = display.datums;
    json active_sketch_status = nullptr;
    if (s.active_sketch && !s.active_sketch->last_overall_status.empty())
        active_sketch_status = s.active_sketch->last_overall_status;
    resp["rebuild"] = {{"ok", r.ok}, {"feature_status", fs},
                       {"doc_status", {{"active_sketch", active_sketch_status},
                                       {"mates", nullptr},
                                       {"active_configuration", display.active_configuration},
                                       // incremental-rebuild accounting (CompileCache)
                                       {"features_reused", r.features_reused},
                                       {"features_executed", r.features_executed},
                                       // compile phase split: what an edit paid for
                                       {"phase_ms", {{"features", r.loop_ms},
                                                     {"tessellation", r.tess_ms},
                                                     {"tess_mesh", r.tess_mesh_ms},
                                                     {"tess_extract", r.tess_extract_ms},
                                                     {"tess_write", r.tess_write_ms},
                                                     {"owner_map", r.owner_ms}}}}}};
    std::unique_ptr<HistoryLiveGuard> history_guard;
    json history = history_preview(s, s.doc, history_guard).report;
    history_guard.reset();
    resp["rebuild"]["doc_status"]["model_history"] = history;
    resp["model_history"] = std::move(history);
    resp["volume"] = display.volume;  // C++ convenience (geometric parity signal)
    // `volume` above is the display-triangulation estimate. `exact` is the B-rep basis a
    // before/after delta must use (a small fillet changes it by less than the mesh error).
    // Computed once per compile result and reused by every reply served from the cache; not
    // computed for replies that skip tessellation (the interactive / bulk paths), nor when the
    // client opts out (`with_exact`: the GUI never reads it).
    if (with_tess && with_exact && (display.ok || !display.shapes.empty()))
        resp["exact"] = exact_geometry_stats(display, {s.compiled.get(), s.sketch_prefix.get()});
    if (with_tess) {
        std::string aicm_path;
        if (!display.aicm.empty())
            aicm_path = publish_doc_aicm(s.doc_id, s.revision, display.aicm.shared());
        json bodies = last_good && s.last_good_body_metadata.is_array() &&
                              s.last_good_body_metadata.size() == static_cast<std::size_t>(display.body_count)
                          ? s.last_good_body_metadata : json::array();
        if (bodies.empty()) for (int i = 0; i < display.body_count; ++i) {
            const std::string key = "b" + std::to_string(i + 1);
            // Report the per-body appearance (set_appearance) so the host's body list / swatch agree
            // with the baked AICM, instead of always showing the default grey dielectric.
            float bcolor[3] = {0.71f, 0.76f, 0.82f};
            float bmetal = 0.0f, brough = 0.5f;
            apply_doc_appearance(s.doc, (uint32_t)(i + 1), bcolor, bmetal, brough);
            bodies.push_back({{"body_id", i + 1}, {"name", key},
                              {"color", {bcolor[0], bcolor[1], bcolor[2]}},
                              {"owner_key", key}, {"metallic", bmetal}, {"roughness", brough},
                              {"kind", display.bodies_info[static_cast<std::size_t>(i)].kind}});
        }
        resp["tess"] = {{"bodies", bodies}};
        if (aicm_path.empty() && (!display.aicm.empty() || display.body_count > 0)) {
            resp["tess"]["mesh_error"] = "aicm_publication_failed";
            resp["mesh_error"] = "aicm_publication_failed";
        } else {
            resp["tess"]["aicm_path"] = aicm_path;
        }
    }
    return resp;
}

// A snapshot whose text the first entry of an empty stack can share, or null.
const JsonSnapshot* newest_snapshot(const Session& s) {
    if (!s.undo_stack.empty()) return &s.undo_stack.back().snapshot;
    if (!s.redo_stack.empty()) return &s.redo_stack.back().snapshot;
    return s.checkpoints.empty() ? nullptr : &s.checkpoints.rbegin()->second;
}

// Spill the oldest entries when the shared storage exceeds the stack
// budget. Keep the newest resident, even for an oversized document.
static void append_history(Session& s, std::vector<HistoryEntry>& stack, std::string text) {
    const auto* previous = stack.empty() ? newest_snapshot(s) : &stack.back().snapshot;
    stack.push_back({JsonSnapshot(std::move(text), previous), {}});
    if (stack.size() > kUndoLimit) stack.erase(stack.begin());
    const auto over = snapshot_overflow(stack, kUndoStackBytes,
        [](const HistoryEntry& entry) -> const JsonSnapshot& { return entry.snapshot; });
    for (std::size_t j = 0; j < over && j + 1 < stack.size(); ++j)
        if (!spill_history_entry(s.doc_id, stack[j])) break;
}

void push_undo_document(Session& s, const json& pre_edit_doc) {
    append_history(s, s.undo_stack, document_json(pre_edit_doc));
    s.redo_stack.clear();
}

void push_undo(Session& s) {
    push_undo_document(s, s.doc);
}

// ----------------------------------------------------------------- configurations
// The active config name with the implicit-Default + first-config fallbacks
// (mirrors session.py::_config_active_name -> compiler.resolve_active_config).
std::string config_active_name(const json& doc) {
    if (!doc.contains("configurations") || !doc["configurations"].is_array() ||
        doc["configurations"].empty())
        return "Default";
    const json& configs = doc["configurations"];
    std::string active = doc.value("active_configuration", std::string());
    if (!active.empty())
        for (const json& c : configs)
            if (c.is_object() && c.value("name", std::string()) == active) return active;
    const json& first = configs[0];
    std::string name = first.is_object() ? first.value("name", std::string()) : std::string();
    return name.empty() ? std::string("Default") : name;
}

// The doc's configurations array, materializing the implicit Default on first edit
// (session.py::_ensure_configs). Returns a reference into doc.
static json& ensure_configs(json& doc) {
    if (!doc.contains("configurations") || !doc["configurations"].is_array())
        doc["configurations"] = json::array();
    json& configs = doc["configurations"];
    if (configs.empty()) {
        configs.push_back({{"name", "Default"}, {"param_overrides", json::object()},
                           {"suppressions", json::object()}});
        if (!doc.contains("active_configuration")) doc["active_configuration"] = "Default";
    }
    return configs;
}

// The config named `name`, or throw invalid_op (session.py::_find_config).
static json& find_config(json& doc, const std::string& name) {
    if (doc.contains("configurations") && doc["configurations"].is_array())
        for (json& c : doc["configurations"])
            if (c.is_object() && c.value("name", std::string()) == name) return c;
    throw OpError("invalid_op", "no configuration named '" + name + "'",
                  {{"reason", "unknown configuration"}, {"name", name}});
}

// Validate the edited working doc; throw invalid_op listing the errors if broken
// (session.py::_validate_or_rollback — here the caller works on a COPY, so a throw
// leaves the live session untouched without an explicit rollback).
static void validate_config_edit(const json& working) {
    std::vector<std::string> errs = validate_document(working);
    if (errs.empty()) return;
    std::string joined;
    for (std::size_t i = 0; i < errs.size() && i < 5; ++i) {
        if (i) joined += "; ";
        joined += errs[i];
    }
    throw OpError("invalid_op", "configuration edit produced an invalid document: " + joined,
                  {{"reason", "invalid configuration"}, {"errors", errs}});
}

// A part configuration can change the selected fillet dimensions just like an
// ordinary edit. Keep both history stacks and the live result until its complete
// candidate compile (including literal stabilization) succeeds.
static json config_commit(Session& s, json&& working) {
    if (s.is_assembly()) {
        push_undo(s);
        s.doc = std::move(working);
        s.revision += 1;
        s.dirty = true;
        if (s.active_sketch) s.active_sketch->solve_state.reset();
        CompileResult r = compile_session(s);
        return warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true);
    }
    json before = std::move(s.doc);
    const long revision = s.revision;
    const bool dirty = s.dirty;
    s.doc = std::move(working);
    ++s.revision;
    s.dirty = true;
    CompileResult r = compile_session(s);
    if (!r.ok) {
        json rejected = std::move(s.doc);
        s.doc = std::move(before);
        s.revision = revision;
        s.dirty = dirty;
        json response = ops_response(s, r, json::object(), true, &ensure_compiled(s));
        response["rejected_tree"] = reply_tree(rejected);
        return response;
    }
    push_undo_document(s, before);
    if (s.active_sketch) s.active_sketch->solve_state.reset();
    return warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true);
}

// ops.py::is_readonly_batch — true iff `ops` is non-empty and EVERY op is read-only (only
// copy_feature today). Such a batch surfaces its result only via the id_map side-channel, so
// the session skips the undo snapshot, the revision bump, and the dirty flag (session.py).
static bool is_readonly_batch(const json& ops) {
    if (!ops.is_array() || ops.empty()) return false;
    for (const json& op : ops)
        if (!op.is_object() || op.value("op", std::string()) != "copy_feature") return false;
    return true;
}

// The set of sketch feature ids a batch of ops touched. Two sources: (1) a
// `sketch_*` op's "sketch" ref (interactive editing), and (2) an `add_feature` op that
// CREATES a sketch — the primary path the MCP add_features tool and copilot use to
// author a sketch (its feature carries entities/constraints inline). For (2) the minted
// fid is id_map["$<idx>"]. Refs resolve through id_map ($N placeholders). Scopes the
// auto-coincident pass to only the sketches this batch actually created or edited.
static std::vector<std::string> touched_sketch_fids(const json& ops, const json& id_map) {
    std::vector<std::string> out;
    if (!ops.is_array()) return out;
    auto add = [&](const std::string& fid) {
        if (!fid.empty() && std::find(out.begin(), out.end(), fid) == out.end())
            out.push_back(fid);
    };
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const json& op = ops[i];
        if (!op.is_object()) continue;
        const std::string k = op.value("op", std::string());
        if (k == "add_feature") {
            // A sketch created in this batch — its fid is id_map["$<idx>"].
            if (op.contains("feature") && op["feature"].is_object() &&
                op["feature"].value("type", std::string()) == "sketch") {
                const std::string ph = "$" + std::to_string(i);
                if (id_map.contains(ph) && id_map[ph].is_string())
                    add(id_map[ph].get<std::string>());
            }
            continue;
        }
        if (k.rfind("sketch_", 0) != 0) continue;  // not a sketch op
        // Parametric transforms and dimension edits already define their own
        // relations. Coincidence at one parameter value is not a permanent
        // joint: auto-pinning it would block later movement or angle changes.
        if (k == "sketch_move" || k == "sketch_rotate" ||
            k == "sketch_pattern_entities" || k == "sketch_set_dim")
            continue;
        if (!op.contains("sketch")) continue;
        json ref = op["sketch"];
        resolve_placeholders_deep(ref, id_map);
        if (ref.is_string()) add(ref.get<std::string>());
    }
    return out;
}
// Assembly transforms are placement mutations, never inert part features.
static json assembly_transform_op(const json& doc, const json& op, const json& id_map) {
    if (op.value("op", std::string()) != "add_feature") return op;
    const json& feature = op.contains("feature") ? op["feature"] : op;
    if (feature.value("type", std::string()) != "transform") return op;
    json p = feature;
    if (feature.contains("params") && feature["params"].is_object())
        p.update(feature["params"]);
    if (feature.contains("refs") && feature["refs"].contains("body"))
        p["body"] = feature["refs"]["body"];
    json ref = p.value("body", json());
    if (ref.is_object()) ref = ref.value("component", ref.value("owner_feature", json()));
    if (!ref.is_string())
        throw OpError("invalid_op", "transform: assembly body must name a component id",
                      {{"reason", "component_not_found"}, {"body", ref}});
    std::string id = ref.get<std::string>();
    if (id_map.contains(id) && id_map[id].is_string()) id = id_map[id];
    const json* component = nullptr;
    for (const json& c : doc["components"])
        if (c.value("id", std::string()) == id) { component = &c; break; }
    if (!component)
        throw OpError("invalid_op", "transform: component '" + id + "' not found in assembly",
                      {{"reason", "component_not_found"}, {"component", id}});
    if (!component->value("fixed", false) && component_is_mated(doc, id))
        throw OpError("invalid_op", "transform: component '" + id +
            "' pose is owned by mates; suppress its mates or ground it before moving",
            {{"reason", "component_is_mated"}, {"component", id}});
    auto vector = [](const json& value, const Eigen::Vector3d& fallback) -> Eigen::Vector3d {
        if (value.is_null()) return fallback;
        if (!value.is_array() || value.size() != 3)
            throw OpError("invalid_op", "transform: expected a three-number vector");
        return {value.at(0).get<double>(), value.at(1).get<double>(), value.at(2).get<double>()};
    };
    const json rotation = p.value("rotate", json());
    // Accept a bare number or the {"value": n, "expr": null} dimension object.
    const auto degrees = [](const json& v) {
        const json& n = v.is_object() && v.contains("value") ? v.at("value") : v;
        if (n.is_null()) return 0.0;
        if (!n.is_number())
            throw OpError("invalid_op", "transform: angle must be a number in degrees");
        return n.get<double>();
    };
    const double angle = rotation.is_object() ? degrees(rotation.value("angle", json()))
                                              : degrees(p.value("angle", json()));
    Eigen::Vector3d axis = vector(rotation.is_object() ? rotation.value("axis", json())
        : rotation.is_null() ? p.value("axis", json()) : rotation, Eigen::Vector3d::UnitZ());
    if (std::abs(angle) > 1e-9 && axis.norm() < 1e-12)
        throw OpError("invalid_op", "transform: rotate axis has zero length");
    const Eigen::Vector3d translation = vector(p.value("translate", json()), Eigen::Vector3d::Zero());
    const Eigen::Vector3d pivot = vector(p.value("pivot", json()), Eigen::Vector3d::Zero());
    Eigen::Matrix4d delta = Eigen::Matrix4d::Identity(), base = Eigen::Matrix4d::Identity();
    if (std::abs(angle) > 1e-9)
        delta.topLeftCorner<3, 3>() = Eigen::AngleAxisd(angle * M_PI / 180.0, axis.normalized()).toRotationMatrix();
    delta.topRightCorner<3, 1>() = translation + pivot - delta.topLeftCorner<3, 3>() * pivot;
    if (component->contains("transform"))
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) base(r, c) = component->at("transform").at(r * 4 + c);
    const Eigen::Matrix4d moved = delta * base;
    json transform = json::array();
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) transform.push_back(moved(r, c));
    if (p.value("copy", false))
        return {{"op", "asm_insert_component"}, {"source", component->at("source")},
                {"name", feature.value("name", component->value("name", id))},
                {"fixed", component->value("fixed", false)}, {"transform", transform}};
    return {{"op", "asm_edit_component"}, {"id", id}, {"transform", transform}};
}

// The bar is stored as the last compiled feature, or "start" before every feature.
json rollback_suffix(const json& doc) {
    if (!doc.contains("rollback_after") || !doc["rollback_after"].is_string() ||
        !doc.contains("features") || !doc["features"].is_array()) return nullptr;
    const std::string after = doc["rollback_after"].get<std::string>();
    json hidden = json::array();
    bool past_bar = after == "start";
    for (const auto& feature : doc["features"]) {
        if (!feature.is_object()) continue;
        const std::string id = feature.value("id", std::string());
        if (past_bar) hidden.push_back(id);
        if (id == after) past_bar = true;
    }
    if (!past_bar || hidden.empty()) return nullptr;
    return {{"after", after}, {"hidden_features", std::move(hidden)}};
}

std::string rollback_save_warning(const json& rollback) {
    std::string ids;
    for (const auto& id : rollback["hidden_features"]) {
        if (!ids.empty()) ids += ", ";
        ids += id.get<std::string>();
    }
    return "WARNING: saved with the rollback bar after " +
        rollback["after"].get<std::string>() + "; these features were not built: " + ids +
        ". Repair them and roll to the end before delivering the completed part.";
}

// An edit was kept but broke later features, so the rollback bar now sits before them: attach
// the machine-readable record and the warning every client shows.
void report_auto_rollback(json& response, json auto_rollback) {
    response["auto_rollback"] = std::move(auto_rollback);
    const auto& first = response["auto_rollback"]["broken"][0];
    response["warning"] =
        "WARNING: the edit was kept, but " + first["id"].get<std::string>() +
        " (" + first["name"].get<std::string>() + ") failed: " +
        first["error"].get<std::string>() + ". The rollback bar is after " +
        response["auto_rollback"]["after"].get<std::string>() +
        "; repair the listed features, then set_rollback after null to rebuild "
        "the complete history.";
}

// Apply an op batch to a session that the caller already holds g_mtx for (the shared
// transactional core of doc_apply_ops; doc_import_file reuses it).
// A hosted workspace hands component paths over relative to the workspace root, but an
// assembly resolves them against its own folder. Re-spell one that only exists at the root.
static void rebase_rooted_component_sources(const Session& s, json& ops) {
    if (!native_policy::rooted() || !ops.is_array()) return;
    const std::string base = component_source_base(s);
    if (base.empty()) return;
    for (json& op : ops) {
        if (!op.is_object()) continue;
        const std::string kind = op.value("op", std::string());
        if (kind != "asm_insert_component" && kind != "asm_edit_component") continue;
        const auto source = op.find("source");
        if (source == op.end() || !source->is_object() || !source->contains("path") ||
            !(*source)["path"].is_string()) continue;
        const std::string path = (*source)["path"].get<std::string>();
        std::error_code ec;
        try {
            if (std::filesystem::exists(
                    std::filesystem::u8path(native_policy::resolve_reference(path, base)), ec))
                continue;
            const std::string at_root = native_policy::resolve_reference(path);
            if (!std::filesystem::exists(std::filesystem::u8path(at_root), ec)) continue;
            const auto relative = std::filesystem::u8path(at_root).lexically_relative(
                std::filesystem::weakly_canonical(std::filesystem::u8path(base)));
            if (relative.empty() || *relative.begin() == "..")
                throw OpError("invalid_op",
                    "'" + path + "' is outside the folder this assembly is saved in. Put the "
                    "part in the assembly's folder or a folder inside it.");
            (*source)["path"] = native_policy::generic_path_utf8(relative);
        } catch (const std::invalid_argument&) {
            // Refused by the path policy: the op reports that itself.
        }
    }
}

json apply_ops_locked(Session& s, long base_revision, const json& input_ops, bool coalesce,
                      bool with_tess, bool reject_unknown,
                      std::uint64_t sketch_session, bool with_exact,
                      const std::string& preview_through, bool with_tree, json* spent_ops) {
    if (base_revision >= 0 && base_revision != s.revision)
        throw OpError("stale_revision",
                      "base_revision " + std::to_string(base_revision) + " != current " +
                          std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    json assembly_ops;
    if (s.is_assembly()) {
        assembly_ops = input_ops;
        // "source": "part.step+" is the path written without its object.
        if (assembly_ops.is_array())
            for (json& op : assembly_ops)
                if (op.is_object())
                    if (const auto source = op.find("source"); source != op.end() && source->is_string())
                        *source = json{{"path", *source}};
        rebase_rooted_component_sources(s, assembly_ops);
    }
    const json& ops = s.is_assembly() ? assembly_ops : input_ops;
    if (!ops.is_array())
        throw OpError("invalid_op", "ops must be a list", {{"index", -1}, {"reason", "ops not a list"}});
    json working = s.doc;
    if (s.is_assembly()) bind_assembly_reference_frames(working);
    json id_map = json::object();
    json conversion_reports = json::array();
    json op_reports = json::array();
    IdGen gen(working);
    std::vector<FaceAppearanceChange> face_changes;
    std::unique_ptr<HistoryLiveGuard> history_guard;
    std::unordered_set<std::string> removed_history_tokens;
    bool only_history_ops = !ops.empty();
    bool history_or_readonly = true;
    bool saw_history_op = false;
    auto is_delete = [](const json& op) {
        return op.is_object() && op.value("op", std::string()) == "delete_feature";
    };
    struct ApplyContext {
        Session* previous;
        explicit ApplyContext(Session& session) : previous(apply_session) { apply_session = &session; }
        ~ApplyContext() { apply_session = previous; }
    } apply_context(s);
    // An interactive sketch session rebuilds the history only up to its sketch, so an edit
    // costs the sketch rather than every feature after it; doc_sketch_exit rebuilds the rest.
    // Convert sources and the associative-reference refresh read the same rolled-back view.
    const std::string stop = preview_through.empty()
        ? interactive_sketch_stop(s, sketch_session, &ops) : preview_stop(s, preview_through, ops);
    struct StopScope {
        const std::string* previous;
        explicit StopScope(const std::string& stop_fid) : previous(apply_interactive_stop) {
            apply_interactive_stop = stop_fid.empty() ? nullptr : &stop_fid;
        }
        ~StopScope() { apply_interactive_stop = previous; }
    } stop_scope(stop);
    for (std::size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].is_object() && ops[i].value("op", std::string()) == "simplify_history") {
            saw_history_op = true;
            if (s.is_assembly())
                throw OpError("invalid_op", "simplify_history requires a part document");
            history_apply_cleanup(s, working, ops[i], id_map, history_guard, removed_history_tokens);
            continue;
        }
        only_history_ops = false;
        if (!ops[i].is_object() || ops[i].value("op", std::string()) != "copy_feature")
            history_or_readonly = false;
        if (!s.is_assembly() && is_delete(ops[i])) {
            // A run of delete_feature ops removes one SET of features: delete each feature
            // before the features it references (reverse tree order), so a batch naming a
            // sketch and its extrude in either order succeeds instead of refusing the
            // sketch as "referenced by" an extrude the same batch deletes (c259).
            std::size_t end = i;
            while (end < ops.size() && is_delete(ops[end])) ++end;
            const json& feats = working["features"];
            auto tree_pos = [&](std::size_t k) {
                const std::string id = ops[k].value("id", std::string());
                for (std::size_t p = 0; p < feats.size(); ++p)
                    if (feats[p].value("id", std::string()) == id) return static_cast<long>(p);
                return -1L;
            };
            std::vector<std::pair<long, std::size_t>> order;
            for (std::size_t k = i; k < end; ++k) order.emplace_back(tree_pos(k), k);
            std::stable_sort(order.begin(), order.end(),
                             [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [pos, k] : order)
                apply_one(working, ops[k], k, gen, id_map, nullptr, nullptr, reject_unknown);
            i = end - 1;
            continue;
        }
        if (s.is_assembly()) assembly_ops[i] = assembly_transform_op(working, ops[i], id_map);
        if (ops[i].is_object() && ops[i].value("op", std::string()) == "set_appearance" &&
            ops[i].contains("faces"))
            face_changes.push_back(parse_face_appearance_change(working, ops[i]));
        else
            apply_one(working, ops[i], i, gen, id_map, &conversion_reports, &op_reports, reject_unknown);
    }
    // A no-op cleanup must not refresh the tree, dirty it, advance the revision,
    // or add an undo entry. Other operations retain their existing semantics.
    if (saw_history_op && history_or_readonly && removed_history_tokens.empty()) {
        history_guard.reset();
        return ops_response(s, ensure_compiled(s), id_map, with_tess);
    }
    // Copy validates its own operands in apply_one. Unrelated invalid history must
    // not prevent a read-only bundle or alter the document's revision and undo state.
    if (is_readonly_batch(ops)) {
        if (s.is_assembly()) {
            // The public entry point already refreshes live assemblies. Scratch
            // callers may still need hydration, but never force a second solve
            // that could rewrite authored poses during a read-only operation.
            ensure_assembly_current(s);
            return ops_response_assembly(s, id_map, with_tess);
        }
        return ops_response(s, ensure_compiled(s), id_map, with_tess);
    }
    // File references are authored state: reject them before committing the candidate,
    // not merely as failed component/feature statuses after the revision has changed.
    if (native_policy::rooted()) {
        try {
            const std::string base = component_source_base(s);
            if (working.contains("components") && working["components"].is_array())
                for (const auto& component : working["components"])
                    if (component.contains("source") && component["source"].is_object() &&
                        component["source"].contains("path"))
                        native_policy::resolve_reference(
                            component["source"]["path"].get<std::string>(), base);
            if (working.contains("features") && working["features"].is_array())
                for (const auto& feature : working["features"]) {
                    if (feature.value("type", std::string()) != "import") continue;
                    const auto& params = feature.contains("params") ? feature["params"] : feature;
                    if (params.contains("source_path"))
                        native_policy::resolve_reference(params["source_path"].get<std::string>());
                }
        } catch (const std::exception& e) {
            throw OpError("invalid_op", std::string("native reference refused: ") + e.what(),
                          {{"reason", "unsafe native reference"}});
        }
    }

    // Auto-coincident: on a sketch-mutating batch, pin touching endpoints (within
    // tolerance) as coincident BEFORE validation/compile, so touching-corner profiles
    // are already closed when the model sees them. Config-gated (default ON), best-effort
    // — it only ADDS safe (non-conflicting) coincident constraints; a failure is silent.
    // The proximity scan is scoped to entities this batch touched.
    {
        std::vector<std::string> sk_fids = touched_sketch_fids(ops, id_map);
        if (!sk_fids.empty()) {
            // Reseed IdGen from `working` (not from the original doc) so that authored
            // entity/constraint ids embedded inside add_feature ops are visible to gen.
            // Without this, gen starts at its pre-op maximum and mints ids that collide
            // with authored ids in the newly-inserted feature params.
            gen.scan(working);
            maybe_auto_constrain(working, sk_fids, gen, touched_entity_ids(ops, id_map));
        }
    }
    // Record the batch's own feature edits before external-ref refresh alters
    // downstream caches. An auto rollback may never hide an authored feature.
    std::unordered_set<std::string> authored_features;
    std::unordered_map<std::string, const json*> original_features;
    bool rollback_policy_ops = true;
    bool moved_bar = false;
    if (!s.is_assembly() && s.doc.contains("features") && s.doc["features"].is_array() &&
        working.contains("features") && working["features"].is_array()) {
        for (const auto& feature : s.doc["features"])
            if (feature.is_object())
                original_features.emplace(feature.value("id", std::string()), &feature);
        for (const auto& feature : working["features"]) {
            if (!feature.is_object()) continue;
            const std::string id = feature.value("id", std::string());
            const auto old = original_features.find(id);
            if (old == original_features.end() || *old->second != feature)
                authored_features.insert(id);
        }
        for (const auto& op : ops) {
            if (!op.is_object()) { rollback_policy_ops = false; continue; }
            const std::string kind = op.value("op", std::string());
            if (kind == "set_rollback") moved_bar = true;
            else if (kind == "edit_feature" || kind == "set_suppressed" ||
                     kind == "reorder_feature") {
                json target = op.value("id", json());
                resolve_placeholders_deep(target, id_map);
                if (target.is_string()) authored_features.insert(target.get<std::string>());
                else rollback_policy_ops = false;
            } else if (kind != "add_feature" && kind != "paste_feature" &&
                       kind != "paste_feature_as_derived" && kind != "rename" &&
                       kind != "set_folder" && kind != "copy_feature" &&
                       kind.rfind("sketch_", 0) != 0) {
                // Global and destructive operations lack a single history position.
                rollback_policy_ops = false;
            }
        }
        for (const auto& id : touched_sketch_fids(ops, id_map)) authored_features.insert(id);
    } else {
        rollback_policy_ops = false;
    }

    // Associative Convert Entities — after the batch mutated the tree (an upstream
    // dim edit, a feature delete, a new boss...), re-resolve + re-project every sketch's
    // external_refs against the post-batch model so converted geometry follows its source.
    // Never blocks the edit: a total failure here leaves the last-good projected entities
    // in place (per-ref failures are already absorbed inside as stale marks). Skipped for
    // read-only batches and cleanup-only batches. Cleanup has proven that removed
    // IDs are unreferenced and must not rewrite unrelated projection snapshots.
    if (!is_readonly_batch(ops) && !only_history_ops) {
        // Thread the session's incremental-rebuild cache through the refresh compiles:
        // `working` is THIS doc's tree (s.doc + this batch), and the cache is
        // content-addressed, so the unchanged feature prefix restores from checkpoints
        // instead of recompiling the whole tree on every external-ref-bearing batch.
        CompileCache* cache = inc_rebuild_enabled() ? s.compile_cache.get() : nullptr;
        try {
            refresh_sketch_external_refs(working, cache, s.display_quality,
                                         &s.external_projection_cache, stop);
        } catch (...) { /* keep last-good projections */ }
        try {
            refresh_sketch3d_external_refs(working, cache, s.display_quality);
        } catch (...) { /* keep last-good ground points */ }
    }

    require_savable_geometry(geometry_text_bytes(working));
    std::vector<std::string> errs = validate_document(working, reject_unknown);
    if (!errs.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < errs.size() && i < 5; ++i) {
            if (i) joined += "; ";
            joined += errs[i];
        }
        throw OpError("invalid_op", "resulting document failed validation: " + joined,
                      {{"index", -1}, {"reason", errs.front()}, {"all_errors", errs}});
    }

    // Resolve against final geometry, then apply finish changes in request order.
    // Record ids are opaque: distinct exact fingerprints may share a short SID.
    // query_geometry spells some faces differently (a cone carries no radius there, and so has
    // another sid). Both spellings are persisted, so neither can change: accept both here.
    struct FaceTargets {
        TopoDS_Shape shape;
        FaceSidInventory inventory;
        json queried;  // query_geometry's selectors, face id i + 1 at index i; made when needed
    };
    std::map<std::string, FaceTargets> face_targets;
    // The faces `face` names, as the selectors a finish is stored under.
    auto stored_selectors = [](FaceTargets& target, const json& face) {
        const auto sid = appearance_face_sid(face);
        std::vector<json> found;
        const auto bucket = target.inventory.find(sid);
        if (bucket != target.inventory.end())
            for (const auto& [face_id, selector] : bucket->second)
                if (!face.is_object() || selector == face) found.push_back(selector);
        if (!found.empty()) return found;
        if (target.queried.is_null())
            target.queried = resolve_geom_query(target.shape, {{"of", "face"}}).selectors;
        for (size_t i = 0; i < target.queried.size(); ++i) {
            const json& queried = target.queried[i];
            if (queried.at("sid") != sid) continue;
            if (face.is_object() && !std::all_of(face.items().begin(), face.items().end(),
                    [&](const auto& field) { return queried.value(field.key(), json()) == field.value(); }))
                continue;
            for (const auto& [stored_sid, candidates] : target.inventory)
                for (const auto& [face_id, selector] : candidates)
                    if (face_id == i + 1) found.push_back(selector);
        }
        return found;
    };
    auto names_record = [](const json& face, const std::string& record_id, const json& record) {
        const auto selector = record.find("selector");
        const auto sid = appearance_face_sid(face);
        const bool same = selector != record.end() && selector->is_object() &&
            (face.is_object() ? *selector == face : selector->value("sid", std::string()) == sid);
        return same || (!face.is_object() && record_id == sid);
    };
    // Setting a finish needs the final geometry; clearing one only when no record has that name.
    auto needs_geometry = [&](const FaceAppearanceChange& change) {
        if (!change.appearance.is_null()) return true;
        if (!working.contains("face_appearances") ||
            !working["face_appearances"].contains(change.body)) return false;
        const auto& records = working["face_appearances"][change.body];
        return std::any_of(change.faces.begin(), change.faces.end(), [&](const json& face) {
            for (auto it = records.begin(); it != records.end(); ++it)
                if (names_record(face, it.key(), it.value())) return false;
            return true;
        });
    };
    if (std::any_of(face_changes.begin(), face_changes.end(), needs_geometry)) {
        const auto candidate = compile_document(working, env_from_doc(working),
            inc_rebuild_enabled() ? s.compile_cache.get() : nullptr, s.display_quality);
        for (const auto& change : face_changes) {
            const bool setting = !change.appearance.is_null();
            if (!candidate.ok) {
                if (!setting) continue;
                throw OpError("invalid_op", "set_appearance: final part geometry did not compile");
            }
            if (face_targets.find(change.body) != face_targets.end()) continue;
            size_t ordinal = 0;
            try { ordinal = std::stoull(change.body.substr(1)); } catch (...) {}
            if (ordinal == 0 || ordinal > candidate.shapes.size()) {
                if (!setting) continue;
                throw OpError("invalid_op", "set_appearance: body '" + change.body + "' is not present");
            }
            const TopoDS_Shape& shape = candidate.shapes[ordinal - 1];
            face_targets.emplace(change.body, FaceTargets{shape, face_sid_inventory(shape), json()});
        }
    }
    for (const auto& change : face_changes) {
        for (const auto& face : change.faces) {
            const auto sid = appearance_face_sid(face);
            const bool exact = face.is_object();
            if (change.appearance.is_null()) {
                if (!working.contains("face_appearances") ||
                    !working["face_appearances"].contains(change.body)) continue;
                auto& records = working["face_appearances"][change.body];
                auto erase_named = [&](const json& name) {
                    bool erased = false;
                    for (auto it = records.begin(); it != records.end();)
                        if (names_record(name, it.key(), it.value())) { it = records.erase(it); erased = true; }
                        else ++it;
                    return erased;
                };
                const auto target = face_targets.find(change.body);
                if (!erase_named(face) && target != face_targets.end())
                    for (const auto& selector : stored_selectors(target->second, face)) erase_named(selector);
                if (records.empty()) working["face_appearances"].erase(change.body);
                if (working["face_appearances"].empty()) working.erase("face_appearances");
                continue;
            }
            const auto selected = stored_selectors(face_targets.at(change.body), face);
            if (selected.size() != 1)
                throw OpError("invalid_op", "set_appearance: face " + sid +
                    (selected.empty() ? " is unknown in " : " is ambiguous in ") + change.body,
                    {{"body", change.body}, {"sid", sid},
                     {"reason", selected.empty() ? (exact ? "unknown_face_fingerprint" : "unknown_face_sid")
                                                 : "ambiguous_face_sid"}});
            const auto stored_sid = selected[0].at("sid").get<std::string>();
            auto& records = working["face_appearances"][change.body];
            std::string record_id;
            for (auto it = records.begin(); it != records.end(); ++it)
                if (it.value().contains("selector") && it.value()["selector"] == selected[0]) {
                    record_id = it.key();
                    break;
                }
            if (record_id.empty()) {
                record_id = stored_sid;
                for (size_t suffix = 1; records.contains(record_id); ++suffix)
                    record_id = stored_sid + ":" + std::to_string(suffix);
            }
            records[record_id] = {{"selector", selected[0]}, {"appearance", change.appearance}};
        }
    }
    if (!removed_history_tokens.empty()) {
        const HistoryRefs remaining = history_references(working, removed_history_tokens);
        for (const auto& [token, count] : remaining)
            if (count)
                throw OpError("invalid_op", "simplify_history: a later operation references a removed feature",
                              {{"reason", "new_dependency"}, {"feature", token}});
    }

    const json pose_transport = transport_carried_poses(s, working, ops);
    // The batch is validated and will be applied: drop the warm-start entry of every
    // component whose pose this batch AUTHORS **and** owns (fixed, or bound by no
    // non-suppressed mate), so the rebuild below (either branch) seeds mate::solve_mates
    // from the authored transform instead of the last solve. `working` is the candidate
    // doc, so a `fixed` promotion or a mate added in this same batch is already visible.
    invalidate_warm_for_authored_poses(s, working, ops);

    // Compile against the candidate as the live document, but keep sole ownership of
    // the pre-edit tree for rollback and the eventual undo entry. History remains
    // untouched until the candidate compiles successfully, so a rejection needs no
    // speculative undo/redo vector copies or journal cleanup.
    std::unique_lock<std::mutex> history_registry_lock(g_registry_mtx, std::defer_lock);
    if (!removed_history_tokens.empty() && history_guard) {
        history_registry_lock.lock();
        if (!history_guard->registry_unchanged_locked() || history_registered_consumer_locked(s.doc_id))
            throw OpError("invalid_op", "simplify_history: external consumers changed during validation",
                          {{"reason", "external_consumers_changed"}});
    }
    json rollback_doc = std::move(s.doc);
    const long rollback_revision = s.revision;
    const bool rollback_dirty = s.dirty;

    s.doc = std::move(working);
    if (spent_ops) *spent_ops = nullptr;  // `input_ops`, which nothing below reads
    s.revision += 1;
    s.dirty = true;
    if (history_registry_lock.owns_lock()) history_registry_lock.unlock();
    // A rebuild that throws, instead of reporting a failed feature, must not leave the
    // candidate behind as the document.
    struct Unwind {
        Session& s;
        json& doc;
        const long revision;
        const bool dirty;
        bool armed = true;
        ~Unwind() {
            if (!armed) return;
            s.doc = std::move(doc);
            s.revision = revision;
            s.dirty = dirty;
        }
    } unwind{s, rollback_doc, rollback_revision, rollback_dirty};
    if (s.is_assembly()) {
        rebuild_assembly(s);
        unwind.armed = false;
        if (!coalesce) push_undo_document(s, rollback_doc);
        json response = ops_response_assembly(s, id_map, with_tess);
        response["pose_transport"] = pose_transport;
        return response;
    }
    bool rolled_back_view = !stop.empty();
    CompileResult r = rolled_back_view ? compile_through(s, stop) : compile_session(s);
    // An edit behind an existing bar must not silently persist an invalid
    // authored feature. Probe the full candidate, while keeping the bar in
    // place, and reject only if one of this batch's features fails there.
    bool authored_hidden = false;
    for (const auto& status : r.statuses)
        if (status.rolled_back && authored_features.count(status.id)) authored_hidden = true;
    if (r.ok && authored_hidden) {
        try {
            json full_history = s.doc;
            full_history.erase("rollback_after");
            CompileResult probe = compile_document(
                full_history, env_from_doc(full_history),
                inc_rebuild_enabled() ? s.compile_cache.get() : nullptr, s.display_quality);
            for (const auto& status : probe.statuses)
                if (authored_features.count(status.id) && (!status.ok || status.rolled_back)) {
                    r = std::move(probe);
                    rolled_back_view = false;
                    break;
                }
        } catch (const std::exception& e) {
            r.ok = false;
            for (auto& status : r.statuses)
                if (status.rolled_back && authored_features.count(status.id)) {
                    status.ok = false;
                    status.error = std::string("could not validate rolled-back feature: ") + e.what();
                    break;
                }
        }
    }
    json auto_rollback;
    if (!r.ok && rollback_policy_ops && !s.doc["features"].empty()) {
        const auto& features = s.doc["features"];
        std::size_t first_failure = features.size();
        for (std::size_t i = 0; i < r.statuses.size() && i < features.size(); ++i) {
            if (!r.statuses[i].ok) { first_failure = i; break; }
        }
        bool eligible = first_failure < features.size() &&
            original_features.count(features[first_failure].value("id", std::string())) &&
            (!authored_features.empty() || moved_bar);
        // A damaged document may be repaired incrementally. Accept a partial
        // repair only if at least one previously failing feature now builds
        // and no previously built (or unverified) feature newly fails.
        bool partial_repair = false;
        if (eligible) {
            std::optional<CompileResult> recomputed;
            const CompileResult* baseline = nullptr;
            if (s.compiled && s.compiled_rev == rollback_revision && s.cache_trust != "unverified")
                baseline = s.compiled.get();
            else {
                try {
                    recomputed.emplace(compile_document(
                        rollback_doc, env_from_doc(rollback_doc),
                        inc_rebuild_enabled() ? s.compile_cache.get() : nullptr, s.display_quality));
                    baseline = &*recomputed;
                } catch (...) {}
            }
            // If a repair is behind an earlier failure, the saved prefix does
            // not say whether it was broken before. Compare the old full tree
            // only in that case; otherwise ordinary edits use the cached prefix.
            bool authored_past_failure = false;
            for (std::size_t i = first_failure; i < features.size(); ++i)
                if (authored_features.count(features[i].value("id", std::string())))
                    authored_past_failure = true;
            if (baseline && baseline->ok && authored_past_failure &&
                rollback_doc.contains("rollback_after") && rollback_doc["rollback_after"].is_string()) {
                try {
                    json full_history = rollback_doc;
                    full_history.erase("rollback_after");
                    recomputed.emplace(compile_document(
                        full_history, env_from_doc(full_history),
                        inc_rebuild_enabled() ? s.compile_cache.get() : nullptr, s.display_quality));
                    baseline = &*recomputed;
                } catch (...) { baseline = nullptr; }
            }
            if (!baseline) eligible = false;
            else if (!baseline->ok) {
                std::unordered_map<std::string, const FeatureStatus*> previous;
                for (const auto& status : baseline->statuses) previous[status.id] = &status;
                bool repaired = false, new_failure = false;
                for (const auto& status : r.statuses) {
                    if (status.rolled_back) continue;
                    const auto old = previous.find(status.id);
                    if (!status.ok) {
                        if (old == previous.end() || old->second->ok || old->second->rolled_back)
                            new_failure = true;
                    } else if (old != previous.end() && !old->second->ok &&
                               !old->second->rolled_back) {
                        repaired = true;
                    }
                }
                partial_repair = repaired && !new_failure;
                eligible = partial_repair;
            }
        }
        // Every added/edited/reordered feature must actually have built. For a
        // newly broken history it must also precede the failure, so the working
        // prefix includes the edit. Partial repairs may fix a later independent
        // feature, which stays authored but unbuilt behind the earlier failure.
        for (std::size_t i = 0; eligible && i < features.size(); ++i) {
            const std::string id = features[i].value("id", std::string());
            if (authored_features.count(id) &&
                (i >= r.statuses.size() || !r.statuses[i].ok || r.statuses[i].rolled_back ||
                 (!partial_repair && i >= first_failure)))
                eligible = false;
        }
        // Rolling forward alone may retry an already-hidden feature, but must
        // not paper over a failure in the previously compiled prefix.
        if (eligible && authored_features.empty()) {
            eligible = false;
            if (rollback_doc.contains("rollback_after") && rollback_doc["rollback_after"].is_string()) {
                const std::string previous = rollback_doc["rollback_after"].get<std::string>();
                if (previous == "start") eligible = true;
                for (std::size_t i = 0; i < first_failure; ++i)
                    if (features[i].value("id", std::string()) == previous) eligible = true;
            }
        }
        if (eligible) {
            json broken = json::array();
            for (std::size_t i = first_failure; i < r.statuses.size() && i < features.size(); ++i) {
                const auto& status = r.statuses[i];
                if (!status.ok)
                    broken.push_back({{"id", status.id}, {"name", features[i].value("name", std::string())},
                                      {"type", status.type}, {"error", status.error}});
            }
            const std::string after = first_failure == 0 ? "start"
                : features[first_failure - 1].value("id", std::string());
            const json previous_bar = s.doc.value("rollback_after", json());
            // External-ref refresh can update later features. Preserve the
            // untouched suffix while retaining any explicitly repaired feature.
            for (std::size_t i = first_failure; i < features.size(); ++i) {
                const std::string id = s.doc["features"][i].value("id", std::string());
                const auto old = original_features.find(id);
                if (old != original_features.end() && !authored_features.count(id))
                    s.doc["features"][i] = *old->second;
            }
            s.doc["rollback_after"] = after;
            CompileResult failed = std::move(r);
            r = compile_session(s);
            rolled_back_view = false;
            if (r.ok) {
                auto_rollback = rollback_suffix(s.doc);
                auto_rollback["broken"] = std::move(broken);
            } else {
                if (previous_bar.is_null()) s.doc.erase("rollback_after");
                else s.doc["rollback_after"] = previous_bar;
                r = std::move(failed);
            }
        }
    }
    if (!r.ok) {
        // Name the CAUSE: a failure in a feature this batch did not touch was broken by an
        // earlier feature it did (HERC rover: editing fillet f9 was rejected with only
        // "f10 shell: ..."). Prefix each such error with the batch's upstream changes and
        // record the pairs in `rejected_cause`.
        json rejected_cause = json::array();
        if (!authored_features.empty()) {
            // A feature that already failed before this batch was not broken by it.
            std::unordered_set<std::string> failed_before;
            if (s.compiled && s.compiled_rev == rollback_revision)
                for (const auto& status : s.compiled->statuses)
                    if (!status.ok && !status.rolled_back) failed_before.insert(status.id);
            std::vector<std::string> upstream;
            for (auto& status : r.statuses) {
                if (authored_features.count(status.id)) {
                    upstream.push_back(status.id + " (" + status.type + ")");
                    continue;
                }
                if (status.ok || status.rolled_back || upstream.empty() ||
                    failed_before.count(status.id))
                    continue;
                std::string causes;
                const std::size_t from = upstream.size() > 3 ? upstream.size() - 3 : 0;
                for (std::size_t k = from; k < upstream.size(); ++k)
                    causes += (causes.empty() ? "" : ", ") + upstream[k];
                rejected_cause.push_back({{"broken", status.id}, {"type", status.type},
                                          {"changed_upstream", causes}});
                status.error = "broken by this batch's change to " + causes + ": " + status.error;
            }
        }
        // `r` retains the rejected tree's feature failures for the in-band response;
        // restore the live document by move and leave both history stacks untouched.
        json rejected_tree = std::move(s.doc);
        unwind.armed = false;
        s.doc = std::move(rollback_doc);
        s.revision = rollback_revision;
        s.dirty = rollback_dirty;
        history_guard.reset();
        // Diagnostics describe the rejected candidate; display data must describe
        // the restored document. Never overwrite its revision key with rejected AICM.
        // A session that was showing its rolled-back view keeps showing it, not a rebuild.
        const bool showing_view = s.sketch_prefix && s.sketch_prefix_rev == s.revision &&
                                  !(s.compiled && s.compiled_rev == s.revision);
        json response = ops_response(s, r, json::object(), with_tess,
                                     showing_view ? s.sketch_prefix.get() : &ensure_compiled(s),
                                     with_exact && !showing_view, with_tree);
        response["rejected_tree"] = reply_tree(rejected_tree);
        if (!rejected_cause.empty()) response["rejected_cause"] = std::move(rejected_cause);
        return response;
    }
    unwind.armed = false;
    if (!coalesce || !removed_history_tokens.empty()) push_undo_document(s, rollback_doc);
    history_guard.reset();
    json response = rolled_back_view
        ? respond_through(s, std::move(r), stop, id_map, with_tess)
        : warm_and_respond(s, std::move(r), id_map, with_tess, /*restoring_cache=*/false, with_exact,
                           with_tree);
    if (!auto_rollback.is_null()) report_auto_rollback(response, std::move(auto_rollback));
    if (!conversion_reports.empty()) response["scad_conversions"] = std::move(conversion_reports);
    if (!op_reports.empty()) response["op_reports"] = std::move(op_reports);
    return response;
}

// Create + register a blank part session. Inserts under the registry lock, then
// acquires the new session on the current DocLock so the caller can use the ref.
Session& new_part_session_locked(const std::string& name) {
    auto s = std::make_shared<Session>();
    s->doc_id = new_doc_id(json{{"name", name}});
    s->doc = blank_part(s->doc_id, name);
    s->history_private_origin = true;
    s->revision = 0;
    const std::string id = s->doc_id;
    s->refresh_summary();  // initialize before the session becomes visible
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        s->owns_journal = true;
        g_sessions[id] = s;
    }
    // Lock the brand-new session on this thread's DocLock (no contention possible).
    if (t_current_doc_lock) return t_current_doc_lock->acquire(id);
    // Fallback (should not happen — public APIs always construct DocLock first).
    s->mtx.lock();
    return *s;
}

}  // namespace session_detail

// A file named in an edit is the user's choice, not one a document made.
static void allow_op_shares(const json& ops) {
    const auto allow = [](const json& holder, const char* key) {
        if (holder.is_object() && holder.contains(key) && holder[key].is_string())
            chudware::util::allowNetworkShareOf(holder[key].get_ref<const std::string&>());
    };
    if (!ops.is_array()) return;
    for (const json& op : ops) {
        if (!op.is_object()) continue;
        if (op.contains("source")) allow(op["source"], "path");
        const json& feature = op.contains("feature") ? op["feature"] : op;
        if (feature.is_object() && feature.contains("params")) allow(feature["params"], "source_path");
    }
}

json doc_apply_ops(const std::string& doc_id, long base_revision, const json& ops, bool coalesce,
                   bool with_tess, bool reject_unknown, std::uint64_t sketch_session,
                   bool with_exact, const std::string& preview_through) {
    allow_op_shares(ops);
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly()) ensure_assembly_current(s);
    return apply_ops_locked(s, base_revision, ops, coalesce, with_tess, reject_unknown,
                            sketch_session, with_exact, preview_through);
}

json doc_eval_model_history(const std::string& doc_id, const json& params) {
    if (!params.is_object())
        throw OpError("invalid_op", "eval_model_history: params must be an object");
    DocLock lk;
    Session& s = require_session(doc_id);
    std::unique_ptr<HistoryLiveGuard> guard;
    return history_preview(s, s.doc, guard).report;
}

void doc_reply_geometry_text(bool keep) { t_reply_geometry_text = keep; }

static std::atomic<std::size_t> g_geometry_text_limit{kMaxGeometryTextBytes};

std::size_t set_geometry_text_limit(std::size_t bytes) { return g_geometry_text_limit.exchange(bytes); }

void session_detail::require_savable_geometry(std::size_t bytes) {
    const std::size_t limit = g_geometry_text_limit;
    if (bytes <= limit) return;
    const auto mb = [](std::size_t size) { return std::to_string(size / 1000000) + " MB"; };
    throw OpError("geometry_too_large",
                  "The imported geometry of this part would take " + mb(bytes) +
                      " in its file, which holds at most " + mb(limit) +
                      ", so the part could not be saved. Import a simpler version or fewer bodies, or "
                      "split the geometry over several parts of an assembly.",
                  {{"reason", "file_size"}, {"bytes", bytes}, {"limit", limit}});
}

void doc_mark_history_published(const std::string& doc_id) {
    // Pin before taking the document lock, just as other registry readers do.
    // A close between the pin and the lock leaves no live private source.
    const auto session = pin_session(doc_id);
    if (!session) return;
    std::lock_guard<std::mutex> doc(session->mtx);
    if (session->doc.is_object() && session->doc.contains("schema") &&
        session->doc["schema"] == "aicad.part/1")
        session->history_private_origin = false;
}

static json dry_run_scratch(Session& scratch, const json& ops) {
    const long source_revision = scratch.revision;
    scratch.report_only = true;
    try {
        // Structural failures throw. Part compile rejections return an explicit
        // rejected_tree; an accepted read-only operation can instead carry failed
        // statuses from the existing history. Assemblies still report candidate
        // failures through their status rows rather than rejected_tree.
        json resp = apply_ops_locked(scratch, -1, ops, /*coalesce=*/true,
                                     /*with_tess=*/false, /*reject_unknown=*/true);
        json result = {{"ok", true}, {"source_revision", source_revision},
                       {"rebuild", resp.at("rebuild")}};
        if (resp.contains("auto_rollback")) {
            result["auto_rollback"] = resp["auto_rollback"];
            result["warning"] = resp["warning"];
        }
        const bool rejected = resp.contains("rejected_tree") && !resp["rejected_tree"].is_null();
        const bool inspect_failures = rejected || (scratch.is_assembly() && !is_readonly_batch(ops));
        std::vector<std::string> feat_errs;
        if (inspect_failures && resp.contains("rebuild") && resp["rebuild"].is_object() &&
            resp["rebuild"].contains("feature_status") &&
            resp["rebuild"]["feature_status"].is_array())
            for (const json& st : resp["rebuild"]["feature_status"])
                if (st.is_object() && !st.value("ok", true)) {
                    std::string emsg = st.contains("error") && st["error"].is_string()
                                           ? st["error"].get<std::string>()
                                           : std::string("feature compile failed");
                    feat_errs.push_back(st.value("id", std::string()) + ": " + emsg);
                }
        if (rejected || !feat_errs.empty()) {
            std::string joined;
            for (std::size_t i = 0; i < feat_errs.size() && i < 5; ++i) {
                if (i) joined += "; ";
                joined += feat_errs[i];
            }
            result["ok"] = false;
            result["error"] = joined.empty() ? "op batch rejected" : "op batch rejected: " + joined;
        }
        return result;
    } catch (const OpError& e) {
        // Compose the error string the SAME way ops_emit.dry_run does:
        //   reason = env["message"]; if detail.all_errors: reason + " | " + "; ".join(all_errors[:5])
        std::string reason = e.what();
        if (e.detail.is_object() && e.detail.contains("all_errors") &&
            e.detail["all_errors"].is_array() && !e.detail["all_errors"].empty()) {
            std::string joined;
            const json& all = e.detail["all_errors"];
            for (std::size_t i = 0; i < all.size() && i < 5; ++i) {
                if (i) joined += "; ";
                joined += all[i].get<std::string>();
            }
            reason = reason + " | " + joined;
        }
        return json{{"ok", false}, {"error", reason}};
    } catch (const std::exception& e) {
        // Python's generic branch: f"{type(e).__name__}: {e}". The C++ exception type
        // name is mangled/platform-specific, so we emit the message (the OpError path
        // above is the one the agent gate exercises; this is a defensive fallback).
        return json{{"ok", false}, {"error", std::string(e.what())}};
    }
}

// One dry run in a forked child, which alone changes `scratch`.
static json isolated_dry_run(Session& scratch, const json& ops, int budget_ms,
                             std::chrono::steady_clock::time_point deadline) {
    const long source_revision = scratch.revision;
    auto isolated = util::isolate_task([&] {
        return dry_run_scratch(scratch, ops).dump();
    }, deadline);
    if (isolated.status == util::IsolatedTaskStatus::completed) {
        json result = json::parse(isolated.payload, nullptr, false);
        if (result.is_object()) return result;
    }
    const bool timed_out = isolated.status == util::IsolatedTaskStatus::timed_out;
    const bool unavailable = isolated.status == util::IsolatedTaskStatus::unavailable;
    return json{{"ok", false}, {"source_revision", source_revision},
                {"skipped", timed_out ? "budget_exceeded" :
                            unavailable ? "isolation_unavailable" : "isolation_failed"},
                {"timed_out", timed_out}, {"still_running", false}, {"budget_ms", budget_ms},
                {"error", timed_out ? "native preflight rebuild budget exceeded; child terminated and reaped" :
                          unavailable ? "bounded native preflight isolation unavailable on this platform or failed to start" :
                                        "isolated native preflight failed without geometry diagnostics"}};
}

json doc_dry_run_ops(const std::string& doc_id, const json& ops, int budget_ms) {
    if (budget_ms < 0) throw OpError("invalid_op", "budget_ms must be non-negative");
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(budget_ms);
    // Unregistered scratch state: no journal, mesh publication, or dependency
    // notifications. Capture the frozen prefix while holding the source lock,
    // then release it BEFORE forking. No child ever acquires a live session.
    Session scratch;
    {
        DocLock lk;
        seed_cached_scratch(scratch, require_session(doc_id));
        // Existing modeler/fixer validation keeps its complete in-process behavior.
        if (budget_ms == 0) return dry_run_scratch(scratch, ops);
    }
    return isolated_dry_run(scratch, ops, budget_ms, deadline);
}

json doc_dry_run_batches(const std::string& doc_id, const json& batches, int budget_ms) {
    if (!batches.is_array()) throw OpError("invalid_op", "batches must be a list of op lists");
    if (budget_ms <= 0) throw OpError("invalid_op", "batches need a positive budget_ms");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
    Session scratch;
    {
        DocLock lk;
        seed_cached_scratch(scratch, require_session(doc_id));
    }
    // Each child builds on one core and is waited for by the thread that forked it. These
    // threads do nothing else, so a child never inherits a kernel lock from one of them.
    std::vector<json> results(batches.size());
    std::atomic<std::size_t> next{0};
    const auto work = [&] {
        for (std::size_t i; (i = next++) < results.size();)
            results[i] = isolated_dry_run(scratch, batches[i], budget_ms, deadline);
    };
    std::vector<std::future<void>> threads;
    const std::size_t cores = std::max(1u, std::thread::hardware_concurrency());
    for (std::size_t i = 0; i < std::min({results.size(), cores, std::size_t{8}}); ++i)
        threads.push_back(std::async(std::launch::async, work));
    for (std::future<void>& thread : threads) thread.get();
    return {{"ok", true}, {"source_revision", scratch.revision}, {"results", std::move(results)}};
}

bool session_detail::is_mesh_ref_member(const std::string& name) {
    constexpr const char* prefix = "mesh_references/";
    constexpr std::size_t prefix_size = 16;
    return name.size() == prefix_size + 64 + 4 && name.rfind(prefix, 0) == 0 &&
           name.compare(name.size()-4, 4, ".bin") == 0 &&
           std::all_of(name.begin()+prefix_size, name.begin()+prefix_size+64, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

// Payloads needed by undo/redo or a PM checkpoint must survive removal and
// save. When history is trimmed, reclaim only members proven unreachable.

void session_detail::prune_mesh_ref_payloads(Session& s) {
    const auto first = s.extra_entries.lower_bound("mesh_references/");
    if (first == s.extra_entries.end() || first->first.rfind("mesh_references/", 0) != 0) return;
    std::set<std::string> keep;
    auto collect = [&](const json& document) {
        if (!document.is_object() || !document.contains("mesh_references")) return true;
        const auto& refs = document["mesh_references"];
        if (!refs.is_array()) return false;
        for (const auto& ref : refs) {
            if (!ref.is_object() || !ref.contains("sha256") || !ref["sha256"].is_string()) return false;
            keep.insert("mesh_references/" + ref["sha256"].get<std::string>() + ".bin");
        }
        return true;
    };
    if (!collect(s.doc)) return;
    auto collect_snapshot = [&](const std::string& text) {
        if (text.find("\"mesh_references\"") == std::string::npos) return true;
        const json doc = json::parse(text, nullptr, false);
        return !doc.is_discarded() && collect(doc);
    };
    try {
        for (const auto& stack : {&s.undo_stack, &s.redo_stack})
            for (const auto& entry : *stack)
                if (!collect_snapshot(materialize_history_entry(entry))) return;
    } catch (const OpError&) {
        return;  // An unreadable spill might still reference any payload.
    }
    for (const auto& entry : s.checkpoints)
        if (!collect_snapshot(entry.second.text())) return;
    for (auto it = s.extra_entries.begin(); it != s.extra_entries.end();) {
        const std::string& name = it->first;
        if (is_mesh_ref_member(name) && !keep.count(name)) {
            if (name == "mesh_references/" + s.mesh_ref_cached_sha + ".bin") {
                s.mesh_ref_cached.reset();
                s.mesh_ref_cached_sha.clear();
            }
            it = s.extra_entries.erase(it);
        } else ++it;
    }
}

// Reference-only undo/redo keeps the exact compiled result warm. Compare every
// other root member rather than copying the potentially large feature tree.
static bool mesh_ref_only_change(const json& before, const json& after) {
    if (!before.is_object() || !after.is_object()) return false;
    const auto count = [](const json& doc) {
        return doc.size() - (doc.contains("mesh_references") ? 1u : 0u);
    };
    if (count(before) != count(after)) return false;
    for (auto it = before.begin(); it != before.end(); ++it) {
        if (it.key() == "mesh_references") continue;
        auto other = after.find(it.key());
        if (other == after.end() || *other != it.value()) return false;
    }
    return before.value("mesh_references", json::array()) !=
           after.value("mesh_references", json::array());
}

json doc_undo(const std::string& doc_id, std::uint64_t sketch_session) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.undo_stack.empty())
        throw OpError("invalid_op", "nothing to undo", {{"reason", "empty undo stack"}});
    // Materialize and parse before changing either stack.
    std::string snap = materialize_history_entry(s.undo_stack.back());
    json restored;
    try {
        restored = json::parse(snap);
        std::string().swap(snap);  // as large as the document
        if (!restored.is_object() || restored.value("schema", std::string()) !=
                                         s.doc.value("schema", std::string()))
            throw std::runtime_error("invalid document");
    } catch (const std::exception& e) {
        throw OpError("io_error", std::string("invalid undo history entry: ") + e.what());
    }
    append_history(s, s.redo_stack, document_json(s.doc));
    s.undo_stack.pop_back();
    const bool reference_only = !s.is_assembly() && mesh_ref_only_change(s.doc, restored);
    const bool warm = s.compiled && s.compiled_rev == s.revision;
    s.doc = std::move(restored);
    s.revision += 1;  // undo bumps the revision forward (Python contract)
    s.dirty = true;
    // C50: drop warm sketch state so the next solve COLD-solves the restored seeds
    // (session.py: active_sketch.solve_state = None on undo/redo).
    if (s.active_sketch) s.active_sketch->solve_state.reset();
    if (reference_only) {
        s.mesh_ref_only_revision = s.revision;
        if (warm) {
            s.compiled_rev = s.revision;
            return ops_response(s, *s.compiled, json::object(), /*with_tess=*/true);
        }
        return json{{"doc_id", s.doc_id}, {"revision", s.revision}, {"tree", reply_tree(s.doc)}};
    }
    if (s.is_assembly()) {
        s.asm_warm.clear();  // re-seed mate solve from the restored doc transforms
        rebuild_assembly(s);
        return ops_response_assembly(s, json::object());
    }
    return compile_and_respond(s, interactive_sketch_stop(s, sketch_session, nullptr));
}

json doc_redo(const std::string& doc_id, std::uint64_t sketch_session) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.redo_stack.empty())
        throw OpError("invalid_op", "nothing to redo", {{"reason", "empty redo stack"}});
    std::string snap = materialize_history_entry(s.redo_stack.back());
    json restored;
    try {
        restored = json::parse(snap);
        std::string().swap(snap);  // as large as the document
        if (!restored.is_object() || restored.value("schema", std::string()) !=
                                         s.doc.value("schema", std::string()))
            throw std::runtime_error("invalid document");
    } catch (const std::exception& e) {
        throw OpError("io_error", std::string("invalid redo history entry: ") + e.what());
    }
    append_history(s, s.undo_stack, document_json(s.doc));
    s.redo_stack.pop_back();
    const bool reference_only = !s.is_assembly() && mesh_ref_only_change(s.doc, restored);
    const bool warm = s.compiled && s.compiled_rev == s.revision;
    s.doc = std::move(restored);
    s.revision += 1;
    s.dirty = true;
    if (s.active_sketch) s.active_sketch->solve_state.reset();  // C50 (see doc_undo)
    if (reference_only) {
        s.mesh_ref_only_revision = s.revision;
        if (warm) {
            s.compiled_rev = s.revision;
            return ops_response(s, *s.compiled, json::object(), /*with_tess=*/true);
        }
        return json{{"doc_id", s.doc_id}, {"revision", s.revision}, {"tree", reply_tree(s.doc)}};
    }
    if (s.is_assembly()) {
        s.asm_warm.clear();  // re-seed mate solve from the restored doc transforms
        rebuild_assembly(s);
        return ops_response_assembly(s, json::object());
    }
    return compile_and_respond(s, interactive_sketch_stop(s, sketch_session, nullptr));
}

json doc_clear_history(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    s.undo_stack.clear();
    s.redo_stack.clear();
    wipe_undo_journal(doc_id);
    prune_mesh_ref_payloads(s);
    // No revision bump — save baseline, not an edit.
    return json{{"ok", true}, {"doc_id", doc_id}};
}

static void write_back_clean_rebuild(Session& s, json& response) {
    if (s.path.empty() || s.dirty || !s.file_stamp.valid || s.source_doc_hash.empty() ||
        s.cache_trust != "verified" || stepplus_doc_hash(s.doc) != s.source_doc_hash) return;
    try {
        response["cache"]["writeback"] = write_back_build_state(
            s, s.path, s.file_stamp, s.source_doc_hash, "rebuild", 1);
    } catch (const std::exception& e) {
        response["cache"]["writeback"] = {{"written", false}, {"reason", e.what()}};
    }
}

json doc_rebuild(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly()) {
        retry_failed_components();
        ensure_assembly_current(s, true);
        json response = ops_response_assembly(s, json::object());
        write_back_clean_rebuild(s, response);
        return response;
    }
    // An explicit rebuild also re-syncs associative Convert Entities (covers
    // mutation paths that bypass doc_apply_ops, e.g. sketch_drag_commit). No revision
    // bump: re-projection is derived data; the compile below sees the refreshed tree.
    CompileCache* cache = inc_rebuild_enabled() ? s.compile_cache.get() : nullptr;
    try {
        refresh_sketch_external_refs(s.doc, cache, s.display_quality, &s.external_projection_cache);
    } catch (...) { /* keep last-good projections */ }
    try {
        refresh_sketch3d_external_refs(s.doc, cache, s.display_quality);
    } catch (...) { /* keep last-good ground points */ }
    CompileResult r = compile_session(s);
    json response = warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true);
    write_back_clean_rebuild(s, response);
    return response;
}

json doc_config_list(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json names = json::array();
    std::string active;
    const json& configs = s.doc.contains("configurations") ? s.doc["configurations"] : json();
    if (configs.is_array() && !configs.empty()) {
        for (const json& c : configs)
            if (c.is_object()) names.push_back(c.value("name", json(nullptr)));
        active = config_active_name(s.doc);
    } else {
        names.push_back("Default");
        active = "Default";
    }
    json detail = json::array();
    if (configs.is_array())
        for (const json& c : configs)
            if (c.is_object())
                detail.push_back({{"name", c.value("name", json(nullptr))},
                                  {"param_overrides", c.contains("param_overrides") && c["param_overrides"].is_object()
                                                          ? c["param_overrides"] : json::object()},
                                  {"suppressions", c.contains("suppressions") && c["suppressions"].is_object()
                                                       ? c["suppressions"] : json::object()}});
    if (detail.empty())
        detail.push_back({{"name", "Default"}, {"param_overrides", json::object()},
                          {"suppressions", json::object()}});
    return json{{"configurations", names}, {"active", active}, {"detail", detail}};
}

json doc_config_add(const std::string& doc_id, const std::string& name, const json& copy_from) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (name.empty())
        throw OpError("invalid_op", "config_add: 'name' must be a non-empty string",
                      {{"reason", "bad name"}});
    json working = s.doc;
    json& configs = ensure_configs(working);
    for (const json& c : configs)
        if (c.is_object() && c.value("name", std::string()) == name)
            throw OpError("invalid_op", "config_add: configuration '" + name + "' already exists",
                          {{"reason", "duplicate name"}, {"name", name}});
    json overrides = json::object();
    json suppressions = json::object();
    if (copy_from.is_string()) {
        json& src = find_config(working, copy_from.get<std::string>());
        if (src.contains("param_overrides") && src["param_overrides"].is_object())
            overrides = src["param_overrides"];
        if (src.contains("suppressions") && src["suppressions"].is_object())
            suppressions = src["suppressions"];
    }
    configs.push_back({{"name", name}, {"param_overrides", overrides}, {"suppressions", suppressions}});
    validate_config_edit(working);
    return config_commit(s, std::move(working));
}

json doc_config_delete(const std::string& doc_id, const std::string& name) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json working = s.doc;
    const bool have = working.contains("configurations") && working["configurations"].is_array() &&
                      !working["configurations"].empty();
    if (!have)
        throw OpError("invalid_op", "config_delete: no configuration '" + name + "' to delete",
                      {{"reason", "no configurations"}});
    json& configs = working["configurations"];
    bool exists = false;
    for (const json& c : configs)
        if (c.is_object() && c.value("name", std::string()) == name) { exists = true; break; }
    if (!exists)
        throw OpError("invalid_op", "config_delete: no configuration named '" + name + "'",
                      {{"reason", "unknown configuration"}, {"name", name}});
    if (configs.size() == 1)
        throw OpError("invalid_op", "config_delete: cannot delete the only configuration",
                      {{"reason", "last configuration"}});
    bool was_active = config_active_name(working) == name;
    json kept = json::array();
    for (const json& c : configs)
        if (!(c.is_object() && c.value("name", std::string()) == name)) kept.push_back(c);
    working["configurations"] = kept;
    if (was_active)
        working["active_configuration"] = kept[0].value("name", std::string());
    validate_config_edit(working);
    return config_commit(s, std::move(working));
}

json doc_config_activate(const std::string& doc_id, const std::string& name) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json working = s.doc;
    ensure_configs(working);
    find_config(working, name);  // throws if unknown
    working["active_configuration"] = name;
    validate_config_edit(working);
    return config_commit(s, std::move(working));
}

json doc_config_set_override(const std::string& doc_id, const std::string& name,
                             const std::string& feature_id, const std::string& param,
                             const json& value, bool clear) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json working = s.doc;
    json& cfg = find_config(working, name);
    if (!cfg.contains("param_overrides") || !cfg["param_overrides"].is_object())
        cfg["param_overrides"] = json::object();
    const std::string key = feature_id + "." + param;
    if (clear || value.is_null())
        cfg["param_overrides"].erase(key);
    else
        cfg["param_overrides"][key] = value;
    validate_config_edit(working);
    return config_commit(s, std::move(working));
}

json doc_config_set_suppression(const std::string& doc_id, const std::string& name,
                                const std::string& feature_id, bool suppressed) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json working = s.doc;
    json& cfg = find_config(working, name);
    if (!cfg.contains("suppressions") || !cfg["suppressions"].is_object())
        cfg["suppressions"] = json::object();
    if (suppressed)
        cfg["suppressions"][feature_id] = true;
    else
        cfg["suppressions"].erase(feature_id);
    validate_config_edit(working);
    return config_commit(s, std::move(working));
}

}  // namespace chudware::doc
