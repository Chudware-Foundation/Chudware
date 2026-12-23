// DRC + ratsnest implementation — see drc.h. OCCT-free, pure JSON/geometry:
// normalized copper shapes (including conservative arc capsules), filled-zone
// polygon checks, the rule catalog, ratsnest MST, and deterministic ordering.

#include "ecad/drc.h"

#include "ecad/dfm.h"  // courtyard_overlaps

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ecad/kicad.h"
#include "ecad/schema.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

constexpr double kEps = 1e-9;
constexpr double kTouch = 1e-9;
// KiCad's DRC epsilon: a gap short of a clearance by no more than this passes.
constexpr double kDrcEpsilon = 0.0005;
constexpr double kPi = 3.14159265358979323846;

using Point = std::pair<double, double>;

double getf(const json& v, double dflt = 0.0) {
    return v.is_number() ? v.get<double>() : dflt;
}

// Python's format(x, ".4g"). C printf("%.4g") matches for all values here.
std::string fmt4g(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.4g", v);
    return std::string(buf);
}

// Python repr() of a net value: a JSON string -> 'name' (single-quoted); null -> None.
std::string repr_net(const json& net) {
    if (net.is_string()) return "'" + net.get<std::string>() + "'";
    if (net.is_null()) return "None";
    return net.dump();
}

double clamp01(double t) { return t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t); }

double dist(const Point& a, const Point& b) {
    return std::hypot(a.first - b.first, a.second - b.second);
}

int arc_segment_count(double a0, double a1) {
    return std::max(8, static_cast<int>(std::abs(a1 - a0) / (kPi / 18.0)));
}

double point_seg_dist(const Point& p, const Point& a, const Point& b) {
    double ax = a.first, ay = a.second, bx = b.first, by = b.second;
    double dx = bx - ax, dy = by - ay;
    double denom = dx * dx + dy * dy;
    if (denom <= kEps) return dist(p, a);
    double t = clamp01(((p.first - ax) * dx + (p.second - ay) * dy) / denom);
    Point proj{ax + t * dx, ay + t * dy};
    return dist(p, proj);
}

double orient(const Point& p, const Point& q, const Point& r) {
    return (q.first - p.first) * (r.second - p.second) -
           (q.second - p.second) * (r.first - p.first);
}

bool on_box(const Point& p, const Point& q, const Point& r) {
    return (std::min(p.first, q.first) - kEps <= r.first &&
            r.first <= std::max(p.first, q.first) + kEps &&
            std::min(p.second, q.second) - kEps <= r.second &&
            r.second <= std::max(p.second, q.second) + kEps);
}

bool segs_intersect(const Point& a, const Point& b, const Point& c, const Point& d) {
    double o1 = orient(a, b, c), o2 = orient(a, b, d);
    double o3 = orient(c, d, a), o4 = orient(c, d, b);
    if ((((o1 > kEps) != (o2 > kEps)) || ((o1 < -kEps) != (o2 < -kEps))) &&
        (((o3 > kEps) != (o4 > kEps)) || ((o3 < -kEps) != (o4 < -kEps)))) {
        if (((o1 > 0) != (o2 > 0)) && ((o3 > 0) != (o4 > 0))) return true;
    }
    if (std::abs(o1) <= kEps && on_box(a, b, c)) return true;
    if (std::abs(o2) <= kEps && on_box(a, b, d)) return true;
    if (std::abs(o3) <= kEps && on_box(c, d, a)) return true;
    if (std::abs(o4) <= kEps && on_box(c, d, b)) return true;
    return false;
}

double seg_seg_dist(const Point& a, const Point& b, const Point& c, const Point& d) {
    if (segs_intersect(a, b, c, d)) return 0.0;
    return std::min(std::min(point_seg_dist(a, c, d), point_seg_dist(b, c, d)),
                    std::min(point_seg_dist(c, a, b), point_seg_dist(d, a, b)));
}

// Crossing-number test; points on the boundary may come out either way, so callers
// that care also measure the distance to the edges.
bool point_in_ring(const Point& p, const std::vector<Point>& ring) {
    bool inside = false;
    for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++) {
        const Point& a = ring[j];
        const Point& b = ring[i];
        if ((a.second > p.second) != (b.second > p.second)) {
            const double x =
                (b.first - a.first) * (p.second - a.second) / (b.second - a.second) + a.first;
            if (p.first < x) inside = !inside;
        }
    }
    return inside;
}

// Distance from a point to a closed ring's area; 0 inside.
double point_ring_dist(const Point& p, const std::vector<Point>& ring) {
    if (ring.empty()) return std::numeric_limits<double>::infinity();
    if (point_in_ring(p, ring)) return 0.0;
    double best = std::numeric_limits<double>::infinity();
    for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++)
        best = std::min(best, point_seg_dist(p, ring[j], ring[i]));
    return best;
}

// Distance from a segment to a closed ring's area; 0 when they touch or overlap.
double seg_ring_dist(const Point& a, const Point& b, const std::vector<Point>& ring) {
    if (ring.empty()) return std::numeric_limits<double>::infinity();
    if (point_in_ring(a, ring) || point_in_ring(b, ring)) return 0.0;
    double best = std::numeric_limits<double>::infinity();
    for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++) {
        best = std::min(best, seg_seg_dist(a, b, ring[j], ring[i]));
        if (best <= 0.0) return 0.0;
    }
    return best;
}

double ring_ring_dist(const std::vector<Point>& r1, const std::vector<Point>& r2) {
    if (r1.empty() || r2.empty()) return std::numeric_limits<double>::infinity();
    if (point_in_ring(r1.front(), r2) || point_in_ring(r2.front(), r1)) return 0.0;
    double best = std::numeric_limits<double>::infinity();
    for (size_t i = 0, j = r1.size() - 1; i < r1.size(); j = i++) {
        best = std::min(best, seg_ring_dist(r1[j], r1[i], r2));
        if (best <= 0.0) return 0.0;
    }
    return best;
}

bool shared_layer(const Shape& a, const Shape& b) {
    for (const auto& l : a.layers)
        if (b.layers.count(l)) return true;
    return false;
}

double edge_distance(const Shape& a, const Shape& b);  // fwd

// Edge-to-edge copper distance between two normalized shapes — the TRUE SIGNED gap
// (positive = clear, 0 = touching, negative = copper overlap). Mirrors
// engine/ecad/drc.py::edge_distance EXACTLY. The DRC clearance reporter must surface the
// real measurement, so this MUST NOT clamp at 0 — clamping made overlapping/near-touching
// copper (e.g. tight SOIC pads) read as "clearance 0mm" instead of the actual gap.
// Callers that need a non-negative value clamp themselves (see shape_edge_dist).
double edge_distance(const Shape& a, const Shape& b) {
    const double margins = a.margin + b.margin;
    if (a.kind == "seg" && b.kind == "seg") return seg_seg_dist(a.p1, a.p2, b.p1, b.p2) - margins;
    if (a.kind == "seg" && b.kind == "circle") return point_seg_dist(b.center, a.p1, a.p2) - margins;
    if (a.kind == "circle" && b.kind == "seg") return edge_distance(b, a);
    if (a.kind == "circle" && b.kind == "circle") return dist(a.center, b.center) - margins;
    if (a.kind == "seg" && b.kind == "poly") return seg_ring_dist(a.p1, a.p2, b.poly) - margins;
    if (a.kind == "poly" && b.kind == "seg") return edge_distance(b, a);
    if (a.kind == "circle" && b.kind == "poly") return point_ring_dist(a.center, b.poly) - margins;
    if (a.kind == "poly" && b.kind == "circle") return edge_distance(b, a);
    return ring_ring_dist(a.poly, b.poly) - margins;
}

int n_cu_of(const json& board) {
    int n = 2;
    if (board.contains("stackup") && board["stackup"].is_object() &&
        board["stackup"].contains("copper_layers") && board["stackup"]["copper_layers"].is_number())
        n = board["stackup"]["copper_layers"].get<int>();
    return n;
}

}  // namespace

// Copper layers a pad occupies, including KiCad wildcard layer sets.
static std::set<std::string> pad_layers(const json& pad, int n_cu) {
    return schema::pad_copper_layers(pad, n_cu);
}

namespace {

// A pad's hole in its own frame: (x, y) size, or (0, 0) without one. A slot's diameter is
// its x size and its width its y size.
Point pad_drill(const json& pad) {
    if (!pad.contains("drill") || pad["drill"].is_null()) return {0.0, 0.0};
    const json& drill = pad["drill"];
    if (drill.is_number()) return {drill.get<double>(), drill.get<double>()};
    if (!drill.is_object() || !drill.contains("diameter") || !drill["diameter"].is_number())
        return {0.0, 0.0};
    const double x = drill["diameter"].get<double>();
    const double y = drill.value("shape", std::string()) == "oval" && drill.contains("width") &&
                             drill["width"].is_number()
                         ? drill["width"].get<double>()
                         : x;
    return {x, y};
}

bool pad_shape(const json& fp, const json& pad, int n_cu, Shape& out) {
    std::set<std::string> layers = pad_layers(pad, n_cu);
    if (layers.empty()) return false;
    auto [wx, wy] = schema::pad_world(fp, pad);
    double w = 0.0, h = 0.0;
    if (pad.contains("size") && pad["size"].is_array()) {
        const json& size = pad["size"];
        if (size.size() > 0) w = getf(size[0]);
        h = (size.size() > 1) ? getf(size[1]) : w;
    }
    json net = pad.contains("net") ? pad["net"] : json(nullptr);
    std::string pid = pad.value("id", std::string());
    std::string shp = pad.value("shape", std::string("rect"));
    out.net = net;
    out.layers = layers;
    out.item_id = pid;
    if (fp.contains("ref") && fp["ref"].is_string() && fp["ref"] != "") {
        std::string number = pid;
        if (pad.contains("number") && pad["number"].is_string() && pad["number"] != "")
            number = pad["number"].get<std::string>();
        else if (pad.contains("number") && pad["number"].is_number_integer())
            number = pad["number"].dump();
        out.pad_label = fp["ref"].get<std::string>() + "." + number;
    }
    out.loc = {wx, wy};
    // An unplated hole no smaller than its pad leaves no copper, as KiCad reads it.
    const Point hole = pad_drill(pad);
    out.copper = !(pad.value("type", std::string()) == "np_tht" && hole.first >= w - kEps &&
                   hole.second >= h - kEps);
    if (shp == "oval" && w != h) {
        out.kind = "seg";
        std::tie(out.p1, out.p2) = schema::oval_pad_axis(fp, pad);
        out.margin = std::min(w, h) / 2.0;
        return true;
    }
    if (shp == "circle" || shp == "oval") {
        out.kind = "circle";
        out.center = {wx, wy};
        out.margin = std::max(w, h) / 2.0;
        return true;
    }
    // Rectangle, rounded rectangle, and the shapes not modelled more closely (trapezoid,
    // custom: their anchor rectangle). A rounded rectangle is its inner rectangle grown by
    // the corner radius, which is exactly its outline.
    double radius = 0.0;
    if (shp == "roundrect")
        radius = std::clamp(getf(pad.contains("roundrect_ratio") ? pad["roundrect_ratio"]
                                                                  : json(0.0)),
                            0.0, 0.5) *
                 std::min(w, h);
    const double hx = std::max(w / 2.0 - radius, 0.0), hy = std::max(h / 2.0 - radius, 0.0);
    const double turn = pad.value("angle", 0.0) * kPi / 180.0;
    const double c = std::cos(turn), s = std::sin(turn);
    const json& pos = pad["pos"];
    const double px = getf(pos[0]), py = getf(pos[1]);
    out.kind = "poly";
    out.margin = radius;
    out.poly.clear();
    Point lo{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    Point hi{-lo.first, -lo.second};
    for (const auto& [sx, sy] : {std::pair{-1.0, -1.0}, {1.0, -1.0}, {1.0, 1.0}, {-1.0, 1.0}}) {
        const double lx = sx * hx, ly = sy * hy;
        // Pad-local corner, then into the board the way schema::pad_world places the pad.
        const Point corner = schema::pad_world(
            fp, json{{"pos", {px + lx * c - ly * s, py + lx * s + ly * c}}});
        out.poly.push_back(corner);
        lo = {std::min(lo.first, corner.first), std::min(lo.second, corner.second)};
        hi = {std::max(hi.first, corner.first), std::max(hi.second, corner.second)};
    }
    out.center = {(lo.first + hi.first) / 2.0, (lo.second + hi.second) / 2.0};
    out.half = {(hi.first - lo.first) / 2.0 + radius, (hi.second - lo.second) / 2.0 + radius};
    return true;
}

bool track_shape(const json& t, Shape& out) {
    if (t.value("kind", std::string("segment")) != "segment") return false;
    Point p1{0, 0}, p2{0, 0};
    if (t.contains("p1") && t["p1"].is_array()) p1 = {getf(t["p1"][0]), getf(t["p1"][1])};
    if (t.contains("p2") && t["p2"].is_array()) p2 = {getf(t["p2"][0]), getf(t["p2"][1])};
    double width = getf(t.contains("width") ? t["width"] : json(0.0));
    out.kind = "seg";
    out.net = t.contains("net") ? t["net"] : json(nullptr);
    out.layers.clear();
    if (t.contains("layer") && t["layer"].is_string())
        out.layers.insert(t["layer"].get<std::string>());
    else if (t.contains("layer") && t["layer"].is_null())
        out.layers.insert(std::string());  // {None}
    out.item_id = t.value("id", std::string());
    out.p1 = p1;
    out.p2 = p2;
    out.margin = width / 2.0;
    out.loc = {(p1.first + p2.first) / 2.0, (p1.second + p2.second) / 2.0};
    return true;
}

// `count` chords of the arc `proto` stands for, from angle a0 to a1, each grown by the
// sagitta so the arc's copper stays inside them.
void arc_pieces(const Shape& proto, double a0, double a1, int count, std::vector<Shape>& out) {
    const Point& center = proto.arc_center;
    const double radius = proto.arc_radius;
    const double step = (a1 - a0) / count;
    const double margin = proto.arc_half_width + radius * (1.0 - std::cos(std::abs(step) / 2.0));
    Point previous{center.first + radius * std::cos(a0), center.second + radius * std::sin(a0)};
    for (int i = 1; i <= count; ++i) {
        const double angle = a0 + step * i;
        Point current{center.first + radius * std::cos(angle),
                      center.second + radius * std::sin(angle)};
        Shape shape = proto;
        shape.p1 = previous;
        shape.p2 = current;
        shape.margin = margin;
        shape.arc_from = angle - step;
        shape.arc_to = angle;
        shape.loc = {(previous.first + current.first) / 2.0,
                     (previous.second + current.second) / 2.0};
        out.push_back(std::move(shape));
        previous = current;
    }
}

// An arc piece cut 64 times finer (its sagitta 4096 times smaller); any other shape as it is.
std::vector<Shape> finer(const Shape& shape) {
    std::vector<Shape> out;
    if (shape.arc_radius > 0.0) arc_pieces(shape, shape.arc_from, shape.arc_to, 64, out);
    else out.push_back(shape);
    return out;
}

void emit_track_shapes(const json& t, std::vector<Shape>& out) {
    const std::string kind = t.value("kind", std::string("segment"));
    if (kind == "segment") {
        Shape shape;
        if (track_shape(t, shape)) out.push_back(std::move(shape));
        return;
    }
    if (kind != "arc") return;

    Point center{0, 0};
    Point p1{0, 0};
    if (t.contains("center") && t["center"].is_array())
        center = {getf(t["center"][0]), getf(t["center"][1])};
    if (t.contains("p1") && t["p1"].is_array())
        p1 = {getf(t["p1"][0]), getf(t["p1"][1])};
    double radius = dist(center, p1);
    if (radius <= kEps && t.contains("radius")) radius = std::abs(getf(t["radius"]));
    const double a0 = getf(t.contains("a0") ? t["a0"] : json(0.0)) * kPi / 180.0;
    const double a1 = getf(t.contains("a1") ? t["a1"] : json(0.0)) * kPi / 180.0;
    Shape proto;
    proto.kind = "seg";
    proto.net = t.contains("net") ? t["net"] : json(nullptr);
    if (t.contains("layer") && t["layer"].is_string())
        proto.layers.insert(t["layer"].get<std::string>());
    else if (t.contains("layer") && t["layer"].is_null())
        proto.layers.insert(std::string());
    proto.item_id = t.value("id", std::string());
    proto.arc_center = center;
    proto.arc_radius = radius;
    proto.arc_half_width = getf(t.contains("width") ? t["width"] : json(0.0)) / 2.0;
    arc_pieces(proto, a0, a1, arc_segment_count(a0, a1), out);
}

void via_shape(const json& v, int n_cu, Shape& out) {
    Point at{0, 0};
    if (v.contains("at") && v["at"].is_array()) at = {getf(v["at"][0]), getf(v["at"][1])};
    double radius = getf(v.contains("diameter") ? v["diameter"] : json(0.0)) / 2.0;
    out.kind = "circle";
    out.net = v.contains("net") ? v["net"] : json(nullptr);
    out.layers = schema::via_copper_layers(v, n_cu);
    out.item_id = v.value("id", std::string());
    out.center = at;
    out.margin = radius;
    out.loc = at;
}

}  // namespace

std::vector<Shape> copper_shapes(const json& board) {
    int n_cu = n_cu_of(board);
    std::vector<Shape> shapes;
    if (board.contains("footprints") && board["footprints"].is_array()) {
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            for (const auto& pad : fp["pads"]) {
                Shape s;
                if (pad_shape(fp, pad, n_cu, s)) shapes.push_back(std::move(s));
            }
        }
    }
    if (board.contains("tracks") && board["tracks"].is_array()) {
        for (const auto& t : board["tracks"]) emit_track_shapes(t, shapes);
    }
    if (board.contains("vias") && board["vias"].is_array()) {
        for (const auto& v : board["vias"]) {
            Shape s;
            via_shape(v, n_cu, s);
            shapes.push_back(std::move(s));
        }
    }
    std::stable_sort(shapes.begin(), shapes.end(),
                     [](const Shape& a, const Shape& b) { return a.item_id < b.item_id; });
    return shapes;
}

double point_shape_distance(const Shape& shape, const Point& point) {
    double d = 0.0;
    if (shape.kind == "circle") d = dist(point, shape.center);
    else if (shape.kind == "seg") d = point_seg_dist(point, shape.p1, shape.p2);
    else d = point_ring_dist(point, shape.poly);
    return std::max(d - shape.margin, 0.0);
}

namespace {

// A retained KiCad node's first child list with this tag.
const json* raw_child(const json& node, const char* name) {
    if (!node.is_array()) return nullptr;
    for (const json& part : node)
        if (part.is_array() && !part.empty() && part[0].is_string() &&
            part[0].get_ref<const std::string&>() == name)
            return &part;
    return nullptr;
}

void read_rule_area(const json& node, const std::string& footprint,
                    const std::vector<std::string>& copper, std::vector<Keepout>& out) {
    const json* rules = raw_child(node, "keepout");
    if (!rules) return;
    Keepout area;
    area.footprint = footprint;
    if (const json* uuid = raw_child(node, "uuid"); uuid && uuid->size() > 1 && (*uuid)[1].is_string())
        area.uuid = (*uuid)[1].get<std::string>();
    for (const std::string& layer : kicad::zone_layers(node, copper))
        if (std::find(copper.begin(), copper.end(), layer) != copper.end()) area.layers.insert(layer);
    const auto forbidden = [&](const char* name) {
        const json* rule = raw_child(*rules, name);
        return rule && rule->size() > 1 && (*rule)[1].is_string() &&
               (*rule)[1].get_ref<const std::string&>() == "not_allowed";
    };
    area.tracks = forbidden("tracks");
    area.vias = forbidden("vias");
    area.pads = forbidden("pads");
    area.pour = forbidden("copperpour");
    area.footprints = forbidden("footprints");
    if (area.layers.empty()) return;
    // KiCad writes +y-down; the document is +y-up. An arc in the outline keeps its three
    // points, which is close enough for a keepout drawn around a part.
    const auto xy = [](const json& p) -> Point {
        return {getf(p.size() > 1 ? p[1] : json()), -getf(p.size() > 2 ? p[2] : json())};
    };
    for (const json& part : node) {
        if (!part.is_array() || part.empty() || part[0] != "polygon") continue;
        const json* pts = raw_child(part, "pts");
        if (!pts) continue;
        Keepout outline = area;
        for (const json& p : *pts) {
            if (!p.is_array() || p.empty() || !p[0].is_string()) continue;
            if (p[0] == "xy") {
                outline.polygon.push_back(xy(p));
            } else if (p[0] == "arc") {
                for (const char* key : {"start", "mid", "end"})
                    if (const json* q = raw_child(p, key)) outline.polygon.push_back(xy(*q));
            }
        }
        if (outline.polygon.size() >= 3) out.push_back(std::move(outline));
    }
}

}  // namespace

std::vector<Keepout> keepout_areas(const json& board) {
    std::vector<Keepout> out;
    const std::vector<std::string> copper = schema::copper_layer_ids(n_cu_of(board));
    const auto scan = [&](const json& nodes, const std::string& footprint) {
        if (!nodes.is_array()) return;
        for (const json& node : nodes)
            if (node.is_array() && !node.empty() && node[0] == "zone")
                read_rule_area(node, footprint, copper, out);
    };
    if (board.contains("kicad") && board["kicad"].is_object() && board["kicad"].contains("extra"))
        scan(board["kicad"]["extra"], std::string());
    if (board.contains("footprints") && board["footprints"].is_array())
        for (const json& fp : board["footprints"])
            if (fp.is_object() && fp.contains("kicad_extra"))
                scan(fp["kicad_extra"], fp.value("id", std::string()));
    return out;
}

bool point_in_keepout(const Point& point, const Keepout& area) {
    return point_in_ring(point, area.polygon);
}

double point_keepout_distance(const Point& point, const Keepout& area) {
    return point_ring_dist(point, area.polygon);
}

std::vector<std::pair<Point, Point>> outline_segments(const json& board) {
    std::vector<std::pair<Point, Point>> segs;
    if (!board.contains("outline") || !board["outline"].is_object()) return segs;
    const json& outline = board["outline"];
    if (!outline.contains("shapes") || !outline["shapes"].is_array()) return segs;
    for (const auto& shp : outline["shapes"]) {
        std::string typ = shp.value("type", std::string());
        if (typ == "line") {
            Point p1{0, 0}, p2{0, 0};
            if (shp.contains("p1") && shp["p1"].is_array()) p1 = {getf(shp["p1"][0]), getf(shp["p1"][1])};
            if (shp.contains("p2") && shp["p2"].is_array()) p2 = {getf(shp["p2"][0]), getf(shp["p2"][1])};
            segs.push_back({p1, p2});
        } else if (typ == "rect") {
            if (!shp.contains("p1") || !shp.contains("p2")) continue;
            const double x0 = getf(shp["p1"][0]), y0 = getf(shp["p1"][1]);
            const double x1 = getf(shp["p2"][0]), y1 = getf(shp["p2"][1]);
            const Point corners[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
            for (int i = 0; i < 4; ++i) segs.push_back({corners[i], corners[(i + 1) % 4]});
        } else if (typ == "arc") {
            double cx = 0, cy = 0;
            if (shp.contains("center") && shp["center"].is_array()) {
                cx = getf(shp["center"][0]);
                cy = getf(shp["center"][1]);
            }
            double r = getf(shp.contains("radius") ? shp["radius"] : json(0.0));
            double a0 = getf(shp.contains("a0") ? shp["a0"] : json(0.0)) * kPi / 180.0;
            double a1 = getf(shp.contains("a1") ? shp["a1"] : json(0.0)) * kPi / 180.0;
            int n = arc_segment_count(a0, a1);
            bool have_prev = false;
            Point prev{0, 0};
            for (int i = 0; i <= n; ++i) {
                double a = a0 + (a1 - a0) * i / n;
                Point pt{cx + r * std::cos(a), cy + r * std::sin(a)};
                if (have_prev) segs.push_back({prev, pt});
                prev = pt;
                have_prev = true;
            }
        } else if (typ == "circle") {
            double cx = 0, cy = 0;
            if (shp.contains("center") && shp["center"].is_array()) {
                cx = getf(shp["center"][0]);
                cy = getf(shp["center"][1]);
            }
            double r = getf(shp.contains("radius") ? shp["radius"] : json(0.0));
            int n = 48;
            bool have_prev = false;
            Point prev{0, 0};
            for (int i = 0; i <= n; ++i) {
                double a = 2 * kPi * i / n;
                Point pt{cx + r * std::cos(a), cy + r * std::sin(a)};
                if (have_prev) segs.push_back({prev, pt});
                prev = pt;
                have_prev = true;
            }
        }
    }
    return segs;
}

bool same_net(const json& a, const json& b) {
    if (a.is_null() || b.is_null()) return false;
    if (a.is_string() && a.get_ref<const std::string&>().empty()) return false;
    if (b.is_string() && b.get_ref<const std::string&>().empty()) return false;
    return a == b;
}

namespace {

// Net-class rules for one DRC invocation. drc.py::_net_class_of rescans
// board["nets"] on every query, and the clearance, zone, track-width and via
// checks query it per copper item (per item PAIR for clearance), so the scan was
// an extra O(nets) factor on those rules. Index the nets array once instead.
// Keeps a pointer into `board`, so it must not outlive the board it was built from.
class NetRules {
  public:
    explicit NetRules(const json& board) {
        if (board.contains("rules") && board["rules"].is_object())
            global_clearance_ = std::max(getf(board["rules"].contains("clearance")
                                                  ? board["rules"]["clearance"]
                                                  : json(0.0)),
                                         0.0);
        if (board.contains("net_classes") && board["net_classes"].is_object())
            net_classes_ = &board["net_classes"];
        if (!board.contains("nets") || !board["nets"].is_array()) return;
        for (const auto& n : board["nets"]) {
            if (!n.is_object() || !n.contains("name")) continue;
            json cls = n.contains("class") ? n["class"] : json(nullptr);
            const json& name = n["name"];
            // First entry for a name wins, exactly as the linear scan did. A
            // non-string name can only ever match a non-string query, so those
            // stay in a side list rather than forcing a json-keyed map.
            if (name.is_string())
                by_name_.emplace(name.get_ref<const std::string&>(), std::move(cls));
            else
                by_other_name_.emplace_back(name, std::move(cls));
        }
    }

    // net-class of a net name (drc.py::_net_class_of) -> the class string, or null.
    const json& class_of(const json& net) const {
        static const json kNoClass;  // null
        if (net.is_string()) {
            const auto it = by_name_.find(net.get_ref<const std::string&>());
            return it == by_name_.end() ? kNoClass : it->second;
        }
        for (const auto& [name, cls] : by_other_name_)
            if (name == net) return cls;
        return kNoClass;
    }

    // Two nets keep the larger of their classes' clearances, as KiCad does. The board's
    // clearance (KiCad's minimum clearance constraint) is a floor under every class.
    double clearance_between(const Shape& a, const Shape& b) const {
        const json& ca = class_of(a.net);
        const json& cb = class_of(b.net);
        return ca == cb ? clearance_of(ca) : std::max(clearance_of(ca), clearance_of(cb));
    }

    // No two nets need more clearance than this.
    double max_clearance() const {
        double most = global_clearance_;
        if (net_classes_)
            for (const auto& [name, nc] : net_classes_->items()) most = std::max(most, clearance_of(name));
        return most;
    }

  private:
    double clearance_of(const json& cls) const {
        if (!cls.is_string()) return global_clearance_;
        const json* nc = net_class(cls.get_ref<const std::string&>());
        if (!nc || !nc->contains("clearance")) return global_clearance_;
        return std::max(getf((*nc)["clearance"]), global_clearance_);
    }

    const json* net_class(const std::string& name) const {
        if (!net_classes_) return nullptr;
        const auto it = net_classes_->find(name);
        if (it == net_classes_->end() || !it->is_object()) return nullptr;
        return &*it;
    }

    std::map<std::string, json> by_name_;
    std::vector<std::pair<json, json>> by_other_name_;
    const json* net_classes_ = nullptr;
    double global_clearance_ = 0.0;
};

}  // namespace

double shape_gap(const Shape& a, const Shape& b) { return edge_distance(a, b); }

double net_clearance(const json& board, const json& net_a, const json& net_b) {
    const NetRules rules(board);
    Shape a, b;
    a.net = net_a;
    b.net = net_b;
    return rules.clearance_between(a, b);
}

std::vector<PolygonEdge> effective_polygon_edges(const std::vector<Point>& points) {
    std::map<PolygonEdge, size_t> counts;
    for (size_t i = 0; i < points.size(); ++i) {
        Point a = points[i];
        Point b = points[(i + 1) % points.size()];
        if (b < a) std::swap(a, b);
        ++counts[{a, b}];
    }
    std::vector<PolygonEdge> edges;
    edges.reserve(counts.size());
    for (const auto& [edge, count] : counts)
        if (count % 2 == 1) edges.push_back(edge);
    return edges;
}

namespace {

struct FilledZonePolygon {
    std::string zone_id;
    size_t polygon_index = 0;
    json net;
    std::string layer;
    std::vector<Point> points;
    std::vector<PolygonEdge> edges;
    Point lo{0, 0}, hi{0, 0};  // bounding box
    Point loc{0, 0};
    double clearance = 0.0;
    // The edges and points again, by the horizontal bands they cross: a pour has thousands,
    // and most questions are about one small spot.
    std::vector<std::vector<PolygonEdge>> bands;
    std::vector<std::vector<Point>> band_points;

    size_t band(double y) const {
        const double at = (y - lo.second) / (hi.second - lo.second) * static_cast<double>(bands.size());
        return at > 0.0 ? std::min(static_cast<size_t>(std::min(at, 1e6)), bands.size() - 1) : 0;
    }
};

// Whether two boxes come within `reach` of each other on both axes.
bool boxes_near(const Point& alo, const Point& ahi, const Point& blo, const Point& bhi,
                double reach) {
    return alo.first - bhi.first <= reach && blo.first - ahi.first <= reach &&
           alo.second - bhi.second <= reach && blo.second - ahi.second <= reach;
}

Point edge_lo(const PolygonEdge& e) {
    return {std::min(e.first.first, e.second.first), std::min(e.first.second, e.second.second)};
}
Point edge_hi(const PolygonEdge& e) {
    return {std::max(e.first.first, e.second.first), std::max(e.first.second, e.second.second)};
}

// Fills in what follows from the points: the edges, the box and the bands.
void index_polygon(FilledZonePolygon& polygon) {
    polygon.edges = effective_polygon_edges(polygon.points);
    polygon.lo = polygon.hi = polygon.points.front();
    for (const Point& point : polygon.points) {
        polygon.lo = {std::min(polygon.lo.first, point.first), std::min(polygon.lo.second, point.second)};
        polygon.hi = {std::max(polygon.hi.first, point.first), std::max(polygon.hi.second, point.second)};
    }
    polygon.bands.resize(std::clamp<size_t>(polygon.edges.size() / 8, 1, 256));
    for (const PolygonEdge& edge : polygon.edges) {
        const size_t last = polygon.band(edge_hi(edge).second + 2.0 * kEps);
        for (size_t i = polygon.band(edge_lo(edge).second - 2.0 * kEps); i <= last; ++i)
            polygon.bands[i].push_back(edge);
    }
    polygon.band_points.resize(polygon.bands.size());
    for (const Point& point : polygon.points)
        polygon.band_points[polygon.band(point.second)].push_back(point);
}

std::vector<FilledZonePolygon> filled_zone_polygons(const json& board) {
    std::vector<FilledZonePolygon> polygons;
    if (!board.contains("zones") || !board["zones"].is_array()) return polygons;
    for (const auto& zone : board["zones"]) {
        if (!zone.contains("filled_polys") || !zone["filled_polys"].is_array()) continue;
        size_t polygon_index = 0;
        for (const auto& encoded : zone["filled_polys"]) {
            if (!encoded.is_array()) {
                ++polygon_index;
                continue;
            }
            FilledZonePolygon polygon;
            polygon.zone_id = zone.value("id", std::string());
            polygon.polygon_index = polygon_index++;
            polygon.net = zone.contains("net") ? zone["net"] : json(nullptr);
            polygon.layer = zone.value("layer", std::string());
            polygon.clearance =
                std::max(getf(zone.contains("clearance") ? zone["clearance"] : json(0.0)), 0.0);
            for (const auto& encoded_point : encoded) {
                if (!encoded_point.is_array() || encoded_point.size() < 2 ||
                    !encoded_point[0].is_number() || !encoded_point[1].is_number())
                    continue;
                Point point{encoded_point[0].get<double>(), encoded_point[1].get<double>()};
                polygon.points.push_back(point);
                polygon.loc.first += point.first;
                polygon.loc.second += point.second;
            }
            if (polygon.points.size() < 3) continue;
            index_polygon(polygon);
            polygon.loc.first /= polygon.points.size();
            polygon.loc.second /= polygon.points.size();
            polygons.push_back(std::move(polygon));
        }
    }
    return polygons;
}

bool point_in_polygon(const Point& point, const FilledZonePolygon& polygon) {
    if (!boxes_near(point, point, polygon.lo, polygon.hi, kEps)) return false;
    const std::vector<PolygonEdge>& edges = polygon.bands[polygon.band(point.second)];
    for (const PolygonEdge& edge : edges)
        if (boxes_near(point, point, edge_lo(edge), edge_hi(edge), kEps) &&
            point_seg_dist(point, edge.first, edge.second) <= kEps)
            return true;

    bool inside = false;
    for (const auto& [a, b] : edges) {
        const bool crosses = (a.second > point.second) != (b.second > point.second);
        if (crosses) {
            const double x =
                (b.first - a.first) * (point.second - a.second) / (b.second - a.second) +
                a.first;
            if (point.first < x) inside = !inside;
        }
    }
    return inside;
}

bool point_in_shape(const Point& point, const Shape& shape) {
    if (shape.kind == "circle")
        return dist(point, shape.center) <= shape.margin + kEps;
    if (shape.kind == "seg")
        return point_seg_dist(point, shape.p1, shape.p2) <= shape.margin + kEps;
    return point_ring_dist(point, shape.poly) <= shape.margin + kEps;
}

// Exact up to `reach`; anything farther apart may come back as infinity.
double polygon_shape_distance(const FilledZonePolygon& polygon, const Shape& shape, double reach) {
    double best = std::numeric_limits<double>::infinity();
    Point lo, hi;
    if (shape.kind == "seg") {
        lo = edge_lo({shape.p1, shape.p2});
        hi = edge_hi({shape.p1, shape.p2});
    } else {
        lo = hi = shape.center;
    }
    const bool poly = shape.kind == "poly";
    const double hx = poly ? shape.half.first : shape.margin;
    const double hy = poly ? shape.half.second : shape.margin;
    lo = {lo.first - hx, lo.second - hy};
    hi = {hi.first + hx, hi.second + hy};
    reach = std::max(reach, 0.0) + kEps;
    if (!boxes_near(lo, hi, polygon.lo, polygon.hi, reach)) return best;
    const size_t first_band = polygon.band(lo.second - reach);
    const size_t last_band = polygon.band(hi.second + reach);
    for (size_t band = first_band; band <= last_band; ++band)
        for (const PolygonEdge& edge : polygon.bands[band]) {
            if (!boxes_near(lo, hi, edge_lo(edge), edge_hi(edge), reach)) continue;
            const Point& a = edge.first;
            const Point& b = edge.second;
            double d = 0.0;
            if (shape.kind == "seg")
                d = seg_seg_dist(a, b, shape.p1, shape.p2) - shape.margin;
            else if (shape.kind == "circle")
                d = point_seg_dist(shape.center, a, b) - shape.margin;
            else
                d = seg_ring_dist(a, b, shape.poly) - shape.margin;
            best = std::min(best, d);
        }
    if (best < 0.0) return best;

    bool interior_overlap = false;
    for (size_t band = first_band; band <= last_band && !interior_overlap; ++band)
        for (const Point& point : polygon.band_points[band])
            if (boxes_near(point, point, lo, hi, reach) && point_in_shape(point, shape)) {
                interior_overlap = true;
                break;
            }
    if (shape.kind == "circle") {
        interior_overlap = interior_overlap || point_in_polygon(shape.center, polygon);
    } else if (shape.kind == "seg") {
        interior_overlap = interior_overlap || point_in_polygon(shape.p1, polygon) ||
                           point_in_polygon(shape.p2, polygon);
    } else {
        for (const Point& corner : shape.poly)
            interior_overlap = interior_overlap || point_in_polygon(corner, polygon);
    }
    return interior_overlap ? -2.0 * kEps : best;
}

// Exact up to `reach`; anything farther apart may come back as infinity.
double polygon_polygon_distance(const FilledZonePolygon& a, const FilledZonePolygon& b,
                                double reach) {
    double best = std::numeric_limits<double>::infinity();
    reach = std::max(reach, 0.0) + kEps;
    if (!boxes_near(a.lo, a.hi, b.lo, b.hi, reach)) return best;
    if (point_in_polygon(a.points.front(), b) || point_in_polygon(b.points.front(), a))
        return -2.0 * kEps;

    // Sweep both edge lists along X, so a pour with thousands of edges only meets its neighbours.
    struct Span {
        Point lo, hi;
        const PolygonEdge* edge;
        bool from_a;
    };
    std::vector<Span> spans;
    for (const auto& [own, other, from_a] :
         {std::tuple{&a, &b, true}, std::tuple{&b, &a, false}})
        for (const PolygonEdge& edge : own->edges) {
            const Point lo = edge_lo(edge), hi = edge_hi(edge);
            if (boxes_near(lo, hi, other->lo, other->hi, reach))
                spans.push_back({lo, hi, &edge, from_a});
        }
    std::sort(spans.begin(), spans.end(),
              [](const Span& x, const Span& y) { return x.lo.first < y.lo.first; });
    std::vector<const Span*> open[2];
    for (const Span& span : spans) {
        auto& others = open[span.from_a ? 1 : 0];
        for (size_t i = 0; i < others.size();) {
            const Span& other = *others[i];
            if (span.lo.first - other.hi.first > reach) {  // passed for good
                others[i] = others.back();
                others.pop_back();
                continue;
            }
            ++i;
            if (!boxes_near(span.lo, span.hi, other.lo, other.hi, reach)) continue;
            const double d = seg_seg_dist(span.edge->first, span.edge->second,
                                          other.edge->first, other.edge->second);
            if (d <= kEps) return -2.0 * kEps;
            best = std::min(best, d);
        }
        open[span.from_a ? 0 : 1].push_back(&span);
    }
    return best;
}

// Whether two polygons share area, not only a boundary: KiCad fills a pour right up to a
// keepout's edge, and that must not count. Tolerance 1 um.
bool polygons_overlap(const FilledZonePolygon& a, const FilledZonePolygon& b) {
    constexpr double kTol = 1e-3;
    if (!boxes_near(a.lo, a.hi, b.lo, b.hi, 0.0)) return false;
    const auto deep_inside = [&](const Point& point, const FilledZonePolygon& polygon) {
        if (!point_in_polygon(point, polygon)) return false;
        for (const PolygonEdge& edge : polygon.edges)
            if (point_seg_dist(point, edge.first, edge.second) <= kTol) return false;
        return true;
    };
    for (const Point& point : a.points)
        if (deep_inside(point, b)) return true;
    for (const Point& point : b.points)
        if (deep_inside(point, a)) return true;
    // Edges that cross each other properly.
    for (const PolygonEdge& e : a.edges) {
        if (!boxes_near(edge_lo(e), edge_hi(e), b.lo, b.hi, 0.0)) continue;
        for (const PolygonEdge& f : b.edges) {
            if (!boxes_near(edge_lo(e), edge_hi(e), edge_lo(f), edge_hi(f), 0.0)) continue;
            const double scale_e = dist(e.first, e.second) * kTol;
            const double scale_f = dist(f.first, f.second) * kTol;
            const double o1 = orient(e.first, e.second, f.first);
            const double o2 = orient(e.first, e.second, f.second);
            const double o3 = orient(f.first, f.second, e.first);
            const double o4 = orient(f.first, f.second, e.second);
            if (((o1 > scale_e && o2 < -scale_e) || (o1 < -scale_e && o2 > scale_e)) &&
                ((o3 > scale_f && o4 < -scale_f) || (o3 < -scale_f && o4 > scale_f)))
                return true;
        }
    }
    return false;
}

Shape zone_metadata_shape(const FilledZonePolygon& polygon) {
    Shape shape;
    shape.net = polygon.net;
    shape.layers.insert(polygon.layer);
    shape.item_id = polygon.zone_id;
    shape.loc = polygon.loc;
    return shape;
}

// Drilled holes (drc.py::_drilled_holes): {id, at, drill}. Sorted by id.
// A drilled hole as the segment its drill bit runs along (a point for a round hole) and the
// bit's radius.
struct Hole {
    std::string id;
    Point p1, p2;
    double radius;
    std::string footprint;  // owning footprint of a pad's hole
};

std::vector<Hole> drilled_holes(const json& board) {
    std::vector<Hole> holes;
    if (board.contains("vias") && board["vias"].is_array()) {
        for (const auto& v : board["vias"]) {
            double d = getf(v.contains("drill") ? v["drill"] : json(0.0));
            if (d > 0) {
                Point at{0, 0};
                if (v.contains("at") && v["at"].is_array()) at = {getf(v["at"][0]), getf(v["at"][1])};
                holes.push_back({v.value("id", std::string()), at, at, d / 2.0, {}});
            }
        }
    }
    if (board.contains("footprints") && board["footprints"].is_array()) {
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            for (const auto& pad : fp["pads"]) {
                const Point drill = pad_drill(pad);
                if (drill.first <= 0.0 || !pad.contains("pos") || !pad["pos"].is_array() ||
                    pad["pos"].size() < 2)
                    continue;
                // A slot's ends, in the pad's frame and then on the board as pad_shape does.
                const double run = std::abs(drill.first - drill.second) / 2.0;
                const double turn = pad.value("angle", 0.0) * kPi / 180.0 +
                                    (drill.second > drill.first ? kPi / 2.0 : 0.0);
                const double px = getf(pad["pos"][0]), py = getf(pad["pos"][1]);
                const auto end = [&](double sign) {
                    return schema::pad_world(
                        fp, json{{"pos",
                                  {px + sign * run * std::cos(turn),
                                   py + sign * run * std::sin(turn)}}});
                };
                holes.push_back({pad.value("id", std::string()), end(-1.0), end(1.0),
                                 std::min(drill.first, drill.second) / 2.0,
                                 fp.value("id", std::string())});
            }
        }
    }
    std::stable_sort(holes.begin(), holes.end(),
                     [](const Hole& a, const Hole& b) { return a.id < b.id; });
    return holes;
}

double shape_edge_dist(const Shape& s, const std::pair<Point, Point>& edge) {
    const Point& a = edge.first;
    const Point& b = edge.second;
    if (s.kind == "seg") return std::max(seg_seg_dist(s.p1, s.p2, a, b) - s.margin, 0.0);
    if (s.kind == "circle") return std::max(point_seg_dist(s.center, a, b) - s.margin, 0.0);
    return std::max(seg_ring_dist(a, b, s.poly) - s.margin, 0.0);
}

// Bounding box of a shape's copper.
std::pair<Point, Point> shape_bounds(const Shape& s) {
    if (s.kind == "seg")
        return {{std::min(s.p1.first, s.p2.first) - s.margin, std::min(s.p1.second, s.p2.second) - s.margin},
                {std::max(s.p1.first, s.p2.first) + s.margin, std::max(s.p1.second, s.p2.second) + s.margin}};
    const double hx = s.kind == "poly" ? s.half.first : s.margin;
    const double hy = s.kind == "poly" ? s.half.second : s.margin;
    return {{s.center.first - hx, s.center.second - hy}, {s.center.first + hx, s.center.second + hy}};
}

json make_violation(const std::string& rule, const std::string& severity,
                    const std::vector<std::tuple<double, double, std::string>>& locs,
                    std::vector<std::string> items, const std::string& message) {
    json jlocs = json::array();
    for (const auto& [x, y, layer] : locs) jlocs.push_back(json::array({x, y, layer}));
    std::sort(items.begin(), items.end());
    return json{{"rule", rule}, {"severity", severity}, {"locs", jlocs},
                {"items", items}, {"message", message}};
}

}  // namespace

std::string zone_short(const json& board) {
    const auto polygons = filled_zone_polygons(board);
    for (size_t i = 0; i < polygons.size(); ++i) {
        const auto& a = polygons[i];
        for (size_t j = i + 1; j < polygons.size(); ++j) {
            const auto& b = polygons[j];
            if (a.layer != b.layer || same_net(a.net, b.net) || a.zone_id == b.zone_id) continue;
            if (polygon_polygon_distance(a, b, kTouch) <= kTouch)
                return "Copper zones " + a.zone_id + " and " + b.zone_id + " on " + a.layer +
                       " touch on different nets. Refill zones and check the board before export.";
        }
    }
    return {};
}

json ratsnest(const json& board) {
    json out = json::array();

    // _net_terminals: per-net pads + vias with world position + id (skip empty nets).
    int n_cu = n_cu_of(board);
    struct Terminal {
        std::string id;
        Point at;
        std::set<std::string> layers;
        Shape shape;  // its copper; an empty kind means it has no size to land on
    };
    std::map<std::string, std::vector<Terminal>> terminals;  // sorted by net name
    auto net_ok = [](const json& net) {
        return net.is_string() && !net.get<std::string>().empty();
    };
    if (board.contains("footprints") && board["footprints"].is_array()) {
        size_t fp_index = 0;
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) {
                ++fp_index;
                continue;
            }
            std::string fp_key = fp.value("id", std::string());
            if (fp_key.empty()) fp_key = fp.value("ref", std::string());
            if (fp_key.empty()) fp_key = "fp" + std::to_string(fp_index);
            size_t pad_index = 0;
            for (const auto& pad : fp["pads"]) {
                json net = pad.contains("net") ? pad["net"] : json(nullptr);
                if (net_ok(net)) {
                    auto [wx, wy] = schema::pad_world(fp, pad);
                    std::string pad_key = pad.value("id", std::string());
                    if (pad_key.empty()) pad_key = "pad" + std::to_string(pad_index);
                    Shape shape;
                    if (!pad_shape(fp, pad, n_cu, shape)) shape.kind.clear();
                    terminals[net.get<std::string>()].push_back({"pad:" + fp_key + ":" + pad_key,
                                                                 {wx, wy},
                                                                 pad_layers(pad, n_cu),
                                                                 std::move(shape)});
                }
                ++pad_index;
            }
            ++fp_index;
        }
    }
    if (board.contains("vias") && board["vias"].is_array()) {
        size_t via_index = 0;
        for (const auto& v : board["vias"]) {
            json net = v.contains("net") ? v["net"] : json(nullptr);
            if (net_ok(net)) {
                Point at{0, 0};
                if (v.contains("at") && v["at"].is_array())
                    at = {getf(v["at"][0]), getf(v["at"][1])};
                std::string via_key = v.value("id", std::string());
                if (via_key.empty()) via_key = "via" + std::to_string(via_index);
                Shape shape;
                via_shape(v, n_cu, shape);
                terminals[net.get<std::string>()].push_back(
                    {"via:" + via_key, at, schema::via_copper_layers(v, n_cu), std::move(shape)});
            }
            ++via_index;
        }
    }
    for (auto& [net, terms] : terminals)
        std::stable_sort(terms.begin(), terms.end(),
                         [](const Terminal& a, const Terminal& b) { return a.id < b.id; });

    // Tracks grouped by net. An arc is electrically continuous between its declared
    // endpoints; its tessellation is needed for geometry, not for endpoint connectivity.
    struct TrackEdge { Point p1, p2; std::string layer; double half_width; bool straight; };
    std::map<std::string, std::vector<TrackEdge>> tracks_by_net;
    if (board.contains("tracks") && board["tracks"].is_array()) {
        for (const auto& t : board["tracks"]) {
            const std::string kind = t.value("kind", std::string("segment"));
            if (kind != "segment" && kind != "arc") continue;
            json net = t.contains("net") ? t["net"] : json(nullptr);
            if (!net_ok(net)) continue;
            Point p1{0, 0}, p2{0, 0};
            if (t.contains("p1") && t["p1"].is_array())
                p1 = {getf(t["p1"][0]), getf(t["p1"][1])};
            if (t.contains("p2") && t["p2"].is_array())
                p2 = {getf(t["p2"][0]), getf(t["p2"][1])};
            tracks_by_net[net.get<std::string>()].push_back(
                {p1, p2, t.value("layer", std::string("F.Cu")),
                 getf(t.contains("width") ? t["width"] : json(0.0)) / 2.0, kind == "segment"});
        }
    }

    // Filled pours grouped by net: a pour joins everything of its net that it touches.
    std::map<std::string, std::vector<FilledZonePolygon>> pours_by_net;
    for (auto& polygon : filled_zone_polygons(board))
        if (net_ok(polygon.net))
            pours_by_net[polygon.net.get<std::string>()].push_back(std::move(polygon));

    // Union-find over named nodes ("T:id", "P:x,y" and "Z:n"), numbered as they come up.
    struct UF {
        std::map<std::string, size_t> numbers;
        std::vector<size_t> p;
        size_t node(const std::string& k) {
            const auto [it, fresh] = numbers.emplace(k, p.size());
            if (fresh) p.push_back(it->second);
            return it->second;
        }
        size_t find(size_t k) {
            while (p[k] != k) k = p[k] = p[p[k]];
            return k;
        }
        void uni(size_t a, size_t b) { p[find(b)] = find(a); }
    };

    // endpoint key: round to 1e6 grid (matches Python _ep_key).
    auto ep_key = [](const Point& q, const std::string& layer) {
        double x = std::round(q.first * 1e6) / 1e6 + 0.0;
        double y = std::round(q.second * 1e6) / 1e6 + 0.0;
        char buf[128];
        std::snprintf(buf, sizeof(buf), "P:%.17g,%.17g", x, y);
        return std::string(buf) + "@" + layer;
    };

    for (auto& [net, terms] : terminals) {
        if (terms.size() < 2) continue;
        UF uf;
        std::vector<size_t> term_node;
        term_node.reserve(terms.size());
        for (const auto& r : terms) term_node.push_back(uf.node("T:" + r.id));
        const auto found = tracks_by_net.find(net);
        const std::vector<TrackEdge> empty;
        const auto& segs = found == tracks_by_net.end() ? empty : found->second;
        std::vector<std::array<size_t, 2>> seg_node;  // of its two ends
        seg_node.reserve(segs.size());
        for (const auto& seg : segs) {
            seg_node.push_back({uf.node(ep_key(seg.p1, seg.layer)), uf.node(ep_key(seg.p2, seg.layer))});
            uf.uni(seg_node.back()[0], seg_node.back()[1]);
        }
        // A track end anywhere on a pad or via's copper is connected to it, not only one
        // that lands on the exact centre.
        std::vector<std::pair<Point, Point>> boxes;
        boxes.reserve(terms.size());
        for (size_t i = 0; i < terms.size(); ++i) {
            const Terminal& r = terms[i];
            const auto& [lo, hi] = boxes.emplace_back(shape_bounds(r.shape));
            for (size_t k = 0; k < segs.size(); ++k)
                for (const Point& end : {segs[k].p1, segs[k].p2})
                    if ((dist(r.at, end) <= kTouch ||
                         (!r.shape.kind.empty() && boxes_near(end, end, lo, hi, kEps) &&
                          point_in_shape(end, r.shape))) &&
                        r.layers.count(segs[k].layer))
                        uf.uni(term_node[i], seg_node[k][0]);
        }
        // A track that ends part-way along another one (a T junction) is connected to it.
        for (size_t i = 0; i < segs.size(); ++i) {
            const TrackEdge& seg = segs[i];
            for (size_t k = 0; k < segs.size(); ++k) {
                const TrackEdge& other = segs[k];
                if (i == k || !other.straight) continue;
                const double reach = other.half_width + kEps;
                if (!boxes_near(edge_lo({seg.p1, seg.p2}), edge_hi({seg.p1, seg.p2}),
                                edge_lo({other.p1, other.p2}), edge_hi({other.p1, other.p2}), reach) ||
                    seg.layer != other.layer)
                    continue;
                for (const Point& end : {seg.p1, seg.p2}) {
                    if (end.first < std::min(other.p1.first, other.p2.first) - reach ||
                        end.first > std::max(other.p1.first, other.p2.first) + reach ||
                        end.second < std::min(other.p1.second, other.p2.second) - reach ||
                        end.second > std::max(other.p1.second, other.p2.second) + reach ||
                        point_seg_dist(end, other.p1, other.p2) > reach)
                        continue;
                    uf.uni(seg_node[i][0], seg_node[k][0]);
                }
            }
        }
        const auto pours = pours_by_net.find(net);
        if (pours != pours_by_net.end()) {
            for (size_t i = 0; i < pours->second.size(); ++i) {
                const FilledZonePolygon& pour = pours->second[i];
                const size_t node = uf.node("Z:" + std::to_string(i));
                for (size_t k = 0; k < terms.size(); ++k)
                    if (uf.find(term_node[k]) != uf.find(node) && terms[k].layers.count(pour.layer) &&
                        !terms[k].shape.kind.empty() &&
                        polygon_shape_distance(pour, terms[k].shape, kTouch) <= kTouch)
                        uf.uni(term_node[k], node);
                for (size_t k = 0; k < segs.size(); ++k)
                    if (uf.find(seg_node[k][0]) != uf.find(node) && segs[k].layer == pour.layer &&
                        (point_in_polygon(segs[k].p1, pour) || point_in_polygon(segs[k].p2, pour)))
                        uf.uni(seg_node[k][0], node);
            }
        }
        for (size_t i = 0; i < terms.size(); ++i)
            for (size_t j = i + 1; j < terms.size(); ++j) {
                const Shape &a = terms[i].shape, &c = terms[j].shape;
                if (dist(terms[i].at, terms[j].at) <= kTouch ||
                    (!a.kind.empty() && !c.kind.empty() &&
                     boxes_near(boxes[i].first, boxes[i].second, boxes[j].first, boxes[j].second, 0.0) &&
                     edge_distance(a, c) < -kEps)) {
                    bool common = false;
                    for (const auto& layer : terms[i].layers)
                        if (terms[j].layers.count(layer)) { common = true; break; }
                    if (common) uf.uni(term_node[i], term_node[j]);
                }
            }

        // components of terminals keyed by UF root.
        std::map<size_t, std::vector<Terminal>> comp;
        for (size_t i = 0; i < terms.size(); ++i) comp[uf.find(term_node[i])].push_back(terms[i]);
        // reps sorted by min terminal id in each component (memoized: the sort
        // comparator used to rescan the component on every comparison).
        std::vector<size_t> reps;
        std::map<size_t, std::string> min_id;
        for (auto& [root, cterms] : comp) {
            reps.push_back(root);
            std::string m = cterms[0].id;
            for (const auto& t : cterms) m = std::min(m, t.id);
            min_id.emplace(root, std::move(m));
        }
        std::sort(reps.begin(), reps.end(), [&](size_t a, size_t b) {
            return min_id.at(a) < min_id.at(b);
        });
        if (reps.size() < 2) continue;

        // Components in rep order; a "rank" below is an index into this vector,
        // so ascending rank IS the min-terminal-id order the old in_sorted /
        // rem_sorted re-sorts produced every round.
        std::vector<const std::vector<Terminal>*> comp_terms;
        comp_terms.reserve(reps.size());
        for (const size_t root : reps) comp_terms.push_back(&comp[root]);

        // Closest terminal pair between two components; ties keep the first pair
        // in row-major order over the (id-sorted) terminal lists.
        auto closest_pair = [](const std::vector<Terminal>& a, const std::vector<Terminal>& b) {
            double best = std::numeric_limits<double>::infinity();
            const Terminal* bta = nullptr;
            const Terminal* btb = nullptr;
            for (const auto& ta : a)
                for (const auto& tb : b) {
                    const double d = dist(ta.at, tb.at);
                    if (d < best) {
                        best = d;
                        bta = &ta;
                        btb = &tb;
                    }
                }
            return std::make_tuple(best, bta, btb);
        };

        // Prim from reps[0]. Each remaining component caches its best edge to the
        // tree, so a round only measures the component just added instead of
        // re-sorting both sides and recomputing the whole cross product. The cached
        // key is (distance, from-rank) and the round's winner is the smallest
        // (distance, from-rank, to-rank) — byte-for-byte the pair the row-major
        // full recomputation picked, since it scanned from-ranks outermost and
        // replaced only on a strictly smaller distance.
        struct Candidate {
            double d = std::numeric_limits<double>::infinity();
            size_t from = 0;
            const Terminal* ta = nullptr;
            const Terminal* tb = nullptr;
        };
        std::vector<Candidate> best(reps.size());
        std::vector<size_t> remaining(reps.size() - 1);
        for (size_t i = 0; i < remaining.size(); ++i) remaining[i] = i + 1;
        size_t added = 0;  // rank of the component most recently joined to the tree
        while (!remaining.empty()) {
            for (const size_t to : remaining) {
                const auto [d, ta, tb] = closest_pair(*comp_terms[added], *comp_terms[to]);
                Candidate& cached = best[to];
                if (d < cached.d || (d == cached.d && added < cached.from))
                    cached = {d, added, ta, tb};
            }
            size_t pick = 0;
            for (size_t i = 1; i < remaining.size(); ++i) {
                const Candidate& c = best[remaining[i]];
                const Candidate& b = best[remaining[pick]];
                if (c.d < b.d || (c.d == b.d && c.from < b.from)) pick = i;
            }
            const Candidate& edge = best[remaining[pick]];
            if (edge.ta == nullptr) break;  // non-finite terminal coordinates
            out.push_back(json{{"net", net},
                               {"p1", json::array({edge.ta->at.first, edge.ta->at.second})},
                               {"p2", json::array({edge.tb->at.first, edge.tb->at.second})}});
            added = remaining[pick];
            remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(pick));
        }
    }

    // deterministic order: (net, p1, p2)
    std::sort(out.begin(), out.end(), [](const json& a, const json& b) {
        std::string na = a["net"].get<std::string>(), nb = b["net"].get<std::string>();
        if (na != nb) return na < nb;
        std::vector<double> a1{a["p1"][0].get<double>(), a["p1"][1].get<double>()};
        std::vector<double> b1{b["p1"][0].get<double>(), b["p1"][1].get<double>()};
        if (a1 != b1) return a1 < b1;
        std::vector<double> a2{a["p2"][0].get<double>(), a["p2"][1].get<double>()};
        std::vector<double> b2{b["p2"][0].get<double>(), b["p2"][1].get<double>()};
        return a2 < b2;
    });
    return out;
}

json run_drc(const json& board) { return run_drc(board, ratsnest(board)); }

json run_drc(const json& board, const json& airwires) {
    json out = json::array();
    if (!schema::is_board(board)) return out;

    const json rules = board.contains("rules") && board["rules"].is_object() ? board["rules"]
                                                                             : json::object();

    std::vector<Shape> shapes = copper_shapes(board);
    shapes.erase(std::remove_if(shapes.begin(), shapes.end(),
                                [](const Shape& shape) { return !shape.copper; }),
                 shapes.end());

    // One net-class index for the whole run; every rule below shares it.
    const NetRules net_rules(board);

    // clearance
    std::vector<std::pair<Point, Point>> bounds;
    bounds.reserve(shapes.size());
    for (const Shape& shape : shapes) bounds.push_back(shape_bounds(shape));
    // Pad ids are local to each footprint. Keep distinct contacts across
    // footprints and separate copper lands sharing a pin number.
    using ItemKey = std::pair<std::string, std::string>;
    const auto item_key = [](const Shape& s) { return ItemKey{s.pad_label, s.item_id}; };
    std::set<std::tuple<ItemKey, ItemKey, std::string>> reported_clearance_pairs;
    // Most copper on a board is far apart, so the boxes go first: comparing the net and layer
    // names of every pair took most of the check.
    const double max_clearance = net_rules.max_clearance();
    for (size_t i = 0; i < shapes.size(); ++i) {
        for (size_t k = i + 1; k < shapes.size(); ++k) {
            if (!boxes_near(bounds[i].first, bounds[i].second, bounds[k].first, bounds[k].second,
                            max_clearance))
                continue;
            const Shape& a = shapes[i];
            const Shape& b = shapes[k];
            if (same_net(a.net, b.net)) continue;
            if (!shared_layer(a, b)) continue;
            double req = net_rules.clearance_between(a, b);
            if (!boxes_near(bounds[i].first, bounds[i].second, bounds[k].first, bounds[k].second,
                            req))
                continue;
            double d = edge_distance(a, b);
            if (d < req - kDrcEpsilon - kEps && (a.arc_radius > 0.0 || b.arc_radius > 0.0)) {
                d = std::numeric_limits<double>::infinity();
                for (const Shape& fa : finer(a))
                    for (const Shape& fb : finer(b)) d = std::min(d, edge_distance(fa, fb));
            }
            if (d < req - kDrcEpsilon - kEps) {
                std::set<std::string> common;
                for (const auto& l : a.layers)
                    if (b.layers.count(l)) common.insert(l);
                std::string layer = *common.begin();
                const auto ka = item_key(a), kb = item_key(b);
                const auto& first_id = std::min(ka, kb);
                const auto& second_id = std::max(ka, kb);
                if (!reported_clearance_pairs.insert({first_id, second_id, layer}).second)
                    continue;
                std::string msg = "clearance " + fmt4g(d) + "mm < required " + fmt4g(req) +
                                  "mm between " + a.label() + " (net " + repr_net(a.net) + ") and " +
                                  b.label() + " (net " + repr_net(b.net) + ")";
                out.push_back(make_violation(
                    "clearance", "error",
                    {{a.loc.first, a.loc.second, layer}, {b.loc.first, b.loc.second, layer}},
                    {a.item_id, b.item_id}, msg));
            }
        }
    }

    const std::vector<FilledZonePolygon> zone_polygons = filled_zone_polygons(board);

    // zone_clearance: filled copper is authoritative stale state and must be checked
    // against every different-net copper item, independent of the zone-fill operation.
    for (const FilledZonePolygon& polygon : zone_polygons) {
        const Shape zone_shape = zone_metadata_shape(polygon);
        std::set<ItemKey> reported_items;
        const double reach = std::max(polygon.clearance, max_clearance) + kEps;
        for (size_t k = 0; k < shapes.size(); ++k) {
            const Shape& shape = shapes[k];
            if (!boxes_near(bounds[k].first, bounds[k].second, polygon.lo, polygon.hi, reach)) continue;
            if (same_net(polygon.net, shape.net) || !shape.layers.count(polygon.layer))
                continue;
            const double required =
                std::max(polygon.clearance, net_rules.clearance_between(zone_shape, shape));
            double distance = polygon_shape_distance(polygon, shape, required);
            if (distance < required - kDrcEpsilon - kEps && shape.arc_radius > 0.0) {
                distance = std::numeric_limits<double>::infinity();
                for (const Shape& piece : finer(shape))
                    distance = std::min(distance, polygon_shape_distance(polygon, piece, required));
            }
            if (distance >= required - kDrcEpsilon - kEps ||
                !reported_items.insert(item_key(shape)).second)
                continue;
            const std::string message =
                "zone " + polygon.zone_id + " polygon " +
                std::to_string(polygon.polygon_index) + " clearance " + fmt4g(distance) +
                "mm < required " + fmt4g(required) + "mm to " + shape.label() + " (net " +
                repr_net(shape.net) + ")";
            out.push_back(make_violation(
                "zone_clearance", "error",
                {{polygon.loc.first, polygon.loc.second, polygon.layer},
                 {shape.loc.first, shape.loc.second, polygon.layer}},
                {polygon.zone_id, shape.item_id}, message));
        }
    }
    for (size_t i = 0; i < zone_polygons.size(); ++i) {
        for (size_t k = i + 1; k < zone_polygons.size(); ++k) {
            const FilledZonePolygon& a = zone_polygons[i];
            const FilledZonePolygon& b = zone_polygons[k];
            if (!boxes_near(a.lo, a.hi, b.lo, b.hi,
                            std::max({a.clearance, b.clearance, max_clearance}) + kEps))
                continue;
            if (same_net(a.net, b.net) || a.layer != b.layer) continue;
            const Shape a_shape = zone_metadata_shape(a);
            const Shape b_shape = zone_metadata_shape(b);
            const double required =
                std::max(std::max(a.clearance, b.clearance),
                         net_rules.clearance_between(a_shape, b_shape));
            const double distance = polygon_polygon_distance(a, b, required);
            if (distance >= required - kEps) continue;
            const std::string message =
                "zone " + a.zone_id + " polygon " + std::to_string(a.polygon_index) +
                " clearance " + fmt4g(distance) + "mm < required " + fmt4g(required) +
                "mm to zone " + b.zone_id + " polygon " +
                std::to_string(b.polygon_index);
            out.push_back(make_violation(
                "zone_clearance", "error",
                {{a.loc.first, a.loc.second, a.layer}, {b.loc.first, b.loc.second, b.layer}},
                {a.zone_id, b.zone_id}, message));
        }
    }

    // zone_island: a polygon is connected when it touches own-net copper directly or
    // through a same-net filled polygon on the same layer.
    std::vector<bool> zone_connected(zone_polygons.size(), false);
    for (size_t i = 0; i < zone_polygons.size(); ++i) {
        const FilledZonePolygon& polygon = zone_polygons[i];
        for (size_t k = 0; k < shapes.size(); ++k) {
            const Shape& shape = shapes[k];
            if (!boxes_near(bounds[k].first, bounds[k].second, polygon.lo, polygon.hi, kTouch + kEps))
                continue;
            if (!same_net(polygon.net, shape.net) || !shape.layers.count(polygon.layer))
                continue;
            if (polygon_shape_distance(polygon, shape, kTouch) <= kTouch) {
                zone_connected[i] = true;
                break;
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < zone_polygons.size(); ++i) {
            for (size_t k = i + 1; k < zone_polygons.size(); ++k) {
                if (zone_connected[i] == zone_connected[k]) continue;
                const FilledZonePolygon& a = zone_polygons[i];
                const FilledZonePolygon& b = zone_polygons[k];
                if (!same_net(a.net, b.net) || a.layer != b.layer ||
                    polygon_polygon_distance(a, b, kTouch) > kTouch)
                    continue;
                zone_connected[i] = true;
                zone_connected[k] = true;
                changed = true;
            }
        }
    }
    for (size_t i = 0; i < zone_polygons.size(); ++i) {
        if (zone_connected[i]) continue;
        const FilledZonePolygon& polygon = zone_polygons[i];
        const std::string message =
            "zone " + polygon.zone_id + " polygon " +
            std::to_string(polygon.polygon_index) +
            " is floating copper with no connection to net " + repr_net(polygon.net);
        out.push_back(make_violation(
            "zone_island", "warning",
            {{polygon.loc.first, polygon.loc.second, polygon.layer}}, {polygon.zone_id},
            message));
    }

    // track_width. A net class's track width and via size are what new copper of that class
    // gets, as in KiCad; the minimums are the board's rules (KiCad's Constraints).
    double tw_min = getf(rules.contains("track_width_min") ? rules["track_width_min"] : json(0.0));
    if (board.contains("tracks") && board["tracks"].is_array()) {
        for (const auto& t : board["tracks"]) {
            double w = getf(t.contains("width") ? t["width"] : json(0.0));
            if (w < tw_min - kEps) {
                Point p1{0, 0}, p2{0, 0};
                if (t.contains("p1") && t["p1"].is_array())
                    p1 = {getf(t["p1"][0]), getf(t["p1"][1])};
                if (t.contains("p2") && t["p2"].is_array())
                    p2 = {getf(t["p2"][0]), getf(t["p2"][1])};
                Point mid{(p1.first + p2.first) / 2.0, (p1.second + p2.second) / 2.0};
                std::string layer = t.value("layer", std::string("F.Cu"));
                std::string tid = t.value("id", std::string());
                std::string msg = "track " + tid + " width " + fmt4g(w) + "mm < minimum " +
                                  fmt4g(tw_min) + "mm";
                out.push_back(make_violation("track_width", "error",
                                             {{mid.first, mid.second, layer}}, {tid}, msg));
            }
        }
    }

    // via_size
    double dia_min = getf(rules.contains("via_diameter_min") ? rules["via_diameter_min"] : json(0.0));
    double drill_min = getf(rules.contains("via_drill_min") ? rules["via_drill_min"] : json(0.0));
    if (board.contains("vias") && board["vias"].is_array()) {
        for (const auto& v : board["vias"]) {
            Point at{0, 0};
            if (v.contains("at") && v["at"].is_array())
                at = {getf(v["at"][0]), getf(v["at"][1])};
            double dia = getf(v.contains("diameter") ? v["diameter"] : json(0.0));
            double drill = getf(v.contains("drill") ? v["drill"] : json(0.0));
            std::string vid = v.value("id", std::string());
            if (dia < dia_min - kEps) {
                out.push_back(make_violation(
                    "via_size", "error", {{at.first, at.second, "F.Cu"}}, {vid},
                    "via " + vid + " diameter " + fmt4g(dia) + "mm < minimum " +
                        fmt4g(dia_min) + "mm"));
            }
            if (drill < drill_min - kEps) {
                out.push_back(make_violation(
                    "via_size", "error", {{at.first, at.second, "F.Cu"}}, {vid},
                    "via " + vid + " drill " + fmt4g(drill) + "mm < minimum " +
                        fmt4g(drill_min) + "mm"));
            }
        }
    }

    // annular_ring (vias + tht pads)
    double ar_min = getf(rules.contains("annular_ring_min") ? rules["annular_ring_min"] : json(0.0));
    if (board.contains("vias") && board["vias"].is_array()) {
        for (const auto& v : board["vias"]) {
            Point at{0, 0};
            if (v.contains("at") && v["at"].is_array()) at = {getf(v["at"][0]), getf(v["at"][1])};
            double ring = (getf(v.contains("diameter") ? v["diameter"] : json(0.0)) -
                           getf(v.contains("drill") ? v["drill"] : json(0.0))) / 2.0;
            std::string vid = v.value("id", std::string());
            if (ring < ar_min - kEps) {
                out.push_back(make_violation(
                    "annular_ring", "error", {{at.first, at.second, "F.Cu"}}, {vid},
                    "via " + vid + " annular ring " + fmt4g(ring) + "mm < minimum " + fmt4g(ar_min) + "mm"));
            }
        }
    }
    if (board.contains("footprints") && board["footprints"].is_array()) {
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            for (const auto& pad : fp["pads"]) {
                if (!pad.contains("drill") || pad["drill"].is_null()) continue;
                // An unplated hole has no copper ring to be too thin.
                if (pad.value("type", std::string()) == "np_tht") continue;
                const Point hole = pad_drill(pad);
                if (hole.first <= 0.0) continue;
                double w = 0, h = 0;
                if (pad.contains("size") && pad["size"].is_array()) {
                    const json& size = pad["size"];
                    if (size.size() > 0) w = getf(size[0]);
                    h = size.size() > 1 ? getf(size[1]) : w;
                }
                // A round hole sits in the pad's narrow side; a slot runs along its own axes.
                const double ring = hole.first == hole.second
                                        ? (std::min(w, h) - hole.first) / 2.0
                                        : std::min(w - hole.first, h - hole.second) / 2.0;
                if (ring < ar_min - kEps) {
                    auto [wx, wy] = schema::pad_world(fp, pad);
                    std::string pid = pad.value("id", std::string());
                    out.push_back(make_violation(
                        "annular_ring", "error", {{wx, wy, "F.Cu"}}, {pid},
                        "pad " + pid + " annular ring " + fmt4g(ring) + "mm < minimum " +
                            fmt4g(ar_min) + "mm"));
                }
            }
        }
    }

    // hole_to_hole
    double h2h_min = getf(rules.contains("hole_to_hole_min") ? rules["hole_to_hole_min"] : json(0.0));
    std::vector<Hole> holes = drilled_holes(board);
    for (size_t i = 0; i < holes.size(); ++i) {
        for (size_t k = i + 1; k < holes.size(); ++k) {
            const Hole& ha = holes[i];
            const Hole& hb = holes[k];
            // Two pads of one footprint stacked on one hole (a pin given two shapes) drill it
            // once; KiCad does not flag them.
            if (!ha.footprint.empty() && ha.footprint == hb.footprint &&
                dist(ha.p1, hb.p1) <= kEps && dist(ha.p2, hb.p2) <= kEps &&
                std::abs(ha.radius - hb.radius) <= kEps)
                continue;
            double gap = seg_seg_dist(ha.p1, ha.p2, hb.p1, hb.p2) - ha.radius - hb.radius;
            if (gap < h2h_min - kEps) {
                const auto middle = [](const Hole& h) {
                    return Point{(h.p1.first + h.p2.first) / 2.0, (h.p1.second + h.p2.second) / 2.0};
                };
                const Point a_at = middle(ha), b_at = middle(hb);
                out.push_back(make_violation(
                    "hole_to_hole", "error",
                    {{a_at.first, a_at.second, "F.Cu"}, {b_at.first, b_at.second, "F.Cu"}},
                    {ha.id, hb.id},
                    "hole-to-hole gap " + fmt4g(gap) + "mm < minimum " + fmt4g(h2h_min) +
                        "mm between " + ha.id + " and " + hb.id));
            }
        }
    }

    // edge_clearance
    double edge_min = getf(rules.contains("edge_clearance") ? rules["edge_clearance"] : json(0.0));
    auto edges = outline_segments(board);
    if (!edges.empty()) {
        std::set<ItemKey> reported_edge_items;
        for (const auto& s : shapes) {
            double best = std::numeric_limits<double>::infinity();
            for (const auto& e : edges) best = std::min(best, shape_edge_dist(s, e));
            if (best < edge_min - kDrcEpsilon - kEps &&
                reported_edge_items.insert(item_key(s)).second) {
                std::string lyr = s.layers.empty() ? "F.Cu" : *s.layers.begin();
                out.push_back(make_violation(
                    "edge_clearance", "error", {{s.loc.first, s.loc.second, lyr}}, {s.item_id},
                    "copper " + s.label() + " is " + fmt4g(best) +
                        "mm from the board edge (< " + fmt4g(edge_min) + "mm)"));
            }
        }
    }

    // keepout: copper that a KiCad rule area forbids. A footprint's own rule area does not
    // apply to that footprint's pads, as in KiCad. Footprint placement is not checked here.
    const std::vector<Keepout> keepouts = keepout_areas(board);
    if (!keepouts.empty()) {
        struct Item {
            Shape shape;
            std::string kind;       // "track" | "via" | "pad"
            std::string footprint;  // owning footprint of a pad
        };
        std::vector<Item> items;
        const int n_cu = n_cu_of(board);
        if (board.contains("footprints") && board["footprints"].is_array())
            for (const auto& fp : board["footprints"]) {
                if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
                for (const auto& pad : fp["pads"]) {
                    Shape shape;
                    if (pad_shape(fp, pad, n_cu, shape))
                        items.push_back({std::move(shape), "pad", fp.value("id", std::string())});
                }
            }
        if (board.contains("tracks") && board["tracks"].is_array())
            for (const auto& t : board["tracks"]) {
                std::vector<Shape> pieces;
                emit_track_shapes(t, pieces);
                for (auto& shape : pieces) items.push_back({std::move(shape), "track", {}});
            }
        if (board.contains("vias") && board["vias"].is_array())
            for (const auto& v : board["vias"]) {
                Shape shape;
                via_shape(v, n_cu, shape);
                items.push_back({std::move(shape), "via", {}});
            }
        std::set<std::tuple<std::string, std::string, std::string>> reported;
        for (const Keepout& area : keepouts) {
            FilledZonePolygon region;
            region.zone_id = area.uuid;
            region.points = area.polygon;
            index_polygon(region);
            const std::string where = area.footprint.empty() ? "a rule area"
                                                             : "the rule area of " + area.footprint;
            for (const Item& item : items) {
                const bool forbidden = item.kind == "track" ? area.tracks
                                       : item.kind == "via" ? area.vias
                                                            : area.pads && item.footprint != area.footprint;
                if (!forbidden) continue;
                for (const std::string& layer : item.shape.layers) {
                    if (!area.layers.count(layer)) continue;
                    if (polygon_shape_distance(region, item.shape, 0.0) >= -kEps) continue;
                    if (!reported.insert({area.uuid, item.shape.item_id, layer}).second) continue;
                    out.push_back(make_violation(
                        "keepout", "error",
                        {{item.shape.loc.first, item.shape.loc.second, layer}}, {item.shape.item_id},
                        item.kind + " " + item.shape.item_id + " on " + layer + " is inside " +
                            where + " that does not allow " + item.kind + "s"));
                }
            }
            if (!area.pour) continue;
            for (const FilledZonePolygon& polygon : zone_polygons) {
                if (!area.layers.count(polygon.layer)) continue;
                if (!polygons_overlap(region, polygon)) continue;
                if (!reported.insert({area.uuid, polygon.zone_id, polygon.layer}).second) continue;
                out.push_back(make_violation(
                    "keepout", "error", {{polygon.loc.first, polygon.loc.second, polygon.layer}},
                    {polygon.zone_id},
                    "zone " + polygon.zone_id + " pours copper on " + polygon.layer +
                        " inside " + where + " that does not allow copper pours"));
            }
        }
    }

    // courtyards: two parts placed on each other on the same side can be neither assembled
    // nor routed legally
    for (const CourtyardOverlap& o : courtyard_overlaps(board))
        out.push_back(make_violation(
            "courtyard_overlap", "error",
            {{o.a_pos.first, o.a_pos.second, o.layer}, {o.b_pos.first, o.b_pos.second, o.layer}},
            {o.id_a, o.id_b},
            "footprints " + o.ref_a + " and " + o.ref_b + " overlap (" + o.layer +
                " courtyards intersect): move them apart"));

    // unrouted (one warning per ratsnest airwire)
    for (const auto& air : airwires) {
        double p1x = air["p1"][0].get<double>(), p1y = air["p1"][1].get<double>();
        double p2x = air["p2"][0].get<double>(), p2y = air["p2"][1].get<double>();
        std::string net = air["net"].get<std::string>();
        std::string msg = "net '" + net + "' has an unrouted airwire (" + fmt4g(p1x) + "," +
                          fmt4g(p1y) + ") -> (" + fmt4g(p2x) + "," + fmt4g(p2y) + ")";
        out.push_back(make_violation("unrouted", "warning",
                                     {{p1x, p1y, "F.Cu"}, {p2x, p2y, "F.Cu"}}, {}, msg));
    }

    // deterministic final ordering: (rule, severity, items, locs, message)
    std::stable_sort(out.begin(), out.end(), [](const json& a, const json& b) {
        if (a["rule"] != b["rule"]) return a["rule"].get<std::string>() < b["rule"].get<std::string>();
        if (a["severity"] != b["severity"])
            return a["severity"].get<std::string>() < b["severity"].get<std::string>();
        // items: list of strings, lexicographic
        const json& ai = a["items"];
        const json& bi = b["items"];
        for (size_t i = 0; i < std::min(ai.size(), bi.size()); ++i) {
            if (ai[i] != bi[i]) return ai[i].get<std::string>() < bi[i].get<std::string>();
        }
        if (ai.size() != bi.size()) return ai.size() < bi.size();
        // locs: list of [float, float, str]; compare element-wise
        const json& al = a["locs"];
        const json& bl = b["locs"];
        for (size_t i = 0; i < std::min(al.size(), bl.size()); ++i) {
            double ax = al[i][0].get<double>(), bx = bl[i][0].get<double>();
            if (ax != bx) return ax < bx;
            double ay = al[i][1].get<double>(), by = bl[i][1].get<double>();
            if (ay != by) return ay < by;
            std::string as = al[i][2].get<std::string>(), bs = bl[i][2].get<std::string>();
            if (as != bs) return as < bs;
        }
        if (al.size() != bl.size()) return al.size() < bl.size();
        return a["message"].get<std::string>() < b["message"].get<std::string>();
    });
    return out;
}

json pour_islands(const json& board, const json& airwires) {
    auto inside = [](const json& poly, double x, double y) {
        bool in = false;
        const std::size_t n = poly.size();
        for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
            const double xi = poly[i][0].get<double>(), yi = poly[i][1].get<double>();
            const double xj = poly[j][0].get<double>(), yj = poly[j][1].get<double>();
            if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
        }
        return in;
    };
    // How far a pad's edge may sit from its pour and still be joined: a thermal relief leaves
    // a gap that its spokes cross, and a filler that fractures holes (KiCad) leaves the pad's
    // centre in a hole of the polygon.
    auto edge_dist = [](const json& poly, double x, double y) {
        double best = std::numeric_limits<double>::max();
        const std::size_t n = poly.size();
        for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
            const double ax = poly[j][0].get<double>(), ay = poly[j][1].get<double>();
            const double bx = poly[i][0].get<double>(), by = poly[i][1].get<double>();
            const double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
            double t = l2 > 0 ? ((x - ax) * dx + (y - ay) * dy) / l2 : 0.0;
            t = std::max(0.0, std::min(1.0, t));
            best = std::min(best, std::hypot(x - ax - t * dx, y - ay - t * dy));
        }
        return best;
    };
    constexpr double kThermalReach = 1.0;  // mm past the pad's own extent
    // the net's pads and vias, by where they sit and on which layers
    struct Spot { double x, y; std::set<std::string> layers; bool all = false; double r = 0.0; };
    std::map<std::string, std::vector<Spot>> spots;
    if (board.contains("footprints") && board["footprints"].is_array())
        for (const json& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            const std::string side = fp.value("side", std::string("top"));
            for (const json& pad : fp["pads"]) {
                if (!pad.contains("net") || !pad["net"].is_string()) continue;
                const auto [x, y] = schema::pad_world(fp, pad);
                double r = 0.5;
                if (pad.contains("size") && pad["size"].is_array() && pad["size"].size() >= 2)
                    r = std::hypot(pad["size"][0].get<double>(), pad["size"][1].get<double>()) / 2.0;
                Spot s{x, y, {}, false, r};
                const std::string type = pad.value("type", std::string());
                if (type == "tht" || type == "npth" || type == "thru_hole") s.all = true;
                else s.layers.insert(side == "bottom" ? "B.Cu" : "F.Cu");
                spots[pad["net"].get<std::string>()].push_back(s);
            }
        }
    if (board.contains("vias") && board["vias"].is_array())
        for (const json& v : board["vias"])
            if (v.contains("net") && v["net"].is_string() && v.contains("at"))
                spots[v["net"].get<std::string>()].push_back(
                    {v["at"][0].get<double>(), v["at"][1].get<double>(), {}, true,
                     v.contains("diameter") && v["diameter"].is_number()
                         ? v["diameter"].get<double>() / 2.0
                         : 0.3});
    std::map<std::string, int> open;
    for (const json& a : airwires)
        if (a.contains("net") && a["net"].is_string()) ++open[a["net"].get<std::string>()];
    json out = json::object();
    if (!board.contains("zones") || !board["zones"].is_array()) return out;
    for (const json& z : board["zones"]) {
        if (!z.contains("net") || !z["net"].is_string() || z["net"] == "" ||
            !z.contains("filled_polys") || !z["filled_polys"].is_array())
            continue;
        const std::string net = z["net"].get<std::string>();
        const std::string layer = z.value("layer", std::string());
        json& rec = out[net];
        if (rec.is_null())
            rec = {{"islands", 0}, {"islands_without_pads", 0}, {"pads_on_pour", 0},
                   {"airwires", open.count(net) ? open[net] : 0}};
        for (const json& poly : z["filled_polys"]) {
            if (!poly.is_array() || poly.size() < 3) continue;
            rec["islands"] = rec["islands"].get<int>() + 1;
            int on = 0;
            for (const Spot& s : spots[net])
                if ((s.all || s.layers.count(layer)) &&
                    (inside(poly, s.x, s.y) || edge_dist(poly, s.x, s.y) <= s.r + kThermalReach))
                    ++on;
            if (on == 0) rec["islands_without_pads"] = rec["islands_without_pads"].get<int>() + 1;
            rec["pads_on_pour"] = rec["pads_on_pour"].get<int>() + on;
        }
    }
    return out;
}

}  // namespace chudware::ecad
