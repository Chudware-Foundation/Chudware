// core/cam/library.cpp — the machining library store, its open-format readers/writers and
// the cam_library_* RPCs (contracts/cam.md §11). See library.h for the layering.
#include "cam/library.h"
#include "util/source_paths.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#include "cam/feeds.h"
#include "cam/post.h"
#include "cam/session.h"
#include "miniz.h"
#include "util/stable_hash.h"

namespace chudware {
namespace cam {

namespace fs = std::filesystem;

namespace {

constexpr const char* kSchema = "aicad.cam_library/1";
constexpr std::uintmax_t kMaxLibraryBytes = 32ull * 1024ull * 1024ull;
constexpr const char* kKinds[] = {"tools", "holders", "templates", "machines", "stocks"};

std::mutex g_lib_mtx;  // serializes read-modify-write of the user library file

// ───────────────────────────────────────────────────────────── small helpers ──
double num(const json& o, const char* key, double d = 0) {
    if (!o.is_object()) return d;
    auto it = o.find(key);
    if (it == o.end()) return d;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        const std::string& s = it->get_ref<const std::string&>();
        char* end = nullptr;
        double v = std::strtod(s.c_str(), &end);
        if (end != s.c_str() && std::isfinite(v)) return v;
    }
    return d;
}
std::string str(const json& o, const char* key, const std::string& d = std::string()) {
    if (!o.is_object()) return d;
    auto it = o.find(key);
    if (it == o.end()) return d;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    return d;
}
const json& obj(const json& o, const char* key) {
    static const json empty = json::object();
    if (!o.is_object()) return empty;
    auto it = o.find(key);
    return (it != o.end() && it->is_object()) ? *it : empty;
}
const json& arr(const json& o, const char* key) {
    static const json empty = json::array();
    if (!o.is_object()) return empty;
    auto it = o.find(key);
    return (it != o.end() && it->is_array()) ? *it : empty;
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool contains(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
std::string slug(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
        else if (c == '.' && !out.empty() && out.back() != '_') out += '.';
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '.')) out.pop_back();
    if (out.size() > 60) out.resize(60);
    return out;
}
bool valid_id(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id)
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    return true;
}
std::string fmt(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.4f", v);
    std::string s = b;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s.empty() || s == "-0" ? "0" : s;
}
bool strict_tool_type(const std::string& s) { return s == to_string(tool_type_from_string(s)); }
bool strict_op_type(const std::string& s) { return s == to_string(op_type_from_string(s)); }
bool strict_machine_kind(const std::string& s) { return s == to_string(machine_kind_from_string(s)); }
std::string tool_type_list() {
    std::string out;
    for (int i = 0; i <= (int)ToolType::Probe; ++i) {
        if (i) out += ", ";
        out += to_string((ToolType)i);
    }
    return out;
}

std::string plural_kind(const std::string& k) {
    std::string s = lower(trim(k));
    if (s == "tool" || s == "tools") return "tools";
    if (s == "holder" || s == "holders") return "holders";
    if (s == "template" || s == "templates" || s == "operation" || s == "operations") return "templates";
    if (s == "machine" || s == "machines") return "machines";
    if (s == "stock" || s == "stocks") return "stocks";
    throw OpError("invalid_params", "unknown library kind '" + k + "'; use tool | holder | template | machine | stock",
                  json{{"kind", k}});
}
std::string singular(const std::string& plural) { return plural.substr(0, plural.size() - 1); }

// ──────────────────────────────────────────────────────────────── locations ──
fs::path user_path() {
    if (const char* env = std::getenv("CHUDWARE_CAM_LIBRARY"); env && env[0]) return fs::u8path(env);
    const fs::path root = cam_user_data_root();
    return root.empty() ? fs::path() : root / "cam" / "library.json";
}
fs::path starter_path() {
    if (const char* env = std::getenv("CHUDWARE_BUNDLED_CAM_LIBRARY"); env && env[0]) return fs::u8path(env);
    return fs::u8path(source::camLibrary);
}

std::string read_file(const fs::path& p, const std::string& what) {
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec) throw OpError("io_error", what + ": cannot read " + p.u8string(), json{{"path", p.u8string()}});
    if (size > kMaxLibraryBytes)
        throw OpError("io_error", what + ": file is larger than 32 MB: " + p.u8string(), json{{"path", p.u8string()}});
    std::ifstream fh(p, std::ios::binary);
    if (!fh) throw OpError("io_error", what + ": cannot open " + p.u8string(), json{{"path", p.u8string()}});
    std::ostringstream ss;
    ss << fh.rdbuf();
    return ss.str();
}
json parse_json(const std::string& text, const std::string& what) {
    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) throw OpError("parse_error", what + ": not valid JSON", json::object());
    return j;
}

json empty_library() {
    json j{{"schema", kSchema}};
    for (const char* k : kKinds) j[k] = json::array();
    return j;
}
// Load one layer. A missing file is an empty library; a malformed one is an error (strict, for
// the user layer before a write) or a warning (lenient, for listing).
json load_layer(const fs::path& p, bool strict, json* warnings) {
    std::error_code ec;
    if (p.empty() || !fs::exists(p, ec)) return empty_library();
    try {
        json j = parse_json(read_file(p, "cam_library"), "cam_library " + p.u8string());
        if (!j.is_object()) throw OpError("parse_error", "cam_library: " + p.u8string() + " is not a JSON object");
        json out = empty_library();
        for (const char* k : kKinds)
            for (const auto& e : arr(j, k))
                if (e.is_object() && !str(e, "id").empty()) out[k].push_back(e);
        return out;
    } catch (const OpError& e) {
        if (strict) throw OpError(e.code, std::string(e.what()) + " — fix or move the file; it was not changed",
                                  json{{"path", p.u8string()}});
        if (warnings) warnings->push_back(std::string(e.what()));
        return empty_library();
    }
}

void write_user(const json& doc) {
    const fs::path p = user_path();
    if (p.empty()) throw OpError("io_error", "cam_library: no per-user data directory is known (set CHUDWARE_CAM_LIBRARY)");
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream fh(tmp, std::ios::binary | std::ios::trunc);
        if (!fh) throw OpError("io_error", "cam_library: cannot write " + tmp.u8string());
        fh << doc.dump(2) << "\n";
        if (!fh) throw OpError("io_error", "cam_library: write failed for " + tmp.u8string());
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        throw OpError("io_error", "cam_library: cannot replace " + p.u8string());
    }
}

struct Entry {
    json rec;
    std::string origin;  // builtin | starter | user
};

void canonical_machine_keys(json& e);
json inherit_machine(const json& parent, const json& child);

// The merged view of one kind: builtin machines, then starter, then user (by id, user wins).
// Starter machines may name a `based_on` profile listed before them and carry only what
// differs; they are read with the parent's fields filled in. (User profiles are stored whole.)
std::vector<Entry> merged(const std::string& kind, json* warnings) {
    std::vector<Entry> out;
    auto upsert = [&](const json& rec, const char* origin) {
        const std::string id = str(rec, "id");
        for (auto& e : out)
            if (str(e.rec, "id") == id) { e = Entry{rec, origin}; return; }
        out.push_back(Entry{rec, origin});
    };
    if (kind == "machines") {
        const json builtin = MachineDB::builtin().to_json();
        for (const auto& r : arr(builtin, "machines")) upsert(r, "builtin");
    }
    const json starter = load_layer(starter_path(), false, warnings);
    for (const auto& r : arr(starter, kind.c_str())) {
        const std::string parent = str(r, "based_on");
        const Entry* base = nullptr;
        if (kind == "machines" && !parent.empty())
            for (const auto& e : out)
                if (str(e.rec, "id") == parent) base = &e;
        if (!base) { upsert(r, "starter"); continue; }
        json p = base->rec, c = r;
        canonical_machine_keys(p);
        canonical_machine_keys(c);
        upsert(inherit_machine(p, c), "starter");
    }
    const json user = load_layer(user_path(), false, warnings);
    for (const auto& r : arr(user, kind.c_str())) upsert(r, "user");
    return out;
}
const Entry* find_entry(const std::vector<Entry>& v, const std::string& id) {
    for (const auto& e : v) if (str(e.rec, "id") == id) return &e;
    return nullptr;
}
Entry must_entry(const std::string& kind, const std::string& id) {
    auto all = merged(kind, nullptr);
    const Entry* e = find_entry(all, id);
    if (!e) throw OpError("unknown_entry", "no " + singular(kind) + " '" + id + "' in the machining library",
                          json{{"kind", singular(kind)}, {"id", id}});
    return *e;
}

// ───────────────────────────────────────────────────────────── validation ──
std::set<std::string> cutting_keys() {
    std::set<std::string> keys{"default"};
    const json table = CuttingDB::builtin().to_json();
    for (const auto& m : arr(table, "materials")) {
        keys.insert(str(m, "id"));
        keys.insert(str(m, "group"));
    }
    return keys;
}
json normalize_cutting_data(const json& cd) {
    if (cd.is_null()) return json::object();
    if (!cd.is_object()) throw OpError("invalid_entry", "cutting_data must be an object keyed by material id or group");
    static const char* kFields[] = {"sfm", "vc", "fz", "fpr", "stepover", "stepdown", "feed"};
    const auto keys = cutting_keys();
    json out = json::object();
    for (auto it = cd.begin(); it != cd.end(); ++it) {
        if (!keys.count(it.key())) {
            std::string list;
            for (const auto& k : keys) list += (list.empty() ? "" : ", ") + k;
            throw OpError("invalid_entry", "cutting_data key '" + it.key() +
                          "' is not a material id, material group or 'default'; valid: " + list,
                          json{{"key", it.key()}});
        }
        json row = json::object();
        for (const char* f : kFields) {
            double v = num(it.value(), f, 0);
            if (v < 0 || !std::isfinite(v))
                throw OpError("invalid_entry", "cutting_data." + it.key() + "." + f + " must be >= 0");
            if (v > 0) row[f] = v;
        }
        if (!row.empty()) out[it.key()] = row;
    }
    return out;
}
void require_id(json& e) {
    std::string id = str(e, "id");
    if (id.empty()) id = slug(str(e, "name"));
    if (!valid_id(id))
        throw OpError("invalid_entry", "entry needs an id of letters, digits, '_', '-', '.' (max 64), or a name to derive one from",
                      json{{"id", id}});
    e["id"] = id;
    if (str(e, "name").empty()) e["name"] = id;
}
json normalize_tool_json(const json& tj) {
    if (!tj.is_object()) throw OpError("invalid_entry", "tool record needs a `tool` object (Tool fields)");
    const std::string type = str(tj, "type");
    if (!strict_tool_type(type))
        throw OpError("invalid_entry", "unknown tool type '" + type + "'; use one of: " + tool_type_list(),
                      json{{"type", type}});
    Tool t = Tool::from_json(tj);
    if (!(t.diameter > 0) || !std::isfinite(t.diameter))
        throw OpError("invalid_entry", "tool diameter must be > 0 mm", json{{"diameter", t.diameter}});
    if (t.corner_radius < 0 || t.corner_radius > t.diameter * 0.5 + 1e-9)
        throw OpError("invalid_entry", "corner_radius must be between 0 and diameter/2", json{{"corner_radius", t.corner_radius}});
    if (t.flutes < 0) throw OpError("invalid_entry", "flutes must be >= 0");
    json out = t.to_json();
    out["number"] = tj.contains("number") ? t.number : 0;
    out.erase("cutting_overrides");  // a library tool carries cutting data in `cutting_data`
    return out;
}
// A reusable stock: a fixed box or cylinder, or a part-relative allowance (box_offset /
// cylinder_offset) whose size comes from the part it is applied to.
json normalize_stock_json(const json& sj) {
    if (!sj.is_object()) throw OpError("invalid_entry", "stock record needs a `stock` object (Stock fields)");
    const std::string type = str(sj, "type", "box_offset");
    if (type != "box" && type != "box_offset" && type != "cylinder" && type != "cylinder_offset")
        throw OpError("invalid_entry", "a saved stock is box | box_offset | cylinder | cylinder_offset, not '" + type + "'",
                      json{{"type", type}});
    Stock st = Stock::from_json(sj);
    const std::string why = stock_problem(st);
    if (!why.empty()) throw OpError("invalid_entry", why);
    json out = st.to_json();
    out.erase("lineage_id");
    out.erase("parent_lineage_id");
    return out;
}

// Validate and canonicalize one entry in place. `check_refs` also requires holder_id/tool_id to
// name stored library entries (off for format readers, whose references are batch-local).
void normalize_machine(json& e, bool check_refs, json* warnings);
void normalize(const std::string& kind, json& e, bool check_refs = true, json* warnings = nullptr) {
    if (!e.is_object()) throw OpError("invalid_entry", "library entry must be a JSON object");
    require_id(e);
    e.erase("origin");
    if (kind == "machines") {
        normalize_machine(e, check_refs, warnings);
        return;
    }
    e.erase("kind");
    if (kind == "tools") {
        e["tool"] = normalize_tool_json(e.value("tool", json()));
        e["cutting_data"] = normalize_cutting_data(e.value("cutting_data", json()));
        const std::string hid = str(e, "holder_id");
        if (check_refs && !hid.empty() && !find_entry(merged("holders", nullptr), hid))
            throw OpError("invalid_entry", "holder_id '" + hid + "' is not in the library", json{{"holder_id", hid}});
    } else if (kind == "holders") {
        double d = num(e, "diameter"), l = num(e, "length");
        for (const auto& s : arr(e, "segments")) {
            d = std::max({d, num(s, "lower_diameter"), num(s, "upper_diameter")});
        }
        if (num(e, "length") <= 0) for (const auto& s : arr(e, "segments")) l += num(s, "length");
        if (!(d > 0) || !(l > 0))
            throw OpError("invalid_entry", "holder needs diameter > 0 and length > 0 (or segments)");
        e["diameter"] = d;
        e["length"] = l;
    } else if (kind == "templates") {
        json op = e.value("operation", json::object());
        if (!op.is_object()) throw OpError("invalid_entry", "template needs an `operation` object");
        const std::string type = str(op, "type");
        if (!strict_op_type(type))
            throw OpError("invalid_entry", "template operation type '" + type + "' is unknown (cam_op_types lists them)",
                          json{{"type", type}});
        Operation::from_json(op);  // field validation (e.g. negative rpm)
        op.erase("id");
        op.erase("tool_number");
        e["operation"] = op;
        const std::string tid = str(e, "tool_id");
        if (check_refs && !tid.empty() && !find_entry(merged("tools", nullptr), tid))
            throw OpError("invalid_entry", "tool_id '" + tid + "' is not in the library", json{{"tool_id", tid}});
        const std::string tt = str(e, "tool_type");
        if (!tt.empty() && !strict_tool_type(tt))
            throw OpError("invalid_entry", "unknown tool_type '" + tt + "'; use one of: " + tool_type_list());
        e["cutting_data"] = normalize_cutting_data(e.value("cutting_data", json()));
    } else if (kind == "stocks") {
        e["stock"] = normalize_stock_json(e.value("stock", json()));
    }
}

// ─────────────────────────────────────────────────────── machine profiles ──
// The record's own field names for the Machine wire keys a caller may use instead.
void canonical_machine_keys(json& e) {
    static const std::pair<const char*, const char*> kAlias[] = {
        {"travel", "travel_mm"}, {"rapid_xy", "rapid_xy_mm_min"}, {"rapid_z", "rapid_z_mm_min"},
        {"max_feed", "max_feed_mm_min"}, {"accel", "accel_mm_s2"}};
    for (const auto& [wire, rec] : kAlias)
        if (e.contains(wire)) {
            if (!e.contains(rec)) e[rec] = e[wire];
            e.erase(wire);
        }
}

// A copy of `parent` with the child's fields over it: heads merge by id, kinematics and
// post_overrides merge field by field, everything else the child names replaces the parent's.
json inherit_machine(const json& parent, const json& child) {
    json out = parent;
    for (const char* k : {"origin", "verified", "sources", "default_head"}) out.erase(k);
    for (auto it = child.begin(); it != child.end(); ++it) {
        const std::string& k = it.key();
        if (k == "heads" && it->is_array() && out.contains("heads") && out["heads"].is_array()) {
            for (const auto& h : *it) {
                bool replaced = false;
                for (auto& ph : out["heads"])
                    if (str(ph, "id") == str(h, "id")) { ph = h; replaced = true; }
                if (!replaced) out["heads"].push_back(h);
            }
        } else if ((k == "kinematics" || k == "post_overrides") && it->is_object() &&
                   out.contains(k) && out[k].is_object()) {
            out[k].merge_patch(*it);
        } else {
            out[k] = *it;
        }
    }
    if (!child.contains("default_head") && parent.contains("default_head")) out["default_head"] = parent["default_head"];
    return out;
}

void check_machine(const MachineRecord& r, const std::string& what) {
    const Machine& m = r.machine;
    const bool lathe = m.kind == MachineKind::Lathe;
    if (!(m.travel.x > 0) || !(m.travel.z > 0) || (!lathe && !(m.travel.y > 0)) || m.travel.y < 0)
        throw OpError("invalid_entry", what + "travel must be > 0 mm on every axis (a lathe may leave Y at 0)",
                      json{{"travel_mm", json::array({m.travel.x, m.travel.y, m.travel.z})}});
    if (m.min_rpm < 0 || m.max_rpm < m.min_rpm)
        throw OpError("invalid_entry", what + "spindle range needs 0 <= min_rpm <= max_rpm",
                      json{{"min_rpm", m.min_rpm}, {"max_rpm", m.max_rpm}});
    if (!(m.max_feed > 0) || !(m.rapid_xy > 0) || !(m.rapid_z > 0))
        throw OpError("invalid_entry", what + "max_feed and the rapid rates must be > 0 mm/min");
    for (const auto& d : m.speed_dial)
        if (!(d.second > 0)) throw OpError("invalid_entry", what + "speed_dial rpm values must be > 0");
    for (const RotaryAxis* a : {&m.kinematics.primary, &m.kinematics.secondary})
        if (!a->letter.empty() && !a->continuous && a->min_deg >= a->max_deg)
            throw OpError("invalid_entry", what + "rotary " + a->letter + " needs min_deg < max_deg");
}

// Validate a machine profile, resolve `based_on`, and check that the post can drive the machine
// with every toolhead it carries. Fit warnings (rotaries the post cannot output, …) are collected.
void normalize_machine(json& e, bool check_refs, json* warnings) {
    // The record's own machine kind may come back as `machine_kind` (cam_library_get names the
    // entry kind `kind`); `kind: "machine"` is the entry kind, not a machine kind.
    std::string mk = str(e, "machine_kind");
    const std::string ek = str(e, "kind");
    if (mk.empty() && ek != "machine" && ek != "machines") mk = ek;
    e.erase("machine_kind");
    e.erase("kind");
    for (const char* k : {"machine", "head", "fit", "summary"}) e.erase(k);  // cam_library_get extras
    canonical_machine_keys(e);
    if (str(e, "label").empty() || (e.contains("name") && !e.contains("label"))) e["label"] = e["name"];
    if (!mk.empty()) e["kind"] = mk;
    const std::string parent_id = str(e, "based_on");
    if (!parent_id.empty() && parent_id != str(e, "id")) {
        const auto all = merged("machines", nullptr);
        const Entry* parent = find_entry(all, parent_id);
        if (!parent) {
            if (check_refs)
                throw OpError("invalid_entry", "based_on '" + parent_id + "' is not a machine in the library",
                              json{{"based_on", parent_id}});
        } else {
            json base = parent->rec;
            canonical_machine_keys(base);
            e = inherit_machine(base, e);
        }
    }
    const std::string k = str(e, "kind", "mill3");
    if (!strict_machine_kind(k))
        throw OpError("invalid_entry", "unknown machine kind '" + k + "'", json{{"kind", k}});
    if (e.contains("post_overrides") && !e["post_overrides"].is_object())
        throw OpError("invalid_entry", "post_overrides must be an object of post settings (cam_post_dialects)");
    const std::string name = str(e, "name");
    MachineRecord rec = machine_record_from_json(e);
    check_machine(rec, "");
    // heads
    std::set<std::string> ids;
    json heads = json::array();
    for (const auto& h : arr(e, "heads")) {
        if (!h.is_object()) throw OpError("invalid_entry", "each toolhead must be an object {id, label, type, ...}");
        json hh = h;
        std::string hid = str(hh, "id");
        if (hid.empty()) hid = slug(str(hh, "label"));
        if (!valid_id(hid)) throw OpError("invalid_entry", "toolhead needs an id or a label", json{{"head", h}});
        if (!ids.insert(hid).second)
            throw OpError("invalid_entry", "toolhead id '" + hid + "' is used twice", json{{"id", hid}});
        hh["id"] = hid;
        if (str(hh, "label").empty()) hh["label"] = hid;
        const std::string type = str(hh, "type", "spindle");
        if (!valid_head_type(type))
            throw OpError("invalid_entry", "toolhead '" + hid + "' type '" + type +
                          "' is unknown; use spindle | router | laser | plasma | waterjet", json{{"type", type}});
        hh["type"] = type;
        canonical_machine_keys(hh);
        heads.push_back(hh);
    }
    rec.heads = heads;
    if (!rec.default_head.empty() && !ids.count(rec.default_head))
        throw OpError("invalid_entry", "default_head '" + rec.default_head + "' is not one of the toolheads",
                      json{{"default_head", rec.default_head}});
    // every configuration (no head, or each head) must be postable
    std::vector<std::string> configs;
    if (heads.empty()) configs.push_back("");
    for (const auto& h : heads) configs.push_back(str(h, "id"));
    for (const std::string& hid : configs) {
        const MachineRecord fitted = machine_record_with_head(rec, hid);
        const std::string what = hid.empty() ? "" : "toolhead '" + hid + "': ";
        if (!hid.empty()) check_machine(fitted, what);
        std::vector<std::string> unknown;
        PostConfig probe = post_dialect("grbl");
        apply_post_overrides(probe, fitted.post_overrides, &unknown);
        if (!unknown.empty())
            throw OpError("invalid_entry", what + "post_overrides key '" + unknown.front() +
                          "' is not a post setting (cam_post_dialects lists the dialects' settings)");
        const PostFit fit = post_fit(fitted.machine, fitted.post_dialect, fitted.post_overrides);
        if (!fit.ok())
            throw OpError("invalid_entry", what + fit.errors.front(),
                          json{{"post_dialect", fitted.post_dialect}, {"kind", to_string(fitted.machine.kind)}});
        if (warnings)
            for (const std::string& w : fit.warnings) warnings->push_back(what + w);
    }
    e = machine_record_json(rec);
    e["name"] = name.empty() ? rec.label : name;
}

// ─────────────────────────────────────────────────────────────── summaries ──
json summary(const std::string& kind, const Entry& en) {
    const json& r = en.rec;
    json s{{"id", str(r, "id")}, {"name", str(r, "name", str(r, "label"))}, {"kind", singular(kind)},
           {"origin", en.origin}};
    if (kind == "tools") {
        const json& t = obj(r, "tool");
        s["type"] = str(t, "type");
        s["diameter"] = num(t, "diameter");
        if (num(t, "corner_radius") > 0) s["corner_radius"] = num(t, "corner_radius");
        if (num(t, "thread_pitch") > 0) s["thread_pitch"] = num(t, "thread_pitch");
        if (!str(obj(t, "insert"), "iso").empty()) s["iso"] = str(obj(t, "insert"), "iso");
        json mats = json::array();
        for (auto it = obj(r, "cutting_data").begin(); it != obj(r, "cutting_data").end(); ++it) mats.push_back(it.key());
        s["materials"] = mats;
    } else if (kind == "holders") {
        s["interface"] = str(r, "interface");
        s["diameter"] = num(r, "diameter");
        s["length"] = num(r, "length");
    } else if (kind == "templates") {
        s["operation_type"] = str(obj(r, "operation"), "type");
        if (!str(r, "tool_id").empty()) s["tool_id"] = str(r, "tool_id");
        if (!str(r, "tool_type").empty()) s["tool_type"] = str(r, "tool_type");
    } else if (kind == "stocks") {
        const json& st = obj(r, "stock");
        s["stock_type"] = str(st, "type");
        s["material"] = str(st, "material");
        if (str(st, "type") == "box_offset" || str(st, "type") == "cylinder_offset") {
            s["allowance"] = json{{"off_xy", num(st, "off_xy")}, {"off_ztop", num(st, "off_ztop")},
                                  {"off_zbot", num(st, "off_zbot")}, {"off_radial", num(st, "off_radial")},
                                  {"off_axial", num(st, "off_axial")}};
        } else if (str(st, "type") == "box") {
            const json& lo = arr(st, "min");
            const json& hi = arr(st, "max");
            if (lo.size() == 3 && hi.size() == 3)
                s["size"] = json::array({hi[0].get<double>() - lo[0].get<double>(),
                                         hi[1].get<double>() - lo[1].get<double>(),
                                         hi[2].get<double>() - lo[2].get<double>()});
        } else {
            s["radius"] = num(st, "radius");
            s["height"] = num(st, "height");
        }
    } else {
        s["machine_kind"] = str(r, "kind");
        s["post_dialect"] = str(r, "post_dialect");
        s["verified"] = r.value("verified", false);
        if (!str(r, "based_on").empty()) s["based_on"] = str(r, "based_on");
        json heads = json::array();
        for (const auto& h : arr(r, "heads"))
            heads.push_back(json{{"id", str(h, "id")}, {"label", str(h, "label")}, {"type", str(h, "type")}});
        if (!heads.empty()) s["heads"] = heads;
    }
    if (r.contains("tags") && r["tags"].is_array()) s["tags"] = r["tags"];
    return s;
}

std::string haystack(const json& r) {
    std::string h;
    std::function<void(const json&)> walk = [&](const json& v) {
        if (v.is_string()) h += " " + lower(v.get<std::string>());
        else if (v.is_array()) for (const auto& x : v) walk(x);
        else if (v.is_object())
            for (auto it = v.begin(); it != v.end(); ++it)
                if (it.key() != "cutting_data" && it.key() != "segments") walk(it.value());
    };
    walk(r);
    return h;
}

// ───────────────────────────────────────────────────────── shared tool build ──
Tool tool_from_record(const json& rec) {
    Tool t = Tool::from_json(obj(rec, "tool"));
    t.name = str(rec, "name", t.name);
    t.cutting_overrides = obj(rec, "cutting_data");
    const std::string hid = str(rec, "holder_id");
    if (!hid.empty()) {
        auto holders = merged("holders", nullptr);
        if (const Entry* h = find_entry(holders, hid)) {
            t.holder_diameter = num(h->rec, "diameter", t.holder_diameter);
            t.holder_length = num(h->rec, "length", t.holder_length);
        }
    }
    return t;
}

// ═════════════════════════════════════════════════════════ format: Fusion 360 ══
struct TypeMap { const char* key; const char* ours; };  // a foreign name -> Chudware tool type
// Fusion type strings that map 1:1 onto a Chudware tool type (both directions).
const TypeMap kFusionTypes[] = {
    {"flat end mill", "endmill_flat"}, {"ball end mill", "endmill_ball"},
    {"bull nose end mill", "endmill_bull"}, {"chamfer mill", "chamfer_mill"},
    {"face mill", "face_mill"}, {"slot mill", "slot_mill"}, {"dovetail mill", "dovetail_mill"},
    {"thread mill", "thread_mill"}, {"drill", "drill"}, {"spot drill", "spot_drill"},
    {"center drill", "center_drill"}, {"tap right hand", "tap"}, {"reamer", "reamer"},
    {"boring bar", "boring_bar"}, {"probe", "probe"}, {"turning general", "turning_general"},
    {"turning grooving", "grooving_tool"}, {"turning threading", "threading_tool"},
    {"turning boring", "boring_bar_id"},
};
// Import-only equivalents (the shape is the same tool; a note records the difference).
const TypeMap kFusionImportAliases[] = {
    {"tap left hand", "tap"}, {"counter sink", "chamfer_mill"}, {"turning parting", "parting_tool"},
    {"laser cutter", "laser_head"}, {"plasma cutter", "plasma_torch"}, {"waterjet", "waterjet_head"},
    {"water jet", "waterjet_head"},
};
const char* fusion_to_ours(const std::string& t, bool* alias) {
    const std::string s = lower(trim(t));
    for (const auto& m : kFusionTypes) if (s == m.key) { *alias = false; return m.ours; }
    for (const auto& m : kFusionImportAliases) if (s == m.key) { *alias = true; return m.ours; }
    return nullptr;
}
const char* ours_to_fusion(const std::string& t) {
    for (const auto& m : kFusionTypes) if (t == m.ours) return m.key;
    return nullptr;
}
// Fusion preset material names -> a CuttingDB id or group key.
std::string material_key_from_name(const std::string& name) {
    const std::string s = lower(name);
    if (contains(s, "stainless")) return "stainless";
    if (contains(s, "cast iron")) return "cast_iron";
    if (contains(s, "alum")) return "aluminum";
    if (contains(s, "titan")) return "titanium";
    if (contains(s, "brass")) return "brass";
    if (contains(s, "bronze")) return "bronze";
    if (contains(s, "copper")) return "copper";
    if (contains(s, "harden")) return "hardened";
    if (contains(s, "steel")) return "steel";
    if (contains(s, "plastic") || contains(s, "acetal") || contains(s, "delrin")) return "plastic";
    if (contains(s, "wood") || contains(s, "mdf") || contains(s, "plywood")) return "wood";
    if (contains(s, "composite") || contains(s, "carbon fib")) return "composite";
    if (s.empty() || s == "default" || s == "all" || contains(s, "default")) return "default";
    return {};
}
std::string tool_material_from(const std::string& raw, json& warnings, const std::string& who) {
    const std::string s = lower(trim(raw));
    if (s.empty() || contains(s, "carbide")) return "carbide";
    if (contains(s, "cobalt")) return "cobalt";
    if (contains(s, "hss") || contains(s, "high speed")) return "hss";
    if (contains(s, "ceramic")) return "ceramic";
    warnings.push_back(who + ": tool material '" + raw + "' not recognised; recorded as carbide");
    return "carbide";
}
json holder_from_segments(const json& segs, double scale) {
    json out = json::array();
    for (const auto& s : segs) {
        if (!s.is_object()) continue;
        out.push_back(json{{"length", num(s, "height") * scale},
                           {"lower_diameter", num(s, "lower-diameter") * scale},
                           {"upper_diameter", num(s, "upper-diameter") * scale}});
    }
    return out;
}

}  // namespace

json library_from_fusion360(const json& doc) {
    json tools = json::array(), holders = json::array(), warnings = json::array();
    const json& data = doc.is_array() ? doc : arr(doc, "data");
    if (!doc.is_array() && !(doc.is_object() && doc.contains("data")))
        warnings.push_back("fusion360: no `data` array — not a Fusion 360 tool library");
    std::set<std::string> seen_ids;
    auto unique_id = [&](std::string id) {
        if (id.empty()) id = "tool";
        std::string base = id;
        for (int n = 2; seen_ids.count(id); ++n) id = base + "_" + std::to_string(n);
        seen_ids.insert(id);
        return id;
    };
    int idx = 0;
    for (const auto& ft : data) {
        ++idx;
        if (!ft.is_object()) continue;
        const std::string ftype = str(ft, "type");
        const std::string desc = str(ft, "description", str(ft, "product-id"));
        const std::string who = "fusion360 entry " + std::to_string(idx) + (desc.empty() ? "" : " (" + desc + ")");
        const std::string unit = lower(str(ft, "unit", "millimeters"));
        const double scale = (contains(unit, "inch") ? 25.4 : 1.0);
        if (lower(ftype) == "holder") {
            json segs = holder_from_segments(arr(ft, "segments"), scale);
            json h{{"id", unique_id(slug(desc.empty() ? "holder_" + std::to_string(idx) : desc))},
                   {"name", desc.empty() ? "Holder " + std::to_string(idx) : desc},
                   {"segments", segs}};
            try { normalize("holders", h, false); holders.push_back(h); }
            catch (const OpError& e) { warnings.push_back(who + ": holder skipped — " + e.what()); }
            continue;
        }
        bool alias = false;
        const char* ours = fusion_to_ours(ftype, &alias);
        if (!ours) {
            warnings.push_back(who + ": tool type '" + ftype + "' has no Chudware equivalent; skipped");
            continue;
        }
        if (alias) warnings.push_back(who + ": '" + ftype + "' imported as " + ours);
        const json& g = obj(ft, "geometry");
        static const std::set<std::string> kKnownGeo{"DC", "NOF", "LCF", "LB", "OAL", "SFDM", "RE", "SIG",
                                                     "TA", "TP", "shoulder-length", "HAND", "CSP", "IC",
                                                     "tip-diameter", "thread-profile-angle", "NT"};
        for (auto it = g.begin(); it != g.end(); ++it)
            if (!kKnownGeo.count(it.key())) warnings.push_back(who + ": geometry field '" + it.key() + "' ignored");
        json t{{"type", ours}};
        t["diameter"] = num(g, "DC", num(g, "IC")) * scale;
        if (g.contains("NOF")) t["flutes"] = (int)num(g, "NOF");
        if (g.contains("LCF")) t["flute_length"] = num(g, "LCF") * scale;
        if (g.contains("shoulder-length")) t["shoulder_length"] = num(g, "shoulder-length") * scale;
        else if (g.contains("LB")) t["shoulder_length"] = num(g, "LB") * scale;
        if (g.contains("OAL")) t["overall_length"] = num(g, "OAL") * scale;
        if (g.contains("SFDM")) t["shank_diameter"] = num(g, "SFDM") * scale;
        if (g.contains("RE")) t["corner_radius"] = num(g, "RE") * scale;
        if (g.contains("TP")) t["thread_pitch"] = num(g, "TP") * scale;
        const std::string ot = ours;
        // Fusion's chamfer/countersink/dovetail "taper angle" is per side; tip_angle is included.
        if (g.contains("SIG")) t["tip_angle"] = num(g, "SIG");
        else if (g.contains("TA") && (ot == "chamfer_mill" || ot == "vbit")) t["tip_angle"] = 2.0 * num(g, "TA");
        else if (g.contains("TA")) t["taper_angle"] = num(g, "TA");
        if (ot == "endmill_ball") t["corner_radius"] = num(t, "diameter") * 0.5;
        if (tool_class(tool_type_from_string(ot)) == "turning") {
            json ins{{"nose_radius_mm", num(g, "RE") * scale}};
            if (g.contains("IC")) ins["ic_mm"] = num(g, "IC") * scale;
            ins["insert_width_mm"] = num(t, "diameter");
            t["insert"] = ins;
            t["corner_radius"] = num(g, "RE") * scale;
            warnings.push_back(who + ": turning insert imported with diameter/nose radius only; "
                               "check orientation and ISO designation");
        }
        t["tool_material"] = tool_material_from(str(ft, "BMC"), warnings, who);
        const json& pp = obj(ft, "post-process");
        if (pp.contains("number")) t["number"] = (int)num(pp, "number");
        if (pp.contains("turret") && num(pp, "turret") > 0) t["pocket"] = (int)num(pp, "turret");
        json rec{{"name", desc.empty() ? std::string(ours) + " " + fmt(num(t, "diameter")) + "mm" : desc},
                 {"tool", t}};
        rec["id"] = unique_id(slug(str(rec, "name")));
        if (!str(ft, "vendor").empty()) rec["vendor"] = str(ft, "vendor");
        if (!str(ft, "product-id").empty()) rec["product_id"] = str(ft, "product-id");
        if (!str(ft, "guid").empty()) rec["source"] = "fusion360:" + str(ft, "guid");
        // Holder: keep its envelope on the tool and as a holder record.
        const json& fh = obj(ft, "holder");
        if (!arr(fh, "segments").empty()) {
            const double hs = contains(lower(str(fh, "unit", unit)), "inch") ? 25.4 : 1.0;
            const std::string hdesc = str(fh, "description", "Holder for " + str(rec, "name"));
            json h{{"id", slug(hdesc)}, {"name", hdesc}, {"segments", holder_from_segments(arr(fh, "segments"), hs)}};
            try {
                normalize("holders", h, false);
                bool dup = false;
                for (const auto& e : holders) dup = dup || str(e, "id") == str(h, "id");
                if (!dup) holders.push_back(h);
                rec["tool"]["holder_diameter"] = h["diameter"];
                rec["tool"]["holder_length"] = h["length"];
                rec["holder_id"] = h["id"];
            } catch (const OpError& e) {
                warnings.push_back(who + ": holder ignored — " + e.what());
            }
        }
        // Start values -> cutting data keyed by material.
        json cd = json::object();
        for (const auto& p : arr(obj(ft, "start-values"), "presets")) {
            std::string pname = str(p, "name");
            std::string key = material_key_from_name(pname);
            const std::string category = str(obj(p, "material"), "category");
            if (key.empty() && !category.empty()) key = material_key_from_name(category);
            if (key.empty()) {
                warnings.push_back(who + ": preset '" + pname + "' names no known material; skipped");
                continue;
            }
            json row = json::object();
            if (num(p, "v_c") > 0) row["vc"] = num(p, "v_c") * (scale == 1.0 ? 1.0 : 0.3048);  // ft/min -> m/min
            if (num(p, "f_z") > 0) row["fz"] = num(p, "f_z") * scale;
            if (num(p, "f_n") > 0) row["fpr"] = num(p, "f_n") * scale;
            if (num(p, "stepover") > 0) row["stepover"] = num(p, "stepover") * scale;
            if (num(p, "stepdown") > 0) row["stepdown"] = num(p, "stepdown") * scale;
            if (!row.empty() && !cd.contains(key)) cd[key] = row;
        }
        rec["cutting_data"] = cd;
        try { normalize("tools", rec, /*check_refs=*/false); tools.push_back(rec); }
        catch (const OpError& e) { warnings.push_back(who + ": skipped — " + e.what()); }
    }
    return json{{"tools", tools}, {"holders", holders}, {"warnings", warnings}};
}

json library_to_fusion360(const json& tools, const json& holders, json& warnings) {
    json data = json::array();
    auto guid = [](const std::string& seed) {
        const std::uint64_t a = util::stable_string_hash(seed), b = util::stable_string_hash(seed + "#");
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx", (unsigned)(a & 0xffffffffu),
                      (unsigned)((a >> 32) & 0xffffu), (unsigned)((b & 0x0fffu) | 0x4000u),
                      (unsigned)(((b >> 16) & 0x3fffu) | 0x8000u), (unsigned long long)((b >> 20) & 0xffffffffffffull));
        return std::string(buf);
    };
    for (const auto& rec : tools) {
        const json& t = obj(rec, "tool");
        const std::string type = str(t, "type");
        const char* ft = ours_to_fusion(type);
        if (!ft) {
            warnings.push_back("fusion360: " + str(rec, "id") + " (" + type + ") has no Fusion tool type; not exported");
            continue;
        }
        json g{{"DC", num(t, "diameter")}, {"NOF", num(t, "flutes")}, {"LCF", num(t, "flute_length")},
               {"LB", num(t, "shoulder_length")}, {"shoulder-length", num(t, "shoulder_length")},
               {"OAL", num(t, "overall_length")}, {"SFDM", num(t, "shank_diameter")},
               {"RE", num(t, "corner_radius")}};
        if (type == "chamfer_mill" || type == "vbit") g["TA"] = num(t, "tip_angle") * 0.5;
        else if (num(t, "tip_angle") > 0) g["SIG"] = num(t, "tip_angle");
        if (num(t, "taper_angle") > 0) g["TA"] = num(t, "taper_angle");
        if (num(t, "thread_pitch") > 0) g["TP"] = num(t, "thread_pitch");
        json ft_rec{{"type", ft}, {"unit", "millimeters"}, {"description", str(rec, "name")},
                    {"guid", guid(str(rec, "id"))}, {"BMC", str(t, "tool_material", "carbide")},
                    {"geometry", g},
                    {"post-process", json{{"number", (int)num(t, "number")}, {"turret", (int)num(t, "pocket")},
                                          {"diameter-offset", (int)num(t, "number")},
                                          {"length-offset", (int)num(t, "number")}, {"comment", ""}}}};
        if (!str(rec, "vendor").empty()) ft_rec["vendor"] = str(rec, "vendor");
        if (!str(rec, "product_id").empty()) ft_rec["product-id"] = str(rec, "product_id");
        const std::string hid = str(rec, "holder_id");
        for (const auto& h : holders) {
            if (str(h, "id") != hid || hid.empty()) continue;
            json segs = json::array();
            for (const auto& s : arr(h, "segments"))
                segs.push_back(json{{"height", num(s, "length")}, {"lower-diameter", num(s, "lower_diameter")},
                                    {"upper-diameter", num(s, "upper_diameter")}});
            if (segs.empty())
                segs.push_back(json{{"height", num(h, "length")}, {"lower-diameter", num(h, "diameter")},
                                    {"upper-diameter", num(h, "diameter")}});
            ft_rec["holder"] = json{{"description", str(h, "name")}, {"type", "holder"},
                                    {"unit", "millimeters"}, {"segments", segs}, {"guid", guid(hid)}};
        }
        json presets = json::array();
        const json& cd = obj(rec, "cutting_data");
        for (auto it = cd.begin(); it != cd.end(); ++it) {
            json p{{"name", it.key()}, {"guid", guid(str(rec, "id") + "/" + it.key())}, {"tool-coolant", "flood"}};
            double vc = num(it.value(), "vc", num(it.value(), "sfm") * 0.3048);
            if (vc > 0) {
                p["v_c"] = vc;
                if (num(t, "diameter") > 0) p["n"] = vc * 1000.0 / (M_PI * num(t, "diameter"));
            }
            if (num(it.value(), "fz") > 0) p["f_z"] = num(it.value(), "fz");
            if (num(it.value(), "fpr") > 0) p["f_n"] = num(it.value(), "fpr");
            if (num(it.value(), "stepover") > 0) p["stepover"] = num(it.value(), "stepover");
            if (num(it.value(), "stepdown") > 0) p["stepdown"] = num(it.value(), "stepdown");
            presets.push_back(p);
        }
        if (!presets.empty()) ft_rec["start-values"] = json{{"presets", presets}};
        if (!obj(t, "insert").empty())
            warnings.push_back("fusion360: " + str(rec, "id") + ": insert detail beyond nose radius is not exported");
        data.push_back(ft_rec);
    }
    return json{{"data", data}, {"version", 2}};
}

// ═══════════════════════════════════════════════════════ format: LinuxCNC .tbl ══
namespace {
// Tool type from the free-text remark, the only place a .tbl names what a tool is. The
// keyword that appears first wins ("6.8 drill for M8 tap" is a drill).
std::string type_from_remark(const std::string& remark, bool lathe) {
    static const TypeMap kLathe[] = {
        {"groov", "grooving_tool"}, {"thread", "threading_tool"}, {"parting", "parting_tool"},
        {"part off", "parting_tool"}, {"cutoff", "parting_tool"}, {"cut-off", "parting_tool"},
        {"boring", "boring_bar_id"}, {"bore", "boring_bar_id"}, {"drill", "drill"}};
    static const TypeMap kMill[] = {
        {"probe", "probe"}, {"spot", "spot_drill"}, {"center drill", "center_drill"},
        {"centre drill", "center_drill"}, {"center-drill", "center_drill"},
        {"thread mill", "thread_mill"}, {"threadmill", "thread_mill"}, {"tap", "tap"},
        {"ream", "reamer"}, {"drill", "drill"}, {"ball", "endmill_ball"}, {"bull", "endmill_bull"},
        {"corner rad", "endmill_bull"}, {"torus", "endmill_bull"}, {"chamfer", "chamfer_mill"},
        {"countersink", "chamfer_mill"}, {"csk", "chamfer_mill"}, {"v-bit", "vbit"}, {"vbit", "vbit"},
        {"v bit", "vbit"}, {"engrav", "vbit"}, {"face", "face_mill"}, {"slot", "slot_mill"},
        {"saw", "slot_mill"}, {"dovetail", "dovetail_mill"}, {"boring", "boring_bar"},
        {"end mill", "endmill_flat"}, {"endmill", "endmill_flat"}, {"flat", "endmill_flat"}};
    const std::string s = lower(remark);
    size_t best = std::string::npos;
    std::string type;
    auto scan = [&](const TypeMap* table, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const size_t at = s.find(table[i].key);
            if (at != std::string::npos && (best == std::string::npos || at < best)) {
                best = at;
                type = table[i].ours;
            }
        }
    };
    if (lathe) {
        scan(kLathe, sizeof(kLathe) / sizeof(kLathe[0]));
        return type.empty() ? "turning_general" : type;
    }
    scan(kMill, sizeof(kMill) / sizeof(kMill[0]));
    return type;
}
}  // namespace

json library_from_linuxcnc(const std::string& text, const std::string& units) {
    json tools = json::array(), warnings = json::array();
    const double scale = lower(units) == "inch" || lower(units) == "in" ? 25.4 : 1.0;
    std::istringstream in(text);
    std::string line;
    int lineno = 0;
    std::set<std::string> ids;
    while (std::getline(in, line)) {
        ++lineno;
        const size_t semi = line.find(';');
        const std::string remark = semi == std::string::npos ? std::string() : trim(line.substr(semi + 1));
        const std::string body = trim(line.substr(0, semi));
        if (body.empty()) continue;
        const std::string where = "linuxcnc line " + std::to_string(lineno);
        std::map<char, double> f;
        std::istringstream ws(body);
        std::string word;
        while (ws >> word) {
            const char letter = static_cast<char>(std::toupper(static_cast<unsigned char>(word[0])));
            char* end = nullptr;
            const double v = std::strtod(word.c_str() + 1, &end);
            if (word.size() < 2 || *end != '\0' || !std::isfinite(v)) {
                warnings.push_back(where + ": unreadable word '" + word + "'");
                continue;
            }
            if (!std::strchr("TPXYZABCUVWDIJQ", letter)) {
                warnings.push_back(where + ": field '" + std::string(1, letter) + "' ignored");
                continue;
            }
            f[letter] = v;
        }
        if (!f.count('T')) {
            warnings.push_back(where + ": no T word; line skipped");
            continue;
        }
        const int number = (int)f['T'];
        if (number <= 0) continue;  // T0 is "no tool"
        if (!f.count('P')) warnings.push_back(where + ": no P word (pocket); using the tool number");
        const int q = f.count('Q') ? (int)f['Q'] : 0;
        const bool lathe = q >= 1 && q <= 9;
        std::string type = type_from_remark(remark, lathe);
        if (type.empty()) {
            type = "endmill_flat";
            warnings.push_back(where + ": T" + std::to_string(number) +
                               " remark names no tool type; imported as endmill_flat — check it");
        }
        const double d = f.count('D') ? f['D'] * scale : 0;
        json t{{"type", type}, {"number", number}, {"pocket", f.count('P') ? (int)f['P'] : number}};
        if (lathe) {
            // A lathe .tbl's D is the nose diameter.
            json ins{{"nose_radius_mm", d * 0.5}, {"orientation_code", q}};
            if (f.count('I')) ins["front_angle"] = f['I'];
            if (f.count('J')) ins["back_angle"] = f['J'];
            t["insert"] = ins;
            t["corner_radius"] = d * 0.5;
            t["diameter"] = std::max(d, 0.1);
            warnings.push_back(where + ": T" + std::to_string(number) +
                               " lathe tool: the table has no insert size; set insert_width_mm before turning");
        } else {
            if (!(d > 0)) {
                warnings.push_back(where + ": T" + std::to_string(number) + " has no diameter (D); skipped");
                continue;
            }
            t["diameter"] = d;
            if (type == "endmill_ball") t["corner_radius"] = d * 0.5;
        }
        json offsets = json::object();
        for (char a : std::string("XYZABCUVW"))
            if (f.count(a) && f[a] != 0) offsets[std::string(1, static_cast<char>(std::tolower(a)))] =
                    (std::strchr("ABC", a) ? f[a] : f[a] * scale);
        std::string name = remark.empty() ? "T" + std::to_string(number) + " " + type : remark;
        std::string id = slug(name);
        if (id.empty()) id = "t" + std::to_string(number);
        for (int n = 2; ids.count(id); ++n) id = slug(name) + "_" + std::to_string(n);
        ids.insert(id);
        json rec{{"id", id}, {"name", name}, {"tool", t}, {"source", "linuxcnc"}};
        if (!offsets.empty()) rec["offsets"] = offsets;
        try { normalize("tools", rec, false); tools.push_back(rec); }
        catch (const OpError& e) { warnings.push_back(where + ": skipped — " + e.what()); }
    }
    return json{{"tools", tools}, {"holders", json::array()}, {"warnings", warnings}};
}

std::string library_to_linuxcnc(const json& tools, json& warnings) {
    std::ostringstream out;
    int next = 1;
    std::set<int> used;
    for (const auto& rec : tools) used.insert((int)num(obj(rec, "tool"), "number"));
    for (const auto& rec : tools) {
        const json& t = obj(rec, "tool");
        int n = (int)num(t, "number");
        if (n <= 0) {
            while (used.count(next)) ++next;
            n = next;
            used.insert(n);
            warnings.push_back("linuxcnc: " + str(rec, "id") + " had no tool number; written as T" + std::to_string(n));
        }
        const int pocket = (int)num(t, "pocket") > 0 ? (int)num(t, "pocket") : n;
        const bool turning = tool_class(tool_type_from_string(str(t, "type"))) == "turning";
        out << "T" << n << " P" << pocket;
        const json& off = obj(rec, "offsets");
        for (const char* a : {"x", "y", "z", "a", "b", "c", "u", "v", "w"})
            if (off.contains(a)) out << " " << static_cast<char>(std::toupper(a[0])) << fmt(num(off, a));
        if (turning) {
            const json& ins = obj(t, "insert");
            out << " D" << fmt(2.0 * num(ins, "nose_radius_mm", num(t, "corner_radius")));
            if (ins.contains("front_angle")) out << " I" << fmt(num(ins, "front_angle"));
            if (ins.contains("back_angle")) out << " J" << fmt(num(ins, "back_angle"));
            if (num(ins, "orientation_code") > 0) out << " Q" << (int)num(ins, "orientation_code");
            else warnings.push_back("linuxcnc: " + str(rec, "id") +
                                    " has no insert.orientation_code; Q omitted (nose compensation needs it)");
        } else {
            out << " D" << fmt(num(t, "diameter"));
        }
        std::string remark = str(rec, "name");
        std::replace(remark.begin(), remark.end(), '\n', ' ');
        out << " ;" << remark << "\n";
    }
    return out.str();
}

// ═══════════════════════════════════════════════════ format: FreeCAD toolbits ══
namespace {
// "6.00 mm" / "0.25 in" / "118 °" / 6 -> number in mm or degrees.
double quantity(const json& v, bool* ok) {
    *ok = true;
    if (v.is_number()) return v.get<double>();
    if (!v.is_string()) { *ok = false; return 0; }
    const std::string s = v.get<std::string>();
    char* end = nullptr;
    const double x = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !std::isfinite(x)) { *ok = false; return 0; }
    const std::string unit = lower(trim(end));
    if (unit.empty() || unit == "mm" || unit == "°" || unit == "deg") return x;
    if (unit == "in" || unit == "\"" || unit == "inch") return x * 25.4;
    if (unit == "cm") return x * 10;
    if (unit == "m") return x * 1000;
    if (unit == "mm/rev" || unit == "mm/tooth") return x;
    *ok = false;
    return 0;
}
struct ShapeMap { const char* shape; const char* ours; };
const ShapeMap kFreecadShapes[] = {
    {"endmill", "endmill_flat"}, {"ballend", "endmill_ball"}, {"bullnose", "endmill_bull"},
    {"torus", "endmill_bull"}, {"chamfer", "chamfer_mill"}, {"v-bit", "vbit"}, {"vbit", "vbit"},
    {"drill", "drill"}, {"dovetail", "dovetail_mill"}, {"thread-mill", "thread_mill"},
    {"threadmill", "thread_mill"}, {"slittingsaw", "slot_mill"}, {"probe", "probe"},
    {"tap", "tap"}, {"reamer", "reamer"}, {"countersink", "chamfer_mill"},
};
std::string shape_stem(const std::string& shape) {
    std::string s = lower(fs::u8path(shape).stem().u8string());
    return s;
}
}  // namespace

json library_from_freecad_bit(const json& bit, const std::string& fallback_name) {
    json tools = json::array(), warnings = json::array();
    const std::string name = str(bit, "name", fallback_name);
    const std::string who = "freecad " + (name.empty() ? std::string("toolbit") : name);
    const std::string stem = shape_stem(str(bit, "shape", str(bit, "shape-type")));
    std::string type;
    for (const auto& m : kFreecadShapes) if (stem == m.shape) type = m.ours;
    if (type.empty()) {
        warnings.push_back(who + ": shape '" + stem + "' has no Chudware equivalent; skipped");
        return json{{"tools", tools}, {"holders", json::array()}, {"warnings", warnings}};
    }
    const json& p = obj(bit, "parameter");
    auto q = [&](const char* key, double d) {
        if (!p.contains(key)) return d;
        bool ok = false;
        double v = quantity(p[key], &ok);
        if (!ok) { warnings.push_back(who + ": parameter " + key + " unreadable; ignored"); return d; }
        return v;
    };
    static const std::set<std::string> kKnown{"Diameter", "CuttingEdgeHeight", "Length", "ShankDiameter",
                                              "Flutes", "CornerRadius", "FlatRadius", "TorusRadius",
                                              "TipAngle", "CuttingEdgeAngle", "Pitch", "Chipload",
                                              "Material", "SpindleDirection", "TipDiameter", "NeckDiameter",
                                              "NeckLength", "BladeThickness", "CapDiameter", "CapHeight"};
    for (auto it = p.begin(); it != p.end(); ++it)
        if (!kKnown.count(it.key())) warnings.push_back(who + ": parameter " + it.key() + " ignored");
    const double d = q("Diameter", 0);
    json t{{"type", type}, {"diameter", d}};
    if (p.contains("CuttingEdgeHeight")) t["flute_length"] = q("CuttingEdgeHeight", 0);
    if (p.contains("Length")) t["overall_length"] = q("Length", 0);
    if (p.contains("ShankDiameter")) t["shank_diameter"] = q("ShankDiameter", 0);
    if (p.contains("Flutes")) t["flutes"] = (int)q("Flutes", 2);
    if (type == "endmill_ball") t["corner_radius"] = d * 0.5;
    if (stem == "bullnose" && p.contains("FlatRadius")) t["corner_radius"] = std::max(0.0, d * 0.5 - q("FlatRadius", 0));
    if (p.contains("TorusRadius")) t["corner_radius"] = q("TorusRadius", 0);
    if (p.contains("CornerRadius")) t["corner_radius"] = q("CornerRadius", 0);
    if (p.contains("TipAngle")) t["tip_angle"] = q("TipAngle", 0);
    if (p.contains("CuttingEdgeAngle")) t["tip_angle"] = q("CuttingEdgeAngle", 0);
    if (p.contains("Pitch")) t["thread_pitch"] = q("Pitch", 0);
    if (p.contains("Material")) t["tool_material"] = tool_material_from(str(p, "Material"), warnings, who);
    json rec{{"name", name.empty() ? type + " " + fmt(d) + "mm" : name}, {"tool", t}, {"source", "freecad"}};
    rec["id"] = slug(str(rec, "name"));
    if (p.contains("Chipload")) {
        const double fz = q("Chipload", 0);
        if (fz > 0) rec["cutting_data"] = json{{"default", json{{"fz", fz}}}};
    }
    try { normalize("tools", rec, false); tools.push_back(rec); }
    catch (const OpError& e) { warnings.push_back(who + ": skipped — " + e.what()); }
    return json{{"tools", tools}, {"holders", json::array()}, {"warnings", warnings}};
}

json library_to_freecad_bit(const json& rec, json& warnings) {
    const json& t = obj(rec, "tool");
    const std::string type = str(t, "type");
    // First shape per type (the table lists the canonical name before its aliases); spot and
    // centre drills have no toolbit shape of their own and travel as drills.
    std::string shape;
    const std::string as = (type == "spot_drill" || type == "center_drill") ? "drill" : type;
    for (const auto& m : kFreecadShapes)
        if (as == m.ours && shape.empty()) shape = m.shape;
    if (shape.empty()) {
        warnings.push_back("freecad: " + str(rec, "id") + " (" + type + ") has no FreeCAD toolbit shape; not exported");
        return json();
    }
    auto mm = [](double v) { return fmt(v) + " mm"; };
    json p{{"Diameter", mm(num(t, "diameter"))}, {"CuttingEdgeHeight", mm(num(t, "flute_length"))},
           {"Length", mm(num(t, "overall_length"))}, {"ShankDiameter", mm(num(t, "shank_diameter"))},
           {"Flutes", std::to_string((int)num(t, "flutes"))}, {"Material", str(t, "tool_material", "carbide")}};
    if (type == "endmill_bull") p["FlatRadius"] = mm(num(t, "diameter") * 0.5 - num(t, "corner_radius"));
    if (type == "drill" || type == "spot_drill" || type == "center_drill") p["TipAngle"] = fmt(num(t, "tip_angle")) + " °";
    if (type == "chamfer_mill" || type == "vbit" || type == "dovetail_mill")
        p["CuttingEdgeAngle"] = fmt(num(t, "tip_angle")) + " °";
    if (num(t, "thread_pitch") > 0) p["Pitch"] = mm(num(t, "thread_pitch"));
    if (type == "spot_drill" || type == "center_drill")
        warnings.push_back("freecad: " + str(rec, "id") + " exported with the drill shape");
    return json{{"version", 2}, {"name", str(rec, "name")}, {"shape", shape + ".fcstd"},
                {"parameter", p}, {"attribute", json::object()}};
}

// ═══════════════════════════════════════════════════════════════════ RPCs ══
Tool library_tool(const std::string& id) {
    return tool_from_record(must_entry("tools", id).rec);
}

json cam_library_list(const json& params) {
    json warnings = json::array();
    std::vector<std::string> kinds;
    if (params.contains("kind") && !str(params, "kind").empty()) kinds.push_back(plural_kind(str(params, "kind")));
    else kinds.assign(std::begin(kKinds), std::end(kKinds));
    const std::string origin = str(params, "origin");
    json out{{"schema", kSchema}, {"user_path", user_path().u8string()},
             {"starter_path", starter_path().u8string()}};
    json counts = json::object();
    for (const auto& k : kinds) {
        json items = json::array();
        for (const auto& e : merged(k, &warnings))
            if (origin.empty() || e.origin == origin) items.push_back(summary(k, e));
        counts[k] = items.size();
        out[k] = items;
    }
    out["counts"] = counts;
    out["warnings"] = warnings;
    return out;
}

json cam_library_search(const json& params) {
    json warnings = json::array();
    std::vector<std::string> kinds;
    if (!str(params, "kind").empty()) kinds.push_back(plural_kind(str(params, "kind")));
    else kinds.assign(std::begin(kKinds), std::end(kKinds));
    std::vector<std::string> terms;
    {
        std::string q = lower(str(params, "query")), cur;
        for (char c : q + " ") {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_') cur += c;
            else if (!cur.empty()) { terms.push_back(cur); cur.clear(); }
        }
    }
    const std::string type = str(params, "type");
    if (!type.empty() && !strict_tool_type(type) && !strict_op_type(type))
        throw OpError("invalid_params", "type '" + type + "' is neither a tool type nor an operation type");
    const double dia = num(params, "diameter", 0), dmin = num(params, "diameter_min", 0),
                 dmax = num(params, "diameter_max", 0), dtol = num(params, "tolerance", 0.01);
    const std::string material = str(params, "material");
    std::string mat_group;
    if (!material.empty()) {
        if (!cutting_keys().count(material))
            throw OpError("invalid_params", "material '" + material +
                          "' is not a cam_materials() id or material group");
        const MaterialData* m = CuttingDB::builtin().find(material);
        mat_group = m ? m->group : std::string();
    }
    const std::string origin = str(params, "origin");
    const int limit = std::max(1, (int)num(params, "limit", 50));
    json results = json::array();
    int total = 0;
    int without_cutting_data = 0;  // matched every other filter, but carry no data for `material`
    for (const auto& k : kinds) {
        for (const auto& e : merged(k, &warnings)) {
            if (!origin.empty() && e.origin != origin) continue;
            const json& r = e.rec;
            const std::string hay = haystack(r);
            bool ok = true;
            for (const auto& term : terms) ok = ok && hay.find(term) != std::string::npos;
            if (!ok) continue;
            if (!type.empty()) {
                if (k == "tools" && str(obj(r, "tool"), "type") != type) continue;
                if (k == "templates" && str(obj(r, "operation"), "type") != type && str(r, "tool_type") != type) continue;
                if (k != "tools" && k != "templates") continue;
            }
            if (dia > 0 || dmin > 0 || dmax > 0) {
                double d = k == "tools" ? num(obj(r, "tool"), "diameter") : k == "holders" ? num(r, "diameter") : -1;
                if (d < 0) continue;
                if (dia > 0 && std::fabs(d - dia) > dtol) continue;
                if (dmin > 0 && d < dmin - 1e-9) continue;
                if (dmax > 0 && d > dmax + 1e-9) continue;
            }
            if (!material.empty()) {
                if (k != "tools" && k != "templates") continue;
                const json& cd = obj(r, "cutting_data");
                if (!cd.contains(material) && !(mat_group.size() && cd.contains(mat_group)) &&
                    !cd.contains("default")) {
                    ++without_cutting_data;
                    continue;
                }
            }
            ++total;
            if ((int)results.size() < limit) results.push_back(summary(k, e));
        }
    }
    // Most starter tools carry no cutting data of their own (feeds come from the cutting
    // database), so a material filter alone can empty the result: say so instead of "none".
    if (total == 0 && without_cutting_data > 0)
        warnings.push_back("no entry carries its own cutting data for '" + material + "'; " +
                           std::to_string(without_cutting_data) +
                           " match the other filters and take feeds for it from the cutting "
                           "database when applied: search again without material=");
    return json{{"results", results}, {"total", total}, {"truncated", total > (int)results.size()},
                {"warnings", warnings}};
}

// A library machine with a toolhead fitted, or OpError for an unknown head.
MachineRecord fitted_machine(const Entry& e, const std::string& head) {
    try {
        return machine_record_with_head(machine_record_from_json(e.rec), head);
    } catch (const std::invalid_argument& ex) {
        throw OpError("invalid_params", ex.what(), json{{"head", head}});
    }
}

json cam_library_get(const json& params) {
    const std::string kind = plural_kind(str(params, "kind", "tool"));
    Entry e = must_entry(kind, str(params, "id"));
    json r = e.rec;
    r["origin"] = e.origin;
    if (kind == "machines") {
        // the profile as a job uses it: the record kind, and the Machine with a head fitted
        r["machine_kind"] = str(e.rec, "kind", "mill3");
        const MachineRecord rec = fitted_machine(e, str(params, "head"));
        r["head"] = rec.default_head;
        r["machine"] = rec.machine.to_json();
        r["post_dialect"] = rec.post_dialect;
        if (!rec.post_overrides.empty()) r["post_overrides"] = rec.post_overrides;
        r["fit"] = post_fit(rec.machine, rec.post_dialect, rec.post_overrides).warnings;
    }
    r["kind"] = singular(kind);
    return r;
}

json cam_library_save(const json& params) {
    const std::string kind = plural_kind(str(params, "kind", "tool"));
    json entry = params.value("entry", json::object());
    json warnings = json::array();
    normalize(kind, entry, true, &warnings);
    const std::string id = str(entry, "id");
    std::lock_guard<std::mutex> lk(g_lib_mtx);
    json doc = load_layer(user_path(), /*strict=*/true, nullptr);
    bool replaced = false;
    for (auto& e : doc[kind])
        if (str(e, "id") == id) {
            if (!params.value("replace", true))
                throw OpError("exists", singular(kind) + " '" + id + "' already exists in the user library",
                              json{{"id", id}});
            e = entry;
            replaced = true;
        }
    if (!replaced) doc[kind].push_back(entry);
    write_user(doc);
    return json{{"id", id}, {"kind", singular(kind)}, {"origin", "user"}, {"replaced", replaced},
                {"path", user_path().u8string()}, {"entry", entry}, {"warnings", warnings}};
}

json cam_library_delete(const json& params) {
    const std::string kind = plural_kind(str(params, "kind", "tool"));
    const std::string id = str(params, "id");
    std::lock_guard<std::mutex> lk(g_lib_mtx);
    json doc = load_layer(user_path(), /*strict=*/true, nullptr);
    auto& a = doc[kind];
    const auto before = a.size();
    a.erase(std::remove_if(a.begin(), a.end(), [&](const json& e) { return str(e, "id") == id; }), a.end());
    if (a.size() == before) {
        auto all = merged(kind, nullptr);
        if (const Entry* e = find_entry(all, id))
            throw OpError("read_only", singular(kind) + " '" + id + "' is a " + e->origin +
                          " entry and cannot be deleted; save a user copy with the same id to override it",
                          json{{"id", id}, {"origin", e->origin}});
        throw OpError("unknown_entry", "no " + singular(kind) + " '" + id + "' in the user library", json{{"id", id}});
    }
    write_user(doc);
    // A starter entry with the same id becomes visible again.
    auto all = merged(kind, nullptr);
    const Entry* still = find_entry(all, id);
    return json{{"deleted", id}, {"kind", singular(kind)}, {"path", user_path().u8string()},
                {"now_visible", still ? json(still->origin) : json(nullptr)}};
}

namespace {
std::string detect_format(const fs::path& p, const std::string& text) {
    const std::string ext = lower(p.extension().u8string());
    if (ext == ".tbl") return "linuxcnc";
    if (ext == ".fctb" || ext == ".fctl") return "freecad";
    if (ext == ".tools") return "fusion360";
    json j = json::parse(text, nullptr, false);
    if (j.is_object()) {
        if (str(j, "schema") == kSchema) return "chudware";
        if (j.contains("data")) return "fusion360";
        if (j.contains("shape") || (j.contains("tools") && arr(j, "tools").size() && arr(j, "tools")[0].contains("path")))
            return "freecad";
    }
    // A text table of T-words.
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';') continue;
        return (line[0] == 'T' || line[0] == 't') ? "linuxcnc" : "";
    }
    return "";
}
}  // namespace

json cam_library_import(const json& params) {
    const std::string path_s = str(params, "path");
    if (path_s.empty()) throw OpError("invalid_params", "cam_library_import needs a path");
    const fs::path path = fs::u8path(path_s);
    std::string format = lower(str(params, "format", "auto"));
    std::string text;
    if (lower(path.extension().u8string()) == ".tools") {
        text = read_zip_member(path_s, "tools.json", "cam_library_import");
    } else {
        text = read_file(path, "cam_library_import");
    }
    if (format.empty() || format == "auto") format = detect_format(path, text);
    json lib;
    if (format == "fusion360" || format == "fusion") {
        lib = library_from_fusion360(parse_json(text, "fusion360"));
    } else if (format == "linuxcnc" || format == "tbl") {
        lib = library_from_linuxcnc(text, str(params, "units", "mm"));
    } else if (format == "freecad") {
        json j = parse_json(text, "freecad");
        if (lower(path.extension().u8string()) == ".fctl" || (j.contains("tools") && !j.contains("shape"))) {
            lib = json{{"tools", json::array()}, {"holders", json::array()}, {"warnings", json::array()}};
            for (const auto& entry : arr(j, "tools")) {
                const std::string rel = str(entry, "path");
                std::vector<fs::path> tries{path.parent_path() / fs::u8path(rel),
                                            path.parent_path().parent_path() / "Bit" / fs::u8path(rel),
                                            path.parent_path().parent_path() / "Bit" / fs::u8path(rel).filename()};
                fs::path found;
                std::error_code ec;
                for (const auto& t : tries) if (fs::is_regular_file(t, ec)) { found = t; break; }
                if (found.empty()) {
                    lib["warnings"].push_back("freecad: toolbit '" + rel + "' not found next to the library or in ../Bit");
                    continue;
                }
                json bit = parse_json(read_file(found, "freecad"), "freecad " + found.u8string());
                json one = library_from_freecad_bit(bit, found.stem().u8string());
                for (auto& t : one["tools"]) {
                    if (entry.contains("nr")) t["tool"]["number"] = (int)num(entry, "nr");
                    lib["tools"].push_back(t);
                }
                for (auto& w : one["warnings"]) lib["warnings"].push_back(w);
            }
        } else {
            lib = library_from_freecad_bit(j, path.stem().u8string());
        }
    } else if (format == "chudware") {
        json j = parse_json(text, "chudware");
        lib = json{{"warnings", json::array()}};
        for (const char* k : kKinds) lib[k] = arr(j, k);
    } else {
        throw OpError("invalid_params", "cannot tell the library format of " + path_s +
                      "; pass format = fusion360 | linuxcnc | freecad | chudware", json{{"path", path_s}});
    }
    json warnings = lib.value("warnings", json::array());
    const std::string prefix = str(params, "id_prefix");
    const bool save = params.value("save", true);
    const bool replace = params.value("replace", false);
    json imported = json::array();
    if (!save) {
        for (const char* k : kKinds)
            for (const auto& e : arr(lib, k)) imported.push_back(summary(k, Entry{e, "import"}));
        return json{{"format", format}, {"saved", false}, {"imported", imported}, {"warnings", warnings},
                    {"entries", lib}};
    }
    std::lock_guard<std::mutex> lk(g_lib_mtx);
    json doc = load_layer(user_path(), /*strict=*/true, nullptr);
    std::map<std::string, std::string> renamed;  // holder id remap within this batch
    for (const char* kc : {"holders", "machines", "tools", "templates", "stocks"}) {
        const std::string k = kc;
        std::set<std::string> taken;
        for (const auto& e : merged(k, nullptr)) taken.insert(str(e.rec, "id"));
        for (const auto& e : doc[k]) taken.insert(str(e, "id"));
        for (json e : arr(lib, kc)) {
            std::string id = prefix + str(e, "id");
            if (!replace) {
                std::string base = id;
                for (int n = 2; taken.count(id); ++n) id = base + "_" + std::to_string(n);
            }
            if (k == "holders") renamed[str(e, "id")] = id;
            e["id"] = id;
            if (k == "tools" && !str(e, "holder_id").empty() && renamed.count(str(e, "holder_id")))
                e["holder_id"] = renamed[str(e, "holder_id")];
            if (k == "tools" && str(e, "source").empty()) e["source"] = format;
            try {
                normalize(k, e);
            } catch (const OpError& ex) {
                warnings.push_back(singular(k) + " '" + id + "' skipped — " + ex.what());
                continue;
            }
            bool done = false;
            for (auto& x : doc[k]) if (str(x, "id") == id) { x = e; done = true; }
            if (!done) doc[k].push_back(e);
            taken.insert(id);
            imported.push_back(summary(k, Entry{e, "user"}));
        }
        // Holders land before tools and tools before templates, so references resolve.
        write_user(doc);
    }
    return json{{"format", format}, {"saved", true}, {"imported", imported}, {"warnings", warnings},
                {"path", user_path().u8string()}};
}

json cam_library_export(const json& params) {
    const std::string path_s = str(params, "path");
    if (path_s.empty()) throw OpError("invalid_params", "cam_library_export needs a path");
    const fs::path path = fs::u8path(path_s);
    const std::string ext = lower(path.extension().u8string());
    std::string format = lower(str(params, "format"));
    if (format.empty())
        format = ext == ".tbl" ? "linuxcnc" : (ext == ".fctl" || ext == ".fctb") ? "freecad"
               : ext == ".tools" ? "fusion360" : "chudware";
    std::set<std::string> ids;
    for (const auto& i : arr(params, "ids")) if (i.is_string()) ids.insert(i.get<std::string>());
    const std::string origin = str(params, "origin");
    json warnings = json::array();
    auto pick = [&](const std::string& k) {
        json out = json::array();
        for (const auto& e : merged(k, &warnings)) {
            if (!origin.empty() && e.origin != origin) continue;
            if (!ids.empty() && !ids.count(str(e.rec, "id"))) continue;
            if (k == "machines" && e.origin == "builtin" && ids.empty()) continue;
            out.push_back(e.rec);
        }
        return out;
    };
    json tools = pick("tools");
    json all_holders = json::array();
    for (const auto& e : merged("holders", nullptr)) all_holders.push_back(e.rec);
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    auto write_text = [&](const fs::path& p, const std::string& data) {
        std::ofstream fh(p, std::ios::binary | std::ios::trunc);
        if (!fh) throw OpError("io_error", "cam_library_export: cannot write " + p.u8string());
        fh << data;
    };
    json files = json::array();
    int count = 0;
    if (format == "chudware") {
        json doc = empty_library();
        doc["tools"] = tools;
        // Holders and tools a selection depends on travel with it.
        std::set<std::string> need_h;
        for (const auto& t : tools) if (!str(t, "holder_id").empty()) need_h.insert(str(t, "holder_id"));
        for (const auto& h : all_holders)
            if ((ids.empty() && origin.empty()) || need_h.count(str(h, "id")) || ids.count(str(h, "id")))
                doc["holders"].push_back(h);
        doc["templates"] = pick("templates");
        doc["machines"] = pick("machines");
        for (const char* k : kKinds) count += (int)doc[k].size();
        write_text(path, doc.dump(2) + "\n");
        files.push_back(path.u8string());
    } else if (format == "fusion360" || format == "fusion") {
        json doc = library_to_fusion360(tools, all_holders, warnings);
        count = (int)doc["data"].size();
        const std::string data = doc.dump(2);
        if (ext == ".tools") {
            mz_zip_archive zip{};
            if (!mz_zip_writer_init_file(&zip, path_s.c_str(), 0))
                throw OpError("io_error", "cam_library_export: cannot write " + path_s);
            bool ok = mz_zip_writer_add_mem(&zip, "tools.json", data.data(), data.size(), MZ_BEST_COMPRESSION);
            ok = mz_zip_writer_finalize_archive(&zip) && ok;
            mz_zip_writer_end(&zip);
            if (!ok) throw OpError("io_error", "cam_library_export: failed to write " + path_s);
        } else {
            write_text(path, data + "\n");
        }
        files.push_back(path.u8string());
    } else if (format == "linuxcnc" || format == "tbl") {
        const std::string text = library_to_linuxcnc(tools, warnings);
        count = (int)std::count(text.begin(), text.end(), '\n');
        write_text(path, text);
        files.push_back(path.u8string());
    } else if (format == "freecad") {
        json lib{{"version", 1}, {"tools", json::array()}};
        int nr = 0;
        for (const auto& rec : tools) {
            json bit = library_to_freecad_bit(rec, warnings);
            if (bit.is_null()) continue;
            ++nr;
            const int number = (int)num(obj(rec, "tool"), "number") > 0 ? (int)num(obj(rec, "tool"), "number") : nr;
            if (ext == ".fctb") {
                if (count) { warnings.push_back("freecad: a .fctb holds one toolbit; extra tools not written"); break; }
                write_text(path, bit.dump(2) + "\n");
                files.push_back(path.u8string());
                ++count;
                continue;
            }
            const fs::path bp = path.parent_path() / fs::u8path(str(rec, "id") + ".fctb");
            write_text(bp, bit.dump(2) + "\n");
            files.push_back(bp.u8string());
            lib["tools"].push_back(json{{"nr", number}, {"path", bp.filename().u8string()}});
            ++count;
        }
        if (ext != ".fctb") {
            write_text(path, lib.dump(2) + "\n");
            files.insert(files.begin(), path.u8string());
        }
    } else {
        throw OpError("invalid_params", "unknown export format '" + format +
                      "'; use chudware | fusion360 | linuxcnc | freecad");
    }
    return json{{"format", format}, {"path", path.u8string()}, {"count", count}, {"files", files},
                {"warnings", warnings}};
}

// ─────────────────────────────────────────────────────────────── apply ──
namespace {
int next_free_number(const Job& job) {
    int n = 1;
    std::set<int> used;
    for (const auto& t : job.tools.tools) used.insert(t.number);
    while (used.count(n)) ++n;
    return n;
}
const Setup* pick_setup(const Job& job, const std::string& setup_id) {
    if (!setup_id.empty()) {
        for (const auto& s : job.setups) if (s.id == setup_id) return &s;
        throw OpError("unknown_setup", "no such setup: " + setup_id, json{{"setup_id", setup_id}});
    }
    return job.setups.empty() ? nullptr : &job.setups.front();
}
// Add a library tool to the job (or reuse an identical one already there); returns its number.
int ensure_tool(const std::string& doc_id, const Job& job, const std::string& tool_id, int number,
                bool replace, json& ops, json& notes) {
    Tool t = library_tool(tool_id);
    if (number <= 0) {
        for (const auto& jt : job.tools.tools)
            if (jt.name == t.name && jt.type == t.type && std::fabs(jt.diameter - t.diameter) < 1e-9) {
                notes.push_back("reused T" + std::to_string(jt.number) + " (" + jt.name + ")");
                return jt.number;
            }
        number = t.number > 0 && !job.tools.find(t.number) ? t.number : next_free_number(job);
    } else if (job.tools.find(number) && !replace) {
        throw OpError("exists", "T" + std::to_string(number) + " is already in the job; pass replace=true or another number",
                      json{{"number", number}, {"doc_id", doc_id}});
    }
    t.number = number;
    ops.push_back(json{{"op", "add_tool"}, {"tool", t.to_json()}});
    notes.push_back("added T" + std::to_string(number) + " " + t.name);
    return number;
}
}  // namespace

json cam_library_apply(const json& params) {
    const std::string doc_id = str(params, "doc_id");
    const std::string kind = plural_kind(str(params, "kind", "tool"));
    const std::string id = str(params, "id");
    const Job job = Job::from_json(cam_job_json(doc_id));
    const int number = (int)num(params, "number", 0);
    const bool replace = params.value("replace", false);
    json ops = json::array(), notes = json::array();
    json result{{"kind", singular(kind)}, {"id", id}};
    if (kind == "tools") {
        must_entry(kind, id);
        const int n = ensure_tool(doc_id, job, id, number, replace, ops, notes);
        result["number"] = n;
    } else if (kind == "holders") {
        Entry h = must_entry(kind, id);
        if (number <= 0 || !job.tools.find(number))
            throw OpError("unknown_tool", "applying a holder needs the job tool number it goes on", json{{"number", number}});
        ops.push_back(json{{"op", "update_tool"}, {"number", number},
                           {"tool", json{{"holder_diameter", num(h.rec, "diameter")},
                                         {"holder_length", num(h.rec, "length")}}}});
        result["number"] = number;
        notes.push_back("T" + std::to_string(number) + " holder set to " + str(h.rec, "name"));
    } else if (kind == "stocks") {
        Entry e = must_entry(kind, id);
        const Setup* su = pick_setup(job, str(params, "setup_id"));
        if (!su) throw OpError("invalid_op", "the job has no setup to put the stock on");
        Stock st = Stock::from_json(obj(e.rec, "stock"));
        if (!str(params, "material").empty()) st.material = str(params, "material");
        const bool box_allowance = st.type == StockType::BoxOffset;
        const bool cyl_allowance = st.type == StockType::CylinderOffset && st.radius == 0 && st.height == 0;
        if (box_allowance || cyl_allowance) {
            // The part's box is the setup's current allowance stock less its allowances.
            const Stock& cur = su->stock;
            const bool has_part = cur.type == StockType::BoxOffset && cur.max.x > cur.min.x &&
                                  cur.max.y > cur.min.y && cur.max.z > cur.min.z;
            if (!has_part)
                throw OpError("invalid_op",
                              "stock '" + id + "' is an allowance around the part, and setup " + su->id +
                              " has no part-sized stock to measure it from; set the stock from the part "
                              "first (cam_set_stock with type box_offset)",
                              json{{"setup_id", su->id}});
            const Vec3 lo{cur.min.x + cur.off_xy, cur.min.y + cur.off_xy, cur.min.z + cur.off_zbot};
            const Vec3 hi{cur.max.x - cur.off_xy, cur.max.y - cur.off_xy, cur.max.z - cur.off_ztop};
            if (box_allowance) {
                st.min = {lo.x - st.off_xy, lo.y - st.off_xy, lo.z - st.off_zbot};
                st.max = {hi.x + st.off_xy, hi.y + st.off_xy, hi.z + st.off_ztop};
            } else {
                // Posted as the grown bar itself: the simulator and the audit read a plain
                // cylinder the same way.
                st.type = StockType::Cylinder;
                st.base = {(lo.x + hi.x) * 0.5, (lo.y + hi.y) * 0.5, lo.z - st.off_axial};
                st.radius = 0.5 * std::max(hi.x - lo.x, hi.y - lo.y) + st.off_radial;
                st.height = hi.z - lo.z + 2 * st.off_axial;
            }
        }
        ops.push_back(json{{"op", "set_stock"}, {"setup_id", su->id}, {"stock", st.to_json()}});
        result["setup_id"] = su->id;
        result["stock"] = st.to_json();
        notes.push_back("setup " + su->id + " stock set to " + str(e.rec, "name", id));
    } else if (kind == "machines") {
        Entry m = must_entry(kind, id);
        const Setup* su = pick_setup(job, str(params, "setup_id"));
        if (!su) throw OpError("invalid_op", "the job has no setup to put the machine on");
        const MachineRecord rec = fitted_machine(m, str(params, "head"));
        ops.push_back(json{{"op", "set_machine"}, {"setup_id", su->id}, {"machine", rec.machine.to_json()}});
        if (params.value("set_post", true) && !rec.post_dialect.empty())
            ops.push_back(json{{"op", "set_post"}, {"post", rec.post_dialect},
                               {"post_options", json{{"overrides", rec.post_overrides}}}});
        result["setup_id"] = su->id;
        result["post_dialect"] = rec.post_dialect;
        if (!rec.default_head.empty()) result["head"] = rec.default_head;
        json fit = json::array();
        for (const std::string& w : post_fit(rec.machine, rec.post_dialect, rec.post_overrides).warnings)
            fit.push_back(w);
        result["warnings"] = fit;
        notes.push_back("setup " + su->id + " machine set to " + rec.label);
        if (!rec.verified)
            notes.push_back("the profile's limits are starting values: measure your machine's travel, "
                            "speeds and clearance, then save it with verified: true");
    } else {
        Entry tpl = must_entry(kind, id);
        const json& r = tpl.rec;
        const Setup* su = pick_setup(job, str(params, "setup_id"));
        if (!su) throw OpError("invalid_op", "the job has no setup; add one before applying an operation template");
        int tn = number;
        Tool tool;
        if (tn > 0) {
            const Tool* jt = job.tools.find(tn);
            if (!jt) {
                if (str(r, "tool_id").empty())
                    throw OpError("unknown_tool", "no T" + std::to_string(tn) + " in the job", json{{"number", tn}});
                tn = ensure_tool(doc_id, job, str(r, "tool_id"), tn, false, ops, notes);
                tool = library_tool(str(r, "tool_id"));
            } else {
                tool = *jt;
            }
        } else if (!str(r, "tool_id").empty()) {
            tn = ensure_tool(doc_id, job, str(r, "tool_id"), 0, false, ops, notes);
            tool = library_tool(str(r, "tool_id"));
            if (const Tool* jt = job.tools.find(tn)) tool = *jt;
        } else {
            throw OpError("invalid_params", "template '" + id + "' names no tool; pass the job tool number",
                          json{{"tool_type", str(r, "tool_type")}});
        }
        const std::string want = str(r, "tool_type");
        if (!want.empty() && to_string(tool.type) != want)
            throw OpError("invalid_params", "template '" + id + "' needs a " + want + " but T" + std::to_string(tn) +
                          " is a " + to_string(tool.type), json{{"tool_type", want}});
        json opj = obj(r, "operation");
        if (params.contains("operation") && params["operation"].is_object()) opj.update(params["operation"]);
        opj["tool_number"] = tn;
        if (str(opj, "name").empty()) opj["name"] = str(r, "name");
        // 2D heads: the chosen consumable sets kerf and pierce/cut heights unless the template does.
        const json& cons = arr(tool.head, "consumables");
        if (!cons.empty()) {
            const std::string want_c = str(params, "consumable", str(r, "consumable"));
            const json* c = &cons[0];
            for (const auto& x : cons) if (str(x, "id") == want_c) c = &x;
            if (!want_c.empty() && str(*c, "id") != want_c)
                throw OpError("invalid_params", "tool has no consumable '" + want_c + "'", json{{"consumable", want_c}});
            auto set_if = [&](const char* opk, const char* ck) {
                if (num(opj, opk) <= 0 && num(*c, ck) > 0) opj[opk] = num(*c, ck);
            };
            set_if("kerf_override", "kerf_mm");
            set_if("pierce_height", "pierce_height_mm");
            set_if("cut_height", "cut_height_mm");
            set_if("pierce_delay", "pierce_delay_s");
            result["consumable"] = str(*c, "id");
        }
        // Template feeds-by-material: resolve for this setup's material and machine.
        const json& tcd = obj(r, "cutting_data");
        if (!tcd.empty()) {
            Tool ft = tool;
            for (auto it = tcd.begin(); it != tcd.end(); ++it) ft.cutting_overrides[it.key()] = it.value();
            Operation op = Operation::from_json(opj);
            const std::string material = su->stock.material.empty() ? "aluminum" : su->stock.material;
            Feeds f = compute_feeds(su->machine, ft, op, material);
            apply_feeds(op, f);
            for (const char* k : {"rpm", "feed", "plunge", "lead_feed", "ramp_feed", "stepover", "stepdown"})
                if (num(opj, k) <= 0) opj[k] = op.to_json()[k];
            result["feeds"] = f.to_json();
            result["material"] = material;
        }
        json add{{"op", "add_operation"}, {"setup_id", su->id}, {"operation", opj}, {"ref", "template"}};
        ops.push_back(add);
        result["setup_id"] = su->id;
        result["tool_number"] = tn;
    }
    json applied = cam_apply_ops(doc_id, -1, ops);
    if (applied.contains("id_map") && applied["id_map"].contains("template"))
        result["op_id"] = applied["id_map"]["template"];
    result["revision"] = applied["revision"];
    result["notes"] = notes;
    return result;
}

}  // namespace cam
}  // namespace chudware
