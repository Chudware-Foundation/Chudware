// Copper zone fill — C++ port of engine/ecad/zonefill.py.
//
// Grid-raster + boundary-tracing copper pour. fill_zones() returns a deep copy of
// the board with every copper zone's filled_polys recomputed; fill_zone() computes
// one zone's polygons against already filled copper. Higher priority pours
// go first, with board order breaking ties. Deterministic and pure.
// OCCT-free; no clipping library (the fill is a pure numerical grid algorithm).
#pragma once

#include <nlohmann/json.hpp>

namespace chudware::ecad {

inline constexpr double kZoneFillDefaultResolution = 0.1;

// Filled copper polygons for one zone (the value to store in zone["filled_polys"]).
nlohmann::json fill_zone(const nlohmann::json& board, const nlohmann::json& zone,
                         double resolution = kZoneFillDefaultResolution);

// Deep copy of `board` with every copper zone's filled_polys recomputed.
nlohmann::json fill_zones(const nlohmann::json& board,
                          double resolution = kZoneFillDefaultResolution);

}  // namespace chudware::ecad
