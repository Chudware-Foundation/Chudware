// Loose elements: groups of mesh elements that share no face with the rest of their body and
// hang on it by their corners only. Three shared corners hold a group in place, so the mesh is
// not a mechanism (that case is repaired or refused, see detail::repair_lonely_nodes), but a
// force or support on such a group acts on a few points instead of on the part. Measured on a
// turned L with 100 N on one such group of two elements: 7193 MPa and 0.615 mm, where an
// independent solve gives 4.5 MPa and 0.0099 mm. The reaction still equals the load.
//
// What counts as loose follows from how the elements are held, never from the size of a stress:
// a real peak in a sharp corner is not loose.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::sim {

// Corner nodes of each loose element (MeshOut::loose_tets).
using LooseTets = std::vector<std::array<int, 4>>;

// {"elements", "groups", "places_mm": up to ten group middles}; null when there are none.
nlohmann::json loose_elements_json(const LooseTets& loose, const std::vector<double>& points);

// 1 for every node on a loose element or on an element that touches one: averaging to the
// nodes spreads a false stress that far. Empty when there are no loose elements.
std::vector<std::uint8_t> loose_zone(const LooseTets& loose, const std::vector<int>& tets,
                                     int nodes_per_elem, std::size_t n_nodes);

// Where the fixtures, loads and attached masses of a study land. `refusal`: all fixtures together,
// or everything picked for one load, rest on loose elements only. `no_verdict`: one of several
// faces does, so the solve goes ahead but its result gives no safety factor and no verdict; the
// text names the face and the place. `warnings` holds that and the faces that rest on them in
// part. `nodes_of` resolves one face selection to mesh nodes, as the study itself does.
struct LooseSelections {
    std::string refusal;
    std::string no_verdict;
    std::vector<std::string> warnings;
};
LooseSelections check_loose_selections(const nlohmann::json& study, const LooseTets& loose,
                                       const std::vector<double>& points,
                                       const std::vector<int>& tets, int nodes_per_elem,
                                       const std::function<std::vector<int>(const nlohmann::json&)>& nodes_of);

// One scalar of a result summary and the nodal field it is the extreme of.
// A headline value of a summary as a person would call it: "shortest life" for life_s.
std::string name_of_extreme(const std::string& key);

struct SummaryExtreme {
    const char* key;
    const std::vector<double>* field;
    bool largest = true;                              // false: the smallest value counts
    const std::vector<std::uint8_t>* only = nullptr;  // nodes the scalar was taken over
    // The nodes of every mark, one bit for each of kMarkBlocks. None of them counts as elsewhere.
    const std::vector<std::uint8_t>* marked = nullptr;
    double slack = 0.0;  // a lead over the rest of the part below this does not count
    // A value the scalar also counts and no node carries: the stress read at a fixed face.
    double beside = std::numeric_limits<double>::quiet_NaN();
    std::array<double, 3> beside_at{};
};

// The blocks of a summary that can hold marks: here, sim/inner_corner.h, the sharp edges that
// touching parts press on, and the metal that a bolt squeezes between head and nut. The last is not left out
// of the value elsewhere: it counts there without the squeeze (LoadState::judged).
inline constexpr const char* kMarkBlocks[] = {"loose_elements", "inner_corner", "contact_edges", "bolt_squeeze"};

// A scalar of the summary over the part's own places: the value elsewhere where one is marked.
nlohmann::json own_value(const nlohmann::json& summary, const char* key);

// Marks the scalars of `summary` whose extreme lies in the zone and that no other block marks
// yet. Nothing is replaced: the scalar stays, "<key>_note" says beside it what `why` gives for the
// place, and summary[block] carries the same scalar over the rest of the part with its place:
// {"affected", "at_mm", "elsewhere", "elsewhere_at_mm"}, and "also_left_out" with the other blocks whose
// places hold more than the value elsewhere. Returns the first scalar it marked.
struct MarkedExtremes {
    std::string first_key, first_note;  // empty when no scalar is touched
    std::size_t first_node = 0;
};
MarkedExtremes mark_extremes(nlohmann::json& summary, const char* block,
                             const std::vector<std::uint8_t>& zone,
                             const std::vector<double>& points,
                             const std::vector<SummaryExtreme>& extremes,
                             const std::function<std::string(const std::string& place)>& why);

// The same for the loose zone, as block "loose_elements". Returns the sentence for the result's
// warnings, empty when no scalar is touched.
std::string mark_loose_extremes(nlohmann::json& summary, const std::vector<std::uint8_t>& zone,
                                const std::vector<double>& points,
                                const std::vector<SummaryExtreme>& extremes);

}  // namespace chudware::sim
