// Copper zone fill — C++ port of engine/ecad/zonefill.py.
//
// Grid-raster + boundary-tracing copper pour. fill_zones() returns a deep copy of
// the board with every copper zone's filled_polys recomputed; fill_zone() computes
// one zone's polygons against already filled copper. Higher priority pours
// go first, with board order breaking ties. Deterministic and pure.
// OCCT-free; no clipping library (the fill is a pure numerical grid algorithm).
#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace chudware::ecad {

inline constexpr double kZoneFillDefaultResolution = 0.1;

// Filled copper polygons for one zone (the value to store in zone["filled_polys"]).
nlohmann::json fill_zone(const nlohmann::json& board, const nlohmann::json& zone,
                         double resolution = kZoneFillDefaultResolution);

// Deep copy of `board` with every copper zone's filled_polys recomputed.
// With `keep_filled`, zones read from KiCad and zones that have copper keep it, and the others
// pour around them.
nlohmann::json fill_zones(const nlohmann::json& board,
                          double resolution = kZoneFillDefaultResolution,
                          bool keep_filled = false);

// A priority tie goes to the first zone here but not in KiCad, and can bury a small pour under
// a plane. Raise priorities until `zone_id` ties with no zone of another net that it may
// overlap, the smaller one on top, keeping every order that was already set. Zones without a net are left out. Returns the ids of
// the zones it raised.
std::vector<std::string> settle_zone_priority(nlohmann::json& board, const std::string& zone_id);

}  // namespace chudware::ecad
