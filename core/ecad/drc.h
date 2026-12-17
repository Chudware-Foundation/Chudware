// Design Rule Check (DRC) + ratsnest over a board document (aicad.pcb/1).
//
// run_drc() returns a deterministic, sorted list of violation dicts; ratsnest()
// returns the still-needed airwires. Geometry uses thick segments, circles, boxes,
// and filled-zone polygons internally, with net-aware clearance and the violation
// record shape {rule, severity, locs, items, message}.
// OCCT-free; pure JSON/geometry.
#pragma once

#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::ecad {

// A normalized copper item for clearance math (drc.py::_Shape).
struct Shape {
    std::string kind;                 // "seg" | "circle" | "box"
    nlohmann::json net;               // net name (string) or null
    std::set<std::string> layers;     // copper layers occupied
    std::string item_id;
    std::pair<double, double> p1{0, 0};   // seg endpoints
    std::pair<double, double> p2{0, 0};
    double margin = 0.0;              // half-width (seg) / radius (circle)
    std::pair<double, double> center{0, 0};  // circle / box centre
    std::pair<double, double> half{0, 0};    // box half-extents
    std::pair<double, double> loc{0, 0};     // representative location for the violation
};

// All clearance-bearing pad/track/via shapes, with arcs emitted as conservative
// capsule chains, sorted by item_id.
std::vector<Shape> copper_shapes(const nlohmann::json& board);

// The Edge.Cuts outline as line segments, curves tessellated.
std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>> outline_segments(
    const nlohmann::json& board);

// net helpers
bool same_net(const nlohmann::json& a, const nlohmann::json& b);

// Signed edge-to-edge gap between two copper shapes (negative = overlap), as DRC measures it.
double shape_gap(const Shape& a, const Shape& b);

// Clearance DRC requires between copper of `net_a` and `net_b`: the larger of the two nets'
// class clearances, else the board's global clearance.
double net_clearance(const nlohmann::json& board, const nlohmann::json& net_a,
                     const nlohmann::json& net_b);

// Keyhole bridges occur twice and are not copper boundaries.
using ZonePoint = std::pair<double, double>;
using PolygonEdge = std::pair<ZonePoint, ZonePoint>;
std::vector<PolygonEdge> effective_polygon_edges(const std::vector<ZonePoint>& points);

// First pair of touching different-net pours on one layer, or an empty string.
std::string zone_short(const nlohmann::json& board);

// run_drc(board) -> deterministic sorted list of violations. Never raises.
nlohmann::json run_drc(const nlohmann::json& board);
// The same, with the board's ratsnest already at hand.
nlohmann::json run_drc(const nlohmann::json& board, const nlohmann::json& airwires);

// ratsnest(board) -> deterministic list of {net, p1, p2} airwires.
nlohmann::json ratsnest(const nlohmann::json& board);

}  // namespace chudware::ecad
