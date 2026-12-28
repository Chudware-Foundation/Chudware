// How far a study's answer moves when its inputs are not exactly what was entered (contracts/worker_rpc.md,
// "How far a result moves with its inputs").
#pragma once

#include <functional>

#include <nlohmann/json.hpp>

namespace chudware::sim {

using StudySolver = std::function<nlohmann::json(const nlohmann::json& study)>;

// Solves `study`. With study["scatter"], percent by input, or study["variants"], studies of the changed part, it then
// solves once with each input at its low and once at its high end, and once with all of `scatter` off together. The
// result of the study as given gets "ranges". An entry that cannot be used is refused before anything is solved.
nlohmann::json solve_with_scatter(const nlohmann::json& study, const StudySolver& solve);

}  // namespace chudware::sim
