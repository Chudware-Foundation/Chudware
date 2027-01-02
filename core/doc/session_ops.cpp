// Feature edits and shared references. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_ops_internal.h"

#include "doc/op_registry.h"
#include "doc/scad_projection.h"
#include "doc/validate.h"
#include "mate/mate.h"
#include "materials/materials.h"
#include "parts/parts.h"
#include "sketch/sketch_define.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

// ----------------------------------------------------------------- placeholders
// Resolve "$N" / "$N#k" placeholders (created-id back-references) anywhere in a
// json value, in place, against the batch id_map. "$self" is handled by the caller
// (it is entity-local). Mirrors ops.py::_resolve_placeholders_deep.
void resolve_placeholders_deep(json& v, const json& id_map) {
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (!s.empty() && s[0] == '$' && id_map.contains(s))
            v = id_map[s];
        return;
    }
    if (v.is_array()) {
        for (json& e : v) resolve_placeholders_deep(e, id_map);
    } else if (v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it) resolve_placeholders_deep(it.value(), id_map);
    }
}

// ----------------------------------------------------------------- helpers
// Find a feature by id in doc["features"]; returns nullptr if absent.
json* find_feature(json& doc, const std::string& id) {
    if (!doc.contains("features")) return nullptr;
    for (json& f : doc["features"])
        if (f.value("id", std::string()) == id) return &f;
    return nullptr;
}

// Patch-merge: present key replaces; a null value DELETES the key (ops.py::_patch).
void patch(json& target, const json& patchobj) {
    if (!patchobj.is_object()) return;
    for (auto it = patchobj.begin(); it != patchobj.end(); ++it) {
        if (it.value().is_null())
            target.erase(it.key());
        else
            target[it.key()] = it.value();
    }
}

// Collect the feature ids a feature references (deep scan of refs for fN tokens +
// region/body selector owner fields). Used for the delete dependency guard.
static void collect_fids(const json& v, std::set<std::string>& out) {
    static const std::regex fid_re("^f[0-9]+$");
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (std::regex_match(s, fid_re)) out.insert(s);
    } else if (v.is_array()) {
        for (const json& e : v) collect_fids(e, out);
    } else if (v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it) collect_fids(it.value(), out);
    }
}

// The sketch feature a sketch_* op targets (id may be a resolved placeholder).
json& require_sketch_feature(json& doc, const json& op, const json& id_map) {
    json sk_ref = op.at("sketch");
    resolve_placeholders_deep(sk_ref, id_map);
    if (!sk_ref.is_string())
        throw OpError("invalid_op", "sketch op: 'sketch' must be a feature id");
    json* f = find_feature(doc, sk_ref.get<std::string>());
    if (!f) throw OpError("invalid_op", "sketch op: no sketch '" + sk_ref.get<std::string>() + "'");
    if (f->value("type", std::string()) != "sketch")
        throw OpError("invalid_op", "sketch op: feature is not a sketch");
    if (!f->contains("params")) (*f)["params"] = json::object();
    json& p = (*f)["params"];
    if (!p.contains("entities")) p["entities"] = json::array();
    if (!p.contains("constraints")) p["constraints"] = json::array();
    return *f;
}

// ----------------------------------------------------------------- op handlers

// Expand add_feature{type:"standard_part"} into the parts catalog generator's
// op sequence (same code path as the parts_make RPC) and apply each expanded
// op into the CURRENT document. The generator emits $N placeholders relative to
// its own sub-batch (index 0); we remap them onto the outer batch id_map under
// synthetic keys so sketch_add_entity / extrude refs resolve correctly. The
// macro itself never lands as a feature in the tree — only the produced
// cylinder/sketch/extrude/… features do (editable, saved in .step+).
static void expand_standard_part(json& doc, const json& feat, const json& before, std::size_t idx,
                          IdGen& gen, json& id_map, bool reject_unknown) {
    const json params = feat.contains("params") && feat["params"].is_object()
                            ? feat["params"]
                            : json::object();

    auto param_str = [&](std::initializer_list<const char*> keys) -> std::string {
        for (const char* k : keys) {
            if (!params.contains(k)) continue;
            const json& v = params[k];
            if (v.is_string()) return v.get<std::string>();
            if (v.is_number_integer()) return std::to_string(v.get<long long>());
            if (v.is_number()) {
                // Pretty integer when whole (dowel "3"), else default dump.
                const double d = v.get<double>();
                if (std::floor(d) == d) return std::to_string(static_cast<long long>(d));
                return std::to_string(d);
            }
            // Dim-shaped {value:N, expr:null} — accept as a size token.
            if (v.is_object() && v.contains("value")) {
                const json& vv = v["value"];
                if (vv.is_string()) return vv.get<std::string>();
                if (vv.is_number_integer()) return std::to_string(vv.get<long long>());
                if (vv.is_number()) {
                    const double d = vv.get<double>();
                    if (std::floor(d) == d) return std::to_string(static_cast<long long>(d));
                    return std::to_string(d);
                }
            }
        }
        return {};
    };
    auto param_len = [&]() -> double {
        for (const char* k : {"length_mm", "length", "L"}) {
            if (!params.contains(k)) continue;
            const json& v = params[k];
            if (v.is_number()) return v.get<double>();
            if (v.is_object() && v.contains("value") && v["value"].is_number())
                return v["value"].get<double>();
            if (v.is_string()) {
                char* end = nullptr;
                const double d = std::strtod(v.get_ref<const std::string&>().c_str(), &end);
                if (end && end != v.get_ref<const std::string&>().c_str()) return d;
            }
        }
        return 0.0;
    };

    const std::string family = param_str({"family", "kind", "type"});
    // size / thread / designation — models often say "thread":"m3".
    const std::string size = param_str({"size", "thread", "designation", "bore"});
    const double length_mm = param_len();
    const json options = params.value("options", json::object());

    if (family.empty()) {
        throw OpError("invalid_op",
                      "standard_part: params.family required; valid families: " +
                          chudware::parts::family_keys_csv(),
                      {{"index", idx}, {"reason", "missing family"}});
    }

    chudware::parts::PartBuild pb;
    try {
        pb = chudware::parts::build(family, size, length_mm, options);
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_op",
                      std::string("standard_part: ") + e.what(),
                      {{"index", idx}, {"reason", e.what()},
                       {"families", chudware::parts::family_keys_csv()}});
    } catch (const std::exception& e) {
        throw OpError("invalid_op",
                      std::string("standard_part: ") + e.what(),
                      {{"index", idx}, {"reason", e.what()}});
    }

    if (!pb.ops.is_array() || pb.ops.empty()) {
        throw OpError("invalid_op",
                      "standard_part: generator produced no ops for family '" + family + "'",
                      {{"index", idx}});
    }

    // Optional display name override on the feature envelope.
    const std::string override_name = feat.value("name", std::string());

    // Apply each generated op. The generator's $N placeholders are relative to ITS
    // own sub-batch (0-based). Seed a local id_map so "$0" inside the expansion
    // resolves to whatever feature the first expanded add_feature minted, then
    // mirror the primary body id onto the OUTER batch's $<idx> so a subsequent
    // op in the caller's batch can still reference the macro.
    json local_map = json::object();
    std::string first_fid;
    std::string last_body_fid;
    for (std::size_t j = 0; j < pb.ops.size(); ++j) {
        json sub = pb.ops[j];  // deep copy
        if (before.is_string() && sub.value("op", std::string()) == "add_feature")
            sub["before"] = before;
        // Merge outer + local maps so generator-local $N resolve, while any
        // outer-batch placeholders the expansion doesn't use stay available.
        json sub_map = id_map;
        for (auto it = local_map.begin(); it != local_map.end(); ++it)
            sub_map[it.key()] = it.value();

        // apply_one records minted ids under $<j> in sub_map.
        apply_one(doc, sub, /*idx=*/j, gen, sub_map, nullptr, nullptr, reject_unknown);

        const std::string key = "$" + std::to_string(j);
        if (sub_map.contains(key)) {
            local_map[key] = sub_map[key];
            for (auto it = sub_map.begin(); it != sub_map.end(); ++it) {
                const std::string& k = it.key();
                if (k.size() > key.size() && k.compare(0, key.size(), key) == 0 &&
                    k[key.size()] == '#')
                    local_map[k] = it.value();
            }
        }
        if (sub.value("op", "") == "add_feature" && sub_map.contains(key) &&
            sub_map[key].is_string()) {
            const std::string fid = sub_map[key].get<std::string>();
            const json* nf = find_feature(doc, fid);
            if (!fid.empty() && nf) {
                if (first_fid.empty()) first_fid = fid;
                // Body-ish types (not a bare sketch used as a hex profile).
                const std::string t = nf->value("type", std::string());
                if (t != "sketch" && t != "sketch3d" && t != "plane" && t != "axis" &&
                    t != "point" && t != "csys")
                    last_body_fid = fid;
            }
        }
    }

    if (!override_name.empty() && !last_body_fid.empty()) {
        if (json* f = find_feature(doc, last_body_fid)) (*f)["name"] = override_name;
    } else if (!override_name.empty() && !first_fid.empty()) {
        if (json* f = find_feature(doc, first_fid)) (*f)["name"] = override_name;
    }

    // Expose the primary body (or first feature) under the outer batch's $<idx>
    // so subsequent ops can reference the macro result.
    const std::string exposed =
        !last_body_fid.empty() ? last_body_fid
                               : (!first_fid.empty() ? first_fid : std::string());
    if (!exposed.empty()) id_map["$" + std::to_string(idx)] = exposed;
}

// Creation and full-entity sketch edits share expansion and local handle remapping.
// A convenience shape is several entities: fixing it pins ALL emitted segments;
// other relations must name a segment explicitly rather than silently bind the first.
static void normalize_inline_sketch_entities(json& feat, IdGen& gen, json& id_map) {
    if (feat.value("type", std::string()) != "sketch" || !feat["params"].is_object() ||
        !feat["params"].contains("entities") || !feat["params"]["entities"].is_array())
        return;
    json& params = feat["params"];
    if (!params.contains("constraints") || !params["constraints"].is_array())
        params["constraints"] = json::array();
    for (const json& constraint : params["constraints"])
        if (constraint.is_object() && constraint.contains("id") && constraint["id"].is_string())
            gen.note(constraint["id"].get<std::string>());
    json relations = json::array();
    for (const json& e : params["entities"])
        if (e.is_object() && e.contains("id") && e["id"].is_string())
            gen.note(e["id"].get<std::string>());
    std::map<std::string, std::vector<std::string>> aliases;
    json entities = json::array();
    for (const json& e : params["entities"]) {
        if (!e.is_object()) { entities.push_back(e); continue; }
        std::vector<json> expanded = expand_sketch_entity(e, gen, relations);
        const std::string original = e.value("id", std::string());
        const bool remap = !original.empty() &&
            (expanded.size() != 1 || expanded.front().value("id", std::string()) != original);
        std::vector<std::string> ids;
        if (remap) ids.reserve(expanded.size());
        for (json& x : expanded) {
            if (remap) ids.push_back(x.value("id", std::string()));
            if (x.contains("_alias") && x["_alias"].is_string()) {
                id_map[x["_alias"].get<std::string>()] = x["id"];
                x.erase("_alias");
            }
            entities.push_back(std::move(x));
        }
        if (remap) aliases[original] = std::move(ids);
    }
    params["entities"] = std::move(entities);
    for (json& relation : relations) params["constraints"].push_back(std::move(relation));
    if (!params.contains("constraints") || !params["constraints"].is_array()) return;
    for (const json& c : params["constraints"])
        if (c.is_object() && c.contains("id") && c["id"].is_string())
            gen.note(c["id"].get<std::string>());
    json constraints = json::array();
    for (json c : params["constraints"]) {
        if (!c.is_object() || !c.contains("refs") || !c["refs"].is_array()) {
            constraints.push_back(std::move(c));
            continue;
        }
        const std::vector<std::string>* compound = nullptr;
        for (json& ref : c["refs"]) {
            if (!ref.is_string()) continue;
            const std::string handle = ref.get<std::string>();
            const auto dot = handle.find('.');
            const std::string base = handle.substr(0, dot);
            const auto it = aliases.find(base);
            if (it == aliases.end()) continue;
            if (it->second.size() == 1) {
                ref = it->second.front() + (dot == std::string::npos ? "" : handle.substr(dot));
            } else {
                if (c.value("type", std::string()) != "fix" || dot != std::string::npos ||
                    c["refs"].size() != 1)
                    throw OpError("invalid_op", "constraint on expanded sketch entity '" + base +
                        "' is ambiguous; name an emitted segment/endpoint, or fix the whole shape");
                compound = &it->second;
            }
        }
        if (!compound) {
            constraints.push_back(std::move(c));
            continue;
        }
        for (std::size_t i = 0; i < compound->size(); ++i) {
            json pinned = c;
            pinned["refs"] = json::array({(*compound)[i]});
            if (i) pinned["id"] = gen.next("c");
            constraints.push_back(std::move(pinned));
        }
    }
    params["constraints"] = std::move(constraints);
}

// Agent mutations refuse params the compiler does not read. Saved documents and
// GUI/import mutations retain legacy inert keys rather than blocking unrelated edits.
static void refuse_unknown_params(const char* op_name, const json& type, const json& params) {
    if (!type.is_string()) return;
    const std::vector<std::string> errs = unknown_feature_params(type.get<std::string>(), params);
    if (errs.empty()) return;
    std::string msg = std::string(op_name) + " " + type.get<std::string>() + ": ";
    for (std::size_t i = 0; i < errs.size(); ++i) msg += (i ? " | " : "") + errs[i];
    throw OpError("invalid_op", msg, {{"reason", "unknown_param"}});
}

static void append_feature(json& doc, json feat);

// Where an op that places a feature among its siblings puts it. `before` / `after` name an
// existing feature (placeholders resolved); both absent or null means no anchor, and the
// caller appends / moves to the end. `siblings` excludes a feature being moved, so a feature
// can never anchor to itself. An anchor naming no sibling is refused: it used to fall
// through to "append", answering ok with the feature somewhere the caller never asked for.
static std::optional<std::size_t> placement_index(const json& siblings, const json& op,
                                           const json& id_map, const char* op_name) {
    const bool has_before = op.contains("before") && !op["before"].is_null();
    const bool has_after = op.contains("after") && !op["after"].is_null();
    if (has_before && has_after)
        throw OpError("invalid_op", std::string(op_name) + ": send `before` or `after`, not both");
    if (!has_before && !has_after) return std::nullopt;
    const char* key = has_before ? "before" : "after";
    json anchor = op[key];
    resolve_placeholders_deep(anchor, id_map);
    if (!anchor.is_string())
        throw OpError("invalid_op", std::string(op_name) + ": `" + key +
                                        "` must be a feature id string (or null for none)");
    const std::string id = anchor.get<std::string>();
    std::string known;
    std::size_t listed = 0;
    for (std::size_t i = 0; i < siblings.size(); ++i) {
        const std::string sid = siblings[i].value("id", std::string());
        if (sid == id) return has_before ? i : i + 1;
        if (listed < 8) { known += (listed ? ", " : "") + sid; ++listed; }
    }
    throw OpError("invalid_op", std::string(op_name) + ": `" + key + "` names '" + id +
                                    "', which is not another feature in this document" +
                                    (known.empty() ? "" : " (ids: " + known +
                                                              (siblings.size() > listed ? ", …" : "") + ")"));
}

static void op_add_feature(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map,
                    bool reject_unknown) {
    json feat;
    if (op.contains("feature") && op["feature"].is_object()) {
        feat = op["feature"];
    } else if (op.contains("type") && op["type"].is_string()) {
        // Lenient FLAT form: models frequently emit {op:add_feature, type, name,
        // params, ...} with the feature fields at the TOP LEVEL instead of nested under
        // "feature" (grok-4.5 does this ~half the time, failing dry-run validation and
        // forcing a wasteful model retry). Accept it by hoisting the top-level fields
        // into a synthesized feature — fixes it for EVERY feature type at once.
        feat = json::object();
        for (auto& [k, v] : op.items())
            if (k != "op" && k != "before" && k != "after") feat[k] = v;
    } else {
        throw OpError("invalid_op", "add_feature: 'feature' object required");
    }
    // Capture type early — standard_part is a MACRO that expands into a sub-batch
    // of real features (via chudware::parts::build, same as parts_make). It must NOT
    // be stored as a feature itself (no compiler, would fail validation).
    const std::string ftype_early = feat.value("type", std::string());
    if (ftype_early == "standard_part") {
        // Models often put family/size/thread/length at the feature TOP LEVEL
        // (same shape as parts_make RPC fields) rather than nested under params.
        if (!feat.contains("params") || !feat["params"].is_object())
            feat["params"] = json::object();
        for (const char* k : {"family", "size", "thread", "designation", "bore",
                              "length_mm", "length", "L", "options", "kind"}) {
            if (feat.contains(k) && !feat["params"].contains(k))
                feat["params"][k] = feat[k];
        }
        if (reject_unknown) refuse_unknown_params("add_feature", feat["type"], feat["params"]);
        // The expansion inserts each generated feature immediately BEFORE its anchor, so
        // an `after` anchor is expressed as the feature that follows it (null = append).
        const json no_features = json::array();
        const json& siblings = doc.contains("features") ? doc["features"] : no_features;
        const auto at = placement_index(siblings, op, id_map, "add_feature");
        json before = at && *at < siblings.size()
                          ? json(siblings[*at].value("id", std::string())) : json(nullptr);
        expand_standard_part(doc, feat, before, idx, gen, id_map, reject_unknown);
        return;
    }
    const std::string fid = gen.next("f");
    json env;
    env["id"] = fid;
    env["type"] = ftype_early;
    env["name"] = feat.value("name", fid);
    env["suppressed"] = feat.value("suppressed", false);
    // Moved: an imported mesh's geometry is megabytes of text in here.
    env["params"] = feat.contains("params") ? std::move(feat["params"]) : json::object();
    env["refs"] = feat.contains("refs") ? feat["refs"] : json::object();
    if (feat.contains("folder")) env["folder"] = feat["folder"];
    // A model may put feature OPTIONS at the feature TOP LEVEL instead of in params (their
    // canonical home) — e.g. {"type":"cylinder","mode":"cut",...}, {"type":"transform",
    // "translate":[5,0,0]}, {"type":"hole","positions":[...]}, {"type":"sketch",
    // "entities":[...]}. Only type/name/suppressed/params/refs/folder are kept above, so a
    // stray top-level option used to be SILENTLY DROPPED -> wrong geometry with no error (a
    // cut cylinder fuses; transform body:"fN" moved the wrong body — the T-1 assembly
    // mistargeting bug; a hole built 1 bore instead of N; a sketch stored empty).
    //
    // This was previously a hand-maintained whitelist of the options someone had already been
    // bitten by, which meant every NEW option repeated the same bug once. Hoist EVERY
    // non-structural top-level key instead: params is where the compiler reads from, unknown
    // params are ignored rather than rejected, and an existing params entry always wins. That
    // makes the two spellings equivalent for every feature type at once, present and future,
    // and leaves no drop path to rediscover.
    if (env["params"].is_object()) {
        static const std::set<std::string> kStructuralKeys = {
            "type", "name", "id", "suppressed", "params", "refs", "folder",
        };
        for (auto it = feat.begin(); it != feat.end(); ++it) {
            const std::string& k = it.key();
            if (kStructuralKeys.count(k)) continue;
            if (!env["params"].contains(k)) env["params"][k] = it.value();
        }
    }
    normalize_inline_sketch_entities(env, gen, id_map);
    // NO SILENT DROPS, part 2. The total hoist above guarantees nothing is discarded, but a
    // key the compiler doesn't read still does nothing — and for the PRIMITIVES that is the
    // difference between the part the model asked for and a solid centred on the origin. A
    // live Claude run sent placement:{origin,direction} + boolean:"union" on a cylinder boss;
    // both were inert, the cylinder built at the origin buried inside the body, and the model
    // burned three turns on the opaque "boss added no material" with no clue what it did
    // wrong. Primitives have a small CLOSED vocabulary, so here we can reject an unrecognised
    // key outright and teach the real spelling. Other feature types keep the permissive hoist
    // (their param sets are open-ended and type-specific), except for the dialect keys below
    // which are unambiguously wrong on ANY feature.
    {
        static const std::set<std::string> kPrimitiveTypes = {
            "box", "cylinder", "sphere", "cone", "torus",
        };
        static const std::set<std::string> kPrimitiveKeys = {
            // structural
            "type", "name", "id", "suppressed", "params", "refs", "folder",
            // placement / boolean options
            "at", "at_offset", "axis", "axis_dir", "centered", "mode", "merge", "body",
            "redundant",
            // dimensions (params is merged into the feature, so these may appear either way)
            "length", "width", "height", "radius", "r1", "r2", "major_r", "minor_r",
        };
        // The dialect models actually invent -> the canonical spelling, so the error teaches
        // the fix instead of only naming the offence. These are rejected on EVERY feature
        // type: none of them is a real param anywhere, and each has an exact replacement.
        static const std::map<std::string, std::string> kBadKeyHints = {
            {"placement", "use at:[x,y,z] (or at:{\"of\":\"face\",\"side\":\"top\"}) for the "
                          "position and axis:[x,y,z] for the direction"},
            {"boolean",   "use mode:\"boss\" to fuse or mode:\"cut\" to subtract, and "
                          "merge:false to start a new body"},
            {"operation", "use mode:\"boss\" to fuse or mode:\"cut\" to subtract, and "
                          "merge:false to start a new body"},
            {"before",    "\"before\"/\"after\" order the OP, so they belong beside \"op\", "
                          "not inside \"feature\""},
            {"after",     "\"before\"/\"after\" order the OP, so they belong beside \"op\", "
                          "not inside \"feature\""},
        };
        const bool is_primitive = kPrimitiveTypes.count(ftype_early) > 0;
        for (auto it = feat.begin(); it != feat.end(); ++it) {
            const std::string& k = it.key();
            auto hint = kBadKeyHints.find(k);
            const bool bad_dialect = hint != kBadKeyHints.end();
            if (!bad_dialect && !(is_primitive && !kPrimitiveKeys.count(k))) continue;
            std::string msg = "add_feature " +
                              (ftype_early.empty() ? std::string("feature") : ftype_early) +
                              ": unknown feature key '" + k + "'";
            if (bad_dialect) msg += " — " + hint->second;
            if (is_primitive)
                msg += ". A " + ftype_early + " accepts: params (length/width/height, radius, "
                       "r1/r2, major_r/minor_r), at, at_offset, axis, centered, mode, merge, "
                       "body (cut target), redundant (\"keep\": a boss inside the body is a "
                       "warning), plus name/refs/folder/suppressed.";
            msg += " Unknown keys are rejected, never ignored, so a typo can't build "
                   "silently-wrong geometry.";
            throw OpError("invalid_op", msg);
        }
    }
    // SHAPE, not intent: wrap a single value handed to a list-form ref slot
    // ("profile":"$0" -> ["$0"]). The validator typed those slots as lists while
    // the compiler happily consumes a bare id, so the scalar form every model
    // writes cost an entire rejected batch for nothing — a live Opus run lost one
    // to exactly this while following cad_guide('sketch') to the letter. Owned by
    // validate.cpp so it is driven by the same FEATURE_TYPES table it satisfies.
    //
    // Deliberately SILENT, unlike the dialect rewrites in cad_doc_tools.py which
    // all echo an `interpreted` note. Those can change what gets BUILT, so the
    // model must see them. This one cannot: a list slot given one value has
    // exactly one possible meaning. Pinned by "a scalar in a list-form ref slot
    // equals the one-element list" in core/tests/test_document.cpp — if that
    // equivalence ever breaks, the rewrite has become a semantic guess and MUST
    // start reporting itself. Param defaults live in the Python layer for the
    // same reason; see the scope note on normalize_feature_shape.
    normalize_feature_shape(env);
    if (reject_unknown) refuse_unknown_params("add_feature", env["type"], env["params"]);
    resolve_placeholders_deep(env["params"], id_map);
    resolve_placeholders_deep(env["refs"], id_map);

    json& feats = doc["features"];
    if (const auto at = placement_index(feats, op, id_map, "add_feature")) {
        feats.insert(feats.begin() + *at, std::move(env));
    } else {
        append_feature(doc, std::move(env));
    }
    id_map["$" + std::to_string(idx)] = fid;
}

// The op-level keys edit_feature reads. Anything else used to be dropped without a word
// (`{"op":"edit_feature","id":"f1","radius":5}` answered ok and changed nothing), so a
// stray key is refused and the error names where it belongs. A `type` equal to the
// feature's own only restates it and is harmless.
static void refuse_stray_edit_feature_keys(const json& op, const json& feature) {
    static const std::set<std::string> kRead = {"op", "id", "name", "params", "refs", "replace"};
    std::string msg;
    for (auto it = op.begin(); it != op.end(); ++it) {
        const std::string& k = it.key();
        if (kRead.count(k)) continue;
        std::string hint;
        if (k == "type") {
            if (it.value() == feature.value("type", json())) continue;
            hint = "a feature's type cannot change; add_feature the new type, then delete_feature this one";
        } else if (k == "suppressed") {
            hint = "use {\"op\":\"set_suppressed\",\"id\":...,\"value\":true|false}";
        } else if (k == "folder") {
            hint = "use {\"op\":\"set_folder\",\"id\":...,\"folder\":...}";
        } else if (k == "before" || k == "after") {
            hint = "edit_feature does not move a feature; use reorder_feature {id, before|after}";
        } else {
            hint = "a parameter goes inside \"params\", a reference inside \"refs\"";
        }
        msg += (msg.empty() ? "'" : " | '") + k + "': " + hint;
    }
    if (msg.empty()) return;
    throw OpError("invalid_op",
                  "edit_feature: unknown op key(s) — " + msg +
                      ". edit_feature reads only id, name, params, refs and replace, so anything else "
                      "would be ignored.",
                  {{"reason", "unknown_op_key"}});
}

// A params list replaces the whole list (patch semantics), so a sketch edit that sent
// one constraint silently deleted every other one (live 2026-12-17: the sketch lost its
// constraints and the part went empty). Dropping existing sketch entities or constraints
// therefore needs `replace: true`; the error names the ids and the per-item ops. Sending
// both lists rewrites the sketch: the constraints auto-define measured from the old
// coordinates (`auto: true`) go with it and are not held against the edit.
static void refuse_silent_sketch_list_drop(const json& feature, const json& params, bool replace) {
    if (replace || feature.value("type", std::string()) != "sketch") return;
    if (!feature.contains("params") || !feature["params"].is_object()) return;
    const json& current = feature["params"];
    const auto sent = [&](const char* list) { return params.contains(list) && params[list].is_array(); };
    const bool rewrites = sent("entities") && sent("constraints");
    std::string msg;
    for (const char* list : {"entities", "constraints"}) {
        if (!params.contains(list) || !current.contains(list) || !current[list].is_array()) continue;
        const json& next = params[list];
        if (!next.is_null() && !next.is_array()) continue;  // shape errors are reported later
        std::set<std::string> kept;
        if (next.is_array())
            for (const json& item : next)
                if (item.is_object() && item.contains("id") && item["id"].is_string())
                    kept.insert(item["id"].get<std::string>());
        std::vector<std::string> dropped;
        for (const json& item : current[list])
            if (item.is_object() && item.contains("id") && item["id"].is_string() &&
                !kept.count(item["id"].get<std::string>()) &&
                !(rewrites && item.value("auto", false)))
                dropped.push_back(item["id"].get<std::string>());
        if (dropped.empty()) continue;
        std::string ids;
        for (std::size_t i = 0; i < dropped.size() && i < 12; ++i)
            ids += (i ? ", " : "") + dropped[i];
        if (dropped.size() > 12) ids += ", ... (" + std::to_string(dropped.size()) + " in all)";
        const bool constraints = std::string(list) == "constraints";
        msg += (msg.empty() ? "" : "; ") + std::string("params.") + list + " would drop " +
               ids + ": change single items with " +
               (constraints ? "sketch_add_constraint / sketch_set_dim / sketch_delete_constraint"
                            : "sketch_add_entity / sketch_edit_entity / sketch_delete_entity") +
               ", or send the complete list";
    }
    if (msg.empty()) return;
    throw OpError("invalid_op",
                  "edit_feature on sketch " + feature.value("id", std::string()) +
                      ": a params list replaces the whole list, so this edit would delete "
                      "existing items. " + msg +
                      ". To rewrite the list on purpose, add \"replace\": true to the op.",
                  {{"reason", "sketch_list_drop"}});
}

static void op_edit_feature(json& doc, const json& op, IdGen& gen, json& id_map, bool reject_unknown) {
    json target = op.contains("id") ? op["id"] : json();
    resolve_placeholders_deep(target, id_map);
    if (!target.is_string())
        throw OpError("invalid_op", "edit_feature: `id` must be the feature id string (e.g. \"f3\")");
    const std::string id = target.get<std::string>();
    json* f = find_feature(doc, id);
    if (!f) throw OpError("invalid_op", "edit_feature: no feature '" + id + "'");
    refuse_stray_edit_feature_keys(op, *f);
    for (const char* slot : {"params", "refs"})
        if (op.contains(slot) && !op[slot].is_null() && !op[slot].is_object())
            throw OpError("invalid_op", std::string("edit_feature: `") + slot +
                                            "` must be an object of the keys to change (null deletes a key)");
    if (op.contains("name") && !op["name"].is_string())
        throw OpError("invalid_op", "edit_feature: `name` must be a string");
    if (op.contains("replace") && !op["replace"].is_boolean())
        throw OpError("invalid_op", "edit_feature: `replace` must be true or false");
    if (op.contains("params") && op["params"].is_object()) {
        json p = op["params"];
        resolve_placeholders_deep(p, id_map);
        if (reject_unknown) refuse_unknown_params("edit_feature", f->value("type", json()), p);
        refuse_silent_sketch_list_drop(*f, p, op.value("replace", false));
        if (!f->contains("params")) (*f)["params"] = json::object();
        patch((*f)["params"], p);
    }
    if (op.contains("refs") && op["refs"].is_object()) {
        json r = op["refs"];
        resolve_placeholders_deep(r, id_map);
        if (!f->contains("refs")) (*f)["refs"] = json::object();
        patch((*f)["refs"], r);
    }
    if (op.contains("params") && op["params"].is_object() && op["params"].contains("entities"))
        normalize_inline_sketch_entities(*f, gen, id_map);
    normalize_feature_shape(*f);
    if (op.contains("name")) (*f)["name"] = op["name"];
}

static void op_delete_feature(json& doc, const json& op) {
    const std::string id = op.value("id", std::string());
    json& feats = doc["features"];
    bool found = false;
    for (const json& f : feats)
        if (f.value("id", std::string()) == id) { found = true; break; }
    if (!found) throw OpError("invalid_op", "delete_feature: no feature '" + id + "'");

    // Dependency guard: any OTHER feature referencing this one blocks (unless cascade).
    std::vector<std::string> dependents;
    for (const json& f : feats) {
        if (f.value("id", std::string()) == id) continue;
        std::set<std::string> refs;
        if (f.contains("refs")) collect_fids(f["refs"], refs);
        if (refs.count(id)) dependents.push_back(f.value("id", std::string()));
    }
    const bool cascade = op.value("cascade", false);
    if (!dependents.empty() && !cascade)
        throw OpError("dependency_exists",
                      "feature '" + id + "' is referenced by other features",
                      {{"dependents", dependents}});

    std::set<std::string> remove{id};
    if (cascade) for (const std::string& d : dependents) remove.insert(d);
    const std::string bar = doc.contains("rollback_after") && doc["rollback_after"].is_string()
                                ? doc["rollback_after"].get<std::string>() : std::string();
    if (remove.count(bar)) {
        std::string previous;
        for (const json& f : feats) {
            const std::string fid = f.value("id", std::string());
            if (fid == bar) break;
            if (!remove.count(fid)) previous = fid;
        }
        if (previous.empty()) doc.erase("rollback_after");
        else doc["rollback_after"] = previous;
    }
    json kept = json::array();
    for (const json& f : feats)
        if (!remove.count(f.value("id", std::string()))) kept.push_back(f);
    feats = kept;
}

static void op_reorder_feature(json& doc, const json& op, const json& id_map) {
    json target = op.value("id", std::string());
    resolve_placeholders_deep(target, id_map);
    const std::string id = target.get<std::string>();
    json& feats = doc["features"];
    json moved;
    json rest = json::array();
    bool found = false;
    for (const json& f : feats) {
        if (f.value("id", std::string()) == id) { moved = f; found = true; }
        else rest.push_back(f);
    }
    if (!found) throw OpError("invalid_op", "reorder_feature: no feature '" + id + "'");
    std::size_t pos = rest.size();
    if (const auto at = placement_index(rest, op, id_map, "reorder_feature")) pos = *at;
    rest.insert(rest.begin() + pos, moved);
    feats = rest;
}

// ----------------------------------------------------------------- assembly ops
// Port of engine/doc/ops.py::_op_asm_* (component + mate vocabulary). IdGen mints
// k<N> components and m<N> mates; the existing IdGen.note() already records k/m highs
// from a loaded doc (any prefix letters + digits) so counters never reuse a freed id.

const std::array<double, 16> kIdent16{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

static bool valid_component_source(const json& source) {
    return source.is_object() &&
           ((source.contains("path") && source["path"].is_string()) ||
            (source.contains("embedded") && source["embedded"].is_string()));
}

static std::string assembly_op_id(const json& op, std::size_t idx, const char* kind) {
    const auto id = op.find("id");
    if (id == op.end() || !id->is_string() || id->get_ref<const std::string&>().empty())
        throw OpError("invalid_op",
                      op["op"].get<std::string>() + ": 'id' must be a non-empty " + kind +
                          " id string. Use the id field of the returned " + kind + " object.",
                      {{"index", idx}, {"reason", "bad_id"}});
    return id->get<std::string>();
}

static void op_asm_insert_component(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    const json& source = op.contains("source") ? op["source"] : json(nullptr);
    if (!valid_component_source(source))
        throw OpError("invalid_op", "asm_insert_component needs source, for example \"source\":{\"path\":\"part.step+\"}",
                      {{"index", idx}});
    const std::string kid = gen.next("k");
    if (!doc.contains("components") || !doc["components"].is_array()) doc["components"] = json::array();
    json& comps = doc["components"];
    bool first = comps.empty();
    // Default name = source file stem (SolidWorks names components from the file).
    std::string default_name = kid;
    if (source.contains("path") && source["path"].is_string()) {
        std::string stem = source["path"].get<std::string>();
        for (char& c : stem) if (c == '\\') c = '/';
        auto slash = stem.rfind('/');
        if (slash != std::string::npos) stem = stem.substr(slash + 1);
        static const char* exts[] = {".step+", ".step", ".stp", ".stl", ".brep", ".iges", ".igs"};
        std::string low = stem;
        std::transform(low.begin(), low.end(), low.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        for (const char* e : exts) {
            std::string es(e);
            if (low.size() >= es.size() && low.compare(low.size() - es.size(), es.size(), es) == 0) {
                stem = stem.substr(0, stem.size() - es.size());
                break;
            }
        }
        default_name = stem.empty() ? kid : stem;
    }
    json comp;
    comp["id"] = kid;
    comp["name"] = (op.contains("name") && op["name"].is_string() && !op["name"].get<std::string>().empty())
                       ? op["name"] : json(default_name);
    comp["source"] = source;
    comp["transform"] = (op.contains("transform") && op["transform"].is_array())
                            ? op["transform"] : json(kIdent16);
    comp["fixed"] = op.contains("fixed") ? json(op.value("fixed", first)) : json(first);
    comp["suppressed"] = false;
    comps.push_back(std::move(comp));
    id_map["$" + std::to_string(idx)] = kid;
}

static void op_asm_edit_component(json& doc, const json& op, std::size_t idx) {
    const std::string kid = assembly_op_id(op, idx, "component");
    if (op.contains("source") && !valid_component_source(op["source"]))
        throw OpError("invalid_op", "asm_edit_component: source must be {\"path\":\"part.step+\"}",
                      {{"index", idx}});
    if (doc.contains("components") && doc["components"].is_array())
        for (json& c : doc["components"])
            if (c.value("id", std::string()) == kid) {
                // `hidden`: component body is skipped in the renderer (host-side bodyVisible
                // mask, re-derived from this flag on every load) but still participates in the
                // mate solve / interference / BOM — unlike `suppressed`, which drops the
                // component from the build entirely. Persisted so hide survives save + undo.
                for (const char* k : {"source", "transform", "name", "suppressed", "fixed", "hidden"})
                    if (op.contains(k) && !op[k].is_null()) c[k] = op[k];
                return;
            }
    throw OpError("invalid_op", "asm_edit_component: '" + kid + "' not found", {{"index", idx}});
}

static void op_asm_delete_component(json& doc, const json& op, std::size_t idx) {
    const std::string kid = assembly_op_id(op, idx, "component");
    json comps = (doc.contains("components") && doc["components"].is_array()) ? doc["components"]
                                                                             : json::array();
    bool found = false;
    for (const json& c : comps)
        if (c.value("id", std::string()) == kid) { found = true; break; }
    if (!found)
        throw OpError("invalid_op", "asm_delete_component: '" + kid + "' not found", {{"index", idx}});
    json mates = (doc.contains("mates") && doc["mates"].is_array()) ? doc["mates"] : json::array();
    std::vector<std::string> referencing;
    for (const json& m : mates) {
        bool refs_kid = false;
        if (m.contains("refs") && m["refs"].is_array())
            for (const json& r : m["refs"])
                if (r.is_object() && r.value("component", std::string()) == kid) refs_kid = true;
        if (refs_kid) referencing.push_back(m.value("id", std::string()));
    }
    if (!referencing.empty() && !op.value("cascade", false))
        throw OpError("dependency_exists",
                      "component '" + kid + "' used by mates", {{"dependents", referencing}});
    json kept_comps = json::array();
    for (const json& c : comps)
        if (c.value("id", std::string()) != kid) kept_comps.push_back(c);
    // Re-anchor: the first inserted component is the fixed origin anchor (see
    // op_asm_insert_component's `first`). If the deleted component was that anchor and no
    // surviving component is still fixed, promote the first survivor so the assembly keeps
    // an origin anchor (fall back to the next component up the tree).
    if (!kept_comps.empty()) {
        bool any_fixed = false;
        for (const json& c : kept_comps)
            if (c.value("fixed", false)) { any_fixed = true; break; }
        if (!any_fixed) kept_comps[0]["fixed"] = true;
    }
    doc["components"] = kept_comps;
    json kept_mates = json::array();
    for (const json& m : mates) {
        bool refs_kid = false;
        if (m.contains("refs") && m["refs"].is_array())
            for (const json& r : m["refs"])
                if (r.is_object() && r.value("component", std::string()) == kid) refs_kid = true;
        if (!refs_kid) kept_mates.push_back(m);
    }
    doc["mates"] = kept_mates;
    if (doc.contains("explode") && doc["explode"].is_array()) {
        json kept_steps = json::array();
        for (const json& step : doc["explode"])
            if (!step.is_object() || step.value("component", std::string()) != kid)
                kept_steps.push_back(step);
        doc["explode"] = std::move(kept_steps);
    }
}

// Bind authored placements once, before any solve can write posed placements back.
// Suppressed mates/components still need their original frames when re-enabled.
static void bind_mate_reference_frames(json& mate, const json& components) {
    if (!mate.is_object() || !mate.contains("refs") || !mate["refs"].is_array()) return;
    if (!mate.contains("reference_frames")) mate["reference_frames"] = json::object();
    json& frames = mate["reference_frames"];
    if (!frames.is_object())
        throw OpError("invalid_op", "mate reference_frames must be an object",
                      {{"mate", mate.value("id", std::string())}});
    for (const json& ref : mate["refs"]) {
        if (!ref.is_object()) continue;
        const std::string cid = ref.value("component", std::string());
        if (cid.empty() || frames.contains(cid)) continue;
        for (const json& component : components) {
            if (!component.is_object() || component.value("id", std::string()) != cid) continue;
            const auto transform = component.find("transform");
            frames[cid] = transform != component.end() && transform->is_array() &&
                                  transform->size() == 16
                              ? *transform : json(kIdent16);
            break;
        }
    }
}

void bind_assembly_reference_frames(json& doc) {
    if (!doc.contains("mates") || !doc["mates"].is_array() ||
        !doc.contains("components") || !doc["components"].is_array()) return;
    for (json& mate : doc["mates"])
        bind_mate_reference_frames(mate, doc["components"]);
}

// A coaxial mate (concentric, or coincident between two axes) created without an
// `align` takes the branch nearer the components' current poses. A cylinder's axis
// sense comes from how its face was modelled, not from which way a boss or bore
// faces, so a fixed "aligned" default turned a boss seated in a hole upside down
// whenever the two axes happened to point opposite ways. The choice is stored as an
// ordinary `align`, which asm_edit_mate flips. Refs that do not resolve to two axes
// keep "aligned".
static void choose_coaxial_align(json& mate, const json& doc) {
    const std::string type = mate.value("type", std::string());
    if ((type != "concentric" && type != "coincident") || !apply_session ||
        !mate.contains("refs") || !mate["refs"].is_array() || mate["refs"].size() < 2 ||
        !doc.contains("components") || !doc["components"].is_array())
        return;
    std::map<std::string, Eigen::Matrix3d> rotation;
    json components = json::array();
    for (const json& component : doc["components"]) {
        if (!component.is_object() || !component.contains("id") || !component["id"].is_string())
            continue;
        const std::string cid = component["id"].get<std::string>();
        for (int i = 0; i < 2; ++i) {
            const json& ref = mate["refs"][i];
            if (!ref.is_object() || ref.value("component", std::string()) != cid) continue;
            Eigen::Matrix3d r = Eigen::Matrix3d::Identity();
            const auto transform = component.find("transform");
            if (transform != component.end() && transform->is_array() && transform->size() == 16 &&
                std::all_of(transform->begin(), transform->end(),
                            [](const json& v) { return v.is_number(); }))
                for (int row = 0; row < 3; ++row)
                    for (int col = 0; col < 3; ++col)
                        r(row, col) = (*transform)[row * 4 + col].get<double>();
            rotation[cid] = r;
            json probe_component = component;
            probe_component["suppressed"] = false;
            components.push_back(std::move(probe_component));
            break;
        }
    }
    json probe_mate = mate;
    probe_mate["suppressed"] = false;
    json probe = {{"schema", "aicad.asm/1"},
                  {"components", std::move(components)},
                  {"equations", doc.value("equations", json{{"globals", json::array()}})},
                  {"mates", json::array({probe_mate})}};
    AssemblyResult resolved;
    try {
        resolved = compile_assembly(probe, component_source_base(*apply_session));
    } catch (const std::exception&) {
        return;  // the normal rebuild reports why the refs do not resolve
    }
    const auto geometry = resolved.mate_geometry.find(mate.value("id", std::string()));
    if (geometry == resolved.mate_geometry.end()) return;
    std::optional<Eigen::Vector3d> world[2];
    for (const AsmMateRefGeom& ref : geometry->second) {
        if (ref.ref_index < 0 || ref.ref_index > 1 || ref.geom.kind != "axis") continue;
        const auto r = rotation.find(ref.component);
        if (r == rotation.end()) continue;
        world[ref.ref_index] = Eigen::Vector3d(r->second * ref.geom.direction);
    }
    if (world[0] && world[1] && world[0]->dot(*world[1]) < 0.0) mate["align"] = "anti";
}

static void op_asm_add_mate(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    if (!op.contains("mate") || !op["mate"].is_object())
        throw OpError("invalid_op", "asm_add_mate requires a 'mate' object", {{"index", idx}});
    {
        // An unknown type used to be written into the document and fail only as one line of
        // the post-batch validation (or as a solver "unsupported mate type"). Refuse it here
        // and list the vocabulary the solver actually builds.
        const json& given = op["mate"].contains("type") ? op["mate"]["type"] : json();
        const std::vector<std::string> types = mate_type_names();
        if (!given.is_string() ||
            std::find(types.begin(), types.end(), given.get<std::string>()) == types.end()) {
            std::string list;
            for (const std::string& t : types) list += (list.empty() ? "" : ", ") + t;
            throw OpError("invalid_op",
                          "asm_add_mate: mate.type " +
                              (given.is_null() ? std::string("is missing")
                                               : given.dump() + " is not a mate type") +
                              ". Mate types: " + list,
                          {{"index", idx}, {"mate_types", types}});
        }
    }
    json m = op["mate"];  // deep copy
    m["id"] = gen.next("m");
    if (!m.contains("suppressed")) m["suppressed"] = false;
    const bool choose_align = !m.contains("align") || m["align"] == "auto";
    if (choose_align) m["align"] = "aligned";
    // This field is engine-owned, never accepted from a mate-creation payload.
    m.erase("reference_frames");
    if (doc.contains("components") && doc["components"].is_array())
        bind_mate_reference_frames(m, doc["components"]);
    if (choose_align) choose_coaxial_align(m, doc);
    if (!doc.contains("mates") || !doc["mates"].is_array()) doc["mates"] = json::array();
    doc["mates"].push_back(m);
    id_map["$" + std::to_string(idx)] = m["id"];
}

// Check replacement refs with the schema and source-geometry resolver used by
// assembly rebuilds. A suppressed mate is temporarily enabled for this probe,
// including its components, so invalid refs cannot hide until re-enabled.
static void resolve_edited_mate_refs(json& mate, const json& doc, std::size_t idx) {
    json components = json::array();
    if (doc.contains("components") && doc["components"].is_array() &&
        mate.contains("refs") && mate["refs"].is_array())
        for (const json& component : doc["components"]) {
            if (!component.is_object() || !component.contains("id") ||
                !component["id"].is_string()) continue;
            for (const json& ref : mate["refs"])
                if (ref.is_object() && ref.contains("component") &&
                    ref["component"].is_string() && ref["component"] == component["id"]) {
                    components.push_back(component);
                    break;
                }
        }
    json probe = {{"schema", "aicad.asm/1"},
                  {"components", std::move(components)},
                  {"equations", doc.value("equations", json{{"globals", json::array()}})},
                  {"mates", json::array({mate})}};
    for (const std::string& error : validate_document(probe))
        if (error.compare(0, 8, "mates[0]") == 0)
            throw OpError("invalid_op", "asm_edit_mate: " + error,
                          {{"index", idx}, {"reason", error}});

    // A replacement is a new binding, even when it names a previously bound
    // component. Do not retain its old frame or frames for removed components.
    mate.erase("reference_frames");
    bind_mate_reference_frames(mate, probe["components"]);
    if (mate.value("suppressed", false))
        for (json& component : probe["components"]) component["suppressed"] = false;
    probe["mates"][0] = mate;
    probe["mates"][0]["suppressed"] = false;

    if (!apply_session) throw std::logic_error("asm_edit_mate requires an apply context");
    const AssemblyResult resolved = compile_assembly(probe, component_source_base(*apply_session));
    const std::string mid = mate.at("id").get<std::string>();
    for (const AsmMateStatus& status : resolved.mate_status) {
        if (status.id != mid) continue;
        if (status.status == "unresolved")
            throw OpError("invalid_op", "asm_edit_mate: mate '" + mid +
                              "' could not resolve: " + status.reason,
                          {{"index", idx}, {"mate", mid}, {"reason", status.reason},
                           {"dangling_refs", status.dangling_refs}});
        const auto geometry = resolved.mate_geometry.find(mid);
        if (geometry != resolved.mate_geometry.end() &&
            geometry->second.size() == mate["refs"].size()) return;
        break;
    }
    throw OpError("invalid_op", "asm_edit_mate: mate '" + mid +
                      "' did not resolve all replacement refs",
                  {{"index", idx}, {"mate", mid}, {"reason", "unresolved_refs"}});
}

// The file and native edit op store a pin in A's local frame. Resolve a world
// edit here so earlier component moves and replacement refs in this batch count.
json local_mate_patch(const json& doc, const json& mate, const json& op, std::size_t idx) {
    json patch = op.at("value");
    const auto frame = op.value("axis_frame", std::string("local"));
    if (frame == "local") return patch;
    if (frame != "world" || !patch.is_object())
        throw OpError("invalid_op", "asm_edit_mate: expected axis_frame world or local and a value object",
                      {{"index", idx}});
    const auto& refs = op.contains("refs") ? op.at("refs") : mate.at("refs");
    if (!refs.is_array() || refs.empty() || !refs.front().is_object())
        throw OpError("invalid_op", "asm_edit_mate: missing first reference", {{"index", idx}});
    const auto cid = refs.front().value("component", std::string());
    for (const auto& c : doc.at("components")) {
        if (c.value("id", std::string()) != cid) continue;
        const auto t = c.value("transform", std::vector<double>(kIdent16.begin(), kIdent16.end()));
        if (t.size() != 16) break;
        const Eigen::Map<const Eigen::Matrix<double, 4, 4, Eigen::RowMajor>> pose(t.data());
        for (const char* key : {"axis", "reference_axis", "axis_point"}) {
            if (!patch.contains(key) || patch[key].is_null()) continue;
            const auto& v = patch.at(key);
            if (!v.is_array() || v.size() != 3 ||
                !std::all_of(v.begin(), v.end(), [](const json& n) { return n.is_number(); }))
                throw OpError("invalid_op", "asm_edit_mate: expected a 3-vector for " + std::string(key),
                              {{"index", idx}});
            Eigen::Vector3d world(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
            if (std::string(key) == "axis_point") world -= pose.topRightCorner<3, 1>();
            const Eigen::Vector3d local = pose.topLeftCorner<3, 3>().transpose() * world;
            patch[key] = {local.x(), local.y(), local.z()};
        }
        return patch;
    }
    throw OpError("invalid_op", "asm_edit_mate: cannot resolve the first component's frame",
                  {{"index", idx}});
}

static void op_asm_edit_mate(json& doc, const json& op, std::size_t idx) {
    const std::string mid = assembly_op_id(op, idx, "mate");
    for (auto it = op.begin(); it != op.end(); ++it)
        if (it.key() != "op" && it.key() != "id" && it.key() != "value" &&
            it.key() != "align" && it.key() != "suppressed" && it.key() != "refs" &&
            it.key() != "axis_frame")
            throw OpError("invalid_op", "asm_edit_mate: unsupported key '" + it.key() +
                              "'; allowed keys are op, id, value, align, suppressed, refs, axis_frame",
                          {{"index", idx}, {"reason", "unsupported_key"}, {"key", it.key()}});
    if (doc.contains("mates") && doc["mates"].is_array())
        for (json& m : doc["mates"])
            if (m.value("id", std::string()) == mid) {
                for (const char* k : {"value", "align", "suppressed"}) {
                    if (!op.contains(k) || op[k].is_null()) continue;
                    // A partial value edit ({"value":{"value":60}}) must preserve
                    // an angle mate's axis and axis_point.
                    if (std::string(k) == "value") {
                        const json patch = local_mate_patch(doc, m, op, idx);
                        if (m.contains(k) && m[k].is_object() && patch.is_object())
                            m[k].merge_patch(patch);
                        else
                            m[k] = patch;
                    } else {
                        m[k] = op[k];
                    }
                }
                if (op.contains("refs")) {
                    m["refs"] = op["refs"];
                    resolve_edited_mate_refs(m, doc, idx);
                } else if (doc.contains("components") && doc["components"].is_array()) {
                    bind_mate_reference_frames(m, doc["components"]);
                }
                return;
            }
    throw OpError("invalid_op", "asm_edit_mate: '" + mid + "' not found", {{"index", idx}});
}

static void op_asm_delete_mate(json& doc, const json& op, std::size_t idx) {
    const std::string mid = assembly_op_id(op, idx, "mate");
    json mates = (doc.contains("mates") && doc["mates"].is_array()) ? doc["mates"] : json::array();
    bool found = false;
    for (const json& m : mates)
        if (m.value("id", std::string()) == mid) { found = true; break; }
    if (!found)
        throw OpError("invalid_op", "asm_delete_mate: '" + mid + "' not found", {{"index", idx}});
    json kept = json::array();
    for (const json& m : mates)
        if (m.value("id", std::string()) != mid) kept.push_back(m);
    doc["mates"] = kept;
}

static void op_asm_set_explode(json& doc, const json& op, std::size_t idx) {
    if (!op.contains("steps") || !op["steps"].is_array())
        throw OpError("invalid_op", "asm_set_explode requires a 'steps' list", {{"index", idx}});
    doc["explode"] = op["steps"];
}

// asm_explode_step / asm_explode_auto: the explode view is a list of display offsets on top of
// the solved poses. Neither op touches components, transforms or mates.
namespace {
std::set<std::string> explode_component_ids(const json& doc) {
    std::set<std::string> ids;
    if (doc.contains("components") && doc["components"].is_array())
        for (const json& c : doc["components"])
            if (c.is_object() && c.contains("id") && c["id"].is_string())
                ids.insert(c["id"].get<std::string>());
    return ids;
}

Eigen::Vector3d explode_direction(const json& dir, std::size_t idx) {
    if (dir.is_string()) {
        std::string t = dir.get<std::string>();
        double sign = 1.0;
        if (!t.empty() && (t[0] == '+' || t[0] == '-')) {
            sign = t[0] == '-' ? -1.0 : 1.0;
            t = t.substr(1);
        }
        for (char& ch : t) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (t == "x") return Eigen::Vector3d(sign, 0.0, 0.0);
        if (t == "y") return Eigen::Vector3d(0.0, sign, 0.0);
        if (t == "z") return Eigen::Vector3d(0.0, 0.0, sign);
    } else if (dir.is_array() && dir.size() == 3 &&
               std::all_of(dir.begin(), dir.end(), [](const json& v) { return v.is_number(); })) {
        Eigen::Vector3d v(dir[0].get<double>(), dir[1].get<double>(), dir[2].get<double>());
        if (v.allFinite() && v.norm() > 1e-9) return v.normalized();
    }
    throw OpError("invalid_op",
                  "asm_explode_step: direction must be [x,y,z] (non-zero) or an axis like "
                  "\"+z\" / \"-x\"",
                  {{"index", idx}});
}
}  // namespace

static void op_asm_explode_step(json& doc, const json& op, std::size_t idx) {
    json targets = json::array();
    if (op.contains("components") && op["components"].is_array()) targets = op["components"];
    else if (op.contains("component")) targets.push_back(op["component"]);
    if (targets.empty())
        throw OpError("invalid_op", "asm_explode_step requires 'components' (a list of ids)",
                      {{"index", idx}});
    const auto ids = explode_component_ids(doc);
    for (const json& t : targets)
        if (!t.is_string() || !ids.count(t.get<std::string>()))
            throw OpError("invalid_op", "asm_explode_step: component " + t.dump() +
                          " is not in this assembly", {{"index", idx}});
    const Eigen::Vector3d dir =
        explode_direction(op.contains("direction") ? op["direction"] : json(), idx);
    if (!op.contains("distance") || !op["distance"].is_number() ||
        !std::isfinite(op["distance"].get<double>()))
        throw OpError("invalid_op", "asm_explode_step requires a finite 'distance' in mm",
                      {{"index", idx}});
    const double distance = op["distance"].get<double>();
    const bool staged = op.contains("stage") && !op["stage"].is_null();
    if (staged && (!op["stage"].is_number_integer() || op["stage"].get<int64_t>() < 0 ||
                   op["stage"].get<int64_t>() > 9999))
        throw OpError("invalid_op", "asm_explode_step: stage must be a whole number, 0 to 9999",
                      {{"index", idx}});
    if (!doc.contains("explode") || !doc["explode"].is_array()) doc["explode"] = json::array();
    for (const json& t : targets) {
        doc["explode"].push_back({{"component", t}, {"vector", {dir.x(), dir.y(), dir.z()}},
                                  {"distance", distance}});
        if (staged) doc["explode"].back()["stage"] = op["stage"];
    }
}

static void op_asm_explode_auto(json& doc, const json& op, std::size_t idx) {
    const double scale = op.contains("scale") && op["scale"].is_number()
        ? op["scale"].get<double>() : 1.0;
    if (!std::isfinite(scale) || scale <= 0.0)
        throw OpError("invalid_op", "asm_explode_auto: scale must be a positive number",
                      {{"index", idx}});
    if (!apply_session)
        throw OpError("invalid_op", "asm_explode_auto needs an open assembly", {{"index", idx}});
    json probe = doc;
    probe["explode"] = json::array();
    const AssemblyResult solved = compile_assembly(probe, component_source_base(*apply_session));
    const ExplodePlan plan = auto_explode_plan(solved, scale, [&](const AsmBodyOut& body) {
        return assembly_local_mesh(body, apply_session->display_quality);
    });
    json steps = json::array();
    for (int stage = 0; stage < plan.stages; ++stage)
        for (const auto& [cid, legs] : plan.parts)
            for (const ExplodeLeg& leg : legs) {
                if (leg.stage != stage) continue;
                const double length = leg.vector.norm();
                const Eigen::Vector3d d = leg.vector / length;
                steps.push_back({{"component", cid}, {"vector", {d.x(), d.y(), d.z()}},
                                 {"distance", length}, {"stage", stage}});
            }
    if (steps.empty())
        throw OpError("invalid_op",
                      "asm_explode_auto: nothing to explode (it needs two or more placed "
                      "components and one that is not grounded); use asm_explode_step",
                      {{"index", idx}});
    doc["explode"] = std::move(steps);
}

// =========================================================================== copy/paste + derived
// C++ port of the copy/paste-as-derived subsystem (engine/doc/ops.py Wave 4A/4C +
// engine/doc/session.py refresh_derived). copy_feature packages a feature (+ its full
// reference closure) into a portable "aicad.feature_bundle/1" bundle (read-only, via the
// id_map side-channel). paste_feature re-ids the bundle and appends it (refs re-linked to
// the target doc). paste_feature_as_derived additionally stamps a derived_from link on each
// pasted feature so a later doc_refresh_derived can re-pull the live source definition.
// Everything here mirrors the oracle byte-for-byte so the differential parity harness matches.

static std::atomic<unsigned long long> g_group_seq{1};
static std::string new_group_id() {
    unsigned long long n = g_group_seq.fetch_add(1);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "dg-%010llx", n);
    return std::string(buf);
}

static bool is_reserved_datum(const std::string& s) {
    static const std::set<std::string> R = {
        "origin", "plane.front", "plane.top", "plane.right", "axis.x", "axis.y", "axis.z"};
    return R.count(s) > 0;
}
static bool is_feature_id_token(const std::string& s) {
    static const std::regex re("^f[0-9]+$");
    return std::regex_match(s, re);
}

// const feature finder (build_feature_bundle / closure read a const source doc).
const json* find_feature_c(const json& doc, const std::string& id) {
    if (doc.contains("features") && doc["features"].is_array())
        for (const json& f : doc["features"])
            if (f.is_object() && f.value("id", std::string()) == id) return &f;
    return nullptr;
}

// ops.py::_walk_selector_owners — collect every owner_feature / datum.feature / region.sketch.
static void walk_selector_owners(const json& obj, std::set<std::string>& out) {
    if (obj.is_object()) {
        const std::string kind = obj.value("kind", std::string());
        if (kind == "face" || kind == "edge" || kind == "vertex" || kind == "body") {
            if (obj.contains("owner_feature") && obj["owner_feature"].is_string())
                out.insert(obj["owner_feature"].get<std::string>());
        } else if (kind == "datum") {
            if (obj.contains("feature") && obj["feature"].is_string())
                out.insert(obj["feature"].get<std::string>());
        } else if (kind == "region") {
            if (obj.contains("sketch") && obj["sketch"].is_string())
                out.insert(obj["sketch"].get<std::string>());
        }
        for (auto it = obj.begin(); it != obj.end(); ++it) walk_selector_owners(it.value(), out);
    } else if (obj.is_array()) {
        for (const json& v : obj) walk_selector_owners(v, out);
    }
}

// ops.py::_feature_refs_closure — dependency-first order of the transitive ref closure.
static std::pair<std::vector<std::string>, std::set<std::string>>
feature_refs_closure(const json& doc, const std::string& root_fid) {
    std::set<std::string> in_closure;
    std::function<std::set<std::string>(const std::string&)> direct_refs =
        [&](const std::string& fid) -> std::set<std::string> {
        std::set<std::string> out;
        const json* feat = find_feature_c(doc, fid);
        if (!feat) return out;
        const json refs = feat->contains("refs") ? (*feat)["refs"] : json::object();
        walk_selector_owners(refs, out);
        if (refs.is_object())
            for (auto it = refs.begin(); it != refs.end(); ++it) {
                const json& v = it.value();
                if (v.is_array()) {
                    for (const json& x : v)
                        if (x.is_string()) out.insert(x.get<std::string>());
                } else if (v.is_string()) {
                    out.insert(v.get<std::string>());
                }
            }
        std::set<std::string> filtered;
        for (const std::string& r : out)
            if (!is_reserved_datum(r) && find_feature_c(doc, r) != nullptr) filtered.insert(r);
        return filtered;
    };
    std::function<void(const std::string&)> visit = [&](const std::string& fid) {
        if (in_closure.count(fid)) return;
        in_closure.insert(fid);
        for (const std::string& dep : direct_refs(fid)) visit(dep);
    };
    visit(root_fid);
    std::vector<std::string> order;
    if (doc.contains("features") && doc["features"].is_array())
        for (const json& f : doc["features"]) {
            const std::string id = f.value("id", std::string());
            if (in_closure.count(id)) order.push_back(id);
        }
    return {order, in_closure};
}

// ops.py::_remap_handle — rewrite the base of a sketch handle through eid_map.
static json remap_handle(const json& handle, const std::map<std::string, std::string>& eid_map) {
    if (handle.is_string()) {
        const std::string h = handle.get<std::string>();
        const auto dot = h.find('.');
        const std::string base = (dot == std::string::npos) ? h : h.substr(0, dot);
        auto it = eid_map.find(base);
        if (it != eid_map.end())
            return json(it->second + (dot == std::string::npos ? std::string() : h.substr(dot)));
    }
    return handle;
}

// ops.py::_stamp_bundle_refs — in-closure ids -> placeholders; out-of-closure feature ids
// recorded in external_refs (left raw).
static json stamp_bundle_refs(const json& refs, const std::map<std::string, std::string>& fid_to_ph,
                       std::set<std::string>& external_refs) {
    auto remap_fid = [&](const std::string& fid) -> std::string {
        auto it = fid_to_ph.find(fid);
        if (it != fid_to_ph.end()) return it->second;
        if (!is_reserved_datum(fid) && is_feature_id_token(fid)) external_refs.insert(fid);
        return fid;
    };
    std::function<json(const json&)> walk = [&](const json& obj) -> json {
        if (obj.is_object()) {
            json out = json::object();
            const std::string kind = obj.value("kind", std::string());
            for (auto it = obj.begin(); it != obj.end(); ++it) {
                const std::string& k = it.key();
                const json& v = it.value();
                if ((kind == "face" || kind == "edge" || kind == "vertex" || kind == "body") &&
                    k == "owner_feature" && v.is_string())
                    out[k] = remap_fid(v.get<std::string>());
                else if (kind == "datum" && k == "feature" && v.is_string())
                    out[k] = remap_fid(v.get<std::string>());
                else if (kind == "region" && k == "sketch" && v.is_string())
                    out[k] = remap_fid(v.get<std::string>());
                else
                    out[k] = walk(v);
            }
            return out;
        }
        if (obj.is_array()) {
            json a = json::array();
            for (const json& v : obj) a.push_back(walk(v));
            return a;
        }
        if (obj.is_string()) {
            const std::string s = obj.get<std::string>();
            if (is_reserved_datum(s)) return obj;
            if (is_feature_id_token(s)) return json(remap_fid(s));
        }
        return obj;
    };
    return walk(refs.is_null() ? json::object() : refs);
}

// ops.py::_stamp_bundle_feature — portable copy: id removed, refs placeholdered, sketch
// entity/constraint ids -> ~e<n>/~c<n> with handles re-pointed.
static json stamp_bundle_feature(const json& feat, const std::map<std::string, std::string>& fid_to_ph,
                          std::set<std::string>& external_refs) {
    json out = feat;
    out.erase("id");
    out["refs"] = stamp_bundle_refs(out.contains("refs") ? out["refs"] : json::object(),
                                    fid_to_ph, external_refs);
    if (out.value("type", std::string()) == "sketch") {
        if (!out.contains("params") || !out["params"].is_object()) out["params"] = json::object();
        json& params = out["params"];
        if (!params.contains("entities") || !params["entities"].is_array())
            params["entities"] = json::array();
        if (!params.contains("constraints") || !params["constraints"].is_array())
            params["constraints"] = json::array();
        json& ents = params["entities"];
        json& cons = params["constraints"];
        std::map<std::string, std::string> eid_map;
        for (std::size_t i = 0; i < ents.size(); ++i)
            if (ents[i].is_object() && ents[i].contains("id") && ents[i]["id"].is_string())
                eid_map[ents[i]["id"].get<std::string>()] = "~e" + std::to_string(i);
        for (std::size_t i = 0; i < ents.size(); ++i)
            if (ents[i].is_object()) ents[i]["id"] = "~e" + std::to_string(i);
        for (std::size_t i = 0; i < cons.size(); ++i)
            if (cons[i].is_object()) {
                cons[i]["id"] = "~c" + std::to_string(i);
                json nr = json::array();
                if (cons[i].contains("refs") && cons[i]["refs"].is_array())
                    for (const json& h : cons[i]["refs"]) nr.push_back(remap_handle(h, eid_map));
                cons[i]["refs"] = nr;
            }
    }
    return out;
}

// ops.py::build_feature_bundle — package feature `fid` (+ closure) into a portable bundle.
static json build_feature_bundle(const json& doc, const std::string& fid, bool include_dependencies) {
    const json* feat = find_feature_c(doc, fid);
    if (!feat)
        throw OpError("invalid_op", "feature '" + fid + "' not found",
                      {{"reason", "unknown feature " + fid}});
    std::vector<std::string> order;
    if (include_dependencies)
        order = feature_refs_closure(doc, fid).first;
    else
        order = {fid};

    std::map<std::string, std::string> fid_to_ph;
    for (std::size_t i = 0; i < order.size(); ++i) fid_to_ph[order[i]] = "$" + std::to_string(i);

    std::set<std::string> external_refs;
    json features = json::object();
    for (const std::string& src_fid : order) {
        const json* f = find_feature_c(doc, src_fid);
        features[fid_to_ph[src_fid]] = stamp_bundle_feature(*f, fid_to_ph, external_refs);
    }

    json external_datums = json::object();
    for (const std::string& ext : external_refs) {
        const json* ef = find_feature_c(doc, ext);
        if (!ef) continue;
        const std::string t = ef->value("type", std::string());
        if (t == "plane" || t == "axis" || t == "point" || t == "csys") {
            const std::string nm = ef->value("name", std::string());
            external_datums[ext] = nm.empty() ? ext : nm;
        }
    }

    json feature_order = json::array();
    for (const std::string& src : order) feature_order.push_back(fid_to_ph[src]);
    json source_ids = json::object();
    for (const std::string& src : order) source_ids[fid_to_ph[src]] = src;
    json ext_sorted = json::array();
    for (const std::string& e : external_refs) ext_sorted.push_back(e);  // std::set is sorted

    return json{
        {"kind", "aicad.feature_bundle/1"},
        {"source_doc_id", doc.contains("id") ? doc["id"] : json(nullptr)},
        {"source_doc_name", doc.contains("name") ? doc["name"] : json(nullptr)},
        {"root", fid_to_ph[fid]},
        {"feature_order", feature_order},
        {"features", features},
        {"external_refs", ext_sorted},
        {"external_datums", external_datums},
        {"source_ids", source_ids},
    };
}

// ops.py::_new_feature_envelope — normalize a bundled feature into a full envelope.
static json new_feature_envelope(const json& feature, const std::string& fid) {
    json out = feature;
    out["id"] = fid;
    if (!out.contains("name")) out["name"] = fid;
    if (!out.contains("suppressed")) out["suppressed"] = false;
    if (!out.contains("params")) out["params"] = json::object();
    if (!out.contains("refs")) out["refs"] = json::object();
    return out;
}

// ops.py::_target_datum_by_name — same-named target datum (plane/axis/point/csys) or reserved id.
static std::optional<std::string> target_datum_by_name(const json& doc, const std::string& name) {
    if (is_reserved_datum(name)) return name;
    if (doc.contains("features") && doc["features"].is_array())
        for (const json& f : doc["features"]) {
            const std::string t = f.value("type", std::string());
            if ((t == "plane" || t == "axis" || t == "point" || t == "csys") &&
                f.value("name", std::string()) == name)
                return f.value("id", std::string());
        }
    return std::nullopt;
}

// ops.py::_resolve_datum — out-of-closure datum: same-named reuse, else schema-valid fallback.
static json resolve_datum(const std::string& src_id, const json& external_datums, const json& doc,
                   const json& src_doc_id, const json& src_doc_name) {
    if (external_datums.contains(src_id) && external_datums[src_id].is_string()) {
        const std::string name = external_datums[src_id].get<std::string>();
        auto match = target_datum_by_name(doc, name);
        if (match) {
            if (is_reserved_datum(*match)) return json(*match);
            return json{{"kind", "datum"}, {"feature", *match}};
        }
    }
    return json{{"kind", "datum"}, {"feature", "plane.front"},
                {"external", {{"doc_id", src_doc_id}, {"doc_name", src_doc_name},
                              {"owner_feature", src_id}, {"unresolved", true}}}};
}

// ops.py::_resolve_paste_refs — re-link a pasted feature's refs against the TARGET doc.
static json resolve_paste_refs(const json& refs, const std::map<std::string, std::string>& ph_to_fid,
                        const json& bundle, const json& doc) {
    const json src_doc_id = bundle.contains("source_doc_id") ? bundle["source_doc_id"] : json(nullptr);
    const json src_doc_name = bundle.contains("source_doc_name") ? bundle["source_doc_name"] : json(nullptr);
    const json external_datums = bundle.contains("external_datums") ? bundle["external_datums"] : json::object();
    auto ext_marker = [&](const json& owner) -> json {
        return json{{"doc_id", src_doc_id}, {"doc_name", src_doc_name}, {"owner_feature", owner}};
    };
    std::function<json(const json&)> walk = [&](const json& obj) -> json {
        if (obj.is_object()) {
            const std::string kind = obj.value("kind", std::string());
            if (kind == "face" || kind == "edge" || kind == "vertex" || kind == "body") {
                json out = obj;
                if (obj.contains("owner_feature") && obj["owner_feature"].is_string()) {
                    const std::string ow = obj["owner_feature"].get<std::string>();
                    auto it = ph_to_fid.find(ow);
                    if (it != ph_to_fid.end())
                        out["owner_feature"] = it->second;
                    else {
                        out["owner_feature"] = nullptr;
                        out["external"] = ext_marker(ow);
                    }
                }
                return out;
            }
            if (kind == "datum") {
                json out = obj;
                if (obj.contains("feature") && obj["feature"].is_string()) {
                    const std::string fe = obj["feature"].get<std::string>();
                    auto it = ph_to_fid.find(fe);
                    if (it != ph_to_fid.end()) {
                        out["feature"] = it->second;
                        return out;
                    }
                    return resolve_datum(fe, external_datums, doc, src_doc_id, src_doc_name);
                }
                return out;
            }
            if (kind == "region") {
                json out = obj;
                if (obj.contains("sketch") && obj["sketch"].is_string()) {
                    const std::string sk = obj["sketch"].get<std::string>();
                    auto it = ph_to_fid.find(sk);
                    if (it != ph_to_fid.end())
                        out["sketch"] = it->second;
                    else
                        out["external"] = ext_marker(sk);
                }
                return out;
            }
            json out = json::object();
            for (auto it = obj.begin(); it != obj.end(); ++it) out[it.key()] = walk(it.value());
            return out;
        }
        if (obj.is_array()) {
            bool all_str = !obj.empty();
            for (const json& v : obj)
                if (!v.is_string()) { all_str = false; break; }
            if (all_str) {
                json kept = json::array();
                for (const json& v : obj) {
                    auto it = ph_to_fid.find(v.get<std::string>());
                    if (it != ph_to_fid.end()) kept.push_back(it->second);
                }
                if (kept != obj) return kept;  // a feature-id list with external members dropped
            }
            json resolved = json::array();
            for (const json& v : obj) resolved.push_back(walk(v));
            return resolved;
        }
        if (obj.is_string()) {
            const std::string s = obj.get<std::string>();
            auto it = ph_to_fid.find(s);
            if (it != ph_to_fid.end()) return json(it->second);
            if (is_reserved_datum(s)) return obj;
            if (is_feature_id_token(s)) return resolve_datum(s, external_datums, doc, src_doc_id, src_doc_name);
        }
        return obj;
    };
    return walk(refs.is_null() ? json::object() : refs);
}

// ops.py::_reid_pasted_sketch — fresh e<N>/c<N> ids for a pasted sketch (handles re-pointed).
static void reid_pasted_sketch(json& feat, IdGen& gen) {
    if (!feat.contains("params") || !feat["params"].is_object()) feat["params"] = json::object();
    json& params = feat["params"];
    std::map<std::string, std::string> eid_map;
    if (params.contains("entities") && params["entities"].is_array())
        for (json& ent : params["entities"])
            if (ent.is_object()) {
                const std::string neid = gen.next("e");
                if (ent.contains("id") && ent["id"].is_string())
                    eid_map[ent["id"].get<std::string>()] = neid;
                ent["id"] = neid;
            }
    if (params.contains("constraints") && params["constraints"].is_array())
        for (json& con : params["constraints"])
            if (con.is_object()) {
                con["id"] = gen.next("c");
                json nr = json::array();
                if (con.contains("refs") && con["refs"].is_array())
                    for (const json& h : con["refs"]) nr.push_back(remap_handle(h, eid_map));
                con["refs"] = nr;
            }
}

// ops.py::_append_feature — append honoring the rollback bar.
static void append_feature(json& doc, json feat) {
    if (!doc.contains("features") || !doc["features"].is_array()) doc["features"] = json::array();
    json& feats = doc["features"];
    const std::string rb = doc.contains("rollback_after") && doc["rollback_after"].is_string()
                               ? doc["rollback_after"].get<std::string>() : std::string();
    if (rb == "start") {
        doc["rollback_after"] = feat["id"];
        feats.insert(feats.begin(), std::move(feat));
        return;
    }
    if (!rb.empty()) {
        int bar_pos = -1;
        for (std::size_t i = 0; i < feats.size(); ++i)
            if (feats[i].value("id", std::string()) == rb) { bar_pos = static_cast<int>(i); break; }
        if (bar_pos >= 0) {
            doc["rollback_after"] = feat["id"];
            feats.insert(feats.begin() + bar_pos + 1, std::move(feat));
            return;
        }
    }
    feats.push_back(std::move(feat));
}

// ops.py::_paste_features — re-id every bundled feature, resolve refs, append. Returns
// (ph_to_fid, new_ids in dependency-first order). When `derived`, stamp derived_from.
static std::pair<std::map<std::string, std::string>, std::vector<std::string>>
paste_features(json& doc, const json& bundle, IdGen& gen, bool derived,
               const std::string& group, const json& stamp_extra) {
    const json& order = bundle["feature_order"];
    const json& feats = bundle["features"];
    const json source_ids = bundle.contains("source_ids") ? bundle["source_ids"] : json::object();
    const std::string grp = group.empty() ? new_group_id() : group;

    std::map<std::string, std::string> ph_to_fid;
    for (const json& ph : order) ph_to_fid[ph.get<std::string>()] = gen.next("f");

    std::vector<std::string> new_ids;
    for (const json& phj : order) {
        const std::string ph = phj.get<std::string>();
        const json& src = feats[ph];
        const std::string new_fid = ph_to_fid[ph];
        json feat = new_feature_envelope(src, new_fid);
        feat["refs"] = resolve_paste_refs(src.contains("refs") ? src["refs"] : json::object(),
                                          ph_to_fid, bundle, doc);
        if (feat.value("type", std::string()) == "sketch") reid_pasted_sketch(feat, gen);
        if (derived) {
            json stamp = {
                {"doc_id", bundle.contains("source_doc_id") ? bundle["source_doc_id"] : json(nullptr)},
                {"doc_name", bundle.contains("source_doc_name") ? bundle["source_doc_name"] : json(nullptr)},
                {"feature", ph},
                {"source_feature", source_ids.contains(ph) ? source_ids[ph] : json(nullptr)},
                {"group", grp},
            };
            if (stamp_extra.is_object()) stamp.update(stamp_extra);
            feat["derived_from"] = stamp;
        }
        append_feature(doc, feat);
        new_ids.push_back(new_fid);
    }
    return {ph_to_fid, new_ids};
}

// ops.py::_bundle_or_invalid — validate the inbound bundle shape.
static json bundle_or_invalid(const json& op, std::size_t index) {
    if (!op.contains("bundle") || !op["bundle"].is_object())
        throw OpError("invalid_op", "paste requires a 'bundle' object", {{"index", index}});
    const json& b = op["bundle"];
    if (b.value("kind", std::string()) != "aicad.feature_bundle/1")
        throw OpError("invalid_op", "bundle.kind must be 'aicad.feature_bundle/1'", {{"index", index}});
    if (!b.contains("feature_order") || !b["feature_order"].is_array() || b["feature_order"].empty())
        throw OpError("invalid_op", "bundle.feature_order must be a non-empty list", {{"index", index}});
    if (!b.contains("features") || !b["features"].is_object())
        throw OpError("invalid_op", "bundle.features must be an object", {{"index", index}});
    for (const json& ph : b["feature_order"]) {
        const std::string p = ph.get<std::string>();
        if (!b["features"].contains(p) || !b["features"][p].is_object())
            throw OpError("invalid_op", "bundle.features is missing feature for '" + p + "'",
                          {{"index", index}});
    }
    if (!b.contains("root") ||
        std::find(b["feature_order"].begin(), b["feature_order"].end(), b["root"]) ==
            b["feature_order"].end())
        throw OpError("invalid_op", "bundle.root must appear in feature_order", {{"index", index}});
    return b;
}

static void op_copy_feature(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    (void)gen;
    const std::string fid = op.value("id", std::string());
    bool inc = true;
    if (op.contains("include_dependencies")) {
        if (!op["include_dependencies"].is_boolean())
            throw OpError("invalid_op", "copy_feature.include_dependencies must be a bool",
                          {{"index", idx}});
        inc = op["include_dependencies"].get<bool>();
    }
    if (find_feature_c(doc, fid) == nullptr)
        throw OpError("invalid_op", "copy_feature: '" + fid + "' not found", {{"index", idx}});
    json bundle = build_feature_bundle(doc, fid, inc);
    id_map["$bundle"] = bundle;
    id_map["$bundle:" + std::to_string(idx)] = bundle;
}

static void op_paste_feature(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    const json bundle = bundle_or_invalid(op, idx);
    auto pr = paste_features(doc, bundle, gen, /*derived=*/false, "", json(nullptr));
    id_map["$" + std::to_string(idx)] = pr.first[bundle["root"].get<std::string>()];
    for (std::size_t k = 0; k < pr.second.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = pr.second[k];
}

static void op_paste_feature_as_derived(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json bundle = bundle_or_invalid(op, idx);
    if (op.contains("source_doc_id") && !op["source_doc_id"].is_null() &&
        (!bundle.contains("source_doc_id") || bundle["source_doc_id"].is_null()))
        bundle["source_doc_id"] = op["source_doc_id"];
    auto pr = paste_features(doc, bundle, gen, /*derived=*/true, "", json(nullptr));
    id_map["$" + std::to_string(idx)] = pr.first[bundle["root"].get<std::string>()];
    for (std::size_t k = 0; k < pr.second.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = pr.second[k];
}

// ops.py::_shift_entity_any — deep-copy a sketch entity of ANY type shifted by (dx, dy)
// (id/construction stripped — the caller restamps them). Translates every point-shaped field.
static json shift_entity_any(const json& src, double dx, double dy) {
    auto shift_pt = [&](const json& p) -> json {
        if (p.is_array() && p.size() == 2 && p[0].is_number() && p[1].is_number())
            return json::array({p[0].get<double>() + dx, p[1].get<double>() + dy});
        return p;
    };
    json out = json::object();
    for (auto it = src.begin(); it != src.end(); ++it)
        if (it.key() != "id" && it.key() != "construction") out[it.key()] = it.value();
    for (const char* key : {"p", "p1", "p2", "center", "vertex", "focus", "apex", "p0"})
        if (out.contains(key)) out[key] = shift_pt(out[key]);
    if (out.contains("points") && out["points"].is_array()) {
        json pts = json::array();
        for (const json& p : out["points"]) pts.push_back(shift_pt(p));
        out["points"] = pts;
    }
    return out;
}

// ops.py::_op_sketch_paste_entities (Wave 4B) — paste a bundle of sketch entities (+ their
// constraints) into `sketch`, shifted by (offset_x, offset_y), with FRESH ids. Constraints
// internal to the pasted set are kept (handles re-pointed); constraints reaching OUTSIDE the
// set are DROPPED. Records the first new entity id under $<index> and the rest under $<index>#k.
static void op_sketch_paste_entities(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map) {
    json& sk = require_sketch_feature(doc, op, id_map);
    if (!op.contains("entities_bundle") || !op["entities_bundle"].is_object())
        throw OpError("invalid_op", "sketch_paste_entities requires an 'entities_bundle' object",
                      {{"index", idx}});
    const json& eb = op["entities_bundle"];
    if (!eb.contains("entities") || !eb["entities"].is_array() || eb["entities"].empty())
        throw OpError("invalid_op", "entities_bundle.entities must be a non-empty list",
                      {{"index", idx}});
    const json src_cons = eb.contains("constraints") ? eb["constraints"] : json::array();
    if (!src_cons.is_array())
        throw OpError("invalid_op", "entities_bundle.constraints must be a list", {{"index", idx}});
    if (!op.contains("offset_x") || !op["offset_x"].is_number())
        throw OpError("invalid_op", "sketch_paste_entities requires a numeric 'offset_x'",
                      {{"index", idx}});
    if (!op.contains("offset_y") || !op["offset_y"].is_number())
        throw OpError("invalid_op", "sketch_paste_entities requires a numeric 'offset_y'",
                      {{"index", idx}});
    const double dx = op["offset_x"].get<double>(), dy = op["offset_y"].get<double>();

    std::map<std::string, std::string> eid_map;
    std::vector<json> new_entities;
    for (const json& src : eb["entities"]) {
        if (!src.is_object() || !src.contains("id") || !src["id"].is_string())
            throw OpError("invalid_op", "entities_bundle.entities: each entity needs an 'id'",
                          {{"index", idx}});
        const std::string neid = gen.next("e");
        eid_map[src["id"].get<std::string>()] = neid;
        json geom = shift_entity_any(src, dx, dy);
        geom["id"] = neid;
        geom["construction"] = src.value("construction", false);
        new_entities.push_back(geom);
    }
    for (const json& ne : new_entities) sk["params"]["entities"].push_back(ne);

    // Keep only constraints whose handles ALL land inside the pasted set (drop external/origin).
    // Linked rotations must also include their master: remap both constraint ids together,
    // never leave a pasted follower attached to the source sketch's master.
    json& cons = sk["params"]["constraints"];
    std::vector<json> internal;
    std::set<std::string> internal_ids;
    for (const json& con : src_cons) {
        if (!con.is_object()) continue;
        const json handles = con.contains("refs") ? con["refs"] : json::array();
        bool all_in = handles.is_array() && !handles.empty();
        if (all_in)
            for (const json& h : handles)
                if (!(h.is_string() && eid_map.count(handle_base(h.get<std::string>())))) {
                    all_in = false;
                    break;
                }
        if (!all_in) continue;
        internal.push_back(con);
        if (con.contains("id") && con["id"].is_string())
            internal_ids.insert(con["id"].get<std::string>());
    }
    std::map<std::string, std::string> cid_map;
    for (const json& con : internal) {
        if (con.contains("angle_ref") && (!con["angle_ref"].is_string() ||
            !internal_ids.count(con["angle_ref"].get<std::string>()))) continue;
        if (con.contains("id") && con["id"].is_string())
            cid_map[con["id"].get<std::string>()] = gen.next("c");
    }
    for (const json& con : internal) {
        if (con.contains("angle_ref") && (!con["angle_ref"].is_string() ||
            !cid_map.count(con["angle_ref"].get<std::string>()))) continue;
        json nc = con;
        const std::string old_id = con.value("id", std::string());
        nc["id"] = cid_map.count(old_id) ? cid_map.at(old_id) : gen.next("c");
        if (nc.contains("angle_ref"))
            nc["angle_ref"] = cid_map.at(nc["angle_ref"].get<std::string>());
        json refs = json::array();
        for (const json& h : con["refs"]) refs.push_back(remap_handle(h, eid_map));
        nc["refs"] = std::move(refs);
        cons.push_back(std::move(nc));
    }

    std::vector<std::string> new_ids;
    for (const json& ne : new_entities) new_ids.push_back(ne["id"].get<std::string>());
    id_map["$" + std::to_string(idx)] = new_ids.empty() ? json("") : json(new_ids[0]);
    for (std::size_t k = 1; k < new_ids.size(); ++k)
        id_map["$" + std::to_string(idx) + "#" + std::to_string(k)] = new_ids[k];
}

// ops.py::refresh_derived_group — splice a FRESH source bundle over an existing derived
// group IN PLACE (ids + tree positions preserved). Returns {refreshed, added, stale}.
static json refresh_derived_group(json& doc, const std::string& group, const json& bundle, IdGen& gen) {
    const json& order = bundle["feature_order"];
    const json& feats = bundle["features"];
    const json source_ids = bundle.contains("source_ids") ? bundle["source_ids"] : json::object();
    const json grp_doc_id = bundle.contains("source_doc_id") ? bundle["source_doc_id"] : json(nullptr);
    const json grp_doc_name = bundle.contains("source_doc_name") ? bundle["source_doc_name"] : json(nullptr);

    std::vector<std::string> member_ids;
    std::map<std::string, std::string> by_source;  // source_feature -> existing target id
    if (doc.contains("features") && doc["features"].is_array())
        for (const json& f : doc["features"]) {
            if (!f.is_object()) continue;
            if (!f.contains("derived_from") || !f["derived_from"].is_object()) continue;
            const json& df = f["derived_from"];
            if (df.value("group", std::string()) != group) continue;
            const std::string fid = f.value("id", std::string());
            member_ids.push_back(fid);
            if (df.contains("source_feature") && df["source_feature"].is_string()) {
                const std::string sf = df["source_feature"].get<std::string>();
                if (!by_source.count(sf)) by_source[sf] = fid;
            }
        }

    std::map<std::string, std::string> ph_to_fid;
    std::map<std::string, bool> ph_is_new;
    for (const json& phj : order) {
        const std::string ph = phj.get<std::string>();
        const std::string src_fid =
            (source_ids.contains(ph) && source_ids[ph].is_string()) ? source_ids[ph].get<std::string>() : "";
        auto it = (!src_fid.empty()) ? by_source.find(src_fid) : by_source.end();
        if (it != by_source.end()) {
            ph_to_fid[ph] = it->second;
            ph_is_new[ph] = false;
        } else {
            ph_to_fid[ph] = gen.next("f");
            ph_is_new[ph] = true;
        }
    }

    json refreshed = json::array(), added = json::array();
    for (const json& phj : order) {
        const std::string ph = phj.get<std::string>();
        const json& src = feats[ph];
        const std::string target_fid = ph_to_fid[ph];
        json stamp = {
            {"doc_id", grp_doc_id}, {"doc_name", grp_doc_name}, {"feature", ph},
            {"source_feature", source_ids.contains(ph) ? source_ids[ph] : json(nullptr)},
            {"group", group},
        };
        if (ph_is_new[ph]) {
            json feat = new_feature_envelope(src, target_fid);
            feat["refs"] = resolve_paste_refs(src.contains("refs") ? src["refs"] : json::object(),
                                              ph_to_fid, bundle, doc);
            if (feat.value("type", std::string()) == "sketch") reid_pasted_sketch(feat, gen);
            feat["derived_from"] = stamp;
            append_feature(doc, feat);
            added.push_back(target_fid);
        } else {
            json* existing = find_feature(doc, target_fid);
            json rebuilt = new_feature_envelope(src, target_fid);
            rebuilt["refs"] = resolve_paste_refs(src.contains("refs") ? src["refs"] : json::object(),
                                                 ph_to_fid, bundle, doc);
            if (rebuilt.value("type", std::string()) == "sketch") reid_pasted_sketch(rebuilt, gen);
            rebuilt["name"] = existing->value("name", rebuilt.value("name", std::string()));
            *existing = rebuilt;
            (*existing)["derived_from"] = stamp;
            existing->erase("derived_stale");
            refreshed.push_back(target_fid);
        }
    }

    std::set<std::string> fresh_sources;
    for (const json& phj : order) {
        const std::string ph = phj.get<std::string>();
        if (source_ids.contains(ph) && source_ids[ph].is_string())
            fresh_sources.insert(source_ids[ph].get<std::string>());
    }
    std::set<std::string> refreshed_set;
    for (const json& r : refreshed) refreshed_set.insert(r.get<std::string>());
    json stale = json::array();
    for (const std::string& mid : member_ids) {
        if (refreshed_set.count(mid)) continue;
        json* f = find_feature(doc, mid);
        if (!f) continue;
        std::string sf;
        if (f->contains("derived_from") && (*f)["derived_from"].is_object() &&
            (*f)["derived_from"].contains("source_feature") &&
            (*f)["derived_from"]["source_feature"].is_string())
            sf = (*f)["derived_from"]["source_feature"].get<std::string>();
        if (!fresh_sources.count(sf)) {
            (*f)["derived_stale"] = {{"reason", "source_feature_deleted"},
                                     {"source_feature", sf.empty() ? json(nullptr) : json(sf)},
                                     {"doc_id", grp_doc_id}, {"doc_name", grp_doc_name}};
            stale.push_back(mid);
        }
    }
    return json{{"refreshed", refreshed}, {"added", added}, {"stale", stale}};
}

// session.py::_resolve_source_session — find the live source session for a derived link's
// source_doc_id, matching BOTH the registry key (session.doc_id) and the doc's internal id.
// Caller holds a DocLock. Acquires the source doc via multi-lock (sorted) so the returned
// pointer is safe for the rest of the RAII scope. Returns nullptr if closed/absent.
static Session* resolve_source_session(const json& src_doc_id) {
    if (src_doc_id.is_null()) return nullptr;
    std::string key;
    if (src_doc_id.is_string()) {
        key = src_doc_id.get<std::string>();
        if (pin_session(key)) {
            if (!t_current_doc_lock) return nullptr;
            try {
                return &t_current_doc_lock->acquire(key);
            } catch (...) {
                return nullptr;
            }
        }
    }
    // Match against each open session's internal doc["id"] (may differ from map key).
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> reg(g_registry_mtx);
        for (const auto& kv : g_sessions) ids.push_back(kv.first);
    }
    for (const std::string& id : ids) {
        if (!t_current_doc_lock) return nullptr;
        try {
            Session& s = t_current_doc_lock->acquire(id);
            if (s.doc.is_object() &&
                (s.doc.contains("id") ? s.doc["id"] : json(nullptr)) == src_doc_id)
                return &s;
        } catch (...) {
            continue;
        }
    }
    return nullptr;
}

// session.py::_group_root_source — the source feature to re-bundle a group from: the member
// whose closure (transitively) covers the most of the group's source features.
static std::string group_root_source(const json& rec, const json& source_doc) {
    std::vector<std::string> src_ids;
    for (const json& m : rec["members"])
        if (m.contains("source_feature") && m["source_feature"].is_string())
            src_ids.push_back(m["source_feature"].get<std::string>());
    if (src_ids.empty()) return "";
    std::set<std::string> src_set(src_ids.begin(), src_ids.end());
    std::string best;
    std::pair<int, int> best_key{-1, -1};
    for (const std::string& cand : src_ids) {
        if (find_feature_c(source_doc, cand) == nullptr) continue;
        std::set<std::string> closure;
        try {
            closure = feature_refs_closure(source_doc, cand).second;
        } catch (...) {
            continue;
        }
        int inter = 0;
        for (const std::string& x : src_set)
            if (closure.count(x)) ++inter;
        std::pair<int, int> key{inter, static_cast<int>(closure.size())};
        if (key > best_key) {
            best_key = key;
            best = cand;
        }
    }
    return best;
}

// session.py::_mark_group_stale — stamp derived_stale on every member of `group`.
static json mark_group_stale(Session& s, const std::string& group, const std::string& reason,
                      const json& detail) {
    json marked = json::array();
    if (!s.doc.contains("features") || !s.doc["features"].is_array()) return marked;
    for (json& f : s.doc["features"]) {
        if (!f.is_object()) continue;
        if (!f.contains("derived_from") || !f["derived_from"].is_object()) continue;
        if (f["derived_from"].value("group", std::string()) != group) continue;
        json st = {{"reason", reason}};
        if (detail.is_object()) st.update(detail);
        f["derived_stale"] = st;
        marked.push_back(f.contains("id") ? f["id"] : json(nullptr));
    }
    return marked;
}

// Short SIDs may collide. A complete query fingerprint can disambiguate them,
// but topology ordinals and partial/fuzzy fingerprints never select a finish.

std::string appearance_face_sid(const json& face) {
    if (face.is_object() && face.contains("kind") && face["kind"] != "face")
        throw OpError("invalid_op", "set_appearance: selector kind must be face");
    const json sid = face.is_object() ? face.value("sid", json()) : face;
    if (!sid.is_string())
        throw OpError("invalid_op", "set_appearance: faces require face SIDs or selectors with sid");
    const auto value = sid.get<std::string>();
    if (value.size() != 7 || value[0] != 'F' ||
        !std::all_of(value.begin() + 1, value.end(),
                     [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
        throw OpError("invalid_op", "set_appearance: invalid face SID '" + value + "'");
    return value;
}

FaceAppearanceChange parse_face_appearance_change(const json& doc, const json& op) {
    if (doc.value("schema", std::string()) != "aicad.part/1")
        throw OpError("invalid_op", "set_appearance: assign face finishes in the source part");
    FaceAppearanceChange change;
    change.body = op.value("id", std::string());
    const auto& id = change.body;
    if (id.size() < 2 || id[0] != 'b' || id[1] < '1' || id[1] > '9' ||
        !std::all_of(id.begin() + 2, id.end(), [](char c) { return c >= '0' && c <= '9'; }))
        throw OpError("invalid_op", "set_appearance: faces require a part body id such as b1");
    if (!op["faces"].is_array() || op["faces"].empty())
        throw OpError("invalid_op", "set_appearance: faces must be a nonempty explicit list");
    if (!op.contains("color"))
        throw OpError("invalid_op", "set_appearance: faces require explicit RGB or null to clear");
    if (!op["color"].is_null()) {
        if (!op["color"].is_array() || op["color"].size() != 3)
            throw OpError("invalid_op", "set_appearance: face color must be three finite numbers");
        auto number = [](const json& value) {
            if (!value.is_number() || !std::isfinite(value.get<double>()))
                throw OpError("invalid_op", "set_appearance: appearance values must be finite numbers");
            return std::clamp(value.get<double>(), 0.0, 1.0);
        };
        json color = json::array();
        for (const auto& value : op["color"]) color.push_back(number(value));
        change.appearance = {{"color", std::move(color)}};
        for (const char* finish : {"metallic", "roughness"})
            if (op.contains(finish)) change.appearance[finish] = number(op[finish]);
    }
    change.faces.reserve(op["faces"].size());
    for (const auto& face : op["faces"]) {
        const auto sid = appearance_face_sid(face);
        bool geometric = false;
        for (const char* field : {"surf", "centroid", "axis", "area_or_len", "normal",
                                  "side", "concavity", "radius"})
            geometric = geometric || face.contains(field);
        if (!geometric) {
            change.faces.emplace_back(sid);
            continue;
        }
        json selector;
        for (const char* field : {"kind", "surf", "centroid", "axis", "area_or_len",
                                  "normal", "side", "concavity", "radius", "sid"}) {
            if (!face.contains(field))
                throw OpError("invalid_op", "set_appearance: pass a complete query_geometry face fingerprint");
            selector[field] = face[field];
        }
        change.faces.push_back(std::move(selector));
    }
    return change;
}

// ------------------------------------------------------------ sketch3d atomic appends
// The sketch3d tools used to read a feature's whole entities / constraints / external_refs
// list, extend it and write it back with edit_feature, so two agents editing one sketch3d
// lost each other's additions. These ops append to the LIVE tree inside apply_ops (one
// DocLock, batches applied in sequence), so concurrent edits compose. Ids are minted here:
// e<N> / c<N> per sketch (continuing its highest number), x<N> doc-wide via IdGen. Payloads
// are validated by validate_document at the end of the batch — the same
// validate_sketch3d_params edit_feature is held to — and a malformed payload is refused
// naming the offending index/field, never dropped.

static json& require_sketch3d_feature(json& doc, const json& op, const json& id_map,
                               const std::string& kind) {
    json ref = op.contains("sketch") ? op["sketch"] : json();
    resolve_placeholders_deep(ref, id_map);
    if (!ref.is_string() || ref.get<std::string>().empty())
        throw OpError("invalid_op", kind + ": 'sketch' must be a sketch3d feature id");
    const std::string fid = ref.get<std::string>();
    json* f = find_feature(doc, fid);
    if (!f) throw OpError("invalid_op", kind + ": no feature '" + fid + "'");
    const std::string type = f->value("type", std::string());
    if (type != "sketch3d")
        throw OpError("invalid_op", kind + ": feature '" + fid + "' is a " + type +
                      ", not a sketch3d (2D sketches use sketch_add_entity / sketch_add_constraint)");
    if (!f->contains("params") || !(*f)["params"].is_object()) (*f)["params"] = json::object();
    json& p = (*f)["params"];
    for (const char* key : {"entities", "constraints"}) {
        if (!p.contains(key)) p[key] = json::array();
        else if (!p[key].is_array())
            throw OpError("invalid_op", kind + ": sketch3d '" + fid + "' params." + key +
                          " is not a list");
    }
    return *f;
}

// Highest N among "<prefix>N" ids of a list of {id:...} objects (0 when none).
static int highest_numbered_id(const json& list, char prefix) {
    int hi = 0;
    for (const json& e : list) {
        if (!e.is_object() || !e.contains("id") || !e["id"].is_string()) continue;
        const std::string& id = e["id"].get_ref<const std::string&>();
        if (id.size() < 2 || id.size() > 9 || id[0] != prefix) continue;
        if (!std::all_of(id.begin() + 1, id.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;
        hi = std::max(hi, std::atoi(id.c_str() + 1));
    }
    return hi;
}

// The op's non-empty list payload `key`, copied with batch placeholders resolved.
static json sketch3d_payload_list(const json& op, const char* key, const std::string& kind,
                           const char* shape, const json& id_map) {
    if (!op.contains(key) || !op[key].is_array() || op[key].empty())
        throw OpError("invalid_op", kind + ": '" + key + "' must be a non-empty list of " + shape);
    json list = op[key];
    resolve_placeholders_deep(list, id_map);
    return list;
}

// Record minted ids the way sketch_add_entity does: $<index> first, $<index>#k the rest.
static void record_minted_ids(json& id_map, std::size_t idx, const std::vector<std::string>& ids) {
    for (std::size_t k = 0; k < ids.size(); ++k)
        id_map["$" + std::to_string(idx) + (k ? "#" + std::to_string(k) : std::string())] = ids[k];
}

// `$N.p2` / `$N#k` constraint refs name an entity minted earlier in this batch.
static void resolve_sketch3d_ref(json& ref, const json& id_map, const std::string& where) {
    if (!ref.is_string()) return;  // the validator names a non-string handle
    const std::string s = ref.get<std::string>();
    if (s.empty() || s[0] != '$') return;
    const auto dot = s.find('.');
    const std::string base = s.substr(0, dot);
    if (!id_map.contains(base) || !id_map[base].is_string())
        throw OpError("invalid_op", where + ": placeholder '" + base +
                      "' does not name an entity minted earlier in this batch");
    ref = id_map[base].get<std::string>() + (dot == std::string::npos ? "" : s.substr(dot));
}

static void op_sketch3d_add_entities(json& doc, const json& op, std::size_t idx, json& id_map) {
    const std::string kind = "sketch3d_add_entities";
    json& sk = require_sketch3d_feature(doc, op, id_map, kind);
    const std::string fid = sk.value("id", std::string());
    json fresh = sketch3d_payload_list(op, "entities", kind,
                                       "sketch3d entities ({type, p/p1/p2/pm/points, ...})", id_map);
    json& ents = sk["params"]["entities"];
    int next = highest_numbered_id(ents, 'e');
    std::set<std::string> used;
    for (const json& e : ents)
        if (e.is_object() && e.contains("id") && e["id"].is_string())
            used.insert(e["id"].get<std::string>());
    std::vector<std::string> minted;
    for (std::size_t i = 0; i < fresh.size(); ++i) {
        const std::string where = kind + ": entities[" + std::to_string(i) + "]";
        json ent = std::move(fresh[i]);
        if (!ent.is_object()) throw OpError("invalid_op", where + " must be an object {type, ...}");
        unwrap_value_scalars(ent);
        std::string id;
        if (ent.contains("id") && !ent["id"].is_null()) {
            if (!ent["id"].is_string())
                throw OpError("invalid_op", where + ".id must be a string like \"e4\"");
            id = ent["id"].get<std::string>();
        }
        if (id.empty()) id = "e" + std::to_string(++next);
        else next = std::max(next, highest_numbered_id(json::array({json{{"id", id}}}), 'e'));
        if (!used.insert(id).second)
            throw OpError("invalid_op", where + ".id: '" + id + "' already exists in sketch3d '" +
                          fid + "' — omit id to have one minted");
        ent["id"] = id;
        if (!ent.contains("construction")) ent["construction"] = false;
        ents.push_back(std::move(ent));
        minted.push_back(id);
    }
    record_minted_ids(id_map, idx, minted);
}

static void op_sketch3d_add_constraints(json& doc, const json& op, std::size_t idx, json& id_map) {
    const std::string kind = "sketch3d_add_constraints";
    json& sk = require_sketch3d_feature(doc, op, id_map, kind);
    const std::string fid = sk.value("id", std::string());
    json fresh = sketch3d_payload_list(op, "constraints", kind,
                                       "sketch3d constraints ({type, refs, value?, ...})", id_map);
    json& cons = sk["params"]["constraints"];
    int next = highest_numbered_id(cons, 'c');
    std::set<std::string> used;
    for (const json& c : cons)
        if (c.is_object() && c.contains("id") && c["id"].is_string())
            used.insert(c["id"].get<std::string>());
    std::vector<std::string> minted;
    for (std::size_t i = 0; i < fresh.size(); ++i) {
        const std::string where = kind + ": constraints[" + std::to_string(i) + "]";
        json c = std::move(fresh[i]);
        if (!c.is_object() || !c.contains("type") || !c["type"].is_string() ||
            c["type"].get<std::string>().empty())
            throw OpError("invalid_op", where + " must be an object with a string 'type'");
        if (c.contains("refs")) {
            if (!c["refs"].is_array())
                throw OpError("invalid_op", where + ".refs must be a list of handles");
            for (json& r : c["refs"]) resolve_sketch3d_ref(r, id_map, where + ".refs");
        }
        // Dimensions are stored {value, expr} (the validator and solver read that form).
        if (c.contains("value") && c["value"].is_number())
            c["value"] = json{{"value", c["value"]}, {"expr", nullptr}};
        std::string id;
        if (c.contains("id") && !c["id"].is_null()) {
            if (!c["id"].is_string())
                throw OpError("invalid_op", where + ".id must be a string like \"c4\"");
            id = c["id"].get<std::string>();
        }
        if (id.empty()) id = "c" + std::to_string(++next);
        else next = std::max(next, highest_numbered_id(json::array({json{{"id", id}}}), 'c'));
        if (!used.insert(id).second)
            throw OpError("invalid_op", where + ".id: '" + id + "' already exists in sketch3d '" +
                          fid + "' — omit id to have one minted");
        c["id"] = id;
        cons.push_back(std::move(c));
        minted.push_back(id);
    }
    record_minted_ids(id_map, idx, minted);
}

static void op_sketch3d_add_external_ref(json& doc, const json& op, std::size_t idx, IdGen& gen,
                                  json& id_map) {
    const std::string kind = "sketch3d_add_external_ref";
    json& sk = require_sketch3d_feature(doc, op, id_map, kind);
    const std::string fid = sk.value("id", std::string());
    if (!op.contains("ref") || !op["ref"].is_object())
        throw OpError("invalid_op", kind + ": 'ref' must be an object {source:{kind:\"vertex\", selector:{...}}}");
    json ref = op["ref"];
    resolve_placeholders_deep(ref, id_map);
    if (!ref.contains("source") || !ref["source"].is_object() || !ref["source"].contains("kind") ||
        !ref["source"]["kind"].is_string())
        throw OpError("invalid_op", kind + ": ref.source must be an object with a string 'kind'");
    json& p = sk["params"];
    if (!p.contains("external_refs")) p["external_refs"] = json::array();
    else if (!p["external_refs"].is_array())
        throw OpError("invalid_op", kind + ": sketch3d '" + fid + "' params.external_refs is not a list");
    json& refs = p["external_refs"];
    std::string id;
    if (ref.contains("id") && !ref["id"].is_null()) {
        if (!ref["id"].is_string())
            throw OpError("invalid_op", kind + ": ref.id must be a string like \"x3\"");
        id = ref["id"].get<std::string>();
    }
    if (id.empty()) id = gen.next("x");
    else gen.note(id);
    for (const json& e : refs)
        if (e.is_object() && e.value("id", std::string()) == id)
            throw OpError("invalid_op", kind + ": ref.id '" + id + "' already exists in sketch3d '" +
                          fid + "' — omit id to have one minted");
    ref["id"] = id;
    if (!ref.contains("stale")) ref["stale"] = true;  // refreshed by the batch's external-ref pass
    refs.push_back(std::move(ref));
    id_map["$" + std::to_string(idx)] = id;
}

// ---- document-metadata ops: set_suppressed, rename, set_units, set_material, set_appearance,
// eq_set, eq_delete. Each validates its own input and throws OpError. They used to default
// every missing or mistyped field — a missing `value` UNSUPPRESSED the feature, a bare
// `rename` or `set_appearance` answered ok having changed nothing, a bad `color` leaked a
// raw type_error — so an op that did nothing, or the opposite of what was asked, reported
// success.

static double clamp01(double x) { return x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x); }

static bool is_blank_string(const json& v) {
    return !v.is_string() || v.get_ref<const std::string&>().find_first_not_of(" \t\r\n") == std::string::npos;
}

// The `id` an op addresses, placeholders resolved.
static std::string op_target_id(const json& op, const json& id_map, const char* what) {
    json target = op.contains("id") ? op["id"] : json();
    resolve_placeholders_deep(target, id_map);
    if (is_blank_string(target))
        throw OpError("invalid_op", std::string(what) + " needs the target `id` (e.g. \"f3\")");
    return target.get<std::string>();
}

static void op_set_suppressed(json& doc, const json& op, const json& id_map) {
    // `value` is the whole instruction. It used to default to false, so the natural
    // `suppressed:true` spelling answered ok and UNSUPPRESSED the feature.
    if (!op.contains("value") || !op["value"].is_boolean() || op.contains("suppressed"))
        throw OpError("invalid_op",
                      "set_suppressed needs value:true|false (it does not read `suppressed`): "
                      "{\"op\":\"set_suppressed\",\"id\":\"f3\",\"value\":true}");
    const bool value = op["value"].get<bool>();
    const std::string id = op_target_id(op, id_map, "set_suppressed");
    if (doc.value("schema", std::string()) == "aicad.asm/1") {
        bool found = false;
        for (json& c : doc["components"])
            if (c.value("id", std::string()) == id) {
                c["suppressed"] = value;
                found = true;
                break;
            }
        if (!found) throw OpError("invalid_op", "set_suppressed: component '" + id +
            "' not found in assembly; feature ids require a part document");
    } else {
        json* f = find_feature(doc, id);
        if (!f) throw OpError("invalid_op", "set_suppressed: feature '" + id +
            "' not found in part; component ids require an assembly document");
        (*f)["suppressed"] = value;
    }
}

static void op_rename(json& doc, const json& op, const json& id_map) {
    if (!op.contains("name") || is_blank_string(op["name"]))
        throw OpError("invalid_op",
                      "rename needs name:\"<new name>\" (a non-empty string): "
                      "{\"op\":\"rename\",\"id\":\"f1\",\"name\":\"BasePlate\"}");
    const std::string id = op_target_id(op, id_map, "rename");
    json* f = find_feature(doc, id);
    // An assembly renames its components (k<N>) the same way.
    if (!f && doc.value("schema", std::string()) == "aicad.asm/1" &&
        doc.contains("components") && doc["components"].is_array())
        for (json& c : doc["components"])
            if (c.is_object() && c.value("id", std::string()) == id) { f = &c; break; }
    if (!f)
        throw OpError("invalid_op", "rename: no feature" +
                      std::string(doc.value("schema", std::string()) == "aicad.asm/1"
                                      ? " or component" : "") + " '" + id + "'");
    (*f)["name"] = op["name"];
}

static void op_set_units(json& doc, const json& op) {
    for (auto it = op.begin(); it != op.end(); ++it)
        if (it.key() != "op" && it.key() != "system")
            throw OpError("invalid_op", "set_units takes only `system` (MMGS or IPS); got key '" +
                                            it.key() + "'");
    const std::string system = op.contains("system") && op["system"].is_string()
                                   ? op["system"].get<std::string>() : std::string();
    if (system != "MMGS" && system != "IPS")
        throw OpError("invalid_op",
                      "set_units needs system:\"MMGS\" (mm/g/s) or \"IPS\" (in/lb/s): "
                      "{\"op\":\"set_units\",\"system\":\"IPS\"}");
    if (!doc.contains("units") || !doc["units"].is_object()) doc["units"] = json::object();
    doc["units"]["system"] = system;
}

static void op_set_material(json& doc, const json& op) {
    for (auto it = op.begin(); it != op.end(); ++it) {
        const std::string& k = it.key();
        if (k != "op" && k != "key" && k != "id" && k != "identity_only")
            throw OpError("invalid_op",
                          "set_material reads only key (a registry material, or null to clear), "
                          "id (a body such as b1) and identity_only; got key '" + k + "'");
    }
    if (!op.contains("key") || !(op["key"].is_null() || op["key"].is_string()))
        throw OpError("invalid_op",
                      "set_material needs key:\"<registry material>\" (null clears it): "
                      "{\"op\":\"set_material\",\"key\":\"alu_6061\"}");
    if (op.contains("identity_only") && !op["identity_only"].is_boolean())
        throw OpError("invalid_op", "set_material: identity_only must be true or false");
    json material = nullptr;
    if (op["key"].is_string()) {
        const std::string key = op["key"].get<std::string>();
        if (is_blank_string(op["key"]))
            throw OpError("invalid_op", "set_material: key is empty; pass null to clear the material");
        // Mass, FEA and appearance all resolve the key through this registry. A key it has no
        // row for would silently weigh as 7.85 g/cm^3 steel, so it is refused unless the
        // caller says it is storing an identity the registry does not model (a custom alloy).
        if (!op.value("identity_only", false) && ::chudware::materials::available() &&
            ::chudware::materials::resolve_key(key).empty())
            throw OpError("invalid_op",
                          "set_material: '" + key + "' is not a material in the registry (use a "
                          "registry key or alias, e.g. alu_6061, steel_1018, steel_304_stainless, "
                          "ti_6al4v, brass_c360, abs, pla). For a designation the registry lacks, "
                          "add identity_only:true to store the name without solve properties; it "
                          "then has no density, so measure_part leaves its mass unweighed and says so.");
        material = json{{"key", key}};
    }
    if (doc.value("schema", std::string()) == "aicad.asm/1") {
        // An assembly has no material of its own: one stored on the assembly document used to
        // answer ok while mass, FEA and the look kept each component's source material (a
        // plain-STEP stand-in stayed 7.85 g/cm^3 steel). A component material is the only
        // assembly-level identity (doc_ops §40).
        const std::string id = op.contains("id") && op["id"].is_string()
                                   ? op["id"].get<std::string>() : std::string();
        json* target = nullptr;
        std::vector<std::string> ids;
        if (doc.contains("components") && doc["components"].is_array())
            for (json& c : doc["components"]) {
                const std::string cid = c.value("id", std::string());
                ids.push_back(cid);
                if (!id.empty() && cid == id) target = &c;
            }
        std::string listed;
        for (std::size_t i = 0; i < ids.size() && i < 12; ++i)
            listed += (i ? ", " : "") + ids[i];
        if (!target)
            throw OpError("invalid_op",
                          (id.empty() ? std::string("set_material on an assembly needs id:<component "
                                                    "id>")
                                      : "set_material: assembly has no component '" + id + "'") +
                              ". An assembly has no material of its own; a component material "
                              "overrides what its source part carries (a plain STEP or mesh "
                              "carries none). Components: " +
                              (listed.empty() ? std::string("(none)") : listed) +
                              ". To change a part's own material, set it in the source part.",
                          {{"reason", "assembly material needs a component"},
                           {"components", ids}});
        if (material.is_null()) target->erase("material");
        else (*target)["material"] = material;
        return;
    }
    if (op.contains("id") && !op["id"].is_null()) {
        if (doc.value("schema", std::string()) != "aicad.part/1")
            throw OpError("invalid_op", "set_material: assign assembly materials in the source part");
        const std::string id = op["id"].is_string() ? op["id"].get<std::string>() : std::string();
        if (id.size() < 2 || id[0] != 'b' || id[1] < '1' || id[1] > '9' ||
            !std::all_of(id.begin() + 2, id.end(), [](char c) { return c >= '0' && c <= '9'; }))
            throw OpError("invalid_op", "set_material: expected a part body id such as b1");
        if (!material.is_null()) {
            doc["body_materials"][id] = material;
        } else if (doc.contains("body_materials")) {
            doc["body_materials"].erase(id);
            if (doc["body_materials"].empty()) doc.erase("body_materials");
        }
    } else {
        doc["material"] = material;
        doc.erase("body_materials");
    }
}

// C26 body colour + C32-A RealView material (doc_ops.md). `id` is a body key ("b<ordinal>"
// for a part body, component id for assembly). A null `color` clears the body back to the
// default; a colour with metallic/roughness stores the {color,metallic,roughness} form,
// colour alone stores a bare [r,g,b]; metallic/roughness alone retune an existing entry.
// The batch bumps the revision, so the AICM re-bakes.
static void op_set_appearance(json& doc, const json& op) {
    if (!op.contains("id") || is_blank_string(op["id"]))
        throw OpError("invalid_op", "set_appearance: missing body id (\"b1\" for the first body)");
    const std::string id = op["id"].get<std::string>();
    if (op.contains("faces"))
        throw OpError("invalid_op", "set_appearance: face finishes require a final-part transaction");
    auto channel = [&](const char* key) -> std::optional<double> {
        if (!op.contains(key) || op[key].is_null()) return std::nullopt;
        if (!op[key].is_number())
            throw OpError("invalid_op", std::string("set_appearance: `") + key +
                                            "` must be a number in 0..1, got " + op[key].type_name());
        return clamp01(op[key].get<double>());
    };
    const std::optional<double> metallic = channel("metallic");
    const std::optional<double> roughness = channel("roughness");
    const bool clear = op.contains("color") && op["color"].is_null();
    std::optional<json> colour;
    if (op.contains("color") && !clear) {
        const json& c = op["color"];
        if (!c.is_array() || c.size() != 3 ||
            !std::all_of(c.begin(), c.end(), [](const json& v) { return v.is_number(); }))
            throw OpError("invalid_op",
                          std::string("set_appearance: `color` must be [r,g,b], three numbers in "
                                      "0..1 (null clears it); got ") + c.type_name());
        colour = json::array({clamp01(c[0].get<double>()), clamp01(c[1].get<double>()),
                              clamp01(c[2].get<double>())});
    }
    if (!clear && !colour && !metallic && !roughness)
        throw OpError("invalid_op",
                      "set_appearance changes nothing: pass color [r,g,b] (null clears the body "
                      "to the default), and/or metallic / roughness (0..1)");
    if (!doc.contains("appearances") || !doc["appearances"].is_object())
        doc["appearances"] = json::object();
    json& ap = doc["appearances"];
    if (clear) {
        ap.erase(id);  // clear to default
    } else if (colour) {
        if (metallic || roughness) {
            json val = json{{"color", *colour}};
            if (metallic) val["metallic"] = *metallic;
            if (roughness) val["roughness"] = *roughness;
            ap[id] = val;
        } else {
            ap[id] = *colour;  // bare [r,g,b]
        }
    } else {
        // Finish-only tweak on an existing entry: keep its colour, update the material.
        json val = ap.contains(id) && ap[id].is_object()
                       ? ap[id]
                       : json{{"color", ap.contains(id) && ap[id].is_array()
                                            ? ap[id]
                                            : json::array({0.71, 0.76, 0.82})}};
        if (metallic) val["metallic"] = *metallic;
        if (roughness) val["roughness"] = *roughness;
        ap[id] = val;
    }
    if (ap.empty()) doc.erase("appearances");
}

// Equation globals: a name (an identifier — the document validator enforces the grammar) and
// an expression string, or a bare number.
static std::string equation_name(const json& op, const char* what) {
    if (!op.contains("name") || is_blank_string(op["name"]))
        throw OpError("invalid_op", std::string(what) + " needs name:\"<equation name>\" (a non-empty string)");
    return op["name"].get<std::string>();
}

static void op_eq_set(json& doc, const json& op) {
    const std::string name = equation_name(op, "eq_set");
    std::string expr;
    if (op.contains("expr") && op["expr"].is_string()) expr = op["expr"].get<std::string>();
    else if (op.contains("expr") && op["expr"].is_number()) expr = op["expr"].dump();
    if (expr.find_first_not_of(" \t\r\n") == std::string::npos)
        throw OpError("invalid_op",
                      "eq_set needs expr: a non-empty string like \"2*Depth\" (or a plain number): "
                      "{\"op\":\"eq_set\",\"name\":\"Width\",\"expr\":\"2*Depth\"}");
    if (!doc.contains("equations") || !doc["equations"].is_object()) doc["equations"] = json::object();
    json& globals = doc["equations"]["globals"];
    if (!globals.is_array()) globals = json::array();
    for (json& g : globals)
        if (g.is_object() && g.contains("name") && g["name"] == name) {
            g["expr"] = expr;
            return;
        }
    globals.push_back({{"name", name}, {"expr", expr}});
}

static void op_eq_delete(json& doc, const json& op) {
    const std::string name = equation_name(op, "eq_delete");
    const bool has_globals = doc.contains("equations") && doc["equations"].is_object() &&
                             doc["equations"].contains("globals") && doc["equations"]["globals"].is_array();
    json kept = json::array();
    std::string existing;
    std::size_t listed = 0;
    if (has_globals)
        for (const json& g : doc["equations"]["globals"]) {
            const bool match = g.is_object() && g.contains("name") && g["name"] == name;
            if (!match) kept.push_back(g);
            if (g.is_object() && g.contains("name") && g["name"].is_string() && listed++ < 12)
                existing += (existing.empty() ? "" : ", ") + g["name"].get<std::string>();
        }
    if (!has_globals || kept.size() == doc["equations"]["globals"].size())
        throw OpError("invalid_op", "eq_delete: no equation named '" + name + "'" +
                                        (existing.empty() ? std::string(" (the document has no equations)")
                                                          : " (equations: " + existing + ")"));
    doc["equations"]["globals"] = std::move(kept);
}

// Dispatch one op against the working document.
void apply_one(json& doc, const json& op, std::size_t idx, IdGen& gen, json& id_map,
               json* conversion_reports, json* op_reports, bool reject_unknown) {
    if (!op.is_object() || !op.contains("op") || !op["op"].is_string())
        throw OpError("unsupported", "op[" + std::to_string(idx) + "]: missing 'op'",
                      {{"index", idx}});
    const std::string k = op["op"].get<std::string>();
    // All sketch mutation producers share this boundary, including inline drawing
    // relations, conversion, fillet/chamfer, mirror/pattern and pasted geometry.
    // Only new/promoted explicit intent settles auto constraints; deletion and
    // annotation placement remain ordinary edits and do not refill deleted constraints.
    std::string soft_sketch_id;
    std::map<std::string, json> explicit_constraints;
    json* feature = nullptr;
    if (k.rfind("sketch_", 0) == 0 && k != "sketch_fully_define" && op.contains("sketch"))
        feature = &require_sketch_feature(doc, op, id_map);
    else if (k == "edit_feature" && op.contains("params") && op["params"].is_object() &&
             op["params"].contains("constraints")) {
        json target = op.value("id", std::string());
        resolve_placeholders_deep(target, id_map);
        if (target.is_string()) {
            json* candidate = find_feature(doc, target.get<std::string>());
            if (candidate && candidate->value("type", std::string()) == "sketch")
                feature = candidate;
        }
    }
    if (feature && feature->contains("params") && (*feature)["params"].is_object() &&
        (*feature)["params"].contains("constraints") &&
        (*feature)["params"]["constraints"].is_array()) {
        const auto& constraints = (*feature)["params"]["constraints"];
        if (std::any_of(constraints.begin(), constraints.end(),
                        [](const json& c) { return c.value("auto", false); })) {
            soft_sketch_id = feature->at("id").get<std::string>();
            for (const auto& c : constraints) {
                if (c.value("auto", false)) continue;
                json intent = c;
                intent.erase("placement");
                explicit_constraints.emplace(c.at("id").get<std::string>(), std::move(intent));
            }
        }
    }

    if (k == "add_feature")              op_add_feature(doc, op, idx, gen, id_map, reject_unknown);
    else if (k == "scad_convert") {
        if (doc.value("schema", std::string()) != "aicad.part/1")
            throw OpError("invalid_op", "scad_convert requires a part document");
        const std::string direction = op.value("direction", std::string());
        if (direction == "to_code") {
            const double scale = op.value("mm_per_source_unit", 1.0);
            if (!std::isfinite(scale) || scale <= 0)
                throw OpError("invalid_op", "scad_convert: mm_per_source_unit must be finite and positive");
            const json projected = scad::project_native(doc, scale);
            if (!projected.value("ok", false))
                throw OpError("invalid_op", "scad_convert: native graph cannot be projected: " +
                              projected.value("report", json::object()).dump(), projected);
            const std::string id = gen.next("f");
            doc["features"] = json::array({json{{"id", id}, {"type", "scad"},
                {"name", "OpenSCAD"}, {"suppressed", false},
                {"params", projected.at("params")}, {"refs", json::object()}}});
            if (conversion_reports)
                conversion_reports->push_back({{"index", idx}, {"direction", direction},
                                               {"report", projected.at("report")}});
            id_map["$" + std::to_string(idx)] = id;
        } else if (direction == "to_native") {
            if (!doc.contains("features") || !doc["features"].is_array() ||
                doc["features"].size() != 1 ||
                doc["features"][0].value("type", std::string()) != "scad")
                throw OpError("invalid_op", "scad_convert: to_native requires exactly one managed SCAD feature");
            const json restored = scad::restore_native(doc["features"][0].at("params"));
            if (!restored.value("ok", false))
                throw OpError("invalid_op", "scad_convert: managed native graph cannot be restored: " +
                              restored.value("report", json::object()).dump(), restored);
            const json& original = restored.at("document");
            const json& metadata = doc["features"][0]["params"]["native_projection"]["document"];
            if (doc.value("equations", json::object()) != metadata.value("equations", json::object()))
                throw OpError("invalid_op", "scad_convert: equations changed since projection");
            doc["features"] = original.at("features");
            if (original.contains("equations")) doc["equations"] = original["equations"];
            if (conversion_reports)
                conversion_reports->push_back({{"index", idx}, {"direction", direction},
                                               {"report", restored.at("report")}});
        } else {
            throw OpError("invalid_op", "scad_convert: direction must be to_code or to_native");
        }
    }
    else if (k == "edit_feature")        op_edit_feature(doc, op, gen, id_map, reject_unknown);
    else if (k == "delete_feature")      op_delete_feature(doc, op);
    else if (k == "reorder_feature")     op_reorder_feature(doc, op, id_map);
    else if (k == "set_suppressed") {
        op_set_suppressed(doc, op, id_map);
    } else if (k == "set_folder") {
        // FeatureManager folder grouping ("Add Folder" / "Name & group" / "Remove from folder").
        // `folder` is a plain display-only tag on the feature (never affects geometry or rebuild);
        // an empty/absent value clears it. Kept alongside the feature so it round-trips on save.
        json* f = find_feature(doc, op.value("id", std::string()));
        if (!f) throw OpError("invalid_op", "set_folder: no feature '" +
                              op.value("id", std::string()) + "'");
        const std::string folder = op.value("folder", std::string());
        if (folder.empty()) f->erase("folder");
        else (*f)["folder"] = folder;
    } else if (k == "rename") {
        op_rename(doc, op, id_map);
    } else if (k == "set_units") {
        op_set_units(doc, op);
    } else if (k == "set_material") {
        op_set_material(doc, op);
    } else if (k == "set_appearance") {
        op_set_appearance(doc, op);
    } else if (k == "set_rollback") {
        // Only `after` places the bar; any other key used to fall through to "bar at the
        // end" and answer ok:true with nothing changed.
        for (auto it = op.begin(); it != op.end(); ++it)
            if (it.key() != "op" && it.key() != "after")
                throw OpError("invalid_op",
                              "set_rollback takes only `after` (the feature id the bar sits "
                              "after, or null for the end); got key '" + it.key() + "'",
                              {{"index", idx}});
        if (op.contains("after") && !op["after"].is_null()) {
            json after = op["after"];
            resolve_placeholders_deep(after, id_map);
            doc["rollback_after"] = std::move(after);
        }
        else doc.erase("rollback_after");
    } else if (k == "eq_set") {
        op_eq_set(doc, op);
    } else if (k == "eq_delete") {
        op_eq_delete(doc, op);
    } else if (k.rfind("asm_", 0) == 0 &&
             doc.value("schema", std::string()) != "aicad.asm/1")
        // G4 guard — asm_* ops on a PART document used to "succeed" by writing a
        // components[]/mates[] array the part compiler never reads: revision bumped,
        // geometry unchanged, no error. Reject loudly instead so the caller learns the
        // doc kind is wrong (create the doc with doc_new kind="assembly").
        throw OpError("invalid_op",
                      "op[" + std::to_string(idx) + "]: '" + k +
                          "' requires an ASSEMBLY document (aicad.asm/1); this is a part. "
                          "Create one with doc_new kind=\"assembly\" (MCP: new_assembly).",
                      {{"index", idx}, {"reason", "not an assembly document"}});
    else if (k == "asm_insert_component")       op_asm_insert_component(doc, op, idx, gen, id_map);
    else if (k == "asm_edit_component")         op_asm_edit_component(doc, op, idx);
    else if (k == "asm_delete_component")       op_asm_delete_component(doc, op, idx);
    else if (k == "asm_add_mate")               op_asm_add_mate(doc, op, idx, gen, id_map);
    else if (k == "asm_edit_mate")              op_asm_edit_mate(doc, op, idx);
    else if (k == "asm_delete_mate")            op_asm_delete_mate(doc, op, idx);
    else if (k == "asm_set_explode")            op_asm_set_explode(doc, op, idx);
    else if (k == "asm_explode_step")           op_asm_explode_step(doc, op, idx);
    else if (k == "asm_explode_auto")           op_asm_explode_auto(doc, op, idx);
    else if (k == "copy_feature")               op_copy_feature(doc, op, idx, gen, id_map);
    else if (k == "paste_feature")              op_paste_feature(doc, op, idx, gen, id_map);
    else if (k == "paste_feature_as_derived")   op_paste_feature_as_derived(doc, op, idx, gen, id_map);
    else if (k == "sketch_paste_entities")       op_sketch_paste_entities(doc, op, idx, gen, id_map);
    else if (k == "sketch3d_add_entities")      op_sketch3d_add_entities(doc, op, idx, id_map);
    else if (k == "sketch3d_add_constraints")   op_sketch3d_add_constraints(doc, op, idx, id_map);
    else if (k == "sketch3d_add_external_ref")  op_sketch3d_add_external_ref(doc, op, idx, gen, id_map);
    else if (!apply_sketch_op(k, doc, op, idx, gen, id_map, op_reports))
        throw OpError("unsupported", unknown_doc_op_message(idx, k),
                      {{"index", idx}, {"reason", "not ported"},
                       {"suggestions", suggest_doc_ops(k, 5)}});
    if (!soft_sketch_id.empty()) {
        json* current = find_feature(doc, soft_sketch_id);
        if (current && current->contains("params") && (*current)["params"].is_object() &&
            (*current)["params"].contains("constraints") &&
            (*current)["params"]["constraints"].is_array()) {
            json& sketch = (*current)["params"];
            const bool changed_intent = std::any_of(
                sketch["constraints"].begin(), sketch["constraints"].end(), [&](const json& c) {
                    if (c.value("auto", false)) return false;
                    json intent = c;
                    intent.erase("placement");
                    const auto it = explicit_constraints.find(c.at("id").get<std::string>());
                    return it == explicit_constraints.end() ||
                           (k == "edit_feature" && it->second != intent);
                });
            const bool edited_dimension = k == "sketch_set_dim" &&
                ((op.contains("value") && !op["value"].is_null()) ||
                 (op.contains("expr") && !op["expr"].is_null()));
            if (changed_intent || edited_dimension) {
                auto settled = chudware::sketch::settle_auto_constraints(sketch, env_from_doc(doc));
                for (auto& c : settled.sketch["constraints"])
                    if (!c.contains("id")) c["id"] = gen.next("c");
                if (op_reports && !settled.notes.empty())
                    op_reports->push_back({{"index", idx}, {"op", k}, {"sketch", soft_sketch_id},
                                           {"notes", settled.notes}, {"superseded", settled.superseded}});
                sketch = std::move(settled.sketch);
            }
        }
    }
}

}  // namespace session_detail

// Live derived re-pull — C++ port of engine.doc.session.refresh_derived (Wave 4C).
// Re-bundles each derived group's source feature (+ closure) from the LIVE source session
// and splices it back over the existing derived copies in place (ids + positions preserved).
// `id` empty == refresh every derived group; otherwise narrow to the group that feature `id`
// belongs to (a non-derived id is a clean invalid_op). Mutating: one undo snapshot + revision
// bump on any change. A closed source / deleted source feature leaves the group at last-good
// and stamps derived_stale (never crashes). Returns the ops-response + a `derived` summary.
json doc_refresh_derived(const std::string& doc_id, const std::string& id) {
    DocLock lk;
    Session& s = require_session(doc_id);

    // _derived_groups: group -> {source_doc_id, source_doc_name, members:[...]}, first-seen order.
    std::vector<std::string> group_order;
    std::map<std::string, json> groups;
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (const json& f : s.doc["features"]) {
            if (!f.is_object()) continue;
            if (!f.contains("derived_from") || !f["derived_from"].is_object()) continue;
            const json& df = f["derived_from"];
            if (!df.contains("group") || !df["group"].is_string()) continue;
            const std::string grp = df["group"].get<std::string>();
            if (!groups.count(grp)) {
                group_order.push_back(grp);
                groups[grp] = {{"group", grp},
                               {"source_doc_id", df.contains("doc_id") ? df["doc_id"] : json(nullptr)},
                               {"source_doc_name", df.contains("doc_name") ? df["doc_name"] : json(nullptr)},
                               {"members", json::array()}};
            }
            groups[grp]["members"].push_back(
                {{"id", f.contains("id") ? f["id"] : json(nullptr)},
                 {"source_feature", df.contains("source_feature") ? df["source_feature"] : json(nullptr)},
                 {"is_root", df.value("is_root", false)}});
        }

    if (!id.empty()) {
        const json* target = find_feature_c(s.doc, id);
        const json* df = (target && target->contains("derived_from") && (*target)["derived_from"].is_object())
                             ? &(*target)["derived_from"] : nullptr;
        std::string grp = (df && df->contains("group") && (*df)["group"].is_string())
                              ? (*df)["group"].get<std::string>() : "";
        if (grp.empty() || !groups.count(grp))
            throw OpError("invalid_op", "refresh_derived: feature '" + id + "' is not a derived feature",
                          {{"reason", "not derived"}, {"id", id}});
        std::vector<std::string> only{grp};
        std::map<std::string, json> narrowed{{grp, groups[grp]}};
        group_order = only;
        groups = narrowed;
    }

    if (groups.empty()) {
        CompileResult r = compile_session(s);
        json resp = ops_response(s, r, json::object(), /*with_tess=*/true);
        resp["derived"] = {{"groups", json::array()}, {"note", "no derived features in document"}};
        return resp;
    }

    // Snapshot once up front so the whole multi-group refresh is a SINGLE undo step.
    push_undo(s);
    IdGen gen(s.doc);
    json summaries = json::array();
    bool any_change = false;

    for (const std::string& grp : group_order) {
        const json& rec = groups[grp];
        const json src_doc_id = rec["source_doc_id"];
        Session* src = resolve_source_session(src_doc_id);
        if (src == nullptr) {
            json marked = mark_group_stale(s, grp, "source_doc_closed",
                                           {{"doc_id", src_doc_id}, {"doc_name", rec["source_doc_name"]}});
            any_change = any_change || !marked.empty();
            summaries.push_back({{"group", grp}, {"status", "source_doc_closed"},
                                 {"source_doc_id", src_doc_id}, {"stale", marked}});
            continue;
        }
        const std::string root_src = group_root_source(rec, src->doc);
        if (root_src.empty() || find_feature_c(src->doc, root_src) == nullptr) {
            json marked = mark_group_stale(s, grp, "source_feature_deleted",
                                           {{"doc_id", src_doc_id}, {"doc_name", rec["source_doc_name"]}});
            any_change = any_change || !marked.empty();
            summaries.push_back({{"group", grp}, {"status", "source_feature_deleted"},
                                 {"source_doc_id", src_doc_id}, {"stale", marked}});
            continue;
        }
        try {
            json bundle = build_feature_bundle(src->doc, root_src, /*include_dependencies=*/true);
            json res = refresh_derived_group(s.doc, grp, bundle, gen);
            any_change = true;
            json summ = {{"group", grp}, {"status", "refreshed"}, {"source_doc_id", src_doc_id}};
            summ.update(res);
            summaries.push_back(summ);
        } catch (const OpError& exc) {
            json marked = mark_group_stale(s, grp, "refresh_failed",
                                           {{"doc_id", src_doc_id}, {"error", exc.what()}});
            any_change = any_change || !marked.empty();
            summaries.push_back({{"group", grp}, {"status", "refresh_failed"},
                                 {"source_doc_id", src_doc_id}, {"error", exc.what()}, {"stale", marked}});
        }
    }

    // Validate the spliced doc; on failure ROLL BACK (pop our snapshot, restore) and raise.
    std::vector<std::string> errs = validate_document(s.doc);
    if (!errs.empty()) {
        const auto prior = materialize_history_entry(s.undo_stack.back());
        s.undo_stack.pop_back();
        s.doc = json::parse(prior);
        std::string joined;
        for (std::size_t i = 0; i < errs.size() && i < 5; ++i) {
            if (i) joined += "; ";
            joined += errs[i];
        }
        throw OpError("invalid_op", "refresh_derived produced an invalid document: " + joined,
                      {{"reason", errs.front()}, {"all_errors", errs}});
    }

    if (!any_change) {
        // Pure no-op: drop the snapshot we pushed and do NOT bump the revision.
        s.undo_stack.pop_back();
        CompileResult r = compile_session(s);
        json resp = ops_response(s, r, json::object(), /*with_tess=*/true);
        resp["derived"] = {{"groups", summaries}};
        return resp;
    }

    if (s.active_sketch) s.active_sketch->solve_state.reset();
    s.revision += 1;
    s.dirty = true;
    CompileResult r = compile_session(s);
    json resp = ops_response(s, r, json::object(), /*with_tess=*/true);
    resp["derived"] = {{"groups", summaries}};
    return resp;
}

}  // namespace chudware::doc
