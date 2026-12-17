#pragma once
#include <nlohmann/json.hpp>

namespace chudware::sim {
// Quasi-static 3D layered solids. See contracts/composite_fea.md.
nlohmann::json fea_run_composite(const nlohmann::json& study);
}  // namespace chudware::sim
