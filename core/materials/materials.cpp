// core/materials/materials.cpp — see materials.h. Mirrors
// engine_oracle/materials/registry.py: the alias index (key/name/aliases, lower-cased,
// later rows overwrite), the FEA legacy-shape seam and the CAM fold-in seam.
#include "materials/materials.h"
#include "util/source_paths.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

namespace chudware {
namespace materials {

const char* const kCamFields[10] = {"sfm_mill",     "sfm_drill",   "sfm_turn",
                                    "hss_factor",   "fz_ref",      "fz_ref_dia",
                                    "stepover_frac", "stepdown_frac", "plunge_frac",
                                    "cut_feed_ref"};

namespace {

using ojson = nlohmann::ordered_json;

// Resolve registry.json exactly like core/cam/feeds.cpp::resolve_registry_path:
// env override first (tests + explicit installs), then the %APPDATA%/Chudware (XDG on
// *nix) data root. Empty path when no root is discoverable.
std::filesystem::path resolve_registry_path() {
    namespace fs = std::filesystem;
    if (const char* env = std::getenv("CHUDWARE_MATERIALS_REGISTRY"); env && env[0])
        return fs::path(env);
    fs::path root;
#ifdef _WIN32
    if (const char* base = std::getenv("APPDATA"); base && base[0]) root = fs::path(base) / "Chudware";
#else
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0])
        root = fs::path(xdg) / "Chudware";
    else if (const char* home = std::getenv("HOME"); home && home[0])
        root = fs::path(home) / ".local" / "share" / "Chudware";
#endif
    if (!root.empty()) {
        const fs::path p = root / "materials" / "registry.json";
        if (fs::exists(p)) return p;
    }
    // The installed seed, which chudware-hostd exports from its own install directory.
    if (const char* seed = std::getenv("CHUDWARE_BUNDLED_MATERIALS_REGISTRY"); seed && seed[0])
        return fs::path(seed);
    return fs::path(source::materialsRegistry);  // bundled repo seed (last resort)
}

std::string lower(const std::string& s) {
    std::string out = s;
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string strip(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\n\r\f\v");
    if (first == std::string::npos) return "";
    const size_t last = s.find_last_not_of(" \t\n\r\f\v");
    return s.substr(first, last - first + 1);
}

// The parsed registry doc, cached once (the Python oracle lru_caches the same way).
// ordered_json internally so iteration order matches the JSON file (alias-overwrite
// order, fea_table / cam_materials row order). Absent/unparseable -> null.
const ojson& doc() {
    static const ojson d = [] {
        const std::filesystem::path p = resolve_registry_path();
        if (p.empty()) return ojson();
        std::ifstream f(p);
        if (!f.good()) return ojson();
        try {
            return ojson::parse(f);
        } catch (...) {
            return ojson();
        }
    }();
    return d;
}

const ojson& mats() {
    static const ojson empty = ojson::object();
    const ojson& d = doc();
    if (!d.is_object() || !d.contains("materials")) return empty;
    return d["materials"];
}

// Lower-cased alias/name/key -> canonical key, built once from the seed (file order,
// later rows overwrite — Python dict semantics).
const ojson& alias_index() {
    static const ojson idx = [] {
        ojson out = ojson::object();
        for (auto it = mats().begin(); it != mats().end(); ++it) {
            const std::string key = it.key();
            const ojson& rec = it.value();
            out[lower(key)] = key;
            if (rec.contains("name") && rec["name"].is_string())
                out[strip(lower(rec["name"].get<std::string>()))] = key;
            if (rec.contains("aliases") && rec["aliases"].is_array())
                for (const ojson& a : rec["aliases"])
                    if (a.is_string()) out[strip(lower(a.get<std::string>()))] = key;
        }
        return out;
    }();
    return idx;
}

// A designation without its punctuation and leading metal word, so the spellings people and
// tools make up from a registry key ("al_5052_h32", "Al 6061-T6") meet the published one:
// "al_5052_h32" -> "5052h32". The metal word goes only when digits follow it.
std::string designation(const std::string& name) {
    std::string s;
    for (const char c : lower(name))
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.') s.push_back(c);
    for (const char* word : {"aluminium", "aluminum", "alu", "al", "steel", "stainless"}) {
        const std::string w = word;
        if (s.size() > w.size() && s.compare(0, w.size(), w) == 0 &&
            s[w.size()] >= '0' && s[w.size()] <= '9')
            return s.substr(w.size());
    }
    return s;
}

// designation -> canonical key; "" when two materials share one, which is never guessed at.
const std::map<std::string, std::string>& designation_index() {
    static const std::map<std::string, std::string> idx = [] {
        std::map<std::string, std::string> out;
        for (auto it = alias_index().begin(); it != alias_index().end(); ++it) {
            const std::string key = it.value().get<std::string>();
            const auto [at, fresh] = out.emplace(designation(it.key()), key);
            if (!fresh && at->second != key) at->second.clear();
        }
        return out;
    }();
    return idx;
}

// ordered -> plain json boundary conversion (the registry is ~25 KB; records are tiny).
json plain(const ojson& v) { return json::parse(v.dump()); }

// A custom material is self-describing: its key carries the properties, so it survives
// save, reopen, assembly loading and another machine without any table of its own.
// Shape: "custom:<label>;rho=<g/cm3>[;mass_g=<g>][;E=<MPa>;nu=<->;yield=<MPa>[;uts=<MPa>]]".
// It is user-supplied data (a purchased-part stand-in or a datasheet the registry lacks),
// stamped as such in provenance. Malformed or implausible keys are not materials.
constexpr const char* kCustomPrefix = "custom:";

struct Custom {
    std::string label;
    std::map<std::string, double> values;  // rho, mass_g, e, nu, yield, uts
};

bool parse_custom(const std::string& raw, Custom& out) {
    const std::string s = strip(lower(raw));
    const std::string prefix = kCustomPrefix;
    if (s.compare(0, prefix.size(), prefix) != 0) return false;
    std::vector<std::string> parts;
    size_t start = prefix.size();
    while (true) {
        const size_t semi = s.find(';', start);
        parts.push_back(strip(s.substr(start, semi == std::string::npos ? std::string::npos
                                                                         : semi - start)));
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    out.label = parts.front();
    if (out.label.empty() || out.label.size() > 64 || out.label.find('=') != std::string::npos)
        return false;
    for (size_t i = 1; i < parts.size(); ++i) {
        const size_t eq = parts[i].find('=');
        if (eq == std::string::npos) return false;
        const std::string name = strip(parts[i].substr(0, eq));
        if (name != "rho" && name != "mass_g" && name != "e" && name != "nu" &&
            name != "yield" && name != "uts")
            return false;
        const std::string text = strip(parts[i].substr(eq + 1));
        char* end = nullptr;
        const double v = std::strtod(text.c_str(), &end);
        if (text.empty() || end != text.c_str() + text.size() || !std::isfinite(v) ||
            out.values.count(name))
            return false;
        out.values[name] = v;
    }
    const auto has = [&](const char* k) { return out.values.count(k) != 0; };
    if (!has("rho") || out.values["rho"] <= 0.0 || out.values["rho"] > 25.0) return false;
    if (has("mass_g") && out.values["mass_g"] <= 0.0) return false;
    // Stiffness is all-or-nothing: E, nu and yield together make an isotropic solve model.
    const int mech = int(has("e")) + int(has("nu")) + int(has("yield"));
    if (mech != 0 && mech != 3) return false;
    if (has("uts") && mech == 0) return false;
    if (mech == 3 && (out.values["e"] <= 0.0 || out.values["nu"] <= -1.0 ||
                      out.values["nu"] >= 0.5 || out.values["yield"] <= 0.0))
        return false;
    return true;
}

std::string number(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

// The canonical spelling of a parsed custom key (fixed field order, %.6g numbers).
std::string custom_key(const Custom& c) {
    std::string key = std::string(kCustomPrefix) + c.label;
    for (const char* k : {"rho", "mass_g", "e", "nu", "yield", "uts"}) {
        const auto it = c.values.find(k);
        if (it != c.values.end())
            key += std::string(";") + (std::string(k) == "e" ? "E" : k) + "=" + number(it->second);
    }
    return key;
}

json custom_record(const Custom& c) {
    json mech = {{"density_g_cm3", c.values.at("rho")}};
    const bool isotropic = c.values.count("e") != 0;
    if (isotropic) {
        mech["E_mpa"] = c.values.at("e");
        mech["nu"] = c.values.at("nu");
        mech["yield_mpa"] = c.values.at("yield");
        if (c.values.count("uts")) mech["ultimate_mpa"] = c.values.at("uts");
    }
    json rec = {{"key", custom_key(c)},
                {"name", c.label},
                {"category", "custom"},
                {"mechanical", mech},
                {"provenance", {{"source", "user-supplied custom material (set_material)"},
                                {"source_type", "user"}}}};
    if (!isotropic) rec["constitutive_model"] = "custom_density_only";
    if (c.values.count("mass_g")) rec["target_mass_g"] = c.values.at("mass_g");
    return rec;
}

}  // namespace

std::string registry_path() { return resolve_registry_path().string(); }

bool available() { return doc().is_object(); }

json all_materials() { return plain(mats()); }

std::string resolve_key(const std::string& name) {
    if (name.empty()) return "";
    if (Custom c; parse_custom(name, c)) return custom_key(c);
    const std::string k = strip(lower(name));
    const auto it = alias_index().find(k);
    if (it != alias_index().end() && it->is_string()) return it->get<std::string>();
    const auto loose = designation_index().find(designation(k));
    return loose == designation_index().end() ? "" : loose->second;
}

json get(const std::string& name) {
    if (Custom c; parse_custom(name, c)) return custom_record(c);
    const std::string key = resolve_key(name);
    if (key.empty()) return json();
    ojson rec = mats()[key];
    rec["key"] = key;
    return plain(rec);
}

json density(const std::string& name) {
    const json rec = get(name);
    if (rec.is_null()) return json();
    const auto it = rec.find("mechanical");
    if (it == rec.end() || !it->is_object()) return json();
    const auto d = it->find("density_g_cm3");
    return d == it->end() ? json() : *d;
}

json fea_table() {
    const ojson& d = doc();
    ojson out = ojson::object();
    if (!d.is_object() || !d.contains("fea_canonical")) return json::object();
    for (auto it = d["fea_canonical"].begin(); it != d["fea_canonical"].end(); ++it) {
        const ojson& rec = mats()[it.value().get<std::string>()];
        const ojson& mech = rec["mechanical"];
        ojson row = {{"name", rec["name"]}};
        for (const char* f : {"E_mpa", "nu", "density_g_cm3", "yield_mpa", "ultimate_mpa",
                              "endurance_mpa"})
            row[f] = mech[f];
        out[it.key()] = std::move(row);
    }
    return plain(out);
}

json fea_aliases() {
    const ojson& d = doc();
    if (!d.is_object() || !d.contains("fea_aliases")) return json::object();
    return plain(d["fea_aliases"]);
}

json cam_data(const std::string& name) {
    const json rec = get(name);
    if (rec.is_null()) return json();
    const auto it = rec.find("cam");
    if (it == rec.end() || !it->is_object()) return json();
    return *it;
}

std::string cam_material_id(const std::string& name) {
    const json cam = cam_data(name);
    if (cam.is_null()) return "";
    const auto it = cam.find("id");
    if (it == cam.end() || !it->is_string() || it->get<std::string>().empty()) return "";
    return it->get<std::string>();
}

namespace {

struct Look {
    const char* family;
    float color[3];
    float metallic;
    float roughness;
};

// Default finishes per material family. The values mirror the visual presets agents and the
// PropertyManager already use (services/mcp/cad_common.py _APPEARANCE_PRESETS) where a family
// exists there. The renderer has no transparency or procedural textures, so glass and clear
// polymers read as pale glossy surfaces and carbon fibre as a plain near-black satin.
constexpr Look kLooks[] = {
    {"aluminum", {0.83f, 0.85f, 0.88f}, 0.90f, 0.35f},
    {"steel", {0.50f, 0.52f, 0.55f}, 0.85f, 0.30f},
    {"stainless", {0.69f, 0.71f, 0.74f}, 0.88f, 0.30f},
    {"cast_iron", {0.33f, 0.33f, 0.34f}, 0.70f, 0.60f},
    {"brass", {0.80f, 0.62f, 0.28f}, 0.95f, 0.30f},
    {"bronze", {0.68f, 0.46f, 0.22f}, 0.90f, 0.32f},
    {"copper", {0.85f, 0.54f, 0.40f}, 0.95f, 0.30f},
    {"titanium", {0.62f, 0.61f, 0.60f}, 0.85f, 0.42f},
    {"magnesium", {0.76f, 0.77f, 0.78f}, 0.80f, 0.45f},
    {"zinc", {0.72f, 0.74f, 0.76f}, 0.80f, 0.40f},
    {"nickel_alloy", {0.66f, 0.66f, 0.64f}, 0.85f, 0.35f},
    {"tungsten", {0.47f, 0.48f, 0.50f}, 0.85f, 0.35f},
    {"lead", {0.40f, 0.41f, 0.44f}, 0.60f, 0.60f},
    {"fr4", {0.05f, 0.38f, 0.16f}, 0.00f, 0.45f},
    {"lipo", {0.10f, 0.10f, 0.11f}, 0.00f, 0.50f},
    {"carbon_fiber", {0.07f, 0.07f, 0.08f}, 0.10f, 0.35f},
    {"aramid", {0.86f, 0.71f, 0.26f}, 0.00f, 0.60f},
    {"glass_fiber", {0.82f, 0.84f, 0.74f}, 0.00f, 0.40f},
    {"glass", {0.80f, 0.88f, 0.90f}, 0.00f, 0.05f},
    {"clear_polymer", {0.85f, 0.90f, 0.95f}, 0.00f, 0.10f},
    {"wood", {0.72f, 0.51f, 0.28f}, 0.00f, 0.65f},
    {"concrete", {0.62f, 0.62f, 0.60f}, 0.00f, 0.95f},
    {"rubber", {0.12f, 0.12f, 0.13f}, 0.00f, 0.90f},
    {"tpu", {0.12f, 0.12f, 0.13f}, 0.00f, 0.80f},
    {"pla", {0.93f, 0.93f, 0.91f}, 0.00f, 0.55f},
    {"petg", {0.18f, 0.42f, 0.66f}, 0.00f, 0.30f},
    {"abs", {0.20f, 0.21f, 0.23f}, 0.00f, 0.60f},
    {"asa", {0.88f, 0.88f, 0.86f}, 0.00f, 0.65f},
    {"nylon", {0.90f, 0.89f, 0.85f}, 0.00f, 0.55f},
    {"pom", {0.90f, 0.89f, 0.85f}, 0.00f, 0.45f},
    {"polyethylene", {0.92f, 0.92f, 0.90f}, 0.00f, 0.70f},
    {"peek", {0.78f, 0.68f, 0.52f}, 0.00f, 0.50f},
    {"polyurethane", {0.72f, 0.44f, 0.08f}, 0.00f, 0.75f},
    {"plastic", {0.71f, 0.76f, 0.82f}, 0.00f, 0.50f},
    {"composite", {0.20f, 0.20f, 0.21f}, 0.00f, 0.50f},
    {"ceramic", {0.86f, 0.85f, 0.82f}, 0.00f, 0.40f},
};

const Look* look_of(const std::string& family) {
    for (const Look& l : kLooks)
        if (family == l.family) return &l;
    return nullptr;
}

// Whole-word tokens of a name: lower-cased, split on anything that is not a letter or digit.
std::vector<std::string> tokens_of(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : lower(text)) {
        if (std::isalnum(static_cast<unsigned char>(ch))) {
            cur += ch;
        } else if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// The family a material name belongs to, "" when none matches. Rules run in order and the
// first hit wins, so the subject of a name beats an ingredient: "stainless steel" is
// stainless, "carbon steel" is steel (not carbon fibre), "Ti-6Al-4V" is titanium.
std::string family_of(const std::string& text) {
    const std::vector<std::string> t = tokens_of(text);
    const auto has = [&](std::initializer_list<const char*> words) {
        for (const std::string& tok : t)
            for (const char* w : words)
                if (tok == w) return true;
        return false;
    };
    const auto starts = [&](std::initializer_list<const char*> stems) {
        for (const std::string& tok : t)
            for (const char* s : stems)
                if (tok.rfind(s, 0) == 0) return true;
        return false;
    };
    const auto pair = [&](const char* a, const char* b) {
        for (std::size_t i = 0; i + 1 < t.size(); ++i)
            if (t[i] == a && t[i + 1] == b) return true;
        return false;
    };
    if (has({"stainless", "sus420j2", "304", "304l", "316", "316l", "440c"}) || pair("17", "4"))
        return "stainless";
    if (pair("cast", "iron") || has({"castiron"})) return "cast_iron";
    if (has({"fr4", "g10", "pcb"}) || pair("fr", "4") || pair("g", "10") ||
        pair("circuit", "board"))
        return "fr4";
    if (has({"lipo", "battery", "lithium"}) || pair("li", "po")) return "lipo";
    if (has({"steel", "chromoly", "42crmo4", "100cr6", "a36", "4130", "4140", "1018", "1045",
             "52100"}))
        return "steel";
    if (has({"titanium", "ti6al4v"}) || pair("ti", "6al")) return "titanium";
    if (has({"aluminum", "aluminium", "alu", "6061", "6063", "7075", "2024", "5052", "5083",
             "3003"}))
        return "aluminum";
    if (has({"brass"})) return "brass";
    if (has({"bronze"})) return "bronze";
    if (has({"copper"})) return "copper";
    if (has({"magnesium", "az31b"})) return "magnesium";
    if (has({"zinc", "zamak", "zamak3"})) return "zinc";
    if (has({"inconel", "nickel", "hastelloy", "monel"})) return "nickel_alloy";
    if (has({"tungsten"})) return "tungsten";
    if (has({"lead"})) return "lead";
    if (has({"aramid", "kevlar"})) return "aramid";
    if (has({"eglass", "fiberglass", "fibreglass", "gfrp", "grp"}) || pair("e", "glass") ||
        pair("glass", "fiber") || pair("glass", "fibre"))
        return "glass_fiber";
    if (has({"carbon", "cfrp", "cf"}) || starts({"carbonfib"})) return "carbon_fiber";
    if (has({"glass"})) return "glass";
    if (has({"acrylic", "pmma", "polycarbonate", "pc", "lexan", "plexiglass", "clear"}))
        return "clear_polymer";
    if (has({"wood", "plywood", "birch", "oak", "pine", "maple", "beech", "bamboo", "walnut",
             "mdf", "timber", "hardwood", "softwood"}))
        return "wood";
    if (has({"concrete"})) return "concrete";
    if (has({"tpu", "tpe"})) return "tpu";
    if (has({"rubber", "neoprene", "silicone", "elastomer", "epdm", "nbr", "nr", "cr"}))
        return "rubber";
    if (has({"petg"})) return "petg";
    if (has({"pla"})) return "pla";
    if (has({"abs"})) return "abs";
    if (has({"asa"})) return "asa";
    if (has({"nylon", "polyamide", "pa", "pa6", "pa12", "pa66", "tecamid66"})) return "nylon";
    if (has({"pom", "acetal", "delrin", "tecaform"})) return "pom";
    if (has({"hdpe", "ldpe", "uhmw", "uhmwpe", "polyethylene", "starboard"}))
        return "polyethylene";
    if (has({"peek"})) return "peek";
    if (has({"polyurethane", "pu"})) return "polyurethane";
    return "";
}

json look_json(const Look& l) {
    return json{{"color", {l.color[0], l.color[1], l.color[2]}},
                {"metallic", l.metallic},
                {"roughness", l.roughness},
                {"family", l.family}};
}

}  // namespace

json appearance(const std::string& name) {
    const json rec = get(name);
    if (rec.is_null()) return json();
    const auto ap = rec.find("appearance");
    if (ap != rec.end() && ap->is_object() && ap->contains("color") &&
        (*ap)["color"].is_array() && (*ap)["color"].size() == 3) {
        json out = {{"color", (*ap)["color"]},
                    {"metallic", ap->value("metallic", 0.0)},
                    {"roughness", ap->value("roughness", 0.5)},
                    {"family", "registry"}};
        return out;
    }
    const std::string category = rec.value("category", std::string());
    const std::string key = rec.value("key", std::string());
    std::string family;
    if (category == "custom") {
        family = family_of(rec.value("name", std::string()));
        // A custom label naming no family keeps the default look: inventing one would be a guess.
        if (family.empty()) return json();
    } else {
        family = family_of(key + " " + rec.value("name", std::string()));
        if (family.empty()) {
            if (category == "metal") family = "steel";
            else if (category == "plastic" || category == "adhesive") family = "plastic";
            else if (category == "elastomer") family = "rubber";
            else if (category == "composite") family = "composite";
            else if (category == "ceramic") family = "ceramic";
            else family = "plastic";
        }
    }
    const Look* look = look_of(family);
    return look ? look_json(*look) : json();
}

json cam_materials() {
    ojson out = ojson::object();
    for (auto it = mats().begin(); it != mats().end(); ++it) {
        const auto c = it.value().find("cam");
        if (c != it.value().end() && c->is_object()) out[it.key()] = *c;
    }
    return plain(out);
}

bool call(const std::string& method, const json& params, json& result, std::string& err) {
    err.clear();
    const auto name_arg = [&params]() -> std::string {
        const auto it = params.find("name");
        return it != params.end() && it->is_string() ? it->get<std::string>() : "";
    };
    json value;
    if (method == "material_get")
        value = get(name_arg());
    else if (method == "material_density")
        value = density(name_arg());
    else if (method == "material_resolve_key") {
        const std::string k = resolve_key(name_arg());
        value = k.empty() ? json() : json(k);
    } else if (method == "material_fea_table")
        value = fea_table();
    else if (method == "material_fea_aliases")
        value = fea_aliases();
    else if (method == "material_cam_data")
        value = cam_data(name_arg());
    else if (method == "material_cam_id") {
        const std::string id = cam_material_id(name_arg());
        value = id.empty() ? json() : json(id);
    } else if (method == "material_cam_materials")
        value = cam_materials();
    else if (method == "material_all")
        value = all_materials();
    else if (method == "material_appearance")
        value = appearance(name_arg());
    else
        return false;
    result = {{"ok", true}, {"result", std::move(value)}};
    return true;
}

}  // namespace materials
}  // namespace chudware
