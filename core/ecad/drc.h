// Design Rule Check (DRC) + ratsnest over a board document (aicad.pcb/1).
//
// run_drc() returns a deterministic, sorted list of violation dicts; ratsnest()
// returns the still-needed airwires. Geometry uses thick segments, circles, rounded
// convex polygons (rectangular pads) and filled-zone polygons internally, with net-aware clearance and the violation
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
// A "poly" is a convex polygon grown by `margin`: a rectangular pad has margin 0, a
// rounded-rectangle pad is its inner rectangle grown by the corner radius, both turned
// with the pad.
struct Shape {
    std::string kind;                 // "seg" | "circle" | "poly"
    nlohmann::json net;               // net name (string) or null
    std::set<std::string> layers;     // copper layers occupied
    std::string item_id;
    std::pair<double, double> p1{0, 0};   // seg endpoints
    std::pair<double, double> p2{0, 0};
    double margin = 0.0;              // half-width (seg) / radius (circle) / rounding (poly)
    std::vector<std::pair<double, double>> poly;  // poly corners, in order
    std::pair<double, double> center{0, 0};  // circle centre; poly bounding-box centre
    std::pair<double, double> half{0, 0};    // poly bounding-box half-extents, margin included
    std::pair<double, double> loc{0, 0};     // representative location for the violation
    // A piece of an arc track is the chord grown by the arc's sagitta, which errs a little on
    // the safe side; the arc it stands for lets a check measure it more finely.
    std::pair<double, double> arc_center{0, 0};
    double arc_radius = 0.0, arc_from = 0.0, arc_to = 0.0, arc_half_width = 0.0;  // radians
    std::string pad_label;  // REF.PAD for diagnostics, leaving item_id available for selection
    const std::string& label() const { return pad_label.empty() ? item_id : pad_label; }
    bool copper = true;  // false for an unplated hole without a ring: an obstacle, not copper
};

// Distance from a point to the copper of `shape`; 0 inside it.
double point_shape_distance(const Shape& shape, const std::pair<double, double>& point);

// A KiCad rule area with keepouts, read from the board's retained KiCad nodes (board level
// and inside footprints; KiCad stores both in board coordinates). One entry per outline.
// A true switch means that kind of item is not allowed inside.
struct Keepout {
    std::string uuid;
    std::string footprint;            // owning footprint id; empty for a board rule area
    std::set<std::string> layers;     // copper layers it applies to
    std::vector<std::pair<double, double>> polygon;
    bool tracks = false, vias = false, pads = false, pour = false, footprints = false;
};
std::vector<Keepout> keepout_areas(const nlohmann::json& board);
bool point_in_keepout(const std::pair<double, double>& point, const Keepout& area);
// Distance from a point to the area; 0 inside it.
double point_keepout_distance(const std::pair<double, double>& point, const Keepout& area);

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

// pour_islands(filled_board, airwires) -> {net: {islands, islands_without_pads, pads_on_pour,
// airwires}} for every net with filled copper: how many separate pieces its pours filled into,
// how many of them hold none of the net's pads or vias (pads_on_pour counts a pad once per
// pour layer it reaches), and how many of its connections are
// still open (#439: signals routed across a pour layer cut it into islands).
nlohmann::json pour_islands(const nlohmann::json& filled_board, const nlohmann::json& airwires);

}  // namespace chudware::ecad
