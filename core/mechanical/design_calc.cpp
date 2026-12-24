// core/mechanical/design_calc.cpp — see design_calc.h.
#include "mechanical/design_calc.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>

#include "materials/materials.h"

namespace chudware {
namespace mechanical {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

using UnitTable = std::map<std::string, double>;
const std::map<std::string, UnitTable>& unit_tables() {
    static const std::map<std::string, UnitTable> t = {
        {"length", {{"mm", 1}, {"cm", 10}, {"m", 1000}, {"um", 1e-3}, {"in", 25.4}, {"inch", 25.4},
                    {"inches", 25.4}, {"\"", 25.4}, {"ft", 304.8}, {"thou", 0.0254}, {"mil", 0.0254}}},
        {"force", {{"n", 1}, {"kn", 1e3}, {"lbf", 4.4482216153}, {"lb", 4.4482216153},
                   {"lbs", 4.4482216153}, {"kip", 4448.2216153}, {"kips", 4448.2216153},
                   {"kgf", 9.80665}, {"kg", 9.80665}}},
        {"stress", {{"mpa", 1}, {"n/mm2", 1}, {"gpa", 1e3}, {"kpa", 1e-3}, {"pa", 1e-6}, {"bar", 0.1},
                    {"psi", 6.894757293e-3}, {"ksi", 6.894757293}}},
        {"torque", {{"nm", 1}, {"nmm", 1e-3}, {"knm", 1e3}, {"ncm", 1e-2}, {"ftlbf", 1.3558179483},
                    {"ftlb", 1.3558179483}, {"lbft", 1.3558179483}, {"lbfft", 1.3558179483},
                    {"ftlbs", 1.3558179483}, {"inlbf", 0.1129848290}, {"inlb", 0.1129848290},
                    {"lbin", 0.1129848290}, {"lbfin", 0.1129848290}, {"kgfm", 9.80665}}},
        {"speed", {{"rpm", 1}, {"rev/min", 1}, {"hz", 60}, {"rev/s", 60}, {"rad/s", 9.5492965855}}},
        {"power", {{"kw", 1}, {"w", 1e-3}, {"hp", 0.7456998716}}},
        {"time", {{"h", 1}, {"hr", 1}, {"hrs", 1}, {"hours", 1}, {"days", 24}, {"years", 8766}}},
        {"temp_delta", {{"c", 1}, {"degc", 1}, {"k", 1}, {"f", 5.0 / 9.0}, {"degf", 5.0 / 9.0}}},
        {"ratio", {{"%", 0.01}}},
    };
    return t;
}

const char* canonical_unit(const std::string& quantity) {
    static const std::map<std::string, const char*> u = {
        {"length", "mm"}, {"force", "N"}, {"stress", "MPa"}, {"torque", "N·m"}, {"speed", "rpm"},
        {"power", "kW"}, {"time", "h"}, {"temp_delta", "°C"}};
    const auto it = u.find(quantity);
    return it == u.end() ? "" : it->second;
}

double typical_alpha(const std::string& key) {
    static const std::pair<const char*, double> rows[] = {
        {"stainless", 17.0e-6}, {"steel", 11.7e-6}, {"cast_iron", 10.8e-6}, {"alumin", 23.5e-6},
        {"titanium", 8.8e-6}, {"brass", 19.5e-6}, {"copper", 17.0e-6}, {"magnesium", 26.0e-6},
        {"bronze", 18.0e-6}, {"petg", 60e-6}, {"nylon", 85e-6}, {"polycarbonate", 68e-6},
        {"abs", 90e-6}, {"pla", 68e-6}, {"pom", 110e-6}, {"hdpe", 150e-6}};
    for (const auto& r : rows)
        if (key.find(r.first) != std::string::npos) return r.second;
    return 0.0;
}

// Reads an unsigned or signed decimal at `at`; advances past it.
bool read_number(const std::string& s, std::size_t& at, double& out) {
    std::size_t end = at;
    const auto digit = [&](std::size_t i) {
        return i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]));
    };
    if (end < s.size() && (s[end] == '-' || s[end] == '+')) ++end;
    while (digit(end) || (end < s.size() && s[end] == '.')) ++end;
    if (end < s.size() && (s[end] == 'e' || s[end] == 'E')) {
        std::size_t e = end + 1;
        if (e < s.size() && (s[e] == '-' || s[e] == '+')) ++e;
        if (digit(e)) {
            while (digit(e)) ++e;
            end = e;
        }
    }
    try {
        std::size_t used = 0;
        const std::string piece = s.substr(at, end - at);
        out = std::stod(piece, &used);
        if (used != piece.size()) return false;
    } catch (const std::exception&) {
        return false;
    }
    at = end;
    return true;
}

}  // namespace

std::string fmt(double v, int significant) {
    if (!std::isfinite(v)) return "unlimited";
    if (v == 0.0) return "0";
    const double a = std::abs(v);
    char buf[64];
    if (a >= 1e7 || a < 1e-4) {
        std::snprintf(buf, sizeof buf, "%.*g", significant, v);
        return buf;
    }
    const int decimals = std::clamp(significant - 1 - static_cast<int>(std::floor(std::log10(a))), 0, 8);
    std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s;
}

double parse_quantity(const std::string& raw, const std::string& quantity, const std::string& key) {
    const std::string s = trim(raw);
    const auto bad = [&] { return MechError("'" + key + "' is not a number: \"" + raw + "\""); };
    std::size_t at = 0;
    double value = 0.0;
    if (!read_number(s, at, value)) throw bad();
    const auto divide = [&](double& v) {  // the "/4" of "1/4"
        ++at;
        double den = 0.0;
        if (!read_number(s, at, den) || den == 0.0) throw bad();
        v /= den;
    };
    if (at < s.size() && s[at] == '/' && at + 1 < s.size() &&
        std::isdigit(static_cast<unsigned char>(s[at + 1]))) {
        divide(value);
    } else if (at + 1 < s.size() && (s[at] == ' ' || s[at] == '-') &&
               std::isdigit(static_cast<unsigned char>(s[at + 1]))) {  // "1 1/2", "1-1/2"
        ++at;
        double part = 0.0;
        if (!read_number(s, at, part) || at >= s.size() || s[at] != '/') throw bad();
        divide(part);
        value += value < 0.0 ? -part : part;
    }
    // Signs outside ASCII and what they stand for. Any other one is an error: a sign that is passed
    // over changes the value ("5 µm" read as 5 m).
    static const std::pair<const char*, const char*> signs[] = {
        {"\xC2\xB5", "u"}, {"\xCE\xBC", "u"},                              // micro sign, Greek mu
        {"\xC2\xB2", "2"}, {"\xC2\xB0", "deg"},                            // N/mm², °C
        {"\xC2\xB7", "*"}, {"\xE2\x8B\x85", "*"}, {"\xE2\x88\x99", "*"},     // middle dot, dot operator, bullet operator
        {"\xE2\x80\x91", "-"}, {"\xE2\x80\x93", "-"},                      // non-breaking hyphen, en dash
        {"\xE2\x80\xB3", "\""}, {"\xE2\x80\x9D", "\""},                    // double prime, curly quote: inches
        {"\xC2\xA0", " "}, {"\xE2\x80\xAF", " "}, {"\xE2\x80\x89", " "}};  // no-break and thin spaces
    std::string plain, unit;
    for (std::size_t i = at; i < s.size();) {
        if (static_cast<unsigned char>(s[i]) < 0x80) { plain += s[i++]; continue; }
        const auto sign = std::find_if(std::begin(signs), std::end(signs), [&](const auto& k) {
            return s.compare(i, std::strlen(k.first), k.first) == 0;
        });
        if (sign == std::end(signs)) throw MechError("'" + key + "' has a sign that is not understood in \"" + raw + "\"");
        plain += sign->second;
        i += std::strlen(sign->first);
    }
    for (const char ch : plain) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isspace(c)) continue;
        if (c == '-' || c == '.' || c == '*') {  // separators inside a unit: "N·m", "N-m", "ft.lbf", "N*m"
            if (unit.empty()) throw bad();
            continue;
        }
        unit += static_cast<char>(std::tolower(c));
    }
    if (unit.empty()) return value;
    const auto table = unit_tables().find(quantity);
    std::string known;
    if (table != unit_tables().end()) {
        const auto hit = table->second.find(unit);
        if (hit != table->second.end()) return value * hit->second;
        for (const auto& row : table->second) known += (known.empty() ? "" : ", ") + row.first;
    }
    throw MechError("'" + key + "' has an unknown unit in \"" + raw + "\"" +
                    (known.empty() ? "; it takes a plain number" : "; use one of: " + known));
}

CalcMaterial calc_material(const json& material) {
    if (material.is_object()) {
        CalcMaterial out;
        out.key = out.name = "your material";
        out.E = 205000.0;
        for (auto it = material.begin(); it != material.end(); ++it) {
            if (it.key() == "name" && it->is_string()) {
                out.name = it->get<std::string>();
                out.key = lower(out.name);
                continue;
            }
            double* slot = it.key() == "yield_mpa" ? &out.yield : it.key() == "ultimate_mpa" ? &out.ultimate
                         : it.key() == "E_mpa" ? &out.E : it.key() == "nu" ? &out.nu : nullptr;
            if (!slot || !it->is_number() || !(it->get<double>() > 0.0))
                throw MechError("a custom material takes name, yield_mpa, ultimate_mpa, E_mpa and nu, all above zero");
            *slot = it->get<double>();
        }
        if (!(out.yield > 0.0) || !(out.nu < 0.5)) throw MechError("a custom material needs yield_mpa, and nu under 0.5");
        if (!(out.ultimate > 0.0)) out.ultimate = out.yield;
        return out;
    }
    const std::string name = material.get<std::string>();
    json rec = materials::get(name);
    if (!rec.is_object()) {
        // FEA names ("steel", "aluminum") reach the same registry through their own table.
        std::string friendly = lower(trim(name));
        const json aliases = materials::fea_aliases();
        if (aliases.is_object() && aliases.contains(friendly)) friendly = aliases[friendly].get<std::string>();
        const json table = materials::fea_table();
        if (table.is_object() && table.contains(friendly))
            rec = {{"key", friendly}, {"name", table[friendly].value("name", friendly)},
                   {"mechanical", table[friendly]}};
    }
    if (!rec.is_object() || !rec.contains("mechanical"))
        throw MechError("unknown material '" + name + "'; use a registry name such as steel_a36, steel_1045, "
                        "stainless_304, aluminum_6061_t6 or cast_iron_gray");
    const json& m = rec["mechanical"];
    const auto get = [&](const char* k, double fallback) {
        const auto it = m.find(k);
        return it != m.end() && it->is_number() ? it->get<double>() : fallback;
    };
    CalcMaterial out;
    out.key = rec.value("key", name);
    out.name = rec.value("name", name);
    out.E = get("E_mpa", 0.0);
    out.nu = get("nu", 0.3);
    out.yield = get("yield_mpa", 0.0);
    out.ultimate = get("ultimate_mpa", 0.0);
    if (!(out.E > 0.0) || !(out.yield > 0.0))
        throw MechError("material '" + name + "' has no stiffness and yield strength to calculate with");
    if (!(out.ultimate > 0.0)) out.ultimate = out.yield;
    out.alpha = typical_alpha(lower(out.key + " " + out.name));
    return out;
}

CalcInputs::CalcInputs(const std::vector<CalcField>& fields, const json& raw) {
    if (!raw.is_object()) throw MechError("inputs must be an object of field: value");
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        const std::string& key = it.key();
        if (std::any_of(fields.begin(), fields.end(), [&](const CalcField& f) { return f.key == key; })) continue;
        std::string names;
        for (const auto& f : fields) names += (names.empty() ? "" : ", ") + f.key;
        throw MechError("unknown input '" + key + "'; this calculator takes: " + names);
    }
    for (const CalcField& f : fields) {
        json v = raw.contains(f.key) ? raw[f.key] : json();
        if (v.is_string() && trim(v.get<std::string>()).empty()) v = json();
        if (v.is_null()) v = f.fallback;
        if (v.is_null()) {
            if (f.required) throw MechError("missing input '" + f.key + "' (" + f.label + "). " + f.help);
            continue;
        }
        if (f.kind == "number" || f.kind == "integer") {
            double x = 0.0;
            if (v.is_number()) x = v.get<double>();
            else if (v.is_string()) x = parse_quantity(v.get<std::string>(), f.quantity, f.key);
            else throw MechError("'" + f.key + "' must be a number, or text with a unit");
            if (!std::isfinite(x)) throw MechError("'" + f.key + "' must be finite");
            if (f.key == "safety_factor" && x < 1.0) throw MechError("safety_factor must be at least 1");
            if (f.kind == "integer") {
                if (x != std::floor(x) || std::abs(x) > 1e6)
                    throw MechError("'" + f.key + "' must be a whole number");
                values_[f.key] = static_cast<int>(x);
            } else {
                values_[f.key] = x;
            }
            continue;
        }
        if (f.kind == "bool") {
            if (!v.is_boolean()) throw MechError("'" + f.key + "' must be true or false");
            values_[f.key] = v;
            continue;
        }
        if (f.kind == "material" && v.is_object()) {
            values_[f.key] = v;
            continue;
        }
        std::string s = v.is_string() ? trim(v.get<std::string>()) : v.is_number() ? fmt(v.get<double>()) : "";
        if (s.empty()) throw MechError("'" + f.key + "' must be text");
        if (f.kind == "choice") {
            const auto hit = std::find_if(f.choices.begin(), f.choices.end(),
                                          [&](const auto& c) { return lower(c.first) == lower(s); });
            if (hit == f.choices.end()) {
                std::string names;
                for (const auto& c : f.choices) names += (names.empty() ? "" : ", ") + c.first;
                throw MechError("'" + f.key + "' cannot be \"" + s + "\"; use one of: " + names);
            }
            s = hit->first;
        }
        values_[f.key] = s;
    }
}

bool CalcInputs::has(const char* key) const { return values_.contains(key); }

double CalcInputs::num(const char* key) const {
    if (!has(key)) throw MechError(std::string("missing input '") + key + "'");
    return values_.at(key).get<double>();
}

bool CalcInputs::flag(const char* key) const { return has(key) && values_.at(key).get<bool>(); }

std::string CalcInputs::text(const char* key) const {
    return has(key) ? values_.at(key).get<std::string>() : std::string();
}

CalcMaterial CalcInputs::material(const char* key) const { return calc_material(values_.at(key)); }

void CalcReport::step(const std::string& title, const std::string& equation, const std::string& numbers,
                      double value, const std::string& unit, const std::string& source) {
    steps.push_back({{"title", title}, {"equation", equation}, {"numbers", numbers},
                     {"value", value}, {"unit", unit}, {"source", source}});
}

void CalcReport::result(const char* key, const std::string& label, double value, const std::string& unit,
                        const std::string& quantity, const std::string& note) {
    results.push_back({{"key", key}, {"label", label}, {"value", value}, {"unit", unit},
                       {"quantity", quantity}, {"note", note}});
}

void CalcReport::result_text(const char* key, const std::string& label, const std::string& value) {
    results.push_back({{"key", key}, {"label", label}, {"value", value}, {"unit", ""},
                       {"quantity", ""}, {"note", ""}});
}

void CalcReport::check(const char* key, const std::string& name, double demand, double capacity,
                       const std::string& unit, double required, const std::string& meaning,
                       const std::string& fix, bool advisory) {
    if (!(demand > 0.0)) return;  // nothing asks for this capacity
    const double sf = std::max(capacity, 0.0) / demand;
    // A design sized to exactly the required factor must not fail on the last bit.
    const double slack = 1.0 - 1e-9;
    const char* status = sf >= required * slack ? "pass" : (sf >= slack || advisory) ? "marginal" : "fail";
    checks.push_back({{"key", key}, {"name", name}, {"demand", demand}, {"capacity", capacity},
                      {"unit", unit}, {"safety_factor", sf}, {"required", required}, {"status", status},
                      {"meaning", meaning}, {"fix", fix}, {"advisory", advisory}});
}

std::string CalcReport::verdict() const {
    if (checks.empty()) return "info";
    std::string v = "pass";
    for (const auto& c : checks) {
        if (c["status"] == "fail") return "fail";
        if (c["status"] == "marginal") v = "marginal";
    }
    return v;
}

const json* CalcReport::governing() const {
    const json* worst = nullptr;
    double least = 0.0;
    for (const auto& c : checks) {
        const double margin = c["safety_factor"].get<double>() / c["required"].get<double>();
        if (!worst || margin < least) {
            worst = &c;
            least = margin;
        }
    }
    return worst;
}

json CalcReport::finish(const std::string& calc, const CalcInputs& in, std::string headline) const {
    json out = {{"schema", "chudware.design_calc/1"}, {"calc", calc},
                {"verdict", verdict()}, {"headline", std::move(headline)}, {"inputs", in.values()},
                {"results", results}, {"checks", checks}, {"steps", steps},
                {"assumptions", assumptions}, {"warnings", warnings}, {"advice", advice},
                {"data", data}, {"disclaimer", kDisclaimer}};
    if (const json* g = governing()) out["governing_check"] = (*g)["key"];
    return out;
}

CalcField number_field(const char* key, const char* label, const char* quantity, json fallback,
                       const char* help, bool required, bool advanced) {
    return {key, label, "number", quantity, std::move(fallback), help, required, {}, advanced};
}

CalcField integer_field(const char* key, const char* label, json fallback, const char* help,
                        bool required, bool advanced) {
    return {key, label, "integer", "", std::move(fallback), help, required, {}, advanced};
}

CalcField choice_field(const char* key, const char* label, const char* fallback,
                       std::vector<std::pair<std::string, std::string>> choices, const char* help,
                       bool advanced) {
    return {key, label, "choice", "", fallback, help, false, std::move(choices), advanced};
}

CalcField material_field(const char* key, const char* label, const char* fallback, const char* help) {
    // Suggestions only: any registry name is accepted.
    return {key, label, "material", "", fallback, help, false,
            {{"steel_a36", "Structural steel A36"}, {"steel_1018", "Steel 1018"}, {"steel_1045", "Steel 1045"},
             {"steel_4130", "Steel 4130"}, {"steel_4140_qt_le100", "Steel 4140, hardened"},
             {"stainless_304", "Stainless 304"}, {"cast_iron_gray", "Gray cast iron"},
             {"aluminum_6061_t6", "Aluminum 6061-T6"}, {"aluminum_7075_t6", "Aluminum 7075-T6"},
             {"titanium_ti6al4v", "Titanium 6Al-4V"}, {"brass_c360", "Brass C360"}, {"abs", "ABS"},
             {"petg", "PETG"}, {"pla", "PLA"}, {"nylon_66", "Nylon 66"}, {"polycarbonate", "Polycarbonate"}},
            false};
}

CalcField bool_field(const char* key, const char* label, bool fallback, const char* help, bool advanced) {
    return {key, label, "bool", "", fallback, help, false, {}, advanced};
}

CalcField safety_field(double fallback) {
    return number_field("safety_factor", "Safety factor wanted", "", fallback,
                        "How many times stronger than needed. 1.5 for known, steady loads; 2-3 for uncertain or "
                        "shock loads; see the Safety factor guide.");
}

const std::vector<CalcDef>& calc_catalogue() {
    static const std::vector<CalcDef> all = [] {
        std::vector<CalcDef> v = fastener_calcs();
        for (CalcDef& d : weld_calcs()) v.push_back(std::move(d));
        for (CalcDef& d : machine_element_calcs()) v.push_back(std::move(d));
        return v;
    }();
    return all;
}

json design_calc_list(const json& params) {
    const std::string group = lower(params.value("group", std::string()));
    const std::string only = params.value("calc", std::string());
    json rows = json::array();
    for (const CalcDef& d : calc_catalogue()) {
        if ((!group.empty() && group != lower(d.group)) || (!only.empty() && only != d.id)) continue;
        json fields = json::array();
        for (const CalcField& f : d.fields) {
            json row = {{"key", f.key}, {"label", f.label}, {"kind", f.kind}, {"quantity", f.quantity},
                        {"unit", canonical_unit(f.quantity)}, {"default", f.fallback}, {"help", f.help},
                        {"required", f.required}, {"advanced", f.advanced}};
            if (!f.choices.empty()) {
                row["choices"] = json::array();
                for (const auto& c : f.choices) row["choices"].push_back({{"value", c.first}, {"label", c.second}});
            }
            fields.push_back(std::move(row));
        }
        rows.push_back({{"id", d.id}, {"title", d.title}, {"group", d.group}, {"summary", d.summary},
                        {"use_when", d.use_when}, {"fields", std::move(fields)}});
    }
    if (rows.empty()) throw MechError("no calculator matches; list them with no filter to see every id");
    return {{"schema", "chudware.design_calc_list/1"}, {"calcs", std::move(rows)}};
}

json design_calc(const json& params) {
    const std::string id = params.value("calc", std::string());
    std::string names;
    for (const CalcDef& d : calc_catalogue()) {
        if (d.id == id) return d.run(CalcInputs(d.fields, params.value("inputs", json::object())));
        names += (names.empty() ? "" : ", ") + d.id;
    }
    throw MechError("unknown calculator '" + id + "'; use one of: " + names);
}

}  // namespace mechanical
}  // namespace chudware
