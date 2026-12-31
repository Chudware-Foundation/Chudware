#include "sim/loose_elements.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>

namespace chudware::sim {
namespace {

using json = nlohmann::json;
using Corners = std::array<int, 4>;
using Facet = std::array<int, 3>;
constexpr int kFacets[4][3] = {{1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};

template <std::size_t N>
std::array<int, N> sorted(std::array<int, N> a) {
    std::sort(a.begin(), a.end());
    return a;
}

std::array<double, 3> middle(const std::vector<int>& nodes, const std::vector<double>& points) {
    std::array<double, 3> at{};
    for (const int n : nodes)
        for (std::size_t c = 0; c < 3; ++c)
            at[c] += points[3 * static_cast<std::size_t>(n) + c] / static_cast<double>(nodes.size());
    return at;
}

std::string place(const std::array<double, 3>& at) {
    char text[96];
    std::snprintf(text, sizeof text, "[%.4g, %.4g, %.4g] mm", at[0], at[1], at[2]);
    return text;
}

json rounded(const std::array<double, 3>& at) {
    json out = json::array();
    for (const double v : at) out.push_back(std::round(v * 1e4) / 1e4);
    return out;
}

// Middles of the groups, a group being the loose elements that share a node.
std::vector<std::array<double, 3>> groups(const LooseTets& loose,
                                          const std::vector<double>& points) {
    std::vector<std::size_t> root(loose.size());
    std::iota(root.begin(), root.end(), std::size_t{0});
    const auto find = [&](std::size_t i) {
        while (root[i] != i) i = root[i] = root[root[i]];
        return i;
    };
    std::unordered_map<int, std::size_t> first;
    for (std::size_t i = 0; i < loose.size(); ++i)
        for (const int n : loose[i]) {
            const std::size_t a = find(first.emplace(n, i).first->second), b = find(i);
            root[std::max(a, b)] = std::min(a, b);
        }
    std::map<std::size_t, std::vector<int>> nodes;
    for (std::size_t i = 0; i < loose.size(); ++i)
        nodes[find(i)].insert(nodes[find(i)].end(), loose[i].begin(), loose[i].end());
    std::vector<std::array<double, 3>> out;
    for (auto& [_, list] : nodes) {
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
        out.push_back(middle(list, points));
    }
    return out;
}

}  // namespace

json loose_elements_json(const LooseTets& loose, const std::vector<double>& points) {
    if (loose.empty()) return nullptr;
    const auto at = groups(loose, points);
    json places = json::array();
    for (std::size_t i = 0; i < std::min<std::size_t>(at.size(), 10); ++i)
        places.push_back(rounded(at[i]));
    return {{"elements", loose.size()}, {"groups", at.size()}, {"places_mm", places}};
}

std::vector<std::uint8_t> loose_zone(const LooseTets& loose, const std::vector<int>& tets,
                                     int nodes_per_elem, std::size_t n_nodes) {
    std::vector<std::uint8_t> zone;
    if (loose.empty() || (nodes_per_elem != 4 && nodes_per_elem != 10)) return zone;
    std::vector<std::uint8_t> on(n_nodes, 0);
    for (const auto& t : loose)
        for (const int n : t) on[static_cast<std::size_t>(n)] = 1;
    zone.assign(n_nodes, 0);
    const auto stride = static_cast<std::size_t>(nodes_per_elem);
    for (std::size_t e = 0; e + stride <= tets.size(); e += stride) {
        const int* t = &tets[e];
        if (!std::any_of(t, t + 4, [&](int n) { return on[static_cast<std::size_t>(n)] != 0; }))
            continue;
        for (std::size_t j = 0; j < stride; ++j) zone[static_cast<std::size_t>(t[j])] = 1;
    }
    return zone;
}

LooseSelections check_loose_selections(const json& study, const LooseTets& loose,
                                       const std::vector<double>& points,
                                       const std::vector<int>& tets, int nodes_per_elem,
                                       const std::function<std::vector<int>(const json&)>& nodes_of) {
    LooseSelections out;
    if (loose.empty() || (nodes_per_elem != 4 && nodes_per_elem != 10)) return out;
    std::set<Corners> loose_set;
    for (const auto& t : loose) loose_set.insert(sorted(t));
    const auto stride = static_cast<std::size_t>(nodes_per_elem);
    const std::size_t n_nodes = points.size() / 3;
    std::vector<std::uint8_t> on_part(n_nodes, 0);  // nodes the rest of the mesh uses
    std::vector<std::uint8_t> is_loose(tets.size() / stride, 0);
    for (std::size_t e = 0; e < is_loose.size(); ++e) {
        const int* t = &tets[e * stride];
        is_loose[e] = loose_set.count(sorted(Corners{t[0], t[1], t[2], t[3]})) ? 1 : 0;
        if (!is_loose[e])
            for (std::size_t j = 0; j < stride; ++j) on_part[static_cast<std::size_t>(t[j])] = 1;
    }
    // Fixtures hold the part together, so they count together. A load, a mass and a face held at a
    // temperature each act by themselves.
    struct Role {
        std::string first;  // the first face on loose elements only
        bool held = false;  // some face reaches the part itself
        bool warned = false;
    };
    const auto look = [&](const char* list, const char* what, const char* verb) {
        if (!study.contains(list) || !study[list].is_array()) return;
        std::vector<std::pair<std::string, Role>> roles;
        for (std::size_t i = 0; i < study[list].size(); ++i) {
            const json& entry = study[list][i];
            if (!entry.is_object()) continue;
            const json& faces = entry.contains("faces") ? entry["faces"] : entry;
            if (!faces.is_object()) continue;
            std::string name = std::string(what) + " " + std::to_string(i + 1), key = name;
            for (const auto& [from, field] : {std::pair{&entry, "label"}, {&faces, "selector"}})
                if (from->contains(field) && (*from)[field].is_string() &&
                    !(*from)[field].get<std::string>().empty()) {
                    name += " (" + (*from)[field].get<std::string>() + ")";
                    // The tools send one face query as several entries with the same "selector".
                    if (field == std::string("selector")) key = (*from)[field].get<std::string>();
                    break;
                }
            if (what == std::string("fixture") && !entry.contains("temp_c")) key = "fixtures";
            auto at = std::find_if(roles.begin(), roles.end(),
                                   [&](const auto& x) { return x.first == key; });
            if (at == roles.end()) at = roles.insert(roles.end(), {key, {}});
            Role& role = at->second;

            const bool several = faces.contains("facesets") && faces["facesets"].is_array();
            const std::size_t count = several ? faces["facesets"].size() : 1;
            for (std::size_t k = 0; k < count; ++k) {
                const std::vector<int> ids = nodes_of(several ? faces["facesets"][k] : faces);
                std::vector<int> where;  // selected nodes on loose elements
                bool held = false;
                std::vector<std::uint8_t> in(n_nodes, 0);
                for (const int n : ids) in[static_cast<std::size_t>(n)] = 1;
                // Outer facets of the face, and which of them belong to a loose element.
                std::map<Facet, std::pair<int, std::size_t>> facets;
                for (std::size_t e = 0; e < is_loose.size(); ++e)
                    for (const auto& f : kFacets) {
                        const int* t = &tets[e * stride];
                        const Facet facet = sorted(Facet{t[f[0]], t[f[1]], t[f[2]]});
                        if (std::all_of(facet.begin(), facet.end(),
                                        [&](int n) { return in[static_cast<std::size_t>(n)] != 0; }))
                            ++facets.emplace(facet, std::pair{0, e}).first->second.first;
                    }
                std::size_t outer = 0;
                for (const auto& [facet, owner] : facets) {
                    if (owner.first != 1) continue;
                    ++outer;
                    if (is_loose[owner.second])
                        where.insert(where.end(), facet.begin(), facet.end());
                    else
                        held = true;
                }
                if (outer == 0)
                    for (const int n : ids)  // no whole facet, such as a point load
                        if (on_part[static_cast<std::size_t>(n)]) held = true;
                        else where.push_back(n);
                role.held = role.held || held;
                if (where.empty()) continue;
                const std::string place_text = place(middle(where, points));
                if (!held) {
                    if (role.first.empty())
                        role.first = (count > 1 ? "face " + std::to_string(k + 1) + " of " : "") +
                                     name + " " + verb + " only on loose elements of the mesh near " +
                                     place_text;
                } else if (!role.warned) {
                    role.warned = true;
                    out.warnings.push_back(
                        "loose_elements: " + name + " " + verb +
                        " partly on loose elements of the mesh, for example near " + place_text +
                        ". They hang on the part by their corners, so stress and movement right "
                        "there can be false. Use a smaller element size and compare.");
                }
            }
        }
        for (const auto& [_, role] : roles) {
            if (role.first.empty()) continue;
            if (!role.held) {
                out.refusal = role.first +
                              ". They hang on the part by their corners, so the movement and "
                              "stress there would be false. Use a smaller element size, or "
                              "select a larger face.";
                return;
            }
            if (out.no_verdict.empty()) out.no_verdict = "Not valid: " + role.first;
            out.warnings.insert(
                out.warnings.begin(),
                "loose_elements: " + role.first +
                    ". Such elements hang on the part by their corners, so this face does not act "
                    "on the part as in reality. The numbers are for finding the place only: no "
                    "safety factor and no verdict follow from them. Use a smaller element size.");
        }
    };
    look("fixtures", "fixture", "rests");
    if (out.refusal.empty()) look("loads", "load", "acts");
    if (out.refusal.empty()) look("masses", "mass", "sits");
    return out;
}

json own_value(const json& summary, const char* key) {
    for (const char* block : kMarkBlocks) {
        const json elsewhere = summary.value(block, json::object()).value("elsewhere", json::object());
        if (elsewhere.contains(key)) return elsewhere[key];
    }
    return summary.value(key, json());
}

std::string name_of_extreme(const std::string& key) {
    static const std::map<std::string, const char*> names = {
        {"max_von_mises_mpa", "peak stress"},
        {"max_von_mises_raw_mpa", "peak stress of the whole part"},
        {"max_principal_mpa", "highest tension"},
        {"min_principal_mpa", "highest compression"},
        {"max_shear_mpa", "highest shear stress"},
        {"max_abs_principal_mpa", "highest tension or compression"},
        {"max_tresca_mpa", "highest Tresca stress"},
        {"max_disp_mm", "largest movement"},
        {"min_fos", "lowest safety factor"},
        {"min_fos_raw", "lowest safety factor of the whole part"},
        {"min_fos_tresca", "lowest safety factor by Tresca"},
        {"min_fos_rankine", "lowest safety factor by Rankine"},
        {"endurance_fos", "lowest endless-life factor"},
        {"life_s", "shortest life"},
        {"life_sweeps", "shortest life"}};
    const auto found = names.find(key);
    return found != names.end() ? found->second : key;
}

MarkedExtremes mark_extremes(json& summary, const char* block, const std::vector<std::uint8_t>& zone,
                             const std::vector<double>& points,
                             const std::vector<SummaryExtreme>& extremes,
                             const std::function<std::string(const std::string&)>& why) {
    MarkedExtremes first;
    if (zone.empty()) return first;
    unsigned also = 0;
    json affected = json::array(), outside = json::object(), places = json::object(),
         reported = json::object();
    const auto at = [&](std::size_t n) {
        return std::array<double, 3>{points[3 * n], points[3 * n + 1], points[3 * n + 2]};
    };
    for (const auto& x : extremes) {
        const std::string note_key = std::string(x.key) + "_note";
        if (!summary.contains(x.key) || summary.contains(note_key) || x.field->size() != zone.size())
            continue;
        constexpr auto none = static_cast<std::size_t>(-1);
        std::size_t all = none, rest = none;
        const auto beats = [&](std::size_t i, std::size_t best) {
            return best == none || (x.largest ? (*x.field)[i] > (*x.field)[best]
                                              : (*x.field)[i] < (*x.field)[best]);
        };
        for (std::size_t i = 0; i < zone.size(); ++i) {
            if (x.only && !(*x.only)[i]) continue;
            if (!std::isfinite((*x.field)[i])) continue;
            if (beats(i, all)) all = i;
            if (!zone[i] && !(x.marked && (*x.marked)[i]) && beats(i, rest)) rest = i;
        }
        const auto better = [&](double a, double b) { return x.largest ? a > b : a < b; };
        const bool beside = std::isfinite(x.beside) && (rest == none || better(x.beside, (*x.field)[rest]));
        const bool has_rest = rest != none || beside;
        const double rest_value = beside ? x.beside : rest != none ? (*x.field)[rest] : 0.0;
        // Equal extremes in and out of the zone are the part's own.
        if (all == none || !zone[all] || (has_rest && !better((*x.field)[all], rest_value))) continue;
        if (has_rest && std::abs((*x.field)[all] - rest_value) < x.slack) continue;
        affected.push_back(x.key);
        reported[x.key] = rounded(at(all));
        std::string note = why(place(at(all)));
        if (!has_rest) {
            outside[x.key] = nullptr;
        } else {
            const double value = std::round(rest_value * 1e6) / 1e6;
            const std::array<double, 3> where = beside ? x.beside_at : at(rest);
            outside[x.key] = value;
            places[x.key] = rounded(where);
            char text[64];
            std::snprintf(text, sizeof text, "%.4g", value);
            note += (std::string(block) == "bolt_squeeze" ? " Without that squeeze: " : " Elsewhere in the part: ") +
                    std::string(text) + " near " +
                    place(where) + ".";
            unsigned others = 0;
            for (std::size_t i = 0; x.marked && i < zone.size(); ++i)
                if (!zone[i] && (*x.marked)[i] && !(x.only && !(*x.only)[i]) && better((*x.field)[i], rest_value))
                    others |= (*x.marked)[i];
            const char* const names[] = {"the loose elements of the mesh", "the sharp inner corners",
                                         "the sharp edges where parts touch", "the squeeze of the bolts"};
            for (std::size_t b = 0; b < std::size(kMarkBlocks); ++b)
                if (others >> b & 1U) note += std::string(" That also leaves out ") + names[b] + ".";
            also |= others;
        }
        summary[note_key] = note;
        if (first.first_key.empty()) first = {x.key, note, all};
    }
    if (!affected.empty())
        summary[block] = {{"affected", affected},
                          {"at_mm", reported},
                          {"elsewhere", outside},
                          {"elsewhere_at_mm", places}};
    for (std::size_t b = 0; b < std::size(kMarkBlocks); ++b)
        if (also >> b & 1U) summary[block]["also_left_out"].push_back(kMarkBlocks[b]);
    return first;
}

std::string mark_loose_extremes(json& summary, const std::vector<std::uint8_t>& zone,
                                const std::vector<double>& points,
                                const std::vector<SummaryExtreme>& extremes) {
    const MarkedExtremes marked =
        mark_extremes(summary, "loose_elements", zone, points, extremes, [](const std::string& spot) {
            return "Lies on or beside a loose element of the mesh near " + spot + " and may be false.";
        });
    if (marked.first_key.empty()) return {};
    return "loose_elements: a headline value of this result lies where the mesh has loose "
           "elements, which hang on the part by their corners only. The " + name_of_extreme(marked.first_key) + " l" +
           marked.first_note.substr(1) + " Use a smaller element size and compare before relying on it.";
}

}  // namespace chudware::sim
