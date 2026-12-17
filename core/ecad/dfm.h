// Design-For-Manufacturing (DFM) check suite — C++ port of engine/ecad/dfm.py.
//
// Pure, advisory geometry/fab audit over a board document (aicad.pcb/1).
// run_dfm() returns a deterministic, sorted list of violation dicts
// {rule, severity, locs, items, message}. Never mutates the board, never raises.
// Mirrors the Python oracle exactly: rule catalogue + thresholds, geometry
// approximations, the violation record shape, and the final ordering key.
// OCCT-free; pure JSON/geometry.
#pragma once

#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace chudware::ecad {

// Two footprints on the same side whose courtyards intersect.
struct CourtyardOverlap {
    std::string id_a, id_b, ref_a, ref_b;
    std::string layer;  // F.CrtYd | B.CrtYd
    std::pair<double, double> a_pos, b_pos;
};

// Courtyard overlaps on the board, in footprint order; with `only`, just the pairs that
// involve one of those footprint ids. Footprints without a courtyard are not checked.
std::vector<CourtyardOverlap> courtyard_overlaps(const nlohmann::json& board,
                                                 const std::set<std::string>* only = nullptr);

// run_dfm(board, rules?) -> deterministic sorted list of DFM violations.
// `rules` is an optional dict of threshold overrides (defaults match dfm.py).
nlohmann::json run_dfm(const nlohmann::json& board,
                       const nlohmann::json& rules = nlohmann::json(nullptr));

}  // namespace chudware::ecad
