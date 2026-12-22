#include "settings_model.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace ui {
namespace form {
namespace {

Setting make(Kind kind, std::string path, std::string label, std::string unit = {}) {
    Setting s;
    s.kind = kind;
    s.path = std::move(path);
    s.label = std::move(label);
    s.unit = std::move(unit);
    return s;
}

std::vector<std::string> segments(const std::string& path) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < path.size()) {
        const std::size_t next = path.find('/', at + 1);
        out.push_back(path.substr(at + 1, next == std::string::npos ? next : next - at - 1));
        at = next == std::string::npos ? path.size() : next;
    }
    return out;
}

std::string escaped(const std::string& key) {
    std::string out;
    for (char c : key) out += c == '~' ? std::string("~0") : c == '/' ? std::string("~1") : std::string(1, c);
    return out;
}

std::string unescaped(const std::string& segment) {
    std::string out;
    for (std::size_t i = 0; i < segment.size(); ++i) {
        if (segment[i] == '~' && i + 1 < segment.size()) {
            out += segment[++i] == '1' ? '/' : '~';
        } else {
            out += segment[i];
        }
    }
    return out;
}

bool isIndex(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Suffix { const char* key; const char* unit; };
// Longest first: "_w_m2k" before "_k".
constexpr Suffix kSuffixes[] = {
    {"_w_m2k", "W/(m2 K)"}, {"_w_mk", "W/(m K)"}, {"_j_kgk", "J/(kg K)"}, {"_g_cm3", "g/cm3"},
    {"_kg_m3", "kg/m3"},    {"_w_m2", "W/m2"},    {"_wm2", "W/m2"},       {"_kgm3", "kg/m3"},
    {"_per_k", "1/K"},      {"_pa_s", "Pa s"},    {"_m3_s", "m3/s"},      {"_m2s", "m2/s"},
    {"_m2_s", "m2/s"},      {"_mm_s", "mm/s"},    {"_m_s", "m/s"},        {"_mps", "m/s"},
    {"_lpm", "L/min"},      {"_l_min", "L/min"},  {"_rad_s", "rad/s"},    {"_mm2", "mm2"},
    {"_mm3", "mm3"},        {"_cm3", "cm3"},      {"_m2", "m2"},          {"_m3", "m3"},
    {"_mpa", "MPa"},        {"_kpa", "kPa"},      {"_gpa", "GPa"},        {"_bar", "bar"},
    {"_psi", "psi"},        {"_pa", "Pa"},        {"_mm", "mm"},          {"_cm", "cm"},
    {"_um", "um"},          {"_ms", "ms"},        {"_us", "us"},          {"_ghz", "GHz"},
    {"_mhz", "MHz"},        {"_khz", "kHz"},      {"_hz", "Hz"},          {"_rpm", "rpm"},
    {"_deg", "deg"},        {"_rad", "rad"},      {"_pct", "%"},          {"_percent", "%"},
    {"_ohm", "Ohm"},        {"_nm", "N m"},       {"_kn", "kN"},          {"_kw", "kW"},
    {"_kg", "kg"},          {"_degc", "degC"},    {"_c", "degC"},         {"_n", "N"},
    {"_w", "W"},            {"_v", "V"},          {"_a", "A"},            {"_g", "g"},
    {"_s", "s"},            {"_m", "m"},
};

const Suffix* suffixOf(const std::string& key) {
    const std::string k = lower(key);
    for (const Suffix& s : kSuffixes) {
        const std::size_t n = std::char_traits<char>::length(s.key);
        if (k.size() > n && k.compare(k.size() - n, n, s.key) == 0) return &s;
    }
    return nullptr;
}

std::string numberText(double v) {
    char buf[40];
    if (v == std::floor(v) && std::fabs(v) < 1.0e15) {  // 500, not 5e+02
        std::snprintf(buf, sizeof(buf), "%.0f", v);
        return buf;
    }
    for (int digits = 1; digits <= 17; ++digits) {
        std::snprintf(buf, sizeof(buf), "%.*g", digits, v);
        if (std::strtod(buf, nullptr) == v) break;
    }
    return buf;
}

// "loads" + 0 -> "Load 1".
std::string entryName(const std::string& container, const std::string& index) {
    std::string name = labelFromKey(container);
    if (name.size() > 2 && name.back() == 's' && name[name.size() - 2] != 's') name.pop_back();
    return name + " " + std::to_string(std::atoll(index.c_str()) + 1);
}

// The words for path segments [from, to): entry numbers join the list they index.
std::string pathWords(const std::vector<std::string>& seg, std::size_t from, std::size_t to) {
    std::string out;
    for (std::size_t i = from; i < to; ++i) {
        const std::string key = unescaped(seg[i]);
        std::string word;
        if (i + 1 < to && isIndex(seg[i + 1])) {
            word = entryName(key, seg[i + 1]);
            ++i;
        } else {
            word = isIndex(key) ? "Entry " + std::to_string(std::atoll(key.c_str()) + 1)
                                : labelFromKey(key);
        }
        if (!out.empty() && !word.empty())
            word[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(word[0])));
        out += (out.empty() ? "" : ": ") + word;
    }
    return out;
}

bool allNumbers(const json& list) {
    return list.is_array() && !list.empty() &&
           std::all_of(list.begin(), list.end(), [](const json& v) { return v.is_number(); });
}

bool numberRows(const json& list) {
    if (!list.is_array() || list.empty() || !allNumbers(list[0])) return false;
    return std::all_of(list.begin(), list.end(), [&](const json& row) {
        return allNumbers(row) && row.size() == list[0].size();
    });
}

void walk(const json& value, const std::string& path, const std::vector<Setting>& settings,
          const std::vector<std::string>& covered, std::vector<Setting>& out) {
    if (!path.empty()) {
        for (const std::string& pattern : covered)
            if (pathMatches(pattern, path)) return;
        for (const Setting& s : settings)
            // A choice between blocks shows which block it is and a list how many entries it has,
            // not what is inside.
            if (s.kind == Kind::Choice ? s.path == path && (!value.is_object() || value.empty())
                : s.kind == Kind::List ? s.path == path && (!value.is_structured() || value.empty())
                                       : pathMatches(s.path, path)) return;
    }
    const bool rows = numberRows(value), list = allNumbers(value);
    if (value.is_structured() && !value.empty() && !rows && !list) {
        if (value.is_object())
            for (auto it = value.begin(); it != value.end(); ++it)
                walk(it.value(), path + "/" + escaped(it.key()), settings, covered, out);
        else
            for (std::size_t i = 0; i < value.size(); ++i)
                walk(value[i], path + "/" + std::to_string(i), settings, covered, out);
        return;
    }
    if (path.empty()) return;
    const auto seg = segments(path);
    // The group is the top block (with its entry number), the label the rest of the way down.
    std::size_t head = seg.size() > 1 && !(seg.size() == 2 && isIndex(seg[1])) ? 1 : 0;
    if (head && isIndex(seg[1]) && seg.size() > 2) head = 2;
    Setting s;
    s.path = path;
    s.group = head ? pathWords(seg, 0, head) : std::string("Other settings");
    s.label = pathWords(seg, head, seg.size());
    s.optional = false;
    std::size_t named = seg.size();
    while (named > 1 && isIndex(seg[named - 1])) --named;
    if (value.is_number() || rows || list) s.unit = unitFromKey(unescaped(seg[named - 1]));
    if (rows) {
        s.kind = Kind::Table;
        for (std::size_t i = 0; i < value[0].size(); ++i)
            s.columns.push_back("Value " + std::to_string(i + 1));
    } else if (list) {
        s.kind = Kind::NumberList;
    } else if (value.is_boolean()) {
        s.kind = Kind::Toggle;
    } else if (value.is_number()) {
        s.kind = Kind::Number;
    } else if (value.is_string()) {
        s.kind = Kind::Text;
    } else {
        s.kind = Kind::Readout;
    }
    out.push_back(std::move(s));
}

bool finite(const json& v) { return v.is_number() && std::isfinite(v.get<double>()); }

std::string withUnit(double v, const std::string& unit) {
    return numberText(v) + (unit.empty() ? "" : " " + unit);
}

bool inRange(const Setting& s, double v, std::string& error) {
    if (v < s.minV || (s.aboveMin && v == s.minV)) {
        error = std::string(s.aboveMin ? "Must be more than " : "Must be at least ") +
                withUnit(s.minV, s.unit) + ".";
        return false;
    }
    if (v > s.maxV) {
        error = "Must be at most " + withUnit(s.maxV, s.unit) + ".";
        return false;
    }
    return true;
}

bool parseList(const std::string& typed, json& out) {
    out = json::array();
    const char* p = typed.c_str();
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';') ++p;
        if (!*p) return true;
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p || !std::isfinite(v)) return false;
        if (*end && *end != ' ' && *end != '\t' && *end != ',' && *end != ';') return false;
        out.push_back(v);
        p = end;
    }
}

// A whole number stays a whole number in the record, as solvers check the type.
json likeStored(const json& stored, double v) {
    if (stored.is_number_integer() && v == std::floor(v) && std::fabs(v) < 9.0e15)
        return json(static_cast<long long>(v));
    return json(v);
}

}  // namespace

Setting number(std::string path, std::string label, std::string unit) {
    return make(Kind::Number, std::move(path), std::move(label), std::move(unit));
}
Setting integer(std::string path, std::string label, std::string unit) {
    return make(Kind::Integer, std::move(path), std::move(label), std::move(unit));
}
Setting toggle(std::string path, std::string label, bool whenUnset) {
    Setting s = make(Kind::Toggle, std::move(path), std::move(label));
    s.fallback = whenUnset;
    return s;
}
Setting choice(std::string path, std::string label, std::vector<Choice> choices) {
    Setting s = make(Kind::Choice, std::move(path), std::move(label));
    s.choices = std::move(choices);
    return s;
}
Setting text(std::string path, std::string label) {
    return make(Kind::Text, std::move(path), std::move(label));
}
Setting vector3(std::string path, std::string label, std::string unit) {
    return make(Kind::Vector, std::move(path), std::move(label), std::move(unit));
}
Setting numberList(std::string path, std::string label, std::string unit) {
    return make(Kind::NumberList, std::move(path), std::move(label), std::move(unit));
}
Setting table(std::string path, std::string label, std::vector<std::string> columns) {
    Setting s = make(Kind::Table, std::move(path), std::move(label));
    s.columns = std::move(columns);
    return s;
}

Setting list(std::string path, std::string label, std::string entryName, json newEntry) {
    Setting s = make(Kind::List, std::move(path), std::move(label));
    s.entryName = std::move(entryName);
    s.newEntry = std::move(newEntry);
    return s;
}

std::string unitFromKey(const std::string& key) {
    const Suffix* s = suffixOf(key);
    return s ? s->unit : "";
}

std::string labelFromKey(const std::string& key) {
    std::string stem = key;
    if (const Suffix* s = suffixOf(key))
        stem.resize(key.size() - std::char_traits<char>::length(s->key));
    std::string out;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const char c = stem[i];
        const bool upper = std::isupper(static_cast<unsigned char>(c)) != 0;
        const bool prevLower = i > 0 && std::islower(static_cast<unsigned char>(stem[i - 1])) != 0;
        if (c == '_' || c == '-' || c == '.' || c == ' ') {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else if (upper && prevLower) {
            const bool acronym = i + 1 >= stem.size() ||
                                 !std::islower(static_cast<unsigned char>(stem[i + 1]));
            out += ' ';
            out += acronym ? c : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            out += c;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty()) return key;
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

std::string valueText(const json& value) {
    if (value.is_null()) return "Not set";
    if (value.is_boolean()) return value.get<bool>() ? "On" : "Off";
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number_float()) return numberText(value.get<double>());
    if (value.is_number()) return value.dump();
    if (value.empty()) return "None";
    std::string out;
    if (value.is_array()) {
        for (const json& v : value) out += (out.empty() ? "" : ", ") + valueText(v);
    } else {
        for (auto it = value.begin(); it != value.end(); ++it) {
            const std::string unit = it->is_number() ? unitFromKey(it.key()) : std::string();
            out += (out.empty() ? "" : ", ") + labelFromKey(it.key()) + " " + valueText(it.value()) +
                   (unit.empty() ? "" : " " + unit);
        }
    }
    return out;
}

namespace {

void readable(const json& value, const std::string& label, const std::string& unit, int depth,
              std::string& out) {
    const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    const bool rows = value.is_array() && !value.empty() &&
                      std::any_of(value.begin(), value.end(),
                                  [](const json& v) { return v.is_structured() && !v.empty(); });
    if (rows) {
        // Rows of plain numbers stay on one line each; anything else gets its own block.
        for (std::size_t i = 0; i < value.size(); ++i)
            readable(value[i], label + " " + std::to_string(i + 1), unit, depth, out);
    } else if (value.is_object() && !value.empty()) {
        out += indent + label + ":\n";
        for (auto it = value.begin(); it != value.end(); ++it)
            readable(it.value(), labelFromKey(it.key()), unitFromKey(it.key()), depth + 1, out);
    } else {
        const bool numbers = value.is_number() || (value.is_array() && !value.empty());
        out += indent + label + ": " + valueText(value) +
               (numbers && !unit.empty() ? " " + unit : "") + "\n";
    }
}

}  // namespace

std::string readableText(const json& record) {
    std::string out;
    if (!record.is_object()) {
        readable(record, "Value", "", 0, out);
        return out;
    }
    for (auto it = record.begin(); it != record.end(); ++it)
        readable(it.value(), labelFromKey(it.key()), unitFromKey(it.key()), 0, out);
    return out;
}

std::string inlineText(const json& value) {
    if (value.is_null()) return {};
    if (value.is_string()) return value.get<std::string>();
    return value.is_structured() ? valueText(value) : value.dump();
}

namespace {

// The start of a record with what it left open closed again.
std::string closed(const std::string& cut) {
    std::string out = cut, open;
    bool inText = false;
    for (std::size_t i = 0; i < cut.size(); ++i) {
        const char c = cut[i];
        if (inText && c == '\\') ++i;
        else if (c == '"') inText = !inText;
        else if (inText) continue;
        else if (c == '{' || c == '[') open += c == '{' ? '}' : ']';
        else if ((c == '}' || c == ']') && !open.empty()) open.pop_back();
    }
    if (inText) out += '"';
    return out.append(open.rbegin(), open.rend());
}

}  // namespace

std::string readableJson(const std::string& text) {
    const std::size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos || (text[start] != '{' && text[start] != '[')) return text;
    json record = json::parse(text, nullptr, false);
    const bool whole = !record.is_discarded();
    std::string cut = text;
    for (int tries = 0; record.is_discarded() && tries < 32; ++tries) {
        record = json::parse(closed(cut), nullptr, false);
        const std::size_t comma = cut.rfind(',');
        if (comma == std::string::npos) break;
        cut.resize(comma);
    }
    if (record.is_discarded()) return text;
    std::string out = readableText(record);
    if (!whole) out += "\xe2\x80\xa6";
    else if (!out.empty()) out.pop_back();
    return out;
}

std::string plainMessage(const std::string& message, const std::vector<Setting>& settings) {
    std::string out;
    std::size_t i = 0;
    while (i < message.size()) {
        const bool starts = message[i] == '/' && i + 1 < message.size() &&
                            std::isalpha(static_cast<unsigned char>(message[i + 1])) &&
                            (i == 0 || message[i - 1] == ' ' || message[i - 1] == '(');
        if (!starts) {
            out += message[i++];
            continue;
        }
        std::size_t end = i;
        while (end < message.size() &&
               (std::isalnum(static_cast<unsigned char>(message[end])) || message[end] == '/' ||
                message[end] == '_'))
            ++end;
        const std::string path = message.substr(i, end - i);
        std::string label;
        for (const Setting& s : settings)
            if (s.path == path) label = s.label;
        if (label.empty()) {
            const auto seg = segments(path);
            label = pathWords(seg, 0, seg.size());
        }
        out += label;
        i = end;
    }
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

json valueAt(const json& record, const std::string& path) {
    const json* at = &record;
    for (const std::string& raw : segments(path)) {
        const std::string key = unescaped(raw);
        if (at->is_object()) {
            const auto it = at->find(key);
            if (it == at->end()) return json();
            at = &*it;
        } else if (at->is_array() && isIndex(key)) {
            const std::size_t i = static_cast<std::size_t>(std::atoll(key.c_str()));
            if (i >= at->size()) return json();
            at = &(*at)[i];
        } else {
            return json();
        }
    }
    return *at;
}

bool pathMatches(const std::string& pattern, const std::string& path) {
    const auto want = segments(pattern), have = segments(path);
    if (want.size() > have.size()) return false;
    for (std::size_t i = 0; i < want.size(); ++i)
        if (want[i] != "*" && want[i] != have[i]) return false;
    return true;
}

std::vector<Setting> otherSettings(const json& record, const std::vector<Setting>& settings,
                                   const std::vector<std::string>& covered) {
    std::vector<Setting> out;
    walk(record, "", settings, covered, out);
    // Single values first, then each block together.
    std::stable_sort(out.begin(), out.end(), [](const Setting& a, const Setting& b) {
        return a.group == "Other settings" && b.group != "Other settings";
    });
    return out;
}

bool checkValue(const Setting& s, const json& record, json& value, std::string& error) {
    error.clear();
    if (value.is_null()) {
        if (s.optional) return true;
        error = "Enter a value.";
        return false;
    }
    const json stored = valueAt(record, s.path);
    switch (s.kind) {
    case Kind::Number:
    case Kind::Integer: {
        if (!finite(value)) { error = "Enter a number."; return false; }
        const double v = value.get<double>();
        if (s.kind == Kind::Integer && v != std::floor(v)) {
            error = "Enter a whole number.";
            return false;
        }
        if (!inRange(s, v, error)) return false;
        value = s.kind == Kind::Integer ? json(static_cast<long long>(v)) : likeStored(stored, v);
        return true;
    }
    case Kind::Toggle:
        if (!value.is_boolean()) { error = "Turn this on or off."; return false; }
        return true;
    case Kind::Choice:
        for (const Choice& c : s.choices)
            if (c.value == value) return true;
        error = "Pick one of the listed options.";
        return false;
    case Kind::Text:
        if (!value.is_string()) { error = "Enter text."; return false; }
        return true;
    case Kind::Vector:
        if (!value.is_array() || value.size() != 3 || !finite(value[0]) || !finite(value[1]) ||
            !finite(value[2])) {
            error = "Enter X, Y and Z.";
            return false;
        }
        return true;
    case Kind::NumberList: {
        if (value.is_string()) {
            json list;
            if (!parseList(value.get_ref<const std::string&>(), list)) {
                error = "Enter numbers separated by commas, for example 0, 0.1, 0.2.";
                return false;
            }
            if (list.empty()) {
                if (!s.optional) { error = "Enter at least one number."; return false; }
                value = json();
                return true;
            }
            for (std::size_t i = 0; i < list.size(); ++i)
                list[i] = likeStored(stored.is_array() && !stored.empty()
                                         ? stored[std::min(i, stored.size() - 1)] : json(),
                                     list[i].get<double>());
            value = std::move(list);
        }
        if (!value.is_array()) { error = "Enter numbers separated by commas."; return false; }
        for (const json& v : value) {
            if (!finite(v)) { error = "Enter numbers separated by commas."; return false; }
            if (!inRange(s, v.get<double>(), error)) return false;
        }
        return true;
    }
    case Kind::Table:
        if (!value.is_array()) { error = "Enter one row per point."; return false; }
        if (value.empty()) {
            if (!s.optional) { error = "Keep at least one row."; return false; }
            value = json();
            return true;
        }
        for (json& row : value) {
            if (!row.is_array() || row.size() != s.columns.size()) {
                error = "Fill in every column.";
                return false;
            }
            for (json& v : row) {
                if (!finite(v)) { error = "Enter a number in every column."; return false; }
                if (s.wholeNumbers) {
                    if (v.get<double>() != std::floor(v.get<double>())) {
                        error = "Enter whole numbers.";
                        return false;
                    }
                    v = v.get<long long>();
                }
                if (!inRange(s, v.get<double>(), error)) return false;
            }
        }
        return true;
    case Kind::List:
        if (!value.is_array()) { error = "This list could not be read."; return false; }
        if (value.empty() && s.optional) value = json();
        return true;
    case Kind::Readout:
        error = "This value cannot be edited here.";
        return false;
    }
    return true;
}

json withValue(const json& record, const Setting& s, const json& value) {
    json out = record;
    const auto seg = segments(s.path);
    if (seg.empty()) return out;
    std::vector<json*> chain{&out};
    for (std::size_t i = 0; i + 1 < seg.size(); ++i) {
        json& at = *chain.back();
        const std::string key = unescaped(seg[i]);
        if (at.is_array()) {
            const std::size_t index = static_cast<std::size_t>(std::atoll(key.c_str()));
            if (!isIndex(key) || index >= at.size()) return record;
            chain.push_back(&at[index]);
            continue;
        }
        if (!at.is_object() && !at.is_null()) return record;
        if (at.is_null() || !at.contains(key) || at[key].is_null()) {
            if (value.is_null()) return record;
            at[key] = i + 2 == seg.size() && s.seed.is_object() ? s.seed : json::object();
        }
        chain.push_back(&at[key]);
    }
    json& parent = *chain.back();
    const std::string key = unescaped(seg.back());
    if (parent.is_array()) {
        const std::size_t index = static_cast<std::size_t>(std::atoll(key.c_str()));
        if (isIndex(key) && index < parent.size() && !value.is_null()) parent[index] = value;
        return out;
    }
    if (!parent.is_object()) return record;
    if (!value.is_null()) {
        parent[key] = value;
        return out;
    }
    parent.erase(key);
    if (s.pruneEmpty && parent.empty() && chain.size() > 1 && chain[chain.size() - 2]->is_object())
        chain[chain.size() - 2]->erase(unescaped(seg[seg.size() - 2]));
    return out;
}

std::string issue(const Drafts& drafts, const json& record, const Setting& setting) {
    const auto it = drafts.byPath.find(setting.path);
    if (it == drafts.byPath.end()) return {};
    const json now = valueAt(record, setting.path);
    if (now != it->second.base)
        return "This changed to " + valueText(now) +
               " while you were editing it. Undo your edit to see it.";
    return it->second.error;
}

bool commit(Drafts& drafts, const json& record, const Setting& setting, json value,
            const std::vector<Setting>& settings, const Save& save) {
    const json stored = valueAt(record, setting.path);
    const auto draft = drafts.byPath.find(setting.path);
    if (draft != drafts.byPath.end() && draft->second.base != stored) {
        draft->second.value = std::move(value);
        return false;  // issue() explains it
    }
    const json entered = value;
    std::string error;
    if (checkValue(setting, record, value, error)) {
        if (value == stored) {
            drafts.byPath.erase(setting.path);
            return false;
        }
        if (save(withValue(record, setting, value), error)) {
            drafts.byPath.erase(setting.path);
            if (setting.kind == Kind::List)  // entries may have moved, so their drafts no longer fit
                for (auto it = drafts.byPath.begin(); it != drafts.byPath.end();)
                    it = pathMatches(setting.path, it->first) ? drafts.byPath.erase(it) : std::next(it);
            return true;
        }
        error = error.empty() ? "This value could not be saved." : plainMessage(error, settings);
    }
    drafts.byPath[setting.path] = Draft{entered, stored, std::move(error)};
    return false;
}

bool retry(Drafts& drafts, const json& record, const std::vector<Setting>& settings,
           const std::string& reason, const Save& save) {
    for (const Setting& s : settings) {
        const auto it = drafts.byPath.find(s.path);
        if (it != drafts.byPath.end() && it->second.error == reason)
            return commit(drafts, record, s, json(it->second.value), settings, save);
    }
    return false;
}

json withBodyMaterial(const json& material, int body) {
    json out = material.is_object() ? material : json::object();
    if (!out.contains("per_body") || !out["per_body"].is_object()) {
        // The single material becomes the one for every other body.
        json split = {{"default", out.contains("default") ? out["default"] : out},
                      {"per_body", json::object()}};
        out = std::move(split);
    }
    const json& start = out.contains("default") ? out["default"]
                        : out["per_body"].empty() ? json::object()
                                                  : out["per_body"].begin().value();
    json entry = start;
    out["per_body"][std::to_string(body)] = std::move(entry);
    return out;
}

json withoutBodyMaterial(const json& material, const std::string& body) {
    json out = material;
    if (!out.is_object() || !out.contains("per_body") || !out["per_body"].is_object()) return out;
    out["per_body"].erase(body);
    // With no exceptions left it is a single material again; other keys stay beside it.
    if (out["per_body"].empty() && out.contains("default") && out["default"].is_object()) {
        json single = out["default"];
        for (auto it = out.begin(); it != out.end(); ++it)
            if (it.key() != "default" && it.key() != "per_body" && !single.contains(it.key()))
                single[it.key()] = it.value();
        out = std::move(single);
    }
    return out;
}

}  // namespace form
}  // namespace ui
