#include "command_match.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace ui {

namespace {

struct WordPair { std::string_view shortForm, full; };
// Words the ribbon shortens to fit a button.
constexpr WordPair kShortWords[] = {
    {"anlys", "analysis"},   {"circ", "circular"},   {"comp", "component"}, {"cor", "corner"},
    {"coord", "coordinate"}, {"crv", "curve"},       {"ctr", "center"},     {"dim", "dimension"},
    {"ent", "entities"},     {"eq", "equation"},     {"geo", "geometric"},  {"lin", "linear"},
    {"mat", "materials"},    {"perim", "perimeter"}, {"props", "properties"}, {"rect", "rectangle"},
    {"ref", "reference"},    {"sk", "sketch"},       {"std", "standard"},   {"str", "straight"},
    {"surf", "surface"},     {"sys", "system"},      {"tang", "tangent"},   {"tgt", "target"},
    {"tol", "tolerance"},
};

using Words = std::vector<std::string>;

Words splitWords(std::string_view text) {
    Words words;
    bool inWord = false;
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c >= 0x80) {
            if (!inWord) words.emplace_back();
            words.back() += static_cast<char>(std::tolower(c));
            inWord = true;
        } else {
            inWord = false;
        }
    }
    return words;
}

std::string joinWords(const Words& words) {
    std::string out;
    for (const auto& word : words) {
        if (!out.empty()) out += ' ';
        out += word;
    }
    return out;
}

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

bool startsAWord(const Words& words, const std::string& query) {
    return std::any_of(words.begin(), words.end(),
                       [&](const std::string& word) { return startsWith(word, query); });
}

int nameRank(const Words& query, const std::string& queryText, const Words& name,
             const Words& place) {
    const std::string nameText = joinWords(name);
    if (nameText == queryText) return 0;
    if (startsWith(nameText, queryText)) return 1;
    bool allInName = true, all = true;
    for (const auto& word : query) {
        if (startsAWord(name, word)) continue;
        allInName = false;
        if (!startsAWord(place, word)) all = false;
    }
    if (allInName) return 2;
    if (all) return 3;
    return nameText.find(queryText) != std::string::npos ? 4 : -1;
}

struct Alias { std::string_view id, names; };
constexpr Alias kAliases[] = {
    {"extrude_boss",      "Extruded Boss/Base|Boss Extrude|Pad"},
    {"extrude_cut",       "Extruded Cut|Cut Extrude|Pocket"},
    {"revolve_boss",      "Revolved Boss/Base|Boss Revolve"},
    {"revolve_cut",       "Revolved Cut|Cut Revolve"},
    {"sweep_boss",        "Swept Boss/Base"},
    {"sweep_cut",         "Swept Cut|Cut Sweep"},
    {"loft_boss",         "Lofted Boss/Base"},
    {"loft_cut",          "Lofted Cut|Cut Loft"},
    {"fillet",            "Round Edge"},
    {"chamfer",           "Bevel Edge"},
    {"boolean_combine",   "Union|Join Bodies"},
    {"boolean_subtract",  "Cut Body"},
    {"curve_helix",       "Spiral"},
    {"asm_parts_library", "Toolbox|Parts Library"},
    {"asm_bom",           "Bill of Materials"},
    {"asm_explode",       "Explode"},
    {"asm_interference",  "Interference Detection|Clash Check"},
    {"eval_interference", "Interference Detection|Clash Check"},
    {"eval_measure",      "Distance|Tape Measure"},
    {"eval_mass_props",   "Weight|Center of Gravity|Volume"},
    {"eval_calculators",  "Design Calculators|Bolt Torque|Bolt Preload|Weld Size|Shaft Size|Gear Size|"
                          "Bearing Life|Beam Deflection|Spring Rate|Press Fit"},
    {"make_drawing",      "Make Drawing from Part"},
    {"smart_dim",         "Smart Dimension"},
    {"sk_rect_corner",    "Corner Rectangle"},
    {"sk_arc_center",     "Centerpoint Arc"},
    {"sk_arc_3pt",        "3 Point Arc"},
    {"sk_relations",      "Constraints"},
    {"sk_construction",   "Construction Geometry"},
    {"sketch_exit",       "Exit Sketch|Close Sketch"},
    {"sm_flat_pattern",   "Flat Pattern|Unfold"},
    {"dwg_balloon",       "Bubble"},
    {"dwg_bom_table",     "Bill of Materials|BOM Table"},
};

}  // namespace

int commandMatchRank(std::string_view query, std::string_view label, std::string_view aliases,
                     std::string_view place) {
    const Words queryWords = splitWords(query);
    if (queryWords.empty())  // nothing typed lists everything; only punctuation matches nothing
        return query.find_first_not_of(' ') == std::string_view::npos ? 0 : -1;
    const std::string queryText = joinWords(queryWords);
    const Words placeWords = splitWords(place);

    int best = -1;
    auto consider = [&](const Words& name) {
        const int rank = nameRank(queryWords, queryText, name, placeWords);
        if (rank >= 0 && (best < 0 || rank < best)) best = rank;
    };
    Words name = splitWords(label);
    consider(name);
    bool shortened = false;
    for (auto& word : name)
        for (const auto& pair : kShortWords)
            if (word == pair.shortForm) { word = pair.full; shortened = true; break; }
    if (shortened) consider(name);
    while (!aliases.empty()) {
        const size_t bar = aliases.find('|');
        consider(splitWords(aliases.substr(0, bar)));
        aliases = bar == std::string_view::npos ? std::string_view{} : aliases.substr(bar + 1);
    }
    return best;
}

std::string_view commandAliases(std::string_view cmdId) {
    for (const auto& alias : kAliases)
        if (alias.id == cmdId) return alias.names;
    return {};
}

}  // namespace ui
